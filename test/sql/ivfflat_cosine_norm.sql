-- ivfflat_cosine_norm.sql: regression coverage for pg_cuvs_build_ivfflat cosine
-- normalization and zero-norm row exclusion (vector_cosine_ops & halfvec_cosine_ops).
-- Covers:
--   1. Rows with widely differing L2 norms (tiny-norm true nearest vs huge-norm
--      45-degree distractor vs denormal-scale subnormal norm < 2.9e-39 vs
--      obtuse vector): index scan order matches exact cosine order and native
--      pgvector ivfflat without float32 reciprocal overflow.
--   2. Zero-norm rows ([0,0,0,0]): excluded from exported cosine indexes
--      (matching native pgvector ivfbuild.c / ivfutils.c), not ranked ahead of
--      obtuse vectors.
--   3. Post-build pgvector INSERT of tiny-norm and zero-norm rows keeps exact
--      order and native pgvector parity.

SET client_min_messages = warning;

CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;

CREATE FUNCTION _ivf_cos_uses_index(q text, idx_name text) RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
    line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
        IF line LIKE '%Index Scan using ' || idx_name || '%' THEN
            RETURN true;
        END IF;
    END LOOP;
    RETURN false;
END $$;

-- ----------------------------------------------------------------------
-- 1. vector_cosine_ops: differing L2 norms + zero-norm + NULL
-- ----------------------------------------------------------------------
CREATE TABLE ivf_cn_vec (id int primary key, v vector(4));
INSERT INTO ivf_cn_vec VALUES
    (1, '[0.01, 0.001, 0, 0]'),
    (2, '[0.5, 0.1, 0, 0]'),
    (3, '[100, 100, 0, 0]'),
    (4, '[-1, 0, 0, 0]'),
    (5, '[0, 0, 0, 0]'),
    (6, NULL),
    (7, '[1e-40, 2e-40, 0, 0]');

CREATE TABLE ivf_cn_vec_nat (id int primary key, v vector(4));
INSERT INTO ivf_cn_vec_nat SELECT * FROM ivf_cn_vec;

SELECT pg_cuvs_build_ivfflat('ivf_cn_vec'::regclass, 'v', 'ivf_cn_vec_idx', 2, 'vector_cosine_ops') IS NOT NULL AS built_vec;
CREATE INDEX ivf_cn_vec_nat_idx ON ivf_cn_vec_nat USING ivfflat (v vector_cosine_ops) WITH (lists = 2);

SET enable_seqscan = off;
SET ivfflat.probes = 2;

SELECT _ivf_cos_uses_index(
    'SELECT id FROM ivf_cn_vec ORDER BY v <=> ''[1,0,0,0]''::vector(4) LIMIT 10',
    'ivf_cn_vec_idx'
) AS vec_uses_idx,
_ivf_cos_uses_index(
    'SELECT id FROM ivf_cn_vec_nat ORDER BY v <=> ''[1,0,0,0]''::vector(4) LIMIT 10',
    'ivf_cn_vec_nat_idx'
) AS vec_nat_uses_idx;

WITH exp AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_cn_vec ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10
    ) s
), nat AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_cn_vec_nat ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10
    ) s
), exact_nz AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_cn_vec
        WHERE v IS NOT NULL AND v <> '[0,0,0,0]'::vector(4)
        ORDER BY (l2_normalize(v) <=> '[1,0,0,0]'::vector(4)) + 0.0 LIMIT 10
    ) s
)
SELECT exp.ids AS exported_ids,
       exp.ids = exact_nz.ids AS vec_order_exact,
       exp.ids = nat.ids AS vec_matches_native,
       array_position(exp.ids, 7) = 4 AS vec_denormal_rank_ok,
       NOT (5 = ANY(exp.ids)) AS vec_zero_excluded
FROM exp, nat, exact_nz;

-- Post-build INSERT via pgvector: tiny-norm exact match + another zero-norm row
INSERT INTO ivf_cn_vec VALUES (100, '[0.05, 0, 0, 0]'), (101, '[0, 0, 0, 0]');
INSERT INTO ivf_cn_vec_nat VALUES (100, '[0.05, 0, 0, 0]'), (101, '[0, 0, 0, 0]');

