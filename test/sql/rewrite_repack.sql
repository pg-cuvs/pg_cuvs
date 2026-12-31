-- rewrite_repack.sql: verify table rewrite operations (VACUUM FULL and CLUSTER
-- on PG 16-19; REPACK, REPACK USING INDEX, and REPACK (CONCURRENTLY) on PG 19+)
-- across every pg_cuvs access method (cagra page-format & legacy, ivfpq, flat,
-- pg_cuvs_hnsw).
--
-- Two distinct properties are verified separately:
--   Part A (Sections 1-5, populated tables with leading rows deleted so the
--      rewrite physically relocates surviving TIDs):
--      - Non-concurrent VACUUM FULL / CLUSTER / PG 19 REPACK preserve Index Scan
--        planning, build identity currency (legacy AMs), and query answers
--        (exact match for cagra/flat/pg_cuvs_hnsw; exact-rerank ordering +
--        overlap >= 4/5 on all-list probe for ivfpq so the check is valid on
--        both CPU shim and real GPU PQ quantization).
--      - PG 19 REPACK (CONCURRENTLY):
--          * page-format cagra and non-source pg_cuvs_hnsw succeed and keep
--            Index Scan with matching answers;
--          * populated legacy daemon-sidecar AMs (legacy cagra, ivfpq, flat)
--            safely detect the swapped relfilenode (current = false) and fall
--            back to exact Seq Scan until REINDEX restores Index Scan;
--          * source-backed pg_cuvs_hnsw (WITH source = ...) raises the
--            documented error ("source index ... is on a different table").
--      (Note: flat_ambuild and pg_cuvs_hnsw have no create-vs-rewrite branch
--      in ambuild; Part A tests rebuild integrity rather than classification.)
--   Part B (Section 6, empty tables with track_activities = off):
--      Directly discriminates BOTH polarities of cuvs_ambuild_is_create() and
--      cuvs_ambuild_is_truncate() via observable policy-page state and write
--      locks on legacy cagra and ivfpq:
--      - cuvs_ambuild_is_create() == true on CREATE INDEX (empty legacy cagra
--        with cuvs.shard_count = 2 writes SHARD_LOCK_MAGIC, size = 8192, locked)
--      - cuvs_ambuild_is_create() == false on VACUUM FULL / CLUSTER / REPACK
--        (empty unsharded legacy cagra rewritten with cuvs.shard_count = 2 stays
--        unsharded: size = 0 and INSERT succeeds)
--      - cuvs_ambuild_is_truncate() == true on TRUNCATE (unlocks empty ivfpq
--        with size = 8192 and sharded legacy cagra) vs == false on VACUUM FULL /
--        CLUSTER / REPACK / REPACK (CONCURRENTLY) (restores write locks; empty
--        ivfpq returns to size = 0).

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

-- GPU-safe verification for ivfpq: probes all 4 lists with daemon exact rerank
-- enabled, asserts Index Scan selection, build identity currency, 5 rows with
-- 0 strict SQL distance inversions, and >= 4/5 overlap with exact Seq Scan.
CREATE FUNCTION pg_temp._rr_verify_ivfpq(
    tbl        text,
    idx_name   text,
    qvec       text
) RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
    q         text := format('SELECT id, v <-> %L::vector(4) AS d FROM %I ORDER BY v <-> %L::vector(4) LIMIT 5', qvec, tbl, qvec);
    line      text;
    saw_idx   boolean := false;
    got_ids   int[];
    got_d     float8[];
    seq_ids   int[];
    overlap   int;
    invs      int := 0;
    i         int;
    ident_ok  boolean;
