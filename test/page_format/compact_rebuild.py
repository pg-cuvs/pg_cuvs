"""Exercise native page-format compaction rebuilds on Linux.

Use a disposable PostgreSQL installation with the native fold extension built
with CUVS_TEST_HOOKS (CUVS_PAGE_FORMAT=1 PGCUVS_BETA3A_GPU_FOLD=1) and the
matching daemon. Every case runs in one private cluster:

- pg_cuvs_compact after VACUUM removes the dead slots, keeps rows appended
  during the call pending, and matches a heap oracle.
- VACUUM compacts on its own, as it does a legacy index.
- ALTER INDEX ... SET (graph_degree) changes the width with the legacy NOTICE,
  and inconsistent reloptions keep it with the legacy WARNING.
- A snapshot older than the rebuild still gets its own visible rows.
- A search during the rebuild uses the old graph, and a VACUUM between the
  daemon build and publication discards the candidate: once with a
  successful retry, twice with a NOTICE.
- A daemon restart recovers the newest base from its own checkpoint, and
  reconciliation removes the checkpoint of the replaced CREATE INDEX base.
"""

import argparse
import os
from pathlib import Path
import select
import struct
import subprocess
import tempfile
import time

from run import Cluster, fold_query, fold_raw_page


DB = "postgres"
TABLE = "rebuild_rows"
INDEX = "rebuild_cagra"
DIM = 8
PAUSED = b"page-format rebuild paused before publication"


def vec(value):
    return f"array_fill({value}::real, ARRAY[{DIM}])::vector"


def execute(cluster, label, sql, *more, **kwargs):
    """Run each SQL string as its own psql -c, in one session."""
    commands = [arg for text in (sql, *more) for arg in ("-c", text)]
    cluster.sql(DB, label, "-qAt", *commands, **kwargs)
    return (cluster.logs / f"{cluster.data.parent.name}-{label}.log").read_text()


def messages(output, level):
    return [line for line in output.splitlines() if line.startswith(f"{level}:")]


def meta(cluster):
    raw = fold_raw_page(cluster, DB, 0, INDEX)
    names = ("index_nonce", "base_nonce", "graph_nonce", "n_slots", "folded",
             "base_slots", "delete_generation", "dead_slots")
    head = dict(zip(names, struct.unpack_from("=8Q", raw, 48)))
    head["pending_origin"], head["compact_count"] = struct.unpack_from("=2Q", raw, 7960)
    head["raw"] = raw
    return head


def live_rows(cluster, label):
    return int(fold_query(cluster, DB, label, f"SELECT count(*) FROM {TABLE}"))


def compact(cluster, label, setup=""):
    # pg_cuvs_compact refuses to run inside a transaction block, which one
    # -c string with several statements is.
    return execute(cluster, label, *([setup] if setup else []), f"SELECT pg_cuvs_compact('{INDEX}')")


def vacuum(cluster, label, *, rebuild=True):
    # VACUUM cannot share a -c (one implicit transaction block) with SET.
    setup = () if rebuild else ("SET cuvs.test_page_rebuild=off",)
    return execute(cluster, label, *setup, f"VACUUM (INDEX_CLEANUP ON, TRUNCATE OFF) {TABLE}")


def knn_sql(probe, k):
    return f"""
        SELECT array_agg(id ORDER BY d)::text FROM (
            SELECT id, v <-> {vec(probe)} AS d FROM {TABLE}
            ORDER BY v <-> {vec(probe)} LIMIT {k}) s;
    """


def oracle_sql(probe, k):
    return "SET enable_indexscan=off; SET enable_bitmapscan=off;" + knn_sql(probe, k) + \
        "RESET enable_indexscan; RESET enable_bitmapscan;"


def index_sql(probe, k):
    return f"SET enable_seqscan=off; SET cuvs.k={k};" + knn_sql(probe, k) + \
        "SELECT coalesce(pg_cuvs_last_search_k()::text, 'exact'); RESET enable_seqscan;"


def assert_knn(cluster, label, probes, *, route="gpu", k=5):
    # route=None accepts either route, for scans that score pending rows.
    for probe in probes:
        expected = fold_query(cluster, DB, f"{label}-{probe}-heap", oracle_sql(probe, k))
        got = execute(cluster, f"{label}-{probe}", index_sql(probe, k)).splitlines()[-2:]
        if len(got) != 2 or got[0] != expected:
            raise RuntimeError(f"{label}: probe {probe} index {got!r}, heap {expected!r}")
        if route is not None and (got[1] != "exact") != (route == "gpu"):
            raise RuntimeError(f"{label}: probe {probe} used route {got[1]}, expected {route}")


