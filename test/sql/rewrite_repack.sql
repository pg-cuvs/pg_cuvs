-- rewrite_repack.sql: verify table rewrite operations (VACUUM FULL and CLUSTER
-- on PG 16-19; REPACK and REPACK USING INDEX on PG 19+) across every pg_cuvs
-- access method (cagra page-format & legacy, ivfpq, flat, pg_cuvs_hnsw).
--
-- Checks both:
--   1. Populated tables (with leading rows deleted so the rewrite physically
--      relocates surviving TIDs): rebuilt indexes are still chosen by the
--      planner, stay current in pg_cuvs_build_identity_status() (legacy AMs),
--      and return the exact same answers as before the rewrite and as Seq Scan.
--   2. Empty tables (with track_activities = off): cuvs_ambuild_is_create()
--      and cuvs_ambuild_is_truncate() must NOT misclassify VACUUM FULL / CLUSTER
--      / REPACK as TRUNCATE, so write locks on empty ivfpq and sharded cagra
--      indexes stay intact, while empty cagra/flat/pg_cuvs_hnsw remain usable.

\set ECHO none
\set QUIET on
\set ON_ERROR_STOP on
SET client_min_messages = warning;

CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;

SET max_parallel_workers_per_gather = 0;
SET cuvs.enable_phys_cost = off;
SET hnsw.ef_search = 400;

CREATE FUNCTION rr_id(v vector) RETURNS vector
LANGUAGE sql IMMUTABLE STRICT AS $$ SELECT v $$;

-- Execute q with Index Scan forced on idx_name, compare its ordered id list
-- against both expected_ids (captured before the rewrite) and a fresh Seq Scan
-- oracle. Returns true or raises a descriptive error.
CREATE FUNCTION pg_temp._rr_verify(
    q            text,
    idx_name     text,
    expected_ids int[],
    check_ident  boolean
) RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
    line      text;
    saw_idx   boolean := false;
    got_ids   int[];
    seq_ids   int[];
    ident_ok  boolean;
BEGIN
    PERFORM set_config('enable_seqscan', 'on', true);
    PERFORM set_config('enable_indexscan', 'off', true);
    PERFORM set_config('enable_bitmapscan', 'off', true);
    EXECUTE 'SELECT ARRAY(SELECT id FROM (' || q || ') s)' INTO seq_ids;

    PERFORM set_config('enable_seqscan', 'off', true);
    PERFORM set_config('enable_indexscan', 'on', true);
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
        IF position('Index Scan using ' || idx_name || ' ' IN line) > 0 THEN
            saw_idx := true;
        END IF;
    END LOOP;
    IF NOT saw_idx THEN
        RAISE EXCEPTION 'expected Index Scan using % after rewrite for: %', idx_name, q;
    END IF;

    EXECUTE 'SELECT ARRAY(SELECT id FROM (' || q || ') s)' INTO got_ids;
    IF got_ids <> expected_ids OR got_ids <> seq_ids THEN
        RAISE EXCEPTION 'index % answer mismatch: got=%, expected=%, seq=%',
            idx_name, got_ids, expected_ids, seq_ids;
    END IF;

    IF check_ident THEN
        SELECT s.current INTO ident_ok
        FROM pg_cuvs_build_identity_status() AS s
        WHERE s.index = idx_name::regclass;
        IF ident_ok IS NOT TRUE THEN
            RAISE EXCEPTION 'legacy index % build identity not current (%) after rewrite',
                idx_name, ident_ok;
        END IF;
    END IF;
    RETURN true;
END $$;

SELECT current_setting('server_version_num')::int >= 190000 AS is_pg19 \gset

-- ----------------------------------------------------------------------
-- 1. cagra (default storage: page-format when PF=1, legacy when PF=0)
-- ----------------------------------------------------------------------
CREATE TABLE rr_cagra (id int PRIMARY KEY, v vector(4)) WITH (autovacuum_enabled = off);
INSERT INTO rr_cagra
SELECT g, ARRAY[g::float4, (g * 0.03)::float4, 0, 0]::real[]::vector
FROM generate_series(1, 200) g;
CREATE INDEX rr_cagra_i ON rr_cagra USING cagra (v vector_l2_ops);
ANALYZE rr_cagra;
DELETE FROM rr_cagra WHERE id <= 50;

SET enable_seqscan = off;
SELECT ARRAY(SELECT id FROM rr_cagra ORDER BY v <-> '[100.1,3.0,0,0]'::vector(4) LIMIT 5) AS cagra_want \gset
RESET enable_seqscan;

