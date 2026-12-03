// SPDX-License-Identifier: MIT

#ifndef LIBSQL_PAGE_HEADER_H
#define LIBSQL_PAGE_HEADER_H

typedef struct sqlite3_pcache_page sqlite3_pcache_page;
typedef struct Pager Pager;
typedef struct libsql_pghdr PgHdr;
typedef struct PCache PCache;

/*
** Every page in the cache is controlled by an instance of the following
** structure.
*/
struct libsql_pghdr {
  sqlite3_pcache_page *pPage;    /* Pcache object page handle */
  void *pData;                   /* Page data */
  void *pExtra;                  /* Extra content */
  PCache *pCache;                /* PRIVATE: Cache that owns this page */
  PgHdr *pDirty;                 /* Transient list of dirty sorted by pgno */
  Pager *pPager;                 /* The pager this page is part of */
  unsigned int pgno;             /* Page number for this page */
  unsigned int pageHash;         /* Hash of page content */
  unsigned short flags;          /* PGHDR flags defined below */
  /* What changed in this page, for physiological logging - see the PagerDelta
  ** comment in pager.c.  Held inline rather than behind a pointer because a
  ** page outlives the transaction that wrote it: anything allocated per
  ** transaction and freed at its end would leave this header pointing at
  ** released memory, and plogGen could not then be read to find that out.
  ** plogNRange is meaningless unless plogGen is the pager's current
  ** generation; plogWhole and an empty range list both mean the whole page. */
  unsigned int plogGen;          /* Transaction these ranges describe */
  unsigned char plogWhole;       /* Log the whole page, ignore the ranges */
  unsigned char plogNRange;      /* Pairs in plogRange */
  /* Reserved bytes at the end of this page, as the pager knows them, or 0
  ** when the log is not keeping a page LSN.  Non-zero says two things: the
  ** last 8 of those bytes are the log's to stamp and are already declared as
  ** a range, and replay must treat the page as having this much reserved so
  ** the btree routines see the same usable size the writer did. */
  unsigned char plogReserve;
  /* True when this page's content was filled from the database file or the
  ** WAL, rather than zeroed because the page is new or was fetched with
  ** PAGER_GET_NOCONTENT.  A declared range may only be diverted into the
  ** delta table on a page for which this holds: the table keeps the changed
  ** bytes and nothing else, so the rest of the page has to be recoverable by
  ** reading it, and a zeroed page is not what a later read would return.
  ** See PagerDeltaTable in pager.c. */
  unsigned char pdeltaOnDisk;
  /* Set while this page is on a frame list only to carry a delta record:
  ** the ranges declared on it are to be logged for durability, but the frame
  ** is not a page version.  It is not indexed, not chained, and never
  ** applied by the checkpoint.  See PagerDeltaTable in pager.c and
  ** PLOG_PT_DELTA in plog.c. */
  unsigned char plogNoIndex;
  unsigned short plogNOp;        /* Operation records held for this page */
  unsigned short plogRange[2*8]; /* {offset, length} pairs */
  /* Head and tail of this page's operation records, as offsets into the
  ** pager's arena - see pagerOpAppend() in pager.c.  Offsets rather than
  ** pointers because the arena is reallocated as it grows, and zero means
  ** "none" because the arena never puts a record at offset zero.  Like the
  ** ranges above, meaningless unless plogGen is the current generation. */
  unsigned int plogOpFirst;
  unsigned int plogOpLast;
  unsigned int plogOpBytes;      /* Payload bytes in them, capped at a page */
  unsigned int plogPreImg;       /* Verify builds: the page before the
                                 ** transaction touched it, as an offset into
                                 ** the pager's pre-image arena, or 0 */

  /**********************************************************************
  ** Elements above, except pCache, are public.  All that follow are 
  ** private to pcache.c and should not be accessed by other modules.
  ** pCache is grouped with the public elements for efficiency.
  */
  unsigned long long nRef;       /* Number of users of this page */
  PgHdr *pDirtyNext;             /* Next element in list of dirty pages */
  PgHdr *pDirtyPrev;             /* Previous element in list of dirty pages */
                          /* NB: pDirtyNext and pDirtyPrev are undefined if the
                          ** PgHdr object is not dirty */
};

typedef struct libsql_pghdr libsql_pghdr;

#endif // LIBSQL_PAGE_HEADER_H
