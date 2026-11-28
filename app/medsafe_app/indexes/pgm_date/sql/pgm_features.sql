-- Persistence variants and index flavours. Uses pgm_check() from pgm_query.sql.

-- Unlogged table: the init fork holds an empty metapage.
CREATE UNLOGGED TABLE ul (id int, d date);
INSERT INTO ul SELECT i, DATE '2020-01-01' + i % 300 FROM generate_series(1, 3000) i;
CREATE INDEX ul_pgm ON ul USING pgm (d);
INSERT INTO ul VALUES (5000, '2020-02-02');
SELECT pgm_check('ul', $$d = '2020-02-02'$$), pgm_check('ul', $$d > '2020-10-01'$$);

-- Temporary table (local buffers).
CREATE TEMP TABLE tt (id int, d date);
INSERT INTO tt SELECT i, DATE '1999-01-01' + i % 800 FROM generate_series(1, 3000) i;
CREATE INDEX tt_pgm ON tt USING pgm (d);
INSERT INTO tt VALUES (5000, '1999-12-31');
DELETE FROM tt WHERE id < 100;
VACUUM tt;
SELECT pgm_check('tt', $$d = '1999-12-31'$$), pgm_check('tt', $$d < '1999-03-01'$$);

-- Partial index: only rows matching the predicate are indexed.
CREATE TABLE pt (id int, d date, active bool);
INSERT INTO pt SELECT i, DATE '2020-01-01' + i % 500, i % 3 = 0 FROM generate_series(1, 6000) i;
CREATE INDEX pt_pgm ON pt USING pgm (d) WHERE active;
INSERT INTO pt VALUES (9000, '2020-03-03', true), (9001, '2020-03-03', false);
SELECT pgm_check('pt', $$active AND d = '2020-03-03'$$),
       pgm_check('pt', $$active AND d BETWEEN '2020-02-01' AND '2020-02-10'$$);

-- Expression index on a date-valued expression.
CREATE TABLE ex (id int, ts timestamp);
INSERT INTO ex SELECT i, TIMESTAMP '2020-01-01' + i * INTERVAL '7 hours' FROM generate_series(1, 4000) i;
CREATE INDEX ex_pgm ON ex USING pgm ((ts::date));
SELECT pgm_check('ex', $$ts::date = '2020-03-01'$$), pgm_check('ex', $$ts::date < '2020-01-05'$$);

-- Partitioned table: one pgm index per partition.
CREATE TABLE pp (id int, d date) PARTITION BY RANGE (d);
CREATE TABLE pp_old PARTITION OF pp FOR VALUES FROM (MINVALUE) TO ('2020-01-01');
CREATE TABLE pp_new PARTITION OF pp FOR VALUES FROM ('2020-01-01') TO (MAXVALUE);
CREATE INDEX pp_pgm ON pp USING pgm (d);
INSERT INTO pp SELECT i, DATE '2019-06-01' + i % 400 FROM generate_series(1, 4000) i;
SELECT count(*) FROM pg_class c JOIN pg_am a ON a.oid = c.relam
WHERE a.amname = 'pgm' AND c.relname LIKE 'pp_%';
SET enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT count(*) FROM pp WHERE d BETWEEN '2019-12-30' AND '2020-01-02';
SELECT count(*) FROM pp WHERE d BETWEEN '2019-12-30' AND '2020-01-02';
RESET enable_seqscan;
SELECT count(*) FROM pp WHERE d BETWEEN '2019-12-30' AND '2020-01-02';

-- pgm_index_stats is not granted to PUBLIC and only accepts pgm indexes.
CREATE ROLE pgm_nobody;
SET ROLE pgm_nobody;
SELECT * FROM pgm_index_stats('ul_pgm');
RESET ROLE;
DROP ROLE pgm_nobody;
SELECT * FROM pgm_index_stats('dx_bt_d');

-- Each scan counts as one index search (EXPLAIN "Index Searches") and in
-- pg_stat_user_indexes; the search runs inside the executor node.
SET enable_seqscan = off;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
SELECT count(*) FROM ul WHERE d = '2020-02-02';
SET enable_bitmapscan = off;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
SELECT count(*) FROM ul WHERE d = '2020-02-02';
RESET enable_seqscan;
RESET enable_bitmapscan;
SELECT pg_stat_force_next_flush();
SELECT idx_scan >= 2 AS counted FROM pg_stat_user_indexes WHERE indexrelname = 'ul_pgm';
