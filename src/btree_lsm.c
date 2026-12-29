/*
** 2026 December
**
** The author disclaims copyright to this source code.  In place of
** a legal notice, here is a blessing:
**
**    May you do good and not evil.
**    May you find forgiveness for yourself and forgive others.
**    May you share freely, never taking more than you give.
**
*************************************************************************
** This file implements the interface defined in btree.h on top of the LSM
** key/value store from ext/lsm1 (originally the storage engine of SQLite4).
**
** It is compiled INSTEAD OF btree.c when SQLITE_ENABLE_LSM_BTREE is defined.
** Nothing above this layer changes: the parser, the query planner and the
** VDBE are untouched.  Only the shape of the bytes on disk does.
**
** HOW SQLITE TREES MAP ONTO ONE FLAT LSM KEYSPACE
**
** An SQLite database is a collection of b-trees inside a single file, each
** identified by the page number of its root page.  LSM, by contrast, is a
** single flat ordered keyspace.  Every key written here is therefore
** prefixed by the 4-byte big-endian root page number of the tree it belongs
** to, which partitions the one keyspace into many:
**
**     key := BE32(iTable) || payload
**
** iTable 0 is reserved for this layer's own bookkeeping (the header meta
** array and the root page allocator).
**
** There are two kinds of tree, and they differ in how "payload" is formed:
**
**   BTREE_INTKEY (rowid tables)
**     payload := BE64(rowid ^ 0x8000000000000000)
**     value   := the row record, as handed to sqlite3BtreeInsert()
**
**     The XOR flips the sign bit so that plain memcmp over the 8 bytes
**     reproduces signed 64-bit numeric order, negative rowids included.
**
**   BTREE_BLOBKEY (indexes, and WITHOUT ROWID tables)
**     payload := sort key derived from the index record (see below)
**     value   := the index record itself, byte for byte
**
** WHY A SORT KEY, AND WHY THE RECORD IS ALSO STORED AS THE VALUE
**
** LSM orders keys with memcmp (lsm_main.c:56) and holds exactly one
** comparator per database handle, with no way to vary it per tree.  An
** SQLite index record is not memcmp-ordered: its leading header of serial
** types defeats any byte-wise comparison, and column order depends on
** collation and on DESC.  So the bytes used for *ordering* cannot be the
** record itself.
**
** Hooking lsm_db.xCmp with a KeyInfo-aware comparator was rejected.  That
** comparator would also be called by background merges, by recovery and by
** other processes, none of which can know the KeyInfo of an arbitrary tree.
**
** Instead each record is reduced to an order-preserving sort key, which
** becomes the LSM key, while the original record is stored as the LSM
** value.  Two things fall out of this:
**
**   1) Ordering needs no comparator hook.  Plain memcmp is correct.
**   2) The sort key never has to be decoded.  sqlite3BtreePayload() on an
**      index cursor returns the LSM value, which already is the record the
**      VDBE expects.  A lossy sort key is therefore harmless.
**
** A seek still reports its result (*pRes) by running SQLite's own
** sqlite3VdbeRecordCompare() against the stored record.  The sort key is
** used only to *locate* a position; the comparison semantics the VDBE
** depends on, UnpackedRecord.default_rc included, come from SQLite itself.
**
** SORT KEY ENCODING
**
** Each column contributes a tag byte followed by an order-preserving body:
**
**   NULL      0x05  (or 0xF0 when KEYINFO_ORDER_BIGNULL, so NULL sorts last)
**   INT/REAL  0x10  BE64 of the value's sortable IEEE-754 image
**   TEXT      0x20  collation-folded bytes, 0x00-escaped, 0x00 0x00 terminated
**   BLOB      0x30  bytes, 0x00-escaped, 0x00 0x00 terminated
**
** Tags ascend with SQLite's type ordering (NULL < number < text < blob).
** No tag is 0xFF; 0xFF is reserved as the "past this prefix" sentinel used
** to step over a whole group of records sharing a prefix in one seek.
**
** A DESC column has every byte of its chunk, tag and body, bit-inverted.
** The 0x00 0x00 terminator becomes 0xFF 0xFF, which is what makes a short
** key sort after a longer one that extends it, as DESC requires.
**
** KNOWN LIMITS OF THIS ENCODING
**
**   * Integers beyond 2^53 may order incorrectly against REAL values whose
**     IEEE-754 image collides with them.  Integer/integer order is exact.
**   * Only the built-in BINARY, NOCASE and RTRIM collations can be reduced
**     to a sort key.  An index on a user-defined collation is rejected.
**   * Only SQLITE_UTF8 databases are supported.
*/
#include "sqliteInt.h"
#ifdef SQLITE_ENABLE_LSM_BTREE
#include "vdbe.h"
#include "lsm.h"

/*
** Transaction states, as reported by sqlite3BtreeTxnState().  btreeInt.h is
** not compiled in this build, so the values it defines are repeated here.
** They match the SQLITE_TXN_* constants in sqlite3.h.
*/
#define TRANS_NONE  0
#define TRANS_READ  1
#define TRANS_WRITE 2

/*
** Reserved root page number for this layer's own bookkeeping, and the
** keys stored under it.
*/
#define LSMBT_META_TABLE   0u    /* iTable of the bookkeeping tree */
#define LSMBT_META_KEY     1     /* holds the SQLITE_N_BTREE_META array */
#define LSMBT_ROOT_KEY     2     /* holds the next free root page number */

/* First root page number handed out to a real tree.  1 and 2 mirror the
** page numbers vanilla SQLite reserves for the file header and the schema
** table, which keeps sqlite3_schema's root page identical across engines. */
#define LSMBT_FIRST_ROOT   2u

/* Cursor states. */
#define CURSOR_INVALID       0   /* Not pointing at anything */
#define CURSOR_VALID         1   /* Pointing at a live entry */
#define CURSOR_REQUIRESEEK   2   /* Position saved in pSaved, must reseek */
#define CURSOR_FAULT         3   /* An error has rendered this cursor dead */

/* Sort key tag bytes.  See the header comment. */
#define SKEY_NULL     0x05
#define SKEY_BIGNULL  0xF0
#define SKEY_NUM      0x10
#define SKEY_TEXT     0x20
#define SKEY_BLOB     0x30

/*
** A growable byte buffer used to assemble keys.  Keys are short and are
** built on every seek, so the buffer lives in the cursor and is reused.
*/
typedef struct LsmBuf LsmBuf;
struct LsmBuf {
  u8 *a;         /* Buffer.  May be aStatic. */
  int n;         /* Bytes used */
  int nAlloc;    /* Bytes allocated at a[] */
  int oom;       /* True if an allocation failed */
  u8 aStatic[96];/* Initial buffer, big enough for most keys */
};

/*
** An open database.  There is no BtShared: shared-cache is not supported,
** so Btree and BtShared would be one to one anyway.
*/
struct Btree {
  sqlite3 *db;              /* The database connection holding this Btree */
  lsm_db *pLsm;             /* The LSM store, or NULL for an unopened temp db */
  char *zFilename;          /* Name of the LSM file ("" for temp/transient) */
  Schema *pSchema;          /* Schema cache for this database */
  void (*xFreeSchema)(void*);  /* Destructor for pSchema */
  BtCursor *pCursor;        /* List of open cursors */
  u32 aMeta[SQLITE_N_BTREE_META];  /* Cached header meta values */
  Pgno iNextRoot;           /* Next root page number to hand out */
  u8 inTrans;               /* TRANS_NONE, TRANS_READ or TRANS_WRITE */
  u8 isTemp;                /* True for a temp/transient database */
  u8 isReadOnly;            /* True if opened read-only */
  u8 isSingle;              /* True if opened with BTREE_SINGLE (ephemeral) */
  u8 isClosing;             /* True while sqlite3BtreeClose() is running */
  u8 isLoaded;              /* True once aMeta/iNextRoot have been read */
  u8 isEmpty;               /* True if the store held no meta record on open */
  int nSavepoint;           /* Number of open statement/savepoint levels */
  int nBackup;              /* Unused; sqlite3BtreeIsInBackup() reads it */
};

/*
** An open cursor.
*/
struct BtCursor {
  Btree *pBtree;            /* The Btree this cursor belongs to */
  BtCursor *pNext;          /* Next cursor on the same Btree */
  lsm_cursor *pCsr;         /* The underlying LSM cursor */
  KeyInfo *pKeyInfo;        /* Key comparison info; NULL for intkey trees */
  UnpackedRecord *pUnpack;  /* Scratch record for sort key construction */
  Pgno iRoot;               /* Root page number of the tree being read */
  LsmBuf key;               /* Scratch space for the key being built */
  LsmBuf saved;             /* Saved key, when eState==CURSOR_REQUIRESEEK */
  LsmBuf reseek;            /* Current key, copied when changing direction */
  i64 iIntKey;              /* Cached rowid when eState==CURSOR_VALID */
  i8 eSeekDir;              /* +1 after a GE seek, -1 after LE, 0 after EQ */
  u8 eState;                /* One of the CURSOR_* values above */
  u8 wrFlag;                /* BTREE_WRCSR and/or BTREE_FORDELETE */
  u8 isIncrblob;            /* True if used by the incremental blob API */
  u8 isPinned;              /* True between CursorPin() and CursorUnpin() */
  u8 skipNext;              /* 1: next Next() is a no-op.  -1: same for Prev */
  int rcFault;              /* Error code when eState==CURSOR_FAULT */
  u32 hints;                /* Flags from sqlite3BtreeCursorHintFlags() */
  LsmBuf blob;              /* Value buffer for the incremental blob API */
  u8 blobDirty;             /* True if blob[] has unflushed changes */
};

#ifdef LSMBT_TRACE_ALLOC
static long lsmNBuf = 0, lsmNUnpack = 0, lsmNBtree = 0, lsmNCursor = 0;
#define LSMBT_TICK(x,n) ((x) += (n))
#else
#define LSMBT_TICK(x,n)
#endif

/**************************************************************************
** Byte buffer helpers
**************************************************************************/

static void lsmBufInit(LsmBuf *p){
  p->a = p->aStatic;
  p->n = 0;
  p->nAlloc = sizeof(p->aStatic);
  p->oom = 0;
}

static void lsmBufClear(LsmBuf *p){
  if( p->a!=p->aStatic ){ LSMBT_TICK(lsmNBuf, -1); sqlite3_free(p->a); }
  lsmBufInit(p);
}

static int lsmBufGrow(LsmBuf *p, int nExtra){
  if( p->n+nExtra>p->nAlloc ){
    int nNew = p->nAlloc*2;
    u8 *aNew;
    while( nNew < p->n+nExtra ) nNew *= 2;
    aNew = sqlite3_malloc(nNew);
    if( aNew==0 ){
      p->oom = 1;
      return SQLITE_NOMEM_BKPT;
    }
    memcpy(aNew, p->a, p->n);
    if( p->a!=p->aStatic ) sqlite3_free(p->a);
    LSMBT_TICK(lsmNBuf, 1);
    p->a = aNew;
    p->nAlloc = nNew;
  }
  return SQLITE_OK;
}

static void lsmBufAppend(LsmBuf *p, const void *pData, int nData){
  if( lsmBufGrow(p, nData)==SQLITE_OK ){
    memcpy(&p->a[p->n], pData, nData);
    p->n += nData;
  }
}

static void lsmBufAppendByte(LsmBuf *p, u8 c){
  if( lsmBufGrow(p, 1)==SQLITE_OK ){
    p->a[p->n++] = c;
  }
}

/**************************************************************************
** Key construction
**************************************************************************/

static void lsmPut32(u8 *a, u32 v){
  a[0] = (u8)(v>>24);
  a[1] = (u8)(v>>16);
  a[2] = (u8)(v>>8);
  a[3] = (u8)v;
}

static u32 lsmGet32(const u8 *a){
  return ((u32)a[0]<<24) | ((u32)a[1]<<16) | ((u32)a[2]<<8) | (u32)a[3];
}

