-- flat_ivfpq_reindex_rollback.sql — WBS 1.3.23: transactional REINDEX rollback
-- recovery for flat and ivfpq, plus obsolete .tombstone cleanup on ivfpq REINDEX.
--
-- Verifies:
--   1. flat: BEGIN; REINDEX; ROLLBACK; restores prior generation (GPU Index Scan,
--      0 fallbacks, current=true, exact answers, no leftover recovery dirs).
--   2. flat with live .delta + .tombstone (INSERT + DELETE + VACUUM):
--      BEGIN; REINDEX; ROLLBACK; restores .vectors/.tids/.delta/.tombstone
--      together (inserted row found, deleted row excluded, GPU Index Scan, 0 fallbacks).
--   3. flat committed REINDEX after INSERT + DELETE + VACUUM removes old .delta/.tombstone
--      and serves the new generation via GPU.
--   4. ivfpq: BEGIN; REINDEX; ROLLBACK; restores prior generation (GPU Index Scan,
--      0 fallbacks, current=true, exact answers, no leftover recovery dirs).
--   5. ivfpq after DELETE + VACUUM (.tombstone present):
--      BEGIN; REINDEX; ROLLBACK; restores .ivfpq/.tids/.tombstone together
--      (GPU Index Scan, 0 fallbacks, deleted rows excluded, exact answers).
--   6. ivfpq committed REINDEX after DELETE + VACUUM removes obsolete .tombstone
--      so the rebuilt index immediately serves via GPU (no tombstone fallback).
--   7. Legacy REINDEX transaction contract parity:
--      - second REINDEX on same index in one transaction raises 0A000.
--      - REINDEX inside SAVEPOINT after a top-level REINDEX of same index raises 0A000.
--      - standalone SAVEPOINT REINDEX + ROLLBACK TO SAVEPOINT follows legacy CAGRA
--        fallback contract safely and recovers on next committed REINDEX.
--   8. Same-transaction INSERT after REINDEX on flat (COMMIT and ROLLBACK).

\set ON_ERROR_STOP on
SET client_min_messages = WARNING;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
SET cuvs.ivfpq_n_probes = 4;
SET cuvs.k = 10;

CREATE FUNCTION rr_check(tbl text, idx regclass, qvec text, lim int)
RETURNS TABLE (
    index_used boolean,
    like_heap boolean,
    id_current boolean,
    id_reason text,
    fb_count bigint,
    fb_reason text,
    answer text
) LANGUAGE plpgsql AS $$
DECLARE
    q text := format(
        'SELECT string_agg(id::text, '','' ORDER BY d, id) FROM '
        '(SELECT id, v <-> %L::vector AS d FROM %I ORDER BY v <-> %L::vector LIMIT %s) s',
        qvec, tbl, qvec, lim);
    p text;
    h text;
BEGIN
    index_used := false;
    SET LOCAL enable_seqscan = off;
    FOR p IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
        IF p LIKE '%Index Scan%' THEN
            index_used := true;
        END IF;
    END LOOP;
    EXECUTE q INTO answer;

    SET LOCAL enable_seqscan = on;
    SET LOCAL enable_indexscan = off;
    SET LOCAL enable_bitmapscan = off;
    EXECUTE q INTO h;
    SET LOCAL enable_indexscan = on;
    SET LOCAL enable_bitmapscan = on;
    like_heap := (answer IS NOT DISTINCT FROM h);

    SELECT s.current, s.reason INTO id_current, id_reason
    FROM pg_cuvs_build_identity_status() s
    WHERE s.index = idx;

    SELECT coalesce(f.fallback_count, 0), coalesce(f.last_reason, 'none')
    INTO fb_count, fb_reason
    FROM (SELECT idx AS index_oid) k
    LEFT JOIN pg_stat_gpu_fallback f ON f.index_oid = k.index_oid;

    RETURN NEXT;
END $$;

CREATE FUNCTION rr_sidecar_exists(idx regclass, suffix text) RETURNS boolean LANGUAGE sql AS $$
    SELECT (pg_stat_file(
        format('%s/%s_%s.%s',
               current_setting('cuvs.index_dir'),
               (SELECT oid FROM pg_database WHERE datname = current_database()),
               idx::oid,
               suffix),
        true)).size IS NOT NULL;
$$;

CREATE FUNCTION rr_intent_exists(idx regclass) RETURNS boolean LANGUAGE sql AS $$
    SELECT (pg_stat_file(
        format('%s/.legacy-reindex-%s-%s',
               current_setting('cuvs.index_dir'),
               (SELECT oid FROM pg_database WHERE datname = current_database()),
               idx::oid),
        true)).size IS NOT NULL;
$$;

