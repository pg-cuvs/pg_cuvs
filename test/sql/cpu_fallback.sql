-- cpu_fallback.sql — verifies that SET enable_cuvs = off forces planner
-- away from the cagra AM. With enable_cuvs=off, cuvsamcostestimate returns
-- 1e15 startup cost so the planner picks pgvector HNSW or SeqScan.

\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;
SET cuvs.index_dir = '/tmp/cuvs_indexes';

CREATE TABLE smoke_items (id bigint, embedding vector(4));
INSERT INTO smoke_items VALUES
    (1, '[1,0,0,0]'),
    (2, '[0,1,0,0]'),
    (3, '[0,0,1,0]'),
    (4, '[0,0,0,1]');

-- HNSW on pgvector for fallback comparison
CREATE INDEX hnsw_idx ON smoke_items
    USING hnsw (embedding vector_l2_ops);

-- CAGRA on the same column: page-format on a CUVS_PAGE_FORMAT=1 build,
-- legacy otherwise. Both storage formats must take the enable_cuvs gate.
CREATE INDEX cagra_idx ON smoke_items
    USING cagra (embedding vector_l2_ops);

-- Rank hnsw_idx behind every CAGRA cost the gates leave open (pgvector costs
-- each index tuple at cpu_index_tuple_cost; cagra does not) and keep Seq Scan
-- out, so only the enable_cuvs gate can move the plan from cagra_idx.
SET cpu_index_tuple_cost = 1000000;
SET enable_seqscan = off;

SET enable_cuvs = off;

-- Planner should pick hnsw_idx, not cagra. Search must succeed.
EXPLAIN (COSTS OFF)
SELECT id FROM smoke_items
ORDER BY embedding <-> '[1,0.5,0,0]'::vector
LIMIT 2;

-- Query [1,0.5,0,0] has an unambiguous top-2 (id 1 then id 2): distances
-- are 0.5, 1.118, 1.5, 1.5 — no tie in the first two, so output is stable.
SELECT id FROM smoke_items
ORDER BY embedding <-> '[1,0.5,0,0]'::vector
LIMIT 2;

-- With the GPU path enabled again the same query plans on cagra_idx.
SET enable_cuvs = on;
EXPLAIN (COSTS OFF)
SELECT id FROM smoke_items
ORDER BY embedding <-> '[1,0.5,0,0]'::vector
LIMIT 2;

RESET enable_seqscan;
RESET cpu_index_tuple_cost;
DROP TABLE smoke_items;
