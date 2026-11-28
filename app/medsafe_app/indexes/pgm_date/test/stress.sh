#!/usr/bin/env bash
# Concurrency stress test for pgm (disposable database "pgm_stress").
#
# Clients run, at random: writers (insert/update/delete), readers, VACUUM and
# REINDEX INDEX CONCURRENTLY. Each reader compares pgm index-scan,
# pgm bitmap-scan and seq-scan results for a random range inside one
# REPEATABLE READ snapshot and raises an error on any difference, which
# aborts the client and makes pgbench (and this script) fail.
#
# Usage: PGHOST=... PGPORT=... stress.sh [seconds] [clients]
set -euo pipefail
BIN=${PGBIN:-/usr/pgsql-18/bin}
SECS=${1:-60}
CLIENTS=${2:-16}
DB=pgm_stress
DIR=$(mktemp -d)
trap 'rm -rf "$DIR"' EXIT

psql() { "$BIN/psql" -X -q -v ON_ERROR_STOP=1 "$@"; }

psql -d postgres -c "DROP DATABASE IF EXISTS $DB" -c "CREATE DATABASE $DB"
psql -d "$DB" <<'SQL'
CREATE EXTENSION pgm_date;
CREATE TABLE c (id bigint, d date);
INSERT INTO c SELECT i, DATE '2017-01-01' + (i * 7919) % 3600 FROM generate_series(1, 200000) i;
CREATE INDEX c_id ON c (id);
CREATE INDEX c_pgm ON c USING pgm (d) WITH (epsilon = 16);
CREATE SEQUENCE c_seq START 1000000;
ANALYZE c;

CREATE FUNCTION check_range(a date, b date) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    q text := format('SELECT count(*) || '':'' || coalesce(sum(id), 0) FROM c WHERE d BETWEEN %L AND %L', a, b);
    s text; i text; bm text;
BEGIN
    PERFORM set_config('enable_seqscan', 'on', true);
    PERFORM set_config('enable_indexscan', 'off', true);
    PERFORM set_config('enable_bitmapscan', 'off', true);
    EXECUTE q INTO s;
    PERFORM set_config('enable_seqscan', 'off', true);
    PERFORM set_config('enable_indexscan', 'on', true);
    EXECUTE q INTO i;
    PERFORM set_config('enable_indexscan', 'off', true);
    PERFORM set_config('enable_bitmapscan', 'on', true);
    EXECUTE q INTO bm;
    IF s <> i OR s <> bm THEN
        RAISE EXCEPTION 'pgm mismatch for [%, %]: seq % index % bitmap %', a, b, s, i, bm;
    END IF;
END $$;
SQL

cat > "$DIR/writer.sql" <<'EOF'
\set id random(1, 200000)
\set off random(0, 3600)
INSERT INTO c VALUES (nextval('c_seq'), DATE '2017-01-01' + :off);
UPDATE c SET d = d + 1 WHERE id = :id;
DELETE FROM c WHERE id = :id + 7;
EOF
cat > "$DIR/reader.sql" <<'EOF'
\set off random(-10, 3610)
\set len random(0, 90)
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT check_range(DATE '2017-01-01' + :off, DATE '2017-01-01' + :off + :len);
COMMIT;
EOF
echo 'VACUUM c;' > "$DIR/vacuum.sql"
echo 'REINDEX INDEX CONCURRENTLY c_pgm;' > "$DIR/reindex.sql"

# Writers and readers on CLIENTS connections; maintenance (VACUUM, REINDEX
# CONCURRENTLY) serially on one more. Running several REINDEX CONCURRENTLY
# at once only produces core lock-wait deadlocks, unrelated to the index.
"$BIN/pgbench" -n -c 1 -j 1 -T "$SECS" -f "$DIR/vacuum.sql@1" -f "$DIR/reindex.sql@1" \
    "$DB" > "$DIR/maint.out" 2>&1 &
MAINT=$!
"$BIN/pgbench" -n -c "$CLIENTS" -j "$CLIENTS" -T "$SECS" \
    -f "$DIR/writer.sql@1" -f "$DIR/reader.sql@1" "$DB" > "$DIR/main.out" 2>&1 || MAIN_RC=$?
wait "$MAINT" || MAINT_RC=$?
grep -E "^number of (transactions actually processed|failed transactions)|^SQL script|^ - [0-9]+ transactions|^ - number of failed" \
    "$DIR/main.out" "$DIR/maint.out" | sed "s|$DIR/||"
if [ "${MAIN_RC:-0}" != 0 ] || [ "${MAINT_RC:-0}" != 0 ] ||
   ! grep -q "^number of failed transactions: 0 " "$DIR/main.out" ||
   ! grep -q "^number of failed transactions: 0 " "$DIR/maint.out"; then
    cat "$DIR/main.out" "$DIR/maint.out"
    echo "stress test FAILED"
    exit 1
fi

# Final check over the whole key space in one snapshot.
psql -d "$DB" <<'SQL'
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT check_range('-infinity', 'infinity');
SELECT count(*) AS ranges_checked
FROM (SELECT check_range(DATE '2017-01-01' + o, DATE '2017-01-01' + o + 30)
      FROM generate_series(-31, 3631, 7) o) x;
COMMIT;
SELECT n_tids, delta_entries, total_pages FROM pgm_index_stats('c_pgm');
SQL
echo "stress test passed"
