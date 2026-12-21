-- Exercise a cached plan across relfilenode changes. The page build cannot
-- create a sharded plain vector index, so run that case on legacy builds.
\set ECHO none
\set ON_ERROR_STOP on
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
SET enable_seqscan = off;
SET plan_cache_mode = force_generic_plan;
CREATE FUNCTION tw_locked() RETURNS void LANGUAGE plpgsql AS $$
BEGIN
  INSERT INTO tw VALUES (0, '[0,0,0,0]');
  RAISE EXCEPTION 'expected a write lock';
EXCEPTION WHEN feature_not_supported THEN NULL;
END $$;
CREATE FUNCTION tw_check(q text, want int[]) RETURNS void LANGUAGE plpgsql AS $$
DECLARE line text; r record; got int[] := '{}'; heap boolean := false;
BEGIN
  FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
    IF line LIKE '%Seq Scan%' THEN heap := true; END IF;
  END LOOP;
  FOR r IN EXECUTE q LOOP got := array_append(got, r.id); END LOOP;
  IF NOT heap OR got <> want THEN
    RAISE EXCEPTION '% heap % got % expected %', q, heap, got, want;
  END IF;
END $$;
CREATE TABLE tw(id int, v vector(4));
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
CREATE INDEX tw_i ON tw USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
DO $$ BEGIN PERFORM tw_locked(); END $$;
PREPARE tw_plan(vector) AS SELECT id FROM tw ORDER BY v <-> $1 LIMIT 2;
DO $$ BEGIN EXECUTE 'EXECUTE tw_plan(''[0,0,0,0]'')'; END $$;
BEGIN;
TRUNCATE tw;
ROLLBACK;
DO $$ BEGIN PERFORM tw_locked(); END $$;
TRUNCATE tw;
INSERT INTO tw VALUES (10,'[3,0,0,0]'), (20,'[2,0,0,0]');
COPY tw FROM STDIN;
30	[4,0,0,0]
\.
UPDATE tw SET v = '[1,0,0,0]' WHERE id = 30;
DO $$ BEGIN
  PERFORM tw_check('SELECT id FROM tw ORDER BY v <-> ''[0,0,0,0]'' LIMIT 2', ARRAY[30,20]);
  PERFORM tw_check('SELECT id FROM tw ORDER BY v <-> ''[0,0,0,0]''', ARRAY[30,20,10]);
  PERFORM tw_check('SELECT id FROM tw WHERE id < 30 ORDER BY v <-> ''[0,0,0,0]'' LIMIT 2', ARRAY[20,10]);
  PERFORM tw_check('EXECUTE tw_plan(''[0,0,0,0]'')', ARRAY[30,20]);
END $$;
DEALLOCATE tw_plan;
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(100,611) g;
REINDEX INDEX tw_i;
DO $$ BEGIN PERFORM tw_locked(); END $$;
-- A rolled-back REINDEX can leave another build's record. Neither that
-- mismatch nor a malformed record is permission to refill.
BEGIN;
DELETE FROM tw WHERE id = 30;
REINDEX INDEX tw_i;
ROLLBACK;
DO $$ BEGIN PERFORM tw_locked(); END $$;
REINDEX INDEX tw_i;
SELECT format('%s/%s_%s.relfilenode', current_setting('cuvs.index_dir'),
              (SELECT oid FROM pg_database WHERE datname=current_database()), 'tw_i'::regclass::oid) AS rec \gset
SELECT format('COPY (SELECT 0) TO %L', :'rec') AS corrupt_record \gset
:corrupt_record;
\c
SET client_min_messages = warning;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
SET enable_seqscan = off;
SET plan_cache_mode = force_generic_plan;
DO $$ BEGIN PERFORM tw_locked(); END $$;
DELETE FROM tw;
REINDEX INDEX tw_i;
DO $$ BEGIN PERFORM tw_locked(); END $$;
VACUUM FULL tw;
DO $$ BEGIN PERFORM tw_locked(); END $$;
CREATE INDEX tw_id_i ON tw (id);
CLUSTER tw USING tw_id_i;
DO $$ BEGIN PERFORM tw_locked(); END $$;
ALTER TABLE tw ADD COLUMN pad int;
ALTER TABLE tw ALTER COLUMN pad TYPE bigint;
DO $$ BEGIN PERFORM tw_locked(); END $$;
DROP TABLE tw;

