-- Query correctness: every predicate is run as a seq scan (the oracle), a
-- pgm index scan, a pgm bitmap scan and (if TABLE_bt exists) a btree scan.
-- The helper checks that the intended plan was used and compares the full
-- sorted id sets, not just counts.

CREATE FUNCTION pgm_check(tbl text, pred text) RETURNS text
LANGUAGE plpgsql AS $$
DECLARE
    pgm_idx text;
    has_bt boolean := to_regclass(tbl || '_bt') IS NOT NULL;
    mode text;
    tab text;
    plan text;
    line text;
    expect text;
    ref int[];
    got int[];
BEGIN
    SELECT c.relname INTO STRICT pgm_idx
    FROM pg_index i
    JOIN pg_class c ON c.oid = i.indexrelid
    JOIN pg_am a ON a.oid = c.relam AND a.amname = 'pgm'
    WHERE i.indrelid = tbl::regclass AND i.indisvalid;

    FOREACH mode IN ARRAY ARRAY['seq', 'pgm_index', 'pgm_bitmap', 'btree'] LOOP
        CONTINUE WHEN mode = 'btree' AND NOT has_bt;
        PERFORM set_config('enable_seqscan', (mode = 'seq')::text, true);
        PERFORM set_config('enable_indexscan', (mode IN ('pgm_index', 'btree'))::text, true);
        PERFORM set_config('enable_bitmapscan', (mode = 'pgm_bitmap')::text, true);
        tab := CASE WHEN mode = 'btree' THEN tbl || '_bt' ELSE tbl END;

        plan := '';
        FOR line IN EXECUTE format('EXPLAIN (COSTS OFF) SELECT id FROM %I WHERE %s', tab, pred) LOOP
            plan := plan || line || ' ';
        END LOOP;
        expect := CASE mode
            WHEN 'seq' THEN 'Seq Scan on ' || tab
            WHEN 'pgm_index' THEN 'Index Scan using ' || pgm_idx
            WHEN 'pgm_bitmap' THEN 'Bitmap Index Scan on ' || pgm_idx
            ELSE 'Index Scan using ' || tab || '_d' END;
        IF position(expect IN plan) = 0 AND position('One-Time Filter: false' IN plan) = 0 THEN
            RETURN format('PLAN %s: %s', mode, plan);
        END IF;

        EXECUTE format('SELECT coalesce(array_agg(id ORDER BY id), ''{}'') FROM %I WHERE %s', tab, pred)
            INTO got;
        IF mode = 'seq' THEN
            ref := got;
        ELSIF got IS DISTINCT FROM ref THEN
            RETURN format('MISMATCH %s: %s rows vs %s from seq scan', mode,
                          cardinality(got), cardinality(ref));
        END IF;
    END LOOP;
    RESET enable_seqscan; RESET enable_indexscan; RESET enable_bitmapscan;
    RETURN 'ok ' || cardinality(ref);
END $$;

-- Deterministic data: uniform-ish 2017-09-06..2026-10-30, a 2000-row
-- duplicate spike, sparse pre-2000 dates, NULLs and special values.
CREATE TABLE dx (id int, d date);
INSERT INTO dx SELECT i, DATE '2017-09-06' + (i * 7919) % 3342 FROM generate_series(1, 15000) i;
INSERT INTO dx SELECT 15000 + i, DATE '2026-10-30' FROM generate_series(1, 2000) i;
INSERT INTO dx SELECT 17000 + i, DATE '1960-01-01' + i * 37 FROM generate_series(1, 300) i;
INSERT INTO dx VALUES (20001, NULL), (20002, NULL), (20003, 'infinity'), (20004, '-infinity'),
    (20005, '4714-11-24 BC'), (20006, '5874897-12-31'), (20007, '2000-01-01'), (20008, '1999-12-31');
CREATE TABLE dx_bt AS SELECT * FROM dx;
CREATE INDEX dx_bt_d ON dx_bt (d);
CREATE INDEX dx_pgm ON dx USING pgm (d) WITH (epsilon = 16);
ANALYZE dx, dx_bt;

CREATE TABLE preds (n serial, pred text);
INSERT INTO preds (pred) VALUES
    ($$d = '2020-02-29'$$),                                       -- equality
    ($$d = '2026-10-30'$$),                                       -- heavy duplicates
    ($$d = DATE '2020-03-01' - 1$$),                              -- expression argument
    ($$d = '1900-01-01'$$),                                       -- before minimum (finite)
    ($$d = '9999-01-01'$$),                                       -- absent, between max and infinity
    ($$d = '2017-09-05'$$),                                       -- absent, gap below main range
    ($$d = 'infinity'$$), ($$d = '-infinity'$$),
    ($$d = '4714-11-24 BC'$$), ($$d = '5874897-12-31'$$),         -- date type limits
    ($$d >= '2020-01-01' AND d <= '2020-12-31'$$),                -- inclusive range
    ($$d > '2020-01-01' AND d < '2020-12-31'$$),                  -- exclusive range
    ($$d BETWEEN '2021-06-15' AND '2021-06-15'$$),                -- one-day range
    ($$d BETWEEN '2018-01-01' AND '2024-12-31'$$),                -- multi-year range
    ($$d < '1960-01-01'$$), ($$d <= '1960-02-07'$$),
    ($$d > '2026-10-30'$$), ($$d >= '2026-10-30'$$),
    ($$d < '2000-01-01'$$),                                       -- negative internal values
    ($$d >= '1999-12-31' AND d < '2000-01-02'$$),                 -- across the epoch
    ($$d < '-infinity'$$), ($$d > 'infinity'$$),                  -- empty
    ($$d <= 'infinity'$$), ($$d >= '-infinity'$$),                -- all non-NULL rows
    ($$d > '2020-01-01' AND d < '2019-01-01'$$),                  -- contradictory
    ($$d = '2020-01-01' AND d = '2020-01-02'$$),                  -- contradictory equality
    ($$d >= '2019-01-01' AND d >= '2019-06-01' AND d < '2019-09-01' AND d <= '2020-01-01'$$),
    ($$d < '2017-09-07' AND d > '1970-01-01'$$),
    ($$d > '1999-12-31' AND d <= '2000-01-01'$$);

