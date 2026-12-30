-- edge_cases.sql — adversarial edge cases for the cagra AM.
--
-- Philosophy (why these assertions): CAGRA is an APPROXIMATE index, so the
-- exact id ordering of a GPU scan is not guaranteed even on tiny inputs (note
-- smoke.sql only asserts ids via the CPU fallback, never the GPU path). So this
-- suite asserts:
--   * crash-safety   -> COUNT(*) of a bounded result (deterministic row count),
--   * error paths    -> the exact error message,
--   * fallback ids   -> with enable_cuvs=off (CPU exact, deterministic).
-- GPU recall is the benchmark's job, not this suite's.
--
-- NO \set ON_ERROR_STOP: several cases intentionally raise errors that must be
-- captured in the expected output while the script continues. Requires a
-- running pg_cuvs_server and a daemon-writable cuvs.index_dir.

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;
SET cuvs.index_dir = '/tmp/cuvs_indexes';

-- ============================================================================
-- Base table + cagra index. Force the GPU path for the COUNT cases by turning
-- off seqscan/bitmapscan so the planner must use the cagra ordering index.
-- ============================================================================
CREATE TABLE ec (id bigint, embedding vector(4));
INSERT INTO ec VALUES
    (1, '[1,0,0,0]'),   (2, '[0,1,0,0]'),
    (3, '[0,0,1,0]'),   (4, '[0,0,0,1]'),
    (5, '[1,1,0,0]'),   (6, '[1,0,1,0]'),
    (7, '[1,1,1,0]'),   (8, '[1,1,1,1]');
CREATE INDEX ec_cagra ON ec USING cagra (embedding vector_l2_ops);

SET enable_seqscan = off;
SET enable_bitmapscan = off;

-- ---- NULL query vector: must NOT crash. ----
-- `embedding <-> NULL::vector` const-folds to a plain NULL (the operator is
-- strict), so there is no orderable index key left. Before #141 the planner
-- still picked the cagra index as an UNORDERED path and gettuple returned
-- false -> 0 rows; that silent zero was the #141 bug, not a specification.
-- The unordered path is now cost-rejected, so this falls to the heap and
-- returns LIMIT 5 rows with NULL distances -- the same answer pgvector gives
-- without an index. The assertion here is "no crash", which still holds.
SELECT count(*) AS null_query_rows
FROM (SELECT id FROM ec ORDER BY embedding <-> NULL::vector LIMIT 5) s;

-- ---- Zero-norm query vector: valid L2 distances, returns neighbors. ----
-- (NaN/Inf vectors are rejected by pgvector's input parser before they ever
-- reach pg_cuvs, so there is nothing for this suite to assert about them.)
SELECT count(*) AS zero_query_rows
FROM (SELECT id FROM ec ORDER BY embedding <-> '[0,0,0,0]'::vector LIMIT 5) s;

-- ---- LIMIT boundaries ----
SELECT count(*) AS limit0_rows
FROM (SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 0) s;
SELECT count(*) AS limit1_rows
FROM (SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 1) s;
-- k > N: only 8 rows exist, asking for 50 returns 8.
SELECT count(*) AS k_gt_n_rows
FROM (SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 50) s;
-- No LIMIT: full scan returns all rows the GPU top-k produced.
SELECT count(*) AS no_limit_rows
FROM (SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector) s;

-- ---- Dimension mismatch: query dim != index dim -> clear ERROR. ----
SELECT id FROM ec ORDER BY embedding <-> '[1,2,3]'::vector LIMIT 3;

-- ---- Multiple ORDER BY distance keys: must not crash. ----
SELECT count(*) AS multi_orderby_rows
FROM (SELECT id FROM ec
      ORDER BY embedding <-> '[1,0,0,0]'::vector, embedding <-> '[0,0,0,1]'::vector
      LIMIT 4) s;