-- B1: ALTER TABLE SET TABLESPACE gives the heap a new relfilenode in this
-- subtransaction while leaving the index on its old physical file. A TRUNCATE
-- followed by ROLLBACK or savepoint rollback must not leak a refill marker or
-- clobber the index build; a committed TRUNCATE enables refills as usual.
CREATE TEMP TABLE tw_sink(t text);
COPY tw_sink FROM PROGRAM 'rm -rf /tmp/cuvs_tw_ts && mkdir -p /tmp/cuvs_tw_ts && echo made';
DROP TABLE tw_sink;
CREATE TABLESPACE tw_ts LOCATION '/tmp/cuvs_tw_ts';

CREATE TABLE tw(id int, v vector(4));
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
CREATE INDEX tw_i ON tw USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);

BEGIN;
ALTER TABLE tw SET TABLESPACE tw_ts;
TRUNCATE tw;
ROLLBACK;
DO $$ BEGIN
  IF (SELECT count(*) FROM tw) <> 512 OR pg_relation_size('tw_i') <> 0 THEN
    RAISE EXCEPTION 'B1 rollback left unexpected state: count=% size=%',
      (SELECT count(*) FROM tw), pg_relation_size('tw_i');
  END IF;
  PERFORM tw_locked();
END $$;

BEGIN;
SAVEPOINT sp_ts;
ALTER TABLE tw SET TABLESPACE tw_ts;
TRUNCATE tw;
ROLLBACK TO sp_ts;
COMMIT;
DO $$ BEGIN
  IF pg_relation_size('tw_i') <> 0 THEN
    RAISE EXCEPTION 'B1 savepoint rollback leaked marker: size=%', pg_relation_size('tw_i');
  END IF;
  PERFORM tw_locked();
END $$;

BEGIN;
ALTER TABLE tw SET TABLESPACE tw_ts;
TRUNCATE tw;
INSERT INTO tw VALUES (777, '[0.5,0,0,0]');
DO $$ BEGIN
  PERFORM tw_check('SELECT id FROM tw ORDER BY v <-> ''[0.5,0,0,0]'' LIMIT 1', ARRAY[777]);
END $$;
TRUNCATE tw;
ROLLBACK;
DO $$ BEGIN
  IF (SELECT count(*) FROM tw) <> 512 OR pg_relation_size('tw_i') <> 0 THEN
    RAISE EXCEPTION 'B1 same-xact/double truncate rollback failed';
  END IF;
  PERFORM tw_locked();
END $$;

-- SET TABLESPACE alone (no TRUNCATE) keeps the write lock intact.
ALTER TABLE tw SET TABLESPACE tw_ts;
DO $$ BEGIN PERFORM tw_locked(); END $$;
ALTER INDEX tw_i SET TABLESPACE tw_ts;
DO $$ BEGIN PERFORM tw_locked(); END $$;
REINDEX INDEX tw_i;
DO $$ BEGIN PERFORM tw_locked(); END $$;

-- Committed SET TABLESPACE + TRUNCATE enables refill; an already-refilling
-- table that runs SET TABLESPACE + TRUNCATE + ROLLBACK preserves its refill.
BEGIN;
ALTER TABLE tw SET TABLESPACE pg_default;
TRUNCATE tw;
COMMIT;
INSERT INTO tw VALUES (10, '[2,0,0,0]'), (20, '[1,0,0,0]');
DO $$ BEGIN
  PERFORM tw_check('SELECT id FROM tw ORDER BY v <-> ''[0,0,0,0]'' LIMIT 2', ARRAY[20,10]);
END $$;
BEGIN;
ALTER TABLE tw SET TABLESPACE tw_ts;
TRUNCATE tw;
ROLLBACK;
DO $$ BEGIN
  IF pg_relation_size('tw_i') <> 8192 THEN
    RAISE EXCEPTION 'B1 rollback lost pre-existing refill marker: size=%', pg_relation_size('tw_i');
  END IF;
END $$;
INSERT INTO tw VALUES (30, '[0.5,0,0,0]');
DO $$ BEGIN
  PERFORM tw_check('SELECT id FROM tw ORDER BY v <-> ''[0,0,0,0]'' LIMIT 2', ARRAY[30,20]);
END $$;
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(100,611) g;
REINDEX INDEX tw_i;
DO $$ BEGIN PERFORM tw_locked(); END $$;

