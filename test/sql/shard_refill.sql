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
CREATE INDEX sr_id_i ON sr (id);
CLUSTER sr USING sr_id_i;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
ALTER TABLE sr ADD COLUMN pad int;
ALTER TABLE sr ALTER COLUMN pad TYPE bigint;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
DROP TABLE sr;

-- B1 for sharded CAGRA: SET TABLESPACE + TRUNCATE + ROLLBACK (both populated
-- and empty sharded indexes), savepoint rollback, SET TABLESPACE alone, and
-- committed SET TABLESPACE + TRUNCATE.
CREATE TEMP TABLE sr_sink(t text);
COPY sr_sink FROM PROGRAM 'rm -rf /tmp/cuvs_sr_ts && mkdir -p /tmp/cuvs_sr_ts && echo made';
DROP TABLE sr_sink;
CREATE TABLESPACE sr_ts LOCATION '/tmp/cuvs_sr_ts';

SET cuvs.shard_count = 2;
CREATE TABLE sr(id int, v vector(4));
CREATE INDEX sr_i ON sr USING cagra (sr_vec(v) vector_l2_ops);
RESET cuvs.shard_count;
BEGIN;
ALTER TABLE sr SET TABLESPACE sr_ts;
TRUNCATE sr;
ROLLBACK;
DO $$ BEGIN
  IF pg_relation_size('sr_i') <> 8192 THEN
    RAISE EXCEPTION 'B1 empty shard rollback lost lock page: size=%', pg_relation_size('sr_i');
  END IF;
  PERFORM sr_locked('sr');
END $$;

TRUNCATE sr;
INSERT INTO sr SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
SET cuvs.shard_count = 2;
REINDEX INDEX sr_i;
RESET cuvs.shard_count;

BEGIN;
ALTER TABLE sr SET TABLESPACE sr_ts;
TRUNCATE sr;
ROLLBACK;
DO $$ BEGIN
  IF (SELECT count(*) FROM sr) <> 512 OR pg_relation_size('sr_i') <> 8192 THEN
    RAISE EXCEPTION 'B1 populated shard rollback failed: count=% size=%',
      (SELECT count(*) FROM sr), pg_relation_size('sr_i');
  END IF;
  PERFORM sr_locked('sr');
END $$;

BEGIN;
SAVEPOINT sp_sr_ts;
ALTER TABLE sr SET TABLESPACE sr_ts;
TRUNCATE sr;
ROLLBACK TO sp_sr_ts;
COMMIT;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;

ALTER TABLE sr SET TABLESPACE sr_ts;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;
ALTER INDEX sr_i SET TABLESPACE sr_ts;
DO $$ BEGIN PERFORM sr_locked('sr'); END $$;

BEGIN;
ALTER TABLE sr SET TABLESPACE pg_default;
TRUNCATE sr;
COMMIT;
INSERT INTO sr VALUES (1, '[1,0,0,0]');
DROP TABLE sr;

-- BEFORE TRUNCATE trigger running empty sharded CREATE and REINDEX stays locked.
CREATE TABLE sr_plain(id int);
CREATE TABLE sr_tc(id int, v vector(4));
CREATE TABLE sr_tr(id int, v vector(4));
SET cuvs.shard_count = 2;
CREATE INDEX sr_tr_i ON sr_tr USING cagra (sr_vec(v) vector_l2_ops);
RESET cuvs.shard_count;
CREATE FUNCTION sr_trig_fn() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  SET LOCAL cuvs.shard_count = 2;
  CREATE INDEX sr_tc_i ON sr_tc USING cagra (sr_vec(v) vector_l2_ops);
  REINDEX INDEX sr_tr_i;
  RETURN NULL;
END $$;
CREATE TRIGGER sr_trig BEFORE TRUNCATE ON sr_plain FOR EACH STATEMENT EXECUTE FUNCTION sr_trig_fn();
TRUNCATE sr_plain;
DO $$ BEGIN
  PERFORM sr_locked('sr_tc');
  PERFORM sr_locked('sr_tr');
END $$;
DROP TABLE sr_plain, sr_tc, sr_tr;
DROP FUNCTION sr_trig_fn();
DROP TABLESPACE sr_ts;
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
