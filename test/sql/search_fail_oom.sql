-- search_fail_oom.sql: a GPU search that runs out of GPU memory is still reported as SQLSTATE 53200
-- "GPU VRAM exhausted", unchanged (only search_fail_error's failures changed status).
-- Run by `make installcheck-search-fail` against its own CPU shim daemon started with
-- CUVS_SHIM_SEARCH_FAIL=oom: every CAGRA and brute-force search fails as a GPU out-of-memory does.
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

-- two shards: both run out of memory
SELECT id FROM sf_two ORDER BY embedding <-> '[3,3,1,0]' LIMIT 3;
\echo :LAST_ERROR_SQLSTATE

\set ON_ERROR_STOP on
RESET enable_seqscan;
DROP TABLE sf_one;
DROP TABLE sf_two;
