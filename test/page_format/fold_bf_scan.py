"""Check that brute-force index scans after a native fold build their BF copy.

Use a disposable PostgreSQL installation with the native page-format fold
extension (CUVS_PAGE_FORMAT=1, PGCUVS_BETA3A_GPU_FOLD=1) and its daemon:

    python3 -B test/page_format/fold_bf_scan.py PG_CONFIG DAEMON LOGS \
        [--resident] [--pending 0|4]

The fixture folds 128 positions into a 512-row base graph and leaves
--pending rows (default 4) pending. A regular Index Scan after a fold uses
the overlay search (or, with --resident, the resident search). With pending
rows the request carries them and the daemon claims at its first graph
lookup; with --pending 0 it carries none and the daemon claims at its second
lookup. Run all four combinations. With cuvs.search_mode=brute_force each
precision's first scan uses exact heap search. Index scans alone must then
build the copy, and a later scan must be answered by the daemon with the
heap order. Exit status: 0 PASS, 1 FAIL, 2 INVALID fixture.
"""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import time

from run import Cluster, fold_query
from fold_product import DAEMON_FOLD_ENV, batch_compact, batch_meta, publish_batch, wait_for_offer


DB = "postgres"
TABLE = "fold_bf"
INDEX = "fold_bf_cagra"
DIM = 32
BASE_ROWS = 512
FOLD_ROWS = 128
K = 4
# x(i) = 3i - 1920 puts row 640, the last folded row, at the origin. With the
# query at x=1 the squared distances 1, 4, 16, 25 belong to rows 640 (folded),
# 641 (pending), 639 (folded) and 642 (pending); without pending rows the
# answer is 640, 639, 638, 637 (1, 16, 49, 100). Every |x| < 2048 is exact in
# FP16, and the neighbours' norms are small enough for exact expanded L2.
QUERY = f"(ARRAY[1::real] || array_fill(0::real, ARRAY[{DIM - 1}]))::vector"
EXPECTED = {0: [640, 639, 638, 637], 4: [640, 641, 639, 642]}
SETTINGS = """
    SET enable_seqscan = off;
    SET max_parallel_workers_per_gather = 0;
    SET cuvs.cpu_hnsw_fallback = off;
    SET cuvs.search_mode = brute_force;
    SET cuvs.bf_precision = {precision};
    SET cuvs.k = {k};
"""
STATUS = f"""
    SELECT coalesce((SELECT hits || ' ' || vram_bytes FROM pg_cuvs_index_status()
                     WHERE index_oid = '{INDEX}'::regclass AND kind = 'page_cagra'
                       AND state = 'resident'), 'missing');
"""
SCAN = f"SELECT array_to_string(ARRAY(SELECT id FROM {TABLE} ORDER BY v <-> {QUERY} LIMIT {K}), ',');"


class Invalid(RuntimeError):
    """The intended fixture could not be established."""


def expect(condition, message):
    if not condition:
        raise AssertionError(message)


def lines(cluster, label, sql, count):
    # The log starts with the echoed command, whose SQL spans several lines.
    cluster.sql(DB, label, "-qAt", "-c", sql)
    return (cluster.logs / f"{cluster.data.parent.name}-{label}.log").read_text().splitlines()[-count:]


def status(text):
    if text == "missing":
        raise Invalid(f"{INDEX} has no resident page graph")
    hits, vram = text.split()
    return int(hits), int(vram)


def scan(cluster, precision, label):
    """One index scan with the daemon's counters read around it."""
    before, ids, path, after = lines(cluster, label, SETTINGS.format(precision=precision, k=K) +
                                     STATUS + SCAN +
                                     "SELECT coalesce(pg_cuvs_last_search_k()::text, 'exact');" +
                                     STATUS, 4)
    return dict(before=status(before), after=status(after),
                ids=[int(i) for i in ids.split(",") if i], path=path)


def setup(cluster, daemon, log_path, pending_rows):
    vector = f"(ARRAY[(3 * i - 1920)::real] || array_fill(0::real, ARRAY[{DIM - 1}]))::vector"
    cluster.sql(DB, "fold-bf-setup", "-c", f"""
        CREATE EXTENSION vector;
        CREATE EXTENSION pg_cuvs;
        CREATE EXTENSION pageinspect;
        CREATE TABLE {TABLE}(id integer PRIMARY KEY, v vector({DIM}));
        INSERT INTO {TABLE} SELECT i, {vector} FROM generate_series(1,{BASE_ROWS}) i;
        CREATE INDEX {INDEX} ON {TABLE} USING cagra(v vector_l2_ops);
    """)
    oid = fold_query(cluster, DB, "fold-bf-oid", f"SELECT '{INDEX}'::regclass::oid")
    before = batch_meta(cluster, INDEX)
    nonce, base, graph, *counts = before
    if not nonce or not base or base != graph or counts != [BASE_ROWS, 0, BASE_ROWS]:
        raise Invalid(f"expected a {BASE_ROWS}-row base graph without folds, got {before}")

    cluster.sql(DB, "fold-bf-insert", "-c", f"""
        INSERT INTO {TABLE} SELECT i, {vector}
        FROM generate_series({BASE_ROWS + 1},{BASE_ROWS + FOLD_ROWS}) i;
    """)
    batch_compact(cluster, "fold-bf-supply", "CAGRA pending rows supplied or already queued", index=INDEX)
    wait_for_offer(daemon, log_path, oid, 1, FOLD_ROWS)
    after = publish_batch(cluster, log_path, oid, before, FOLD_ROWS, index=INDEX)
    if pending_rows:
        cluster.sql(DB, "fold-bf-pending", "-c", f"""
            INSERT INTO {TABLE} SELECT i, {vector}
            FROM generate_series({BASE_ROWS + FOLD_ROWS + 1},{BASE_ROWS + FOLD_ROWS + pending_rows}) i;
        """)
    heap = fold_query(cluster, DB, "fold-bf-heap", f"""
        SELECT array_to_string(ARRAY(SELECT id FROM {TABLE}
            ORDER BY (v <-> {QUERY}) + 0::float8, id LIMIT {K}), ',');
    """)
    if [int(i) for i in heap.split(",")] != EXPECTED[pending_rows]:
        raise Invalid(f"unexpected heap oracle {heap}")
    if after[3] != BASE_ROWS + FOLD_ROWS:
        raise Invalid(f"unexpected folded slot count {after[3]}")
    return after[3]


