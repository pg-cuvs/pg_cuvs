"""Concurrent SQL during a dirty legacy CAGRA save, using the legacy extension."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import errno
import json
import os
import signal
from pathlib import Path
import subprocess
import tempfile
import time

from resident_overlay import session
from run import Cluster


@contextmanager
def saving(pg, logs, pool, fail):
    fifo = pg.data.parent / "save.fifo"
    os.mkfifo(fifo)
    future = pool.submit(
        subprocess.run,
        [
            str(pg.env["PATH"].split(":")[0]) + "/psql",
            "-XAt",
            "-v",
            "ON_ERROR_STOP=1",
            "-c",
            "SELECT pg_cuvs_unload('victim_idx')",
        ],
        env=pg.env,
        capture_output=True,
        text=True,
        timeout=25,
    )
    fd = None
    deadline = time.monotonic() + 12
    try:
        while fd is None:
            try:
                fd = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
            except OSError as err:
                if (
                    err.errno != errno.ENXIO
                    or future.done()
                    or time.monotonic() >= deadline
                ):
                    raise RuntimeError("save did not enter its gate") from err
                time.sleep(0.005)
        yield future
    finally:
        if fd is not None:
            os.write(fd, b"x")
            os.close(fd)
        fifo.unlink()
        result = future.result()
        (logs / ("failed-unload.log" if fail else "unload.log")).write_text(
            result.stdout + result.stderr
        )
        if fail:
            assert result.returncode and "save failed" in result.stderr, result
        else:
            assert result.returncode == 0 and "unloaded" in result.stdout, result


def automatic(pg, reader, pool, fifo, logs, query, route, demand):
    if demand:
        reader.sql(
            "CREATE TABLE demand AS SELECT i id, ARRAY[i::real,1,2,3]::vector(4) v "
            "FROM generate_series(1,1024) i; CREATE INDEX demand_idx ON demand USING cagra(v vector_l2_ops)"
        )
        assert reader.sql("SELECT pg_cuvs_unload('demand_idx')") == "unloaded"
        reader.sql("SET cuvs.delta_search=cpu")
    reader.sql(
        "INSERT INTO mover VALUES (513,'[513,1,2,3]'); SELECT pg_cuvs_pin('probe_idx')"
    )
    reader.sql(f"SELECT pg_cuvs_set_vram_budget({480000 if demand else 300000})")
    oids = {
        reader.sql(f"SELECT '{name}_idx'::regclass::oid"): name
        for name in ("mover", "victim")
    }

    def search_future(name):
        with session(pg, "future-victim") as client:
            client.sql("SET enable_seqscan=off; SET cuvs.cagra_batch_wait_us=0")
            answer = client.sql(
                f"SELECT id FROM {name} ORDER BY v <-> '[513,1,2,3]' LIMIT 1"
            )
            assert (
                client.sql(
                    f"SELECT pg_cuvs_last_search_index()='{name}_idx'::regclass::oid"
                )
                == "t"
            )
            return answer

    os.mkfifo(fifo)
    try:
        if demand:

            def load_demand():
                with session(pg, "demand-load") as client:
                    return client.sql("SELECT pg_cuvs_load('demand_idx')")

            trigger = pool.submit(load_demand)
        else:
            reader.sql("SELECT pg_cuvs_reclaim_set('reclaim-mode','usage')")
        for ordinal in (1, 2):
            deadline = time.monotonic() + 10
            while True:
                try:
                    fd = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
                    break
                except OSError as exc:
                    if exc.errno != errno.ENXIO or time.monotonic() >= deadline:
                        raise RuntimeError(f"reclaim victim {ordinal} missing") from exc
                    time.sleep(0.005)
            try:
                # A reopened writer on the same FIFO can meet the previous reader.
                # Replace its name before release so each handshake names one save.
                fifo.unlink()
                if ordinal == 1:
                    os.mkfifo(fifo)
                trace = (logs / "daemon.log").read_text()
                saving_line = [
                    line
                    for line in trace.splitlines()
                    if "[dirty_eviction_test] saving" in line
                ][-1]
                current = saving_line.split("idx=")[1].split()[0]
                assert current in oids, saving_line
                if ordinal == 1:
                    (next_oid,) = oids.keys() - {current}
                else:
                    assert current == next_oid
                if ordinal == 1 and not demand:
                    queued = pool.submit(search_future, oids[next_oid])
                    until = time.monotonic() + 5
                    while not any(
                        "[dirty_eviction_test] queued" in line
                        and line.endswith("idx=" + next_oid)
                        for line in (logs / "daemon.log").read_text().splitlines()
                    ):
                        if time.monotonic() >= until:
                            raise RuntimeError("next victim bypassed the selection")
                        time.sleep(0.005)
                active = trigger if demand else queued
                assert not active.done()
                assert pool.submit(reader.sql, query).result(timeout=2) == "200"
                assert reader.sql(route) == "t" and "unlocked=1" in saving_line
                with (logs / "checks.jsonl").open("a") as out:
                    print(
                        json.dumps(
                            dict(
                                reclaim_victim=ordinal,
                                index=oids[current],
                                independent=200,
                                trigger="load" if demand else "reclaim",
                                owner_pending=not active.done(),
                            )
                        ),
                        file=out,
                    )
            except BaseException:
                fifo.unlink(missing_ok=True)
                raise
            finally:
                os.write(fd, b"x")
                os.close(fd)
        reader.sql(
            "SELECT pg_cuvs_reclaim_set('reclaim-mode','off'); "
            "SELECT pg_cuvs_set_vram_budget(1073741824)"
        )
        if demand:
            assert trigger.result(timeout=5) == "loaded"
            assert (
                reader.sql("SELECT id FROM demand ORDER BY v <-> '[999,1,2,3]' LIMIT 1")
                == "999"
            )
        else:
            assert queued.result(timeout=5) == "513"
        for name in ("mover", "victim"):
            expected = (
                "already resident"
                if not demand and name == oids[next_oid]
                else "loaded"
            )
            assert reader.sql(f"SELECT pg_cuvs_load('{name}_idx')") == expected
            assert (
                reader.sql(
                    f"SELECT id FROM {name} ORDER BY v <-> '[513,1,2,3]' LIMIT 1"
                )
                == "513"
            )
    finally:
        fifo.unlink(missing_ok=True)


def pressure_relief(pg, reader, pool, fifo, logs, query, route):
    """Use a shim linked with pressure_sample.c; the loaded index needs 278528 bytes."""
    reader.sql(
        "CREATE TABLE demand AS SELECT i id, ARRAY[i::real,1,2,3]::vector(4) v "
        "FROM generate_series(1,1024) i; CREATE INDEX demand_idx ON demand USING cagra(v vector_l2_ops)"
    )
    assert reader.sql("SELECT pg_cuvs_unload('demand_idx')") == "unloaded"
    reader.sql(
        "SELECT pg_cuvs_pin('probe_idx'); SELECT pg_cuvs_pin('mover_idx'); SET cuvs.delta_search=cpu"
    )
    sample = pg.data.parent / "free-bytes"
    sample.write_text("200000")

    def load():
        with session(pg, "pressure-load") as client:
            return client.sql("SELECT pg_cuvs_load('demand_idx')")

    os.mkfifo(fifo)
    try:
        job = pool.submit(load)
        deadline = time.monotonic() + 10
        while True:
            try:
                fd = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
                break
            except OSError as exc:
                if job.done():
                    raise RuntimeError(
                        f"did not enter the pressure save: {job.result()}"
                    )
                if exc.errno != errno.ENXIO or time.monotonic() >= deadline:
                    raise
                time.sleep(0.005)
        try:
            assert pool.submit(reader.sql, query).result(timeout=2) == "200"
            assert reader.sql(route) == "t" and not job.done()
            replacement = sample.with_suffix(".next")
            replacement.write_text("1073741824")
            replacement.replace(sample)
        finally:
            fifo.unlink()
            os.write(fd, b"x")
            os.close(fd)
        assert job.result(timeout=5) == "loaded"
        assert reader.sql("SELECT pg_cuvs_load('victim_idx')") == "already resident"
        for name, nearest in (("demand", 999), ("victim", 513)):
            assert reader.sql(
                f"SELECT id FROM {name} ORDER BY v <-> '[{nearest},1,2,3]' LIMIT 1"
            ) == str(nearest)
            assert (
                reader.sql(
                    f"SELECT pg_cuvs_last_search_index()='{name}_idx'::regclass::oid"
                )
                == "t"
            )
        trace = (logs / "daemon.log").read_text()
        assert "[evict_prepare]" in trace and "[evict] op=LOAD " not in trace
        (logs / "checks.jsonl").write_text(
            json.dumps(
                dict(
                    available_before=200000,
                    available_after=1073741824,
                    retained="victim_idx",
                    admitted="demand_idx",
                    independent=200,
                    victim=513,
                    demand=999,
                )
            )
            + "\n"
        )
    finally:
        fifo.unlink(missing_ok=True)


def self_replace(pg, reader, pool, fifo, logs, query, route):
    reader.sql("SET cuvs.delta_search=cpu; SELECT pg_cuvs_set_vram_budget(1800000)")
    os.mkfifo(fifo)
    try:

        def rebuild():
            with session(pg, "self-replace") as builder:
                builder.sql("REINDEX INDEX victim_idx")

        job = pool.submit(rebuild)
        deadline = time.monotonic() + 12
        while True:
            try:
                fd = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
                break
            except OSError as err:
                if job.done():
                    job.result()
                    raise RuntimeError("REINDEX did not reach dirty save")
                if err.errno != errno.ENXIO or time.monotonic() >= deadline:
                    raise
                time.sleep(0.005)
        try:
            answer = pool.submit(reader.sql, query).result(timeout=2)
            assert answer == "200" and reader.sql(route) == "t" and not job.done()
        finally:
            fifo.unlink()
            os.write(fd, b"x")
            os.close(fd)
        job.result(timeout=10)
        trace = (logs / "daemon.log").read_text()
        assert any(
            "[evict] op=BUILD_CAGRA" in line and "self_replace=1" in line
            for line in trace.splitlines()
        ), "missing self replacement"
        assert (
            reader.sql("SELECT id FROM victim ORDER BY v <-> '[513,1,2,3]' LIMIT 1")
            == "513"
        )
        (logs / "checks.jsonl").write_text(
            json.dumps(dict(self_replace=True, independent=200, victim=513)) + "\n"
        )
    finally:
        fifo.unlink(missing_ok=True)


def run(args):
    logs = args.logs.resolve()
    logs.mkdir()
    with tempfile.TemporaryDirectory(prefix="dirty-save-") as tmp:
        pg = Cluster(Path(tmp) / "pg", args.bindir.resolve(), logs)
        fifo = pg.data.parent / "save.fifo"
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
                    "--reclaim-mode",
                    "off",
                    "--reclaim-tick-s",
                    "1",
                    "--evict-min-idle-s",
                    "0",
                    "--evict-hit-bonus-s",
                    "0",
                    "--snapshot-uri",
                    "local-fixture",
                    "--warmup-threads",
                    "2",
                ],
                env=pg.env
                | {
                    "CUVS_TEST_DIRTY_EVICT_SAVE_FIFO": str(fifo),
                    "ISOLATION_TEST_FREE_SAMPLE": str(pg.data.parent / "free-bytes"),
                },
                stdout=log,
                stderr=log,
            ) as daemon,
        ):
            try:
                pg.wait_socket(daemon, log.name)
                pg.start()
                with (
                    session(pg, "reader") as reader,
                    ThreadPoolExecutor(max_workers=4) as pool,
                ):
                    reader.sql(
                        "CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs; "
                        "SET cuvs.cagra_batch_wait_us=0; SET enable_seqscan=off"
                    )
                    for name in ("mover", "probe", "victim"):
                        reader.sql(
                            f"CREATE TABLE {name} AS SELECT i id, ARRAY[i::real,1,2,3]::vector(4) v "
                            f"FROM generate_series(1,512) i; CREATE INDEX {name}_idx ON {name} "
                            "USING cagra(v vector_l2_ops)"
                        )
                    assert (
                        "warmup: spawned 2 worker threads"
                        in (logs / "daemon.log").read_text()
                    )
                    reader.sql("INSERT INTO victim VALUES (513,'[513,1,2,3]')")
                    query = "SELECT id FROM probe ORDER BY v <-> '[200,1,2,3]' LIMIT 1"
                    route = (
                        "SELECT pg_cuvs_last_search_index()='probe_idx'::regclass::oid"
                    )
                    assert reader.sql(query) == "200" and reader.sql(route) == "t"

                    def other(sql):
                        with session(pg, "competing") as client:
                            return client.sql(sql)

                    def await_queued(oid, offset):
                        until = time.monotonic() + 5
                        while time.monotonic() < until:
                            lines = (
                                (logs / "daemon.log").read_text()[offset:].splitlines()
                            )
                            if any(
                                "[dirty_eviction_test] queued" in line
                                and line.endswith("idx=" + oid)
                                for line in lines
                            ):
                                return
                            time.sleep(0.005)
                        raise RuntimeError(f"command did not queue on index {oid}")

                    mover = reader.sql("SELECT 'mover_idx'::regclass::oid")
                    victim = reader.sql("SELECT 'victim_idx'::regclass::oid")
                    ids = reader.sql(
                        "SELECT (SELECT oid FROM pg_database WHERE datname=current_database())"
                        "||'_'||'victim_idx'::regclass::oid"
                    )
                    bad_path = pg.indexdir / (
                        ids + (".cagra" if args.partial else ".tids.tmp")
                    )
                    backup = pg.indexdir / (ids + ".fixture-backup")
                    if args.pressure_relief:
                        pressure_relief(pg, reader, pool, fifo, logs, query, route)
                        return
                    if args.self_replace:
                        self_replace(pg, reader, pool, fifo, logs, query, route)
                        return
                    if args.reclaim or args.admission:
                        automatic(
                            pg, reader, pool, fifo, logs, query, route, args.admission
                        )
                        return
                    if args.shutdown:
                        with saving(pg, logs, pool, False) as unload:
                            assert (
                                pool.submit(reader.sql, query).result(timeout=2)
                                == "200"
                            )
                            daemon.send_signal(signal.SIGTERM)
                            deadline = time.monotonic() + 5
                            while (
                                "SIGTERM received"
                                not in (logs / "daemon.log").read_text()
                            ):
                                if time.monotonic() >= deadline:
                                    raise RuntimeError("shutdown did not start")
                                time.sleep(0.005)
                            assert not unload.done()
                        assert daemon.wait(timeout=15) == 0
                        trace = (logs / "daemon.log").read_text()
                        assert trace.index("SIGTERM received") < trace.index(
                            "[evict] op=MANUAL"
                        )
                        assert trace.index("[evict] op=MANUAL") < trace.index(
                            "shutdown complete"
                        )
                        return
                    for fail in (True, False):
                        if fail:
                            if args.partial:
                                bad_path.rename(backup)
                            bad_path.mkdir()
                        offset = (logs / "daemon.log").stat().st_size
                        with saving(pg, logs, pool, fail) as unload:
                            observe = pool.submit(reader.sql, query)
                            answer = observe.result(timeout=2)
                            assert (
                                answer == "200"
                                and reader.sql(route) == "t"
                                and not unload.done()
                            )
                            if fail:
                                move = pool.submit(
                                    other, "SELECT pg_cuvs_unload('mover_idx')"
                                )
                                update = pool.submit(
                                    other,
                                    "INSERT INTO victim VALUES (514,'[514,1,2,3]')",
                                )
                                await_queued(mover, offset)
                                await_queued(victim, offset)
                                assert not move.done() and not update.done()
                            else:
                                reload = pool.submit(
                                    other, "SELECT pg_cuvs_load('victim_idx')"
                                )
                                await_queued(victim, offset)
                                assert not reload.done()
                        if fail:
                            bad_path.rmdir()
                            if args.partial:
                                assert not (pg.indexdir / (ids + ".tids")).exists()
                                backup.rename(bad_path)
                            assert move.result(timeout=5) == "unloaded"
                            update.result(timeout=5)
                        else:
                            assert reload.result(timeout=5) == "loaded"
                        loaded = reader.sql("SELECT pg_cuvs_load('victim_idx')")
                        assert loaded == "already resident", loaded
                        # A different backend cannot report the preceding probe's index.
                        with session(pg, "verify-victim") as check:
                            check.sql("SET enable_seqscan=off")
                            answer = check.sql(
                                "SELECT id FROM victim ORDER BY v <-> '[514,1,2,3]' LIMIT 1"
                            )
                            route_after = check.sql(
                                "SELECT coalesce((pg_cuvs_last_search_index()="
                                "'victim_idx'::regclass::oid)::text,'exact')"
                            )
                        assert answer == "514", (answer, route_after)
                        assert route_after == (
                            "exact" if fail and args.partial else "true"
                        ), (answer, route_after)
                        with (logs / "checks.jsonl").open("a") as out:
                            print(
                                json.dumps(
                                    dict(
                                        failed_save=fail,
                                        independent=200,
                                        loaded=loaded,
                                        victim=answer,
                                        route_after=route_after,
                                    )
                                ),
                                file=out,
                            )
            finally:
                pg.stop()
                if daemon.poll() is None:
                    daemon.terminate()
                daemon.wait(timeout=30)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("bindir", "daemon", "logs"):
        parser.add_argument(arg, type=Path)
    parser.add_argument("--pressure-relief", action="store_true")
    parser.add_argument("--partial", action="store_true")
    parser.add_argument("--self-replace", action="store_true")
    parser.add_argument("--admission", action="store_true")
    parser.add_argument("--reclaim", action="store_true")
    parser.add_argument("--shutdown", action="store_true")
    run(parser.parse_args())
