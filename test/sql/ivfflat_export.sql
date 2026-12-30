-- ivfflat_export.sql: D-07a (WBS 2.1) — GPU IVF-Flat -> real pgvector ivfflat index
-- Covers:
--   Axis 1 (Conversion): vector (l2/ip/cosine), halfvec (l2/ip/cosine),
--           bit column + binary_quantize expression, empty table, NULL rows,
--           refusal guards (unsupported opclass, type mismatch, invalid lists,
--           non-owner).
--   Axis 2 (Format-specific search): EXPLAIN shows Index Scan using ivfflat;
--           probes = lists matches sequential-scan exact oracle on all formats.
--   Axis 4 (Single-session pgvector DML): INSERT / UPDATE / DELETE + VACUUM
--           immediately visible through the converted ivfflat index.

SET client_min_messages = warning;

CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;

-- Helper: assert Index Scan is used on the named index.
CREATE FUNCTION _ivf_uses_index(q text, idx_name text) RETURNS boolean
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
-- 1. vector (l2, ip, cosine) + NULL handling
-- ----------------------------------------------------------------------
CREATE TABLE ivf_vec (id int primary key, v vector(4));
INSERT INTO ivf_vec
SELECT g,
       ARRAY[
           ((g * 37) % 101)::real / 100.0 + 0.05,
           ((g * 53) % 97)::real  / 100.0 + 0.05,
           ((g * 71) % 89)::real  / 100.0 + 0.05,
           ((g * 83) % 83)::real  / 100.0 + 0.05
       ]::vector(4)
FROM generate_series(1, 60) g;
INSERT INTO ivf_vec VALUES (999, NULL);

SELECT pg_cuvs_build_ivfflat('ivf_vec'::regclass, 'v', 'ivf_vec_l2', 4, 'vector_l2_ops') IS NOT NULL AS built_l2;
SELECT pg_cuvs_build_ivfflat('ivf_vec'::regclass, 'v', 'ivf_vec_ip', 4, 'vector_ip_ops') IS NOT NULL AS built_ip;
SELECT pg_cuvs_build_ivfflat('ivf_vec'::regclass, 'v', 'ivf_vec_cos', 4, 'vector_cosine_ops') IS NOT NULL AS built_cos;

-- Catalog contract: real pgvector ivfflat AM with reloptions lists=4
SELECT c.relname, a.amname, c.reloptions
FROM pg_class c
JOIN pg_am a ON a.oid = c.relam
WHERE c.relname IN ('ivf_vec_l2', 'ivf_vec_ip', 'ivf_vec_cos')
ORDER BY c.relname;

SET enable_seqscan = off;
SET ivfflat.probes = 4;

SELECT _ivf_uses_index(
    'SELECT id FROM ivf_vec ORDER BY v <-> ''[0.2,0.4,0.6,0.8]'' LIMIT 5',
    'ivf_vec_l2'
) AS uses_l2,
_ivf_uses_index(
    'SELECT id FROM ivf_vec ORDER BY v <#> ''[0.2,0.4,0.6,0.8]'' LIMIT 5',
    'ivf_vec_ip'
) AS uses_ip,
_ivf_uses_index(
    'SELECT id FROM ivf_vec ORDER BY v <=> ''[0.2,0.4,0.6,0.8]'' LIMIT 5',
    'ivf_vec_cos'
) AS uses_cos;

-- Exact-oracle parity (probes = lists = 4) for vector l2 / ip / cosine
WITH idx AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_vec WHERE v IS NOT NULL
        ORDER BY v <-> '[0.2,0.4,0.6,0.8]'::vector(4), id LIMIT 5
    ) s
), exact AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_vec WHERE v IS NOT NULL
        ORDER BY (v <-> '[0.2,0.4,0.6,0.8]'::vector(4)) + 0.0, id LIMIT 5
    ) s
)
SELECT idx.ids = exact.ids AS vec_l2_match FROM idx, exact;

WITH idx AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_vec WHERE v IS NOT NULL
        ORDER BY v <#> '[0.2,0.4,0.6,0.8]'::vector(4), id LIMIT 5
    ) s
), exact AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_vec WHERE v IS NOT NULL
        ORDER BY (v <#> '[0.2,0.4,0.6,0.8]'::vector(4)) + 0.0, id LIMIT 5
    ) s
)
SELECT idx.ids = exact.ids AS vec_ip_match FROM idx, exact;

