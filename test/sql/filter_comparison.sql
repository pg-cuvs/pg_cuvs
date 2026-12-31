-- filter_comparison.sql — D-wedge spike (ADR-063): compare Option B (Function API)
--   vs Option A (Custom Scan hook) for GPU-filtered brute-force kNN.
--
-- Tests:
--   (1) Correctness: cuvs_filtered_knn() returns rows only from the target tenant.
--   (2) pgvector compatibility: Option A Custom Scan hook produces the same
--       tenant-confinement as Option B without explicit SQL changes.
--   (3) Degrade: NULL filter_tids falls back to unfiltered BF (returns k rows).
--
-- REQUIRES: pg_cuvs_server running with BF (brute_force) index mode.
--   Build each CAGRA index with cuvs.search_mode=brute_force to ensure the
--   .vectors sidecar is generated (BF requires it).

\set ON_ERROR_STOP off
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
SET cuvs.index_dir = '/tmp/cuvs_indexes';

-- ---- Schema ----
DROP TABLE IF EXISTS fc CASCADE;
CREATE TABLE fc (
    tenant_id  int     NOT NULL,
    row_id     bigint  NOT NULL,
    v          vector(8)
);

-- 4 tenants x 200 rows, dim=8, distinct per-row vectors.
SELECT setseed(0.42);
INSERT INTO fc
SELECT t, t * 1000 + g,
       array_agg(round((random() * 0.9 + 0.05)::numeric, 4) ORDER BY d)::real[]::vector(8)
FROM generate_series(1, 4) t,
     generate_series(1, 200) g,
     generate_series(1, 8) d
GROUP BY t, g;

SET cuvs.search_mode = brute_force;
SET cuvs.k = 20;
SET max_parallel_workers_per_gather = 0;

CREATE INDEX fc_cagra ON fc USING cagra (v vector_l2_ops);

-- ----------------------------------------------------------------
-- Test 1: Option B — cuvs_filtered_knn function API
--
-- Build the tenant-1 TID set explicitly and call the function.
-- ----------------------------------------------------------------

-- Encode tenant-1 TIDs as bigint (block<<16 | off).
-- Results must all belong to tenant_id=1.

SELECT count(*) AS n, count(*) FILTER (WHERE tenant_id <> 1) AS wrong_tenant
FROM (
    SELECT fc.tenant_id
    FROM cuvs_filtered_knn(
        'fc_cagra'::regclass,
        '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8),
        ARRAY(
            SELECT (((ctid::text::point)[0])::bigint << 16)
                 | (((ctid::text::point)[1])::bigint)
            FROM fc WHERE tenant_id = 1
            ORDER BY 1
        ),
        10
    ) f
    JOIN fc ON fc.ctid = f.ctid
) s;

-- NULL filter_tids → unfiltered, expect 10 rows.
SELECT count(*) AS n_unfiltered
FROM cuvs_filtered_knn(
    'fc_cagra'::regclass,
    '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8),
    NULL::bigint[],
    10
) f;

-- ----------------------------------------------------------------
-- Test 1b: Option B — tid[] type-safe overload
--
-- Same correctness check using the tid[] overload; no manual encoding.
-- ----------------------------------------------------------------

SELECT count(*) AS n, count(*) FILTER (WHERE tenant_id <> 1) AS wrong_tenant
FROM (
    SELECT fc.tenant_id
    FROM cuvs_filtered_knn(
        'fc_cagra'::regclass,
        '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8),
        ARRAY(SELECT ctid FROM fc WHERE tenant_id = 1),
        10
    ) f
    JOIN fc ON fc.ctid = f.ctid
) s;

-- NULL tid[] → unfiltered, expect 10 rows.
SELECT count(*) AS n_unfiltered
FROM cuvs_filtered_knn(
    'fc_cagra'::regclass,
    '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8),
    NULL::tid[],
    10
) f;

SELECT count(*) AS empty_bigint
FROM cuvs_filtered_knn(
    'fc_cagra'::regclass,
    '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8),
    ARRAY[]::bigint[],
    10
) f;

SELECT count(*) AS empty_tid
FROM cuvs_filtered_knn(
    'fc_cagra'::regclass,
    '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8),
    ARRAY[]::tid[],
    10
) f;

