-- ivfpq_exact_rerank.sql — WBS 1.3.26: daemon-side exact .vectors/.vcrc rerank
-- + AM lazy SQL-operator tie resolution for IVF-PQ.
--
-- Verifies:
--   1. IVF-PQ build persists .vectors and .vcrc alongside .ivfpq and .tids.
--   2. L2, Cosine, and IP ORDER BY queries return 0 strict SQL inversions
--      with cuvs.ivfpq_exact_rerank = on (default).
--   3. pg_cuvs_index_status() exposes exact_rerank_available, exact_rerank_count,
--      exact_rerank_fallback_count, and last_rerank_fallback_reason.
--   4. Worst-case F1 inputs: 768-dim near-tie cosine/L2 (noise 0.002 & 0.05),
--      1024-dim large-norm near-orthogonal IP (catastrophic cancellation), and
--      1536-dim TOASTed cosine/L2 -> 0 strict SQL inversions.
--   5. Heap edge cases inside tie clusters: HOT UPDATE, DELETE (MVCC dead rows),
--      NULL & zero vectors, RLS plain column, and RLS + expression index with
--      LIMIT == cuvs.k (no 1.3.22 continuation collision).
--   6. Unload -> single not_resident ivfpq row (no duplicate flat row), reload
--      reranks, and DROP removes .vectors, .vcrc, .ivfpq, and .tids.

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

-- 1. Sidecar persistence: .vectors and .vcrc present alongside .ivfpq and .tids
SELECT format('%s_%s.vectors', :dboid, :oid_l2) AS vfile_l2 \gset
SELECT format('%s_%s.vcrc',    :dboid, :oid_l2) AS cfile_l2 \gset
SELECT count(*) AS has_vectors_and_vcrc
FROM pg_ls_dir(:'dir') f WHERE f IN (:'vfile_l2', :'cfile_l2');

-- 2. Initial status: ivfpq rows have avail=t, count=0, fb=0, reason=NULL; flat has NULLs
SELECT index_name, state, kind, exact_rerank_available, exact_rerank_count,
       exact_rerank_fallback_count, last_rerank_fallback_reason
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
SELECT 'l2' AS metric, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d - 1e-5) AS inv_1e5,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
SELECT pg_cuvs_last_search_index() = 'ir_l2'::regclass AS used_ir_l2;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <=> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM ir_items ORDER BY embedding <=> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'cos' AS metric, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d - 1e-5) AS inv_1e5,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
SELECT pg_cuvs_last_search_index() = 'ir_cos'::regclass AS used_ir_cos;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <#> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM ir_items ORDER BY embedding <#> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'ip' AS metric, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d - 1e-5) AS inv_1e5,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
SELECT pg_cuvs_last_search_index() = 'ir_ip'::regclass AS used_ir_ip;

SELECT index_name, exact_rerank_available, exact_rerank_count,
       exact_rerank_fallback_count, last_rerank_fallback_reason
FROM pg_cuvs_index_status()
WHERE index_oid IN (:oid_l2, :oid_cos, :oid_ip)
ORDER BY index_name;

-- 4. cuvs.ivfpq_exact_rerank = off skips rerank (count & fallback_count unchanged)
SET cuvs.ivfpq_exact_rerank = off;
SELECT count(*) AS off_rows
FROM (SELECT id FROM ir_items ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]'::vector LIMIT 10) s;
SELECT index_name, exact_rerank_available, exact_rerank_count,
       exact_rerank_fallback_count, last_rerank_fallback_reason
FROM pg_cuvs_index_status()
WHERE index_oid = :oid_l2;
RESET cuvs.ivfpq_exact_rerank;

-- 5. Unload -> single not_resident ivfpq row (no duplicate flat row), then auto-reload reranks
SELECT pg_cuvs_unload('ir_l2'::regclass);
SELECT index_name, state, kind, exact_rerank_available, exact_rerank_count,
       exact_rerank_fallback_count, last_rerank_fallback_reason
FROM pg_cuvs_index_status()
WHERE index_oid = :oid_l2
ORDER BY kind;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <-> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM ir_items ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'l2_reloaded' AS metric, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d - 1e-5) AS inv_1e5,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
SELECT index_name, state, kind, exact_rerank_available, exact_rerank_count,
       exact_rerank_fallback_count, last_rerank_fallback_reason
FROM pg_cuvs_index_status()
WHERE index_oid = :oid_l2;

-- 5b. Corrupted .vectors (same size, tail zero-filled -> body_corrupt):
--     backend falls back to exact heap rerank, emits corrupt WARNING once per backend,
--     reports body_corrupt in status, and REINDEX restores fast daemon rerank.
DO $$
DECLARE
    dir text := current_setting('cuvs.index_dir');
    db  oid  := (SELECT oid FROM pg_database WHERE datname = current_database());
    idx oid  := 'ir_l2'::regclass::oid;
    vp  text := format('%s/%s_%s.vectors', dir, db, idx);
