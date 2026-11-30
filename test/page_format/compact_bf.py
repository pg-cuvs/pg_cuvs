"""Hold a page-format brute-force copy across a compaction rebuild on Linux.

Use the native fold build with CUVS_TEST_HOOKS (CUVS_PAGE_FORMAT=1
PGCUVS_BETA3A_GPU_FOLD=1) and the matching daemon, as compact_rebuild.py
does. The daemon holds every page BF copy at CUVS_TEST_PAGE_BF_ALLOC_FIFO
before it allocates. A copy of the CREATE INDEX graph waits there while
VACUUM rebuilds the graph and publishes the new base, which retires the old
graph. Then:

- the released copy is discarded, and the rebuilt graph does not receive it;
- searches of the rebuilt graph are answered from the heap until its own copy
  exists, and that copy has the rebuilt graph's slot count;
- the daemon answers from that copy with the row the heap names.

The index's page_cagra row of pg_cuvs_index_status() shows both: its bytes
are the graph plus its copies, and its hits count the searches the daemon
answered rather than the exact heap search.

A second cluster folds an inserted row with pg_cuvs_compact (the daemon has
an overlay host budget, which the fold supply needs): the first search of the
folded graph uses the heap, and its copy has the folded graph's 257 rows.

A third cluster runs with cuvs.page_resident_search = on, where a fold keeps
the replaced graph as an ancestor for older snapshots. pg_stat_gpu_cache must
count the ancestor's copy in bf_vram_mb until a resident scan whose horizon
has passed the fold prunes the ancestor.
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
TABLE = "bf_rows"
INDEX = "bf_rows_idx"
PROBE = "[32,0,0,0,0,0,0,0]"
ROW_BYTES = 8 * 4 + 4  # an FP32 vector of the copy and its norm


def execute(cluster, label, sql):
    cluster.sql(DB, label, "-qAt", "-c", sql)


def page_row(cluster, label, index=INDEX):
    """Return the index's page graph rows, their bytes and their hits."""
    out = fold_query(cluster, DB, label, f"""
        SELECT count(*) || '|' || coalesce(max(vram_bytes), 0) || '|' || coalesce(max(hits), 0)
        FROM pg_cuvs_index_status()
        WHERE index_oid = '{index}'::regclass AND kind = 'page_cagra';
    """)
    return tuple(int(value) for value in out.split("|"))


def pending(cluster, label):
    return int(fold_query(cluster, DB, label,
                          "SELECT pending_bytes FROM pg_cuvs_memory_status() WHERE gpu = 0;"))


def search(cluster, label, table=TABLE, index=INDEX, probe=PROBE):
    """Return the id and distance one brute-force search finds, and whether
    the daemon answered it rather than the exact heap search."""
    rows, _, hits = page_row(cluster, f"{label}-before", index)
    found = fold_query(cluster, DB, label, f"""
        SET cuvs.search_mode = 'brute_force';
        SET cuvs.bf_precision = 'float32';
        SELECT t.id || '|' || b.distance
        FROM pg_cuvs_batch_search('{table}', ARRAY['{probe}']::vector[], 1) b
        JOIN {table} t ON t.ctid = b.ctid;
    """)
    after_rows, _, after_hits = page_row(cluster, f"{label}-after", index)
    if "|" not in found:
        raise RuntimeError(f"{label}: the search returned no row")
    if rows != 1 or after_rows != 1 or after_hits - hits not in (0, 1):
        raise RuntimeError(f"{label}: expected one page graph, found {rows} with {hits} hits, "
                           f"then {after_rows} with {after_hits} hits")
    found_id, distance = found.split("|")
    return found_id, distance, after_hits == hits + 1


