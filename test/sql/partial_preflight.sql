-- partial_preflight.sql — the reltuples-based checks before the heap scan of a
-- cagra or flat build must not refuse a partial index for rows its predicate
-- excludes. partial_preflight_hnsw.sql covers pg_cuvs_hnsw.
--
-- The table holds 4000 rows of dim 128 (about 2 MB of vectors), and
-- cuvs.max_build_mem_mb is 1. A full index is refused before the scan, as
-- before. A partial index over 100 rows (about 50 KB) must build and answer
-- like the heap. A partial index whose rows really exceed the limit must still
-- be refused, by the check that counts the scanned rows.
--
-- REQUIRES: pg_cuvs_server running; cuvs.index_dir writable.

\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;

SET cuvs.index_dir = '/tmp/cuvs_indexes';

CREATE TABLE pp_test (id int, embedding vector(128));
INSERT INTO pp_test
SELECT g, (SELECT ('[' || string_agg(((g * 31 + j * 17) % 997 / 997.0)::text, ',') || ']')::vector
           FROM generate_series(1, 128) j)
FROM generate_series(1, 4000) g;
ANALYZE pp_test;
SELECT reltuples = 4000 AS analyzed FROM pg_class WHERE relname = 'pp_test';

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

-- Ids of the 5 nearest rows among id <= 100, from the heap and from the index.
CREATE FUNCTION pg_temp.pp_same(q int) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE heap_ids int[]; index_ids int[];
BEGIN
    SET LOCAL enable_indexscan = off;
    SET LOCAL enable_bitmapscan = off;
    SELECT array_agg(id ORDER BY d, id) INTO heap_ids FROM (
        SELECT id, embedding <-> (SELECT embedding FROM pp_test WHERE id = q) AS d
        FROM pp_test WHERE id <= 100 ORDER BY d, id LIMIT 5) s;
    SET LOCAL enable_indexscan = on;
    SET LOCAL enable_seqscan = off;
    SELECT array_agg(id ORDER BY d, id) INTO index_ids FROM (
        SELECT id, embedding <-> (SELECT embedding FROM pp_test WHERE id = q) AS d
        FROM pp_test WHERE id <= 100 ORDER BY embedding <-> (SELECT embedding FROM pp_test WHERE id = q)
        LIMIT 5) s;
    RETURN heap_ids = index_ids;
END $$;

SET cuvs.max_build_mem_mb = 1;
SET client_min_messages = warning;

-- ── CAGRA ──
-- A full index is refused before the scan.
SELECT pg_temp.pp_try('CREATE INDEX pp_cagra_full ON pp_test USING cagra (embedding vector_l2_ops)')
    LIKE '54000: pg_cuvs: estimated build corpus %' AS cagra_full_refused_before_scan;
-- A partial index over 100 rows builds.
SELECT pg_temp.pp_try('CREATE INDEX pp_cagra_part ON pp_test USING cagra (embedding vector_l2_ops) WHERE id <= 100')
    AS cagra_partial_build;
SELECT pg_temp.pp_same(7) AS cagra_partial_matches_heap;
DROP INDEX IF EXISTS pp_cagra_part;
-- A partial index over 3900 rows is refused by the scanned-row check.
SELECT pg_temp.pp_try('CREATE INDEX pp_cagra_big ON pp_test USING cagra (embedding vector_l2_ops) WHERE id <= 3900')
    LIKE '54000: pg_cuvs: build corpus exceeds the build memory limit%' AS cagra_big_partial_refused_after_scan;

-- ── flat ──
SELECT pg_temp.pp_try('CREATE INDEX pp_flat_full ON pp_test USING flat (embedding vector_l2_ops)')
    LIKE '54000: pg_cuvs: estimated build corpus %' AS flat_full_refused_before_scan;
SELECT pg_temp.pp_try('CREATE INDEX pp_flat_part ON pp_test USING flat (embedding vector_l2_ops) WHERE id <= 100')
    AS flat_partial_build;
SELECT pg_temp.pp_same(7) AS flat_partial_matches_heap;
DROP INDEX IF EXISTS pp_flat_part;
SELECT pg_temp.pp_try('CREATE INDEX pp_flat_big ON pp_test USING flat (embedding vector_l2_ops) WHERE id <= 3900')
    LIKE '54000: pg_cuvs: build corpus exceeds the build memory limit%' AS flat_big_partial_refused_after_scan;

RESET client_min_messages;
RESET cuvs.max_build_mem_mb;
DROP TABLE pp_test;