def assert_rebuilt(cluster, label, before, *, compactions=1):
    after = meta(cluster)
    rows = live_rows(cluster, f"{label}-rows")
    if (after["index_nonce"] != before["index_nonce"] or after["base_nonce"] != after["graph_nonce"] or
            after["base_nonce"] in (before["base_nonce"], before["graph_nonce"]) or
            after["folded"] != 0 or after["dead_slots"] != 0 or
            after["n_slots"] != after["base_slots"] or after["n_slots"] != rows or
            after["compact_count"] != before["compact_count"] + compactions or
            after["delete_generation"] < before["delete_generation"]):
        raise RuntimeError(f"{label}: unexpected rebuilt head {after | {'raw': None}} after "
                           f"{before | {'raw': None}} with {rows} live rows")
    return after


def wait_for(check, label, timeout=60):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if check():
            return
        time.sleep(0.1)
    raise RuntimeError(label)


def background_compact(cluster, label, race):
    output = cluster.logs / f"{label}.log"
    log = output.open("w")
    process = subprocess.Popen(
        ["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-d", DB,
         "-c", f"SET cuvs.test_rebuild_race={race};",
         "-c", f"SELECT pg_cuvs_compact('{INDEX}');"],
        env=cluster.env, stdout=log, stderr=subprocess.STDOUT)
    return process, output, log


def wait_paused(cluster, offset, count, process):
    def paused():
        if process.poll() is not None:
            raise RuntimeError("pg_cuvs_compact ended before its rebuild paused")
        return cluster.log.read_bytes()[offset:].count(PAUSED) >= count
    wait_for(paused, f"rebuild attempt {count} did not pause before publication", 120)


def setup(cluster):
    execute(cluster, "setup", f"""
        CREATE EXTENSION vector;
        CREATE EXTENSION pg_cuvs;
        CREATE EXTENSION pageinspect;
        CREATE TABLE {TABLE} (id integer PRIMARY KEY, v vector({DIM}))
            WITH (autovacuum_enabled = off);
        INSERT INTO {TABLE} SELECT i, {vec('i')} FROM generate_series(1, 2000) i;
        CREATE INDEX {INDEX} ON {TABLE} USING cagra (v vector_l2_ops)
            WITH (graph_degree = 32, intermediate_graph_degree = 64);
    """)
    head = meta(cluster)
    if (head["n_slots"], head["folded"], head["dead_slots"], head["compact_count"],
            head["pending_origin"]) != (2000, 0, 0, 0, 0):
        raise RuntimeError(f"unexpected CREATE INDEX head {head | {'raw': None}}")
    return head


def check_dead_slots(cluster):
    idle = meta(cluster)
    output = compact(cluster, "nothing-to-compact")
    if messages(output, "NOTICE") or messages(output, "WARNING") or meta(cluster)["raw"] != idle["raw"]:
        raise RuntimeError(f"compacting an index without dead slots was not a silent no-op: {output}")

    # Every deletion is strided. A contiguous gap wider than the graph's
    # neighbour radius splits this one-dimensional corpus into separate graph
    # components, and an exact top-k assertion then fails whenever no search
    # seed lands in the probe's component.
    execute(cluster, "pending-and-deletes", f"""
        INSERT INTO {TABLE} SELECT i, {vec('i')} FROM generate_series(2001, 2300) i;
        DELETE FROM {TABLE} WHERE (id BETWEEN 100 AND 999 AND id % 3 = 0)
            OR (id BETWEEN 2101 AND 2250 AND id % 3 = 0);
    """)
    vacuum(cluster, "vacuum-keep-dead", rebuild=False)
    before = meta(cluster)
    if before["dead_slots"] != 300 or before["folded"] != 0:
        raise RuntimeError(f"VACUUM without rebuild left {before | {'raw': None}}")
    output = compact(cluster, "compact-dead")
    if messages(output, "NOTICE") or messages(output, "WARNING"):
        raise RuntimeError(f"a same-width compaction was not silent: {output}")
    after = assert_rebuilt(cluster, "compact-dead", before)
    # The fold loop folded all 300 pending positions before the rebuild.
    if after["pending_origin"] != 300 or after["n_slots"] != 1950:
        raise RuntimeError(f"rebuild did not restart the pending list at position 300: {after['pending_origin']}")
    assert_knn(cluster, "after-compact", (150.25, 1000.25, 2120.25, 2290.25))

    # Rows appended after the rebuild stay pending at logical position 0.
    execute(cluster, "pending-after-rebuild", f"""
        INSERT INTO {TABLE} SELECT i, {vec('i')} FROM generate_series(2301, 2320) i;
    """)
    assert_knn(cluster, "pending-after-rebuild", (2310.25, 2000.25), route=None)
    compact(cluster, "fold-after-rebuild", "SET cuvs.test_page_rebuild=off")
    folded = meta(cluster)
    if (folded["base_nonce"], folded["folded"], folded["n_slots"]) != (after["base_nonce"], 20, 1970):
        raise RuntimeError(f"a fold after the rebuild did not append to the new base: {folded | {'raw': None}}")
    assert_knn(cluster, "fold-after-rebuild", (2310.25, 1.25))
    print("PASS pg_cuvs_compact removes dead slots and keeps the pending list", flush=True)


