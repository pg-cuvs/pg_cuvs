-- The expressions and the predicate of an index are functions of the table owner; the table pass of a policy-subject call evaluates them
-- as the owner, never with the privileges of the caller (review of the branch after 5174851d, and of the same kind in #202). What the caller may see
-- is still decided by the caller's own query: nothing is returned that a policy hides, whatever the policy and the index expression are.
-- The index function fails when it runs as anybody but the owner, so a call that ran it as the caller (or as a superuser) would raise.
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP ROLE IF EXISTS ro_alice; DROP ROLE IF EXISTS ro_owner;
RESET client_min_messages;
CREATE ROLE ro_alice;
CREATE ROLE ro_owner;
GRANT CREATE ON SCHEMA public TO ro_owner;
SET ROLE ro_owner;
CREATE FUNCTION ro_vec(v vector) RETURNS vector LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
  IF current_user <> 'ro_owner' THEN RAISE EXCEPTION 'the index function ran as %', current_user; END IF;
  RETURN v;
END $$;
CREATE FUNCTION ro_keep(id int) RETURNS boolean LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
  IF current_user <> 'ro_owner' THEN RAISE EXCEPTION 'the index predicate ran as %', current_user; END IF;
  RETURN id % 3 <> 0;
END $$;
CREATE TABLE ro_t (id int, owner_name text, v vector(4));
INSERT INTO ro_t SELECT g, CASE WHEN g % 2 = 0 THEN 'ro_alice' ELSE 'ro_other' END, ARRAY[g / 3000.0, (g % 7) / 7.0, 0, 0]::vector
  FROM generate_series(1, 3000) g;
-- an index on an expression, with a predicate: both are the owner's functions
CREATE INDEX ro_idx ON ro_t USING cagra ((ro_vec(v)) vector_l2_ops) WHERE ro_keep(id);
ANALYZE ro_t;
GRANT SELECT ON ro_t TO PUBLIC;
ALTER TABLE ro_t ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON ro_t USING (owner_name = current_user);
RESET ROLE;
-- a superuser: no policy applies to it, and the owner's function is not run with its privileges (it would raise)
SELECT count(*) AS rows FROM pg_cuvs_batch_search('ro_t'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 10);
SELECT count(*) AS rows FROM cuvs_filtered_knn('ro_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 10);
-- a row added to the graph: the brute-force data is stale, and the exact pass reads the table (it evaluates the expressions, as the owner)
SET ROLE ro_owner;
INSERT INTO ro_t VALUES (7000, 'ro_alice', '[0.5,0.2,0,0]');
RESET ROLE;

SET ROLE ro_alice;
-- k above 1024 skips the rounds: the exact pass over the table; the rows are the ones alice sees, in the order of ORDER BY, among the rows the predicate keeps
WITH got AS (SELECT ctid FROM pg_cuvs_batch_search('ro_t'::regclass, ARRAY['[0.5,0.2,0,0]'::vector], 1100)),
     want AS (SELECT ctid FROM ro_t WHERE id % 3 <> 0 ORDER BY v <-> '[0.5,0.2,0,0]', id LIMIT 1100)
SELECT (SELECT count(*) FROM got) AS rows,
       (SELECT count(*) FROM got WHERE ctid NOT IN (SELECT ctid FROM ro_t)) AS hidden,
       (SELECT count(*) FROM got WHERE ctid IN (SELECT ctid FROM want)) AS same_as_order_by;
-- the same through the single-query function
SELECT count(*) AS rows, count(*) FILTER (WHERE ctid NOT IN (SELECT ctid FROM ro_t)) AS hidden
  FROM cuvs_filtered_knn('ro_idx'::regclass, '[0.5,0.2,0,0]'::vector, NULL::bigint[], 1100);
RESET ROLE;
-- a table and a schema whose names need quoting, and an index definition with quotes and a semicolon in its text: nothing of it is put into a query
DO $$ BEGIN EXECUTE format('GRANT CREATE ON DATABASE %I TO ro_owner', current_database()); END $$;
SET ROLE ro_owner;
CREATE SCHEMA "Ro S;""x";
CREATE TABLE "Ro S;""x"."T;--""y" (id int, owner_name text, "V;'z" vector(4));
INSERT INTO "Ro S;""x"."T;--""y" SELECT g, CASE WHEN g % 2 = 0 THEN 'ro_alice' ELSE 'ro_other' END, ARRAY[g / 3000.0, 0, 0, 0]::vector FROM generate_series(1, 3000) g;
CREATE INDEX ro_q ON "Ro S;""x"."T;--""y" USING cagra (("V;'z"::vector(4)) vector_l2_ops) WHERE owner_name <> 'a;b''c';
GRANT USAGE ON SCHEMA "Ro S;""x" TO PUBLIC;
GRANT SELECT ON "Ro S;""x"."T;--""y" TO PUBLIC;
ALTER TABLE "Ro S;""x"."T;--""y" ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON "Ro S;""x"."T;--""y" USING (owner_name = current_user);
INSERT INTO "Ro S;""x"."T;--""y" VALUES (7000, 'ro_alice', '[0.5,0,0,0]');
RESET ROLE;
SET ROLE ro_alice;
SELECT count(*) AS rows, count(*) FILTER (WHERE ctid NOT IN (SELECT ctid FROM "Ro S;""x"."T;--""y")) AS hidden
  FROM pg_cuvs_batch_search('"Ro S;""x"."T;--""y"'::regclass, ARRAY['[0.5,0,0,0]'::vector], 1100);
RESET ROLE;
DROP SCHEMA "Ro S;""x" CASCADE;
DO $$ BEGIN EXECUTE format('REVOKE CREATE ON DATABASE %I FROM ro_owner', current_database()); END $$;
DROP TABLE ro_t;
DROP FUNCTION ro_vec(vector), ro_keep(int);
REVOKE CREATE ON SCHEMA public FROM ro_owner;
DROP ROLE ro_alice; DROP ROLE ro_owner;