VACUUM FULL rr_cagra;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_cagra ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_cagra_i', :'cagra_want'::int[], false
) AS cagra_after_vacuum_full;

CLUSTER rr_cagra USING rr_cagra_pkey;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_cagra ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_cagra_i', :'cagra_want'::int[], false
) AS cagra_after_cluster;

\if :is_pg19
REPACK rr_cagra;
REPACK rr_cagra USING INDEX rr_cagra_pkey;
\endif
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_cagra ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_cagra_i', :'cagra_want'::int[], false
) AS cagra_after_repack;

-- ----------------------------------------------------------------------
-- 2. cagra forced legacy (undeclared-dim expression, always legacy)
-- ----------------------------------------------------------------------
CREATE TABLE rr_cagra_leg (id int PRIMARY KEY, v vector(4)) WITH (autovacuum_enabled = off);
INSERT INTO rr_cagra_leg
SELECT g, ARRAY[g::float4, (g * 0.03)::float4, 0, 0]::real[]::vector
FROM generate_series(1, 200) g;
CREATE INDEX rr_cagra_leg_i ON rr_cagra_leg USING cagra (rr_id(v) vector_l2_ops);
ANALYZE rr_cagra_leg;
DELETE FROM rr_cagra_leg WHERE id <= 50;

SET enable_seqscan = off;
SELECT ARRAY(SELECT id FROM rr_cagra_leg ORDER BY rr_id(v) <-> '[100.1,3.0,0,0]'::vector(4) LIMIT 5) AS leg_want \gset
RESET enable_seqscan;

VACUUM FULL rr_cagra_leg;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_cagra_leg ORDER BY rr_id(v) <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_cagra_leg_i', :'leg_want'::int[], true
) AS cagra_leg_after_vacuum_full;

CLUSTER rr_cagra_leg USING rr_cagra_leg_pkey;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_cagra_leg ORDER BY rr_id(v) <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_cagra_leg_i', :'leg_want'::int[], true
) AS cagra_leg_after_cluster;

\if :is_pg19
REPACK rr_cagra_leg;
REPACK rr_cagra_leg USING INDEX rr_cagra_leg_pkey;
\endif
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_cagra_leg ORDER BY rr_id(v) <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_cagra_leg_i', :'leg_want'::int[], true
) AS cagra_leg_after_repack;

-- ----------------------------------------------------------------------
-- 3. ivfpq AM
-- ----------------------------------------------------------------------
CREATE TABLE rr_ivfpq (id int PRIMARY KEY, v vector(4)) WITH (autovacuum_enabled = off);
INSERT INTO rr_ivfpq
SELECT g, ARRAY[g::float4, (g * 0.03)::float4, 0, 0]::real[]::vector
FROM generate_series(1, 200) g;
CREATE INDEX rr_ivfpq_i ON rr_ivfpq USING ivfpq (v vector_l2_ops)
    WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
ANALYZE rr_ivfpq;
DELETE FROM rr_ivfpq WHERE id <= 50;

SET enable_seqscan = off;
SELECT ARRAY(SELECT id FROM rr_ivfpq ORDER BY v <-> '[100.1,3.0,0,0]'::vector(4) LIMIT 5) AS ivfpq_want \gset
RESET enable_seqscan;

VACUUM FULL rr_ivfpq;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_ivfpq ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_ivfpq_i', :'ivfpq_want'::int[], true
) AS ivfpq_after_vacuum_full;

CLUSTER rr_ivfpq USING rr_ivfpq_pkey;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_ivfpq ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_ivfpq_i', :'ivfpq_want'::int[], true
) AS ivfpq_after_cluster;

\if :is_pg19
REPACK rr_ivfpq;
REPACK rr_ivfpq USING INDEX rr_ivfpq_pkey;
\endif
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_ivfpq ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_ivfpq_i', :'ivfpq_want'::int[], true
) AS ivfpq_after_repack;

-- ----------------------------------------------------------------------
-- 4. flat AM
-- ----------------------------------------------------------------------
CREATE TABLE rr_flat (id int PRIMARY KEY, v vector(4)) WITH (autovacuum_enabled = off);
INSERT INTO rr_flat
SELECT g, ARRAY[g::float4, (g * 0.03)::float4, 0, 0]::real[]::vector
FROM generate_series(1, 200) g;
CREATE INDEX rr_flat_i ON rr_flat USING flat (v vector_l2_ops);
ANALYZE rr_flat;
DELETE FROM rr_flat WHERE id <= 50;

