#!/bin/sh
#
# Correctness tests for the physiological log (plog).
#
#   ./plog_test.sh            fast   - after every change,  ~20 s
#   ./plog_test.sh full       full   - before a commit,      ~2 min
#
# Everything is generated here, so this script is the whole harness: it
# builds both shells it needs, writes its own workloads, and cleans up.
#
# What it checks
#
#   data     every workload read back the same under all four settings as it
#            does under plain WAL.  An operation log that returns different
#            rows is the only failure that matters, so this comes first.
#   crash    the log read by a process other than the one that wrote it,
#            after a kill, in the three shapes that have actually broken:
#              A  committed, nothing backfilled - the chain must resolve all
#                 the way down to the database file
#              B  killed while checkpointing - part of the log is already in
#                 the file, and nBackfill, which said how much, is gone
#              C  the log cut mid-frame - recovery walks frames by the length
#                 each one declares
#   build    the verifying build runs its three internal checks (every operation
#            replayed, every page rebuilt, every frame read back) and aborts
#            on any mismatch, so running the same workloads under it is a
#            far stronger test than the data comparison alone.
#
# Lessons this harness encodes - each one cost a wrong "it passes" once:
#   - pass each setting as its own word.  A shell that does not split an
#     unquoted variable turns "A=1 B=1" into one argument, and the run then
#     proves nothing about B.
#   - check that operation logging actually engaged.  Without reserved bytes
#     for the page LSN it turns itself off, and the test still passes.
#   - snapshot the database AND the log before any reader opens it.  A clean
#     close checkpoints and deletes the log, which silently turns a recovery
#     test into a test of an already-complete database.
#   - keep the workloads deterministic.  randomblob() changes index key
#     distribution, so a failure moves from run to run.
#
set -u
cd "$(dirname "$0")"
TOP=..
MODE=${1:-fast}
W=$(mktemp -d "${TMPDIR:-/tmp}/plogtest.XXXXXX")
trap 'rm -rf "$W"' EXIT INT TERM
FAIL=0
PASS=0

say()  { printf '%s\n' "$*"; }
ok()   { PASS=$((PASS+1)); printf '  [PASS] %s\n' "$*"; }
bad()  { FAIL=$((FAIL+1)); printf '  [FAIL] %s\n' "$*"; }

# ----------------------------------------------------------------- build
# Two shells: the ordinary one, and one with the internal checks compiled in.
build(){
  say "building"
  ( cd $TOP && rm -f sqlite3 && make sqlite3 -j8 ) >$W/build.log 2>&1 \
    || { sed -n '$p' $W/build.log; bad "build (plain)"; exit 1; }
  cp $TOP/sqlite3 $W/plain
  ( cd $TOP && rm -f sqlite3 && make sqlite3 OPTS=-DLIBSQL_PLOG_VERIFY=1 -j8 ) \
    >>$W/build.log 2>&1 \
    || { sed -n '$p' $W/build.log; bad "build (verify)"; exit 1; }
  cp $TOP/sqlite3 $W/verify
  say "  plain  $W/plain"
  say "  verify $W/verify"
}

# ------------------------------------------------------------- workloads
# A blob whose length varies the way randomblob() did, without the
# randomness: the length drives page layout, the content only has to differ
# between rows so the index on it has work to do.
BLOB="CAST(substr(replace(hex(zeroblob(250)),'0',\
substr('0123456789abcdef',1+(i%16),1)),1,50+(i%400)) AS BLOB)"

# churn <rows> [pragma...] - insert, delete, update, delete, then check
churn(){
  n=$1; shift
  echo ".filectrl reserve_bytes 8"
  for p in "$@"; do echo "$p"; done
  echo "PRAGMA journal_mode=wal;"
  echo "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT, c BLOB);"
  echo "CREATE INDEX tb ON t(b);"
  echo "CREATE INDEX tc ON t(c);"
  echo "WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM s WHERE i<$n)"
  echo "  INSERT INTO t SELECT i,'k'||(i*7919%$n),$BLOB FROM s;"
  echo "DELETE FROM t WHERE a%3=0;"
  echo "UPDATE t SET b='z'||a WHERE a%5=0;"
  echo "DELETE FROM t WHERE a%7=1;"
  echo "PRAGMA integrity_check;"
  echo "SELECT 'rows',count(*),coalesce(sum(a),0),coalesce(sum(length(b)),0) FROM t;"
}

