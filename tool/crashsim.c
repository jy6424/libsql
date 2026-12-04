/*
** A VFS that simulates power loss, and a driver that runs a SQL script
** under it.
**
** Why this exists
** ---------------
** The crash tests this project had were "kill -9 in the middle of a run".
** That kills the process and leaves the kernel page cache alone, so every
** byte that reached pwrite() survives the crash.  Any write ordering is
** therefore indistinguishable from any other: a protocol that writes a
** commit marker before the data it commits passes such a test every time.
** The delta log's compaction is exactly such a protocol - records, sync,
** generation stamp, sync - and none of those 140 trials could tell whether
** the order was right.
**
** Method
** ------
** Writes pass straight through to the real file, so the read path needs no
** help, and the byte range of every write is remembered.  A sync forgets the
** ranges of that file: those bytes are on the device for good.  A simulated
** crash overwrites every range still remembered - in any file - with a
** pattern, syncs that, and _exit()s.
**
** So what survives a crash here is exactly what was synced, which is what a
** power failure guarantees and nothing more.  It is stricter than reality in
** one direction: a write that happened to reach the device anyway is
** destroyed too.  For a safety test that is the right direction to err, and
** being stricter is the point - the weaker test already passes.
**
** Garbling rather than dropping is deliberate.  A dropped write leaves the
** previous content, which is often still self-consistent; a garbled one is
** not, so anything that depends on a checksum to notice gets to notice.
**
** What it cannot do: reorder.  Two writes between the same pair of syncs
** either both survive or both die, where a real device may keep one.  So
** this proves a protocol wrong, never right.
**
** Use
** ---
**   crashsim DB < script.sql
**
** Environment:
**
**   LIBSQL_CRASH_FILE=<substring>   count operations only on files whose
**                                   name contains this.  "dlog2" targets the
**                                   slot a compaction is building.
**   LIBSQL_CRASH_SYNC=<n>           crash just before the n'th sync
**   LIBSQL_CRASH_WRITE=<n>          crash just after the n'th write
**   LIBSQL_CRASH_REPORT=1           print the operation counts at exit, so a
**                                   sweep knows how far n can go
**
** With no crash point set it runs the script and reports, which is how the
** sweep finds its bounds.
*/
#include "sqlite3.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef sqlite3_int64 i64;

typedef struct CrashRange CrashRange;
struct CrashRange {
  i64 iOff;
  int nByte;
};

typedef struct CrashFile CrashFile;
struct CrashFile {
  sqlite3_file base;              /* Must be first */
  sqlite3_file *pReal;            /* The file this wraps */
  char *zName;                    /* Its name, for LIBSQL_CRASH_FILE */
  CrashRange *aUnsync;            /* Written since the last sync */
  int nUnsync;
  int nAlloc;
  CrashFile *pNext;               /* All open files */
};

static struct {
  sqlite3_vfs *pOrig;             /* The real VFS */
  CrashFile *pList;               /* Every open file */
  const char *zFile;              /* LIBSQL_CRASH_FILE, or 0 for all */
  int nSyncAt;                    /* LIBSQL_CRASH_SYNC */
  int nWriteAt;                   /* LIBSQL_CRASH_WRITE */
  int nSync;                      /* Syncs counted so far */
  int nWrite;                     /* Writes counted so far */
  int bReport;
} g;

/*
** Does this file take part in the counting?  A crash destroys unsynced
** writes to every file regardless - a power failure is not selective - but
** the operation being counted down to has to be one specific file's, or the
** number means nothing.
*/
static int crashCounts(CrashFile *p){
  if( g.zFile==0 ) return 1;
  return p->zName!=0 && strstr(p->zName, g.zFile)!=0;
}

