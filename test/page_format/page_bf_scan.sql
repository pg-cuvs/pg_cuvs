\set ON_ERROR_STOP on
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;

-- Pending rows send a regular Index Scan through the overlay search. In
-- brute_force mode its first request per precision uses exact heap search,
-- and the index scans alone must then build the daemon's BF copy. Values and
-- squared distances (1, 4, 16, 25) stay exact in both precisions, and the
-- answer mixes base slots (256, 255) with pending rows (257, 258).
CREATE TABLE page_bf_scan(id int PRIMARY KEY, v vector(7));
INSERT INTO page_bf_scan
SELECT i, ARRAY[(3 * i - 768)::real, 0, 0, 0, 0, 0, 0]::vector
FROM generate_series(1,256) AS i;
CREATE INDEX page_bf_scan_idx ON page_bf_scan USING cagra (v vector_l2_ops);
INSERT INTO page_bf_scan
SELECT i, ARRAY[(3 * i - 768)::real, 0, 0, 0, 0, 0, 0]::vector
FROM generate_series(257,260) AS i;

SET enable_seqscan = off;
SET cuvs.cpu_hnsw_fallback = off;
SET cuvs.search_mode = 'brute_force';
SET cuvs.k = 4;
DO $$
DECLARE
    expected int[] := ARRAY[256, 257, 255, 258];
    actual int[];
    last_k int;
    precision text;
    width int;
    before_hits bigint;
    after_hits bigint;
    before_bytes bigint;
    after_bytes bigint;
    target_bytes bigint;
    deadline timestamptz;
BEGIN
    IF ARRAY(SELECT id FROM page_bf_scan ORDER BY (v <-> '[1,0,0,0,0,0,0]') + 0::float8, id LIMIT 4)
            IS DISTINCT FROM expected THEN
        RAISE EXCEPTION 'unexpected heap oracle';
    END IF;

    FOREACH precision IN ARRAY ARRAY['float32', 'float16'] LOOP
        PERFORM set_config('cuvs.bf_precision', precision, false);
        width := CASE precision WHEN 'float32' THEN 4 ELSE 2 END;

        SELECT hits, vram_bytes INTO STRICT before_hits, before_bytes FROM pg_cuvs_index_status()
        WHERE index_oid = 'page_bf_scan_idx'::regclass AND kind = 'page_cagra' AND state = 'resident';
        actual := ARRAY(SELECT id FROM page_bf_scan ORDER BY v <-> '[1,0,0,0,0,0,0]' LIMIT 4);
        last_k := pg_cuvs_last_search_k();
        SELECT hits INTO STRICT after_hits FROM pg_cuvs_index_status()
        WHERE index_oid = 'page_bf_scan_idx'::regclass AND kind = 'page_cagra' AND state = 'resident';
        IF actual IS DISTINCT FROM expected OR last_k IS NOT NULL OR after_hits <> before_hits THEN
            RAISE EXCEPTION '% cold index scan did not return the heap oracle from the heap: %, k=%',
                precision, actual, last_k;
        END IF;

        -- Only index scans run here. They alone must claim and build the copy.
        target_bytes := before_bytes + 256 * (7 * width + 4);
        deadline := clock_timestamp() + interval '10 seconds';
        LOOP
            SELECT vram_bytes INTO STRICT after_bytes FROM pg_cuvs_index_status()
            WHERE index_oid = 'page_bf_scan_idx'::regclass AND kind = 'page_cagra' AND state = 'resident';
            EXIT WHEN after_bytes = target_bytes;
            IF clock_timestamp() >= deadline THEN
                RAISE EXCEPTION '% index scans did not build the BF copy: got %, expected %',
                    precision, after_bytes, target_bytes;
            END IF;
            actual := ARRAY(SELECT id FROM page_bf_scan ORDER BY v <-> '[1,0,0,0,0,0,0]' LIMIT 4);
            IF actual IS DISTINCT FROM expected THEN
                RAISE EXCEPTION '% index scan returned % while the copy was pending', precision, actual;
            END IF;
            PERFORM pg_sleep(0.02);
        END LOOP;

        SELECT hits INTO STRICT before_hits FROM pg_cuvs_index_status()
        WHERE index_oid = 'page_bf_scan_idx'::regclass AND kind = 'page_cagra' AND state = 'resident';
        actual := ARRAY(SELECT id FROM page_bf_scan ORDER BY v <-> '[1,0,0,0,0,0,0]' LIMIT 4);
        last_k := pg_cuvs_last_search_k();
        SELECT hits INTO STRICT after_hits FROM pg_cuvs_index_status()
        WHERE index_oid = 'page_bf_scan_idx'::regclass AND kind = 'page_cagra' AND state = 'resident';
        IF actual IS DISTINCT FROM expected OR last_k IS DISTINCT FROM 4 OR after_hits <> before_hits + 1 THEN
            RAISE EXCEPTION '% warm index scan was not answered by the BF copy: %, k=%, hits % -> %',
                precision, actual, last_k, before_hits, after_hits;
        END IF;
    END LOOP;
    IF (SELECT pending_bytes FROM pg_cuvs_memory_status() WHERE gpu = 0) IS DISTINCT FROM 0 THEN
        RAISE EXCEPTION 'a completed page BF copy left a pending reservation';
    END IF;
END $$;