def check(cluster, daemon, log_path, pending_rows):
    n_slots = setup(cluster, daemon, log_path, pending_rows)
    try:
        measure(cluster, n_slots, EXPECTED[pending_rows])
    except (RuntimeError, ValueError, subprocess.SubprocessError) as err:
        # Past the fixture, a psql error, a lost graph or an unparsable reply
        # is what a broken claim or reply would produce. Report it as FAIL.
        raise AssertionError(f"scan phase error: {err}") from err


def measure(cluster, n_slots, expected):
    for precision, width in (("float32", 4), ("float16", 2)):
        cold = scan(cluster, precision, f"{precision}-cold")
        expect(cold["ids"] == expected, f"{precision} cold scan returned {cold['ids']}, heap {expected}")
        expect(cold["path"] == "exact" and cold["after"][0] == cold["before"][0],
               f"{precision} cold scan was not answered from the heap: {cold}")

        target = cold["before"][1] + n_slots * (DIM * width + 4)
        deadline = time.monotonic() + 30
        attempt = 0
        while True:
            attempt += 1
            probe = scan(cluster, precision, f"{precision}-wait-{attempt}")
            expect(probe["ids"] == expected,
                   f"{precision} scan returned {probe['ids']} while the copy was pending")
            if probe["after"][1] == target:
                break
            expect(time.monotonic() < deadline,
                   f"{precision} index scans did not build the BF copy in {attempt} scans: "
                   f"vram_bytes {probe['after'][1]}, expected {target}")
            time.sleep(0.02)

        warm = scan(cluster, precision, f"{precision}-warm")
        expect(warm["ids"] == expected, f"{precision} warm scan returned {warm['ids']}, heap {expected}")
        expect(warm["path"] != "exact" and int(warm["path"]) >= K and
               warm["after"][0] > warm["before"][0] and warm["before"][1] == target,
               f"{precision} warm scan was not answered by the daemon BF copy: {warm}")
        print(json.dumps({"precision": precision, "cold": cold, "warm": warm,
                          "scans_until_copy": attempt}, sort_keys=True), flush=True)
    reservation = fold_query(cluster, DB, "fold-bf-reservation",
                             "SELECT pending_bytes FROM pg_cuvs_memory_status() WHERE gpu = 0")
    expect(reservation == "0", f"a completed page BF copy left a pending reservation: {reservation}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("pg_config", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("logs", type=Path)
    parser.add_argument("--resident", action="store_true", help="set cuvs.page_resident_search=on")
    parser.add_argument("--pending", type=int, choices=sorted(EXPECTED), default=4,
                        help="rows left pending after the fold")
    args = parser.parse_args()
    case = f"{'resident' if args.resident else 'overlay'}-pending{args.pending}"
    logs = args.logs.resolve()
    logs.mkdir(parents=True, exist_ok=True)
    try:
        bindir = subprocess.check_output([args.pg_config, "--bindir"], text=True).strip()
        with tempfile.TemporaryDirectory(prefix="fold-bf-scan-", dir="/tmp") as work:
            cluster = Cluster(Path(work) / case, bindir, logs)
            for key in DAEMON_FOLD_ENV:
                cluster.env.pop(key, None)
            if args.resident:
                with (cluster.data / "postgresql.conf").open("a") as config:
                    config.write("cuvs.page_resident_search = on\n")
            with cluster.daemon(args.daemon.resolve(), f"fold-bf-{case}", overlay_host_bytes=128 << 20) as daemon:
                cluster.start()
                try:
                    check(cluster, daemon, logs / f"daemon-fold-bf-{case}.log", args.pending)
                finally:
                    cluster.stop()
    except AssertionError as err:
        print(json.dumps({"case": case, "status": "FAIL", "message": str(err)}), flush=True)
        return 1
    except (RuntimeError, OSError, ValueError, subprocess.SubprocessError) as err:
        print(json.dumps({"case": case, "status": "INVALID", "message": str(err)}), flush=True)
        return 2
    print(json.dumps({"case": case, "status": "PASS"}), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
