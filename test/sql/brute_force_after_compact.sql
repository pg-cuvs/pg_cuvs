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
    WHERE index_oid = idx AND kind = 'page_cagra'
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
-- The current graph must have no copy, so the daemon cannot answer the first
-- search. It then copies this graph: the copy holds exactly `slots` FP32 rows
-- of vectors and norms, and the daemon answers the next search from it. Each
-- search must find `want` at distance 0.
CREATE FUNCTION pg_temp.bf_page_copy(tbl regclass, idx regclass, q vector, want int, slots bigint)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    graph record;
    r record;
    target bigint;
    deadline timestamptz := clock_timestamp() + interval '30 seconds';
BEGIN
    SELECT * INTO graph FROM pg_temp.bf_page_row(idx);
    SELECT * INTO r FROM pg_temp.bf_page_search(tbl, idx, q);
    IF r.by_daemon OR r.found_id IS DISTINCT FROM want OR r.found_distance IS DISTINCT FROM 0 THEN
        RAISE EXCEPTION 'first search of the graph: id %, distance %, answered by the daemon %',
            r.found_id, r.found_distance, r.by_daemon;
    END IF;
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
    SELECT * INTO r FROM pg_temp.bf_page_search(tbl, idx, q);
    IF NOT r.by_daemon OR r.found_id IS DISTINCT FROM want OR r.found_distance IS DISTINCT FROM 0 THEN
        RAISE EXCEPTION 'search of the copy: id %, distance %, answered by the daemon %',
            r.found_id, r.found_distance, r.by_daemon;
    END IF;
END
$$;

CREATE TABLE bf_compact (id int, v vector(8)) WITH (autovacuum_enabled = false);
INSERT INTO bf_compact
SELECT g, format('[%s,0,0,0,0,0,0,0]', g)::vector
FROM generate_series(1, 256) g;
CREATE INDEX bf_compact_idx ON bf_compact USING cagra (v vector_l2_ops);
CREATE TEMP TABLE bf_format AS
SELECT (SELECT n FROM pg_temp.bf_page_row('bf_compact_idx')) = 1 AS page;

-- On page format, copy the CREATE INDEX graph before the warm search.
DO $$
BEGIN
    IF (SELECT page FROM bf_format) THEN
        PERFORM pg_temp.bf_page_copy('bf_compact', 'bf_compact_idx', '[32,0,0,0,0,0,0,0]', 32, 256);
    END IF;
END
$$;

-- Warm the cache and prove the query selects the row that will survive VACUUM.
SELECT count(*) = 1
FROM pg_cuvs_batch_search('bf_compact', ARRAY['[32,0,0,0,0,0,0,0]']::vector[], 1) b
JOIN bf_compact t ON b.ctid = t.ctid
WHERE t.id = 32 AND b.distance = 0;

DELETE FROM bf_compact WHERE id = 1;
VACUUM (INDEX_CLEANUP ON) bf_compact;
-- A page-format rebuild replaces the warmed graph and its copy with one new
-- graph that no search has used yet.
SELECT CASE WHEN page
    THEN (SELECT n = 1 AND hits = 0 FROM pg_temp.bf_page_row('bf_compact_idx'))
    ELSE (SELECT n_vecs = 255 AND extend_count = 0 AND compact_count = 1
          FROM pg_stat_gpu_search WHERE index_oid = 'bf_compact_idx'::regclass)
    END
FROM bf_format;

-- COMPACT changed the item-id to TID mapping. The old cache must not serve it.
-- A legacy index reports its stale .vectors sidecar. A page-format index
-- answers from the heap, then from a copy of the rebuilt 255-row graph: the old
-- 256-row copy would map id 32's old item to id 33.
DO $$
BEGIN
    IF (SELECT page FROM bf_format) THEN
        PERFORM pg_temp.bf_page_copy('bf_compact', 'bf_compact_idx', '[32,0,0,0,0,0,0,0]', 32, 255);
        RETURN;
    END IF;
    BEGIN
        PERFORM FROM pg_cuvs_batch_search('bf_compact', ARRAY['[32,0,0,0,0,0,0,0]']::vector[], 1);
        RAISE EXCEPTION 'brute-force search reused the pre-COMPACT cache';
    EXCEPTION WHEN object_not_in_prerequisite_state THEN
        IF SQLERRM <> 'pg_cuvs_batch_search: brute_force requires a .vectors sidecar that is missing or stale for this index' THEN
            RAISE;
        END IF;
    END;
END;
$$;

REINDEX INDEX bf_compact_idx;
SELECT count(*) = 1
FROM pg_cuvs_batch_search('bf_compact', ARRAY['[32,0,0,0,0,0,0,0]']::vector[], 1) b
JOIN bf_compact t ON b.ctid = t.ctid
WHERE t.id = 32 AND b.distance = 0;

DROP TABLE bf_compact;
