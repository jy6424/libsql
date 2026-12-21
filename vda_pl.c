/*
** 2024-03-23
**
** Copyright 2024 the libSQL authors
**
** Permission is hereby granted, free of charge, to any person obtaining a copy of
** this software and associated documentation files (the "Software"), to deal in
** the Software without restriction, including without limitation the rights to
** use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
** the Software, and to permit persons to whom the Software is furnished to do so,
** subject to the following conditions:
**
** The above copyright notice and this permission notice shall be included in all
** copies or substantial portions of the Software.
**
** THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
** IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
** FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
** COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
** IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
** CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
**
******************************************************************************
**
** DiskANN for SQLite/libSQL.
**
** The algorithm is described in the following publications:
**
**   Suhas Jayaram Subramanya et al (2019). DiskANN: Fast Accurate Billion-point
**   Nearest Neighbor Search on a Single Node. In NeurIPS 2019.
**
**   Aditi Singh et al (2021). FreshDiskANN: A Fast and Accurate Graph-Based ANN
**   Index for Streaming Similarity Search. ArXiv.
**
**   Yu Pan et al (2023). LM-DiskANN: Low Memory Footprint in Disk-Native
**   Dynamic Graph-Based ANN Indexing. In IEEE BIGDATA 2023.
**
** Here is the (internal, non-API) interface between this module and the
** rest of the SQLite system:
**
**    diskAnnCreateIndex()     Create new index and fill default values for diskann parameters (if some of them are omitted)
**    diskAnnDropIndex()       Delete existing index
**    diskAnnClearIndex()      Truncate existing index
**    diskAnnOpenIndex()       Open index for operations (allocate all necessary internal structures)
**    diskAnnCloseIndex()      Close index and free associated resources
**    diskAnnSearch()          Search K nearest neighbours to the query vector in an opened index
**    diskAnnInsert()          Insert single new(!) vector in an opened index
**    diskAnnDelete()          Delete row by key from an opened index
*/
#ifndef SQLITE_OMIT_VECTOR

#include "math.h"
#include "sqliteInt.h"
#include "vectorIndexInt.h"

// #define SQLITE_VECTOR_TRACE
#if defined(SQLITE_DEBUG) && defined(SQLITE_VECTOR_TRACE)
#define DiskAnnTrace(X) sqlite3DebugPrintf X;
#else
#define DiskAnnTrace(X)
#endif

// limit to the sql part which we render in order to perform operations with shadow table
// we render this parts of SQL on stack - thats why we have hard limit on this
// stack simplify memory managment code and also doesn't impose very strict limits here since 128 bytes for column names should be enough for almost all use cases
#define DISKANN_SQL_RENDER_LIMIT 128

// limit to the maximum size of DiskANN block (128 MB)
// even with 1MB we can store tens of thousands of nodes in several GBs - which is already too much
// but we are "generous" here and allow user to store up to 128MB blobs
#define DISKANN_MAX_BLOCK_SZ 134217728

/*
 * Due to historical reasons parameter for index block size were stored as u16 value and divided by 512 (2^9)
 * So, we will make inverse transform before initializing index from stored parameters
*/
#define DISKANN_BLOCK_SIZE_SHIFT 9

/*
** Build statistics: new-node writes vs edge-update writes.
**
** Every write here is a full block write, and every block carries the node's
** own uncompressed vector.  The new-node write is unavoidable - exactly one
** per inserted row - but each back-edge update rewrites that same vector for
** nothing.  These counters keep the two apart so the wasted cold traffic can
** be read off directly.
**
** Counters must be global: diskAnnOpenIndex() is called once per VDBE cursor,
** so a workload of N separate INSERT statements creates N DiskAnnIndex objects.
**
** Enable with -DLIBSQL_DISKANN_STAT.  Environment:
**   LIBSQL_DISKANN_STAT_OUT    output file (default: stderr)
**   LIBSQL_DISKANN_STAT_EVERY  progress line every N inserts (default: 10000)
*/
#ifdef LIBSQL_DISKANN_STAT
#include <stdio.h>
#include <stdlib.h>

int nodeOverhead(int, int);

static struct DiskAnnStat {
  u64 nNewNode;      /* new-node block writes (one per insert) */
  u64 nBackEdge;     /* back-edge block writes */
  u64 nRead;         /* block reads */
  int nBlockSize;    /* block size */
  int nNodeRegion;   /* node metadata + full raw vector */
  int nEdgeRegion;   /* edge vectors + edge metadata */
  u64 nEvery;        /* progress interval, in inserts */
  FILE *out;
  int isInit;
} diskAnnStat;

#define DISKANN_STAT_MB(X) ((double)(X) / 1048576.0)

static void diskAnnStatLine(void){
  struct DiskAnnStat *p = &diskAnnStat;
  u64 nWrite = p->nNewNode + p->nBackEdge;
  if( p->out==0 ) return;
  fprintf(p->out, "%llu,%llu,%.4f,%llu,%llu,%llu,%llu,%llu,%.4f\n",
    (unsigned long long)p->nNewNode,
    (unsigned long long)p->nBackEdge,
    p->nNewNode ? (double)p->nBackEdge / (double)p->nNewNode : 0.0,
    (unsigned long long)p->nRead,
    (unsigned long long)(p->nNewNode * (u64)p->nBlockSize),
    (unsigned long long)(p->nBackEdge * (u64)p->nBlockSize),
    (unsigned long long)(nWrite * (u64)p->nNodeRegion),
    (unsigned long long)(p->nBackEdge * (u64)p->nNodeRegion),
    p->nNewNode ? (double)nWrite / (double)p->nNewNode : 0.0
  );
  fflush(p->out);
}

static void diskAnnStatFinal(void){
  struct DiskAnnStat *p = &diskAnnStat;
  u64 nWrite, nColdAll, nColdWasted;
  if( p->out==0 || !p->isInit ) return;
  nWrite = p->nNewNode + p->nBackEdge;
  nColdAll = nWrite * (u64)p->nNodeRegion;
  nColdWasted = p->nBackEdge * (u64)p->nNodeRegion;
  diskAnnStatLine();
  fprintf(p->out,
    "#\n"
    "# ---- DiskANN build summary ----\n"
    "# block             : %d B = node %d B + edge %d B  (cold %.2f%%)\n"
    "# new-node writes   : %llu  (%.2f MB)\n"
    "# edge  writes      : %llu  (%.2f MB)   k_bar = %.3f\n"
    "# block reads       : %llu  (%.2f MB)   read:write = %.2f : 1\n"
    "# raw vector bytes  : %.2f MB written, %.2f MB wasted on edge updates\n"
    "# cold write amp    : %.3f x\n",
    p->nBlockSize, p->nNodeRegion, p->nEdgeRegion,
    p->nBlockSize ? 100.0 * p->nNodeRegion / p->nBlockSize : 0.0,
    (unsigned long long)p->nNewNode,
    DISKANN_STAT_MB(p->nNewNode * (u64)p->nBlockSize),
    (unsigned long long)p->nBackEdge,
    DISKANN_STAT_MB(p->nBackEdge * (u64)p->nBlockSize),
    p->nNewNode ? (double)p->nBackEdge / (double)p->nNewNode : 0.0,
    (unsigned long long)p->nRead,
    DISKANN_STAT_MB(p->nRead * (u64)p->nBlockSize),
    nWrite ? (double)p->nRead / (double)nWrite : 0.0,
    DISKANN_STAT_MB(nColdAll), DISKANN_STAT_MB(nColdWasted),
    p->nNewNode ? (double)nWrite / (double)p->nNewNode : 0.0
  );
  fflush(p->out);
}

static void diskAnnStatInit(const DiskAnnIndex *pIndex){
  struct DiskAnnStat *p = &diskAnnStat;
  const char *z;
  if( p->isInit ) return;
  p->isInit = 1;
  z = getenv("LIBSQL_DISKANN_STAT_EVERY");
  p->nEvery = z ? strtoull(z, 0, 10) : 10000;
  if( p->nEvery==0 ) p->nEvery = 1;
  z = getenv("LIBSQL_DISKANN_STAT_OUT");
  p->out = z ? fopen(z, "w") : stderr;
  if( p->out==0 ) p->out = stderr;
  p->nBlockSize = pIndex->nBlockSize;
  p->nNodeRegion = nodeOverhead(pIndex->nFormatVersion, pIndex->nNodeVectorSize);
  p->nEdgeRegion = pIndex->nBlockSize - p->nNodeRegion;
  fprintf(p->out, "new_node_w,edge_w,k_bar,reads,"
                  "new_node_bytes,edge_bytes,cold_bytes,cold_wasted_bytes,cold_amp\n");
  atexit(diskAnnStatFinal);
}

#define DISKANN_STAT_READ(P) \
  do{ diskAnnStatInit(P); diskAnnStat.nRead++; }while(0)
#define DISKANN_STAT_EDGE(P) \
  do{ diskAnnStatInit(P); diskAnnStat.nBackEdge++; }while(0)
#define DISKANN_STAT_NEWNODE(P) \
  do{ diskAnnStatInit(P); diskAnnStat.nNewNode++; \
      if( diskAnnStat.nNewNode % diskAnnStat.nEvery == 0 ) diskAnnStatLine(); \
  }while(0)
#else
#define DISKANN_STAT_READ(P)
#define DISKANN_STAT_EDGE(P)
#define DISKANN_STAT_NEWNODE(P)
#endif /* LIBSQL_DISKANN_STAT */


typedef struct VectorPair VectorPair;
typedef struct DiskAnnSearchCtx DiskAnnSearchCtx;
typedef struct DiskAnnNode DiskAnnNode;

// VectorPair represents single vector where pNode is an exact representation and pEdge - compressed representation 
// (pEdge pointer always equals to pNode if pNodeType == pEdgeType)
struct VectorPair {
  int nodeType;
  int edgeType;
  Vector *pNode;
  Vector *pEdge;
};

// DiskAnnNode represents single node in the DiskAnn graph
struct DiskAnnNode {
  u64 nRowid;           /* node id */
  int visited;          /* is this node visited? */
  DiskAnnNode *pNext;   /* next node in the visited list */
  BlobSpot *pBlobSpot;  /* reference to the blob with node data (can be NULL when data actually is not needed; for example - node waiting in the queue) */
};

/*
 * DiskAnnSearchCtx stores information required for search operation to succeed
 *
 * search context usually "borrows" candidates (storing them in aCandidates or visitedList)
 * so caller which puts nodes in the context can forget about resource managmenet (context will take care of this)
*/
struct DiskAnnSearchCtx {
  VectorPair query;             /* initial query vector; user query for SELECT and row vector for INSERT */
  DiskAnnNode **aCandidates;    /* array of unvisited candidates ordered by distance (possibly approximate) to the query (ascending) */
  float *aDistances;            /* array of distances (possible approximate) to the query vector */
  unsigned int nCandidates;     /* current size of aCandidates/aDistances arrays */
  unsigned int maxCandidates;   /* max size of aCandidates/aDistances arrays */
  DiskAnnNode **aTopCandidates; /* top candidates with exact distance calculated */
  float *aTopDistances;         /* top candidates exact distances */
  int nTopCandidates;           /* current size of aTopCandidates/aTopDistances arrays */
  int maxTopCandidates;         /* max size of aTopCandidates/aTopDistances arrays */
  DiskAnnNode *visitedList;     /* list of all visited candidates (so, candidates from aCandidates array either got replaced or moved to the visited list) */
  unsigned int nUnvisited;      /* amount of unvisited candidates in the aCadidates array */
  int blobMode;                 /* DISKANN_BLOB_READONLY if we wont modify node blobs; DISKANN_BLOB_WRITABLE - otherwise */
};

/**************************************************************************
** Serialization utilities
**************************************************************************/

static inline u16 readLE16(const unsigned char *p){
  return (u16)p[0] | (u16)p[1] << 8;
}

