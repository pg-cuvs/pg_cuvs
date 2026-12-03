-- pending_delta.sql — Phase 3A completion-criteria regression (deterministic).
--
-- Covers the gaps NOT already locked by edge_cases.sql Step 4/5 (which exercises
-- the INSERT/UPDATE/DELETE delta happy paths). Here we assert the harder 3A
-- completion criteria:
--   * Scenario A: delta cap overflow fail-closes to `.stale` (CPU reroute).
--   * Scenario B: the resident GPU brute-force delta cache is actually built and
--     merged on the daemon (phase-record "Integration Sc 15").
--   * Scenario C: cuvs.delta_search tri-mode (auto|cpu|gpu) keeps the merge correct.
--   * Scenario D: cuvs.max_delta_rows = 0 reverts to Phase 2 (INSERT marks stale).
--
-- Philosophy (same as edge_cases.sql): a GPU/CAGRA scan is APPROXIMATE, so the
-- exact id ordering is not guaranteed. We assert only DETERMINISTIC facts:
--   * booleans/counts from pg_stat_gpu_search (daemon-authoritative),
--   * the unique-extremum probe — a query vector EQUAL to a delta row has
--     distance 0, so it is the unique nearest regardless of base-graph
--     approximation, so the merge must surface it first.
-- pg_regress cannot read the daemon log, so "GPU delta cache was built" is
-- asserted via its observable side effects (delta_rows / delta_merged_count /
-- delta_vram_bytes), not a log line.
--
-- Requires a running pg_cuvs_server and a daemon-writable cuvs.index_dir.
-- NO \set ON_ERROR_STOP (parity with edge_cases): the cap-overflow path may emit
-- a WARNING/HINT that must be captured while the script continues.

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
-- A page-format build (CUVS_PAGE_FORMAT=1) defines cuvs.page_resident_search. Its indexes keep
-- inserted rows in the index pages, not in a .delta sidecar: no delta search runs
-- (delta_search_mode stays 'none'), cuvs.max_delta_rows does not apply, and
-- cuvs.shard_count > 1 is refused ("the experimental CAGRA page format is not sharded").
SELECT current_setting('cuvs.page_resident_search', true) IS NOT NULL AS page_build \gset

-- ============================================================================
-- Scenario A — delta cap overflow fail-closes to stale.
-- With cuvs.max_delta_rows = 2, the first two INSERTs append to .delta; the
-- third cannot, so aminsert marks the index stale (fail-closed) rather than
-- silently dropping the new row. Assert the deterministic `stale` flip.
-- ============================================================================
CREATE TABLE pd_cap (id bigint, embedding vector(4));
INSERT INTO pd_cap VALUES (1,'[1,0,0,0]'),(2,'[0,1,0,0]'),(3,'[0,0,1,0]'),(4,'[0,0,0,1]');
CREATE INDEX pd_cap_cagra ON pd_cap USING cagra (embedding vector_l2_ops);
-- fresh build is not stale.
SELECT stale AS cap_fresh_stale
FROM pg_stat_gpu_search WHERE index_oid = 'pd_cap_cagra'::regclass;
SET cuvs.max_delta_rows = 2;
INSERT INTO pd_cap VALUES (101,'[0.9,0.1,0,0]');   -- delta row 1 (appended)
INSERT INTO pd_cap VALUES (102,'[0.8,0.2,0,0]');   -- delta row 2 (at cap)
INSERT INTO pd_cap VALUES (103,'[0.7,0.3,0,0]');   -- exceeds cap -> mark stale
SELECT stale AS cap_overflow_stale
FROM pg_stat_gpu_search WHERE index_oid = 'pd_cap_cagra'::regclass;
RESET cuvs.max_delta_rows;

