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
-- Batched commits keep per-transaction locks well under max_locks_per_transaction = 64.
-- ----------------------------------------------------------------
CREATE TABLE fb_churn (id int, v vector(8));
CREATE TABLE fb_churn_oids (oid oid);
CREATE PROCEDURE fb_run_churn() LANGUAGE plpgsql AS $$
DECLARE
    i   int;
    oid oid;
BEGIN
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
        IF i % 16 = 0 THEN
            COMMIT;
        END IF;
    END LOOP;
    COMMIT;
END $$;
SET enable_cuvs = off;
CALL fb_run_churn();
RESET enable_cuvs;
DROP PROCEDURE fb_run_churn();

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

DROP TABLE fb_churn_oids, fb_churn, fb CASCADE;

-- ----------------------------------------------------------------
-- Test 5: LRU eviction when all 1024 shared-memory slots are occupied.
-- Tests 5 and 6 exercise the cluster-wide 1024-slot table and assume serial
-- REGRESS execution (no concurrent test asserting fallback counters).
-- Batched commits (16 tables+indexes per transaction) keep locks well below
-- the PostgreSQL default max_locks_per_transaction = 64.
-- Assertions check relative eviction order within this test's own indexes so
-- any slots left by earlier tests in other databases cannot cause false failures.
-- ----------------------------------------------------------------
CREATE PROCEDURE fb_create_batch(
    p_schema text, p_tprefix text, p_iprefix text, p_oid_tbl text,
    p_from int, p_to int
) LANGUAGE plpgsql AS $$
DECLARE
    i int;
    o oid;
BEGIN
    FOR i IN p_from..p_to LOOP
        EXECUTE format('CREATE TABLE %I.%I (id int, v vector(4))', p_schema, p_tprefix || '_' || i);
        EXECUTE format('CREATE INDEX %I ON %I.%I USING cagra (v vector_l2_ops)',
                       p_iprefix || '_' || i, p_schema, p_tprefix || '_' || i);
        IF p_oid_tbl IS NOT NULL THEN
            o := format('%I.%I', p_schema, p_iprefix || '_' || i)::regclass::oid;
            EXECUTE format('INSERT INTO %I VALUES ($1, $2)', p_oid_tbl) USING i, o;
        END IF;
        EXECUTE format('EXPLAIN SELECT id FROM %I.%I ORDER BY v <-> ''[0,0,0,0]''::vector(4) LIMIT 1',
                       p_schema, p_tprefix || '_' || i);
        IF (i - p_from + 1) % 16 = 0 THEN
            COMMIT;
        END IF;
    END LOOP;
    COMMIT;
END $$;

CREATE PROCEDURE fb_drop_batch(
    p_schema text, p_tprefix text, p_from int, p_to int
) LANGUAGE plpgsql AS $$
DECLARE
    i int;
BEGIN
    FOR i IN p_from..p_to LOOP
        EXECUTE format('DROP TABLE %I.%I CASCADE', p_schema, p_tprefix || '_' || i);
        IF (i - p_from + 1) % 16 = 0 THEN
            COMMIT;
        END IF;
    END LOOP;
    COMMIT;
END $$;

CREATE SCHEMA fb_lru_s;
CREATE TABLE fb_lru_oids (seq int, oid oid);
CREATE TABLE fb_evict_snap (evictions bigint);
SET enable_cuvs = off;
CALL fb_create_batch('fb_lru_s', 't', 'idx', 'fb_lru_oids', 1, 1024);
-- Refresh index 1 so index 2 becomes the least-recently-updated of ours.
DO $$ BEGIN
    EXECUTE 'EXPLAIN SELECT id FROM fb_lru_s.t_1 ORDER BY v <-> ''[0,0,0,0]''::vector(4) LIMIT 1';
END $$;
INSERT INTO fb_evict_snap SELECT eviction_count FROM pg_cuvs_gpu_fallback_table_stats();
CALL fb_create_batch('fb_lru_s', 't', 'idx', 'fb_lru_oids', 1025, 1030);
RESET enable_cuvs;

