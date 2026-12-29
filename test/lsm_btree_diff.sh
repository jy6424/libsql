#!/bin/sh
#
# Differential test for the LSM storage back end.
#
# Runs one workload against the b-tree build (./sqlite3) and the LSM build
# (./lsmsql) and diffs the output.  Any difference is a bug in btree_lsm.c,
# since both binaries share every line of code above the storage layer.
#
# Usage:  sh test/lsm_btree_diff.sh [workload.sql ...]
#
# With no arguments the built-in workloads below are used.
#
set -e

TOP=`dirname "$0"`/..
# Override to time the release builds:
#   BTREE=./sqlite3-rel LSM=./lsmsql-rel sh test/...
BTREE=${BTREE:-"$TOP/sqlite3"}
LSM=${LSM:-"$TOP/lsmsql"}
TMP=`mktemp -d`
trap 'rm -rf "$TMP"' EXIT

for bin in "$BTREE" "$LSM"; do
  if [ ! -x "$bin" ]; then
    echo "missing $bin -- run 'make sqlite3 lsmsql' first" >&2
    exit 1
  fi
done

nfail=0
ntest=0

run_one() {
  sql="$1"
  name=`basename "$sql"`
  ntest=`expr $ntest + 1`

  rm -f "$TMP"/b.db* "$TMP"/l.db*
  "$BTREE" "$TMP/b.db" < "$sql" > "$TMP/b.out" 2> "$TMP/b.err" || true
  "$LSM"   "$TMP/l.db" < "$sql" > "$TMP/l.out" 2> "$TMP/l.err" || true

  if cmp -s "$TMP/b.out" "$TMP/l.out"; then
    echo "ok       $name"
  else
    echo "MISMATCH $name"
    diff "$TMP/b.out" "$TMP/l.out" | head -40 || true
    nfail=`expr $nfail + 1`
  fi
}

if [ $# -gt 0 ]; then
  for f in "$@"; do run_one "$f"; done
else
  mkdir -p "$TMP/w"

  # ---- types, NULLs, ordering across type classes -----------------------
  cat > "$TMP/w/types.sql" <<'EOF'
CREATE TABLE t(a INTEGER PRIMARY KEY, v);
INSERT INTO t VALUES
  (1, NULL), (2, -9223372036854775808), (3, -1), (4, 0), (5, 1),
  (6, 9223372036854775807), (7, -1.5), (8, 0.0), (9, 3.25),
  (10, ''), (11, 'a'), (12, 'B'), (13, 'ab'), (14, x''), (15, x'00'),
  (16, x'0000'), (17, x'ff'), (18, 'with' || char(0) || 'nul');
CREATE INDEX tv ON t(v);
SELECT a, typeof(v) FROM t ORDER BY v, a;
SELECT a FROM t WHERE v IS NULL;
SELECT a FROM t WHERE v = 0;
SELECT a FROM t WHERE v > 0 ORDER BY v;
SELECT a FROM t WHERE v < 0 ORDER BY v DESC;
SELECT count(*) FROM t;
EOF

  # ---- text collations ---------------------------------------------------
  cat > "$TMP/w/collate.sql" <<'EOF'
CREATE TABLE c(id INTEGER PRIMARY KEY, s TEXT);
INSERT INTO c VALUES
  (1,'apple'), (2,'APPLE'), (3,'Apple'), (4,'banana'), (5,'BANANA'),
  (6,'cherry  '), (7,'cherry'), (8,''), (9,'  lead');
CREATE INDEX c_bin ON c(s COLLATE BINARY);
CREATE INDEX c_noc ON c(s COLLATE NOCASE);
CREATE INDEX c_rtr ON c(s COLLATE RTRIM);
SELECT id FROM c ORDER BY s COLLATE BINARY, id;
SELECT id FROM c ORDER BY s COLLATE NOCASE, id;
SELECT id FROM c ORDER BY s COLLATE RTRIM, id;
SELECT id FROM c WHERE s='apple' COLLATE NOCASE ORDER BY id;
SELECT id FROM c WHERE s='cherry' COLLATE RTRIM ORDER BY id;
EOF

  # ---- multi-column keys, DESC, prefix seeks -----------------------------
  cat > "$TMP/w/multicol.sql" <<'EOF'
CREATE TABLE m(a INT, b TEXT, c INT);
CREATE INDEX m1 ON m(a, b DESC, c);
CREATE INDEX m2 ON m(b DESC);
INSERT INTO m VALUES
  (1,'x',10),(1,'x',20),(1,'y',10),(2,'x',10),(2,NULL,5),
  (1,NULL,1),(3,'z',0),(2,'y',99),(1,'x',5);
SELECT a,b,c FROM m ORDER BY a, b DESC, c;
SELECT a,b,c FROM m WHERE a=1 ORDER BY a, b DESC, c;
SELECT a,b,c FROM m WHERE a=1 AND b='x' ORDER BY c;
SELECT a,b,c FROM m WHERE a>1 ORDER BY a, b DESC, c;
SELECT a,b,c FROM m WHERE a=2 AND b IS NULL;
SELECT b FROM m ORDER BY b DESC;
SELECT count(*), a FROM m GROUP BY a ORDER BY a;
EOF

  # ---- update, delete, and the seeks they drive --------------------------
  cat > "$TMP/w/mutate.sql" <<'EOF'
CREATE TABLE u(k INTEGER PRIMARY KEY, s TEXT, n INT);
CREATE INDEX us ON u(s);
CREATE INDEX un ON u(n);
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM g WHERE i<200)
  INSERT INTO u SELECT i, 'row' || (i%17), i%23 FROM g;
