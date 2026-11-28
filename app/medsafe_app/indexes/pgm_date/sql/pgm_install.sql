-- Installation, catalog definitions and advertised capabilities.
CREATE EXTENSION pgm_date;

SELECT amname, amtype FROM pg_am WHERE amname = 'pgm';

-- Every operator must be the btree operator of the same type and strategy.
SELECT c.opcname, p.amopstrategy, p.amopopr::regoperator,
       p.amopopr = b.amopopr AS same_as_btree
FROM pg_amop p
JOIN pg_opclass c ON c.opcfamily = p.amopfamily AND c.opcname IN ('date_pgm_ops', 'int4_pgm_ops')
JOIN pg_opclass bc ON bc.opcname = CASE c.opcname WHEN 'date_pgm_ops' THEN 'date_ops' ELSE 'int4_ops' END
     AND bc.opcmethod = (SELECT oid FROM pg_am WHERE amname = 'btree')
JOIN pg_amop b ON b.amopfamily = bc.opcfamily AND b.amopstrategy = p.amopstrategy
     AND b.amoplefttype = c.opcintype AND b.amoprighttype = c.opcintype
ORDER BY 1, 2;

SELECT opcname, amvalidate(oid) FROM pg_opclass WHERE opcname IN ('date_pgm_ops', 'int4_pgm_ops') ORDER BY 1;

-- amvalidate rejects an opclass whose operators are not btree date_ops.
CREATE OPERATOR CLASS bad_pgm_ops FOR TYPE date USING pgm AS
    OPERATOR 1 < (date, date), OPERATOR 3 <> (date, date);
SELECT amvalidate(oid) FROM pg_opclass WHERE opcname = 'bad_pgm_ops';
DROP OPERATOR CLASS bad_pgm_ops USING pgm;

SELECT p.name, pg_indexam_has_property(a.oid, p.name)
FROM pg_am a,
     unnest(ARRAY['can_order', 'can_unique', 'can_multi_col', 'can_include']) AS p(name)
WHERE a.amname = 'pgm';

-- Unsupported definitions are refused (a unique index is supported: see pgm_unique).
CREATE TABLE cap (d date, e date, n int, t text);
CREATE INDEX ON cap USING pgm (d) WITH (epsilon = 63);
CREATE INDEX ON cap USING pgm (d) WITH (epsilon = 512);
CREATE INDEX ON cap USING pgm (d) WITH (foo = 1);
CREATE UNIQUE INDEX ON cap USING pgm (d);
CREATE INDEX ON cap USING pgm (d, e);
CREATE INDEX ON cap USING pgm (d) INCLUDE (e);
CREATE INDEX ON cap USING pgm (t);
CREATE INDEX ON cap USING pgm (n);
CREATE INDEX cap_ok ON cap USING pgm (d) WITH (epsilon = 256);
ALTER INDEX cap_ok SET (epsilon = 100);
SELECT epsilon, n_keys, n_tids, total_pages FROM pgm_index_stats('cap_ok');
SELECT * FROM pgm_index_stats('cap');
DROP TABLE cap;