SELECT n, pgm_check('dx', pred) FROM preds ORDER BY n;

-- Same matrix for every supported epsilon.
DO $$
DECLARE
    eps int;
    bad int;
BEGIN
    FOREACH eps IN ARRAY ARRAY[16, 32, 64, 128, 256] LOOP
        DROP INDEX dx_pgm;
        EXECUTE format('CREATE INDEX dx_pgm ON dx USING pgm (d) WITH (epsilon = %s)', eps);
        SELECT count(*) INTO bad FROM preds WHERE pgm_check('dx', pred) NOT LIKE 'ok%';
        RAISE NOTICE 'epsilon %: % failing predicates', eps, bad;
    END LOOP;
END $$;
SELECT epsilon, n_keys, n_tids, n_segments >= 2 AS has_model, delta_entries
FROM pgm_index_stats('dx_pgm');

-- NULLs are not indexed: IS NULL / IS NOT NULL are never answered by pgm.
SET enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT id FROM dx WHERE d IS NULL;
SELECT count(*) FROM dx WHERE d IS NULL;
RESET enable_seqscan;

-- A NULL comparison value reaches the scan as an SK_ISNULL key.
SET plan_cache_mode = force_generic_plan;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
PREPARE q(date) AS SELECT count(*) FROM dx WHERE d = $1;
EXPLAIN (COSTS OFF) EXECUTE q(NULL);
EXECUTE q(NULL);
EXECUTE q('2026-10-30');
PREPARE r(date, date) AS SELECT count(*) FROM dx WHERE d >= $1 AND d < $2;
EXECUTE r('2020-01-01', '2021-01-01');
EXECUTE r('2020-01-01', NULL);
EXECUTE r('2021-01-01', '2020-01-01');
DEALLOCATE q;
DEALLOCATE r;
RESET plan_cache_mode;
RESET enable_seqscan;
RESET enable_bitmapscan;

-- Cross-type comparisons are not in the opclass, so pgm is not used.
SET enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT id FROM dx WHERE d > TIMESTAMP '2026-01-01 12:00';
RESET enable_seqscan;

-- Nested-loop rescans of the same index scan.
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
CREATE TABLE probe (p date);
INSERT INTO probe VALUES ('2026-10-30'), ('2020-02-29'), ('1900-01-01'), (NULL), ('infinity'), ('2020-02-29');
EXPLAIN (COSTS OFF) SELECT count(*) FROM probe JOIN dx ON dx.d = probe.p;
SELECT count(*) FROM probe JOIN dx ON dx.d = probe.p;
RESET ALL;
SELECT count(*) FROM probe JOIN dx_bt ON dx_bt.d = probe.p;

-- Edge datasets: empty, a single value, all-identical, and a medsafety-shaped
-- table (120 rows, ~110 distinct dates, a 10-row spike on the load day).
CREATE TABLE e1 (id int, d date);
CREATE INDEX e1_pgm ON e1 USING pgm (d);
SELECT pgm_check('e1', $$d = '2020-01-01'$$), pgm_check('e1', $$d > '1900-01-01'$$);
SELECT n_keys, n_tids, n_segments, total_pages FROM pgm_index_stats('e1_pgm');
INSERT INTO e1 VALUES (1, NULL);
CREATE TABLE e2 (id int, d date);
INSERT INTO e2 VALUES (1, '2001-02-03');
CREATE INDEX e2_pgm ON e2 USING pgm (d);
SELECT pgm_check('e2', $$d = '2001-02-03'$$), pgm_check('e2', $$d < '2001-02-03'$$),
       pgm_check('e2', $$d >= '2001-02-03'$$), pgm_check('e2', $$d > '2001-02-03'$$);
CREATE TABLE e3 (id int, d date);
INSERT INTO e3 SELECT i, '2026-10-30' FROM generate_series(1, 5000) i;
CREATE INDEX e3_pgm ON e3 USING pgm (d);
SELECT pgm_check('e3', $$d = '2026-10-30'$$), pgm_check('e3', $$d <> '2026-10-30' AND d > '2000-01-01'$$),
       pgm_check('e3', $$d BETWEEN '2026-10-29' AND '2026-10-31'$$);
SELECT n_keys, n_tids, posting_pages FROM pgm_index_stats('e3_pgm');
CREATE TABLE med (id int, d date);
INSERT INTO med SELECT i, DATE '2026-10-30' - ((i * 2654435761) % 3341)::int
    FROM generate_series(1, 110) i;
INSERT INTO med SELECT 110 + i, '2026-10-30' FROM generate_series(1, 10) i;
CREATE TABLE med_bt AS SELECT * FROM med;
CREATE INDEX med_bt_d ON med_bt (d);
CREATE INDEX med_pgm ON med USING pgm (d);
SELECT count(DISTINCT d) FROM med;
SELECT pgm_check('med', $$d = '2026-10-30'$$), pgm_check('med', $$d BETWEEN '2025-01-01' AND '2025-12-31'$$),
       pgm_check('med', $$d < '2018-01-01'$$);
