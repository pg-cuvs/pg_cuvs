-- am_scan_count.sql: verify pg_stat_user_indexes.idx_scan increments once per
-- index search across pg_cuvs AMs and index-backed CustomScans, and that
-- PG 18+ EXPLAIN (ANALYZE) reports Index Searches = N (not 0), including when
-- pg_cuvs_hnsw delegates to pgvector 0.8.0/0.8.1.
--
-- Covers:
--   1. cagra (default storage: page-format when CUVS_PAGE_FORMAT=1, legacy when 0)
--      - single scans (LIMIT 5): idx_scan += 1 per scan, Index Searches: 1
--      - LATERAL rescan (3 queries): idx_scan += 3, Index Searches: 3
--      - exact continuation past cuvs.k (cursor fetching 10 rows with cuvs.k=4):
--        idx_scan += 1 (no double-count when continuation begins)
--      - CuvsFilteredScan (cuvs.filtered_knn_hook=on): matching filter AND
--        empty filter (ntids == 0, 0 rows) each increment idx_scan by 1
--   2. cagra forced legacy path (undeclared-dim expression index, even under PF=1)
--      - cagra search, brute_force search_mode, cpu_hnsw_fallback: each += 1
--   3. CuvsSearchMore (cuvs.search_more=on on plain NOT NULL cagra index)
--      - under PF=0, asserts CuvsSearchMore answers directly (First Attempts: 1,
--        child never executed) and increments idx_scan by 1
--      - under PF=1, verifies page-format scan increments idx_scan by 1
--   4. ivfpq: single scans, LATERAL rescan (3 queries)
--   5. flat: single scans, LATERAL rescan (3 queries)
--   6. pg_cuvs_hnsw:
--      - cover merge drain (CERTIFIED with non-empty ledger): idx_scan += 1,
--        Index Searches: 1
--      - plain delegated graph path (after pg_cuvs_cover_recertify empties the
--        ledger): single (idx_scan += 1, Index Searches: 1) and LATERAL 3-query
--        rescan (idx_scan += 3, Index Searches: 3)
--      - exact scan path (cuvs.hnsw_exact_scan=on): single + LATERAL 3-query
--      - cover_build_merge early fallback (descriptor invalidated between
--        cover_rescan and cover_next): idx_scan += 2, Index Searches: 2
--
-- Intentionally excluded from index scan counting (not planner IndexScans):
--   - pg_cuvs_batch_search() / cuvs_filtered_knn() SRFs
--   - CuvsTransientBF (no-index table CustomScan)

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

-- Under PF=0 (legacy index, relation size 0), assert EXPLAIN (ANALYZE) runs
-- CuvsSearchMore directly (First Attempts: 1 and child never executed).
-- Under PF=1 (page-format index), execute the query via Index Scan.
CREATE FUNCTION pg_temp._asc_search_more_check(q text, idx regclass) RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
    line           text;
    is_legacy      boolean := pg_relation_size(idx) = 0;
    saw_more       boolean := false;
    saw_attempt    boolean := false;
    saw_never_exec boolean := false;
    saw_index      boolean := false;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (ANALYZE, COSTS OFF) ' || q LOOP
        IF position('CuvsSearchMore' IN line) > 0 THEN
            saw_more := true;
        END IF;
        IF line ~ 'First Attempts: 1$' THEN
            saw_attempt := true;
        END IF;
        IF position('Index Scan using ' || idx::text IN line) > 0 THEN
            saw_index := true;
            IF position('never executed' IN line) > 0 THEN
                saw_never_exec := true;
            END IF;
        END IF;
    END LOOP;
    IF is_legacy THEN
        IF NOT (saw_more AND saw_attempt AND saw_never_exec) THEN
            RAISE EXCEPTION 'expected direct CuvsSearchMore on legacy %, got more=% attempt=% never_exec=%',
                idx, saw_more, saw_attempt, saw_never_exec;
        END IF;
    ELSE
        IF NOT saw_index THEN
            RAISE EXCEPTION 'expected Index Scan using % on page-format build', idx;
        END IF;
    END IF;
    RETURN true;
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

-- Filtered CustomScan (CuvsFilteredScan): non-empty match increments by 1.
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

