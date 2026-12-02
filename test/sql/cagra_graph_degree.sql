-- A CAGRA search of one query (an index scan) runs the multi-CTA kernel, which keeps 32 + graph_degree candidates in a
-- buffer of 256. A build above 224 warns and keeps the requested width; new plans of that index use the CPU.
-- (The kernel boundary itself against a graph built by an earlier version: test-gpu-cagra-graph-degree.)
\set ON_ERROR_STOP on
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
CREATE TABLE cgd (id int, v vector(4));
INSERT INTO cgd SELECT g, format('[%s,%s,%s,%s]', g, g%7, g%11, g%13)::vector FROM generate_series(1, 300) g;
-- the largest searchable degree builds and answers
CREATE INDEX cgd_224 ON cgd USING cagra (v vector_l2_ops) WITH (graph_degree = 224, intermediate_graph_degree = 224);
CREATE FUNCTION cgd_plan(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE l text; r text := '';
BEGIN
  FOR l IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP r := r || l; END LOOP;
  RETURN r;
END $$;
SET enable_seqscan = off;
-- the width-224 answer below comes from the index scan of the index named (not a CPU plan)
SELECT position('Index Scan using cgd_224' IN cgd_plan($q$SELECT id FROM cgd ORDER BY v <-> '[31,3,9,5]' LIMIT 5$q$)) > 0 AS index_scan_224;
SELECT count(*) = 5 AS searched_224 FROM (SELECT id FROM cgd ORDER BY v <-> '[31,3,9,5]' LIMIT 5) s;
DROP INDEX cgd_224;
-- one more builds with a warning, at the requested width
CREATE INDEX cgd_225 ON cgd USING cagra (v vector_l2_ops) WITH (graph_degree = 225, intermediate_graph_degree = 256);
SELECT count(*) = 1 AS built_225 FROM pg_class WHERE relname = 'cgd_225';
SELECT position('Index Scan using cgd_225' IN cgd_plan($q$SELECT id FROM cgd ORDER BY v <-> '[31,3,9,5]' LIMIT 5$q$)) = 0 AS cpu_plan_225;
SELECT count(*) = 5 AS searched_225_on_cpu FROM (SELECT id FROM cgd ORDER BY v <-> '[31,3,9,5]' LIMIT 5) s;
DROP INDEX cgd_225;
-- an option raised by ALTER INDEX does not change the graph until REINDEX: the width-64 graph still answers on the GPU
CREATE INDEX cgd_64 ON cgd USING cagra (v vector_l2_ops) WITH (graph_degree = 64, intermediate_graph_degree = 128);
ALTER INDEX cgd_64 SET (graph_degree = 256, intermediate_graph_degree = 256);
SELECT position('Index Scan using cgd_64' IN cgd_plan($q$SELECT id FROM cgd ORDER BY v <-> '[31,3,9,5]' LIMIT 5$q$)) > 0 AS index_scan_after_alter;
SELECT count(*) = 5 AS searched_after_alter FROM (SELECT id FROM cgd ORDER BY v <-> '[31,3,9,5]' LIMIT 5) s;
SELECT count(*) = 5 AS batch_after_alter FROM pg_cuvs_batch_search('cgd', ARRAY['[31,3,9,5]']::vector[], 5);
-- and the REINDEX applies it with the same warning; new plans then use the CPU
REINDEX INDEX cgd_64;
SELECT position('Index Scan using cgd_64' IN cgd_plan($q$SELECT id FROM cgd ORDER BY v <-> '[31,3,9,5]' LIMIT 5$q$)) = 0 AS cpu_plan_after_wide_reindex;
SELECT count(*) = 5 AS searched_after_wide_reindex FROM (SELECT id FROM cgd ORDER BY v <-> '[31,3,9,5]' LIMIT 5) s;
RESET enable_seqscan;
DROP TABLE cgd;
-- cuVS narrows a 200-row graph at requested width 256 to 199, which is GPU-searchable
CREATE TABLE cgd_s (id int, v vector(4));
INSERT INTO cgd_s SELECT g, format('[%s,%s,%s,%s]', g, g%7, g%11, g%13)::vector FROM generate_series(1, 200) g;
CREATE INDEX cgd_s_256 ON cgd_s USING cagra (v vector_l2_ops) WITH (graph_degree = 256, intermediate_graph_degree = 256);
SET enable_seqscan = off;
SELECT position('Index Scan using cgd_s_256' IN cgd_plan($q$SELECT id FROM cgd_s ORDER BY v <-> '[31,3,9,5]' LIMIT 5$q$)) > 0 AS index_scan_small_256;
SELECT count(*) = 5 AS searched_small_256 FROM (SELECT id FROM cgd_s ORDER BY v <-> '[31,3,9,5]' LIMIT 5) s;
RESET enable_seqscan;
-- an empty table builds no graph; the index is still created
CREATE TABLE cgd_e (id int, v vector(4));
CREATE INDEX cgd_e_256 ON cgd_e USING cagra (v vector_l2_ops) WITH (graph_degree = 256, intermediate_graph_degree = 256);
SELECT count(*) AS empty_256_built FROM pg_class WHERE relname = 'cgd_e_256';
DROP TABLE cgd_s, cgd_e;
DROP FUNCTION cgd_plan(text);
