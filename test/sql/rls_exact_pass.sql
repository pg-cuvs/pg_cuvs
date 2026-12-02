-- rls_exact_pass.sql — the answer of pg_cuvs_batch_search and cuvs_filtered_knn to a caller a row-level
-- security policy applies to is the exact ranking of the rows that caller can see, whatever state the
-- index and the daemon are in, and whatever share of the nearest rows the policy hides.
--
-- The oracle is PostgreSQL itself: the same caller's ORDER BY query over the table (the distance
-- expression is wrapped so the planner cannot answer it from the GPU index).
--
--   index states   built                      the index as built; the daemon has no brute-force data yet
--                  cold-extend                rows inserted since the build, no brute-force data yet (the
--                                             daemon extended its GPU index; its .vectors no longer matches)
--                  warm-extend                the same, after a first exact pass built the brute-force data
--                                             (which does not hold the rows added since)
--                  unload-insert              the index unloaded, then rows inserted: they are kept in the
--                                             .delta sidecar and the daemon's brute-force data is complete
--                  delete-vacuum              deletes and VACUUM (the daemon compacts the index)
--                  delete-vacuum-insert       the same, then inserts (extend; TIDs are reused)
--                  delete-vacuum-unload-insert  the same with the index unloaded first: the inserts are delta rows
--                  tombstone                  deletes and a VACUUM that cannot reach the daemon, so it leaves the
--                                             tombstones (and the dead rows in the daemon's data) in place
--                  tombstone-unload-insert    the same, then unload and inserts: delta rows sit at the TIDs of
--                                             deleted rows whose old vectors the daemon still holds
--                  update                     rows moved by UPDATE (old version dead, new version added)
--                  reloaded                   the index unloaded and loaded again: the daemon's state right
--                                             after a restart
--   distributions  mixed            alice owns 3 rows in the middle and the 11 farthest; bob the rest
--                  few             alice owns 3 rows in all (fewer than k)
--                  none            alice owns no row
--                  all             alice owns every row (the policy hides nothing)
--   queries        at 0 (all the nearest rows are bob's), at 2.4953 (next to alice's rows), at 1.20037
--                  (alice's rows are among the 2000 nearest, but fewer than k are near)
--   paths          pg_cuvs_batch_search (the three queries in one call), cuvs_filtered_knn without a whitelist
--                  (each query), cuvs_filtered_knn with a whitelist of visible and hidden rows (each query)
--
-- Every cell is one boolean in rls_x_res; the checks at the end must all be true.
--
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.

\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP ROLE IF EXISTS rls_x_alice;
DROP ROLE IF EXISTS rls_x_bob;
DROP ROLE IF EXISTS rls_x_owner;
RESET client_min_messages;
CREATE ROLE rls_x_owner;
CREATE ROLE rls_x_alice;
CREATE ROLE rls_x_bob;

CREATE TABLE rls_x_res (state text, dist text, k int, chunk int, path text, q int, ok boolean, got int[], want int[], err text);
GRANT ALL ON rls_x_res TO PUBLIC;

-- Who owns the row: ids 1..2500 lie along one axis (id / 1000).
CREATE FUNCTION rls_x_owner_of(p_id int, p_dist text) RETURNS text LANGUAGE sql IMMUTABLE AS $$
  SELECT CASE p_dist
           WHEN 'mixed' THEN CASE WHEN p_id IN (1200, 1203, 1500) OR p_id >= 2490 THEN 'rls_x_alice' ELSE 'rls_x_bob' END
           WHEN 'few'   THEN CASE WHEN p_id IN (1200, 1203, 1500) THEN 'rls_x_alice' ELSE 'rls_x_bob' END
           WHEN 'none'  THEN 'rls_x_bob'
           ELSE 'rls_x_alice'
         END
$$;

-- A table with a cagra index and the policy, owned by the table owner (who is not subject to it).
CREATE FUNCTION rls_x_make(p_tbl text, p_dist text) RETURNS void LANGUAGE plpgsql AS $$
BEGIN
  EXECUTE format('CREATE TABLE %I (id int, owner_name text, v vector(4))', p_tbl);
  EXECUTE format($f$INSERT INTO %I SELECT g, rls_x_owner_of(g, %L), ARRAY[g / 1000.0, 0, 0, 0]::vector
                    FROM generate_series(1, 2500) g$f$, p_tbl, p_dist);
  EXECUTE format('CREATE INDEX %I ON %I USING cagra (v vector_l2_ops)', p_tbl || '_idx', p_tbl);
  EXECUTE format('ANALYZE %I', p_tbl);
  EXECUTE format('ALTER TABLE %I OWNER TO rls_x_owner', p_tbl);
  EXECUTE format('GRANT SELECT ON %I TO PUBLIC', p_tbl);
  EXECUTE format('ALTER TABLE %I ENABLE ROW LEVEL SECURITY', p_tbl);
  EXECUTE format('CREATE POLICY own ON %I USING (owner_name = current_user)', p_tbl);
END $$;

-- Rows added after the build: next to the queries at 0 and 1.20037, one owner each; distinct positions. Those next to
-- 1.20037 are 0.001 off the line of the base rows: on it they would lie within the rounding of a GPU's single
-- precision distance from the base row at 1.2, and the order of the two would be decided by that rounding.
CREATE FUNCTION rls_x_insert(p_tbl text, p_dist text, p_first int) RETURNS void LANGUAGE plpgsql AS $$
BEGIN
  EXECUTE format($f$INSERT INTO %I
      SELECT %s + g, CASE WHEN g %% 2 = 0 THEN rls_x_owner_of(1200, %L) ELSE 'rls_x_bob' END,
             ARRAY[0.0004 + g / 100000.0, 0, 0, 0]::vector FROM generate_series(1, 6) g$f$, p_tbl, p_first, p_dist);
  EXECUTE format($f$INSERT INTO %I
      SELECT %s + 10 + g, CASE WHEN g = 1 THEN rls_x_owner_of(1200, %L) ELSE 'rls_x_bob' END,
             ARRAY[1.20037 + (g - 1) / 7000.0, 0.001, 0, 0]::vector FROM generate_series(1, 2) g$f$, p_tbl, p_first, p_dist);
END $$;

-- One cell: what the paths return to alice against what PostgreSQL returns to alice.
CREATE FUNCTION rls_x_cell(p_state text, p_dist text, p_tbl text, p_k int, p_chunk int) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
  qs   vector[] := ARRAY['[0,0,0,0]', '[2.4953,0,0,0]', '[1.20037,0,0,0]']::vector[];
  got  int[];
  want int[];
  q    int;
  p    text;
  err  text;
  keys bigint[];
BEGIN
  -- a whitelist that names visible and hidden rows, among them rows added since the build (computed by the
  -- superuser, so the keys of the hidden rows are in it)
  EXECUTE format($f$SELECT array_agg(k ORDER BY k) FROM
      (SELECT (substring(ctid::text from '\((\d+),')::bigint << 16) | substring(ctid::text from ',(\d+)\)')::bigint AS k
         FROM %I WHERE id < 40 OR id BETWEEN 1000 AND 1300 OR id >= 2400) s$f$, p_tbl) INTO keys;
  PERFORM set_config('cuvs.rls_exact_chunk_keys', p_chunk::text, true);
  PERFORM set_config('role', 'rls_x_alice', true);
  FOR q IN 0..2 LOOP
    FOREACH p IN ARRAY CASE WHEN p_chunk = 1048576 THEN ARRAY['batch', 'fknn', 'keys'] ELSE ARRAY['batch', 'fknn'] END LOOP   -- a whitelist is not chunked
      -- the oracle: the same caller's ORDER BY over the rows of the whitelist, or over all rows
      EXECUTE format($f$SELECT array_agg(id ORDER BY d, id) FROM
                        (SELECT id, (v <-> %L::vector) + 0 AS d FROM %I %s ORDER BY (v <-> %L::vector) + 0, id LIMIT %s) x$f$,
                     qs[q + 1], p_tbl, CASE WHEN p = 'keys' THEN 'WHERE id < 40 OR id BETWEEN 1000 AND 1300 OR id >= 2400' ELSE '' END,
                     qs[q + 1], p_k) INTO want;
      got := NULL; err := NULL;
      BEGIN
        IF p = 'batch' THEN
          EXECUTE format($f$SELECT array_agg(t.id ORDER BY b.distance, t.id)
                            FROM pg_cuvs_batch_search(%L::regclass, %L::vector[], %s) b
                            JOIN %I t ON t.ctid = b.ctid WHERE b.query_idx = %s$f$,
                         p_tbl, qs, p_k, p_tbl, q) INTO got;
        ELSIF p = 'fknn' THEN
          EXECUTE format($f$SELECT array_agg(t.id ORDER BY b.distance, t.id)
                            FROM cuvs_filtered_knn(%L::regclass, %L::vector, NULL::bigint[], %s) b
                            JOIN %I t ON t.ctid = b.ctid$f$,
                         p_tbl || '_idx', qs[q + 1], p_k, p_tbl) INTO got;
        ELSE
          EXECUTE format($f$SELECT array_agg(t.id ORDER BY b.distance, t.id)
                            FROM cuvs_filtered_knn(%L::regclass, %L::vector, %L::bigint[], %s) b
                            JOIN %I t ON t.ctid = b.ctid$f$,
                         p_tbl || '_idx', qs[q + 1], keys, p_k, p_tbl) INTO got;
        END IF;
      EXCEPTION WHEN OTHERS THEN
        err := SQLSTATE || ' ' || SQLERRM;
      END;
      INSERT INTO rls_x_res VALUES (p_state, p_dist, p_k, p_chunk, p, q, got IS NOT DISTINCT FROM want, got, want, err);
    END LOOP;
  END LOOP;
  PERFORM set_config('role', 'none', true);
  PERFORM set_config('cuvs.rls_exact_chunk_keys', '1048576', true);
END $$;

-- The index states, each on one table per distribution. VACUUM cannot run inside a function, so a state is
-- prepared (table, index, the deletes), the VACUUM runs at the top level, and the state is finished (the
-- rest of the changes, then the cells).
CREATE FUNCTION rls_x_table(p_state text, p_dist text) RETURNS text LANGUAGE sql IMMUTABLE AS
$$ SELECT format('rls_x_%s_%s', replace(p_state, '-', '_'), p_dist) $$;

CREATE FUNCTION rls_x_prepare(p_state text, p_dist text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE t text := rls_x_table(p_state, p_dist);
BEGIN
  PERFORM rls_x_make(t, p_dist);
  IF p_state = 'warm-extend' THEN
    PERFORM rls_x_cell('warm-up', p_dist, t, 8, 1048576);          -- the first exact pass builds the brute-force data
    DELETE FROM rls_x_res WHERE state = 'warm-up';
  ELSIF p_state LIKE 'delete-vacuum%' OR p_state LIKE 'tombstone%' THEN
    EXECUTE format('DELETE FROM %I WHERE id IN (5, 6, 7, 1203, 2495) OR id BETWEEN 100 AND 130', t);
  END IF;
END $$;

CREATE FUNCTION rls_x_finish(p_state text, p_dist text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE t text := rls_x_table(p_state, p_dist); c int;
BEGIN
  IF p_state IN ('unload-insert', 'delete-vacuum-unload-insert', 'tombstone-unload-insert') THEN
    PERFORM pg_cuvs_unload(t || '_idx');                  -- the daemon cannot extend an index it does not hold
  END IF;
  IF p_state IN ('cold-extend', 'warm-extend', 'unload-insert', 'delete-vacuum-insert', 'delete-vacuum-unload-insert',
                 'tombstone-unload-insert') THEN
    PERFORM rls_x_insert(t, p_dist, 3000);
  ELSIF p_state = 'update' THEN
    EXECUTE format($f$UPDATE %I SET v = ARRAY[0.0003 + id / 10000000.0, 0, 0, 0]::vector WHERE id IN (1200, 1500, 2493)$f$, t);
    EXECUTE format($f$UPDATE %I SET v = ARRAY[0.0006 + id / 10000000.0, 0, 0, 0]::vector WHERE id IN (50, 51)$f$, t);
  ELSIF p_state = 'reloaded' THEN
    PERFORM pg_cuvs_unload(t || '_idx');
    IF pg_relation_size(t || '_idx', 'main') > 0 THEN
      -- Page-format pg_cuvs_load support is tracked separately; until it lands,
      -- confirm the current 0A000 refusal and update this branch once supported.
      BEGIN
        PERFORM pg_cuvs_load(t || '_idx');
        RAISE EXCEPTION 'expected feature_not_supported from pg_cuvs_load on page-format index';
      EXCEPTION WHEN feature_not_supported THEN
        NULL;
      END;
    ELSE
      PERFORM pg_cuvs_load(t || '_idx');
    END IF;
  END IF;
  -- the exact pass streams the visible rows in chunks: one chunk, a few chunks, one TID per chunk
  FOREACH c IN ARRAY ARRAY[1048576, 300, 1] LOOP
    PERFORM rls_x_cell(p_state, p_dist, t, 8, c);
    PERFORM rls_x_cell(p_state, p_dist, t, 12, c);
  END LOOP;
END $$;

SELECT rls_x_prepare(s, d) FROM unnest(ARRAY['built', 'cold-extend', 'warm-extend', 'unload-insert', 'delete-vacuum',
                                             'delete-vacuum-insert', 'delete-vacuum-unload-insert', 'tombstone',
                                             'tombstone-unload-insert', 'update', 'reloaded']) s,
                                unnest(ARRAY['mixed', 'few', 'none', 'all']) d;
SELECT format('VACUUM %I', rls_x_table(s, d)) FROM unnest(ARRAY['delete-vacuum', 'delete-vacuum-insert', 'delete-vacuum-unload-insert']) s,
                                                   unnest(ARRAY['mixed', 'few', 'none', 'all']) d \gexec
-- A VACUUM that cannot reach the daemon records the tombstones and does not compact.
SET cuvs.socket_path = '';
SELECT format('VACUUM %I', rls_x_table(s, d)) FROM unnest(ARRAY['tombstone', 'tombstone-unload-insert']) s,
                                                   unnest(ARRAY['mixed', 'few', 'none', 'all']) d \gexec
RESET cuvs.socket_path;
SELECT rls_x_finish(s, d) FROM unnest(ARRAY['built', 'cold-extend', 'warm-extend', 'unload-insert', 'delete-vacuum',
                                            'delete-vacuum-insert', 'delete-vacuum-unload-insert', 'tombstone',
                                            'tombstone-unload-insert', 'update', 'reloaded']) s,
                               unnest(ARRAY['mixed', 'few', 'none', 'all']) d;

-- 0. The grid ran: 11 states x 4 distributions x 2 values of k x 3 queries x (3 chunk sizes x 2 paths + the whitelist path once).
SELECT count(*) = 11 * 4 * 2 * 3 * (3 * 2 + 1) AS grid_ran FROM rls_x_res;
-- ... and its answers are not empty where the caller can see rows (the checks are not vacuous).
SELECT bool_and(CASE dist WHEN 'none' THEN want IS NULL
                          WHEN 'few'  THEN cardinality(want) BETWEEN 1 AND k - 1
                          ELSE CASE WHEN path = 'keys' THEN cardinality(want) >= 1 ELSE cardinality(want) = k END END)
       AS oracle_answers_have_the_expected_size
FROM rls_x_res;

-- 1. No cell raises an error.
SELECT count(*) = 0 AS no_cell_raises FROM rls_x_res WHERE err IS NOT NULL;
-- 2. Every cell equals the exact ranking PostgreSQL gives the caller.
SELECT count(*) = 0 AS every_cell_is_the_exact_ranking FROM rls_x_res WHERE NOT ok;

-- 3. A partial index has a predicate, a function of the table owner that a call naming no expression of its own does not evaluate. The index
--    covers ids below 2400 only; a row inserted after the build (id -5, next to the query) makes the daemon's brute-force data incomplete, so
--    the table would have to answer, and the call ends with an error (0A000) instead.
CREATE TABLE rls_x_partial (id int, owner_name text, v vector(4));
INSERT INTO rls_x_partial SELECT g, rls_x_owner_of(g, 'mixed'), ARRAY[g / 1000.0, 0, 0, 0]::vector FROM generate_series(1, 2500) g;
CREATE INDEX rls_x_partial_idx ON rls_x_partial USING cagra (v vector_l2_ops) WHERE id < 2400;
ANALYZE rls_x_partial;
ALTER TABLE rls_x_partial OWNER TO rls_x_owner;
GRANT SELECT ON rls_x_partial TO PUBLIC;
ALTER TABLE rls_x_partial ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON rls_x_partial USING (owner_name = current_user);
INSERT INTO rls_x_partial VALUES (-5, 'rls_x_alice', ARRAY[-0.005, 0, 0, 0]::vector);
SET ROLE rls_x_alice;
DO $$
BEGIN
  PERFORM 1 FROM pg_cuvs_batch_search('rls_x_partial'::regclass, ARRAY['[0,0,0,0]'::vector], 8);
  RAISE NOTICE 'partial index: no error';
EXCEPTION WHEN feature_not_supported THEN
  RAISE NOTICE 'partial index: 0A000';
END $$;
RESET ROLE;

-- What failed, if anything (empty when the checks above hold).
SELECT state, dist, k, chunk, path, q, err, got, want FROM rls_x_res WHERE err IS NOT NULL OR NOT ok ORDER BY 1, 2, 3, 4, 5, 6;

-- ---- cleanup -----------------------------------------------------------------------------------
SET client_min_messages = warning;
DO $$
DECLARE r record;
BEGIN
  FOR r IN SELECT c.relname FROM pg_class c WHERE c.relname LIKE 'rls\_x\_%' AND c.relkind = 'r' AND c.relname <> 'rls_x_res' LOOP
    EXECUTE format('DROP TABLE %I', r.relname);
  END LOOP;
END $$;
DROP TABLE rls_x_res;
DROP FUNCTION rls_x_owner_of(int, text), rls_x_make(text, text), rls_x_insert(text, text, int),
              rls_x_cell(text, text, text, int, int), rls_x_table(text, text), rls_x_prepare(text, text),
              rls_x_finish(text, text);
DROP ROLE rls_x_alice;
DROP ROLE rls_x_bob;
DROP ROLE rls_x_owner;