-- ============================================================================
-- Scenario B — Sc 15: resident GPU delta cache is actually built + merged.
-- After appending delta rows (within cap) and running ONE GPU search, the daemon
-- must have lazily built the resident GPU brute-force delta cache and merged it
-- with the base CAGRA result. Assert the deterministic proxies:
--   delta_rows = #appended, a GPU merge happened (delta_merged_count >= 1),
--   and the cache holds VRAM (delta_vram_bytes > 0).
-- ============================================================================
CREATE TABLE pd_gpu (id bigint, embedding vector(4));
INSERT INTO pd_gpu SELECT g, ('['||g||',0,0,0]')::vector FROM generate_series(1,16) g;
CREATE INDEX pd_gpu_cagra ON pd_gpu USING cagra (embedding vector_l2_ops);
-- append 3 delta rows far from the base cluster (default cap; delta_search auto).
INSERT INTO pd_gpu VALUES (101,'[100,0,0,0]'),(102,'[101,0,0,0]'),(103,'[102,0,0,0]');
-- warm a GPU search to trigger the daemon's lazy delta-cache build + merge.
SET enable_seqscan = off;
SELECT count(*) AS warm
FROM (SELECT id FROM pd_gpu ORDER BY embedding <-> '[100,0,0,0]'::vector LIMIT 1) s;
RESET enable_seqscan;
SELECT (delta_rows = 3)          AS delta_rows_ok,
       (delta_merged_count >= 1) AS gpu_delta_merged,
       (delta_vram_bytes > 0)    AS delta_cache_resident
FROM pg_stat_gpu_search WHERE index_oid = 'pd_gpu_cagra'::regclass;
-- the unique-extremum probe (id 101 == query vector) must surface via the merge.
SET enable_seqscan = off;
SELECT id FROM pd_gpu ORDER BY embedding <-> '[100,0,0,0]'::vector LIMIT 1;  -- 101
RESET enable_seqscan;

-- ============================================================================
-- Scenario C — cuvs.delta_search tri-mode correctness.
-- cuvs.delta_search is an ENUM GUC: auto (default), cpu, gpu. The merge must
-- return the correct top-1 in every mode. We assert correctness (the extremum
-- probe) in all three modes, and (Scenario E) that cpu reaches the daemon: it
-- does not refresh or merge its GPU delta cache then. An invalid label must ERROR.
-- ============================================================================
SET enable_seqscan = off;
SET cuvs.delta_search = 'auto';   -- GPU-merge when daemon can, CPU-exact fallback
SELECT id FROM pd_gpu ORDER BY embedding <-> '[101,0,0,0]'::vector LIMIT 1;  -- 102
SET cuvs.delta_search = 'cpu';    -- always CPU-exact merge
SELECT id FROM pd_gpu ORDER BY embedding <-> '[101,0,0,0]'::vector LIMIT 1;  -- 102
SET cuvs.delta_search = 'gpu';    -- GPU-only (daemon merge), no CPU fallback
SELECT id FROM pd_gpu ORDER BY embedding <-> '[101,0,0,0]'::vector LIMIT 1;  -- 102
SET cuvs.delta_search = 'bogus';  -- invalid enum label -> ERROR
RESET cuvs.delta_search;
RESET enable_seqscan;

-- ============================================================================
-- Scenario E — cuvs.delta_search = cpu reaches the daemon on all three merge
-- paths (immediate, micro-batch, sharded). The contract is the rows: the top k,
-- with k above the number of delta rows, is the seq scan's, so no delta row
-- comes back twice. The daemon's merge counter does not move, the status reports
-- cpu, and the micro-batch step really went through the batch worker.
-- ============================================================================
SET enable_seqscan = off;
SET cuvs.itopk_size = 512;
SELECT ARRAY(SELECT id FROM pd_gpu ORDER BY embedding <-> '[100,0,0,0]'::vector LIMIT 5) AS auto_top5;
SELECT delta_merged_count AS pd_merged FROM pg_stat_gpu_search WHERE index_oid = 'pd_gpu_cagra'::regclass \gset
SET cuvs.delta_search = 'cpu';
SELECT ARRAY(SELECT id FROM pd_gpu ORDER BY embedding <-> '[100,0,0,0]'::vector LIMIT 5) AS cpu_top5;
SELECT delta_merged_count = :pd_merged AS cpu_no_gpu_merge,
       delta_search_mode = CASE WHEN :'page_build'::boolean THEN 'none' ELSE 'cpu' END AS delta_mode_reported
FROM pg_stat_gpu_search WHERE index_oid = 'pd_gpu_cagra'::regclass;
SELECT cagra_batch_count AS pd_batched FROM pg_stat_gpu_search WHERE index_oid = 'pd_gpu_cagra'::regclass \gset
SET cuvs.cagra_batch_wait_us = 200;
SELECT ARRAY(SELECT id FROM pd_gpu ORDER BY embedding <-> '[102,0,0,0]'::vector LIMIT 5) AS cpu_batch_top5;
-- The SQL counter covers legacy dispatches. Page batching is checked in resident_overlay.py.
SELECT CASE WHEN :'page_build'::boolean THEN cagra_batch_count = :pd_batched
             AND pg_cuvs_last_search_index() = index_oid
            ELSE cagra_batch_count > :pd_batched END AS format_route_ok