-- PG restores its sidecars at abort. With separate OS users the daemon
-- defers recovery until first access, so check the intent after rr_check.
-- 1. flat: clean BEGIN; REINDEX; ROLLBACK; -> GPU path restored, 0 fallbacks
CREATE TABLE rr_flat1 (id int, v vector(4));
INSERT INTO rr_flat1 SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 100) g;
CREATE INDEX rr_flat1_i ON rr_flat1 USING flat (v vector_l2_ops);
BEGIN;
REINDEX INDEX rr_flat1_i;
ROLLBACK;
SELECT * FROM rr_check('rr_flat1', 'rr_flat1_i', '[1,0,0,0]', 5);
SELECT rr_intent_exists('rr_flat1_i') AS intent_left;
DROP TABLE rr_flat1;

-- 2. flat with live .delta + .tombstone -> REINDEX ROLLBACK restores both, then committed REINDEX cleans both
CREATE TABLE rr_flat2 (id int, v vector(4));
INSERT INTO rr_flat2 SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 100) g;
CREATE INDEX rr_flat2_i ON rr_flat2 USING flat (v vector_l2_ops);
INSERT INTO rr_flat2 VALUES (201, '[0.5,0,0,0]');
DELETE FROM rr_flat2 WHERE id = 1;
VACUUM rr_flat2;
SELECT rr_sidecar_exists('rr_flat2_i', 'delta') AS delta_before,
       rr_sidecar_exists('rr_flat2_i', 'tombstone') AS tomb_before;
BEGIN;
REINDEX INDEX rr_flat2_i;
ROLLBACK;
SELECT rr_sidecar_exists('rr_flat2_i', 'delta') AS delta_after_rb,
       rr_sidecar_exists('rr_flat2_i', 'tombstone') AS tomb_after_rb;
SELECT * FROM rr_check('rr_flat2', 'rr_flat2_i', '[0.5,0,0,0]', 5);
SELECT rr_intent_exists('rr_flat2_i') AS intent_left;

-- 3. flat committed REINDEX cleans obsolete .delta and .tombstone
REINDEX INDEX rr_flat2_i;
SELECT rr_sidecar_exists('rr_flat2_i', 'delta') AS delta_after_commit,
       rr_sidecar_exists('rr_flat2_i', 'tombstone') AS tomb_after_commit,
       rr_intent_exists('rr_flat2_i') AS intent_left;
SELECT * FROM rr_check('rr_flat2', 'rr_flat2_i', '[0.5,0,0,0]', 5);
DROP TABLE rr_flat2;

-- 4. ivfpq: clean BEGIN; REINDEX; ROLLBACK; -> GPU path restored, 0 fallbacks
CREATE TABLE rr_ivfpq1 (id int, v vector(4));
INSERT INTO rr_ivfpq1 SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 200) g;
CREATE INDEX rr_ivfpq1_i ON rr_ivfpq1 USING ivfpq (v vector_l2_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
BEGIN;
REINDEX INDEX rr_ivfpq1_i;
ROLLBACK;
SELECT * FROM rr_check('rr_ivfpq1', 'rr_ivfpq1_i', '[1,0,0,0]', 5);
SELECT rr_intent_exists('rr_ivfpq1_i') AS intent_left;
DROP TABLE rr_ivfpq1;

-- 5. ivfpq after DELETE + VACUUM (.tombstone present) -> REINDEX ROLLBACK restores .tombstone
CREATE TABLE rr_ivfpq2 (id int, v vector(4));
INSERT INTO rr_ivfpq2 SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 200) g;
CREATE INDEX rr_ivfpq2_i ON rr_ivfpq2 USING ivfpq (v vector_l2_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
DELETE FROM rr_ivfpq2 WHERE id <= 3;
VACUUM rr_ivfpq2;
SELECT rr_sidecar_exists('rr_ivfpq2_i', 'tombstone') AS tomb_before;
BEGIN;
REINDEX INDEX rr_ivfpq2_i;
ROLLBACK;
SELECT rr_sidecar_exists('rr_ivfpq2_i', 'tombstone') AS tomb_after_rb;
SELECT * FROM rr_check('rr_ivfpq2', 'rr_ivfpq2_i', '[1,0,0,0]', 5);
SELECT rr_intent_exists('rr_ivfpq2_i') AS intent_left;

-- 6. ivfpq committed REINDEX cleans obsolete .tombstone (no tombstone fallback!)
REINDEX INDEX rr_ivfpq2_i;
SELECT rr_sidecar_exists('rr_ivfpq2_i', 'tombstone') AS tomb_after_commit,
       rr_intent_exists('rr_ivfpq2_i') AS intent_left;
SELECT * FROM rr_check('rr_ivfpq2', 'rr_ivfpq2_i', '[1,0,0,0]', 5);
DROP TABLE rr_ivfpq2;

-- 7. Transaction contract parity: duplicate REINDEX and SAVEPOINT after top-level REINDEX
CREATE TABLE rr_contract_f (id int, v vector(4));
INSERT INTO rr_contract_f SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 50) g;
CREATE INDEX rr_contract_f_i ON rr_contract_f USING flat (v vector_l2_ops);
BEGIN;
REINDEX INDEX rr_contract_f_i;
\set ON_ERROR_STOP off
REINDEX INDEX rr_contract_f_i;
\set err_sqlstate :SQLSTATE
\set ON_ERROR_STOP on
ROLLBACK;
SELECT :'err_sqlstate' = '0A000' AS flat_second_reindex_0a000;
SELECT * FROM rr_check('rr_contract_f', 'rr_contract_f_i', '[1,0,0,0]', 5);

