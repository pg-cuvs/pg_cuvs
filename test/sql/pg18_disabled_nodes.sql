-- pg18_disabled_nodes.sql: explicitly assert PG 18+ Path.disabled_nodes
-- ("Disabled: true" EXPLAIN marker) where pg_cuvs rejects its own index path,
-- while remaining version-neutral across PostgreSQL 16-19.
--
-- The five legacy EXPLAIN golden tests strip "Disabled: true" for single-file
-- PG 16-19 output compatibility. This test verifies directly that:
--   1. When enable_seqscan = off and pg_cuvs rejects an index path via
--      cuvs_pg_disable_index_path() (disabled_nodes += 2), the planner rejects
--      the index and chooses Seq Scan (disabled_nodes = 1), emitting
--      "Disabled: true" on PG 18+.
--   2. When enable_seqscan = off and enable_sort = off (Sort + Seq Scan
--      disabled_nodes = 2), the rejected index still loses and PG 18+ emits
--      two "Disabled: true" markers (on Sort and Seq Scan).
--   3. Negative control: when enable_cuvs = on and the query matches the AM,
--      the index path is selected (disabled_nodes = 0) with NO "Disabled: true".

\set ON_ERROR_STOP on
SET client_min_messages = warning;

CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;

SET max_parallel_workers_per_gather = 0;
SET cuvs.enable_phys_cost = off;

-- Assert plan rejection/acceptance and exact PG 18+ "Disabled: true" count.
CREATE FUNCTION pg_temp._dn_check(
    q              text,
    idx_name       text,
    expect_reject  boolean,
    want_disabled  int
) RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
    line           text;
    saw_index      boolean := false;
    saw_seq        boolean := false;
    disabled_count int     := 0;
    is_pg18        boolean := current_setting('server_version_num')::int >= 180000;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
        IF position(idx_name IN line) > 0 THEN
            saw_index := true;
        END IF;
        IF position('Seq Scan' IN line) > 0 THEN
            saw_seq := true;
        END IF;
        IF line ~ '^\s*Disabled: true$' THEN
            disabled_count := disabled_count + 1;
        END IF;
    END LOOP;

    IF expect_reject THEN
        IF saw_index THEN
            RAISE EXCEPTION 'expected % to be rejected, but plan used it for: %', idx_name, q;
        END IF;
        IF NOT saw_seq THEN
            RAISE EXCEPTION 'expected Seq Scan fallback when % rejected for: %', idx_name, q;
        END IF;
    ELSE
        IF NOT saw_index THEN
            RAISE EXCEPTION 'expected % to be chosen for: %', idx_name, q;
        END IF;
    END IF;

    IF is_pg18 AND disabled_count <> want_disabled THEN
        RAISE EXCEPTION 'PG 18+ expected % Disabled: true line(s) for %, got % (query: %)',
            want_disabled, idx_name, disabled_count, q;
    END IF;
    RETURN true;
END $$;

CREATE TABLE dn_t (id int, v vector(4));
CREATE INDEX dn_hnsw ON dn_t USING pg_cuvs_hnsw (v vector_l2_ops);
INSERT INTO dn_t
SELECT g, ARRAY[g, g % 7, g % 3, 0]::real[]::vector
FROM generate_series(1, 200) g;
CREATE INDEX dn_cagra ON dn_t USING cagra (v vector_l2_ops);
CREATE INDEX dn_ivfpq ON dn_t USING ivfpq (v vector_l2_ops)
    WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
CREATE INDEX dn_flat  ON dn_t USING flat  (v vector_l2_ops);
ANALYZE dn_t;

-- ----------------------------------------------------------------------
-- 1. cagra: accepted (0 Disabled) vs rejected (enable_cuvs=off, no ORDER BY,
--    2-key ORDER BY, and enable_sort=off tie with 2 Disabled markers)
-- ----------------------------------------------------------------------
BEGIN;
DROP INDEX dn_ivfpq, dn_flat, dn_hnsw;