BEGIN
    PERFORM set_config('cuvs.ivfpq_n_probes', '4', true);
    PERFORM set_config('cuvs.ivfpq_exact_rerank', 'on', true);
    PERFORM set_config('cuvs.k', '100', true);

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
        RAISE EXCEPTION 'expected Index Scan using % after rewrite', idx_name;
    END IF;

    EXECUTE 'SELECT ARRAY(SELECT id FROM (' || q || ') s), ARRAY(SELECT d FROM (' || q || ') s)'
        INTO got_ids, got_d;

    IF coalesce(array_length(got_ids, 1), 0) <> 5 THEN
        RAISE EXCEPTION 'ivfpq % returned % rows, expected 5', idx_name, array_length(got_ids, 1);
    END IF;
    FOR i IN 2..array_length(got_d, 1) LOOP
        IF got_d[i] < got_d[i - 1] THEN
            invs := invs + 1;
        END IF;
    END LOOP;
    IF invs > 0 THEN
        RAISE EXCEPTION 'ivfpq % exact rerank had % distance inversions: %', idx_name, invs, got_d;
    END IF;

    SELECT count(*) INTO overlap FROM unnest(got_ids) x WHERE x = ANY(seq_ids);
    IF overlap < 4 THEN
        RAISE EXCEPTION 'ivfpq % top-5 overlap too low: got=%, seq=%, overlap=%',
            idx_name, got_ids, seq_ids, overlap;
    END IF;

    SELECT s.current INTO ident_ok
    FROM pg_cuvs_build_identity_status() AS s
    WHERE s.index = idx_name::regclass;
    IF ident_ok IS NOT TRUE THEN
        RAISE EXCEPTION 'ivfpq % build identity not current (%) after rewrite',
            idx_name, ident_ok;
    END IF;
    RETURN true;
END $$;

-- Verify PG 19 REPACK (CONCURRENTLY) on a populated legacy daemon-sidecar AM:
-- build identity must mark current = false (safe relfilenode-mismatch guard),
-- planner must avoid the stale daemon index and fall back to exact Seq Scan
-- returning expected_ids.
CREATE FUNCTION pg_temp._rr_verify_conc_legacy_fallback(
    q            text,
    idx_name     text,
    expected_ids int[]
) RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
    line     text;
    saw_idx  boolean := false;
    saw_seq  boolean := false;
    got_ids  int[];
    ident_ok boolean;
BEGIN
    SELECT s.current INTO ident_ok
    FROM pg_cuvs_build_identity_status() AS s
    WHERE s.index = idx_name::regclass;
    IF ident_ok IS NOT FALSE THEN
        RAISE EXCEPTION 'expected legacy index % build identity current=false after REPACK CONCURRENTLY, got %',
            idx_name, ident_ok;
    END IF;

    PERFORM set_config('enable_seqscan', 'off', true);
    PERFORM set_config('enable_indexscan', 'on', true);
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
        IF position('Index Scan using ' || idx_name || ' ' IN line) > 0 THEN
            saw_idx := true;
        END IF;
        IF position('Seq Scan' IN line) > 0 THEN
            saw_seq := true;
        END IF;
    END LOOP;
    IF saw_idx OR NOT saw_seq THEN
        RAISE EXCEPTION 'expected safe Seq Scan fallback for stale legacy index % after REPACK CONCURRENTLY', idx_name;
    END IF;

    EXECUTE 'SELECT ARRAY(SELECT id FROM (' || q || ') s)' INTO got_ids;
    IF got_ids <> expected_ids THEN
        RAISE EXCEPTION 'legacy % fallback answer mismatch after REPACK CONCURRENTLY: got=%, expected=%',
            idx_name, got_ids, expected_ids;
    END IF;
    RETURN true;
END $$;

SELECT current_setting('server_version_num')::int >= 190000 AS is_pg19 \gset
SELECT :'is_pg19'::boolean AS running_pg19_repack;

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

\if :is_pg19
REPACK (CONCURRENTLY) rr_cagra;
SELECT CASE
    WHEN pg_relation_size('rr_cagra_i') > 0 THEN
        pg_temp._rr_verify(
            'SELECT id FROM rr_cagra ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
            'rr_cagra_i', :'cagra_want'::int[], false
        )
    ELSE
        pg_temp._rr_verify_conc_legacy_fallback(
            'SELECT id FROM rr_cagra ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
            'rr_cagra_i', :'cagra_want'::int[]
        )
END AS cagra_after_repack_conc;
\endif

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

\if :is_pg19
REPACK (CONCURRENTLY) rr_cagra_leg;
SELECT pg_temp._rr_verify_conc_legacy_fallback(
    'SELECT id FROM rr_cagra_leg ORDER BY rr_id(v) <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_cagra_leg_i', :'leg_want'::int[]
) AS cagra_leg_after_repack_conc_fb;
REINDEX INDEX rr_cagra_leg_i;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_cagra_leg ORDER BY rr_id(v) <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_cagra_leg_i', :'leg_want'::int[], true
) AS cagra_leg_after_repack_conc_reindex;
\endif

