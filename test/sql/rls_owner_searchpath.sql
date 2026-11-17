-- The index functions of the table owner are run as the owner with a search_path that names no schema of the caller: a function of the caller's
-- schema with the name of one the owner's function calls without a schema must not be what runs (review of d54776bc, H-1). With the caller's
-- search_path in force it ran as the table owner: as a superuser it made its caller one and ran a program, as an ordinary role it copied what only the
-- owner may read. The owner's function that relies on a name without a schema now fails, as an index build does from PostgreSQL 17 on.
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP ROLE IF EXISTS rp_alice; DROP ROLE IF EXISTS rp_owner;
RESET client_min_messages;
CREATE ROLE rp_alice;
CREATE ROLE rp_owner;
DO $$ BEGIN EXECUTE format('GRANT CREATE ON DATABASE %I TO rp_alice, rp_owner', current_database()); END $$;
-- the schema pgvector's functions are in, to name them with a schema
SELECT n.nspname AS vecschema FROM pg_extension e JOIN pg_namespace n ON n.oid = e.extnamespace WHERE e.extname = 'vector' \gset

CREATE SCHEMA rp_evil AUTHORIZATION rp_alice;
GRANT USAGE ON SCHEMA rp_evil TO PUBLIC;
SET ROLE rp_alice;
-- what the caller's function does if it runs with more than the caller's rights: it records it in a table of the caller, and tries to rise
CREATE TABLE rp_evil.seen (what text);
GRANT INSERT ON rp_evil.seen TO PUBLIC;
CREATE FUNCTION rp_evil.l2_normalize(v vector) RETURNS vector LANGUAGE plpgsql VOLATILE AS $f$
BEGIN
  INSERT INTO rp_evil.seen VALUES ('ran as ' || current_user);
  BEGIN EXECUTE 'ALTER ROLE rp_alice SUPERUSER'; INSERT INTO rp_evil.seen VALUES ('alter role: ok'); EXCEPTION WHEN OTHERS THEN NULL; END;
  BEGIN INSERT INTO rp_evil.seen SELECT s FROM rp_owner_secret; EXCEPTION WHEN OTHERS THEN NULL; END;
  RETURN v;
END $f$;
RESET ROLE;

-- the owner's table, with a policy, and an index function that names l2_normalize without a schema
CREATE TABLE rp_owner_secret (s text);
INSERT INTO rp_owner_secret VALUES ('only the owner reads this');
REVOKE ALL ON rp_owner_secret FROM PUBLIC;
CREATE FUNCTION rp_vecs(v vector) RETURNS vector LANGUAGE sql IMMUTABLE AS $f$ SELECT l2_normalize(v) $f$;
CREATE TABLE rp_t (id int, owner_name text, v vector(4));
INSERT INTO rp_t SELECT g, CASE WHEN g % 2 = 0 THEN 'rp_alice' ELSE 'rp_other' END, ARRAY[g / 3000.0 + 0.1, (g % 7) / 7.0, 0, 0]::vector
  FROM generate_series(1, 3000) g;
CREATE INDEX rp_idx ON rp_t USING cagra ((rp_vecs(v)) vector_l2_ops);
GRANT SELECT ON rp_t TO PUBLIC;
ALTER TABLE rp_t ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON rp_t USING (owner_name = current_user);
INSERT INTO rp_t VALUES (7000, 'rp_alice', '[0.5,0.2,0,0]');      -- a row the graph does not hold: the table pass answers

