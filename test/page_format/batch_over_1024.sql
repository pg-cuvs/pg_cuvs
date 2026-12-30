\set ON_ERROR_STOP on
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;

-- Regression test for page-format CAGRA pg_cuvs_batch_search above 1024 queries
-- and pg_stat_gpu_fallback observability for CPU exact-search fallbacks.
--
-- Fixture: 1024 rows at [id, 0, ..., 0] (id = 1..1024).
-- Query q targets m + 0.25 where m = ((q * 37) % 1000) + 12 (coprime stride 37
-- keeps neighboring query_idx neighborhoods disjoint and free of distance ties).
-- Exact top-5 for target m + 0.25 are always {m, m+1, m-1, m+2, m-2}.

CREATE TABLE batch_page (
    id integer PRIMARY KEY,
    v vector(8) NOT NULL
) WITH (autovacuum_enabled = false);

INSERT INTO batch_page (id, v)
SELECT i, ARRAY[i::real, 0, 0, 0, 0, 0, 0, 0]::vector
FROM generate_series(1, 1024) AS g(i);

CREATE INDEX batch_page_idx ON batch_page USING cagra (v vector_l2_ops);

DO $$
BEGIN
    IF NOT EXISTS (
        SELECT FROM pg_index i
        JOIN pg_class c ON c.oid = i.indexrelid
        JOIN pg_am am ON am.oid = c.relam
        WHERE c.oid = 'batch_page_idx'::regclass
          AND am.amname = 'cagra'
          AND i.indisvalid
          AND pg_relation_size('batch_page_idx', 'main') > 0
    ) THEN
        RAISE EXCEPTION 'expected a valid page-format CAGRA index';
    END IF;
END $$;

CREATE FUNCTION make_batch_queries(n integer) RETURNS vector[]
LANGUAGE sql IMMUTABLE AS $$
    SELECT array_agg(
        ARRAY[(((g * 37) % 1000) + 12.25)::real, 0, 0, 0, 0, 0, 0, 0]::vector
        ORDER BY g
    )
    FROM generate_series(0, n - 1) AS g;
$$;

CREATE TEMP TABLE _batch_raw (
    query_idx integer NOT NULL,
    tid       tid NOT NULL,
    distance  real NOT NULL,
    ord       bigint NOT NULL
);

CREATE FUNCTION assert_batch_gpu(
    label text, nq integer, k integer, expected_chunks bigint, min_recall numeric
) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    before_searches bigint;
    after_searches  bigint;
    before_hits     bigint;
    after_hits      bigint;
    before_fb       bigint;
    after_fb        bigint;
    before_seq      bigint;
    after_seq       bigint;
    total_rows      bigint;
    distinct_q      bigint;
    min_q           integer;
    max_q           integer;
    bad_per_q       bigint;
    bad_order       bigint;
    recall_num      bigint;
    boundary_hits   bigint;
    boundary_total  bigint;
    recall          numeric;
