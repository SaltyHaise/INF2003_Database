-- Modifications: results must match a seq scan after every operation.
-- Uses pgm_check() from pgm_query.sql.

CREATE FUNCTION pgm_check_m() RETURNS text LANGUAGE sql AS $$
    SELECT string_agg(pgm_check('m', p), ' | ' ORDER BY ord)
    FROM unnest(ARRAY[
        $q$d = '2020-06-15'$q$,
        $q$d = '2030-01-01'$q$,
        $q$d BETWEEN '2020-01-01' AND '2020-12-31'$q$,
        $q$d >= '2029-01-01'$q$,
        $q$d < '2000-01-01'$q$,
        $q$d = '2021-03-03'$q$]) WITH ORDINALITY AS t(p, ord)
$$;

CREATE TABLE m (id int, d date, note text) WITH (autovacuum_enabled = off);
INSERT INTO m SELECT i, DATE '2019-01-01' + (i * 37) % 1096, 'x' FROM generate_series(1, 5000) i;
INSERT INTO m SELECT 5000 + i, DATE '1995-01-01' + i FROM generate_series(1, 50) i;
CREATE INDEX m_pgm ON m USING pgm (d);
ANALYZE m;
SELECT pgm_check_m();

-- Insert with existing dates and new dates (goes to the delta).
INSERT INTO m SELECT 10000 + i, '2020-06-15' FROM generate_series(1, 50) i;
INSERT INTO m SELECT 11000 + i, '2030-01-01' FROM generate_series(1, 20) i;
INSERT INTO m VALUES (12000, '1990-05-05'), (12001, NULL), (12002, 'infinity');
SELECT pgm_check_m();
SELECT n_tids, delta_entries FROM pgm_index_stats('m_pgm');

-- Update the indexed column (new tuple versions, new index entries).
UPDATE m SET d = '2030-01-01' WHERE id <= 100;
UPDATE m SET d = d + 1 WHERE d = '2020-06-15';
UPDATE m SET d = d - 1 WHERE d = '2020-06-16';
SELECT pgm_check_m();

-- HOT update (indexed column unchanged): no new index entry needed.
UPDATE m SET note = 'hot' WHERE d = '2021-03-03';
SELECT pgm_check_m();

DELETE FROM m WHERE id BETWEEN 200 AND 400;
DELETE FROM m WHERE d = '2030-01-01' AND id > 11010;
SELECT pgm_check_m();

-- Rolled-back work leaves dead index entries that must stay invisible.
BEGIN;
INSERT INTO m SELECT 20000 + i, '2020-06-15' FROM generate_series(1, 1500) i;
UPDATE m SET d = '2021-03-03' WHERE id BETWEEN 1000 AND 1100;
DELETE FROM m WHERE id BETWEEN 1200 AND 1300;
SELECT pgm_check_m();           -- own uncommitted changes are visible
ROLLBACK;
SELECT pgm_check_m();

BEGIN;
INSERT INTO m SELECT 30000 + i, '2021-03-03' FROM generate_series(1, 1500) i;
COMMIT;
SELECT pgm_check_m();
SELECT delta_entries > 680 AS several_delta_pages FROM pgm_index_stats('m_pgm');

-- VACUUM must invalidate dead TIDs before the heap reuses their slots.
-- Delete every row of one date, vacuum, then refill the freed slots with a
-- different date; a stale index entry would now return wrong rows.
CREATE TEMP TABLE freed AS SELECT ctid AS tid FROM m WHERE d = '2021-03-03';
DELETE FROM m WHERE d = '2021-03-03';
VACUUM m;
SELECT pgm_check_m();
INSERT INTO m SELECT 40000 + i, '2030-01-01' FROM generate_series(1, 3000) i;
SELECT count(*) > 500 AS reused_freed_tids FROM m JOIN freed ON m.ctid = freed.tid;
SELECT pgm_check_m();
SELECT count(*) FROM m WHERE d = '2021-03-03';

-- Repeated updates creating many versions, then vacuum.
UPDATE m SET d = d + 1 WHERE d BETWEEN '2020-06-01' AND '2020-06-30';
UPDATE m SET d = d - 1 WHERE d BETWEEN '2020-06-02' AND '2020-07-01';
UPDATE m SET d = d + 1 WHERE d BETWEEN '2020-06-01' AND '2020-06-30';
SELECT pgm_check_m();
VACUUM m;
SELECT pgm_check_m();

-- REINDEX folds the delta into a new base.
REINDEX INDEX m_pgm;
SELECT n_tids = (SELECT count(*) FROM m WHERE d IS NOT NULL) AS all_in_base, delta_entries
FROM pgm_index_stats('m_pgm');
SELECT pgm_check_m();
REINDEX INDEX CONCURRENTLY m_pgm;
SELECT pgm_check_m();
VACUUM FULL m;
SELECT pgm_check_m();

DROP INDEX m_pgm;
CREATE INDEX CONCURRENTLY m_pgm ON m USING pgm (d);
SELECT indisvalid FROM pg_index WHERE indexrelid = 'm_pgm'::regclass;
SELECT pgm_check_m();

CLUSTER m USING m_pgm;

TRUNCATE m;
SELECT pgm_check_m();
SELECT n_keys, delta_entries, total_pages FROM pgm_index_stats('m_pgm');
INSERT INTO m SELECT i, DATE '2020-01-01' + i % 400 FROM generate_series(1, 2000) i;
SELECT pgm_check_m();