static inline u32 readLE32(const unsigned char *p){
  return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static inline u64 readLE64(const unsigned char *p){
  return (u64)p[0]
       | (u64)p[1] << 8
       | (u64)p[2] << 16
       | (u64)p[3] << 24
       | (u64)p[4] << 32
       | (u64)p[5] << 40
       | (u64)p[6] << 48
       | (u64)p[7] << 56;
}

static inline void writeLE16(unsigned char *p, u16 v){
  p[0] = v;
  p[1] = v >> 8;
}

static inline void writeLE32(unsigned char *p, u32 v){
  p[0] = v;
  p[1] = v >> 8;
  p[2] = v >> 16;
  p[3] = v >> 24;
}

static inline void writeLE64(unsigned char *p, u64 v){
  p[0] = v;
  p[1] = v >> 8;
  p[2] = v >> 16;
  p[3] = v >> 24;
  p[4] = v >> 32;
  p[5] = v >> 40;
  p[6] = v >> 48;
  p[7] = v >> 56;
}

/**************************************************************************
** BlobSpot utilities
**************************************************************************/

// sqlite3_blob_* API return SQLITE_ERROR in any case but we need to distinguish between "row not found" and other errors in some cases
static int blobSpotConvertRc(const DiskAnnIndex *pIndex, int rc){
  if( rc == SQLITE_ERROR && strncmp(sqlite3_errmsg(pIndex->db), "no such rowid", 13) == 0 ){
    return DISKANN_ROW_NOT_FOUND;
  }
  return rc;
}

/*
** Narrow writes.  blobSpotFlush() normally hands the whole block back to
** sqlite3_blob_write(), which dirties every page the block spans - about ten
** of them - although a single edge update changes 814 bytes of it.  With this
** on, only the ranges the nodeBin* writers recorded are written, so the pages
** the change did not fall in stay clean and never reach the log or the
** checkpoint.
**
** Off by default: the two have to be measurable against each other, and
** against physiological logging, which cuts a different part of the same
** waste (what is logged for a page that did change).
*/
static int diskAnnNarrowState = 0;    /* 0 unread, 1 on, 2 off */

static int blobSpotNarrow(void){
  if( diskAnnNarrowState==0 ){
    const char *z = getenv("LIBSQL_DISKANN_NARROW");
    diskAnnNarrowState = (z!=0 && z[0]!='0') ? 1 : 2;
  }
  return diskAnnNarrowState==1;
}

/*
** What narrowing actually saved, against what the whole-block write would
** have handed to the pager.
*/
static struct DiskAnnNarrowStat {
  u64 nFlush;                 /* blobSpotFlush() calls that wrote something */
  u64 nRange;                 /* sqlite3_blob_write() calls those made */
  u64 nByte;                  /* bytes they wrote */
  u64 nWholeByte;             /* bytes a whole-block write would have */
  int isInit;
} diskAnnNarrowStat;

static void diskAnnNarrowReport(void){
  struct DiskAnnNarrowStat *p = &diskAnnNarrowStat;
  if( p->nFlush==0 ) return;
  fprintf(stderr,
    "diskann-narrow: flushes=%llu  ranges=%llu (%.2f/flush)\n"
    "                wrote=%.1fMB  whole-block=%.1fMB  saving=%.2fx\n",
    (unsigned long long)p->nFlush, (unsigned long long)p->nRange,
    (double)p->nRange/(double)p->nFlush,
    p->nByte/1048576.0, p->nWholeByte/1048576.0,
    p->nByte ? (double)p->nWholeByte/(double)p->nByte : 0.0);
  fflush(stderr);
}

/*
** Record that [iOff, iOff+nByte) of pBlobSpot->pBuffer has changed.  The
** table stays sorted by offset with no two ranges overlapping or touching.
**
** When it runs out of room the whole block is reported instead.  Over-
** reporting only costs bytes; losing a range would lose the change, so the
** fallback has to go this way.
*/
/*
** What the declared ranges are made of (LIBSQL_DISKANN_DIRTYSTAT=1).
**
** The narrowing report says how many bytes reach the pager; it does not say
** what they are.  The question that matters for the log is how much of them
** is an edge's copy of some other node's vector - content the log already
** carries once, in that node's own block - because that part has a compact
** description and the rest does not.
*/
static struct DiskAnnDirtyStat {
  const char *azWhich[8];
  u64 aCount[8];
  u64 aByte[8];
  int nWhich;
  int isInit;
} diskAnnDirtyStat;

static int diskAnnDirtyOn(void){
  static int st = 0;
  if( st==0 ){
    const char *z = getenv("LIBSQL_DISKANN_DIRTYSTAT");
    st = (z!=0 && z[0]!=0 && z[0]!='0') ? 1 : 2;
  }
  return st==1;
}

static void diskAnnDirtyReport(void){
  struct DiskAnnDirtyStat *p = &diskAnnDirtyStat;
  u64 nTotal = 0;
  int i;
  for(i=0; i<p->nWhich; i++) nTotal += p->aByte[i];
  if( nTotal==0 ) return;
  fprintf(stderr, "diskann-dirty: declared %.1fMB\n", nTotal/1048576.0);
  for(i=0; i<p->nWhich; i++){
    fprintf(stderr, "               %-14s %9llu calls  %7.1fMB  %5.1f%%  %6.0f B/call\n",
            p->azWhich[i], (unsigned long long)p->aCount[i],
            p->aByte[i]/1048576.0, 100.0*(double)p->aByte[i]/(double)nTotal,
            p->aCount[i] ? (double)p->aByte[i]/(double)p->aCount[i] : 0.0);
  }
  fflush(stderr);
}

static void diskAnnDirtyNote(const char *zWhich, int nByte){
  struct DiskAnnDirtyStat *p = &diskAnnDirtyStat;
  int i;
  if( !diskAnnDirtyOn() ) return;
  if( !p->isInit ){
    p->isInit = 1;
    atexit(diskAnnDirtyReport);
  }
  for(i=0; i<p->nWhich; i++){
    if( p->azWhich[i]==zWhich ){
      p->aCount[i]++;
      p->aByte[i] += (u64)nByte;
      return;
    }
  }
  if( p->nWhich==8 ) return;
  p->azWhich[i] = zWhich;
  p->aCount[i] = 1;
  p->aByte[i] = (u64)nByte;
  p->nWhich++;
}

/* blobSpotDirty() with the call site named, so the bytes can be attributed.
** The line number keys it: __func__ is not a literal and so cannot be
** pasted, and the offset expression alone repeats across the writers. */
#define DISKANN_STR2(x) #x
#define DISKANN_STR(x)  DISKANN_STR2(x)
#define blobSpotDirty(A,B,C) \
  (diskAnnDirtyNote(DISKANN_STR(__LINE__) ":" #B, (C)), \
   blobSpotDirtyImpl(A,B,C))

static void blobSpotDirtyImpl(BlobSpot *pBlobSpot, int iOff, int nByte){
  unsigned int *a = pBlobSpot->aRange;
  unsigned int iBeg = (unsigned int)iOff;
  unsigned int iEnd = (unsigned int)(iOff + nByte);
  int n = pBlobSpot->nRange;
  int i, j;

  assert( iOff>=0 && nByte>0 && iOff+nByte<=pBlobSpot->nBufferSize );

  /* First range that does not end before iBeg.  Ranges before i are
  ** untouched by this write. */
  for(i=0; i<n && a[2*i]+a[2*i+1] < iBeg; i++){}

  /* Ranges from i that start at or before iEnd merge into one with it. */
  for(j=i; j<n && a[2*j] <= iEnd; j++){
    if( a[2*j] < iBeg ) iBeg = a[2*j];
    if( a[2*j]+a[2*j+1] > iEnd ) iEnd = a[2*j]+a[2*j+1];
  }
  if( j>i ){
    a[2*i] = iBeg;
    a[2*i+1] = iEnd - iBeg;
    if( j>i+1 ){
      memmove(&a[2*(i+1)], &a[2*j], (n-j)*2*sizeof(a[0]));
      pBlobSpot->nRange = (u16)(n - (j-i-1));
    }
    return;
  }

  if( n==DISKANN_MAXRANGE ){
    a[0] = 0;
    a[1] = (unsigned int)pBlobSpot->nBufferSize;
    pBlobSpot->nRange = 1;
    return;
  }
  memmove(&a[2*(i+1)], &a[2*i], (n-i)*2*sizeof(a[0]));
  a[2*i] = iBeg;
  a[2*i+1] = iEnd - iBeg;
  pBlobSpot->nRange = (u16)(n+1);
}

int blobSpotCreate(const DiskAnnIndex *pIndex, BlobSpot **ppBlobSpot, u64 nRowid, int nBufferSize, int isWritable) {
  int rc = SQLITE_OK;
  BlobSpot *pBlobSpot;
  u8 *pBuffer;

  DiskAnnTrace(("blob spot created: rowid=%lld, isWritable=%d\n", nRowid, isWritable));
  assert( nBufferSize > 0 );

  pBlobSpot = sqlite3_malloc(sizeof(BlobSpot));
  if( pBlobSpot == NULL ){
    rc = SQLITE_NOMEM_BKPT;
    goto out;
  }

  pBuffer = sqlite3_malloc(nBufferSize);
  if( pBuffer == NULL ){
    rc = SQLITE_NOMEM_BKPT;
    goto out;
  }

  // open blob in the end so we don't need to close it in error case
  rc = sqlite3_blob_open(pIndex->db, pIndex->zDbSName, pIndex->zShadow, "data", nRowid, isWritable, &pBlobSpot->pBlob);
  rc = blobSpotConvertRc(pIndex, rc);
  if( rc != SQLITE_OK ){
    goto out;
  }
  pBlobSpot->nRowid = nRowid;
  pBlobSpot->pBuffer = pBuffer;
  pBlobSpot->nBufferSize = nBufferSize;
  pBlobSpot->isWritable = isWritable;
  pBlobSpot->isInitialized = 0;
  pBlobSpot->isAborted = 0;
  pBlobSpot->nRange = 0;

  *ppBlobSpot = pBlobSpot;
  return SQLITE_OK;

out:
  if( pBlobSpot != NULL ){
    sqlite3_free(pBlobSpot);
  }
  if( pBuffer != NULL ){
    sqlite3_free(pBuffer);
  }
  return rc;
}

int blobSpotReload(DiskAnnIndex *pIndex, BlobSpot *pBlobSpot, u64 nRowid, int nBufferSize) {
  int rc;

  DiskAnnTrace(("blob spot reload: rowid=%lld\n", nRowid));
  assert( pBlobSpot != NULL && (pBlobSpot->pBlob != NULL || pBlobSpot->isAborted ) );
  assert( pBlobSpot->nBufferSize == nBufferSize );

  if( pBlobSpot->nRowid == nRowid && pBlobSpot->isInitialized ){
    return SQLITE_OK;
  }

  // if last blob open/reopen operation aborted - we need to close current blob and open new one
  // (as all operations over aborted blob will return SQLITE_ABORT error)
  if( pBlobSpot->isAborted ){
    if( pBlobSpot->pBlob != NULL ){
      sqlite3_blob_close(pBlobSpot->pBlob);
    }
    pBlobSpot->pBlob = NULL;
    pBlobSpot->isInitialized = 0;
    pBlobSpot->isAborted = 0;
    pBlobSpot->nRowid = nRowid;

    rc = sqlite3_blob_open(pIndex->db, pIndex->zDbSName, pIndex->zShadow, "data", nRowid, pBlobSpot->isWritable, &pBlobSpot->pBlob);
    rc = blobSpotConvertRc(pIndex, rc);
    if( rc != SQLITE_OK ){
      goto abort;
    }
  }

  if( pBlobSpot->nRowid != nRowid ){
    rc = sqlite3_blob_reopen(pBlobSpot->pBlob, nRowid);
    rc = blobSpotConvertRc(pIndex, rc);
    if( rc != SQLITE_OK ){
      goto abort;
    }
    pBlobSpot->nRowid = nRowid;
    pBlobSpot->isInitialized = 0;
  }
  rc = sqlite3_blob_read(pBlobSpot->pBlob, pBlobSpot->pBuffer, nBufferSize, 0);
  if( rc != SQLITE_OK ){
    goto abort;
  }
  /* The buffer now holds what the row holds, so nothing in it is pending. */
  pBlobSpot->nRange = 0;
  pIndex->nReads++;
  DISKANN_STAT_READ(pIndex);
  pBlobSpot->isInitialized = 1;
  return SQLITE_OK;

abort:
  pBlobSpot->isAborted = 1;
  pBlobSpot->isInitialized = 0;
  return rc;
}

/*
** Edge-level update census (LIBSQL_DISKANN_EDGESTAT=1).
**
** blobSpotFlush() already knows which byte ranges of a node block changed.
** Mapping those back onto the block layout answers three things the page
** census cannot see:
**
**   1. how many edge slots one flush actually touches,
**   2. how many pages those slots are spread over, against how many they
**      would need if each edge's vector and metadata sat together - the
**      layout change costs a format version, so its value is worth knowing
**      before paying for it,
**   3. how often each node is rewritten, which bounds what coalescing in a
**      persistent tier could absorb.
**
** Page indices assume the block lives in an overflow chain, where page k
** holds bytes [k*(szPage-4), (k+1)*(szPage-4)).  szPage defaults to 4096;
** override with LIBSQL_DISKANN_EDGESTAT_PGSZ if the db uses another.
*/
int nodeMetadataSize(int nFormatVersion);
int edgeMetadataSize(int nFormatVersion);

#define DISKANN_ES_MAXHIST 16     /* slots-per-flush histogram cap */
#define DISKANN_ES_MAXPG   256    /* distinct pages tracked within one flush */

static struct DiskAnnEdgeStat {
  u64 nFlush;                     /* flushes that wrote something */
  u64 nSlotTotal;                 /* edge slots touched, summed over flushes */
  u64 aSlotHist[DISKANN_ES_MAXHIST+2];  /* [n] = flushes touching n slots */
  u64 nPageReal;                  /* distinct pages dirtied, summed */
  u64 nPageIdeal;                 /* same under a slot-contiguous layout */
  u64 nHdrTouch;                  /* flushes touching header or node vector */
  u64 nWholeBlock;                /* flushes that reported the whole block */
  u32 szPage;
  int state;                      /* 0 unread, 1 on, 2 off */
  u8 *aSeen;                      /* per-slot touched flags, this flush */
  int nSeenAlloc;
  u32 *aNode;                     /* flushes per node rowid */
  u64 nNodeAlloc;
  u64 mxRowid;
  u64 nNodeSkip;                  /* rowids outside the tracked range */
  /* Revisit gaps, for sizing a per-node log.
  **
  ** A log whose records are graph operations ("u was offered to v") rather
  ** than bytes is merged into a node's block when the block is next written.
  ** So what a deferral window W buys is: every revisit of a node that falls
  ** within W joins a pending set that is already open and costs no further
  ** block write.  The number of block writes left is the number of revisits
  ** whose gap exceeds W, and that is what this histogram answers for every
  ** W at once.  Gaps are counted in flushes elapsed anywhere, which is the
  ** unit a window would actually be expressed in. */
  u64 *aLastSeq;                  /* flush sequence of a node's last write */
  u64 nSeq;                       /* flushes so far, as a sequence number */
  u64 aGapHist[34];               /* [k] = revisits with gap in [2^(k-1),2^k) */
  u64 nFirst;                     /* nodes' first write - no gap to measure */
} diskAnnEdgeStat;

static void diskAnnEdgeReport(void);

static int diskAnnEdgeEnabled(void){
  struct DiskAnnEdgeStat *p = &diskAnnEdgeStat;
  if( p->state==0 ){
    const char *z = getenv("LIBSQL_DISKANN_EDGESTAT");
    if( z==0 || z[0]=='0' ){
      p->state = 2;
    }else{
      const char *zPg = getenv("LIBSQL_DISKANN_EDGESTAT_PGSZ");
      p->szPage = zPg ? (u32)atoi(zPg) : 4096;
      if( p->szPage<512 ) p->szPage = 4096;
      p->state = 1;
      atexit(diskAnnEdgeReport);
    }
  }
  return p->state==1;
}

/* Add pg to a small distinct-page set, ignoring repeats. */
static int diskAnnEsPgAdd(u32 *aPg, int nPg, u32 pg){
  int i;
  for(i=0; i<nPg; i++){
    if( aPg[i]==pg ) return nPg;
  }
  if( nPg<DISKANN_ES_MAXPG ) aPg[nPg++] = pg;
  return nPg;
}

/* Count the pages [iOff, iOff+nByte) falls in, into the set aPg. */
static int diskAnnEsPgRange(u32 *aPg, int nPg, u32 nUnit, int iOff, int nByte){
  u32 pg, pgLast;
  if( nByte<=0 ) return nPg;
  pg = (u32)iOff / nUnit;
  pgLast = (u32)(iOff + nByte - 1) / nUnit;
  for(; pg<=pgLast; pg++){
    nPg = diskAnnEsPgAdd(aPg, nPg, pg);
  }
  return nPg;
}

static void diskAnnEdgeNodeBump(u64 nRowid){
  struct DiskAnnEdgeStat *p = &diskAnnEdgeStat;
  if( nRowid==0 || nRowid>100000000 ){
    p->nNodeSkip++;
    return;
  }
  if( nRowid>=p->nNodeAlloc ){
    u64 nNew = p->nNodeAlloc ? p->nNodeAlloc : 65536;
    u32 *aNew;
    u64 *aSeqNew;
    while( nNew<=nRowid ) nNew *= 2;
    /* Raw realloc: this outlives the library's allocator and must not show
    ** up in the memory accounting being measured. */
    aNew = realloc(p->aNode, (size_t)nNew*sizeof(u32));
    if( aNew==0 ){ p->nNodeSkip++; return; }
    memset(aNew+p->nNodeAlloc, 0, (size_t)(nNew-p->nNodeAlloc)*sizeof(u32));
    p->aNode = aNew;
    aSeqNew = realloc(p->aLastSeq, (size_t)nNew*sizeof(u64));
    if( aSeqNew==0 ){ p->nNodeSkip++; return; }
    memset(aSeqNew+p->nNodeAlloc, 0, (size_t)(nNew-p->nNodeAlloc)*sizeof(u64));
    p->aLastSeq = aSeqNew;
    p->nNodeAlloc = nNew;
  }
  if( nRowid>p->mxRowid ) p->mxRowid = nRowid;
  p->aNode[nRowid]++;
  /* Sequence numbers start at 1 so that zero can mean "never written". */
  p->nSeq++;
  if( p->aLastSeq[nRowid]==0 ){
    p->nFirst++;
  }else{
    u64 gap = p->nSeq - p->aLastSeq[nRowid];
    int k = 0;
    while( k<33 && (gap>>k)!=0 ) k++;
    p->aGapHist[k]++;
  }
  p->aLastSeq[nRowid] = p->nSeq;
}

/*
** Fold one flush's dirty ranges into the census.  Must run before
** blobSpotFlush() clears them.
*/
static void diskAnnEdgeCount(const DiskAnnIndex *pIndex, BlobSpot *pBlobSpot){
  struct DiskAnnEdgeStat *p = &diskAnnEdgeStat;
  u32 aPgReal[DISKANN_ES_MAXPG], aPgIdeal[DISKANN_ES_MAXPG];
  int nPgReal = 0, nPgIdeal = 0;
  int nMaxEdge = nodeEdgesMaxCount(pIndex);
  int nHdr = nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize;
  int iMetaBase = nodeEdgesMetadataOffset(pIndex);
  int nEdgeMeta = edgeMetadataSize(pIndex->nFormatVersion);
  int nSlotIdeal = pIndex->nEdgeVectorSize + nEdgeMeta;
  u32 nUnit = p->szPage - 4;
  int i, nSlot = 0, isHdr = 0;

  p->nFlush++;
  diskAnnEdgeNodeBump(pBlobSpot->nRowid);

  if( pBlobSpot->nRange==0 ){
    /* Narrowing off, or the range table overflowed: the whole block goes. */
    p->nWholeBlock++;
    p->nHdrTouch++;
    p->nPageReal += (pBlobSpot->nBufferSize + nUnit - 1)/nUnit;
    p->nPageIdeal += (pBlobSpot->nBufferSize + nUnit - 1)/nUnit;
    p->aSlotHist[DISKANN_ES_MAXHIST+1]++;
    return;
  }

  if( nMaxEdge>p->nSeenAlloc ){
    u8 *aNew = realloc(p->aSeen, (size_t)nMaxEdge);
    if( aNew==0 ) return;
    p->aSeen = aNew;
    p->nSeenAlloc = nMaxEdge;
  }
  memset(p->aSeen, 0, (size_t)nMaxEdge);

  for(i=0; i<pBlobSpot->nRange; i++){
    int iOff = (int)pBlobSpot->aRange[2*i];
    int nByte = (int)pBlobSpot->aRange[2*i+1];
    int iEnd = iOff + nByte;
    int j;

    nPgReal = diskAnnEsPgRange(aPgReal, nPgReal, nUnit, iOff, nByte);

    /* Header and the node's own vector. */
    if( iOff<nHdr ){
      isHdr = 1;
      nPgIdeal = diskAnnEsPgRange(aPgIdeal, nPgIdeal, nUnit, iOff,
                                  MIN(iEnd, nHdr) - iOff);
    }
    /* Edge vectors: [nHdr, iMetaBase). */
    for(j=MAX(iOff, nHdr); j<MIN(iEnd, iMetaBase); ){
      int iSlot = (j - nHdr) / pIndex->nEdgeVectorSize;
      if( iSlot>=0 && iSlot<nMaxEdge ) p->aSeen[iSlot] = 1;
      j = nHdr + (iSlot+1)*pIndex->nEdgeVectorSize;
    }
    /* Edge metadata: [iMetaBase, ...). */
    for(j=MAX(iOff, iMetaBase); j<iEnd; ){
      int iSlot = (j - iMetaBase) / nEdgeMeta;
      if( iSlot>=0 && iSlot<nMaxEdge ) p->aSeen[iSlot] = 1;
      j = iMetaBase + (iSlot+1)*nEdgeMeta;
    }
  }

  /* Under a slot-contiguous layout each touched slot is one run of
  ** nSlotIdeal bytes starting right after the header. */
  for(i=0; i<nMaxEdge; i++){
    if( p->aSeen[i]==0 ) continue;
    nSlot++;
    nPgIdeal = diskAnnEsPgRange(aPgIdeal, nPgIdeal, nUnit,
                                nHdr + i*nSlotIdeal, nSlotIdeal);
  }

  p->nSlotTotal += nSlot;
  p->aSlotHist[nSlot<=DISKANN_ES_MAXHIST ? nSlot : DISKANN_ES_MAXHIST]++;
  p->nPageReal += nPgReal;
  p->nPageIdeal += nPgIdeal;
  if( isHdr ) p->nHdrTouch++;
}

static void diskAnnEdgeReport(void){
  struct DiskAnnEdgeStat *p = &diskAnnEdgeStat;
  const char *zOut;
  u64 i, nNode = 0, nNodeFlush = 0;
  if( p->nFlush==0 ) return;

  fprintf(stderr,
    "diskann-edge: flushes=%llu  whole-block=%llu\n"
    "              edge slots/flush: mean %.2f\n"
    "              pages/flush: real %.2f  slot-contiguous %.2f  (%.2fx)\n"
    "              header or node vector touched: %llu (%.1f%%)\n",
    (unsigned long long)p->nFlush, (unsigned long long)p->nWholeBlock,
    (double)p->nSlotTotal/(double)p->nFlush,
    (double)p->nPageReal/(double)p->nFlush,
    (double)p->nPageIdeal/(double)p->nFlush,
    p->nPageIdeal ? (double)p->nPageReal/(double)p->nPageIdeal : 0.0,
    (unsigned long long)p->nHdrTouch, 100.0*p->nHdrTouch/(double)p->nFlush);

  fprintf(stderr, "              slots/flush hist:");
  for(i=0; i<=DISKANN_ES_MAXHIST; i++){
    if( p->aSlotHist[i]==0 ) continue;
    /* The top bucket is saturating, so mark it as "or more". */
    fprintf(stderr, " %llu%s:%llu", (unsigned long long)i,
            i==DISKANN_ES_MAXHIST ? "+" : "",
            (unsigned long long)p->aSlotHist[i]);
  }
  if( p->aSlotHist[DISKANN_ES_MAXHIST+1] ){
    fprintf(stderr, " whole:%llu",
            (unsigned long long)p->aSlotHist[DISKANN_ES_MAXHIST+1]);
  }
  fprintf(stderr, "\n");

  for(i=1; i<=p->mxRowid; i++){
    if( p->aNode && p->aNode[i] ){ nNode++; nNodeFlush += p->aNode[i]; }
  }
  fprintf(stderr,
    "              nodes written: %llu  mean flushes/node %.2f  skipped %llu\n",
    (unsigned long long)nNode,
    nNode ? (double)nNodeFlush/(double)nNode : 0.0,
    (unsigned long long)p->nNodeSkip);

  /* What a per-node operation log would cost and absorb.
  **
  ** The bytes are the irreducible content of one edge offer: which node is
  ** offering (8), which node is offered (8), and the distance between them
  ** (4).  Everything else a slot write puts on the device - the whole copy
  ** of the offered node's vector - is already in that node's own record, so
  ** a log does not have to carry it.  The vector is needed only at merge,
  ** where it is read from there.
  **
  ** Absorption is read off the gap histogram: with a window of W flushes,
  ** every revisit closer than W joins a pending set that is already open,
  ** and only the rest need a block write of their own. */
  if( p->nSeq>0 ){
    u64 nOffer = p->nSlotTotal;
    u64 nAbsorb = 0;                /* revisits inside the window */
    int m;
    fprintf(stderr,
      "              per-node log: offers=%llu  logical=%.2fMB (20B each)\n",
      (unsigned long long)nOffer, (double)nOffer*20.0/(1024*1024));
    fprintf(stderr, "              block writes by window:");
    for(m=1; m<=20; m++){
      u64 nWrite;
      /* Bucket m holds gaps in [2^(m-1), 2^m), so after folding it in,
      ** nAbsorb is every revisit closer than 2^m flushes. */
      nAbsorb += p->aGapHist[m];
      if( ((u64)1<<m) > p->nSeq ) break;
      nWrite = p->nFlush - nAbsorb;
      fprintf(stderr, "  <%llu:%llu(%.1fx)", (unsigned long long)1<<m,
              (unsigned long long)nWrite,
              nWrite ? (double)p->nFlush/(double)nWrite : 0.0);
    }
    fprintf(stderr, "\n              never revisited: %llu nodes\n",
            (unsigned long long)p->nFirst);
  }

  zOut = getenv("LIBSQL_DISKANN_EDGESTAT_OUT");
  if( zOut && p->aNode ){
    FILE *out = fopen(zOut, "w");
    if( out ){
      fprintf(out, "rowid,n_flush\n");
      for(i=1; i<=p->mxRowid; i++){
        if( p->aNode[i] ){
          fprintf(out, "%llu,%u\n", (unsigned long long)i, p->aNode[i]);
        }
      }
      fclose(out);
    }
  }
  fflush(stderr);
}

int blobSpotFlush(DiskAnnIndex* pIndex, BlobSpot *pBlobSpot) {
  int rc;
  if( !diskAnnNarrowStat.isInit ){
    diskAnnNarrowStat.isInit = 1;
    atexit(diskAnnNarrowReport);
  }
  if( diskAnnEdgeEnabled() ) diskAnnEdgeCount(pIndex, pBlobSpot);
  diskAnnNarrowStat.nFlush++;
  diskAnnNarrowStat.nWholeByte += (u64)pBlobSpot->nBufferSize;
  if( blobSpotNarrow() ){
    int i;
    for(i = 0; i < pBlobSpot->nRange; i++){
      int iOff = (int)pBlobSpot->aRange[2*i];
      int nByte = (int)pBlobSpot->aRange[2*i+1];
      diskAnnNarrowStat.nRange++;
      diskAnnNarrowStat.nByte += (u64)nByte;
      rc = sqlite3_blob_write(pBlobSpot->pBlob, pBlobSpot->pBuffer + iOff, nByte, iOff);
      if( rc != SQLITE_OK ){
        return rc;
      }
    }
  }else{
    diskAnnNarrowStat.nRange++;
    diskAnnNarrowStat.nByte += (u64)pBlobSpot->nBufferSize;
    rc = sqlite3_blob_write(pBlobSpot->pBlob, pBlobSpot->pBuffer, pBlobSpot->nBufferSize, 0);
    if( rc != SQLITE_OK ){
      return rc;
    }
  }
  pBlobSpot->nRange = 0;
  pIndex->nWrites++;
  return SQLITE_OK;
}

void blobSpotFree(BlobSpot *pBlobSpot) {
  if( pBlobSpot->pBlob != NULL ){
    sqlite3_blob_close(pBlobSpot->pBlob);
  }
  if( pBlobSpot->pBuffer != NULL ){
    sqlite3_free(pBlobSpot->pBuffer);
  }
  sqlite3_free(pBlobSpot);
}

/**************************************************************************
** Layout specific utilities
**************************************************************************/

int nodeMetadataSize(int nFormatVersion){
  if( nFormatVersion <= VECTOR_FORMAT_V2 ){
    return (sizeof(u64) + sizeof(u16));
  }else{
    return (sizeof(u64) + sizeof(u64));
  }
}

int edgeMetadataSize(int nFormatVersion){
  return (sizeof(u64) + sizeof(u64));
}

int nodeEdgeOverhead(int nFormatVersion, int nEdgeVectorSize){
  return nEdgeVectorSize + edgeMetadataSize(nFormatVersion);
}

int nodeOverhead(int nFormatVersion, int nNodeVectorSize){
  return nNodeVectorSize + nodeMetadataSize(nFormatVersion);
}

int nodeEdgesMaxCount(const DiskAnnIndex *pIndex){
  unsigned int nMaxEdges = (pIndex->nBlockSize - nodeOverhead(pIndex->nFormatVersion, pIndex->nNodeVectorSize)) / nodeEdgeOverhead(pIndex->nFormatVersion, pIndex->nEdgeVectorSize);
  assert( nMaxEdges > 0);
  return nMaxEdges;
}

int nodeEdgesMetadataOffset(const DiskAnnIndex *pIndex){
  unsigned int offset;
  unsigned int nMaxEdges = nodeEdgesMaxCount(pIndex);
  offset = nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize + nMaxEdges * pIndex->nEdgeVectorSize;
  assert( offset <= pIndex->nBlockSize );
  return offset;
}

void nodeBinInit(const DiskAnnIndex *pIndex, BlobSpot *pBlobSpot, u64 nRowid, Vector *pVector){
  assert( nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize <= pBlobSpot->nBufferSize );

  memset(pBlobSpot->pBuffer, 0, pBlobSpot->nBufferSize);
  writeLE64(pBlobSpot->pBuffer, nRowid);
  // neighbours count already zero after memset - no need to set it explicitly

  vectorSerializeToBlob(pVector, pBlobSpot->pBuffer + nodeMetadataSize(pIndex->nFormatVersion), pIndex->nNodeVectorSize);

  /* The memset above touched every byte, so a new node writes its whole
  ** block however narrow the other writers are. */
  blobSpotDirty(pBlobSpot, 0, pBlobSpot->nBufferSize);
}

void nodeBinVector(const DiskAnnIndex *pIndex, const BlobSpot *pBlobSpot, Vector *pVector) {
  assert( nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize <= pBlobSpot->nBufferSize );

  vectorInitStatic(pVector, pIndex->nNodeVectorType, pIndex->nVectorDims, pBlobSpot->pBuffer + nodeMetadataSize(pIndex->nFormatVersion));
}

u16 nodeBinEdges(const DiskAnnIndex *pIndex, const BlobSpot *pBlobSpot) {
  assert( nodeMetadataSize(pIndex->nFormatVersion) <= pBlobSpot->nBufferSize );

  return readLE16(pBlobSpot->pBuffer + sizeof(u64));
}

void nodeBinEdge(const DiskAnnIndex *pIndex, const BlobSpot *pBlobSpot, int iEdge, u64 *pRowid, float *pDistance, Vector *pVector) {
  u32 distance;
  int offset = nodeEdgesMetadataOffset(pIndex);

  if( pRowid != NULL ){
    assert( offset + (iEdge + 1) * edgeMetadataSize(pIndex->nFormatVersion) <= pBlobSpot->nBufferSize );
    *pRowid = readLE64(pBlobSpot->pBuffer + offset + iEdge * edgeMetadataSize(pIndex->nFormatVersion) + sizeof(u64));
  }
  if( pIndex->nFormatVersion != VECTOR_FORMAT_V1 && pDistance != NULL ){
    distance = readLE32(pBlobSpot->pBuffer + offset + iEdge * edgeMetadataSize(pIndex->nFormatVersion) + sizeof(u32));
    *pDistance = *((float*)&distance);
  }
  if( pVector != NULL ){
    assert( nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize + iEdge * pIndex->nEdgeVectorSize < offset );
    vectorInitStatic(
      pVector,
      pIndex->nEdgeVectorType,
      pIndex->nVectorDims,
      pBlobSpot->pBuffer + nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize + iEdge * pIndex->nEdgeVectorSize
    );
  }
}

int nodeBinEdgeFindIdx(const DiskAnnIndex *pIndex, const BlobSpot *pBlobSpot, u64 nRowid) {
  int i, nEdges = nodeBinEdges(pIndex, pBlobSpot);
  // todo: if edges will be sorted by identifiers we can use binary search here (although speed up will be visible only on pretty loaded nodes: >128 edges)
  for(i = 0; i < nEdges; i++){
    u64 edgeId;
    nodeBinEdge(pIndex, pBlobSpot, i, &edgeId, NULL, NULL);
    if( edgeId == nRowid ){
      return i;
    }
  }
  return -1;
}

void nodeBinPruneEdges(const DiskAnnIndex *pIndex, BlobSpot *pBlobSpot, int nPruned) {
  assert( 0 <= nPruned && nPruned <= nodeBinEdges(pIndex, pBlobSpot) );

  writeLE16(pBlobSpot->pBuffer + sizeof(u64), nPruned);
  blobSpotDirty(pBlobSpot, sizeof(u64), sizeof(u16));
}

// replace edge at position iReplace or add new one if iReplace == nEdges
void nodeBinReplaceEdge(const DiskAnnIndex *pIndex, BlobSpot *pBlobSpot, int iReplace, u64 nRowid, float distance, Vector *pVector) {
  int nMaxEdges = nodeEdgesMaxCount(pIndex);
  int nEdges = nodeBinEdges(pIndex, pBlobSpot);
  int edgeVectorOffset, edgeMetaOffset, itemsToMove;
  /* A replacement leaves the count alone; only an append changes it.  The
  ** count sits in the block header, which shares a page with the node's own
  ** vector - cold data that nothing here touches - so writing it when it did
  ** not change drags that page into every edge update. */
  int isAppend = (iReplace == nEdges);

  assert( 0 <= iReplace && iReplace < nMaxEdges );
  assert( 0 <= iReplace && iReplace <= nEdges );

  if( isAppend ){
    nEdges++;
  }

  edgeVectorOffset = nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize + iReplace * pIndex->nEdgeVectorSize;
  edgeMetaOffset = nodeEdgesMetadataOffset(pIndex) + iReplace * edgeMetadataSize(pIndex->nFormatVersion);

  assert( edgeVectorOffset + pIndex->nEdgeVectorSize <= pBlobSpot->nBufferSize );
  assert( edgeMetaOffset + edgeMetadataSize(pIndex->nFormatVersion) <= pBlobSpot->nBufferSize );

  vectorSerializeToBlob(pVector, pBlobSpot->pBuffer + edgeVectorOffset, pIndex->nEdgeVectorSize);
  writeLE32(pBlobSpot->pBuffer + edgeMetaOffset + sizeof(u32), *((u32*)&distance));
  writeLE64(pBlobSpot->pBuffer + edgeMetaOffset + sizeof(u64), nRowid);

  /* The vector and its metadata sit tens of kilobytes apart, so these land in
  ** different pages; the two metadata writes are adjacent and merge. */
  blobSpotDirty(pBlobSpot, edgeVectorOffset, pIndex->nEdgeVectorSize);
  blobSpotDirty(pBlobSpot, edgeMetaOffset + sizeof(u32), sizeof(u32));
  blobSpotDirty(pBlobSpot, edgeMetaOffset + sizeof(u64), sizeof(u64));

  if( isAppend ){
    writeLE16(pBlobSpot->pBuffer + sizeof(u64), nEdges);
    blobSpotDirty(pBlobSpot, sizeof(u64), sizeof(u16));
  }
}

// delete edge at position iDelete by swapping it with the last edge
void nodeBinDeleteEdge(const DiskAnnIndex *pIndex, BlobSpot *pBlobSpot, int iDelete) {
  int nEdges = nodeBinEdges(pIndex, pBlobSpot);
  int edgeVectorOffset, edgeMetaOffset, lastVectorOffset, lastMetaOffset;

  assert( 0 <= iDelete && iDelete < nEdges );

  edgeVectorOffset = nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize + iDelete * pIndex->nEdgeVectorSize;
  lastVectorOffset = nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize + (nEdges - 1) * pIndex->nEdgeVectorSize;
  edgeMetaOffset = nodeEdgesMetadataOffset(pIndex) + iDelete * edgeMetadataSize(pIndex->nFormatVersion);
  lastMetaOffset = nodeEdgesMetadataOffset(pIndex) + (nEdges - 1) * edgeMetadataSize(pIndex->nFormatVersion);

  assert( edgeVectorOffset + pIndex->nEdgeVectorSize <= pBlobSpot->nBufferSize );
  assert( lastVectorOffset + pIndex->nEdgeVectorSize <= pBlobSpot->nBufferSize );
  assert( edgeMetaOffset + edgeMetadataSize(pIndex->nFormatVersion) <= pBlobSpot->nBufferSize );
  assert( lastMetaOffset + edgeMetadataSize(pIndex->nFormatVersion) <= pBlobSpot->nBufferSize );

  if( edgeVectorOffset < lastVectorOffset ){
    memmove(pBlobSpot->pBuffer + edgeVectorOffset, pBlobSpot->pBuffer + lastVectorOffset, pIndex->nEdgeVectorSize);
    memmove(pBlobSpot->pBuffer + edgeMetaOffset, pBlobSpot->pBuffer + lastMetaOffset, edgeMetadataSize(pIndex->nFormatVersion));
    blobSpotDirty(pBlobSpot, edgeVectorOffset, pIndex->nEdgeVectorSize);
    blobSpotDirty(pBlobSpot, edgeMetaOffset, edgeMetadataSize(pIndex->nFormatVersion));
  }

  writeLE16(pBlobSpot->pBuffer + sizeof(u64), nEdges - 1);
  blobSpotDirty(pBlobSpot, sizeof(u64), sizeof(u16));
}

void nodeBinDebug(const DiskAnnIndex *pIndex, const BlobSpot *pBlobSpot) {
#if defined(SQLITE_DEBUG) && defined(SQLITE_VECTOR_TRACE)
  int nEdges, nMaxEdges, i;
  u64 nRowid;
  float distance = 0;
  Vector vector;

  nEdges = nodeBinEdges(pIndex, pBlobSpot);
  nMaxEdges = nodeEdgesMaxCount(pIndex);
  nodeBinVector(pIndex, pBlobSpot, &vector);

  DiskAnnTrace(("debug blob content for root=%lld (buffer size=%d)\n", pBlobSpot->nRowid, pBlobSpot->nBufferSize));
  DiskAnnTrace(("  nEdges=%d, nMaxEdges=%d, vector=", nEdges, nMaxEdges));
  vectorDump(&vector);
  for(i = 0; i < nEdges; i++){
    nodeBinEdge(pIndex, pBlobSpot, i, &nRowid, &distance, &vector);
    DiskAnnTrace(("  to=%lld, distance=%f, vector=", nRowid, distance));
    vectorDump(&vector);
  }
#endif
}

/*******************************************************************************
** DiskANN shadow index operations (some of them exposed as DiskANN internal API)
********************************************************************************/

int diskAnnCreateIndex(
  sqlite3 *db,
  const char *zDbSName,
  const char *zIdxName,
  const VectorIdxKey *pKey,
  VectorIdxParams *pParams,
  const char **pzErrMsg
){
  int rc;
  int type, dims, metric, neighbours;
  u64 maxNeighborsParam, blockSizeBytes;
  char *zSql;
  const char *zRowidColumnName;
  char columnSqlDefs[VECTOR_INDEX_SQL_RENDER_LIMIT]; // definition of columns (e.g. index_key INTEGER BINARY, index_key1 TEXT, ...)
  char columnSqlNames[VECTOR_INDEX_SQL_RENDER_LIMIT]; // just column names (e.g. index_key, index_key1, index_key2, ...)
  if( vectorIdxKeyDefsRender(pKey, "index_key", columnSqlDefs, sizeof(columnSqlDefs)) != 0 ){
    return SQLITE_ERROR;
  }
  if( vectorIdxKeyNamesRender(pKey->nKeyColumns, "index_key", columnSqlNames, sizeof(columnSqlNames)) != 0 ){
    return SQLITE_ERROR;
  }
  if( vectorIdxParamsPutU64(pParams, VECTOR_INDEX_TYPE_PARAM_ID, VECTOR_INDEX_TYPE_DISKANN) != 0 ){
    return SQLITE_ERROR;
  }
  type = vectorIdxParamsGetU64(pParams, VECTOR_TYPE_PARAM_ID);
  if( type == 0 ){
    return SQLITE_ERROR;
  }
  dims = vectorIdxParamsGetU64(pParams, VECTOR_DIM_PARAM_ID);
  if( dims == 0 ){
    return SQLITE_ERROR;
  }
  assert( 0 < dims && dims <= MAX_VECTOR_SZ );

  metric = vectorIdxParamsGetU64(pParams, VECTOR_METRIC_TYPE_PARAM_ID);
  if( metric == 0 ){
    metric = VECTOR_METRIC_TYPE_COS;
    if( vectorIdxParamsPutU64(pParams, VECTOR_METRIC_TYPE_PARAM_ID, metric) != 0 ){
      return SQLITE_ERROR;
    }
  }
  neighbours = vectorIdxParamsGetU64(pParams, VECTOR_COMPRESS_NEIGHBORS_PARAM_ID);
  if( neighbours == VECTOR_TYPE_FLOAT1BIT && metric != VECTOR_METRIC_TYPE_COS ){
    *pzErrMsg = "1-bit compression available only for cosine metric";
    return SQLITE_ERROR;
  }
  if( neighbours == 0 ){
    neighbours = type;
  }

  maxNeighborsParam = vectorIdxParamsGetU64(pParams, VECTOR_MAX_NEIGHBORS_PARAM_ID);
  if( maxNeighborsParam == 0 ){
    // 3 D**(1/2) gives good recall values (90%+)
    // we also want to keep disk overhead at moderate level - 50x of the disk size increase is the current upper bound
    maxNeighborsParam = MIN(3 * ((int)(sqrt(dims)) + 1), (50 * nodeOverhead(VECTOR_FORMAT_DEFAULT, vectorDataSize(type, dims))) / nodeEdgeOverhead(VECTOR_FORMAT_DEFAULT, vectorDataSize(neighbours, dims)) + 1);
  }
  blockSizeBytes = nodeOverhead(VECTOR_FORMAT_DEFAULT, vectorDataSize(type, dims)) + maxNeighborsParam * (u64)nodeEdgeOverhead(VECTOR_FORMAT_DEFAULT, vectorDataSize(neighbours, dims));
  if( blockSizeBytes > DISKANN_MAX_BLOCK_SZ ){
    return SQLITE_ERROR;
  }
  if( vectorIdxParamsPutU64(pParams, VECTOR_BLOCK_SIZE_PARAM_ID, MAX(256, blockSizeBytes))  != 0 ){
    return SQLITE_ERROR;
  }

  if( vectorIdxParamsGetF64(pParams, VECTOR_PRUNING_ALPHA_PARAM_ID) == 0 ){
    if( vectorIdxParamsPutF64(pParams, VECTOR_PRUNING_ALPHA_PARAM_ID, VECTOR_PRUNING_ALPHA_DEFAULT) != 0 ){
      return SQLITE_ERROR;
    }
  }
  if( vectorIdxParamsGetU64(pParams, VECTOR_INSERT_L_PARAM_ID) == 0 ){
    if( vectorIdxParamsPutU64(pParams, VECTOR_INSERT_L_PARAM_ID, VECTOR_INSERT_L_DEFAULT) != 0 ){
      return SQLITE_ERROR;
    }
  }
  if( vectorIdxParamsGetU64(pParams, VECTOR_SEARCH_L_PARAM_ID) == 0 ){
    if( vectorIdxParamsPutU64(pParams, VECTOR_SEARCH_L_PARAM_ID, VECTOR_SEARCH_L_DEFAULT) != 0 ){
      return SQLITE_ERROR;
    }
  }
  // we want to preserve rowid - so it must be explicit in the schema
  // also, we don't want to store redundant set of fields - so the strategy is like that:
  // 1. If we have single PK with INTEGER affinity and BINARY collation we only need single PK of same type
  // 2. In other case we need rowid PK and unique index over other fields
  if( vectorIdxKeyRowidLike(pKey) ){
    zSql = sqlite3MPrintf(
        db,
        "CREATE TABLE IF NOT EXISTS \"%w\".%s_shadow (%s, data BLOB, PRIMARY KEY (%s))",
        zDbSName,
        zIdxName,
        columnSqlDefs,
        columnSqlNames
        );
    zRowidColumnName = "index_key";
  }else{
    zSql = sqlite3MPrintf(
        db,
        "CREATE TABLE IF NOT EXISTS \"%w\".%s_shadow (rowid INTEGER PRIMARY KEY, %s, data BLOB, UNIQUE (%s))",
        zDbSName,
        zIdxName,
        columnSqlDefs,
        columnSqlNames
        );
    zRowidColumnName = "rowid";
  }
  rc = sqlite3_exec(db, zSql, 0, 0, 0);
  sqlite3DbFree(db, zSql);
  if( rc != SQLITE_OK ){
    return rc;
  }
  /*
   * vector blobs are usually pretty huge (more than a page size, for example, node block for 1024d f32 embeddings with 1bit compression will occupy ~20KB)
   * in this case, main table B-Tree takes on redundant shape where all leaf nodes has only 1 cell
   *
   * as we have a query which selects random row using OFFSET/LIMIT trick - we will need to read all these leaf nodes pages just to skip them
   * so, in order to remove this overhead for random row selection - we creating an index with just single column used
   * in this case B-Tree leafs will be full of rowids and the overhead for page reads will be very small
  */
  zSql = sqlite3MPrintf(
      db,
      "CREATE INDEX IF NOT EXISTS \"%w\".%s_shadow_idx ON %s_shadow (%s)",
      zDbSName,
      zIdxName,
      zIdxName,
      zRowidColumnName
  );
  rc = sqlite3_exec(db, zSql, 0, 0, 0);
  sqlite3DbFree(db, zSql);
  return rc;
}

int diskAnnClearIndex(sqlite3 *db, const char *zDbSName, const char *zIdxName) {
  char *zSql = sqlite3MPrintf(db, "DELETE FROM \"%w\".%s_shadow", zDbSName, zIdxName);
  int rc = sqlite3_exec(db, zSql, 0, 0, 0);
  sqlite3DbFree(db, zSql);
  return rc;
}

int diskAnnDropIndex(sqlite3 *db, const char *zDbSName, const char *zIdxName){
  char *zSql = sqlite3MPrintf(db, "DROP TABLE \"%w\".%s_shadow", zDbSName, zIdxName);
  int rc = sqlite3_exec(db, zSql, 0, 0, 0);
  sqlite3DbFree(db, zSql);
  return rc;
}

/*
 * Select random row from the shadow table and set its rowid to pRowid
 * returns SQLITE_DONE if no row found (this will be used to determine case when table is empty)
 * TODO: we need to make this selection procedure faster - now it works in linear time
*/
static int diskAnnSelectRandomShadowRow(const DiskAnnIndex *pIndex, u64 *pRowid){
  int rc;
  sqlite3_stmt *pStmt = NULL;
  char *zSql = NULL;

  zSql = sqlite3MPrintf(
    pIndex->db,
    "SELECT rowid FROM \"%w\".%s LIMIT 1 OFFSET ABS(RANDOM()) %% MAX((SELECT COUNT(*) FROM \"%w\".%s), 1)",
    pIndex->zDbSName, pIndex->zShadow, pIndex->zDbSName, pIndex->zShadow
  );
  if( zSql == NULL ){
    rc = SQLITE_NOMEM_BKPT;
    goto out;
  }
  rc = sqlite3_prepare_v2(pIndex->db, zSql, -1, &pStmt, 0);
  if( rc != SQLITE_OK ){
    goto out;
  }
  rc = sqlite3_step(pStmt);
  if( rc != SQLITE_ROW ){
    goto out;
  }

  assert( sqlite3_column_type(pStmt, 0) == SQLITE_INTEGER );
  *pRowid = sqlite3_column_int64(pStmt, 0);

  // check that we has only single row matching the criteria (otherwise - this is a bug)
  assert( sqlite3_step(pStmt) == SQLITE_DONE );
  rc = SQLITE_OK;
out:
  if( pStmt != NULL ){
    sqlite3_finalize(pStmt);
  }
  if( zSql != NULL ){
    sqlite3DbFree(pIndex->db, zSql);
  }
  return rc;
}

/*
 * Find row by keys from pInRow and set its rowid to pRowid
 * returns SQLITE_DONE if no row found (this will be used to determine case when table is empty)
*/
static int diskAnnGetShadowRowid(const DiskAnnIndex *pIndex, const VectorInRow *pInRow, u64 *pRowid) {
  int rc, i;
  sqlite3_stmt *pStmt = NULL;
  char *zSql = NULL;

  char columnSqlNames[VECTOR_INDEX_SQL_RENDER_LIMIT]; // just column names (e.g. index_key, index_key1, index_key2, ...)
  char columnSqlPlaceholders[VECTOR_INDEX_SQL_RENDER_LIMIT]; // just placeholders (e.g. ?,?,?, ...)
  if( vectorIdxKeyNamesRender(pInRow->nKeys, "index_key", columnSqlNames, sizeof(columnSqlNames)) != 0 ){
    rc = SQLITE_ERROR;
    goto out;
  }
  if( vectorInRowPlaceholderRender(pInRow, columnSqlPlaceholders, sizeof(columnSqlPlaceholders)) != 0 ){
    rc = SQLITE_ERROR;
    goto out;
  }
  zSql = sqlite3MPrintf(
      pIndex->db,
      "SELECT rowid FROM \"%w\".%s WHERE (%s) = (%s)",
      pIndex->zDbSName, pIndex->zShadow, columnSqlNames, columnSqlPlaceholders
  );
  if( zSql == NULL ){
    rc = SQLITE_NOMEM;
    goto out;
  }
  rc = sqlite3_prepare_v2(pIndex->db, zSql, -1, &pStmt, 0);
  if( rc != SQLITE_OK ){
    goto out;
  }
  for(i = 0; i < pInRow->nKeys; i++){
    rc = sqlite3_bind_value(pStmt, i + 1, vectorInRowKey(pInRow, i));
    if( rc != SQLITE_OK ){
      goto out;
    }
  }
  rc = sqlite3_step(pStmt);
  if( rc != SQLITE_ROW ){
    goto out;
  }

  assert( sqlite3_column_type(pStmt, 0) == SQLITE_INTEGER );
  *pRowid = sqlite3_column_int64(pStmt, 0);

  // check that we has only single row matching the criteria (otherwise - this is a bug)
  assert( sqlite3_step(pStmt) == SQLITE_DONE );
  rc = SQLITE_OK;
out:
  if( pStmt != NULL ){
    sqlite3_finalize(pStmt);
  }
  if( zSql != NULL ){
    sqlite3DbFree(pIndex->db, zSql);
  }
  return rc;
}

/*
 * Find row keys by rowid and put them in right into pRows structure
*/
static int diskAnnGetShadowRowKeys(const DiskAnnIndex *pIndex, u64 nRowid, const VectorIdxKey *pKey, VectorOutRows *pRows, int iRow) {
  int rc, i;
  sqlite3_stmt *pStmt = NULL;
  char *zSql = NULL;

  char columnSqlNames[VECTOR_INDEX_SQL_RENDER_LIMIT]; // just column names (e.g. index_key, index_key1, index_key2, ...)
  if( vectorIdxKeyNamesRender(pKey->nKeyColumns, "index_key", columnSqlNames, sizeof(columnSqlNames)) != 0 ){
    rc = SQLITE_ERROR;
    goto out;
  }
  zSql = sqlite3MPrintf(
      pIndex->db,
      "SELECT %s FROM \"%w\".%s WHERE rowid = ?",
      columnSqlNames, pIndex->zDbSName, pIndex->zShadow
  );
  if( zSql == NULL ){
    rc = SQLITE_NOMEM;
    goto out;
  }
  rc = sqlite3_prepare_v2(pIndex->db, zSql, -1, &pStmt, 0);
  if( rc != SQLITE_OK ){
    goto out;
  }
  rc = sqlite3_bind_int64(pStmt, 1, nRowid);
  if( rc != SQLITE_OK ){
    goto out;
  }
  rc = sqlite3_step(pStmt);
  if( rc != SQLITE_ROW ){
    goto out;
  }
  for(i = 0; i < pRows->nCols; i++){
    rc = vectorOutRowsPut(pRows, iRow, i, NULL, sqlite3_column_value(pStmt, i));
    if( rc != SQLITE_OK ){
      goto out;
    }
  }

  // check that we has only single row matching the criteria (otherwise - this is a bug)
  assert( sqlite3_step(pStmt) == SQLITE_DONE );
  rc = SQLITE_OK;
out:
  if( pStmt != NULL ){
    sqlite3_finalize(pStmt);
  }
  if( zSql != NULL ){
    sqlite3DbFree(pIndex->db, zSql);
  }
  return rc;
}

/*
 * Insert new empty row to the shadow table and set new rowid to the pRowid (data will be zeroe-filled blob of size pIndex->nBlockSize)
*/
static int diskAnnInsertShadowRow(const DiskAnnIndex *pIndex, const VectorInRow *pVectorInRow, u64 *pRowid){
  int rc, i;
  sqlite3_stmt *pStmt = NULL;
  char *zSql = NULL;

  char columnSqlPlaceholders[VECTOR_INDEX_SQL_RENDER_LIMIT]; // just placeholders (e.g. ?,?,?, ...)
  char columnSqlNames[VECTOR_INDEX_SQL_RENDER_LIMIT]; // just column names (e.g. index_key, index_key1, index_key2, ...)
  if( vectorInRowPlaceholderRender(pVectorInRow, columnSqlPlaceholders, sizeof(columnSqlPlaceholders)) != 0 ){
    rc = SQLITE_ERROR;
    goto out;
  }
  if( vectorIdxKeyNamesRender(pVectorInRow->nKeys, "index_key", columnSqlNames, sizeof(columnSqlNames)) != 0 ){
    return SQLITE_ERROR;
  }
  zSql = sqlite3MPrintf(
      pIndex->db,
      "INSERT INTO \"%w\".%s(%s, data) VALUES (%s, ?) RETURNING rowid",
      pIndex->zDbSName, pIndex->zShadow, columnSqlNames, columnSqlPlaceholders
  );
  if( zSql == NULL ){
    rc = SQLITE_NOMEM_BKPT;
    goto out;
  }
  rc = sqlite3_prepare_v2(pIndex->db, zSql, -1, &pStmt, 0);
  if( rc != SQLITE_OK ){
    goto out;
  }
  for(i = 0; i < pVectorInRow->nKeys; i++){
    rc = sqlite3_bind_value(pStmt, i + 1, vectorInRowKey(pVectorInRow, i));
    if( rc != SQLITE_OK ){
      goto out;
    }
  }
  rc = sqlite3_bind_zeroblob(pStmt, pVectorInRow->nKeys + 1, pIndex->nBlockSize);
  if( rc != SQLITE_OK ){
    goto out;
  }
  rc = sqlite3_step(pStmt);
  if( rc != SQLITE_ROW ){
    rc = SQLITE_ERROR;
    goto out;
  }

  assert( sqlite3_column_type(pStmt, 0) == SQLITE_INTEGER );
  *pRowid = sqlite3_column_int64(pStmt, 0);

  // check that we has only single row matching the criteria (otherwise - this is a bug)
  assert( sqlite3_step(pStmt) == SQLITE_DONE );
  rc = SQLITE_OK;
out:
  if( pStmt != NULL ){
    sqlite3_finalize(pStmt);
  }
  if( zSql != NULL ){
    sqlite3DbFree(pIndex->db, zSql);
  }
  return rc;
}

/*
 * Delete row from the shadow table
*/
static int diskAnnDeleteShadowRow(const DiskAnnIndex *pIndex, i64 nRowid){
  int rc;
  sqlite3_stmt *pStmt = NULL;
  char *zSql = sqlite3MPrintf(
      pIndex->db,
      "DELETE FROM \"%w\".%s WHERE rowid = ?",
      pIndex->zDbSName, pIndex->zShadow
  );
  if( zSql == NULL ){
    rc = SQLITE_NOMEM_BKPT;
    goto out;
  }
  rc = sqlite3_prepare_v2(pIndex->db, zSql, -1, &pStmt, 0);
  if( rc != SQLITE_OK ){
    goto out;
  }
  rc = sqlite3_bind_int64(pStmt, 1, nRowid);
  if( rc != SQLITE_OK ){
    goto out;
  }
  rc = sqlite3_step(pStmt);
  if( rc != SQLITE_DONE ){
    goto out;
  }
  rc = SQLITE_OK;
out:
  if( pStmt != NULL ){
    sqlite3_finalize(pStmt);
  }
  if( zSql != NULL ){
    sqlite3DbFree(pIndex->db, zSql);
  }
  return rc;
}

/**************************************************************************
** Generic utilities
**************************************************************************/

int initVectorPair(int nodeType, int edgeType, int dims, VectorPair *pPair){
  pPair->nodeType = nodeType;
  pPair->edgeType = edgeType;
  pPair->pNode = NULL;
  pPair->pEdge = NULL;
  if( pPair->nodeType == pPair->edgeType ){
    return 0;
  }
  pPair->pEdge = vectorAlloc(edgeType, dims);
  if( pPair->pEdge == NULL ){
    return SQLITE_NOMEM_BKPT;
  }
  return 0;
}

void loadVectorPair(VectorPair *pPair, const Vector *pVector){
  pPair->pNode = (Vector*)pVector;
  if( pPair->edgeType != pPair->nodeType ){
    vectorConvert(pPair->pNode, pPair->pEdge);
  }else{
    pPair->pEdge = pPair->pNode;
  }
}

void deinitVectorPair(VectorPair *pPair) {
  if( pPair->pEdge != NULL && pPair->pNode != pPair->pEdge ){
    vectorFree(pPair->pEdge);
  }
}

int distanceBufferInsertIdx(const float *aDistances, int nSize, int nMaxSize, float distance){
  int i;
#ifdef SQLITE_DEBUG
  for(i = 0; i < nSize - 1; i++){
    assert(aDistances[i] <= aDistances[i + 1]);
  }
#endif
  for(i = 0; i < nSize; i++){
    if( distance < aDistances[i] ){
      return i;
    }
  }
  return nSize < nMaxSize ? nSize : -1;
}

/*
** Like distanceBufferInsertIdx() above, but for the buffer of top candidates,
** where each slot also has an associated node (and therefore a rowid).
**
** When two candidates are exactly the same distance from the query vector the
** plain distance comparison leaves their relative order up to the search/visit
** order. That order depends on float-rounding of the distance computation,
** which in turn varies with compiler/build flags, so equidistant results would
** come back in a different order from one build to another. Breaking such ties
** by rowid (ascending) makes the ordering of equidistant results deterministic
** and reproducible regardless of how the search happened to reach them.
*/
static int topCandidateInsertIdx(
  const float *aDistances,
  DiskAnnNode *const *aCandidates,
  int nSize,
  int nMaxSize,
  float distance,
  u64 nRowid
){
  int i;
  for(i = 0; i < nSize; i++){
    if( distance < aDistances[i] ){
      return i;
    }
    if( distance == aDistances[i] && nRowid < aCandidates[i]->nRowid ){
      return i;
    }
  }
  return nSize < nMaxSize ? nSize : -1;
}

void bufferInsert(u8 *aBuffer, int nSize, int nMaxSize, int iInsert, int nItemSize, const u8 *pItem, u8 *pLast) {
  int itemsToMove;

  assert( nMaxSize > 0 && nItemSize > 0 );
  assert( nSize <= nMaxSize );
  assert( 0 <= iInsert && iInsert <= nSize && iInsert < nMaxSize );

  if( nSize == nMaxSize ){
    if( pLast != NULL ){
      memcpy(pLast, aBuffer + (nSize - 1) * nItemSize, nItemSize);
    }
    nSize--;
  }
  itemsToMove = nSize - iInsert;
  memmove(aBuffer + (iInsert + 1) * nItemSize, aBuffer + iInsert * nItemSize, itemsToMove * nItemSize);
  memcpy(aBuffer + iInsert * nItemSize, pItem, nItemSize);
}

void bufferDelete(u8 *aBuffer, int nSize, int iDelete, int nItemSize) {
  int itemsToMove;

  assert( nItemSize > 0 );
  assert( 0 <= iDelete && iDelete < nSize );

  itemsToMove = nSize - iDelete - 1;
  memmove(aBuffer + iDelete * nItemSize, aBuffer + (iDelete + 1) * nItemSize, itemsToMove * nItemSize);
}

/**************************************************************************
** DiskANN internals
**************************************************************************/

static float diskAnnVectorDistance(const DiskAnnIndex *pIndex, const Vector *pVec1, const Vector *pVec2){
  switch( pIndex->nDistanceFunc ){
    case VECTOR_METRIC_TYPE_COS:
      return vectorDistanceCos(pVec1, pVec2);
    case VECTOR_METRIC_TYPE_L2:
      return vectorDistanceL2(pVec1, pVec2);
    default:
      assert(0);
    break;
  }
  return 0.0;
}

static DiskAnnNode *diskAnnNodeAlloc(const DiskAnnIndex *pIndex, u64 nRowid){
  DiskAnnNode *pNode = sqlite3_malloc(sizeof(DiskAnnNode));
  if( pNode == NULL ){
    return NULL;
  }
  pNode->nRowid = nRowid;
  pNode->visited = 0;
  pNode->pNext = NULL;
  pNode->pBlobSpot = NULL;
  return pNode;
}

static void diskAnnNodeFree(DiskAnnNode *pNode){
  if( pNode->pBlobSpot != NULL ){
    blobSpotFree(pNode->pBlobSpot);
  }
  sqlite3_free(pNode);
}

static int diskAnnSearchCtxInit(const DiskAnnIndex *pIndex, DiskAnnSearchCtx *pCtx, const Vector* pQuery, int maxCandidates, int topCandidates, int blobMode){
  if( initVectorPair(pIndex->nNodeVectorType, pIndex->nEdgeVectorType, pIndex->nVectorDims, &pCtx->query) != 0 ){
    return SQLITE_NOMEM_BKPT;
  }
  loadVectorPair(&pCtx->query, pQuery);

  pCtx->aDistances = sqlite3_malloc(maxCandidates * sizeof(double));
  pCtx->aCandidates = sqlite3_malloc(maxCandidates * sizeof(DiskAnnNode*));
  pCtx->nCandidates = 0;
  pCtx->maxCandidates = maxCandidates;
  pCtx->aTopDistances = sqlite3_malloc(topCandidates * sizeof(double));
  pCtx->aTopCandidates = sqlite3_malloc(topCandidates * sizeof(DiskAnnNode*));
  pCtx->nTopCandidates = 0;
  pCtx->maxTopCandidates = topCandidates;
  pCtx->visitedList = NULL;
  pCtx->nUnvisited = 0;
  pCtx->blobMode = blobMode;

  if( pCtx->aDistances != NULL && pCtx->aCandidates != NULL && pCtx->aTopDistances != NULL && pCtx->aTopCandidates != NULL ){
    return SQLITE_OK;
  }
  if( pCtx->aDistances != NULL ){
    sqlite3_free(pCtx->aDistances);
  }
  if( pCtx->aCandidates != NULL ){
    sqlite3_free(pCtx->aCandidates);
  }
  if( pCtx->aTopDistances != NULL ){
    sqlite3_free(pCtx->aTopDistances);
  }
  if( pCtx->aTopCandidates != NULL ){
    sqlite3_free(pCtx->aTopCandidates);
  }
  deinitVectorPair(&pCtx->query);
  return SQLITE_NOMEM_BKPT;
}

static void diskAnnSearchCtxDeinit(DiskAnnSearchCtx *pCtx){
  int i;
  DiskAnnNode *pNode, *pNext;

  // usually, aCandidates array should contain only visited candidates (and they are duplicated in the visited list - so will be managed by code below)
  // but in case of early return from error there can be unvisited candidates in the aCandidates array
  for(i = 0; i < pCtx->nCandidates; i++){
    if( !pCtx->aCandidates[i]->visited ){
      diskAnnNodeFree(pCtx->aCandidates[i]);
    }
  }

  pNode = pCtx->visitedList;
  while( pNode != NULL ){
    pNext = pNode->pNext;
    diskAnnNodeFree(pNode);
    pNode = pNext;
  }
  sqlite3_free(pCtx->aCandidates);
  sqlite3_free(pCtx->aDistances);
  sqlite3_free(pCtx->aTopCandidates);
  sqlite3_free(pCtx->aTopDistances);
  deinitVectorPair(&pCtx->query);
}

// check if we visited this node earlier
// todo: we better to replace this linear check with something more efficient
static int diskAnnSearchCtxIsVisited(const DiskAnnSearchCtx *pCtx, u64 nRowid){
  DiskAnnNode *pNode;
  for(pNode = pCtx->visitedList; pNode != NULL; pNode = pNode->pNext){
    if( pNode->nRowid == nRowid ){
      return 1;
    }
  }
  return 0;
}

// check if we already have candidate in the queue
// todo: we better to replace this linear check with something more efficient
static int diskAnnSearchCtxHasCandidate(const DiskAnnSearchCtx *pCtx, u64 nRowid){
  int i;
  for(i = 0; i < pCtx->nCandidates; i++){
    if( pCtx->aCandidates[i]->nRowid == nRowid ){
      return 1;
    }
  }
  return 0;
}

// return position of new candition or -1 if we should not add it to the quee
static int diskAnnSearchCtxShouldAddCandidate(const DiskAnnIndex *pIndex, const DiskAnnSearchCtx *pCtx, float candidateDist){
  int i;
  // Find the index of the candidate that is further away from the query
  // vector than the one we're inserting.
  for(i = 0; i < pCtx->nCandidates; i++){
    float distCandidate = pCtx->aDistances[i];
    if( candidateDist < distCandidate ){
      return i;
    }
  }
  return pCtx->nCandidates < pCtx->maxCandidates ? pCtx->nCandidates : -1;
}

// mark node as visited and put it in the head of visitedList
static void diskAnnSearchCtxMarkVisited(DiskAnnSearchCtx *pCtx, DiskAnnNode *pNode, float distance){
  int iInsert;

  assert( pCtx->nUnvisited > 0 );
  assert( pNode->visited == 0 );

  pNode->visited = 1;
  pCtx->nUnvisited--;

  pNode->pNext = pCtx->visitedList;
  pCtx->visitedList = pNode;

  iInsert = topCandidateInsertIdx(pCtx->aTopDistances, pCtx->aTopCandidates, pCtx->nTopCandidates, pCtx->maxTopCandidates, distance, pNode->nRowid);
  if( iInsert < 0 ){
    return;
  }
  bufferInsert((u8*)pCtx->aTopCandidates, pCtx->nTopCandidates, pCtx->maxTopCandidates, iInsert, sizeof(DiskAnnNode*), (u8*)&pNode, NULL);
  bufferInsert((u8*)pCtx->aTopDistances, pCtx->nTopCandidates, pCtx->maxTopCandidates, iInsert, sizeof(float), (u8*)&distance, NULL);
  pCtx->nTopCandidates = MIN(pCtx->nTopCandidates + 1, pCtx->maxTopCandidates);
}

static int diskAnnSearchCtxHasUnvisited(const DiskAnnSearchCtx *pCtx){
  return pCtx->nUnvisited > 0;
}

static void diskAnnSearchCtxGetCandidate(DiskAnnSearchCtx *pCtx, int i, DiskAnnNode **ppNode, float *pDistance){
  assert( 0 <= i && i < pCtx->nCandidates );
  *ppNode = pCtx->aCandidates[i];
  *pDistance = pCtx->aDistances[i];
}

static void diskAnnSearchCtxDeleteCandidate(DiskAnnSearchCtx *pCtx, int iDelete){
  int i;
  assert( pCtx->nUnvisited > 0 );
  assert( !pCtx->aCandidates[iDelete]->visited );
  assert( pCtx->aCandidates[iDelete]->pBlobSpot == NULL );

  diskAnnNodeFree(pCtx->aCandidates[iDelete]);
  bufferDelete((u8*)pCtx->aCandidates, pCtx->nCandidates, iDelete, sizeof(DiskAnnNode*));
  bufferDelete((u8*)pCtx->aDistances, pCtx->nCandidates, iDelete, sizeof(float));

  pCtx->nCandidates--;
  pCtx->nUnvisited--;
}

static void diskAnnSearchCtxInsertCandidate(DiskAnnSearchCtx *pCtx, int iInsert, DiskAnnNode* pCandidate, float distance){
  DiskAnnNode *pLast = NULL;
  bufferInsert((u8*)pCtx->aCandidates, pCtx->nCandidates, pCtx->maxCandidates, iInsert, sizeof(DiskAnnNode*), (u8*)&pCandidate, (u8*)&pLast);
  bufferInsert((u8*)pCtx->aDistances, pCtx->nCandidates, pCtx->maxCandidates, iInsert, sizeof(float), (u8*)&distance, NULL);
  pCtx->nCandidates = MIN(pCtx->nCandidates + 1, pCtx->maxCandidates);
  if( pLast != NULL && !pLast->visited ){
    // since pLast is not visited it should have uninitialized pBlobSpot - so it's safe to completely free the node
    assert( pLast->pBlobSpot == NULL );
    pCtx->nUnvisited--;
    diskAnnNodeFree(pLast);
  }
  pCtx->nUnvisited++;
}

// find closest candidate
// we can return early as aCandidate array is sorted by the distance from the query
static int diskAnnSearchCtxFindClosestCandidateIdx(const DiskAnnSearchCtx *pCtx){
  int i;
#ifdef SQLITE_DEBUG
  for(i = 0; i < pCtx->nCandidates - 1; i++){
    assert(pCtx->aDistances[i] <= pCtx->aDistances[i + 1]);
  }
#endif
  for(i = 0; i < pCtx->nCandidates; i++){
    DiskAnnNode *pCandidate = pCtx->aCandidates[i];
    if( pCandidate->visited ){
      continue;
    }
    return i;
  }
  return -1;
}

/**************************************************************************
** DiskANN core
**************************************************************************/

// return position for new edge(C) which will replace previous edge on that position or -1 if we should ignore it
// we also check that no current edge(B) will "prune" new vertex: i.e. dist(B, C) >= (means worse than) alpha * dist(node, C) for all current edges
// if any edge(B) will "prune" new edge(C) we will ignore it (return -1)
static int diskAnnReplaceEdgeIdx(
  const DiskAnnIndex *pIndex,
  BlobSpot *pNodeBlob,
  u64 newRowid,
  VectorPair *pNewVector,
  VectorPair *pPlaceholder,
  float *pNodeToNew
) {
  int i, nEdges, nMaxEdges, iReplace = -1;
  Vector nodeVector, edgeVector;
  float nodeToNew, nodeToReplace;

  nEdges = nodeBinEdges(pIndex, pNodeBlob);
  nMaxEdges = nodeEdgesMaxCount(pIndex);
  nodeBinVector(pIndex, pNodeBlob, &nodeVector);
  loadVectorPair(pPlaceholder, &nodeVector);

  // we need to evaluate potentially approximate distance here in order to correctly compare it with edge distances
  nodeToNew = diskAnnVectorDistance(pIndex, pPlaceholder->pEdge, pNewVector->pEdge);
  *pNodeToNew = nodeToNew;

  for(i = nEdges - 1; i >= 0; i--){
    u64 edgeRowid;
    float edgeToNew, nodeToEdge;

    nodeBinEdge(pIndex, pNodeBlob, i, &edgeRowid, &nodeToEdge, &edgeVector);
    if( edgeRowid == newRowid ){
      // deletes can leave "zombie" edges in the graph and we must override them and not store duplicate edges in the node
      return i;
    }

    if( pIndex->nFormatVersion == VECTOR_FORMAT_V1 ){
      nodeToEdge = diskAnnVectorDistance(pIndex, pPlaceholder->pEdge, &edgeVector);
    }

    edgeToNew = diskAnnVectorDistance(pIndex, &edgeVector, pNewVector->pEdge);
    if( nodeToNew > pIndex->pruningAlpha * edgeToNew ){
      return -1;
    }
    if( nodeToNew < nodeToEdge && (iReplace == -1 || nodeToReplace < nodeToEdge) ){
      nodeToReplace = nodeToEdge;
      iReplace = i;
    }
  }
  if( nEdges < nMaxEdges ){
    return nEdges;
  }
  return iReplace;
}

// prune edges after we inserted new edge at position iInserted
// we only need to check for edges which will be pruned by new vertex
// no need to check for other pairs as we checked them on previous insertions
static void diskAnnPruneEdges(const DiskAnnIndex *pIndex, BlobSpot *pNodeBlob, int iInserted, VectorPair *pPlaceholder) {
  int i, s, nEdges;
  Vector nodeVector, hintEdgeVector;
  u64 hintRowid;

  nodeBinVector(pIndex, pNodeBlob, &nodeVector);
  loadVectorPair(pPlaceholder, &nodeVector);

  nEdges = nodeBinEdges(pIndex, pNodeBlob);

  assert( 0 <= iInserted && iInserted < nEdges );

#if defined(SQLITE_DEBUG) && defined(SQLITE_VECTOR_TRACE)
  DiskAnnTrace(("before pruning:\n"));
  nodeBinDebug(pIndex, pNodeBlob);
#endif

  nodeBinEdge(pIndex, pNodeBlob, iInserted, &hintRowid, NULL, &hintEdgeVector);

  // remove edges which is no longer interesting due to the addition of iInserted
  i = 0;
  while( i < nEdges ){
    Vector edgeVector;
    float nodeToEdge, hintToEdge;
    u64 edgeRowid;
    nodeBinEdge(pIndex, pNodeBlob, i, &edgeRowid, &nodeToEdge, &edgeVector);

    if( hintRowid == edgeRowid ){
      i++;
      continue;
    }
    if( pIndex->nFormatVersion == VECTOR_FORMAT_V1 ){
      nodeToEdge = diskAnnVectorDistance(pIndex, pPlaceholder->pEdge, &edgeVector);
    }

    hintToEdge = diskAnnVectorDistance(pIndex, &hintEdgeVector, &edgeVector);
    if( nodeToEdge > pIndex->pruningAlpha * hintToEdge ){
      nodeBinDeleteEdge(pIndex, pNodeBlob, i);
      nEdges--;
    }else{
      i++;
    }
  }

#if defined(SQLITE_DEBUG) && defined(SQLITE_VECTOR_TRACE)
  DiskAnnTrace(("after pruning:\n"));
  nodeBinDebug(pIndex, pNodeBlob);
#endif

  // Every node needs at least one edge node so that the graph is connected.
  assert( nEdges > 0 );
}

// main search routine - called from both SEARCH and INSERT operation
static int diskAnnSearchInternal(DiskAnnIndex *pIndex, DiskAnnSearchCtx *pCtx, u64 nStartRowid, char **pzErrMsg){
  DiskAnnTrace(("diskAnnSearchInternal: ready to search: rootId=%lld\n", nStartRowid));
  DiskAnnNode *start = NULL;
  // in case of SEARCH operation (blobMode == DISKANN_BLOB_READONLY) we don't need to preserve all node blobs in the memory
  // so we will reload them to the single blob instead of creating new blob for every new visited node
  BlobSpot *pReusableBlobSpot = NULL;
  Vector startVector;
  float startDistance;
  int rc, i, nVisited = 0;

  start = diskAnnNodeAlloc(pIndex, nStartRowid);
  if( start == NULL ){
    *pzErrMsg = sqlite3_mprintf("vector index(search): failed to allocate new node");
    rc = SQLITE_NOMEM_BKPT;
    goto out;
  }

  rc = blobSpotCreate(pIndex, &start->pBlobSpot, nStartRowid, pIndex->nBlockSize, pCtx->blobMode);
  if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(search): failed to create new blob");
    goto out;
  }

  rc = blobSpotReload(pIndex, start->pBlobSpot, nStartRowid, pIndex->nBlockSize);
  if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(search): failed to load new blob");
    goto out;
  }

  nodeBinVector(pIndex, start->pBlobSpot, &startVector);
  startDistance = diskAnnVectorDistance(pIndex, pCtx->query.pNode, &startVector);

  if( pCtx->blobMode == DISKANN_BLOB_READONLY ){
    assert( start->pBlobSpot != NULL );
    pReusableBlobSpot = start->pBlobSpot;
    start->pBlobSpot = NULL;
  }
  // we are transferring ownership of start node to the DiskAnnSearchCtx - so we no longer need to clean up anything in this function
  // (caller must take care of DiskAnnSearchCtx resource reclamation)
  diskAnnSearchCtxInsertCandidate(pCtx, 0, start, startDistance);
  start = NULL;

  while( diskAnnSearchCtxHasUnvisited(pCtx) ){
    int nEdges;
    Vector vCandidate;
    DiskAnnNode *pCandidate;
    BlobSpot *pCandidateBlob;
    float distance;
    int iCandidate = diskAnnSearchCtxFindClosestCandidateIdx(pCtx);
    diskAnnSearchCtxGetCandidate(pCtx, iCandidate, &pCandidate, &distance);

    rc = SQLITE_OK;
    if( pReusableBlobSpot != NULL ){
      rc = blobSpotReload(pIndex, pReusableBlobSpot, pCandidate->nRowid, pIndex->nBlockSize);
      pCandidateBlob = pReusableBlobSpot;
    }else{
      // we are lazy-loading blobs, so pBlobSpot usually NULL except for the first start node
      if( pCandidate->pBlobSpot == NULL ){
        rc = blobSpotCreate(pIndex, &pCandidate->pBlobSpot, pCandidate->nRowid, pIndex->nBlockSize, pCtx->blobMode);
      }
      if( rc == SQLITE_OK ){
        rc = blobSpotReload(pIndex, pCandidate->pBlobSpot, pCandidate->nRowid, pIndex->nBlockSize);
      }
      pCandidateBlob = pCandidate->pBlobSpot;
    }

    if( rc == DISKANN_ROW_NOT_FOUND ){
      // it's possible that some edges corresponds to already deleted nodes - so processing this case gracefully
      // (since we store only "forward" edges of the graph - we can accidentally preserve some "zombie" edges in the graph)
      // todo: we better to fix graph and remove these edges from node (but it must be done carefully since we have READONLY and WRITABLE separate modes)
      diskAnnSearchCtxDeleteCandidate(pCtx, iCandidate);
      continue;
    }else if( rc != SQLITE_OK ){
      *pzErrMsg = sqlite3_mprintf("vector index(search): failed to create new blob for candidate");
      goto out;
    }

    nVisited += 1;
    DiskAnnTrace(("visiting candidate(%d): id=%lld\n", nVisited, pCandidate->nRowid));
    nodeBinVector(pIndex, pCandidateBlob, &vCandidate);
    nEdges = nodeBinEdges(pIndex, pCandidateBlob);

    // if pNodeQuery != pEdgeQuery then distance from aDistances is approximate and we must recalculate it
    if( pCtx->query.pNode != pCtx->query.pEdge ){
      distance = diskAnnVectorDistance(pIndex, &vCandidate, pCtx->query.pNode);
    }

    diskAnnSearchCtxMarkVisited(pCtx, pCandidate, distance);

    for(i = 0; i < nEdges; i++){
      u64 edgeRowid;
      Vector edgeVector;
      float edgeDistance;
      int iInsert;
      DiskAnnNode *pNewCandidate;
      nodeBinEdge(pIndex, pCandidateBlob, i, &edgeRowid, NULL, &edgeVector);
      if( diskAnnSearchCtxIsVisited(pCtx, edgeRowid) || diskAnnSearchCtxHasCandidate(pCtx, edgeRowid) ){
        continue;
      }

      edgeDistance = diskAnnVectorDistance(pIndex, pCtx->query.pEdge, &edgeVector);
      iInsert = diskAnnSearchCtxShouldAddCandidate(pIndex, pCtx, edgeDistance);
      if( iInsert < 0 ){
        continue;
      }
      pNewCandidate = diskAnnNodeAlloc(pIndex, edgeRowid);
      if( pNewCandidate == NULL ){
        continue;
      }
      DiskAnnTrace(("want to insert new candidate %lld at position %d with distance %f\n", edgeRowid, iInsert, edgeDistance));
      // note that here we are inserting "bare" candidate with NULL blob
      // this way we fully postpone blob loading until we will really visit the candidate
      // (and this is not always the case since other better candidate can excommunicate this candidate)
      diskAnnSearchCtxInsertCandidate(pCtx, iInsert, pNewCandidate, edgeDistance);
    }
  }
  DiskAnnTrace(("diskAnnSearchInternal: search context in the end\n", nStartRowid));
#if defined(SQLITE_DEBUG) && defined(SQLITE_VECTOR_TRACE)
  for(i = 0; i < pCtx->nCandidates; i++){
    DiskAnnTrace(("%lld(%f) ", pCtx->aCandidates[i]->nRowid, pCtx->aDistances[i]));
  }
  DiskAnnTrace(("\n"));
#endif
out:
  if( start != NULL ){
    diskAnnNodeFree(start);
  }
  if( pReusableBlobSpot != NULL ){
    blobSpotFree(pReusableBlobSpot);
  }
  return SQLITE_OK;
}