def check_vacuum(cluster):
    before = meta(cluster)
    execute(cluster, "vacuum-delete", f"DELETE FROM {TABLE} WHERE id BETWEEN 400 AND 999 AND id % 3 = 1")
    output = vacuum(cluster, "vacuum-rebuild")
    if messages(output, "NOTICE") or messages(output, "WARNING"):
        raise RuntimeError(f"a same-width VACUUM compaction was not silent: {output}")
    assert_rebuilt(cluster, "vacuum-rebuild", before)
    output = vacuum(cluster, "vacuum-nothing")
    if meta(cluster)["compact_count"] != before["compact_count"] + 1 or messages(output, "NOTICE"):
        raise RuntimeError("a VACUUM without dead slots compacted again")
    assert_knn(cluster, "after-vacuum", (600.25, 1500.25, 2315.25))
    print("PASS VACUUM compacts a page-format index with dead slots", flush=True)


def check_width(cluster):
    before = meta(cluster)
    execute(cluster, "alter-width", f"ALTER INDEX {INDEX} SET (graph_degree = 16)")
    output = compact(cluster, "compact-width")
    expected = f'NOTICE:  pg_cuvs: compaction rebuilt index "{INDEX}" at graph width 16 (was 32)'
    if expected not in output.splitlines():
        raise RuntimeError(f"width change did not report the legacy NOTICE: {output}")
    rebuilt = assert_rebuilt(cluster, "compact-width", before)
    output = compact(cluster, "compact-width-again")
    if messages(output, "NOTICE") or meta(cluster)["raw"] != rebuilt["raw"]:
        raise RuntimeError(f"a second compaction at the new width was not a no-op: {output}")

    execute(cluster, "alter-inconsistent", f"ALTER INDEX {INDEX} SET (graph_degree = 128)")
    execute(cluster, "keep-delete", f"DELETE FROM {TABLE} WHERE id BETWEEN 1000 AND 1149 AND id % 3 = 0")
    output = vacuum(cluster, "vacuum-keep-width")
    warning = (f'WARNING:  pg_cuvs: compaction of index "{INDEX}" kept graph width 16: '
               "intermediate_graph_degree (64) is below graph_degree (128)")
    if warning not in output.splitlines():
        raise RuntimeError(f"inconsistent reloptions did not report the legacy WARNING: {output}")
    assert_rebuilt(cluster, "vacuum-keep-width", rebuilt)
    # Recovery validates the reloptions. Leave them consistent.
    execute(cluster, "alter-back", f"ALTER INDEX {INDEX} SET (graph_degree = 16)")
    assert_knn(cluster, "after-width", (1020.25, 10.25))
    print("PASS width changes use the legacy NOTICE and WARNING", flush=True)