BEGIN
    SELECT search_count INTO STRICT before_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_page_idx'::regclass;
    SELECT hits INTO STRICT before_hits
    FROM pg_cuvs_index_status()
    WHERE index_oid = 'batch_page_idx'::regclass
      AND kind = 'page_cagra' AND state = 'resident';
    SELECT coalesce(fallback_count, 0) INTO before_fb
    FROM (SELECT 1) d
    LEFT JOIN pg_stat_gpu_fallback f ON f.index_oid = 'batch_page_idx'::regclass;
    SELECT seq_scan INTO STRICT before_seq
    FROM pg_stat_xact_user_tables WHERE relid = 'batch_page'::regclass;

    TRUNCATE _batch_raw;
    INSERT INTO _batch_raw (query_idx, tid, distance, ord)
    SELECT b.query_idx, b.ctid, b.distance, b.ord
    FROM pg_cuvs_batch_search('batch_page', make_batch_queries(nq), k)
        WITH ORDINALITY AS b(query_idx, ctid, distance, ord);

    SELECT search_count INTO STRICT after_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_page_idx'::regclass;
    SELECT hits INTO STRICT after_hits
    FROM pg_cuvs_index_status()
    WHERE index_oid = 'batch_page_idx'::regclass
      AND kind = 'page_cagra' AND state = 'resident';
    SELECT coalesce(fallback_count, 0) INTO after_fb
    FROM (SELECT 1) d
    LEFT JOIN pg_stat_gpu_fallback f ON f.index_oid = 'batch_page_idx'::regclass;
    SELECT seq_scan INTO STRICT after_seq
    FROM pg_stat_xact_user_tables WHERE relid = 'batch_page'::regclass;

    WITH raw AS (
        SELECT b.query_idx, t.id, b.distance, b.ord,
               (((b.query_idx * 37) % 1000) + 12) AS target_m
        FROM _batch_raw b
        JOIN batch_page t ON t.ctid = b.tid
    ), per_q AS (
        SELECT query_idx, count(*) AS cnt,
               bool_or(id = target_m) AS hit_top1
        FROM raw
        GROUP BY query_idx, target_m
    ), ordered AS (
        SELECT query_idx, distance,
               lag(distance) OVER (PARTITION BY query_idx ORDER BY ord) AS prev_dist
        FROM raw
    ), hits AS (
        SELECT count(*) AS n
        FROM raw
        WHERE id IN (target_m, target_m + 1, target_m - 1, target_m + 2, target_m - 2)
    ), boundaries AS (
        SELECT count(*) AS total,
               count(*) FILTER (WHERE hit_top1) AS matched
        FROM per_q
        WHERE query_idx IN (0, 511, 512, 513, 999, 1000, 1023, 1024,
                            1999, 2047, 2048, 3071, 3072, nq - 1)
    )
    SELECT (SELECT count(*) FROM raw),
           (SELECT count(*) FROM per_q),
           (SELECT min(query_idx) FROM per_q),
           (SELECT max(query_idx) FROM per_q),
           (SELECT count(*) FROM per_q WHERE cnt <> k),
           (SELECT count(*) FROM ordered WHERE prev_dist IS NOT NULL AND distance < prev_dist),
           (SELECT n FROM hits),
           (SELECT matched FROM boundaries),
           (SELECT total FROM boundaries)
    INTO total_rows, distinct_q, min_q, max_q, bad_per_q, bad_order,
         recall_num, boundary_hits, boundary_total;

    recall := recall_num::numeric / (nq::numeric * k::numeric);

    IF total_rows <> nq::bigint * k OR distinct_q <> nq OR min_q <> 0 OR max_q <> nq - 1
       OR bad_per_q <> 0 OR bad_order <> 0 THEN
        RAISE EXCEPTION '%: bad shape/order: total=%, distinct_q=%, range=[%,%], bad_per_q=%, bad_order=%',
            label, total_rows, distinct_q, min_q, max_q, bad_per_q, bad_order;
    END IF;
    IF recall < min_recall OR boundary_hits <> boundary_total THEN
        RAISE EXCEPTION '%: recall/query_idx mismatch: recall=% (min %), boundary_hits=%/%',
            label, recall, min_recall, boundary_hits, boundary_total;
    END IF;
    IF after_searches - before_searches <> expected_chunks
       OR after_hits - before_hits <> expected_chunks THEN
        RAISE EXCEPTION '%: expected % GPU chunk(s), got search_count +% and hits +%',
            label, expected_chunks, after_searches - before_searches, after_hits - before_hits;
    END IF;
    IF after_fb <> before_fb THEN
        RAISE EXCEPTION '%: unexpected fallback recorded (% -> %)', label, before_fb, after_fb;
    END IF;
    IF after_seq <> before_seq THEN
        RAISE EXCEPTION '%: unexpected heap seq_scan (% -> %)', label, before_seq, after_seq;
    END IF;
END $$;

CREATE FUNCTION assert_exceeds_guc(label text, nq integer) RETURNS void
LANGUAGE plpgsql AS $$
DECLARE
    before_fb bigint;
    after_fb  bigint;
    st        text;
    msg       text;