-- ----------------------------------------------------------------------
-- 3. ivfpq AM (GPU-valid exact rerank + all-list probe + overlap check)
-- ----------------------------------------------------------------------
CREATE TABLE rr_ivfpq (id int PRIMARY KEY, v vector(4)) WITH (autovacuum_enabled = off);
INSERT INTO rr_ivfpq
SELECT g, ARRAY[g::float4, (g * 0.03)::float4, 0, 0]::real[]::vector
FROM generate_series(1, 200) g;
CREATE INDEX rr_ivfpq_i ON rr_ivfpq USING ivfpq (v vector_l2_ops)
    WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
ANALYZE rr_ivfpq;
DELETE FROM rr_ivfpq WHERE id <= 50;

SET enable_indexscan = off;
SET enable_bitmapscan = off;
SELECT ARRAY(SELECT id FROM rr_ivfpq ORDER BY v <-> '[100.1,3.0,0,0]'::vector(4) LIMIT 5) AS ivfpq_exact_want \gset
RESET enable_indexscan;
RESET enable_bitmapscan;

VACUUM FULL rr_ivfpq;
SELECT pg_temp._rr_verify_ivfpq('rr_ivfpq', 'rr_ivfpq_i', '[100.1,3.0,0,0]')
    AS ivfpq_after_vacuum_full;

CLUSTER rr_ivfpq USING rr_ivfpq_pkey;
SELECT pg_temp._rr_verify_ivfpq('rr_ivfpq', 'rr_ivfpq_i', '[100.1,3.0,0,0]')
    AS ivfpq_after_cluster;

\if :is_pg19
REPACK rr_ivfpq;
REPACK rr_ivfpq USING INDEX rr_ivfpq_pkey;
\endif
SELECT pg_temp._rr_verify_ivfpq('rr_ivfpq', 'rr_ivfpq_i', '[100.1,3.0,0,0]')
    AS ivfpq_after_repack;

\if :is_pg19
REPACK (CONCURRENTLY) rr_ivfpq;
SELECT pg_temp._rr_verify_conc_legacy_fallback(
    'SELECT id FROM rr_ivfpq ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_ivfpq_i', :'ivfpq_exact_want'::int[]
) AS ivfpq_after_repack_conc_fb;
REINDEX INDEX rr_ivfpq_i;
SELECT pg_temp._rr_verify_ivfpq('rr_ivfpq', 'rr_ivfpq_i', '[100.1,3.0,0,0]')
    AS ivfpq_after_repack_conc_reindex;
\endif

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

\if :is_pg19
REPACK (CONCURRENTLY) rr_flat;
SELECT pg_temp._rr_verify_conc_legacy_fallback(
    'SELECT id FROM rr_flat ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_flat_i', :'flat_want'::int[]
) AS flat_after_repack_conc_fb;
REINDEX INDEX rr_flat_i;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_flat ORDER BY v <-> ''[100.1,3.0,0,0]''::vector(4) LIMIT 5',
    'rr_flat_i', :'flat_want'::int[], true
) AS flat_after_repack_conc_reindex;
\endif

-- ----------------------------------------------------------------------
-- 5. pg_cuvs_hnsw AM (source-backed + non-source)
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

\if :is_pg19
-- Source-backed pg_cuvs_hnsw rejects REPACK (CONCURRENTLY) because NewHeap is
-- a transient table; assert the documented error explicitly.
\set ON_ERROR_STOP off
REPACK (CONCURRENTLY) rr_hnsw;
\set ON_ERROR_STOP on

