-- no_limit_continuation.sql — WBS 1.3.22 runtime continuation ("실행 시점 이어 답하기").
--
-- A generic LIMIT parameter, hashed SubPlan, fast-start cursor, or LIMIT
-- above cuvs.k can ask an IndexScan for more than the initial shortlist.
-- Continuation ranks the remaining visible rows but keeps the emitted
-- shortlist, so distance order across the boundary can differ from SQL sort.
-- Queries that need all rows at planning time use exact PostgreSQL ordering.

\set ON_ERROR_STOP on
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP ROLE IF EXISTS nlc_alice;
RESET client_min_messages;

SET max_parallel_workers_per_gather = 0;

CREATE FUNCTION nlc_plan_has(p_sql text, p_needle text) RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
    line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || p_sql LOOP
        IF position(p_needle IN line) > 0 THEN
            RETURN true;
        END IF;
    END LOOP;
    RETURN false;
END $$;

CREATE FUNCTION nlc_fallback_total(p_idx regclass) RETURNS bigint
LANGUAGE sql AS $$
    SELECT coalesce(sum(fallback_count), 0)::bigint
    FROM pg_stat_gpu_fallback
    WHERE index_oid = p_idx;
$$;

-- ------------------------------------------------------------
-- Base 200-row tables (N = 200 > default cuvs.k = 100)
-- ------------------------------------------------------------
CREATE TABLE nlc_base (id int, grp int, note text, embedding vector(8));
INSERT INTO nlc_base
SELECT g, g % 2, 'base',
       format('[%s,%s,%s,%s,%s,%s,%s,%s]',
              (g * 0.013)::numeric(12,6),
              (g * g * 0.0007)::numeric(12,6),
              sin(g * 0.10)::numeric(12,6),
              cos(g * 0.17)::numeric(12,6),
              ((g % 13) * 0.05)::numeric(12,6),
              ((g % 7) * 0.08)::numeric(12,6),
              sin(g * 0.30)::numeric(12,6),
              cos(g * 0.23)::numeric(12,6))::vector
FROM generate_series(1, 200) g;

CREATE TABLE nlc_cagra (LIKE nlc_base) WITH (fillfactor = 70);
INSERT INTO nlc_cagra SELECT * FROM nlc_base;
CREATE TABLE nlc_flat  (LIKE nlc_base) WITH (fillfactor = 70);
INSERT INTO nlc_flat  SELECT * FROM nlc_base;
DROP TABLE nlc_base;

CREATE TABLE nlc_ivfpq (id int, grp int, note text, embedding vector(4)) WITH (fillfactor = 70);
INSERT INTO nlc_ivfpq
SELECT g, g % 2, 'base',
       format('[%s,%s,%s,%s]',
              (g * 0.11)::numeric(12,6),
              sin(g * 0.21)::numeric(12,6),
              cos(g * 0.31)::numeric(12,6),
              ((g % 11) * 0.15)::numeric(12,6))::vector
FROM generate_series(1, 200) g;

CREATE INDEX nlc_cagra_idx ON nlc_cagra USING cagra (embedding vector_l2_ops);
CREATE INDEX nlc_flat_idx  ON nlc_flat  USING flat  (embedding vector_l2_ops);
CREATE INDEX nlc_ivfpq_idx ON nlc_ivfpq USING ivfpq (embedding vector_l2_ops)
    WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
ANALYZE nlc_cagra;
ANALYZE nlc_flat;
ANALYZE nlc_ivfpq;

SET cuvs.ivfpq_n_probes = 4;
-- Disable ADR-075 physical cost calibration so real GPU runs honor the
-- cpu_operator_cost = 5 setup used by the index-selection assertions below.
SET cuvs.enable_phys_cost = off;
SET cpu_operator_cost = 5;

-- ============================================================
-- 1a. Generic prepared plan: LIMIT NULL (and LIMIT 5 fast path)
-- ============================================================
SET plan_cache_mode = force_generic_plan;
PREPARE p_cagra(vector, int) AS
    SELECT id, embedding <-> $1 AS d FROM nlc_cagra ORDER BY embedding <-> $1 LIMIT $2;
PREPARE p_flat(vector, int) AS
    SELECT id, embedding <-> $1 AS d FROM nlc_flat  ORDER BY embedding <-> $1 LIMIT $2;
PREPARE p_ivfpq(vector, int) AS
    SELECT id, embedding <-> $1 AS d FROM nlc_ivfpq ORDER BY embedding <-> $1 LIMIT $2;

SELECT nlc_plan_has($q$EXECUTE p_cagra('[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]', NULL)$q$, 'nlc_cagra_idx')
    AS cagra_generic_uses_index;
SELECT nlc_plan_has($q$EXECUTE p_flat('[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]', NULL)$q$, 'nlc_flat_idx')
    AS flat_generic_uses_index;
SELECT nlc_plan_has($q$EXECUTE p_ivfpq('[0.5,0.3,0.1,0.7]', NULL)$q$, 'nlc_ivfpq_idx')
    AS ivfpq_generic_uses_index;

CREATE FUNCTION nlc_check_exec(p_prep text, p_tbl text, p_q text, p_lim int)
RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE
    got_ids   int[];
    got_dists float8[];
    want_ids  int[];
    i         int;
BEGIN
    CREATE TEMP TABLE IF NOT EXISTS _nlc_tmp (ord int, id int, d float8) ON COMMIT DROP;
    TRUNCATE _nlc_tmp;
    EXECUTE format('INSERT INTO _nlc_tmp SELECT row_number() OVER (), id, d FROM (EXECUTE %I(%L::vector, %s)) s',
                   p_prep, p_q, coalesce(p_lim::text, 'NULL'));
    -- Wait: PG does not allow EXECUTE inside FROM; materialize via cursor instead.
    RETURN false;
END $$;
DROP FUNCTION nlc_check_exec(text, text, text, int);

