\set ON_ERROR_STOP on
-- Run on the current tree's feature-off build only: an extension from before the dimension check
-- (the G14 reference) builds this index and leaves the shorter row out.
CREATE TABLE legacy_expression_mixed (v vector);
INSERT INTO legacy_expression_mixed VALUES ('[1,2,3]'), ('[1,2]'), ('[2,3,4]');
-- A feature-off build of a mixed expression fails like any legacy build (it used to leave the row out).
DO $$
DECLARE
    detail text;
BEGIN
    BEGIN
        CREATE INDEX legacy_expression_mixed_idx ON legacy_expression_mixed
            USING cagra ((v + v) vector_l2_ops);
        RAISE EXCEPTION 'feature-off mixed expression built over mixed dimensions';
    EXCEPTION WHEN data_exception THEN
        GET STACKED DIAGNOSTICS detail = PG_EXCEPTION_DETAIL;
        IF SQLERRM NOT LIKE '%expected 3 dimensions, not 2%'
           OR detail NOT LIKE 'Index "legacy_expression_mixed_idx" on table "legacy_expression_mixed"%' THEN
            RAISE EXCEPTION 'feature-off mixed expression error differs: % %', SQLERRM, detail;
        END IF;
    END;
    IF to_regclass('legacy_expression_mixed_idx') IS NOT NULL THEN
        RAISE EXCEPTION 'failed mixed expression build left an index';
    END IF;
END $$;