-- Non-source pg_cuvs_hnsw (empty table) supports REPACK (CONCURRENTLY) on both
-- CPU shim and GPU; verify the rebuilt empty index remains usable after INSERT.
CREATE TABLE rr_hnsw_nosrc (id int PRIMARY KEY, v vector(4)) WITH (autovacuum_enabled = off);
CREATE INDEX rr_hnsw_nosrc_i ON rr_hnsw_nosrc USING pg_cuvs_hnsw (v vector_l2_ops);
REPACK (CONCURRENTLY) rr_hnsw_nosrc;
INSERT INTO rr_hnsw_nosrc
SELECT g, ARRAY[g::float4, (g * 0.03)::float4, 0, 0]::real[]::vector
FROM generate_series(1, 60) g;
ANALYZE rr_hnsw_nosrc;
SET enable_indexscan = off;
SET enable_bitmapscan = off;
SELECT ARRAY(SELECT id FROM rr_hnsw_nosrc ORDER BY v <-> '[30.1,0.9,0,0]'::vector(4) LIMIT 5) AS hnsw_ns_want \gset
RESET enable_indexscan;
RESET enable_bitmapscan;
SELECT pg_temp._rr_verify(
    'SELECT id FROM rr_hnsw_nosrc ORDER BY v <-> ''[30.1,0.9,0,0]''::vector(4) LIMIT 5',
    'rr_hnsw_nosrc_i', :'hnsw_ns_want'::int[], false
) AS hnsw_nosrc_after_repack_conc;
DROP TABLE rr_hnsw_nosrc;
\endif

-- ----------------------------------------------------------------------
-- 6. Part B: Direct classification discrimination (cuvs_ambuild_is_create
--    and cuvs_ambuild_is_truncate) on empty tables with track_activities=off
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

-- Probe whether INSERT succeeds, then roll back via exception so table stays empty.
CREATE FUNCTION pg_temp._rr_assert_unlocked(tbl regclass) RETURNS boolean
LANGUAGE plpgsql AS $$
BEGIN
    BEGIN
        EXECUTE format('INSERT INTO %s VALUES (1, ''[1,0,0,0]''::vector(4))', tbl);
        RAISE EXCEPTION USING ERRCODE = 'P0001', MESSAGE = 'rr_probe_ok';
    EXCEPTION WHEN SQLSTATE 'P0001' THEN
        RETURN true;
    END;
END $$;

-- 6a. cuvs_ambuild_is_create() positive polarity: CREATE INDEX on empty legacy
--     cagra with cuvs.shard_count = 2 MUST classify as create (is_sharded = true
--     -> writes SHARD_LOCK_MAGIC page, size = 8192, INSERT locked).
CREATE TABLE rr_cls_sh (id int PRIMARY KEY, v vector(4));
SET cuvs.shard_count = 2;
CREATE INDEX rr_cls_sh_i ON rr_cls_sh USING cagra (rr_id(v) vector_l2_ops);
RESET cuvs.shard_count;
SELECT pg_relation_size('rr_cls_sh_i') = 8192 AS cls_create_sharded_page,
       pg_temp._rr_assert_locked('rr_cls_sh', 'pg_cuvs: sharded index') AS cls_create_sharded_locked;

-- 6b. cuvs_ambuild_is_create() negative polarity: empty UNSHARDED legacy cagra
--     rewritten while cuvs.shard_count = 2 MUST classify as is_create = false
--     (stays unsharded: size = 0 and INSERT succeeds). If cuvs_ambuild_is_create()
--     wrongly returned true during rewrite, (is_create && cuvs_shard_count > 1)
--     would write SHARD_LOCK_MAGIC (8192) and lock INSERT.
CREATE TABLE rr_cls_unsh (id int PRIMARY KEY, v vector(4));
CREATE INDEX rr_cls_unsh_i ON rr_cls_unsh USING cagra (rr_id(v) vector_l2_ops);

SET track_activities = off;
SET cuvs.shard_count = 2;
VACUUM FULL rr_cls_unsh;
SELECT pg_relation_size('rr_cls_unsh_i') = 0 AS cls_unsh_vf_not_create,
       pg_temp._rr_assert_unlocked('rr_cls_unsh') AS cls_unsh_vf_writable;

CLUSTER rr_cls_unsh USING rr_cls_unsh_pkey;
SELECT pg_relation_size('rr_cls_unsh_i') = 0 AS cls_unsh_cluster_not_create,
       pg_temp._rr_assert_unlocked('rr_cls_unsh') AS cls_unsh_cluster_writable;

\if :is_pg19
REPACK rr_cls_unsh;
REPACK rr_cls_unsh USING INDEX rr_cls_unsh_pkey;
\endif
SELECT pg_relation_size('rr_cls_unsh_i') = 0 AS cls_unsh_repack_not_create,
       pg_temp._rr_assert_unlocked('rr_cls_unsh') AS cls_unsh_repack_writable;
RESET cuvs.shard_count;