WITH exp AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_cn_vec ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10
    ) s
), nat AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_cn_vec_nat ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10
    ) s
)
SELECT exp.ids AS exported_after_insert,
       exp.ids = nat.ids AS vec_insert_matches_native,
       NOT (5 = ANY(exp.ids) OR 101 = ANY(exp.ids)) AS vec_zeros_excluded
FROM exp, nat;

-- ----------------------------------------------------------------------
-- 2. halfvec_cosine_ops: differing L2 norms + zero-norm + NULL
-- ----------------------------------------------------------------------
CREATE TABLE ivf_cn_hv (id int primary key, h halfvec(4));
INSERT INTO ivf_cn_hv VALUES
    (1, '[0.01, 0.001, 0, 0]'),
    (2, '[0.5, 0.1, 0, 0]'),
    (3, '[100, 100, 0, 0]'),
    (4, '[-1, 0, 0, 0]'),
    (5, '[0, 0, 0, 0]'),
    (6, NULL);

CREATE TABLE ivf_cn_hv_nat (id int primary key, h halfvec(4));
INSERT INTO ivf_cn_hv_nat SELECT * FROM ivf_cn_hv;

SELECT pg_cuvs_build_ivfflat('ivf_cn_hv'::regclass, 'h', 'ivf_cn_hv_idx', 2, 'halfvec_cosine_ops') IS NOT NULL AS built_hv;
CREATE INDEX ivf_cn_hv_nat_idx ON ivf_cn_hv_nat USING ivfflat (h halfvec_cosine_ops) WITH (lists = 2);

SELECT _ivf_cos_uses_index(
    'SELECT id FROM ivf_cn_hv ORDER BY h <=> ''[1,0,0,0]''::halfvec(4) LIMIT 10',
    'ivf_cn_hv_idx'
) AS hv_uses_idx,
_ivf_cos_uses_index(
    'SELECT id FROM ivf_cn_hv_nat ORDER BY h <=> ''[1,0,0,0]''::halfvec(4) LIMIT 10',
    'ivf_cn_hv_nat_idx'
) AS hv_nat_uses_idx;

WITH exp AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_cn_hv ORDER BY h <=> '[1,0,0,0]'::halfvec(4) LIMIT 10
    ) s
), nat AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_cn_hv_nat ORDER BY h <=> '[1,0,0,0]'::halfvec(4) LIMIT 10
    ) s
), exact_nz AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_cn_hv
        WHERE h IS NOT NULL AND h <> '[0,0,0,0]'::halfvec(4)
        ORDER BY (h <=> '[1,0,0,0]'::halfvec(4)) + 0.0 LIMIT 10
    ) s
)
SELECT exp.ids AS exported_hv_ids,
       exp.ids = exact_nz.ids AS hv_order_exact,
       exp.ids = nat.ids AS hv_matches_native,
       NOT (5 = ANY(exp.ids)) AS hv_zero_excluded
FROM exp, nat, exact_nz;

INSERT INTO ivf_cn_hv VALUES (100, '[0.05, 0, 0, 0]'), (101, '[0, 0, 0, 0]');
INSERT INTO ivf_cn_hv_nat VALUES (100, '[0.05, 0, 0, 0]'), (101, '[0, 0, 0, 0]');

WITH exp AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_cn_hv ORDER BY h <=> '[1,0,0,0]'::halfvec(4) LIMIT 10
    ) s
), nat AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_cn_hv_nat ORDER BY h <=> '[1,0,0,0]'::halfvec(4) LIMIT 10
    ) s
)
SELECT exp.ids AS exported_hv_after_insert,
       exp.ids = nat.ids AS hv_insert_matches_native,
       NOT (5 = ANY(exp.ids) OR 101 = ANY(exp.ids)) AS hv_zeros_excluded
FROM exp, nat;

-- Cleanup
RESET ivfflat.probes;
RESET enable_seqscan;
DROP TABLE ivf_cn_vec, ivf_cn_vec_nat, ivf_cn_hv, ivf_cn_hv_nat;
DROP FUNCTION _ivf_cos_uses_index(text, text);
