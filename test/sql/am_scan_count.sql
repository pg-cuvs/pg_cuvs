-- am_scan_count.sql: verify pg_stat_user_indexes.idx_scan increments exactly
-- once per index search across all pg_cuvs AMs and scan paths, and that PG 18+
-- EXPLAIN (ANALYZE) reports Index Searches = N (not 0).
--
-- Covers:
--   1. cagra (default storage: page-format when CUVS_PAGE_FORMAT=1, legacy when 0)
--      - single scans (LIMIT 5): idx_scan += 1 per scan, Index Searches: 1
--      - LATERAL rescan (3 queries): idx_scan += 3, Index Searches: 3
--      - exact continuation past cuvs.k (cursor fetching 10 rows with cuvs.k=4):
--        idx_scan += 1 (no double-count when continuation begins)
--      - CuvsFilteredScan (cuvs.filtered_knn_hook=on): idx_scan += 1
--   2. cagra forced legacy path (undeclared-dim expression index, even under PF=1)
--      - cagra search, brute_force search_mode, cpu_hnsw_fallback: each += 1
--   3. ivfpq: single scans, LATERAL rescan (3 queries)
--   4. flat: single scans, LATERAL rescan (3 queries)
--   5. pg_cuvs_hnsw:
--      - normal delegated graph path: idx_scan += 1, Index Searches: 1
--      - exact scan path (cuvs.hnsw_exact_scan=on): idx_scan += 1, Index Searches: 1
--      - LATERAL rescan with cuvs.hnsw_exact_scan=on (3 queries): idx_scan += 3, Index Searches: 3

\set ON_ERROR_STOP on
SET client_min_messages = warning;

CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;

SET stats_fetch_consistency = none;
SET enable_seqscan = off;
SET max_parallel_workers_per_gather = 0;
SET cuvs.enable_phys_cost = off;
SET cuvs.search_mode = 'brute_force';

CREATE FUNCTION pg_temp._asc_idx_scan(idx regclass) RETURNS bigint
LANGUAGE sql AS $$
    SELECT coalesce(
        (SELECT idx_scan FROM pg_stat_user_indexes WHERE indexrelid = idx),
        0
    );
$$;

-- Run EXPLAIN (ANALYZE, COSTS OFF) on q, verify idx_name appears in an Index
-- Scan node, and on PG 18+ assert that Index Searches equals want_searches.
CREATE FUNCTION pg_temp._asc_explain_check(q text, idx_name text, want_searches int)
RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
    line      text;
    saw_index boolean := false;
    saw_srch  boolean := false;
    got_srch  int;
    m         text[];
    is_pg18   boolean := current_setting('server_version_num')::int >= 180000;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (ANALYZE, COSTS OFF) ' || q LOOP
        IF line LIKE '%Index Scan using ' || idx_name || '%' THEN
            saw_index := true;
        END IF;
        IF saw_index AND NOT saw_srch AND line ~ 'Index Searches: [0-9]+' THEN
            m := regexp_match(line, 'Index Searches: ([0-9]+)');
            got_srch := m[1]::int;
            saw_srch := true;
            IF got_srch <> want_searches THEN
                RAISE EXCEPTION 'index %: expected Index Searches: %, got % (line: %)',
                    idx_name, want_searches, got_srch, line;
            END IF;
        END IF;
    END LOOP;
    IF NOT saw_index THEN
        RAISE EXCEPTION 'expected Index Scan using % in plan for: %', idx_name, q;
    END IF;
    IF is_pg18 AND NOT saw_srch THEN
        RAISE EXCEPTION 'PG 18+ EXPLAIN (ANALYZE) did not report Index Searches for %', idx_name;
    END IF;
    RETURN true;
END $$;

CREATE FUNCTION pg_temp._asc_plan_has(q text, needle text) RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
    line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
        IF position(needle IN line) > 0 THEN
            RETURN true;
        END IF;
    END LOOP;
    RETURN false;
END $$;

CREATE FUNCTION asc_id(v vector) RETURNS vector
LANGUAGE sql IMMUTABLE STRICT AS $$ SELECT v $$;

-- ----------------------------------------------------------------------
-- 1. cagra (default storage: page-format when PF=1, legacy when PF=0)
-- ----------------------------------------------------------------------
CREATE TABLE asc_cagra (id int, tag int, v vector(4));
INSERT INTO asc_cagra
SELECT g, g % 4, ARRAY[g, g % 7, g % 3, 0]::real[]::vector
FROM generate_series(1, 200) g;
CREATE INDEX asc_cagra_i ON asc_cagra USING cagra (v vector_l2_ops);
ANALYZE asc_cagra;
SET cuvs.search_mode = 'cagra';

SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_cagra_i') AS cagra_before \gset

SELECT pg_temp._asc_explain_check(
    'SELECT id FROM asc_cagra ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_cagra_i', 1
) AS cagra_explain_1;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_cagra_i') - :cagra_before AS cagra_delta_1;

SELECT count(*) AS cagra_rows_2 FROM (
    SELECT id FROM asc_cagra ORDER BY v <-> '[20,6,2,0]'::vector(4) LIMIT 5
) s;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_cagra_i') - :cagra_before AS cagra_delta_2;

-- LATERAL rescan: 3 searches in one query
SELECT pg_temp._asc_explain_check(
    'SELECT q.qid, r.id FROM (VALUES (1, ''[1,1,1,0]''::vector(4)), (2, ''[50,1,2,0]''::vector(4)), (3, ''[100,2,1,0]''::vector(4))) AS q(qid, qv) CROSS JOIN LATERAL (SELECT id FROM asc_cagra ORDER BY v <-> q.qv LIMIT 3) r',
    'asc_cagra_i', 3
) AS cagra_lateral_explain;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_cagra_i') - :cagra_before AS cagra_delta_after_lateral;

-- Exact continuation past cuvs.k via fast-start cursor: fetches 4 from GPU
-- shortlist and 6 via cuvs_scan_exact_continue_next; must count as 1 search.
BEGIN;
SET LOCAL cuvs.k = 4;
DO $$
DECLARE
    c CURSOR FOR SELECT id FROM asc_cagra ORDER BY v <-> '[15,1,0,0]'::vector(4);
    r int;
    n int := 0;
BEGIN
    OPEN c;
    WHILE n < 10 LOOP
        FETCH c INTO r;
        EXIT WHEN NOT FOUND;
        n := n + 1;
    END LOOP;
    CLOSE c;
    IF n <> 10 THEN
        RAISE EXCEPTION 'expected 10 rows from continuation cursor, got %', n;
    END IF;
END $$;
COMMIT;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_cagra_i') - :cagra_before AS cagra_delta_after_cont;

-- Filtered CustomScan (CuvsFilteredScan): must increment idx_scan by 1.
BEGIN;
SET LOCAL cuvs.filtered_knn_hook = on;
SET LOCAL cuvs.k = 20;
SELECT pg_temp._asc_plan_has(
    'SELECT id FROM asc_cagra WHERE tag = 1 ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'CuvsFilteredScan'
) AS cagra_filtered_plan;
SELECT count(*) AS cagra_filtered_rows FROM (
    SELECT id FROM asc_cagra WHERE tag = 1 ORDER BY v <-> '[10,3,1,0]'::vector(4) LIMIT 5
) s;
COMMIT;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_cagra_i') - :cagra_before AS cagra_delta_after_filtered;

-- ----------------------------------------------------------------------
-- 2. cagra forced legacy path (expression index without typmod)
-- ----------------------------------------------------------------------
CREATE TABLE asc_cagra_leg (id int, v vector(4));
INSERT INTO asc_cagra_leg
SELECT g, ARRAY[g, g % 7, g % 3, 0]::real[]::vector
FROM generate_series(1, 200) g;
SET cuvs.search_mode = 'brute_force';
CREATE INDEX asc_cagra_leg_i ON asc_cagra_leg USING cagra (asc_id(v) vector_l2_ops);
SET cuvs.search_mode = 'cagra';
ANALYZE asc_cagra_leg;

SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_cagra_leg_i') AS leg_before \gset

SELECT pg_temp._asc_explain_check(
    'SELECT id FROM asc_cagra_leg ORDER BY asc_id(v) <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_cagra_leg_i', 1
) AS cagra_leg_explain;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_cagra_leg_i') - :leg_before AS cagra_leg_delta_1;

BEGIN;
SET LOCAL cuvs.search_mode = 'brute_force';
SELECT pg_temp._asc_explain_check(
    'SELECT id FROM asc_cagra_leg ORDER BY asc_id(v) <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_cagra_leg_i', 1
) AS cagra_leg_bf_explain;
COMMIT;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_cagra_leg_i') - :leg_before AS cagra_leg_delta_2;

BEGIN;
SET LOCAL cuvs.cpu_hnsw_fallback = on;
SELECT pg_temp._asc_explain_check(
    'SELECT id FROM asc_cagra_leg ORDER BY asc_id(v) <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_cagra_leg_i', 1
) AS cagra_leg_cpufb_explain;
COMMIT;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_cagra_leg_i') - :leg_before AS cagra_leg_delta_3;

