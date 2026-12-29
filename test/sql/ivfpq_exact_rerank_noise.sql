-- ivfpq_exact_rerank_noise.sql — SQL regression against CUVS_TEST_HOOKS daemon
-- with CUVS_TEST_IVFPQ_APPROX_NOISE=1: exercises noisy PQ candidates on both
-- daemon .vectors rerank and missing-.vectors backend heap rerank across L2,
-- Cosine, and IP, plus leakproof vs non-leakproof expression indexes under RLS.

\set ON_ERROR_STOP on
SET client_min_messages = WARNING;

CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;

SET enable_seqscan = off;
SET cuvs.ivfpq_n_probes = 4;
SET cuvs.k = 100;

CREATE TABLE in_items (id int PRIMARY KEY, embedding vector(4));
INSERT INTO in_items
SELECT g, format('[%s,%s,%s,%s]',
    (g * 0.11)::numeric(12,6),
    sin(g * 0.21)::numeric(12,6),
    cos(g * 0.31)::numeric(12,6),
    ((g % 11) * 0.15)::numeric(12,6))::vector(4)
FROM generate_series(1, 200) g;

CREATE INDEX in_l2  ON in_items USING ivfpq (embedding vector_l2_ops)     WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
CREATE INDEX in_cos ON in_items USING ivfpq (embedding vector_cosine_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
CREATE INDEX in_ip  ON in_items USING ivfpq (embedding vector_ip_ops)     WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
ANALYZE in_items;

-- 1. With noisy PQ candidates + rerank=off: > 0 inversions confirm noise hook is active
SET cuvs.ivfpq_exact_rerank = off;
WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <-> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM in_items ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'noise_off_l2' AS test, (count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d - 1e-5)) > 0 AS has_inversions FROM c;
RESET cuvs.ivfpq_exact_rerank;

-- 2. With noisy PQ candidates + .vectors present + rerank=on: 0 inversions across L2, Cosine, IP
WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <-> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM in_items ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'noise_vec_l2' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict FROM c;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <=> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM in_items ORDER BY embedding <=> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'noise_vec_cos' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict FROM c;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <#> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM in_items ORDER BY embedding <#> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'noise_vec_ip' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict FROM c;

-- 3. Remove .vectors/.vcrc from all 3 indexes: backend HEAP_RERANK fixes noisy PQ order to 0 inversions
DO $$
DECLARE
    dir text := current_setting('cuvs.index_dir');
    db  oid  := (SELECT oid FROM pg_database WHERE datname = current_database());
    r   record;
BEGIN
    FOR r IN SELECT oid FROM pg_class WHERE relname IN ('in_l2', 'in_cos', 'in_ip') LOOP
        EXECUTE format('COPY (SELECT 1) TO PROGRAM %L',
            format('cat >/dev/null; rm -f %s/%s_%s.vectors %s/%s_%s.vcrc', dir, db, r.oid, dir, db, r.oid));
    END LOOP;
END $$;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <-> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM in_items ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'noise_heap_l2' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict FROM c;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <=> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM in_items ORDER BY embedding <=> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'noise_heap_cos' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict FROM c;

WITH r AS (
    SELECT row_number() OVER () AS ord, embedding <#> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM in_items ORDER BY embedding <#> '[0.5,0.3,0.1,0.7]'::vector LIMIT 100
), c AS (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'noise_heap_ip' AS test, count(*) AS rows_out,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict FROM c;

-- 4. Leakproof expression under RLS without .vectors: noisy PQ candidates still heap-reranked to 0 inversions
CREATE ROLE in_alice LOGIN;
CREATE FUNCTION in_lp(v vector) RETURNS vector LANGUAGE sql IMMUTABLE STRICT LEAKPROOF AS 'SELECT $1';
CREATE TABLE in_rls (id int PRIMARY KEY, owner text, v vector(4));
INSERT INTO in_rls
SELECT g, CASE WHEN g % 2 = 0 THEN 'in_alice' ELSE 'other' END,
       format('[%s,%s,%s,%s]',
           (g * 0.11)::numeric(12,6), sin(g * 0.21)::numeric(12,6),
           cos(g * 0.31)::numeric(12,6), ((g % 11) * 0.15)::numeric(12,6))::vector(4)
FROM generate_series(1, 200) g;
ALTER TABLE in_rls ENABLE ROW LEVEL SECURITY;
CREATE POLICY in_rls_pol ON in_rls FOR SELECT USING (owner = current_user);
GRANT SELECT ON in_rls TO in_alice;
CREATE INDEX in_rls_lp_idx ON in_rls USING ivfpq ((in_lp(v)) vector_l2_ops) WITH (n_lists = 4);
DO $$
DECLARE
    dir text := current_setting('cuvs.index_dir');
    db  oid  := (SELECT oid FROM pg_database WHERE datname = current_database());
    idx oid  := 'in_rls_lp_idx'::regclass::oid;
BEGIN
    EXECUTE format('COPY (SELECT 1) TO PROGRAM %L',
        format('cat >/dev/null; rm -f %s/%s_%s.vectors %s/%s_%s.vcrc', dir, db, idx, dir, db, idx));
END $$;

SET ROLE in_alice;
WITH r AS (
    SELECT row_number() OVER () AS ord, owner, in_lp(v) <-> '[0.5,0.3,0.1,0.7]'::vector AS d
    FROM in_rls ORDER BY in_lp(v) <-> '[0.5,0.3,0.1,0.7]'::vector LIMIT 40
), c AS (SELECT owner, d, lag(d) OVER (ORDER BY ord) AS prev_d FROM r)
SELECT 'noise_heap_rls_lp' AS test, count(*) AS rows_out,
       bool_and(owner = 'in_alice') AS all_owned,
       count(*) FILTER (WHERE prev_d IS NOT NULL AND d < prev_d) AS inv_strict FROM c;
RESET ROLE;

DROP TABLE in_rls, in_items;
DROP FUNCTION in_lp(vector);
DROP ROLE in_alice;
