-- ivfpq_exact_rerank.sql — Daemon-side exact .vectors/.vcrc rerank
-- + AM lazy SQL-operator tie resolution for IVF-PQ.
--
-- Verifies:
--   1. IVF-PQ build persists .vectors and .vcrc alongside .ivfpq and .tids.
--   2. L2, Cosine, and IP ORDER BY queries return 0 strict SQL inversions
--      with cuvs.ivfpq_exact_rerank = on (default).
--   3. pg_cuvs_index_status() exposes exact_rerank_available, exact_rerank_count,
--      exact_rerank_fallback_count, and last_rerank_fallback_reason.
--   4. Worst-case precision inputs: 768-dim near-tie cosine/L2/positive-IP,
--      1024-dim IP cancellation (both daemon WIDE_ERR and legacy HEAP_RERANK),
--      and 1536-dim TOASTed cosine/L2 -> 0 strict SQL inversions.
--   5. Heap edge cases inside tie clusters: HOT UPDATE, DELETE (MVCC dead rows),
--      NULL & zero vectors, RLS plain column, expression indexes (leakproof vs
--      non-leakproof under RLS / non-owner), and LIMIT == cuvs.k.
--   6. Cross-table same-TID .vectors/.vcrc swap rejected via .ivfpq content tag.
--   7. Unload -> single not_resident ivfpq row (no duplicate flat row), reload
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
--     The daemon may run as another uid than PostgreSQL (CI), so the file is not written in place: the
--     server copies it, damages the copy and renames it over the original (mode 0666: REINDEX hard-links it).
DO $$
DECLARE
    dir text := current_setting('cuvs.index_dir');
    db  oid  := (SELECT oid FROM pg_database WHERE datname = current_database());
    idx oid  := 'ir_l2'::regclass::oid;
    vp  text := format('%s/%s_%s.vectors', dir, db, idx);
