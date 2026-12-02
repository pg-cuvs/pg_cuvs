-- search_fail_error.sql: a GPU search that fails for a reason other than GPU memory is reported as
-- SQLSTATE 38000 naming the search and its reason. Before, the daemon replied OOM_FALLBACK to every
-- failed search and the backend reported 53200 "GPU VRAM exhausted" (seen for a CUDA kernel launch
-- error of a 4-shard index on an 8x A100 host, 2026-12-01).
-- Run by `make installcheck-search-fail` against its own CPU shim daemon started with
-- CUVS_SHIM_SEARCH_FAIL=error: every CAGRA and brute-force search fails as a CUDA kernel error does.
-- Unsharded CAGRA, unsharded brute force and a two-shard index take three paths in the daemon.

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;
-- Every query below fails on the GPU; keep the breaker closed so each one reaches the daemon.
SET cuvs.circuit_breaker_threshold = 100;

CREATE TABLE sf_one (id int, embedding vector(4));
INSERT INTO sf_one SELECT g, format('[%s,%s,1,0]', g, g % 7)::vector FROM generate_series(1, 64) g;
CREATE INDEX sf_one_idx ON sf_one USING cagra (embedding vector_l2_ops);

SET cuvs.shard_count = 2;
CREATE TABLE sf_two (id int, embedding vector(4));
INSERT INTO sf_two SELECT g, format('[%s,%s,1,0]', g, g % 7)::vector FROM generate_series(1, 64) g;
CREATE INDEX sf_two_idx ON sf_two USING cagra (embedding vector_l2_ops);
RESET cuvs.shard_count;

SET enable_seqscan = off;
\set ON_ERROR_STOP off

-- unsharded CAGRA
SELECT id FROM sf_one ORDER BY embedding <-> '[3,3,1,0]' LIMIT 3;
\echo :LAST_ERROR_SQLSTATE

-- unsharded brute force
SET cuvs.search_mode = 'brute_force';
SELECT id FROM sf_one ORDER BY embedding <-> '[3,3,1,0]' LIMIT 3;
\echo :LAST_ERROR_SQLSTATE
RESET cuvs.search_mode;

-- two shards: both fail, the first is named with the count
SELECT id FROM sf_two ORDER BY embedding <-> '[3,3,1,0]' LIMIT 3;
\echo :LAST_ERROR_SQLSTATE

\set ON_ERROR_STOP on
RESET enable_seqscan;
DROP TABLE sf_one;
DROP TABLE sf_two;