-- Check generic LIMIT NULL & LIMIT 5 via PL/pgSQL EXECUTE directly on prepared plans.
DO $$
DECLARE
    rec record;
    ids int[];
    dists float8[];
    n int;
    ndist int;
    mono boolean;
    exact_match boolean;
    q8 text := '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]';
    q4 text := '[0.5,0.3,0.1,0.7]';
    cases text[][] := ARRAY[
        ARRAY['cagra', 'p_cagra', 'nlc_cagra', q8],
        ARRAY['flat',  'p_flat',  'nlc_flat',  q8],
        ARRAY['ivfpq', 'p_ivfpq', 'nlc_ivfpq', q4]
    ];
    c text[];
BEGIN
    CREATE TEMP TABLE _nlc_res (label text, ok boolean, detail text);
    FOREACH c SLICE 1 IN ARRAY cases LOOP
        ids := '{}'; dists := '{}';
        FOR rec IN EXECUTE format('EXECUTE %I(%L::vector, NULL)', c[2], c[4]) LOOP
            ids := ids || rec.id;
            dists := dists || rec.d;
        END LOOP;
        n := coalesce(cardinality(ids), 0);
        SELECT count(DISTINCT x) INTO ndist FROM unnest(ids) x;
        SELECT coalesce(bool_and(prev_d IS NULL OR d >= prev_d - 1e-5), true)
        INTO mono
        FROM (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d
              FROM unnest(dists) WITH ORDINALITY AS t(d, ord)) s;
        EXECUTE format(
            'SELECT NOT EXISTS (SELECT id FROM %I EXCEPT SELECT x FROM unnest($1) x) '
            'AND NOT EXISTS (SELECT x FROM unnest($1) x EXCEPT SELECT id FROM %I)',
            c[3], c[3])
        INTO exact_match USING ids;
        INSERT INTO _nlc_res VALUES (
            c[1] || '_generic_limit_null',
            (n = 200 AND ndist = 200 AND mono AND exact_match),
            format('n=%s ndist=%s mono=%s exact=%s', n, ndist, mono, exact_match));

        -- LIMIT 5 fast path on same prepared plan
        ids := '{}';
        FOR rec IN EXECUTE format('EXECUTE %I(%L::vector, 5)', c[2], c[4]) LOOP
            ids := ids || rec.id;
        END LOOP;
        INSERT INTO _nlc_res VALUES (
            c[1] || '_generic_limit_5',
            (coalesce(cardinality(ids), 0) = 5),
            format('n=%s', coalesce(cardinality(ids), 0)));
    END LOOP;
END $$;

SELECT label, ok FROM _nlc_res ORDER BY label;
DROP TABLE _nlc_res;
DEALLOCATE p_cagra;
DEALLOCATE p_flat;
DEALLOCATE p_ivfpq;

-- ============================================================
-- 1b. PL/pgSQL cached RETURN QUERY ... LIMIT n (n=5 -> n=NULL)
-- ============================================================
CREATE FUNCTION nlc_plpgsql_cagra(p_lim int) RETURNS TABLE(id int)
LANGUAGE plpgsql AS $$
BEGIN
    RETURN QUERY
    SELECT t.id FROM nlc_cagra t
    ORDER BY t.embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'::vector
    LIMIT p_lim;
END $$;

SELECT count(*) = 5 AS plpgsql_lim5_ok FROM nlc_plpgsql_cagra(5);
SELECT count(*) = 200 AND count(DISTINCT id) = 200 AS plpgsql_lim_null_ok
FROM nlc_plpgsql_cagra(NULL);
DROP FUNCTION nlc_plpgsql_cagra(int);
RESET plan_cache_mode;

-- ============================================================
-- 2. NOT IN (ORDER BY ... without LIMIT) hashed SubPlan
-- ============================================================
SELECT nlc_plan_has(
    $q$SELECT count(*) FROM generate_series(1, 200) g WHERE g NOT IN (SELECT id FROM nlc_cagra ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]')$q$,
    'nlc_cagra_idx') AS cagra_notin_uses_index;
SELECT count(*) = 0 AS cagra_notin_exact_zero
FROM generate_series(1, 200) g
WHERE g NOT IN (SELECT id FROM nlc_cagra ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]');

SELECT nlc_plan_has(
    $q$SELECT count(*) FROM generate_series(1, 200) g WHERE g NOT IN (SELECT id FROM nlc_flat ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]')$q$,
    'nlc_flat_idx') AS flat_notin_uses_index;
SELECT count(*) = 0 AS flat_notin_exact_zero
FROM generate_series(1, 200) g
WHERE g NOT IN (SELECT id FROM nlc_flat ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]');

SELECT nlc_plan_has(
    $q$SELECT count(*) FROM generate_series(1, 200) g WHERE g NOT IN (SELECT id FROM nlc_ivfpq ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]')$q$,
    'nlc_ivfpq_idx') AS ivfpq_notin_uses_index;
SELECT count(*) = 0 AS ivfpq_notin_exact_zero
FROM generate_series(1, 200) g
WHERE g NOT IN (SELECT id FROM nlc_ivfpq ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]');

-- ============================================================
-- 3. FETCH FIRST 5 ROWS WITH TIES (200 equidistant + 150-tie/50-far)
-- ============================================================
CREATE TABLE nlc_tie_cagra (id int, embedding vector(4));
INSERT INTO nlc_tie_cagra SELECT g, '[1,0,0,0]'::vector FROM generate_series(1, 200) g;
CREATE TABLE nlc_tie_flat  (LIKE nlc_tie_cagra);
INSERT INTO nlc_tie_flat  SELECT * FROM nlc_tie_cagra;
CREATE TABLE nlc_tie_ivfpq (LIKE nlc_tie_cagra);
INSERT INTO nlc_tie_ivfpq SELECT * FROM nlc_tie_cagra;
CREATE INDEX nlc_tie_cagra_idx ON nlc_tie_cagra USING cagra (embedding vector_l2_ops);
CREATE INDEX nlc_tie_flat_idx  ON nlc_tie_flat  USING flat  (embedding vector_l2_ops);
CREATE INDEX nlc_tie_ivfpq_idx ON nlc_tie_ivfpq USING ivfpq (embedding vector_l2_ops)
    WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
