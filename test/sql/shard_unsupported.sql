-- shard_unsupported.sql: a path a sharded CAGRA index does not support stops with SQLSTATE 0A000,
-- a message that names the path and the index, and a HINT with the way to an index that supports
-- it. Before, a filtered search of a sharded index ended as XX000 "search failed (status 1)".
-- The paths it does support still answer.
--
-- A page-format build refuses cuvs.shard_count > 1, so there the index is unsharded and every path
-- answers. Each check compares the result with what this build should answer, so both builds print
-- the same lines.
\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;

SET cuvs.index_dir = '/tmp/cuvs_indexes';
SELECT current_setting('cuvs.page_resident_search', true) IS NOT NULL AS page_build \gset

-- 'ok' with the number of rows, or the SQLSTATE, message, detail and hint.
CREATE FUNCTION su_try(query text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    n bigint; st text; msg text; det text; hnt text;
BEGIN
    EXECUTE 'SELECT count(*) FROM (' || query || ') q' INTO n;
    RETURN 'ok ' || n;
EXCEPTION WHEN OTHERS THEN
    GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, msg = MESSAGE_TEXT, det = PG_EXCEPTION_DETAIL, hnt = PG_EXCEPTION_HINT;
    RETURN st || ' | ' || msg || ' | ' || det || ' | ' || hnt;
END $$;
-- 'ok', or the SQLSTATE, message, detail and hint of a statement.
CREATE FUNCTION su_exec(stmt text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    st text; msg text; det text; hnt text;
BEGIN
    EXECUTE stmt;
    RETURN 'ok';
EXCEPTION WHEN OTHERS THEN
    GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, msg = MESSAGE_TEXT, det = PG_EXCEPTION_DETAIL, hnt = PG_EXCEPTION_HINT;
    RETURN st || ' | ' || msg || ' | ' || det || ' | ' || hnt;
END $$;
CREATE FUNCTION su_expect(query text, expected text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    r text := su_try(query);
BEGIN
    RETURN CASE WHEN r = expected THEN 'as expected' ELSE r END;
END $$;

-- What a refused filtered search of su_idx answers on this build.
SELECT CASE WHEN :'page_build'::boolean THEN 'ok 5' ELSE
    '0A000 | pg_cuvs: filtered search is not supported on sharded index "su_idx" | Only a single-GPU CAGRA '
    'index filters on the GPU; a sharded one searches each shard without the filter. | To filter on the GPU, '
    'rebuild the index as a single-GPU CAGRA index: SET cuvs.shard_count = 1; REINDEX INDEX su_idx;' END
    AS filter_refused \gset

SELECT CASE WHEN :'page_build'::boolean THEN 'ok' ELSE
    '0A000 | pg_cuvs_hnsw: source index "su_idx" is sharded | A pg_cuvs_hnsw index is built from the graph of '
    'one CAGRA index; a sharded index has one graph per shard. | Use a single-GPU CAGRA index as the source: SET '
    'cuvs.shard_count = 1; REINDEX INDEX su_idx;' END AS hnsw_refused \gset

CREATE TABLE su (id int, embedding vector(4) NOT NULL) WITH (autovacuum_enabled = off);
INSERT INTO su SELECT g, format('[%s,%s,1,0]', g, g % 7)::vector FROM generate_series(1, 200) g;
SET client_min_messages = warning;
\if :page_build
\else
SET cuvs.shard_count = 2;
\endif
CREATE INDEX su_idx ON su USING cagra (embedding vector_l2_ops);
RESET cuvs.shard_count;
RESET client_min_messages;
SET enable_seqscan = off;

-- An unfiltered search answers, through the index scan and through cuvs_filtered_knn without a list.
SELECT su_try($q$SELECT id FROM su ORDER BY embedding <-> '[3,3,1,0]' LIMIT 5$q$) AS plain_search;
SELECT su_try($q$SELECT * FROM cuvs_filtered_knn('su_idx'::regclass, '[3,3,1,0]'::vector, NULL::tid[], 5)$q$)
    AS filtered_knn_without_list;

-- A filtered search with a TID list, and the filtered custom scan, are refused. At this selectivity (0.25, above
-- cuvs.stream_bf_selectivity_threshold) both go to the daemon's filtered search. The planner takes the custom
-- scan only when it is cheaper than the index scan, which depends on the hardware profile; with index scans off,
-- the custom scan is the only GPU path, on every build.
CREATE FUNCTION su_plan_has(query text, node text) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE
    line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || query LOOP
        IF strpos(line, node) > 0 THEN
            RETURN true;
        END IF;
    END LOOP;
    RETURN false;
END $$;
SELECT su_expect($q$SELECT * FROM cuvs_filtered_knn('su_idx'::regclass, '[3,3,1,0]'::vector,
                    ARRAY(SELECT ctid FROM su WHERE id <= 50), 5)$q$, :'filter_refused') AS filtered_knn_refused;
SET cuvs.filtered_knn_hook = on;
SET enable_indexscan = off;
SELECT su_plan_has($q$SELECT id FROM su WHERE id <= 50 ORDER BY embedding <-> '[3,3,1,0]' LIMIT 5$q$,
                   'CuvsFilteredScan') AS filtered_scan_planned;
SELECT su_expect($q$SELECT id FROM su WHERE id <= 50 ORDER BY embedding <-> '[3,3,1,0]' LIMIT 5$q$, :'filter_refused')
    AS filtered_scan_refused;
RESET enable_indexscan;
RESET cuvs.filtered_knn_hook;

-- A load that finds no GPU for a shard names the shard, and the hint says how shards are placed. A page-format
-- build answers the search from the table instead (admission_reject). This runs before any row is deleted:
-- deleted rows past the drift limit send searches to the CPU, which loads nothing.
\if :page_build
\else
-- A shard of 100 rows of 4 dimensions is estimated at 27,200 bytes, above this budget.
SELECT pg_cuvs_set_vram_budget(20000) \g /dev/null
SELECT pg_cuvs_unload('su_idx');
CREATE FUNCTION su_error(query text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    st text; msg text; hnt text;
BEGIN
    EXECUTE query;
    RETURN 'ok';
EXCEPTION WHEN OTHERS THEN
    GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, msg = MESSAGE_TEXT, hnt = PG_EXCEPTION_HINT;
    RETURN st || ' | ' || msg || ' | ' || hnt;
END $$;
SELECT su_error($q$SELECT id FROM su ORDER BY embedding <-> '[3,3,1,0]' LIMIT 1$q$) AS sharded_load_refused;
SELECT r->>'requester' AS requester, r->>'shard' AS shard FROM pg_cuvs_last_rejection() r;
DROP FUNCTION su_error(text);
SELECT pg_cuvs_set_vram_budget(0) \g /dev/null
SET client_min_messages = warning;
SELECT pg_cuvs_reset_circuit('su_idx') \g /dev/null
RESET client_min_messages;
\endif

-- A pg_cuvs_hnsw index built from it is refused. (A page-format build imports the graph, with a NOTICE that
-- names OIDs.)
SET client_min_messages = warning;
SELECT CASE WHEN r = :'hnsw_refused' THEN 'as expected' ELSE r END AS hnsw_source_refused
FROM su_exec($q$CREATE INDEX su_h ON su USING pg_cuvs_hnsw (embedding vector_l2_ops) WITH (source = su_idx)$q$) r;
DROP INDEX IF EXISTS su_h;
RESET client_min_messages;

-- An HNSW index built from a single-GPU source, whose source is then rebuilt with shards, is rebuilt from the heap
-- at its next REINDEX, with the reason in a NOTICE.
CREATE TABLE su2 (id int, embedding vector(4));
INSERT INTO su2 SELECT g, format('[%s,%s,1,0]', g, g % 5)::vector FROM generate_series(1, 120) g;
SET client_min_messages = warning;
CREATE INDEX su2_src ON su2 USING cagra (embedding vector_l2_ops);
CREATE INDEX su2_h ON su2 USING pg_cuvs_hnsw (embedding vector_l2_ops) WITH (source = su2_src);
\if :page_build
\else
SET cuvs.shard_count = 2;
\endif
REINDEX INDEX su2_src;
RESET cuvs.shard_count;
RESET client_min_messages;
\if :page_build
SET client_min_messages = warning;
\endif
REINDEX INDEX su2_h;
RESET client_min_messages;
DROP TABLE su2;

-- cuvs.search_more is not used for a sharded index: EXPLAIN ANALYZE gives the reason, and the first such scan
-- in a backend says so with a NOTICE. A page-format build plans no additional search for a page-format index.
CREATE FUNCTION su_more_reason(query text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) ' || query LOOP
        IF line ~ 'Extra Reason: ' THEN
            RETURN substring(line from 'Extra Reason: (.*)$');
        END IF;
    END LOOP;
    RETURN 'no additional search planned';
END $$;
SET cuvs.search_more = on;
SELECT su_more_reason($q$SELECT id FROM su ORDER BY embedding <-> '[3,3,1,0]' LIMIT 5$q$)
       = CASE WHEN :'page_build'::boolean THEN 'no additional search planned' ELSE 'sharded' END AS search_more_reason;
-- The notice is not repeated.
SELECT su_more_reason($q$SELECT id FROM su ORDER BY embedding <-> '[4,3,1,0]' LIMIT 5$q$)
       = CASE WHEN :'page_build'::boolean THEN 'no additional search planned' ELSE 'sharded' END AS search_more_reason_again;
RESET cuvs.search_more;

-- Compaction leaves a sharded index as it is and says so: pg_cuvs_compact, and VACUUM once per run.
DELETE FROM su WHERE id > 150;
SET cuvs.compact_delete_ratio = 0.1;
VACUUM su;
RESET cuvs.compact_delete_ratio;
\if :page_build
\else
SELECT pg_cuvs_compact('su_idx'::regclass);
\endif
SELECT su_try($q$SELECT id FROM su ORDER BY embedding <-> '[3,3,1,0]' LIMIT 5$q$) AS search_after_vacuum;

-- A caller a row-level security policy applies to is answered from the table, as before.
CREATE ROLE su_reader;
GRANT SELECT ON su TO su_reader;
GRANT EXECUTE ON FUNCTION su_try(text) TO su_reader;
ALTER TABLE su ENABLE ROW LEVEL SECURITY;
CREATE POLICY su_low ON su FOR SELECT TO su_reader USING (id <= 100);
SET ROLE su_reader;
SELECT su_try($q$SELECT * FROM cuvs_filtered_knn('su_idx'::regclass, '[3,3,1,0]'::vector,
                 ARRAY(SELECT ctid FROM su WHERE id <= 50), 5)$q$) AS rls_filtered_knn;
RESET ROLE;

RESET enable_seqscan;
DROP TABLE su;
DROP FUNCTION su_expect(text, text);
DROP FUNCTION su_more_reason(text);
DROP FUNCTION su_plan_has(text, text);
DROP FUNCTION su_try(text);
DROP FUNCTION su_exec(text);
DROP ROLE su_reader;
