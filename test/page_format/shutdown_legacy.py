"""A held CAGRA BUILD must not prevent shutdown from saving a legacy EXTEND."""

import argparse
import errno
import os
from pathlib import Path
import subprocess
import tempfile
import time

from run import Cluster


def query(cluster, sql):
    return subprocess.check_output(["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-c", sql],
                                   env=cluster.env, text=True, timeout=15).strip()


def build_gate(fifo, daemon, builder):
    deadline = time.monotonic() + 20
    while daemon.poll() is None and builder.poll() is None and time.monotonic() < deadline:
        try:
            return os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
        except OSError as exc:
            if exc.errno != errno.ENXIO:
                raise
        time.sleep(0.025)
    raise RuntimeError("the concurrent BUILD did not reach its GPU ownership gate")


def check(cluster, binary):
    fifo = cluster.data.parent / "build-owner.fifo"
    cluster.env["CUVS_TEST_SHUTDOWN_BUILD_FIFO"] = str(fifo)
    cluster.start()
    try:
        with cluster.daemon(binary, "before-shutdown") as daemon:
            query(cluster, """
                CREATE EXTENSION vector;
                CREATE EXTENSION pg_cuvs;
                CREATE TABLE extended (id integer, v vector(8));
                INSERT INTO extended SELECT i, ARRAY[i,0,0,0,0,0,0,0]::vector
                    FROM generate_series(1,256) i;
                CREATE INDEX extended_idx ON extended USING cagra(v vector_l2_ops);
                INSERT INTO extended VALUES (0,'[0,0,0,0,0,0,0,0]');
                CREATE TABLE concurrent_build (v vector(8));
                INSERT INTO concurrent_build SELECT ARRAY[0,i,0,0,0,0,0,0]::vector
                    FROM generate_series(1,8192) i;
            """)
            owner = query(cluster, """
                SELECT d.oid || '/' || s.index_oid
                FROM pg_stat_gpu_search s JOIN pg_database d ON d.oid=s.database_oid
                WHERE s.index_oid='extended_idx'::regclass AND s.n_vecs=257 AND s.extend_count=1
            """)
            dirty = query(cluster, """
                SELECT file_current FROM pg_cuvs_index_status()
                WHERE index_oid='extended_idx'::regclass AND kind='cagra' AND state='resident'
            """)
            if not owner or dirty != "f":
                raise RuntimeError(f"new row did not enter a dirty legacy graph: {owner=} {dirty=}")
            os.mkfifo(fifo)
            with (cluster.logs / "concurrent-build.log").open("w") as build_log, subprocess.Popen(
                ["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-c",
                 "CREATE INDEX held_idx ON concurrent_build USING cagra(v vector_l2_ops)"],
                env=cluster.env, stdout=build_log, stderr=subprocess.STDOUT,
            ) as builder:
                descriptor = build_gate(fifo, daemon, builder)
                try:
                    elapsed_start = time.monotonic()
                    daemon.terminate()
                    status = daemon.wait(timeout=15)
                    elapsed = time.monotonic() - elapsed_start
                finally:
                    os.close(descriptor)
                if builder.wait(timeout=15) == 0:
                    raise RuntimeError("the held BUILD committed during shutdown")
            fifo.unlink()

        log = (cluster.logs / "daemon-before-shutdown.log").read_text()
        saved = f"saved index {owner} (257 vecs)" in log
        if status != 1 or elapsed < 9.5 or "shutdown timed out" not in log or "shutdown complete" in log:
            raise RuntimeError(f"held BUILD did not take the bounded failure exit: {status=} {elapsed=:.3f}")
        cluster.stop()
        cluster.start("after-shutdown")
        with cluster.daemon(binary, "after-shutdown"):
            rows = query(cluster, "SELECT n_vecs FROM pg_stat_gpu_search WHERE index_oid='extended_idx'::regclass")
            answer = query(cluster, """
                SET enable_seqscan=off;
                SET cuvs.cpu_hnsw_fallback=off;
                SET cuvs.k=1;
                SELECT id FROM extended ORDER BY v <-> '[0,0,0,0,0,0,0,0]' LIMIT 1;
                SELECT pg_cuvs_last_search_index()='extended_idx'::regclass
            """)
            print(f"legacy EXTEND: {saved=} restart_rows={rows!r} restart_gpu_answer={answer!r} {elapsed=:.3f}", flush=True)
            if not saved or rows != "257" or answer != "0\nt":
                raise RuntimeError("legacy EXTEND was not saved and searchable after BUILD timed out")
    finally:
        cluster.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pg_bindir", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("--logs", type=Path, required=True)
    args = parser.parse_args()
    args.logs.mkdir()
    with tempfile.TemporaryDirectory(prefix="pgcuvs-shutdown-legacy-") as scratch:
        check(Cluster(Path(scratch) / "pg", args.pg_bindir.resolve(), args.logs.resolve()), args.daemon.resolve())
