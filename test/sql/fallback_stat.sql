-- fallback_stat.sql — pg_stat_gpu_fallback observability (repo 공개 전 운영 하드닝).
--
-- A GPU index "falls back" to CPU when cuvsamcostestimate gates it off at plan
-- time (the planner then picks seqscan/pgvector). That decision never reaches
-- the daemon, so pg_stat_gpu_search cannot show it. The backend records per-index
-- fallback counts + reason in shared memory, surfaced by pg_stat_gpu_fallback.
--
-- Tests:
--   1. a GPU-served query records NO fallback (baseline 0 rows for the index),
--   2. forcing a fallback (enable_cuvs=off gates the path) records it with
--      fallback_count>=1 and last_reason='disabled'.
--
-- REQUIRES: pg_cuvs_server running; pg_cuvs in shared_preload_libraries (shmem).

\set ON_ERROR_STOP off
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
SET cuvs.index_dir = '/tmp/cuvs_indexes';

DROP TABLE IF EXISTS fb CASCADE;
CREATE TABLE fb (id int, v vector(8));
SELECT setseed(0.23);
INSERT INTO fb
SELECT g, array_agg(round((random())::numeric, 5) ORDER BY d)::real[]::vector(8)
FROM generate_series(1, 200) g, generate_series(1, 8) d
GROUP BY g;

SET cuvs.search_mode = cagra;
SET cuvs.k = 5;
SET max_parallel_workers_per_gather = 0;
CREATE INDEX fb_cagra ON fb USING cagra (v vector_l2_ops);

-- ----------------------------------------------------------------
-- Test 1: a GPU-served query records no fallback for this index.
-- ----------------------------------------------------------------
SELECT count(*) FROM (
    SELECT id FROM fb
    ORDER BY v <-> '[0.5,0.5,0.5,0.5,0.5,0.5,0.5,0.5]'::vector(8)
    LIMIT 5
) s;

SELECT count(*) AS baseline_fallback_rows
FROM pg_stat_gpu_fallback WHERE index_oid = 'fb_cagra'::regclass;

-- ----------------------------------------------------------------
-- Test 2: force a fallback (enable_cuvs=off gates the GPU path at plan time),
-- then assert it was recorded with the right reason.
-- ----------------------------------------------------------------
SET enable_cuvs = off;
SELECT count(*) FROM (
    SELECT id FROM fb
    ORDER BY v <-> '[0.5,0.5,0.5,0.5,0.5,0.5,0.5,0.5]'::vector(8)
    LIMIT 5
) s;
RESET enable_cuvs;

SELECT fallback_count >= 1 AS recorded, last_reason
FROM pg_stat_gpu_fallback WHERE index_oid = 'fb_cagra'::regclass;

-- ----------------------------------------------------------------
-- Test 3: rolled-back DROP preserves the fallback slot; committed DROP frees it.
-- ----------------------------------------------------------------
CREATE TEMP TABLE fb_saved_oid AS SELECT 'fb_cagra'::regclass::oid AS oid;
BEGIN;
DROP INDEX fb_cagra;
ROLLBACK;
SELECT EXISTS (
    SELECT FROM pg_stat_gpu_fallback f JOIN fb_saved_oid s ON f.index_oid = s.oid
) AS kept_after_rollback;

DROP INDEX fb_cagra;
SELECT EXISTS (
    SELECT FROM pg_stat_gpu_fallback f JOIN fb_saved_oid s ON f.index_oid = s.oid
) AS kept_after_commit;

-- ----------------------------------------------------------------
-- Test 4: churning >128 distinct dropped indexes does not exhaust
-- pg_stat_gpu_fallback (old CUVS_FB_SLOTS = 128 silently dropped new entries).
-- ----------------------------------------------------------------
CREATE TABLE fb_churn (id int, v vector(8));
CREATE TEMP TABLE fb_churn_oids (oid oid);
DO $$
DECLARE
    i   int;
    oid oid;
BEGIN
    SET LOCAL enable_cuvs = off;
    FOR i IN 1..140 LOOP
        EXECUTE format('CREATE INDEX fb_churn_idx_%s ON fb_churn USING cagra (v vector_l2_ops)', i);
        oid := format('fb_churn_idx_%s', i)::regclass::oid;
        INSERT INTO fb_churn_oids VALUES (oid);
        EXECUTE 'EXPLAIN SELECT id FROM fb_churn ORDER BY v <-> ''[0,0,0,0,0,0,0,0]''::vector(8) LIMIT 1';
        IF i = 140 AND NOT EXISTS (
            SELECT FROM pg_stat_gpu_fallback WHERE index_oid = oid AND last_reason = 'disabled'
        ) THEN
            RAISE EXCEPTION '140th churn index was not recorded in pg_stat_gpu_fallback';
        END IF;
        EXECUTE format('DROP INDEX fb_churn_idx_%s', i);
    END LOOP;
END $$;

SELECT count(*) AS leaked_churn_slots
FROM pg_stat_gpu_fallback f JOIN fb_churn_oids o ON f.index_oid = o.oid;

CREATE INDEX fb_after_churn ON fb_churn USING cagra (v vector_l2_ops);
SET enable_cuvs = off;
SELECT count(*) FROM (
    SELECT id FROM fb_churn ORDER BY v <-> '[0,0,0,0,0,0,0,0]'::vector(8) LIMIT 1
) s;
RESET enable_cuvs;
SELECT fallback_count >= 1 AS recorded_after_churn, last_reason
FROM pg_stat_gpu_fallback WHERE index_oid = 'fb_after_churn'::regclass;

DROP TABLE fb_churn, fb CASCADE;
