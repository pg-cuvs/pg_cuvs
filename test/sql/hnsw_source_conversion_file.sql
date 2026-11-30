\set ECHO none
\set QUIET 1
\set ON_ERROR_STOP on
\pset format unaligned
\pset tuples_only on
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
SET cuvs.cpu_hnsw_fallback = on;
SET enable_cuvs = off;
SET hnsw.ef_search = 400;
-- A page-format CAGRA index keeps its plan cost under enable_cuvs = off and
-- can win over the target. Each target probe drops the source in a
-- transaction that rolls back, so only the target can serve it.

CREATE TABLE hsc_file (id int PRIMARY KEY, v vector(3)) WITH (autovacuum_enabled = off);
INSERT INTO hsc_file
SELECT g, ARRAY[g,g % 7,g % 11]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX hsc_file_src ON hsc_file USING cagra (v vector_l2_ops);
-- A page-format source (CUVS_PAGE_FORMAT=1 builds) keeps its build's hnswlib
-- file in the daemon's storage, and its inserts stay pending in the index
-- until a fold or REINDEX. Each check below that reads legacy state has a
-- page-format counterpart that prints the same line; a page source REINDEXes
-- away its pending rows where the legacy source carries them in memory.
-- Messages that differ by format are in hnsw_source_conversion_file_1.out
-- (native folding) and _2.out (without it).
SELECT pg_relation_size('hsc_file_src') > 0 AS page_source \gset
CREATE INDEX hsc_file_dst ON hsc_file USING pg_cuvs_hnsw (v vector_l2_ops)
    WITH (source = hsc_file_src, mode = 'hnswlib_file');
BEGIN;
DROP INDEX hsc_file_src;
SET LOCAL enable_seqscan = off;
SELECT id FROM hsc_file ORDER BY v <-> '[53,4,9]' LIMIT 1;
ROLLBACK;
DROP INDEX hsc_file_dst;

-- The on-disk .tids and .hnsw still have the same count after an in-memory
-- EXTEND. A count comparison between just those two files misses this case.
INSERT INTO hsc_file VALUES (1000, '[500,500,500]');
\if :page_source
-- The row is a pending position: the pending tail is past the folded count.
-- Read both from the metapage and the pending tail page.
CREATE EXTENSION IF NOT EXISTS pageinspect;
CREATE FUNCTION pg_temp.le(page bytea, at integer, width integer) RETURNS numeric
LANGUAGE sql IMMUTABLE AS $$
    SELECT sum(get_byte(page, at + i)::numeric * 256::numeric ^ i) FROM generate_series(0, width - 1) i
$$;
CREATE FUNCTION pg_temp.page_pending(source regclass, OUT folded numeric, OUT tail numeric)
LANGUAGE sql AS $$
    WITH meta AS (SELECT get_raw_page(source::text, 0) AS page),
         pending AS (SELECT get_raw_page(source::text, pg_temp.le(meta.page, 116, 4)::integer) AS page
                     FROM meta)
    SELECT pg_temp.le(meta.page, 80, 8),
           pg_temp.le(pending.page, pg_temp.le(pending.page, 16, 2)::integer + 24, 8) +
           pg_temp.le(pending.page, pg_temp.le(pending.page, 16, 2)::integer + 4, 4)
    FROM meta, pending
$$;
SELECT tail = folded + 1 AS pending_in_pages FROM pg_temp.page_pending('hsc_file_src');
\else
SELECT extend_count = 1 FROM pg_stat_gpu_search WHERE index_oid = 'hsc_file_src'::regclass;
\endif
\set ON_ERROR_STOP off
CREATE INDEX hsc_file_dst ON hsc_file USING pg_cuvs_hnsw (v vector_l2_ops)
    WITH (source = hsc_file_src, mode = 'hnswlib_file');
\set ON_ERROR_STOP on
SELECT to_regclass('hsc_file_dst') IS NULL;
DROP INDEX IF EXISTS hsc_file_dst;

-- A refused concurrent build leaves an invalid target for the caller to drop.
\set ON_ERROR_STOP off
CREATE INDEX CONCURRENTLY hsc_file_cic_dst ON hsc_file USING pg_cuvs_hnsw (v vector_l2_ops)
    WITH (source = hsc_file_src, mode = 'hnswlib_file');