/**************************************************************************
** DiskANN main internal API
**************************************************************************/

// search k nearest neighbours for pVector in the pIndex (with pKey primary key structure) and put result in the pRows output
int diskAnnSearch(
  DiskAnnIndex *pIndex,
  const Vector *pVector,
  int k,
  const VectorIdxKey *pKey,
  VectorOutRows *pRows,
  char **pzErrMsg
){
  int rc = SQLITE_OK;
  DiskAnnSearchCtx ctx;
  u64 nStartRowid;
  int nOutRows;
  int i;

  DiskAnnTrace(("diskAnnSearch started\n"));

  if( k < 0 ){
    *pzErrMsg = sqlite3_mprintf("vector index(search): k must be a non-negative integer");
    return SQLITE_ERROR;
  }
  if( pVector->dims != pIndex->nVectorDims ){
    *pzErrMsg = sqlite3_mprintf("vector index(search): dimensions are different: %d != %d", pVector->dims, pIndex->nVectorDims);
    return SQLITE_ERROR;
  }
  if( pVector->type != pIndex->nNodeVectorType ){
    *pzErrMsg = sqlite3_mprintf("vector index(search): vector type differs from column type: %d != %d", pVector->type, pIndex->nNodeVectorType);
    return SQLITE_ERROR;
  }

  rc = diskAnnSelectRandomShadowRow(pIndex, &nStartRowid);
  if( rc == SQLITE_DONE ){
    // SQLITE_DONE returned from select function is a signal that table is empty table - return zero rows in this case
    pRows->nRows = 0;
    pRows->nCols = pKey->nKeyColumns;
    return SQLITE_OK;
  }else if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(search): failed to select start node for search");
    return rc;
  }
  rc = diskAnnSearchCtxInit(pIndex, &ctx, pVector, pIndex->searchL, k, DISKANN_BLOB_READONLY);
  if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(search): failed to initialize search context");
    goto out;
  }
  rc = diskAnnSearchInternal(pIndex, &ctx, nStartRowid, pzErrMsg);
  if( rc != SQLITE_OK ){
    goto out;
  }
  nOutRows = MIN(k, ctx.nTopCandidates);
  rc = vectorOutRowsAlloc(pIndex->db, pRows, nOutRows, pKey->nKeyColumns, vectorIdxKeyRowidLike(pKey));
  if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(search): failed to allocate output rows");
    goto out;
  }
  for(i = 0; i < nOutRows; i++){
    if( pRows->aIntValues != NULL ){
      rc = vectorOutRowsPut(pRows, i, 0, &ctx.aTopCandidates[i]->nRowid, NULL);
    }else{
      rc = diskAnnGetShadowRowKeys(pIndex, ctx.aTopCandidates[i]->nRowid, pKey, pRows, i);
    }
    if( rc != SQLITE_OK ){
      *pzErrMsg = sqlite3_mprintf("vector index(search): failed to put result in the output row");
      goto out;
    }
  }
  rc = SQLITE_OK;
