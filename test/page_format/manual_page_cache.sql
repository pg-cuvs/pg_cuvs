\set ON_ERROR_STOP on
\set VERBOSITY verbose
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE manual_page(id int, v vector(4));
INSERT INTO manual_page
SELECT i, ARRAY[i::real, (i % 3)::real, (i % 5)::real, (i % 7)::real]::vector
FROM generate_series(1,64) AS i;

\if :uncommitted
BEGIN;
CREATE INDEX manual_idx ON manual_page USING cagra(v vector_l2_ops);
DO $$
BEGIN
    BEGIN
        PERFORM pg_cuvs_load('manual_idx');
        RAISE EXCEPTION 'LOAD accepted an uncommitted index';
    EXCEPTION WHEN object_not_in_prerequisite_state THEN NULL;
    END;
    BEGIN
        PERFORM pg_cuvs_pin('manual_idx');
        RAISE EXCEPTION 'PIN accepted an uncommitted index';
    EXCEPTION WHEN object_not_in_prerequisite_state THEN NULL;
    END;
END $$;
ROLLBACK;
\else
CREATE INDEX manual_idx ON manual_page USING cagra(v vector_l2_ops);
\if :pin
DO $$
BEGIN
    IF pg_cuvs_pin('manual_idx') IS DISTINCT FROM 'pinned'
       OR pg_cuvs_pin('manual_idx') IS DISTINCT FROM 'already pinned' THEN
        RAISE EXCEPTION 'PIN did not pin the page graph idempotently';
    END IF;
END $$;
CREATE TABLE manual_pressure AS SELECT * FROM manual_page;
DO $$
BEGIN
    BEGIN
        CREATE INDEX pressure_idx ON manual_pressure USING cagra(v vector_l2_ops);
    EXCEPTION WHEN out_of_memory OR program_limit_exceeded OR internal_error THEN
        RAISE NOTICE 'pressure index build was refused with %', SQLSTATE;
    END;
    IF NOT EXISTS (SELECT FROM pg_cuvs_index_status()
                   WHERE index_oid='manual_idx'::regclass AND kind='page_cagra'
                     AND state='resident' AND pinned) THEN
        RAISE EXCEPTION 'the graph did not stay pinned and resident under slot pressure';
    END IF;
    BEGIN
        PERFORM pg_cuvs_unload('manual_idx');
        RAISE EXCEPTION 'UNLOAD accepted a pinned graph';
    EXCEPTION WHEN object_in_use THEN NULL;
    END;
    IF pg_cuvs_unpin((SELECT oid FROM pg_database WHERE datname=current_database()),
                     'manual_idx'::regclass::oid) IS DISTINCT FROM 'unpinned'
       OR pg_cuvs_pin('manual_idx') IS DISTINCT FROM 'pinned' THEN
        RAISE EXCEPTION 'the OID form did not unpin the page graph';
    END IF;
    IF pg_cuvs_unpin('manual_idx') IS DISTINCT FROM 'unpinned'
       OR pg_cuvs_unload('manual_idx') IS DISTINCT FROM 'unloaded' THEN
        RAISE EXCEPTION 'UNPIN did not make the graph unloadable';
    END IF;
END $$;
\else
SELECT pg_cuvs_unload('manual_idx');
DO $$
BEGIN
    IF EXISTS (SELECT FROM pg_cuvs_index_status()
               WHERE index_oid='manual_idx'::regclass AND state='resident') THEN
        RAISE EXCEPTION 'LOAD test needs an unloaded graph';
    END IF;
    IF pg_cuvs_load('manual_idx') IS DISTINCT FROM 'loaded' THEN
        RAISE EXCEPTION 'LOAD did not install the graph';
    END IF;
    IF NOT EXISTS (SELECT FROM pg_cuvs_index_status()
                   WHERE index_oid='manual_idx'::regclass AND kind='page_cagra' AND state='resident')
       OR pg_cuvs_load('manual_idx') IS DISTINCT FROM 'already resident' THEN
        RAISE EXCEPTION 'LOAD did not expose the graph or its idempotent status';
    END IF;
END $$;
SET enable_seqscan=off;
SET cuvs.k=3;
DO $$
BEGIN
    IF (SELECT id FROM manual_page ORDER BY v <-> '[0,0,0,0]'::vector LIMIT 1) IS DISTINCT FROM 1
       OR pg_cuvs_last_search_index() IS DISTINCT FROM 'manual_idx'::regclass::oid THEN
        RAISE EXCEPTION 'the reloaded graph did not return the expected result on the daemon path';
    END IF;
END $$;
\endif
\endif
