-- pg_inf_cost_rejection.sql: regression coverage for Infinity-cost path
-- rejection on PostgreSQL 16-19 across pg_cuvs_hnsw, cagra, and flat.
-- Covers:
--   1. No-LIMIT multi-key ORDER BY (v <-> q, ctid) on pg_cuvs_hnsw must not
--      produce NaN costs or select Incremental Sort -> Index Scan even with
--      enable_indexscan = off (PG 17 + pgvector 1.0 Inf - Inf = NaN guard).
--   2. Extreme seq_page_cost (1e15) must still keep pg_cuvs_hnsw rejected on
--      no-LIMIT and no-ORDER-BY queries (proving +Infinity rejection semantics
--      are preserved rather than clamped below Seq Scan).
--   3. Two-distance-key queries (list_length(indexorderbys) != 1) on cagra and
--      flat with a tie-breaker key (ORDER BY v <-> q1, v <-> q2, ctid LIMIT 5)
--      must not select Incremental Sort -> Index Scan (cost=Infinity..NaN) or
--      raise SQLSTATE 0A000 at execution, and must stay rejected under
--      seq_page_cost = 1e15 as well as on PG 18/19 disabled_nodes=2 ties
--      (enable_seqscan=off + enable_sort=off + parallel Gather).

SET client_min_messages = warning;

CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;

CREATE FUNCTION _icr_plan_ok(q text, idx_name text) RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
    line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN ' || q LOOP
        IF line LIKE '%NaN%' OR line LIKE '%Incremental Sort%' OR line LIKE '%' || idx_name || '%' THEN
            RAISE NOTICE 'unexpected plan line for %: %', idx_name, line;
            RETURN false;
        END IF;
    END LOOP;
    RETURN true;
END $$;

CREATE TABLE icr_t (id int, v vector(2));
CREATE INDEX icr_phnsw ON icr_t USING pg_cuvs_hnsw (v vector_l2_ops);
INSERT INTO icr_t
SELECT i, ('[' || (1 + i % 3) || ',0]')::vector(2)
FROM generate_series(1, 6000) i;
CREATE INDEX icr_cagra ON icr_t USING cagra (v vector_l2_ops);
CREATE INDEX icr_flat  ON icr_t USING flat  (v vector_l2_ops);
ANALYZE icr_t;

-- ----------------------------------------------------------------------
-- 1. pg_cuvs_hnsw: no-LIMIT multi-key ORDER BY + extreme seq_page_cost
-- ----------------------------------------------------------------------
BEGIN;
DROP INDEX icr_cagra, icr_flat;
SET LOCAL cuvs.hnsw_exact_scan = off;
SET LOCAL enable_indexscan = off;
SET LOCAL enable_seqscan = on;
SELECT _icr_plan_ok(
    'SELECT id FROM icr_t ORDER BY v <-> ''[0,0]''::vector(2), ctid',
    'icr_phnsw'
) AS phnsw_multikey_nolimit_safe;
SELECT count(*) AS phnsw_multikey_rows FROM (
    SELECT id FROM icr_t ORDER BY v <-> '[0,0]'::vector(2), ctid
) s;
ROLLBACK;

BEGIN;
DROP INDEX icr_cagra, icr_flat;
SET LOCAL cuvs.hnsw_exact_scan = off;
SET LOCAL seq_page_cost = 1e15;
-- pgvector 1.0+ returns +Infinity for no-LIMIT ORDER BY; 0.8.x only rejects
-- queries without an ORDER BY (DBL_MAX). Check full-table no-ORDER-BY on all
-- pgvector versions (Seq Scan ~4.5e16 > 1e15) and no-LIMIT ORDER BY on 1.0+.
SELECT _icr_plan_ok(
    'SELECT id FROM icr_t WHERE v IS NOT NULL',
    'icr_phnsw'
) AS phnsw_noorderby_inf_preserved,
CASE
    WHEN (SELECT split_part(extversion, '.', 1)::int >= 1
          FROM pg_extension WHERE extname = 'vector')
    THEN _icr_plan_ok(
        'SELECT id FROM icr_t ORDER BY v <-> ''[0,0]''::vector(2)',
        'icr_phnsw'
    )
    ELSE true
END AS phnsw_nolimit_inf_preserved,
CASE
    WHEN (SELECT split_part(extversion, '.', 1)::int >= 1
          FROM pg_extension WHERE extname = 'vector')
    THEN _icr_plan_ok(
        'SELECT id FROM icr_t ORDER BY v <-> ''[0,0]''::vector(2), ctid',
        'icr_phnsw'
    )
    ELSE true
END AS phnsw_multikey_seq1e15_safe;
ROLLBACK;