WITH asc_results AS MATERIALIZED (
    SELECT ctid
    FROM cuvs_filtered_knn(
        'fc_cagra'::regclass,
        '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8),
        ARRAY(
            SELECT (((ctid::text::point)[0])::bigint << 16)
                 | (((ctid::text::point)[1])::bigint)
            FROM fc WHERE tenant_id = 1
            ORDER BY 1
        ),
        10
    )
), desc_results AS MATERIALIZED (
    SELECT ctid
    FROM cuvs_filtered_knn(
        'fc_cagra'::regclass,
        '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8),
        ARRAY(
            SELECT (((ctid::text::point)[0])::bigint << 16)
                 | (((ctid::text::point)[1])::bigint)
            FROM fc WHERE tenant_id = 1
            ORDER BY 1 DESC
        ),
        10
    )
)
SELECT (SELECT array_agg(ctid::text ORDER BY ctid::text) FROM asc_results)
     = (SELECT array_agg(ctid::text ORDER BY ctid::text) FROM desc_results)
       AS same_results;

DROP TABLE IF EXISTS fc_anti CASCADE;
CREATE TABLE fc_anti (row_id int NOT NULL, v vector(2));
INSERT INTO fc_anti
SELECT g, ARRAY[g::real, 0::real]::vector(2)
FROM generate_series(1, 256) g;
CREATE INDEX fc_anti_cagra ON fc_anti USING cagra (v vector_l2_ops);
SET cuvs.stream_bf_chunk_vectors = 32;

CREATE TEMP TABLE fc_anti_filter (encoded_tid bigint);
INSERT INTO fc_anti_filter
SELECT (((ctid::text::point)[0])::bigint << 16)
     | (((ctid::text::point)[1])::bigint)
FROM fc_anti
WHERE row_id > 128
ORDER BY 1 DESC;

SELECT count(*) AS n, min(row_id) AS min_id, max(row_id) AS max_id
FROM cuvs_filtered_knn(
    'fc_anti_cagra'::regclass,
    '[0,0]'::vector(2),
    ARRAY(SELECT encoded_tid FROM fc_anti_filter),
    10
) f
JOIN fc_anti ON fc_anti.ctid = f.ctid;

-- The selectivity (0.5) picks the brute-force filter. A legacy index built in
-- cagra mode has no brute-force index, so the daemon streams the filter set from
-- the .vectors sidecar (stream_bf). A page-format build (cuvs.page_resident_search
-- defined) has no sidecar: the first request finds no resident brute-force copy,
-- is answered exactly from the heap and starts that copy, which then serves the
-- filter (brute_force). Repeat the call until it does; a legacy build is served
-- on the first call.
DO $$
BEGIN
    IF current_setting('cuvs.page_resident_search', true) IS NOT NULL THEN
        FOR attempt IN 1..50 LOOP
            PERFORM count(*) FROM cuvs_filtered_knn(
                'fc_anti_cagra'::regclass, '[0,0]'::vector(2),
                ARRAY(SELECT encoded_tid FROM fc_anti_filter), 10);
            EXIT WHEN (SELECT search_mode FROM pg_stat_gpu_search
                       WHERE index_oid = 'fc_anti_cagra'::regclass) = 'brute_force';
            PERFORM pg_sleep(0.1);
        END LOOP;
    END IF;
END
$$;

SELECT search_mode = CASE WHEN current_setting('cuvs.page_resident_search', true) IS NULL
                          THEN 'stream_bf' ELSE 'brute_force' END AS anti_mode_ok
FROM pg_stat_gpu_search
WHERE index_oid = 'fc_anti_cagra'::regclass;

DELETE FROM fc_anti WHERE row_id BETWEEN 129 AND 143;
SET cuvs.socket_path = '';
VACUUM fc_anti;
RESET cuvs.socket_path;

SELECT count(*) AS n, min(row_id) AS min_id, max(row_id) AS max_id
FROM cuvs_filtered_knn(
    'fc_anti_cagra'::regclass,
    '[0,0]'::vector(2),
    ARRAY(SELECT encoded_tid FROM fc_anti_filter),
    10
) f
JOIN fc_anti ON fc_anti.ctid = f.ctid;

RESET cuvs.stream_bf_chunk_vectors;
DROP TABLE fc_anti CASCADE;

