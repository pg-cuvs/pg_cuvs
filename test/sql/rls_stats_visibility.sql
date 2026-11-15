-- rls_stats_visibility.sql — the per-index search statistics do not show a caller what a row-level
-- security policy hides from it.
--
-- pg_cuvs_gpu_search_stats() (and the view pg_stat_gpu_search over it) carries, per index, the row count
-- of the index and counters that move with every search. The number of searches a call of
-- pg_cuvs_batch_search or cuvs_filtered_knn makes depends on how many of the rows nearest to the query
-- the policy hides, so a caller the policy applies to would read that off the counters. PostgreSQL
-- withholds the statistics of a table from such a caller in pg_stats; the same rule holds here:
-- a row is shown to a role that can SELECT the table and the policy does not apply to, and to a
-- superuser or pg_monitor member (as pg_cuvs_index_status does).
--
--   rls_s_owner     owns the tables; the policy does not apply (no FORCE)
--   rls_s_alice     SELECT on both tables; the policy of the first applies
--   rls_s_nogrant   no privilege on the tables
--   rls_s_admin     BYPASSRLS, SELECT on both
--   rls_s_monitor   member of pg_monitor, no privilege on the tables
--
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.

\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP ROLE IF EXISTS rls_s_owner;
DROP ROLE IF EXISTS rls_s_alice;
DROP ROLE IF EXISTS rls_s_nogrant;
DROP ROLE IF EXISTS rls_s_admin;
DROP ROLE IF EXISTS rls_s_monitor;
RESET client_min_messages;
CREATE ROLE rls_s_owner;
CREATE ROLE rls_s_alice;
CREATE ROLE rls_s_nogrant;
CREATE ROLE rls_s_admin BYPASSRLS;
CREATE ROLE rls_s_monitor IN ROLE pg_monitor;

CREATE TABLE rls_s_pol   (id int, owner_name text, v vector(4));
CREATE TABLE rls_s_plain (id int, owner_name text, v vector(4));
INSERT INTO rls_s_pol   SELECT g, CASE WHEN g % 2 = 0 THEN 'rls_s_alice' ELSE 'rls_s_owner' END, ARRAY[g / 100.0, 0, 0, 0]::vector FROM generate_series(1, 200) g;
INSERT INTO rls_s_plain SELECT * FROM rls_s_pol;
CREATE INDEX rls_s_pol_idx   ON rls_s_pol   USING cagra (v vector_l2_ops);
CREATE INDEX rls_s_plain_idx ON rls_s_plain USING cagra (v vector_l2_ops);
ALTER TABLE rls_s_pol   OWNER TO rls_s_owner;
ALTER TABLE rls_s_plain OWNER TO rls_s_owner;
GRANT SELECT ON rls_s_pol, rls_s_plain TO rls_s_alice, rls_s_admin;
ALTER TABLE rls_s_pol ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON rls_s_pol USING (owner_name = current_user);

-- Something to count: one search of each index, by the owner.
SET ROLE rls_s_owner;
SELECT count(*) FROM pg_cuvs_batch_search('rls_s_pol'::regclass, ARRAY['[0,0,0,0]'::vector], 3);
SELECT count(*) FROM pg_cuvs_batch_search('rls_s_plain'::regclass, ARRAY['[0,0,0,0]'::vector], 3);
RESET ROLE;

CREATE TABLE rls_s_seen (caller text, via text, tbl text, n_vecs bigint, search_count bigint);
GRANT ALL ON rls_s_seen TO PUBLIC;
CREATE FUNCTION rls_s_read(p_caller text) RETURNS void LANGUAGE plpgsql AS $$
BEGIN
  EXECUTE 'SET LOCAL ROLE ' || p_caller;
  INSERT INTO rls_s_seen
    SELECT p_caller, 'function', CASE index_name WHEN 'rls_s_pol_idx' THEN 'policy' ELSE 'plain' END, n_vecs, search_count
    FROM pg_cuvs_gpu_search_stats() WHERE index_name IN ('rls_s_pol_idx', 'rls_s_plain_idx');
  BEGIN
    INSERT INTO rls_s_seen
      SELECT p_caller, 'view', CASE index_name WHEN 'rls_s_pol_idx' THEN 'policy' ELSE 'plain' END, n_vecs, search_count
      FROM pg_stat_gpu_search WHERE index_name IN ('rls_s_pol_idx', 'rls_s_plain_idx');
  EXCEPTION WHEN insufficient_privilege THEN
    INSERT INTO rls_s_seen VALUES (p_caller, 'view', 'no privilege on the view', NULL, NULL);
  END;
  RESET ROLE;
END $$;

SELECT rls_s_read(r) FROM unnest(ARRAY['rls_s_owner', 'rls_s_alice', 'rls_s_nogrant', 'rls_s_admin', 'rls_s_monitor']) r;
SELECT rls_s_read('postgres');

-- Who sees which table's statistics, through the function and through the view (the view is closed to
-- roles without a grant on it, whatever the rows).
SELECT caller, via, string_agg(tbl, ',' ORDER BY tbl) AS tables_seen
FROM rls_s_seen GROUP BY caller, via ORDER BY caller, via;

-- A caller the policy applies to sees no counter of the policy table, so it cannot count the searches of a
-- call; the owner and a superuser see them (the owner searched once, so the count is not trivially zero).
SELECT count(*) = 0 AS subject_sees_nothing_of_the_policy_table
FROM rls_s_seen WHERE caller = 'rls_s_alice' AND tbl = 'policy';
SELECT bool_and(search_count >= 1 AND n_vecs = 200) AS owner_sees_the_counters
FROM rls_s_seen WHERE caller IN ('rls_s_owner', 'postgres') AND tbl = 'policy';

-- Alice also searches, as a subject: the rounds it causes are invisible to it.
SET ROLE rls_s_alice;
SELECT count(*) AS alice_rows FROM pg_cuvs_batch_search('rls_s_pol'::regclass, ARRAY['[0,0,0,0]'::vector], 3);
SELECT count(*) AS alice_stats_rows_of_the_policy_table FROM pg_cuvs_gpu_search_stats() WHERE index_name = 'rls_s_pol_idx';
RESET ROLE;

-- ---- cleanup ----
SET client_min_messages = warning;
DROP TABLE rls_s_pol, rls_s_plain, rls_s_seen CASCADE;
DROP FUNCTION rls_s_read(text);
DROP ROLE rls_s_owner;
DROP ROLE rls_s_alice;
DROP ROLE rls_s_nogrant;
DROP ROLE rls_s_admin;
DROP ROLE rls_s_monitor;
