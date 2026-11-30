"""Run legacy LOAD and microbatches while an optional page BF copy owns VRAM."""

import argparse
import errno
import os
from pathlib import Path
import tempfile
import time

from run import Cluster
from shutdown_legacy import query


def open_gate(path, daemon):
    deadline = time.monotonic() + 10
    while daemon.poll() is None and time.monotonic() < deadline:
        try:
            return os.open(path, os.O_WRONLY | os.O_NONBLOCK)
        except OSError as exc:
            if exc.errno != errno.ENXIO:
                raise
        time.sleep(0.025)
    raise RuntimeError("page BF did not enter the allocation gate")


def check(cluster, page_bindir, binary):
    gate = cluster.data.parent / "bf-alloc.fifo"
    os.mkfifo(gate)
    cluster.env["CUVS_TEST_PAGE_BF_ALLOC_FIFO"] = str(gate)
    with cluster.daemon(binary, "bf-load") as daemon:
        cluster.start("legacy")
        try:
            query(cluster, """
                CREATE EXTENSION vector;
                CREATE EXTENSION pg_cuvs;
                CREATE TABLE legacy(id int, v vector(8));
                INSERT INTO legacy SELECT i, ARRAY[i,0,0,0,0,0,0,0]::vector FROM generate_series(1,256) i;
                CREATE INDEX legacy_idx ON legacy USING cagra(v vector_l2_ops);
            """)
        finally:
            cluster.stop()
        cluster.env["PATH"] = f"{page_bindir}:{os.environ['PATH']}"
        cluster.start("page")
        try:
            query(cluster, """
                CREATE TABLE page_rows(v vector(8));
                INSERT INTO page_rows SELECT ARRAY[i,0,0,0,0,0,0,0]::vector FROM generate_series(1,256) i;
                CREATE INDEX page_idx ON page_rows USING cagra(v vector_l2_ops);
                SELECT pg_cuvs_unload('legacy_idx');
            """)
            # A search in the transaction that created the index stays on the
            # heap; only a committed page graph reaches the daemon's BF miss.
            query(cluster, """
                SET cuvs.search_mode='brute_force';
                SELECT count(*) FROM cuvs_filtered_knn('page_idx', '[0,0,0,0,0,0,0,0]', NULL::tid[], 1);
            """)
            descriptor = open_gate(gate, daemon)
            try:
                if query(cluster, "SELECT pending_bytes > 0 FROM pg_cuvs_memory_status() WHERE gpu=0") != "t":
                    raise RuntimeError("no active BF reservation at the test gate")
                query(cluster, "SET statement_timeout='3s'; SELECT pg_cuvs_load('legacy_idx')")
                if query(cluster, "SELECT resident FROM pg_stat_gpu_search WHERE index_oid='legacy_idx'::regclass") != "t":
                    raise RuntimeError("explicit LOAD did not make the legacy graph resident")
                for mode, counter in (("cagra", "cagra_batch_count"), ("brute_force", "bf_batch_count")):
                    result = query(cluster, f"""
                        SET statement_timeout='3s';
                        SET enable_seqscan=off;
                        SET cuvs.cpu_hnsw_fallback=off;
                        SET cuvs.k=1;
                        SET cuvs.search_mode='{mode}';
                        SET cuvs.{counter.removesuffix('_count')}_wait_us=2000;
                        SELECT id FROM legacy ORDER BY v <-> '[1,0,0,0,0,0,0,0]' LIMIT 1;
                        SELECT {counter} > 0 FROM pg_stat_gpu_search WHERE index_oid='legacy_idx'::regclass;
                    """)
                    if result != "1\nt":
                        raise RuntimeError(f"{mode} microbatch did not return a GPU result: {result!r}")
                if query(cluster, "SELECT pending_bytes > 0 FROM pg_cuvs_memory_status() WHERE gpu=0") != "t":
                    raise RuntimeError("BF stopped owning its reservation before foreground operations finished")
            finally:
                os.close(descriptor)
        finally:
            cluster.stop()
    print("legacy LOAD and both microbatches completed with BF allocation held: PASS", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("legacy_bindir", type=Path)
    parser.add_argument("page_bindir", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("--logs", type=Path, required=True)
    args = parser.parse_args()
    args.logs.mkdir()
    with tempfile.TemporaryDirectory(prefix="pgcuvs-bf-load-") as scratch:
        check(Cluster(Path(scratch) / "pg", args.legacy_bindir.resolve(), args.logs.resolve()),
              args.page_bindir.resolve(), args.daemon.resolve())
