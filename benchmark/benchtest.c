#include "../parse.h"
#include "../opcodes.h"
#include "../src/sqliteInt.h"
#include "assert.h"
#include "stdbool.h"
#include "ctype.h"
#include "string.h"
#include "stdarg.h"
#include "time.h"
#include "sys/stat.h"

#define eprintf(...) fprintf(stderr, __VA_ARGS__)
#define ensure(condition, ...) { if (!(condition)) { eprintf(__VA_ARGS__); exit(1); } }

/*
** clock() counts processor time, so it stops while the thread waits on
** storage - exactly the part a filesystem experiment is about.  Both are
** recorded from here on: the gap between them is the I/O wait.
*/
/*
** Checkpoint trigger keyed on the log's size in bytes - see where
** LIBSQL_BENCH_WALMB is read.  gWalPeak is reported at the end: a budget
** the run never reached is not the budget it was measured under, and it
** looks exactly like one.
*/
static sqlite3_int64 gWalLimit = 0;        /* bytes, 0 = trigger on frames */
static int gFrameLimit = SQLITE_DEFAULT_WAL_AUTOCHECKPOINT;
static sqlite3_int64 gWalPeak = 0;
static char gWalPath[4096];

/* sqlite3_wal_hook() replaces the hook that implements
** wal_autocheckpoint, so one hook has to serve both triggers.  It runs on
** every arm, which is what makes the peak comparable across them. */
static int walSizeHook(void *pUnused, sqlite3 *db, const char *zDb, int nFrame){
  struct stat st;
  (void)pUnused;
  if( stat(gWalPath, &st)==0 && st.st_size>gWalPeak ) gWalPeak = st.st_size;
  if( gWalLimit > 0 ){
    if( st.st_size >= gWalLimit ) sqlite3_wal_checkpoint(db, zDb);
  }else if( gFrameLimit > 0 && nFrame >= gFrameLimit ){
    sqlite3_wal_checkpoint(db, zDb);
  }
  return SQLITE_OK;
}

static double wallNow(void){
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec*1e-9;
}

/*
** The mean hides what matters.  A foreground cleaning stall is rare and
** large: a hundred 300ms stalls over 100k inserts add 300us to a 4.6ms
** mean - indistinguishable from noise - while being the whole of what the
** caller feels.  They separate out here as a second bump and nowhere else.
**
** Bucket b holds [2^b, 2^(b+1)) microseconds, so a percentile is only ever
** the bucket it lands in.  That is enough to tell a 400us insert from a
** 300ms stall, which is the only distinction being asked for.
*/
#define LAT_NBUCKET 32
static long long aLat[LAT_NBUCKET];
static long long nLat = 0;
static double mxLat = 0.0;

static void latAdd(double seconds){
  double us = seconds*1e6;
  int b = 0;
  while( us >= 2.0 && b < LAT_NBUCKET-1 ){ us /= 2.0; b++; }
  aLat[b]++;
  nLat++;
  if( seconds > mxLat ) mxLat = seconds;
}

static double latPct(double p){
  long long want = (long long)(nLat*p), seen = 0;
  int b;
  for(b = 0; b < LAT_NBUCKET; b++){
    seen += aLat[b];
    if( seen >= want ) return (double)(1LL<<b);
  }
  return 0.0;
}

static void latReport(void){
  int b, lo = -1, hi = 0;
  if( nLat == 0 ) return;
  for(b = 0; b < LAT_NBUCKET; b++){
    if( aLat[b] ){ if( lo < 0 ) lo = b; hi = b; }
  }
  printf("  latency: p50=%.0fus p99=%.0fus p99.9=%.0fus max=%.0fus\n",
         latPct(0.50), latPct(0.99), latPct(0.999), mxLat*1e6);
  for(b = lo; b <= hi; b++){
    if( aLat[b] == 0 ) continue;
    printf("    >=%10lldus %lld\n", 1LL<<b, aLat[b]);
  }
}

static void latReset(void){
  memset(aLat, 0, sizeof(aLat));
  nLat = 0;
  mxLat = 0.0;
}