out:
  diskAnnSearchCtxDeinit(&ctx);
  return rc;
}

// insert pVectorInRow in the pIndex
int diskAnnInsert(
  DiskAnnIndex *pIndex,
  const VectorInRow *pVectorInRow,
  char **pzErrMsg
){
  int rc, first = 0;
  u64 nStartRowid, nNewRowid;
  BlobSpot *pBlobSpot = NULL;
  DiskAnnNode *pVisited;
  DiskAnnSearchCtx ctx;
  VectorPair vInsert, vCandidate;
  vInsert.pNode = NULL; vInsert.pEdge = NULL;
  vCandidate.pNode = NULL; vCandidate.pEdge = NULL;

  if( pVectorInRow->pVector->dims != pIndex->nVectorDims ){
    *pzErrMsg = sqlite3_mprintf("vector index(insert): dimensions are different: %d != %d", pVectorInRow->pVector->dims, pIndex->nVectorDims);
    return SQLITE_ERROR;
  }
  if( pVectorInRow->pVector->type != pIndex->nNodeVectorType ){
    *pzErrMsg = sqlite3_mprintf("vector index(insert): vector type differs from column type: %d != %d", pVectorInRow->pVector->type, pIndex->nNodeVectorType);
    return SQLITE_ERROR;
  }

  DiskAnnTrace(("diskAnnInset started\n"));

  rc = diskAnnSearchCtxInit(pIndex, &ctx, pVectorInRow->pVector, pIndex->insertL, 1, DISKANN_BLOB_WRITABLE);
  if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(insert): failed to initialize search context");
    return rc;
  }

  if( initVectorPair(pIndex->nNodeVectorType, pIndex->nEdgeVectorType, pIndex->nVectorDims, &vInsert) != 0 ){
    *pzErrMsg = sqlite3_mprintf("vector index(insert): unable to allocate mem for node VectorPair");
    rc = SQLITE_NOMEM_BKPT;
    goto out;
  }

  if( initVectorPair(pIndex->nNodeVectorType, pIndex->nEdgeVectorType, pIndex->nVectorDims, &vCandidate) != 0 ){
    *pzErrMsg = sqlite3_mprintf("vector index(insert): unable to allocate mem for candidate VectorPair");
    rc = SQLITE_NOMEM_BKPT;
    goto out;
  }

  // note: we must select random row before we will insert new row in the shadow table
  rc = diskAnnSelectRandomShadowRow(pIndex, &nStartRowid);
  if( rc == SQLITE_DONE ){
    first = 1;
  }else if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(insert): failed to select start node for search");
    rc = SQLITE_ERROR;
    goto out;
  }
  if( !first ){
    // search is made before insetion in order to simplify life with "zombie" edges which can have same IDs as new inserted row
    rc = diskAnnSearchInternal(pIndex, &ctx, nStartRowid, pzErrMsg);
    if( rc != SQLITE_OK ){
      goto out;
    }
  }

  rc = diskAnnInsertShadowRow(pIndex, pVectorInRow, &nNewRowid);
  if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(insert): failed to insert shadow row");
    goto out;
  }

  rc = blobSpotCreate(pIndex, &pBlobSpot, nNewRowid, pIndex->nBlockSize, 1);
  if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(insert): failed to read blob for shadow row");
    goto out;
  }
  nodeBinInit(pIndex, pBlobSpot, nNewRowid, pVectorInRow->pVector);

  if( first ){
    DiskAnnTrace(("inserted first row\n"));
    rc = SQLITE_OK;
    goto out;
  }
  // first pass - add all visited nodes as a potential neighbours of new node
  for(pVisited = ctx.visitedList; pVisited != NULL; pVisited = pVisited->pNext){
    Vector nodeVector;
    int iReplace;
    float nodeToNew;

    nodeBinVector(pIndex, pVisited->pBlobSpot, &nodeVector);
    loadVectorPair(&vCandidate, &nodeVector);

    iReplace = diskAnnReplaceEdgeIdx(pIndex, pBlobSpot, pVisited->nRowid, &vCandidate, &vInsert, &nodeToNew);
    if( iReplace == -1 ){
      continue;
    }
    nodeBinReplaceEdge(pIndex, pBlobSpot, iReplace, pVisited->nRowid, nodeToNew, vCandidate.pEdge);
    diskAnnPruneEdges(pIndex, pBlobSpot, iReplace, &vInsert);
  }

  // second pass - add new node as a potential neighbour of all visited nodes
  loadVectorPair(&vInsert, pVectorInRow->pVector);
  for(pVisited = ctx.visitedList; pVisited != NULL; pVisited = pVisited->pNext){
    int iReplace;
    float nodeToNew;

    iReplace = diskAnnReplaceEdgeIdx(pIndex, pVisited->pBlobSpot, nNewRowid, &vInsert, &vCandidate, &nodeToNew);
    if( iReplace == -1 ){
      continue;
    }
    nodeBinReplaceEdge(pIndex, pVisited->pBlobSpot, iReplace, nNewRowid, nodeToNew, vInsert.pEdge);
    diskAnnPruneEdges(pIndex, pVisited->pBlobSpot, iReplace, &vCandidate);

    rc = blobSpotFlush(pIndex, pVisited->pBlobSpot);
    if( rc != SQLITE_OK ){
      *pzErrMsg = sqlite3_mprintf("vector index(insert): failed to flush blob");
      goto out;
    }
    DISKANN_STAT_EDGE(pIndex);
  }

  rc = SQLITE_OK;
