# ivfflat_export_mvcc.spec — Axis 4 (pgvector write visibility + MVCC isolation)
#
# Verifies that a pgvector ivfflat index built by pg_cuvs_build_ivfflat
# respects PostgreSQL MVCC visibility for concurrent pgvector INSERTs:
#   - An uncommitted INSERT in s1 must NOT appear in s2's ivfflat index scan.
#   - After ROLLBACK in s1, s2 still must NOT see the row.
#   - After COMMIT in s1, s2 immediately sees the row as Top-1.

setup
{
    CREATE EXTENSION IF NOT EXISTS vector;
    CREATE EXTENSION IF NOT EXISTS pg_cuvs;
    CREATE TABLE ivf_mvcc (id int primary key, v vector(4));
    INSERT INTO ivf_mvcc
    SELECT g,
           ARRAY[
               ((g * 31) % 97)::real / 100.0 + 1.0,
               ((g * 47) % 89)::real / 100.0 + 1.0,
               ((g * 61) % 83)::real / 100.0 + 1.0,
               ((g * 73) % 79)::real / 100.0 + 1.0
           ]::vector(4)
    FROM generate_series(1, 40) g;
    DO $$ BEGIN PERFORM pg_cuvs_build_ivfflat('ivf_mvcc'::regclass, 'v', 'ivf_mvcc_idx', 4, 'vector_l2_ops'); END $$;
}

teardown
{
    DROP TABLE ivf_mvcc;
}

session s1
step s1_begin    { BEGIN; }
step s1_insert   { INSERT INTO ivf_mvcc VALUES (999, '[0,0,0,0]'); }
step s1_rollback { ROLLBACK; }
step s1_commit   { COMMIT; }

session s2
setup            { SET enable_seqscan = off; SET ivfflat.probes = 4; }
step s2_check    {
    SELECT count(*) AS sees_999
    FROM (
        SELECT id FROM ivf_mvcc ORDER BY v <-> '[0,0,0,0]'::vector(4) LIMIT 3
    ) sub
    WHERE id = 999;
}
step s2_top1     {
    SELECT id AS top1_id
    FROM ivf_mvcc
    ORDER BY v <-> '[0,0,0,0]'::vector(4)
    LIMIT 1;
}

permutation s1_begin s1_insert s2_check s1_rollback s2_check
permutation s1_begin s1_insert s2_check s1_commit s2_top1
