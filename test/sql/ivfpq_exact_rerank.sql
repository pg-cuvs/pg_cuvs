-- ivfpq_exact_rerank.sql — WBS 1.3.26: daemon-side exact .vectors rerank for IVF-PQ.
--
-- Verifies:
--   1. IVF-PQ build persists .vectors alongside .ivfpq and .tids.
--   2. L2, Cosine, and IP ORDER BY queries return 0 distance inversions
--      (> 1e-5 and strict) with cuvs.ivfpq_exact_rerank = on (default).
--   3. pg_cuvs_index_status() exposes exact_rerank_available and
--      exact_rerank_count (incremented when reranked, skipped when off,
--      NULL for non-ivfpq kinds).
--   4. Unloading an ivfpq index leaves a single not_resident ivfpq row
--      (no duplicate flat row from .vectors) with exact_rerank_available = true
--      and exact_rerank_count IS NULL; re-querying reloads and reranks.
--   5. DROP removes .vectors along with .ivfpq and .tids.

\set ON_ERROR_STOP on
SET client_min_messages = WARNING;

CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;

SET cuvs.index_dir = '/tmp/cuvs_indexes';
SHOW cuvs.ivfpq_exact_rerank;

SELECT oid AS dboid FROM pg_database WHERE datname = current_database() \gset
SELECT current_setting('cuvs.index_dir') AS dir \gset

CREATE TABLE ir_items (id int, embedding vector(4));
INSERT INTO ir_items
SELECT g, format('[%s,%s,%s,%s]',
    (g * 0.11)::numeric(12,6),
    sin(g * 0.21)::numeric(12,6),
    cos(g * 0.31)::numeric(12,6),
    ((g % 11) * 0.15)::numeric(12,6))::vector
FROM generate_series(1, 200) g;

CREATE INDEX ir_l2   ON ir_items USING ivfpq (embedding vector_l2_ops)     WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
CREATE INDEX ir_cos  ON ir_items USING ivfpq (embedding vector_cosine_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
CREATE INDEX ir_ip   ON ir_items USING ivfpq (embedding vector_ip_ops)     WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
CREATE INDEX ir_flat ON ir_items USING flat  (embedding vector_l2_ops);
ANALYZE ir_items;

SELECT 'ir_l2'::regclass::oid   AS oid_l2   \gset
SELECT 'ir_cos'::regclass::oid  AS oid_cos  \gset
SELECT 'ir_ip'::regclass::oid   AS oid_ip   \gset
SELECT 'ir_flat'::regclass::oid AS oid_flat \gset

-- 1. Sidecar persistence: .vectors present alongside .ivfpq and .tids
SELECT format('%s_%s.vectors', :dboid, :oid_l2) AS vfile_l2 \gset
SELECT count(*) AS has_vectors_sidecar
FROM pg_ls_dir(:'dir') f WHERE f = :'vfile_l2';

-- 2. Initial status: ivfpq rows have exact_rerank_available = true, count = 0; flat has NULLs
SELECT index_name, state, kind, exact_rerank_available, exact_rerank_count
FROM pg_cuvs_index_status()
WHERE index_oid IN (:oid_l2, :oid_cos, :oid_ip, :oid_flat)
ORDER BY index_name;

DROP INDEX ir_flat;

-- 3. Default cuvs.ivfpq_exact_rerank = on: 0 inversions (> 1e-5 and strict) across all 3 metrics
SET enable_seqscan = off;
SET cuvs.ivfpq_n_probes = 4;
SET cuvs.k = 100;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <-> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM ir_items ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'l2' AS metric,
       count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d - 1e-5) AS inv_1e5,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
SELECT pg_cuvs_last_search_index() = 'ir_l2'::regclass AS used_ir_l2;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <=> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM ir_items ORDER BY embedding <=> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'cos' AS metric,
       count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d - 1e-5) AS inv_1e5,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
SELECT pg_cuvs_last_search_index() = 'ir_cos'::regclass AS used_ir_cos;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <#> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM ir_items ORDER BY embedding <#> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'ip' AS metric,
       count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d - 1e-5) AS inv_1e5,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
SELECT pg_cuvs_last_search_index() = 'ir_ip'::regclass AS used_ir_ip;

-- exact_rerank_count incremented once for each ivfpq index
SELECT index_name, exact_rerank_available, exact_rerank_count
FROM pg_cuvs_index_status()
WHERE index_oid IN (:oid_l2, :oid_cos, :oid_ip)
ORDER BY index_name;

-- 4. cuvs.ivfpq_exact_rerank = off skips rerank (count unchanged)
SET cuvs.ivfpq_exact_rerank = off;
SELECT count(*) AS off_rows
FROM (SELECT id FROM ir_items ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]'::vector LIMIT 10) s;
SELECT index_name, exact_rerank_available, exact_rerank_count
FROM pg_cuvs_index_status()
WHERE index_oid = :oid_l2;
RESET cuvs.ivfpq_exact_rerank;

-- 5. Unload -> single not_resident ivfpq row (no duplicate flat row), then auto-reload reranks
SELECT pg_cuvs_unload('ir_l2'::regclass);
SELECT index_name, state, kind, exact_rerank_available, exact_rerank_count
FROM pg_cuvs_index_status()
WHERE index_oid = :oid_l2
ORDER BY kind;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <-> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM ir_items ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'l2_reloaded' AS metric,
       count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d - 1e-5) AS inv_1e5,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
SELECT index_name, state, kind, exact_rerank_available, exact_rerank_count
FROM pg_cuvs_index_status()
WHERE index_oid = :oid_l2;

RESET enable_seqscan;

-- 6. DROP cleans up .vectors, .ivfpq, and .tids
SELECT format('%s_%s.', :dboid, :oid_l2)  AS pfx_l2  \gset
SELECT format('%s_%s.', :dboid, :oid_cos) AS pfx_cos \gset
SELECT format('%s_%s.', :dboid, :oid_ip)  AS pfx_ip  \gset
DROP TABLE ir_items;
SELECT count(*) AS leftover_files
FROM pg_ls_dir(:'dir') f
WHERE starts_with(f, :'pfx_l2') OR starts_with(f, :'pfx_cos') OR starts_with(f, :'pfx_ip');
