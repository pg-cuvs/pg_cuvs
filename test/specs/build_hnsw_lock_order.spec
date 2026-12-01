# build_hnsw_lock_order.spec — pg_cuvs_build_hnsw waits for a conflicting lock on its table without holding a weaker one
#
# pg_cuvs_build_hnsw converts a cagra index into a pg_cuvs_hnsw index on the same table and needs a ShareLock on that table. It checks
# the source index under a lock on the table that it keeps to the end of the transaction. If that first lock were weaker than
# ShareLock (AccessShareLock), the later ShareLock request would wait while holding it:
#   dic    s1 holds a lock on the table; s2 runs DROP INDEX CONCURRENTLY on another index of the table (it holds a session
#          ShareUpdateExclusiveLock and waits for s1); s3 calls pg_cuvs_build_hnsw and waits for s2's lock. When s1 commits, s2's
#          next wait for the table's lockers would include s3, which waits for s2: a deadlock.
#   alter  s1 inserts into the table in an open transaction; s3 calls pg_cuvs_build_hnsw and waits for s1's RowExclusiveLock;
#          s1 then runs ALTER TABLE in the same transaction, which would need s3's AccessShareLock to go: a deadlock.
# Without the weaker lock held, both orders only wait: s2 finishes, then s3 converts; s1's ALTER goes ahead, then s3 converts.
# On a page-format build s1's committed row is still pending in blo_src when s3 checks it, so alter's conversion is refused
# with "has pending inserts" (build_hnsw_lock_order_1.out). The order still completes without a deadlock.

setup
{
    CREATE EXTENSION IF NOT EXISTS vector;
    CREATE EXTENSION IF NOT EXISTS pg_cuvs;
    SET cuvs.index_dir = '/tmp/cuvs_indexes';
    DO $$ BEGIN PERFORM pg_cuvs_set_vram_budget(0); END $$;
    CREATE TABLE blo (id int, v vector(4));
    INSERT INTO blo SELECT g, ARRAY[g % 17 + 10, g % 13 + 10, g % 11 + 10, g % 7 + 10]::real[]::vector FROM generate_series(1, 30) g;
    CREATE INDEX blo_src ON blo USING cagra (v vector_l2_ops);
    CREATE INDEX blo_other ON blo USING cagra (v vector_l2_ops);
}

teardown
{
    DROP TABLE blo;
}

session s1
setup          { SET cuvs.index_dir = '/tmp/cuvs_indexes'; SET deadlock_timeout = '100ms'; }
step s1_read   { BEGIN; SELECT count(*) AS rows FROM blo; }
step s1_insert { BEGIN; INSERT INTO blo VALUES (999, '[0,0,0,0]'); }
step s1_alter  { ALTER TABLE blo ADD COLUMN note text; }
step s1_commit { COMMIT; }

session s2
setup          { SET cuvs.index_dir = '/tmp/cuvs_indexes'; SET deadlock_timeout = '100ms'; }
step s2_dic    { DROP INDEX CONCURRENTLY blo_other; }

session s3
setup          { SET cuvs.index_dir = '/tmp/cuvs_indexes'; SET deadlock_timeout = '100ms'; SET client_min_messages = warning; }
step s3_build  { SELECT pg_cuvs_build_hnsw('blo_src'::regclass) IS NOT NULL AS built; }
step s3_look   { SELECT count(*) AS hnsw_indexes FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid JOIN pg_am a ON a.oid = c.relam WHERE i.indrelid = 'blo'::regclass AND a.amname = 'hnsw'; }

permutation s1_read s2_dic s3_build s1_commit s3_look
permutation s1_insert s3_build s1_alter s1_commit s3_look