BEGIN
    SELECT coalesce(fallback_count, 0) INTO before_fb
    FROM (SELECT 1) d
    LEFT JOIN pg_stat_gpu_fallback f ON f.index_oid = 'batch_page_idx'::regclass;

    BEGIN
        PERFORM count(*) FROM pg_cuvs_batch_search('batch_page', make_batch_queries(nq), 5);
        RAISE EXCEPTION '%: expected SQLSTATE 54000 for nq=%', label, nq;
    EXCEPTION WHEN program_limit_exceeded THEN
        GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, msg = MESSAGE_TEXT;
    END;

    SELECT coalesce(fallback_count, 0) INTO after_fb
    FROM (SELECT 1) d
    LEFT JOIN pg_stat_gpu_fallback f ON f.index_oid = 'batch_page_idx'::regclass;

    IF st <> '54000' OR position('cuvs.max_batch_queries' IN msg) = 0 OR after_fb <> before_fb THEN
        RAISE EXCEPTION '%: unexpected error/fb: sqlstate=%, msg=%, fb=%->%',
            label, st, msg, before_fb, after_fb;
    END IF;
END $$;

-- 1. Default cuvs.max_batch_queries (1024): Q=1024 uses 1 GPU chunk; Q=1025 errors.
BEGIN;
SELECT assert_batch_gpu('default cap Q=1024', 1024, 5, 1, 0.90);
SELECT assert_exceeds_guc('default cap Q=1025', 1025);
COMMIT;

-- 2. cuvs.max_batch_queries = 2000: Q=1025 and Q=2000 use 2 GPU chunks; Q=2001 errors.
BEGIN;
SET LOCAL cuvs.max_batch_queries = 2000;
SELECT assert_batch_gpu('cap 2000 Q=1025', 1025, 5, 2, 0.90);
SELECT assert_batch_gpu('cap 2000 Q=2000', 2000, 5, 2, 0.90);
SELECT assert_exceeds_guc('cap 2000 Q=2001', 2001);
COMMIT;

-- 3. cuvs.max_batch_queries = 4096 (maximum): Q=4096 uses 4 GPU chunks; Q=4097 errors.
BEGIN;
SET LOCAL cuvs.max_batch_queries = 4096;
SELECT assert_batch_gpu('cap 4096 Q=4096', 4096, 5, 4, 0.90);
SELECT assert_exceeds_guc('cap 4096 Q=4097', 4097);
COMMIT;

-- 4. Cold brute_force miss records page_no_bf_vectors; once warm, Q=1025 runs
--    on GPU with 2 chunks, exact recall 1.0, and zero new fallback.
BEGIN;
SET LOCAL cuvs.max_batch_queries = 4096;
SET LOCAL cuvs.search_mode = 'brute_force';
SET LOCAL cuvs.bf_precision = 'float32';
DO $$
DECLARE
    before_hits  bigint;
    after_hits   bigint;
    before_bytes bigint;
    after_bytes  bigint;
    target_bytes bigint;
    fb_cnt       bigint;
    fb_reason    text;
    deadline     timestamptz;
BEGIN
    SELECT hits, vram_bytes INTO STRICT before_hits, before_bytes
    FROM pg_cuvs_index_status()
    WHERE index_oid = 'batch_page_idx'::regclass AND kind = 'page_cagra' AND state = 'resident';

    PERFORM count(*) FROM pg_cuvs_batch_search('batch_page', make_batch_queries(2), 5);

    SELECT hits INTO STRICT after_hits
    FROM pg_cuvs_index_status()
    WHERE index_oid = 'batch_page_idx'::regclass AND kind = 'page_cagra' AND state = 'resident';

    IF after_hits = before_hits THEN
        SELECT fallback_count, last_reason INTO fb_cnt, fb_reason
        FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_page_idx'::regclass;
        IF fb_cnt IS DISTINCT FROM 1 OR fb_reason IS DISTINCT FROM 'page_no_bf_vectors' THEN
            RAISE EXCEPTION 'cold BF miss fallback mismatch: count=%, reason=%', fb_cnt, fb_reason;
        END IF;

        target_bytes := before_bytes + 1024 * (8 * 4 + 4);
        deadline := clock_timestamp() + interval '10 seconds';
        LOOP
            SELECT vram_bytes INTO STRICT after_bytes
            FROM pg_cuvs_index_status()
            WHERE index_oid = 'batch_page_idx'::regclass AND kind = 'page_cagra' AND state = 'resident';
            EXIT WHEN after_bytes >= target_bytes;
            IF clock_timestamp() >= deadline THEN
                RAISE EXCEPTION 'page BF copy did not become resident: got %, expected >= %',
                    after_bytes, target_bytes;
            END IF;
            PERFORM count(*) FROM pg_cuvs_batch_search('batch_page', make_batch_queries(1), 5);
            PERFORM pg_sleep(0.02);
        END LOOP;
    END IF;