WITH idx AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_vec WHERE v IS NOT NULL
        ORDER BY v <=> '[0.2,0.4,0.6,0.8]'::vector(4), id LIMIT 5
    ) s
), exact AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_vec WHERE v IS NOT NULL
        ORDER BY (v <=> '[0.2,0.4,0.6,0.8]'::vector(4)) + 0.0, id LIMIT 5
    ) s
)
SELECT idx.ids = exact.ids AS vec_cos_match FROM idx, exact;

-- ----------------------------------------------------------------------
-- 2. halfvec (l2, ip, cosine)
-- ----------------------------------------------------------------------
CREATE TABLE ivf_hv (id int primary key, h halfvec(4));
INSERT INTO ivf_hv
SELECT id, v::halfvec(4) FROM ivf_vec WHERE v IS NOT NULL;

SELECT pg_cuvs_build_ivfflat('ivf_hv'::regclass, 'h', 'ivf_hv_l2', 4, 'halfvec_l2_ops') IS NOT NULL AS built_hv_l2;
SELECT pg_cuvs_build_ivfflat('ivf_hv'::regclass, 'h', 'ivf_hv_ip', 4, 'halfvec_ip_ops') IS NOT NULL AS built_hv_ip;
SELECT pg_cuvs_build_ivfflat('ivf_hv'::regclass, 'h', 'ivf_hv_cos', 4, 'halfvec_cosine_ops') IS NOT NULL AS built_hv_cos;

SELECT _ivf_uses_index(
    'SELECT id FROM ivf_hv ORDER BY h <-> ''[0.2,0.4,0.6,0.8]''::halfvec(4) LIMIT 5',
    'ivf_hv_l2'
) AS uses_hv_l2;

WITH idx AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_hv ORDER BY h <-> '[0.2,0.4,0.6,0.8]'::halfvec(4), id LIMIT 5
    ) s
), exact AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_hv ORDER BY (h <-> '[0.2,0.4,0.6,0.8]'::halfvec(4)) + 0.0, id LIMIT 5
    ) s
)
SELECT idx.ids = exact.ids AS hv_l2_match FROM idx, exact;

WITH idx AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_hv ORDER BY h <#> '[0.2,0.4,0.6,0.8]'::halfvec(4), id LIMIT 5
    ) s
), exact AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_hv ORDER BY (h <#> '[0.2,0.4,0.6,0.8]'::halfvec(4)) + 0.0, id LIMIT 5
    ) s
)
SELECT idx.ids = exact.ids AS hv_ip_match FROM idx, exact;

WITH idx AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_hv ORDER BY h <=> '[0.2,0.4,0.6,0.8]'::halfvec(4), id LIMIT 5
    ) s
), exact AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_hv ORDER BY (h <=> '[0.2,0.4,0.6,0.8]'::halfvec(4)) + 0.0, id LIMIT 5
    ) s
)
SELECT idx.ids = exact.ids AS hv_cos_match FROM idx, exact;

-- ----------------------------------------------------------------------
-- 3. bit column + binary_quantize expression index (bit_hamming_ops)
-- ----------------------------------------------------------------------
CREATE TABLE ivf_bit (id int primary key, b bit(8), v vector(8));
INSERT INTO ivf_bit
SELECT g,
       ((g * 19 + 7) % 256)::bit(8),
       ARRAY[
           CASE WHEN ((g * 19 + 7) & 128) <> 0 THEN  1.0 ELSE -1.0 END,
           CASE WHEN ((g * 19 + 7) &  64) <> 0 THEN  1.0 ELSE -1.0 END,
           CASE WHEN ((g * 19 + 7) &  32) <> 0 THEN  1.0 ELSE -1.0 END,
           CASE WHEN ((g * 19 + 7) &  16) <> 0 THEN  1.0 ELSE -1.0 END,
           CASE WHEN ((g * 19 + 7) &   8) <> 0 THEN  1.0 ELSE -1.0 END,
           CASE WHEN ((g * 19 + 7) &   4) <> 0 THEN  1.0 ELSE -1.0 END,
           CASE WHEN ((g * 19 + 7) &   2) <> 0 THEN  1.0 ELSE -1.0 END,
           CASE WHEN ((g * 19 + 7) &   1) <> 0 THEN  1.0 ELSE -1.0 END
       ]::vector(8)
FROM generate_series(1, 60) g;

SELECT pg_cuvs_build_ivfflat('ivf_bit'::regclass, 'b', 'ivf_bit_col', 4, 'bit_hamming_ops') IS NOT NULL AS built_bit_col;
SELECT pg_cuvs_build_ivfflat('ivf_bit'::regclass, 'binary_quantize(v)::bit(8)', 'ivf_bit_expr', 4, 'bit_hamming_ops') IS NOT NULL AS built_bit_expr;