ANALYZE nlc_tie_cagra; ANALYZE nlc_tie_flat; ANALYZE nlc_tie_ivfpq;

SELECT NOT nlc_plan_has(
    $q$SELECT id FROM nlc_tie_cagra ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES$q$,
    'nlc_tie_cagra_idx')
    AS cagra_ties_avoids_index;
SELECT count(*) = 200 AND count(DISTINCT id) = 200 AS cagra_ties_all_200
FROM (SELECT id FROM nlc_tie_cagra ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES) s;

SELECT NOT nlc_plan_has(
    $q$SELECT id FROM nlc_tie_flat ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES$q$,
    'nlc_tie_flat_idx')
    AS flat_ties_avoids_index;
SELECT count(*) = 200 AND count(DISTINCT id) = 200 AS flat_ties_all_200
FROM (SELECT id FROM nlc_tie_flat ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES) s;

SELECT NOT nlc_plan_has(
    $q$SELECT id FROM nlc_tie_ivfpq ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES$q$,
    'nlc_tie_ivfpq_idx')
    AS ivfpq_ties_avoids_index;
SELECT count(*) = 200 AND count(DISTINCT id) = 200 AS ivfpq_ties_all_200
FROM (SELECT id FROM nlc_tie_ivfpq ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES) s;

-- Mixed ties: 150 rows at distance 0 + 50 rows at distance 9 -> must return exactly 150!
CREATE TABLE nlc_mix_cagra (id int, embedding vector(4));
INSERT INTO nlc_mix_cagra
SELECT g, CASE WHEN g <= 150 THEN '[1,0,0,0]'::vector ELSE '[10,0,0,0]'::vector END
FROM generate_series(1, 200) g;
CREATE TABLE nlc_mix_flat (LIKE nlc_mix_cagra);
INSERT INTO nlc_mix_flat SELECT * FROM nlc_mix_cagra;
CREATE INDEX nlc_mix_cagra_idx ON nlc_mix_cagra USING cagra (embedding vector_l2_ops);
CREATE INDEX nlc_mix_flat_idx  ON nlc_mix_flat  USING flat  (embedding vector_l2_ops);
ANALYZE nlc_mix_cagra; ANALYZE nlc_mix_flat;

SELECT count(*) = 150 AND count(DISTINCT id) = 150 AND max(id) = 150 AS cagra_mix_ties_exact_150
FROM (SELECT id FROM nlc_mix_cagra ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES) s;
SELECT count(*) = 150 AND count(DISTINCT id) = 150 AND max(id) = 150 AS flat_mix_ties_exact_150
FROM (SELECT id FROM nlc_mix_flat ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES) s;

DROP TABLE nlc_tie_cagra, nlc_tie_flat, nlc_tie_ivfpq, nlc_mix_cagra, nlc_mix_flat;

-- ============================================================
-- 4. Cursor MOVE ALL & chunked FETCH across cuvs.k boundary
-- ============================================================
DO $$
DECLARE
    n int;
    c refcursor;
    rec record;
    ids int[];
    dists float8[];
    ndist int;
    mono boolean;
    q8 text := '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]';
    q4 text := '[0.5,0.3,0.1,0.7]';
    cases text[][] := ARRAY[
        ARRAY['cagra', 'nlc_cagra', q8],
        ARRAY['flat',  'nlc_flat',  q8],
        ARRAY['ivfpq', 'nlc_ivfpq', q4]
    ];
    t text[];
BEGIN
    CREATE TEMP TABLE _nlc_cur (label text, ok boolean, detail text);
    FOREACH t SLICE 1 IN ARRAY cases LOOP
        -- MOVE ALL under default cursor_tuple_fraction = 0.1
        OPEN c FOR EXECUTE format('SELECT id FROM %I ORDER BY embedding <-> %L::vector', t[2], t[3]);
        MOVE ALL IN c;
        GET DIAGNOSTICS n = ROW_COUNT;
        CLOSE c;
        INSERT INTO _nlc_cur VALUES (t[1] || '_cursor_move_all_01', n = 200, format('n=%s', n));

        -- Chunked FETCH across cuvs.k = 100 boundary (60 + 60 + rest)
        ids := '{}'; dists := '{}';
        OPEN c FOR EXECUTE format('SELECT id, embedding <-> %L::vector AS d FROM %I ORDER BY embedding <-> %L::vector', t[3], t[2], t[3]);
        LOOP
            FETCH NEXT FROM c INTO rec;
            EXIT WHEN NOT FOUND;
            ids := ids || rec.id;
            dists := dists || rec.d;
        END LOOP;
        CLOSE c;
        SELECT count(DISTINCT x) INTO ndist FROM unnest(ids) x;
        SELECT coalesce(bool_and(prev_d IS NULL OR d >= prev_d - 1e-5), true)
        INTO mono
        FROM (SELECT d, lag(d) OVER (ORDER BY ord) AS prev_d
              FROM unnest(dists) WITH ORDINALITY AS u(d, ord)) s;
        INSERT INTO _nlc_cur VALUES (
            t[1] || '_cursor_fetch_all_01',
            (coalesce(cardinality(ids), 0) = 200 AND ndist = 200 AND mono),
            format('n=%s ndist=%s mono=%s', coalesce(cardinality(ids), 0), ndist, mono));
    END LOOP;
END $$;
SELECT label, ok FROM _nlc_cur ORDER BY label;
DROP TABLE _nlc_cur;