-- ---- Rescan via LATERAL join: inner cagra scan is re-executed per outer row.
--      This exercises cuvs_rescan (state reset between scans). ----
SELECT v.qid, count(*) AS per_query_rows
FROM (VALUES (1, '[1,0,0,0]'::vector), (2, '[0,0,0,1]'::vector)) AS v(qid, q)
CROSS JOIN LATERAL (SELECT id FROM ec ORDER BY embedding <-> v.q LIMIT 3) s
GROUP BY v.qid ORDER BY v.qid;

-- ---- Same scan re-run many times in one session (segfault regression: the
--      original crash hit the 2nd scan in a backend). ----
SELECT count(*) FROM (SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 5) s;
SELECT count(*) FROM (SELECT id FROM ec ORDER BY embedding <-> '[0,1,0,0]'::vector LIMIT 5) s;
SELECT count(*) FROM (SELECT id FROM ec ORDER BY embedding <-> '[0,0,1,0]'::vector LIMIT 5) s;
SELECT count(*) FROM (SELECT id FROM ec ORDER BY embedding <-> '[0,0,0,1]'::vector LIMIT 5) s;

-- ---- Scrollable cursor: forward + backward traversal must not crash. The
--      unique nearest neighbour of [1,0,0,0] is id 1 (exact match); the rest
--      of the order can tie under CAGRA's approximate ranking, so assert via
--      MOVE counts (deterministic) rather than FETCHed ids. ----
BEGIN;
DECLARE c SCROLL CURSOR FOR
    SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 6;
FETCH FIRST FROM c;       -- id 1 (unique nearest)
MOVE FORWARD ALL IN c;    -- advance to end (exercises forward)
MOVE BACKWARD ALL IN c;   -- rewind through all rows (exercises backward)
CLOSE c;
COMMIT;

-- ---- Parameterized query vector (PREPARE/EXECUTE $1): the bind-param path
--      through gettuple must be crash-free. A self-match query (the vector
--      equals an indexed point) has a deterministic top-1 (distance 0). ----
PREPARE ec_knn(vector) AS SELECT id FROM ec ORDER BY embedding <-> $1 LIMIT 1;
EXECUTE ec_knn('[1,0,0,0]');   -- self-match -> id 1
EXECUTE ec_knn('[0,1,0,0]');   -- self-match -> id 2
DEALLOCATE ec_knn;

RESET enable_seqscan;
RESET enable_bitmapscan;

-- ============================================================================
-- k shortlist + runtime continuation (WBS 1.3.22): the GPU search fetches an
-- initial shortlist of cuvs.k candidates (default 100), and if the executor
-- requests more rows (LIMIT > cuvs.k, cursor MOVE ALL, generic LIMIT NULL),
-- amgettuple lazily continues
-- via the exact heap path instead of silently truncating at cuvs.k.
-- ============================================================================
CREATE TABLE ec_big (id bigint, embedding vector(4));
INSERT INTO ec_big
SELECT g, ('[' || g || ',' || (g%7) || ',' || (g%5) || ',' || (g%3) || ']')::vector
FROM generate_series(1, 300) g;
CREATE INDEX ec_big_cagra ON ec_big USING cagra (embedding vector_l2_ops);

SET enable_seqscan = off;
-- LIMIT 250 > default cuvs.k (100): runtime continuation completes all 250 rows.
SELECT count(*) AS k_cap_rows
FROM (SELECT id FROM ec_big ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 250) s;
-- No LIMIT with enable_seqscan = off: exact PostgreSQL sort returns all 300 rows.
SELECT count(*) AS no_limit_noseqscan_rows
FROM (SELECT id FROM ec_big ORDER BY embedding <-> '[1,0,0,0]'::vector) s;
RESET enable_seqscan;
-- No LIMIT with enable_seqscan = on (N = 300 > cuvs.k = 100): cost estimate
-- routes to Seq Scan + Sort so all 300 rows are returned (matching pgvector 1.0).
-- Raise cpu_operator_cost so Seq Scan + Sort would lose to the index without the guard.
ANALYZE ec_big;
SET cpu_operator_cost = 5;
SELECT count(*) AS no_limit_default_rows
FROM (SELECT id FROM ec_big ORDER BY embedding <-> '[1,0,0,0]'::vector) s;
RESET cpu_operator_cost;