END $$;
SELECT assert_batch_gpu('warm BF Q=1025', 1025, 5, 2, 1.00);
COMMIT;

-- 5a. enable_cuvs = off falls back to CPU exact search and records 'disabled'.
BEGIN;
SET LOCAL enable_cuvs = off;
DO $$
DECLARE
    before_searches bigint;
    after_searches  bigint;
    before_fb       bigint;
    after_fb        bigint;
    reason          text;
    rows_matched    bigint;
BEGIN
    SELECT search_count INTO STRICT before_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_page_idx'::regclass;
    SELECT coalesce(fallback_count, 0) INTO before_fb
    FROM (SELECT 1) d
    LEFT JOIN pg_stat_gpu_fallback f ON f.index_oid = 'batch_page_idx'::regclass;

    CREATE TEMP TABLE disabled_raw ON COMMIT DROP AS
        SELECT query_idx, ctid AS tid, distance
        FROM pg_cuvs_batch_search('batch_page', make_batch_queries(4), 5);

    SELECT search_count INTO STRICT after_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_page_idx'::regclass;
    SELECT fallback_count, last_reason INTO STRICT after_fb, reason
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_page_idx'::regclass;

    SELECT count(*) INTO rows_matched
    FROM disabled_raw b
    JOIN batch_page t ON t.ctid = b.tid
    WHERE t.id = (((b.query_idx * 37) % 1000) + 12);

    IF rows_matched <> 4 OR after_searches <> before_searches
       OR after_fb <> before_fb + 1 OR reason <> 'disabled' THEN
        RAISE EXCEPTION 'disabled fallback mismatch: matched=%, searches=%->%, fb=%->%, reason=%',
            rows_matched, before_searches, after_searches, before_fb, after_fb, reason;
    END IF;
END $$;
COMMIT;

-- 5b. SERIALIZABLE isolation keeps exact heap search (including Q=1025),
--     acquires SIReadLock, and records 'page_serializable' for both batch and filtered_knn.
BEGIN ISOLATION LEVEL SERIALIZABLE READ WRITE NOT DEFERRABLE;
SET LOCAL cuvs.max_batch_queries = 4096;
DO $$
DECLARE
    before_searches bigint;
    after_searches  bigint;
    before_fb       bigint;
    after_fb        bigint;
    reason          text;
    total_rows      bigint;
    distinct_q      bigint;
    top1_hits       bigint;
    has_siread      boolean;
    fk_rows         bigint;