# commits <n> <rows-each> <autockpt> - many separate transactions, so the
# delta chains span transaction boundaries
commits(){
  n=$1; each=$2; ac=$3
  echo ".filectrl reserve_bytes 8"
  echo "PRAGMA journal_mode=wal;"
  echo "PRAGMA wal_autocheckpoint=$ac;"
  echo "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT, c BLOB);"
  echo "CREATE INDEX tb ON t(b);"
  echo "CREATE INDEX tc ON t(c);"
  i=0
  while [ $i -lt $n ]; do
    echo "BEGIN;"
    echo "WITH RECURSIVE s(i) AS (SELECT $i*$each+1 UNION ALL SELECT i+1 FROM s WHERE i<$i*$each+$each)"
    echo "  INSERT INTO t SELECT i,'k'||(i*7919%9000),zeroblob(80+(i%300)) FROM s;"
    echo "DELETE FROM t WHERE a%97=$((i%97));"
    echo "UPDATE t SET b='z'||a WHERE a%53=$((i%53));"
    echo "COMMIT;"
    i=$((i+1))
  done
  echo "PRAGMA integrity_check;"
  echo "SELECT 'rows',count(*),coalesce(sum(a),0) FROM t;"
}

savepoints(){
  echo ".filectrl reserve_bytes 8"
  echo "PRAGMA journal_mode=wal;"
  echo "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT, c BLOB);"
  echo "CREATE INDEX tb ON t(b);"
  echo "BEGIN;"
  echo "WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM s WHERE i<$1)"
  echo "  INSERT INTO t SELECT i,'k'||(i*7919%$1),zeroblob(60+(i%300)) FROM s;"
  echo "SAVEPOINT one;"
  echo "DELETE FROM t WHERE a%2=0;"
  echo "SAVEPOINT two;"
  echo "UPDATE t SET b='z'||a WHERE a%3=0;"
  echo "ROLLBACK TO two;"
  echo "DELETE FROM t WHERE a%7=3;"
  echo "ROLLBACK TO one;"
  echo "UPDATE t SET b='q'||a WHERE a%5=0;"
  echo "RELEASE one;"
  echo "COMMIT;"
  echo "PRAGMA integrity_check;"
  echo "SELECT 'rows',count(*),coalesce(sum(a),0) FROM t;"
}

overflow(){
  echo ".filectrl reserve_bytes 8"
  echo "PRAGMA journal_mode=wal;"
  echo "CREATE TABLE t(a INTEGER PRIMARY KEY, c BLOB);"
  echo "CREATE INDEX tc ON t(c);"
  echo "WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM s WHERE i<$1)"
  echo "  INSERT INTO t SELECT i, zeroblob(500+(i*37)%9000) FROM s;"
  echo "UPDATE t SET c=zeroblob(300+(a*53)%12000) WHERE a%3=0;"
  echo "DELETE FROM t WHERE a%5=0;"
  echo "PRAGMA integrity_check;"
  echo "SELECT 'rows',count(*),coalesce(sum(length(c)),0) FROM t;"
}

# Write every workload the chosen mode wants into $W as <name>.sql
makeWorkloads(){
  if [ "$MODE" = full ]; then nSmall=5000;  nBig=40000; nCommit=40
  else                       nSmall=2000;  nBig=8000;  nCommit=12
  fi
  churn 200                                  > $W/tiny.sql
  churn $nSmall                              > $W/mid.sql
  churn $nBig                                > $W/churn.sql
  churn $nBig "PRAGMA cache_size=-400000;"   > $W/bigcache.sql
  churn $nBig "PRAGMA wal_autocheckpoint=0;" > $W/nockpt.sql
  churn $nSmall "PRAGMA page_size=512;"      > $W/ps512.sql
  churn $nSmall "PRAGMA page_size=8192;"     > $W/ps8192.sql
  churn $nSmall "PRAGMA secure_delete=ON;"   > $W/secdel.sql
  churn $nSmall "PRAGMA wal_autocheckpoint=250;" > $W/ckpt250.sql
  savepoints $nSmall                         > $W/savepoint.sql
  overflow $((nSmall/4))                     > $W/overflow.sql
  commits $nCommit 300 0                     > $W/commits.sql
  LIST="tiny mid churn bigcache nockpt ps512 ps8192 secdel ckpt250
        savepoint overflow commits"
  if [ "$MODE" = full ]; then
    churn $nSmall "PRAGMA page_size=1024;"   > $W/ps1024.sql
    churn $nSmall "PRAGMA page_size=65536;"  > $W/ps65536.sql
    churn $nSmall "PRAGMA auto_vacuum=full;" > $W/avfull.sql
    churn $nSmall "PRAGMA auto_vacuum=incremental;" > $W/avincr.sql
    LIST="$LIST ps1024 ps65536 avfull avincr"
  fi
}