/*
** Destroy everything not on the device and leave.
*/
static void crashNow(const char *zWhy){
  CrashFile *p;
  unsigned char aJunk[4096];
  memset(aJunk, 0xa5, sizeof(aJunk));
  fprintf(stderr, "crashsim: %s (syncs=%d writes=%d)\n",
          zWhy, g.nSync, g.nWrite);
  for(p=g.pList; p; p=p->pNext){
    int i;
    for(i=0; i<p->nUnsync; i++){
      i64 iOff = p->aUnsync[i].iOff;
      int nLeft = p->aUnsync[i].nByte;
      while( nLeft>0 ){
        int n = nLeft<(int)sizeof(aJunk) ? nLeft : (int)sizeof(aJunk);
        p->pReal->pMethods->xWrite(p->pReal, aJunk, n, iOff);
        iOff += n;
        nLeft -= n;
      }
    }
    if( p->nUnsync>0 ){
      fprintf(stderr, "crashsim:   %s: %d ranges lost\n",
              p->zName ? p->zName : "?", p->nUnsync);
      /* The damage itself has to be on the device, or the next process
      ** reads the bytes we were pretending never arrived. */
      p->pReal->pMethods->xSync(p->pReal, SQLITE_SYNC_NORMAL);
    }
  }
  fflush(stderr);
  _exit(1);
}

static int crashClose(sqlite3_file *pFile){
  CrashFile *p = (CrashFile*)pFile;
  CrashFile **pp;
  int rc = p->pReal->pMethods->xClose(p->pReal);
  for(pp=&g.pList; *pp; pp=&(*pp)->pNext){
    if( *pp==p ){ *pp = p->pNext; break; }
  }
  sqlite3_free(p->aUnsync);
  sqlite3_free(p->zName);
  sqlite3_free(p->pReal);
  p->pReal = 0;
  return rc;
}

static int crashRead(sqlite3_file *pFile, void *zBuf, int iAmt, i64 iOfst){
  CrashFile *p = (CrashFile*)pFile;
  return p->pReal->pMethods->xRead(p->pReal, zBuf, iAmt, iOfst);
}

static int crashWrite(
  sqlite3_file *pFile,
  const void *zBuf,
  int iAmt,
  i64 iOfst
){
  CrashFile *p = (CrashFile*)pFile;
  int rc = p->pReal->pMethods->xWrite(p->pReal, zBuf, iAmt, iOfst);
  if( rc==SQLITE_OK ){
    if( p->nUnsync>=p->nAlloc ){
      int nNew = p->nAlloc ? p->nAlloc*2 : 64;
      CrashRange *aNew = (CrashRange*)sqlite3_realloc64(
          p->aUnsync, (sqlite3_uint64)nNew*sizeof(CrashRange));
      if( aNew==0 ) return SQLITE_NOMEM;
      p->aUnsync = aNew;
      p->nAlloc = nNew;
    }
    p->aUnsync[p->nUnsync].iOff = iOfst;
    p->aUnsync[p->nUnsync].nByte = iAmt;
    p->nUnsync++;
    if( crashCounts(p) ){
      g.nWrite++;
      if( g.nWriteAt>0 && g.nWrite==g.nWriteAt ) crashNow("after write");
    }
  }
  return rc;
}

static int crashTruncate(sqlite3_file *pFile, i64 size){
  CrashFile *p = (CrashFile*)pFile;
  int i, j;
  int rc = p->pReal->pMethods->xTruncate(p->pReal, size);
  /* Bytes past the new end are gone whatever happens next, so there is
  ** nothing left to garble there.  A range straddling the end keeps only
  ** the part that is still in the file. */
  for(i=j=0; i<p->nUnsync; i++){
    if( p->aUnsync[i].iOff >= size ) continue;
    if( p->aUnsync[i].iOff + p->aUnsync[i].nByte > size ){
      p->aUnsync[i].nByte = (int)(size - p->aUnsync[i].iOff);
    }
    p->aUnsync[j++] = p->aUnsync[i];
  }
  p->nUnsync = j;
  return rc;
}

static int crashSync(sqlite3_file *pFile, int flags){
  CrashFile *p = (CrashFile*)pFile;
  int rc;
  if( crashCounts(p) ){
    g.nSync++;
    if( g.nSyncAt>0 && g.nSync==g.nSyncAt ) crashNow("before sync");
  }
  rc = p->pReal->pMethods->xSync(p->pReal, flags);
  if( rc==SQLITE_OK ) p->nUnsync = 0;
  return rc;
}

