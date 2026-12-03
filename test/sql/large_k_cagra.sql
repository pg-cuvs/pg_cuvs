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

-- 2. an index scan at and above the CAGRA limit
SET cuvs.k = 1024;
SET cuvs.cagra_batch_wait_us = 0;
SET enable_seqscan = off;
DO $$
DECLARE
  n bigint;
BEGIN
  SELECT count(*) INTO n
    FROM (SELECT id FROM lk_t ORDER BY v <-> '[0.5,0.2,0.3,0]' LIMIT 1024) s;
  IF n <> 1024 OR pg_cuvs_last_search_index() IS DISTINCT FROM 'lk_idx'::regclass::oid THEN
    RAISE EXCEPTION 'expected 1024 rows from a CAGRA index scan, got %', n;
  END IF;
END $$;
RESET cuvs.cagra_batch_wait_us;
SET cuvs.k = 2000;
SELECT count(*) FROM (SELECT id FROM lk_t ORDER BY v <-> '[0.5,0.2,0.3,0]' LIMIT 1500) s;
RESET enable_seqscan;
RESET cuvs.k;

-- 3. Normal padding on a legacy partial index is admissible for a SELECT grantee.
DO $$
DECLARE
  n bigint;
BEGIN
  IF pg_relation_size('lk_idx', 'main') > 0 THEN
    RETURN;
  END IF;
  CREATE ROLE lk_reader;
  CREATE TABLE lk_small AS SELECT * FROM lk_t WHERE id <= 32;
  CREATE INDEX lk_partial ON lk_small USING cagra (v vector_l2_ops) WHERE id <= 16;
  ANALYZE lk_small;
  GRANT SELECT ON lk_small TO lk_reader;
  SET LOCAL ROLE lk_reader;
  SELECT count(*) INTO n FROM pg_cuvs_batch_search('lk_small', ARRAY['[0.5,0.2,0.3,0]'::vector], 1024);
  IF n <> 16 THEN
    RAISE EXCEPTION 'normal partial batch padding returned % rows', n;
  END IF;
  SET LOCAL cuvs.k = 1024;
  SET LOCAL cuvs.cagra_batch_wait_us = 0;
  SET LOCAL enable_seqscan = off;
  SELECT count(*) INTO n FROM (
    SELECT id FROM lk_small WHERE id <= 16
      ORDER BY v <-> '[0.5,0.2,0.3,0]' LIMIT 1024
  ) s;
  IF n <> 16 OR pg_cuvs_last_search_index() IS DISTINCT FROM 'lk_partial'::regclass::oid THEN
    RAISE EXCEPTION 'normal partial index scan padding returned % rows', n;
  END IF;
  RESET ROLE;
  IF EXISTS (SELECT FROM pg_stat_gpu_fallback
             WHERE index_oid = 'lk_partial'::regclass AND last_reason = 'cagra_short_fill') THEN
    RAISE EXCEPTION 'normal padding was counted as a short search';
  END IF;
  DROP TABLE lk_small;
  DROP ROLE lk_reader;
END $$;
-- 4. rows added since the build, and the index unloaded:
--    legacy: the .vectors sidecar is stale so no brute-force answer is possible (55000 with hint).
--    page format: exact heap fallback answers all 2000 rows without depending on a .vectors sidecar.
INSERT INTO lk_t SELECT 3000 + g, ARRAY[g / 3000.0, 0.5, 0.5, 0]::vector FROM generate_series(1, 20) g;
SELECT pg_cuvs_unload('lk_idx'::regclass);
DO $$
DECLARE
  is_page boolean := pg_relation_size('lk_idx', 'main') > 0;
  n bigint;
  st text;
  msg text;
  h text;
BEGIN
  BEGIN
    SELECT count(*) INTO n FROM pg_cuvs_batch_search('lk_t'::regclass, ARRAY['[0.5,0.2,0.3,0]'::vector], 2000);
    IF NOT is_page THEN
      RAISE EXCEPTION 'legacy index unexpectedly returned % rows instead of 55000', n;
    END IF;
    IF n <> 2000 THEN
      RAISE EXCEPTION 'page-format index returned % rows, expected 2000', n;
    END IF;
  EXCEPTION WHEN OTHERS THEN
    IF is_page THEN
      RAISE;
    END IF;
    GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, msg = MESSAGE_TEXT, h = PG_EXCEPTION_HINT;
    IF st <> '55000'
       OR msg NOT LIKE '%more than a CAGRA search returns (1024)%missing or stale%'
       OR coalesce(h, '') NOT LIKE '%REINDEX the index%' THEN
      RAISE EXCEPTION 'unexpected legacy error: % | % | %', st, msg, h;
    END IF;
  END;
END $$;
DROP TABLE lk_t;
