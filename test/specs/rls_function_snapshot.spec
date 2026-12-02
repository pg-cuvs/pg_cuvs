# rls_function_snapshot.spec — pg_cuvs_batch_search for a caller a row-level security policy applies to,
# with a concurrent DELETE and VACUUM (pg_regress is single-session and cannot express this).
#
# The function asks PostgreSQL which of the GPU's candidates the caller may see, under the snapshot of the
# calling statement. Property under test:
#   * a REPEATABLE READ snapshot taken before a DELETE commits keeps the deleted rows (they are still
#     visible to it, and VACUUM cannot remove them): the answer after the DELETE and the VACUUM is the
#     answer before;
#   * a new snapshot after the DELETE does not get them, and the k rows are made up from further candidates.
#
# alice owns the even ids. The 4 nearest alice rows to the probe are 30, 32, 28, 34; after 28 and 30 are
# deleted they are 32, 34, 26, 36. The probe is not midway between two rows (0.03 is, between 24 and 36): a
# GPU computes the distance in single precision, and a tie in exact arithmetic is decided by its rounding. The
# callers search in brute-force mode: this spec tests snapshot visibility, not approximate CAGRA recall.

setup
{
    SET client_min_messages = warning;
    CREATE EXTENSION IF NOT EXISTS vector;
    CREATE EXTENSION IF NOT EXISTS pg_cuvs;
    DROP ROLE IF EXISTS iso_rls_alice;
    RESET client_min_messages;
    CREATE ROLE iso_rls_alice;
    CREATE TABLE iso_r (id bigint, owner_name text, v vector(4));
    INSERT INTO iso_r SELECT g, CASE WHEN g % 2 = 0 THEN 'iso_rls_alice' ELSE 'iso_rls_bob' END,
                              ('[' || (g / 1000.0) || ',0,0,0]')::vector
      FROM generate_series(1, 60) g;
    CREATE INDEX iso_r_cagra ON iso_r USING cagra (v vector_l2_ops);
    ANALYZE iso_r;
    GRANT SELECT ON iso_r TO PUBLIC;
    ALTER TABLE iso_r ENABLE ROW LEVEL SECURITY;
    CREATE POLICY own ON iso_r USING (owner_name = current_user);
}

teardown
{
    DROP TABLE iso_r;
    DROP ROLE iso_rls_alice;
}

session s1
setup     { BEGIN ISOLATION LEVEL REPEATABLE READ; SET LOCAL ROLE iso_rls_alice; SET LOCAL cuvs.search_mode = 'brute_force'; }
step s1_snap  { SELECT t.id FROM pg_cuvs_batch_search('iso_r'::regclass, ARRAY['[0.0301,0,0,0]'::vector], 4) b
                JOIN iso_r t ON t.ctid = b.ctid ORDER BY t.id; }
step s1_again { SELECT t.id FROM pg_cuvs_batch_search('iso_r'::regclass, ARRAY['[0.0301,0,0,0]'::vector], 4) b
                JOIN iso_r t ON t.ctid = b.ctid ORDER BY t.id; }
step s1_commit { COMMIT; }

session s2
step s2_del { DELETE FROM iso_r WHERE id IN (28, 30); }
step s2_vac { VACUUM iso_r; }

session s3
setup     { SET ROLE iso_rls_alice; SET cuvs.search_mode = 'brute_force'; }
step s3_read { SELECT t.id FROM pg_cuvs_batch_search('iso_r'::regclass, ARRAY['[0.0301,0,0,0]'::vector], 4) b
               JOIN iso_r t ON t.ctid = b.ctid ORDER BY t.id; }

permutation s1_snap s2_del s2_vac s1_again s1_commit s3_read
