#!/bin/sh
# Build benchtest for the Pixel, push, run on /data, and report what F2FS
# wrote against what the application thinks it wrote.
#
#   ./pixel.sh benchmark/dataset/insert_sift100k.sql
#   ARM="$BASE LIBSQL_BENCH_AUTOCKPT=64000" ./pixel.sh ...
#
# where
#   BASE="LIBSQL_PLOG=1 LIBSQL_PLOG_LSN=1 LIBSQL_PLOG_OPS=1 \
#         LIBSQL_DISKANN_NARROW=1"
#
# SKIP_BUILD=1 reuses the binary already on the device, which is what you
# want when sweeping arms - the compile is the slow part, not the push.
#
# Output lands in run_<tag>.txt (everything the run said) and
# f2fs_<tag>.txt (the counter delta), where <tag> comes from $ARM.
#
# What this script refuses to do is report numbers for a run whose arm did
# not take.  An env var that never reached the device, a pin the kernel
# declined, narrowing left off - each produces a plausible-looking result
# that measures something else.  So every arm is checked against the run's
# own output before any delta is printed.
set -e
cd "$(dirname "$0")"

: "${D:=28311FDH2003JN}"
: "${NDK_CC:=$HOME/android-ndk-r26d/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang}"
SQL=${1:?give a workload .sql}
DB=${2:-t.db}
DIR=/data/local/tmp

adb() { command adb -s "$D" "$@"; }

# A tag for this arm, so a sweep does not overwrite its own evidence.
TAG=$(printf '%s' "${ARM:-base}${CAP_MB:+_cap$CAP_MB}" \
      | tr -cd 'A-Za-z0-9=_' | tr '=' '-')
[ -n "$TAG" ] || TAG=base

# ---------------------------------------------------------------- the build
#
# The amalgamation is what gets compiled, and it is generated - a stale
# sqlite3.c silently measures whatever the tree held last time it was made.
# So say which commit this is, and rebuild it.
if [ -z "$SKIP_BUILD" ]; then
  echo "source   $(git rev-parse --abbrev-ref HEAD) $(git rev-parse --short HEAD)"
  if ! git diff --quiet; then
    echo "  warning: uncommitted changes - this run is not reproducible"
  fi
  make sqlite3.c >/dev/null

  # benchtest.c uses only the public API, so the three internal includes go
  # away - and with sqliteInt.h goes stdio/stdlib, which have to come back.
  sed -e 's|#include "../parse.h"|#include "sqlite3.h"\n#include <stdio.h>\n#include <stdlib.h>|' \
      -e '/#include "..\/opcodes.h"/d' \
      -e '/#include "..\/src\/sqliteInt.h"/d' \
      benchmark/benchtest.c > benchtest_android.c

  echo "building"
  $NDK_CC -O2 -o benchtest_arm64 benchtest_android.c sqlite3.c -lm \
      -DSQLITE_ENABLE_MATH_FUNCTIONS -DSQLITE_THREADSAFE=1 -DNDEBUG
  file benchtest_arm64 | grep -q aarch64 || { echo "not an arm64 binary"; exit 1; }

  adb push benchtest_arm64 $DIR/ >/dev/null
  adb shell chmod 755 $DIR/benchtest_arm64
fi

# ------------------------------------------------------- where /data lives
#
# The counters hang off the device holding /data, which is not the same
# name on every phone or after every reflash.  Derive it; a wrong hardcoded
# name reads as "no counters moved", which looks like a result.
DEV=$(adb shell "mount | grep ' /data '" | tr -d '\r' \
      | awk '{print $1}' | sed 's|.*/||' | head -1)
[ -n "$DEV" ] || { echo "cannot find the device holding /data"; exit 1; }
STAT=/proc/fs/f2fs/$DEV/iostat_info
adb shell "test -r $STAT" || { echo "no $STAT - is /data f2fs?"; exit 1; }
echo "device   $DEV"