BEGIN
    EXECUTE format(
        'COPY (SELECT 1) TO PROGRAM %L',
        format('cat >/dev/null; dd if=/dev/zero bs=1 seek=$(( $(wc -c < %s) - 64 )) count=64 conv=notrunc of=%s 2>/dev/null', vp, vp)
    );
END $$;

-- 1st query on corrupted .vectors: emits WARNING + HINT once, 0 strict inversions
WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <-> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM ir_items ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'l2_corrupt_1' AS metric, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

-- 2nd query on same corrupted index in same backend: NO duplicate WARNING, 0 strict inversions
WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <-> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM ir_items ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'l2_corrupt_2' AS metric, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

SELECT index_name, exact_rerank_available, exact_rerank_count,
       exact_rerank_fallback_count, last_rerank_fallback_reason
FROM pg_cuvs_index_status()
WHERE index_oid = :oid_l2;

REINDEX INDEX ir_l2;
SELECT index_name, exact_rerank_available, exact_rerank_count,
       exact_rerank_fallback_count, last_rerank_fallback_reason
FROM pg_cuvs_index_status()
WHERE index_oid = :oid_l2;

-- 6. F1 worst-case inputs: 768-dim near-tie cosine/L2, 1024-dim IP cancellation, 1536-dim TOASTed
SET cuvs.k = 200;
SET cuvs.ivfpq_n_probes = 8;

CREATE TABLE ir_tie768 (id int PRIMARY KEY, tag text, v vector(768)) WITH (fillfactor = 50);
INSERT INTO ir_tie768
SELECT i, 'init', (
    SELECT array_agg((1.0 + (((i::bigint * 1103515245 + k::bigint * 12345) & 65535)::float8 / 65535.0 - 0.5) * 0.002)::real)
    FROM generate_series(1, 768) k
)::vector(768)
FROM generate_series(1, 250) i;
-- Add a NULL vector row and a zero vector row to verify tie-cluster edge handling
INSERT INTO ir_tie768 VALUES
    (998, 'null', NULL),
    (999, 'zero', (SELECT array_agg(0.0::real) FROM generate_series(1, 768))::vector(768));
CREATE INDEX ir_tie768_cos ON ir_tie768 USING ivfpq (v vector_cosine_ops) WITH (n_lists = 8);
CREATE INDEX ir_tie768_l2  ON ir_tie768 USING ivfpq (v vector_l2_ops)     WITH (n_lists = 8);
-- HOT UPDATE and DELETE rows inside the tie cluster before querying
UPDATE ir_tie768 SET tag = 'hot' WHERE id BETWEEN 1 AND 40;
DELETE FROM ir_tie768 WHERE id BETWEEN 41 AND 60;