-- ----------------------------------------------------------------------
-- 2. cagra: 2 distance keys + tie-breaker (list_length != 1)
-- ----------------------------------------------------------------------
BEGIN;
DROP INDEX icr_phnsw, icr_flat;
SET LOCAL enable_indexscan = off;
SET LOCAL enable_seqscan = on;
SELECT _icr_plan_ok(
    'SELECT id FROM icr_t ORDER BY v <-> ''[0,0]''::vector(2), v <-> ''[1,0]''::vector(2), ctid LIMIT 5',
    'icr_cagra'
) AS cagra_2key_safe;
SELECT count(*) AS cagra_2key_rows FROM (
    SELECT id FROM icr_t ORDER BY v <-> '[0,0]'::vector(2), v <-> '[1,0]'::vector(2), ctid LIMIT 5
) s;
SET LOCAL enable_indexscan = on;
SET LOCAL enable_seqscan = off;
SET LOCAL seq_page_cost = 1e15;
SELECT _icr_plan_ok(
    'SELECT id FROM icr_t ORDER BY v <-> ''[0,0]''::vector(2), v <-> ''[1,0]''::vector(2), ctid LIMIT 5',
    'icr_cagra'
) AS cagra_2key_seq1e15_safe,
_icr_plan_ok(
    'SELECT id FROM icr_t WHERE v IS NOT NULL',
    'icr_cagra'
) AS cagra_noorderby_seq1e15_safe;
-- PG 18/19 disabled_nodes=2 tie: Sort (disabled=1) + Parallel Seq Scan
-- (disabled=1) behind Gather (parallel_safe=false) ties Incremental Sort +
-- Index Scan (disabled=2, parallel_safe=true). Without the 1e100 startup
-- guard, NaN total cost yields COSTS_EQUAL and add_path()'s parallel_safe
-- tie-breaker picks Incremental Sort -> Index Scan (cost=Infinity..NaN).
RESET seq_page_cost;
SET LOCAL enable_sort = off;
SET LOCAL parallel_setup_cost = 0;
SET LOCAL parallel_tuple_cost = 0;
SET LOCAL min_parallel_table_scan_size = 0;
SET LOCAL max_parallel_workers_per_gather = 2;
SELECT _icr_plan_ok(
    'SELECT id FROM icr_t ORDER BY v <-> ''[0,0]''::vector(2), v <-> ''[1,0]''::vector(2), ctid LIMIT 5',
    'icr_cagra'
) AS cagra_2key_tie_safe;
SELECT count(*) AS cagra_2key_tie_rows FROM (
    SELECT id FROM icr_t ORDER BY v <-> '[0,0]'::vector(2), v <-> '[1,0]'::vector(2), ctid LIMIT 5
) s;
SET LOCAL enable_gathermerge = off;
SELECT _icr_plan_ok(
    'SELECT id FROM icr_t ORDER BY v <-> ''[0,0]''::vector(2), v <-> ''[1,0]''::vector(2), ctid LIMIT 5',
    'icr_cagra'
) AS cagra_2key_tie_nogm_safe;
ROLLBACK;

-- ----------------------------------------------------------------------
-- 3. flat: 2 distance keys + tie-breaker (list_length != 1)
-- ----------------------------------------------------------------------
BEGIN;
DROP INDEX icr_phnsw, icr_cagra;
SET LOCAL enable_indexscan = off;
SET LOCAL enable_seqscan = on;
SELECT _icr_plan_ok(
    'SELECT id FROM icr_t ORDER BY v <-> ''[0,0]''::vector(2), v <-> ''[1,0]''::vector(2), ctid LIMIT 5',
    'icr_flat'
) AS flat_2key_safe;
SELECT count(*) AS flat_2key_rows FROM (
    SELECT id FROM icr_t ORDER BY v <-> '[0,0]'::vector(2), v <-> '[1,0]'::vector(2), ctid LIMIT 5
) s;
SET LOCAL enable_indexscan = on;
SET LOCAL enable_seqscan = off;
SET LOCAL seq_page_cost = 1e15;
SELECT _icr_plan_ok(
    'SELECT id FROM icr_t ORDER BY v <-> ''[0,0]''::vector(2), v <-> ''[1,0]''::vector(2), ctid LIMIT 5',
    'icr_flat'
) AS flat_2key_seq1e15_safe,
_icr_plan_ok(
    'SELECT id FROM icr_t WHERE v IS NOT NULL',
    'icr_flat'
) AS flat_noorderby_seq1e15_safe;
-- PG 18/19 disabled_nodes=2 parallel tie (same guard as cagra above).
RESET seq_page_cost;
SET LOCAL enable_sort = off;
SET LOCAL parallel_setup_cost = 0;
SET LOCAL parallel_tuple_cost = 0;
SET LOCAL min_parallel_table_scan_size = 0;
SET LOCAL max_parallel_workers_per_gather = 2;
SELECT _icr_plan_ok(
    'SELECT id FROM icr_t ORDER BY v <-> ''[0,0]''::vector(2), v <-> ''[1,0]''::vector(2), ctid LIMIT 5',
    'icr_flat'
) AS flat_2key_tie_safe;
SELECT count(*) AS flat_2key_tie_rows FROM (
    SELECT id FROM icr_t ORDER BY v <-> '[0,0]'::vector(2), v <-> '[1,0]'::vector(2), ctid LIMIT 5
) s;
ROLLBACK;

-- Cleanup
DROP TABLE icr_t;
DROP FUNCTION _icr_plan_ok(text, text);
