\set ON_ERROR_STOP on
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;

-- pg_cuvs_unload of a page-format index releases its daemon graph and the
-- VRAM it holds; searches answer from the heap until the graph is loaded
-- again (by the recovery sweep of a fold build, as after an eviction).
CREATE TABLE page_unload (id int PRIMARY KEY, v vector(3));
INSERT INTO page_unload SELECT i, ARRAY[i::real,0,0]::vector FROM generate_series(1,256) i;
CREATE INDEX page_unload_idx ON page_unload USING cagra (v vector_l2_ops);
SET enable_seqscan=off;
SELECT id FROM page_unload ORDER BY v <-> '[10,0,0]' LIMIT 3;
DO $$
BEGIN
    IF NOT EXISTS (SELECT FROM pg_cuvs_index_status()
                   WHERE index_oid='page_unload_idx'::regclass AND kind='page_cagra'
                         AND state='resident' AND vram_bytes > 0) THEN
        RAISE EXCEPTION 'the page graph was not resident before the unload';
    END IF;
    IF pg_cuvs_unload('page_unload_idx'::regclass) <> 'unloaded' THEN
        RAISE EXCEPTION 'pg_cuvs_unload did not report the page graph as unloaded';
    END IF;
    IF EXISTS (SELECT FROM pg_cuvs_index_status()
               WHERE index_oid='page_unload_idx'::regclass AND vram_bytes > 0) THEN
        RAISE EXCEPTION 'pg_cuvs_unload left the page graph in VRAM: %',
            (SELECT array_agg(s) FROM pg_cuvs_index_status() s
             WHERE index_oid='page_unload_idx'::regclass);
    END IF;
    IF pg_cuvs_unload('page_unload_idx'::regclass) <> 'not resident' THEN
        RAISE EXCEPTION 'a second pg_cuvs_unload found a page graph';
    END IF;
END $$;
DO $$
BEGIN
    IF (SELECT array_agg(id) FROM (SELECT id FROM page_unload ORDER BY v <-> '[200.2,0,0]' LIMIT 3) s)
       IS DISTINCT FROM ARRAY[200,201,199] THEN
        RAISE EXCEPTION 'the search after the unload returned other rows than the heap';
    END IF;
    IF NOT EXISTS (SELECT FROM pg_stat_gpu_fallback
                   WHERE index_oid='page_unload_idx'::regclass AND last_reason='page_not_loaded') THEN
        RAISE EXCEPTION 'the heap answer was not reported as page_not_loaded: %',
            (SELECT array_agg(f) FROM pg_stat_gpu_fallback f);
    END IF;
END $$;
