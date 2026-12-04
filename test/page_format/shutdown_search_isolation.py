"""SQL accepted before SIGTERM must finish during another legacy index's save."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import errno
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time

from resident_overlay import session
from run import Cluster


@contextmanager
def gate(fifo):
    deadline = time.monotonic() + 10
    while True:
        try:
            fd = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
            break
        except OSError as exc:
            if exc.errno != errno.ENXIO or time.monotonic() >= deadline:
                raise RuntimeError(f"never entered {fifo}") from exc
            time.sleep(0.005)
    try:
        fifo.unlink()
        yield fd
    finally:
        os.close(fd)


def run(args):
    logs = args.logs.resolve()
    logs.mkdir()
    with tempfile.TemporaryDirectory(prefix="shutdown-search-") as tmp:
        pg = Cluster(Path(tmp) / "pg", args.bindir.resolve(), logs)
        read_fifo, save_fifo = Path(tmp) / "search", Path(tmp) / "save"
        with (
            (logs / "daemon.log").open("w") as log,
            subprocess.Popen(
                [
                    args.daemon.resolve(),
                    "--socket",
                    pg.socket,
                    "--index-dir",
                    pg.indexdir,
                    "--gpu-devices",
                    "0",
                ],
                env=pg.env
                | {
                    "CUVS_TEST_ADMITTED_LEGACY_SEARCH_FIFO": str(read_fifo),
                    "CUVS_TEST_DIRTY_SHUTDOWN_SAVE_FIFO": str(save_fifo),
                },
                stdout=log,
                stderr=log,
            ) as daemon,
        ):
            try:
                pg.start()
                with (
                    session(pg, "reader") as reader,
                    ThreadPoolExecutor(max_workers=1) as pool,
                ):
                    reader.sql(
                        "CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs; SET enable_seqscan=off; "
                        "SET cuvs.cagra_batch_wait_us=0; SET cuvs.delta_search=cpu"
                    )
                    for table in ("probe", "victim"):
                        reader.sql(
                            f"CREATE TABLE {table} AS SELECT i id, ARRAY[i::real,1,2,3]::vector(4) v "
                            f"FROM generate_series(1,512) i; CREATE INDEX {table}_idx ON {table} "
                            "USING cagra(v vector_l2_ops)"
                        )
                    reader.sql("INSERT INTO victim VALUES (513,'[513,1,2,3]')")
                    table = "victim" if args.same_target else "probe"
                    query = (
                        f"SELECT id FROM {table} ORDER BY v <-> '[200,1,2,3]' LIMIT 1"
                    )
                    assert reader.sql(query) == "200"
                    os.mkfifo(read_fifo)
                    os.mkfifo(save_fifo)
                    result = pool.submit(reader.sql, query)
                    with gate(read_fifo) as search:
                        daemon.send_signal(signal.SIGTERM)
                        with gate(save_fifo) as save:
                            try:
                                os.write(search, b"x")
                                if args.same_target:
                                    until = time.monotonic() + 3
                                    while not any(
                                        "[shutdown_search_test]" in line
                                        and "registry_busy=1" in line
                                        for line in (logs / "daemon.log")
                                        .read_text()
                                        .splitlines()
                                    ):
                                        if time.monotonic() >= until or result.done():
                                            raise RuntimeError(
                                                "same-target search was not excluded"
                                            )
                                        time.sleep(0.005)
                                    assert not result.done()
                                else:
                                    assert result.result(timeout=2) == "200"
                                assert daemon.poll() is None
                            finally:
                                os.write(save, b"x")
                    assert result.result(timeout=5) == "200"
                    assert (
                        reader.sql(
                            f"SELECT pg_cuvs_last_search_index()='{table}_idx'::regclass::oid"
                        )
                        == "t"
                    )
                    (logs / "overlap.json").write_text(
                        json.dumps(
                            dict(
                                answer=200,
                                index=table + "_idx",
                                admitted_before_sigterm=True,
                                completed_before_save_release=not args.same_target,
                            )
                        )
                        + "\n"
                    )
                    assert daemon.wait(timeout=15) == 0
                trace = (logs / "daemon.log").read_text()
                assert (
                    "before drain: 1 indexes saved, 0 failed" in trace
                    and "shutdown complete" in trace
                )
                # Read the durable graph through an independent daemon after shutdown.
                with (
                    (logs / "restart.log").open("w") as recovered,
                    subprocess.Popen(
                        [
                            args.daemon.resolve(),
                            "--socket",
                            pg.socket,
                            "--index-dir",
                            pg.indexdir,
                            "--gpu-devices",
                            "0",
                        ],
                        env=pg.env,
                        stdout=recovered,
                        stderr=recovered,
                    ) as restart,
                ):
                    try:
                        deadline = time.monotonic() + 8
                        while not pg.socket.is_socket():
                            assert (
                                restart.poll() is None and time.monotonic() < deadline
                            )
                            time.sleep(0.01)
                        with session(pg, "after-restart") as check:
                            check.sql("SET enable_seqscan=off")
                            assert (
                                check.sql(
                                    "SELECT id FROM victim ORDER BY v <-> '[513,1,2,3]' LIMIT 1"
                                )
                                == "513"
                            )
                            assert (
                                check.sql(
                                    "SELECT pg_cuvs_last_search_index()='victim_idx'::regclass::oid"
                                )
                                == "t"
                            )
                    finally:
                        restart.terminate()
                        restart.wait(timeout=15)
            finally:
                read_fifo.unlink(missing_ok=True)
                save_fifo.unlink(missing_ok=True)
                pg.stop()
                if daemon.poll() is None:
                    daemon.terminate()
                daemon.wait(timeout=15)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    for a in ("bindir", "daemon", "logs"):
        p.add_argument(a, type=Path)
    p.add_argument("--same-target", action="store_true")
    run(p.parse_args())