def open_gate(gate, daemon, timeout=10):
    """Open the writer once a copy waits at the gate; closing it releases the copy."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            return os.open(gate, os.O_WRONLY | os.O_NONBLOCK)
        except OSError as exc:
            if exc.errno != errno.ENXIO:
                raise
        if daemon.poll() is not None:
            raise RuntimeError("the daemon exited")
        time.sleep(0.025)
    return None


def wait_for(check, label, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if check():
            return
        time.sleep(0.1)
    raise RuntimeError(label)


def check(cluster, gate, daemon):
    execute(cluster, "setup", f"""
        CREATE EXTENSION vector;
        CREATE EXTENSION pg_cuvs;
        CREATE TABLE {TABLE} (id integer, v vector(8)) WITH (autovacuum_enabled = off);
        INSERT INTO {TABLE}
        SELECT i, ('[' || i || ',0,0,0,0,0,0,0]')::vector FROM generate_series(1, 256) i;
    """)
    execute(cluster, "create-index", f"CREATE INDEX {INDEX} ON {TABLE} USING cagra (v vector_l2_ops)")
    rows, _, hits = page_row(cluster, "created")
    if (rows, hits) != (1, 0):
        raise RuntimeError(f"CREATE INDEX left {rows} page graphs with {hits} hits")

    # The first search misses. The daemon replies from the heap and starts a
    # copy of the CREATE INDEX graph, which stops at the gate.
    found = search(cluster, "old-miss")
    if found != ("32", "0", False):
        raise RuntimeError(f"first search of the CREATE INDEX graph returned {found}")
    writer = open_gate(gate, daemon)
    if writer is None:
        raise RuntimeError("the CREATE INDEX graph's copy did not reach the gate")
    try:
        if pending(cluster, "old-held") <= 0:
            raise RuntimeError("no BF reservation while the copy waits at the gate")
        execute(cluster, "delete", f"DELETE FROM {TABLE} WHERE id = 1")
        execute(cluster, "vacuum", f"VACUUM (INDEX_CLEANUP ON) {TABLE}")
        rebuilt_rows, rebuilt_bytes, rebuilt_hits = page_row(cluster, "rebuilt")
        if (rebuilt_rows, rebuilt_hits) != (1, 0):
            raise RuntimeError(f"VACUUM left {rebuilt_rows} page graphs with {rebuilt_hits} hits; "
                               "the rebuilt graph did not replace the CREATE INDEX graph")
        # The held copy still owns the daemon's only BF build, so the new
        # graph cannot start its own and the search stays on the heap.
        found = search(cluster, "new-while-held")
        if found != ("32", "0", False):
            raise RuntimeError(f"search of the rebuilt graph while the old copy waits returned {found}")
    finally:
        os.close(writer)

    wait_for(lambda: pending(cluster, "old-released") == 0,
             "the released copy of the replaced graph kept its reservation")
    after = page_row(cluster, "old-discarded")
    if after != (1, rebuilt_bytes, 0):
        raise RuntimeError(f"after the old copy finished the rebuilt graph has {after}, "
                           f"expected (1, {rebuilt_bytes}, 0): a copy of the replaced graph "
                           "reached the rebuilt graph")
    print("PASS a copy of the replaced graph is discarded when it finishes", flush=True)

    # The rebuilt graph's own copy: a heap answer, then 255 slots of copy.
    found = search(cluster, "new-miss")
    if found != ("32", "0", False):
        raise RuntimeError(f"first search of the rebuilt graph returned {found}")
    for attempt in range(20):
        writer = open_gate(gate, daemon, timeout=1.5)
        if writer is not None:
            os.close(writer)
            break
        # A deferred copy is asked for again by the next miss.
        search(cluster, f"new-retry-{attempt}")
    else:
        raise RuntimeError("the rebuilt graph's copy never reached the gate")
    target = rebuilt_bytes + 255 * ROW_BYTES
    wait_for(lambda: page_row(cluster, "new-copy")[1] == target,
             f"the rebuilt graph did not get a 255-row copy ({target} bytes)")
    found = search(cluster, "new-hit")
    if found != ("32", "0", True):
        raise RuntimeError(f"search of the rebuilt graph's copy returned {found}")
    if pending(cluster, "new-done") != 0:
        raise RuntimeError("a completed copy left a BF reservation")
    print("PASS the rebuilt graph answers from its own copy", flush=True)


FOLD_TABLE = "bf_fold"
FOLD_INDEX = "bf_fold_idx"
FOLD_PROBE = "[0,0,0,0,0,0,0,0]"


def copy_of(cluster, label, graph_bytes, rows):
    """Wait until the graph holds a copy of `rows` rows; a miss asks again."""
    target = graph_bytes + rows * ROW_BYTES

    def ready():
        if page_row(cluster, f"{label}-bytes", FOLD_INDEX)[1] == target:
            return True
        search(cluster, f"{label}-retry", FOLD_TABLE, FOLD_INDEX, FOLD_PROBE)
        return False

    wait_for(ready, f"{label}: no {rows}-row copy ({target} bytes)")


def check_fold(cluster):
    """A fold replaces the graph; the folded graph gets its own copy."""
    execute(cluster, "fold-setup", f"""
        CREATE EXTENSION vector;
        CREATE EXTENSION pg_cuvs;
        CREATE TABLE {FOLD_TABLE} (id integer, v vector(8)) WITH (autovacuum_enabled = off);
        INSERT INTO {FOLD_TABLE}
        SELECT i, ('[' || i || ',0,0,0,0,0,0,0]')::vector FROM generate_series(1, 256) i;
    """)
    execute(cluster, "fold-index", f"CREATE INDEX {FOLD_INDEX} ON {FOLD_TABLE} USING cagra (v vector_l2_ops)")
    _, base_bytes, _ = page_row(cluster, "fold-created", FOLD_INDEX)

    # Give the CREATE INDEX graph a 256-row copy, which lacks the row below.
    found = search(cluster, "fold-base-miss", FOLD_TABLE, FOLD_INDEX, FOLD_PROBE)
    if found != ("1", "1", False):
        raise RuntimeError(f"first search of the CREATE INDEX graph returned {found}")
    copy_of(cluster, "fold-base-copy", base_bytes, 256)
    found = search(cluster, "fold-base-hit", FOLD_TABLE, FOLD_INDEX, FOLD_PROBE)
    if found != ("1", "1", True):
        raise RuntimeError(f"search of the CREATE INDEX graph's copy returned {found}")

    # The new row is the unique exact match. While it is pending, the whole
    # search uses the heap although the graph has a copy.
    execute(cluster, "fold-insert", f"INSERT INTO {FOLD_TABLE} VALUES (0, '{FOLD_PROBE}')")
    found = search(cluster, "fold-pending", FOLD_TABLE, FOLD_INDEX, FOLD_PROBE)
    if found != ("0", "0", False):
        raise RuntimeError(f"search with the row pending returned {found}")

    output = (cluster.logs / f"{cluster.data.parent.name}-fold-compact.log")
    execute(cluster, "fold-compact", f"SELECT pg_cuvs_compact('{FOLD_INDEX}')")
    rows, folded_bytes, hits = page_row(cluster, "fold-folded", FOLD_INDEX)
    if (rows, hits) != (1, 0) or folded_bytes == base_bytes + 256 * ROW_BYTES:
        raise RuntimeError(f"pg_cuvs_compact did not fold with an overlay budget: {rows} graphs, "
                           f"{folded_bytes} bytes, {hits} hits; {output.read_text()!r}")

    # The folded graph has no copy: a heap answer, then a 257-row copy.
    found = search(cluster, "fold-miss", FOLD_TABLE, FOLD_INDEX, FOLD_PROBE)
    if found != ("0", "0", False):
        raise RuntimeError(f"first search of the folded graph returned {found}")
    copy_of(cluster, "fold-copy", folded_bytes, 257)
    found = search(cluster, "fold-hit", FOLD_TABLE, FOLD_INDEX, FOLD_PROBE)
    if found != ("0", "0", True):
        raise RuntimeError(f"search of the folded graph's copy returned {found}")
    print("PASS a fold replaces the copy with one of the 257-row folded graph", flush=True)


HISTORY_TABLE = "bf_history"
HISTORY_INDEX = "bf_history_idx"
HISTORY_DIM = 128
HISTORY_ROWS = 8000
HISTORY_COPY_MB = HISTORY_ROWS * (HISTORY_DIM * 4 + 4) // (1 << 20)  # 3 MiB, whole


def history_vector(x):
    return f"(ARRAY[{x}::real] || array_fill(0::real, ARRAY[{HISTORY_DIM - 1}]))::vector"


def cache(cluster, label):
    """Return vram_used_mb and bf_vram_mb of GPU 0."""
    out = fold_query(cluster, DB, label, """
        SELECT vram_used_mb || '|' || bf_vram_mb FROM pg_stat_gpu_cache WHERE gpu_device_id = 0;
    """)
    return tuple(int(value) for value in out.split("|"))


def history_rows(cluster, label):
    out = fold_query(cluster, DB, label, f"""
        SELECT count(*) || '|' || coalesce(max(hits), 0) FROM pg_cuvs_index_status()
        WHERE index_oid = '{HISTORY_INDEX}'::regclass AND kind = 'page_cagra';
    """)
    return tuple(int(value) for value in out.split("|"))


def check_ancestor(cluster):
    execute(cluster, "history-setup", f"""
        CREATE EXTENSION vector;
        CREATE EXTENSION pg_cuvs;
        CREATE TABLE {HISTORY_TABLE} (id integer, v vector({HISTORY_DIM}))
            WITH (autovacuum_enabled = off);
        INSERT INTO {HISTORY_TABLE}
        SELECT i, {history_vector('i')} FROM generate_series(1, {HISTORY_ROWS}) i;
    """)
    execute(cluster, "history-index",
            f"CREATE INDEX {HISTORY_INDEX} ON {HISTORY_TABLE} USING cagra (v vector_l2_ops)")
    bf_search = f"""
        SET cuvs.search_mode = 'brute_force';
        SET cuvs.bf_precision = 'float32';
        SELECT count(*) FROM pg_cuvs_batch_search('{HISTORY_TABLE}', ARRAY[{history_vector(32)}], 1);
    """

    def copied():
        if cache(cluster, "history-copy")[1] >= HISTORY_COPY_MB:
            return True
        fold_query(cluster, DB, "history-copy-search", bf_search)  # a miss asks for the copy
        return False

    wait_for(copied, "the CREATE INDEX graph did not get its brute-force copy")

    # Under resident search the fold keeps the CREATE INDEX graph, with its
    # copy, as an ancestor. No brute-force search runs on the new graph.
    execute(cluster, "history-insert", f"INSERT INTO {HISTORY_TABLE} VALUES (0, {history_vector(0)})")
    execute(cluster, "history-fold", f"SELECT pg_cuvs_compact('{HISTORY_INDEX}')")
    rows, hits = history_rows(cluster, "history-folded")
    if (rows, hits) != (1, 0):
        raise RuntimeError(f"the fold left {rows} registered page graphs with {hits} hits")
    folded = cache(cluster, "history-folded-cache")

    # A resident scan in a new transaction reports a horizon past the fold,
    # and the daemon prunes the ancestor.
    scan = f"""
        SET enable_seqscan = off;
        SET cuvs.search_mode = 'cagra';
        SELECT id FROM {HISTORY_TABLE} ORDER BY v <-> {history_vector(32)} LIMIT 1;
    """
    deadline = time.monotonic() + 30
    while True:
        fold_query(cluster, DB, "history-prune-scan", scan)
        pruned = cache(cluster, "history-pruned-cache")
        if (pruned[1] == 0 and folded[0] - pruned[0] >= HISTORY_COPY_MB) or \
                time.monotonic() >= deadline:
            break
        time.sleep(0.1)
    if folded[0] - pruned[0] < HISTORY_COPY_MB:
        raise RuntimeError(f"fixture: vram_used_mb went from {folded[0]} to {pruned[0]}; the fold "
                           "did not keep its parent as an ancestor, or the scan did not prune it")
    if folded[1] < HISTORY_COPY_MB:
        raise RuntimeError(f"bf_vram_mb was {folded[1]} with the ancestor's copy resident, "
                           f"expected at least {HISTORY_COPY_MB}")
    if pruned[1] != 0:
        raise RuntimeError(f"bf_vram_mb was {pruned[1]} after the ancestor was pruned")
    print("PASS bf_vram_mb counts an ancestor's copy until the ancestor is pruned", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pg_config", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("logs", type=Path)
    args = parser.parse_args()
    args.logs.mkdir(parents=True, exist_ok=True)
    bindir = subprocess.check_output([args.pg_config, "--bindir"], text=True).strip()
    with tempfile.TemporaryDirectory(prefix="compact-bf-", dir="/tmp") as work:
        cluster = Cluster(Path(work) / "compact-bf", bindir, args.logs.resolve())
        gate = cluster.data.parent / "bf-alloc.fifo"
        os.mkfifo(gate)
        cluster.start()
        try:
            cluster.env["CUVS_TEST_PAGE_BF_ALLOC_FIFO"] = str(gate)
            with cluster.daemon(args.daemon.resolve(), "compact-bf", overlay_host_bytes=1 << 30) as daemon:
                check(cluster, gate, daemon)
        finally:
            cluster.stop()
        folding = Cluster(Path(work) / "compact-bf-fold", bindir, args.logs.resolve())
        folding.start()
        try:
            with folding.daemon(args.daemon.resolve(), "compact-bf-fold", overlay_host_bytes=1 << 30):
                check_fold(folding)
        finally:
            folding.stop()
        history = Cluster(Path(work) / "compact-bf-history", bindir, args.logs.resolve())
        with (history.data / "postgresql.conf").open("a") as config:
            config.write("cuvs.page_resident_search = 'on'\n")
        history.start()
        try:
            with history.daemon(args.daemon.resolve(), "compact-bf-history", overlay_host_bytes=1 << 30):
                check_ancestor(history)
        finally:
            history.stop()
    print("PASS page-format brute-force copies across a compaction rebuild")


if __name__ == "__main__":
    main()
