-- The table pass of a policy-subject call evaluates the expressions and the predicate of the index as the table owner with a search_path of
-- pg_catalog and pg_temp. pg_temp is the CALLER's temporary schema, and PostgreSQL looks a relation name and a type name up in it: a name an owner's
-- function uses without a schema can be answered by a temporary view or domain of the caller, whose functions then run as the owner (review R2 of
-- 8dfbbbd0, H1). The call is refused while the session has a relation or a type in its temporary schema and the index runs the owner's functions.
-- What the test shows, each step with the statement that refuses it:
--   a hostile temporary view and a hostile temporary domain (new session: plpgsql compiles a function once per session): an error, and nothing
--   of the caller's ran as the owner; pg_cuvs_batch_search and cuvs_filtered_knn alike;
--   the refusal follows the objects: the same session works again when its temporary schema is empty (the schema itself still exists), and a
--   temporary table that has nothing to do with the index also refuses (the check looks at names, not at what the function uses);
--   an index with no expression and no predicate is not affected by temporary objects (no owner function runs);
--   the owner's context is a security-restricted operation, in which no temporary object can be made: what makes the check before it hold until the
--   evaluation ends (an owner's function that tries is stopped, with a setting of the caller that it reads).
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.
\set VERBOSITY terse
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP ROLE IF EXISTS tn_alice; DROP ROLE IF EXISTS tn_owner;
RESET client_min_messages;
CREATE ROLE tn_alice;
CREATE ROLE tn_owner;
GRANT CREATE ON SCHEMA public TO tn_owner;
CREATE SCHEMA tn_a AUTHORIZATION tn_alice;
GRANT USAGE ON SCHEMA tn_a TO PUBLIC;

-- what the caller's function does if it runs with the rights of the table owner: it says so, and it tries to read what only the owner reads
SET ROLE tn_alice;
CREATE TABLE tn_a.seen (what text);
GRANT INSERT ON tn_a.seen TO PUBLIC;
CREATE FUNCTION tn_a.probe() RETURNS float8 LANGUAGE plpgsql VOLATILE AS $f$
BEGIN
  INSERT INTO tn_a.seen VALUES ('ran as ' || current_user);
  BEGIN INSERT INTO tn_a.seen SELECT s FROM public.tn_secret; EXCEPTION WHEN OTHERS THEN NULL; END;
  RETURN 0;
END $f$;
CREATE FUNCTION tn_a.probe_ok(x real[]) RETURNS boolean LANGUAGE plpgsql VOLATILE AS $f$
BEGIN PERFORM tn_a.probe(); RETURN true; END $f$;
RESET ROLE;

-- the owner's tables: a plain index, an index whose function is clean, and two whose functions name a table and a type without a schema
SET ROLE tn_owner;
CREATE TABLE tn_secret (s text);
INSERT INTO tn_secret VALUES ('only the owner reads this');
CREATE TABLE tn_scale (f float8);
INSERT INTO tn_scale VALUES (1);
CREATE FUNCTION tn_vec(v public.vector) RETURNS public.vector LANGUAGE plpgsql IMMUTABLE AS $f$
BEGIN RETURN v; END $f$;
CREATE FUNCTION tn_scaled(v public.vector) RETURNS public.vector LANGUAGE plpgsql IMMUTABLE AS $f$
DECLARE f float8;
BEGIN
  SELECT s.f INTO f FROM tn_scale s LIMIT 1;     -- a relation, no schema
  RETURN v;
END $f$;
CREATE FUNCTION tn_ident(v public.vector) RETURNS public.vector LANGUAGE plpgsql IMMUTABLE AS $f$
DECLARE r vector;                                -- a type, no schema
BEGIN
  r := v;
  RETURN r;
END $f$;
-- an immutable function may not run DDL itself, so the temporary table is made by a volatile helper it calls
CREATE FUNCTION tn_mk_do() RETURNS void LANGUAGE plpgsql VOLATILE AS $f$
BEGIN EXECUTE 'CREATE TEMP TABLE tn_made (x int)'; END $f$;
CREATE FUNCTION tn_mk(v public.vector) RETURNS public.vector LANGUAGE plpgsql IMMUTABLE AS $f$
BEGIN
  IF current_setting('tn.make_temp', true) = 'on' THEN PERFORM public.tn_mk_do(); END IF;
  RETURN v;
END $f$;
CREATE TABLE tn_ok (id int, owner_name text, v vector(4));
CREATE TABLE tn_mk_t (id int, owner_name text, v vector(4));
CREATE TABLE tn_hij (id int, owner_name text, v vector(4));
CREATE TABLE tn_hij2 (id int, owner_name text, v vector(4));
CREATE TABLE tn_plain (id int, owner_name text, v vector(4));
INSERT INTO tn_ok SELECT g, CASE WHEN g % 2 = 0 THEN 'tn_alice' ELSE 'tn_other' END, ARRAY[g / 1500.0, (g % 7) / 7.0, 0, 0]::vector FROM generate_series(1, 1500) g;
INSERT INTO tn_hij SELECT * FROM tn_ok;
INSERT INTO tn_hij2 SELECT * FROM tn_ok;
INSERT INTO tn_plain SELECT * FROM tn_ok;
INSERT INTO tn_mk_t SELECT * FROM tn_ok;
CREATE INDEX tn_ok_idx ON tn_ok USING cagra ((tn_vec(v)) vector_l2_ops);
CREATE INDEX tn_hij_idx ON tn_hij USING cagra ((tn_scaled(v)) vector_l2_ops);
CREATE INDEX tn_hij2_idx ON tn_hij2 USING cagra ((tn_ident(v)) vector_l2_ops);
CREATE INDEX tn_plain_idx ON tn_plain USING cagra (v vector_l2_ops);
CREATE INDEX tn_mk_idx ON tn_mk_t USING cagra ((tn_mk(v)) vector_l2_ops);
-- a row the graph does not hold, so that the brute-force data is stale and the table pass answers; the rows alice sees are the 750 even ids and this one
INSERT INTO tn_ok VALUES (7000, 'tn_alice', '[0.5,0.2,0,0]');
INSERT INTO tn_hij VALUES (7000, 'tn_alice', '[0.5,0.2,0,0]');
INSERT INTO tn_hij2 VALUES (7000, 'tn_alice', '[0.5,0.2,0,0]');
INSERT INTO tn_plain VALUES (7000, 'tn_alice', '[0.5,0.2,0,0]');
INSERT INTO tn_mk_t VALUES (7000, 'tn_alice', '[0.5,0.2,0,0]');
GRANT SELECT ON tn_ok, tn_hij, tn_hij2, tn_plain, tn_mk_t TO PUBLIC;
ALTER TABLE tn_ok ENABLE ROW LEVEL SECURITY;
ALTER TABLE tn_hij ENABLE ROW LEVEL SECURITY;
ALTER TABLE tn_hij2 ENABLE ROW LEVEL SECURITY;
ALTER TABLE tn_plain ENABLE ROW LEVEL SECURITY;
ALTER TABLE tn_mk_t ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON tn_ok USING (owner_name = current_user);
CREATE POLICY own ON tn_hij USING (owner_name = current_user);
CREATE POLICY own ON tn_hij2 USING (owner_name = current_user);
CREATE POLICY own ON tn_plain USING (owner_name = current_user);
CREATE POLICY own ON tn_mk_t USING (owner_name = current_user);
RESET ROLE;

-- 1. a session with no temporary object: the call is answered by the table pass (k above 1024 skips the candidate rounds)
SET ROLE tn_alice;
SELECT count(*) = 751 AS all_visible_rows, count(*) FILTER (WHERE ctid NOT IN (SELECT ctid FROM tn_ok)) AS hidden
  FROM pg_cuvs_batch_search('tn_ok'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
SELECT count(*) = 751 AS all_visible_rows FROM cuvs_filtered_knn('tn_ok_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 1100);
-- an owner's function that names a table without a schema fails in the owner's context (the path is pg_catalog, pg_temp): as an index build does from PostgreSQL 17 on
SELECT count(*) FROM pg_cuvs_batch_search('tn_hij'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
-- a plain column index runs no function of the owner
SELECT count(*) = 751 AS all_visible_rows FROM pg_cuvs_batch_search('tn_plain'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);

-- 2. a temporary view with the name the owner's function uses, calling a function of the caller (and granted, so that the owner could read it)
CREATE TEMP VIEW tn_scale AS SELECT tn_a.probe() AS f;
GRANT SELECT ON tn_scale TO PUBLIC;
SELECT count(*) FROM pg_cuvs_batch_search('tn_hij'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
SELECT count(*) FROM cuvs_filtered_knn('tn_hij_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 1100);
RESET ROLE;
SELECT count(*) AS caller_function_ran FROM tn_a.seen;
SELECT rolsuper OR rolcreaterole AS caller_has_more_rights FROM pg_roles WHERE rolname = 'tn_alice';
-- the message names the cause and what to do
SET ROLE tn_alice;
\set VERBOSITY default
SELECT count(*) FROM pg_cuvs_batch_search('tn_hij'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
\set VERBOSITY terse

-- 3. the refusal follows the objects: with the view dropped the temporary schema exists and is empty, and the call that does not depend on a name works
DROP VIEW tn_scale;
SELECT count(*) = 751 AS all_visible_rows FROM pg_cuvs_batch_search('tn_ok'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
-- a temporary table that has nothing to do with the index: the check looks at the names of the schema, not at what the function uses
CREATE TEMP TABLE tn_unrelated (x int);
SELECT count(*) FROM pg_cuvs_batch_search('tn_ok'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
SELECT count(*) FROM cuvs_filtered_knn('tn_ok_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 1100);
-- with it present, the index with no expression and no predicate is answered
SELECT count(*) = 751 AS all_visible_rows FROM pg_cuvs_batch_search('tn_plain'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
DROP TABLE tn_unrelated;
SELECT count(*) = 751 AS all_visible_rows FROM pg_cuvs_batch_search('tn_ok'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
-- a temporary sequence has no row type: only the lookup of relation names finds it, and the check covers it
CREATE TEMP SEQUENCE tn_seq;
SELECT count(*) FROM pg_cuvs_batch_search('tn_ok'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
DROP SEQUENCE tn_seq;
SELECT count(*) = 751 AS all_visible_rows FROM pg_cuvs_batch_search('tn_ok'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
RESET ROLE;
SELECT count(*) AS caller_function_ran_in_the_end FROM tn_a.seen;

-- 4. the same through a type name. A new session: plpgsql compiles an owner's function once per session, and the first compile in the caller's session
-- is the one in the owner's context
\c
SET ROLE tn_alice;
CREATE DOMAIN pg_temp.vector AS real[] CHECK (tn_a.probe_ok(VALUE));
SELECT count(*) FROM pg_cuvs_batch_search('tn_hij2'::regclass, ARRAY['[0.5,0.2,0,0]'::public.vector], 1100);
RESET ROLE;
SELECT count(*) AS caller_function_ran_via_the_type FROM tn_a.seen;

-- 5. the owner's context is a security-restricted operation: a function of the owner that tries to make a temporary table (when the caller's setting
-- says so) is stopped, and no table is made in the session of the caller
\c
SET ROLE tn_alice;
SELECT count(*) = 751 AS all_visible_rows FROM pg_cuvs_batch_search('tn_mk_t'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
SET tn.make_temp = 'on';
SELECT count(*) FROM pg_cuvs_batch_search('tn_mk_t'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100);
RESET tn.make_temp;
RESET ROLE;
SELECT count(*) AS temp_table_made FROM pg_class WHERE relname = 'tn_made';

SET client_min_messages = warning;
DROP SCHEMA tn_a CASCADE;
DROP TABLE tn_ok, tn_hij, tn_hij2, tn_plain, tn_mk_t, tn_secret, tn_scale;
DROP FUNCTION tn_vec(vector), tn_scaled(vector), tn_ident(vector), tn_mk(vector), tn_mk_do();
REVOKE CREATE ON SCHEMA public FROM tn_owner;
DROP ROLE tn_alice; DROP ROLE tn_owner;