-- ============================================================
-- 5. Plan cache GUC switch: enable_seqscan = off -> on
-- ============================================================
SET plan_cache_mode = force_generic_plan;
SET enable_seqscan = off;
PREPARE pc_cagra(vector, int) AS SELECT id, embedding <-> $1 AS d FROM nlc_cagra ORDER BY embedding <-> $1 LIMIT $2;
PREPARE pc_flat(vector, int)  AS SELECT id, embedding <-> $1 AS d FROM nlc_flat  ORDER BY embedding <-> $1 LIMIT $2;
PREPARE pc_ivfpq(vector, int) AS SELECT id, embedding <-> $1 AS d FROM nlc_ivfpq ORDER BY embedding <-> $1 LIMIT $2;
-- Materialize generic IndexScan plans while enable_seqscan = off
SELECT nlc_plan_has($q$EXECUTE pc_cagra('[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]', 5)$q$, 'nlc_cagra_idx') AS pc_cagra_cached_idx;
SELECT nlc_plan_has($q$EXECUTE pc_flat('[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]', 5)$q$, 'nlc_flat_idx')  AS pc_flat_cached_idx;
SELECT nlc_plan_has($q$EXECUTE pc_ivfpq('[0.5,0.3,0.1,0.7]', 5)$q$, 'nlc_ivfpq_idx') AS pc_ivfpq_cached_idx;
SET enable_seqscan = on;
-- The cached plan still uses IndexScan. With LIMIT NULL it must return 200 rows.
SELECT nlc_plan_has($q$EXECUTE pc_cagra('[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]', 5)$q$, 'nlc_cagra_idx') AS pc_cagra_still_idx;
DO $$
DECLARE
    rec record;
    ids int[];
    ndist int;
    q8 text := '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]';
    q4 text := '[0.5,0.3,0.1,0.7]';
    cases text[][] := ARRAY[
        ARRAY['cagra', 'pc_cagra', q8],
        ARRAY['flat',  'pc_flat',  q8],
        ARRAY['ivfpq', 'pc_ivfpq', q4]
    ];
    t text[];
BEGIN
    CREATE TEMP TABLE _nlc_pc (label text, ok boolean);
    FOREACH t SLICE 1 IN ARRAY cases LOOP
        ids := '{}';
        FOR rec IN EXECUTE format('EXECUTE %I(%L::vector, NULL)', t[2], t[3]) LOOP
            ids := ids || rec.id;
        END LOOP;
        SELECT count(DISTINCT x) INTO ndist FROM unnest(ids) x;
        INSERT INTO _nlc_pc VALUES (t[1] || '_plancache_off_to_on', coalesce(cardinality(ids), 0) = 200 AND ndist = 200);
    END LOOP;
END $$;
SELECT label, ok FROM _nlc_pc ORDER BY label;
DROP TABLE _nlc_pc;
DEALLOCATE pc_cagra;
DEALLOCATE pc_flat;
DEALLOCATE pc_ivfpq;
RESET plan_cache_mode;

-- ============================================================
-- 6. CuvsFilteredScan (cuvs.filtered_knn_hook = on) boundaries
-- ============================================================
-- Reset cpu_operator_cost to default so Sort + CuvsFilteredScan beats IndexScan
-- on bounded top-k queries (as in filter_comparison.sql).
RESET cpu_operator_cost;
SET cuvs.filtered_knn_hook = on;
SET enable_seqscan = off;
-- Normal bounded LIMIT <= cuvs.k still uses CuvsFilteredScan
SELECT nlc_plan_has(
    $q$SELECT id FROM nlc_cagra WHERE grp = 0 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT 5$q$,
    'CuvsFilteredScan') AS fhook_bounded_uses_custom;
SELECT count(*) = 5 AS fhook_bounded_returns_5
FROM (SELECT id FROM nlc_cagra WHERE grp = 0 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT 5) s;