BEGIN;
REINDEX INDEX rr_contract_f_i;
SAVEPOINT sp_nested_f;
\set ON_ERROR_STOP off
REINDEX INDEX rr_contract_f_i;
\set err_sqlstate :SQLSTATE
\set ON_ERROR_STOP on
ROLLBACK;
SELECT :'err_sqlstate' = '0A000' AS flat_nested_sp_0a000;
SELECT * FROM rr_check('rr_contract_f', 'rr_contract_f_i', '[1,0,0,0]', 5);

BEGIN;
SAVEPOINT sp1;
REINDEX INDEX rr_contract_f_i;
ROLLBACK TO SAVEPOINT sp1;
COMMIT;
SELECT index_used, like_heap, id_current FROM rr_check('rr_contract_f', 'rr_contract_f_i', '[1,0,0,0]', 5);
REINDEX INDEX rr_contract_f_i;
SELECT index_used, like_heap, id_current FROM rr_check('rr_contract_f', 'rr_contract_f_i', '[1,0,0,0]', 5);
DROP TABLE rr_contract_f;

CREATE TABLE rr_contract_q (id int, v vector(4));
INSERT INTO rr_contract_q SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 100) g;
CREATE INDEX rr_contract_q_i ON rr_contract_q USING ivfpq (v vector_l2_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
BEGIN;
REINDEX INDEX rr_contract_q_i;
\set ON_ERROR_STOP off
REINDEX INDEX rr_contract_q_i;
\set err_sqlstate :SQLSTATE
\set ON_ERROR_STOP on
ROLLBACK;
SELECT :'err_sqlstate' = '0A000' AS ivfpq_second_reindex_0a000;
SELECT * FROM rr_check('rr_contract_q', 'rr_contract_q_i', '[1,0,0,0]', 5);

BEGIN;
REINDEX INDEX rr_contract_q_i;
SAVEPOINT sp_nested_q;
\set ON_ERROR_STOP off
REINDEX INDEX rr_contract_q_i;
\set err_sqlstate :SQLSTATE
\set ON_ERROR_STOP on
ROLLBACK;
SELECT :'err_sqlstate' = '0A000' AS ivfpq_nested_sp_0a000;
SELECT * FROM rr_check('rr_contract_q', 'rr_contract_q_i', '[1,0,0,0]', 5);

BEGIN;
SAVEPOINT sp2;
REINDEX INDEX rr_contract_q_i;
ROLLBACK TO SAVEPOINT sp2;
COMMIT;
SELECT index_used, like_heap, id_current FROM rr_check('rr_contract_q', 'rr_contract_q_i', '[1,0,0,0]', 5);
REINDEX INDEX rr_contract_q_i;
SELECT index_used, like_heap, id_current FROM rr_check('rr_contract_q', 'rr_contract_q_i', '[1,0,0,0]', 5);
DROP TABLE rr_contract_q;

-- 8. Same-transaction INSERT after REINDEX on flat (COMMIT and ROLLBACK)
CREATE TABLE rr_flat_ins (id int, v vector(4));
INSERT INTO rr_flat_ins SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 50) g;
CREATE INDEX rr_flat_ins_i ON rr_flat_ins USING flat (v vector_l2_ops);
BEGIN;
REINDEX INDEX rr_flat_ins_i;
INSERT INTO rr_flat_ins VALUES (99, '[0.2,0,0,0]');
COMMIT;
SELECT rr_sidecar_exists('rr_flat_ins_i', 'delta') AS delta_after_commit,
       rr_intent_exists('rr_flat_ins_i') AS intent_left;
SELECT * FROM rr_check('rr_flat_ins', 'rr_flat_ins_i', '[0.2,0,0,0]', 5);

BEGIN;
REINDEX INDEX rr_flat_ins_i;
INSERT INTO rr_flat_ins VALUES (98, '[0.1,0,0,0]');
ROLLBACK;
SELECT rr_sidecar_exists('rr_flat_ins_i', 'delta') AS delta_after_rb;
SELECT * FROM rr_check('rr_flat_ins', 'rr_flat_ins_i', '[0.1,0,0,0]', 5);
SELECT rr_intent_exists('rr_flat_ins_i') AS intent_left;
DROP TABLE rr_flat_ins;

DROP FUNCTION rr_check(text, regclass, text, int),
              rr_sidecar_exists(regclass, text),
              rr_intent_exists(regclass);
