# flat_ivfpq_reindex_concurrent.spec — WBS 1.3.23: concurrent reader during
# flat and ivfpq REINDEX + ROLLBACK / COMMIT.
#
# Verifies:
#   - s1 warms GPU search and prepares a generic plan on flat and ivfpq indexes.
#   - s2 runs BEGIN; REINDEX INDEX ...; (holds AccessExclusiveLock while built
#     generation is installed in daemon).
#   - s1 issues a concurrent search (waits on s2's lock).
#   - When s2 executes ROLLBACK, s1 unblocks and answers from the restored GPU
#     generation with zero errors, zero fallbacks, and exact heap match.
#   - When s2 executes COMMIT (including ivfpq after DELETE+VACUUM), s1 unblocks
#     and answers from the new GPU generation with zero fallbacks and no stale
#     tombstone blocking GPU routing.

setup
{
    CREATE EXTENSION IF NOT EXISTS vector;
    CREATE EXTENSION IF NOT EXISTS pg_cuvs;
    SET cuvs.index_dir = '/tmp/cuvs_indexes';
    CREATE TABLE rrc_flat (id int, v vector(4));
    INSERT INTO rrc_flat SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 50) g;
    CREATE INDEX rrc_flat_i ON rrc_flat USING flat (v vector_l2_ops);

    CREATE TABLE rrc_ivfpq (id int, v vector(4));
    INSERT INTO rrc_ivfpq SELECT g, ARRAY[g, 0, 0, 0]::real[]::vector FROM generate_series(1, 100) g;
    CREATE INDEX rrc_ivfpq_i ON rrc_ivfpq USING ivfpq (v vector_l2_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
}

teardown
{
    DROP TABLE rrc_flat, rrc_ivfpq;
}

session s1
setup
{
    SET cuvs.index_dir = '/tmp/cuvs_indexes';
    SET enable_seqscan = off;
    SET cuvs.k = 8;
    SET cuvs.ivfpq_n_probes = 4;
}
step s1_flat_search
{
    SELECT string_agg(id::text, ',' ORDER BY d, id) AS ids
    FROM (SELECT id, v <-> '[1,0,0,0]'::vector AS d FROM rrc_flat ORDER BY v <-> '[1,0,0,0]'::vector LIMIT 5) s;
}
step s1_flat_plan_ok
{
    SELECT
        EXISTS (
            SELECT 1 FROM (SELECT 1) x
            WHERE (SELECT current FROM pg_cuvs_build_identity_status() WHERE index = 'rrc_flat_i'::regclass)
        ) AS current,
        coalesce((SELECT fallback_count FROM pg_stat_gpu_fallback WHERE index_oid = 'rrc_flat_i'::regclass), 0) AS fb_count,
        coalesce((SELECT last_reason FROM pg_stat_gpu_fallback WHERE index_oid = 'rrc_flat_i'::regclass), 'none') AS last_reason;
}
step s1_ivfpq_search
{
    SELECT string_agg(id::text, ',' ORDER BY d, id) AS ids
    FROM (SELECT id, v <-> '[1,0,0,0]'::vector AS d FROM rrc_ivfpq ORDER BY v <-> '[1,0,0,0]'::vector LIMIT 5) s;
}
step s1_ivfpq_plan_ok
{
    SELECT
        EXISTS (
            SELECT 1 FROM (SELECT 1) x
            WHERE (SELECT current FROM pg_cuvs_build_identity_status() WHERE index = 'rrc_ivfpq_i'::regclass)
        ) AS current,
        coalesce((SELECT fallback_count FROM pg_stat_gpu_fallback WHERE index_oid = 'rrc_ivfpq_i'::regclass), 0) AS fb_count,
        coalesce((SELECT last_reason FROM pg_stat_gpu_fallback WHERE index_oid = 'rrc_ivfpq_i'::regclass), 'none') AS last_reason;
}

session s2
setup
{
    SET cuvs.index_dir = '/tmp/cuvs_indexes';
    SET client_min_messages = warning;
}
step s2_flat_begin_reindex { BEGIN; REINDEX INDEX rrc_flat_i; }
step s2_ivfpq_del          { DELETE FROM rrc_ivfpq WHERE id = 1; }
step s2_ivfpq_vac          { VACUUM rrc_ivfpq; }
step s2_ivfpq_begin_reindex { BEGIN; REINDEX INDEX rrc_ivfpq_i; }
step s2_rollback           { ROLLBACK; }
step s2_commit             { COMMIT; }

# 1. flat: concurrent reader blocks during REINDEX, unblocks on ROLLBACK -> GPU restored, 0 fallbacks
permutation s1_flat_search s2_flat_begin_reindex s1_flat_search s2_rollback s1_flat_search s1_flat_plan_ok
# 2. flat: concurrent reader blocks during REINDEX, unblocks on COMMIT -> GPU new gen, 0 fallbacks
permutation s1_flat_search s2_flat_begin_reindex s1_flat_search s2_commit s1_flat_search s1_flat_plan_ok
# 3. ivfpq: concurrent reader blocks during REINDEX, unblocks on ROLLBACK -> GPU restored, 0 fallbacks
permutation s1_ivfpq_search s2_ivfpq_begin_reindex s1_ivfpq_search s2_rollback s1_ivfpq_search s1_ivfpq_plan_ok
# 4. ivfpq: after DELETE+VACUUM (.tombstone), concurrent reader during REINDEX + ROLLBACK -> tombstone preserved, GPU restored
permutation s2_ivfpq_del s2_ivfpq_vac s1_ivfpq_search s2_ivfpq_begin_reindex s1_ivfpq_search s2_rollback s1_ivfpq_search s1_ivfpq_plan_ok
# 5. ivfpq: after DELETE+VACUUM (.tombstone), concurrent reader during REINDEX + COMMIT -> tombstone removed, GPU new gen
permutation s2_ivfpq_del s2_ivfpq_vac s1_ivfpq_search s2_ivfpq_begin_reindex s1_ivfpq_search s2_commit s1_ivfpq_search s1_ivfpq_plan_ok
