#!/usr/bin/env python3
"""Check native executor short fill with legacy CAGRA and real PostgreSQL roles."""
import json
from pathlib import Path
import sys
import tempfile

source, bindir, binary, logs = map(Path, sys.argv[1:])
sys.path.insert(0, str(source / "test/page_format"))
from resident_overlay import session
from run import Cluster


def planner(db, mode):
    if mode == "native":
        db.sql("SET LOCAL enable_cuvs=on; SET LOCAL enable_indexscan=off; "
               "SET LOCAL enable_indexonlyscan=off; SET LOCAL enable_bitmapscan=off; "
               "SET LOCAL enable_seqscan=on; SET LOCAL cuvs.search_more=off")
    else:
        db.sql(f"SET LOCAL enable_cuvs={'off' if mode == 'disabled' else 'on'}; "
               "SET LOCAL enable_indexscan=on; SET LOCAL enable_seqscan=off; "
               "SET LOCAL enable_indexonlyscan=on; SET LOCAL enable_bitmapscan=on; "
               f"SET LOCAL cuvs.search_more={'on' if mode == 'search_more' else 'off'}")
        db.sql("SET LOCAL cuvs.k=2; SET LOCAL cuvs.cagra_batch_wait_us=0; "
               "SET LOCAL cuvs.shard_overfetch=0; SET LOCAL cuvs.cpu_hnsw_fallback=off; "
               "SET LOCAL cuvs.search_mode=cagra; SET LOCAL cuvs.debug=on")


def probe(db, table, query, identity, mode, stage, expected):
    planner(db, mode)
    assert db.sql("SELECT current_user,pg_current_snapshot()") == identity
    plan = db.sql("EXPLAIN (COSTS OFF) " + query)
    if mode in ("legacy", "search_more"):
        assert f"Index Scan using {table}_idx on" in plan, plan
        assert "CuvsShortFill" in plan and "CuvsSearchMore" not in plan, plan
    else:
        assert "Seq Scan" in plan and "Sort" in plan and "Index Scan" not in plan, plan
    offset = db.error_log.stat().st_size
    result = db.sql(query).splitlines()
    if mode in ("legacy", "search_more"):
        runtime = db.sql("EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF) " + query)
        source = "native exact" if stage in ("underfill", "owner_policy_through_view") else "index scan"
        assert f"Result Source: {source}" in runtime, runtime
        notices = [line for line in db.error_log.read_text()[offset:].splitlines()
                   if "pg_cuvs: cagra scan oid=" in line]
        marker = "heap_exact" if source == "native exact" else "daemon_candidates"
        assert len(notices) == 2 and all(line.endswith("source=" + marker) for line in notices), notices
    assert db.sql("SELECT current_user,pg_current_snapshot()") == identity
    print(json.dumps(dict(case=table, mode=mode, stage=stage, role_snapshot=identity,
                          ids_distances=result, plan=plan)), flush=True)
    assert result == expected


def require_42501(db, command):
    db.sql(f"DO $$ BEGIN {command}; "
           "RAISE EXCEPTION 'unexpected access'; "
           "EXCEPTION WHEN insufficient_privilege THEN NULL; END $$")


