#!/bin/sh
#
# Measure what the physiological log costs and saves on the SIFT corpus.
#
#   ./sift_test.sh dataset/insert_sift100k.sql       an existing workload
#   ./sift_test.sh --fetch                           fetch siftsmall instead
#   ./sift_test.sh BASE.fvecs QUERY.fvecs            convert, then run
#
# The usual case is the first: a .sql file you already have.  benchtest
# times each section separately and a '---' line ends one, so a workload
# with no '---' in it reports nothing; the script says so rather than
# printing an empty table.
#
# Four arms, each on a fresh database:
#
#   base   plain WAL
#   plog   byte-range deltas          LIBSQL_PLOG
#   lsn    + the page LSN             + LIBSQL_PLOG_LSN
#   ops    + operation records        + LIBSQL_PLOG_OPS   (physiological)
#
# What is measured, and why that way
#
#   write_bytes   from /proc/<pid>/io - bytes this process sent to the block
#                 layer.  /sys/block/*/stat counts the whole device, so
#                 anything else writing during the run lands in the number;
#                 that cost us a measurement once.  Linux only, and the
#                 script says so rather than reporting a wrong number.
#   log / db      file sizes after the run, before any checkpoint
#   insert/search benchtest's own timings, so the cost of logging shows up
#                 next to the saving
#   plog counters frames, how many carried deltas, bytes per frame
#
# Each arm runs twice, in opposite order, because the first run of anything
# warms the page cache and the filesystem and so reads differently from the
# rest.  Both numbers are printed; if they disagree the run is not telling
# you anything yet.
#
set -u
cd "$(dirname "$0")"

ROWS=""
QUERIES=1000
K=10
METRIC=l2
COMPRESS=""
BATCH=0
FETCH=0
GT=""
BASE=""
QUERY=""
SQLIN=""

while [ $# -gt 0 ]; do
  case $1 in
    --fetch)       FETCH=1;;
    --rows)        ROWS=$2; shift;;
    --queries)     QUERIES=$2; shift;;
    -k)            K=$2; shift;;
    --metric)      METRIC=$2; shift;;
    --compress)    COMPRESS=$2; shift;;
    --batch)       BATCH=$2; shift;;
    --groundtruth) GT=$2; shift;;
    -h|--help)     sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'; exit 0;;
    -*)            echo "unknown option: $1" >&2; exit 2;;
    *.sql)         SQLIN=$1;;
    *)             if [ -z "$BASE" ]; then BASE=$1; else QUERY=$1; fi;;
  esac
  shift
done

say(){ printf '%s\n' "$*"; }
die(){ printf '%s\n' "$*" >&2; exit 1; }

# ------------------------------------------------------------------ dataset
if [ $FETCH = 1 ]; then
  mkdir -p dataset
  if [ ! -f dataset/siftsmall/siftsmall_base.fvecs ]; then
    say "fetching siftsmall (10k vectors, ~10MB)"
    URL=ftp://ftp.irisa.fr/local/texmex/corpus/siftsmall.tar.gz
    curl -fL --progress-bar "$URL" -o dataset/siftsmall.tar.gz \
      || die "download failed.  Fetch it by hand from
  http://corpus-texmex.irisa.fr/  (siftsmall.tar.gz, or sift.tar.gz for 1M)
and unpack into dataset/, then run without --fetch."
    tar xzf dataset/siftsmall.tar.gz -C dataset
  fi
  : "${BASE:=dataset/siftsmall/siftsmall_base.fvecs}"
  : "${QUERY:=dataset/siftsmall/siftsmall_query.fvecs}"
  : "${GT:=dataset/siftsmall/siftsmall_groundtruth.ivecs}"
fi

if [ -n "$SQLIN" ]; then
  [ -f "$SQLIN" ] || die "no such file: $SQLIN"
else
  [ -n "$BASE" ] || die "give a .sql workload, or --fetch, or a .fvecs path.
SIFT1M and siftsmall are at http://corpus-texmex.irisa.fr/"
  [ -f "$BASE" ] || die "no such file: $BASE"
  [ -z "$QUERY" ] || [ -f "$QUERY" ] || die "no such file: $QUERY"
fi

# ------------------------------------------------------------------- build
say "building"
( cd .. && make liblibsql.la sqlite3 -j8 ) >/tmp/sift_build.$$ 2>&1 \
  || { tail -5 /tmp/sift_build.$$; die "library build failed"; }
rm -f /tmp/sift_build.$$
LIB=../.libs
# -I.. picks up the generated headers the build leaves in the repo root;
# the Makefile relies on C_INCLUDE_PATH, which make does not export here.
# An rpath so the binary finds the library without the caller having to set
# LD_LIBRARY_PATH; the variables are exported too, for the platforms where
# an rpath alone is not enough.
LIBABS=$(cd $LIB && pwd)
cc benchtest.c -o benchtest -I.. -I../src -L$LIB -llibsql -O2 \
   -Wl,-rpath,"$LIBABS" || die "benchtest build failed"