def check_old_snapshot(cluster):
    execute(cluster, "alter-snapshot", f"ALTER INDEX {INDEX} SET (graph_degree = 24)")
    probe = 2405.25
    with subprocess.Popen(["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-d", DB], env=cluster.env,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True) as reader:
        pending = [""]

        def ask(sql, lines):
            # Read the pipe directly: readline() on the text wrapper can
            # buffer a second line that select() then never reports.
            reader.stdin.write(sql + "\n")
            reader.stdin.flush()
            while pending[0].count("\n") < lines:
                if not select.select([reader.stdout], [], [], 30)[0]:
                    raise RuntimeError(f"old snapshot session did not answer {sql!r}")
                chunk = os.read(reader.stdout.fileno(), 65536).decode()
                if not chunk:
                    raise RuntimeError(f"old snapshot session ended before answering {sql!r}")
                pending[0] += chunk
            out = pending[0].split("\n")
            pending[0] = "\n".join(out[lines:])
            return [line.strip() for line in out[:lines]]

        try:
            ask("BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT 1;", 1)
            before = ask(oracle_sql(probe, 5), 1)[0]
            before_index = ask(index_sql(probe, 5), 2)
            if before_index[0] != before:
                raise RuntimeError(f"old snapshot search differed before the rebuild: {before_index}")
            head = meta(cluster)
            execute(cluster, "snapshot-insert", f"""
                INSERT INTO {TABLE} SELECT i, {vec('i')} FROM generate_series(2401, 2410) i;
            """)
            output = compact(cluster, "compact-under-snapshot")
            if "at graph width 24 (was 16)" not in output:
                raise RuntimeError(f"rebuild under an old snapshot did not run: {output}")
            assert_rebuilt(cluster, "compact-under-snapshot", head)
            oracle = ask(oracle_sql(probe, 5), 1)[0]
            index = ask(index_sql(probe, 5), 2)
            if oracle != before or index != [before, "exact"]:
                raise RuntimeError(f"old snapshot after the rebuild: index {index}, heap {oracle}, "
                                   f"before {before}")
            ask("COMMIT; SELECT 1;", 1)
        finally:
            if reader.poll() is None:
                reader.communicate("ROLLBACK;\n", timeout=15)
    assert_knn(cluster, "after-snapshot", (probe,))
    print("PASS a snapshot older than the rebuild keeps its own results", flush=True)


