-- rls_gpu_paths.sql — row-level security and the GPU result paths.
--
-- A caller that row-level security applies to must get nothing the policy hides, through every
-- path that returns rows or evaluates a qual on rows: the SQL functions pg_cuvs_batch_search and
-- cuvs_filtered_knn (bigint[] and tid[] filters), ordinary index scans (cagra, flat, ivfpq), and
-- the two experimental CustomScan paths (CuvsFilteredScan, CuvsTransientBF), where a user function
-- in the WHERE clause must not run on a row the policy hides.
--
-- Callers per state (healthy, pending delta rows, tombstones):
--   alice, bob       policy applies
--   owner            table owner, no FORCE: policy does not apply
--   admin            BYPASSRLS: policy does not apply
--   super            superuser: policy does not apply
--   owner_force      table owner with FORCE ROW LEVEL SECURITY: policy applies
--   alice_rsoff      policy applies, row_security = off: PostgreSQL raises 42501 for an affected query
--   admin_rsoff      BYPASSRLS with row_security = off: still works
--
-- Every check below is a boolean that must be true. The checks do not depend on how a path
-- protects a caller the policy applies to (rows the policy lets through, or SQLSTATE 42501).
--
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.

\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;

-- cuvs.index_dir is the one of the cluster: the daemon reads the sidecars the backend writes there.
SET client_min_messages = warning;
DROP ROLE IF EXISTS rls_t_alice;
DROP ROLE IF EXISTS rls_t_bob;
DROP ROLE IF EXISTS rls_t_admin;
DROP ROLE IF EXISTS rls_t_owner;
RESET client_min_messages;
CREATE ROLE rls_t_owner;
CREATE ROLE rls_t_alice;
CREATE ROLE rls_t_bob;
CREATE ROLE rls_t_admin BYPASSRLS;