\echo :SQLSTATE
\set ON_ERROR_STOP on
SELECT NOT indisvalid AND NOT indisready
FROM pg_index WHERE indexrelid = 'hsc_file_cic_dst'::regclass;
DROP INDEX hsc_file_cic_dst;
SELECT to_regclass('hsc_file_cic_dst') IS NULL;
\if :page_source
-- The pending row refuses every page-format export. Fold it into a new base.
REINDEX INDEX hsc_file_src;
\endif

-- The in-memory hnswlib export has the EXTENDed row and must carry the same
-- generation's TIDs. The original disk TID file still has only 100 rows.
CREATE INDEX hsc_file_shm ON hsc_file USING pg_cuvs_hnsw (v vector_l2_ops)
    WITH (source = hsc_file_src, mode = 'hnswlib');
BEGIN;
DROP INDEX hsc_file_src;
SET LOCAL enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT id FROM hsc_file ORDER BY v <-> '[500,500,500]' LIMIT 1;
SELECT id FROM hsc_file ORDER BY v <-> '[500,500,500]' LIMIT 1;
ROLLBACK;
DROP INDEX hsc_file_shm;

-- The resident export sees that row. It remains a valid conversion source.
CREATE INDEX hsc_file_nsw ON hsc_file USING pg_cuvs_hnsw (v vector_l2_ops)
    WITH (source = hsc_file_src, mode = 'nsw');
BEGIN;
DROP INDEX hsc_file_src;
SET LOCAL enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT id FROM hsc_file ORDER BY v <-> '[500,500,500]' LIMIT 1;
SELECT id FROM hsc_file ORDER BY v <-> '[500,500,500]' LIMIT 1;
ROLLBACK;
SET enable_indexscan = off;
SET enable_bitmapscan = off;
SELECT id FROM hsc_file ORDER BY v <-> '[500,500,500]' LIMIT 1;
RESET enable_indexscan;
RESET enable_bitmapscan;
DROP INDEX hsc_file_nsw;

-- REINDEX TABLE can rebuild the CAGRA source with fallback disabled, leaving
-- no current on-disk HNSW export for the dependent target to import.
REINDEX INDEX hsc_file_src;
CREATE INDEX hsc_file_dst ON hsc_file USING pg_cuvs_hnsw (v vector_l2_ops)
    WITH (source = hsc_file_src, mode = 'hnswlib_file');
RESET cuvs.cpu_hnsw_fallback;
REINDEX TABLE hsc_file;
BEGIN;
DROP INDEX hsc_file_src;
SET LOCAL enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT id FROM hsc_file ORDER BY v <-> '[500,500,500]' LIMIT 1;
SELECT id FROM hsc_file ORDER BY v <-> '[500,500,500]' LIMIT 1;
ROLLBACK;
-- REINDEX TABLE rebuilt the target quietly. The same target rebuilt alone
-- shows the decision: the rebuilt source has no file, so it is a heap build.
SET client_min_messages = notice;
REINDEX INDEX hsc_file_dst;
SET client_min_messages = warning;
DROP INDEX hsc_file_dst;

INSERT INTO hsc_file VALUES (2000, '[700,700,700]');
CREATE TEMP TABLE hsc_file_old AS SELECT ctid AS old_tid FROM hsc_file WHERE id=2000;
DELETE FROM hsc_file WHERE id=2000;
VACUUM (INDEX_CLEANUP ON, TRUNCATE OFF) hsc_file;
INSERT INTO hsc_file VALUES (3000, '[700,700,700]');
SELECT r.ctid=o.old_tid FROM hsc_file r, hsc_file_old o WHERE r.id=3000;
\if :page_source
-- VACUUM invalidated the deleted pending row; REINDEX takes in the new one.
REINDEX INDEX hsc_file_src;
\endif
CREATE INDEX hsc_file_shm ON hsc_file USING pg_cuvs_hnsw (v vector_l2_ops)
    WITH (source = hsc_file_src, mode = 'hnswlib');
BEGIN;
DROP INDEX hsc_file_src;
SET LOCAL enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT id FROM hsc_file ORDER BY v <-> '[700,700,700]' LIMIT 1;
SELECT id FROM hsc_file ORDER BY v <-> '[700,700,700]' LIMIT 1;
ROLLBACK;
SET enable_indexscan = off;
SET enable_bitmapscan = off;
SELECT id FROM hsc_file ORDER BY v <-> '[700,700,700]' LIMIT 1;
DROP TABLE hsc_file;