def run(pg):
    expr = "(v + '[0,0,0,0]'::vector)::vector(4)"
    q = "'[0,0,0,0]'::vector"
    cases = [
        ("user_partial", "v", "spike_included(active)"),
        ("invoker_expr", expr, "true"),
        ("policy_table", "v", "true"),
    ]
    desired = ["1|3", "2|4"]
    with session(pg, "writer") as writer, session(pg, "invoker") as invoker:
        writer.sql("""
            CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;
            CREATE ROLE spike_invoker;
            CREATE ROLE spike_view_owner;
            CREATE FUNCTION spike_included(bool) RETURNS bool
            LANGUAGE plpgsql IMMUTABLE STRICT AS $$BEGIN RETURN $1; END$$;
            CREATE FUNCTION spike_guard(i int, d float8) RETURNS float8
            LANGUAGE plpgsql STRICT AS $$
            BEGIN
                IF i < 0 THEN RAISE EXCEPTION 'policy-hidden row reached ORDER BY'; END IF;
                RETURN d;
            END $$;
        """)
        for table, key, pred in cases:
            writer.sql(f"CREATE TABLE {table}(id int, v vector(4), active bool, secret text); "
                       f"INSERT INTO {table} "
                       "SELECT g, ARRAY[g+2,0,0,0]::vector(4), true, 'private' "
                       "FROM generate_series(1,64) g; "
                       f"CREATE INDEX {table}_idx ON {table} USING cagra (({key}) vector_l2_ops) "
                       f"WHERE {pred}; ANALYZE {table}; "
                       f"GRANT SELECT(id,v,active) ON {table} TO spike_invoker")
            assert writer.sql(f"SELECT pg_relation_size('{table}_idx')") == "0"
        writer.sql("""
            INSERT INTO user_partial VALUES (-1,'[0,0,0,0]',false,'excluded by predicate');
            INSERT INTO policy_table VALUES (-2,'[90,0,0,0]',false,'hidden by RLS');
            ALTER TABLE policy_table ENABLE ROW LEVEL SECURITY;
            CREATE POLICY ordinary ON policy_table TO spike_invoker USING (active);
            CREATE POLICY through_view ON policy_table TO spike_view_owner USING (id = 2 OR id = 3);
            GRANT SELECT(id,v) ON policy_table TO spike_view_owner;
            CREATE VIEW spike_definer_view AS SELECT id,v FROM policy_table;
            ALTER VIEW spike_definer_view OWNER TO spike_view_owner;
            GRANT SELECT ON spike_definer_view TO spike_invoker;
        """)
        for table, key, pred in cases:
            invoker.sql("BEGIN ISOLATION LEVEL REPEATABLE READ; SET LOCAL ROLE spike_invoker")
            identity = invoker.sql("SELECT current_user,pg_current_snapshot()")
            query = f"SELECT id, {key} <-> {q} AS d FROM {table} WHERE {pred} ORDER BY {key} <-> {q} LIMIT 2"
            probe(invoker, table, query, identity, "legacy", "healthy", desired)
            probe(invoker, table, query, identity, "disabled", "healthy", desired)
            writer.sql(f"BEGIN; INSERT INTO {table} VALUES (99,'[1,0,0,0]',true,'pending')")
            probe(invoker, table, query, identity, "legacy", "underfill", desired)
            probe(invoker, table, query, identity, "search_more", "underfill", desired)
            probe(invoker, table, query, identity, "native", "underfill", desired)
            probe(invoker, table, query, identity, "disabled", "underfill", desired)
            require_42501(invoker, f"PERFORM secret FROM {table}")
            require_42501(invoker, f"PERFORM ctid FROM {table}")
            if table == "policy_table":
                guard_query = (f"SELECT id, spike_guard(id, v <-> {q}) AS d FROM policy_table "
                               "ORDER BY d LIMIT 2")
                probe(invoker, table, guard_query, identity, "native", "with_non_leakproof_order", desired)
                view_query = f"SELECT id, v <-> {q} AS d FROM spike_definer_view ORDER BY v <-> {q} LIMIT 2"
                probe(invoker, table, view_query, identity, "legacy", "owner_policy_through_view",
                      ["2|4", "3|5"])
                probe(invoker, table, view_query, identity, "disabled", "owner_policy_through_view",
                      ["2|4", "3|5"])
                invoker.sql("SET LOCAL row_security=off")
                require_42501(invoker, "PERFORM id FROM policy_table")
                invoker.sql("SET LOCAL row_security=on")
            writer.sql("COMMIT")
            probe(invoker, table, query, identity, "disabled", "held_after_commit", desired)
            invoker.sql("COMMIT")

        # Validate that relaunching the same prepared SQL requires a newly planned path.
        table = "invoker_expr"
        invoker.sql("BEGIN ISOLATION LEVEL REPEATABLE READ; SET LOCAL ROLE spike_invoker; "
                    "SET LOCAL plan_cache_mode=force_generic_plan")
        identity = invoker.sql("SELECT current_user,pg_current_snapshot()")
        planner(invoker, "legacy")
        invoker.sql(f"PREPARE spike_prepared(vector) AS SELECT id,{expr} <-> $1 FROM {table} "
                    f"ORDER BY {expr} <-> $1 LIMIT 2")
        execution = f"EXECUTE spike_prepared({q})"
        initial = invoker.sql("EXPLAIN (COSTS OFF) " + execution)
        assert "CuvsShortFill" in initial, initial
        assert invoker.sql(execution).splitlines() == ["99|1", "1|3"]
        writer.sql(f"BEGIN; INSERT INTO {table} VALUES (100,'[0,0,0,0]',true,'pending')")
        probe(invoker, table, execution, identity, "legacy", "underfill", ["99|1", "1|3"])
        writer.sql("ROLLBACK")
        volatile = f"SELECT id, random() FROM {table} ORDER BY {expr} <-> {q} LIMIT 2"
        assert "CuvsShortFill" not in invoker.sql("EXPLAIN (COSTS OFF) " + volatile)
        planner(invoker, "disabled")
        cached = invoker.sql("EXPLAIN (COSTS OFF) " + execution)
        cached_result = invoker.sql(execution).splitlines()
        print(json.dumps(dict(case="cached", role_snapshot=identity, plan=cached, ids_distances=cached_result)))
        assert cached_result == ["99|1", "1|3"], cached_result
        assert "Result Source: native exact" in invoker.sql(
            "EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF) " + execution)
        invoker.sql("DISCARD PLANS")
        probe(invoker, table, execution, identity, "disabled", "after_discard_plans",
              ["99|1", "1|3"])
        invoker.sql("DEALLOCATE spike_prepared; COMMIT")