-- Unbounded / >cuvs.k / WITH TIES / NOT IN / generic LIMIT NULL / enable_seqscan = off must return exact rows!
SELECT count(*) = 199 AND count(DISTINCT id) = 199 AS fhook_noseqscan_nolimit_all_199
FROM (SELECT id FROM nlc_cagra WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') s;
RESET enable_seqscan;

SET plan_cache_mode = force_generic_plan;
PREPARE fh_gen(int) AS
    SELECT id FROM nlc_cagra WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT $1;
DO $$
DECLARE n int := 0; r record;
BEGIN
    FOR r IN EXECUTE 'EXECUTE fh_gen(NULL)' LOOP n := n + 1; END LOOP;
    IF n <> 199 THEN RAISE EXCEPTION 'fhook generic LIMIT NULL returned % instead of 199', n; END IF;
END $$;
SELECT true AS fhook_generic_limit_null_199;
DEALLOCATE fh_gen;

-- Prepared LIMIT 10 planned at cuvs.k=100, then cuvs.k lowered to 5 before EXECUTE
SET enable_seqscan = off;
PREPARE fh_kdrop AS
    SELECT id FROM nlc_cagra WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT 10;
SELECT nlc_plan_has('EXECUTE fh_kdrop', 'CuvsFilteredScan') AS fhook_kdrop_uses_custom;
SET cuvs.k = 5;
DO $$
DECLARE n int := 0; r record;
BEGIN
    FOR r IN EXECUTE 'EXECUTE fh_kdrop' LOOP n := n + 1; END LOOP;
    IF n <> 10 THEN RAISE EXCEPTION 'fhook k-drop returned % instead of 10', n; END IF;
END $$;
SELECT true AS fhook_kdrop_returns_10;
RESET cuvs.k;
DEALLOCATE fh_kdrop;
RESET enable_seqscan;
RESET plan_cache_mode;

SET cpu_operator_cost = 5;
-- NOT IN, WITH TIES, cursor MOVE ALL, and OFFSET > cuvs.k under filtered_knn_hook = on
SELECT count(*) = 0 AS fhook_notin_exact_zero
FROM generate_series(2, 200) g
WHERE g NOT IN (SELECT id FROM nlc_cagra WHERE id > 1 ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]');

SELECT count(*) = 5 AS fhook_offset_beyond_k_exact_5
FROM (SELECT id FROM nlc_cagra WHERE id > 1
      ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'
      LIMIT 5 OFFSET 105) s;

CREATE TABLE nlc_fh_tie (id int, grp int, embedding vector(4));
INSERT INTO nlc_fh_tie SELECT g, g % 2, '[1,0,0,0]'::vector FROM generate_series(1, 300) g;
CREATE INDEX nlc_fh_tie_idx ON nlc_fh_tie USING cagra (embedding vector_l2_ops);
ANALYZE nlc_fh_tie;
RESET cpu_operator_cost;
SELECT NOT nlc_plan_has(
    $q$SELECT id FROM nlc_fh_tie WHERE grp = 0 ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES$q$,
    'CuvsFilteredScan') AS fhook_ties_avoids_custom;
SELECT count(*) = 150 AND count(DISTINCT id) = 150 AS fhook_ties_all_150
FROM (SELECT id FROM nlc_fh_tie WHERE grp = 0 ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES) s;
DO $$
DECLARE c refcursor; n int;
BEGIN
    OPEN c FOR SELECT id FROM nlc_fh_tie WHERE grp = 0 ORDER BY embedding <-> '[1,0,0,0]';
    MOVE ALL IN c;
    GET DIAGNOSTICS n = ROW_COUNT;
    CLOSE c;
    IF n <> 150 THEN RAISE EXCEPTION 'fhook cursor MOVE ALL returned % instead of 150', n; END IF;
END $$;
SELECT true AS fhook_cursor_move_all_150;
DROP TABLE nlc_fh_tie;
SET cuvs.filtered_knn_hook = off;

-- CuvsTransientBF (cuvs.gpu_bruteforce = on): WITH TIES must not be truncated
CREATE TABLE nlc_tbf_tie (id int, embedding vector(4));
INSERT INTO nlc_tbf_tie SELECT g, '[1,0,0,0]'::vector FROM generate_series(1, 200) g;
ANALYZE nlc_tbf_tie;
SET cuvs.gpu_bruteforce = on;
SELECT NOT nlc_plan_has(
    $q$SELECT id FROM nlc_tbf_tie ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES$q$,
    'CuvsTransientBF') AS tbf_ties_avoids_custom;
SELECT count(*) = 200 AND count(DISTINCT id) = 200 AS tbf_ties_all_200
FROM (SELECT id FROM nlc_tbf_tie ORDER BY embedding <-> '[1,0,0,0]' FETCH FIRST 5 ROWS WITH TIES) s;
SET cuvs.gpu_bruteforce = off;
DROP TABLE nlc_tbf_tie;
SET cpu_operator_cost = 5;

-- ============================================================
-- 7. Exact full-result ordering for cosine <=> and inner product <#>
-- ============================================================
CREATE TABLE nlc_cos (id int, embedding vector(4));
INSERT INTO nlc_cos
SELECT g, format('[%s,%s,%s,%s]', 1.0, (g * 0.05)::numeric(12,6), (g % 7) * 0.1, 0.5)::vector
FROM generate_series(1, 200) g;
CREATE TABLE nlc_ip (LIKE nlc_cos);
INSERT INTO nlc_ip SELECT * FROM nlc_cos;
CREATE INDEX nlc_cos_idx ON nlc_cos USING cagra (embedding vector_cosine_ops);
CREATE INDEX nlc_ip_idx  ON nlc_ip  USING cagra (embedding vector_ip_ops);
ANALYZE nlc_cos; ANALYZE nlc_ip;

SET enable_seqscan = off;
WITH s AS (
    SELECT row_number() OVER () AS ord, id, d
    FROM (SELECT id, embedding <=> '[1,0,0,0]' AS d FROM nlc_cos ORDER BY d) ordered
)
SELECT count(*) = 200 AND count(DISTINCT id) = 200
   AND bool_and(prev_d IS NULL OR d >= prev_d) AS cosine_planned_exact_mono
FROM (SELECT id, d, lag(d) OVER (ORDER BY ord) AS prev_d FROM s) x;

WITH s AS (
    SELECT row_number() OVER () AS ord, id, d
    FROM (SELECT id, embedding <#> '[1,0,0,0]' AS d FROM nlc_ip ORDER BY d) ordered
)
SELECT count(*) = 200 AND count(DISTINCT id) = 200
   AND bool_and(prev_d IS NULL OR d >= prev_d) AS ip_planned_exact_mono
FROM (SELECT id, d, lag(d) OVER (ORDER BY ord) AS prev_d FROM s) x;
RESET enable_seqscan;
DROP TABLE nlc_cos, nlc_ip;

-- Verify zero pg_stat_gpu_fallback inflation from all continuation cases above
-- (checked before Section 8's intentional DELETE, which legitimately triggers
-- legacy CAGRA's pre-existing MVCC short-fill fallback on CUVS_PAGE_FORMAT=0).
SELECT nlc_fallback_total('nlc_cagra_idx'::regclass) = 0 AS cagra_cont_no_fallback_stat;
SELECT nlc_fallback_total('nlc_flat_idx'::regclass) = 0  AS flat_cont_no_fallback_stat;
SELECT nlc_fallback_total('nlc_ivfpq_idx'::regclass) = 0 AS ivfpq_cont_no_fallback_stat;

-- ============================================================
-- 8. MVCC visibility, HOT updates, DELETE, and aborted subxact
-- ============================================================
UPDATE nlc_cagra SET note = 'hot_near' WHERE id IN (1, 2, 3, 4, 5);
UPDATE nlc_cagra SET note = 'hot_far'  WHERE id BETWEEN 145 AND 155;
DELETE FROM nlc_cagra WHERE id IN (10, 11, 160, 161);
UPDATE nlc_flat  SET note = 'hot_near' WHERE id IN (1, 2, 3, 4, 5);
UPDATE nlc_flat  SET note = 'hot_far'  WHERE id BETWEEN 145 AND 155;
DELETE FROM nlc_flat  WHERE id IN (10, 11, 160, 161);

BEGIN;
SAVEPOINT sp1;
INSERT INTO nlc_cagra VALUES (999, 0, 'aborted', '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]');
INSERT INTO nlc_flat  VALUES (999, 0, 'aborted', '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]');
ROLLBACK TO SAVEPOINT sp1;
COMMIT;

-- Compare generic LIMIT NULL continuation against an independent SeqScan oracle.
SET enable_seqscan = off;
SET plan_cache_mode = force_generic_plan;
PREPARE nlc_mvcc_cagra(int) AS
SELECT id, note FROM nlc_cagra ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT $1;
PREPARE nlc_mvcc_flat(int) AS
SELECT id, note FROM nlc_flat ORDER BY embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]' LIMIT $1;
SELECT nlc_plan_has($q$EXECUTE nlc_mvcc_cagra(NULL)$q$, 'nlc_cagra_idx') AS mvcc_cagra_uses_index;
SELECT nlc_plan_has($q$EXECUTE nlc_mvcc_flat(NULL)$q$, 'nlc_flat_idx') AS mvcc_flat_uses_index;
CREATE TEMP TABLE _nlc_idx_cagra AS EXECUTE nlc_mvcc_cagra(NULL);
CREATE TEMP TABLE _nlc_idx_flat AS EXECUTE nlc_mvcc_flat(NULL);
RESET enable_seqscan;

SET enable_indexscan = off;
SET enable_bitmapscan = off;
CREATE TEMP TABLE _nlc_seq_cagra AS
SELECT id, note FROM nlc_cagra ORDER BY (embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') + 0;
CREATE TEMP TABLE _nlc_seq_flat AS
SELECT id, note FROM nlc_flat  ORDER BY (embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') + 0;
RESET enable_indexscan;
RESET enable_bitmapscan;

SELECT (SELECT count(*) FROM _nlc_idx_cagra) = 196
   AND (SELECT count(DISTINCT id) FROM _nlc_idx_cagra) = 196
   AND NOT EXISTS (SELECT id, note FROM _nlc_idx_cagra EXCEPT SELECT id, note FROM _nlc_seq_cagra)
   AND NOT EXISTS (SELECT id, note FROM _nlc_seq_cagra EXCEPT SELECT id, note FROM _nlc_idx_cagra)
    AS cagra_mvcc_hot_exact_match;

SELECT (SELECT count(*) FROM _nlc_idx_flat) = 196
   AND (SELECT count(DISTINCT id) FROM _nlc_idx_flat) = 196
   AND NOT EXISTS (SELECT id, note FROM _nlc_idx_flat EXCEPT SELECT id, note FROM _nlc_seq_flat)
   AND NOT EXISTS (SELECT id, note FROM _nlc_seq_flat EXCEPT SELECT id, note FROM _nlc_idx_flat)
    AS flat_mvcc_hot_exact_match;

DROP TABLE _nlc_idx_cagra, _nlc_idx_flat, _nlc_seq_cagra, _nlc_seq_flat;

-- Prune HOT chains (creates LP_REDIRECT root pointers) + ivfpq HOT UPDATE / DELETE
UPDATE nlc_ivfpq SET note = 'hot_near' WHERE id IN (1, 2, 3);
UPDATE nlc_ivfpq SET note = 'hot_far'  WHERE id BETWEEN 150 AND 155;
DELETE FROM nlc_ivfpq WHERE id IN (10, 160);
VACUUM nlc_cagra;
VACUUM nlc_flat;
VACUUM nlc_ivfpq;

SET enable_seqscan = off;
PREPARE nlc_mvcc_ivfpq(int) AS
SELECT id, note FROM nlc_ivfpq ORDER BY embedding <-> '[0.5,0.3,0.1,0.7]' LIMIT $1;
SELECT nlc_plan_has($q$EXECUTE nlc_mvcc_ivfpq(NULL)$q$, 'nlc_ivfpq_idx') AS mvcc_ivfpq_uses_index;
CREATE TEMP TABLE _nlc_pruned_cagra AS EXECUTE nlc_mvcc_cagra(NULL);
CREATE TEMP TABLE _nlc_pruned_flat AS EXECUTE nlc_mvcc_flat(NULL);
CREATE TEMP TABLE _nlc_pruned_ivfpq AS EXECUTE nlc_mvcc_ivfpq(NULL);
DEALLOCATE nlc_mvcc_cagra;
DEALLOCATE nlc_mvcc_flat;
DEALLOCATE nlc_mvcc_ivfpq;
RESET plan_cache_mode;
RESET enable_seqscan;

SET enable_indexscan = off;
SET enable_bitmapscan = off;
CREATE TEMP TABLE _nlc_pseq_cagra AS
SELECT id, note FROM nlc_cagra ORDER BY (embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') + 0;
CREATE TEMP TABLE _nlc_pseq_flat AS
SELECT id, note FROM nlc_flat  ORDER BY (embedding <-> '[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]') + 0;
CREATE TEMP TABLE _nlc_pseq_ivfpq AS
SELECT id, note FROM nlc_ivfpq ORDER BY (embedding <-> '[0.5,0.3,0.1,0.7]') + 0;
RESET enable_indexscan;
RESET enable_bitmapscan;

SELECT (SELECT count(*) FROM _nlc_pruned_cagra) = 196
   AND (SELECT count(DISTINCT id) FROM _nlc_pruned_cagra) = 196
   AND NOT EXISTS (SELECT id, note FROM _nlc_pruned_cagra EXCEPT SELECT id, note FROM _nlc_pseq_cagra)
   AND NOT EXISTS (SELECT id, note FROM _nlc_pseq_cagra EXCEPT SELECT id, note FROM _nlc_pruned_cagra)
    AS cagra_pruned_hot_exact_match;
SELECT (SELECT count(*) FROM _nlc_pruned_flat) = 196
   AND (SELECT count(DISTINCT id) FROM _nlc_pruned_flat) = 196
   AND NOT EXISTS (SELECT id, note FROM _nlc_pruned_flat EXCEPT SELECT id, note FROM _nlc_pseq_flat)
   AND NOT EXISTS (SELECT id, note FROM _nlc_pseq_flat EXCEPT SELECT id, note FROM _nlc_pruned_flat)
    AS flat_pruned_hot_exact_match;
SELECT (SELECT count(*) FROM _nlc_pruned_ivfpq) = 198
   AND (SELECT count(DISTINCT id) FROM _nlc_pruned_ivfpq) = 198
   AND NOT EXISTS (SELECT id, note FROM _nlc_pruned_ivfpq EXCEPT SELECT id, note FROM _nlc_pseq_ivfpq)
   AND NOT EXISTS (SELECT id, note FROM _nlc_pseq_ivfpq EXCEPT SELECT id, note FROM _nlc_pruned_ivfpq)
    AS ivfpq_pruned_hot_exact_match;
DROP TABLE _nlc_pruned_cagra, _nlc_pruned_flat, _nlc_pruned_ivfpq,
           _nlc_pseq_cagra, _nlc_pseq_flat, _nlc_pseq_ivfpq;

-- ============================================================
-- 9. ReScan repeatability
-- ============================================================
SET enable_seqscan = off;
SELECT count(*) = 392 AS rescan_continuation_twice
FROM (VALUES ('[0.5,0.3,0.1,0.7,0.2,0.4,0.6,0.15]'::vector, 300),
             ('[0.1,0.2,0.3,0.4,0.5,0.6,0.7,0.8]'::vector, 400)) q(v, n),
     LATERAL (SELECT id FROM nlc_cagra ORDER BY embedding <-> q.v LIMIT q.n) s;
SELECT count(*) = 396 AS rescan_ivfpq_continuation_twice
FROM (VALUES ('[0.5,0.3,0.1,0.7]'::vector, 300),
             ('[0.1,0.2,0.3,0.4]'::vector, 400)) q(v, n),
     LATERAL (SELECT id FROM nlc_ivfpq ORDER BY embedding <-> q.v LIMIT q.n) s;
RESET enable_seqscan;

-- ============================================================
-- 10. RLS with a plain-column index
-- ============================================================
CREATE ROLE nlc_alice;
CREATE TABLE nlc_rls (id int, owner_name text, embedding vector(4));
INSERT INTO nlc_rls
SELECT g, CASE WHEN g % 2 = 0 THEN 'nlc_alice' ELSE 'nlc_other' END,
       ARRAY[g / 300.0, 0, 0, 0]::vector
FROM generate_series(1, 300) g;
CREATE INDEX nlc_rls_idx ON nlc_rls USING cagra (embedding vector_l2_ops);
ANALYZE nlc_rls;
GRANT SELECT ON nlc_rls TO nlc_alice;
ALTER TABLE nlc_rls ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON nlc_rls USING (owner_name = current_user);

SET ROLE nlc_alice;
SET cuvs.k = 50;
SET enable_seqscan = off;
SELECT ARRAY(SELECT id FROM nlc_rls ORDER BY embedding <-> '[0,0,0,0]')
       = ARRAY(SELECT g FROM generate_series(2, 300, 2) g) AS rls_planned_exact;
SET plan_cache_mode = force_generic_plan;
PREPARE nlc_rls_cont(int) AS
SELECT count(*) = 150 AND count(DISTINCT id) = 150
   AND count(*) FILTER (WHERE owner_name <> 'nlc_alice') = 0 AS rls_generic_all_visible_zero_hidden
FROM (SELECT id, owner_name FROM nlc_rls ORDER BY embedding <-> '[0,0,0,0]' LIMIT $1) s;
-- Page-format CAGRA excludes a protected index at cost estimation.
-- Legacy CAGRA can still serve the generic query through an IndexScan.
EXECUTE nlc_rls_cont(NULL);
DEALLOCATE nlc_rls_cont;
RESET plan_cache_mode;
RESET enable_seqscan;
RESET cuvs.k;
RESET ROLE;

-- The shortlist's rounded distances can choose the wrong WITH TIES boundary.
-- Ids 3 and 4 are one float32 ulp of the squared distance nearer than ids 1 and 2:
-- the shortlist rounds the two groups to the same value, while pgvector's float
-- sum separates them. The values are picked so every accumulation order pgvector
-- uses (scalar, SSE/AVX2 pairwise, fused multiply-add, AVX-512) keeps ids 3 and 4
-- strictly nearer. Values whose float sum depends on the order or on fused
-- multiply-add tie under pgvector 1.0 on AVX-512 CPUs, which hides the boundary.
CREATE TABLE nlc_rounded_ties (id int, v vector(4));
INSERT INTO nlc_rounded_ties VALUES
    (1, '[0.5544927716255188,0.9729653596878052,0.8372853994369507,0.5312479734420776]'),
    (2, '[0.5544927716255188,0.9729653596878052,0.8372853994369507,0.5312479734420776]'),
    (3, '[0.5544927716255188,0.9729653596878052,0.8372853994369507,0.5312478542327881]'),
    (4, '[0.5544927716255188,0.9729653596878052,0.8372853994369507,0.5312478542327881]');
CREATE TABLE nlc_rounded_cagra AS TABLE nlc_rounded_ties;
CREATE TABLE nlc_rounded_ivfpq AS TABLE nlc_rounded_ties;
CREATE INDEX nlc_rounded_ties_i ON nlc_rounded_ties USING flat (v vector_l2_ops);
CREATE INDEX nlc_rounded_cagra_i ON nlc_rounded_cagra USING cagra (v vector_l2_ops);
CREATE INDEX nlc_rounded_ivfpq_i ON nlc_rounded_ivfpq USING ivfpq (v vector_l2_ops)
    WITH (n_lists = 2, pq_bits = 8, pq_dim = 2);
SET enable_seqscan = off;
SET cuvs.k = 2;

-- The two closer rows must come first. Order within a distance tie is unspecified.
SELECT ARRAY(SELECT id > 2 FROM nlc_rounded_ties ORDER BY v <-> '[0,0,0,0]')
       = ARRAY[true,true,false,false] AS flat_exact_from_first;
SELECT ARRAY(SELECT id > 2 FROM nlc_rounded_cagra ORDER BY v <-> '[0,0,0,0]')
       = ARRAY[true,true,false,false] AS cagra_exact_from_first;
SELECT ARRAY(SELECT id > 2 FROM nlc_rounded_ivfpq ORDER BY v <-> '[0,0,0,0]')
       = ARRAY[true,true,false,false] AS ivfpq_exact_from_first;

SET cuvs.filtered_knn_hook = on;
SELECT ARRAY(SELECT id > 2 FROM nlc_rounded_cagra WHERE id <> 4 ORDER BY v <-> '[0,0,0,0]')
       = ARRAY[true,false,false] AS filtered_exact_from_first;
RESET cuvs.filtered_knn_hook;

SET cursor_tuple_fraction = 1;
BEGIN;
DECLARE nlc_exact_scroll SCROLL CURSOR FOR
    SELECT id > 2 AS nearer FROM nlc_rounded_ties ORDER BY v <-> '[0,0,0,0]';
MOVE ALL IN nlc_exact_scroll;
FETCH BACKWARD ALL IN nlc_exact_scroll;
ROLLBACK;
RESET cursor_tuple_fraction;
SELECT array_agg(id ORDER BY id) = ARRAY[3,4] AS with_ties_uses_exact_boundary
FROM (SELECT id FROM nlc_rounded_ties ORDER BY v <-> '[0,0,0,0]'
      FETCH FIRST 1 ROWS WITH TIES) AS tied;
RESET cuvs.k;
RESET enable_seqscan;
DROP TABLE nlc_rounded_ties, nlc_rounded_cagra, nlc_rounded_ivfpq;

-- Unindexed NULLs belong at the end of an ascending distance scan.
CREATE TABLE nlc_null_cagra (id int, v vector(4));
INSERT INTO nlc_null_cagra VALUES
    (1, '[1,0,0,0]'), (2, '[2,0,0,0]'), (3, '[3,0,0,0]'), (4, NULL), (5, NULL);
CREATE TABLE nlc_null_flat (LIKE nlc_null_cagra);
INSERT INTO nlc_null_flat SELECT * FROM nlc_null_cagra;
CREATE TABLE nlc_null_ivfpq (LIKE nlc_null_cagra);
INSERT INTO nlc_null_ivfpq SELECT * FROM nlc_null_cagra;
CREATE INDEX nlc_null_cagra_i ON nlc_null_cagra USING cagra (v vector_l2_ops);
CREATE INDEX nlc_null_flat_i ON nlc_null_flat USING flat (v vector_l2_ops);
CREATE INDEX nlc_null_ivfpq_i ON nlc_null_ivfpq USING ivfpq (v vector_l2_ops)
    WITH (n_lists = 2, pq_bits = 8, pq_dim = 2);
SET enable_seqscan = off;
SET cuvs.k = 2;
SELECT ARRAY(SELECT v IS NULL FROM nlc_null_cagra ORDER BY v <-> '[0,0,0,0]')
       = ARRAY[false,false,false,true,true] AS cagra_includes_nulls_last;
SELECT ARRAY(SELECT v IS NULL FROM nlc_null_flat ORDER BY v <-> '[0,0,0,0]')
       = ARRAY[false,false,false,true,true] AS flat_includes_nulls_last;
SELECT ARRAY(SELECT v IS NULL FROM nlc_null_ivfpq ORDER BY v <-> '[0,0,0,0]')
       = ARRAY[false,false,false,true,true] AS ivfpq_includes_nulls_last;
SELECT ARRAY(SELECT v IS NULL FROM nlc_null_flat ORDER BY v <-> '[0,0,0,0]' NULLS FIRST)
       = ARRAY[true,true,false,false,false] AS planned_nulls_first;

-- The same NULL tail must survive a generic index plan that drains at execution.
SET plan_cache_mode = force_generic_plan;
DO $$
DECLARE
    am text;
    got boolean[];
BEGIN
    FOREACH am IN ARRAY ARRAY['cagra', 'flat', 'ivfpq'] LOOP
        EXECUTE format('PREPARE null_tail(int) AS SELECT v IS NULL AS missing
                        FROM %I ORDER BY v <-> %L LIMIT $1', 'nlc_null_' || am, '[0,0,0,0]');
        IF NOT nlc_plan_has('EXECUTE null_tail(NULL)', 'nlc_null_' || am || '_i') THEN
            RAISE EXCEPTION '% did not use its index for generic LIMIT NULL', am;
        END IF;
        CREATE TEMP TABLE nlc_null_got AS EXECUTE null_tail(NULL);
        SELECT array_agg(missing ORDER BY ctid) INTO got FROM nlc_null_got;
        IF got IS DISTINCT FROM ARRAY[false,false,false,true,true] THEN
            RAISE EXCEPTION '% returned wrong NULL tail: %', am, got;
        END IF;
        DROP TABLE nlc_null_got;
        DEALLOCATE null_tail;
    END LOOP;
END $$;
RESET plan_cache_mode;

BEGIN;
DECLARE nlc_null_scroll SCROLL CURSOR FOR
    SELECT v IS NULL AS null_vector FROM nlc_null_flat ORDER BY v <-> '[0,0,0,0]';
MOVE ALL IN nlc_null_scroll;
FETCH BACKWARD 2 IN nlc_null_scroll;
ROLLBACK;
-- An AM path with two distance keys cannot provide that ordering or continue.
SELECT NOT nlc_plan_has(
    $q$SELECT id FROM nlc_null_flat ORDER BY v <-> '[0,0,0,0]', v <-> '[6,0,0,0]'$q$,
    'nlc_null_flat_i') AS two_distance_keys_avoid_index;
SELECT count(*) = 5 AS two_distance_keys_return_all
FROM (SELECT id FROM nlc_null_flat
      ORDER BY v <-> '[0,0,0,0]', v <-> '[6,0,0,0]') s;
RESET cuvs.k;
RESET enable_seqscan;
DROP TABLE nlc_null_cagra, nlc_null_flat, nlc_null_ivfpq;

-- Cleanup
RESET cpu_operator_cost;
RESET cuvs.enable_phys_cost;
RESET cuvs.ivfpq_n_probes;
RESET max_parallel_workers_per_gather;
DROP TABLE nlc_rls, nlc_cagra, nlc_flat, nlc_ivfpq;
DROP ROLE nlc_alice;
DROP FUNCTION nlc_plan_has(text, text);
DROP FUNCTION nlc_fallback_total(regclass);
