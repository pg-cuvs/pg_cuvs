-- legacy_reindex_savepoint_retry.sql:
--   (1) Automatic rollback recovery of SAVEPOINT REINDEX + ROLLBACK TO across
--       legacy CAGRA (plain column on CUVS_PAGE_FORMAT=0 and expression index
--       on both page formats), flat (with .delta/.tombstone), and ivfpq (with
--       .tombstone), including same-transaction queries/sequential savepoints,
--       RELEASE SAVEPOINT reparenting, outer CREATE INDEX + savepoint REINDEX,
--       and 0A000 refusal only on nested/duplicate active REINDEX of same index.
--   (2) Deferred legacy REINDEX recovery followed immediately by retry without
--       prior scan: immediate REINDEX, immediate SAVEPOINT REINDEX, expression
--       legacy CAGRA replay (clean and with live EXTEND/pending.delta rows),
--       and deferred CAGRA followed by TRUNCATE + INSERT (no 55000).

\set ON_ERROR_STOP on
SET client_min_messages = WARNING;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
SET cuvs.ivfpq_n_probes = 4;
SET cuvs.k = 10;

CREATE FUNCTION lsr_vec(v vector) RETURNS vector LANGUAGE plpgsql IMMUTABLE STRICT
AS $$ BEGIN RETURN v; END $$;

CREATE FUNCTION lsr_check(tbl text, idx regclass, qexpr text, qvec text, lim int)
RETURNS TABLE (
    index_used boolean,
    like_heap boolean,
    id_current boolean,
    id_reason text,
    fb_count bigint,
    fb_reason text,
    intent_left boolean,
    answer text
) LANGUAGE plpgsql AS $$
DECLARE
    q text := format(
        'SELECT string_agg(id::text, '','' ORDER BY d, id) FROM '
        '(SELECT id, %s <-> %L::vector AS d FROM %I ORDER BY %s <-> %L::vector LIMIT %s) s',
        qexpr, qvec, tbl, qexpr, qvec, lim);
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

    intent_left := (pg_stat_file(
        format('%s/.legacy-reindex-%s-%s',
               current_setting('cuvs.index_dir'),
               (SELECT oid FROM pg_database WHERE datname = current_database()),
               idx::oid),
        true)).size IS NOT NULL
        OR (pg_stat_file(
        format('%s/.legacy-pg-reindex-%s-%s-current',
               current_setting('cuvs.index_dir'),
               (SELECT oid FROM pg_database WHERE datname = current_database()),
               idx::oid),
        true)).size IS NOT NULL;

    RETURN NEXT;
END $$;

-- 1. Standalone SAVEPOINT REINDEX + ROLLBACK TO across legacy CAGRA (plain & expr), flat, ivfpq
CREATE TABLE lsr_cagra (id int primary key, v vector(4));
INSERT INTO lsr_cagra SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 100) g;
CREATE INDEX lsr_cagra_i ON lsr_cagra USING cagra (v vector_l2_ops);
INSERT INTO lsr_cagra VALUES (201, '[0.5,0,0,0]');
BEGIN;
SAVEPOINT sp1;
REINDEX INDEX lsr_cagra_i;
ROLLBACK TO SAVEPOINT sp1;
-- Query inside the still-open outer transaction must settle and serve via GPU.
SELECT * FROM lsr_check('lsr_cagra', 'lsr_cagra_i', 'v', '[0.5,0,0,0]', 5);
-- Sequential savepoint in the same transaction after ROLLBACK TO must also auto-recover.
SAVEPOINT sp2;
REINDEX INDEX lsr_cagra_i;
ROLLBACK TO SAVEPOINT sp2;
COMMIT;
SELECT * FROM lsr_check('lsr_cagra', 'lsr_cagra_i', 'v', '[0.5,0,0,0]', 5);