def generic_case(db, vector, count, source, expected):
    execute = f"({vector},{count})"
    identity = db.sql("SELECT current_user,pg_current_snapshot()")
    offset = db.error_log.stat().st_size
    actual = db.sql("EXECUTE tenant_ann" + execute).splitlines()
    notices = [line for line in db.error_log.read_text()[offset:].splitlines()
               if "pg_cuvs: cagra scan oid=" in line]
    oracle_plan = db.sql("EXPLAIN (COSTS OFF) EXECUTE tenant_exact" + execute)
    assert "Seq Scan" in oracle_plan and "Index Scan" not in oracle_plan, oracle_plan
    assert db.sql("EXECUTE tenant_exact" + execute).splitlines() == actual == expected
    assert db.sql("SELECT current_user,pg_current_snapshot()") == identity
    if source is None:
        assert not notices, notices
    else:
        assert len(notices) == 1 and notices[0].endswith("source=" + source), notices
    print(json.dumps(dict(case="generic_limit", role_snapshot=identity, limit=count,
                          result=actual, source=source)), flush=True)


def generic_tenants(pg):
    with session(pg, "tenant-writer") as writer, session(pg, "tenant-a") as first, \
         session(pg, "tenant-b") as second:
        writer.sql("""
            CREATE ROLE limit_alice;
            CREATE ROLE limit_bob;
            CREATE TABLE tenant_vectors (id int, owner name, v vector(4));
            INSERT INTO tenant_vectors VALUES
              (1,'limit_alice','[1,0,0,0]'), (2,'limit_alice','[2,0,0,0]'),
              (3,'limit_alice','[3,0,0,0]'), (4,'limit_alice','[4,0,0,0]'),
              (11,'limit_bob','[101,0,0,0]'), (12,'limit_bob','[102,0,0,0]'),
              (13,'limit_bob','[103,0,0,0]'), (14,'limit_bob','[104,0,0,0]');
            CREATE INDEX tenant_vectors_idx ON tenant_vectors USING cagra (v vector_l2_ops);
            ANALYZE tenant_vectors;
            ALTER TABLE tenant_vectors ENABLE ROW LEVEL SECURITY;
            CREATE POLICY own_rows ON tenant_vectors USING (owner = current_user);
            GRANT SELECT(id,v) ON tenant_vectors TO limit_alice, limit_bob;
        """)
        fixtures = [(first, "limit_alice", "'[0,0,0,0]'::vector", ["1|1", "2|2", "3|3", "4|4"]),
                    (second, "limit_bob", "'[100,0,0,0]'::vector", ["11|1", "12|2", "13|3", "14|4"])]
        sql = "SELECT id,v <-> $1 AS d FROM tenant_vectors ORDER BY v <-> $1 LIMIT $2"
        for db, role, vector, rows in fixtures:
            db.sql(f"BEGIN ISOLATION LEVEL REPEATABLE READ; SET LOCAL ROLE {role}; "
                   "SET LOCAL plan_cache_mode=force_generic_plan")
            planner(db, "disabled")
            db.sql(f"PREPARE tenant_exact(vector,bigint) AS {sql}")
            assert "Seq Scan" in db.sql(f"EXPLAIN (COSTS OFF) EXECUTE tenant_exact({vector},2)")
            planner(db, "legacy")
            db.sql(f"PREPARE tenant_ann(vector,bigint) AS {sql}")
            assert "CuvsShortFill" in db.sql(f"EXPLAIN (COSTS OFF) EXECUTE tenant_ann({vector},2)")
            generic_case(db, vector, "2", "daemon_candidates", rows[:2])

        writer.sql("BEGIN; INSERT INTO tenant_vectors VALUES "
                   "(99,'limit_alice','[0,0,0,0]'), (199,'limit_bob','[100,0,0,0]')")
        for db, role, vector, rows in fixtures:
            for argtype in ("integer", "smallint"):
                db.sql(f"PREPARE narrow_limit(vector,{argtype}) AS {sql}")
                narrow = f"EXECUTE narrow_limit({vector},2)"
                assert db.sql(narrow).splitlines() == rows[:2]
                plan = db.sql("EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF) " + narrow)
                assert "CuvsShortFill" in plan and "Result Source: native exact" in plan, plan
                db.sql("DEALLOCATE narrow_limit")
            for count, source, expected in (
                ("2", "heap_exact", rows[:2]), ("1", "daemon_candidates", rows[:1]),
                ("0", None, []), ("NULL", "heap_exact", rows),
                ("3", "heap_exact", rows[:3]), ("9223372036854775807", "heap_exact", rows),
                ("2", "heap_exact", rows[:2]),
            ):
                generic_case(db, vector, count, source, expected)
            offset = db.error_log.stat().st_size
            for statement in ("tenant_ann", "tenant_exact"):
                db.sql(f"""DO $$ BEGIN
                    EXECUTE 'EXECUTE {statement}({vector.replace("'", "''")},-1)';
                    RAISE EXCEPTION 'negative LIMIT succeeded';
                    EXCEPTION WHEN SQLSTATE '2201W' THEN NULL; END $$""")
            assert "pg_cuvs: cagra scan oid=" not in db.error_log.read_text()[offset:]
            print(json.dumps(dict(case="negative_limit", role=role, sqlstate="2201W")), flush=True)

        writer.sql("COMMIT")
        for db, role, vector, rows in fixtures:
            generic_case(db, vector, "2", "heap_exact", rows[:2])
            db.sql("COMMIT")
            db.sql(f"BEGIN ISOLATION LEVEL REPEATABLE READ; SET LOCAL ROLE {role}; "
                   "SET LOCAL plan_cache_mode=force_generic_plan")
            planner(db, "disabled")
            db.sql(f"DEALLOCATE tenant_exact; PREPARE tenant_exact(vector,bigint) AS {sql}")
            assert "Seq Scan" in db.sql(f"EXPLAIN (COSTS OFF) EXECUTE tenant_exact({vector},2)")
            planner(db, "legacy")
            fresh = "99|0" if role == "limit_alice" else "199|0"
            generic_case(db, vector, "2", "daemon_candidates", [fresh, rows[0]])
            db.sql("COMMIT")


logs.mkdir()
with tempfile.TemporaryDirectory(prefix="legacy-cagra-permission-") as temp:
    pg = Cluster(Path(temp) / "pg", bindir, logs)
    with pg.daemon(binary, "permission-spike"):
        pg.start()
        try:
            run(pg)
            generic_tenants(pg)
        finally:
            pg.stop()
