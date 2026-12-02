"""Check that the daemon frees a rebuilt graph its requester abandoned.

Use a disposable PostgreSQL installation with the native fold extension built
with CUVS_TEST_HOOKS (CUVS_PAGE_FORMAT=1 PGCUVS_BETA3A_GPU_FOLD=1) and the
matching daemon. A FIFO holds the daemon after it has built the new graph and
before it registers it, while the rebuild worker gives up:

- a cancelled worker (pg_cancel_backend), and
- a worker whose IPC wait times out (cuvs.test_page_rebuild_timeout_s).

Neither worker learns the new graph's nonce, so neither can report it. After
the daemon is released, it must hold only the published graph of the index:
one pg_cuvs_index_status row and the same VRAM as before. A later rebuild
still publishes and answers as the heap does.
"""

import argparse
import errno
import os
from pathlib import Path
import subprocess
import tempfile
import time

from run import Cluster, fold_query


DB = "postgres"
TABLE = "abandon_rows"
INDEX = "abandon_cagra"
DIM = 8


def vec(value):
    return f"array_fill({value}::real, ARRAY[{DIM}])::vector"


def execute(cluster, label, *sql):
    cluster.sql(DB, label, "-qAt", *[arg for text in sql for arg in ("-c", text)])
    return (cluster.logs / f"{cluster.data.parent.name}-{label}.log").read_text()


def wait_for(check, label, timeout=60):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if check():
            return
        time.sleep(0.1)
    raise RuntimeError(label)


def daemon_graphs(cluster, label):
    rows, vram = fold_query(cluster, DB, label, f"""
        SELECT count(*) || ',' || coalesce(sum(vram_bytes), 0) FROM pg_cuvs_index_status()
        WHERE index_oid = '{INDEX}'::regclass::oid""").split(",")
    return int(rows), int(vram)