# A 100MB workload over USB is not something to repeat.
want=$(stat -c%s "$SQL")
have=$(adb shell "stat -c%s $DIR/$(basename $SQL) 2>/dev/null" | tr -d '\r')
if [ "$want" != "$have" ]; then
  echo "pushing  $SQL ($((want/1048576))MB)"
  adb push "$SQL" $DIR/ >/dev/null
fi

# ------------------------------------------------------------------ the run
#
# Everything that is not the run itself happens before the first snapshot,
# so the delta is the workload and not our own housekeeping.  The db glob
# takes -wal, -shm and the delta log together: a leftover delta log is
# picked up by the next run and quietly changes what it measures.  It also
# has to be gone for pinning, which the kernel only grants a file that has
# no blocks yet.
adb shell "rm -f $DIR/$DB*; sync"

# ------------------------------------------------------- the memory cap
#
# Writes are asynchronous, so cutting them does not cut build time while
# the index fits in the page cache - measured: 2.11x fewer device writes
# made the build 15.5% *slower*.  The saving only becomes time when the
# cache is scarce and checkpoint writes evict pages the search will read
# back.  That is also the normal state of a phone, so CAP_MB puts the run
# in a cgroup whose memory.max charges its page cache, which is how the
# regime is reached deliberately rather than waited for.
#
# The cap has to hold the WAL as well as the index, which is why it cannot
# be chosen independently of the checkpoint window: at 130,000 frames the
# WAL alone is 65MB of a 135MB budget.
# The memory controller is not always on the same hierarchy.  On this
# Pixel cgroup2 is mounted with no controllers and memory lives on the v1
# hierarchy at /dev/memcg, which is the usual Android arrangement; other
# devices put it on v2.  Detect rather than assume, because writing the
# limit to the wrong place silently succeeds at nothing.
if [ -n "$CAP_MB" ]; then
  NBYTE=$((CAP_MB*1024*1024))
  if adb shell "test -f /dev/memcg/memory.limit_in_bytes" 2>/dev/null; then
    CG=/dev/memcg/plogbench; CGLIM=memory.limit_in_bytes
    CGPROC=tasks;            CGPEAK=memory.max_usage_in_bytes
  elif adb shell "grep -q memory /sys/fs/cgroup/cgroup.controllers" 2>/dev/null; then
    CG=/sys/fs/cgroup/plogbench; CGLIM=memory.max
    CGPROC=cgroup.procs;         CGPEAK=memory.peak
  else
    echo "  CAP FAILED: no memory controller on either hierarchy"
    echo "  (v1: /dev/memcg/memory.limit_in_bytes, v2: memory in cgroup.controllers)"
    exit 1
  fi
  adb shell "mkdir -p $CG; echo $NBYTE > $CG/$CGLIM" >/dev/null 2>&1
  got=$(adb shell "cat $CG/$CGLIM 2>/dev/null" | tr -d '\r')
  if [ "$got" != "$NBYTE" ]; then
    echo "  CAP FAILED: $CG/$CGLIM reads '$got', wanted $NBYTE"
    exit 1
  fi
  # A stale peak from the previous arm would read as this arm's.
  adb shell "echo 0 > $CG/$CGPEAK" >/dev/null 2>&1
  echo "cap      ${CAP_MB} MB  ($CG)"
  RUNPFX="echo \$\$ > $CG/$CGPROC; "
else
  RUNPFX=""
fi

# The cache has to start empty or the first arm measures the previous one.
adb shell "sync; echo 3 > /proc/sys/vm/drop_caches" >/dev/null 2>&1

adb shell "cat $STAT" | tr -d '\r' > f2fs_before_$TAG.txt

# $ARM has to ride inside the adb command; exported on the host it would
# never leave the host.  stderr carries every counter the library reports -
# log bytes, declaration census, whether ops and narrowing are on, whether
# the pin took - so it is captured, not discarded.
echo "running  [${ARM:-base}]"
adb shell "${RUNPFX}cd $DIR && $ARM ./benchtest_arm64 $(basename $SQL) $DB" \
    2>&1 | tr -d '\r' | tee run_$TAG.txt

