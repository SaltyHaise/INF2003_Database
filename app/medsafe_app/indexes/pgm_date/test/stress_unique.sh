#!/usr/bin/env bash
# Concurrency stress test for a unique int4 pgm index (database "pgm_stress_u").
#
# Many clients race on a small key range with plain inserts, ON CONFLICT
# inserts, deletes and key-changing updates, while VACUUM and REINDEX INDEX
# CONCURRENTLY run on one more connection. A duplicate-key error is the
# expected loser's outcome; what must never happen is two live rows with one
# key. The end check reads the heap with every index off.
#
# Usage: PGHOST=... PGPORT=... [IDX_AM=btree] stress_unique.sh [seconds] [clients]
# IDX_AM=btree runs the identical workload on a btree unique index, as a
# control for anything that PostgreSQL itself does under this workload.
set -euo pipefail
BIN=${PGBIN:-/usr/pgsql-18/bin}
SECS=${1:-30}
CLIENTS=${2:-16}
DB=pgm_stress_u
IDX_AM=${IDX_AM:-pgm}
if [ "$IDX_AM" = pgm ]; then OPTS='WITH (epsilon = 16)'; else OPTS=''; fi
KEYS=2000
DIR=$(mktemp -d)
trap 'rm -rf "$DIR"' EXIT

psql() { "$BIN/psql" -X -q -v ON_ERROR_STOP=1 "$@"; }

psql -d postgres -c "DROP DATABASE IF EXISTS $DB" -c "CREATE DATABASE $DB"
psql -d "$DB" <<SQL
CREATE EXTENSION pgm_date;
CREATE TABLE s (k int, who int);
INSERT INTO s SELECT g, 0 FROM generate_series(1, $KEYS, 2) g;
CREATE UNIQUE INDEX s_pgm ON s USING $IDX_AM (k) $OPTS;
ANALYZE s;

-- losing a race is not an error
CREATE FUNCTION try_insert(a int) RETURNS bool LANGUAGE plpgsql AS \$\$
BEGIN INSERT INTO s VALUES (a, 1); RETURN true;
EXCEPTION WHEN unique_violation THEN RETURN false; END \$\$;
CREATE FUNCTION try_move(a int, b int) RETURNS bool LANGUAGE plpgsql AS \$\$
BEGIN UPDATE s SET k = b WHERE k = a; RETURN true;
EXCEPTION WHEN unique_violation THEN RETURN false; END \$\$;
SQL

cat > "$DIR/ins.sql" <<EOF2
\set k random(1, $KEYS)
SELECT try_insert(:k);
EOF2
cat > "$DIR/onconflict.sql" <<EOF2
\set k random(1, $KEYS)
INSERT INTO s VALUES (:k, 2) ON CONFLICT (k) DO NOTHING;
EOF2
cat > "$DIR/del.sql" <<EOF2
\set k random(1, $KEYS)
DELETE FROM s WHERE k = :k;
EOF2
cat > "$DIR/move.sql" <<EOF2
\set a random(1, $KEYS)
\set b random(1, $KEYS)
SELECT try_move(:a, :b);
EOF2
cat > "$DIR/rollback.sql" <<EOF2
\set k random(1, $KEYS)
BEGIN;
SELECT try_insert(:k);
ROLLBACK;
EOF2
echo 'VACUUM s;' > "$DIR/vacuum.sql"
echo 'REINDEX INDEX CONCURRENTLY s_pgm;' > "$DIR/reindex.sql"

# Two phases. ON CONFLICT runs only without REINDEX CONCURRENTLY: while the
# rebuilt unique index is not an arbiter, PostgreSQL itself raises duplicate-key
# errors for ON CONFLICT (a btree control, IDX_AM=btree, fails identically).
run_phase() {                   # $1 label, $2 maintenance scripts, $3.. client scripts
    local label=$1 maint=$2; shift 2
    "$BIN/pgbench" -n -c 1 -j 1 -T "$((SECS / 2))" $maint "$DB" > "$DIR/maint.out" 2>&1 &
    local m=$!
    "$BIN/pgbench" -n -c "$CLIENTS" -j "$CLIENTS" -T "$((SECS / 2))" "$@" "$DB" \
        > "$DIR/main.out" 2>&1 || MAIN_RC=$?
    wait "$m" || MAINT_RC=$?
    echo "phase $label:"
    grep -E "^number of (transactions actually processed|failed transactions)" \
        "$DIR/main.out" "$DIR/maint.out" | sed "s|$DIR/||"
    if [ "${MAIN_RC:-0}" != 0 ] || [ "${MAINT_RC:-0}" != 0 ] ||
       ! grep -q "^number of failed transactions: 0 " "$DIR/main.out" ||
       ! grep -q "^number of failed transactions: 0 " "$DIR/maint.out"; then
        cat "$DIR/main.out" "$DIR/maint.out"
        echo "unique stress test FAILED in phase $label"
        exit 1
    fi
}
run_phase "reindex" "-f $DIR/vacuum.sql@2 -f $DIR/reindex.sql@1" \
    -f "$DIR/ins.sql@4" -f "$DIR/del.sql@3" -f "$DIR/move.sql@2" -f "$DIR/rollback.sql@2"
run_phase "on-conflict" "-f $DIR/vacuum.sql@1" \
    -f "$DIR/ins.sql@3" -f "$DIR/onconflict.sql@3" -f "$DIR/del.sql@3" -f "$DIR/move.sql@2" \
    -f "$DIR/rollback.sql@2"

# Heap truth (no index), then the index must agree for every key.
psql -d "$DB" <<'SQL'
SET enable_indexscan = off; SET enable_bitmapscan = off;
SELECT count(*) AS duplicated_keys FROM
    (SELECT k FROM s WHERE k IS NOT NULL GROUP BY k HAVING count(*) > 1) x \gset
\if :duplicated_keys
  \echo duplicated keys found: :duplicated_keys
  SELECT k, count(*) FROM s GROUP BY k HAVING count(*) > 1 ORDER BY k LIMIT 10;
  \quit 1
\endif
SELECT count(*) AS live_rows FROM s \gset
SET enable_seqscan = off; SET enable_indexscan = on;
SELECT count(*) AS via_index FROM s WHERE k >= 0 \gset
SELECT count(*) AS via_point FROM generate_series(1, 2000) g, s WHERE s.k = g \gset
\echo live rows :live_rows, via index :via_index, via point lookups :via_point
SELECT :live_rows = :via_index AND :live_rows = :via_point AS agree \gset
\if :agree
\else
  \echo index and heap disagree
  \quit 1
\endif
SQL
echo "unique stress test passed"