LD_LIBRARY_PATH=$LIBABS${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
DYLD_LIBRARY_PATH=$LIBABS${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}
export LD_LIBRARY_PATH DYLD_LIBRARY_PATH

for src in ../src/plog.c ../src/pager.c ../src/btree.c; do
  for so in $LIB/*.so $LIB/*.dylib; do
    [ -e "$so" ] || continue
    [ "$src" -nt "$so" ] && die "stale library: $src is newer than $so
rebuild with: (cd .. && make -j8)"
  done
done

# benchtest has to be able to reserve the page-LSN bytes, or the ops arm
# turns itself off and the comparison is meaningless.
grep -q RESERVE_BYTES benchtest.c \
  || die "benchtest.c does not set SQLITE_FCNTL_RESERVE_BYTES; the ops arm
cannot keep a page LSN without it and would silently fall back."

# ---------------------------------------------------------------- workload
if [ -n "$SQLIN" ]; then
  SQL=$SQLIN
  say "workload $SQL  $(wc -l < $SQL | tr -d ' ') statements, $(du -h $SQL | cut -f1)"
  grep -q '^---' $SQL || say "
warning: no '---' section marker in $SQL, so benchtest will not print
         timings.  Add a line like '---inserts' after the inserts."
else
SQL=insert_sift_$$.sql
trap 'rm -f $SQL' EXIT INT TERM
set -- "$BASE"
[ -n "$QUERY" ] && set -- "$@" "$QUERY"
[ -n "$ROWS" ]     && set -- "$@" --rows "$ROWS"
[ -n "$COMPRESS" ] && set -- "$@" --compress "$COMPRESS"
[ -n "$GT" ]       && set -- "$@" --groundtruth "$GT"
say "generating workload"
python3 sift.py "$@" --queries "$QUERIES" -k "$K" --metric "$METRIC" \
  --batch "$BATCH" > $SQL || die "workload generation failed"
say "  $SQL  $(wc -l < $SQL | tr -d ' ') statements, $(du -h $SQL | cut -f1)"
fi

# ------------------------------------------------------------- measurement
# Bytes this process sent to the block layer.  Nothing else on the machine
# can contaminate it, unlike a device-wide counter.
HAVE_IO=0
[ -r /proc/self/io ] && HAVE_IO=1
[ $HAVE_IO = 1 ] || say "
note: /proc/<pid>/io is not available here, so device writes are not
      measured - only file sizes and timings.  Run on Linux for the
      write-amplification numbers."

run(){ nm=$1; shift
  db=sift_$nm.db
  rm -f $db $db-wal $db-shm
  out=$nm.out
  if [ $HAVE_IO = 1 ]; then
    # read the counter from inside the process's own lifetime
    env "$@" sh -c '
      "$1" "$2" "$3" & p=$!
      while kill -0 $p 2>/dev/null; do
        [ -r /proc/$p/io ] && cat /proc/$p/io > /tmp/sift_io.$p 2>/dev/null
        sleep 0.2
      done
      wait $p
    ' _ ./benchtest $SQL $db > $out 2>&1
    wb=$(awk '/^write_bytes:/{print $2}' /tmp/sift_io.* 2>/dev/null | tail -1)
    rm -f /tmp/sift_io.*
  else
    env "$@" ./benchtest $SQL $db > $out 2>&1
    wb=""
  fi
  ins=$(awk '/^  insert:/{print $2}' $out | tail -1)
  sel=$(awk '/^  select:/{print $2}' $out | tail -1)
  dbsz=$(du -k $db 2>/dev/null | cut -f1)
  walsz=$(du -k $db-wal 2>/dev/null | cut -f1)
  frames=$(grep -oE 'frames=[0-9]+ \([0-9.]+MB\)' $out | tail -1)
  delta=$(grep -oE 'delta=[0-9]+ \([0-9.]+%\)' $out | tail -1)
  perfr=$(grep -oE '[0-9]+B/frame' $out | tail -1)
  opson=$(grep -c 'ops=on' $out)
  printf '%-5s %10s %9s %9s %11s %11s  %s %s %s%s\n' \
    "$nm" "${wb:--}" "${dbsz:--}K" "${walsz:--}K" "${ins:--}" "${sel:--}" \
    "$frames" "$delta" "$perfr" \
    "$([ "$nm" = ops ] && [ "$opson" = 0 ] && echo '  !! ops never engaged')"
}

hdr(){ printf '%-5s %10s %9s %9s %11s %11s  %s\n' \
  arm write_bytes db wal "insert us" "search us" "plog"; }

say ""
say "pass 1 (base -> ops)"
hdr
run base LIBSQL_X=0
run plog LIBSQL_PLOG=1
run lsn  LIBSQL_PLOG=1 LIBSQL_PLOG_LSN=1
run ops  LIBSQL_PLOG=1 LIBSQL_PLOG_LSN=1 LIBSQL_PLOG_OPS=1

say ""
say "pass 2 (ops -> base, to show ordering effects)"
hdr
run ops  LIBSQL_PLOG=1 LIBSQL_PLOG_LSN=1 LIBSQL_PLOG_OPS=1
run lsn  LIBSQL_PLOG=1 LIBSQL_PLOG_LSN=1
run plog LIBSQL_PLOG=1
run base LIBSQL_X=0

say ""
say "per-arm output is in base.out / plog.out / lsn.out / ops.out"
say "databases left in place as sift_<arm>.db for inspection"