-- 6c. cuvs_ambuild_is_truncate() both polarities: TRUNCATE unlocks empty ivfpq
--     (IVFPQ_REFILL_MAGIC, size = 8192) and empty sharded cagra (SHARD_REFILL_MAGIC);
--     each rewrite (VACUUM FULL, CLUSTER, PG 19 REPACK / REPACK USING INDEX /
--     REPACK CONCURRENTLY) classifies is_truncate = false and restores write locks.
CREATE TABLE rr_emp_ivf (id int PRIMARY KEY, v vector(4));
CREATE INDEX rr_emp_ivf_i ON rr_emp_ivf USING ivfpq (v vector_l2_ops)
    WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);

-- Positive polarity: TRUNCATE unlocks both
TRUNCATE rr_emp_ivf, rr_cls_sh;
SELECT pg_relation_size('rr_emp_ivf_i') = 8192 AS cls_trunc_ivf_refill_page,
       pg_temp._rr_assert_unlocked('rr_emp_ivf') AS cls_trunc_ivf_unlocked,
       pg_temp._rr_assert_unlocked('rr_cls_sh') AS cls_trunc_sh_unlocked;

-- Negative polarity: VACUUM FULL re-locks both
VACUUM FULL rr_emp_ivf;
VACUUM FULL rr_cls_sh;
SELECT pg_temp._rr_assert_locked('rr_emp_ivf', '') AS emp_ivf_locked_vf,
       pg_relation_size('rr_emp_ivf_i') = 0 AS emp_ivf_no_refill_vf,
       pg_temp._rr_assert_locked('rr_cls_sh', 'pg_cuvs: sharded index') AS emp_sh_locked_vf;

-- Positive -> Negative: TRUNCATE then CLUSTER re-locks both
TRUNCATE rr_emp_ivf, rr_cls_sh;
CLUSTER rr_emp_ivf USING rr_emp_ivf_pkey;
CLUSTER rr_cls_sh USING rr_cls_sh_pkey;
SELECT pg_temp._rr_assert_locked('rr_emp_ivf', '') AS emp_ivf_locked_cluster,
       pg_relation_size('rr_emp_ivf_i') = 0 AS emp_ivf_no_refill_cluster,
       pg_temp._rr_assert_locked('rr_cls_sh', 'pg_cuvs: sharded index') AS emp_sh_locked_cluster;

\if :is_pg19
TRUNCATE rr_emp_ivf, rr_cls_sh;
REPACK rr_emp_ivf;
REPACK rr_cls_sh;
SELECT pg_temp._rr_assert_locked('rr_emp_ivf', '') AS emp_ivf_locked_repack,
       pg_relation_size('rr_emp_ivf_i') = 0 AS emp_ivf_no_refill_repack,
       pg_temp._rr_assert_locked('rr_cls_sh', 'pg_cuvs: sharded index') AS emp_sh_locked_repack;

TRUNCATE rr_emp_ivf, rr_cls_sh;
REPACK rr_emp_ivf USING INDEX rr_emp_ivf_pkey;
REPACK rr_cls_sh USING INDEX rr_cls_sh_pkey;
SELECT pg_temp._rr_assert_locked('rr_emp_ivf', '') AS emp_ivf_locked_repack_idx,
       pg_relation_size('rr_emp_ivf_i') = 0 AS emp_ivf_no_refill_repack_idx,
       pg_temp._rr_assert_locked('rr_cls_sh', 'pg_cuvs: sharded index') AS emp_sh_locked_repack_idx;

-- REPACK (CONCURRENTLY) on empty ivfpq: index_create_copy triggers OAT_POST_CREATE
-- so cuvs_ambuild_is_create(newindex) == true -> is_truncate == false -> locked.
TRUNCATE rr_emp_ivf;
REPACK (CONCURRENTLY) rr_emp_ivf;
SELECT pg_temp._rr_assert_locked('rr_emp_ivf', '') AS emp_ivf_locked_repack_conc,
       pg_relation_size('rr_emp_ivf_i') = 0 AS emp_ivf_no_refill_repack_conc;
\endif
RESET track_activities;

-- Cleanup
DROP TABLE rr_cagra, rr_cagra_leg, rr_ivfpq, rr_flat, rr_hnsw,
           rr_cls_sh, rr_cls_unsh, rr_emp_ivf;
DROP FUNCTION rr_id(vector);
