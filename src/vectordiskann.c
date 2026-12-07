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
typedef struct DiskAnnProbe DiskAnnProbe;

/*
 * A vector held in full precision, prepared to be compared against the payloads
 * the edges carry about their neighbours.
 *
 * aPayload is what an edge pointing at this vector would store, which is what
 * the symmetric estimators need - both sides quantized the same way.  aRot is
 * the vector itself, rotated into the frame the RaBitQ codes are taken in and
 * left in full precision, which is what the asymmetric estimator needs.  Keeping
 * both means each estimator gets the form it wants without recomputing anything
 * per edge: a probe is built once per node or per query.
*/
struct DiskAnnProbe {
  u8 *aPayload;                 /* diskAnnEdgePayload() bytes, or NULL */
  float *aRot;                  /* nRotDims floats, or NULL */
};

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
  DiskAnnProbe queryProbe;      /* the query as the per-edge estimators want it */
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
  pIndex->nReads++;
  DISKANN_STAT_READ(pIndex);
  pBlobSpot->isInitialized = 1;
  return SQLITE_OK;

abort:
  pBlobSpot->isAborted = 1;
  pBlobSpot->isInitialized = 0;
  return rc;
}

int blobSpotFlush(DiskAnnIndex* pIndex, BlobSpot *pBlobSpot) {
  int rc = sqlite3_blob_write(pBlobSpot->pBlob, pBlobSpot->pBuffer, pBlobSpot->nBufferSize, 0);
  if( rc != SQLITE_OK ){
    return rc;
  }
  pIndex->nWrites++;
  return rc;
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

/*
** Bytes an edge costs in a node block: its metadata plus whatever per-edge
** payload the format keeps about the neighbour.  Up to v3 that payload is a
** copy of the neighbour's vector; from v4 it is a SimHash, which is a fixed
** size rather than one that grows with dimension.
*/
int nodeEdgeOverhead(int nFormatVersion, int nEdgePayload){
  return nEdgePayload + edgeMetadataSize(nFormatVersion);
}

/*
** The per-edge payload this index keeps about a neighbour.  Up to v3 it is a
** copy of the neighbour's vector; from v4 it is some combination of a SimHash,
** distances to fixed pivots and a RaBitQ code, in that order.  Only the RaBitQ
** code grows with the vector dimension.
*/
static int diskAnnEdgePayload(const DiskAnnIndex *pIndex){
  if( VECTOR_FORMAT_NO_EDGE_VECTOR(pIndex->nFormatVersion) ){
    return pIndex->nHashBytes + pIndex->nPivots * (int)sizeof(float)
         + pIndex->nRabitqBytes;
  }
  return pIndex->nEdgeVectorSize;
}

/* the pivot distances inside a payload, or NULL when there are none */
static const float *diskAnnPayloadPivots(const DiskAnnIndex *pIndex, const u8 *pPayload){
  if( pIndex->nPivots == 0 || pPayload == NULL ){
    return NULL;
  }
  return (const float*)(pPayload + pIndex->nHashBytes);
}

/* the RaBitQ part of a payload, or NULL when there is none */
static const u8 *diskAnnPayloadRabitq(const DiskAnnIndex *pIndex, const u8 *pPayload){
  if( pIndex->nRabitqBytes == 0 || pPayload == NULL ){
    return NULL;
  }
  return pPayload + pIndex->nHashBytes + pIndex->nPivots * (int)sizeof(float);
}

int nodeOverhead(int nFormatVersion, int nNodeVectorSize){
  return nNodeVectorSize + nodeMetadataSize(nFormatVersion);
}

int nodeEdgesMaxCount(const DiskAnnIndex *pIndex){
  unsigned int nMaxEdges = (pIndex->nBlockSize - nodeOverhead(pIndex->nFormatVersion, pIndex->nNodeVectorSize)) / nodeEdgeOverhead(pIndex->nFormatVersion, diskAnnEdgePayload(pIndex));
  assert( nMaxEdges > 0);
  return nMaxEdges;
}

/* start of the per-edge payload array entry, whatever the payload is */
static int nodeEdgePayloadOffset(const DiskAnnIndex *pIndex, int iEdge){
  return nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize
       + iEdge * diskAnnEdgePayload(pIndex);
}

int nodeEdgesMetadataOffset(const DiskAnnIndex *pIndex){
  unsigned int offset = nodeEdgePayloadOffset(pIndex, nodeEdgesMaxCount(pIndex));
  assert( offset <= pIndex->nBlockSize );
  return offset;
}

/*
** The SimHash this index keeps about an edge's neighbour, or NULL when hashes
** are disabled.  It lives in the node's own block, so reading it costs nothing
** on top of the read that brought the node in - which is the whole reason it
** is replicated per edge rather than kept once per node.
*/
const u8 *nodeBinEdgeHash(const DiskAnnIndex *pIndex, const BlobSpot *pBlobSpot, int iEdge){
  if( diskAnnEdgePayload(pIndex) == 0 || !VECTOR_FORMAT_NO_EDGE_VECTOR(pIndex->nFormatVersion) ){
    return NULL;
  }
  assert( nodeEdgePayloadOffset(pIndex, iEdge + 1) <= pBlobSpot->nBufferSize );
  return pBlobSpot->pBuffer + nodeEdgePayloadOffset(pIndex, iEdge);
}

/*
** Estimate the third side of a distance triangle from the two sides that meet at
** a common vertex c: given dist(c,a) and dist(c,b), guess dist(a,b).
**
** The law of cosines is exact given the angle at c, and we do not have it.  What
** makes a single stand-in angle workable is that in high dimensions two
** independent directions are almost always close to orthogonal, and the angle
** distribution is a property of the dataset rather than of the graph or of the
** query.  crCosTheta defaults to 0 - the limit value, which reduces this to
** Pythagoras - and can be raised to prune harder at the cost of accuracy.
**
** This is the estimator from CRouting (Li et al., arXiv:2509.00365), which uses
** it to skip distance computations during search.  Here it also replaces the
** per-edge neighbour vectors that v3 kept in the block to answer the same
** question, so what it buys is block size rather than CPU.
**
** Note this is an estimate, not a bound: the plain triangle inequality gives a
** sound lower bound but one too loose to prune anything in high dimensions.
**
** The law of cosines is a statement about Euclidean distance, so the cosine
** metric needs a change of variable first.  Cosine distance depends only on
** direction, and for unit vectors the Euclidean distance e satisfies
** e^2 = 2(1 - cos) = 2d.  Working the triangle in that space and converting
** back collapses to d(a,b) = d(c,a) + d(c,b) - 2*sqrt(d(c,a)*d(c,b))*cosTheta,
** which at the default angle is just the sum.
*/
/*
** Fill the index's random hyperplanes.  They must be identical for every node
** and every query of an index, so they come from a fixed seed rather than from
** the system generator, and are regenerated on each open instead of stored.
**
** The size is nHashBits * nVectorDims floats - 32 KB at 64 bits and 128
** dimensions - and does not grow with the number of rows, so this does not
** reintroduce the per-row table that keeping vectors out of memory avoids.
*/
static float diskAnnVectorDistance(const DiskAnnIndex *pIndex, const Vector *pVec1, const Vector *pVec2);

static int diskAnnProjInit(DiskAnnIndex *pIndex){
  u64 seed = 0x9E3779B97F4A7C15ULL;
  int i, n, nRows;

  nRows = MAX(pIndex->nHashBits, pIndex->nPivots);
  if( nRows == 0 ){
    pIndex->aProj = NULL;
    pIndex->aPivot = NULL;
    return SQLITE_OK;
  }
  n = nRows * pIndex->nVectorDims;
  pIndex->aProj = sqlite3_malloc64(sizeof(float) * (u64)n);
  if( pIndex->aProj == NULL ){
    return SQLITE_NOMEM_BKPT;
  }
  /* Box-Muller over a splitmix64 stream.  Gaussian rather than uniform because
  ** the hash's guarantee - that a hyperplane separates two vectors with
  ** probability angle/pi - needs directions drawn uniformly on the sphere. */
  for(i = 0; i < n; i += 2){
    double u1, u2, r, theta;
    u64 z;

    seed += 0x9E3779B97F4A7C15ULL;
    z = seed;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z = z ^ (z >> 31);
    u1 = ((z >> 11) + 1.0) / 9007199254740994.0;  /* (0,1) */

    seed += 0x9E3779B97F4A7C15ULL;
    z = seed;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z = z ^ (z >> 31);
    u2 = (z >> 11) / 9007199254740992.0;          /* [0,1) */

    r = sqrt(-2.0 * log(u1));
    theta = 2.0 * 3.14159265358979323846 * u2;
    pIndex->aProj[i] = (float)(r * cos(theta));
    if( i + 1 < n ){
      pIndex->aProj[i + 1] = (float)(r * sin(theta));
    }
  }

  /* Pivots are the same directions seen as points, so that the index's own
  ** distance function can be applied to them.  Gaussian directions are a
  ** reasonable default - they are spread evenly over the sphere, and under the
  ** cosine metric, where only direction matters, that is all a pivot needs. */
  pIndex->aPivot = NULL;
  if( pIndex->nPivots > 0 ){
    pIndex->aPivot = sqlite3_malloc(sizeof(Vector) * pIndex->nPivots);
    if( pIndex->aPivot == NULL ){
      return SQLITE_NOMEM_BKPT;
    }
    for(i = 0; i < pIndex->nPivots; i++){
      vectorInitStatic(&pIndex->aPivot[i], pIndex->nNodeVectorType, pIndex->nVectorDims,
                       (u8*)(pIndex->aProj + (size_t)i * pIndex->nVectorDims));
    }
  }
  return SQLITE_OK;
}

/*
** Distances from pVector to every pivot, into aOut.  Computed wherever a
** vector is already in hand - when a node is inserted, and when the search
** takes a query - never by reading a block for it.
*/
static void diskAnnPivotDists(const DiskAnnIndex *pIndex, const Vector *pVector, float *aOut){
  int i;
  for(i = 0; i < pIndex->nPivots; i++){
    aOut[i] = diskAnnVectorDistance(pIndex, pVector, &pIndex->aPivot[i]);
  }
}

/*
** Estimate dist(n,q) from the distances both have to a common set of reference
** points.  Every term is a lower bound by the triangle inequality, so their
** maximum is one too, and it is on the same scale as a real distance - which
** matters because the candidate queue holds these alongside exact distances of
** nodes already visited.
**
** One reference point cannot separate a node's neighbours: that is the node
** itself, whose distance to the query every neighbour shares.  Each pivot adds
** a coordinate that does vary from neighbour to neighbour, and the query has a
** coordinate in the same frame, so the direction the single-reference estimate
** cannot see starts to come back.
*/
static float diskAnnEstimateFromPivots(
  const DiskAnnIndex *pIndex,
  const float *aNode,          /* the neighbour's distances to the pivots */
  const float *aQuery          /* the query's distances to the pivots */
){
  float best = 0;
  int i;
  for(i = 0; i < pIndex->nPivots; i++){
    float bound = aNode[i] - aQuery[i];
    if( bound < 0 ){
      bound = -bound;
    }
    if( bound > best ){
      best = bound;
    }
  }
  return best;
}

/* sign bits of pVector's projections onto the hyperplanes, into pOut */
static void diskAnnSimHash(const DiskAnnIndex *pIndex, const Vector *pVector, u8 *pOut){
  const float *e;
  int b, i;

  assert( pIndex->nHashBits > 0 && pIndex->aProj != NULL );
  /* hashes are only ever compared with each other, so they must all be taken
  ** from the same representation; the node vector is the one every caller has */
  assert( pVector->type == pIndex->nNodeVectorType );
  assert( pIndex->nNodeVectorType == VECTOR_TYPE_FLOAT32 );
  e = pVector->data;

  memset(pOut, 0, pIndex->nHashBytes);
  for(b = 0; b < pIndex->nHashBits; b++){
    const float *a = pIndex->aProj + (size_t)b * pIndex->nVectorDims;
    float dot = 0;
    for(i = 0; i < pIndex->nVectorDims; i++){
      dot += e[i] * a[i];
    }
    if( dot >= 0 ){
      pOut[b >> 3] |= (u8)(1 << (b & 7));
    }
  }
}

/*
** The rotation RaBitQ takes its signs in.
**
** A dense random orthogonal matrix would be the literal reading of the paper,
** but it costs D^2 floats to hold and a Gram-Schmidt to build, and an index is
** opened per statement here - a second of setup per query is not available.  So
** the rotation is the standard fast stand-in: a few rounds of random sign flips
** alternating with a Walsh-Hadamard transform.  Each round is orthogonal once
** normalized, so the product is, and three rounds mix well enough that no
** coordinate of the input survives into a single coordinate of the output.
**
** Cost is nRotDims*log(nRotDims) per vector and DISKANN_ROT_ROUNDS*nRotDims bits
** of state - 384 bytes at 1024 dimensions - against 4 MB for the matrix.
**
** The transform needs a power-of-two length, so short vectors are zero-padded.
** Padding is harmless: a zero-padded unit vector is still a unit vector and
** inner products between two of them are unchanged, and the extra coordinates
** become extra code bits, which only helps the estimate.
*/
#define DISKANN_ROT_ROUNDS 3

static int diskAnnRotDimsFor(int nDims){
  int m = 8;  /* the code is addressed in whole bytes, so never fewer than 8 */
  while( m < nDims ){
    m <<= 1;
  }
  return m;
}

/*
** Fill the sign flips.  They must be identical for every node and every query
** of an index - a code and a query rotated differently are incomparable - so
** they come from a fixed seed and are rebuilt on each open rather than stored.
*/
static int diskAnnRotInit(DiskAnnIndex *pIndex){
  u64 seed = 0xD1B54A32D192ED03ULL;
  int nBytes, i;

  if( !pIndex->nRabitq ){
    pIndex->aFlip = NULL;
    return SQLITE_OK;
  }
  nBytes = (DISKANN_ROT_ROUNDS * pIndex->nRotDims + 7) / 8;
  pIndex->aFlip = sqlite3_malloc(nBytes);
  if( pIndex->aFlip == NULL ){
    return SQLITE_NOMEM_BKPT;
  }
  for(i = 0; i < nBytes; i++){
    u64 z;
    seed += 0x9E3779B97F4A7C15ULL;
    z = seed;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z = z ^ (z >> 31);
    pIndex->aFlip[i] = (u8)(z >> 32);
  }
  return SQLITE_OK;
}

/*
** Rotate pVector into aOut: normalize to the unit sphere, zero-pad to
** nRotDims, then alternate sign flips with the Hadamard transform.
**
** Normalizing here is what makes c = 0 the reference point.  Under the cosine
** metric that loses nothing, because the metric already ignores magnitude and
** a vector's direction is all there is to encode.  RaBitQ proper subtracts a
** centroid first, which shrinks the residuals it has to quantize; that is a
** further gain available to this code and not taken yet.
*/
static void diskAnnRotate(const DiskAnnIndex *pIndex, const Vector *pVector, float *aOut){
  const float *e;
  int m = pIndex->nRotDims;
  int r, i, len;
  double norm = 0;

  assert( pIndex->nRabitq && pIndex->aFlip != NULL );
  assert( pVector->type == pIndex->nNodeVectorType );
  assert( pIndex->nNodeVectorType == VECTOR_TYPE_FLOAT32 );
  e = pVector->data;

  for(i = 0; i < pIndex->nVectorDims; i++){
    norm += (double)e[i] * (double)e[i];
  }
  norm = norm > 0 ? sqrt(norm) : 1.0;
  for(i = 0; i < pIndex->nVectorDims; i++){
    aOut[i] = (float)(e[i] / norm);
  }
  for(i = pIndex->nVectorDims; i < m; i++){
    aOut[i] = 0;
  }

  for(r = 0; r < DISKANN_ROT_ROUNDS; r++){
    int iBase = r * m;
    float scale;
    for(i = 0; i < m; i++){
      int iBit = iBase + i;
      if( (pIndex->aFlip[iBit >> 3] & (1 << (iBit & 7))) == 0 ){
        aOut[i] = -aOut[i];
      }
    }
    /* in-place Walsh-Hadamard; it scales the norm by sqrt(m), undone below */
    for(len = 1; len < m; len <<= 1){
      for(i = 0; i < m; i += len << 1){
        int j;
        for(j = i; j < i + len; j++){
          float a = aOut[j], b = aOut[j + len];
          aOut[j] = a + b;
          aOut[j + len] = a - b;
        }
      }
    }
    scale = (float)(1.0 / sqrt((double)m));
    for(i = 0; i < m; i++){
      aOut[i] *= scale;
    }
  }
}

/*
** Write the RaBitQ code for an already-rotated unit vector: one sign bit per
** rotated coordinate, then the normalizer.
**
** The normalizer is <code, vector>, the cosine between the vector and the
** corner of the hypercube it was snapped to.  Dividing by it is what makes the
** estimate unbiased: the code systematically under-reports inner products,
** by exactly this factor in expectation, and it varies from vector to vector by
** several percent - enough to matter when the whole job is ranking neighbours
** against one another.
**
** With all coordinates of the code equal to +-1/sqrt(m), that cosine is just
** the L1 norm of the rotated vector over sqrt(m).  It lands near sqrt(2/pi) for
** a direction with no structure, and above it for one the hypercube happens to
** suit.  It is also always in (0,1], which is what lets a single byte hold it.
*/
#define DISKANN_RABITQ_NORM_TYPICAL 0.7978845608028654  /* sqrt(2/pi) */

static void diskAnnRabitqFill(const DiskAnnIndex *pIndex, const float *aRot, u8 *pOut){
  int m = pIndex->nRotDims;
  int nCode = m / 8;
  double sum = 0;
  int i;

  memset(pOut, 0, nCode);
  for(i = 0; i < m; i++){
    if( aRot[i] >= 0 ){
      pOut[i >> 3] |= (u8)(1 << (i & 7));
    }
    sum += aRot[i] < 0 ? -(double)aRot[i] : (double)aRot[i];
  }
  sum /= sqrt((double)m);
  if( pIndex->nNormBytes == (int)sizeof(float) ){
    float a = (float)sum;
    memcpy(pOut + nCode, &a, sizeof(a));
  }else if( pIndex->nNormBytes == 1 ){
    int q = (int)(sum * 255.0 + 0.5);
    pOut[nCode] = (u8)(q < 1 ? 1 : (q > 255 ? 255 : q));
  }
}

static float diskAnnRabitqNormalizer(const DiskAnnIndex *pIndex, const u8 *pCode){
  const u8 *pNorm = pCode + pIndex->nRotDims / 8;
  if( pIndex->nNormBytes == (int)sizeof(float) ){
    float a;
    memcpy(&a, pNorm, sizeof(a));
    return a;
  }
  if( pIndex->nNormBytes == 1 ){
    return (float)(pNorm[0] / 255.0);
  }
  return (float)DISKANN_RABITQ_NORM_TYPICAL;
}

/* cosine distance from a cosine estimate, with the estimate kept in range */
static float diskAnnCosDistance(float cosEst){
  if( cosEst > 1 ){
    cosEst = 1;
  }else if( cosEst < -1 ){
    cosEst = -1;
  }
  return 1 - cosEst;
}

/*
** Estimate the distance between the vector a stored code stands for and a
** vector we hold in full precision, already rotated.
**
** <code, query> is a plain sum of the query's rotated coordinates with the
** code's signs, so this is one pass over the dimensions and no multiplies.
** Dividing by the code's normalizer turns it from an estimate of the code's
** inner product into an unbiased estimate of the vector's.
**
** Only the stored side is quantized, which is the asymmetry that matters: the
** query keeps all its precision, and the error is the quantization of one
** operand rather than of both.
*/
static float diskAnnRabitqEstimate(
  const DiskAnnIndex *pIndex,
  const u8 *pCode,
  const float *aRot
){
  int m = pIndex->nRotDims;
  double dot = 0;
  float a;
  int i;

  for(i = 0; i < m; i++){
    if( pCode[i >> 3] & (1 << (i & 7)) ){
      dot += aRot[i];
    }else{
      dot -= aRot[i];
    }
  }
  a = diskAnnRabitqNormalizer(pIndex, pCode);
  if( a <= 0 ){
    return 0;
  }
  return diskAnnCosDistance((float)(dot / (sqrt((double)m) * (double)a)));
}

/*
** Estimate the distance between the vectors two stored codes stand for.
**
** Used where neither vector is in hand - pruning compares two neighbours of a
** node, and a node's block holds codes for both and vectors for neither.  With
** both sides quantized the inner product of the two codes is 1 - 2*hamming/m,
** and it is shrunk by both normalizers rather than one, so this is the weaker
** estimator; it is simply all that path has.
*/
static float diskAnnRabitqEstimateSym(
  const DiskAnnIndex *pIndex,
  const u8 *pCodeA,
  const u8 *pCodeB
){
  int m = pIndex->nRotDims;
  int nCode = m / 8;
  int i, hamming = 0;
  float aA, aB, denom;

  for(i = 0; i < nCode; i++){
    unsigned x = (unsigned)(pCodeA[i] ^ pCodeB[i]);
#if defined(__GNUC__) || defined(__clang__)
    hamming += __builtin_popcount(x);
#else
    while( x ){ hamming += x & 1; x >>= 1; }
#endif
  }
  aA = diskAnnRabitqNormalizer(pIndex, pCodeA);
  aB = diskAnnRabitqNormalizer(pIndex, pCodeB);
  denom = aA * aB;
  if( denom <= 0 ){
    return 0;
  }
  return diskAnnCosDistance((float)(((double)m - 2.0 * hamming) / ((double)m * denom)));
}

/*
** Everything this index keeps about a vector on the edges that point at it,
** plus the rotated copy the asymmetric estimator needs.  Callers always have
** the vector in hand already, so this costs no I/O.
*/
static void diskAnnProbeFill(const DiskAnnIndex *pIndex, DiskAnnProbe *pProbe, const Vector *pVector){
  u8 *pOut = pProbe->aPayload;
  if( pIndex->nHashBits > 0 ){
    diskAnnSimHash(pIndex, pVector, pOut);
  }
  if( pIndex->nPivots > 0 ){
    diskAnnPivotDists(pIndex, pVector, (float*)(pOut + pIndex->nHashBytes));
  }
  if( pIndex->nRabitq ){
    diskAnnRotate(pIndex, pVector, pProbe->aRot);
    diskAnnRabitqFill(pIndex, pProbe->aRot,
                      pOut + pIndex->nHashBytes + pIndex->nPivots * (int)sizeof(float));
  }
}

/* allocate a probe's buffers; nothing is allocated when no estimator wants one */
static int diskAnnProbeInit(const DiskAnnIndex *pIndex, DiskAnnProbe *pProbe){
  pProbe->aPayload = NULL;
  pProbe->aRot = NULL;
  if( !VECTOR_FORMAT_NO_EDGE_VECTOR(pIndex->nFormatVersion) ){
    return SQLITE_OK;
  }
  if( diskAnnEdgePayload(pIndex) > 0 ){
    pProbe->aPayload = sqlite3_malloc(diskAnnEdgePayload(pIndex));
    if( pProbe->aPayload == NULL ){
      return SQLITE_NOMEM_BKPT;
    }
  }
  if( pIndex->nRabitq ){
    pProbe->aRot = sqlite3_malloc64(sizeof(float) * (u64)pIndex->nRotDims);
    if( pProbe->aRot == NULL ){
      sqlite3_free(pProbe->aPayload);
      pProbe->aPayload = NULL;
      return SQLITE_NOMEM_BKPT;
    }
  }
  return SQLITE_OK;
}

static void diskAnnProbeFree(DiskAnnProbe *pProbe){
  sqlite3_free(pProbe->aPayload);
  sqlite3_free(pProbe->aRot);
  pProbe->aPayload = NULL;
  pProbe->aRot = NULL;
}

static int diskAnnHashHamming(const DiskAnnIndex *pIndex, const u8 *pA, const u8 *pB){
  int i, diff = 0;
  for(i = 0; i < pIndex->nHashBytes; i++){
    unsigned x = (unsigned)(pA[i] ^ pB[i]);
#if defined(__GNUC__) || defined(__clang__)
    diff += __builtin_popcount(x);
#else
    while( x ){ diff += x & 1; x >>= 1; }
#endif
  }
  return diff;
}

/*
** Estimate the distance between two vectors from the hamming distance of their
** hashes.  A random hyperplane separates them with probability angle/pi, so the
** disagreeing fraction of bits is an estimate of angle/pi.
**
** Unlike diskAnnEstimateDistance() this says something about direction, which
** is what ranking a node's neighbours needs: there dist(c,q) is shared by all
** of them and only this term can tell them apart.
*/
static float diskAnnEstimateFromHash(const DiskAnnIndex *pIndex, int hamming){
  double angle = 3.14159265358979323846 * (double)hamming / (double)pIndex->nHashBits;
  if( pIndex->nDistanceFunc == VECTOR_METRIC_TYPE_COS ){
    return (float)(1.0 - cos(angle));
  }
  /* for L2 the angle alone is not the distance; fall back to the caller's
  ** triangle estimate by reporting the chord of the unit circle, which is
  ** monotone in the angle and so still orders neighbours correctly */
  return (float)(2.0 * sin(angle / 2.0));
}

static float diskAnnEstimateDistance(const DiskAnnIndex *pIndex, float distCA, float distCB){
  float estimate;

  if( pIndex->nDistanceFunc == VECTOR_METRIC_TYPE_COS ){
    estimate = distCA + distCB;
    if( pIndex->crCosTheta != 0 ){
      estimate -= 2.0f * sqrt(distCA * distCB) * pIndex->crCosTheta;
    }
  }else{
    estimate = distCA * distCA + distCB * distCB
             - 2.0f * distCA * distCB * pIndex->crCosTheta;
    /* rounding can push a degenerate triangle just below zero */
    estimate = estimate <= 0 ? 0 : sqrt(estimate);
  }
  return estimate <= 0 ? 0 : estimate;
}

/*
** Estimate the distance between the neighbour an edge points at, known only by
** what the block stores about it, and a vector we hold in full precision.
**
** fallback is the triangle estimate from the distances already in the block,
** which is what is left when no payload is kept at all.  The estimators are
** tried in increasing order of how much they know, each overriding the last:
** the pivots are lower bounds on the same quantity so the larger wins, while
** the hash and the RaBitQ code estimate the distance outright.
*/
static float diskAnnEstimateToProbe(
  const DiskAnnIndex *pIndex,
  const u8 *pEdgePayload,
  const DiskAnnProbe *pProbe,
  float fallback
){
  float est = fallback;

  if( pProbe == NULL || pProbe->aPayload == NULL || pEdgePayload == NULL ){
    return est;
  }
  if( pIndex->nPivots > 0 ){
    float bound = diskAnnEstimateFromPivots(pIndex,
                    diskAnnPayloadPivots(pIndex, pEdgePayload),
                    diskAnnPayloadPivots(pIndex, pProbe->aPayload));
    if( bound > est ){
      est = bound;
    }
  }
  if( pIndex->nHashBits > 0 ){
    est = diskAnnEstimateFromHash(pIndex,
            diskAnnHashHamming(pIndex, pEdgePayload, pProbe->aPayload));
  }
  if( pIndex->nRabitq ){
    est = diskAnnRabitqEstimate(pIndex,
            diskAnnPayloadRabitq(pIndex, pEdgePayload), pProbe->aRot);
  }
  return est;
}

/*
** Estimate the distance between the neighbours two edges of the same node point
** at.  Neither vector is in hand, so every estimator here is the symmetric one.
*/
static float diskAnnEstimateEdgeToEdge(
  const DiskAnnIndex *pIndex,
  const u8 *pPayloadA,
  const u8 *pPayloadB,
  float fallback
){
  float est = fallback;

  if( pPayloadA == NULL || pPayloadB == NULL ){
    return est;
  }
  if( pIndex->nPivots > 0 ){
    float bound = diskAnnEstimateFromPivots(pIndex,
                    diskAnnPayloadPivots(pIndex, pPayloadA),
                    diskAnnPayloadPivots(pIndex, pPayloadB));
    if( bound > est ){
      est = bound;
    }
  }
  if( pIndex->nHashBits > 0 ){
    est = diskAnnEstimateFromHash(pIndex,
            diskAnnHashHamming(pIndex, pPayloadA, pPayloadB));
  }
  if( pIndex->nRabitq ){
    est = diskAnnRabitqEstimateSym(pIndex,
            diskAnnPayloadRabitq(pIndex, pPayloadA),
            diskAnnPayloadRabitq(pIndex, pPayloadB));
  }
  return est;
}

void nodeBinInit(const DiskAnnIndex *pIndex, BlobSpot *pBlobSpot, u64 nRowid, Vector *pVector){
  assert( nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize <= pBlobSpot->nBufferSize );

  memset(pBlobSpot->pBuffer, 0, pBlobSpot->nBufferSize);
  writeLE64(pBlobSpot->pBuffer, nRowid);
  // neighbours count already zero after memset - no need to set it explicitly

  vectorSerializeToBlob(pVector, pBlobSpot->pBuffer + nodeMetadataSize(pIndex->nFormatVersion), pIndex->nNodeVectorSize);
}

void nodeBinVector(const DiskAnnIndex *pIndex, const BlobSpot *pBlobSpot, Vector *pVector) {
  assert( nodeMetadataSize(pIndex->nFormatVersion) + pIndex->nNodeVectorSize <= pBlobSpot->nBufferSize );

  vectorInitStatic(pVector, pIndex->nNodeVectorType, pIndex->nVectorDims, pBlobSpot->pBuffer + nodeMetadataSize(pIndex->nFormatVersion));
}

u16 nodeBinEdges(const DiskAnnIndex *pIndex, const BlobSpot *pBlobSpot) {
  assert( nodeMetadataSize(pIndex->nFormatVersion) <= pBlobSpot->nBufferSize );

  return readLE16(pBlobSpot->pBuffer + sizeof(u64));
}

void nodeBinEdge(const DiskAnnIndex *pIndex, const BlobSpot *pBlobSpot, int iEdge, u64 *pRowid, float *pDistance) {
  u32 distance;
  int offset = nodeEdgesMetadataOffset(pIndex);

  if( pRowid != NULL ){
    assert( offset + (iEdge + 1) * edgeMetadataSize(pIndex->nFormatVersion) <= pBlobSpot->nBufferSize );
    *pRowid = readLE64(pBlobSpot->pBuffer + offset + iEdge * edgeMetadataSize(pIndex->nFormatVersion) + sizeof(u64));
  }
  if( pDistance != NULL ){
    distance = readLE32(pBlobSpot->pBuffer + offset + iEdge * edgeMetadataSize(pIndex->nFormatVersion) + sizeof(u32));
    *pDistance = *((float*)&distance);
  }
}

int nodeBinEdgeFindIdx(const DiskAnnIndex *pIndex, const BlobSpot *pBlobSpot, u64 nRowid) {
  int i, nEdges = nodeBinEdges(pIndex, pBlobSpot);
  // todo: if edges will be sorted by identifiers we can use binary search here (although speed up will be visible only on pretty loaded nodes: >128 edges)
  for(i = 0; i < nEdges; i++){
    u64 edgeId;
    nodeBinEdge(pIndex, pBlobSpot, i, &edgeId, NULL);
    if( edgeId == nRowid ){
      return i;
    }
  }
  return -1;
}

void nodeBinPruneEdges(const DiskAnnIndex *pIndex, BlobSpot *pBlobSpot, int nPruned) {
  assert( 0 <= nPruned && nPruned <= nodeBinEdges(pIndex, pBlobSpot) );

  writeLE16(pBlobSpot->pBuffer + sizeof(u64), nPruned);
}

// replace edge at position iReplace or add new one if iReplace == nEdges
void nodeBinReplaceEdge(const DiskAnnIndex *pIndex, BlobSpot *pBlobSpot, int iReplace, u64 nRowid, float distance, const u8 *pHash) {
  int nMaxEdges = nodeEdgesMaxCount(pIndex);
  int nEdges = nodeBinEdges(pIndex, pBlobSpot);
  int edgeMetaOffset;

  assert( 0 <= iReplace && iReplace < nMaxEdges );
  assert( 0 <= iReplace && iReplace <= nEdges );

  if( iReplace == nEdges ){
    nEdges++;
  }

  if( diskAnnEdgePayload(pIndex) > 0 && VECTOR_FORMAT_NO_EDGE_VECTOR(pIndex->nFormatVersion) ){
    assert( pHash != NULL );
    assert( nodeEdgePayloadOffset(pIndex, iReplace + 1) <= pBlobSpot->nBufferSize );
    memcpy(pBlobSpot->pBuffer + nodeEdgePayloadOffset(pIndex, iReplace), pHash, diskAnnEdgePayload(pIndex));
  }

  edgeMetaOffset = nodeEdgesMetadataOffset(pIndex) + iReplace * edgeMetadataSize(pIndex->nFormatVersion);
  assert( edgeMetaOffset + edgeMetadataSize(pIndex->nFormatVersion) <= pBlobSpot->nBufferSize );

  writeLE32(pBlobSpot->pBuffer + edgeMetaOffset + sizeof(u32), *((u32*)&distance));
  writeLE64(pBlobSpot->pBuffer + edgeMetaOffset + sizeof(u64), nRowid);

  writeLE16(pBlobSpot->pBuffer + sizeof(u64), nEdges);
}

// delete edge at position iDelete by swapping it with the last edge
void nodeBinDeleteEdge(const DiskAnnIndex *pIndex, BlobSpot *pBlobSpot, int iDelete) {
  int nEdges = nodeBinEdges(pIndex, pBlobSpot);
  int edgeMetaOffset, lastMetaOffset;

  assert( 0 <= iDelete && iDelete < nEdges );

  edgeMetaOffset = nodeEdgesMetadataOffset(pIndex) + iDelete * edgeMetadataSize(pIndex->nFormatVersion);
  lastMetaOffset = nodeEdgesMetadataOffset(pIndex) + (nEdges - 1) * edgeMetadataSize(pIndex->nFormatVersion);

  assert( edgeMetaOffset + edgeMetadataSize(pIndex->nFormatVersion) <= pBlobSpot->nBufferSize );
  assert( lastMetaOffset + edgeMetadataSize(pIndex->nFormatVersion) <= pBlobSpot->nBufferSize );

  /* fill the hole with the last edge; the old v3 code keyed this on the vector
  ** offsets, which meant the same thing only because both arrays were indexed
  ** by edge position */
  if( iDelete < nEdges - 1 ){
    memmove(pBlobSpot->pBuffer + edgeMetaOffset, pBlobSpot->pBuffer + lastMetaOffset, edgeMetadataSize(pIndex->nFormatVersion));
    if( diskAnnEdgePayload(pIndex) > 0 ){
      memmove(pBlobSpot->pBuffer + nodeEdgePayloadOffset(pIndex, iDelete),
              pBlobSpot->pBuffer + nodeEdgePayloadOffset(pIndex, nEdges - 1),
              diskAnnEdgePayload(pIndex));
    }
  }

  writeLE16(pBlobSpot->pBuffer + sizeof(u64), nEdges - 1);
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
    nodeBinEdge(pIndex, pBlobSpot, i, &nRowid, &distance);
    DiskAnnTrace(("  to=%lld, distance=%f\n", nRowid, distance));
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
  int type, dims, metric, neighbours, edgePayload, rabitq, rabitqBytes, normBytes;
  u64 maxNeighborsParam, blockSizeBytes, hashBits, nPivots;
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

  /* v4 keeps a SimHash per edge instead of a copy of the neighbour's vector,
  ** so that is what an edge's payload costs here. */
  hashBits = vectorIdxParamsGetU64(pParams, VECTOR_SIMHASH_BITS_PARAM_ID);
  if( hashBits == 0 && !vectorIdxParamsHas(pParams, VECTOR_SIMHASH_BITS_PARAM_ID) ){
    hashBits = VECTOR_SIMHASH_BITS_DEFAULT;
  }
  if( hashBits > VECTOR_SIMHASH_BITS_MAX ){
    *pzErrMsg = "simhash_bits is too large";
    return SQLITE_ERROR;
  }
  if( vectorIdxParamsPutU64(pParams, VECTOR_SIMHASH_BITS_PARAM_ID, hashBits) != 0 ){
    return SQLITE_ERROR;
  }
  nPivots = vectorIdxParamsGetU64(pParams, VECTOR_PIVOTS_PARAM_ID);
  if( nPivots == 0 && !vectorIdxParamsHas(pParams, VECTOR_PIVOTS_PARAM_ID) ){
    nPivots = VECTOR_PIVOTS_DEFAULT;
  }
  if( nPivots > VECTOR_PIVOTS_MAX ){
    *pzErrMsg = "pivots is too large";
    return SQLITE_ERROR;
  }
  if( vectorIdxParamsPutU64(pParams, VECTOR_PIVOTS_PARAM_ID, nPivots) != 0 ){
    return SQLITE_ERROR;
  }
  /* RaBitQ encodes a direction only - it normalizes to the unit sphere and keeps
  ** no magnitude - so it can answer for the cosine metric and not for l2, which
  ** needs the lengths the normalization threw away.  Same restriction, and for
  ** the same reason, as compress_neighbors=float1bit above. */
  rabitq = vectorIdxParamsGetU64(pParams, VECTOR_RABITQ_PARAM_ID) != 0;
  if( rabitq && metric != VECTOR_METRIC_TYPE_COS ){
    *pzErrMsg = "rabitq available only for cosine metric";
    return SQLITE_ERROR;
  }
  if( vectorIdxParamsPutU64(pParams, VECTOR_RABITQ_PARAM_ID, rabitq) != 0 ){
    return SQLITE_ERROR;
  }
  normBytes = (int)vectorIdxParamsGetU64(pParams, VECTOR_RABITQ_NORM_PARAM_ID);
  if( !vectorIdxParamsHas(pParams, VECTOR_RABITQ_NORM_PARAM_ID) ){
    normBytes = VECTOR_RABITQ_NORM_DEFAULT;
  }
  if( normBytes != 0 && normBytes != 1 && normBytes != (int)sizeof(float) ){
    *pzErrMsg = "rabitq_norm must be 0, 1 or 4";
    return SQLITE_ERROR;
  }
  if( vectorIdxParamsPutU64(pParams, VECTOR_RABITQ_NORM_PARAM_ID, normBytes) != 0 ){
    return SQLITE_ERROR;
  }
  rabitqBytes = rabitq ? diskAnnRotDimsFor(dims) / 8 + normBytes : 0;
  edgePayload = (int)((hashBits + 7) / 8 + nPivots * sizeof(float)) + rabitqBytes;

  maxNeighborsParam = vectorIdxParamsGetU64(pParams, VECTOR_MAX_NEIGHBORS_PARAM_ID);
  if( maxNeighborsParam == 0 ){
    // 3 D**(1/2) gives good recall values (90%+)
    // we also want to keep disk overhead at moderate level - 50x of the disk size increase is the current upper bound
    maxNeighborsParam = MIN(3 * ((int)(sqrt(dims)) + 1), (50 * nodeOverhead(VECTOR_FORMAT_DEFAULT, vectorDataSize(type, dims))) / nodeEdgeOverhead(VECTOR_FORMAT_DEFAULT, edgePayload) + 1);
  }
  blockSizeBytes = nodeOverhead(VECTOR_FORMAT_DEFAULT, vectorDataSize(type, dims)) + maxNeighborsParam * (u64)nodeEdgeOverhead(VECTOR_FORMAT_DEFAULT, edgePayload);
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

  if( diskAnnProbeInit(pIndex, &pCtx->queryProbe) != SQLITE_OK ){
    return SQLITE_NOMEM_BKPT;
  }
  if( pCtx->queryProbe.aPayload != NULL ){
    diskAnnProbeFill(pIndex, &pCtx->queryProbe, pCtx->query.pNode);
  }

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
  diskAnnProbeFree(&pCtx->queryProbe);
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
  diskAnnProbeFree(&pCtx->queryProbe);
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
  const DiskAnnProbe *pNewProbe,
  float *pNodeToNew
) {
  int i, nEdges, nMaxEdges, iReplace = -1;
  Vector nodeVector;
  float nodeToNew, nodeToReplace;

  nEdges = nodeBinEdges(pIndex, pNodeBlob);
  nMaxEdges = nodeEdgesMaxCount(pIndex);
  nodeBinVector(pIndex, pNodeBlob, &nodeVector);
  loadVectorPair(pPlaceholder, &nodeVector);

  /* Both operands are exact: v4 stores no compressed neighbour vectors, so the
  ** distances in the block are exact too and there is nothing to stay
  ** consistent with by deliberately degrading this one. */
  nodeToNew = diskAnnVectorDistance(pIndex, pPlaceholder->pNode, pNewVector->pNode);
  *pNodeToNew = nodeToNew;

  for(i = nEdges - 1; i >= 0; i--){
    u64 edgeRowid;
    float edgeToNew, nodeToEdge;

    nodeBinEdge(pIndex, pNodeBlob, i, &edgeRowid, &nodeToEdge);
    if( edgeRowid == newRowid ){
      // deletes can leave "zombie" edges in the graph and we must override them and not store duplicate edges in the node
      return i;
    }

    /* dist(edge, new) is the one side of triangle (node, edge, new) we do not
    ** have: it would need the edge's own vector, which no longer lives here.
    ** The payloads answer it directly when we keep them - and the new vector is
    ** in hand here, so that estimate gets to be the asymmetric one; otherwise
    ** all that is left is the triangle formed by the two sides meeting at the
    ** node. */
    edgeToNew = diskAnnEstimateToProbe(pIndex,
                  nodeBinEdgeHash(pIndex, pNodeBlob, i), pNewProbe,
                  diskAnnEstimateDistance(pIndex, nodeToEdge, nodeToNew));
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
  Vector nodeVector;
  u64 hintRowid;
  float nodeToHint;

  nodeBinVector(pIndex, pNodeBlob, &nodeVector);
  loadVectorPair(pPlaceholder, &nodeVector);

  nEdges = nodeBinEdges(pIndex, pNodeBlob);

  assert( 0 <= iInserted && iInserted < nEdges );

#if defined(SQLITE_DEBUG) && defined(SQLITE_VECTOR_TRACE)
  DiskAnnTrace(("before pruning:\n"));
  nodeBinDebug(pIndex, pNodeBlob);
#endif

  nodeBinEdge(pIndex, pNodeBlob, iInserted, &hintRowid, &nodeToHint);

  // remove edges which is no longer interesting due to the addition of iInserted
  i = 0;
  while( i < nEdges ){
    float nodeToEdge, hintToEdge;
    u64 edgeRowid;
    nodeBinEdge(pIndex, pNodeBlob, i, &edgeRowid, &nodeToEdge);

    if( hintRowid == edgeRowid ){
      i++;
      continue;
    }

    /* Both the hint and this edge are neighbours of the node, so both payloads
    ** are right here - but neither vector is, so this is the symmetric estimate.
    ** Failing a payload the node is again the common vertex and both legs of the
    ** triangle are stored. */
    hintToEdge = diskAnnEstimateEdgeToEdge(pIndex,
                   nodeBinEdgeHash(pIndex, pNodeBlob, iInserted),
                   nodeBinEdgeHash(pIndex, pNodeBlob, i),
                   diskAnnEstimateDistance(pIndex, nodeToHint, nodeToEdge));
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

    /* The distance this candidate was queued with is an estimate, and from here
    ** it is used twice as an exact quantity: as the candidate's own score and as
    ** one leg of the triangle that ranks its neighbours.  Recompute it now that
    ** we hold the candidate's own vector - this is the one exact distance the
    ** search pays per visited node, and the reason the estimate never compounds
    ** along a path. */
    distance = diskAnnVectorDistance(pIndex, &vCandidate, pCtx->query.pNode);

    diskAnnSearchCtxMarkVisited(pCtx, pCandidate, distance);

    for(i = 0; i < nEdges; i++){
      u64 edgeRowid;
      float edgeDistance, candidateToEdge;
      int iInsert;
      DiskAnnNode *pNewCandidate;
      nodeBinEdge(pIndex, pCandidateBlob, i, &edgeRowid, &candidateToEdge);
      if( diskAnnSearchCtxIsVisited(pCtx, edgeRowid) || diskAnnSearchCtxHasCandidate(pCtx, edgeRowid) ){
        continue;
      }

      /* Routing: rank the neighbour without reading it.  The payload is what
      ** says where the neighbour is relative to the query; the single-reference
      ** estimate cannot, because every neighbour of this candidate shares the
      ** same dist(candidate, query).  The query is in full precision throughout
      ** the search, so this is the asymmetric estimate - the accurate one. */
      edgeDistance = diskAnnEstimateToProbe(pIndex,
                       nodeBinEdgeHash(pIndex, pCandidateBlob, i),
                       &pCtx->queryProbe,
                       diskAnnEstimateDistance(pIndex, candidateToEdge, distance));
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
  DiskAnnProbe newProbe, visitedProbe;
  newProbe.aPayload = NULL; newProbe.aRot = NULL;
  visitedProbe.aPayload = NULL; visitedProbe.aRot = NULL;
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

  if( diskAnnProbeInit(pIndex, &newProbe) != SQLITE_OK
   || diskAnnProbeInit(pIndex, &visitedProbe) != SQLITE_OK ){
    diskAnnProbeFree(&newProbe);
    diskAnnProbeFree(&visitedProbe);
    return SQLITE_NOMEM_BKPT;
  }
  if( newProbe.aPayload != NULL ){
    diskAnnProbeFill(pIndex, &newProbe, pVectorInRow->pVector);
  }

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
    /* A node's own payload lives in the blocks that point at it, not in its own,
    ** so recompute it here - the vector is already in hand from the block the
    ** search read, and this costs no I/O. */
    if( visitedProbe.aPayload != NULL ){
      diskAnnProbeFill(pIndex, &visitedProbe, &nodeVector);
    }

    iReplace = diskAnnReplaceEdgeIdx(pIndex, pBlobSpot, pVisited->nRowid, &vCandidate, &vInsert, &visitedProbe, &nodeToNew);
    if( iReplace == -1 ){
      continue;
    }
    nodeBinReplaceEdge(pIndex, pBlobSpot, iReplace, pVisited->nRowid, nodeToNew, visitedProbe.aPayload);
    diskAnnPruneEdges(pIndex, pBlobSpot, iReplace, &vInsert);
  }

  // second pass - add new node as a potential neighbour of all visited nodes
  loadVectorPair(&vInsert, pVectorInRow->pVector);
  for(pVisited = ctx.visitedList; pVisited != NULL; pVisited = pVisited->pNext){
    int iReplace;
    float nodeToNew;

    iReplace = diskAnnReplaceEdgeIdx(pIndex, pVisited->pBlobSpot, nNewRowid, &vInsert, &vCandidate, &newProbe, &nodeToNew);
    if( iReplace == -1 ){
      continue;
    }
    nodeBinReplaceEdge(pIndex, pVisited->pBlobSpot, iReplace, nNewRowid, nodeToNew, newProbe.aPayload);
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
  diskAnnProbeFree(&newProbe);
  diskAnnProbeFree(&visitedProbe);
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
    nodeBinEdge(pIndex, pNodeBlob, i, &edgeRowid, NULL);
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
  /* allocated raw, so anything diskAnnCloseIndex() frees has to be safe before
  ** the early returns below reach it */
  pIndex->aProj = NULL;
  pIndex->nHashBits = 0;
  pIndex->nHashBytes = 0;
  pIndex->nPivots = 0;
  pIndex->aPivot = NULL;
  pIndex->nRabitq = 0;
  pIndex->nRotDims = 0;
  pIndex->nNormBytes = 0;
  pIndex->nRabitqBytes = 0;
  pIndex->aFlip = NULL;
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
  /* 0 is both the "unset" placeholder and the value we want by default, so
  ** there is no defaulting to do - the limit angle is orthogonal. */
  pIndex->crCosTheta = vectorIdxParamsGetF64(pParams, VECTOR_CROUTING_COS_PARAM_ID);

  /* 0 here is genuinely ambiguous - it is both "unset" and "no hash" - so the
  ** create path always writes this parameter and a missing one means an index
  ** from before hashes existed, which had none. */
  pIndex->nHashBits = (int)vectorIdxParamsGetU64(pParams, VECTOR_SIMHASH_BITS_PARAM_ID);
  if( pIndex->nHashBits < 0 || pIndex->nHashBits > VECTOR_SIMHASH_BITS_MAX ){
    diskAnnCloseIndex(pIndex);
    return SQLITE_ERROR;
  }
  pIndex->nHashBytes = (pIndex->nHashBits + 7) / 8;

  pIndex->nPivots = (int)vectorIdxParamsGetU64(pParams, VECTOR_PIVOTS_PARAM_ID);
  if( pIndex->nPivots < 0 || pIndex->nPivots > VECTOR_PIVOTS_MAX ){
    diskAnnCloseIndex(pIndex);
    return SQLITE_ERROR;
  }

  /* The code is taken in a rotated space whose dimension is a power of two, so
  ** that is what sizes both the code and the rotation - not nVectorDims. */
  pIndex->nRabitq = vectorIdxParamsGetU64(pParams, VECTOR_RABITQ_PARAM_ID) != 0;
  if( pIndex->nRabitq ){
    if( pIndex->nDistanceFunc != VECTOR_METRIC_TYPE_COS ){
      diskAnnCloseIndex(pIndex);
      return SQLITE_ERROR;
    }
    pIndex->nNormBytes = (int)vectorIdxParamsGetU64(pParams, VECTOR_RABITQ_NORM_PARAM_ID);
    if( pIndex->nNormBytes != 0 && pIndex->nNormBytes != 1
     && pIndex->nNormBytes != (int)sizeof(float) ){
      diskAnnCloseIndex(pIndex);
      return SQLITE_ERROR;
    }
    pIndex->nRotDims = diskAnnRotDimsFor(pIndex->nVectorDims);
    pIndex->nRabitqBytes = pIndex->nRotDims / 8 + pIndex->nNormBytes;
  }

  /* Blocks written before v4 carry an array of neighbour vectors between the
  ** node vector and the edge metadata.  This build computes offsets without it,
  ** so reading such an index would silently return garbage edges. */
  if( !VECTOR_FORMAT_NO_EDGE_VECTOR(pIndex->nFormatVersion) ){
    diskAnnCloseIndex(pIndex);
    return SQLITE_ERROR;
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

  if( diskAnnProjInit(pIndex) != SQLITE_OK || diskAnnRotInit(pIndex) != SQLITE_OK ){
    diskAnnCloseIndex(pIndex);
    return SQLITE_NOMEM_BKPT;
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
  sqlite3_free(pIndex->aProj);
  sqlite3_free(pIndex->aPivot);
  sqlite3_free(pIndex->aFlip);
  sqlite3DbFree(pIndex->db, pIndex);
}
#endif /* !defined(SQLITE_OMIT_VECTOR) */
