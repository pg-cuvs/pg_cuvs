\set ON_ERROR_STOP on
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;

-- A page-format CAGRA index and a pgvector HNSW index on the same column.
CREATE TABLE plan_gates (id int, v vector(4));
INSERT INTO plan_gates
SELECT i, ARRAY[i, i % 7, i % 5, i % 3]::real[]::vector FROM generate_series(1, 200) AS i;
CREATE INDEX plan_gates_hnsw ON plan_gates USING hnsw (v vector_l2_ops);
CREATE INDEX plan_gates_cagra ON plan_gates USING cagra (v vector_l2_ops);
ANALYZE plan_gates;

CREATE FUNCTION pg_temp.plan_index() RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    line record;
BEGIN
    FOR line IN EXECUTE $plan$EXPLAIN (COSTS OFF)
        SELECT id FROM plan_gates ORDER BY v <-> '[1,1,1,1]' LIMIT 5$plan$
    LOOP
        IF line."QUERY PLAN" LIKE '%Index Scan using plan_gates_cagra %' THEN
            RETURN 'cagra';
        ELSIF line."QUERY PLAN" LIKE '%Index Scan using plan_gates_hnsw %' THEN
            RETURN 'hnsw';
        ELSIF line."QUERY PLAN" LIKE '%Seq Scan%' THEN
            RETURN 'seqscan';
        END IF;
    END LOOP;
    RETURN 'other';
END $$;

-- pgvector costs each index tuple at cpu_index_tuple_cost and CAGRA does not,
-- so this ranks the HNSW index behind every CAGRA cost the gates leave open.
-- Seq Scan stays out; only the enable_cuvs gate can move the plan off CAGRA.
SET cpu_index_tuple_cost = 1000000;
SET enable_seqscan = off;
DO $$
BEGIN
    IF pg_relation_size('plan_gates_cagra') = 0 THEN
        RAISE EXCEPTION 'the fixture did not build a page-format CAGRA index';
    END IF;
    IF pg_temp.plan_index() IS DISTINCT FROM 'cagra' THEN
        RAISE EXCEPTION 'enable_cuvs = on did not plan the page-format index: %', pg_temp.plan_index();
    END IF;
END $$;

SET enable_cuvs = off;
DO $$
BEGIN
    IF pg_temp.plan_index() IS DISTINCT FROM 'hnsw' THEN
        RAISE EXCEPTION 'enable_cuvs = off kept the page-format index ahead of HNSW: %',
            pg_temp.plan_index();
    END IF;
END $$;

RESET enable_cuvs;
DO $$
BEGIN
    IF pg_temp.plan_index() IS DISTINCT FROM 'cagra' THEN
        RAISE EXCEPTION 'enable_cuvs = on did not restore the page-format index: %',
            pg_temp.plan_index();
    END IF;
END $$;