# ------------------------------------------------------------------ data
# Run one workload under one setting.  The four settings must agree with
# each other and with plain WAL, and the verifying build must not complain.
runArm(){ bin=$1; nm=$2; w=$3; shift 3
  rm -f $W/d.db $W/d.db-wal $W/d.db-shm
  out=$(env "$@" "$bin" $W/d.db < $W/$w.sql 2>&1); ec=$?
  printf '%s' "$out" > $W/out_${nm}
  # our own report lines are not data
  printf '%s' "$out" \
    | grep -vE 'plog-|plog |Memory leaked|^ *$|^ {6,}' \
    | tr '\n' '|' > $W/dat_${nm}
  bang=$(printf '%s' "$out" \
         | grep -cE 'mismatch|plog coverage:|page checksum|Memory leaked')
  [ $ec = 0 ] && [ "$bang" = 0 ] && printf '%s' "$out" | grep -q '^ok$'
}

dataTests(){ bin=$1; label=$2
  say "data ($label)"
  for w in $LIST; do
    bad1=""
    runArm "$bin" base $w LIBSQL_X=0 || bad1="base"
    runArm "$bin" plog $w LIBSQL_PLOG=1 || bad1="${bad1:-plog}"
    runArm "$bin" lsn  $w LIBSQL_PLOG=1 LIBSQL_PLOG_LSN=1 || bad1="${bad1:-lsn}"
    runArm "$bin" ops  $w LIBSQL_PLOG=1 LIBSQL_PLOG_LSN=1 LIBSQL_PLOG_OPS=1 \
      || bad1="${bad1:-ops}"
    # operation logging has to have been on, or this proved nothing
    grep -q 'ops=on' $W/out_ops || bad1="${bad1:-ops-never-engaged}"
    for a in plog lsn ops; do
      cmp -s $W/dat_base $W/dat_$a || bad1="${bad1:-$a-differs}"
    done
    if [ -z "$bad1" ]; then ok "$w"
    else
      bad "$w ($bad1)"
      grep -iE 'mismatch|coverage|checksum|leaked|Error' $W/out_ops \
        | head -2 | sed 's/^/         /'
    fi
  done
}

# ----------------------------------------------------------------- crash
# Wait for the marker, then kill: costs only as long as the work takes.
# Snapshot immediately, before any reader can checkpoint the log away.
writeKill(){ bin=$1; sql=$2; tag=$3; shift 3
  rm -f $W/k.db $W/k.db-wal $W/k.db-shm $W/k.out
  { cat $W/$sql.sql
    echo "SELECT 'MARK', count(*) FROM t;"
    echo "WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM s WHERE i<400000000) SELECT count(*) FROM s;"
  } > $W/k.sql
  env "$@" "$bin" $W/k.db < $W/k.sql > $W/k.out 2>&1 &
  pid=$!
  n=0
  while [ $n -lt 1200 ]; do
    grep -q MARK $W/k.out 2>/dev/null && break
    n=$((n+1)); sleep 0.1
  done
  kill -9 $pid 2>/dev/null; wait $pid 2>/dev/null
  cp $W/k.db $W/$tag.db 2>/dev/null
  cp $W/k.db-wal $W/$tag.wal 2>/dev/null
  [ -s $W/$tag.wal ] || return 1
  return 0
}

