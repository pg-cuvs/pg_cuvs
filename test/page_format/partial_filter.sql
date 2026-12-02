\set ON_ERROR_STOP on
CREATE TABLE page_pf(id int PRIMARY KEY, keep boolean NOT NULL, category int NOT NULL, v vector(4));
INSERT INTO page_pf
SELECT i, i % 2 = 0, i % 3, ARRAY[i, i % 7, i % 11, i % 13]::real[]::vector
FROM generate_series(1, 128) i;
CREATE INDEX page_pf_idx ON page_pf USING cagra(v vector_l2_ops) WHERE keep;
ANALYZE page_pf;

SET cuvs.filtered_knn_hook=on;
SET cuvs.k=3;
SET cuvs.filter_auto_threshold=1;
SET cuvs.stream_bf_selectivity_threshold=0;

-- A heap scan is the oracle even when the query implies the index predicate.
CREATE TEMP TABLE page_pf_oracle AS
SELECT id FROM page_pf WHERE keep AND category = 2
ORDER BY (v <-> '[0,0,0,0]'::vector) + 0 LIMIT 3;

SET enable_seqscan=off;
SET enable_indexscan=off;
CREATE TEMP TABLE page_pf_checks(label text, passed boolean);
DO $$
DECLARE
    line record;
    gpu boolean := false;
    custom boolean := false;
BEGIN
    FOR line IN EXECUTE $q$EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF)
        SELECT id FROM page_pf WHERE keep AND category=2
        ORDER BY v <-> '[0,0,0,0]'::vector LIMIT 3$q$
    LOOP
        gpu := gpu OR line."QUERY PLAN" LIKE '%GPU IPC latency%';
        custom := custom OR line."QUERY PLAN" LIKE '%CuvsFilteredScan%';
    END LOOP;
    INSERT INTO page_pf_checks VALUES ('base predicate implies GPU custom scan', gpu AND custom);
    INSERT INTO page_pf_checks VALUES ('base result matches heap',
        ARRAY(SELECT id FROM page_pf WHERE keep AND category=2
              ORDER BY v <-> '[0,0,0,0]'::vector LIMIT 3) =
        ARRAY(SELECT id FROM page_pf_oracle ORDER BY id));
    custom := false;
    FOR line IN EXECUTE $q$EXPLAIN (COSTS OFF)
        SELECT id FROM page_pf WHERE category=1
        ORDER BY v <-> '[0,0,0,0]'::vector LIMIT 3$q$
    LOOP
        custom := custom OR line."QUERY PLAN" LIKE '%CuvsFilteredScan%';
    END LOOP;
    INSERT INTO page_pf_checks VALUES ('non-implied predicate stays out of custom scan',
       NOT custom AND (SELECT id FROM page_pf WHERE category=1
                       ORDER BY v <-> '[0,0,0,0]'::vector LIMIT 1)=1);
END $$;

-- These writes remain pending while this fold-off suite runs. A closer
-- unindexed row and a closer indexed row outside the whitelist must both stay out.
INSERT INTO page_pf VALUES (201, true, 2, '[0.1,0,0,0]'),
    (202, false, 2, '[0,0,0,0]'), (203, true, 1, '[0,0,0,0]');
INSERT INTO page_pf_checks VALUES ('pending custom matches expected CTID set',
    ARRAY(SELECT id FROM page_pf WHERE keep AND category=2
          ORDER BY v <-> '[0,0,0,0]'::vector LIMIT 3) = ARRAY[201,2,8]);
DO $$
DECLARE
    initial_count bigint;
    actual int[];
    line record;
    gpu boolean := false;
BEGIN
    FOR line IN EXECUTE $q$EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF)
        SELECT id FROM page_pf WHERE keep AND category=2
        ORDER BY v <-> '[0,0,0,0]'::vector LIMIT 3$q$
    LOOP
        gpu := gpu OR line."QUERY PLAN" LIKE '%GPU IPC latency%';
    END LOOP;
    INSERT INTO page_pf_checks VALUES ('pending custom reaches base GPU', gpu);
    SELECT search_count INTO initial_count FROM pg_stat_gpu_search WHERE index_oid='page_pf_idx'::regclass;
    SELECT ARRAY(
        SELECT p.id FROM cuvs_filtered_knn('page_pf_idx'::regclass, '[0,0,0,0]'::vector,
            ARRAY(SELECT ctid FROM page_pf WHERE category=2), 3) f
        JOIN page_pf p ON p.ctid=f.ctid ORDER BY f.distance, p.id
    ) INTO actual;
    INSERT INTO page_pf_checks VALUES ('pending function filters physical and requested rows',
        actual = ARRAY[201,2,8]);
    INSERT INTO page_pf_checks SELECT 'pending function reaches base GPU', search_count > initial_count
        FROM pg_stat_gpu_search WHERE index_oid='page_pf_idx'::regclass;
END $$;

DO $$
DECLARE failures text;
BEGIN
    SELECT string_agg(label, ', ' ORDER BY label) INTO failures
    FROM page_pf_checks WHERE passed IS DISTINCT FROM true;
    IF failures IS NOT NULL OR (SELECT count(*) FROM page_pf_checks) <> 7 THEN
        RAISE EXCEPTION 'partial filter checks failed: %', failures;
    END IF;
END $$;

-- A call that names only the index must not run its predicate as a reader.
-- The stored entries can answer this call with both folded and pending rows.
CREATE ROLE page_pf_reader NOLOGIN;
GRANT SELECT ON page_pf TO page_pf_reader;
SET ROLE page_pf_reader;
DO $$
DECLARE actual int[];
BEGIN
    SELECT ARRAY(
        SELECT p.id FROM cuvs_filtered_knn('page_pf_idx'::regclass, '[0,0,0,0]'::vector,
            ARRAY(SELECT ctid FROM page_pf WHERE category=2), 3) f
        JOIN page_pf p ON p.ctid=f.ctid ORDER BY f.distance, p.id
    ) INTO actual;
    IF actual IS DISTINCT FROM ARRAY[201,2,8] THEN
        RAISE EXCEPTION 'partial filter for nonowner returned %', actual;
    END IF;
END $$;
RESET ROLE;
RESET enable_indexscan;
RESET enable_seqscan;
RESET cuvs.filtered_knn_hook;
RESET cuvs.k;
RESET cuvs.filter_auto_threshold;
RESET cuvs.stream_bf_selectivity_threshold;
DROP TABLE page_pf;
DROP ROLE page_pf_reader;
