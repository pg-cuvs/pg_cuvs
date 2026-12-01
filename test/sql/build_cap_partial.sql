-- build_cap_partial.sql — the build memory limit is checked before the heap scan from the table's row count; a partial
-- index builds only the rows its predicate keeps, so that estimate must not refuse it.
--
-- 20,000 x 128 rows estimate 10 MB of corpus; the limit is 5 MB. The whole-table index is refused before the scan,
-- the partial index over 1% of the rows (200 rows, 0.1 MB) builds.
--
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough).

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;
\set VERBOSITY terse

CREATE TABLE bcp(id int, v vector(128));
INSERT INTO bcp SELECT g, (SELECT array_agg(((g * 7 + j) % 101)::float4) FROM generate_series(1, 128) j)::vector
  FROM generate_series(1, 20000) g;
ANALYZE bcp;
SET cuvs.max_build_mem_mb = 5;
SET max_parallel_maintenance_workers = 0;
CREATE INDEX bcp_all ON bcp USING cagra (v vector_l2_ops);
CREATE INDEX bcp_part ON bcp USING cagra (v vector_l2_ops) WHERE id % 100 = 0;
SELECT count(*) AS partial_indexes FROM pg_index WHERE indexrelid = 'bcp_part'::regclass;
CREATE INDEX bcp_flat_part ON bcp USING flat (v vector_l2_ops) WHERE id % 100 = 0;
SELECT count(*) AS flat_partial_indexes FROM pg_index WHERE indexrelid = 'bcp_flat_part'::regclass;
RESET cuvs.max_build_mem_mb;
DROP TABLE bcp;