def check_race(cluster, daemon_log):
    # A width change gives the call a rebuild to do. Rows deleted before the
    # call are still live slots when the worker copies them, and the VACUUM
    # below removes them between the daemon build and publication.
    execute(cluster, "race-alter", f"ALTER INDEX {INDEX} SET (graph_degree = 16)")
    execute(cluster, "race-delete", f"DELETE FROM {TABLE} WHERE id BETWEEN 1150 AND 1299 AND id % 3 = 0")
    before = meta(cluster)
    offset = cluster.log.stat().st_size
    daemon_offset = daemon_log.stat().st_size
    process, output, log = background_compact(cluster, "race-retry", 1)
    try:
        wait_paused(cluster, offset, 1, process)
        # The unpublished graph is registered. Searches still use the old one.
        # Probe away from the rows deleted above: until VACUUM they are live
        # slots, and a top-k that includes them returns fewer rows.
        assert_knn(cluster, "during-rebuild", (900.25, 1600.25))
        vacuum(cluster, "race-vacuum", rebuild=False)
        if process.wait(timeout=180) != 0:
            raise RuntimeError(f"pg_cuvs_compact failed: {output.read_text()}")
    finally:
        log.close()
        if process.poll() is None:
            process.kill()
    text = output.read_text()
    if "at graph width 16 (was 24)" not in text or "deferred" in text:
        raise RuntimeError(f"the retried rebuild did not report only its width change: {text}")
    after = assert_rebuilt(cluster, "race-retry", before)
    lines = daemon_log.read_text()[daemon_offset:]
    if "[page_rebuild_discard]" not in lines or "[page_rebuild_commit]" not in lines:
        raise RuntimeError("the daemon did not see one discarded and one committed rebuild")
    assert_knn(cluster, "after-race", (1225.25, 1300.25))

    # Twice: a snapshot holds the second batch of deletes through the first
    # VACUUM, so each attempt sees its own generation change.
    execute(cluster, "race2-alter", f"ALTER INDEX {INDEX} SET (graph_degree = 24)")
    execute(cluster, "race2-delete-first", f"DELETE FROM {TABLE} WHERE id BETWEEN 1300 AND 1359 AND id % 3 = 0")
    with subprocess.Popen(["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-d", DB], env=cluster.env,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as holder:
        holder.stdin.write("BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT 1;\n")
        holder.stdin.flush()
        if not select.select([holder.stdout], [], [], 30)[0] or holder.stdout.readline().strip() != "1":
            raise RuntimeError("the holder session did not take its snapshot")
        execute(cluster, "race2-delete-second", f"DELETE FROM {TABLE} WHERE id BETWEEN 1360 AND 1419 AND id % 3 = 0")
        offset = cluster.log.stat().st_size
        process, output, log = background_compact(cluster, "race-twice", 2)
        try:
            wait_paused(cluster, offset, 1, process)
            vacuum(cluster, "race2-vacuum-first", rebuild=False)
            wait_paused(cluster, offset, 2, process)
            holder.communicate("COMMIT;\n", timeout=15)
            vacuum(cluster, "race2-vacuum-second", rebuild=False)
            if process.wait(timeout=180) != 0:
                raise RuntimeError(f"pg_cuvs_compact failed: {output.read_text()}")
        finally:
            log.close()
            if process.poll() is None:
                process.kill()
    text = output.read_text()
    if "deferred because the index changed during the rebuild" not in text or "graph width" in text:
        raise RuntimeError(f"two discarded rebuilds did not report only a NOTICE: {text}")
    head = meta(cluster)
    if (head["base_nonce"], head["compact_count"], head["dead_slots"]) != \
            (after["base_nonce"], after["compact_count"], 40):
        raise RuntimeError(f"discarded rebuilds changed the base: {head | {'raw': None}}")
    # Probe away from the 40 dead slots the discarded rebuilds left behind.
    assert_knn(cluster, "after-discards", (1700.25, 1900.25))
    output = compact(cluster, "race-cleanup")
    if "at graph width 24 (was 16)" not in output:
        raise RuntimeError(f"the next call did not rebuild: {output}")
    assert_rebuilt(cluster, "race-cleanup", head)
    print("PASS a VACUUM before publication discards the candidate", flush=True)


def check_restart(cluster, binary, created):
    head = meta(cluster)
    db = fold_query(cluster, DB, "restart-db", "SELECT oid FROM pg_database WHERE datname=current_database()")
    oid = fold_query(cluster, DB, "restart-oid", f"SELECT '{INDEX}'::regclass::oid")
    incarnation = cluster.indexdir / f"{db}_{oid}" / f"{head['index_nonce']:016x}"
    current = incarnation / f"{head['base_nonce']:016x}"
    original = incarnation / f"{created['base_nonce']:016x}"
    if not (current / "manifest").is_file():
        raise RuntimeError("the rebuilt base was not checkpointed before publication")
    with cluster.daemon(binary, "rebuild-restart", overlay_host_bytes=1 << 30):
        log = cluster.logs / "daemon-rebuild-restart.log"
        wanted = f"index={oid} nonce={head['base_nonce']:016x} mode=checkpoint"
        wait_for(lambda: wanted in log.read_text(), "recovery did not restore the rebuilt base", 120)
        for line in log.read_text().splitlines():
            if "[page_recovery] " in line and f"index={oid} " in line and wanted not in line:
                raise RuntimeError(f"recovery adopted another graph: {line}")
        assert_knn(cluster, "after-restart", (1500.25, 2405.25))
        # Reconciliation lists the checkpoints of replaced bases as foreign.
        wait_for(lambda: not original.exists(),
                 "reconciliation kept the checkpoint of the replaced CREATE INDEX base", 120)
        if not (current / "manifest").is_file():
            raise RuntimeError("reconciliation removed the current base's checkpoint")
    print("PASS daemon restart recovers the rebuilt base and prunes the replaced one", flush=True)


def check(cluster, binary):
    with cluster.daemon(binary, "rebuild", overlay_host_bytes=1 << 30):
        created = setup(cluster)
        check_dead_slots(cluster)
        check_vacuum(cluster)
        check_width(cluster)
        check_old_snapshot(cluster)
        check_race(cluster, cluster.logs / "daemon-rebuild.log")
    check_restart(cluster, binary, created)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pg_config", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("logs", type=Path)
    args = parser.parse_args()
    args.logs.mkdir(parents=True, exist_ok=True)
    bindir = subprocess.check_output([args.pg_config, "--bindir"], text=True).strip()
    with tempfile.TemporaryDirectory(prefix="compact-rebuild-", dir="/tmp") as work:
        cluster = Cluster(Path(work) / "rebuild", bindir, args.logs.resolve())
        cluster.start()
        try:
            check(cluster, args.daemon.resolve())
        finally:
            cluster.stop()
    print("PASS native page-format compaction rebuild")


if __name__ == "__main__":
    main()