-- Nested CREATE + SAVEPOINT + SET TABLESPACE + TRUNCATE + ROLLBACK TO + COMMIT.
BEGIN;
CREATE TABLE tw_nested(id int, v vector(4));
INSERT INTO tw_nested SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
CREATE INDEX tw_nested_i ON tw_nested USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
SAVEPOINT sp_nested;
ALTER TABLE tw_nested SET TABLESPACE tw_ts;
TRUNCATE tw_nested;
ROLLBACK TO sp_nested;
COMMIT;
DO $$ BEGIN
  INSERT INTO tw_nested VALUES (0, '[0,0,0,0]');
  RAISE EXCEPTION 'expected write lock on tw_nested';
EXCEPTION WHEN feature_not_supported THEN NULL;
END $$;
DROP TABLE tw_nested;

-- DO, PL/pgSQL function, SQL function, and CALL procedure TRUNCATE all enable refill.
CREATE FUNCTION tw_trunc_pl() RETURNS void LANGUAGE plpgsql AS $$ BEGIN TRUNCATE tw; END $$;
CREATE FUNCTION tw_trunc_sql() RETURNS void LANGUAGE sql AS $$ TRUNCATE tw; $$;
CREATE PROCEDURE tw_trunc_proc() LANGUAGE plpgsql AS $$ BEGIN TRUNCATE tw; END $$;
DO $$ BEGIN TRUNCATE tw; END $$;
INSERT INTO tw VALUES (1, '[1,0,0,0]');
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(2,512) g;
REINDEX INDEX tw_i;
DO $$ BEGIN PERFORM tw_locked(); END $$;
DO $$ BEGIN PERFORM tw_trunc_pl(); END $$;
INSERT INTO tw VALUES (1, '[1,0,0,0]');
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(2,512) g;
REINDEX INDEX tw_i;
DO $$ BEGIN PERFORM tw_locked(); END $$;
DO $$ BEGIN PERFORM tw_trunc_sql(); END $$;
INSERT INTO tw VALUES (1, '[1,0,0,0]');
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(2,512) g;
REINDEX INDEX tw_i;
DO $$ BEGIN PERFORM tw_locked(); END $$;
CALL tw_trunc_proc();
INSERT INTO tw VALUES (1, '[1,0,0,0]');
-- With track_activities=off, empty REINDEX after TRUNCATE still restores lock.
SET track_activities = off;
BEGIN;
TRUNCATE tw;
REINDEX INDEX tw_i;
COMMIT;
RESET track_activities;
DO $$ BEGIN PERFORM tw_locked(); END $$;
DROP PROCEDURE tw_trunc_proc();
DROP FUNCTION tw_trunc_pl(), tw_trunc_sql();

-- BEFORE TRUNCATE trigger running empty CREATE/REINDEX/ALTER rewrite, and a
-- failed TRUNCATE caught in EXCEPTION before empty CREATE, must stay locked.
CREATE TABLE tw_plain(id int);
CREATE TABLE tw_trig_c(id int, v vector(4));
CREATE TABLE tw_trig_r(id int, pad int, v vector(4));
CREATE INDEX tw_trig_r_i ON tw_trig_r USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
CREATE FUNCTION tw_trig_fn() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  CREATE INDEX tw_trig_c_i ON tw_trig_c USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
  REINDEX INDEX tw_trig_r_i;
  ALTER TABLE tw_trig_r ALTER COLUMN pad TYPE bigint;
  RETURN NULL;
END $$;
CREATE TRIGGER tw_trig BEFORE TRUNCATE ON tw_plain FOR EACH STATEMENT EXECUTE FUNCTION tw_trig_fn();
TRUNCATE tw_plain;
DO $$ BEGIN
  BEGIN
    INSERT INTO tw_trig_c VALUES (1, '[0,0,0,0]');
    RAISE EXCEPTION 'expected write lock on tw_trig_c';
  EXCEPTION WHEN feature_not_supported THEN NULL;
  END;
  BEGIN
    INSERT INTO tw_trig_r VALUES (1, 1, '[0,0,0,0]');
    RAISE EXCEPTION 'expected write lock on tw_trig_r';
  EXCEPTION WHEN feature_not_supported THEN NULL;
  END;
END $$;
DROP TABLE tw_plain, tw_trig_c, tw_trig_r;
DROP FUNCTION tw_trig_fn();