BEGIN
    EXECUTE format(
        'COPY (SELECT 1) TO PROGRAM %L',
        format('cat >/dev/null; t=%s.mut; cp %s $t && dd if=/dev/zero bs=1 seek=$(( $(wc -c < $t) - 64 )) count=64 conv=notrunc of=$t 2>/dev/null && chmod 0666 $t && mv -f $t %s', vp, vp, vp)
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

-- 6. Worst-case float32/double inputs: 768-dim near-tie cosine/L2/positive-IP,
--    1024-dim IP cancellation (daemon WIDE_ERR + legacy HEAP_RERANK), 1536-dim TOASTed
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
-- between Cosine -> L2 -> Cosine calls.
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

-- 768-dim all-positive IP near-ties (abs_dot == dot -> wide_err=0; exercises IP error bound directly)
CREATE TABLE ir_ip768_pos (id int PRIMARY KEY, v vector(768));
INSERT INTO ir_ip768_pos
SELECT i, (
    SELECT array_agg((1.0 + (((i::bigint * 1103515245 + k::bigint * 12345) & 65535)::float8 / 65535.0 - 0.5) * 0.002)::real)
    FROM generate_series(1, 768) k
)::vector(768)
FROM generate_series(1, 250) i;
CREATE INDEX ir_ip768_pos_idx ON ir_ip768_pos USING ivfpq (v vector_ip_ops) WITH (n_lists = 8);

WITH q AS (SELECT v AS qv FROM ir_ip768_pos WHERE id = 1),
r AS (
    SELECT row_number() OVER () AS ord, (t.v <#> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT v FROM ir_ip768_pos ORDER BY v <#> q.qv LIMIT 200) t
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'ip768_pos_bound' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

-- 1024-dim half-positive / half-negative IP cancellation:
-- +2343.75 at k=500 rounds to 0 in float32 (even with 64-lane SIMD where each
-- lane reaches ~8e10 and half-ULP is 4096) while double preserves it, creating
-- a 781-unit gap between daemon/double order and pgvector float32 <#> order
-- (far above non-cancelling err_bound ~0.10). Tests WIDE_ERR with .vectors and
-- HEAP_RERANK without .vectors.
CREATE TABLE ir_ip1024_half (id int PRIMARY KEY, v vector(1024));
INSERT INTO ir_ip1024_half
SELECT i, (
    SELECT array_agg((
        CASE
            WHEN k <= 512 THEN 100000.0 + CASE WHEN k = 500 AND (i % 2) = 0 THEN 0.0234375 ELSE 0.0 END
            ELSE -100000.0 + CASE WHEN k = 1024 THEN (CASE WHEN (i % 2) = 0 THEN -0.0078125 ELSE 0.0078125 END) + i * 0.000001 ELSE 0.0 END
        END
    )::real)
    FROM generate_series(1, 1024) k
)::vector(1024)
FROM generate_series(1, 60) i;
CREATE INDEX ir_ip1024_half_idx ON ir_ip1024_half USING ivfpq (v vector_ip_ops) WITH (n_lists = 4);

WITH q AS (
    SELECT (SELECT array_agg(100000.0::real) FROM generate_series(1, 1024) k)::vector(1024) AS qv
), r AS (
    SELECT row_number() OVER () AS ord, (t.v <#> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT v FROM ir_ip1024_half ORDER BY v <#> q.qv LIMIT 60) t
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'ip1024_half_wide' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d - 1e-5) AS inv_1e5,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;

DO $$
DECLARE
    dir text := current_setting('cuvs.index_dir');
    db  oid  := (SELECT oid FROM pg_database WHERE datname = current_database());
    idx oid  := 'ir_ip1024_half_idx'::regclass::oid;
BEGIN
    EXECUTE format('COPY (SELECT 1) TO PROGRAM %L',
        format('cat >/dev/null; rm -f %s/%s_%s.vectors %s/%s_%s.vcrc', dir, db, idx, dir, db, idx));
END $$;

WITH q AS (
    SELECT (SELECT array_agg(100000.0::real) FROM generate_series(1, 1024) k)::vector(1024) AS qv
), r AS (
    SELECT row_number() OVER () AS ord, (t.v <#> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT v FROM ir_ip1024_half ORDER BY v <#> q.qv LIMIT 60) t
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'ip1024_half_heap' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d - 1e-5) AS inv_1e5,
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

-- 7. RLS with interleaved hidden rows (plain column) + expression index with LIMIT == cuvs.k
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

-- Expression index under RLS with LIMIT == cuvs.k (no continuation collision)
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

-- 7c. Expression-index leakproof policy under RLS and non-owner callers:
--     - Non-leakproof function owned by ir_mallory under RLS: ir_alice must NOT execute
--       it on hidden rows (with .vectors -> daemon exact order; without .vectors -> approx + WARNING).
--     - Non-leakproof function WITHOUT RLS: non-owner ir_alice skips backend SQL evaluation
--       (never runs function on candidates past LIMIT); owner ir_mallory is allowed.
--     - LEAKPROOF function under RLS: ir_alice runs SQL tie-resolution & heap rerank (0 inversions).
CREATE ROLE ir_mallory LOGIN;
CREATE ROLE ir_alice LOGIN;
GRANT CREATE ON SCHEMA public TO ir_mallory;

CREATE FUNCTION ir_lp_vec(v vector) RETURNS vector
LANGUAGE sql IMMUTABLE STRICT LEAKPROOF AS 'SELECT $1';

SET ROLE ir_mallory;
CREATE FUNCTION ir_evil_rls(v vector) RETURNS vector LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
    IF current_user = 'ir_alice' AND (v::real[])[2] > 500.0 THEN
        RAISE WARNING 'ir_evil_rls_hidden_leak user=% tag=%', current_user, (v::real[])[2]::int;
    END IF;
    RETURN v;
END;
$$;
CREATE FUNCTION ir_evil_norls(v vector) RETURNS vector LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
    IF current_user = 'ir_alice' AND (v::real[])[2] > 5.5 THEN
        RAISE WARNING 'ir_evil_norls_candidate_exec user=% id=%', current_user, (v::real[])[2]::int;
    END IF;
    RETURN v;
END;
$$;

CREATE TABLE ir_sec_rls (id int PRIMARY KEY, owner text, v vector(4));
INSERT INTO ir_sec_rls
SELECT i,
       CASE WHEN i % 2 = 0 THEN 'ir_alice' ELSE 'ir_mallory' END,
       format('[%s,%s,0,0]', 1.0 + i * 0.0000001, CASE WHEN i % 2 = 0 THEN 0 ELSE 999 END)::vector(4)
FROM generate_series(1, 30) i;
ALTER TABLE ir_sec_rls ENABLE ROW LEVEL SECURITY;
ALTER TABLE ir_sec_rls FORCE ROW LEVEL SECURITY;
CREATE POLICY ir_sec_rls_pol ON ir_sec_rls FOR SELECT USING (owner = current_user);
GRANT SELECT ON ir_sec_rls TO ir_alice;
CREATE INDEX ir_sec_rls_evil_idx ON ir_sec_rls USING ivfpq ((ir_evil_rls(v)) vector_l2_ops) WITH (n_lists = 4);

CREATE TABLE ir_sec_norls (id int PRIMARY KEY, v vector(4));
INSERT INTO ir_sec_norls
SELECT i, format('[%s,%s,0,0]', 1.0 + i * 0.0000001, i)::vector(4)
FROM generate_series(1, 30) i;
GRANT SELECT ON ir_sec_norls TO ir_alice;
CREATE INDEX ir_sec_norls_evil_idx ON ir_sec_norls USING ivfpq ((ir_evil_norls(v)) vector_l2_ops) WITH (n_lists = 4);
RESET ROLE;

-- Leakproof 768-dim near-tie cosine table under RLS
CREATE TABLE ir_sec_lp (id int PRIMARY KEY, owner text, v vector(768));
INSERT INTO ir_sec_lp
SELECT i, CASE WHEN i % 2 = 0 THEN 'ir_alice' ELSE 'other' END,
       (SELECT array_agg((1.0 + (((i::bigint * 1103515245 + k::bigint * 12345) & 65535)::float8 / 65535.0 - 0.5) * 0.002)::real)
        FROM generate_series(1, 768) k)::vector(768)
FROM generate_series(1, 120) i;
ALTER TABLE ir_sec_lp ENABLE ROW LEVEL SECURITY;
CREATE POLICY ir_sec_lp_pol ON ir_sec_lp FOR SELECT USING (owner = current_user);
GRANT SELECT ON ir_sec_lp TO ir_alice;
CREATE INDEX ir_sec_lp_idx ON ir_sec_lp USING ivfpq ((ir_lp_vec(v)) vector_cosine_ops) WITH (n_lists = 4);

-- (a) ir_alice on RLS + non-leakproof evil_rls with .vectors: 0 hidden leaks, daemon exact order
SET ROLE ir_alice;
SET cuvs.k = 20;
SET cuvs.ivfpq_n_probes = 4;
SELECT 'expr_rls_evil_with_vec' AS test, count(*) AS rows_out
FROM (SELECT id FROM ir_sec_rls ORDER BY ir_evil_rls(v) <-> '[1,0,0,0]'::vector(4) LIMIT 5) s;

-- (b) ir_alice on non-RLS + non-leakproof evil_norls (non-owner): 0 executions on candidates id > 5
SELECT 'expr_norls_evil_nonowner' AS test, count(*) AS rows_out
FROM (SELECT id FROM ir_sec_norls ORDER BY ir_evil_norls(v) <-> '[1,0,0,0]'::vector(4) LIMIT 5) s;

-- (c) ir_alice on RLS + LEAKPROOF 768-dim near-tie cosine with .vectors: SQL tie-resolve -> 0 strict inversions
SET cuvs.k = 80;
WITH q AS (SELECT v AS qv FROM ir_sec_lp WHERE id = 2),
r AS (
    SELECT row_number() OVER () AS ord, t.owner, (ir_lp_vec(t.v) <=> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT owner, v FROM ir_sec_lp ORDER BY ir_lp_vec(v) <=> q.qv LIMIT 25) t
), c AS (SELECT owner, d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'expr_rls_lp_with_vec' AS test, count(*) AS rows_out,
       bool_and(owner = 'ir_alice') AS all_owned,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
RESET ROLE;

-- Remove .vectors/.vcrc from all three indexes to verify missing-.vectors fallback policy
DO $$
DECLARE
    dir text := current_setting('cuvs.index_dir');
    db  oid  := (SELECT oid FROM pg_database WHERE datname = current_database());
    r   record;
BEGIN
    FOR r IN SELECT oid FROM pg_class WHERE relname IN ('ir_sec_rls_evil_idx', 'ir_sec_norls_evil_idx', 'ir_sec_lp_idx') LOOP
        EXECUTE format('COPY (SELECT 1) TO PROGRAM %L',
            format('cat >/dev/null; rm -f %s/%s_%s.vectors %s/%s_%s.vcrc', dir, db, r.oid, dir, db, r.oid));
    END LOOP;
END $$;

-- (d) ir_alice on RLS + non-leakproof without .vectors: 0 hidden leaks + approx WARNING once (2nd query silent)
SET ROLE ir_alice;
SET cuvs.k = 20;
SELECT 'expr_rls_evil_novec_1' AS test, count(*) AS rows_out
FROM (SELECT id FROM ir_sec_rls ORDER BY ir_evil_rls(v) <-> '[1,0,0,0]'::vector(4) LIMIT 5) s;
SELECT 'expr_rls_evil_novec_2' AS test, count(*) AS rows_out
FROM (SELECT id FROM ir_sec_rls ORDER BY ir_evil_rls(v) <-> '[1,0,0,0]'::vector(4) LIMIT 5) s;

-- (e) ir_alice on non-RLS + non-leakproof without .vectors (non-owner): 0 candidate leaks + approx WARNING
SELECT 'expr_norls_evil_nonowner_novec' AS test, count(*) AS rows_out
FROM (SELECT id FROM ir_sec_norls ORDER BY ir_evil_norls(v) <-> '[1,0,0,0]'::vector(4) LIMIT 5) s;

-- (f) ir_alice on RLS + LEAKPROOF without .vectors: heap-rerank WARNING (allowed!) + 0 strict inversions
SET cuvs.k = 80;
WITH q AS (SELECT v AS qv FROM ir_sec_lp WHERE id = 2),
r AS (
    SELECT row_number() OVER () AS ord, t.owner, (ir_lp_vec(t.v) <=> q.qv) AS d
    FROM q CROSS JOIN LATERAL (SELECT owner, v FROM ir_sec_lp ORDER BY ir_lp_vec(v) <=> q.qv LIMIT 25) t
), c AS (SELECT owner, d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'expr_rls_lp_novec' AS test, count(*) AS rows_out,
       bool_and(owner = 'ir_alice') AS all_owned,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
RESET ROLE;

-- (g) Owner ir_mallory on non-RLS without .vectors: allowed (heap-rerank WARNING).
SET ROLE ir_mallory;
SET cuvs.k = 20;
SELECT 'expr_norls_evil_owner_novec' AS test, count(*) AS rows_out
FROM (SELECT id FROM ir_sec_norls ORDER BY ir_evil_norls(v) <-> '[1,0,0,0]'::vector(4) LIMIT 5) s;
RESET ROLE;

-- 7d. Cross-table same-TID .vectors/.vcrc swap rejected via .ivfpq content tag:
--     status reports avail=f, header_mismatch, and heap rerank keeps 0 strict inversions.
--     Files are replaced by copy and rename (see 5b), not overwritten in place.
CREATE TABLE ir_swap_a (id int, v vector(4));
CREATE TABLE ir_swap_b (id int, v vector(4));
INSERT INTO ir_swap_a SELECT g, format('[%s,%s,0,0]', g * 0.1, (g % 7) * 0.2)::vector(4) FROM generate_series(1, 200) g;
INSERT INTO ir_swap_b SELECT g, format('[%s,%s,0,0]', (201 - g) * 0.1, ((201 - g) % 7) * 0.2)::vector(4) FROM generate_series(1, 200) g;
CREATE INDEX ir_swap_a_idx ON ir_swap_a USING ivfpq (v vector_l2_ops) WITH (n_lists = 4);
CREATE INDEX ir_swap_b_idx ON ir_swap_b USING ivfpq (v vector_l2_ops) WITH (n_lists = 4);
DO $$
DECLARE
    dir text := current_setting('cuvs.index_dir');
    db  oid  := (SELECT oid FROM pg_database WHERE datname = current_database());
    oa  oid  := 'ir_swap_a_idx'::regclass::oid;
    ob  oid  := 'ir_swap_b_idx'::regclass::oid;
BEGIN
    EXECUTE format('COPY (SELECT 1) TO PROGRAM %L',
        format('cat >/dev/null; cp %s/%s_%s.vectors %s/%s_%s.vectors.mut && chmod 0666 %s/%s_%s.vectors.mut && mv -f %s/%s_%s.vectors.mut %s/%s_%s.vectors && cp %s/%s_%s.vcrc %s/%s_%s.vcrc.mut && chmod 0666 %s/%s_%s.vcrc.mut && mv -f %s/%s_%s.vcrc.mut %s/%s_%s.vcrc',
               dir, db, ob, dir, db, oa, dir, db, oa, dir, db, oa, dir, db, oa,
               dir, db, ob, dir, db, oa, dir, db, oa, dir, db, oa, dir, db, oa));
END $$;
SET cuvs.k = 100;
WITH r AS (
    SELECT row_number() OVER () AS ord, v <-> '[0.5,0.2,0,0]'::vector(4) AS d
    FROM ir_swap_a ORDER BY v <-> '[0.5,0.2,0,0]'::vector(4) LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'same_tid_swap' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict
FROM c;
SELECT index_name, exact_rerank_available, exact_rerank_fallback_count, last_rerank_fallback_reason
FROM pg_cuvs_index_status()
WHERE index_oid = 'ir_swap_a_idx'::regclass;

DROP TABLE ir_swap_a, ir_swap_b;
DROP TABLE ir_sec_rls, ir_sec_norls, ir_sec_lp;
DROP FUNCTION ir_evil_rls(vector), ir_evil_norls(vector), ir_lp_vec(vector);
REVOKE CREATE ON SCHEMA public FROM ir_mallory;
DROP ROLE ir_mallory, ir_alice;
DROP TABLE ir_rls;
DROP ROLE ir_rls_user;
DROP TABLE ir_tie768, ir_tie768_n05, ir_ip1024, ir_ip768_pos, ir_ip1024_half, ir_d1536;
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
