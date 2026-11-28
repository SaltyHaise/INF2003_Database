-- Unique pgm indexes (int4 and date): build, insert, update, foreign keys,
-- ON CONFLICT and the refused cases. Concurrency is in specs/pgm_unique.spec.

CREATE TABLE u (id int, v text);
INSERT INTO u SELECT g, 'x' FROM generate_series(1, 1000) g;
INSERT INTO u VALUES (10, 'dup');
CREATE UNIQUE INDEX u_pgm ON u USING pgm (id);              -- duplicated key: refused
DELETE FROM u WHERE v = 'dup';
CREATE UNIQUE INDEX u_pgm ON u USING pgm (id);
SELECT indisunique, indisvalid FROM pg_index WHERE indexrelid = 'u_pgm'::regclass;

-- inserts and updates
INSERT INTO u VALUES (10, 'dup');                           -- duplicate of a base key
INSERT INTO u VALUES (5000, 'ok');
INSERT INTO u VALUES (5000, 'dup');                         -- duplicate of a delta key
INSERT INTO u VALUES (NULL, 'n1'), (NULL, 'n2');            -- NULLs never conflict
UPDATE u SET id = 11 WHERE id = 12;                         -- key change to a taken key
UPDATE u SET v = 'y' WHERE id = 12;                         -- same key, new index entry
UPDATE u SET v = 'z' WHERE id = 12;
UPDATE u SET id = 12000 WHERE id = 12;                      -- key change to a free key
INSERT INTO u VALUES (12, 'reuse');                         -- old key is free again
SELECT count(*) FROM u;

-- delete and re-insert the same key in one transaction; a duplicate inside a
-- transaction is caught, and the rollback leaves the key free
BEGIN; DELETE FROM u WHERE id = 20; INSERT INTO u VALUES (20, 'again'); COMMIT;
SELECT v FROM u WHERE id = 20;
BEGIN; INSERT INTO u VALUES (6000, 'a'); INSERT INTO u VALUES (6000, 'b'); ROLLBACK;
INSERT INTO u VALUES (6000, 'c');

-- After VACUUM removes dead entries, their keys can be used again.
DELETE FROM u WHERE id BETWEEN 100 AND 199;
VACUUM u;
INSERT INTO u SELECT g, 'back' FROM generate_series(100, 199) g;
SELECT count(*) FROM u WHERE id BETWEEN 100 AND 199;

-- uniqueness holds under the planner's own choice of plan
SET enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT v FROM u WHERE id = 20;
SELECT v FROM u WHERE id = 20;
RESET enable_seqscan;

-- a unique pgm index can be the target of foreign keys and ON CONFLICT
CREATE TABLE child (cid int, uid int REFERENCES u (id));
INSERT INTO child VALUES (1, 10);
INSERT INTO child VALUES (2, 99999);
DELETE FROM u WHERE id = 10;
INSERT INTO u VALUES (30, 'c') ON CONFLICT (id) DO NOTHING;
INSERT INTO u VALUES (31, 'c') ON CONFLICT (id) DO UPDATE SET v = 'upd' RETURNING id, v;
INSERT INTO u VALUES (7000, 'new') ON CONFLICT (id) DO NOTHING RETURNING id, v;

-- but PostgreSQL only lets btree back a constraint
ALTER TABLE u ADD CONSTRAINT u_pk PRIMARY KEY USING INDEX u_pgm;
ALTER TABLE u ADD CONSTRAINT u_uq UNIQUE USING INDEX u_pgm;

-- date keys
CREATE TABLE d (x date, n int);
INSERT INTO d VALUES ('2026-01-01', 1);
CREATE UNIQUE INDEX d_pgm ON d USING pgm (x);
INSERT INTO d VALUES ('2026-01-01', 2);
INSERT INTO d VALUES ('2026-01-02', 3);
INSERT INTO d VALUES ('infinity', 4), ('-infinity', 5);
INSERT INTO d VALUES ('infinity', 6);

-- refused: NULLS NOT DISTINCT, multicolumn, INCLUDE
CREATE UNIQUE INDEX ON u USING pgm (id) NULLS NOT DISTINCT;
CREATE UNIQUE INDEX ON u USING pgm (id, id);
CREATE UNIQUE INDEX ON u USING pgm (id) INCLUDE (v);

-- partial unique index: uniqueness applies only inside the predicate
CREATE TABLE pu (k int, active bool);
CREATE UNIQUE INDEX pu_pgm ON pu USING pgm (k) WHERE active;
INSERT INTO pu VALUES (1, true), (1, false), (1, false);
INSERT INTO pu VALUES (1, true);
UPDATE pu SET active = true WHERE k = 1 AND NOT active;

-- CREATE UNIQUE INDEX CONCURRENTLY, also with a duplicate
CREATE TABLE cc (k int);
INSERT INTO cc SELECT g FROM generate_series(1, 2000) g;
CREATE UNIQUE INDEX CONCURRENTLY cc_pgm ON cc USING pgm (k);
INSERT INTO cc VALUES (5);
DROP INDEX cc_pgm;
INSERT INTO cc VALUES (5);
CREATE UNIQUE INDEX CONCURRENTLY cc_pgm ON cc USING pgm (k);
SELECT indisvalid FROM pg_index WHERE indexrelid = 'cc_pgm'::regclass;
DROP INDEX cc_pgm;

-- REINDEX keeps a unique index unique
REINDEX INDEX u_pgm;
INSERT INTO u VALUES (5000, 'again');

-- ON CONFLICT: a speculative insert that loses to an existing (base or delta) key
INSERT INTO u VALUES (5000, 'spec') ON CONFLICT (id) DO NOTHING RETURNING id;
INSERT INTO u VALUES (200, 'spec') ON CONFLICT (id) DO UPDATE SET v = 'spec-upd' RETURNING id, v;
INSERT INTO u VALUES (8001, 'spec'), (8001, 'spec2') ON CONFLICT (id) DO NOTHING RETURNING id, v;