-- ----------------------------------------------------------------------
-- 3. ivfpq AM
-- ----------------------------------------------------------------------
CREATE TABLE asc_ivfpq (id int, v vector(4));
INSERT INTO asc_ivfpq
SELECT g, ARRAY[g, g % 7, g % 3, 0]::real[]::vector
FROM generate_series(1, 200) g;
CREATE INDEX asc_ivfpq_i ON asc_ivfpq USING ivfpq (v vector_l2_ops)
    WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
ANALYZE asc_ivfpq;

SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_ivfpq_i') AS ivfpq_before \gset

SELECT pg_temp._asc_explain_check(
    'SELECT id FROM asc_ivfpq ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_ivfpq_i', 1
) AS ivfpq_explain_1;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_ivfpq_i') - :ivfpq_before AS ivfpq_delta_1;

SELECT pg_temp._asc_explain_check(
    'SELECT q.qid, r.id FROM (VALUES (1, ''[1,1,1,0]''::vector(4)), (2, ''[50,1,2,0]''::vector(4)), (3, ''[100,2,1,0]''::vector(4))) AS q(qid, qv) CROSS JOIN LATERAL (SELECT id FROM asc_ivfpq ORDER BY v <-> q.qv LIMIT 3) r',
    'asc_ivfpq_i', 3
) AS ivfpq_lateral_explain;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_ivfpq_i') - :ivfpq_before AS ivfpq_delta_after_lateral;

-- ----------------------------------------------------------------------
-- 4. flat AM
-- ----------------------------------------------------------------------
CREATE TABLE asc_flat (id int, v vector(4));
INSERT INTO asc_flat
SELECT g, ARRAY[g, g % 7, g % 3, 0]::real[]::vector
FROM generate_series(1, 200) g;
CREATE INDEX asc_flat_i ON asc_flat USING flat (v vector_l2_ops);
ANALYZE asc_flat;

SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_flat_i') AS flat_before \gset

SELECT pg_temp._asc_explain_check(
    'SELECT id FROM asc_flat ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_flat_i', 1
) AS flat_explain_1;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_flat_i') - :flat_before AS flat_delta_1;

SELECT pg_temp._asc_explain_check(
    'SELECT q.qid, r.id FROM (VALUES (1, ''[1,1,1,0]''::vector(4)), (2, ''[50,1,2,0]''::vector(4)), (3, ''[100,2,1,0]''::vector(4))) AS q(qid, qv) CROSS JOIN LATERAL (SELECT id FROM asc_flat ORDER BY v <-> q.qv LIMIT 3) r',
    'asc_flat_i', 3
) AS flat_lateral_explain;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_flat_i') - :flat_before AS flat_delta_after_lateral;

-- ----------------------------------------------------------------------
-- 5. pg_cuvs_hnsw AM (delegated graph path + exact scan path)
-- ----------------------------------------------------------------------
CREATE TABLE asc_hnsw (id int, v vector(4));
CREATE INDEX asc_hnsw_i ON asc_hnsw USING pg_cuvs_hnsw (v vector_l2_ops);
INSERT INTO asc_hnsw
SELECT g, ARRAY[g, g % 7, g % 3, 0]::real[]::vector
FROM generate_series(1, 80) g;
ANALYZE asc_hnsw;

-- Flush insert-time cover verification lookups before measuring query scans.
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') AS hnsw_before \gset

SELECT pg_temp._asc_explain_check(
    'SELECT id FROM asc_hnsw ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_hnsw_i', 1
) AS hnsw_graph_explain;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') - :hnsw_before AS hnsw_delta_after_graph;

BEGIN;
SET LOCAL cuvs.hnsw_exact_scan = on;
SELECT pg_temp._asc_explain_check(
    'SELECT id FROM asc_hnsw ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_hnsw_i', 1
) AS hnsw_exact_explain;
COMMIT;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') - :hnsw_before AS hnsw_delta_after_exact;

BEGIN;
SET LOCAL cuvs.hnsw_exact_scan = on;
SELECT pg_temp._asc_explain_check(
    'SELECT q.qid, r.id FROM (VALUES (1, ''[1,1,1,0]''::vector(4)), (2, ''[25,4,1,0]''::vector(4)), (3, ''[60,4,0,0]''::vector(4))) AS q(qid, qv) CROSS JOIN LATERAL (SELECT id FROM asc_hnsw ORDER BY v <-> q.qv LIMIT 3) r',
    'asc_hnsw_i', 3
) AS hnsw_exact_lateral_explain;
COMMIT;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') - :hnsw_before AS hnsw_delta_after_exact_lateral;

-- Cleanup
DROP TABLE asc_cagra, asc_cagra_leg, asc_ivfpq, asc_flat, asc_hnsw;
DROP FUNCTION asc_id(vector);