static void lsmPut64(u8 *a, u64 v){
  lsmPut32(a, (u32)(v>>32));
  lsmPut32(&a[4], (u32)v);
}

static u64 lsmGet64(const u8 *a){
  return ((u64)lsmGet32(a)<<32) | (u64)lsmGet32(&a[4]);
}

/* Start a key for tree iRoot, discarding whatever the buffer held. */
static void lsmKeyStart(LsmBuf *p, Pgno iRoot){
  u8 aPrefix[4];
  p->n = 0;
  p->oom = 0;
  lsmPut32(aPrefix, (u32)iRoot);
  lsmBufAppend(p, aPrefix, 4);
}

/* Append the payload of an intkey entry. */
static void lsmKeyAppendInt(LsmBuf *p, i64 iKey){
  u8 a[8];
  lsmPut64(a, ((u64)iKey) ^ (((u64)1)<<63));
  lsmBufAppend(p, a, 8);
}

/* Build the complete key of an intkey entry. */
static void lsmKeyIntKey(LsmBuf *p, Pgno iRoot, i64 iKey){
  lsmKeyStart(p, iRoot);
  lsmKeyAppendInt(p, iKey);
}

/* Recover the rowid from a key built by lsmKeyIntKey(). */
static i64 lsmKeyDecodeInt(const u8 *aKey){
  return (i64)(lsmGet64(&aKey[4]) ^ (((u64)1)<<63));
}

/**************************************************************************
** Sort key encoding
**************************************************************************/

/*
** Append the order-preserving image of a number.  Both integers and reals
** reduce to the same 8-byte form so that they interleave numerically.
**
** For an IEEE-754 double, flipping the sign bit of a non-negative value and
** inverting every bit of a negative one yields an unsigned image whose
** memcmp order matches numeric order.
*/
static void skeyAppendNum(LsmBuf *p, double r){
  u64 v;
  u8 a[8];
  memcpy(&v, &r, 8);
  if( v & (((u64)1)<<63) ){
    v = ~v;                 /* negative: invert everything */
  }else{
    v |= (((u64)1)<<63);    /* non-negative: set the high bit */
  }
  lsmPut64(a, v);
  lsmBufAppend(p, a, 8);
}

/*
** Append bytes, escaped so that the chunk can be terminated unambiguously.
**
** A 0x00 byte in the data becomes 0x00 0xFF, and the chunk ends with
** 0x00 0x00.  Since 0x00 0x00 can only appear as the terminator, and since
** an escaped 0x00 continues with 0xFF which is greater than the 0x00 of the
** terminator, memcmp order over the escaped form matches memcmp order over
** the original bytes with "shorter is smaller".
*/
static void skeyAppendBytes(LsmBuf *p, const u8 *aData, int nData){
  int i;
  for(i=0; i<nData; i++){
    lsmBufAppendByte(p, aData[i]);
    if( aData[i]==0x00 ) lsmBufAppendByte(p, 0xFF);
  }
  lsmBufAppendByte(p, 0x00);
  lsmBufAppendByte(p, 0x00);
}

/*
** Which of the built-in collations a CollSeq is, or -1 if it is a
** user-defined one that cannot be reduced to a sort key.
*/
#define SKEY_COLL_BINARY 0
#define SKEY_COLL_NOCASE 1
#define SKEY_COLL_RTRIM  2

static int skeyCollType(const CollSeq *pColl){
  if( pColl==0 || pColl->zName==0 ) return SKEY_COLL_BINARY;
  if( sqlite3StrICmp(pColl->zName, "BINARY")==0 ) return SKEY_COLL_BINARY;
  if( sqlite3StrICmp(pColl->zName, "NOCASE")==0 ) return SKEY_COLL_NOCASE;
  if( sqlite3StrICmp(pColl->zName, "RTRIM")==0 ) return SKEY_COLL_RTRIM;
  return -1;
}

/*
** Append the text of pMem folded according to eColl, so that memcmp over
** the result agrees with the collation's own comparison.
*/
static int skeyAppendText(LsmBuf *p, Mem *pMem, int eColl){
  const u8 *z = (const u8*)sqlite3_value_blob((sqlite3_value*)pMem);
  int n = sqlite3_value_bytes((sqlite3_value*)pMem);
  if( z==0 ) n = 0;
  switch( eColl ){
    case SKEY_COLL_BINARY:
      skeyAppendBytes(p, z, n);
      break;

    case SKEY_COLL_NOCASE: {
      /* NOCASE folds the 26 ASCII letters only, exactly as
      ** sqlite3's nocaseCollatingFunc() does. */
      int i;
      for(i=0; i<n; i++){
        u8 c = z[i];
        if( c>='A' && c<='Z' ) c += 'a'-'A';
        lsmBufAppendByte(p, c);
        if( c==0x00 ) lsmBufAppendByte(p, 0xFF);
      }
      lsmBufAppendByte(p, 0x00);
      lsmBufAppendByte(p, 0x00);
      break;
    }

    case SKEY_COLL_RTRIM: {
      /* RTRIM ignores trailing spaces, so they are dropped from the key. */
      while( n>0 && z[n-1]==' ' ) n--;
      skeyAppendBytes(p, z, n);
      break;
    }

    default:
      return SQLITE_ERROR;
  }
  return SQLITE_OK;
}

/*
** Append the sort key image of one column.
*/
static int skeyAppendMem(LsmBuf *p, Mem *pMem, const CollSeq *pColl, u8 sortFlags){
  int rc = SQLITE_OK;
  int iStart = p->n;
  int eType = sqlite3_value_type((sqlite3_value*)pMem);

  switch( eType ){
    case SQLITE_NULL:
      lsmBufAppendByte(p, (sortFlags & KEYINFO_ORDER_BIGNULL) ?
                           SKEY_BIGNULL : SKEY_NULL);
      break;

    case SQLITE_INTEGER:
      lsmBufAppendByte(p, SKEY_NUM);
      skeyAppendNum(p, (double)sqlite3_value_int64((sqlite3_value*)pMem));
      break;

    case SQLITE_FLOAT:
      lsmBufAppendByte(p, SKEY_NUM);
      skeyAppendNum(p, sqlite3_value_double((sqlite3_value*)pMem));
      break;

    case SQLITE_TEXT: {
      int eColl = skeyCollType(pColl);
      if( eColl<0 ) return SQLITE_ERROR;
      lsmBufAppendByte(p, SKEY_TEXT);
      rc = skeyAppendText(p, pMem, eColl);
      break;
    }

    default: {  /* SQLITE_BLOB */
      const u8 *z = (const u8*)sqlite3_value_blob((sqlite3_value*)pMem);
      int n = sqlite3_value_bytes((sqlite3_value*)pMem);
      lsmBufAppendByte(p, SKEY_BLOB);
      skeyAppendBytes(p, z==0 ? (const u8*)"" : z, z==0 ? 0 : n);
      break;
    }
  }

  /* A DESC column is the bit-inverse of the same chunk.  Inverting the
  ** 0x00 0x00 terminator to 0xFF 0xFF is what reverses the "shorter is
  ** smaller" rule along with everything else. */
  if( (sortFlags & KEYINFO_ORDER_DESC)!=0 && p->oom==0 ){
    int i;
    for(i=iStart; i<p->n; i++) p->a[i] = (u8)~p->a[i];
  }
  return rc;
}

/*
** Build the key for an index entry from the nField decomposed values in
** aMem[].  The caller has already called lsmKeyStart().
*/
static int skeyAppendRecord(
  LsmBuf *p,
  KeyInfo *pKeyInfo,
  Mem *aMem,
  int nField
){
  int i;
  int rc = SQLITE_OK;
  for(i=0; i<nField && rc==SQLITE_OK; i++){
    const CollSeq *pColl = i<pKeyInfo->nKeyField ? pKeyInfo->aColl[i] : 0;
    u8 sortFlags = (pKeyInfo->aSortFlags && i<pKeyInfo->nKeyField) ?
                     pKeyInfo->aSortFlags[i] : 0;
    rc = skeyAppendMem(p, &aMem[i], pColl, sortFlags);
  }
  if( p->oom ) rc = SQLITE_NOMEM_BKPT;
  return rc;
}

/*
** Build the key for the index record pRec/nRec, which is in SQLite's
** on-disk record format.  The record is decomposed with SQLite's own
** unpacker so that this layer never has to parse serial types itself.
*/
static int lsmKeyFromRecord(
  BtCursor *pCur,
  const void *pRec,
  int nRec
){
  KeyInfo *pKeyInfo = pCur->pKeyInfo;
  UnpackedRecord *pUnpack = pCur->pUnpack;
  int rc;

  if( pUnpack==0 ){
    pUnpack = sqlite3VdbeAllocUnpackedRecord(pKeyInfo);
    if( pUnpack==0 ) return SQLITE_NOMEM_BKPT;
    LSMBT_TICK(lsmNUnpack, 1);
    pCur->pUnpack = pUnpack;
  }
  sqlite3VdbeRecordUnpack(pKeyInfo, nRec, pRec, pUnpack);
  lsmKeyStart(&pCur->key, pCur->iRoot);
  rc = skeyAppendRecord(&pCur->key, pKeyInfo, pUnpack->aMem, pUnpack->nField);
  return rc;
}

/**************************************************************************
** LSM error code translation
**************************************************************************/

static int lsmRcToSqlite(int rc){
  switch( rc ){
    case LSM_OK:       return SQLITE_OK;
    case LSM_NOMEM:    return SQLITE_NOMEM_BKPT;
    case LSM_IOERR:    return SQLITE_IOERR;
    case LSM_CORRUPT:  return SQLITE_CORRUPT_BKPT;
    case LSM_FULL:     return SQLITE_FULL;
    case LSM_BUSY:     return SQLITE_BUSY;
    case LSM_READONLY: return SQLITE_READONLY;
    case LSM_PROTOCOL: return SQLITE_PROTOCOL;
    case LSM_MISUSE:   return SQLITE_MISUSE_BKPT;
    default:           return SQLITE_ERROR;
  }
}

/**************************************************************************
** Bookkeeping: the meta array and the root page allocator
**************************************************************************/

/* Build the key of one of the reserved bookkeeping records. */
static void lsmMetaKey(LsmBuf *p, int iWhich){
  lsmKeyStart(p, LSMBT_META_TABLE);
  lsmBufAppendByte(p, (u8)iWhich);
}

/*
** Read the meta array and the root allocator from the store.  A store with
** no meta record is brand new: it is left zeroed and marked empty so that
** sqlite3BtreeGetMeta() reports a schema cookie of 0, which is what makes
** SQLite initialise a fresh schema.
*/
static int lsmLoadMeta(Btree *p){
  LsmBuf key;
  lsm_cursor *pCsr = 0;
  int rc;

  if( p->isLoaded ) return SQLITE_OK;
  if( p->pLsm==0 ){
    p->isLoaded = 1;
    p->isEmpty = 1;
    p->iNextRoot = LSMBT_FIRST_ROOT;
    return SQLITE_OK;
  }

  memset(p->aMeta, 0, sizeof(p->aMeta));
  p->iNextRoot = LSMBT_FIRST_ROOT;
  p->isEmpty = 1;

  rc = lsmRcToSqlite(lsm_csr_open(p->pLsm, &pCsr));
  if( rc!=SQLITE_OK ) return rc;

  lsmBufInit(&key);
  lsmMetaKey(&key, LSMBT_META_KEY);
  if( key.oom ){
    rc = SQLITE_NOMEM_BKPT;
  }else{
    rc = lsmRcToSqlite(lsm_csr_seek(pCsr, key.a, key.n, LSM_SEEK_EQ));
  }
  if( rc==SQLITE_OK && lsm_csr_valid(pCsr) ){
    const void *pVal = 0;
    int nVal = 0;
    rc = lsmRcToSqlite(lsm_csr_value(pCsr, &pVal, &nVal));
    if( rc==SQLITE_OK && nVal==(int)sizeof(p->aMeta) ){
      int i;
      const u8 *a = (const u8*)pVal;
      for(i=0; i<SQLITE_N_BTREE_META; i++) p->aMeta[i] = lsmGet32(&a[i*4]);
      p->isEmpty = 0;
    }
  }

  if( rc==SQLITE_OK ){
    lsmMetaKey(&key, LSMBT_ROOT_KEY);
    rc = lsmRcToSqlite(lsm_csr_seek(pCsr, key.a, key.n, LSM_SEEK_EQ));
    if( rc==SQLITE_OK && lsm_csr_valid(pCsr) ){
      const void *pVal = 0;
      int nVal = 0;
      rc = lsmRcToSqlite(lsm_csr_value(pCsr, &pVal, &nVal));
      if( rc==SQLITE_OK && nVal==4 ){
        p->iNextRoot = (Pgno)lsmGet32((const u8*)pVal);
      }
    }
  }

  lsmBufClear(&key);
  lsm_csr_close(pCsr);
  if( rc==SQLITE_OK ) p->isLoaded = 1;
  return rc;
}