FROM pg_stat_gpu_search WHERE index_oid = 'pd_gpu_cagra'::regclass;
SELECT delta_merged_count = :pd_merged AS cpu_no_gpu_merge,
       delta_search_mode = CASE WHEN :'page_build'::boolean THEN 'none' ELSE 'cpu' END AS delta_mode_reported
FROM pg_stat_gpu_search WHERE index_oid = 'pd_gpu_cagra'::regclass;
RESET cuvs.cagra_batch_wait_us;
CREATE TABLE pd_shard (id bigint, embedding vector(4));
INSERT INTO pd_shard SELECT g, ('['||g||',1,0,0]')::vector FROM generate_series(1,200) g;
-- The index is unsharded: a sharded index takes no new rows (shard_write_lock). A VRAM budget of
-- the index's own size makes the daemon refuse EXTEND, so the two rows go to .delta as they did on
-- a sharded index. A page-format build keeps them in the index pages.
SET client_min_messages = warning;
CREATE INDEX pd_shard_cagra ON pd_shard USING cagra (embedding vector_l2_ops);
RESET client_min_messages;
SELECT COALESCE(vram_bytes, 0) AS pd_shard_vb FROM pg_stat_gpu_search WHERE index_oid = 'pd_shard_cagra'::regclass \gset
SELECT pg_cuvs_set_vram_budget(:pd_shard_vb) \g /dev/null
INSERT INTO pd_shard VALUES (901,'[900,0,0,0]'),(902,'[902,0,0,0]');
SELECT pg_cuvs_set_vram_budget(0) \g /dev/null
SELECT ARRAY(SELECT id FROM pd_shard ORDER BY embedding <-> '[900,0,0,0]'::vector LIMIT 4) AS cpu_shard_top4;
SELECT delta_merged_count = 0 AS cpu_no_gpu_merge,
       delta_search_mode = CASE WHEN :'page_build'::boolean THEN 'none' ELSE 'cpu' END AS delta_mode_reported
FROM pg_stat_gpu_search WHERE index_oid = 'pd_shard_cagra'::regclass;
RESET cuvs.delta_search;
SELECT ARRAY(SELECT id FROM pd_shard ORDER BY embedding <-> '[900,0,0,0]'::vector LIMIT 4) AS auto_shard_top4;
SELECT CASE WHEN :'page_build'::boolean THEN delta_merged_count = 0 AND delta_search_mode = 'none'
            ELSE delta_merged_count > 0 AND delta_search_mode = 'gpu' END AS auto_merge_reported
FROM pg_stat_gpu_search WHERE index_oid = 'pd_shard_cagra'::regclass;
RESET cuvs.itopk_size;
RESET enable_seqscan;

-- ============================================================================
-- Scenario D — delta disabled (cuvs.max_delta_rows = 0) reverts to Phase 2:
-- INSERT marks the index stale (no .delta append). Locks the GUC=0 path.
-- ============================================================================
CREATE TABLE pd_off (id bigint, embedding vector(4));
INSERT INTO pd_off VALUES (1,'[1,0,0,0]'),(2,'[0,1,0,0]'),(3,'[0,0,1,0]'),(4,'[0,0,0,1]');
CREATE INDEX pd_off_cagra ON pd_off USING cagra (embedding vector_l2_ops);
SELECT stale AS off_fresh_stale
FROM pg_stat_gpu_search WHERE index_oid = 'pd_off_cagra'::regclass;
SET cuvs.max_delta_rows = 0;
INSERT INTO pd_off VALUES (5,'[1,1,0,0]');   -- delta disabled -> mark stale
-- A page-format index takes the row into its pages and stays current.
SELECT stale <> :'page_build'::boolean AS off_insert_stale
FROM pg_stat_gpu_search WHERE index_oid = 'pd_off_cagra'::regclass;
RESET cuvs.max_delta_rows;

-- ============================================================================
-- Cleanup
-- ============================================================================
DROP TABLE pd_cap, pd_gpu, pd_shard, pd_off;
