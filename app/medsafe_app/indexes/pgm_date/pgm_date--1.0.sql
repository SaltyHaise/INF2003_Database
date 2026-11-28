/* pgm_date--1.0.sql */

\echo Use "CREATE EXTENSION pgm_date" to load this file. \quit

CREATE FUNCTION pgm_handler(internal)
RETURNS index_am_handler
AS 'MODULE_PATHNAME'
LANGUAGE C STRICT;

CREATE ACCESS METHOD pgm TYPE INDEX HANDLER pgm_handler;
COMMENT ON ACCESS METHOD pgm IS 'PGM (Piecewise Geometric Model) learned index';

-- Strategy numbers follow btree (1 <, 2 <=, 3 =, 4 >=, 5 >). The index
-- compares date and int4 keys as 4-byte integers, so pgm_validate() checks
-- that each operator is the one btree's date_ops / int4_ops uses for the
-- same strategy.
CREATE OPERATOR CLASS date_pgm_ops
DEFAULT FOR TYPE date USING pgm AS
    OPERATOR 1 <  (date, date),
    OPERATOR 2 <= (date, date),
    OPERATOR 3 =  (date, date),
    OPERATOR 4 >= (date, date),
    OPERATOR 5 >  (date, date);

CREATE OPERATOR CLASS int4_pgm_ops
DEFAULT FOR TYPE int4 USING pgm AS
    OPERATOR 1 <  (int4, int4),
    OPERATOR 2 <= (int4, int4),
    OPERATOR 3 =  (int4, int4),
    OPERATOR 4 >= (int4, int4),
    OPERATOR 5 >  (int4, int4);

-- Metapage counters of a pgm index (tests, benchmarks).
CREATE FUNCTION pgm_index_stats(index regclass,
    OUT epsilon int, OUT n_keys bigint, OUT n_tids bigint,
    OUT n_segments int, OUT model_height int, OUT model_bytes bigint,
    OUT model_pages bigint, OUT key_pages bigint, OUT posting_pages bigint,
    OUT delta_entries bigint, OUT total_pages bigint)
AS 'MODULE_PATHNAME'
LANGUAGE C STRICT;
REVOKE EXECUTE ON FUNCTION pgm_index_stats(regclass) FROM PUBLIC;
