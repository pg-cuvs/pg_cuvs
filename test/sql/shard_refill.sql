-- Empty builds have no manifest after commit. Exercise both storage builds
-- with a legacy expression whose result has no declared dimension.
\set ECHO none
\set ON_ERROR_STOP on
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
CREATE FUNCTION sr_vec(v vector) RETURNS vector LANGUAGE plpgsql IMMUTABLE STRICT
AS $$ BEGIN RETURN v; END $$;
CREATE FUNCTION sr_locked(t regclass) RETURNS void LANGUAGE plpgsql AS $$
BEGIN
  EXECUTE format('INSERT INTO %s VALUES (999, ''[1,0,0,0]'')', t);
  RAISE EXCEPTION 'expected write lock on %', t;
EXCEPTION WHEN feature_not_supported THEN
  IF SQLERRM NOT LIKE 'pg_cuvs: sharded index % does not accept new rows' THEN RAISE; END IF;
END $$;
SET cuvs.shard_count = 2;
CREATE TABLE sr(id int, v vector(4));
CREATE INDEX sr_i ON sr USING cagra (sr_vec(v) vector_l2_ops);
RESET cuvs.shard_count;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
REINDEX INDEX sr_i;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
TRUNCATE sr;
INSERT INTO sr SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
SET cuvs.shard_count = 2;
REINDEX INDEX sr_i;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
-- Immutable generation, followed by a rollback to that generation.
REINDEX INDEX sr_i;
BEGIN;
REINDEX INDEX sr_i;
ROLLBACK;
RESET cuvs.shard_count;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
BEGIN;
TRUNCATE sr;
ROLLBACK;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
TRUNCATE sr;
INSERT INTO sr VALUES (1,'[4,0,0,0]');
COPY sr FROM STDIN;
2	[2,0,0,0]
\.
UPDATE sr SET v = '[1,0,0,0]' WHERE id = 1;
SET enable_seqscan = off;
DO $$
DECLARE plan json; ids int[];
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT id FROM sr ORDER BY sr_vec(v) <-> ''[0,0,0,0]'' LIMIT 2' INTO plan;
  SELECT ARRAY(SELECT id FROM sr ORDER BY sr_vec(v) <-> '[0,0,0,0]' LIMIT 2) INTO ids;
  IF ids <> ARRAY[1,2] OR plan::text NOT LIKE '%Seq Scan%' THEN
    RAISE EXCEPTION 'unexpected refill: % %', ids, plan;
  END IF;
END $$;
INSERT INTO sr SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(3,512) g;
SET cuvs.shard_count = 2;
REINDEX INDEX sr_i;
RESET cuvs.shard_count;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
-- A rolled-back conversion to single GPU can leave only the new
-- single-GPU sidecars. The old physical shard still rejects writes.
BEGIN;
SAVEPOINT old_shard;
SET LOCAL cuvs.shard_count = 1;
REINDEX INDEX sr_i;
ROLLBACK TO old_shard;
COMMIT;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
SET cuvs.shard_count = 2;
REINDEX INDEX sr_i;
RESET cuvs.shard_count;
-- Simulate a malformed build record, an older incompatible record and
-- a record for a different physical index. Reconnect to clear the cache.
SELECT format('%s/%s_%s.relfilenode', current_setting('cuvs.index_dir'),
 (SELECT oid FROM pg_database WHERE datname=current_database()), 'sr_i'::regclass::oid) AS rec \gset
COPY (SELECT 'bad') TO :'rec';
\c
SET client_min_messages = warning;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
COPY (SELECT '1 1') TO :'rec';
\c
SET client_min_messages = warning;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
COPY (SELECT '1 1 1 1') TO :'rec';
\c
SET client_min_messages = warning;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
DELETE FROM sr;
REINDEX INDEX sr_i;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
VACUUM FULL sr;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
DROP TABLE sr;
BEGIN;
SET LOCAL cuvs.shard_count = 2;
CREATE TEMP TABLE sr(id int, v vector(4)) ON COMMIT DELETE ROWS;
INSERT INTO sr SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
CREATE INDEX sr_i ON sr USING cagra (sr_vec(v) vector_l2_ops);
COMMIT;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
-- The next commit empties the same file again, this time with no manifest.
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
DROP TABLE sr;
-- Single-GPU CAGRA remains writable even when the writer asks for shards.
SET cuvs.shard_count = 1;
CREATE TABLE sr(id int, v vector(4));
CREATE INDEX sr_i ON sr USING cagra (sr_vec(v) vector_l2_ops);
SET cuvs.shard_count = 2;
REINDEX INDEX sr_i;
INSERT INTO sr VALUES (1,'[1,0,0,0]');
UPDATE sr SET v = '[2,0,0,0]';
INSERT INTO sr SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(2,512) g;
SET cuvs.shard_count = 1;
REINDEX INDEX sr_i;
-- A failed conversion in the other direction can leave a .shards
-- manifest for a different physical file. The single-GPU index can write.
BEGIN;
SAVEPOINT old_single;
SET LOCAL cuvs.shard_count = 2;
REINDEX INDEX sr_i;
ROLLBACK TO old_single;
COMMIT;
INSERT INTO sr VALUES (800,'[0,0,0,0]');
DELETE FROM sr;
REINDEX INDEX sr_i;
INSERT INTO sr VALUES (801,'[0,0,0,0]');
DROP TABLE sr;
DROP FUNCTION sr_locked(regclass), sr_vec(vector);
\echo shard refill checks passed
