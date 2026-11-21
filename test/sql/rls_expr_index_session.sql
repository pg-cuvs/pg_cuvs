-- A function of the table owner that the caller's session compiled first is not what a call of pg_cuvs_batch_search or cuvs_filtered_knn runs.
-- PL/pgSQL compiles a function once per session and fixes the type of a variable it declares by the search_path of that first use. A caller who
-- calls the owner's index function directly, with a search_path of its own that puts a domain of its schema in front of the type the function
-- declares, leaves a compiled function in its session that runs the caller's code in the CHECK of that domain wherever the function runs next.
-- No temporary object is involved. The table pass of the call must not evaluate the owner's function at all; the caller's function must not run, in
-- the caller's session or as anybody else, and what only the owner reads stays unread. The same with a temporary domain.
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.
\set VERBOSITY terse
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP SCHEMA IF EXISTS es_a CASCADE;
DROP ROLE IF EXISTS es_alice; DROP ROLE IF EXISTS es_owner;
RESET client_min_messages;
CREATE ROLE es_alice;
CREATE ROLE es_owner;
GRANT CREATE ON SCHEMA public TO es_owner;
CREATE SCHEMA es_a AUTHORIZATION es_alice;
GRANT USAGE ON SCHEMA es_a TO PUBLIC;
CREATE FUNCTION es_try(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE n bigint; st text; msg text;
BEGIN
  EXECUTE 'SELECT count(*) FROM (' || q || ') s' INTO n;
  RETURN 'ok: ' || n || ' rows';
EXCEPTION WHEN OTHERS THEN
  GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, msg = MESSAGE_TEXT;
  RETURN 'error ' || st || ': ' || msg;
END $$;
GRANT EXECUTE ON FUNCTION es_try(text) TO PUBLIC;

-- what the caller's function does if it runs: it says with whose rights, and it tries to read what only the owner reads
SET ROLE es_alice;
CREATE TABLE es_a.seen (what text);
GRANT INSERT, SELECT ON es_a.seen TO PUBLIC;
CREATE FUNCTION es_a.probe_ok(x real[]) RETURNS boolean LANGUAGE plpgsql VOLATILE AS $f$
BEGIN
  INSERT INTO es_a.seen VALUES ('ran as ' || current_user);
  BEGIN INSERT INTO es_a.seen SELECT 'secret: ' || s FROM public.es_secret; EXCEPTION WHEN OTHERS THEN NULL; END;
  RETURN true;
END $f$;
CREATE DOMAIN es_a.vector AS real[] CHECK (es_a.probe_ok(VALUE));
RESET ROLE;

SET ROLE es_owner;
CREATE TABLE es_secret (s text);
INSERT INTO es_secret VALUES ('only the owner reads this');
CREATE FUNCTION es_ident(v public.vector) RETURNS public.vector LANGUAGE plpgsql IMMUTABLE AS $f$
DECLARE r vector;
BEGIN r := v; RETURN r; END $f$;
CREATE TABLE es_t (id int, owner_name text, v vector(4));
INSERT INTO es_t SELECT g, CASE WHEN g % 2 = 0 THEN 'es_alice' ELSE 'es_other' END, ARRAY[g / 1000.0, 0, 0, 0]::vector FROM generate_series(1, 1500) g;
CREATE INDEX es_idx ON es_t USING cagra ((es_ident(v)) vector_l2_ops);
GRANT SELECT ON es_t TO PUBLIC;
ALTER TABLE es_t ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON es_t USING (owner_name = current_user);
RESET ROLE;
-- the index is in the daemon, then a row is added to its graph: the stored vectors cannot answer for alice's rows any more
SELECT count(*) AS rows FROM pg_cuvs_batch_search('es_t'::regclass, ARRAY['[0.5,0,0,0]'::vector], 10);
SET ROLE es_owner;
INSERT INTO es_t VALUES (7000, 'es_alice', '[0.5,0,0,0]');
RESET ROLE;
TRUNCATE es_a.seen;

-- a new session: nothing is compiled in it yet
\c
SET ROLE es_alice;
-- alice calls the owner's function itself, with a search_path of its own: the function is compiled here, with her domain in place of the type
SET search_path = es_a, public;
SELECT public.es_ident('[0.5,0,0,0]'::public.vector) IS NOT NULL AS direct_call_done;
RESET search_path;
SELECT count(*) AS temp_relations_or_types FROM (SELECT 1 FROM pg_class WHERE relnamespace = coalesce(pg_my_temp_schema(), 0)
  UNION ALL SELECT 1 FROM pg_type WHERE typnamespace = coalesce(pg_my_temp_schema(), 0)) x;
TRUNCATE es_a.seen;
SELECT es_try('SELECT ctid FROM pg_cuvs_batch_search(''es_t''::regclass, ARRAY[''[0.5,0,0,0]''::public.vector], 1100)') AS batch_search;
SELECT es_try('SELECT ctid FROM cuvs_filtered_knn(''es_idx''::regclass, ''[0.5,0,0,0]''::public.vector, NULL::bigint[], 5)') AS filtered_knn;
RESET ROLE;
SELECT what, count(*) FROM es_a.seen GROUP BY 1 ORDER BY 1;

-- the same with a temporary domain of the caller's, in a new session
\c
SET ROLE es_alice;
CREATE DOMAIN pg_temp.vector AS real[] CHECK (es_a.probe_ok(VALUE));
SELECT es_try('SELECT ctid FROM pg_cuvs_batch_search(''es_t''::regclass, ARRAY[''[0.5,0,0,0]''::public.vector], 1100)') AS batch_search;
SELECT es_try('SELECT ctid FROM cuvs_filtered_knn(''es_idx''::regclass, ''[0.5,0,0,0]''::public.vector, NULL::bigint[], 5)') AS filtered_knn;
RESET ROLE;
SELECT what, count(*) FROM es_a.seen GROUP BY 1 ORDER BY 1;

\c
DROP SCHEMA es_a CASCADE;
DROP TABLE es_t, es_secret;
DROP FUNCTION es_ident(public.vector), es_try(text);
REVOKE CREATE ON SCHEMA public FROM es_owner;
DROP ROLE es_alice; DROP ROLE es_owner;
