# rls_function_lock.spec — pg_cuvs_batch_search and cuvs_filtered_knn decide whether a row-level security
# policy applies to the caller only after they hold the table's lock.
#
# s2 enables row-level security in a transaction that is still open (ALTER TABLE takes an exclusive lock).
# alice calls a function in the meantime. A call that decided first and locked afterwards would see no
# policy, wait for the lock and then return every row, bob's too. A call that locks first waits, sees the
# policy once s2 commits, and returns alice's rows only.
#
# The outer query does not name the table (it would wait for the lock itself): the row ids are read from the
# offsets of the ctids, rows 1..60 being on the first page in id order. alice owns the even ids. The caller
# searches in brute-force mode: this spec tests lock-and-policy visibility, not approximate CAGRA recall.

setup
{
    SET client_min_messages = warning;
    CREATE EXTENSION IF NOT EXISTS vector;
    CREATE EXTENSION IF NOT EXISTS pg_cuvs;
    DROP ROLE IF EXISTS iso_lk_alice;
    RESET client_min_messages;
    CREATE ROLE iso_lk_alice;
    CREATE TABLE iso_l (id int, owner_name text, v vector(4));
    INSERT INTO iso_l SELECT g, CASE WHEN g % 2 = 0 THEN 'iso_lk_alice' ELSE 'iso_lk_bob' END,
                             ARRAY[g / 1000.0, 0, 0, 0]::vector
      FROM generate_series(1, 60) g;
    CREATE INDEX iso_l_cagra ON iso_l USING cagra (v vector_l2_ops);
    ANALYZE iso_l;
    GRANT SELECT ON iso_l TO PUBLIC;
    CREATE POLICY own ON iso_l USING (owner_name = current_user);
}

teardown
{
    DROP TABLE iso_l;
    DROP ROLE iso_lk_alice;
}

session s1
setup     { SET ROLE iso_lk_alice; SET cuvs.search_mode = 'brute_force'; }
step s1_batch { SELECT array_agg(((b.ctid::text)::point)[1]::int ORDER BY ((b.ctid::text)::point)[1]::int) AS ids
                FROM pg_cuvs_batch_search('iso_l'::regclass, ARRAY['[0,0,0,0]'::vector], 8) b; }
step s1_knn   { SELECT array_agg(((b.ctid::text)::point)[1]::int ORDER BY ((b.ctid::text)::point)[1]::int) AS ids
                FROM cuvs_filtered_knn('iso_l_cagra'::regclass, '[0,0,0,0]'::vector, NULL::bigint[], 8) b; }

session s2
step s2_enable { BEGIN; ALTER TABLE iso_l ENABLE ROW LEVEL SECURITY; }
step s2_commit { COMMIT; }
step s2_disable { ALTER TABLE iso_l DISABLE ROW LEVEL SECURITY; }

permutation s2_enable s1_batch s2_commit s2_disable s2_enable s1_knn s2_commit
