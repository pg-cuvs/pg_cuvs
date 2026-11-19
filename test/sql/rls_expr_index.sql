-- The expressions and the predicate of an index are the table owner's functions. A call that names no expression of its own
-- (pg_cuvs_batch_search, cuvs_filtered_knn) never evaluates them, with the rights of the caller or of anybody else: the vectors the index stores
-- answer it, and where they cannot (the table pass of a call the row-level security of the table applies to), the call ends with the error 0A000 and a
-- hint. A plain column index has nothing to evaluate: its table pass reads the column of the rows the caller sees.
-- The index functions here raise when they run with ex.fail = on, so a call that evaluated them would end with their error and not the one below.
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.
\set VERBOSITY terse
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP ROLE IF EXISTS ex_alice; DROP ROLE IF EXISTS ex_owner;
RESET client_min_messages;
CREATE ROLE ex_alice;
CREATE ROLE ex_owner;
GRANT CREATE ON SCHEMA public TO ex_owner;

-- runs a statement and says how it ended: the rows it returned, or the error with its state and its hint
CREATE FUNCTION ex_try(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE n bigint; st text; msg text; h text;
BEGIN
  EXECUTE 'SELECT count(*) FROM (' || q || ') s' INTO n;
  RETURN 'ok: ' || n || ' rows';
EXCEPTION WHEN OTHERS THEN
  GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, msg = MESSAGE_TEXT, h = PG_EXCEPTION_HINT;
  RETURN 'error ' || st || ': ' || msg || ' | hint: ' || coalesce(h, '');
END $$;
GRANT EXECUTE ON FUNCTION ex_try(text) TO PUBLIC;

SET ROLE ex_owner;
CREATE FUNCTION ex_vec(v vector) RETURNS vector LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
  IF current_setting('ex.fail', true) = 'on' THEN RAISE EXCEPTION 'the index function ran as %', current_user; END IF;
  RETURN v;
END $$;
CREATE FUNCTION ex_keep(id int) RETURNS boolean LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
  IF current_setting('ex.fail', true) = 'on' THEN RAISE EXCEPTION 'the index predicate ran as %', current_user; END IF;
  RETURN id % 3 <> 0;
END $$;
-- one table whose index has an expression and a predicate, one whose index is on the column
CREATE TABLE ex_t (id int, owner_name text, v vector(4));
INSERT INTO ex_t SELECT g, CASE WHEN g % 2 = 0 THEN 'ex_alice' ELSE 'ex_other' END, ARRAY[g / 3000.0, (g % 7) / 7.0, 0, 0]::vector
  FROM generate_series(1, 3000) g;
CREATE INDEX ex_idx ON ex_t USING cagra ((ex_vec(v)) vector_l2_ops) WHERE ex_keep(id);
CREATE TABLE ex_p (id int, owner_name text, v vector(4));
INSERT INTO ex_p SELECT g, CASE WHEN g % 2 = 0 THEN 'ex_alice' ELSE 'ex_other' END, ARRAY[g / 3000.0, (g % 7) / 7.0, 0, 0]::vector
  FROM generate_series(1, 3000) g;
CREATE INDEX ex_p_idx ON ex_p USING cagra (v vector_l2_ops);
-- one with a predicate only, one with an expression only
CREATE TABLE ex_r (id int, owner_name text, v vector(4));
INSERT INTO ex_r SELECT g, CASE WHEN g % 2 = 0 THEN 'ex_alice' ELSE 'ex_other' END, ARRAY[g / 3000.0, (g % 7) / 7.0, 0, 0]::vector
  FROM generate_series(1, 3000) g;
CREATE INDEX ex_r_idx ON ex_r USING cagra (v vector_l2_ops) WHERE ex_keep(id);
CREATE TABLE ex_e (id int, owner_name text, v vector(4));
INSERT INTO ex_e SELECT g, CASE WHEN g % 2 = 0 THEN 'ex_alice' ELSE 'ex_other' END, ARRAY[g / 3000.0, (g % 7) / 7.0, 0, 0]::vector
  FROM generate_series(1, 3000) g;
CREATE INDEX ex_e_idx ON ex_e USING cagra ((ex_vec(v)) vector_l2_ops);
ANALYZE ex_t; ANALYZE ex_p; ANALYZE ex_r; ANALYZE ex_e;
GRANT SELECT ON ex_t, ex_p, ex_r, ex_e TO PUBLIC;
ALTER TABLE ex_t ENABLE ROW LEVEL SECURITY;
ALTER TABLE ex_p ENABLE ROW LEVEL SECURITY;
ALTER TABLE ex_r ENABLE ROW LEVEL SECURITY;
ALTER TABLE ex_e ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON ex_t USING (owner_name = current_user);
CREATE POLICY own ON ex_p USING (owner_name = current_user);
CREATE POLICY own ON ex_r USING (owner_name = current_user);
CREATE POLICY own ON ex_e USING (owner_name = current_user);
RESET ROLE;

-- a superuser: no policy applies to it, the stored vectors answer, and the owner's functions are not run with its rights
SET ex.fail = 'on';
SELECT count(*) AS rows FROM pg_cuvs_batch_search('ex_t'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 10);
SELECT count(*) AS rows FROM cuvs_filtered_knn('ex_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 10);
SELECT count(*) AS rows FROM pg_cuvs_batch_search('ex_r'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 10);
SELECT count(*) AS rows FROM pg_cuvs_batch_search('ex_e'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 10);
-- a row added to the graph: the brute-force data no longer matches, and the daemon cannot answer for the rows a policy lets the caller see
SET ex.fail = 'off';
SET ROLE ex_owner;
INSERT INTO ex_t VALUES (7000, 'ex_alice', '[0.5,0.2,0,0]');
INSERT INTO ex_p VALUES (7000, 'ex_alice', '[0.5,0.2,0,0]');
INSERT INTO ex_r VALUES (7000, 'ex_alice', '[0.5,0.2,0,0]');
INSERT INTO ex_e VALUES (7000, 'ex_alice', '[0.5,0.2,0,0]');
RESET ROLE;
SET ex.fail = 'on';

SET ROLE ex_alice;
-- an index with an expression and a predicate: the error, from the table pass; k above 1024 skips the rounds
SELECT ex_try('SELECT ctid FROM pg_cuvs_batch_search(''ex_t''::regclass, ARRAY[''[0.5,0.2,0,0]''::vector], 1100)') AS batch_search;
SELECT ex_try('SELECT ctid FROM cuvs_filtered_knn(''ex_idx''::regclass, ''[0.5,0.2,0,0]''::vector, NULL::bigint[], 1100)') AS filtered_knn;
-- a predicate only, and an expression only
SELECT ex_try('SELECT ctid FROM pg_cuvs_batch_search(''ex_r''::regclass, ARRAY[''[0.5,0.2,0,0]''::vector], 1100)') AS predicate_only;
SELECT ex_try('SELECT ctid FROM pg_cuvs_batch_search(''ex_e''::regclass, ARRAY[''[0.5,0.2,0,0]''::vector], 1100)') AS expression_only;
-- a plain column index: the rows alice sees, in the order of ORDER BY, and none a policy hides
WITH got AS (SELECT ctid FROM pg_cuvs_batch_search('ex_p'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100)),
     want AS (SELECT ctid FROM ex_p ORDER BY v <-> '[0.5,0.2,0,0]', id LIMIT 1100)
SELECT (SELECT count(*) FROM got) AS rows,
       (SELECT count(*) FROM got WHERE ctid NOT IN (SELECT ctid FROM ex_p)) AS hidden,
       (SELECT count(*) FROM got WHERE ctid IN (SELECT ctid FROM want)) AS same_as_order_by;
SELECT count(*) AS rows, count(*) FILTER (WHERE ctid NOT IN (SELECT ctid FROM ex_p)) AS hidden
  FROM cuvs_filtered_knn('ex_p_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 1100);
RESET ROLE;

-- a table and a schema whose names need quoting, with a plain column index: nothing of the names is put into a query
DO $$ BEGIN EXECUTE format('GRANT CREATE ON DATABASE %I TO ex_owner', current_database()); END $$;
SET ex.fail = 'off';
SET ROLE ex_owner;
CREATE SCHEMA "Ex S;""x";
CREATE TABLE "Ex S;""x"."T;--""y" (id int, owner_name text, "V;'z" vector(4));
INSERT INTO "Ex S;""x"."T;--""y" SELECT g, CASE WHEN g % 2 = 0 THEN 'ex_alice' ELSE 'ex_other' END, ARRAY[g / 3000.0, 0, 0, 0]::vector FROM generate_series(1, 3000) g;
CREATE INDEX ex_q ON "Ex S;""x"."T;--""y" USING cagra ("V;'z" vector_l2_ops);
GRANT USAGE ON SCHEMA "Ex S;""x" TO PUBLIC;
GRANT SELECT ON "Ex S;""x"."T;--""y" TO PUBLIC;
ALTER TABLE "Ex S;""x"."T;--""y" ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON "Ex S;""x"."T;--""y" USING (owner_name = current_user);
INSERT INTO "Ex S;""x"."T;--""y" VALUES (7000, 'ex_alice', '[0.5,0,0,0]');
RESET ROLE;
SET ROLE ex_alice;
SELECT count(*) AS rows, count(*) FILTER (WHERE ctid NOT IN (SELECT ctid FROM "Ex S;""x"."T;--""y")) AS hidden
  FROM pg_cuvs_batch_search('"Ex S;""x"."T;--""y"'::regclass, ARRAY['[0.5,0,0,0]'::vector], 1100);
RESET ROLE;
DROP SCHEMA "Ex S;""x" CASCADE;
DO $$ BEGIN EXECUTE format('REVOKE CREATE ON DATABASE %I FROM ex_owner', current_database()); END $$;
RESET ex.fail;
DROP TABLE ex_t, ex_p, ex_r, ex_e;
DROP FUNCTION ex_vec(vector), ex_keep(int), ex_try(text);
REVOKE CREATE ON SCHEMA public FROM ex_owner;
DROP ROLE ex_alice; DROP ROLE ex_owner;
