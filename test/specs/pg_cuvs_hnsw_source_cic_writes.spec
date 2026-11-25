# The builder's source expression pauses its first heap lookup after graph
# export. The other sessions use the same expression without the test gate.
# Their writes must finish before the builder is released.

setup
{
    SET cuvs.index_dir = '/tmp/cuvs_indexes';
    CREATE EXTENSION IF NOT EXISTS vector;
    CREATE EXTENSION IF NOT EXISTS pg_cuvs;
    CREATE TABLE cics (id int PRIMARY KEY, v vector(4), payload int)
        WITH (fillfactor=75, autovacuum_enabled=false);
    CREATE FUNCTION cics_gate(x vector) RETURNS vector LANGUAGE plpgsql IMMUTABLE
        AS $$ BEGIN
            IF current_setting('cics.pause', true) = 'on' THEN
                PERFORM pg_advisory_xact_lock_shared(54543);
            END IF;
            RETURN x;
        END $$;
    INSERT INTO cics SELECT g, ARRAY[g, g % 7, g % 11, 1]::vector, 0
        FROM generate_series(1, 2048) g;
    CREATE INDEX cics_src ON cics USING cagra ((cics_gate(v)::vector(4)) vector_l2_ops);
    DELETE FROM cics WHERE id = 7;
}

teardown
{
    DROP TABLE cics;
    DROP FUNCTION cics_gate(vector);
    DROP EXTENSION pg_cuvs;
}

session gate
step gate_hold { SELECT pg_advisory_lock(54543); }
step gate_wait
{
    DO $$ BEGIN
        FOR i IN 1 .. 1200 LOOP
            IF EXISTS (SELECT FROM pg_locks k JOIN pg_stat_activity a USING (pid)
                       WHERE k.locktype = 'advisory' AND NOT k.granted
                         AND a.query ~ '^[[:space:]]*CREATE INDEX CONCURRENTLY cics_dst')
            THEN
                RETURN;
            END IF;
            PERFORM pg_sleep(0.05);
        END LOOP;
        RAISE EXCEPTION 'source build did not enter the reconciliation gate';
    END $$;
}
step gate_release { SELECT pg_advisory_unlock(54543) AS released; }

session build
setup { SET cuvs.index_dir = '/tmp/cuvs_indexes'; SET cics.pause = 'on'; SET client_min_messages = warning; }
step build_cic
{
    CREATE INDEX CONCURRENTLY cics_dst ON cics USING pg_cuvs_hnsw
        ((cics_gate(v)::vector(4)) vector_l2_ops) WITH (source='cics_src');
}

session writes
setup { SET cuvs.index_dir = '/tmp/cuvs_indexes'; SET client_min_messages = warning; }
step write_hot    { UPDATE cics SET payload = 1 WHERE id = 8; }
step write_update { UPDATE cics SET v = '[5000,1,2,1]' WHERE id = 9; }
step write_delete { DELETE FROM cics WHERE id = 10; }
step write_insert { INSERT INTO cics VALUES (2049, '[5001,1,3,1]', 0); }

session readback
setup { SET cuvs.index_dir = '/tmp/cuvs_indexes'; }
step drop_source { DROP INDEX cics_src; }
step check_rows
{
    CREATE TEMP TABLE cics_queries AS
    SELECT v FROM cics WHERE id IN (8, 9, 2049)
    UNION ALL SELECT '[7,0,7,1]'::vector
    UNION ALL SELECT '[10,3,10,1]'::vector;
    SET enable_indexscan = off;
    SET enable_bitmapscan = off;
    CREATE TEMP TABLE cics_exact AS
    SELECT q.v, (SELECT id FROM cics ORDER BY cics_gate(cics.v)::vector(4) <-> q.v LIMIT 1) AS id
    FROM cics_queries q;
    RESET enable_indexscan;
    RESET enable_bitmapscan;
    SET enable_seqscan = off;
    SET hnsw.ef_search = 200;
    SELECT count(*) = 5 AND bool_and(
        COALESCE((SELECT id FROM cics ORDER BY cics_gate(cics.v)::vector(4) <-> exact.v LIMIT 1) = exact.id, false)
    ) AS answers_match FROM cics_exact exact;
    -- The row deleted before the build snapshot loses its heap TID.
    -- A concurrent update and insert add two distinct elements.
    SELECT elements = 2049 AS skipped_pre_deleted_root
    FROM pg_cuvs_hnsw_layer_counts('cics_dst');
    SELECT indisready, indisvalid FROM pg_index WHERE indexrelid = 'cics_dst'::regclass;
}

permutation gate_hold build_cic gate_wait write_hot write_update write_delete write_insert gate_release drop_source check_rows