-- ============================================================================
-- Empty table and single-row table.
-- ============================================================================
CREATE TABLE ec_empty (id bigint, embedding vector(4));
-- CREATE INDEX on an empty table: backend short-circuits (no daemon build),
-- producing an empty index. Must succeed.
CREATE INDEX ec_empty_cagra ON ec_empty USING cagra (embedding vector_l2_ops);
SET enable_seqscan = off;
SELECT count(*) AS empty_table_rows
FROM (SELECT id FROM ec_empty ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 5) s;
RESET enable_seqscan;

CREATE TABLE ec_one (id bigint, embedding vector(4));
INSERT INTO ec_one VALUES (1, '[1,0,0,0]');
-- CAGRA cannot build a graph of one row: a legacy build fails with BUILD failed.
-- A page-format build (CUVS_PAGE_FORMAT=1, which defines cuvs.page_resident_search)
-- builds no graph below two rows and creates the index; the heap answers its scans.
CREATE FUNCTION pg_temp.ec_one_build() RETURNS boolean LANGUAGE plpgsql AS $$
BEGIN
    CREATE INDEX ec_one_cagra ON ec_one USING cagra (embedding vector_l2_ops);
    RETURN current_setting('cuvs.page_resident_search', true) IS NOT NULL;
EXCEPTION WHEN OTHERS THEN
    RETURN current_setting('cuvs.page_resident_search', true) IS NULL
        AND SQLERRM LIKE 'pg_cuvs: BUILD failed%';
END
$$;
SELECT pg_temp.ec_one_build() AS single_row_build_as_expected;
SET enable_seqscan = off;
SELECT count(*) AS single_row_rows
FROM (SELECT id FROM ec_one ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 5) s;
RESET enable_seqscan;

-- ============================================================================
-- Extreme dimensions: minimum vector(1) and high vector(2000).
-- ============================================================================
CREATE TABLE ec_d1 (id bigint, embedding vector(1));
INSERT INTO ec_d1 VALUES (1, '[1]'), (2, '[5]'), (3, '[9]');
CREATE INDEX ec_d1_cagra ON ec_d1 USING cagra (embedding vector_l2_ops);
SET enable_seqscan = off;
SELECT count(*) AS dim1_rows
FROM (SELECT id FROM ec_d1 ORDER BY embedding <-> '[4]'::vector LIMIT 3) s;
RESET enable_seqscan;

CREATE TABLE ec_d2000 (id bigint, embedding vector(2000));
INSERT INTO ec_d2000
SELECT g, (SELECT '[' || string_agg((((g+i)%10))::text, ',') || ']'
           FROM generate_series(1, 2000) i)::vector
FROM generate_series(1, 20) g;
CREATE INDEX ec_d2000_cagra ON ec_d2000 USING cagra (embedding vector_l2_ops);
SET enable_seqscan = off;
SELECT count(*) AS dim2000_rows
FROM (SELECT id FROM ec_d2000
      ORDER BY embedding <-> (SELECT '[' || string_agg('5', ',') || ']' FROM generate_series(1,2000))::vector
      LIMIT 5) s;
RESET enable_seqscan;

-- ============================================================================
-- Pathological data: duplicate vectors and NULL embeddings.
-- ============================================================================
CREATE TABLE ec_dup (id bigint, embedding vector(4));
INSERT INTO ec_dup SELECT g, '[1,0,0,0]'::vector FROM generate_series(1, 20) g;
INSERT INTO ec_dup VALUES (99, '[0,0,0,1]');
CREATE INDEX ec_dup_cagra ON ec_dup USING cagra (embedding vector_l2_ops);
SET enable_seqscan = off;
SELECT count(*) AS dup_rows
FROM (SELECT id FROM ec_dup ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 10) s;
RESET enable_seqscan;

