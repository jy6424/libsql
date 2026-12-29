#!/bin/sh
#
# Compare the b-tree and LSM storage back ends on one DiskANN workload.
#
# Usage:  sh test/lsm_bench.sh [dim] [rows] [queries]
#   defaults: 1024 dimensions, 1000 rows, 200 queries
#
#
# WHAT MAKES THIS COMPARISON FAIR
#
# Both binaries come from "make bench-binaries": the same sources, the same
# flags, -O2 with -DNDEBUG.  That matters more than it sounds.  A tree
# configured with --enable-debug compiles at -O0 with SQLITE_DEBUG on, and
# btree.c carries 717 assert() calls against btree_lsm.c's 15, so a debug
# build does not even charge the two back ends the same assertion tax.  The
# release binaries also consist of exactly the same translation units; the
# only file that differs is btree.c versus btree_lsm.c.
#
# Query plans agree.  EXPLAIN QUERY PLAN output and the sqlite_stat1 rows
# that ANALYZE writes are identical between the two builds, so the planner
# sees the same statistics and makes the same choices.  Without that, this
# would be a comparison of plans rather than of storage.
#
# Durability is paired through PRAGMA synchronous, which both engines
# honour -- the LSM build maps it onto LSM_CONFIG_SAFETY.  The b-tree runs
# in WAL mode and the LSM store keeps its own redo log, which is the closest
# honest pairing; neither engine is forced to use the other's mechanism.
#
#
# WHAT IS STILL NOT MATCHED, AND CANNOT HONESTLY BE
#
# Memory.  The b-tree has a page cache sized by PRAGMA cache_size; the LSM
# store has a write buffer (LSMBT_AUTOFLUSH) and reads through a mapping.
# These are different mechanisms, not two settings of one thing, so this
# script prints what each was given rather than pretending they are equal.
# Sweep them with the environment variables listed in README-lsm.md.
#
# Space.  A b-tree file is settled the moment it commits.  A freshly written
# LSM store is not: its data is spread over the in-memory tree and whatever
# sorted runs background work has not yet merged.  Size is therefore
# reported twice, once as written and once after a full merge, and even the
# second number does not shrink the file -- returning free blocks needs
# lsm_reclaim(), which vanilla ext/lsm1 does not have.
#
set -e

TOP=`dirname "$0"`/..
BTREE=${BTREE:-"$TOP/sqlite3-rel"}
LSM=${LSM:-"$TOP/lsmsql-rel"}
PY=${PYTHON:-python3}

DIM=${1:-1024}
ROWS=${2:-1000}
NQ=${3:-200}

# Paired durability.  Both engines honour this.
SYNC=${SYNC:-NORMAL}
# LSM write buffer, in KiB.  LSM's own default is 1024.
: ${LSMBT_AUTOFLUSH:=1024}
# B-tree page cache, in KiB (a negative cache_size is a KiB budget).
BT_CACHE_KB=${BT_CACHE_KB:-2000}
export LSMBT_AUTOFLUSH

for bin in "$BTREE" "$LSM"; do
  if [ ! -x "$bin" ]; then
    echo "missing $bin -- run 'make bench-binaries' first" >&2
    exit 1
  fi
done

WORK=${LSM_BENCH_DIR:-`mktemp -d`}
mkdir -p "$WORK"

echo "workload   dim=$DIM rows=$ROWS queries=$NQ"
echo "durability PRAGMA synchronous=$SYNC   (b-tree: WAL;  LSM: its own log)"
echo "memory     b-tree cache ${BT_CACHE_KB} KiB  |  LSM autoflush ${LSMBT_AUTOFLUSH} KiB"
echo "workdir    $WORK"

GEN="$WORK/diskann_${DIM}_${ROWS}_${NQ}.sql"
if [ ! -f "$GEN" ]; then
  echo "generating workload ..."
  ( cd "$TOP/benchmark" && $PY workload.py diskann "$DIM" "$ROWS" "$NQ" ) > "$GEN"
fi

# Split on the generator's phase markers, dropping its own PRAGMA line so
# that this script sets durability for both engines instead.
awk '/^---inserts$/{exit} !/^PRAGMA/{print}'           "$GEN" > "$WORK/load.body"
awk 'f{print} /^---inserts$/{f=1} /^---search$/{exit}' "$GEN" > "$WORK/read.body"

mkprolog() {
  echo "PRAGMA synchronous=$SYNC;"
  if [ "$1" = btree ]; then
    echo "PRAGMA journal_mode=WAL;"
    echo "PRAGMA cache_size=-$BT_CACHE_KB;"
  fi
}
for e in btree lsm; do
  { mkprolog $e; cat "$WORK/load.body"; } > "$WORK/load.$e.sql"
  { mkprolog $e; cat "$WORK/read.body"; } > "$WORK/read.$e.sql"
done

dbsize() { total=0; for f in "$1"*; do [ -f "$f" ] || continue
  total=`expr $total + \`wc -c < "$f"\``; done; echo $total; }
dbdisk() { total=0; for f in "$1"*; do [ -f "$f" ] || continue
  total=`expr $total + \`du -k "$f" | cut -f1\``; done; echo $total; }
ms() { $PY -c 'import time;print(int(time.time()*1000))'; }

bench() {
  label="$1"; bin="$2"; db="$WORK/$3"; engine="$4"
  rm -f "$db"*

  s=`ms`; "$bin" "$db" < "$WORK/load.$engine.sql" > /dev/null; e=`ms`
  printf '%-6s load %8s ms   apparent %10s B   on disk %7s KB\n' \
    "$label" "`expr $e - $s`" "`dbsize "$db"`" "`dbdisk "$db"`"

  s=`ms`; "$bin" "$db" < "$WORK/read.$engine.sql" > /dev/null; e=`ms`
  printf '%-6s read %8s ms\n' "$label" "`expr $e - $s`"
}

echo
bench btree "$BTREE" bench_btree.db btree
bench lsm   "$LSM"   bench_lsm.db   lsm

# The same LSM run, merged down before the store closes, so that the space
# it settles at is comparable with the b-tree's.
echo
echo "LSM again, fully merged on close:"
LSMBT_COMPACT_ON_CLOSE=4096 bench lsm+c "$LSM" bench_lsmc.db lsm
