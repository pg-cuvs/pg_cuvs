\set ON_ERROR_STOP on
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE admission_pages(id integer, v vector(8)) WITH (autovacuum_enabled=false);
INSERT INTO admission_pages
SELECT i, array_fill(i::real, ARRAY[8])::vector FROM generate_series(1, 1000) AS i;

-- A page BUILD refused by VRAM admission reports the legacy C5 error.
SELECT pg_cuvs_set_vram_budget(144000);
DO $$
DECLARE
    state text;
    message text;
    detail text;
BEGIN
    BEGIN
        CREATE INDEX admission_pages_idx ON admission_pages USING cagra (v vector_l2_ops);
        RAISE EXCEPTION 'page BUILD was admitted under the small budget';
    EXCEPTION WHEN program_limit_exceeded THEN
        GET STACKED DIAGNOSTICS state = RETURNED_SQLSTATE, message = MESSAGE_TEXT,
            detail = PG_EXCEPTION_DETAIL;
    END;
    IF state IS DISTINCT FROM '54000'
       OR position('GPU memory is insufficient for this CAGRA build' IN message) = 0
       OR position('needs ' IN detail) = 0
       OR pg_cuvs_last_rejection()->>'reason' IS DISTINCT FROM 'AR0'
       OR pg_cuvs_last_rejection()->>'requester' IS DISTINCT FROM 'BUILD' THEN
        RAISE EXCEPTION 'page BUILD refusal lost the admission report: % % %', state, message, detail;
    END IF;
END $$;

-- With statistics, the pre-scan AR0 check refuses before reading rows.
ANALYZE admission_pages;
DO $$
DECLARE
    detail text;
BEGIN
    BEGIN
        CREATE INDEX admission_pages_idx ON admission_pages USING cagra (v vector_l2_ops);
        RAISE EXCEPTION 'page BUILD was admitted under the small budget';
    EXCEPTION WHEN program_limit_exceeded THEN
        GET STACKED DIAGNOSTICS detail = PG_EXCEPTION_DETAIL;
    END;
    IF position('before the heap scan, no rows were read' IN detail) = 0 THEN
        RAISE EXCEPTION 'page BUILD skipped the pre-scan admission check: %', detail;
    END IF;
END $$;

SELECT pg_cuvs_set_vram_budget(0);
CREATE INDEX admission_pages_idx ON admission_pages USING cagra (v vector_l2_ops);
SET cuvs.k=5;
DO $$
BEGIN
    IF EXISTS (SELECT FROM pg_stat_gpu_fallback
               WHERE index_oid = 'admission_pages_idx'::regclass) THEN
        RAISE EXCEPTION 'a fallback was recorded before any gate was closed';
    END IF;
END $$;

-- enable_cuvs = off records the same fallback reason as a legacy index.
SET enable_cuvs = off;
DO $$
BEGIN
    IF (SELECT count(*) FROM (SELECT id FROM admission_pages
                              ORDER BY v <-> '[1,1,1,1,1,1,1,1]' LIMIT 5) s) <> 5
       OR (SELECT last_reason FROM pg_stat_gpu_fallback
           WHERE index_oid = 'admission_pages_idx'::regclass) IS DISTINCT FROM 'disabled' THEN
        RAISE EXCEPTION 'enable_cuvs = off did not record the disabled fallback';
    END IF;
END $$;
RESET enable_cuvs;
