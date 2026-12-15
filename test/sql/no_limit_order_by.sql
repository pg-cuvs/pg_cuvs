-- no_limit_order_by.sql — WBS 1.3.22: reject no-LIMIT ORDER BY index scans when
-- enable_seqscan = on (matching pgvector 1.0 commit 54f7c15).
--
-- cagra, flat, and ivfpq each stop returning tuples at cuvs.k (default 100).
-- On a table with N > cuvs.k rows, picking an index scan for an ORDER BY query
-- without LIMIT silently truncates the SQL result to cuvs.k rows (and makes
-- OFFSET > cuvs.k return 0 rows). Costing root->tuple_fraction <= 0 && enable_seqscan
-- at 1e15 routes those queries to Seq Scan + Sort so all N rows are returned,
-- while preserving:
--   * enable_seqscan = off escape hatch (still uses index, capped at cuvs.k)
--   * normal ORDER BY ... LIMIT k queries
--   * cursors (cursor_tuple_fraction > 0)
--   * non-materialized CTE / subquery LIMIT propagation
--   * #141 unordered scan rejection (both enable_seqscan on and off)
--   * zero pg_stat_gpu_fallback increments (query-shape reject, not GPU fallback)
-- and switching MATERIALIZED CTE with outer LIMIT to Seq Scan (exact answer).
--
-- REQUIRES: pg_cuvs_server running; cuvs.index_dir writable.
\set ON_ERROR_STOP on
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
SET cuvs.index_dir = '/tmp/cuvs_indexes';

CREATE FUNCTION nl_plan_has(q text, pat text) RETURNS boolean AS $$
DECLARE line text;
BEGIN
  FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
    IF line LIKE '%' || pat || '%' THEN RETURN true; END IF;
  END LOOP;
  RETURN false;
END$$ LANGUAGE plpgsql;

CREATE FUNCTION nl_uses_index(q text, idx text) RETURNS boolean AS $$
  SELECT nl_plan_has(q, idx);
$$ LANGUAGE sql;

CREATE FUNCTION nl_exec_rowcount(q text) RETURNS int AS $$
DECLARE n int;
BEGIN
  EXECUTE q;
  GET DIAGNOSTICS n = ROW_COUNT;
  RETURN n;
END$$ LANGUAGE plpgsql;

CREATE FUNCTION nl_fallback_total(idx regclass) RETURNS bigint AS $$
  SELECT coalesce(sum(fallback_count), 0)
  FROM pg_stat_gpu_fallback
  WHERE index_oid = idx;
$$ LANGUAGE sql;

-- 200-row tables (N = 200 > default cuvs.k = 100) for cagra, flat, and ivfpq.
CREATE TABLE nl_base (id int, embedding vector(8));
INSERT INTO nl_base
SELECT g,
       format('[%s,%s,%s,%s,%s,%s,%s,%s]',
              (g * 0.013)::numeric(12,6),
              (g * g * 0.0007)::numeric(12,6),
              sin(g * 0.10)::numeric(12,6),
              cos(g * 0.17)::numeric(12,6),
              ((g % 13) * 0.05)::numeric(12,6),
              ((g % 7) * 0.08)::numeric(12,6),
              sin(g * 0.30)::numeric(12,6),
              cos(g * 0.23)::numeric(12,6))::vector
FROM generate_series(1, 200) g;

CREATE TABLE nl_cagra_tbl (LIKE nl_base);
INSERT INTO nl_cagra_tbl SELECT * FROM nl_base;
CREATE TABLE nl_flat_tbl (LIKE nl_base);
INSERT INTO nl_flat_tbl SELECT * FROM nl_base;
DROP TABLE nl_base;

CREATE TABLE nl_ivfpq_tbl (id int, embedding vector(4));
INSERT INTO nl_ivfpq_tbl
SELECT g,
       format('[%s,%s,%s,%s]',
              (g * 0.11)::numeric(12,6),
              sin(g * 0.21)::numeric(12,6),
              cos(g * 0.31)::numeric(12,6),
              ((g % 11) * 0.15)::numeric(12,6))::vector
FROM generate_series(1, 200) g;

CREATE INDEX nl_cagra_idx ON nl_cagra_tbl USING cagra (embedding vector_l2_ops);
CREATE INDEX nl_flat_idx  ON nl_flat_tbl  USING flat  (embedding vector_l2_ops);
CREATE INDEX nl_ivfpq_idx ON nl_ivfpq_tbl USING ivfpq (embedding vector_l2_ops)
    WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
ANALYZE nl_cagra_tbl;
ANALYZE nl_flat_tbl;
ANALYZE nl_ivfpq_tbl;

SET cuvs.ivfpq_n_probes = 4;
-- Default cuvs.k is 100 (< N = 200). Raise cpu_operator_cost so that on a
-- 200-row table Seq Scan + Sort costs more than CUVS_STARTUP_COST (1000) while
-- remaining far below 1e15 — making every enable_seqscan = on check non-vacuous.
SET cpu_operator_cost = 5;