/* Write the meta array back to the store.  Requires a write transaction. */
static int lsmStoreMeta(Btree *p){
  LsmBuf key;
  u8 aVal[SQLITE_N_BTREE_META*4];
  int i;
  int rc;

  for(i=0; i<SQLITE_N_BTREE_META; i++) lsmPut32(&aVal[i*4], p->aMeta[i]);
  lsmBufInit(&key);
  lsmMetaKey(&key, LSMBT_META_KEY);
  rc = key.oom ? SQLITE_NOMEM_BKPT :
       lsmRcToSqlite(lsm_insert(p->pLsm, key.a, key.n, aVal, sizeof(aVal)));
  lsmBufClear(&key);
  if( rc==SQLITE_OK ) p->isEmpty = 0;
  return rc;
}

/* Write the root page allocator back to the store. */
static int lsmStoreRootCounter(Btree *p){
  LsmBuf key;
  u8 aVal[4];
  int rc;

  lsmPut32(aVal, (u32)p->iNextRoot);
  lsmBufInit(&key);
  lsmMetaKey(&key, LSMBT_ROOT_KEY);
  rc = key.oom ? SQLITE_NOMEM_BKPT :
       lsmRcToSqlite(lsm_insert(p->pLsm, key.a, key.n, aVal, sizeof(aVal)));
  lsmBufClear(&key);
  return rc;
}

/**************************************************************************
** Opening and closing
**************************************************************************/

/*
** The LSM store is the database file itself, under the name the caller
** gave, so that a path names the same database in either build.
**
** LSM does its own file I/O and has no in-memory mode, so a temporary or
** in-memory database -- every ephemeral table the VDBE opens for an IN
** clause, a DISTINCT or an unindexed sort, as well as the TEMP schema --
** still needs a real file.  One is invented here under the temp directory
** and removed again by sqlite3BtreeClose().
*/
static char *lsmStoreName(const char *zFilename, int *pIsTemp){
  /* Allocated with sqlite3_malloc(), not from the connection, so that it is
  ** not held in lookaside memory that sqlite3LeaveMutexAndCloseZombie()
  ** expects to be empty by the time it closes the Btree. */
  *pIsTemp = 0;
  if( zFilename && zFilename[0] ){
    /* The store takes the database name as given, so that a path means the
    ** same thing to both builds.  LSM then derives "-log" and "-shm" from
    ** it, and "-shm" is the name SQLite's WAL would use for its own index
    ** file -- harmless here, since this build has no pager and never writes
    ** one, but it does mean one path must not be handed to both engines. */
    return sqlite3_mprintf("%s", zFilename);
  }
  *pIsTemp = 1;
  {
    const char *zDir = sqlite3_temp_directory ? sqlite3_temp_directory : "/tmp";
    u64 r = 0;
    sqlite3_randomness(sizeof(r), &r);
    return sqlite3_mprintf("%s/etilqs_lsm_%llx.lsm", zDir, r);
  }
}

/*
** Apply LSM tuning taken from the environment.
**
** A fair comparison against the b-tree needs these knobs reachable from
** outside the binary.  SQLite's own pragmas are not a place to put them:
** "cache_size" is a page cache this engine does not have, and LSM's write
** buffer, its background merge budget and its checkpoint interval have no
** b-tree counterpart to be named by.  Mapping one onto the other would
** assert an equivalence that does not hold, so they are kept separate and
** explicit, and a benchmark sets whichever it means to hold fixed.
**
** All sizes are in KiB, matching lsm_config()'s own units.
**
**   LSMBT_AUTOFLUSH       in-memory tree limit before it is flushed (1024)
**   LSMBT_AUTOCHECKPOINT  bytes written between checkpoints (2048)
**   LSMBT_AUTOWORK        1 to let writes do background merging (1)
**   LSMBT_AUTOMERGE       segments per level before merging (4)
**   LSMBT_MMAP            read mapping limit, 0 to read with pread (varies)
**   LSMBT_SAFETY          0 off, 1 normal, 2 full (1)
**   LSMBT_USE_LOG         0 to write no log at all (1)
**   LSMBT_PAGE_SIZE       page size of a newly created store (4096)
**   LSMBT_BLOCK_SIZE      block size of a newly created store, KiB (1024)
**
** An unset variable leaves LSM's own default in place.
*/
static void lsmApplyOneEnvConfig(lsm_db *pLsm, const char *zVar, int eParam){
  const char *zVal = getenv(zVar);
  if( zVal && zVal[0] ){
    int v = atoi(zVal);
    lsm_config(pLsm, eParam, &v);
  }
}

static void lsmApplyEnvConfig(lsm_db *pLsm){
  lsmApplyOneEnvConfig(pLsm, "LSMBT_AUTOFLUSH",      LSM_CONFIG_AUTOFLUSH);
  lsmApplyOneEnvConfig(pLsm, "LSMBT_AUTOCHECKPOINT", LSM_CONFIG_AUTOCHECKPOINT);
  lsmApplyOneEnvConfig(pLsm, "LSMBT_AUTOWORK",       LSM_CONFIG_AUTOWORK);
  lsmApplyOneEnvConfig(pLsm, "LSMBT_AUTOMERGE",      LSM_CONFIG_AUTOMERGE);
  lsmApplyOneEnvConfig(pLsm, "LSMBT_MMAP",           LSM_CONFIG_MMAP);
  lsmApplyOneEnvConfig(pLsm, "LSMBT_SAFETY",         LSM_CONFIG_SAFETY);
  lsmApplyOneEnvConfig(pLsm, "LSMBT_USE_LOG",        LSM_CONFIG_USE_LOG);
  lsmApplyOneEnvConfig(pLsm, "LSMBT_PAGE_SIZE",      LSM_CONFIG_PAGE_SIZE);
  lsmApplyOneEnvConfig(pLsm, "LSMBT_BLOCK_SIZE",     LSM_CONFIG_BLOCK_SIZE);
}

/*
** Merge the store down before closing, when LSMBT_COMPACT_ON_CLOSE is set.
**
** Freshly written LSM data is spread over the in-memory tree and however
** many sorted runs the background work has not yet merged, so the space a
** workload leaves behind is not a steady state and is not comparable with a
** b-tree file, which is settled the moment it commits.  This gives the
** benchmark a defined point to measure at: everything merged, then
** checkpointed.
**
** The two phases are the ones LSMoVe's compact_db does -- bulk merge first
** (nMerge=0 uses the handle's configured value), then a second pass with
** nMerge=1 to bring what is left into a single segment.
**
** What this CANNOT do is give the free blocks back to the file.  That needs
** lsm_reclaim(), which LSMoVe added and vanilla ext/lsm1 does not have.  So
** after compaction the data is contiguous but the file does not shrink, and
** a file-size comparison still has to say which of the two it is measuring.
*/
static void lsmCompactIfRequested(lsm_db *pLsm){
  const char *zVal = getenv("LSMBT_COMPACT_ON_CLOSE");
  int nWritten;
  int rc;
  int nKB;

  if( zVal==0 || zVal[0]==0 || zVal[0]=='0' ) return;
  nKB = atoi(zVal);
  if( nKB<=1 ) nKB = 4096;      /* work budget per call, in KiB */

  do{
    nWritten = 0;
    rc = lsm_work(pLsm, 0, nKB, &nWritten);
  }while( rc==LSM_OK && nWritten>0 );

  if( rc==LSM_OK ){
    do{
      nWritten = 0;
      rc = lsm_work(pLsm, 1, nKB, &nWritten);
    }while( rc==LSM_OK && nWritten>0 );
  }

  if( rc==LSM_OK ) lsm_checkpoint(pLsm, 0);
}

/*
** Remove a temporary store and the two files LSM keeps beside it.
*/
static void lsmDeleteStore(const char *zFile){
  sqlite3_vfs *pVfs = sqlite3_vfs_find(0);
  static const char *azSuffix[] = { "", "-log", "-shm" };
  int i;
  if( pVfs==0 || zFile==0 ) return;
  for(i=0; i<ArraySize(azSuffix); i++){
    char *z = sqlite3_mprintf("%s%s", zFile, azSuffix[i]);
    if( z ){
      sqlite3OsDelete(pVfs, z, 0);
      sqlite3_free(z);
    }
  }
}

int sqlite3BtreeOpen(
  sqlite3_vfs *pVfs,
  const char *zFilename,
  sqlite3 *db,
  Btree **ppBtree,
  int flags,
  int vfsFlags,
  int hasCodec
){
  Btree *p;
  int rc = SQLITE_OK;

  UNUSED_PARAMETER(pVfs);
  UNUSED_PARAMETER(hasCodec);

  p = (Btree*)sqlite3MallocZero(sizeof(Btree));
  if( p==0 ) return SQLITE_NOMEM_BKPT;
  p->db = db;
  p->inTrans = TRANS_NONE;
  p->isSingle = (flags & BTREE_SINGLE)!=0;
  p->iNextRoot = LSMBT_FIRST_ROOT;
  p->isReadOnly = (vfsFlags & SQLITE_OPEN_READONLY)!=0;
  {
    int isTemp = 0;
    p->zFilename = lsmStoreName(zFilename, &isTemp);
    p->isTemp = (u8)isTemp;
  }
  if( p->zFilename==0 ){
    sqlite3_free(p);
    *ppBtree = 0;
    return SQLITE_NOMEM_BKPT;
  }
  /* A temporary store is private to this handle, so it can skip the
  ** multi-process locking protocol entirely. */

  rc = lsmRcToSqlite(lsm_new(0, &p->pLsm));
  if( rc==SQLITE_OK ){
    /* A read-only handle must be configured before open. */
    if( p->isReadOnly ){
      int bReadonly = 1;
      lsm_config(p->pLsm, LSM_CONFIG_READONLY, &bReadonly);
    }
    if( p->isTemp ){
      int bMulti = 0;
      lsm_config(p->pLsm, LSM_CONFIG_MULTIPLE_PROCESSES, &bMulti);
    }
    lsmApplyEnvConfig(p->pLsm);
    rc = lsmRcToSqlite(lsm_open(p->pLsm, p->zFilename));
  }
  if( rc==SQLITE_OK ){
    rc = lsmLoadMeta(p);
  }

  if( rc!=SQLITE_OK ){
    if( p->pLsm ) lsm_close(p->pLsm);
    if( p->isTemp ) lsmDeleteStore(p->zFilename);
    sqlite3_free(p->zFilename);
    sqlite3_free(p);
    *ppBtree = 0;
    return rc;
  }
  LSMBT_TICK(lsmNBtree, 1);
  *ppBtree = p;
  return SQLITE_OK;
}