-- Empty filter (ntids == 0, 0 rows): still counts as 1 index search (matching
-- built-in AMs where a search returning zero rows increments idx_scan).
BEGIN;
SET LOCAL cuvs.filtered_knn_hook = on;
SET LOCAL cuvs.k = 20;
SELECT pg_temp._asc_plan_has(
    'SELECT id FROM asc_cagra WHERE tag = 999 ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'CuvsFilteredScan'
) AS cagra_filtered_empty_plan;
SELECT count(*) AS cagra_filtered_empty_rows FROM (
    SELECT id FROM asc_cagra WHERE tag = 999 ORDER BY v <-> '[10,3,1,0]'::vector(4) LIMIT 5
) s;
COMMIT;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_cagra_i') - :cagra_before AS cagra_delta_after_filtered_empty;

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
-- 3. CuvsSearchMore (cuvs_more_build direct path on legacy PF=0; normal
--    page-format scan on PF=1)
-- ----------------------------------------------------------------------
CREATE TABLE asc_more (id int, v vector(4) NOT NULL);
INSERT INTO asc_more
SELECT g, ARRAY[g, g % 7, g % 3, 0]::real[]::vector
FROM generate_series(1, 200) g;
CREATE INDEX asc_more_i ON asc_more USING cagra (v vector_l2_ops);
ANALYZE asc_more;

SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_more_i') AS more_before \gset

BEGIN;
SET LOCAL cuvs.search_more = on;
SET LOCAL cuvs.search_mode = 'cagra';
SET LOCAL cuvs.k = 10;
SET LOCAL cuvs.cagra_batch_wait_us = 0;
SET LOCAL cuvs.shard_overfetch = 0;
SET LOCAL cuvs.cpu_hnsw_fallback = off;
SELECT pg_temp._asc_search_more_check(
    'SELECT id FROM asc_more ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_more_i'
) AS search_more_ok;
COMMIT;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_more_i') - :more_before AS search_more_delta;

-- ----------------------------------------------------------------------
-- 4. ivfpq AM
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
-- 5. flat AM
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
-- 6. pg_cuvs_hnsw AM: cover merge drain, plain delegated graph path (single
--    + LATERAL rescan), exact scan path (single + LATERAL), and
--    cover_build_merge early fallback
-- ----------------------------------------------------------------------
CREATE TABLE asc_hnsw (id int, v vector(4));
CREATE INDEX asc_hnsw_i ON asc_hnsw USING pg_cuvs_hnsw (v vector_l2_ops);
BEGIN;
SET LOCAL cuvs.cover_verify_inserts = off;
INSERT INTO asc_hnsw
SELECT g, ARRAY[g, g % 7, g % 3, 0]::real[]::vector
FROM generate_series(1, 80) g;
COMMIT;
ANALYZE asc_hnsw;

-- Flush insert-time cover verification lookups before measuring query scans.
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') AS hnsw_before \gset

-- (a) Cover merge drain (CERTIFIED with non-empty ledger)
SELECT (pg_cuvs_hnsw_cover_status('asc_hnsw_i')->>'class') = 'certified'
   AND (pg_cuvs_hnsw_cover_status('asc_hnsw_i')->>'ledger_keys')::int > 0
    AS hnsw_merge_setup;
SELECT pg_temp._asc_explain_check(
    'SELECT id FROM asc_hnsw ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_hnsw_i', 1
) AS hnsw_merge_explain;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') - :hnsw_before AS hnsw_delta_after_merge;

-- (b) Recertify to empty ledger so scans take the plain delegated graph path
--     (cover_next -> state->original.amgettuple directly). Tests single scan
--     and 3-query LATERAL rescan (verifies PG 18+ nsearches guard for pgvector
--     0.8.0/0.8.1 and no double-count on 0.8.2+/1.0).
SELECT pg_cuvs_cover_recertify('asc_hnsw_i') IS NOT NULL
   AND (pg_cuvs_hnsw_cover_status('asc_hnsw_i')->>'class') = 'certified'
   AND (pg_cuvs_hnsw_cover_status('asc_hnsw_i')->>'ledger_keys')::int = 0
    AS hnsw_delegated_setup;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') AS hnsw_del_before \gset

SELECT pg_temp._asc_explain_check(
    'SELECT id FROM asc_hnsw ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_hnsw_i', 1
) AS hnsw_graph_explain;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') - :hnsw_del_before AS hnsw_delta_after_graph;