# Did the cap bind, or did the run simply never want that much?  A cap that
# was never reached is not a capped measurement, and it looks like one.
if [ -n "$CAP_MB" ]; then
  peak=$(adb shell "cat $CG/$CGPEAK 2>/dev/null" | tr -d '\r')
  [ -n "$peak" ] && echo "cap      peak $((peak/1024/1024)) MB of ${CAP_MB} MB"
fi

adb shell "sync; cat $STAT" | tr -d '\r' > f2fs_after_$TAG.txt
adb shell "ls -l $DIR/$DB*" | tr -d '\r' | sed 's/^/  /'

# ------------------------------------------------------- did the arm take?
#
# Checking the output rather than trusting the variable.  This has been
# wrong before: three env vars passed as one argument left operation
# logging off while 180 runs read as passing.
fail=0
check() {  # check <env var substring> <pattern that must appear> <what>
  case "$ARM" in
    *"$1"*) grep -q "$2" run_$TAG.txt \
              || { echo "  ARM FAILED: $3 was asked for and did not happen"
                   fail=1; } ;;
  esac
}
check LIBSQL_PLOG=1          "plog-wrote"        "physiological logging"
check LIBSQL_PLOG_LSN=1      "page LSN on"       "page LSNs"
check LIBSQL_PLOG_OPS=1      "ops=on"            "operation logging"
check LIBSQL_DISKANN_NARROW=1 "diskann-narrow"   "narrow block writes"
check LIBSQL_BENCH_AUTOCKPT  "bench: wal_autocheckpoint" "the checkpoint window"
check LIBSQL_F2FS_HINT=1     "f2fs: .*hint="     "write lifetime hints"
case "$ARM" in
  *LIBSQL_F2FS_PIN=1*)
    grep -q "f2fs: .* pinned" run_$TAG.txt \
      || { echo "  ARM FAILED: pinning was asked for and did not happen"
           fail=1; }
    grep -q "NOT pinned\|pin failed\|pin did not take" run_$TAG.txt \
      && { echo "  ARM FAILED: the kernel declined a pin -"
           grep "NOT pinned\|pin failed\|pin did not take" run_$TAG.txt \
             | sed 's/^/    /'
           fail=1; } ;;
esac
if [ "$fail" != 0 ]; then
  echo
  echo "not reporting a delta for a run that did not do what it was asked."
  exit 1
fi

# -------------------------------------------------------------- the delta
#
# Joined by name, not by line position.  iostat_info repeats the same
# labels under [WRITE] and [READ], so the section is part of the key -
# without it the two collapse into one and the subtraction is meaningless.
# Position-based joins fail the same way the moment a counter appears or
# disappears, and they fail silently.
echo
echo "f2fs delta  [${ARM:-base}]"
norm() {
  awk -F'\t' '
    /^\[/   { sec=$0; gsub(/[][]/,"",sec); next }
    NF>1    { k=$1; sub(/:[ \t]*$/,"",k); gsub(/^[ \t]+|[ \t]+$/,"",k)
              printf "%s/%s|%d\n", sec, k, $NF+0 }' "$1"
}
norm f2fs_before_$TAG.txt > .fb_$TAG
norm f2fs_after_$TAG.txt  > .fa_$TAG
awk -F'|' '
  NR==FNR { b[$1]=$2; next }
  !($1 in b) { printf "  %-28s %14s  (appeared)\n", $1, $2; next }
  b[$1]!=$2 { d=$2-b[$1]
              printf "  %-28s %14d", $1, d
              if (d>1048576 || d<-1048576) printf "  (%.2f MB)", d/1048576
              printf "\n" }' .fb_$TAG .fa_$TAG | tee f2fs_$TAG.txt
rm -f .fb_$TAG .fa_$TAG

# What the application thought it wrote, next to it.  The gap between the
# two is the whole question: node blocks, cleaning, and partial-block
# rewrites are invisible from inside the process.
echo
echo "application said"
grep -E "plog-wrote|diskann-narrow|plog-decl|bench:|^  insert:|^  select:|^  size" \
     run_$TAG.txt | sed 's/^/  /' || true
