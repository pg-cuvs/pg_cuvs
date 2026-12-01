# drop_concurrently_dead_index.spec — a cagra index that DROP INDEX CONCURRENTLY has stopped maintaining is not read
#
# DROP INDEX CONCURRENTLY (PostgreSQL 16, index_drop with concurrent = true) waits twice for the table's lockers. After the first
# wait it clears indisready and indislive and commits; from then on INSERT, UPDATE and VACUUM skip the index, so the daemon's entry
# misses every later write. The daemon is told to drop the entry only when the index leaves the catalog, so the entry and its files
# are still there during the second wait, and after a DIC that failed past its first or second commit. Functions that take an index
# OID and read that entry (cuvs_filtered_knn, pg_cuvs_build_hnsw, and CREATE INDEX ... USING pg_cuvs_hnsw WITH (source = ...))
# must refuse such an index instead of answering from it.
#
# s1 and s4 hold a lock on the table in open transactions; s2 runs DROP INDEX CONCURRENTLY, which waits for s1 (first wait), then,
# after s1 commits, for s4 (second wait, indislive is false); s3 looks at the daemon's entry, the index's files and indislive, and
# calls the readers. The files are legacy <db>_<oid>.* files or a page-format index's <db>_<oid> directory. s3_cancel waits
# until s2 has left its lock wait, so s2's completion is reported right after it. Permutations:
#   dead_wait     the second wait: the entry and files are still there; a row inserted now is not in the index, and
#                 cuvs_filtered_knn refuses; after s4 commits, the entry and files are gone.
#   dead_cancel   DIC canceled in the second wait: the entry and files stay (also after s2 commits another transaction), the
#                 readers refuse, and a DROP INDEX removes the entry and files.
#   first_cancel  DIC canceled in the first wait: the index is still maintained (invalid); the entry and files stay, also after s2
#                 commits another transaction, and a DROP INDEX removes them.

setup
{
    CREATE EXTENSION IF NOT EXISTS vector;
    CREATE EXTENSION IF NOT EXISTS pg_cuvs;
    SET cuvs.index_dir = '/tmp/cuvs_indexes';
    DO $$ BEGIN PERFORM pg_cuvs_set_vram_budget(0); END $$;
    CREATE TABLE dic_d (id int, v vector(4));
    INSERT INTO dic_d SELECT g, ARRAY[g % 17 + 10, g % 13 + 10, g % 11 + 10, g % 7 + 10]::real[]::vector FROM generate_series(1, 30) g;
    CREATE INDEX dic_d_i ON dic_d USING cagra (v vector_l2_ops);
    CREATE TABLE dic_d_oid AS SELECT oid FROM pg_class WHERE relname = 'dic_d_i';
    CREATE TABLE dic_d_pid (pid int);
}

teardown
{
    DROP TABLE dic_d, dic_d_oid, dic_d_pid;
}

session s1
step s1_lock   { BEGIN; SELECT count(*) AS rows FROM dic_d; }
step s1_commit { COMMIT; }

session s4
step s4_lock   { BEGIN; SELECT count(*) AS rows FROM dic_d; }
step s4_commit { COMMIT; }

session s2
setup          { SET cuvs.index_dir = '/tmp/cuvs_indexes'; INSERT INTO dic_d_pid SELECT pg_backend_pid(); }
step s2_dic    { DROP INDEX CONCURRENTLY dic_d_i; }
step s2_other  { SELECT 1 AS other; }
step s2_drop   { DROP INDEX dic_d_i; }

session s3
setup          { SET cuvs.index_dir = '/tmp/cuvs_indexes'; }
step s3_look   { SELECT (SELECT count(*) FROM pg_cuvs_index_status() WHERE index_oid = o.oid) AS status_rows, (SELECT count(*) FROM pg_ls_dir(current_setting('cuvs.index_dir')) f WHERE starts_with(f, format('%s_%s.', (SELECT oid FROM pg_database WHERE datname = current_database()), o.oid)) OR f = format('%s_%s', (SELECT oid FROM pg_database WHERE datname = current_database()), o.oid)) > 0 AS has_files, (SELECT indislive FROM pg_index WHERE indexrelid = o.oid) AS live FROM dic_d_oid o; }
step s3_insert { INSERT INTO dic_d VALUES (999, '[0,0,0,0]'); }
step s3_knn    { SELECT count(*) AS knn_rows FROM cuvs_filtered_knn('dic_d_i'::regclass, '[0,0,0,0]'::vector, NULL::bigint[], 1); }
step s3_source { CREATE INDEX dic_d_h ON dic_d USING pg_cuvs_hnsw (v vector_l2_ops) WITH (source = 'dic_d_i'); }
step s3_build  { SELECT pg_cuvs_build_hnsw('dic_d_i'::regclass) IS NOT NULL AS built; }
step s3_cancel { SELECT pg_cancel_backend(pid) AS canceled FROM dic_d_pid; DO $$ BEGIN WHILE EXISTS (SELECT 1 FROM pg_stat_activity a JOIN dic_d_pid p ON a.pid = p.pid WHERE a.wait_event_type = 'Lock') LOOP PERFORM pg_sleep(0.01); END LOOP; END $$; }

permutation s1_lock s2_dic s4_lock s1_commit s3_look s3_insert s3_knn s4_commit s3_look
permutation s1_lock s2_dic s4_lock s1_commit s3_cancel s3_look s2_other s3_look s3_knn s3_source s3_build s4_commit s2_drop s3_look
permutation s1_lock s2_dic s3_cancel s3_look s2_other s3_look s1_commit s2_drop s3_look
