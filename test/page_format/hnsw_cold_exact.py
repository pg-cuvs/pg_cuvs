"""Prove SQL ordering against an admitted HNSW owner using a private CPU fixture."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import select
import subprocess
import sys
import tempfile
import time

source, bindir, binary, logs = map(Path, sys.argv[1:5])
storage, scenario = sys.argv[5:7]
sys.path.insert(0, str(source / "test/page_format"))
from run import Cluster
from resident_overlay import session

logs.mkdir()
expected_op = 62 if storage == "page" else 1
if scenario == "load":
    expected_op = 69 if storage == "page" else 31
cold_exact = scenario in ("cold", "rls", "cold-rr")
during_build = cold_exact or scenario == "rls-native" or (storage == "page" and scenario == "warm")
expected_id = "201" if scenario in ("rls", "rls-native") else "200"
distance = "v <-> '[200.25,1,2,3]'::vector"
query = f"SELECT id FROM probe ORDER BY {distance} LIMIT 1"
statement = "SELECT pg_cuvs_load('probe_cagra')" if scenario == "load" else query
oracle = f"SELECT id FROM probe ORDER BY ({distance})+0::float8, id LIMIT 1"

def mark(log, pattern, builder):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        found = re.search(pattern, log.read_text())
        if found:
            return found
        if builder.done():
            raise RuntimeError(builder.result().stderr)
        time.sleep(.01)
    raise RuntimeError(f"missing {pattern}")

with tempfile.TemporaryDirectory(prefix="cold-725-") as scratch:
    pg = Cluster(Path(scratch) / "pg", bindir, logs)
    daemon_log = logs / "daemon.log"
    with daemon_log.open("w") as log, subprocess.Popen(
        [binary, "--socket",pg.socket,"--index-dir",pg.indexdir,"--gpu-devices","0"],
        env=pg.env | {"CUVS_TEST_HNSW_PRE_GPU_PAUSE_MS":"5000"}, stdout=log, stderr=log,
    ) as daemon:
        try:
            deadline = time.monotonic()+15
            while not pg.socket.is_socket():
                if time.monotonic() > deadline or daemon.poll() is not None:
                    raise RuntimeError("daemon startup missing")
                time.sleep(.025)
            pg.start()
            with session(pg,"setup") as db:
                db.sql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs; "
                       "CREATE TABLE probe AS SELECT i AS id, ARRAY[i::real,1,2,3]::vector(4) AS v "
                       "FROM generate_series(1,512) i; CREATE INDEX probe_cagra ON probe USING cagra(v vector_l2_ops); "
                       "CREATE TABLE corpus AS TABLE probe; ANALYZE probe; CHECKPOINT; "
                       "CREATE ROLE cold_reader; GRANT SELECT ON probe TO cold_reader")
                oid,size = map(int, db.sql("SELECT 'probe_cagra'::regclass::oid,pg_relation_size('probe_cagra')").split("|"))
                assert (size > 0) == (storage == "page")
                if storage == "page":
                    assert db.sql("SHOW cuvs.page_resident_search") == "on"
                state = f"SELECT state FROM pg_cuvs_index_status() WHERE index_oid={oid}"
                assert db.sql(state) == "resident"
                if scenario != "warm":
                    assert db.sql("SELECT pg_cuvs_unload('probe_cagra')") == "unloaded"
                if scenario in ("rls", "rls-native"):
                    db.sql("ALTER TABLE probe ENABLE ROW LEVEL SECURITY; "
                           "CREATE POLICY visible ON probe USING (id <> 200)")
                nonresident = db.sql(state)
                if scenario != "warm":
                    assert nonresident in ("", "not_resident", "cold"), nonresident
            with session(pg,"reader") as db, ThreadPoolExecutor(max_workers=1) as pool:
                db.sql("BEGIN ISOLATION LEVEL REPEATABLE READ; " +
                       ("" if scenario == "load" else "SET LOCAL ROLE cold_reader; ") +
                       "SET LOCAL cuvs.k=1; SET LOCAL cuvs.search_more=off; "
                       "SET LOCAL enable_indexscan=off; SET LOCAL enable_indexonlyscan=off; "
                       "SET LOCAL enable_bitmapscan=off; SET LOCAL enable_seqscan=on")
                identity = db.sql("SELECT current_user,pg_backend_pid(),pg_current_snapshot()")
                heap_plan = db.sql("EXPLAIN (COSTS OFF) " + oracle)
                assert "Seq Scan" in heap_plan
                assert db.sql(oracle) == expected_id
                fresh_heap = None
                if scenario == "cold-rr":
                    with session(pg, "writer") as writer:
                        writer.sql("UPDATE probe SET id=900 WHERE id=200")
                        writer.sql("SET enable_indexscan=off; SET enable_bitmapscan=off")
                        fresh_heap = writer.sql(oracle)
                        assert fresh_heap == "900" and db.sql(oracle) == "200"
                        current = writer.sql(state)
                        if current == "resident":
                            assert writer.sql("SELECT pg_cuvs_unload('probe_cagra')") == "unloaded"
                db.sql("SET LOCAL enable_seqscan=off; SET LOCAL enable_indexscan=on; SET LOCAL cuvs.debug=on")
                plan = db.sql("EXPLAIN (COSTS OFF) " + query)
                if scenario == "rls-native":
                    assert "Seq Scan" in plan and "Index Scan" not in plan, plan
                else:
                    assert "Index Scan using probe_cagra" in plan, plan
                if cold_exact:
                    assert "CuvsShortFill" in plan
                builder = pool.submit(subprocess.run,
                    [bindir/"psql","-XAt","-v","ON_ERROR_STOP=1","-c",
                     f"CREATE INDEX build_hnsw ON {'probe' if scenario == 'same-heap' else 'corpus'} "
                     "USING pg_cuvs_hnsw(v vector_l2_ops) WITH (build_algo='ivf_pq')"],
                    env=pg.env|{"PGAPPNAME":"cold-builder"}, capture_output=True,text=True)
                admit = mark(daemon_log,r"phase=admitted-before-cuvs mono_us=(\d+)",builder)
                send = time.monotonic_ns()//1000
                token = db.send(statement)
                qmarker = ""
                if not during_build or cold_exact:
                    kind = "cold-exact" if cold_exact else "queued"
                    qmarker = mark(daemon_log,
                        rf"\[hnsw_admission_test\] {kind} op={expected_op} db=(\d+) idx={oid}\b",
                        builder)[0]
                if not during_build:
                    assert not select.select([db.process.stdout], [], [], 0)[0]
                actual = db.receive(token)
                done = time.monotonic_ns()//1000
                assert int(admit[1]) <= send < done
                held_on_sql_return = "phase=wrapper-return" not in daemon_log.read_text()
                assert held_on_sql_return == during_build
                output = builder.result(timeout=20)
                assert output.returncode and "CPU shim unsupported" in output.stderr, output.stderr
                wrapper = re.search(r"phase=wrapper-return mono_us=(\d+) status=(\d+)",daemon_log.read_text())
                assert wrapper and wrapper[2] == "5"
                assert (done < int(wrapper[1])) == during_build
                assert actual == ("loaded" if scenario == "load" else expected_id), actual
                assert db.sql("SELECT current_user,pg_backend_pid(),pg_current_snapshot()") == identity
                markers = db.sql("SELECT coalesce(pg_cuvs_last_search_index()::text,''), "
                                 "coalesce(pg_cuvs_last_search_k()::text,'')")
                notices = db.error_log.read_text()
                if cold_exact:
                    assert "source=heap_exact" in notices and markers == "|"
                    reason = db.sql(f"SELECT last_reason FROM pg_stat_gpu_fallback WHERE index_oid={oid}")
                    # An executor fallback is recorded independently of the attempted route.
                    assert reason == "hnsw_cold_exact", reason
                elif scenario in ("warm", "same-heap"):
                    assert markers == f"{oid}|1"
                print(json.dumps(dict(storage=storage,scenario=scenario,index_oid=oid,initial_state=nonresident,
                    role_backend_snapshot=identity,first_queued_op=expected_op,
                    marker=qmarker,admit_us=int(admit[1]),sent_us=send,
                    wrapper_return_us=int(wrapper[1]),sql_done_us=done,elapsed_us=done-send,
                    sql_before_wrapper=during_build,result=actual,heap=expected_id,fresh_heap=fresh_heap,
                    plan=plan,heap_plan=heap_plan,last_search_oid_k=markers,
                    notices=notices,build_error=output.stderr.strip())),flush=True)
                db.sql("ROLLBACK")
        finally:
            pg.stop()
            if daemon.poll() is None:
                daemon.terminate()
            daemon.wait(timeout=30)