SELECT _ivf_uses_index(
    'SELECT id FROM ivf_bit ORDER BY b <~> B''10101010'' LIMIT 5',
    'ivf_bit_col'
) AS uses_bit_col,
_ivf_uses_index(
    'SELECT id FROM ivf_bit ORDER BY binary_quantize(v)::bit(8) <~> B''10101010'' LIMIT 5',
    'ivf_bit_expr'
) AS uses_bit_expr;

WITH idx AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_bit ORDER BY b <~> B'10101010', id LIMIT 5
    ) s
), exact AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_bit ORDER BY (b <~> B'10101010') + 0, id LIMIT 5
    ) s
)
SELECT idx.ids = exact.ids AS bit_col_match FROM idx, exact;

WITH idx AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_bit ORDER BY binary_quantize(v)::bit(8) <~> B'10101010', id LIMIT 5
    ) s
), exact AS (
    SELECT array_agg(id) AS ids FROM (
        SELECT id FROM ivf_bit ORDER BY (binary_quantize(v)::bit(8) <~> B'10101010') + 0, id LIMIT 5
    ) s
)
SELECT idx.ids = exact.ids AS bit_expr_match FROM idx, exact;

-- ----------------------------------------------------------------------
-- 4. Empty table conversion + post-build INSERT
-- ----------------------------------------------------------------------
CREATE TABLE ivf_empty (id int primary key, v vector(4));
SELECT pg_cuvs_build_ivfflat('ivf_empty'::regclass, 'v', 'ivf_empty_idx', 4, 'vector_l2_ops') IS NOT NULL AS built_empty;
INSERT INTO ivf_empty VALUES (1, '[1,0,0,0]'), (2, '[0,1,0,0]');
SELECT id FROM ivf_empty ORDER BY v <-> '[1,0,0,0]'::vector(4) LIMIT 1;

-- ----------------------------------------------------------------------
-- 5. Single-session pgvector DML (INSERT / UPDATE / DELETE + VACUUM)
-- ----------------------------------------------------------------------
INSERT INTO ivf_vec VALUES (1001, '[0.2,0.4,0.6,0.8]');
SELECT id AS after_insert_top1 FROM ivf_vec ORDER BY v <-> '[0.2,0.4,0.6,0.8]'::vector(4) LIMIT 1;

UPDATE ivf_vec SET v = '[9.0,9.0,9.0,9.0]' WHERE id = 1001;
SELECT count(*) AS updated_still_in_top5 FROM (
    SELECT id FROM ivf_vec ORDER BY v <-> '[0.2,0.4,0.6,0.8]'::vector(4) LIMIT 5
) s WHERE id = 1001;

DELETE FROM ivf_vec WHERE id = 1001;
VACUUM ivf_vec;
SELECT count(*) AS deleted_visible FROM (
    SELECT id FROM ivf_vec ORDER BY v <-> '[9.0,9.0,9.0,9.0]'::vector(4) LIMIT 5
) s WHERE id = 1001;

-- ----------------------------------------------------------------------
-- 6. Refusal guards (unsupported opclass, type mismatch, invalid lists, non-owner)
-- ----------------------------------------------------------------------
\set ON_ERROR_STOP off
SELECT pg_cuvs_build_ivfflat('ivf_vec'::regclass, 'v', 'ivf_bad_l1', 4, 'vector_l1_ops');
SELECT pg_cuvs_build_ivfflat('ivf_bit'::regclass, 'b', 'ivf_bad_jaccard', 4, 'bit_jaccard_ops');
SELECT pg_cuvs_build_ivfflat('ivf_vec'::regclass, 'v', 'ivf_bad_type', 4, 'halfvec_l2_ops');
SELECT pg_cuvs_build_ivfflat('ivf_vec'::regclass, 'v', 'ivf_bad_lists', 0, 'vector_l2_ops');
\set ON_ERROR_STOP on

-- Ensure failed builds left no catalog entries behind
SELECT count(*) AS leftover_bad_indexes
FROM pg_class
WHERE relname IN ('ivf_bad_l1', 'ivf_bad_jaccard', 'ivf_bad_type', 'ivf_bad_lists');

