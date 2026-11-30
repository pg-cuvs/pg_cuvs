\set ON_ERROR_STOP on
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;

-- pg_stat_gpu_search shows one daemon page row for a page-format index.
CREATE TABLE page_stats (id int PRIMARY KEY, v vector(3));
INSERT INTO page_stats SELECT i, ARRAY[i::real,0,0]::vector FROM generate_series(1,256) i;
CREATE INDEX page_stats_idx ON page_stats USING cagra (v vector_l2_ops);
DELETE FROM page_stats WHERE id <= 6;
VACUUM (INDEX_CLEANUP ON, TRUNCATE OFF) page_stats;
SET enable_seqscan=off;
SELECT id FROM page_stats ORDER BY v <-> '[10,0,0]' LIMIT 3;
SELECT id FROM page_stats ORDER BY v <-> '[20,0,0]' LIMIT 3;
SELECT id FROM page_stats ORDER BY v <-> '[30,0,0]' LIMIT 3;
DO $$
DECLARE
    stats record;
    page_hits bigint;
BEGIN
    IF (SELECT count(*) FROM pg_stat_gpu_search WHERE index_oid='page_stats_idx'::regclass) <> 1 THEN
        RAISE EXCEPTION 'pg_stat_gpu_search did not show exactly one row for the page index';
    END IF;
    SELECT * INTO stats FROM pg_stat_gpu_search WHERE index_oid='page_stats_idx'::regclass;
    SELECT hits INTO page_hits FROM pg_cuvs_index_status()
        WHERE index_oid='page_stats_idx'::regclass AND kind='page_cagra' AND state='resident';
    IF NOT stats.resident OR stats.index_name <> 'page_stats_idx' OR stats.dim <> 3 OR
       stats.search_count <= 0 OR stats.search_count IS DISTINCT FROM page_hits OR stats.error_count <> 0 OR
       stats.last_status <> 'ok' OR stats.last_search_at IS NULL OR stats.requested_k IS NULL OR
       stats.n_vecs <> 250 OR stats.extend_count <> 0 OR stats.compact_count <> 0 OR
       stats.stale OR stats.shard_count <> 1 OR stats.warmup_state <> 'hot' OR
       stats.vram_bytes <= 0 THEN
        RAISE EXCEPTION 'unexpected page index search stats: % (hits %)', stats, page_hits;
    END IF;
END $$;