-- Expression legacy CAGRA (always legacy on both CUVS_PAGE_FORMAT=1 and =0), clean + live EXTEND row
CREATE TABLE lsr_expr (id int primary key, v vector(4));
INSERT INTO lsr_expr SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 100) g;
CREATE INDEX lsr_expr_i ON lsr_expr USING cagra (lsr_vec(v) vector_l2_ops);
BEGIN;
SAVEPOINT sp1;
REINDEX INDEX lsr_expr_i;
ROLLBACK TO SAVEPOINT sp1;
COMMIT;
SELECT * FROM lsr_check('lsr_expr', 'lsr_expr_i', 'lsr_vec(v)', '[1,0,0,0]', 5);

INSERT INTO lsr_expr VALUES (201, '[0.4,0,0,0]');
BEGIN;
SAVEPOINT sp1;
REINDEX INDEX lsr_expr_i;
ROLLBACK TO SAVEPOINT sp1;
SELECT * FROM lsr_check('lsr_expr', 'lsr_expr_i', 'lsr_vec(v)', '[0.4,0,0,0]', 5);
SAVEPOINT sp2;
REINDEX INDEX lsr_expr_i;
ROLLBACK TO SAVEPOINT sp2;
COMMIT;
SELECT * FROM lsr_check('lsr_expr', 'lsr_expr_i', 'lsr_vec(v)', '[0.4,0,0,0]', 5);

-- Flat with live .delta + .tombstone across standalone & sequential savepoint rollbacks
CREATE TABLE lsr_flat (id int primary key, v vector(4));
INSERT INTO lsr_flat SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 100) g;
CREATE INDEX lsr_flat_i ON lsr_flat USING flat (v vector_l2_ops);
INSERT INTO lsr_flat VALUES (201, '[0.5,0,0,0]');
DELETE FROM lsr_flat WHERE id = 1;
VACUUM lsr_flat;
BEGIN;
SAVEPOINT sp1;
REINDEX INDEX lsr_flat_i;
ROLLBACK TO SAVEPOINT sp1;
SELECT * FROM lsr_check('lsr_flat', 'lsr_flat_i', 'v', '[0.5,0,0,0]', 5);
SAVEPOINT sp2;
REINDEX INDEX lsr_flat_i;
ROLLBACK TO SAVEPOINT sp2;
COMMIT;
SELECT * FROM lsr_check('lsr_flat', 'lsr_flat_i', 'v', '[0.5,0,0,0]', 5);