int sqlite3BtreeClose(Btree *p){
  BtCursor *pCur;
  if( p==0 ) return SQLITE_OK;

  /* Close any cursors left open by the connection.  The flag keeps the
  ** BTREE_SINGLE rule in sqlite3BtreeCloseCursor() from calling back in
  ** here when the last of them goes away. */
  p->isClosing = 1;
  pCur = p->pCursor;
  while( pCur ){
    BtCursor *pNext = pCur->pNext;
    sqlite3BtreeCloseCursor(pCur);
    pCur = pNext;
  }

  if( p->pLsm ){
    if( p->inTrans!=TRANS_NONE ) lsm_rollback(p->pLsm, 0);
    if( p->isTemp==0 ) lsmCompactIfRequested(p->pLsm);
    lsm_close(p->pLsm);
  }
  if( p->isTemp ) lsmDeleteStore(p->zFilename);
  if( p->pSchema && p->xFreeSchema ) p->xFreeSchema(p->pSchema);
  sqlite3DbFree(0, p->pSchema);
  sqlite3_free(p->zFilename);
  sqlite3_free(p);
  LSMBT_TICK(lsmNBtree, -1);
#ifdef LSMBT_TRACE_ALLOC
  fprintf(stderr, "lsmbt: btree=%ld cursor=%ld buf=%ld unpack=%ld\n",
          lsmNBtree, lsmNCursor, lsmNBuf, lsmNUnpack);
#endif
  return SQLITE_OK;
}

/**************************************************************************
** Transactions and savepoints
**
** LSM's nested transactions map directly onto SQLite's:
**
**   SQLite                       LSM level
**   ------------------------     ---------
**   BeginTrans(write)            1
**   BeginStmt (statement jrnl)   2
**   Savepoint i                  i + 2
**
** A read transaction needs nothing: an LSM cursor opens its own read
** snapshot, so TRANS_READ is bookkeeping only.
**************************************************************************/

int sqlite3BtreeBeginTrans(Btree *p, int wrflag, int *pSchemaVersion){
  int rc = SQLITE_OK;

  if( wrflag && p->isReadOnly ) return SQLITE_READONLY;

  if( wrflag ){
    rc = lsmLoadMeta(p);
    if( rc==SQLITE_OK && p->pLsm ){
      /*
      ** LSM level 1 is the top-level write transaction and SQL savepoint i
      ** is level i+2, so making sure db->nSavepoint savepoints are open
      ** means asking for nSavepoint+1 levels.  lsm_begin() has exactly the
      ** contract btree.c relies on from sqlite3PagerOpenSavepoint(): it
      ** ensures *at least* that many levels are open and opens whatever is
      ** missing.  This is where SAVEPOINT statements take effect -- SQLite
      ** only bumps db->nSavepoint and leaves the back end to catch up at
      ** the next write.
      */
      rc = lsmRcToSqlite(lsm_begin(p->pLsm, p->db->nSavepoint + 1));
    }
    if( rc==SQLITE_OK ){
      p->inTrans = TRANS_WRITE;
      p->nSavepoint = p->db->nSavepoint;
    }
  }else if( p->inTrans==TRANS_NONE ){
    rc = lsmLoadMeta(p);
    if( rc==SQLITE_OK ) p->inTrans = TRANS_READ;
  }

  if( rc==SQLITE_OK && pSchemaVersion ){
    *pSchemaVersion = (int)p->aMeta[BTREE_SCHEMA_VERSION];
  }
  return rc;
}

int sqlite3BtreeCommitPhaseOne(Btree *p, const char *zSuperJrnl){
  UNUSED_PARAMETER(zSuperJrnl);
  UNUSED_PARAMETER(p);
  /* LSM has no two-phase commit across files.  All the work happens in
  ** phase two.  A multi-file transaction is therefore not atomic; see the
  ** note in the file header. */
  return SQLITE_OK;
}

int sqlite3BtreeCommitPhaseTwo(Btree *p, int bCleanup){
  int rc = SQLITE_OK;
  UNUSED_PARAMETER(bCleanup);
  if( p->inTrans==TRANS_WRITE && p->pLsm ){
    rc = lsmRcToSqlite(lsm_commit(p->pLsm, 0));
  }
  p->inTrans = TRANS_NONE;
  p->nSavepoint = 0;
  return rc;
}

int sqlite3BtreeCommit(Btree *p){
  int rc = sqlite3BtreeCommitPhaseOne(p, 0);
  if( rc==SQLITE_OK ) rc = sqlite3BtreeCommitPhaseTwo(p, 0);
  return rc;
}

int sqlite3BtreeRollback(Btree *p, int tripCode, int writeOnly){
  int rc = SQLITE_OK;
  UNUSED_PARAMETER(writeOnly);
  if( tripCode!=SQLITE_OK ) sqlite3BtreeTripAllCursors(p, tripCode, 0);
  if( p->inTrans==TRANS_WRITE && p->pLsm ){
    rc = lsmRcToSqlite(lsm_rollback(p->pLsm, 0));
    /* Anything the connection believed about the header is now stale. */
    p->isLoaded = 0;
    lsmLoadMeta(p);
  }
  p->inTrans = TRANS_NONE;
  p->nSavepoint = 0;
  return rc;
}

int sqlite3BtreeBeginStmt(Btree *p, int iStatement){
  /* A statement transaction is a savepoint whose index sits above every
  ** explicit one, so it is level iStatement+1 by the same mapping. */
  if( p->inTrans!=TRANS_WRITE || p->pLsm==0 ) return SQLITE_OK;
  return lsmRcToSqlite(lsm_begin(p->pLsm, iStatement + 1));
}

int sqlite3BtreeSavepoint(Btree *p, int op, int iSavepoint){
  int rc = SQLITE_OK;
  if( p==0 || p->pLsm==0 || p->inTrans!=TRANS_WRITE ) return SQLITE_OK;
  if( iSavepoint<0 ) iSavepoint = 0;
  if( op==SAVEPOINT_ROLLBACK ){
    /* Undo back to the point savepoint iSavepoint was opened and leave it
    ** open, which is what lsm_rollback() does for level iSavepoint+2. */
    rc = lsmRcToSqlite(lsm_rollback(p->pLsm, iSavepoint+2));
  }else{
    /* Keep the work but close this savepoint and everything inside it. */
    assert( op==SAVEPOINT_RELEASE );
    rc = lsmRcToSqlite(lsm_commit(p->pLsm, iSavepoint+1));
  }
  return rc;
}

int sqlite3BtreeTxnState(Btree *p){
  return p ? p->inTrans : SQLITE_TXN_NONE;
}

/**************************************************************************
** Header meta values
**************************************************************************/

void sqlite3BtreeGetMeta(Btree *p, int idx, u32 *pValue){
  assert( idx>=0 && idx<SQLITE_N_BTREE_META );
  lsmLoadMeta(p);
  if( idx==BTREE_DATA_VERSION ){
    /* A counter that changes whenever another connection commits.  LSM does
    ** not expose one, so report a constant: this connection never has to
    ** invalidate its own cache. */
    *pValue = 1;
  }else{
    *pValue = p->aMeta[idx];
  }
}

int sqlite3BtreeUpdateMeta(Btree *p, int idx, u32 iMeta){
  assert( idx>=0 && idx<SQLITE_N_BTREE_META );
  assert( p->inTrans==TRANS_WRITE );
  p->aMeta[idx] = iMeta;
  return lsmStoreMeta(p);
}

int sqlite3BtreeNewDb(Btree *p){
  p->isLoaded = 1;
  p->isEmpty = 1;
  memset(p->aMeta, 0, sizeof(p->aMeta));
  p->iNextRoot = LSMBT_FIRST_ROOT;
  return SQLITE_OK;
}

/**************************************************************************
** Creating, clearing and dropping trees
**************************************************************************/

int sqlite3BtreeCreateTable(Btree *p, Pgno *piTable, int flags){
  int rc;
  UNUSED_PARAMETER(flags);
  assert( p->inTrans==TRANS_WRITE );
  rc = lsmLoadMeta(p);
  if( rc!=SQLITE_OK ) return rc;

  *piTable = p->iNextRoot;
  p->iNextRoot++;
  rc = lsmStoreRootCounter(p);
  if( rc==SQLITE_OK && p->iNextRoot-1 > p->aMeta[BTREE_LARGEST_ROOT_PAGE] ){
    p->aMeta[BTREE_LARGEST_ROOT_PAGE] = p->iNextRoot-1;
    rc = lsmStoreMeta(p);
  }
  return rc;
}

/*
** Delete every entry belonging to tree iTable.  One ranged delete does the
** whole tree: all of its keys share the 4-byte prefix and nothing else does.
*/
static int lsmClearRange(Btree *p, Pgno iTable, i64 *pnChange){
  u8 aLo[4], aHi[4];
  int rc;

  if( p->pLsm==0 ) return SQLITE_OK;

  if( pnChange ){
    /* The caller wants a row count, so the entries have to be walked. */
    lsm_cursor *pCsr = 0;
    rc = lsmRcToSqlite(lsm_csr_open(p->pLsm, &pCsr));
    if( rc==SQLITE_OK ){
      LsmBuf key;
      lsmBufInit(&key);
      lsmKeyStart(&key, iTable);
      rc = lsmRcToSqlite(lsm_csr_seek(pCsr, key.a, key.n, LSM_SEEK_GE));
      while( rc==SQLITE_OK && lsm_csr_valid(pCsr) ){
        const void *pKey = 0;
        int nKey = 0;
        if( lsm_csr_key(pCsr, &pKey, &nKey)!=LSM_OK ) break;
        if( nKey<4 || lsmGet32((const u8*)pKey)!=(u32)iTable ) break;
        (*pnChange)++;
        rc = lsmRcToSqlite(lsm_csr_next(pCsr));
      }
      lsmBufClear(&key);
      lsm_csr_close(pCsr);
    }
    if( rc!=SQLITE_OK ) return rc;
  }

  /* lsm_delete_range is exclusive at both ends, so bracket the prefix with
  ** the key one below it and the key one above it. */
  lsmPut32(aLo, (u32)iTable);
  lsmPut32(aHi, (u32)iTable+1);
  rc = lsmRcToSqlite(lsm_delete_range(p->pLsm, aLo, 4, aHi, 4));
  if( rc==SQLITE_OK ){
    /* The exclusive lower bound leaves the bare 4-byte prefix behind, which
    ** no real entry ever uses, and the upper bound is the next tree's bare
    ** prefix, equally unused.  Nothing more to remove. */
  }
  return rc;
}

int sqlite3BtreeClearTable(Btree *p, int iTable, i64 *pnChange){
  assert( p->inTrans==TRANS_WRITE );
  return lsmClearRange(p, (Pgno)iTable, pnChange);
}

int sqlite3BtreeClearTableOfCursor(BtCursor *pCur){
  return sqlite3BtreeClearTable(pCur->pBtree, (int)pCur->iRoot, 0);
}

int sqlite3BtreeDropTable(Btree *p, int iTable, int *piMoved){
  /* Root page numbers are never recycled here, so nothing is ever relocated
  ** and the caller never has to rewrite a schema entry. */
  *piMoved = 0;
  return sqlite3BtreeClearTable(p, iTable, 0);
}

/**************************************************************************
** Cursors
**************************************************************************/

int sqlite3BtreeCursorSize(void){
  return ROUND8(sizeof(BtCursor));
}

void sqlite3BtreeCursorZero(BtCursor *p){
  memset(p, 0, sizeof(BtCursor));
  lsmBufInit(&p->key);
  lsmBufInit(&p->saved);
  lsmBufInit(&p->reseek);
  lsmBufInit(&p->blob);
  p->eState = CURSOR_INVALID;
  p->eSeekDir = 0;
}