# Kill at a fixed moment instead, so the kill can land inside a checkpoint.
writeKillAt(){ bin=$1; sql=$2; tag=$3; secs=$4; shift 4
  rm -f $W/k.db $W/k.db-wal $W/k.db-shm $W/k.out
  env "$@" "$bin" $W/k.db < $W/$sql.sql > $W/k.out 2>&1 &
  pid=$!
  sleep $secs
  kill -9 $pid 2>/dev/null; wait $pid 2>/dev/null
  cp $W/k.db $W/$tag.db 2>/dev/null
  cp $W/k.db-wal $W/$tag.wal 2>/dev/null
  [ -s $W/$tag.wal ] || return 1
  return 0
}

# Read a snapshot back with a fresh process and no shm, so the log has to be
# recovered from scratch.  cut, when given, truncates the log first.
readBack(){ bin=$1; tag=$2; cut=${3:-100}; shift 3
  cp $W/$tag.db $W/r.db
  if [ "$cut" = 100 ]; then cp $W/$tag.wal $W/r.db-wal
  else
    full=$(wc -c < $W/$tag.wal | tr -d ' ')
    head -c $(( full * cut / 100 )) $W/$tag.wal > $W/r.db-wal
  fi
  rm -f $W/r.db-shm
  env "$@" "$bin" $W/r.db \
    "PRAGMA integrity_check; SELECT count(*),coalesce(sum(a),0) FROM t;" 2>&1
}

crashTests(){ bin=$1; label=$2
  say "crash ($label)"
  OPS="LIBSQL_PLOG=1 LIBSQL_PLOG_LSN=1 LIBSQL_PLOG_OPS=1"
  commits 12 300 0  > $W/cA.sql        # never checkpoints
  # Long enough that the kill below lands mid-write, so a checkpoint is
  # actually running.  If it ever finishes first the log is checkpointed and
  # deleted on close, and the test says "no log" rather than passing on an
  # already-complete database.
  commits 150 300 300 > $W/cB.sql

  # A - committed, nothing backfilled.  The answer must equal plain WAL's.
  if writeKill "$bin" cA aB LIBSQL_X=0; then
    want=$(readBack "$bin" aB 100 LIBSQL_X=0 | tail -1)
    if writeKill "$bin" cA aO $OPS; then
      got=$(readBack "$bin" aO 100 $OPS)
      ic=$(printf '%s' "$got" | head -1); rows=$(printf '%s' "$got" | tail -1)
      [ "$ic" = ok ] && [ "$rows" = "$want" ] \
        && ok "A unbackfilled chain ($rows)" \
        || bad "A unbackfilled chain: ic=$ic rows=$rows want=$want"
    else bad "A: ops left no log"; fi
  else bad "A: base left no log"; fi

  # B - killed while checkpointing.  A crash can land anywhere, so the row
  # count is not predictable; what has to hold is a consistent database.
  for s in 1 3; do
    if writeKillAt "$bin" cB bO$s $s $OPS; then
      got=$(readBack "$bin" bO$s 100 $OPS)
      ic=$(printf '%s' "$got" | head -1); rows=$(printf '%s' "$got" | tail -1)
      [ "$ic" = ok ] && [ -n "$rows" ] \
        && ok "B crash during checkpoint (kill@${s}s, $rows)" \
        || bad "B crash during checkpoint (kill@${s}s): ic=$ic rows=$rows"
    else bad "B (kill@${s}s): no log"; fi
  done

  # C - the log cut mid-frame.  Nothing need be recovered past the cut, only
  # a consistent database and never a crash.
  for cut in 40 75; do
    for arm in base ops; do
      tag=aB; env1=LIBSQL_X=0
      [ $arm = ops ] && { tag=aO; env1=$OPS; }
      got=$(readBack "$bin" $tag $cut $env1)
      ic=$(printf '%s' "$got" | head -1); rows=$(printf '%s' "$got" | tail -1)
      [ "$ic" = ok ] && [ -n "$rows" ] \
        && ok "C log cut at ${cut}% ($arm, $rows)" \
        || bad "C log cut at ${cut}% ($arm): ic=$ic rows=$rows"
    done
  done
}

# ------------------------------------------------------------------ main
build
makeWorkloads
dataTests  $W/verify verify
crashTests $W/plain  plain
if [ "$MODE" = full ]; then
  dataTests  $W/plain  plain
  crashTests $W/verify verify
fi
say ""
say "$PASS passed, $FAIL failed"
exit $([ $FAIL = 0 ] && echo 0 || echo 1)