SET enable_seqscan = off;
SELECT ARRAY(SELECT id FROM rr_flat ORDER BY v <-> '[100.1,3.0,0,0]'::vector(4) LIMIT 5) AS flat_want \gset
RESET enable_seqscan;

VACUUM FULL rr_flat;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_flat ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_flat_i', :'flat_want'::int[], true
) AS flat_after_vacuum_full;

CLUSTER rr_flat USING rr_flat_pkey;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_flat ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_flat_i', :'flat_want'::int[], true
) AS flat_after_cluster;

\if :is_pg19
REPACK rr_flat;
REPACK rr_flat USING INDEX rr_flat_pkey;
\endif
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_flat ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_flat_i', :'flat_want'::int[], true
) AS flat_after_repack;

-- ----------------------------------------------------------------------
-- 5. pg_cuvs_hnsw AM (source-backed so rebuild works identically on CPU shim & GPU)
-- ----------------------------------------------------------------------
CREATE TABLE rr_hnsw (id int PRIMARY KEY, v vector(4)) WITH (autovacuum_enabled = off);
INSERT INTO rr_hnsw
SELECT g, ARRAY[g::float4, (g * 0.03)::float4, 0, 0]::real[]::vector
FROM generate_series(1, 120) g;
CREATE INDEX rr_hnsw_src ON rr_hnsw USING cagra (v vector_l2_ops);
CREATE INDEX rr_hnsw_i ON rr_hnsw USING pg_cuvs_hnsw (v vector_l2_ops) WITH (source = rr_hnsw_src);
ANALYZE rr_hnsw;
DELETE FROM rr_hnsw WHERE id <= 30;

SET enable_seqscan = off;
SELECT ARRAY(SELECT id FROM rr_hnsw ORDER BY v <-> '[75.1,2.25,0,0]'::vector(4) LIMIT 5) AS hnsw_want \gset
RESET enable_seqscan;

VACUUM FULL rr_hnsw;
BEGIN;
DROP INDEX rr_hnsw_src;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_hnsw ORDER BY v <-> ''[75.1,2.25,0,0]''::vector(4) LIMIT 5',
    'rr_hnsw_i', :'hnsw_want'::int[], false
) AS hnsw_after_vacuum_full;
ROLLBACK;

CLUSTER rr_hnsw USING rr_hnsw_pkey;
BEGIN;
DROP INDEX rr_hnsw_src;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_hnsw ORDER BY v <-> ''[75.1,2.25,0,0]''::vector(4) LIMIT 5',
    'rr_hnsw_i', :'hnsw_want'::int[], false
) AS hnsw_after_cluster;
ROLLBACK;

\if :is_pg19
REPACK rr_hnsw;
REPACK rr_hnsw USING INDEX rr_hnsw_pkey;
\endif
BEGIN;
DROP INDEX rr_hnsw_src;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_hnsw ORDER BY v <-> ''[75.1,2.25,0,0]''::vector(4) LIMIT 5',
    'rr_hnsw_i', :'hnsw_want'::int[], false
) AS hnsw_after_repack;
ROLLBACK;

-- ----------------------------------------------------------------------
-- 6. Empty-table classification (cuvs_ambuild_is_create / is_truncate):
--    VACUUM FULL, CLUSTER, and PG 19 REPACK must NOT unlock empty ivfpq or
--    sharded legacy cagra, even with track_activities = off.
-- ----------------------------------------------------------------------
CREATE FUNCTION pg_temp._rr_assert_locked(tbl regclass, expected_prefix text) RETURNS boolean
LANGUAGE plpgsql AS $$
BEGIN
    EXECUTE format('INSERT INTO %s VALUES (1, ''[1,0,0,0]''::vector(4))', tbl);
    RAISE EXCEPTION 'expected write lock on %, but INSERT succeeded', tbl;
EXCEPTION WHEN feature_not_supported THEN
    IF expected_prefix <> '' AND position(expected_prefix IN SQLERRM) = 0 THEN
        RAISE EXCEPTION 'unexpected SQLERRM on %: %', tbl, SQLERRM;
    END IF;
    RETURN true;
END $$;

CREATE TABLE rr_emp_ivf (id int PRIMARY KEY, v vector(4));
CREATE INDEX rr_emp_ivf_i ON rr_emp_ivf USING ivfpq (v vector_l2_ops)
    WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);