static int crashFileSize(sqlite3_file *pFile, i64 *pSize){
  CrashFile *p = (CrashFile*)pFile;
  return p->pReal->pMethods->xFileSize(p->pReal, pSize);
}
static int crashLock(sqlite3_file *pFile, int eLock){
  CrashFile *p = (CrashFile*)pFile;
  return p->pReal->pMethods->xLock(p->pReal, eLock);
}
static int crashUnlock(sqlite3_file *pFile, int eLock){
  CrashFile *p = (CrashFile*)pFile;
  return p->pReal->pMethods->xUnlock(p->pReal, eLock);
}
static int crashCheckReservedLock(sqlite3_file *pFile, int *pResOut){
  CrashFile *p = (CrashFile*)pFile;
  return p->pReal->pMethods->xCheckReservedLock(p->pReal, pResOut);
}
static int crashFileControl(sqlite3_file *pFile, int op, void *pArg){
  CrashFile *p = (CrashFile*)pFile;
  int rc = p->pReal->pMethods->xFileControl(p->pReal, op, pArg);
  if( op==SQLITE_FCNTL_VFSNAME && rc==SQLITE_OK ){
    *(char**)pArg = sqlite3_mprintf("crashsim/%z", *(char**)pArg);
  }
  return rc;
}
static int crashSectorSize(sqlite3_file *pFile){
  CrashFile *p = (CrashFile*)pFile;
  return p->pReal->pMethods->xSectorSize(p->pReal);
}
static int crashDeviceCharacteristics(sqlite3_file *pFile){
  CrashFile *p = (CrashFile*)pFile;
  /* Whatever the host claims, minus any promise that would let SQLite skip
  ** a sync.  The point of this VFS is that only a sync makes bytes durable,
  ** so it must not also say that some writes are durable without one. */
  int c = p->pReal->pMethods->xDeviceCharacteristics(p->pReal);
  return c & ~(SQLITE_IOCAP_SAFE_APPEND | SQLITE_IOCAP_SEQUENTIAL
               | SQLITE_IOCAP_POWERSAFE_OVERWRITE);
}
static int crashShmMap(sqlite3_file *pFile, int iPg, int szPg, int b, void volatile **pp){
  CrashFile *p = (CrashFile*)pFile;
  return p->pReal->pMethods->xShmMap(p->pReal, iPg, szPg, b, pp);
}
static int crashShmLock(sqlite3_file *pFile, int offset, int n, int flags){
  CrashFile *p = (CrashFile*)pFile;
  return p->pReal->pMethods->xShmLock(p->pReal, offset, n, flags);
}
static void crashShmBarrier(sqlite3_file *pFile){
  CrashFile *p = (CrashFile*)pFile;
  p->pReal->pMethods->xShmBarrier(p->pReal);
}
static int crashShmUnmap(sqlite3_file *pFile, int deleteFlag){
  CrashFile *p = (CrashFile*)pFile;
  return p->pReal->pMethods->xShmUnmap(p->pReal, deleteFlag);
}

static const sqlite3_io_methods crashMethods = {
  2,                            /* iVersion */
  crashClose,
  crashRead,
  crashWrite,
  crashTruncate,
  crashSync,
  crashFileSize,
  crashLock,
  crashUnlock,
  crashCheckReservedLock,
  crashFileControl,
  crashSectorSize,
  crashDeviceCharacteristics,
  crashShmMap,
  crashShmLock,
  crashShmBarrier,
  crashShmUnmap,
  0,                            /* xFetch */
  0                             /* xUnfetch */
};

static int crashOpen(
  sqlite3_vfs *pVfs,
  const char *zName,
  sqlite3_file *pFile,
  int flags,
  int *pOutFlags
){
  CrashFile *p = (CrashFile*)pFile;
  int rc;
  memset(p, 0, sizeof(*p));
  p->pReal = (sqlite3_file*)sqlite3_malloc(g.pOrig->szOsFile);
  if( p->pReal==0 ) return SQLITE_NOMEM;
  memset(p->pReal, 0, g.pOrig->szOsFile);
  rc = g.pOrig->xOpen(g.pOrig, zName, p->pReal, flags, pOutFlags);
  if( rc!=SQLITE_OK ){
    sqlite3_free(p->pReal);
    p->pReal = 0;
    return rc;
  }
  if( zName ) p->zName = sqlite3_mprintf("%s", zName);
  p->base.pMethods = &crashMethods;
  p->pNext = g.pList;
  g.pList = p;
  return SQLITE_OK;
}

