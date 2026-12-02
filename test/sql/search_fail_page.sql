-- Both injected search failures must fall back to exact rows on a page index.
-- The daemon error counter proves that the index scan attempted GPU search.
\set ON_ERROR_STOP on
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;
CREATE TABLE sf_page (id int, embedding vector(4));
INSERT INTO sf_page SELECT g, ARRAY[g,0,0,0]::vector FROM generate_series(1,64) g;
CREATE INDEX sf_page_idx ON sf_page USING cagra (embedding vector_l2_ops);
SET enable_cuvs = off;
CREATE TEMP TABLE sf_heap AS
SELECT id FROM sf_page ORDER BY embedding <-> '[3.25,0,0,0]' LIMIT 3;
RESET enable_cuvs;
SET enable_seqscan = off;
SELECT error_count AS errors_before FROM pg_stat_gpu_search WHERE index_oid = 'sf_page_idx'::regclass \gset
CREATE TEMP TABLE sf_fallback AS
SELECT id FROM sf_page ORDER BY embedding <-> '[3.25,0,0,0]' LIMIT 3;
DO $$
BEGIN
    IF (SELECT array_agg(id ORDER BY id) FROM sf_fallback) IS DISTINCT FROM
       (SELECT array_agg(id ORDER BY id) FROM sf_heap) OR
       pg_cuvs_last_search_index() IS NOT NULL THEN
        RAISE EXCEPTION 'page search did not return the exact heap result after GPU failure';
    END IF;
END $$;
\pset format unaligned
SELECT error_count > :errors_before AS attempted_gpu
FROM pg_stat_gpu_search WHERE index_oid = 'sf_page_idx'::regclass;
DROP TABLE sf_page;