-- IVF-PQ with live .tombstone across standalone & sequential savepoint rollbacks
CREATE TABLE lsr_ivfpq (id int primary key, v vector(4));
INSERT INTO lsr_ivfpq SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 200) g;
CREATE INDEX lsr_ivfpq_i ON lsr_ivfpq USING ivfpq (v vector_l2_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
DELETE FROM lsr_ivfpq WHERE id <= 3;
VACUUM lsr_ivfpq;
BEGIN;
SAVEPOINT sp1;
REINDEX INDEX lsr_ivfpq_i;
ROLLBACK TO SAVEPOINT sp1;
SELECT * FROM lsr_check('lsr_ivfpq', 'lsr_ivfpq_i', 'v', '[1,0,0,0]', 5);
SAVEPOINT sp2;
REINDEX INDEX lsr_ivfpq_i;
ROLLBACK TO SAVEPOINT sp2;
COMMIT;
SELECT * FROM lsr_check('lsr_ivfpq', 'lsr_ivfpq_i', 'v', '[1,0,0,0]', 5);

-- 2. Nested savepoints & RELEASE SAVEPOINT reparenting (abort outer vs commit outer)
BEGIN;
SAVEPOINT sp_outer;
SAVEPOINT sp_inner;
REINDEX INDEX lsr_flat_i;
RELEASE SAVEPOINT sp_inner;
ROLLBACK TO SAVEPOINT sp_outer;
COMMIT;
SELECT * FROM lsr_check('lsr_flat', 'lsr_flat_i', 'v', '[0.5,0,0,0]', 5);

BEGIN;
SAVEPOINT sp_outer;
SAVEPOINT sp_inner;
REINDEX INDEX lsr_expr_i;
RELEASE SAVEPOINT sp_inner;
ROLLBACK TO SAVEPOINT sp_outer;
COMMIT;
SELECT * FROM lsr_check('lsr_expr', 'lsr_expr_i', 'lsr_vec(v)', '[0.4,0,0,0]', 5);

BEGIN;
SAVEPOINT sp_rel;
REINDEX INDEX lsr_ivfpq_i;
RELEASE SAVEPOINT sp_rel;
ROLLBACK;
SELECT * FROM lsr_check('lsr_ivfpq', 'lsr_ivfpq_i', 'v', '[1,0,0,0]', 5);

-- RELEASE SAVEPOINT + COMMIT applies the new generation cleanly
BEGIN;
SAVEPOINT sp_commit;
REINDEX INDEX lsr_ivfpq_i;
RELEASE SAVEPOINT sp_commit;
COMMIT;
SELECT * FROM lsr_check('lsr_ivfpq', 'lsr_ivfpq_i', 'v', '[1,0,0,0]', 5);

-- 3. Active nested / duplicate REINDEX of same index stays refused with 0A000;
--    distinct indexes in outer + savepoint resolve independently.
BEGIN;
SAVEPOINT sp1;
REINDEX INDEX lsr_flat_i;
SAVEPOINT sp2;
\set ON_ERROR_STOP off
REINDEX INDEX lsr_flat_i;
\set nested_st :SQLSTATE
\set ON_ERROR_STOP on
ROLLBACK TO SAVEPOINT sp2;
ROLLBACK TO SAVEPOINT sp1;
COMMIT;
SELECT :'nested_st' = '0A000' AS nested_active_0a000;
SELECT * FROM lsr_check('lsr_flat', 'lsr_flat_i', 'v', '[0.5,0,0,0]', 5);

BEGIN;
SAVEPOINT sp1;
REINDEX INDEX lsr_expr_i;
RELEASE SAVEPOINT sp1;
\set ON_ERROR_STOP off
REINDEX INDEX lsr_expr_i;
\set after_rel_st :SQLSTATE
\set ON_ERROR_STOP on
ROLLBACK;
SELECT :'after_rel_st' = '0A000' AS after_release_dup_0a000;
SELECT * FROM lsr_check('lsr_expr', 'lsr_expr_i', 'lsr_vec(v)', '[0.4,0,0,0]', 5);

-- Two distinct indexes: outer REINDEX commits while savepoint REINDEX rolls back
BEGIN;
REINDEX INDEX lsr_flat_i;
SAVEPOINT sp_other;
REINDEX INDEX lsr_ivfpq_i;
ROLLBACK TO SAVEPOINT sp_other;
COMMIT;
SELECT * FROM lsr_check('lsr_flat', 'lsr_flat_i', 'v', '[0.5,0,0,0]', 5);
SELECT * FROM lsr_check('lsr_ivfpq', 'lsr_ivfpq_i', 'v', '[1,0,0,0]', 5);

-- 4. Outer CREATE INDEX + SAVEPOINT REINDEX + ROLLBACK TO + COMMIT
BEGIN;
CREATE TABLE lsr_new (id int primary key, v vector(4));
INSERT INTO lsr_new SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 60) g;
CREATE INDEX lsr_new_i ON lsr_new USING flat (v vector_l2_ops);
SAVEPOINT sp_new;
REINDEX INDEX lsr_new_i;
ROLLBACK TO SAVEPOINT sp_new;
COMMIT;
SELECT * FROM lsr_check('lsr_new', 'lsr_new_i', 'v', '[1,0,0,0]', 5);
DROP TABLE lsr_new;

-- 5. Item (2): Deferred legacy REINDEX recovery immediately followed by retry (no prior SELECT)
-- 5a. Plain CAGRA & Expression CAGRA: ROLLBACK -> immediate REINDEX, double ROLLBACK, SAVEPOINT REINDEX
BEGIN; REINDEX INDEX lsr_cagra_i; ROLLBACK;
REINDEX INDEX lsr_cagra_i;
SELECT * FROM lsr_check('lsr_cagra', 'lsr_cagra_i', 'v', '[0.5,0,0,0]', 5);

