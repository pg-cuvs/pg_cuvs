\set ON_ERROR_STOP on
\pset format unaligned
\pset tuples_only on
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
SET cuvs.shard_count = 1;
SET cuvs.max_delta_rows = 10000;
SET cuvs.bf_precision = 'float32';
SET cuvs.search_mode = 'brute_force';

-- A page-format index (CUVS_PAGE_FORMAT=1) has no .vectors sidecar. The daemon
-- keeps brute-force copies per resident page graph (#297) and answers a search
-- from the heap while the graph has none. Its graph is one page_cagra row of
-- pg_cuvs_index_status(), whose hits count the searches the daemon answered.
CREATE FUNCTION pg_temp.bf_page_row(idx regclass, OUT n bigint, OUT bytes bigint, OUT hits bigint)
LANGUAGE sql AS $$
    SELECT count(*), max(vram_bytes), max(hits) FROM pg_cuvs_index_status()
    WHERE db_oid = (SELECT oid FROM pg_database WHERE datname = current_database())
      AND index_oid = idx AND kind = 'page_cagra'
$$;
CREATE FUNCTION pg_temp.bf_page_search(tbl regclass, idx regclass, q vector,
    OUT found_id int, OUT found_distance real, OUT by_daemon boolean)
LANGUAGE plpgsql AS $$
DECLARE
    was record;
    now_row record;
    row_tid tid;
BEGIN
    SELECT * INTO was FROM pg_temp.bf_page_row(idx);
    SELECT b.ctid, b.distance INTO row_tid, found_distance
    FROM pg_cuvs_batch_search(tbl, ARRAY[q], 1) b;
    SELECT * INTO now_row FROM pg_temp.bf_page_row(idx);
    IF was.n <> 1 OR now_row.n <> 1 OR now_row.hits - was.hits NOT IN (0, 1) THEN
        RAISE EXCEPTION 'expected one page graph: % rows with % hits, then % rows with % hits',
            was.n, was.hits, now_row.n, now_row.hits;
    END IF;
    by_daemon := now_row.hits = was.hits + 1;
    EXECUTE format('SELECT id FROM %s WHERE ctid = $1', tbl) INTO found_id USING row_tid;
END
$$;
-- One search must find `want` at distance 0, answered by the daemon or not.
CREATE FUNCTION pg_temp.bf_page_answer(tbl regclass, idx regclass, q vector, want int,
    daemon boolean, what text)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    r record;
BEGIN
    SELECT * INTO r FROM pg_temp.bf_page_search(tbl, idx, q);
    IF r.by_daemon IS DISTINCT FROM daemon OR r.found_id IS DISTINCT FROM want OR
            r.found_distance IS DISTINCT FROM 0 THEN
        RAISE EXCEPTION '%: id %, distance %, answered by the daemon %',
            what, r.found_id, r.found_distance, r.by_daemon;
    END IF;
END
$$;
-- The current graph must have no copy, so the daemon cannot answer the first
-- search. It then copies this graph: the copy holds exactly `slots` FP32 rows
-- of vectors and norms, and the daemon answers the next search from it.
CREATE FUNCTION pg_temp.bf_page_copy(tbl regclass, idx regclass, q vector, want int, slots bigint)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    graph record;
    target bigint;
    deadline timestamptz := clock_timestamp() + interval '30 seconds';
BEGIN
    SELECT * INTO graph FROM pg_temp.bf_page_row(idx);
    PERFORM pg_temp.bf_page_answer(tbl, idx, q, want, false, 'first search of the graph');
    target := graph.bytes + slots * (vector_dims(q) * 4 + 4);
    LOOP
        SELECT * INTO graph FROM pg_temp.bf_page_row(idx);
        EXIT WHEN graph.bytes = target;
        IF clock_timestamp() >= deadline THEN
            RAISE EXCEPTION 'no % row copy of the graph: % bytes, expected %',
                slots, graph.bytes, target;
        END IF;
        -- A busy daemon can defer the copy. Another search asks again.
        PERFORM pg_temp.bf_page_search(tbl, idx, q);
        PERFORM pg_sleep(0.05);
    END LOOP;
    PERFORM pg_temp.bf_page_answer(tbl, idx, q, want, true, 'search of the copy');
END
$$;

CREATE TABLE bf_extend (id int, v vector(8)) WITH (autovacuum_enabled = false);
INSERT INTO bf_extend
SELECT g, format('[%s,0,0,0,0,0,0,0]', g)::vector
FROM generate_series(1, 256) g;
CREATE INDEX bf_extend_idx ON bf_extend USING cagra (v vector_l2_ops);
-- legacy: a legacy index has no relation pages. page: a page-format index
-- without native fold support. page_fold: with it (PGCUVS_BETA3A_GPU_FOLD=1),
-- which a preloaded server shows by defining cuvs.resident_supply.
CREATE TEMP TABLE bf_format AS
SELECT CASE WHEN pg_relation_size('bf_extend_idx') = 0 THEN 'legacy'
            WHEN current_setting('cuvs.resident_supply', true) IS NULL THEN 'page'
            ELSE 'page_fold' END AS mode;

-- On page format, copy the CREATE INDEX graph before the warm search.
DO $$
BEGIN
    IF (SELECT mode FROM bf_format) <> 'legacy' THEN
        PERFORM pg_temp.bf_page_copy('bf_extend', 'bf_extend_idx', '[32,0,0,0,0,0,0,0]', 32, 256);
    END IF;
END
$$;

-- A successful exact query warms the resident BF cache before EXTEND.
SELECT count(*) = 1
FROM pg_cuvs_batch_search('bf_extend', ARRAY['[32,0,0,0,0,0,0,0]']::vector[], 1) b
JOIN bf_extend t ON b.ctid = t.ctid
WHERE t.id = 32 AND b.distance = 0;

INSERT INTO bf_extend VALUES (0, '[0,0,0,0,0,0,0,0]');
-- A page-format INSERT leaves the row pending and the warmed graph in place.
SELECT CASE WHEN mode <> 'legacy'
    THEN (SELECT n = 1 AND hits > 0 FROM pg_temp.bf_page_row('bf_extend_idx'))
    ELSE (SELECT n_vecs = 257 AND extend_count = 1 AND compact_count = 0
          FROM pg_stat_gpu_search WHERE index_oid = 'bf_extend_idx'::regclass)
    END
FROM bf_format;

-- The new vector is the unique exact match. The build sidecar lacks it.
-- A legacy index reports the stale .vectors sidecar. While a page-format index
-- has a pending row, the whole search uses the exact heap search, although the
-- graph still has its pre-EXTEND copy.
DO $$
BEGIN
    IF (SELECT mode FROM bf_format) <> 'legacy' THEN
        PERFORM pg_temp.bf_page_answer('bf_extend', 'bf_extend_idx', '[0,0,0,0,0,0,0,0]', 0, false,
                                       'search with the row pending');
        RETURN;
    END IF;
    BEGIN
        PERFORM FROM pg_cuvs_batch_search('bf_extend', ARRAY['[0,0,0,0,0,0,0,0]']::vector[], 1);
        RAISE EXCEPTION 'brute-force search reused the pre-EXTEND cache';
    EXCEPTION WHEN object_not_in_prerequisite_state THEN
        IF SQLERRM <> 'pg_cuvs_batch_search: brute_force requires a .vectors sidecar that is missing or stale for this index' THEN
            RAISE;
        END IF;
    END;
END;
$$;

-- With native fold, pg_cuvs_compact folds the pending row into a new graph
-- when the daemon has an overlay host budget (--page-overlay-host-bytes).
-- With the default of 0 it defers the supply with a NOTICE and the graph stays.
-- A fold shows as a page graph that no search has used yet (hits = 0); the
-- warmed graph has hits. Folded: the daemon answers from the heap, then from
-- a copy of the 257-row graph, which the pre-EXTEND 256-row copy is not.
-- Not folded: the row is still pending and the heap still answers.
DO $$
BEGIN
    IF (SELECT mode FROM bf_format) = 'page_fold' THEN
        PERFORM pg_cuvs_compact('bf_extend_idx');
        IF (SELECT hits FROM pg_temp.bf_page_row('bf_extend_idx')) = 0 THEN
            PERFORM pg_temp.bf_page_copy('bf_extend', 'bf_extend_idx', '[0,0,0,0,0,0,0,0]', 0, 257);
        ELSE
            PERFORM pg_temp.bf_page_answer('bf_extend', 'bf_extend_idx', '[0,0,0,0,0,0,0,0]', 0, false,
                                           'search with the row still pending after pg_cuvs_compact');
        END IF;
    END IF;
END
$$;

REINDEX INDEX bf_extend_idx;
SELECT count(*) = 1
FROM pg_cuvs_batch_search('bf_extend', ARRAY['[0,0,0,0,0,0,0,0]']::vector[], 1) b
JOIN bf_extend t ON b.ctid = t.ctid
WHERE t.id = 0 AND b.distance = 0;

DROP TABLE bf_extend;