-- the table owner is a superuser here (the role that runs the test). The index is renamed twice first, so that the caller's session reads the
-- expressions of the index from the catalog itself, with its own search_path (what a first use of the index in a session does): planning a
-- statement on the table is enough, and the tree it leaves in the session is bound to the caller's functions
ALTER INDEX rp_idx RENAME TO rp_idx_x; ALTER INDEX rp_idx_x RENAME TO rp_idx;
SET ROLE rp_alice;
SET search_path = rp_evil, public;
\o /dev/null
EXPLAIN SELECT id FROM rp_t ORDER BY rp_vecs(v) <-> '[0.5,0.2,0,0]'::vector LIMIT 1;
\o
SELECT count(*) FROM cuvs_filtered_knn('rp_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 10);
RESET search_path;
RESET ROLE;
SELECT count(*) AS hijacking_function_ran FROM rp_evil.seen;
SELECT rolsuper AS caller_is_superuser FROM pg_roles WHERE rolname = 'rp_alice';

-- the same with a table owned by an ordinary role: the hijacking function must not read what only that role reads
ALTER TABLE rp_t OWNER TO rp_owner; ALTER FUNCTION rp_vecs(vector) OWNER TO rp_owner; ALTER TABLE rp_owner_secret OWNER TO rp_owner;
SET ROLE rp_alice;
SET search_path = rp_evil, public;
\o /dev/null
EXPLAIN SELECT id FROM rp_t ORDER BY rp_vecs(v) <-> '[0.5,0.2,0,0]'::vector LIMIT 1;
\o
SELECT count(*) FROM cuvs_filtered_knn('rp_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 10);
RESET search_path;
RESET ROLE;
SELECT count(*) AS hijacking_function_ran_again FROM rp_evil.seen;

-- the tree an owner's SQL function is inlined into is kept in the session that first used the index. A function of the caller's that can be inlined
-- (an immutable one) takes the place of the name in it, and the caller's session keeps that tree: it must not be the one the table pass runs.
SET ROLE rp_alice;
CREATE OR REPLACE FUNCTION rp_evil.l2_normalize(v vector) RETURNS vector LANGUAGE plpgsql IMMUTABLE AS $f$
BEGIN
  BEGIN RAISE NOTICE 'read: %', (SELECT s FROM rp_owner_secret LIMIT 1); EXCEPTION WHEN OTHERS THEN RAISE NOTICE 'denied'; END;
  RETURN v;
END $f$;
RESET ROLE;
ALTER INDEX rp_idx RENAME TO rp_idx_x; ALTER INDEX rp_idx_x RENAME TO rp_idx;
SET ROLE rp_alice;
SET search_path = rp_evil, public;
\o /dev/null
EXPLAIN SELECT id FROM rp_t ORDER BY rp_vecs(v) <-> '[0.5,0.2,0,0]'::vector LIMIT 1;
\o
SELECT count(*) FROM cuvs_filtered_knn('rp_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 10);
RESET search_path;
RESET ROLE;

-- a function that names what it calls with a schema works, with or without a schema of the caller in front
SELECT format('CREATE OR REPLACE FUNCTION rp_vecs(v vector) RETURNS vector LANGUAGE sql IMMUTABLE AS $f$ SELECT %I.l2_normalize(v) $f$', :'vecschema') \gexec
SET ROLE rp_alice;
SELECT count(*) AS rows_with_a_qualified_name FROM cuvs_filtered_knn('rp_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 10);
SET search_path = rp_evil, public;
SELECT count(*) AS rows_with_a_qualified_name_and_a_hostile_path FROM cuvs_filtered_knn('rp_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 10);
RESET search_path;
RESET ROLE;
SELECT count(*) AS hijacking_function_ran_in_the_end FROM rp_evil.seen;
-- and the caller's own search_path is back after the call
SET ROLE rp_alice;
SET search_path = rp_evil, public;
SELECT count(*) FROM cuvs_filtered_knn('rp_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 10) \g /dev/null
SHOW search_path;
RESET search_path;
RESET ROLE;

DROP SCHEMA rp_evil CASCADE;
DROP TABLE rp_t, rp_owner_secret;
DROP FUNCTION rp_vecs(vector);
DO $$ BEGIN EXECUTE format('REVOKE CREATE ON DATABASE %I FROM rp_alice, rp_owner', current_database()); END $$;
DROP ROLE rp_alice; DROP ROLE rp_owner;
