-- int4 operator class: the same oracle comparison as pgm_query (seq scan vs
-- pgm index scan vs pgm bitmap scan vs btree), using pgm_check() defined there.

CREATE TABLE ix (id int, d int);
INSERT INTO ix SELECT i, ((i::bigint * 7919) % 100003)::int - 50000 FROM generate_series(1, 20000) i;
INSERT INTO ix SELECT 20000 + i, 42 FROM generate_series(1, 2000) i;          -- duplicate spike
INSERT INTO ix SELECT 22000 + i, ((i::bigint * i * 53) % 2147483647)::int - 1073741824
    FROM generate_series(1, 500) i;                                            -- sparse, wide gaps
INSERT INTO ix VALUES (30001, NULL), (30002, 2147483647), (30003, -2147483648),
    (30004, 2147483646), (30005, -2147483647), (30006, 0);
CREATE TABLE ix_bt AS SELECT * FROM ix;
CREATE INDEX ix_bt_d ON ix_bt (d);
CREATE INDEX ix_pgm ON ix USING pgm (d) WITH (epsilon = 16);
ANALYZE ix, ix_bt;

CREATE TABLE ipreds (n serial, pred text);
INSERT INTO ipreds (pred) VALUES
    ($$d = 42$$),                                    -- heavy duplicates
    ($$d = 0$$), ($$d = -50000$$), ($$d = 50002$$),
    ($$d = 2147483647$$), ($$d = -2147483648$$),     -- int4 limits
    ($$d = 2147483646$$), ($$d = -2147483647$$),
    ($$d > 2147483646$$), ($$d < -2147483647$$),
    ($$d >= 2147483647$$), ($$d <= -2147483648$$),
    ($$d > 2147483647$$), ($$d < -2147483648$$),      -- empty
    ($$d >= -100 AND d <= 100$$), ($$d > -100 AND d < 100$$),
    ($$d BETWEEN 7 AND 7$$),
    ($$d < 0$$), ($$d >= 0$$), ($$d > 40000$$),
    ($$d >= -2147483648 AND d <= 2147483647$$),       -- all non-NULL rows
    ($$d > 10 AND d < 5$$), ($$d = 1 AND d = 2$$),    -- contradictory
    ($$d >= 1000 AND d >= 2000 AND d < 30000 AND d <= 40000$$),
    ($$d > -1073741824 AND d < 1073741824$$);

SELECT n, pgm_check('ix', pred) FROM ipreds ORDER BY n;

-- Same matrix for every supported epsilon.
DO $$
DECLARE
    eps int;
    bad int;
BEGIN
    FOREACH eps IN ARRAY ARRAY[16, 32, 64, 128, 256] LOOP
        DROP INDEX ix_pgm;
        EXECUTE format('CREATE INDEX ix_pgm ON ix USING pgm (d) WITH (epsilon = %s)', eps);
        SELECT count(*) INTO bad FROM ipreds WHERE pgm_check('ix', pred) NOT LIKE 'ok%';
        RAISE NOTICE 'epsilon %: % failing predicates', eps, bad;
    END LOOP;
END $$;

-- Rows added after the build are found (delta), and so are updates.
INSERT INTO ix SELECT 40000 + i, i * 3 FROM generate_series(1, 3000) i;
INSERT INTO ix_bt SELECT 40000 + i, i * 3 FROM generate_series(1, 3000) i;
UPDATE ix SET d = d + 1 WHERE id < 100;
UPDATE ix_bt SET d = d + 1 WHERE id < 100;
SELECT n, pgm_check('ix', pred) FROM ipreds WHERE n IN (1, 2, 15, 16, 20, 21) ORDER BY n;
SELECT delta_entries > 0 AS has_delta FROM pgm_index_stats('ix_pgm');

-- A date index and an int4 index can coexist on one table.
CREATE TABLE both_t (a date, b int);
INSERT INTO both_t SELECT DATE '2020-01-01' + i, i FROM generate_series(1, 500) i;
CREATE INDEX both_a ON both_t USING pgm (a);
CREATE INDEX both_b ON both_t USING pgm (b);
SET enable_seqscan = off; SET enable_bitmapscan = off;
SELECT count(*) FROM both_t WHERE a >= '2020-06-01' AND a < '2020-07-01';
SELECT count(*) FROM both_t WHERE b >= 100 AND b < 200;
RESET enable_seqscan; RESET enable_bitmapscan;

-- Other integer types are not in the opclass, so they cannot be indexed.
CREATE TABLE wide (a bigint, b smallint);
CREATE INDEX ON wide USING pgm (a);
CREATE INDEX ON wide USING pgm (b);