-- Expression constraints (CREATE INDEX parity: immutability incl. default args, no subquery/agg/syscol/clause injection)
CREATE FUNCTION _ivf_volatile_bit(v vector) RETURNS bit(8)
LANGUAGE plpgsql VOLATILE AS $$ BEGIN RETURN binary_quantize(v)::bit(8); END $$;
CREATE FUNCTION _ivf_stable_bit(v vector) RETURNS bit(8)
LANGUAGE plpgsql STABLE AS $$ BEGIN RETURN binary_quantize(v)::bit(8); END $$;
CREATE FUNCTION _ivf_default_volatile_bit(v vector, r float8 DEFAULT random()) RETURNS bit(8)
LANGUAGE plpgsql IMMUTABLE AS $$ BEGIN RETURN binary_quantize(v)::bit(8); END $$;

\set ON_ERROR_STOP off
-- Independent parity check against PostgreSQL CREATE INDEX
-- (Return SQLERRM so PG 19's added error-cursor position stays version-neutral.)
CREATE FUNCTION pg_temp._ivf_ddl_err(ddl text) RETURNS text
LANGUAGE plpgsql AS $$
BEGIN
    EXECUTE ddl;
    RETURN 'OK';
EXCEPTION WHEN OTHERS THEN
    RETURN SQLERRM;
END $$;
SELECT pg_temp._ivf_ddl_err(
    'CREATE INDEX ivf_pg_bad_vol ON ivf_bit USING ivfflat ((_ivf_volatile_bit(v)) bit_hamming_ops) WITH (lists = 4)'
) AS pg_create_index_error;
SELECT pg_cuvs_build_ivfflat('ivf_bit'::regclass, '_ivf_volatile_bit(v)', 'ivf_bad_vol', 4, 'bit_hamming_ops');
SELECT pg_cuvs_build_ivfflat('ivf_bit'::regclass, '_ivf_stable_bit(v)', 'ivf_bad_stb', 4, 'bit_hamming_ops');
SELECT pg_cuvs_build_ivfflat('ivf_bit'::regclass, '_ivf_default_volatile_bit(v)', 'ivf_bad_defvol', 4, 'bit_hamming_ops');
SELECT pg_cuvs_build_ivfflat('ivf_bit'::regclass, '(SELECT b FROM ivf_bit LIMIT 1)', 'ivf_bad_subq', 4, 'bit_hamming_ops');
SELECT pg_cuvs_build_ivfflat('ivf_bit'::regclass, 'max(b::text)::bit(8)', 'ivf_bad_agg', 4, 'bit_hamming_ops');
SELECT pg_cuvs_build_ivfflat('ivf_bit'::regclass, 'lpad(ctid::text, 8, ''0'')::bit(8)', 'ivf_bad_sys', 4, 'bit_hamming_ops');
SELECT pg_cuvs_build_ivfflat('ivf_bit'::regclass, 'ctid', 'ivf_bad_plain_sys', 4, 'bit_hamming_ops');
SELECT pg_cuvs_build_ivfflat('ivf_bit'::regclass, 'b) FROM ivf_bit WHERE true --', 'ivf_bad_inj', 4, 'bit_hamming_ops');
\set ON_ERROR_STOP on

SELECT count(*) AS leftover_bad_expr_indexes
FROM pg_class
WHERE relname IN ('ivf_bad_vol', 'ivf_bad_stb', 'ivf_bad_defvol', 'ivf_bad_subq', 'ivf_bad_agg', 'ivf_bad_sys', 'ivf_bad_plain_sys', 'ivf_bad_inj');

DROP FUNCTION _ivf_volatile_bit(vector), _ivf_stable_bit(vector), _ivf_default_volatile_bit(vector, float8);

-- Non-owner refusal
CREATE ROLE ivf_non_owner_role;
GRANT USAGE ON SCHEMA public TO ivf_non_owner_role;
GRANT SELECT ON ivf_vec TO ivf_non_owner_role;
SET ROLE ivf_non_owner_role;
\set ON_ERROR_STOP off
SELECT pg_cuvs_build_ivfflat('ivf_vec'::regclass, 'v', 'ivf_non_owner_idx', 4, 'vector_l2_ops');
\set ON_ERROR_STOP on
RESET ROLE;
REVOKE ALL ON ivf_vec FROM ivf_non_owner_role;
REVOKE USAGE ON SCHEMA public FROM ivf_non_owner_role;
DROP ROLE ivf_non_owner_role;

-- Cleanup
DROP TABLE ivf_vec, ivf_hv, ivf_bit, ivf_empty;
DROP FUNCTION _ivf_uses_index(text, text);
