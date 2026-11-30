\set ON_ERROR_STOP on
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
SET hnsw.ef_search = 400;

-- The target scan must return the exact nearest row for every probe.
CREATE FUNCTION pg_temp.check_target(target regclass, expected bigint) RETURNS void
LANGUAGE plpgsql AS $$
DECLARE
    probe integer;
    line text;
    used boolean := false;
    exact_id integer;
    found_id integer;
    stmt text;
BEGIN
    IF (SELECT elements FROM pg_cuvs_hnsw_layer_counts(target)) <> expected THEN
        RAISE EXCEPTION '% has % elements, expected %', target,
            (SELECT elements FROM pg_cuvs_hnsw_layer_counts(target)), expected;
    END IF;
    PERFORM set_config('enable_cuvs', 'off', true);
    FOREACH probe IN ARRAY ARRAY[3, 51, 117, 199] LOOP
        stmt := format('SELECT id FROM hs ORDER BY v <-> %L LIMIT 1',
                       format('[%s,%s,%s]', probe, probe % 7, probe % 11));
        PERFORM set_config('enable_seqscan', 'on', true);
        PERFORM set_config('enable_indexscan', 'off', true);
        EXECUTE stmt INTO exact_id;
        PERFORM set_config('enable_seqscan', 'off', true);
        PERFORM set_config('enable_indexscan', 'on', true);
        used := false;
        FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || stmt LOOP
            used := used OR position('Index Scan using ' || target::text || ' ' IN line) > 0;
        END LOOP;
        EXECUTE stmt INTO found_id;
        IF NOT used OR found_id IS DISTINCT FROM exact_id THEN
            RAISE EXCEPTION '% returned % for probe %, exact % (index scan %)',
                target, found_id, probe, exact_id, used;
        END IF;
    END LOOP;
END $$;

-- Expect a refusal of the page source with the named problem.
CREATE FUNCTION pg_temp.refused(command text, problem text) RETURNS void
LANGUAGE plpgsql AS $$
DECLARE
    hint text;
BEGIN
    EXECUTE command;
    RAISE EXCEPTION 'accepted a page-format source that %: %', problem, command;
EXCEPTION WHEN object_not_in_prerequisite_state THEN
    GET STACKED DIAGNOSTICS hint = PG_EXCEPTION_HINT;
    IF SQLERRM NOT LIKE '%source CAGRA index "hs_c" ' || problem || '%' OR coalesce(hint, '') = '' THEN
        RAISE EXCEPTION 'wrong refusal for %: % (hint %)', problem, SQLERRM, hint;
    END IF;
END $$;

CREATE TABLE hs (id int PRIMARY KEY, v vector(3)) WITH (autovacuum_enabled = off);
INSERT INTO hs SELECT g, ARRAY[g, g % 7, g % 11]::real[]::vector FROM generate_series(1, 200) g;
CREATE INDEX hs_c ON hs USING cagra (v vector_l2_ops);
DO $$
BEGIN
    IF pg_relation_size('hs_c') = 0 THEN
        RAISE EXCEPTION 'the source is not page format';
    END IF;
END $$;

-- A page source without pending rows converts. The CPU shim serializes no
-- hnswlib file, so mode hnswlib is covered by hnsw_source.py on a GPU.
CREATE INDEX hs_nsw ON hs USING pg_cuvs_hnsw (v vector_l2_ops) WITH (source = hs_c);
SELECT pg_temp.check_target('hs_nsw', 200);
DROP INDEX hs_nsw;
-- Built without cuvs.cpu_hnsw_fallback, the base has no hnswlib file.
DO $$
BEGIN
    CREATE INDEX hs_file ON hs USING pg_cuvs_hnsw (v vector_l2_ops)
        WITH (source = hs_c, mode = 'hnswlib_file');
    RAISE EXCEPTION 'accepted hnswlib_file from a base without its build-time file';
EXCEPTION WHEN object_not_in_prerequisite_state THEN
    IF SQLERRM NOT LIKE '%hnswlib_file sidecar has no matching CAGRA generation binding%' THEN
        RAISE;
    END IF;
END $$;
SELECT pg_cuvs_build_hnsw('hs_c', 'hnsw')::text AS function_target \gset
SELECT pg_temp.check_target(:'function_target', 200);
DROP INDEX :function_target;
CREATE INDEX hs_kept ON hs USING pg_cuvs_hnsw (v vector_l2_ops) WITH (source = hs_c);

-- A pending insert refuses a new conversion. REINDEX rebuilds from the heap.
INSERT INTO hs VALUES (1000, '[500,500,500]');
SELECT pg_temp.refused(
    'CREATE INDEX hs_pending ON hs USING pg_cuvs_hnsw (v vector_l2_ops) WITH (source = hs_c)',
    'has pending inserts');
SELECT pg_temp.refused('SELECT pg_cuvs_build_hnsw(''hs_c'', ''nsw'')', 'has pending inserts');
REINDEX INDEX hs_kept;
DO $$
BEGIN
    IF (SELECT elements FROM pg_cuvs_hnsw_layer_counts('hs_kept')) <> 201 THEN
        RAISE EXCEPTION 'REINDEX did not rebuild the target from the heap with the pending row';
    END IF;
END $$;
DROP INDEX hs_kept;

-- VACUUM leaves dead slots that only a REINDEX of the source removes.
REINDEX INDEX hs_c;
DELETE FROM hs WHERE id IN (50, 150);
VACUUM (INDEX_CLEANUP ON, TRUNCATE OFF) hs;
SELECT pg_temp.refused(
    'CREATE INDEX hs_dead ON hs USING pg_cuvs_hnsw (v vector_l2_ops) WITH (source = hs_c)',
    'has rows removed by VACUUM');
REINDEX INDEX hs_c;
CREATE INDEX hs_after ON hs USING pg_cuvs_hnsw (v vector_l2_ops) WITH (source = hs_c);
SELECT pg_temp.check_target('hs_after', 199);
