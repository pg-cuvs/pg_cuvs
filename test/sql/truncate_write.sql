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
DROP TABLE tw;

BEGIN;
CREATE TEMP TABLE tw(id int, v vector(4)) ON COMMIT DELETE ROWS;
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
CREATE INDEX tw_i ON tw USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
COMMIT;
DO $$ BEGIN PERFORM tw_locked(); END $$;
DROP TABLE tw;

-- A partition's physical index follows savepoint rollback independently.
CREATE TABLE tw(id int, v vector(4)) PARTITION BY RANGE(id);
CREATE TABLE tw_leaf PARTITION OF tw DEFAULT;
INSERT INTO tw SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
CREATE INDEX tw_i ON tw_leaf USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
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