def wait_gate(fifo, label, timeout=120):
    """Return a write end once the daemon has opened the FIFO for reading.

    The daemon then blocks in read() until release() writes; closing the
    write end without writing would release it at once."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            return os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
        except OSError as err:
            if err.errno != errno.ENXIO:
                raise
        time.sleep(0.05)
    raise RuntimeError(label)


def release(gate):
    os.write(gate, b"1")
    os.close(gate)


def background_compact(cluster, label, setup):
    output = cluster.logs / f"{label}.log"
    log = output.open("w")
    process = subprocess.Popen(
        ["psql", "-XqAt", "-d", DB, *[a for s in setup for a in ("-c", s)],
         "-c", f"SELECT pg_cuvs_compact('{INDEX}')"],
        env=cluster.env, stdout=log, stderr=subprocess.STDOUT)
    return process, log


def worker_pid(cluster, label):
    pid = fold_query(cluster, DB, label, """
        SELECT coalesce(min(pid), 0) FROM pg_stat_activity
        WHERE backend_type = 'pg_cuvs fold worker'""")
    return int(pid)


def abandon(cluster, fifo, daemon_log, label, width, setup, give_up):
    execute(cluster, f"{label}-alter", f"ALTER INDEX {INDEX} SET (graph_degree = {width})")
    before = daemon_graphs(cluster, f"{label}-before")
    if before[0] != 1:
        raise RuntimeError(f"{label}: expected one daemon graph before the rebuild, got {before}")
    offset = daemon_log.stat().st_size
    process, log = background_compact(cluster, label, setup)
    try:
        gate = wait_gate(fifo, f"{label}: the daemon did not reach the register gate")
        give_up()
        wait_for(lambda: worker_pid(cluster, f"{label}-worker") == 0,
                 f"{label}: the rebuild worker did not give up", 60)
        release(gate)
        process.wait(timeout=120)
    finally:
        log.close()
        if process.poll() is None:
            process.kill()
    wait_for(lambda: "[page_rebuild] " in daemon_log.read_text()[offset:],
             f"{label}: the daemon did not finish the rebuild request", 60)
    after = daemon_graphs(cluster, f"{label}-after")
    if after != before:
        raise RuntimeError(f"{label}: the daemon kept the abandoned graph: {before} before, {after} after")
    print(f"PASS {label}: the abandoned graph was freed", flush=True)


def check(cluster, binary, fifo, case, user_pin=False):
    log = cluster.logs / "daemon-abandon.log"
    with cluster.daemon(binary, "abandon", overlay_host_bytes=1 << 30, rebuild_register_fifo=fifo):
        execute(cluster, "setup", f"""
            CREATE EXTENSION vector;
            CREATE EXTENSION pg_cuvs;
            CREATE TABLE {TABLE} (id integer PRIMARY KEY, v vector({DIM}))
                WITH (autovacuum_enabled = off);
            INSERT INTO {TABLE} SELECT i, {vec('i')} FROM generate_series(1, 2000) i;
            CREATE INDEX {INDEX} ON {TABLE} USING cagra (v vector_l2_ops)
                WITH (graph_degree = 32, intermediate_graph_degree = 64);
        """)
        if user_pin:
            if fold_query(cluster, DB, "initial-pin", f"SELECT pg_cuvs_pin('{INDEX}')") != "pinned":
                raise RuntimeError("could not pin the rebuild source")

        def cancel():
            pid = worker_pid(cluster, "cancel-worker-pid")
            if not pid:
                raise RuntimeError("no rebuild worker to cancel")
            fold_query(cluster, DB, "cancel-worker", f"SELECT pg_cancel_backend({pid})")

        if case in ("all", "cancelled"):
            abandon(cluster, fifo, log, "cancelled", 16, (), cancel)
        if case in ("all", "timed-out"):
            abandon(cluster, fifo, log, "timed-out", 24, ("SET cuvs.test_page_rebuild_timeout_s = 2",),
                    lambda: None)
        if case != "all":
            return

        # Released and not abandoned: the rebuild publishes as before.
        execute(cluster, "publish-alter", f"ALTER INDEX {INDEX} SET (graph_degree = 16)")
        process, out = background_compact(cluster, "publish", ())
        try:
            release(wait_gate(fifo, "publish: the daemon did not reach the gate"))
            if process.wait(timeout=120) != 0:
                raise RuntimeError("publish: pg_cuvs_compact failed")
        finally:
            out.close()
        text = (cluster.logs / "publish.log").read_text()
        if "at graph width 16" not in text:
            raise RuntimeError(f"publish: the rebuild did not publish: {text}")
        rows = daemon_graphs(cluster, "publish-after")
        if rows[0] != 1:
            raise RuntimeError(f"publish: expected one daemon graph after publication, got {rows}")
        probe = vec(1000.25)
        knn = f"SELECT array_agg(id ORDER BY d)::text FROM (SELECT id, v <-> {probe} AS d FROM {TABLE} ORDER BY v <-> {probe} LIMIT 5) s"
        heap = fold_query(cluster, DB, "heap", f"SET enable_indexscan=off; SET enable_bitmapscan=off; {knn}")
        got = fold_query(cluster, DB, "index", f"SET enable_seqscan=off; {knn}")
        if got != heap:
            raise RuntimeError(f"publish: index {got}, heap {heap}")
        if user_pin:
            if fold_query(cluster, DB, "pinned-after", f"""
                SELECT count(*) FROM pg_cuvs_index_status()
                WHERE index_oid='{INDEX}'::regclass AND state='resident' AND pinned
            """) != "1":
                raise RuntimeError("published rebuild lost the source pin")
            if fold_query(cluster, DB, "unpin-after", f"SELECT pg_cuvs_unpin('{INDEX}')") != "unpinned":
                raise RuntimeError("could not clear the pin from the rebuilt page graph")
        print("PASS a released rebuild still publishes and matches the heap", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pg_config", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("logs", type=Path)
    parser.add_argument("--case", choices=("all", "cancelled", "timed-out"), default="all",
                        help="run one abandon case only (default: both, then a published rebuild)")
    parser.add_argument("--pin", action="store_true", help="require the pin to survive publication")
    args = parser.parse_args()
    args.logs.mkdir(parents=True, exist_ok=True)
    bindir = subprocess.check_output([args.pg_config, "--bindir"], text=True).strip()
    with tempfile.TemporaryDirectory(prefix="rebuild-abandon-", dir="/tmp") as work:
        fifo = Path(work) / "register.fifo"
        os.mkfifo(fifo)
        cluster = Cluster(Path(work) / "abandon", bindir, args.logs.resolve())
        cluster.start()
        try:
            check(cluster, args.daemon.resolve(), fifo, args.case, args.pin)
        finally:
            cluster.stop()
    print("PASS rebuild abandon")


if __name__ == "__main__":
    main()