out:
  deinitVectorPair(&vInsert);
  deinitVectorPair(&vCandidate);
  if( rc == SQLITE_OK ){
    rc = blobSpotFlush(pIndex, pBlobSpot);
    if( rc != SQLITE_OK ){
      *pzErrMsg = sqlite3_mprintf("vector index(insert): failed to flush blob");
    }else{
      DISKANN_STAT_NEWNODE(pIndex);
    }
  }
  if( pBlobSpot != NULL ){
    blobSpotFree(pBlobSpot);
  }
  diskAnnSearchCtxDeinit(&ctx);
  return rc;
}

// delete pInRow from pIndex
int diskAnnDelete(
  DiskAnnIndex *pIndex,
  const VectorInRow *pInRow,
  char **pzErrMsg
){
  int rc;
  BlobSpot *pNodeBlob = NULL, *pEdgeBlob = NULL;
  u64 nodeRowid;
  int iDelete, nNeighbours, i;
  if( vectorInRowTryGetRowid(pInRow, &nodeRowid) != 0 ){
    rc = diskAnnGetShadowRowid(pIndex, pInRow, &nodeRowid);
    if( rc != SQLITE_OK ){
      *pzErrMsg = sqlite3_mprintf("vector index(delete): failed to determined node id for deletion");
      goto out;
    }
  }

  DiskAnnTrace(("diskAnnDelete started: rowid=%lld\n", nodeRowid));

  rc = blobSpotCreate(pIndex, &pNodeBlob, nodeRowid, pIndex->nBlockSize, DISKANN_BLOB_WRITABLE);
  if( rc == DISKANN_ROW_NOT_FOUND ){
    // as we omit rows with NULL values during insert, it can be the case that there is nothing to delete in the index, while row exists in the base table
    // so, we must simply silently stop delete process as there is nothing to delete from index
    rc = SQLITE_OK;
    goto out;
  }else if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(delete): failed to create blob for node row");
    goto out;
  }
  rc = blobSpotReload(pIndex, pNodeBlob, nodeRowid, pIndex->nBlockSize);
  if( rc != 0 ){
    *pzErrMsg = sqlite3_mprintf("vector index(delete): failed to reload blob for node row");
    goto out;
  }
  rc = blobSpotCreate(pIndex, &pEdgeBlob, nodeRowid, pIndex->nBlockSize, DISKANN_BLOB_WRITABLE);
  if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(delete): failed to create blob for edge rows");
    goto out;
  }
  nNeighbours = nodeBinEdges(pIndex, pNodeBlob);
  for(i = 0; i < nNeighbours; i++){
    u64 edgeRowid;
    nodeBinEdge(pIndex, pNodeBlob, i, &edgeRowid, NULL, NULL);
    rc = blobSpotReload(pIndex, pEdgeBlob, edgeRowid, pIndex->nBlockSize);
    if( rc == DISKANN_ROW_NOT_FOUND ){
      continue;
    }else if( rc != SQLITE_OK ){
      *pzErrMsg = sqlite3_mprintf("vector index(delete): failed to reload blob for edge row: %d", rc);
      goto out;
    }
    iDelete = nodeBinEdgeFindIdx(pIndex, pEdgeBlob, edgeRowid);
    if( iDelete == -1 ){
      continue;
    }
    nodeBinDeleteEdge(pIndex, pEdgeBlob, iDelete);
    rc = blobSpotFlush(pIndex, pEdgeBlob);
    if( rc != SQLITE_OK ){
      *pzErrMsg = sqlite3_mprintf("vector index(delete): failed to flush blob for edge row");
      goto out;
    }
  }

  rc = diskAnnDeleteShadowRow(pIndex, nodeRowid);
  if( rc != SQLITE_OK ){
    *pzErrMsg = sqlite3_mprintf("vector index(delete): failed to remove shadow row");
    goto out;
  }

  rc = SQLITE_OK;