BEGIN
    SELECT search_count INTO STRICT before_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_page_idx'::regclass;
    SELECT coalesce(fallback_count, 0) INTO before_fb
    FROM (SELECT 1) d
    LEFT JOIN pg_stat_gpu_fallback f ON f.index_oid = 'batch_page_idx'::regclass;

    CREATE TEMP TABLE ser_raw ON COMMIT DROP AS
        SELECT query_idx, ctid AS tid, distance
        FROM pg_cuvs_batch_search('batch_page', make_batch_queries(1025), 5);

    -- Check SIReadLock before touching batch_page in SQL, proving the predicate
    -- lock came from pg_cuvs_batch_search's exact heap search.
    SELECT EXISTS (
        SELECT FROM pg_locks
        WHERE pid = pg_backend_pid() AND locktype = 'relation'
          AND relation = 'batch_page'::regclass AND mode = 'SIReadLock' AND granted
    ) INTO has_siread;

    SELECT search_count INTO STRICT after_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_page_idx'::regclass;
    SELECT fallback_count, last_reason INTO STRICT after_fb, reason
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_page_idx'::regclass;

    WITH res AS (
        SELECT b.query_idx, t.id,
               (((b.query_idx * 37) % 1000) + 12) AS target_m
        FROM ser_raw b
        JOIN batch_page t ON t.ctid = b.tid
    )
    SELECT count(*), count(DISTINCT query_idx),
           count(*) FILTER (WHERE id = target_m)
    INTO total_rows, distinct_q, top1_hits
    FROM res;

    IF total_rows <> 1025 * 5 OR distinct_q <> 1025 OR top1_hits <> 1025
       OR NOT has_siread OR after_searches <> before_searches
       OR after_fb <> before_fb + 1 OR reason <> 'page_serializable' THEN
        RAISE EXCEPTION 'serializable batch mismatch: rows=%, q=%, top1=%, siread=%, searches=%->%, fb=%->%, reason=%',
            total_rows, distinct_q, top1_hits, has_siread, before_searches, after_searches,
            before_fb, after_fb, reason;
    END IF;

    -- cuvs_filtered_knn also records page_serializable under SERIALIZABLE.
    SELECT count(*) INTO fk_rows
    FROM cuvs_filtered_knn('batch_page_idx', '[12.25,0,0,0,0,0,0,0]'::vector, NULL::tid[], 5);
    SELECT fallback_count, last_reason INTO STRICT after_fb, reason
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_page_idx'::regclass;
    IF fk_rows <> 5 OR after_fb <> before_fb + 2 OR reason <> 'page_serializable' THEN
        RAISE EXCEPTION 'serializable filtered_knn mismatch: rows=%, fb=%->%, reason=%',
            fk_rows, before_fb, after_fb, reason;
    END IF;
END $$;
COMMIT;

-- 5c. Active row-level security keeps exact heap search and records 'page_rls'
--     (visible to superuser, hidden from the RLS-subject role).
CREATE ROLE batch_page_rls_user NOLOGIN NOSUPERUSER NOBYPASSRLS;
GRANT SELECT ON batch_page TO batch_page_rls_user;
ALTER TABLE batch_page ENABLE ROW LEVEL SECURITY;
CREATE POLICY batch_page_even ON batch_page FOR SELECT TO batch_page_rls_user
    USING (id % 2 = 0);

BEGIN;
DO $$
DECLARE
    before_searches bigint;
    after_searches  bigint;
    before_fb       bigint;
    after_fb        bigint;
    reason          text;
    odd_rows        bigint;
    total_rows      bigint;
    subject_fb_rows bigint;
BEGIN
    SELECT search_count INTO STRICT before_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_page_idx'::regclass;
    SELECT fallback_count INTO STRICT before_fb
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_page_idx'::regclass;

    SET LOCAL ROLE batch_page_rls_user;
    SELECT count(*), count(*) FILTER (WHERE t.id % 2 <> 0)
    INTO total_rows, odd_rows
    FROM pg_cuvs_batch_search('batch_page', make_batch_queries(8), 5) b
    JOIN batch_page t ON t.ctid = b.ctid;
    SELECT count(*) INTO subject_fb_rows
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_page_idx'::regclass;
    RESET ROLE;

    SELECT search_count INTO STRICT after_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_page_idx'::regclass;
    SELECT fallback_count, last_reason INTO STRICT after_fb, reason
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_page_idx'::regclass;

    IF total_rows <> 40 OR odd_rows <> 0 OR subject_fb_rows <> 0
       OR after_searches <> before_searches
       OR after_fb <> before_fb + 1 OR reason <> 'page_rls' THEN
        RAISE EXCEPTION 'RLS fallback mismatch: rows=%, odd=%, subj_fb=%, searches=%->%, fb=%->%, reason=%',
            total_rows, odd_rows, subject_fb_rows, before_searches, after_searches,
            before_fb, after_fb, reason;
    END IF;
END $$;
COMMIT;
ALTER TABLE batch_page DISABLE ROW LEVEL SECURITY;
DROP POLICY batch_page_even ON batch_page;
REVOKE SELECT ON batch_page FROM batch_page_rls_user;
DROP ROLE batch_page_rls_user;

-- 5d. Shortlist with fewer than k visible rows (unvacuumed DELETE of nearest row)
--     refills from exact heap search and records 'page_short_fill'.
BEGIN;
SET LOCAL cuvs.search_mode = 'brute_force';
SET LOCAL cuvs.bf_precision = 'float32';
SAVEPOINT before_short_fill;
DELETE FROM batch_page WHERE id = 12;
DO $$
DECLARE
    before_fb  bigint;
    after_fb   bigint;
    reason     text;
    ids_q0     integer[];