CREATE TABLE rr_emp_sh (id int PRIMARY KEY, v vector(4));
SET cuvs.shard_count = 2;
CREATE INDEX rr_emp_sh_i ON rr_emp_sh USING cagra (rr_id(v) vector_l2_ops);
RESET cuvs.shard_count;

CREATE TABLE rr_emp_cagra (id int PRIMARY KEY, v vector(4));
CREATE INDEX rr_emp_cagra_i ON rr_emp_cagra USING cagra (v vector_l2_ops);
CREATE TABLE rr_emp_flat (id int PRIMARY KEY, v vector(4));
CREATE INDEX rr_emp_flat_i ON rr_emp_flat USING flat (v vector_l2_ops);
CREATE TABLE rr_emp_hnsw (id int PRIMARY KEY, v vector(4));
CREATE INDEX rr_emp_hnsw_i ON rr_emp_hnsw USING pg_cuvs_hnsw (v vector_l2_ops);

SET track_activities = off;
VACUUM FULL rr_emp_ivf;
VACUUM FULL rr_emp_sh;
VACUUM FULL rr_emp_cagra;
VACUUM FULL rr_emp_flat;
VACUUM FULL rr_emp_hnsw;
SELECT pg_temp._rr_assert_locked('rr_emp_ivf', '') AS emp_ivf_locked_vf,
       pg_relation_size('rr_emp_ivf_i') = 0 AS emp_ivf_no_refill_vf,
       pg_temp._rr_assert_locked('rr_emp_sh', 'pg_cuvs: sharded index') AS emp_sh_locked_vf;

CLUSTER rr_emp_ivf USING rr_emp_ivf_pkey;
CLUSTER rr_emp_sh USING rr_emp_sh_pkey;
CLUSTER rr_emp_cagra USING rr_emp_cagra_pkey;
CLUSTER rr_emp_flat USING rr_emp_flat_pkey;
CLUSTER rr_emp_hnsw USING rr_emp_hnsw_pkey;
SELECT pg_temp._rr_assert_locked('rr_emp_ivf', '') AS emp_ivf_locked_cluster,
       pg_relation_size('rr_emp_ivf_i') = 0 AS emp_ivf_no_refill_cluster,
       pg_temp._rr_assert_locked('rr_emp_sh', 'pg_cuvs: sharded index') AS emp_sh_locked_cluster;

\if :is_pg19
REPACK rr_emp_ivf;
REPACK rr_emp_ivf USING INDEX rr_emp_ivf_pkey;
REPACK rr_emp_sh;
REPACK rr_emp_sh USING INDEX rr_emp_sh_pkey;
REPACK rr_emp_cagra;
REPACK rr_emp_flat;
REPACK rr_emp_hnsw;
\endif
SELECT pg_temp._rr_assert_locked('rr_emp_ivf', '') AS emp_ivf_locked_repack,
       pg_relation_size('rr_emp_ivf_i') = 0 AS emp_ivf_no_refill_repack,
       pg_temp._rr_assert_locked('rr_emp_sh', 'pg_cuvs: sharded index') AS emp_sh_locked_repack;
RESET track_activities;

-- Empty writable AMs stay usable after rewrite.
INSERT INTO rr_emp_cagra VALUES (1, '[1,0,0,0]'), (2, '[2,0,0,0]');
INSERT INTO rr_emp_flat  VALUES (1, '[1,0,0,0]'), (2, '[2,0,0,0]');
INSERT INTO rr_emp_hnsw  VALUES (1, '[1,0,0,0]'), (2, '[2,0,0,0]');
SELECT (SELECT id FROM rr_emp_cagra ORDER BY v <-> '[1,0,0,0]' LIMIT 1) = 1 AS emp_cagra_usable,
       (SELECT id FROM rr_emp_flat  ORDER BY v <-> '[1,0,0,0]' LIMIT 1) = 1 AS emp_flat_usable,
       (SELECT id FROM rr_emp_hnsw  ORDER BY v <-> '[1,0,0,0]' LIMIT 1) = 1 AS emp_hnsw_usable;

-- Cleanup
DROP TABLE rr_cagra, rr_cagra_leg, rr_ivfpq, rr_flat, rr_hnsw,
           rr_emp_ivf, rr_emp_sh, rr_emp_cagra, rr_emp_flat, rr_emp_hnsw;
DROP FUNCTION rr_id(vector);