-- Query L2 before Cosine at the same (dim, pq_dim, k) so upstream cuVS 26.04
-- search_kernel_cache does not shrink cudaFuncAttributeMaxDynamicSharedMemorySize
-- between Cosine -> L2 -> Cosine calls (tracked separately from WBS 1.3.26).
WITH q AS (SELECT v AS qv FROM ir_tie768 WHERE id = 1),
r AS (
    SELECT row_number() OVER () AS ord, (t.v <-> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT v FROM ir_tie768 ORDER BY v <-> q.qv LIMIT 160) t
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'tie768_l2_hot_del' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

WITH q AS (SELECT v AS qv FROM ir_tie768 WHERE id = 1),
r AS (
    SELECT row_number() OVER () AS ord, (t.v <=> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT v FROM ir_tie768 ORDER BY v <=> q.qv LIMIT 160) t
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'tie768_cos_hot_del' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

CREATE TABLE ir_tie768_n05 (id int PRIMARY KEY, v vector(768));
INSERT INTO ir_tie768_n05
SELECT i, (
    SELECT array_agg((1.0 + (((i::bigint * 1103515245 + k::bigint * 12345) & 65535)::float8 / 65535.0 - 0.5) * 0.05)::real)
    FROM generate_series(1, 768) k
)::vector(768)
FROM generate_series(1, 250) i;
CREATE INDEX ir_tie768_n05_cos ON ir_tie768_n05 USING ivfpq (v vector_cosine_ops) WITH (n_lists = 8);

WITH q AS (SELECT v AS qv FROM ir_tie768_n05 WHERE id = 1),
r AS (
    SELECT row_number() OVER () AS ord, (t.v <=> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT v FROM ir_tie768_n05 ORDER BY v <=> q.qv LIMIT 200) t
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'tie768_n05_cos' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

CREATE TABLE ir_ip1024 (id int PRIMARY KEY, v vector(1024));
INSERT INTO ir_ip1024
SELECT i, (
    SELECT array_agg(
        (CASE WHEN (k % 2) = 0 THEN 10000.0 ELSE -10000.0 END
         + (((i::bigint * 2654435761 + k::bigint * 40503) & 1023)::float8 / 1024.0 - 0.5) * 0.01)::real
    )
    FROM generate_series(1, 1024) k
)::vector(1024)
FROM generate_series(1, 250) i;
CREATE INDEX ir_ip1024_idx ON ir_ip1024 USING ivfpq (v vector_ip_ops) WITH (n_lists = 8);

WITH q AS (
    SELECT (SELECT array_agg((10000.0 + (k % 7) * 0.001)::real) FROM generate_series(1, 1024) k)::vector(1024) AS qv
), r AS (
    SELECT row_number() OVER () AS ord, (t.v <#> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT v FROM ir_ip1024 ORDER BY v <#> q.qv LIMIT 200) t
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'ip1024_cancel' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

-- 1536-dim vectors exceed TOAST_TUPLE_THRESHOLD (6144 B > ~2 KB) -> tests TOAST + high-dim bound
CREATE TABLE ir_d1536 (id int PRIMARY KEY, v vector(1536));
INSERT INTO ir_d1536
SELECT i, (
    SELECT array_agg((1.0 + (((i::bigint * 1103515245 + k::bigint * 12345) & 65535)::float8 / 65535.0 - 0.5) * 0.002)::real)
    FROM generate_series(1, 1536) k
)::vector(1536)
FROM generate_series(1, 220) i;
CREATE INDEX ir_d1536_cos ON ir_d1536 USING ivfpq (v vector_cosine_ops) WITH (n_lists = 8);
CREATE INDEX ir_d1536_l2  ON ir_d1536 USING ivfpq (v vector_l2_ops)     WITH (n_lists = 8);

WITH q AS (SELECT v AS qv FROM ir_d1536 WHERE id = 1),
r AS (
    SELECT row_number() OVER () AS ord, (t.v <-> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT v FROM ir_d1536 ORDER BY v <-> q.qv LIMIT 200) t
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'd1536_toast_l2' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

WITH q AS (SELECT v AS qv FROM ir_d1536 WHERE id = 1),
r AS (
    SELECT row_number() OVER () AS ord, (t.v <=> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT v FROM ir_d1536 ORDER BY v <=> q.qv LIMIT 200) t
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'd1536_toast_cos' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

-- 7. Condition 2 & 3: RLS with interleaved hidden rows (plain column) + RLS expression index with LIMIT == cuvs.k
CREATE TABLE ir_rls (id int PRIMARY KEY, owner text, v vector(768), v4 vector(4));
INSERT INTO ir_rls
SELECT i, CASE WHEN i % 2 = 0 THEN 'ir_rls_user' ELSE 'other' END,
       (SELECT array_agg((1.0 + (((i::bigint * 1103515245 + k::bigint * 12345) & 65535)::float8 / 65535.0 - 0.5) * 0.002)::real)
        FROM generate_series(1, 768) k)::vector(768),
       format('[%s,%s,0,0]', (CASE WHEN i % 2 = 0 THEN 1.0 ELSE 10.0 END) + i * 0.00001, (i % 5) * 0.00001)::vector(4)
FROM generate_series(1, 120) i;
CREATE INDEX ir_rls_cos  ON ir_rls USING ivfpq (v vector_cosine_ops) WITH (n_lists = 4);
CREATE INDEX ir_rls_expr ON ir_rls USING ivfpq ((v4 + '[0,0,0,0]'::vector(4)) vector_l2_ops) WITH (n_lists = 4);
ALTER TABLE ir_rls ENABLE ROW LEVEL SECURITY;
CREATE POLICY ir_rls_pol ON ir_rls FOR SELECT USING (owner = current_user);
CREATE ROLE ir_rls_user LOGIN;
GRANT SELECT ON ir_rls TO ir_rls_user;

SET ROLE ir_rls_user;
SET cuvs.k = 80;
-- Plain column under RLS with interleaved hidden rows inside tie cluster: 0 strict inversions, all visible owned
WITH q AS (SELECT v AS qv FROM ir_rls WHERE id = 2),
r AS (
    SELECT row_number() OVER () AS ord, t.owner, (t.v <=> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT owner, v FROM ir_rls ORDER BY v <=> q.qv LIMIT 25) t
), c AS (SELECT owner, d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'rls_plain_cos' AS test, count(*) AS rows_out,
       bool_and(owner = 'ir_rls_user') AS all_owned,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

-- Expression index under RLS with LIMIT == cuvs.k (top 10 all visible & closely spaced: no 1.3.22 collision!)
SET cuvs.k = 10;
WITH r AS (
    SELECT row_number() OVER () AS ord, t.owner, ((t.v4 + '[0,0,0,0]'::vector(4)) <-> '[1,0,0,0]'::vector(4)) AS d
    FROM (
        SELECT owner, v4 FROM ir_rls
        ORDER BY (v4 + '[0,0,0,0]'::vector(4)) <-> '[1,0,0,0]'::vector(4) LIMIT 10
    ) t
), c AS (SELECT owner, d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'rls_expr_limit_eq_k' AS test, count(*) AS rows_out,
       bool_and(owner = 'ir_rls_user') AS all_owned,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
RESET ROLE;

-- 7b. Legacy index without .vectors (+ deleted rows + RLS):
--     backend heap-reranks all cuvs.k candidates, emits legacy WARNING once per backend,
--     preserves RLS & MVCC visibility with 0 strict inversions, and respects GUC = off.
DELETE FROM ir_rls WHERE id BETWEEN 2 AND 10;
DO $$
DECLARE
    dir text := current_setting('cuvs.index_dir');
    db  oid  := (SELECT oid FROM pg_database WHERE datname = current_database());
    idx oid  := 'ir_rls_cos'::regclass::oid;
BEGIN
    EXECUTE format(
        'COPY (SELECT 1) TO PROGRAM %L',
        format('cat >/dev/null; rm -f %s/%s_%s.vectors %s/%s_%s.vcrc', dir, db, idx, dir, db, idx)
    );
END $$;

SELECT index_name, exact_rerank_available, exact_rerank_fallback_count, last_rerank_fallback_reason
FROM pg_cuvs_index_status()
WHERE index_oid = 'ir_rls_cos'::regclass;

SET ROLE ir_rls_user;
SET cuvs.k = 80;
-- 1st query on legacy index: emits legacy WARNING once, 0 strict inversions, all visible owned
WITH q AS (SELECT v AS qv FROM ir_rls WHERE id = 12),
r AS (
    SELECT row_number() OVER () AS ord, t.owner, (t.v <=> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT owner, v FROM ir_rls ORDER BY v <=> q.qv LIMIT 25) t
), c AS (SELECT owner, d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'legacy_rls_del_1' AS test, count(*) AS rows_out,
       bool_and(owner = 'ir_rls_user') AS all_owned,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

-- 2nd query on same legacy index in same backend: NO duplicate WARNING, 0 strict inversions
WITH q AS (SELECT v AS qv FROM ir_rls WHERE id = 12),
r AS (
    SELECT row_number() OVER () AS ord, t.owner, (t.v <=> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT owner, v FROM ir_rls ORDER BY v <=> q.qv LIMIT 25) t
), c AS (SELECT owner, d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'legacy_rls_del_2' AS test, count(*) AS rows_out,
       bool_and(owner = 'ir_rls_user') AS all_owned,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

-- GUC off disables heap rerank too (no warning, fallback_count stays 2)
SET cuvs.ivfpq_exact_rerank = off;
WITH q AS (SELECT v AS qv FROM ir_rls WHERE id = 12)
SELECT 'legacy_rls_off' AS test, count(*) AS rows_out, bool_and(owner = 'ir_rls_user') AS all_owned
FROM q CROSS JOIN LATERAL (SELECT owner FROM ir_rls ORDER BY v <=> q.qv LIMIT 25) t;
RESET cuvs.ivfpq_exact_rerank;
RESET ROLE;

SELECT index_name, exact_rerank_available, exact_rerank_count,
       exact_rerank_fallback_count, last_rerank_fallback_reason
FROM pg_cuvs_index_status()
WHERE index_oid = 'ir_rls_cos'::regclass;

REINDEX INDEX ir_rls_cos;
SELECT index_name, exact_rerank_available, exact_rerank_count,
       exact_rerank_fallback_count, last_rerank_fallback_reason
FROM pg_cuvs_index_status()
WHERE index_oid = 'ir_rls_cos'::regclass;

DROP TABLE ir_rls;
DROP ROLE ir_rls_user;
DROP TABLE ir_tie768, ir_tie768_n05, ir_ip1024, ir_d1536;
RESET enable_seqscan;
RESET cuvs.k;
RESET cuvs.ivfpq_n_probes;

-- 8. DROP cleans up .vectors, .vcrc, .ivfpq, and .tids
SELECT format('%s_%s.', :dboid, :oid_l2)  AS pfx_l2  \gset
SELECT format('%s_%s.', :dboid, :oid_cos) AS pfx_cos \gset
SELECT format('%s_%s.', :dboid, :oid_ip)  AS pfx_ip  \gset
DROP TABLE ir_items;
SELECT count(*) AS leftover_files
FROM pg_ls_dir(:'dir') f
WHERE starts_with(f, :'pfx_l2') OR starts_with(f, :'pfx_cos') OR starts_with(f, :'pfx_ip');