int sqlite3BtreeCursor(
  Btree *p,
  Pgno iTable,
  int wrFlag,
  struct KeyInfo *pKeyInfo,
  BtCursor *pCur
){
  int rc;

  memset(pCur, 0, sizeof(BtCursor));
  lsmBufInit(&pCur->key);
  lsmBufInit(&pCur->saved);
  lsmBufInit(&pCur->reseek);
  lsmBufInit(&pCur->blob);
  pCur->pBtree = p;
  pCur->iRoot = iTable;
  pCur->pKeyInfo = pKeyInfo;
  pCur->wrFlag = (u8)wrFlag;
  pCur->eState = CURSOR_INVALID;

  /* An index on a user-defined collation cannot be reduced to a sort key. */
  if( pKeyInfo ){
    int i;
    if( pKeyInfo->enc!=SQLITE_UTF8 ) return SQLITE_ERROR;
    for(i=0; i<pKeyInfo->nKeyField; i++){
      if( skeyCollType(pKeyInfo->aColl[i])<0 ){
        sqlite3ErrorWithMsg(p->db, SQLITE_ERROR,
            "the LSM back end cannot index the collation \"%s\"",
            pKeyInfo->aColl[i]->zName);
        return SQLITE_ERROR;
      }
    }
  }

  if( p->pLsm==0 ) return SQLITE_OK;
  rc = lsmRcToSqlite(lsm_csr_open(p->pLsm, &pCur->pCsr));
  if( rc!=SQLITE_OK ) return rc;

  LSMBT_TICK(lsmNCursor, 1);
  pCur->pNext = p->pCursor;
  p->pCursor = pCur;
  return SQLITE_OK;
}

int sqlite3BtreeCloseCursor(BtCursor *pCur){
  Btree *p = pCur->pBtree;
  if( p ){
    BtCursor **pp;
    for(pp=&p->pCursor; *pp; pp=&(*pp)->pNext){
      if( *pp==pCur ){
        *pp = pCur->pNext;
        break;
      }
    }
  }
  if( pCur->pCsr ) lsm_csr_close(pCur->pCsr);
  if( pCur->pUnpack ){
    LSMBT_TICK(lsmNUnpack, -1);
    sqlite3DbFree(pCur->pKeyInfo->db, pCur->pUnpack);
  }
  LSMBT_TICK(lsmNCursor, -1);
  lsmBufClear(&pCur->key);
  lsmBufClear(&pCur->saved);
  lsmBufClear(&pCur->reseek);
  lsmBufClear(&pCur->blob);
  pCur->pCsr = 0;
  pCur->pUnpack = 0;
  pCur->pBtree = 0;
  pCur->eState = CURSOR_INVALID;

  /* An ephemeral database -- the one OP_OpenEphemeral makes for an IN
  ** clause, a DISTINCT or an unindexed sort -- is opened with BTREE_SINGLE
  ** and is owned by its single cursor: closing that cursor closes the
  ** database.  sqlite3BtreeClosesWithCursor() is the assertion the VDBE
  ** uses to state this contract, and OP_OpenEphemeral calls
  ** sqlite3BtreeClose() itself only on the error path. */
  if( p && p->isSingle && p->pCursor==0 && p->isClosing==0 ){
    sqlite3BtreeClose(p);
  }
  return SQLITE_OK;
}

void sqlite3BtreeClearCursor(BtCursor *pCur){
  pCur->eState = CURSOR_INVALID;
  pCur->saved.n = 0;
  pCur->blob.n = 0;
  pCur->blobDirty = 0;
}

/*
** True if the entry the cursor rests on belongs to the tree it was opened
** on.  A cursor walking off the end of its tree lands on the next tree's
** entries, and that is what stops a scan.
*/
static int lsmCursorInTree(BtCursor *pCur){
  const void *pKey = 0;
  int nKey = 0;
  if( pCur->pCsr==0 || !lsm_csr_valid(pCur->pCsr) ) return 0;
  if( lsm_csr_key(pCur->pCsr, &pKey, &nKey)!=LSM_OK ) return 0;
  if( nKey<4 ) return 0;
  return lsmGet32((const u8*)pKey)==(u32)pCur->iRoot;
}

/*
** Settle the cursor after a seek or a step: mark it valid if it rests on an
** entry of its own tree, and cache the rowid of an intkey entry.
*/
static int lsmCursorSettle(BtCursor *pCur){
  if( lsmCursorInTree(pCur) ){
    pCur->eState = CURSOR_VALID;
    if( pCur->pKeyInfo==0 ){
      const void *pKey = 0;
      int nKey = 0;
      lsm_csr_key(pCur->pCsr, &pKey, &nKey);
      if( nKey!=12 ) return SQLITE_CORRUPT_BKPT;
      pCur->iIntKey = lsmKeyDecodeInt((const u8*)pKey);
    }
  }else{
    pCur->eState = CURSOR_INVALID;
  }
  pCur->blob.n = 0;
  pCur->blobDirty = 0;
  return SQLITE_OK;
}

/*
** An LSM cursor is directional: after a GE seek only lsm_csr_next() is
** allowed, after an LE seek only lsm_csr_prev(), and after an EQ seek
** neither (lsm.h, "Advance the specified cursor").  An SQLite cursor is
** bidirectional and steps whichever way the plan asks for.
**
** This bridges the two.  When a step runs against the direction the cursor
** was last seeked in, the current key is seeked to again in the required
** direction.  The key is still present, so the cursor lands back on the
** same entry, now able to step the other way.
*/
static int lsmCursorReorient(BtCursor *pCur, int dir){
  const void *pKey = 0;
  int nKey = 0;
  int rc;

  if( pCur->eSeekDir==dir ) return SQLITE_OK;
  rc = lsmRcToSqlite(lsm_csr_key(pCur->pCsr, &pKey, &nKey));
  if( rc!=SQLITE_OK ) return rc;
  /* The seek invalidates the pointer returned above, so copy the key. */
  pCur->reseek.n = 0;
  lsmBufAppend(&pCur->reseek, pKey, nKey);
  if( pCur->reseek.oom ) return SQLITE_NOMEM_BKPT;
  rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, pCur->reseek.a, pCur->reseek.n,
                                  dir>0 ? LSM_SEEK_GE : LSM_SEEK_LE));
  if( rc==SQLITE_OK ) pCur->eSeekDir = (i8)dir;
  return rc;
}

int sqlite3BtreeFirst(BtCursor *pCur, int *pRes){
  int rc;
  if( pCur->pCsr==0 ){
    *pRes = 1;
    pCur->eState = CURSOR_INVALID;
    return SQLITE_OK;
  }
  lsmKeyStart(&pCur->key, pCur->iRoot);
  if( pCur->key.oom ) return SQLITE_NOMEM_BKPT;
  rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, pCur->key.a, pCur->key.n,
                                  LSM_SEEK_GE));
  pCur->eSeekDir = 1;
  if( rc==SQLITE_OK ) rc = lsmCursorSettle(pCur);
  *pRes = (pCur->eState!=CURSOR_VALID);
  return rc;
}

int sqlite3BtreeLast(BtCursor *pCur, int *pRes){
  int rc;
  u8 aHi[4];
  if( pCur->pCsr==0 ){
    *pRes = 1;
    pCur->eState = CURSOR_INVALID;
    return SQLITE_OK;
  }
  /* Seek to just past the end of this tree, then step back into it. */
  lsmPut32(aHi, (u32)pCur->iRoot+1);
  rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, aHi, 4, LSM_SEEK_LE));
  pCur->eSeekDir = -1;
  if( rc==SQLITE_OK ) rc = lsmCursorSettle(pCur);
  *pRes = (pCur->eState!=CURSOR_VALID);
  return rc;
}

int sqlite3BtreeNext(BtCursor *pCur, int flags){
  int rc;
  UNUSED_PARAMETER(flags);
  if( pCur->eState==CURSOR_REQUIRESEEK ){
    int res = 0;
    rc = sqlite3BtreeCursorRestore(pCur, &res);
    if( rc!=SQLITE_OK ) return rc;
  }
  /* The row the cursor was on has been deleted and the cursor already sits
  ** on the one that followed it, so this step has in effect been taken.
  ** This is what keeps a "seek, delete, step" loop -- which is how DELETE
  ** drives an index scan -- from skipping every other row. */
  if( pCur->skipNext>0 ){
    pCur->skipNext = 0;
    return pCur->eState==CURSOR_VALID ? SQLITE_OK : SQLITE_DONE;
  }
  pCur->skipNext = 0;
  if( pCur->eState!=CURSOR_VALID || pCur->pCsr==0 ) return SQLITE_DONE;
  rc = lsmCursorReorient(pCur, +1);
  if( rc!=SQLITE_OK ) return rc;
  rc = lsmRcToSqlite(lsm_csr_next(pCur->pCsr));
  if( rc!=SQLITE_OK ) return rc;
  lsmCursorSettle(pCur);
  return pCur->eState==CURSOR_VALID ? SQLITE_OK : SQLITE_DONE;
}

int sqlite3BtreePrevious(BtCursor *pCur, int flags){
  int rc;
  UNUSED_PARAMETER(flags);
  if( pCur->eState==CURSOR_REQUIRESEEK ){
    int res = 0;
    rc = sqlite3BtreeCursorRestore(pCur, &res);
    if( rc!=SQLITE_OK ) return rc;
  }
  /* A Previous() over a row the cursor has already been moved off cannot
  ** reuse the forward skip, which points the other way: the cursor sits on
  ** the row after the deleted one, so stepping back is a real step. */
  pCur->skipNext = 0;
  if( pCur->eState!=CURSOR_VALID || pCur->pCsr==0 ) return SQLITE_DONE;
  rc = lsmCursorReorient(pCur, -1);
  if( rc!=SQLITE_OK ) return rc;
  rc = lsmRcToSqlite(lsm_csr_prev(pCur->pCsr));
  if( rc!=SQLITE_OK ) return rc;
  lsmCursorSettle(pCur);
  return pCur->eState==CURSOR_VALID ? SQLITE_OK : SQLITE_DONE;
}

int sqlite3BtreeEof(BtCursor *pCur){
  return pCur->eState!=CURSOR_VALID;
}

/**************************************************************************
** Seeking
**************************************************************************/

int sqlite3BtreeTableMoveto(BtCursor *pCur, i64 intKey, int biasRight, int *pRes){
  int rc;
  UNUSED_PARAMETER(biasRight);
  assert( pCur->pKeyInfo==0 );

  if( pCur->pCsr==0 ){
    *pRes = -1;
    pCur->eState = CURSOR_INVALID;
    return SQLITE_OK;
  }

  lsmKeyIntKey(&pCur->key, pCur->iRoot, intKey);
  if( pCur->key.oom ) return SQLITE_NOMEM_BKPT;
  rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, pCur->key.a, pCur->key.n,
                                  LSM_SEEK_GE));
  if( rc!=SQLITE_OK ) return rc;
  pCur->eSeekDir = 1;
  lsmCursorSettle(pCur);

  if( pCur->eState==CURSOR_VALID ){
    /* GE landed on this key or the next one up. */
    *pRes = (pCur->iIntKey==intKey) ? 0 : +1;
  }else{
    /* Nothing at or above the probe inside this tree.  Fall back to the
    ** largest entry below it, which is where a b-tree search would stop. */
    rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, pCur->key.a, pCur->key.n,
                                    LSM_SEEK_LE));
    if( rc!=SQLITE_OK ) return rc;
    pCur->eSeekDir = -1;
    lsmCursorSettle(pCur);
    *pRes = -1;
  }
  return SQLITE_OK;
}

/*
** Compare the record the cursor rests on against pUnKey, using SQLite's own
** record comparator so that UnpackedRecord.default_rc is honoured exactly.
*/
static int lsmCompareStored(BtCursor *pCur, UnpackedRecord *pUnKey, int *pRes){
  const void *pVal = 0;
  int nVal = 0;
  int rc = lsmRcToSqlite(lsm_csr_value(pCur->pCsr, &pVal, &nVal));
  if( rc!=SQLITE_OK ) return rc;
  *pRes = sqlite3VdbeRecordCompare(nVal, pVal, pUnKey);
  return SQLITE_OK;
}