out:
  if( pNodeBlob != NULL ){
    blobSpotFree(pNodeBlob);
  }
  if( pEdgeBlob != NULL ){
    blobSpotFree(pEdgeBlob);
  }
  return rc;
}

// open index with zIdxName and pParams serialized binary parameters and set result to the ppIndex
int diskAnnOpenIndex(
  sqlite3 *db,                       /* Database connection */
  const char *zDbSName,              /* Database schema name */
  const char *zIdxName,              /* Index name */
  const VectorIdxParams *pParams,    /* Index parameters */
  DiskAnnIndex **ppIndex             /* OUT: Index */
){
  DiskAnnIndex *pIndex;
  u64 nBlockSize;
  int compressNeighbours;
  pIndex = sqlite3DbMallocRaw(db, sizeof(DiskAnnIndex));
  if( pIndex == NULL ){
    return SQLITE_NOMEM;
  }
  pIndex->db = db;
  pIndex->zDbSName = sqlite3DbStrDup(db, zDbSName);
  pIndex->zName = sqlite3DbStrDup(db, zIdxName);
  pIndex->zShadow = sqlite3MPrintf(db, "%s_shadow", zIdxName);
  if( pIndex->zShadow == NULL ){
    diskAnnCloseIndex(pIndex);
    return SQLITE_NOMEM_BKPT;
  }
  nBlockSize = vectorIdxParamsGetU64(pParams, VECTOR_BLOCK_SIZE_PARAM_ID);
  // preserve backward compatibility: treat block size > 128 literally, but <= 128 with shift
  if( nBlockSize <= 128 ){
    nBlockSize <<= DISKANN_BLOCK_SIZE_SHIFT;
  }

  pIndex->nFormatVersion = vectorIdxParamsGetU64(pParams, VECTOR_FORMAT_PARAM_ID);
  pIndex->nDistanceFunc = vectorIdxParamsGetU64(pParams, VECTOR_METRIC_TYPE_PARAM_ID);
  pIndex->nBlockSize = nBlockSize;
  pIndex->nNodeVectorType = vectorIdxParamsGetU64(pParams, VECTOR_TYPE_PARAM_ID);
  pIndex->nVectorDims = vectorIdxParamsGetU64(pParams, VECTOR_DIM_PARAM_ID);
  pIndex->pruningAlpha = vectorIdxParamsGetF64(pParams, VECTOR_PRUNING_ALPHA_PARAM_ID);
  pIndex->insertL = vectorIdxParamsGetU64(pParams, VECTOR_INSERT_L_PARAM_ID);
  pIndex->searchL = vectorIdxParamsGetU64(pParams, VECTOR_SEARCH_L_PARAM_ID);
  pIndex->nReads = 0;
  pIndex->nWrites = 0;
  if( pIndex->nDistanceFunc == 0 ||
      pIndex->nBlockSize == 0 ||
      pIndex->nNodeVectorType == 0 ||
      pIndex->nVectorDims == 0
    ){
    diskAnnCloseIndex(pIndex);
    return SQLITE_ERROR;
  }
  if( pIndex->pruningAlpha == 0 ){
    pIndex->pruningAlpha = VECTOR_PRUNING_ALPHA_DEFAULT;
  }
  if( pIndex->insertL == 0 ){
    pIndex->insertL = VECTOR_INSERT_L_DEFAULT;
  }
  if( pIndex->searchL == 0 ){
    pIndex->searchL = VECTOR_SEARCH_L_DEFAULT;
  }
  pIndex->nNodeVectorSize = vectorDataSize(pIndex->nNodeVectorType, pIndex->nVectorDims);

  compressNeighbours = vectorIdxParamsGetU64(pParams, VECTOR_COMPRESS_NEIGHBORS_PARAM_ID);
  if( compressNeighbours == 0 ){
    pIndex->nEdgeVectorType = pIndex->nNodeVectorType;
    pIndex->nEdgeVectorSize = pIndex->nNodeVectorSize;
  }else{
    pIndex->nEdgeVectorType = compressNeighbours;
    pIndex->nEdgeVectorSize = vectorDataSize(compressNeighbours, pIndex->nVectorDims);
  }

  *ppIndex = pIndex;
  DiskAnnTrace(("opened index %s: max edges %d\n", zIdxName, nodeEdgesMaxCount(pIndex)));
  return SQLITE_OK;
}

void diskAnnCloseIndex(DiskAnnIndex *pIndex){
  if( pIndex->zDbSName ){
    sqlite3DbFree(pIndex->db, pIndex->zDbSName);
  }
  if( pIndex->zName ){
    sqlite3DbFree(pIndex->db, pIndex->zName);
  }
  if( pIndex->zShadow ){
    sqlite3DbFree(pIndex->db, pIndex->zShadow);
  }
  sqlite3DbFree(pIndex->db, pIndex);
}
#endif /* !defined(SQLITE_OMIT_VECTOR) */
