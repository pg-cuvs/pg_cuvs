"""Exercise an independent SQL search inside an admitted HNSW build (CPU shim)."""
import argparse
import json
import signal
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess
import tempfile
import time

from run import Cluster
from resident_overlay import session


def run(args):
    logs = args.logs.resolve()
    logs.mkdir()
    with tempfile.TemporaryDirectory(prefix="hnsw-isolation-") as tmp:
        pg = Cluster(Path(tmp) / "pg", args.bindir.resolve(), logs)
        daemon_log = logs / "daemon.log"
        with daemon_log.open("w") as log, subprocess.Popen(
            [args.daemon.resolve(), "--socket", pg.socket, "--index-dir", pg.indexdir,
             "--gpu-devices", "0", "--page-overlay-host-bytes", str(1 << 27)],
            env=pg.env | {"CUVS_TEST_HNSW_PRE_GPU_PAUSE_MS": "5000"},
            stdout=log, stderr=log,
        ) as daemon:
            try:
                pg.start()
                with session(pg, "independent") as reader:
                    reader.sql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs; "
                               "CREATE TABLE probe AS SELECT i AS id, "
                               "ARRAY[i::real,1,2,3]::vector(4) AS v "
                               "FROM generate_series(1,512) AS i; "
                               "CREATE INDEX probe_cagra ON probe USING cagra(v vector_l2_ops); "
                               "CREATE TABLE corpus AS TABLE probe; ANALYZE probe; SET enable_seqscan=off")
                    query = "SELECT id FROM probe ORDER BY v <-> '[200,1,2,3]' LIMIT 1"
                    route = "SELECT pg_cuvs_last_search_index()='probe_cagra'::regclass::oid"
                    assert reader.sql(query) == "200" and reader.sql(route) == "t"
                    if args.cold:
                        assert reader.sql("SELECT pg_cuvs_unload('probe_cagra')") == "unloaded"
                    with ThreadPoolExecutor(max_workers=1) as pool:
                        build = pool.submit(subprocess.run,
                            [args.bindir / "psql", "-XAt", "-v", "ON_ERROR_STOP=1", "-c",
                             "CREATE INDEX build_hnsw ON corpus USING pg_cuvs_hnsw(v vector_l2_ops) "
                             "WITH (build_algo='ivf_pq')"], env=pg.env | {"PGAPPNAME": "isolation-builder"}, capture_output=True, text=True)
                        deadline = time.monotonic() + 20
                        while "phase=admitted-before-cuvs" not in daemon_log.read_text():
                            if build.done() or time.monotonic() > deadline:
                                raise RuntimeError("did not enter build: " + (build.result().stderr if build.done() else "timeout"))
                            time.sleep(.01)
                        start_us = time.monotonic_ns() // 1000
                        if args.load:
                            assert reader.sql("SELECT pg_cuvs_load('probe_cagra')") == "loaded"
                        answer = reader.sql(query)
                        end_us = time.monotonic_ns() // 1000
                        used_index = reader.sql(route)
                        (logs / "search.json").write_text(json.dumps(dict(start_us=start_us, end_us=end_us,
                            answer=answer, used_index=used_index, cold=args.cold, explicit_load=args.load, finish=args.finish)) + "\n")
                        assert answer == "200" and used_index == "t"
                        trace = daemon_log.read_text()
                        if args.cold:
                            oid = reader.sql("SELECT 'probe_cagra'::regclass::oid")
                            queued = [line for line in trace.splitlines() if
                                      "[hnsw_admission_test] queued" in line and line.endswith("idx="+oid)]
                            assert queued and trace.index(queued[0]) < trace.index("phase=wrapper-return"), trace
                        else:
                            assert "phase=wrapper-return" not in trace, "search waited for HNSW release"
                        if args.finish == "cancel":
                            assert reader.sql("SELECT pg_cancel_backend(pid) FROM pg_stat_activity "
                                              "WHERE application_name='isolation-builder' AND state='active'") == "t"
                        elif args.finish == "shutdown":
                            daemon.send_signal(signal.SIGTERM)
                        result = build.result(timeout=20)
                        assert result.returncode, result.stdout
                        if args.finish == "cancel":
                            assert "cancel" in result.stderr.lower(), result.stderr
                            # This command needs admission and would hang if the build left an owner.
                            reader.sql("SET statement_timeout='5s'")
                            assert reader.sql("SELECT pg_cuvs_load('probe_cagra')") == "already resident"
                            assert "owner_cancelled=1" in daemon_log.read_text()
                        else:
                            assert "CPU shim unsupported" in result.stderr, result.stderr
                        if args.finish == "shutdown":
                            assert daemon.wait(timeout=15) == 0
                            trace = daemon_log.read_text()
                            assert trace.index("SIGTERM received") < trace.index("phase=wrapper-return")
                            assert trace.index("phase=wrapper-return") < trace.index("shutdown complete")
            finally:
                pg.stop()
                if daemon.poll() is None:
                    daemon.terminate()
                daemon.wait(timeout=30)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    for arg in ("bindir", "daemon", "logs"):
        p.add_argument(arg, type=Path)
    p.add_argument("--cold", action="store_true", help="exercise legacy reload using a legacy-format extension")
    p.add_argument("--load", action="store_true", help="explicitly load the evicted legacy index before search")
    p.add_argument("--finish", choices=("error", "cancel", "shutdown"), default="error")
    args = p.parse_args()
    if args.load and not args.cold:
        p.error("--load requires --cold")
    if args.cold and args.finish != "error":
        p.error("the cold reader completes after the builder returns")
    run(args)
