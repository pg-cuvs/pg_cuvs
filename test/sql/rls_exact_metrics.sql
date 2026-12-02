-- rls_exact_metrics.sql — the two ways the exact pass can answer (a filtered brute-force search on the
-- daemon, or the table read through PostgreSQL) rank the same way under all three metrics.
--
-- alice owns the 40 rows of 2500 that are farthest from the query under the metric and asks for k = 30. None
-- of them is among the 2000 nearest candidates, so the rounds do not finish the call and it ends in the exact
-- pass, which keeps the best 30 of her 40 rows (the list is full, so the replacement rule is used). First the index is as built (the daemon answers), then one row is inserted (the daemon
-- extends its GPU index and its brute-force data is incomplete, so the table answers). For L2, cosine and
-- inner product:
--   * both answers equal the ORDER BY of PostgreSQL for the same caller;
--   * the rows both answers have in common come in the same order with distances that agree.
--
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.

\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
-- These tests oracle exact rankings and are built around the 2000-row exact candidate round. Use
-- brute-force candidates: a full-length approximate CAGRA list is not an exact nearest-first prefix.
SET cuvs.search_mode = 'brute_force';
DROP ROLE IF EXISTS rls_m_alice;
DROP ROLE IF EXISTS rls_m_bob;
RESET client_min_messages;
CREATE ROLE rls_m_alice;
CREATE ROLE rls_m_bob;

CREATE TABLE rls_m_res (metric text, state text, ids int[], dists float8[], want int[]);
GRANT ALL ON rls_m_res TO PUBLIC;

CREATE FUNCTION rls_m_make(p_metric text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE t text := 'rls_m_' || p_metric;
BEGIN
  EXECUTE format('CREATE TABLE %I (id int, owner_name text, v vector(4))', t);
  EXECUTE format($f$INSERT INTO %I
      SELECT g, 'rls_m_bob',
             ARRAY[round(cos(g * 0.37)::numeric, 6), round(sin(g * 0.37)::numeric, 6),
                   round((g %% 17) / 17.0, 6), round((g %% 5) / 5.0 + 0.1, 6)]::vector
        FROM generate_series(1, 2500) g$f$, t);
  EXECUTE format($f$UPDATE %I SET owner_name = 'rls_m_alice'
                     WHERE id IN (SELECT id FROM %I ORDER BY v %s '[0.9,0.1,0.3,0.4]'::vector DESC, id LIMIT 40)$f$,
                 t, t, CASE p_metric WHEN 'l2' THEN '<->' WHEN 'cosine' THEN '<=>' ELSE '<#>' END);
  EXECUTE format('CREATE INDEX %I ON %I USING cagra (v vector_%s_ops)', t || '_idx', t, p_metric);
  EXECUTE format('ANALYZE %I', t);
  EXECUTE format('GRANT SELECT ON %I TO PUBLIC', t);
  EXECUTE format('ALTER TABLE %I ENABLE ROW LEVEL SECURITY', t);
  EXECUTE format('CREATE POLICY own ON %I USING (owner_name = current_user)', t);
END $$;

CREATE FUNCTION rls_m_cell(p_metric text, p_state text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
  t   text := 'rls_m_' || p_metric;
  op  text := CASE p_metric WHEN 'l2' THEN '<->' WHEN 'cosine' THEN '<=>' ELSE '<#>' END;
  q   text := '[0.9,0.1,0.3,0.4]';
  ids int[]; dists float8[]; want int[];
BEGIN
  PERFORM set_config('role', 'rls_m_alice', true);
  EXECUTE format($f$SELECT array_agg(id ORDER BY d, id) FROM
                    (SELECT id, (v %s %L::vector) + 0 AS d FROM %I ORDER BY (v %s %L::vector) + 0, id LIMIT 30) x$f$,
                 op, q, t, op, q) INTO want;
  -- in the order the function returns the rows (WITH ORDINALITY), not re-sorted
  EXECUTE format($f$SELECT array_agg(x.id ORDER BY x.ord), array_agg(x.distance::float8 ORDER BY x.ord) FROM
                    (SELECT d.id, b.distance, b.ord FROM pg_cuvs_batch_search(%L::regclass, ARRAY[%L::vector], 30)
                          WITH ORDINALITY AS b(query_idx, ctid, distance, ord)
                       JOIN %I d ON d.ctid = b.ctid) x$f$, t, q, t) INTO ids, dists;
  INSERT INTO rls_m_res VALUES (p_metric, p_state, ids, dists, want);
  PERFORM set_config('role', 'none', true);
END $$;

DO $$
DECLARE m text;
BEGIN
  FOREACH m IN ARRAY ARRAY['l2', 'cosine', 'ip'] LOOP
    PERFORM rls_m_make(m);
    PERFORM rls_m_cell(m, 'daemon');
    -- one row added since the build: the daemon's brute-force data no longer holds every row
    EXECUTE format($f$INSERT INTO %I VALUES (9001, 'rls_m_alice', '[0.8,0.15,0.35,0.45]')$f$, 'rls_m_' || m);
    PERFORM rls_m_cell(m, 'table');
  END LOOP;
END $$;

-- 0. Six cells, each with k = 30 rows.
SELECT count(*) = 6 AS cells_ran FROM rls_m_res;
SELECT bool_and(cardinality(ids) = 30 AND cardinality(want) = 30) AS cells_have_k_rows FROM rls_m_res;

-- 1. Each answer is PostgreSQL's own ranking (the distance operator of the metric).
SELECT count(*) = 0 AS every_answer_is_the_exact_ranking FROM rls_m_res WHERE ids IS DISTINCT FROM want;

-- 2. The rows both answers have come in the same order, and their distances agree.
WITH pairs AS (
  SELECT d.metric, u.id, u.pos AS dpos, u.dist AS ddist, t.pos AS tpos, t.dist AS tdist
  FROM rls_m_res d, unnest(d.ids, d.dists) WITH ORDINALITY AS u(id, dist, pos),
       LATERAL (SELECT x.pos, x.dist FROM rls_m_res r, unnest(r.ids, r.dists) WITH ORDINALITY AS x(id, dist, pos)
                 WHERE r.metric = d.metric AND r.state = 'table' AND x.id = u.id) t
  WHERE d.state = 'daemon')
SELECT count(*) >= 3 * 29 AS rows_in_common,
       bool_and(abs(ddist - tdist) <= 1e-5 * greatest(1, abs(ddist))) AS distances_agree
FROM pairs;
WITH ranked AS (
  SELECT metric, state, id, row_number() OVER (PARTITION BY metric, state ORDER BY pos) AS pos
  FROM rls_m_res, unnest(ids) WITH ORDINALITY AS u(id, pos)
  WHERE id <> 9001)
SELECT count(*) = 0 AS common_rows_keep_their_order
FROM ranked d JOIN ranked t USING (metric, id) WHERE d.state = 'daemon' AND t.state = 'table' AND d.pos <> t.pos;

-- ---- cleanup ----
SET client_min_messages = warning;
DROP TABLE rls_m_l2, rls_m_cosine, rls_m_ip, rls_m_res CASCADE;
DROP FUNCTION rls_m_make(text), rls_m_cell(text, text);
DROP ROLE rls_m_alice;
DROP ROLE rls_m_bob;
