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

-- ----------------------------------------------------------------
-- Test 5: LRU eviction when all 1024 shared-memory slots are occupied.
-- Re-touching index 1 after filling 1..1024 moves it to MRU so adding
-- 1025..1030 evicts 2..7 (not 1) and records 1025..1030.
-- ----------------------------------------------------------------
CREATE SCHEMA fb_lru_s;
CREATE TEMP TABLE fb_lru_oids (seq int, oid oid);
DO $$
DECLARE
    i int;
    o oid;
BEGIN
    SET LOCAL enable_cuvs = off;
    FOR i IN 1..1024 LOOP
        EXECUTE format('CREATE TABLE fb_lru_s.t_%s (id int, v vector(4))', i);
        EXECUTE format('CREATE INDEX idx_%s ON fb_lru_s.t_%s USING cagra (v vector_l2_ops)', i, i);
        o := format('fb_lru_s.idx_%s', i)::regclass::oid;
        INSERT INTO fb_lru_oids VALUES (i, o);
        EXECUTE format('EXPLAIN SELECT id FROM fb_lru_s.t_%s ORDER BY v <-> ''[0,0,0,0]''::vector(4) LIMIT 1', i);
    END LOOP;
    -- Refresh index 1 so index 2 becomes the least-recently-updated slot.
    EXECUTE 'EXPLAIN SELECT id FROM fb_lru_s.t_1 ORDER BY v <-> ''[0,0,0,0]''::vector(4) LIMIT 1';
    FOR i IN 1025..1030 LOOP
        EXECUTE format('CREATE TABLE fb_lru_s.t_%s (id int, v vector(4))', i);
        EXECUTE format('CREATE INDEX idx_%s ON fb_lru_s.t_%s USING cagra (v vector_l2_ops)', i, i);
        o := format('fb_lru_s.idx_%s', i)::regclass::oid;
        INSERT INTO fb_lru_oids VALUES (i, o);
        EXECUTE format('EXPLAIN SELECT id FROM fb_lru_s.t_%s ORDER BY v <-> ''[0,0,0,0]''::vector(4) LIMIT 1', i);
    END LOOP;
END $$;

SELECT
    (SELECT count(*) FROM pg_stat_gpu_fallback f JOIN fb_lru_oids l ON f.index_oid = l.oid) AS total_tracked,
    EXISTS (SELECT FROM pg_stat_gpu_fallback f JOIN fb_lru_oids l ON f.index_oid = l.oid WHERE l.seq = 1) AS seq1_refreshed,
    EXISTS (SELECT FROM pg_stat_gpu_fallback f JOIN fb_lru_oids l ON f.index_oid = l.oid WHERE l.seq = 2) AS seq2_present,
    EXISTS (SELECT FROM pg_stat_gpu_fallback f JOIN fb_lru_oids l ON f.index_oid = l.oid WHERE l.seq = 7) AS seq7_present,
    EXISTS (SELECT FROM pg_stat_gpu_fallback f JOIN fb_lru_oids l ON f.index_oid = l.oid WHERE l.seq = 8) AS seq8_present,
    EXISTS (SELECT FROM pg_stat_gpu_fallback f JOIN fb_lru_oids l ON f.index_oid = l.oid WHERE l.seq = 1030) AS seq1030_present;

DROP SCHEMA fb_lru_s CASCADE;
SELECT count(*) AS leaked_lru_slots
FROM pg_stat_gpu_fallback f JOIN fb_lru_oids l ON f.index_oid = l.oid;

-- ----------------------------------------------------------------
-- Test 6: DROP DATABASE reclaims slots owned by the dropped database.
-- Fill 520 older slots in this DB and 500 newer slots in fb_drop_db
-- (1020/1024 total). After DROP DATABASE fb_drop_db, adding 20 new slots
-- in this DB must NOT evict any of the 520 older slots; without
-- DROP DATABASE reclamation, the 500 dead slots stay newer and 16 of
-- the 520 older slots get LRU-evicted.
-- ----------------------------------------------------------------
SELECT current_database() AS orig_db \gset
CREATE SCHEMA fb_db_keep_s;
CREATE TABLE fb_db_keep_oids (seq int, oid oid);
DO $$
DECLARE
    i int;
    o oid;
BEGIN
    SET LOCAL enable_cuvs = off;
    FOR i IN 1..520 LOOP
        EXECUTE format('CREATE TABLE fb_db_keep_s.k_%s (id int, v vector(4))', i);
        EXECUTE format('CREATE INDEX kidx_%s ON fb_db_keep_s.k_%s USING cagra (v vector_l2_ops)', i, i);
        o := format('fb_db_keep_s.kidx_%s', i)::regclass::oid;
        INSERT INTO fb_db_keep_oids VALUES (i, o);
        EXECUTE format('EXPLAIN SELECT id FROM fb_db_keep_s.k_%s ORDER BY v <-> ''[0,0,0,0]''::vector(4) LIMIT 1', i);
    END LOOP;
END $$;

DROP DATABASE IF EXISTS fb_drop_db WITH (FORCE);
CREATE DATABASE fb_drop_db;
\connect fb_drop_db
SET client_min_messages = warning;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
DO $$
DECLARE
    i int;
BEGIN
    SET LOCAL enable_cuvs = off;
    FOR i IN 1..500 LOOP
        EXECUTE format('CREATE TABLE d_%s (id int, v vector(4))', i);
        EXECUTE format('CREATE INDEX didx_%s ON d_%s USING cagra (v vector_l2_ops)', i, i);
        EXECUTE format('EXPLAIN SELECT id FROM d_%s ORDER BY v <-> ''[0,0,0,0]''::vector(4) LIMIT 1', i);
    END LOOP;
END $$;
SELECT count(*) = 500 AS drop_db_recorded FROM pg_stat_gpu_fallback;

\connect :orig_db
SET client_min_messages = warning;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
DROP DATABASE fb_drop_db WITH (FORCE);

DO $$
DECLARE
    i int;
BEGIN
    SET LOCAL enable_cuvs = off;
    FOR i IN 1..20 LOOP
        EXECUTE format('CREATE TABLE fb_db_keep_s.m_%s (id int, v vector(4))', i);
        EXECUTE format('CREATE INDEX midx_%s ON fb_db_keep_s.m_%s USING cagra (v vector_l2_ops)', i, i);
        EXECUTE format('EXPLAIN SELECT id FROM fb_db_keep_s.m_%s ORDER BY v <-> ''[0,0,0,0]''::vector(4) LIMIT 1', i);
    END LOOP;
END $$;
SELECT count(*) = 520 AS keep_survived_after_drop_db
FROM pg_stat_gpu_fallback f JOIN fb_db_keep_oids o ON f.index_oid = o.oid;

DROP SCHEMA fb_db_keep_s CASCADE;
DROP TABLE fb_db_keep_oids;