CREATE TABLE tw_fk_parent(id int PRIMARY KEY);
CREATE TABLE tw_fk_child(id int REFERENCES tw_fk_parent(id));
CREATE TABLE tw_after_err(id int, v vector(4));
DO $$ BEGIN
  BEGIN
    TRUNCATE tw_fk_parent;
  EXCEPTION WHEN feature_not_supported THEN NULL;
  END;
  CREATE INDEX tw_after_err_i ON tw_after_err USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
  BEGIN
    INSERT INTO tw_after_err VALUES (1, '[0,0,0,0]');
    RAISE EXCEPTION 'expected write lock on tw_after_err';
  EXCEPTION WHEN feature_not_supported THEN NULL;
  END;
END $$;
DROP TABLE tw_fk_child, tw_fk_parent, tw_after_err;
DROP TABLE tw;

BEGIN;
CREATE TEMP TABLE tw(id int, v vector(4)) ON COMMIT DELETE ROWS;
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
CREATE INDEX tw_i ON tw USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
COMMIT;
DO $$ BEGIN PERFORM tw_locked(); END $$;
DROP TABLE tw;

-- A partition's physical index follows savepoint rollback independently,
-- including after ALTER TABLE SET TABLESPACE + parent TRUNCATE + ROLLBACK.
CREATE TABLE tw(id int, v vector(4)) PARTITION BY RANGE(id);
CREATE TABLE tw_leaf PARTITION OF tw DEFAULT;
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
CREATE INDEX tw_i ON tw_leaf USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
BEGIN;
ALTER TABLE tw_leaf SET TABLESPACE tw_ts;
TRUNCATE tw;
ROLLBACK;
DO $$ BEGIN
  IF pg_relation_size('tw_i') <> 0 THEN
    RAISE EXCEPTION 'B1 partition rollback leaked marker: size=%', pg_relation_size('tw_i');
  END IF;
  PERFORM tw_locked();
END $$;
BEGIN;
SAVEPOINT keep_build;
TRUNCATE tw;
ROLLBACK TO keep_build;
DO $$ BEGIN PERFORM tw_locked(); END $$;
TRUNCATE tw;
TRUNCATE tw;
COMMIT;
INSERT INTO tw VALUES (1, '[0,0,0,0]');
DROP TABLE tw;
DROP TABLESPACE tw_ts;

SELECT current_setting('cuvs.page_resident_search', true) IS NULL AS legacy \gset
\if :legacy
SET cuvs.shard_count = 2;
CREATE TABLE tw(id int, v vector(4));
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
CREATE INDEX tw_i ON tw USING cagra (v vector_l2_ops);
DO $$ BEGIN PERFORM tw_locked(); END $$;
PREPARE tw_plan(vector) AS SELECT id FROM tw ORDER BY v <-> $1 LIMIT 2;
DO $$ BEGIN EXECUTE 'EXECUTE tw_plan(''[0,0,0,0]'')'; END $$;
BEGIN;
TRUNCATE tw;
-- The old manifest is still present before the commit-time DROP.
INSERT INTO tw VALUES (9, '[9,0,0,0]');
ROLLBACK;
DO $$ BEGIN PERFORM tw_locked(); END $$;
TRUNCATE tw;
INSERT INTO tw VALUES (10,'[3,0,0,0]'), (20,'[2,0,0,0]');
COPY (SELECT 30, '[4,0,0,0]') TO '/tmp/pg_cuvs_tw.copy';
COPY tw FROM '/tmp/pg_cuvs_tw.copy';
UPDATE tw SET v = '[1,0,0,0]' WHERE id = 30;
DO $$ BEGIN
  PERFORM tw_check('SELECT id FROM tw ORDER BY v <-> ''[0,0,0,0]'' LIMIT 2', ARRAY[30,20]);
  PERFORM tw_check('SELECT id FROM tw ORDER BY v <-> ''[0,0,0,0]''', ARRAY[30,20,10]);
  PERFORM tw_check('SELECT id FROM tw WHERE id < 30 ORDER BY v <-> ''[0,0,0,0]'' LIMIT 2', ARRAY[20,10]);
  PERFORM tw_check('EXECUTE tw_plan(''[0,0,0,0]'')', ARRAY[30,20]);
END $$;
DEALLOCATE tw_plan;
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(100,611) g;
REINDEX INDEX tw_i;
DO $$ BEGIN PERFORM tw_locked(); END $$;
DROP TABLE tw;
\endif
DROP FUNCTION tw_locked(), tw_check(text,int[]);
\echo truncate write checks passed