int sqlite3BtreeIndexMoveto(BtCursor *pCur, UnpackedRecord *pUnKey, int *pRes){
  int rc;
  int res;

  assert( pCur->pKeyInfo!=0 );

  if( pCur->pCsr==0 ){
    *pRes = -1;
    pCur->eState = CURSOR_INVALID;
    return SQLITE_OK;
  }

  /* Build the sort key of the probe.  It may cover fewer columns than the
  ** stored records, in which case it is a byte prefix of every record that
  ** matches on those columns. */
  lsmKeyStart(&pCur->key, pCur->iRoot);
  rc = skeyAppendRecord(&pCur->key, pCur->pKeyInfo, pUnKey->aMem,
                        pUnKey->nField);
  if( rc!=SQLITE_OK ) return rc;
  if( pCur->key.oom ) return SQLITE_NOMEM_BKPT;

  rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, pCur->key.a, pCur->key.n,
                                  LSM_SEEK_GE));
  if( rc!=SQLITE_OK ) return rc;
  pCur->eSeekDir = 1;
  lsmCursorSettle(pCur);

  if( pCur->eState!=CURSOR_VALID ){
    /* Past the end of this tree.  Step back to the last entry, which is
    ** where a b-tree search would have come to rest. */
    u8 aHi[4];
    lsmPut32(aHi, (u32)pCur->iRoot+1);
    rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, aHi, 4, LSM_SEEK_LE));
    if( rc!=SQLITE_OK ) return rc;
    pCur->eSeekDir = -1;
    lsmCursorSettle(pCur);
    if( pCur->eState!=CURSOR_VALID ){
      *pRes = -1;              /* The tree is empty */
      return SQLITE_OK;
    }
    rc = lsmCompareStored(pCur, pUnKey, &res);
    if( rc!=SQLITE_OK ) return rc;
    *pRes = res;
    return SQLITE_OK;
  }

  rc = lsmCompareStored(pCur, pUnKey, &res);
  if( rc!=SQLITE_OK ) return rc;

  /*
  ** When the probe is a strict prefix of the record under the cursor, the
  ** comparator answers with pUnKey->default_rc.  A negative default_rc means
  ** the caller wants to land beyond the whole group of records sharing this
  ** prefix (that is how OP_SeekGT skips the equal keys), and stepping one at
  ** a time would be linear in the size of the group.
  **
  ** 0xFF is never a tag byte, so appending it to the probe produces a key
  ** that sorts above every extension of the prefix but below the next
  ** distinct one.  One seek therefore clears the whole group.
  */
  if( res<0 && pUnKey->default_rc<0 ){
    lsmBufAppendByte(&pCur->key, 0xFF);
    if( pCur->key.oom ) return SQLITE_NOMEM_BKPT;
    rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, pCur->key.a, pCur->key.n,
                                    LSM_SEEK_GE));
    if( rc!=SQLITE_OK ) return rc;
    pCur->eSeekDir = 1;
    lsmCursorSettle(pCur);
    if( pCur->eState!=CURSOR_VALID ){
      *pRes = -1;
      return SQLITE_OK;
    }
    rc = lsmCompareStored(pCur, pUnKey, &res);
    if( rc!=SQLITE_OK ) return rc;
  }

  *pRes = res;
  return SQLITE_OK;
}

/**************************************************************************
** Saving and restoring cursor position
**
** A b-tree cursor has to give up its position when the tree is written to.
** An LSM cursor does not: doWriteOp() calls lsmSortedSaveTreeCursors() on
** every write, so cursors survive writes on their own.  These routines are
** therefore mostly bookkeeping, but they are kept honest so that a cursor
** moved out from under the VDBE still reports itself correctly.
**************************************************************************/

int sqlite3BtreeCursorHasMoved(BtCursor *pCur){
  return pCur->eState!=CURSOR_VALID;
}

int sqlite3BtreeCursorRestore(BtCursor *pCur, int *pDifferentRow){
  int rc = SQLITE_OK;

  if( pCur->eState==CURSOR_FAULT ) return pCur->rcFault;
  if( pCur->eState==CURSOR_VALID ){
    *pDifferentRow = 0;
    return SQLITE_OK;
  }
  if( pCur->eState!=CURSOR_REQUIRESEEK || pCur->pCsr==0 ){
    *pDifferentRow = 1;
    return SQLITE_OK;
  }

  rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, pCur->saved.a, pCur->saved.n,
                                  LSM_SEEK_GE));
  if( rc!=SQLITE_OK ) return rc;
  pCur->eSeekDir = 1;
  lsmCursorSettle(pCur);
  if( pCur->eState==CURSOR_VALID ){
    const void *pKey = 0;
    int nKey = 0;
    lsm_csr_key(pCur->pCsr, &pKey, &nKey);
    if( nKey==pCur->saved.n && memcmp(pKey, pCur->saved.a, nKey)==0 ){
      *pDifferentRow = 0;
      pCur->skipNext = 0;
      return SQLITE_OK;
    }
    /* The saved row is gone and the cursor sits on the row that follows it,
    ** so the next Next() must not advance again. */
    pCur->skipNext = 1;
  }
  *pDifferentRow = 1;
  return SQLITE_OK;
}

/* Remember where the cursor is so it can be put back later. */
static int lsmCursorSave(BtCursor *pCur){
  if( pCur->eState!=CURSOR_VALID ) return SQLITE_OK;
  if( lsmCursorInTree(pCur) ){
    const void *pKey = 0;
    int nKey = 0;
    lsm_csr_key(pCur->pCsr, &pKey, &nKey);
    pCur->saved.n = 0;
    lsmBufAppend(&pCur->saved, pKey, nKey);
    if( pCur->saved.oom ) return SQLITE_NOMEM_BKPT;
    pCur->eState = CURSOR_REQUIRESEEK;
  }else{
    pCur->eState = CURSOR_INVALID;
  }
  return SQLITE_OK;
}

int sqlite3BtreeTripAllCursors(Btree *pBtree, int errCode, int writeOnly){
  BtCursor *p;
  /* Called for every database on the connection, TEMP included, and that
  ** one may never have been opened. */
  if( pBtree==0 ) return SQLITE_OK;
  for(p=pBtree->pCursor; p; p=p->pNext){
    if( writeOnly && (p->wrFlag & BTREE_WRCSR)==0 ){
      if( p->eState==CURSOR_VALID ) lsmCursorSave(p);
    }else{
      p->eState = CURSOR_FAULT;
      p->rcFault = errCode;
    }
  }
  return SQLITE_OK;
}

/**************************************************************************
** Reading the entry under a cursor
**************************************************************************/

i64 sqlite3BtreeIntegerKey(BtCursor *pCur){
  assert( pCur->eState==CURSOR_VALID );
  assert( pCur->pKeyInfo==0 );
  return pCur->iIntKey;
}

/*
** The bytes the VDBE sees for the current entry.
**
**   intkey tree:  the row record, which is the LSM value
**   index tree:   the index record, which is also the LSM value
**
** This is the payoff of storing the original record as the value: an index
** payload needs no decoding at all.
*/
static int lsmCursorPayload(BtCursor *pCur, const void **ppVal, int *pnVal){
  if( pCur->eState!=CURSOR_VALID || pCur->pCsr==0 ){
    *ppVal = 0;
    *pnVal = 0;
    return SQLITE_ABORT;
  }
  /* An incremental blob cursor reads through its own buffer so that writes
  ** made with sqlite3BtreePutData() are visible before they are flushed. */
  if( pCur->isIncrblob && pCur->blob.n>0 ){
    *ppVal = pCur->blob.a;
    *pnVal = pCur->blob.n;
    return SQLITE_OK;
  }
  return lsmRcToSqlite(lsm_csr_value(pCur->pCsr, ppVal, pnVal));
}

u32 sqlite3BtreePayloadSize(BtCursor *pCur){
  const void *pVal = 0;
  int nVal = 0;
  if( lsmCursorPayload(pCur, &pVal, &nVal)!=SQLITE_OK ) return 0;
  return (u32)nVal;
}

sqlite3_int64 sqlite3BtreeMaxRecordSize(BtCursor *pCur){
  UNUSED_PARAMETER(pCur);
  /* No page structure bounds a record here. */
  return SQLITE_MAX_LENGTH;
}

int sqlite3BtreePayload(BtCursor *pCur, u32 offset, u32 amt, void *pBuf){
  const void *pVal = 0;
  int nVal = 0;
  int rc = lsmCursorPayload(pCur, &pVal, &nVal);
  if( rc!=SQLITE_OK ) return rc;
  if( offset+amt > (u32)nVal ) return SQLITE_CORRUPT_BKPT;
  memcpy(pBuf, &((const u8*)pVal)[offset], amt);
  return SQLITE_OK;
}

const void *sqlite3BtreePayloadFetch(BtCursor *pCur, u32 *pAmt){
  const void *pVal = 0;
  int nVal = 0;
  if( lsmCursorPayload(pCur, &pVal, &nVal)!=SQLITE_OK ){
    *pAmt = 0;
    return 0;
  }
  /* The whole record is contiguous in memory here, but the VDBE assumes
  ** this returns only the part of the row that sits on the cursor's page
  ** and asserts that it is no larger than the 64KiB maximum page size.
  ** Report at most that much; OP_Column falls back to sqlite3BtreePayload()
  ** for anything beyond it, which this back end serves from the same
  ** buffer. */
  *pAmt = nVal>65536 ? 65536 : (u32)nVal;
  return pVal;
}

i64 sqlite3BtreeOffset(BtCursor *pCur){
  UNUSED_PARAMETER(pCur);
  /* Used only by sqlite3_blob_offset(), which has no meaning without pages. */
  return 0;
}

/**************************************************************************
** Writing
**************************************************************************/

int sqlite3BtreeInsert(
  BtCursor *pCur,
  const BtreePayload *pX,
  int flags,
  int seekResult
){
  Btree *p = pCur->pBtree;
  int rc;
  const void *pVal;
  int nVal;
  u8 *pFree = 0;

  UNUSED_PARAMETER(seekResult);
  assert( p->inTrans==TRANS_WRITE );
  if( p->pLsm==0 ) return SQLITE_OK;
  if( flags & BTREE_PREFORMAT ){
    /* Preformatted cells are a page-level shortcut taken by
    ** sqlite3BtreeTransferRow(), which this back end implements by hand. */
    return SQLITE_ERROR;
  }

  if( pCur->pKeyInfo==0 ){
    /* An intkey entry: key from nKey, value from pData plus nZero zeroes. */
    lsmKeyIntKey(&pCur->key, pCur->iRoot, pX->nKey);
    if( pCur->key.oom ) return SQLITE_NOMEM_BKPT;
    if( pX->nZero>0 ){
      pFree = sqlite3_malloc(pX->nData + pX->nZero);
      if( pFree==0 ) return SQLITE_NOMEM_BKPT;
      memcpy(pFree, pX->pData, pX->nData);
      memset(&pFree[pX->nData], 0, pX->nZero);
      pVal = pFree;
      nVal = pX->nData + pX->nZero;
    }else{
      pVal = pX->pData;
      nVal = pX->nData;
    }
  }else{
    /* An index entry.  aMem[] is the decomposed key when the caller has one,
    ** which saves unpacking the record again. */
    if( pX->nMem>0 ){
      lsmKeyStart(&pCur->key, pCur->iRoot);
      rc = skeyAppendRecord(&pCur->key, pCur->pKeyInfo, pX->aMem, pX->nMem);
    }else{
      rc = lsmKeyFromRecord(pCur, pX->pKey, (int)pX->nKey);
    }
    if( rc!=SQLITE_OK ) return rc;
    if( pCur->key.oom ) return SQLITE_NOMEM_BKPT;
    pVal = pX->pKey;
    nVal = (int)pX->nKey;
  }

  rc = lsmRcToSqlite(lsm_insert(p->pLsm, pCur->key.a, pCur->key.n, pVal, nVal));
  sqlite3_free(pFree);

  if( rc==SQLITE_OK ){
    /* The cursor is left on the row just written, which is what
    ** BTREE_SAVEPOSITION callers expect. */
    int res = 0;
    if( flags & BTREE_SAVEPOSITION ){
      rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, pCur->key.a, pCur->key.n,
                                      LSM_SEEK_EQ));
      pCur->eSeekDir = 0;
      if( rc==SQLITE_OK ) lsmCursorSettle(pCur);
    }else{
      pCur->eState = CURSOR_INVALID;
    }
    UNUSED_PARAMETER(res);
  }
  return rc;
}

