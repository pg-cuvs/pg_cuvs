\set ON_ERROR_STOP on
\set VERBOSITY verbose
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE page_pin_ddl(id int, v vector(4));
INSERT INTO page_pin_ddl
SELECT i, ARRAY[i::real, (i%3)::real, (i%5)::real, (i%7)::real]::vector
FROM generate_series(1,64) i;
CREATE INDEX page_pin_ddl_idx ON page_pin_ddl USING cagra(v vector_l2_ops);
SELECT 'page_pin_ddl_idx'::regclass::oid AS original_oid \gset
SELECT pg_cuvs_pin('page_pin_ddl_idx');
BEGIN;
REINDEX INDEX page_pin_ddl_idx;
DO $$ BEGIN
    BEGIN
        PERFORM pg_cuvs_pin('page_pin_ddl_idx');
        RAISE EXCEPTION 'an uncommitted REINDEX accepted PIN';
    EXCEPTION WHEN object_not_in_prerequisite_state THEN NULL;
    END;
END $$;
ROLLBACK;
DO $$ BEGIN
    IF pg_cuvs_pin('page_pin_ddl_idx') IS DISTINCT FROM 'already pinned' THEN
        RAISE EXCEPTION 'rolling back REINDEX lost the original pin';
    END IF;
END $$;
REINDEX INDEX page_pin_ddl_idx;
DO $$ BEGIN
    IF pg_cuvs_pin('page_pin_ddl_idx') IS DISTINCT FROM 'already pinned' THEN
        RAISE EXCEPTION 'committed REINDEX lost the pin';
    END IF;
    IF (SELECT count(*) FROM pg_cuvs_index_status()
        WHERE index_oid='page_pin_ddl_idx'::regclass AND pinned) <> 1 THEN
        RAISE EXCEPTION 'REINDEX left more than one pinned graph';
    END IF;
END $$;
REINDEX INDEX CONCURRENTLY page_pin_ddl_idx;
SELECT ('page_pin_ddl_idx'::regclass::oid <> :original_oid)
       AND NOT EXISTS (SELECT FROM pg_cuvs_index_status()
                       WHERE index_oid='page_pin_ddl_idx'::regclass AND pinned)
       AS concurrent_unpinned \gset
\if :concurrent_unpinned
\else
DO $$ BEGIN RAISE EXCEPTION 'REINDEX CONCURRENTLY carried the old index pin'; END $$;
\endif