WITH kept AS (
    SELECT l.seq
    FROM pg_stat_gpu_fallback f
    JOIN fb_lru_oids l ON f.index_oid = l.oid
),
bounds AS (
    SELECT min(seq) AS min_seq, count(*) AS cnt FROM kept WHERE seq >= 2
)
SELECT
    (SELECT count(*) <= 1024 AND count(*) > 0 FROM kept) AS within_cap,
    EXISTS (SELECT FROM kept WHERE seq = 1) AS seq1_refreshed,
    NOT EXISTS (SELECT FROM kept WHERE seq = 2) AS seq2_evicted,
    EXISTS (SELECT FROM kept WHERE seq = 1030) AS seq1030_present,
    (SELECT min_seq >= 8 AND cnt = 1030 - min_seq + 1 FROM bounds) AS oldest_evicted_contiguously,
    ((SELECT eviction_count FROM pg_cuvs_gpu_fallback_table_stats())
     - (SELECT evictions FROM fb_evict_snap)) >= 6 AS eviction_counter_incremented,
    (SELECT max_slots = 1024 AND used_slots = 1024 FROM pg_cuvs_gpu_fallback_table_stats()) AS table_stats_full;

-- Non-privileged callers must see zero rows from pg_cuvs_gpu_fallback_table_stats().
CREATE ROLE fb_unpriv_role NOLOGIN NOSUPERUSER;
SET ROLE fb_unpriv_role;
SELECT count(*) AS unpriv_table_stats_rows FROM pg_cuvs_gpu_fallback_table_stats();
RESET ROLE;
DROP ROLE fb_unpriv_role;

CALL fb_drop_batch('fb_lru_s', 't', 1, 1030);
DROP SCHEMA fb_lru_s;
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
SET enable_cuvs = off;
CALL fb_create_batch('fb_db_keep_s', 'k', 'kidx', 'fb_db_keep_oids', 1, 520);
RESET enable_cuvs;

DROP DATABASE IF EXISTS fb_drop_db WITH (FORCE);
CREATE DATABASE fb_drop_db;
\connect fb_drop_db
SET client_min_messages = warning;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE PROCEDURE fb_drop_db_fill() LANGUAGE plpgsql AS $$
DECLARE
    i int;
BEGIN
    FOR i IN 1..500 LOOP
        EXECUTE format('CREATE TABLE d_%s (id int, v vector(4))', i);
        EXECUTE format('CREATE INDEX didx_%s ON d_%s USING cagra (v vector_l2_ops)', i, i);
        EXECUTE format('EXPLAIN SELECT id FROM d_%s ORDER BY v <-> ''[0,0,0,0]''::vector(4) LIMIT 1', i);
        IF i % 16 = 0 THEN
            COMMIT;
        END IF;
    END LOOP;
    COMMIT;
END $$;
SET enable_cuvs = off;
CALL fb_drop_db_fill();
RESET enable_cuvs;
SELECT count(*) = 500 AS drop_db_recorded FROM pg_stat_gpu_fallback;

\connect :orig_db
SET client_min_messages = warning;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
DROP DATABASE fb_drop_db WITH (FORCE);

TRUNCATE fb_evict_snap;
INSERT INTO fb_evict_snap SELECT eviction_count FROM pg_cuvs_gpu_fallback_table_stats();
SET enable_cuvs = off;
CALL fb_create_batch('fb_db_keep_s', 'm', 'midx', NULL, 1, 20);
RESET enable_cuvs;

SELECT
    (SELECT count(*) = 520 FROM pg_stat_gpu_fallback f JOIN fb_db_keep_oids o ON f.index_oid = o.oid)
        AS keep_survived_after_drop_db,
    (SELECT eviction_count FROM pg_cuvs_gpu_fallback_table_stats())
        = (SELECT evictions FROM fb_evict_snap) AS no_eviction_after_drop_db;

CALL fb_drop_batch('fb_db_keep_s', 'k', 1, 520);
CALL fb_drop_batch('fb_db_keep_s', 'm', 1, 20);
DROP SCHEMA fb_db_keep_s;
DROP TABLE fb_db_keep_oids, fb_lru_oids, fb_evict_snap;
DROP PROCEDURE fb_create_batch(text, text, text, text, int, int);
DROP PROCEDURE fb_drop_batch(text, text, int, int);
