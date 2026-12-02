-- ivfpq_unsupported.sql: unsupported paths on an IVF-PQ index report clear
-- SQLSTATEs (0A000, DETAIL, HINT) or NOTICEs matching shard_unsupported.sql,
-- while supported paths (plain search, filtered/RLS index scan with PG recheck,
-- manual load/pin/unpin/unload) continue to answer. Also guards against the
-- reloption aliasing bug where n_lists > 224 was read as CAGRA graph_degree.
\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;

SET cuvs.index_dir = '/tmp/cuvs_indexes';

CREATE FUNCTION iu_try(query text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    n bigint; st text; msg text; det text; hnt text;
BEGIN
    EXECUTE 'SELECT count(*) FROM (' || query || ') q' INTO n;
    RETURN 'ok ' || n;
EXCEPTION WHEN OTHERS THEN
    GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, msg = MESSAGE_TEXT, det = PG_EXCEPTION_DETAIL, hnt = PG_EXCEPTION_HINT;
    RETURN st || ' | ' || msg || ' | ' || det || ' | ' || hnt;
END $$;

CREATE FUNCTION iu_exec(stmt text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    st text; msg text; det text; hnt text;
BEGIN
    EXECUTE stmt;
    RETURN 'ok';
EXCEPTION WHEN OTHERS THEN
    GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, msg = MESSAGE_TEXT, det = PG_EXCEPTION_DETAIL, hnt = PG_EXCEPTION_HINT;
    RETURN st || ' | ' || msg || ' | ' || det || ' | ' || hnt;
END $$;

CREATE FUNCTION iu_explain_reason(query text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (ANALYZE, COSTS OFF) ' || query LOOP
        IF line ~ 'Extra Reason:' THEN
            RETURN btrim(line);
        END IF;
    END LOOP;
    RETURN 'none';
END $$;

CREATE TABLE iu (id int, grp int, embedding vector(8) NOT NULL) WITH (autovacuum_enabled = off);
INSERT INTO iu
SELECT g, g % 4,
       format('[%s,%s,%s,%s,1,0,0,0]', g, g % 7, g % 13, g % 19)::vector
FROM generate_series(1, 300) g;

-- n_lists = 256 > 224 (CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE): before the
-- reloption aliasing fix, cuvsamcostestimate read n_lists as graph_degree and
-- blocked GPU scans with CUVS_FB_GRAPH_DEGREE.
CREATE INDEX iu_idx ON iu USING ivfpq (embedding vector_l2_ops)
    WITH (n_lists = 256, pq_dim = 4, pq_bits = 8);

SET enable_seqscan = off;
SET cuvs.k = 32;
SET cuvs.ivfpq_n_probes = 32;

-- 1. Plain IVF-PQ GPU index scan answers and uses the index (not blocked by n_lists > 224).
SELECT iu_try($q$SELECT id FROM iu ORDER BY embedding <-> '[3,3,3,3,1,0,0,0]' LIMIT 5$q$) AS plain_search;
SELECT pg_cuvs_last_search_index() = 'iu_idx'::regclass AS used_ivfpq_index;

-- 2. Filtered search: cuvs_filtered_knn refuses IVF-PQ with 0A000, DETAIL and HINT.
SELECT iu_try($q$SELECT * FROM cuvs_filtered_knn('iu_idx'::regclass, '[3,3,3,3,1,0,0,0]'::vector, NULL::tid[], 5)$q$)
    AS filtered_knn_refused;

-- Filtered WHERE + ORDER BY ... LIMIT answers via ordinary IndexScan + PG post-filter.
SELECT iu_try($q$SELECT id FROM iu WHERE grp = 0 ORDER BY embedding <-> '[3,3,3,3,1,0,0,0]' LIMIT 3$q$)
    AS filtered_where_scan;

-- 3. Row-level security: ordinary IndexScan respects RLS via heap recheck.
CREATE ROLE iu_rls_user;
GRANT SELECT ON iu TO iu_rls_user;
ALTER TABLE iu ENABLE ROW LEVEL SECURITY;
CREATE POLICY iu_pol ON iu FOR SELECT TO iu_rls_user USING (id <= 100);
SET ROLE iu_rls_user;
SELECT count(*) > 0 AND bool_and(id <= 100) AS rls_policy_held
FROM (SELECT id FROM iu ORDER BY embedding <-> '[3,3,3,3,1,0,0,0]' LIMIT 5) q;
RESET ROLE;
DROP POLICY iu_pol ON iu;
ALTER TABLE iu DISABLE ROW LEVEL SECURITY;
REVOKE ALL ON iu FROM iu_rls_user;
DROP ROLE iu_rls_user;

-- 4. cuvs.search_more: normal IVF-PQ search answers, EXPLAIN shows Extra Reason: ivfpq,
-- and one NOTICE is raised per backend.
SET cuvs.search_more = on;
SELECT iu_explain_reason($q$SELECT id FROM iu ORDER BY embedding <-> '[3,3,3,3,1,0,0,0]' LIMIT 5$q$)
    AS search_more_first;
-- Second call in the same backend does not repeat the NOTICE.
SELECT iu_explain_reason($q$SELECT id FROM iu ORDER BY embedding <-> '[3,3,3,3,1,0,0,0]' LIMIT 5$q$)
    AS search_more_second;
RESET cuvs.search_more;

-- 5. pg_cuvs_compact and VACUUM: skip compaction with NOTICE and REINDEX HINT.
SELECT pg_cuvs_compact('iu_idx'::regclass);
DELETE FROM iu WHERE id <= 10;
VACUUM iu;

-- 6. Manual cache management (unload / load / pin / unpin): supported on IVF-PQ.
SELECT pg_cuvs_unload('iu_idx'::regclass) AS manual_unload;
SELECT pg_cuvs_load('iu_idx'::regclass) AS manual_load;
SELECT pg_cuvs_pin('iu_idx'::regclass) AS manual_pin;
SELECT pg_cuvs_unpin('iu_idx'::regclass) AS manual_unpin;

-- 7. pg_cuvs_hnsw with an IVF-PQ source refuses with 0A000, DETAIL and HINT.
SELECT iu_exec($s$CREATE INDEX iu_hnsw ON iu USING pg_cuvs_hnsw (embedding vector_l2_ops) WITH (source = 'iu_idx')$s$)
    AS hnsw_source_refused;

-- Cleanup
DROP TABLE iu;
DROP FUNCTION iu_try(text);
DROP FUNCTION iu_exec(text);
DROP FUNCTION iu_explain_reason(text);