BEGIN; REINDEX INDEX lsr_expr_i; ROLLBACK;
REINDEX INDEX lsr_expr_i;
SELECT * FROM lsr_check('lsr_expr', 'lsr_expr_i', 'lsr_vec(v)', '[0.4,0,0,0]', 5);

-- Deferred expr CAGRA -> pending.delta INSERT -> immediate REINDEX -> ROLLBACK -> SELECT
BEGIN; REINDEX INDEX lsr_expr_i; ROLLBACK;
INSERT INTO lsr_expr VALUES (202, '[0.2,0,0,0]');
BEGIN; REINDEX INDEX lsr_expr_i; ROLLBACK;
SELECT * FROM lsr_check('lsr_expr', 'lsr_expr_i', 'lsr_vec(v)', '[0.2,0,0,0]', 5);

-- Deferred -> immediate SAVEPOINT REINDEX + ROLLBACK TO (all 3 AMs)
BEGIN; REINDEX INDEX lsr_cagra_i; ROLLBACK;
BEGIN; SAVEPOINT sp_def; REINDEX INDEX lsr_cagra_i; ROLLBACK TO SAVEPOINT sp_def; COMMIT;
SELECT * FROM lsr_check('lsr_cagra', 'lsr_cagra_i', 'v', '[0.5,0,0,0]', 5);

BEGIN; REINDEX INDEX lsr_expr_i; ROLLBACK;
BEGIN; SAVEPOINT sp_def; REINDEX INDEX lsr_expr_i; ROLLBACK TO SAVEPOINT sp_def; COMMIT;
SELECT * FROM lsr_check('lsr_expr', 'lsr_expr_i', 'lsr_vec(v)', '[0.2,0,0,0]', 5);

BEGIN; REINDEX INDEX lsr_flat_i; ROLLBACK;
BEGIN; SAVEPOINT sp_def; REINDEX INDEX lsr_flat_i; ROLLBACK TO SAVEPOINT sp_def; COMMIT;
SELECT * FROM lsr_check('lsr_flat', 'lsr_flat_i', 'v', '[0.5,0,0,0]', 5);

BEGIN; REINDEX INDEX lsr_ivfpq_i; ROLLBACK;
BEGIN; SAVEPOINT sp_def; REINDEX INDEX lsr_ivfpq_i; ROLLBACK TO SAVEPOINT sp_def; COMMIT;
SELECT * FROM lsr_check('lsr_ivfpq', 'lsr_ivfpq_i', 'v', '[1,0,0,0]', 5);

-- 5b. Deferred legacy CAGRA -> BEGIN; TRUNCATE; INSERT; ROLLBACK / COMMIT (no 55000)
BEGIN; REINDEX INDEX lsr_expr_i; ROLLBACK;
BEGIN;
TRUNCATE lsr_expr;
INSERT INTO lsr_expr VALUES (501, '[0.1,0,0,0]');
ROLLBACK;
SELECT * FROM lsr_check('lsr_expr', 'lsr_expr_i', 'lsr_vec(v)', '[0.2,0,0,0]', 5);

BEGIN; REINDEX INDEX lsr_expr_i; ROLLBACK;
BEGIN;
TRUNCATE lsr_expr;
INSERT INTO lsr_expr VALUES (501, '[0.1,0,0,0]');
COMMIT;
SELECT index_used, like_heap, id_current, intent_left, answer
FROM lsr_check('lsr_expr', 'lsr_expr_i', 'lsr_vec(v)', '[0.1,0,0,0]', 5);

DROP TABLE lsr_cagra, lsr_expr, lsr_flat, lsr_ivfpq;
DROP FUNCTION lsr_check(text, regclass, text, text, int), lsr_vec(vector);
