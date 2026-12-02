-- partial_preflight_hnsw.sql — partial_preflight.sql for the pg_cuvs_hnsw heap
-- build: the route forecast before the heap scan must not refuse a partial
-- index for rows its predicate excludes.
--
-- A full index is refused before the scan, as before. A partial index over
-- 100 rows must build and answer like the heap. A partial index whose rows
-- really exceed the limit must still be refused, after the scan.
--
-- REQUIRES: pg_cuvs_server running; cuvs.index_dir writable.

\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;

SET cuvs.index_dir = '/tmp/cuvs_indexes';

-- Returns 'ok', or the SQLSTATE and message of the error followed by its
-- detail and hint.
CREATE FUNCTION pg_temp.pp_try(stmt text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE d text; h text;
BEGIN
    EXECUTE stmt;
    RETURN 'ok';
EXCEPTION WHEN OTHERS THEN
    GET STACKED DIAGNOSTICS d = PG_EXCEPTION_DETAIL, h = PG_EXCEPTION_HINT;
    RETURN SQLSTATE || ': ' || SQLERRM || ' | ' || coalesce(d, '') || ' | ' || coalesce(h, '');
END $$;

-- ── pg_cuvs_hnsw (heap build) ──
-- The HNSW host forecast has a floor of about 512 MB, so this part uses a
-- 40000-row table (forecast about 736 MB) and a 600 MB limit.
RESET client_min_messages;
CREATE TABLE ph_test (id int, embedding vector(128));
INSERT INTO ph_test
SELECT g, (SELECT ('[' || string_agg(((g * 31 + j * 17) % 997 / 997.0)::text, ',') || ']')::vector
           FROM generate_series(1, 128) j)
FROM generate_series(1, 40000) g;
ANALYZE ph_test;
SET cuvs.max_build_mem_mb = 600;
SET client_min_messages = warning;
-- A full index is refused before the scan.
SELECT r LIKE '54000: %' AND r LIKE '%no rows were spooled%' AS hnsw_full_refused_before_scan
FROM pg_temp.pp_try('CREATE INDEX ph_full ON ph_test USING pg_cuvs_hnsw (embedding vector_l2_ops)') r;
-- A partial index over 100 rows builds and answers like the heap.
SELECT pg_temp.pp_try('CREATE INDEX ph_part ON ph_test USING pg_cuvs_hnsw (embedding vector_l2_ops) WHERE id <= 100')
    AS hnsw_partial_build;
SET enable_seqscan = off;
SELECT count(*) AS hnsw_partial_self_first FROM ph_test t
WHERE t.id <= 100
  AND (SELECT id FROM ph_test WHERE id <= 100 ORDER BY embedding <-> t.embedding LIMIT 1) = t.id;
RESET enable_seqscan;
DROP INDEX IF EXISTS ph_part;
-- A partial index over 39000 rows is refused after the scan, by the daemon's
-- build request (which reports XX000, as a build without statistics does).
SELECT r LIKE '%no ACE partition count fits%' AND r NOT LIKE '%no rows were spooled%'
    AS hnsw_big_partial_refused_after_scan
FROM pg_temp.pp_try('CREATE INDEX ph_big ON ph_test USING pg_cuvs_hnsw (embedding vector_l2_ops) WHERE id <= 39000') r;

RESET client_min_messages;
RESET cuvs.max_build_mem_mb;
DROP TABLE ph_test;
