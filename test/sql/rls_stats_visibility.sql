-- rls_stats_visibility.sql — the statistics functions and views show a caller only what it may see.
--
-- pg_cuvs_gpu_search_stats(), pg_cuvs_gpu_fallback_stats() and pg_cuvs_gpu_shard_stats() carry, per index,
-- counters that move with every search, and (search stats) the row count of the index. The number of
-- searches a call of pg_cuvs_batch_search or cuvs_filtered_knn makes depends on how many of the rows
-- nearest to the query a row-level security policy hides, so a caller the policy applies to would read
-- that off the counters. PostgreSQL withholds the statistics of a table from such a caller in pg_stats;
-- the same rule holds here, with one more group that sees everything:
--
--   a superuser, a member of pg_monitor, a member of pg_read_all_stats    every row
--   any other role                                                        the rows of indexes whose table it
--                                                                         can SELECT and to which the table's
--                                                                         policy does not apply
--   daemon-wide totals (pg_cuvs_gpu_cache_stats, the view pg_stat_gpu_cache)   the first group only
--
-- pg_cuvs_index_status() and pg_cuvs_build_status() filter by ownership and by the same policy test;
-- pg_cuvs_memory_status() is a daemon-wide total: rows for the first group, no row (no error) for the rest.
-- The four views are readable by every role (they only wrap the functions).
--
--   rls_s_owner     owns the two tables; the policy does not apply (no FORCE)
--   rls_s_fowner    owns a third table with FORCE ROW LEVEL SECURITY: the policy applies to its owner
--   rls_s_alice     SELECT on both tables; the policy of the first applies
--   rls_s_selonly   SELECT on the table without a policy only
--   rls_s_nogrant   no privilege on the tables
--   rls_s_admin     BYPASSRLS, SELECT on both
--   rls_s_monitor   member of pg_monitor, no privilege on the tables
--   rls_s_readall   member of pg_read_all_stats, no privilege on the tables
--   rls_s_super     superuser
--
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.

\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP ROLE IF EXISTS rls_s_owner;
DROP ROLE IF EXISTS rls_s_fowner;
DROP ROLE IF EXISTS rls_s_alice;
DROP ROLE IF EXISTS rls_s_selonly;
DROP ROLE IF EXISTS rls_s_nogrant;
DROP ROLE IF EXISTS rls_s_admin;
DROP ROLE IF EXISTS rls_s_monitor;
DROP ROLE IF EXISTS rls_s_readall;
DROP ROLE IF EXISTS rls_s_super;
RESET client_min_messages;
CREATE ROLE rls_s_owner;
CREATE ROLE rls_s_fowner;
CREATE ROLE rls_s_alice;
CREATE ROLE rls_s_selonly;
CREATE ROLE rls_s_nogrant;
CREATE ROLE rls_s_admin BYPASSRLS;
CREATE ROLE rls_s_monitor IN ROLE pg_monitor;
CREATE ROLE rls_s_readall IN ROLE pg_read_all_stats;
CREATE ROLE rls_s_super SUPERUSER;

CREATE TABLE rls_s_pol   (id int, owner_name text, v vector(4));
CREATE TABLE rls_s_plain (id int, owner_name text, v vector(4));
INSERT INTO rls_s_pol   SELECT g, CASE WHEN g % 2 = 0 THEN 'rls_s_alice' ELSE 'rls_s_owner' END, ARRAY[g / 100.0, 0, 0, 0]::vector FROM generate_series(1, 200) g;
INSERT INTO rls_s_plain SELECT * FROM rls_s_pol;
CREATE TABLE rls_s_force (id int, owner_name text, v vector(4));
INSERT INTO rls_s_force SELECT * FROM rls_s_pol;
CREATE INDEX rls_s_pol_idx   ON rls_s_pol   USING cagra (v vector_l2_ops);
CREATE INDEX rls_s_plain_idx ON rls_s_plain USING cagra (v vector_l2_ops);
CREATE INDEX rls_s_force_idx ON rls_s_force USING cagra (v vector_l2_ops);
ALTER TABLE rls_s_pol   OWNER TO rls_s_owner;
ALTER TABLE rls_s_plain OWNER TO rls_s_owner;
ALTER TABLE rls_s_force OWNER TO rls_s_fowner;
GRANT SELECT ON rls_s_pol, rls_s_force TO rls_s_alice, rls_s_admin;
GRANT SELECT ON rls_s_plain TO rls_s_alice, rls_s_admin, rls_s_selonly;
ALTER TABLE rls_s_pol ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON rls_s_pol USING (owner_name = current_user);
ALTER TABLE rls_s_force ENABLE ROW LEVEL SECURITY;
ALTER TABLE rls_s_force FORCE ROW LEVEL SECURITY;
CREATE POLICY own ON rls_s_force USING (owner_name = current_user);