-- Negative control: with enable_seqscan = on and valid query shape, cagra is
-- chosen (CuvsShortFill fallback Seq Scan is not disabled either -> 0 Disabled).
SET LOCAL enable_seqscan = on;
SET LOCAL cpu_operator_cost = 5;
SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t ORDER BY v <-> ''[1,1,1,0]''::vector(4) LIMIT 5',
    'dn_cagra', false, 0
) AS cagra_accepted_no_disabled;
RESET cpu_operator_cost;

SET LOCAL enable_seqscan = off;

SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t WHERE v IS NOT NULL',
    'dn_cagra', true, 1
) AS cagra_no_orderby_disabled;

SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t ORDER BY v <-> ''[1,1,1,0]''::vector(4), v <-> ''[2,0,0,0]''::vector(4) LIMIT 5',
    'dn_cagra', true, 1
) AS cagra_2key_disabled;

SET LOCAL enable_cuvs = off;
SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t ORDER BY v <-> ''[1,1,1,0]''::vector(4) LIMIT 5',
    'dn_cagra', true, 1
) AS cagra_guc_off_disabled;

SET LOCAL enable_sort = off;
SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t ORDER BY v <-> ''[1,1,1,0]''::vector(4) LIMIT 5',
    'dn_cagra', true, 2
) AS cagra_guc_off_sort_off_disabled2;
ROLLBACK;

-- ----------------------------------------------------------------------
-- 2. ivfpq: accepted vs rejected (enable_cuvs=off, no ORDER BY)
-- ----------------------------------------------------------------------
BEGIN;
DROP INDEX dn_cagra, dn_flat, dn_hnsw;
SET LOCAL enable_seqscan = off;

SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t ORDER BY v <-> ''[1,1,1,0]''::vector(4) LIMIT 5',
    'dn_ivfpq', false, 0
) AS ivfpq_accepted_no_disabled;

SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t WHERE v IS NOT NULL',
    'dn_ivfpq', true, 1
) AS ivfpq_no_orderby_disabled;

SET LOCAL enable_cuvs = off;
SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t ORDER BY v <-> ''[1,1,1,0]''::vector(4) LIMIT 5',
    'dn_ivfpq', true, 1
) AS ivfpq_guc_off_disabled;
ROLLBACK;

-- ----------------------------------------------------------------------
-- 3. flat: accepted vs rejected (enable_cuvs=off, no ORDER BY, 2-key ORDER BY)
-- ----------------------------------------------------------------------
BEGIN;
DROP INDEX dn_cagra, dn_ivfpq, dn_hnsw;
SET LOCAL enable_seqscan = off;

SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t ORDER BY v <-> ''[1,1,1,0]''::vector(4) LIMIT 5',
    'dn_flat', false, 0
) AS flat_accepted_no_disabled;

SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t WHERE v IS NOT NULL',
    'dn_flat', true, 1
) AS flat_no_orderby_disabled;

SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t ORDER BY v <-> ''[1,1,1,0]''::vector(4), v <-> ''[2,0,0,0]''::vector(4) LIMIT 5',
    'dn_flat', true, 1
) AS flat_2key_disabled;

SET LOCAL enable_cuvs = off;
SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t ORDER BY v <-> ''[1,1,1,0]''::vector(4) LIMIT 5',
    'dn_flat', true, 1
) AS flat_guc_off_disabled;
ROLLBACK;

-- ----------------------------------------------------------------------
-- 4. pg_cuvs_hnsw: accepted vs rejected (no ORDER BY via pgvector disabled_nodes)
-- ----------------------------------------------------------------------
BEGIN;
DROP INDEX dn_cagra, dn_ivfpq, dn_flat;
SET LOCAL enable_seqscan = off;

SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t ORDER BY v <-> ''[1,1,1,0]''::vector(4) LIMIT 5',
    'dn_hnsw', false, 0
) AS phnsw_accepted_no_disabled;

SELECT pg_temp._dn_check(
    'SELECT id FROM dn_t WHERE v IS NOT NULL',
    'dn_hnsw', true, 1
) AS phnsw_no_orderby_disabled;
ROLLBACK;

DROP TABLE dn_t;