-- ----------------------------------------------------------------
-- Test 2: Option A — Custom Scan hook
--
-- Transparent SQL: WHERE tenant_id=1 ORDER BY v <-> q LIMIT 10.
-- All returned rows must be from tenant_id=1.
-- ----------------------------------------------------------------

SET cuvs.filtered_knn_hook = on;
SET enable_seqscan = off;

-- Verify plan shows CuvsFilteredScan node.
EXPLAIN (COSTS OFF)
SELECT row_id FROM fc
WHERE tenant_id = 1
ORDER BY v <-> '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8)
LIMIT 10;

-- Verify results are tenant-confined.
SELECT count(*) AS n, count(*) FILTER (WHERE tenant_id <> 1) AS wrong_tenant
FROM (
    SELECT fc.tenant_id
    FROM fc
    WHERE tenant_id = 1
    ORDER BY v <-> '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8)
    LIMIT 10
) s;

-- ----------------------------------------------------------------
-- Test 3: Regression — hook off restores normal plan shape
-- ----------------------------------------------------------------

CREATE FUNCTION pg_temp._fc_plan(q text) RETURNS SETOF text
LANGUAGE plpgsql AS $$
DECLARE line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
        IF line !~ '^\s*Disabled: true$' THEN RETURN NEXT line; END IF;
    END LOOP;
END $$;

SET cuvs.filtered_knn_hook = off;
SET enable_seqscan = off;

SELECT pg_temp._fc_plan(
    'SELECT row_id FROM fc WHERE tenant_id = 1 ORDER BY v <-> ''[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]''::vector(8) LIMIT 10'
) AS "QUERY PLAN";

SELECT count(*) > 0 AS got_rows, count(*) FILTER (WHERE tenant_id <> 1) AS wrong_tenant
FROM (
    SELECT fc.tenant_id FROM fc
    WHERE tenant_id = 1
    ORDER BY v <-> '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8)
    LIMIT 10
) s;
SELECT pg_cuvs_last_search_index() = 'fc_cagra'::regclass AS used_postfilter_cagra;

-- ----------------------------------------------------------------
-- Test 4: 3O pre-filter path (GPU BITSET) — forced via GUC
--
-- threshold=1.0 means selectivity < 1.0 is always true, so every
-- filtered call takes the 3O path regardless of filter size.
-- Correctness criterion: same as D-wedge — all results in tenant 1.
-- ----------------------------------------------------------------

SET cuvs.filtered_knn_hook = off;
SET cuvs.filter_auto_threshold = 1.0;

SELECT count(*) AS n, count(*) FILTER (WHERE tenant_id <> 1) AS wrong_tenant
FROM (
    SELECT fc.tenant_id
    FROM cuvs_filtered_knn(
        'fc_cagra'::regclass,
        '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8),
        ARRAY(SELECT ctid FROM fc WHERE tenant_id = 1),
        10
    ) f
    JOIN fc ON fc.ctid = f.ctid
) s;

-- Regression guard: 3O must ACTUALLY engage on a freshly-built index, not
-- silently degrade to the D-wedge post-filter. The reverse map is now built at
-- build time (finish_build_commit), so the CAGRA-first prefilter runs here.
SELECT search_mode AS mode_forced_3o
FROM pg_stat_gpu_search WHERE index_oid = 'fc_cagra'::regclass;

-- Force D-wedge by setting threshold=0.0; same correctness expected.
SET cuvs.filter_auto_threshold = 0.0;

SELECT count(*) AS n, count(*) FILTER (WHERE tenant_id <> 1) AS wrong_tenant
FROM (
    SELECT fc.tenant_id
    FROM cuvs_filtered_knn(
        'fc_cagra'::regclass,
        '[0.5,0.3,0.7,0.2,0.8,0.4,0.6,0.1]'::vector(8),
        ARRAY(SELECT ctid FROM fc WHERE tenant_id = 1),
        10
    ) f
    JOIN fc ON fc.ctid = f.ctid
) s;

-- D-wedge post-filter path: gpu brute_force over the corpus.
SELECT search_mode AS mode_forced_dwedge
FROM pg_stat_gpu_search WHERE index_oid = 'fc_cagra'::regclass;

RESET cuvs.filter_auto_threshold;

-- ----------------------------------------------------------------
-- Cleanup
-- ----------------------------------------------------------------

SET cuvs.filtered_knn_hook = off;
SET enable_seqscan = on;
DROP TABLE fc CASCADE;