CREATE FUNCTION pg_temp._rls_s_plan(q text) RETURNS SETOF text
LANGUAGE plpgsql AS $$
DECLARE line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
        IF line !~ '^\s*Disabled: true$' THEN RETURN NEXT line; END IF;
    END LOOP;
END $$;
GRANT EXECUTE ON FUNCTION pg_temp._rls_s_plan(text) TO PUBLIC;

-- Something to count: one search and one planner fallback of each index.
SET ROLE rls_s_owner;
SELECT count(*) FROM pg_cuvs_batch_search('rls_s_pol'::regclass, ARRAY['[0,0,0,0]'::vector], 3);
SELECT count(*) FROM pg_cuvs_batch_search('rls_s_plain'::regclass, ARRAY['[0,0,0,0]'::vector], 3);
SET enable_cuvs = off; SET enable_seqscan = off;
SELECT pg_temp._rls_s_plan('SELECT id FROM rls_s_pol ORDER BY v <-> ''[1,0,0,0]'' LIMIT 3') AS "QUERY PLAN";
SELECT pg_temp._rls_s_plan('SELECT id FROM rls_s_plain ORDER BY v <-> ''[1,0,0,0]'' LIMIT 3') AS "QUERY PLAN";
RESET enable_cuvs; RESET enable_seqscan;
SET ROLE rls_s_fowner;
SELECT count(*) FROM pg_cuvs_batch_search('rls_s_force'::regclass, ARRAY['[0,0,0,0]'::vector], 3);
RESET ROLE;

-- Page-format builds must record page_rls for the FORCE RLS fallback above;
-- legacy builds use the daemon RLS path and record no fallback. Binding this
-- directly to pg_relation_size prevents alternate expected-file matching from
-- masking a missing page_rls entry.
SELECT (pg_relation_size('rls_s_force_idx', 'main') > 0) =
       EXISTS (SELECT FROM pg_stat_gpu_fallback
               WHERE index_oid = 'rls_s_force_idx'::regclass
                 AND last_reason = 'page_rls')
       AS force_rls_fallback_matches_format;

CREATE TABLE rls_s_seen (caller text, source text, what text);
GRANT ALL ON rls_s_seen TO PUBLIC;
CREATE FUNCTION rls_s_name(i oid) RETURNS text LANGUAGE sql STABLE AS
$$ SELECT CASE i WHEN 'rls_s_pol_idx'::regclass THEN 'policy' WHEN 'rls_s_plain_idx'::regclass THEN 'plain'
                 WHEN 'rls_s_force_idx'::regclass THEN 'force' END $$;