BEGIN
    SELECT fallback_count INTO STRICT before_fb
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_page_idx'::regclass;

    SELECT array_agg(t.id ORDER BY b.ord) INTO ids_q0
    FROM pg_cuvs_batch_search('batch_page', make_batch_queries(2), 5)
        WITH ORDINALITY AS b(query_idx, ctid, distance, ord)
    JOIN batch_page t ON t.ctid = b.ctid
    WHERE b.query_idx = 0;

    SELECT fallback_count, last_reason INTO STRICT after_fb, reason
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_page_idx'::regclass;

    IF ids_q0 IS DISTINCT FROM ARRAY[13, 11, 14, 10, 15]
       OR after_fb <> before_fb + 1 OR reason <> 'page_short_fill' THEN
        RAISE EXCEPTION 'short-fill fallback mismatch: ids=%, fb=%->%, reason=%',
            ids_q0, before_fb, after_fb, reason;
    END IF;
END $$;
ROLLBACK TO SAVEPOINT before_short_fill;
COMMIT;

-- Also verify fewer than k visible rows in the entire table records 'page_short_fill'.
CREATE TABLE batch_tiny (id integer PRIMARY KEY, v vector(8));
INSERT INTO batch_tiny
SELECT i, ARRAY[i::real, 0, 0, 0, 0, 0, 0, 0]::vector FROM generate_series(1, 16) AS i;
CREATE INDEX batch_tiny_idx ON batch_tiny USING cagra (v vector_l2_ops);
DO $$
DECLARE
    got_cnt integer;
    top3    integer[];
    fb_cnt  bigint;
    reason  text;
BEGIN
    SELECT count(*), (array_agg(t.id ORDER BY b.ord))[1:3] INTO got_cnt, top3
    FROM pg_cuvs_batch_search('batch_tiny', ARRAY['[2.1,0,0,0,0,0,0,0]'::vector], 20)
        WITH ORDINALITY AS b(query_idx, ctid, distance, ord)
    JOIN batch_tiny t ON t.ctid = b.ctid;
    SELECT fallback_count, last_reason INTO STRICT fb_cnt, reason
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_tiny_idx'::regclass;
    IF got_cnt <> 16 OR top3 IS DISTINCT FROM ARRAY[2, 3, 1]
       OR fb_cnt <> 1 OR reason <> 'page_short_fill' THEN
        RAISE EXCEPTION 'tiny table short-fill mismatch: cnt=%, top3=%, fb=%, reason=%',
            got_cnt, top3, fb_cnt, reason;
    END IF;
END $$;

-- 5e. Unfolded pending rows (INSERT without fold) keep exact search and record
--     'page_pending_rows'.
BEGIN;
INSERT INTO batch_page (id, v) VALUES (0, '[0,0,0,0,0,0,0,0]');
DO $$
DECLARE
    before_searches bigint;
    after_searches  bigint;
    before_fb       bigint;
    after_fb        bigint;
    reason          text;
    ids_q0          integer[];
BEGIN
    SELECT search_count INTO STRICT before_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_page_idx'::regclass;
    SELECT fallback_count INTO STRICT before_fb
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_page_idx'::regclass;

    SELECT array_agg(t.id ORDER BY b.ord) INTO ids_q0
    FROM pg_cuvs_batch_search('batch_page', ARRAY['[0,0,0,0,0,0,0,0]'::vector], 3)
        WITH ORDINALITY AS b(query_idx, ctid, distance, ord)
    JOIN batch_page t ON t.ctid = b.ctid;

    SELECT search_count INTO STRICT after_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_page_idx'::regclass;
    SELECT fallback_count, last_reason INTO STRICT after_fb, reason
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_page_idx'::regclass;

    IF ids_q0 IS DISTINCT FROM ARRAY[0, 1, 2] OR after_searches <> before_searches
       OR after_fb <> before_fb + 1 OR reason <> 'page_pending_rows' THEN
        RAISE EXCEPTION 'pending rows fallback mismatch: ids=%, searches=%->%, fb=%->%, reason=%',
            ids_q0, before_searches, after_searches, before_fb, after_fb, reason;
    END IF;