int create_query_template(char* query, char* template, char** parameters, int* lengths, int* types) {
  bool in_quote = false; 
  bool in_digit = false;
  bool in_token = false;
  int parameter = 0;
  char* parameter_start = 0;

  if (strncmp(query, "INSERT", 6) != 0 && strncmp(query, "SELECT", 6) != 0) {
    return 0;
  }
  for (; *query != '\0'; query++) {
    if (*query == '\'') {
      if (!in_quote) {
        parameter_start = query;
      } else if (in_quote && (query - parameter_start < 3 || strncmp(query - 3, "idx", 3) != 0)){
        *(template++) = '?';
        parameters[parameter] = parameter_start + 1;
        lengths[parameter] = query - parameter_start - 1;
        types[parameter] = 1;
        parameter++;
      } else {
        while( query - parameter_start >= 0 ){
          *(template++) = *(parameter_start++);
        }
      }
      in_quote = !in_quote;
      continue;
    }
    if (in_quote) {
      continue;
    }
    if( isalpha(*query) || isdigit(*query) && in_token ){
      in_token = true;
      *(template++) = *query;
      continue;
    }
    if (isdigit(*query)) {
      if (!in_digit) {
        parameter_start = query;
      }
      in_digit = true;
      continue;
    }
    if (in_digit) {
      *(template++) = '?';
      parameters[parameter] = parameter_start;
      lengths[parameter] = query - parameter_start + 1;
      types[parameter] = 0;
      parameter++;
    }
    in_token = false;
    in_digit = false;
    *(template++) = *query;
  }
  *(template++) = '\0';
  return parameter;
}

int get_int(char* s, int length) {
  char buffer[32];
  strncpy(buffer, s, length + 1);
  return atoi(buffer); 
}

