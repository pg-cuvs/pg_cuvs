\set ON_ERROR_STOP on
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;

-- A wrong-width row names the index and its table, as in a legacy index:
-- a build gives the row's index TID, an insert the recorded dimension.
CREATE TABLE page_dimension (id int, v vector);
INSERT INTO page_dimension SELECT i, ARRAY[i, 0, 0, 0]::real[]::vector FROM generate_series(1, 32) AS i;
INSERT INTO page_dimension VALUES (33, '[0,0,0,0,0]');
DO $$
DECLARE
    detail text;
BEGIN
    BEGIN
        CREATE INDEX page_dimension_mixed ON page_dimension USING cagra (v vector_l2_ops);
        RAISE EXCEPTION 'a page-format build accepted mixed dimensions';
    EXCEPTION WHEN data_exception THEN
        GET STACKED DIAGNOSTICS detail = PG_EXCEPTION_DETAIL;
        IF SQLERRM NOT LIKE '%expected 4 dimensions, not 5%'
           OR detail !~ '^Index "page_dimension_mixed" on table "page_dimension", index TID \([0-9]+,[0-9]+\)\.$' THEN
            RAISE EXCEPTION 'page-format build dimension error differs: % / %', SQLERRM, detail;
        END IF;
    END;
END $$;
DELETE FROM page_dimension WHERE id = 33;
CREATE INDEX page_dimension_idx ON page_dimension USING cagra (v vector_l2_ops);
DO $$
DECLARE
    detail text;
BEGIN
    IF pg_relation_size('page_dimension_idx') = 0 THEN
        RAISE EXCEPTION 'page_dimension_idx is not a page-format index';
    END IF;
    BEGIN
        INSERT INTO page_dimension VALUES (34, '[0,0,0,0,0]');
        RAISE EXCEPTION 'a page-format index accepted a wrong-width insert';
    EXCEPTION WHEN data_exception THEN
        GET STACKED DIAGNOSTICS detail = PG_EXCEPTION_DETAIL;
        IF SQLERRM NOT LIKE '%expected 4 dimensions, not 5%'
           OR detail <> 'Index "page_dimension_idx" on table "page_dimension" recorded 4 dimensions.' THEN
            RAISE EXCEPTION 'page-format insert dimension error differs: % / %', SQLERRM, detail;
        END IF;
    END;
END $$;