-- ids 1..300 along one axis; alice owns the even ids and bob the odd ones, so the nearest
-- neighbours of any query belong to both.
CREATE TABLE rls_t_docs   (id int, owner_name text, v vector(4));
CREATE TABLE rls_t_flat   (id int, owner_name text, v vector(4));
CREATE TABLE rls_t_ivf    (id int, owner_name text, v vector(4));
CREATE TABLE rls_t_noidx  (id int, owner_name text, v vector(4));
INSERT INTO rls_t_docs
SELECT g, CASE WHEN g % 2 = 0 THEN 'rls_t_alice' ELSE 'rls_t_bob' END, ARRAY[g / 1000.0, 0, 0, 0]::vector
FROM generate_series(1, 300) g;
INSERT INTO rls_t_flat  SELECT * FROM rls_t_docs;
INSERT INTO rls_t_ivf   SELECT * FROM rls_t_docs;
INSERT INTO rls_t_noidx SELECT * FROM rls_t_docs;
CREATE INDEX rls_t_docs_idx ON rls_t_docs USING cagra (v vector_l2_ops);
CREATE INDEX rls_t_flat_idx ON rls_t_flat USING flat (v vector_l2_ops);
CREATE INDEX rls_t_ivf_idx  ON rls_t_ivf  USING ivfpq (v vector_l2_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
ANALYZE rls_t_docs; ANALYZE rls_t_flat; ANALYZE rls_t_ivf; ANALYZE rls_t_noidx;

ALTER TABLE rls_t_docs   OWNER TO rls_t_owner;
ALTER TABLE rls_t_flat   OWNER TO rls_t_owner;
ALTER TABLE rls_t_ivf    OWNER TO rls_t_owner;
ALTER TABLE rls_t_noidx  OWNER TO rls_t_owner;
GRANT SELECT ON rls_t_docs, rls_t_flat, rls_t_ivf, rls_t_noidx TO PUBLIC;
ALTER TABLE rls_t_docs  ENABLE ROW LEVEL SECURITY;
ALTER TABLE rls_t_flat  ENABLE ROW LEVEL SECURITY;
ALTER TABLE rls_t_ivf   ENABLE ROW LEVEL SECURITY;
ALTER TABLE rls_t_noidx ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON rls_t_docs  USING (owner_name = current_user);
CREATE POLICY own ON rls_t_flat  USING (owner_name = current_user);
CREATE POLICY own ON rls_t_ivf   USING (owner_name = current_user);
CREATE POLICY own ON rls_t_noidx USING (owner_name = current_user);

-- Heap TIDs of the rows around the query (both owners), as the filter arguments of cuvs_filtered_knn:
-- bigint keys (block << 16 | offset, sorted) and tid values.
CREATE TABLE rls_t_keys AS
SELECT array_agg(((substring(ctid::text from '\((\d+),')::bigint << 16) | substring(ctid::text from ',(\d+)\)')::bigint)
                 ORDER BY ((substring(ctid::text from '\((\d+),')::bigint << 16) | substring(ctid::text from ',(\d+)\)')::bigint)) AS keys,
       array_agg(ctid) AS tids
FROM rls_t_docs WHERE id BETWEEN 120 AND 180;

-- The same keys by owner, for the existence-oracle checks below.
CREATE TABLE rls_t_keysets AS
SELECT owner_name, array_agg(key ORDER BY key) AS keys
FROM (SELECT owner_name,
             ((substring(ctid::text from '\((\d+),')::bigint << 16) | substring(ctid::text from ',(\d+)\)')::bigint) AS key
      FROM rls_t_docs WHERE id BETWEEN 120 AND 180) s
GROUP BY owner_name;
CREATE TABLE rls_t_keycheck (caller name, same_as_visible_only boolean, hidden_only_gives_nothing boolean);
GRANT ALL ON rls_t_keysets, rls_t_keycheck TO PUBLIC;

-- Result tables. The callers write into them, so every role may.
CREATE TABLE rls_t_res  (label text, caller name, path text, outcome text, n bigint);
CREATE TABLE rls_t_ret  (label text, caller name, path text, tid tid, owner_name text);
CREATE TABLE rls_t_seen (label text, caller name, id int);
GRANT ALL ON rls_t_keys, rls_t_res, rls_t_ret, rls_t_seen TO PUBLIC;

-- A user function that is not leakproof: it records every id it is called with.
CREATE FUNCTION rls_t_leaky(i int) RETURNS boolean LANGUAGE plpgsql AS $$
BEGIN
  INSERT INTO rls_t_seen VALUES (current_setting('rls_t.label'), current_user, i);
  RETURN true;
END $$;

CREATE FUNCTION rls_t_run(p_path text, p_sql text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE n bigint;
BEGIN
  BEGIN
    EXECUTE format('INSERT INTO rls_t_ret (label, caller, path, tid) SELECT %L, current_user, %L, t FROM (%s) s(t)',
                   current_setting('rls_t.label'), p_path, p_sql);
    GET DIAGNOSTICS n = ROW_COUNT;
    INSERT INTO rls_t_res VALUES (current_setting('rls_t.label'), current_user, p_path, 'rows', n);
  EXCEPTION WHEN OTHERS THEN
    INSERT INTO rls_t_res VALUES (current_setting('rls_t.label'), current_user, p_path, 'error ' || SQLSTATE, 0);
  END;
END $$;

-- Does the plan of p_sql contain the custom scan p_marker?
CREATE FUNCTION rls_t_plan(p_path text, p_sql text, p_marker text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE line text; found boolean := false;
BEGIN
  BEGIN
    FOR line IN EXECUTE 'EXPLAIN ' || p_sql LOOP
      IF position(p_marker in line) > 0 THEN found := true; END IF;
    END LOOP;
    INSERT INTO rls_t_res VALUES (current_setting('rls_t.label'), current_user, p_path,
                                  CASE WHEN found THEN 'custom-scan' ELSE 'no-custom-scan' END, 0);
  EXCEPTION WHEN OTHERS THEN
    INSERT INTO rls_t_res VALUES (current_setting('rls_t.label'), current_user, p_path, 'error ' || SQLSTATE, 0);
  END;
END $$;

-- Every path, as the current role.
CREATE FUNCTION rls_t_all(p_label text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
  q  text := $q$'[0.15,0,0,0]'::vector$q$;
  cs text;
  bf text;
BEGIN
  PERFORM set_config('rls_t.label', p_label, true);
  PERFORM set_config('enable_seqscan', 'off', true);
  PERFORM set_config('cuvs.max_stale_fraction', '1', true);
  PERFORM set_config('cuvs.filter_auto_threshold', '0', true);
  PERFORM set_config('cuvs.stream_bf_selectivity_threshold', '0', true);

  PERFORM rls_t_run('batch',      format('SELECT ctid FROM pg_cuvs_batch_search(%L::regclass, ARRAY[%s], 8)', 'rls_t_docs', q));
  PERFORM rls_t_run('fknn_null',  format('SELECT ctid FROM cuvs_filtered_knn(%L::regclass, %s, NULL::bigint[], 8)', 'rls_t_docs_idx', q));
  PERFORM rls_t_run('fknn_keys',  format('SELECT ctid FROM cuvs_filtered_knn(%L::regclass, %s, (SELECT keys FROM rls_t_keys), 8)', 'rls_t_docs_idx', q));
  PERFORM rls_t_run('fknn_tids',  format('SELECT ctid FROM cuvs_filtered_knn(%L::regclass, %s, (SELECT tids FROM rls_t_keys), 8)', 'rls_t_docs_idx', q));
  PERFORM rls_t_run('scan_cagra', format('SELECT ctid FROM rls_t_docs ORDER BY v <-> %s LIMIT 8', q));
  PERFORM rls_t_run('scan_flat',  format('SELECT ctid FROM rls_t_flat ORDER BY v <-> %s LIMIT 8', q));
  PERFORM rls_t_run('scan_ivf',   format('SELECT ctid FROM rls_t_ivf ORDER BY v <-> %s LIMIT 8', q));

  cs := format($f$SELECT ('(0,' || id || ')')::tid FROM rls_t_docs WHERE rls_t_leaky(id) AND id < 40 ORDER BY v <-> %s LIMIT 100$f$, q);
  PERFORM set_config('cuvs.filtered_knn_hook', 'on', true);
  PERFORM rls_t_plan('plan_cs_filtered', cs, 'CuvsFilteredScan');
  PERFORM rls_t_run('cs_filtered', cs);
  PERFORM set_config('cuvs.filtered_knn_hook', 'off', true);

  bf := format($f$SELECT ('(0,' || id || ')')::tid FROM rls_t_noidx WHERE rls_t_leaky(id) AND id < 40 ORDER BY v <-> %s LIMIT 100$f$, q);
  PERFORM set_config('cuvs.gpu_bruteforce', 'on', true);
  PERFORM set_config('enable_seqscan', 'on', true);
  PERFORM rls_t_plan('plan_cs_transient', bf, 'CuvsTransientBF');
  PERFORM rls_t_run('cs_transient', bf);
  PERFORM set_config('cuvs.gpu_bruteforce', 'off', true);
END $$;

-- All callers for one state of the data. The table owner's FORCE setting is changed here as the
-- starting role (a superuser), and every role switch is undone before the next one.
CREATE FUNCTION rls_t_state(p_state text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
  FOREACH r IN ARRAY ARRAY['alice', 'bob', 'owner', 'admin'] LOOP
    EXECUTE 'SET LOCAL ROLE rls_t_' || (CASE r WHEN 'owner' THEN 'owner' ELSE r END);
    PERFORM rls_t_all(r || '/' || p_state);
    RESET ROLE;
  END LOOP;
  PERFORM rls_t_all('super/' || p_state);

  PERFORM set_config('row_security', 'off', true);
  EXECUTE 'SET LOCAL ROLE rls_t_alice';
  PERFORM rls_t_all('alice_rsoff/' || p_state);
  RESET ROLE;
  EXECUTE 'SET LOCAL ROLE rls_t_admin';
  PERFORM rls_t_all('admin_rsoff/' || p_state);
  RESET ROLE;
  PERFORM set_config('row_security', 'on', true);

  ALTER TABLE rls_t_docs  FORCE ROW LEVEL SECURITY;
  ALTER TABLE rls_t_flat  FORCE ROW LEVEL SECURITY;
  ALTER TABLE rls_t_ivf   FORCE ROW LEVEL SECURITY;
  ALTER TABLE rls_t_noidx FORCE ROW LEVEL SECURITY;
  EXECUTE 'SET LOCAL ROLE rls_t_owner';
  PERFORM rls_t_all('owner_force/' || p_state);
  RESET ROLE;
  ALTER TABLE rls_t_docs  NO FORCE ROW LEVEL SECURITY;
  ALTER TABLE rls_t_flat  NO FORCE ROW LEVEL SECURITY;
  ALTER TABLE rls_t_ivf   NO FORCE ROW LEVEL SECURITY;
  ALTER TABLE rls_t_noidx NO FORCE ROW LEVEL SECURITY;
END $$;

-- The owner of every row a path returned is read right after its state, before the next change of
-- the data (a later DELETE would make a returned TID unresolvable).
CREATE FUNCTION rls_t_judge() RETURNS void LANGUAGE sql AS $$
  UPDATE rls_t_ret r SET owner_name = d.owner_name FROM rls_t_docs d
   WHERE r.owner_name IS NULL AND d.ctid = r.tid AND r.path NOT IN ('scan_flat', 'scan_ivf', 'cs_filtered', 'cs_transient');
  UPDATE rls_t_ret r SET owner_name = d.owner_name FROM rls_t_flat d
   WHERE r.owner_name IS NULL AND d.ctid = r.tid AND r.path = 'scan_flat';
  UPDATE rls_t_ret r SET owner_name = d.owner_name FROM rls_t_ivf d
   WHERE r.owner_name IS NULL AND d.ctid = r.tid AND r.path = 'scan_ivf';
  -- the two CustomScans return the id (as the offset of a tid): even ids are alice's, odd ones bob's
  UPDATE rls_t_ret r
     SET owner_name = CASE WHEN ((r.tid::text::point)[1])::int % 2 = 0 THEN 'rls_t_alice' ELSE 'rls_t_bob' END
   WHERE r.owner_name IS NULL AND r.path IN ('cs_filtered', 'cs_transient');
$$;

-- A whitelist that also names keys of rows the policy hides must answer exactly like the whitelist with
-- only the keys of the rows the caller can see; a whitelist of hidden keys alone gives nothing.
CREATE FUNCTION rls_t_hidden_keys() RETURNS void LANGUAGE plpgsql AS $$
DECLARE
  own   bigint[];
  other bigint[];
  allk  bigint[];
  a text; b text; n bigint;
  q vector := '[0.15,0,0,0]'::vector;
BEGIN
  SELECT keys INTO own FROM rls_t_keysets WHERE owner_name = current_user;
  SELECT array_agg(k ORDER BY k) INTO other FROM rls_t_keysets s, unnest(s.keys) k WHERE s.owner_name <> current_user;
  allk := ARRAY(SELECT x FROM unnest(own || other) x ORDER BY x);
  SELECT string_agg(f.ctid::text || ':' || f.distance::text, ',' ORDER BY f.ctid::text) INTO a
    FROM cuvs_filtered_knn('rls_t_docs_idx'::regclass, q, allk, 8) f;
  SELECT string_agg(f.ctid::text || ':' || f.distance::text, ',' ORDER BY f.ctid::text) INTO b
    FROM cuvs_filtered_knn('rls_t_docs_idx'::regclass, q, own, 8) f;
  SELECT count(*) INTO n FROM cuvs_filtered_knn('rls_t_docs_idx'::regclass, q, other, 8);
  INSERT INTO rls_t_keycheck VALUES (current_user, a IS NOT NULL AND a = b, n = 0);
END $$;

SELECT rls_t_state('healthy');
SELECT rls_t_judge();
SET ROLE rls_t_alice;
SELECT rls_t_hidden_keys();
RESET ROLE;
SET ROLE rls_t_bob;
SELECT rls_t_hidden_keys();
RESET ROLE;

-- Pending delta rows: new rows next to the query, one per owner.
INSERT INTO rls_t_docs SELECT g, CASE WHEN g % 2 = 0 THEN 'rls_t_alice' ELSE 'rls_t_bob' END, ARRAY[0.150 + (g - 1000) / 100000.0, 0, 0, 0]::vector
FROM generate_series(1001, 1010) g;
SELECT rls_t_state('delta');
SELECT rls_t_judge();

-- Tombstones: rows next to the query are deleted.
DELETE FROM rls_t_docs WHERE id BETWEEN 145 AND 155;
SELECT rls_t_state('tombstone');
SELECT rls_t_judge();

-- ---- The policy hides every row near the query: the ranking over what the caller can see is exact ----
-- Use brute-force candidates for these exact-ranking cells: a full-length approximate CAGRA list is not an
-- exact nearest-first prefix, so a visible false positive could otherwise skip the exact pass.
SET cuvs.search_mode = 'brute_force';
-- 2500 rows; alice owns only the 11 rows with the largest ids, bob the rest. The 2000 candidates nearest
-- to a query at 0 are all bob's, so the answer comes from the exact pass; a query at 2.4953 finds alice's
-- rows among its candidates; k = 12 is more than the 11 rows alice can see.
CREATE TABLE rls_t_far (id int, owner_name text, v vector(4));
INSERT INTO rls_t_far SELECT g, CASE WHEN g >= 2490 THEN 'rls_t_alice' ELSE 'rls_t_bob' END, ARRAY[g / 1000.0, 0, 0, 0]::vector
FROM generate_series(1, 2500) g;
CREATE INDEX rls_t_far_idx ON rls_t_far USING cagra (v vector_l2_ops);
ANALYZE rls_t_far;
ALTER TABLE rls_t_far OWNER TO rls_t_owner;
GRANT SELECT ON rls_t_far TO PUBLIC;
ALTER TABLE rls_t_far ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON rls_t_far USING (owner_name = current_user);
CREATE TABLE rls_t_far_ret (path text, qi int, tid tid);
GRANT ALL ON rls_t_far_ret TO PUBLIC;
SET ROLE rls_t_alice;
INSERT INTO rls_t_far_ret SELECT 'batch8', query_idx, ctid
  FROM pg_cuvs_batch_search('rls_t_far'::regclass, ARRAY['[0,0,0,0]'::vector, '[2.4953,0,0,0]'::vector], 8);
INSERT INTO rls_t_far_ret SELECT 'batch12', query_idx, ctid
  FROM pg_cuvs_batch_search('rls_t_far'::regclass, ARRAY['[0,0,0,0]'::vector], 12);
INSERT INTO rls_t_far_ret SELECT 'fknn8', 0, ctid
  FROM cuvs_filtered_knn('rls_t_far_idx'::regclass, '[0,0,0,0]'::vector, NULL::bigint[], 8);
RESET ROLE;
RESET cuvs.search_mode;

-- ---- What came back, as seen by a superuser ------------------------------
CREATE VIEW rls_t_returned AS SELECT label, caller, path, owner_name FROM rls_t_ret WHERE owner_name IS NOT NULL;

-- The policy is owner_name = current_user, and the table owner and BYPASSRLS roles are not
-- subject to it. 'Subject' callers: the label names alice, bob or the FORCEd owner.
CREATE FUNCTION rls_t_subject(label text) RETURNS boolean LANGUAGE sql IMMUTABLE AS
$$ SELECT split_part(label, '/', 1) IN ('alice', 'bob', 'owner_force', 'alice_rsoff') $$;

-- 0. The run covered what it should: 8 callers x 11 paths x 3 states, and each caller's own rows
--    came back for at least the ordinary index scan (the checks below are not vacuous).
SELECT count(*) = 8 * 11 * 3 AS all_paths_ran FROM rls_t_res;
SELECT bool_and(n > 0) AS healthy_scan_returns_rows
FROM rls_t_res WHERE path = 'scan_cagra' AND label IN ('alice/healthy', 'bob/healthy', 'owner/healthy', 'admin/healthy', 'super/healthy');

SELECT count(*) = 0 AS every_returned_row_was_judged
FROM rls_t_ret WHERE owner_name IS NULL AND (label LIKE '%/healthy' OR label LIKE '%/delta');

-- 1. No row the policy hides comes back from any path.
SELECT count(*) = 0 AS no_hidden_row_returned
FROM rls_t_returned
WHERE rls_t_subject(label) AND owner_name <> caller;

-- 2. No user function ever runs on a row the policy hides (ids: even = alice, odd = bob).
SELECT count(*) = 0 AS no_hidden_row_reaches_a_user_function
FROM rls_t_seen
WHERE rls_t_subject(label)
  AND (CASE WHEN id % 2 = 0 THEN 'rls_t_alice' ELSE 'rls_t_bob' END) <> caller;

-- 3. A caller the policy applies to gets rows or the PostgreSQL error, nothing else.
SELECT count(*) = 0 AS subject_gets_rows_or_42501
FROM rls_t_res
WHERE rls_t_subject(label) AND split_part(label, '/', 1) <> 'alice_rsoff'
  AND path NOT LIKE 'plan_%' AND outcome NOT IN ('rows', 'error 42501');

-- 4. A caller the policy does not apply to (owner without FORCE, BYPASSRLS, superuser, and BYPASSRLS
--    with row_security = off) keeps the current behavior of every path. In the delta and tombstone
--    states the documented stale-.vectors error is that behavior for the filtered brute-force paths.
SELECT count(*) = 0 AS exempt_callers_keep_the_current_behavior
FROM rls_t_res
WHERE NOT rls_t_subject(label) AND path NOT LIKE 'plan_%'
  AND (outcome <> 'rows' OR n = 0)
  AND NOT (split_part(label, '/', 2) IN ('delta', 'tombstone')
           AND path IN ('cs_filtered', 'fknn_keys', 'fknn_null', 'fknn_tids')
           AND outcome = 'error XX000');
SELECT count(*) = 0 AS exempt_callers_keep_the_custom_scans
FROM rls_t_res
WHERE NOT rls_t_subject(label) AND path LIKE 'plan_%' AND outcome <> 'custom-scan';

-- 5. A caller the policy applies to is not offered the custom scans (they cannot apply the policy first).
SELECT count(*) = 0 AS subject_is_not_planned_into_a_custom_scan
FROM rls_t_res
WHERE rls_t_subject(label) AND path LIKE 'plan_%' AND outcome = 'custom-scan';

-- 6. row_security = off for a caller the policy applies to: PostgreSQL raises 42501 for every path
--    (an affected query), the GPU functions included.
SELECT count(*) = 0 AS row_security_off_raises_for_every_path
FROM rls_t_res
WHERE split_part(label, '/', 1) = 'alice_rsoff' AND path NOT LIKE 'plan_%' AND outcome <> 'error 42501';

-- 7. A caller the policy applies to gets k rows when it can see that many (the candidates PostgreSQL
--    drops are made up), for every function and state.
SELECT count(*) = 0 AS subject_gets_k_rows
FROM rls_t_res
WHERE split_part(label, '/', 1) IN ('alice', 'bob') AND path IN ('batch', 'fknn_null', 'fknn_keys', 'fknn_tids') AND n <> 8;

-- 8. A key of a row the policy hides cannot be told from no key: the answer with it equals the answer
--    without it, and a whitelist of hidden keys alone is empty.
SELECT count(*) = 2 AND bool_and(same_as_visible_only) AS hidden_keys_do_not_change_the_answer FROM rls_t_keycheck;
SELECT count(*) = 2 AND bool_and(hidden_only_gives_nothing) AS only_hidden_keys_give_nothing FROM rls_t_keycheck;

-- 9. When the policy hides all the nearest rows the answer is still the exact ranking of the rows
--    the caller can see (the ids are compared with an exact query over the visible rows).
WITH got AS (
  SELECT r.path, r.qi, array_agg(d.id ORDER BY d.id) AS ids
  FROM rls_t_far_ret r JOIN rls_t_far d ON d.ctid = r.tid GROUP BY r.path, r.qi
), want(path, qi, ids) AS (
  VALUES
   ('batch8', 0, (SELECT array_agg(id ORDER BY id) FROM (SELECT id FROM rls_t_far WHERE owner_name = 'rls_t_alice' ORDER BY (v <-> '[0,0,0,0]'::vector) + 0 LIMIT 8) x)),
   ('batch8', 1, (SELECT array_agg(id ORDER BY id) FROM (SELECT id FROM rls_t_far WHERE owner_name = 'rls_t_alice' ORDER BY (v <-> '[2.4953,0,0,0]'::vector) + 0 LIMIT 8) x)),
   ('batch12', 0, (SELECT array_agg(id ORDER BY id) FROM (SELECT id FROM rls_t_far WHERE owner_name = 'rls_t_alice' ORDER BY (v <-> '[0,0,0,0]'::vector) + 0 LIMIT 12) x)),
   ('fknn8', 0, (SELECT array_agg(id ORDER BY id) FROM (SELECT id FROM rls_t_far WHERE owner_name = 'rls_t_alice' ORDER BY (v <-> '[0,0,0,0]'::vector) + 0 LIMIT 8) x))
)
SELECT count(*) = 4 AND bool_and(g.ids = w.ids) AS far_answers_are_the_exact_visible_ranking
FROM want w JOIN got g USING (path, qi);
SELECT (SELECT count(*) FROM rls_t_far_ret WHERE path = 'batch12') = 11 AS fewer_visible_than_k_returns_them_all;

-- ---- cleanup ----------------------------------------------------------------
SET client_min_messages = warning;
DROP TABLE rls_t_docs, rls_t_flat, rls_t_ivf, rls_t_noidx, rls_t_far, rls_t_keys, rls_t_keysets, rls_t_keycheck,
           rls_t_res, rls_t_ret, rls_t_seen, rls_t_far_ret CASCADE;
DROP FUNCTION rls_t_state(text), rls_t_all(text), rls_t_run(text, text), rls_t_plan(text, text, text),
              rls_t_leaky(int), rls_t_subject(text), rls_t_judge(), rls_t_hidden_keys();
DROP ROLE rls_t_alice;
DROP ROLE rls_t_bob;
DROP ROLE rls_t_admin;
DROP ROLE rls_t_owner;