int main(int argc, char* argv[]) {
  ensure(argc == 3, "provide path to the query file and db file\n");
  FILE* queries_f = fopen(argv[1], "r");
  ensure(queries_f != NULL, "failed to open queries file\n");
  printf("open queries file at %s\n", argv[1]);

  sqlite3* db;
  int rc = sqlite3_open(argv[2], &db);
  ensure(rc == 0, "failed to open db: rc=%d\n", rc);
  printf("open sqlite db at '%s'\n", argv[2]);

  /* Page LSNs live in reserved bytes at the end of every page, so the room
  ** has to be claimed before the database file takes shape.  Same env var the
  ** pager reads, so the arms that do not want LSNs are untouched. */
  if( getenv("LIBSQL_PLOG_LSN") != NULL && getenv("LIBSQL_PLOG_LSN")[0] != '0' ){
    int nReserve = 8;
    rc = sqlite3_file_control(db, "main", SQLITE_FCNTL_RESERVE_BYTES, &nReserve);
    ensure(rc == 0, "failed to reserve bytes for page LSN: rc=%d\n", rc);
    nReserve = -1;
    sqlite3_file_control(db, "main", SQLITE_FCNTL_RESERVE_BYTES, &nReserve);
    printf("page LSN on, reserved bytes = %d\n", nReserve);
  }

  /* The checkpoint window is the single largest term in device writes - a
  ** sweep of it moved them 549MB to 147MB on one 2,000 vector build - so it
  ** has to be an arm, not a property of the workload file.  Setting it by
  ** PRAGMA inside the .sql would mean a separate copy of a multi-hundred-MB
  ** file per window, and pushing those to a phone is the slow part of the
  ** experiment. */
  {
    const char *zCkpt = getenv("LIBSQL_BENCH_AUTOCKPT");
    if( zCkpt != NULL && zCkpt[0] != 0 ) gFrameLimit = atoi(zCkpt);
  }

  /* Checkpoint on the size of the log, not on the number of frames in it.
  **
  ** wal_autocheckpoint counts frames.  That is the same as counting bytes
  ** only while frames are a fixed size, which they are in a physical WAL
  ** and are not in a physiological one: here a frame runs from about 80
  ** bytes to a full page.  At 130,000 frames the physical log is 536MB and
  ** the physiological one is 68MB, so the two are not being asked to live
  ** within the same budget, and on a phone the budget is bytes.
  **
  ** So LIBSQL_BENCH_WALMB replaces the frame trigger with a size trigger.
  ** The hook stats the log; once per commit is nothing against the commit
  ** itself, and it is exact, which deriving bytes from a frame count
  ** cannot be. */
  {
    const char *zWalMB = getenv("LIBSQL_BENCH_WALMB");
    if( zWalMB != NULL && zWalMB[0] != 0 ){
      gWalLimit = (sqlite3_int64)atoi(zWalMB) * 1024 * 1024;
    }
    snprintf(gWalPath, sizeof(gWalPath), "%s-wal", argv[2]);
    sqlite3_wal_hook(db, walSizeHook, NULL);
    if( gWalLimit > 0 ){
      fprintf(stderr, "bench: checkpoint at wal >= %lld MB\n",
              (long long)(gWalLimit/1024/1024));
    }else{
      fprintf(stderr, "bench: checkpoint at %d frames\n", gFrameLimit);
    }
  }


  char line[65536 * 32];
  char template[65536 * 32];
  char* parameters[16];
  int parameter_lengths[16];
  int parameter_types[16];

  /* Both are read before they are first written: prepared by the strcmp that
  ** decides whether to re-prepare, statement by the finalize that follows. */
  sqlite3_stmt* statement = NULL;
  char prepared[65536 * 32];
  prepared[0] = '\0';

  double total_select_time = 0;
  double total_insert_time = 0;
  double total_delete_time = 0;
  double total_select_wall = 0;
  double total_insert_wall = 0;
  double total_delete_wall = 0;
  long long total_reads = 0;
  long long total_writes = 0;
  int total_selects = 0;
  int total_inserts = 0;
  int total_deletes = 0;
  int index = 0;
  int nProgress = -1;                /* lines between progress lines */
  while (fgets(line, sizeof(line), queries_f)) {
    /* A 100k workload printed every hundred lines buries the counters the
    ** run is for.  Override with LIBSQL_BENCH_PROGRESS; 0 turns it off. */
    if( nProgress<0 ){
      const char *z = getenv("LIBSQL_BENCH_PROGRESS");
      nProgress = (z && z[0]) ? atoi(z) : 10000;
      if( nProgress<0 ) nProgress = 0;
    }
    if( nProgress>0 && index % nProgress == 0 ){
      eprintf("progress: %d lines\n", index);
    }
    index++;
    int len = strlen(line);
    char* end = line + len - 1;
    while (*end == '\n' || *end == '\r' || *end == ' ') {
      *(end--) = '\0';
    }

    if (strncmp(line, "---", 3) == 0) {
      rc = sqlite3_wal_checkpoint_v2(db, 0, SQLITE_CHECKPOINT_FULL, 0, 0);
      ensure(rc == 0, "failed to checkpoint db: %s\n", sqlite3_errmsg(db));
      // print & reset stat
      printf("%s (%s):\n", line + 3, argv[1]);
      int total_queries = total_selects + total_inserts + total_deletes;
      /* The first number stays the cpu average so the harnesses that read
      ** field 2 of this line keep working; wall is what the caller waited. */
      if (total_selects > 0) {
        printf("  select: %.2f micros (avg.), %d (count), %.2f wall\n", total_select_time / total_selects * 1000000, total_selects, total_select_wall / total_selects * 1000000);
      }
      if (total_inserts > 0) {
        printf("  insert: %.2f micros (avg.), %d (count), %.2f wall\n", total_insert_time / total_inserts * 1000000, total_inserts, total_insert_wall / total_inserts * 1000000);
      }
      if (total_deletes > 0) {
        printf("  delete: %.2f micros (avg.), %d (count), %.2f wall\n", total_delete_time / total_deletes * 1000000, total_deletes, total_delete_wall / total_deletes * 1000000);
      }
      struct stat st;
      stat(argv[2], &st);
      printf("  size  : %.4f MB\n", st.st_size / 1024.0 / 1024.0);
      if( total_reads > 0 ){
        printf("  reads : %.2f (avg.), %lld (total)\n", total_reads * 1.0 / total_queries, total_reads);
      }
      if( total_writes > 0 ){
        printf("  writes: %.2f (avg.), %lld (total)\n", total_writes * 1.0 / total_queries, total_writes);
      }
      latReport();
      fflush(stdout);

      latReset();
      total_reads = 0;
      total_writes = 0;
      total_select_time = 0;
      total_insert_time = 0;
      total_delete_time = 0;
      total_select_wall = 0;
      total_insert_wall = 0;
      total_delete_wall = 0;
      total_selects = 0; 
      total_inserts = 0; 
      total_deletes = 0; 
      continue;
    }

    char* error;
    int count = create_query_template(line, template, (char**)&parameters, parameter_lengths, parameter_types);
    if (count > 0) {
      if (strcmp(template, prepared) != 0) {
        if (statement) {
          sqlite3_finalize(statement);
        }
        // prepare statement
        memcpy(prepared, template, strlen(template) + 1);
        int rc = sqlite3_prepare_v2(db, template, strlen(template), &statement, 0);
        ensure(rc == 0, "failed to prepare statement '%s': %d\n", template, rc);
        eprintf("prepared statement: '%s'\n", template);
      }

      rc = sqlite3_reset(statement);
      ensure(rc == 0, "failed to reset prepared statement: %s", sqlite3_errmsg(db));
      rc = sqlite3_clear_bindings(statement);
      ensure(rc == 0, "failed to clear bindings for prepared statement: %s", sqlite3_errmsg(db));

      // bind parameters
      int i = 0;
      for (; i < count; i++) {
        if (parameter_types[i] == 0) {
          rc = sqlite3_bind_int(statement, i + 1, get_int(parameters[i], parameter_lengths[i]));
          ensure(rc == 0, "failed to bind int parameter (%d): %s\n", i, sqlite3_errmsg(db));
        }
        if (parameter_types[i] == 1) {
          rc = sqlite3_bind_text(statement, i + 1, parameters[i], parameter_lengths[i], 0);
          ensure(rc == 0, "failed to bind string parameter: %d\n", rc);
        }
      }
      time_t start_time, end_time;
      double wall_start, wall_end;
      double* total_time = 0;
      double* total_wall = 0;
      int* total_count = 0;
      wall_start = wallNow();
      start_time = clock();
      if (strncmp(prepared, "SELECT", 6) == 0) {
        total_time = &total_select_time;
        total_wall = &total_select_wall;
        total_count = &total_selects;

        do {
          rc = sqlite3_step(statement); 
        } while (rc == SQLITE_ROW);
        ensure(rc == SQLITE_DONE, "SELECT query finished incorrectly: %s", sqlite3_errmsg(db));
      } else if (strncmp(prepared, "INSERT", 6) == 0) {
        total_time = &total_insert_time;
        total_wall = &total_insert_wall;
        total_count = &total_inserts;

        rc = sqlite3_step(statement);
        ensure(rc == SQLITE_DONE, "INSERT query finished incorrectly: %s", sqlite3_errmsg(db));
      } else if (strncmp(prepared, "DELETE", 6) == 0) {
        total_time = &total_delete_time;
        total_wall = &total_delete_wall;
        total_count = &total_deletes;

        rc = sqlite3_step(statement);
        ensure(rc == SQLITE_DONE, "DELETE query finished incorrectly: %s", sqlite3_errmsg(db));
      } else {
        ensure(false, "unexpected query type: %s\n", prepared);
      }
      end_time = clock();
      wall_end = wallNow();
      total_reads += sqlite3_stmt_status(statement, 1025, 1);
      total_writes += sqlite3_stmt_status(statement, 1026, 1);
      *total_time += (end_time - start_time) * 1.0 / CLOCKS_PER_SEC;
      *total_wall += wall_end - wall_start;
      latAdd(wall_end - wall_start);
      *total_count += 1;
    } else {
      int rc = sqlite3_exec(db, line, 0, 0, &error);
      ensure(rc == 0, "failed to exec simple statement '%s': %s\n", line, error);
      eprintf("executed simple statement: '%s'\n", line);
    }
  }

  /* The last prepared statement is still live here - only a change of
  ** template finalizes one.  sqlite3_close() returns SQLITE_BUSY and leaves
  ** the connection open if any statement is outstanding, which skips the
  ** closing checkpoint and leaves -wal and -shm behind. */
  if (statement) {
    sqlite3_finalize(statement);
    statement = NULL;
  }
  rc = sqlite3_close(db);
  ensure(rc == SQLITE_OK, "failed to close db: rc=%d: %s\n", rc, sqlite3_errmsg(db));
  /* The log's high-water mark, which is the storage the arm actually asked
  ** the device for.  Reported for every arm, because comparing a
  ** physiological log against a physical one at equal frame counts is
  ** comparing them at very different sizes. */
  fprintf(stderr, "bench: wal peak %.1f MB\n", gWalPeak / 1048576.0);
  return 0;
}