static int crashDelete(sqlite3_vfs *pVfs, const char *zPath, int dirSync){
  return g.pOrig->xDelete(g.pOrig, zPath, dirSync);
}
static int crashAccess(sqlite3_vfs *pVfs, const char *zPath, int flags, int *pRes){
  return g.pOrig->xAccess(g.pOrig, zPath, flags, pRes);
}
static int crashFullPathname(sqlite3_vfs *pVfs, const char *zPath, int n, char *zOut){
  return g.pOrig->xFullPathname(g.pOrig, zPath, n, zOut);
}
static int crashRandomness(sqlite3_vfs *pVfs, int n, char *zOut){
  return g.pOrig->xRandomness(g.pOrig, n, zOut);
}
static int crashSleep(sqlite3_vfs *pVfs, int microseconds){
  return g.pOrig->xSleep(g.pOrig, microseconds);
}
static int crashCurrentTime(sqlite3_vfs *pVfs, double *p){
  return g.pOrig->xCurrentTime(g.pOrig, p);
}
static int crashGetLastError(sqlite3_vfs *pVfs, int n, char *z){
  return g.pOrig->xGetLastError(g.pOrig, n, z);
}
static int crashCurrentTimeInt64(sqlite3_vfs *pVfs, i64 *p){
  return g.pOrig->xCurrentTimeInt64(g.pOrig, p);
}

static sqlite3_vfs crashVfs = {
  2,                            /* iVersion */
  sizeof(CrashFile),            /* szOsFile */
  1024,                         /* mxPathname, replaced below */
  0,                            /* pNext */
  "crashsim",                   /* zName */
  0,                            /* pAppData */
  crashOpen,
  crashDelete,
  crashAccess,
  crashFullPathname,
  0, 0, 0, 0,                   /* dl* - not needed */
  crashRandomness,
  crashSleep,
  crashCurrentTime,
  crashGetLastError,
  crashCurrentTimeInt64,
  0                             /* xSetSystemCall ... */
};

static int crashVfsRegister(void){
  const char *z;
  g.pOrig = sqlite3_vfs_find(0);
  if( g.pOrig==0 ) return SQLITE_ERROR;
  crashVfs.mxPathname = g.pOrig->mxPathname;
  z = getenv("LIBSQL_CRASH_FILE");
  if( z && z[0] ) g.zFile = z;
  z = getenv("LIBSQL_CRASH_SYNC");
  if( z ) g.nSyncAt = atoi(z);
  z = getenv("LIBSQL_CRASH_WRITE");
  if( z ) g.nWriteAt = atoi(z);
  z = getenv("LIBSQL_CRASH_REPORT");
  if( z ) g.bReport = atoi(z);
  return sqlite3_vfs_register(&crashVfs, 1);
}

int main(int argc, char **argv){
  sqlite3 *db = 0;
  char *zSql;
  char *zErr = 0;
  size_t nSql = 0, nAlloc = 1<<16;
  int rc;

  if( argc<2 ){
    fprintf(stderr, "usage: %s DB < script.sql\n", argv[0]);
    return 2;
  }
  if( crashVfsRegister()!=SQLITE_OK ){
    fprintf(stderr, "crashsim: cannot register the VFS\n");
    return 2;
  }
  zSql = (char*)malloc(nAlloc);
  if( zSql==0 ) return 2;
  for(;;){
    size_t n = fread(zSql+nSql, 1, nAlloc-nSql-1, stdin);
    nSql += n;
    if( nSql+1<nAlloc ) break;
    nAlloc *= 2;
    zSql = (char*)realloc(zSql, nAlloc);
    if( zSql==0 ) return 2;
  }
  zSql[nSql] = 0;

  rc = sqlite3_open(argv[1], &db);
  if( rc!=SQLITE_OK ){
    fprintf(stderr, "crashsim: open: %s\n", sqlite3_errmsg(db));
    return 2;
  }
  rc = sqlite3_exec(db, zSql, 0, 0, &zErr);
  if( rc!=SQLITE_OK ){
    fprintf(stderr, "crashsim: %s\n", zErr ? zErr : sqlite3_errmsg(db));
  }
  sqlite3_close(db);
  if( g.bReport ){
    fprintf(stderr, "crashsim: syncs=%d writes=%d (no crash)\n",
            g.nSync, g.nWrite);
  }
  free(zSql);
  return rc==SQLITE_OK ? 0 : 1;
}
