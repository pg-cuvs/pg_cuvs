-- The shard admission check of admission_reject.sql: a CAGRA build split by
-- cuvs.shard_count = 2 is refused per shard (reason SHARD, shard 0). A page-format
-- build (CUVS_PAGE_FORMAT=1, which defines cuvs.page_resident_search) is not sharded
-- and refuses the build before admission; admission_reject_sharded_1.out holds that
-- output.
\set ON_ERROR_STOP on
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;
SET cuvs.index_dir = '/tmp/cuvs_indexes';
SET max_parallel_maintenance_workers = 0;
SELECT current_setting('cuvs.page_resident_search', true) IS NOT NULL AS page_build \gset

CREATE FUNCTION pg_temp.ar_expect(cmd text, reason text, state text,
    requester text, need_mib bigint, limit_mib bigint, shard integer DEFAULT NULL)
RETURNS TABLE(err_message text, err_detail text, err_hint text, contract_ok boolean)
LANGUAGE plpgsql AS $$
DECLARE
    actual_state text;
    actual_detail text;
    r jsonb;
BEGIN
    BEGIN
        EXECUTE cmd;
        RAISE EXCEPTION 'expected admission refusal, command succeeded';
    EXCEPTION WHEN OTHERS THEN
        GET STACKED DIAGNOSTICS actual_state = RETURNED_SQLSTATE,
            err_message = MESSAGE_TEXT, actual_detail = PG_EXCEPTION_DETAIL,
            err_hint = PG_EXCEPTION_HINT;
        r := pg_cuvs_last_rejection();
        contract_ok := actual_state = state AND r->>'reason' = reason
            AND r->>'sqlstate' = state AND r->>'requester' = requester
            AND (r->'fields'->>'need_mib')::bigint = need_mib
            AND (r->'fields'->>'quota_mib')::bigint = limit_mib
            AND (r->>'shard')::integer IS NOT DISTINCT FROM shard
            AND position(format('needs %s MiB', need_mib) IN actual_detail) > 0;
        RAISE LOG 'I3_ERROR_SNAPSHOT state=% message=% detail=% hint=%',
            actual_state, err_message, actual_detail, err_hint;
        err_detail := regexp_replace(actual_detail, '[0-9]+', '<n>', 'g');
        RETURN NEXT;
    END;
END
$$;

CREATE FUNCTION pg_temp.ar_page_refusal(cmd text) RETURNS text
LANGUAGE plpgsql AS $$
BEGIN
    EXECUTE cmd;
    RETURN 'built';
EXCEPTION WHEN feature_not_supported THEN
    RETURN SQLERRM;
END
$$;

SELECT (current_setting('cuvs.rmm_pool_status')::jsonb->>'scratch_permille')::bigint AS rho \gset
SELECT coalesce(min(nullif(budget_bytes, 0)), 0) AS ar_saved_budget FROM pg_cuvs_memory_status() \gset

CREATE TABLE ar_shard (id int, embedding vector(8)) WITH (autovacuum_enabled=false);
INSERT INTO ar_shard
SELECT g, format('[%s,%s,0,0,0,0,1,0]', g, g % 11)::vector FROM generate_series(1, 4000) g;
SET cuvs.shard_count = 2;
\if :page_build
SELECT pg_temp.ar_page_refusal(
    'CREATE INDEX ar_sharded ON ar_shard USING cagra (embedding vector_l2_ops)');
\else
SELECT pg_cuvs_set_vram_budget(288000);
SELECT * FROM pg_temp.ar_expect(
    'CREATE INDEX ar_sharded ON ar_shard USING cagra (embedding vector_l2_ops)',
    'AR0','54000','SHARD',(576000::bigint+(576000::bigint*:rho+999)/1000)/1048576,0,0);
\endif
RESET cuvs.shard_count;

DROP TABLE ar_shard;
SELECT pg_cuvs_set_vram_budget(:ar_saved_budget) AS ar_budget_reset \gset
SELECT coalesce(bool_and(budget_bytes = :ar_saved_budget), false) AS ar_budget_restored FROM pg_cuvs_memory_status() \gset
\echo budget_restored :ar_budget_restored