-- NULL embeddings are not indexed. A request past the shortlist returns them last.
CREATE TABLE ec_null (id bigint, embedding vector(4));
INSERT INTO ec_null VALUES (1, '[1,0,0,0]'), (2, NULL), (3, '[0,1,0,0]'), (4, NULL);
CREATE INDEX ec_null_cagra ON ec_null USING cagra (embedding vector_l2_ops);
SET enable_seqscan = off;
SELECT count(*) AS null_embedding_rows
FROM (SELECT id FROM ec_null ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 5) s;
RESET enable_seqscan;

-- ============================================================================
-- Operator class / metric coverage: cosine (<=>) and inner product (<#>).
-- Locks that build+query on these opclasses do not crash (metric caveat:
-- build hardcodes L2; on normalized data L2 ranking == cosine ranking).
-- ============================================================================
CREATE TABLE ec_cos (id bigint, embedding vector(4));
INSERT INTO ec_cos VALUES
    (1, '[1,0,0,0]'), (2, '[0,1,0,0]'), (3, '[0,0,1,0]'), (4, '[0,0,0,1]');
CREATE INDEX ec_cos_cagra ON ec_cos USING cagra (embedding vector_cosine_ops);
SET enable_seqscan = off;
SELECT count(*) AS cosine_rows
FROM (SELECT id FROM ec_cos ORDER BY embedding <=> '[1,0,0,0]'::vector LIMIT 3) s;
RESET enable_seqscan;

CREATE TABLE ec_ip (id bigint, embedding vector(4));
INSERT INTO ec_ip VALUES
    (1, '[1,0,0,0]'), (2, '[0,1,0,0]'), (3, '[0,0,1,0]'), (4, '[0,0,0,1]');
CREATE INDEX ec_ip_cagra ON ec_ip USING cagra (embedding vector_ip_ops);
SET enable_seqscan = off;
SELECT count(*) AS ip_rows
FROM (SELECT id FROM ec_ip ORDER BY embedding <#> '[1,0,0,0]'::vector LIMIT 3) s;
RESET enable_seqscan;

-- ============================================================================
-- DDL churn: DROP INDEX, REINDEX, VACUUM, enable_cuvs toggle. All must keep
-- queries working (via the cagra path or the CPU fallback).
-- ============================================================================
-- DROP INDEX -> query now uses seqscan (CPU exact). Deterministic top-1.
DROP INDEX ec_cagra;
SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 1;
-- Recreate, then REINDEX (rebuilds via daemon).
CREATE INDEX ec_cagra ON ec USING cagra (embedding vector_l2_ops);
REINDEX INDEX ec_cagra;
VACUUM ANALYZE ec;
SET enable_seqscan = off;
SELECT count(*) AS after_reindex_rows
FROM (SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 5) s;
RESET enable_seqscan;

-- enable_cuvs toggle: off forces the CPU path (cost 1e9 on the cagra index).
-- CPU exact gives a deterministic top-1 = id 1 for query [1,0.1,0,0].
SET enable_cuvs = off;
SELECT id FROM ec ORDER BY embedding <-> '[1,0.1,0,0]'::vector LIMIT 1;
SET enable_cuvs = on;

-- ============================================================================
-- pg_stat_gpu_search: daemon-backed, cross-backend observability view.
-- Assert only deterministic facts (CAGRA counts/latencies vary run to run):
-- the ec_cagra row exists with resolvable identity, percentile ordering holds,
-- a GPU search bumps search_count, and the view is queryable with cuvs off.
-- All output is filtered to ec_cagra so other resident indexes can't perturb it.
-- ============================================================================
SET enable_seqscan = off;
SELECT count(*) AS warm1
FROM (SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 3) s;
SELECT count(*) AS warm2
FROM (SELECT id FROM ec ORDER BY embedding <-> '[0,1,0,0]'::vector LIMIT 3) s;
RESET enable_seqscan;
SELECT index_name, metric, resident,
       (search_count >= 1)                  AS searched,
       (p99_latency_us >= p50_latency_us)   AS pctl_ordered
FROM pg_stat_gpu_search
WHERE index_oid = 'ec_cagra'::regclass;
-- View queries the daemon directly, so it stays available with cuvs disabled.
SET enable_cuvs = off;
SELECT (count(*) = 1) AS row_present
FROM pg_stat_gpu_search WHERE index_oid = 'ec_cagra'::regclass;
SET enable_cuvs = on;

-- ============================================================================
-- Step 2: cuvs.k reflected in requested_k, and metric derived from opclass.
-- ============================================================================
-- cuvs.k bounds the GPU top-k (SQL LIMIT is applied by the executor on top).
-- A search after SET cuvs.k=7 must report requested_k=7 (deterministic).
SET cuvs.k = 7;
SET enable_seqscan = off;
SELECT count(*) AS k7_rows
FROM (SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 5) s;
RESET enable_seqscan;
SELECT requested_k FROM pg_stat_gpu_search WHERE index_oid = 'ec_cagra'::regclass;
RESET cuvs.k;
-- metric column is derived from the index opclass (l2/cosine/ip), not always L2.
SELECT index_name, metric FROM pg_stat_gpu_search
WHERE index_oid IN ('ec_cagra'::regclass, 'ec_cos_cagra'::regclass, 'ec_ip_cagra'::regclass)
ORDER BY index_name;

-- ============================================================================
-- Step 3: planner cost model — GPU path chosen for KNN, avoided when off.
-- Assert deterministic PLAN SHAPE only (COSTS OFF; never cost numbers).
-- ============================================================================
-- With seqscan disabled, the KNN order-by can only be served by the cagra
-- index scan -> CuvsShortFill wraps the primary GPU Index Scan and standby
-- exact fallback, and execution must serve the answer via ec_cagra.
CREATE FUNCTION pg_temp._ec_plan(q text) RETURNS SETOF text
LANGUAGE plpgsql AS $$
DECLARE line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
        IF line !~ '^\s*Disabled: true$' THEN RETURN NEXT line; END IF;
    END LOOP;
END $$;
SET enable_seqscan = off;
SELECT pg_temp._ec_plan('SELECT id FROM ec ORDER BY embedding <-> ''[1,0,0,0]''::vector LIMIT 5') AS "QUERY PLAN";
SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 1;
SELECT pg_cuvs_last_search_index() = 'ec_cagra'::regclass AS used_cagra_default_k;
-- A large cuvs.k must NOT flip the choice away from the GPU path.
SET cuvs.k = 1000;
SELECT pg_temp._ec_plan('SELECT id FROM ec ORDER BY embedding <-> ''[1,0,0,0]''::vector LIMIT 5') AS "QUERY PLAN";
SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 1;
SELECT pg_cuvs_last_search_index() = 'ec_cagra'::regclass AS used_cagra_large_k;
RESET cuvs.k;
RESET enable_seqscan;
-- enable_cuvs=off makes the cagra cost 1e9; with seqscan enabled the planner
-- avoids the GPU and uses Seq Scan + Sort instead.
SET enable_cuvs = off;
EXPLAIN (COSTS OFF)
SELECT id FROM ec ORDER BY embedding <-> '[1,0,0,0]'::vector LIMIT 5;
SET enable_cuvs = on;

-- ============================================================================
-- Step 4: pending delta (Phase 3A) + DELETE fallback.
-- INSERT/UPDATE no longer mark the index stale; they append the new vector to
-- the .delta sidecar so the GPU path stays usable and a query merges the new
-- vectors (CPU-exact or daemon GPU delta) with the base CAGRA results.
-- DELETE/VACUUM uses the tombstone path when safe and falls back to stale when
-- tombstone recording is unavailable/unsafe. Assert deterministic facts only.
-- ============================================================================
-- ec_cagra was rebuilt during DDL churn above, so it starts fresh.
INSERT INTO ec VALUES (99, '[0.5,0.5,0,0]');   -- aminsert -> .delta append (NOT stale)
SELECT stale FROM pg_stat_gpu_search WHERE index_oid = 'ec_cagra'::regclass;
-- Force the GPU path (this tiny table would otherwise seqscan) and confirm the
-- pending-delta row is merged: a probe equal to id 99's own vector returns 99
-- with distance 0, which the base graph (built before the INSERT) cannot.
SET enable_seqscan = off;
SELECT id FROM ec ORDER BY embedding <-> '[0.5,0.5,0,0]'::vector LIMIT 1;
RESET enable_seqscan;
-- An aborted INSERT still writes the .delta record (the append is not
-- transactional), but heap recheck/MVCC filters the invisible tuple: a probe at
-- the rolled-back vector must NOT return id 100.
BEGIN;
INSERT INTO ec VALUES (100, '[0.25,0.75,0,0]');
ROLLBACK;
SET enable_seqscan = off;
SELECT count(*) AS aborted_delta_visible
FROM (SELECT id FROM ec ORDER BY embedding <-> '[0.25,0.75,0,0]'::vector LIMIT 1) s
WHERE id = 100;
RESET enable_seqscan;
-- REINDEX absorbs the delta into a fresh base and clears it (and staleness).
REINDEX INDEX ec_cagra;
SELECT stale FROM pg_stat_gpu_search WHERE index_oid = 'ec_cagra'::regclass;
-- UPDATE also appends the new version to the delta (NOT stale). A probe equal to
-- the updated vector returns id 99 via merge; the old version is filtered by
-- heap recheck/MVCC.
UPDATE ec SET embedding = '[0,0,0.5,0.5]' WHERE id = 99;
SELECT stale FROM pg_stat_gpu_search WHERE index_oid = 'ec_cagra'::regclass;
SET enable_seqscan = off;
SELECT id FROM ec ORDER BY embedding <-> '[0,0,0.5,0.5]'::vector LIMIT 1;
RESET enable_seqscan;
-- DELETE + VACUUM exercises the ambulkdelete tombstone path (Phase 3A-4).
-- Small deletes use tombstones and do NOT mark the index stale.
DELETE FROM ec WHERE id = 99;
VACUUM ec;
SELECT stale FROM pg_stat_gpu_search WHERE index_oid = 'ec_cagra'::regclass;

-- ============================================================================
-- Step 5: pending-delta merge for cosine + IP metrics (Phase 3A).
-- The CPU delta distance must match the daemon's cuVS scale per metric so the
-- merge orders correctly: cosine = 1 - cossim (ascending), IP = raw dot
-- (descending). Probe a vector whose new delta row is the unique extremum, so
-- the merge must surface it first regardless of CAGRA approximation on the base.
-- ============================================================================
-- cosine: id 99 equals the probe direction -> cosine distance 0 -> nearest.
INSERT INTO ec_cos VALUES (99, '[0.5,0.5,0,0]');
SET enable_seqscan = off;
SELECT id FROM ec_cos ORDER BY embedding <=> '[0.5,0.5,0,0]'::vector LIMIT 1;
RESET enable_seqscan;
-- ip: id 99 has the unique largest inner product with the probe -> nearest.
INSERT INTO ec_ip VALUES (99, '[2,2,0,0]');
SET enable_seqscan = off;
SELECT id FROM ec_ip ORDER BY embedding <#> '[1,1,0,0]'::vector LIMIT 1;
RESET enable_seqscan;

-- ============================================================================
-- Cleanup
-- ============================================================================
DROP TABLE ec, ec_big, ec_empty, ec_one, ec_d1, ec_d2000, ec_dup, ec_null,
           ec_cos, ec_ip;