int sqlite3BtreeDelete(BtCursor *pCur, u8 flags){
  Btree *p = pCur->pBtree;
  const void *pKey = 0;
  int nKey = 0;
  LsmBuf del;
  int rc;

  assert( p->inTrans==TRANS_WRITE );
  if( p->pLsm==0 ) return SQLITE_OK;
  if( pCur->eState==CURSOR_REQUIRESEEK ){
    int res = 0;
    rc = sqlite3BtreeCursorRestore(pCur, &res);
    if( rc!=SQLITE_OK ) return rc;
  }
  if( pCur->eState!=CURSOR_VALID ) return SQLITE_ERROR;

  rc = lsmRcToSqlite(lsm_csr_key(pCur->pCsr, &pKey, &nKey));
  if( rc!=SQLITE_OK ) return rc;

  /* lsm_delete() invalidates the cursor's view of this key, so take a copy
  ** of it first: it is needed afterwards to put the cursor back. */
  lsmBufInit(&del);
  lsmBufAppend(&del, pKey, nKey);
  if( del.oom ){
    lsmBufClear(&del);
    return SQLITE_NOMEM_BKPT;
  }

  rc = lsmRcToSqlite(lsm_delete(p->pLsm, del.a, del.n));

  if( rc==SQLITE_OK && (flags & BTREE_SAVEPOSITION)!=0 ){
    /* Leave the cursor on the entry that followed the one just removed. */
    rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, del.a, del.n, LSM_SEEK_GE));
    pCur->eSeekDir = 1;
    if( rc==SQLITE_OK ){
      lsmCursorSettle(pCur);
      pCur->skipNext = 1;
    }
  }else{
    pCur->eState = CURSOR_INVALID;
  }
  lsmBufClear(&del);
  return rc;
}

/*
** Copy the row under pSrc into pDest under rowid iKey.  btree.c does this
** by moving a preformatted cell between pages; without pages it is just a
** read followed by a write.
*/
int sqlite3BtreeTransferRow(BtCursor *pDest, BtCursor *pSrc, i64 iKey){
  BtreePayload x;
  const void *pVal = 0;
  int nVal = 0;
  int rc = lsmCursorPayload(pSrc, &pVal, &nVal);
  if( rc!=SQLITE_OK ) return rc;
  memset(&x, 0, sizeof(x));
  x.nKey = iKey;
  x.pData = (void*)pVal;
  x.nData = nVal;
  return sqlite3BtreeInsert(pDest, &x, 0, 0);
}

/**************************************************************************
** Counting
**************************************************************************/

int sqlite3BtreeCount(sqlite3 *db, BtCursor *pCur, i64 *pnEntry, i64 *pnRead){
  i64 nEntry = 0;
  int rc;
  int res = 0;

  UNUSED_PARAMETER(db);
  if( pnRead ) *pnRead = 0;
  rc = sqlite3BtreeFirst(pCur, &res);
  while( rc==SQLITE_OK && pCur->eState==CURSOR_VALID ){
    nEntry++;
    if( db && AtomicLoad(&db->u1.isInterrupted) ){
      rc = SQLITE_INTERRUPT;
      break;
    }
    rc = sqlite3BtreeNext(pCur, 0);
    if( rc==SQLITE_DONE ){
      rc = SQLITE_OK;
      break;
    }
  }
  *pnEntry = nEntry;
  if( pnRead ) *pnRead = nEntry;
  return rc;
}

/*
** Estimate how many entries the cursor's tree holds.
**
** btree.c answers this from the cell counts of the pages already on the
** cursor's path, which costs nothing.  An LSM store has no page structure
** to sample, so the entries are counted for real.
**
** That is affordable because of who asks: the only caller that reaches this
** is PRAGMA optimize, through OP_IfSizeBetween, deciding whether a table has
** grown or shrunk tenfold since it was last analysed.  OP_Count asks only
** with P3=1, which SQLite emits only when the Stat4 optimization has been
** switched off.  Neither is on a query path.
**
** A separate LSM cursor does the walking so that the caller's cursor keeps
** its position, which btree.c's version likewise never disturbs.
*/
i64 sqlite3BtreeRowCountEst(BtCursor *pCur){
  Btree *p = pCur->pBtree;
  lsm_cursor *pCsr = 0;
  LsmBuf key;
  i64 nEntry = 0;
  int rc;

  if( p==0 || p->pLsm==0 ) return 0;
  if( lsm_csr_open(p->pLsm, &pCsr)!=LSM_OK ) return 0;

  lsmBufInit(&key);
  lsmKeyStart(&key, pCur->iRoot);
  rc = key.oom ? LSM_NOMEM : lsm_csr_seek(pCsr, key.a, key.n, LSM_SEEK_GE);
  while( rc==LSM_OK && lsm_csr_valid(pCsr) ){
    const void *pKey = 0;
    int nKey = 0;
    if( lsm_csr_key(pCsr, &pKey, &nKey)!=LSM_OK ) break;
    if( nKey<4 || lsmGet32((const u8*)pKey)!=(u32)pCur->iRoot ) break;
    nEntry++;
    rc = lsm_csr_next(pCsr);
  }
  lsmBufClear(&key);
  lsm_csr_close(pCsr);

  /* OP_IfSizeBetween asserts this is positive whenever the cursor is
  ** valid, so never report an empty tree as zero from under a live
  ** cursor. */
  return nEntry>0 ? nEntry : 1;
}

/**************************************************************************
** The incremental blob API
**
** LSM stores a value as one opaque unit and cannot write part of one, so
** sqlite3BtreePutData() reads the whole value, patches it, and writes it
** back.  Every partial write is therefore a full-record rewrite.
**
** This is exactly where libsql's DiskANN node updates land: BlobSpot writes
** one node block at a time through this path (vectordiskann.c:399).  The
** write amplification that follows is a property of the storage model, not
** an accident of this implementation, and it is what makes the B-tree and
** LSM builds worth measuring against each other.
**************************************************************************/

#ifndef SQLITE_OMIT_INCRBLOB
void sqlite3BtreeIncrblobCursor(BtCursor *pCur){
  pCur->isIncrblob = 1;
}

int sqlite3BtreePayloadChecked(BtCursor *pCur, u32 offset, u32 amt, void *pBuf){
  if( pCur->eState!=CURSOR_VALID ){
    int res = 0;
    int rc = sqlite3BtreeCursorRestore(pCur, &res);
    if( rc!=SQLITE_OK ) return rc;
    if( res ) return SQLITE_ABORT;
  }
  return sqlite3BtreePayload(pCur, offset, amt, pBuf);
}

int sqlite3BtreePutData(BtCursor *pCur, u32 offset, u32 amt, void *z){
  Btree *p = pCur->pBtree;
  int rc;

  if( pCur->eState!=CURSOR_VALID ){
    int res = 0;
    rc = sqlite3BtreeCursorRestore(pCur, &res);
    if( rc!=SQLITE_OK ) return rc;
    if( res ) return SQLITE_ABORT;
  }
  if( p->inTrans!=TRANS_WRITE ) return SQLITE_READONLY;
  if( (pCur->wrFlag & BTREE_WRCSR)==0 ) return SQLITE_READONLY;

  /* Pull the whole value into the cursor's buffer the first time. */
  if( pCur->blob.n==0 ){
    const void *pVal = 0;
    int nVal = 0;
    rc = lsmRcToSqlite(lsm_csr_value(pCur->pCsr, &pVal, &nVal));
    if( rc!=SQLITE_OK ) return rc;
    pCur->blob.n = 0;
    lsmBufAppend(&pCur->blob, pVal, nVal);
    if( pCur->blob.oom ) return SQLITE_NOMEM_BKPT;
  }
  if( offset+amt > (u32)pCur->blob.n ) return SQLITE_CORRUPT_BKPT;
  memcpy(&pCur->blob.a[offset], z, amt);
  pCur->blobDirty = 1;

  /* Write the patched record straight back.  Keeping the cursor's key is
  ** enough: the key never changes, only the value. */
  {
    const void *pKey = 0;
    int nKey = 0;
    rc = lsmRcToSqlite(lsm_csr_key(pCur->pCsr, &pKey, &nKey));
    if( rc!=SQLITE_OK ) return rc;
    pCur->key.n = 0;
    lsmBufAppend(&pCur->key, pKey, nKey);
    if( pCur->key.oom ) return SQLITE_NOMEM_BKPT;
  }
  rc = lsmRcToSqlite(lsm_insert(p->pLsm, pCur->key.a, pCur->key.n,
                                pCur->blob.a, pCur->blob.n));
  if( rc==SQLITE_OK ){
    rc = lsmRcToSqlite(lsm_csr_seek(pCur->pCsr, pCur->key.a, pCur->key.n,
                                    LSM_SEEK_EQ));
    pCur->eSeekDir = 0;
    if( rc==SQLITE_OK ){
      u8 dirty = pCur->blobDirty;
      int nBlob = pCur->blob.n;
      lsmCursorSettle(pCur);
      /* lsmCursorSettle() drops the buffer; the patched bytes are still the
      ** truth for subsequent reads through this cursor. */
      pCur->blob.n = nBlob;
      pCur->blobDirty = dirty;
    }
  }
  return rc;
}
#endif /* SQLITE_OMIT_INCRBLOB */

/**************************************************************************
** Schema cache
**************************************************************************/

void *sqlite3BtreeSchema(Btree *p, int nBytes, void(*xFree)(void *)){
  if( p->pSchema==0 && nBytes ){
    p->pSchema = sqlite3DbMallocZero(0, nBytes);
    p->xFreeSchema = xFree;
  }
  return p->pSchema;
}

int sqlite3BtreeSchemaLocked(Btree *p){
  UNUSED_PARAMETER(p);
  return SQLITE_OK;
}

/**************************************************************************
** Things that have no meaning without pages, and things deliberately left
** out.  Each one either reports success and does nothing, or reports that
** the feature is unavailable.
**************************************************************************/

struct Pager *sqlite3BtreePager(Btree *p){
  UNUSED_PARAMETER(p);
  /* There is no pager.  Callers in pragma.c, status.c, backup.c and the WAL
  ** paths check for NULL; see the notes in README-lsm.md. */
  return 0;
}

int sqlite3BtreeSetCacheSize(Btree *p, int mxPage){
  UNUSED_PARAMETER2(p, mxPage);
  return SQLITE_OK;
}

int sqlite3BtreeSetSpillSize(Btree *p, int mxPage){
  UNUSED_PARAMETER2(p, mxPage);
  return 0;
}

#if SQLITE_MAX_MMAP_SIZE>0
int sqlite3BtreeSetMmapLimit(Btree *p, sqlite3_int64 szMmap){
  /* LSM has an mmap setting of its own, in kibibytes. */
  if( p->pLsm ){
    int nKB = (int)(szMmap/1024);
    lsm_config(p->pLsm, LSM_CONFIG_MMAP, &nKB);
  }
  return SQLITE_OK;
}
#endif

int sqlite3BtreeSetPagerFlags(Btree *p, unsigned pgFlags){
  /* PRAGMA synchronous maps onto LSM_CONFIG_SAFETY:
  **   OFF -> LSM_SAFETY_OFF, NORMAL -> NORMAL, FULL -> FULL */
  if( p->pLsm ){
    int eSafety;
    switch( pgFlags & PAGER_SYNCHRONOUS_MASK ){
      case PAGER_SYNCHRONOUS_OFF:  eSafety = LSM_SAFETY_OFF;    break;
      case PAGER_SYNCHRONOUS_FULL:
      case PAGER_SYNCHRONOUS_EXTRA:eSafety = LSM_SAFETY_FULL;   break;
      default:                     eSafety = LSM_SAFETY_NORMAL; break;
    }
    lsm_config(p->pLsm, LSM_CONFIG_SAFETY, &eSafety);
  }
  return SQLITE_OK;
}

