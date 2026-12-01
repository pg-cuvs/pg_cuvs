-- A request for more results than a CAGRA search returns (1024) is answered, not refused (review of 56b31f71, M-1, M-2).
-- The daemon answers it from the brute-force data of the index, exactly. When that data is missing or stale (rows added to
-- the graph since the build) the error says why, and it is not counted by the circuit breaker of the backend.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;
CREATE TABLE lk_t (id int, v vector(4));
INSERT INTO lk_t SELECT g, ARRAY[g / 3000.0, (g % 7) / 7.0, (g % 11) / 11.0, 0]::vector FROM generate_series(1, 3000) g;
CREATE INDEX lk_idx ON lk_t USING cagra (v vector_l2_ops);
ANALYZE lk_t;

-- 1. the batch function, CAGRA mode: 1024 is the limit of a CAGRA search, above it the exact path answers; all are exact
SELECT k, (SELECT count(*) FROM pg_cuvs_batch_search('lk_t'::regclass, ARRAY['[0.5,0.2,0.3,0]'::vector], k)) AS rows
  FROM (VALUES (1024), (1025), (2000)) s(k) ORDER BY k;
WITH got AS (SELECT t.id FROM pg_cuvs_batch_search('lk_t'::regclass, ARRAY['[0.5,0.2,0.3,0]'::vector], 1500) b JOIN lk_t t ON t.ctid = b.ctid),
     want AS (SELECT id FROM lk_t ORDER BY v <-> '[0.5,0.2,0.3,0]', id LIMIT 1500)
SELECT (SELECT count(*) FROM got) AS got, (SELECT count(*) FROM want) AS want,
       (SELECT count(*) FROM got JOIN want USING (id)) AS common;

-- 2. an index scan with cuvs.k above the limit
SET cuvs.k = 2000;
SET enable_seqscan = off;
SELECT count(*) FROM (SELECT id FROM lk_t ORDER BY v <-> '[0.5,0.2,0.3,0]' LIMIT 1500) s;
RESET enable_seqscan;
RESET cuvs.k;

-- 3. rows added to the graph since the build, and the index unloaded: the brute-force data cannot be rebuilt from files
--    that no longer match it, so no answer is possible. The error says what is wrong (not a VRAM or status number).
INSERT INTO lk_t SELECT 3000 + g, ARRAY[g / 3000.0, 0.5, 0.5, 0]::vector FROM generate_series(1, 20) g;
SELECT pg_cuvs_unload('lk_idx'::regclass);
SELECT count(*) FROM pg_cuvs_batch_search('lk_t'::regclass, ARRAY['[0.5,0.2,0.3,0]'::vector], 2000);
DROP TABLE lk_t;
