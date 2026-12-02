# rls_function_snapshot_rc.spec — pg_cuvs_batch_search for a caller a row-level security policy applies to,
# under READ COMMITTED, with a commit that lands in the middle of the call.
#
# Every statement the function runs for PostgreSQL (which of the candidates the caller may see, the
# visible rows of the exact pass) must see the snapshot of the statement that called the function. A
# statement that took a snapshot of its own would see the DELETE that commits while the call runs, and the
# answer would mix two states of the table.
#
# The policy calls a function that waits for an advisory lock on alice's row 20, which is among the 32
# candidates of the first round. s2 holds the lock, so the call stops inside the statement that asks about
# the first round's candidates; s2 deletes row 20 (committed at once) and releases the lock; the call goes
# on, and the statements that follow must still see row 20. alice owns rows 20, 1000..1010 and 2490..2500,
# bob the rest, and the probe is [0,0,0,0]:
#   iso_a   k = 8: the second round (the 2000 nearest candidates) finishes the call
#   iso_c   k = 13: alice has only 12 rows among the 2000 nearest, so the exact pass on the daemon finishes it
#   iso_x   k = 13 with one row inserted after the build, so the daemon's brute-force data is incomplete and
#           the exact pass reads the table through PostgreSQL
# For the snapshot of the call (before the DELETE) the answer holds row 20; a later statement does not.
#
# The callers search in brute-force mode. A full-length CAGRA candidate list is still approximate, so an
# approximate false positive among alice's rows could finish the candidate rounds before the exact pass;
# this spec tests snapshot visibility, not approximate recall.

setup
{
    SET client_min_messages = warning;
    CREATE EXTENSION IF NOT EXISTS vector;
    CREATE EXTENSION IF NOT EXISTS pg_cuvs;
    DROP ROLE IF EXISTS iso_rc_alice;
    RESET client_min_messages;
    CREATE ROLE iso_rc_alice;
    CREATE FUNCTION iso_rc_gate(i int, k bigint) RETURNS boolean LANGUAGE plpgsql AS $$
    BEGIN
        IF i = 20 THEN PERFORM pg_advisory_xact_lock_shared(k); END IF;
        RETURN true;
    END $$;
    CREATE TABLE iso_a (id int, owner_name text, v vector(4));
    INSERT INTO iso_a SELECT g, CASE WHEN g = 20 OR g BETWEEN 1000 AND 1010 OR g >= 2490 THEN 'iso_rc_alice' ELSE 'iso_rc_bob' END,
                              ARRAY[g / 1000.0, 0, 0, 0]::vector
      FROM generate_series(1, 2500) g;
    CREATE TABLE iso_c (LIKE iso_a);
    CREATE TABLE iso_x (LIKE iso_a);
    INSERT INTO iso_c SELECT * FROM iso_a;
    INSERT INTO iso_x SELECT * FROM iso_a;
    CREATE INDEX iso_a_cagra ON iso_a USING cagra (v vector_l2_ops);
    CREATE INDEX iso_c_cagra ON iso_c USING cagra (v vector_l2_ops);
    CREATE INDEX iso_x_cagra ON iso_x USING cagra (v vector_l2_ops);
    INSERT INTO iso_x VALUES (9999, 'iso_rc_bob', ARRAY[9.999, 0, 0, 0]::vector);
    ANALYZE iso_a; ANALYZE iso_c; ANALYZE iso_x;
    GRANT SELECT ON iso_a, iso_c, iso_x TO PUBLIC;
    ALTER TABLE iso_a ENABLE ROW LEVEL SECURITY;
    ALTER TABLE iso_c ENABLE ROW LEVEL SECURITY;
    ALTER TABLE iso_x ENABLE ROW LEVEL SECURITY;
    CREATE POLICY own ON iso_a USING (owner_name = current_user AND iso_rc_gate(id, 4241));
    CREATE POLICY own ON iso_c USING (owner_name = current_user AND iso_rc_gate(id, 4242));
    CREATE POLICY own ON iso_x USING (owner_name = current_user AND iso_rc_gate(id, 4243));
}

teardown
{
    DROP TABLE iso_a, iso_c, iso_x;
    DROP FUNCTION iso_rc_gate(int, bigint);
    DROP ROLE iso_rc_alice;
}

session s1
setup     { SET ROLE iso_rc_alice; SET cuvs.search_mode = 'brute_force'; }
step s1_a { SELECT array_agg(t.id ORDER BY t.id) AS ids FROM pg_cuvs_batch_search('iso_a'::regclass, ARRAY['[0,0,0,0]'::vector], 8) b JOIN iso_a t ON t.ctid = b.ctid; }
step s1_c { SELECT array_agg(t.id ORDER BY t.id) AS ids FROM pg_cuvs_batch_search('iso_c'::regclass, ARRAY['[0,0,0,0]'::vector], 13) b JOIN iso_c t ON t.ctid = b.ctid; }
step s1_x { SELECT array_agg(t.id ORDER BY t.id) AS ids FROM pg_cuvs_batch_search('iso_x'::regclass, ARRAY['[0,0,0,0]'::vector], 13) b JOIN iso_x t ON t.ctid = b.ctid; }

session s2
step s2_lock_a   { SELECT pg_advisory_lock(4241); }
step s2_del_a    { DELETE FROM iso_a WHERE id = 20; }
step s2_unlock_a { SELECT pg_advisory_unlock(4241); }
step s2_lock_c   { SELECT pg_advisory_lock(4242); }
step s2_del_c    { DELETE FROM iso_c WHERE id = 20; }
step s2_unlock_c { SELECT pg_advisory_unlock(4242); }
step s2_lock_x   { SELECT pg_advisory_lock(4243); }
step s2_del_x    { DELETE FROM iso_x WHERE id = 20; }
step s2_unlock_x { SELECT pg_advisory_unlock(4243); }

session s3
setup     { SET ROLE iso_rc_alice; SET cuvs.search_mode = 'brute_force'; }
step s3_a { SELECT array_agg(t.id ORDER BY t.id) AS ids FROM pg_cuvs_batch_search('iso_a'::regclass, ARRAY['[0,0,0,0]'::vector], 8) b JOIN iso_a t ON t.ctid = b.ctid; }
step s3_c { SELECT array_agg(t.id ORDER BY t.id) AS ids FROM pg_cuvs_batch_search('iso_c'::regclass, ARRAY['[0,0,0,0]'::vector], 13) b JOIN iso_c t ON t.ctid = b.ctid; }
step s3_x { SELECT array_agg(t.id ORDER BY t.id) AS ids FROM pg_cuvs_batch_search('iso_x'::regclass, ARRAY['[0,0,0,0]'::vector], 13) b JOIN iso_x t ON t.ctid = b.ctid; }

permutation s2_lock_a s1_a s2_del_a s2_unlock_a s3_a s2_lock_c s1_c s2_del_c s2_unlock_c s3_c s2_lock_x s1_x s2_del_x s2_unlock_x s3_x