SELECT count(*), sum(n) FROM u;
DELETE FROM u WHERE n=0;
SELECT count(*), sum(n) FROM u;
UPDATE u SET s='changed' WHERE k%5=0;
SELECT count(*) FROM u WHERE s='changed';
SELECT k FROM u WHERE s='row3' ORDER BY k;
UPDATE u SET n=n+100 WHERE n<5;
SELECT n, count(*) FROM u GROUP BY n ORDER BY n;
DELETE FROM u WHERE k>150;
SELECT count(*), min(k), max(k) FROM u;
SELECT k FROM u ORDER BY s, k LIMIT 5;
EOF

  # ---- transactions and savepoints ---------------------------------------
  cat > "$TMP/w/trans.sql" <<'EOF'
CREATE TABLE tr(k INTEGER PRIMARY KEY, v TEXT);
CREATE INDEX trv ON tr(v);
BEGIN;
  INSERT INTO tr VALUES(1,'a'),(2,'b');
COMMIT;
SELECT count(*) FROM tr;
BEGIN;
  INSERT INTO tr VALUES(3,'c');
ROLLBACK;
SELECT count(*) FROM tr;
BEGIN;
  INSERT INTO tr VALUES(4,'d');
  SAVEPOINT s1;
    INSERT INTO tr VALUES(5,'e');
    SAVEPOINT s2;
      INSERT INTO tr VALUES(6,'f');
    ROLLBACK TO s2;
    SELECT 'in-s1', count(*) FROM tr;
  RELEASE s1;
  SELECT 'after-release', count(*) FROM tr;
  SAVEPOINT s3;
    DELETE FROM tr;
  ROLLBACK TO s3;
COMMIT;
SELECT 'final', count(*) FROM tr;
SELECT k,v FROM tr ORDER BY v;
EOF

  # ---- constraint failures inside a statement ----------------------------
  cat > "$TMP/w/conflict.sql" <<'EOF'
CREATE TABLE cf(k INTEGER PRIMARY KEY, u TEXT UNIQUE, v INT);
INSERT INTO cf VALUES(1,'a',1),(2,'b',2),(3,'c',3);
INSERT OR IGNORE INTO cf VALUES(4,'a',4);
SELECT count(*) FROM cf;
INSERT OR REPLACE INTO cf VALUES(5,'b',50);
SELECT k,u,v FROM cf ORDER BY k;
UPDATE OR IGNORE cf SET u='c' WHERE k=1;
SELECT k,u FROM cf ORDER BY k;
SELECT u FROM cf ORDER BY u;
EOF

  # ---- joins and subqueries ----------------------------------------------
  cat > "$TMP/w/join.sql" <<'EOF'
CREATE TABLE p(id INTEGER PRIMARY KEY, name TEXT);
CREATE TABLE q(id INTEGER PRIMARY KEY, pid INT, amt INT);
CREATE INDEX q_pid ON q(pid);
INSERT INTO p VALUES(1,'ann'),(2,'bob'),(3,'cyd');
INSERT INTO q VALUES(1,1,10),(2,1,20),(3,2,5),(4,3,0),(5,3,7),(6,99,1);
SELECT p.name, sum(q.amt) FROM p JOIN q ON q.pid=p.id GROUP BY p.id ORDER BY p.id;
SELECT p.name FROM p WHERE p.id IN (SELECT pid FROM q WHERE amt>6) ORDER BY p.name;
SELECT p.name, q.amt FROM p LEFT JOIN q ON q.pid=p.id ORDER BY p.id, q.amt;
SELECT count(*) FROM q WHERE pid NOT IN (SELECT id FROM p);
EOF

  # ---- big values, forcing multi-page records in the b-tree --------------
  cat > "$TMP/w/bigrow.sql" <<'EOF'
CREATE TABLE big(k INTEGER PRIMARY KEY, blob BLOB);
INSERT INTO big VALUES(1, zeroblob(100));
INSERT INTO big VALUES(2, zeroblob(5000));
INSERT INTO big VALUES(3, zeroblob(200000));
INSERT INTO big VALUES(4, randomblob(70000));
SELECT k, length(blob) FROM big ORDER BY k;
UPDATE big SET blob=zeroblob(300000) WHERE k=2;
SELECT k, length(blob) FROM big ORDER BY k;
SELECT sum(length(blob)) FROM big;
DELETE FROM big WHERE k=3;
SELECT k, length(blob) FROM big ORDER BY k;
EOF

  for f in "$TMP"/w/*.sql; do run_one "$f"; done
fi

echo
echo "$ntest tests, $nfail mismatches"
[ "$nfail" -eq 0 ]