END $$;
ROLLBACK;

-- 5f. Non-heap table access method keeps exact heap search and records 'page_non_heap_am'.
CREATE ACCESS METHOD batch_nonheap_am TYPE TABLE HANDLER heap_tableam_handler;
CREATE TABLE batch_nonheap (id integer PRIMARY KEY, v vector(8)) USING batch_nonheap_am;
INSERT INTO batch_nonheap
SELECT i, ARRAY[i::real, 0, 0, 0, 0, 0, 0, 0]::vector FROM generate_series(1, 64) AS i;
CREATE INDEX batch_nonheap_idx ON batch_nonheap USING cagra (v vector_l2_ops);
DO $$
DECLARE
    before_searches bigint;
    after_searches  bigint;
    got_ids         integer[];
    fb_cnt          bigint;
    reason          text;
BEGIN
    SELECT search_count INTO STRICT before_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_nonheap_idx'::regclass;

    SELECT array_agg(t.id ORDER BY b.ord) INTO got_ids
    FROM pg_cuvs_batch_search('batch_nonheap', ARRAY['[10.25,0,0,0,0,0,0,0]'::vector], 3)
        WITH ORDINALITY AS b(query_idx, ctid, distance, ord)
    JOIN batch_nonheap t ON t.ctid = b.ctid;

    SELECT search_count INTO STRICT after_searches
    FROM pg_stat_gpu_search WHERE index_oid = 'batch_nonheap_idx'::regclass;
    SELECT fallback_count, last_reason INTO STRICT fb_cnt, reason
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_nonheap_idx'::regclass;

    IF got_ids IS DISTINCT FROM ARRAY[10, 11, 9] OR after_searches <> before_searches
       OR fb_cnt <> 1 OR reason <> 'page_non_heap_am' THEN
        RAISE EXCEPTION 'non-heap AM fallback mismatch: ids=%, searches=%->%, fb=%, reason=%',
            got_ids, before_searches, after_searches, fb_cnt, reason;
    END IF;
END $$;

-- 5g. Unloaded page graph keeps exact heap search and records 'page_not_loaded'.
CREATE TABLE batch_unload (id integer PRIMARY KEY, v vector(8));
INSERT INTO batch_unload
SELECT i, ARRAY[i::real, 0, 0, 0, 0, 0, 0, 0]::vector FROM generate_series(1, 64) AS i;
CREATE INDEX batch_unload_idx ON batch_unload USING cagra (v vector_l2_ops);
DO $$
DECLARE
    got_ids integer[];
    fb_cnt  bigint;
    reason  text;
BEGIN
    IF pg_cuvs_unload('batch_unload_idx'::regclass) <> 'unloaded' THEN
        RAISE EXCEPTION 'pg_cuvs_unload failed for batch_unload_idx';
    END IF;
    SELECT array_agg(t.id ORDER BY b.ord) INTO got_ids
    FROM pg_cuvs_batch_search('batch_unload', ARRAY['[10.25,0,0,0,0,0,0,0]'::vector], 3)
        WITH ORDINALITY AS b(query_idx, ctid, distance, ord)
    JOIN batch_unload t ON t.ctid = b.ctid;
    SELECT fallback_count, last_reason INTO STRICT fb_cnt, reason
    FROM pg_stat_gpu_fallback WHERE index_oid = 'batch_unload_idx'::regclass;
    IF got_ids IS DISTINCT FROM ARRAY[10, 11, 9] OR fb_cnt <> 1 OR reason <> 'page_not_loaded' THEN
        RAISE EXCEPTION 'unloaded fallback mismatch: ids=%, fb=%, reason=%',
            got_ids, fb_cnt, reason;
    END IF;
END $$;

DROP TABLE _batch_raw, batch_unload, batch_nonheap, batch_tiny, batch_page;
DROP ACCESS METHOD batch_nonheap_am;
DROP FUNCTION assert_exceeds_guc(text, integer);
DROP FUNCTION assert_batch_gpu(text, integer, integer, bigint, numeric);
DROP FUNCTION make_batch_queries(integer);
\echo batch_over_1024: PASS