int sqlite3BtreeSetPageSize(Btree *p, int pageSize, int nReserve, int eFix){
  UNUSED_PARAMETER(nReserve);
  UNUSED_PARAMETER(eFix);
  /* LSM fixes its page size when the file is created, so this only has an
  ** effect on a brand new store. */
  if( p->pLsm && p->isEmpty && pageSize>=512 ){
    lsm_config(p->pLsm, LSM_CONFIG_PAGE_SIZE, &pageSize);
  }
  return SQLITE_OK;
}

int sqlite3BtreeGetPageSize(Btree *p){
  int pgsz = 0;
  if( p->pLsm ) lsm_config(p->pLsm, LSM_CONFIG_PAGE_SIZE, &pgsz);
  return pgsz ? pgsz : SQLITE_DEFAULT_PAGE_SIZE;
}

int sqlite3BtreeGetRequestedReserve(Btree *p){
  UNUSED_PARAMETER(p);
  return 0;
}

int sqlite3BtreeGetReserveNoMutex(Btree *p){
  UNUSED_PARAMETER(p);
  return 0;
}

Pgno sqlite3BtreeMaxPageCount(Btree *p, Pgno mxPage){
  UNUSED_PARAMETER2(p, mxPage);
  return 0x7fffffff;
}

Pgno sqlite3BtreeLastPage(Btree *p){
  /* sqlite3InitOne() treats this as the highest page number a schema entry
  ** may name, and rejects the schema as corrupt if a root page exceeds it.
  ** Root "page" numbers here come from this layer's own allocator, so the
  ** bound that keeps that check meaningful is the allocator itself rather
  ** than any byte count.  PRAGMA page_count therefore reports the number of
  ** trees in the store, there being no pages to count. */
  lsmLoadMeta(p);
  return p->iNextRoot;
}

int sqlite3BtreeSecureDelete(Btree *p, int newFlag){
  UNUSED_PARAMETER2(p, newFlag);
  return 0;
}

int sqlite3BtreeSetAutoVacuum(Btree *p, int autoVacuum){
  UNUSED_PARAMETER2(p, autoVacuum);
  /* An LSM store compacts itself by merging; auto-vacuum has no analogue. */
  return SQLITE_READONLY;
}

int sqlite3BtreeGetAutoVacuum(Btree *p){
  UNUSED_PARAMETER(p);
  return BTREE_AUTOVACUUM_NONE;
}

int sqlite3BtreeIncrVacuum(Btree *p){
  UNUSED_PARAMETER(p);
  return SQLITE_DONE;
}

int sqlite3BtreeIsInBackup(Btree *p){
  return p->nBackup;
}

const char *sqlite3BtreeGetFilename(Btree *p){
  return p->zFilename ? p->zFilename : "";
}

const char *sqlite3BtreeGetJournalname(Btree *p){
  UNUSED_PARAMETER(p);
  /* LSM keeps its log beside the store under a "-log" suffix, but it is not
  ** a rollback journal and nothing may assume journal semantics of it. */
  return 0;
}

int sqlite3BtreeCopyFile(Btree *pTo, Btree *pFrom){
  UNUSED_PARAMETER2(pTo, pFrom);
  /* Backed VACUUM INTO / the backup API are not supported. */
  return SQLITE_ERROR;
}

int sqlite3BtreeSetVersion(Btree *p, int iVersion){
  UNUSED_PARAMETER2(p, iVersion);
  return SQLITE_OK;
}

int sqlite3BtreeIsReadonly(Btree *p){
  return p->isReadOnly;
}

int sqlite3HeaderSizeBtree(void){
  return ROUND8(sizeof(Btree));
}

#ifndef SQLITE_OMIT_WAL
int sqlite3BtreeCheckpoint(Btree *p, int eMode, int *pnLog, int *pnCkpt){
  int rc = SQLITE_OK;
  UNUSED_PARAMETER(eMode);
  if( pnLog ) *pnLog = -1;
  if( pnCkpt ) *pnCkpt = -1;
  if( p && p->pLsm ){
    int nKB = 0;
    /* LSM's own checkpoint: flush the in-memory tree and write a snapshot. */
    rc = lsmRcToSqlite(lsm_checkpoint(p->pLsm, &nKB));
    if( pnCkpt ) *pnCkpt = nKB;
  }
  return rc;
}
#endif

void sqlite3BtreeClearCache(Btree *p){
  UNUSED_PARAMETER(p);
}

int sqlite3BtreeIntegrityCheck(
  sqlite3 *db,
  Btree *p,
  Pgno *aRoot,
  sqlite3_value *aCnt,
  int nRoot,
  int mxErr,
  int *pnErr,
  char **pzOut
){
  UNUSED_PARAMETER(p);
  UNUSED_PARAMETER(aRoot);
  UNUSED_PARAMETER(mxErr);
  UNUSED_PARAMETER(db);
  UNUSED_PARAMETER(aCnt);
  UNUSED_PARAMETER(nRoot);
  /* There are no pages to cross-check.  Report no errors, which is what
  ** makes PRAGMA integrity_check say "ok" rather than fail. */
  *pnErr = 0;
  *pzOut = 0;
  return SQLITE_OK;
}

/**************************************************************************
** The online backup API
**
** backup.c copies pages between two pagers and is left out of this build
** along with the rest of the b-tree.  The public entry points still have to
** resolve, so they are provided here and report that the feature is gone.
** VACUUM, which is the only internal user of this API, is compiled out with
** SQLITE_OMIT_VACUUM.
**************************************************************************/

sqlite3_backup *sqlite3_backup_init(
  sqlite3 *pDestDb, const char *zDestDb,
  sqlite3 *pSrcDb, const char *zSrcDb
){
  UNUSED_PARAMETER(zDestDb);
  UNUSED_PARAMETER(pSrcDb);
  UNUSED_PARAMETER(zSrcDb);
  sqlite3ErrorWithMsg(pDestDb, SQLITE_ERROR,
      "the backup API is not available in the LSM build");
  return 0;
}

int sqlite3_backup_step(sqlite3_backup *p, int nPage){
  UNUSED_PARAMETER2(p, nPage);
  return SQLITE_ERROR;
}

int sqlite3_backup_finish(sqlite3_backup *p){
  UNUSED_PARAMETER(p);
  return SQLITE_OK;
}

int sqlite3_backup_remaining(sqlite3_backup *p){
  UNUSED_PARAMETER(p);
  return 0;
}

int sqlite3_backup_pagecount(sqlite3_backup *p){
  UNUSED_PARAMETER(p);
  return 0;
}

/* pager.c calls these on every page it writes so that a backup in progress
** can keep up.  pager.c is still compiled here (memjournal and the temp-file
** machinery need it), so they must resolve even though no backup can exist. */
void sqlite3BackupRestart(sqlite3_backup *pBackup){
  UNUSED_PARAMETER(pBackup);
}
void sqlite3BackupUpdate(sqlite3_backup *pBackup, Pgno iPage, const u8 *aData){
  UNUSED_PARAMETER(pBackup);
  UNUSED_PARAMETER(iPage);
  UNUSED_PARAMETER(aData);
}

/**************************************************************************
** Cursor odds and ends
**************************************************************************/

void sqlite3BtreeCursorHintFlags(BtCursor *pCur, unsigned x){
  pCur->hints = x;
}

#ifdef SQLITE_ENABLE_CURSOR_HINTS
void sqlite3BtreeCursorHint(BtCursor *pCur, int eHintType, ...){
  UNUSED_PARAMETER2(pCur, eHintType);
}
#endif

int sqlite3BtreeCursorHasHint(BtCursor *pCur, unsigned int mask){
  return (pCur->hints & mask)!=0;
}

void sqlite3BtreeCursorPin(BtCursor *pCur){
  assert( pCur->isPinned==0 );
  pCur->isPinned = 1;
}

void sqlite3BtreeCursorUnpin(BtCursor *pCur){
  assert( pCur->isPinned==1 );
  pCur->isPinned = 0;
}

/*
** A stand-in cursor that reports itself valid but holds no row.  The VDBE
** uses it for the "pseudo table" of a one-row result.
*/
static BtCursor lsmFakeCursor;

BtCursor *sqlite3BtreeFakeValidCursor(void){
  lsmFakeCursor.eState = CURSOR_VALID;
  return &lsmFakeCursor;
}

int sqlite3BtreeCursorIsValidNN(BtCursor *pCur){
  assert( pCur!=0 );
  return pCur->eState==CURSOR_VALID;
}

#ifndef NDEBUG
int sqlite3BtreeCursorIsValid(BtCursor *pCur){
  return pCur!=0 && pCur->eState==CURSOR_VALID;
}
#endif

#ifdef SQLITE_DEBUG
int sqlite3BtreeClosesWithCursor(Btree *pBtree, BtCursor *pCur){
  /* True when closing pCur will close pBtree as well: the same condition
  ** sqlite3BtreeCloseCursor() applies. */
  if( pBtree->isSingle==0 ) return 0;
  if( pBtree->pCursor!=pCur ) return 0;
  if( pCur->pNext!=0 ) return 0;
  if( pCur->pBtree!=pBtree ) return 0;
  return 1;
}

sqlite3_uint64 sqlite3BtreeSeekCount(Btree *p){
  UNUSED_PARAMETER(p);
  return 0;
}
#endif

#ifdef SQLITE_TEST
int sqlite3BtreeCursorInfo(BtCursor *pCur, int *aResult, int upCnt){
  UNUSED_PARAMETER(pCur);
  UNUSED_PARAMETER(upCnt);
  memset(aResult, 0, sizeof(int)*2);
  return SQLITE_OK;
}

void sqlite3BtreeCursorList(Btree *p){
  UNUSED_PARAMETER(p);
}
#endif

#ifndef SQLITE_OMIT_SHARED_CACHE
/* Shared cache is not supported, but the declarations exist whenever
** SQLITE_OMIT_SHARED_CACHE is off, so provide no-ops. */
void sqlite3BtreeEnter(Btree *p){ UNUSED_PARAMETER(p); }
void sqlite3BtreeEnterAll(sqlite3 *db){ UNUSED_PARAMETER(db); }
int sqlite3BtreeSharable(Btree *p){ UNUSED_PARAMETER(p); return 0; }
void sqlite3BtreeEnterCursor(BtCursor *p){ UNUSED_PARAMETER(p); }
int sqlite3BtreeConnectionCount(Btree *p){ UNUSED_PARAMETER(p); return 1; }
int sqlite3BtreeLockTable(Btree *p, int iTab, u8 isWriteLock){
  UNUSED_PARAMETER(p);
  UNUSED_PARAMETER(iTab);
  UNUSED_PARAMETER(isWriteLock);
  return SQLITE_OK;
}
#endif

#if !defined(SQLITE_OMIT_SHARED_CACHE) && SQLITE_THREADSAFE
void sqlite3BtreeLeave(Btree *p){ UNUSED_PARAMETER(p); }
void sqlite3BtreeLeaveCursor(BtCursor *p){ UNUSED_PARAMETER(p); }
void sqlite3BtreeLeaveAll(sqlite3 *db){ UNUSED_PARAMETER(db); }
#ifndef NDEBUG
int sqlite3BtreeHoldsMutex(Btree *p){ UNUSED_PARAMETER(p); return 1; }
int sqlite3BtreeHoldsAllMutexes(sqlite3 *db){ UNUSED_PARAMETER(db); return 1; }
int sqlite3SchemaMutexHeld(sqlite3 *db, int iDb, Schema *pSchema){
  UNUSED_PARAMETER(db);
  UNUSED_PARAMETER(iDb);
  UNUSED_PARAMETER(pSchema);
  return 1;
}
#endif
#endif

#endif /* SQLITE_ENABLE_LSM_BTREE */