-- What one caller reads through each function and each view.
CREATE FUNCTION rls_s_read(p_caller text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE s text; n bigint;
BEGIN
  EXECUTE 'SET LOCAL ROLE ' || p_caller;
  INSERT INTO rls_s_seen
    SELECT p_caller, 'search_stats()', coalesce(string_agg(rls_s_name(index_oid), ',' ORDER BY rls_s_name(index_oid)), '-')
    FROM pg_cuvs_gpu_search_stats() WHERE rls_s_name(index_oid) IS NOT NULL;
  INSERT INTO rls_s_seen
    SELECT p_caller, 'fallback_stats()', coalesce(string_agg(rls_s_name(index_oid), ',' ORDER BY rls_s_name(index_oid)), '-')
    FROM pg_cuvs_gpu_fallback_stats() WHERE rls_s_name(index_oid) IS NOT NULL;
  INSERT INTO rls_s_seen
    SELECT p_caller, 'view pg_stat_gpu_search', coalesce(string_agg(rls_s_name(index_oid), ',' ORDER BY rls_s_name(index_oid)), '-')
    FROM pg_stat_gpu_search WHERE rls_s_name(index_oid) IS NOT NULL;
  INSERT INTO rls_s_seen
    SELECT p_caller, 'view pg_stat_gpu_fallback', coalesce(string_agg(rls_s_name(index_oid), ',' ORDER BY rls_s_name(index_oid)), '-')
    FROM pg_stat_gpu_fallback WHERE rls_s_name(index_oid) IS NOT NULL;
  INSERT INTO rls_s_seen
    SELECT p_caller, 'index_status()', coalesce(string_agg(rls_s_name(i.index_oid), ',' ORDER BY rls_s_name(i.index_oid)), '-')
    FROM (SELECT s.index_name::regclass::oid AS index_oid FROM pg_cuvs_index_status() s WHERE s.index_name IS NOT NULL) i
    WHERE rls_s_name(i.index_oid) IS NOT NULL;
  SELECT count(*) INTO n FROM pg_cuvs_memory_status();
  INSERT INTO rls_s_seen VALUES (p_caller, 'memory_status()', CASE WHEN n > 0 THEN 'rows' ELSE 'none' END);
  SELECT count(*) INTO n FROM pg_stat_gpu_cache;
  INSERT INTO rls_s_seen VALUES (p_caller, 'view pg_stat_gpu_cache', CASE WHEN n > 0 THEN 'rows' ELSE 'none' END);
  SELECT count(*) INTO n FROM pg_cuvs_gpu_cache_stats();
  INSERT INTO rls_s_seen VALUES (p_caller, 'cache_stats()', CASE WHEN n > 0 THEN 'rows' ELSE 'none' END);
  SELECT count(*) INTO n FROM pg_stat_gpu_shards;
  INSERT INTO rls_s_seen VALUES (p_caller, 'view pg_stat_gpu_shards', 'readable');
  RESET ROLE;
END $$;

SELECT rls_s_read(r) FROM unnest(ARRAY['rls_s_owner', 'rls_s_fowner', 'rls_s_alice', 'rls_s_selonly', 'rls_s_nogrant', 'rls_s_admin',
                                       'rls_s_monitor', 'rls_s_readall', 'rls_s_super']) r;

-- Who sees which table's statistics.
SELECT caller, source, what FROM rls_s_seen ORDER BY caller, source;

-- A caller the policy applies to sees no counter of the policy table, so it cannot count the searches of a
-- call; the owner and a superuser see them (the owner searched once, so the count is not trivially zero).
SELECT count(*) = 0 AS subject_sees_nothing_of_the_policy_table
FROM rls_s_seen WHERE caller = 'rls_s_alice' AND what LIKE '%policy%';
SELECT bool_and(n_vecs = 200 AND search_count >= 1) AS owner_sees_the_counters
FROM pg_cuvs_gpu_search_stats() WHERE index_name = 'rls_s_pol_idx';

-- Alice also searches, as a subject: the rounds it causes are invisible to it.
SET ROLE rls_s_alice;
SELECT count(*) AS alice_rows FROM pg_cuvs_batch_search('rls_s_pol'::regclass, ARRAY['[0,0,0,0]'::vector], 3);
SELECT count(*) AS alice_stats_rows_of_the_policy_table FROM pg_cuvs_gpu_search_stats() WHERE index_name = 'rls_s_pol_idx';
RESET ROLE;

-- ---- cleanup ----
SET client_min_messages = warning;
DROP TABLE rls_s_pol, rls_s_plain, rls_s_force, rls_s_seen CASCADE;
DROP FUNCTION rls_s_read(text), rls_s_name(oid);
DROP ROLE rls_s_owner;
DROP ROLE rls_s_fowner;
DROP ROLE rls_s_alice;
DROP ROLE rls_s_selonly;
DROP ROLE rls_s_nogrant;
DROP ROLE rls_s_admin;
DROP ROLE rls_s_monitor;
DROP ROLE rls_s_readall;
DROP ROLE rls_s_super;
