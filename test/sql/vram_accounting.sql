-- vram_accounting.sql — ADR-069 Bug #1: total_vram_used() must include the
-- resident brute-force index VRAM (main_bf_vram_bytes), else eviction
-- over-commits the GPU.
--
-- Discriminator: snapshot daemon-reported VRAM right after CREATE INDEX (CAGRA
-- resident, no BF yet), then force a brute_force search (builds the resident
-- main BF index), then snapshot again. With the bug, the total is unchanged
-- (BF VRAM uncounted); with the fix, the total grows by the BF index size.
--
-- The corpus is sized so the BF index is >= ~2 MB of VRAM (8000 x 64 x 4B),
-- large enough to be visible at the view's MB granularity (tiny corpora round
-- bf_vram_mb to 0; see brute_force.sql).
--
-- A page-format build (CUVS_PAGE_FORMAT=1) keeps a brute-force copy of the
-- resident page graph instead (#297), built after the first search replies;
-- bf_vram_mb must count that copy too.
--
-- REQUIRES: pg_cuvs_server running; cuvs.index_dir writable. Runs in Tier-1 CI
-- (CPU shim): the shim's VRAM accounting is a deterministic in-process counter.

\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;

SET cuvs.index_dir = '/tmp/cuvs_indexes';

CREATE TABLE vram_acct (id int, embedding vector(64));
INSERT INTO vram_acct
SELECT g,
       (SELECT '[' || string_agg((((g * 7 + d) % 100) * 0.01)::numeric(6,3)::text, ',')
                    || ']'
        FROM generate_series(1, 64) d)::vector
FROM generate_series(1, 8000) g;

CREATE INDEX vram_acct_idx ON vram_acct USING cagra (embedding vector_l2_ops);

-- Snapshot 1: CAGRA resident, no BF index yet.
SELECT vram_used_mb AS v1 FROM pg_stat_gpu_cache WHERE gpu_device_id = 0 \gset

-- A page-format index has relation pages and a page_cagra row; record the
-- row's bytes before the search. A legacy index has no relation pages.
CREATE TEMP TABLE vram_acct_page AS
SELECT pg_relation_size('vram_acct_idx') > 0 AS page,
       (SELECT vram_bytes FROM pg_cuvs_index_status()
        WHERE db_oid = (SELECT oid FROM pg_database WHERE datname = current_database())
          AND index_oid = 'vram_acct_idx'::regclass AND kind = 'page_cagra') AS bytes;

-- Capture a query vector as a literal so the index (GPU path) is used; a
-- subquery operand would prevent the index scan and skip the BF build.
SELECT embedding::text AS qv FROM vram_acct WHERE id = 1 \gset

-- Force a brute-force search -> daemon (re)builds the resident main BF index.
-- enable_seqscan=off makes the planner choose the index scan (GPU path), else a
-- seqscan would answer the query without ever building the BF index.
SET cuvs.search_mode = 'brute_force';
SET enable_seqscan = off;
SELECT count(*) FROM (
    SELECT id FROM vram_acct
    ORDER BY embedding <-> :'qv'::vector
    LIMIT 5
) s;

-- A legacy index built its BF index before replying. A page-format index
-- answered from the heap and builds the copy afterwards: wait until its row
-- holds the FP32 copy, 8000 rows x (64 x 4 + 4) bytes of vectors and norms.
DO $$
DECLARE
    q vector := (SELECT embedding FROM vram_acct WHERE id = 1);
    target bigint := (SELECT bytes + 8000 * (64 * 4 + 4) FROM vram_acct_page);
    deadline timestamptz := clock_timestamp() + interval '30 seconds';
    bytes bigint;
BEGIN
    IF NOT (SELECT page FROM vram_acct_page) THEN
        RETURN;
    END IF;
    IF target IS NULL THEN
        RAISE EXCEPTION 'the page-format index had no resident page graph after CREATE INDEX';
    END IF;
    LOOP
        SELECT vram_bytes INTO STRICT bytes FROM pg_cuvs_index_status()
        WHERE db_oid = (SELECT oid FROM pg_database WHERE datname = current_database())
          AND index_oid = 'vram_acct_idx'::regclass AND kind = 'page_cagra';
        EXIT WHEN bytes = target;
        IF clock_timestamp() >= deadline THEN
            RAISE EXCEPTION 'page BF copy did not become resident: % bytes, expected %',
                bytes, target;
        END IF;
        -- A busy daemon can defer the copy. A batch search asks again.
        PERFORM count(*) FROM pg_cuvs_batch_search('vram_acct', ARRAY[q], 5);
        PERFORM pg_sleep(0.05);
    END LOOP;
END $$;

-- Snapshot 2: total must now include the BF index VRAM (Bug #1 fix).
SELECT (vram_used_mb > :v1) AND (bf_vram_mb > 0) AS bug1_total_includes_bf
FROM pg_stat_gpu_cache WHERE gpu_device_id = 0;

DROP TABLE vram_acct;