-- ============================================================ cagra (page / legacy)
SELECT NOT nl_uses_index(
    $q$SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'nl_cagra_idx') AS cagra_nolimit_avoids_index;
SELECT nl_exec_rowcount(
    $q$SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$) = 200
    AS cagra_nolimit_bare_all_rows;
SELECT count(*) = 200 AS cagra_nolimit_count_wrap_all_rows
FROM (SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') s;
SELECT count(*) = 95 AS cagra_nolimit_offset_all_rows
FROM (SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' OFFSET 105) s;
SELECT count(*) = 200 AS cagra_nolimit_threshold_all_rows
FROM (SELECT id FROM nl_cagra_tbl
      WHERE embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' < 1000
      ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') s;
SELECT nl_fallback_total('nl_cagra_idx'::regclass) = 0 AS cagra_nolimit_no_fallback_stat;

-- Escape hatch: enable_seqscan = off keeps index scan, and WBS 1.3.22 runtime
-- continuation serves all 200 rows beyond cuvs.k = 100 without silent truncation.
SET enable_seqscan = off;
SELECT nl_uses_index(
    $q$SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'nl_cagra_idx') AS cagra_noseqscan_uses_index;
SELECT count(*) = 200 AS cagra_noseqscan_all_rows
FROM (SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') s;
RESET enable_seqscan;

-- Preserved paths under enable_seqscan = on: LIMIT, cursor, NOT MATERIALIZED CTE, subquery LIMIT.
SELECT nl_uses_index(
    $q$SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT 5$q$,
    'nl_cagra_idx') AS cagra_limit_uses_index;
SELECT nl_uses_index(
    $q$DECLARE c CURSOR FOR SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'nl_cagra_idx') AS cagra_cursor_uses_index;
SELECT nl_uses_index(
    $q$WITH q AS NOT MATERIALIZED (SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') SELECT * FROM q LIMIT 5$q$,
    'nl_cagra_idx') AS cagra_not_mat_cte_uses_index;
SELECT nl_uses_index(
    $q$SELECT * FROM (SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT 5) s$q$,
    'nl_cagra_idx') AS cagra_subquery_limit_uses_index;

-- MATERIALIZED CTE with outer LIMIT switches to Seq Scan (exact answer).
SELECT NOT nl_uses_index(
    $q$WITH q AS MATERIALIZED (SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') SELECT * FROM q LIMIT 5$q$,
    'nl_cagra_idx') AS cagra_mat_cte_avoids_index;
SELECT count(*) = 5 AS cagra_mat_cte_returns_5
FROM (WITH q AS MATERIALIZED (SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]')
      SELECT * FROM q LIMIT 5) s;

-- #141 unordered scan unchanged (both enable_seqscan on and off).
SELECT NOT nl_uses_index('SELECT count(*) FROM nl_cagra_tbl', 'nl_cagra_idx') AS cagra_unordered_avoids_index_on;
SET enable_seqscan = off;
SELECT NOT nl_uses_index('SELECT count(*) FROM nl_cagra_tbl', 'nl_cagra_idx') AS cagra_unordered_avoids_index_off;
SELECT count(*) = 200 AS cagra_unordered_count_off FROM nl_cagra_tbl;
RESET enable_seqscan;

-- ============================================================ flat
SELECT NOT nl_uses_index(
    $q$SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'nl_flat_idx') AS flat_nolimit_avoids_index;
SELECT nl_exec_rowcount(
    $q$SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$) = 200
    AS flat_nolimit_bare_all_rows;
SELECT count(*) = 200 AS flat_nolimit_count_wrap_all_rows
FROM (SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') s;
SELECT count(*) = 95 AS flat_nolimit_offset_all_rows
FROM (SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' OFFSET 105) s;
SELECT count(*) = 200 AS flat_nolimit_threshold_all_rows
FROM (SELECT id FROM nl_flat_tbl
      WHERE embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' < 1000
      ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') s;
SELECT nl_fallback_total('nl_flat_idx'::regclass) = 0 AS flat_nolimit_no_fallback_stat;

SET enable_seqscan = off;
SELECT nl_uses_index(
    $q$SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'nl_flat_idx') AS flat_noseqscan_uses_index;
SELECT count(*) = 200 AS flat_noseqscan_all_rows
FROM (SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') s;
RESET enable_seqscan;

SELECT nl_uses_index(
    $q$SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT 5$q$,
    'nl_flat_idx') AS flat_limit_uses_index;
SELECT nl_uses_index(
    $q$DECLARE c CURSOR FOR SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'nl_flat_idx') AS flat_cursor_uses_index;
SELECT nl_uses_index(
    $q$WITH q AS NOT MATERIALIZED (SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') SELECT * FROM q LIMIT 5$q$,
    'nl_flat_idx') AS flat_not_mat_cte_uses_index;
SELECT nl_uses_index(
    $q$SELECT * FROM (SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT 5) s$q$,
    'nl_flat_idx') AS flat_subquery_limit_uses_index;
SELECT NOT nl_uses_index(
    $q$WITH q AS MATERIALIZED (SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') SELECT * FROM q LIMIT 5$q$,
    'nl_flat_idx') AS flat_mat_cte_avoids_index;
SELECT NOT nl_uses_index('SELECT count(*) FROM nl_flat_tbl', 'nl_flat_idx') AS flat_unordered_avoids_index_on;
SET enable_seqscan = off;
SELECT NOT nl_uses_index('SELECT count(*) FROM nl_flat_tbl', 'nl_flat_idx') AS flat_unordered_avoids_index_off;
RESET enable_seqscan;

-- ============================================================ ivfpq
SELECT NOT nl_uses_index(
    $q$SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]'$q$,
    'nl_ivfpq_idx') AS ivfpq_nolimit_avoids_index;
SELECT nl_exec_rowcount(
    $q$SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]'$q$) = 200
    AS ivfpq_nolimit_bare_all_rows;
SELECT count(*) = 200 AS ivfpq_nolimit_count_wrap_all_rows
FROM (SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]') s;
SELECT count(*) = 95 AS ivfpq_nolimit_offset_all_rows
FROM (SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]' OFFSET 105) s;
SELECT count(*) = 200 AS ivfpq_nolimit_threshold_all_rows
FROM (SELECT id FROM nl_ivfpq_tbl
      WHERE embedding <-> '[1,0,0,0]' < 1000
      ORDER BY embedding <-> '[1,0,0,0]') s;
SELECT nl_fallback_total('nl_ivfpq_idx'::regclass) = 0 AS ivfpq_nolimit_no_fallback_stat;

SET enable_seqscan = off;
SELECT nl_uses_index(
    $q$SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]'$q$,
    'nl_ivfpq_idx') AS ivfpq_noseqscan_uses_index;
SELECT count(*) = 200 AS ivfpq_noseqscan_all_rows
FROM (SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]') s;
RESET enable_seqscan;

SELECT nl_uses_index(
    $q$SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]' LIMIT 5$q$,
    'nl_ivfpq_idx') AS ivfpq_limit_uses_index;
SELECT nl_uses_index(
    $q$DECLARE c CURSOR FOR SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]'$q$,
    'nl_ivfpq_idx') AS ivfpq_cursor_uses_index;
SELECT nl_uses_index(
    $q$WITH q AS NOT MATERIALIZED (SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]') SELECT * FROM q LIMIT 5$q$,
    'nl_ivfpq_idx') AS ivfpq_not_mat_cte_uses_index;
SELECT nl_uses_index(
    $q$SELECT * FROM (SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]' LIMIT 5) s$q$,
    'nl_ivfpq_idx') AS ivfpq_subquery_limit_uses_index;
SELECT NOT nl_uses_index(
    $q$WITH q AS MATERIALIZED (SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]') SELECT * FROM q LIMIT 5$q$,
    'nl_ivfpq_idx') AS ivfpq_mat_cte_avoids_index;
SELECT NOT nl_uses_index('SELECT count(*) FROM nl_ivfpq_tbl', 'nl_ivfpq_idx') AS ivfpq_unordered_avoids_index_on;
SET enable_seqscan = off;
SELECT NOT nl_uses_index('SELECT count(*) FROM nl_ivfpq_tbl', 'nl_ivfpq_idx') AS ivfpq_unordered_avoids_index_off;
RESET enable_seqscan;

RESET cpu_operator_cost;

-- ============================================================ BLOCK 1: extreme cost GUCs
-- Infinite cost (get_float8_infinity()) must exclude no-LIMIT index scans even when
-- cpu_operator_cost is huge (where a finite 1e15 guard lost to Seq Scan + Sort),
-- and exclude #141 unordered index scans even under huge seq_page_cost + enable_seqscan = off.
SET jit = off;
SET enable_seqscan = on;
SET cpu_operator_cost = 10000000000000;

SELECT nl_plan_has(
    $q$SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'Seq Scan')
   AND NOT nl_plan_has(
    $q$SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'Index Scan') AS cagra_extreme_cost_seqscan;
SELECT nl_exec_rowcount(
    $q$SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$) = 200
    AS cagra_extreme_cost_all_rows;

SELECT nl_plan_has(
    $q$SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'Seq Scan')
   AND NOT nl_plan_has(
    $q$SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'Index Scan') AS flat_extreme_cost_seqscan;
SELECT nl_exec_rowcount(
    $q$SELECT id FROM nl_flat_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$) = 200
    AS flat_extreme_cost_all_rows;

SELECT nl_plan_has(
    $q$SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]'$q$,
    'Seq Scan')
   AND NOT nl_plan_has(
    $q$SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]'$q$,
    'Index Scan') AS ivfpq_extreme_cost_seqscan;
SELECT nl_exec_rowcount(
    $q$SELECT id FROM nl_ivfpq_tbl ORDER BY embedding <-> '[1,0,0,0]'$q$) = 200
    AS ivfpq_extreme_cost_all_rows;

RESET cpu_operator_cost;
SET enable_seqscan = off;
SET seq_page_cost = 1e15;
SELECT NOT nl_plan_has('SELECT count(*) FROM nl_cagra_tbl', 'Index')
   AND NOT nl_plan_has('SELECT count(*) FROM nl_flat_tbl', 'Index')
   AND NOT nl_plan_has('SELECT count(*) FROM nl_ivfpq_tbl', 'Index') AS unordered_extreme_cost_avoids_index;
SELECT (SELECT count(*) FROM nl_cagra_tbl) = 200
   AND (SELECT count(*) FROM nl_flat_tbl) = 200
   AND (SELECT count(*) FROM nl_ivfpq_tbl) = 200 AS unordered_extreme_cost_all_rows;
RESET seq_page_cost;
RESET enable_seqscan;
RESET jit;

-- ============================================================ BLOCK 2 & SIGSEGV: CuvsFilteredScan hook
-- cuvs_dwedge_add_path must omit CuvsFilteredScan when root->tuple_fraction <= 0 && enable_seqscan.
SET enable_seqscan = on;
SET max_parallel_workers_per_gather = 0;
SET cpu_operator_cost = 5;
SET cuvs.filtered_knn_hook = on;

SELECT nl_plan_has(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'Seq Scan')
   AND NOT nl_plan_has(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'CuvsFilteredScan')
   AND NOT nl_plan_has(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'Index Scan') AS filtered_hook_nolimit_seqscan;
SELECT nl_exec_rowcount(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$) = 199
    AS filtered_hook_nolimit_all_rows;

-- Also verify under extreme cpu_operator_cost = 1e13.
SET jit = off;
SET cpu_operator_cost = 10000000000000;
SELECT nl_plan_has(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'Seq Scan')
   AND NOT nl_plan_has(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'CuvsFilteredScan') AS filtered_hook_extreme_cost_seqscan;
SELECT nl_exec_rowcount(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$) = 199
    AS filtered_hook_extreme_cost_all_rows;
RESET jit;

-- With LIMIT 5 and default cpu_operator_cost, CuvsFilteredScan is still usable
-- and executes without SIGSEGV when ps_ProjInfo is NULL on both page-format and
-- legacy CAGRA builds. Without LIMIT (even under enable_seqscan = off),
-- CuvsFilteredScan is omitted because PostgreSQL puts a draining Sort above it;
-- IndexScan + runtime continuation returns all 199 matching rows instead.
RESET cpu_operator_cost;
SET enable_seqscan = off;
SELECT nl_plan_has(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT 5$q$,
    'CuvsFilteredScan') AS filtered_hook_limit5_uses_custom;
SELECT nl_exec_rowcount(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT 5$q$) = 5
    AS filtered_hook_limit5_returns_5;
SELECT NOT nl_plan_has(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'CuvsFilteredScan')
   AND nl_uses_index(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'nl_cagra_idx') AS filtered_hook_noseqscan_uses_index_cont;
SELECT nl_exec_rowcount(
    $q$SELECT id FROM nl_cagra_tbl WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$) = 199
    AS filtered_hook_noseqscan_all_rows;
RESET enable_seqscan;
RESET cuvs.filtered_knn_hook;
RESET max_parallel_workers_per_gather;

-- ============================================================ Cursor cursor_tuple_fraction = 1.0
-- PostgreSQL standard_planner converts cursor_tuple_fraction = 1.0 to tuple_fraction = 0,
-- so it routes to Seq Scan (matching pgvector 1.0) while 0.1 uses the index.
SET cpu_operator_cost = 5;
SET cursor_tuple_fraction = 1.0;
SELECT NOT nl_uses_index(
    $q$DECLARE c CURSOR FOR SELECT id FROM nl_cagra_tbl ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'$q$,
    'nl_cagra_idx') AS cagra_cursor_frac1_avoids_index;
RESET cursor_tuple_fraction;
RESET cpu_operator_cost;

DROP TABLE nl_cagra_tbl;
DROP TABLE nl_flat_tbl;
DROP TABLE nl_ivfpq_tbl;
DROP FUNCTION nl_uses_index(text, text);
DROP FUNCTION nl_plan_has(text, text);
DROP FUNCTION nl_exec_rowcount(text);
DROP FUNCTION nl_fallback_total(regclass);