SELECT pg_temp._asc_explain_check(
    'SELECT q.qid, r.id FROM (VALUES (1, ''[1,1,1,0]''::vector(4)), (2, ''[25,4,1,0]''::vector(4)), (3, ''[60,4,0,0]''::vector(4))) AS q(qid, qv) CROSS JOIN LATERAL (SELECT id FROM asc_hnsw ORDER BY v <-> q.qv LIMIT 3) r',
    'asc_hnsw_i', 3
) AS hnsw_graph_lateral_explain;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') - :hnsw_del_before AS hnsw_delta_after_graph_lateral;

-- (c) Explicit exact scan path (cuvs.hnsw_exact_scan = on): single + LATERAL
BEGIN;
SET LOCAL cuvs.hnsw_exact_scan = on;
SELECT pg_temp._asc_explain_check(
    'SELECT id FROM asc_hnsw ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 5',
    'asc_hnsw_i', 1
) AS hnsw_exact_explain;
COMMIT;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') - :hnsw_del_before AS hnsw_delta_after_exact;

BEGIN;
SET LOCAL cuvs.hnsw_exact_scan = on;
SELECT pg_temp._asc_explain_check(
    'SELECT q.qid, r.id FROM (VALUES (1, ''[1,1,1,0]''::vector(4)), (2, ''[25,4,1,0]''::vector(4)), (3, ''[60,4,0,0]''::vector(4))) AS q(qid, qv) CROSS JOIN LATERAL (SELECT id FROM asc_hnsw ORDER BY v <-> q.qv LIMIT 3) r',
    'asc_hnsw_i', 3
) AS hnsw_exact_lateral_explain;
COMMIT;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') - :hnsw_del_before AS hnsw_delta_after_exact_lateral;

-- (d) cover_build_merge() early fallback: populate ledger with 1 row so
--     cover_rescan chooses merge_mode = true, then invalidate the descriptor
--     between ExecReScanResult (which rescans the inner IndexScan) and
--     ExecProcNode (which calls cover_next -> cover_build_merge).
--     Iteration 1 takes normal merge drain (+1); iteration 2 sees LOST !=
--     CERTIFIED inside cover_build_merge() and takes the early exact fallback
--     (+1), yielding total idx_scan delta = 2 and PG 18+ Index Searches: 2.
BEGIN;
SET LOCAL cuvs.cover_verify_inserts = off;
INSERT INTO asc_hnsw VALUES (81, '[81,4,0,0]');
COMMIT;
SELECT (pg_cuvs_hnsw_cover_status('asc_hnsw_i')->>'class') = 'certified'
   AND (pg_cuvs_hnsw_cover_status('asc_hnsw_i')->>'ledger_keys')::int > 0
    AS hnsw_fallback_setup;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') AS hnsw_fb_before \gset

CREATE FUNCTION pg_temp._asc_inval_on_2(qid int) RETURNS boolean
LANGUAGE plpgsql VOLATILE AS $$
BEGIN
    IF qid = 2 THEN
        PERFORM pg_cuvs_cover_invalidate_all();
    END IF;
    RETURN true;
END $$;

SELECT pg_temp._asc_explain_check(
    'SELECT q.qid, r.id FROM (VALUES (1), (2)) AS q(qid) CROSS JOIN LATERAL (SELECT id FROM (SELECT id FROM asc_hnsw ORDER BY v <-> ''[10,3,1,0]''::vector(4) LIMIT 3) s WHERE (SELECT pg_temp._asc_inval_on_2(q.qid)) OFFSET 0) r',
    'asc_hnsw_i', 2
) AS hnsw_merge_early_fallback_explain;
SELECT (pg_cuvs_hnsw_cover_status('asc_hnsw_i')->>'class') = 'lost'
    AS hnsw_fallback_invalidated;
SELECT pg_stat_force_next_flush();
SELECT pg_temp._asc_idx_scan('asc_hnsw_i') - :hnsw_fb_before AS hnsw_delta_after_early_fallback;

-- Cleanup
DROP TABLE asc_cagra, asc_cagra_leg, asc_more, asc_ivfpq, asc_flat, asc_hnsw;
DROP FUNCTION asc_id(vector);
