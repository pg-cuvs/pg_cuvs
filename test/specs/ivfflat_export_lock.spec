# ivfflat_export_lock.spec — Transaction-end ShareLock retention during pg_cuvs_build_ivfflat
#
# Verifies that pg_cuvs_build_ivfflat holds ShareLock on the heap until
# transaction commit (matching PostgreSQL DefineIndex):
#   - s1 builds the ivfflat index inside an open transaction (not yet committed).
#   - s2 attempts an INSERT while s1's transaction is still open; s2 MUST block
#     until s1 commits.
#   - Once s1 commits, s2's INSERT completes and updates the newly visible
#     ivfflat index, so s2 immediately finds the inserted row via Index Scan
#     (zero silent missing rows).

setup
{
    CREATE EXTENSION IF NOT EXISTS vector;
    CREATE EXTENSION IF NOT EXISTS pg_cuvs;
    CREATE TABLE ivf_lock (id int primary key, v vector(4));
    INSERT INTO ivf_lock
    SELECT g,
           ARRAY[
               ((g * 31) % 97)::real / 100.0 + 1.0,
               ((g * 47) % 89)::real / 100.0 + 1.0,
               ((g * 61) % 83)::real / 100.0 + 1.0,
               ((g * 73) % 79)::real / 100.0 + 1.0
           ]::vector(4)
    FROM generate_series(1, 40) g;
}

teardown
{
    DROP TABLE ivf_lock;
}

session s1
step s1_begin  { BEGIN; }
step s1_build  { DO $$ BEGIN PERFORM pg_cuvs_build_ivfflat('ivf_lock'::regclass, 'v', 'ivf_lock_idx', 4, 'vector_l2_ops'); END $$; }
step s1_commit { COMMIT; }

session s2
setup          { SET enable_seqscan = off; SET ivfflat.probes = 4; }
step s2_insert { INSERT INTO ivf_lock VALUES (999, '[0,0,0,0]'); }
step s2_top1   {
    SELECT id AS top1_id
    FROM ivf_lock
    ORDER BY v <-> '[0,0,0,0]'::vector(4)
    LIMIT 1;
}

permutation s1_begin s1_build s2_insert s1_commit s2_top1
