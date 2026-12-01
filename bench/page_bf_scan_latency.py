#!/usr/bin/env python3
"""End-to-end Index Scan latency of a folded page-format CAGRA index in
cuvs.search_mode=brute_force, before and after the overlay BF claim fix.

Run the same command against each installed build (extension and daemon
restarted between runs). Each run creates a fresh database from a seeded
random corpus, so both builds measure the same data and queries:

  1. load --rows x --dim vectors, CREATE INDEX ... USING cagra
  2. insert --fold-rows rows and call pg_cuvs_compact() until the metapage
     reports them folded, then wait until a cagra-mode Index Scan is served
     by the daemon (the folded graph is registered)
  3. optionally insert --pending-rows rows that stay pending
  4. in brute_force mode: one first query, then up to --bf-wait seconds of
     Index Scans while polling pg_cuvs_index_status() for the BF copy
     (n_slots * (dim * 4|2 + 4) bytes), --warmup queries, and --queries
     measured queries
  5. compare --verify measured queries with an exact heap ORDER BY

Latency is client-side wall time around execute() + fetchall() of
`SELECT id FROM t ORDER BY v <-> '<literal>' LIMIT --limit` on one
connection, with cuvs.k = --k. After each timed query an untimed
pg_cuvs_last_search_k() call records whether the scan was answered by the
daemon (gpu) or by exact heap search (exact).

Requires a CUVS_PAGE_FORMAT=1 build with native folding
(PGCUVS_BETA3A_GPU_FOLD=1), a running daemon started with a nonzero
--page-overlay-host-bytes (the fold supply is refused without one), a
superuser connection (pageinspect get_raw_page), and the Python packages
psycopg (3) and numpy.

Outputs <out>/<label>-summary.json and <out>/<label>-queries.tsv.
"""

import argparse
import json
import math
import os
import platform
import struct
import sys
import time

import numpy as np
import psycopg
from psycopg import conninfo

TABLE = "bf_scan"
INDEX = "bf_scan_cagra"


def log(message):
    print(f"[{time.strftime('%H:%M:%S')}] {message}", flush=True)


def literal(vector):
    return "[" + ",".join(repr(float(x)) for x in vector.tolist()) + "]"


def copy_rows(conn, first_id, vectors):
    """Binary COPY: pgvector's binary input is int16 dim, int16 unused, float4[dim]."""
    n, dim = vectors.shape
    row = np.dtype([("fields", ">i2"), ("id_len", ">i4"), ("id", ">i4"),
                    ("v_len", ">i4"), ("dim", ">i2"), ("unused", ">i2"), ("v", ">f4", (dim,))])
    chunk = 50_000
    with conn.cursor().copy(f"COPY {TABLE} (id, v) FROM STDIN WITH (FORMAT BINARY)") as copy:
        copy.write(b"PGCOPY\n\xff\r\n\x00" + struct.pack(">ii", 0, 0))
        for start in range(0, n, chunk):
            part = vectors[start:start + chunk]
            rows = np.zeros(len(part), dtype=row)
            rows["fields"] = 2
            rows["id_len"] = 4
            rows["id"] = np.arange(first_id + start, first_id + start + len(part), dtype=np.int64)
            rows["v_len"] = 4 + 4 * dim
            rows["dim"] = dim
            rows["v"] = part
            copy.write(rows.tobytes())
        copy.write(struct.pack(">h", -1))


def json_text(value):
    """Text columns can arrive as bytes; write them as strings."""
    if isinstance(value, (bytes, bytearray, memoryview)):
        return bytes(value).split(b"\0", 1)[0].decode("utf-8", "replace")
    raise TypeError(f"{type(value).__name__} is not JSON serializable")


def scalar(conn, sql, params=None):
    row = conn.execute(sql, params).fetchone()
    return None if row is None else row[0]


def metapage(conn):
    raw = bytes.fromhex(scalar(conn, f"SELECT encode(get_raw_page('{INDEX}', 0), 'hex')"))
    keys = ("index_nonce", "base_nonce", "graph_nonce", "n_slots", "folded", "base_slots")
    return dict(zip(keys, struct.unpack_from("=6Q", raw, 48)))


def page_status(conn):
    row = conn.execute(f"""
        SELECT hits, vram_bytes FROM pg_cuvs_index_status()
        WHERE index_oid = '{INDEX}'::regclass AND kind = 'page_cagra' AND state = 'resident'
    """).fetchall()
    if len(row) != 1:
        return None
    return {"hits": int(row[0][0]), "vram_bytes": int(row[0][1])}


def fold(conn, target, timeout):
    notices = []
    conn.add_notice_handler(lambda diag: notices.append(diag.message_primary or ""))
    deadline = time.monotonic() + timeout
    calls = 0
    while True:
        notices.clear()
        conn.execute(f"SELECT pg_cuvs_compact('{INDEX}')")
        calls += 1
        meta = metapage(conn)
        # A publication whose daemon ACK is pending leaves the new graph a
        # FOLD_READY candidate, which no scan claims a copy for. Call again
        # until the ACK has been retried.
        if meta["folded"] >= target and not any("acknowledgment pending" in n for n in notices):
            return meta, calls
        if any("overlay host budget is full" in n for n in notices):
            raise SystemExit(f"fold cannot proceed: {notices}. The daemon's --page-overlay-host-bytes "
                             "defaults to 0; restart it with a budget, e.g. 8589934592.")
        if any("requires an existing base" in n for n in notices):
            raise SystemExit(f"fold cannot proceed: {notices}")
        if time.monotonic() > deadline:
            raise SystemExit(f"fold did not reach {target} positions in {timeout}s: {meta}, {notices}")
        time.sleep(0.5)


def set_session(conn, mode, precision, k):
    for sql in ("SET enable_seqscan = off", "SET max_parallel_workers_per_gather = 0", "SET jit = off",
                "SET cuvs.cpu_hnsw_fallback = off", f"SET cuvs.search_mode = {mode}",
                f"SET cuvs.bf_precision = {precision}", f"SET cuvs.k = {k}"):
        conn.execute(sql)


def timed(conn, sql):
    start = time.perf_counter_ns()
    rows = conn.execute(sql).fetchall()
    elapsed = time.perf_counter_ns() - start
    path = "exact" if scalar(conn, "SELECT pg_cuvs_last_search_k()") is None else "gpu"
    return elapsed / 1000.0, path, [r[0] for r in rows]


def percentile(sorted_values, q):
    if not sorted_values:
        return None
    rank = q / 100.0 * (len(sorted_values) - 1)
    low = math.floor(rank)
    high = math.ceil(rank)
    return sorted_values[low] + (sorted_values[high] - sorted_values[low]) * (rank - low)


def stats(latencies_us):
    values = sorted(latencies_us)
    if not values:
        return {"count": 0}
    to_ms = lambda us: round(us / 1000.0, 4)
    return {"count": len(values), "mean_ms": to_ms(sum(values) / len(values)),
            "p50_ms": to_ms(percentile(values, 50)), "p95_ms": to_ms(percentile(values, 95)),
            "p99_ms": to_ms(percentile(values, 99)), "min_ms": to_ms(values[0]),
            "max_ms": to_ms(values[-1])}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dsn", default="dbname=postgres", help="libpq connection string for an admin database")
    parser.add_argument("--db", default="pg_cuvs_bf_scan", help="database to drop and recreate")
    parser.add_argument("--label", required=True, help="build label, e.g. main-7a7aabde or fix")
    parser.add_argument("--out", default="/tmp/page_bf_scan", help="output directory")
    parser.add_argument("--rows", type=int, default=100_000)
    parser.add_argument("--dim", type=int, default=128)
    parser.add_argument("--fold-rows", type=int, default=1000,
                        help="rows folded into the graph; >= 100 under the default fold policy")
    parser.add_argument("--pending-rows", type=int, default=0, help="rows left pending after the fold")
    parser.add_argument("--k", type=int, default=10, help="cuvs.k")
    parser.add_argument("--limit", type=int, default=10, help="SQL LIMIT")
    parser.add_argument("--precision", choices=("float32", "float16"), default="float32",
                        help="cuvs.bf_precision")
    parser.add_argument("--queries", type=int, default=500, help="measured queries")
    parser.add_argument("--warmup", type=int, default=20, help="unreported queries after the BF wait")
    parser.add_argument("--bf-wait", type=float, default=60.0,
                        help="seconds of Index Scans to wait for the BF copy (a build without the fix times out)")
    parser.add_argument("--fold-timeout", type=float, default=600.0)
    parser.add_argument("--verify", type=int, default=20, help="measured queries to compare with heap order")
    parser.add_argument("--seed", type=int, default=20261130)
    args = parser.parse_args()
    if args.limit > args.k:
        log(f"warning: LIMIT {args.limit} > cuvs.k {args.k}; a GPU scan returns at most {args.k} rows")

    os.makedirs(args.out, exist_ok=True)
    rng = np.random.default_rng(args.seed)
    base = rng.standard_normal((args.rows, args.dim), dtype=np.float32)
    folded_rows = rng.standard_normal((args.fold_rows, args.dim), dtype=np.float32)
    pending_rows = rng.standard_normal((args.pending_rows, args.dim), dtype=np.float32)
    queries = rng.standard_normal((1 + args.warmup + args.queries, args.dim), dtype=np.float32)
    scans = [f"SELECT id FROM {TABLE} ORDER BY v <-> '{literal(q)}' LIMIT {args.limit}" for q in queries]

    with psycopg.connect(args.dsn, autocommit=True) as admin:
        admin.execute(f'DROP DATABASE IF EXISTS "{args.db}"')
        admin.execute(f'CREATE DATABASE "{args.db}"')
    conn = psycopg.connect(conninfo.make_conninfo(args.dsn, dbname=args.db), autocommit=True)
    conn.execute("CREATE EXTENSION vector")
    conn.execute("CREATE EXTENSION pg_cuvs")
    conn.execute("CREATE EXTENSION pageinspect")
    meta_info = {
        "server_version": scalar(conn, "SHOW server_version"),
        "pg_cuvs_version": scalar(conn, "SELECT extversion FROM pg_extension WHERE extname = 'pg_cuvs'"),
        "client_host": platform.node(),
    }
    try:
        meta_info["gpu_name"] = scalar(conn, "SELECT gpu_name FROM pg_cuvs_hw_profile() LIMIT 1")
    except psycopg.Error:
        meta_info["gpu_name"] = None

    conn.execute(f"CREATE TABLE {TABLE} (id integer PRIMARY KEY, v vector({args.dim}))")
    started = time.monotonic()
    copy_rows(conn, 1, base)
    log(f"loaded {args.rows} x {args.dim} in {time.monotonic() - started:.1f}s")
    started = time.monotonic()
    conn.execute(f"CREATE INDEX {INDEX} ON {TABLE} USING cagra (v vector_l2_ops)")
    build_s = time.monotonic() - started
    log(f"built {INDEX} in {build_s:.1f}s")
    initial = metapage(conn)
    if page_status(conn) is None or initial["folded"] != 0 or initial["n_slots"] != args.rows:
        raise SystemExit(f"expected a resident page-format graph without folds: {initial}, "
                         f"{page_status(conn)}; is this a CUVS_PAGE_FORMAT=1 build?")

    copy_rows(conn, args.rows + 1, folded_rows)
    started = time.monotonic()
    meta, compact_calls = fold(conn, args.fold_rows, args.fold_timeout)
    fold_s = time.monotonic() - started
    log(f"folded {meta['folded']} positions in {fold_s:.1f}s ({compact_calls} pg_cuvs_compact calls)")

    # The folded generation must be registered before brute_force is measured.
    set_session(conn, "cagra", args.precision, args.k)
    deadline = time.monotonic() + 120
    while timed(conn, scans[0])[1] != "gpu":
        if time.monotonic() > deadline:
            raise SystemExit("a cagra-mode Index Scan was not served by the daemon after the fold")
        time.sleep(0.2)
    if args.pending_rows:
        copy_rows(conn, args.rows + args.fold_rows + 1, pending_rows)
    meta = metapage(conn)

    width = 4 if args.precision == "float32" else 2
    copy_bytes = meta["n_slots"] * (args.dim * width + 4)
    set_session(conn, "brute_force", args.precision, args.k)
    status_before = page_status(conn)
    if status_before is None:
        raise SystemExit(f"{INDEX} has no single resident page_cagra row in pg_cuvs_index_status()")
    records = []

    latency, path, _ = timed(conn, scans[0])
    records.append(("first", 0, latency, path))
    log(f"first query {latency / 1000:.2f} ms via {path}")

    target = status_before["vram_bytes"] + copy_bytes
    wait_started = time.monotonic()
    wait_scans = 0
    status = page_status(conn)
    if status is None:
        raise SystemExit(f"{INDEX} left pg_cuvs_index_status() after the first query")
    while status["vram_bytes"] < target and time.monotonic() - wait_started < args.bf_wait:
        latency, path, _ = timed(conn, scans[0])
        wait_scans += 1
        records.append(("bf_wait", wait_scans, latency, path))
        time.sleep(0.1)
        status = page_status(conn)
        if status is None:
            raise SystemExit(f"{INDEX} left pg_cuvs_index_status() during the BF wait")
    bf_ready = status["vram_bytes"] >= target
    wait_s = time.monotonic() - wait_started
    log(f"BF copy {'ready' if bf_ready else 'NOT ready'} after {wait_s:.1f}s and {wait_scans} index scans "
        f"(vram_bytes {status_before['vram_bytes']} -> {status['vram_bytes']}, copy {copy_bytes})")

    for i in range(args.warmup):
        latency, path, _ = timed(conn, scans[1 + i])
        records.append(("warmup", i, latency, path))
    measured = []
    results = []
    for i in range(args.queries):
        latency, path, ids = timed(conn, scans[1 + args.warmup + i])
        records.append(("measure", i, latency, path))
        measured.append((latency, path))
        results.append(ids)
    status_after = page_status(conn) or {"hits": None, "vram_bytes": None}

    order_match = set_match = 0
    verify = min(args.verify, args.queries)
    conn.execute("SET enable_seqscan = on")
    for i in range(verify):
        q = queries[1 + args.warmup + i]
        heap = [r[0] for r in conn.execute(
            f"SELECT id FROM {TABLE} ORDER BY (v <-> '{literal(q)}') + 0::float8, id LIMIT {args.limit}")]
        order_match += heap == results[i]
        set_match += set(heap) == set(results[i])

    paths = {p: sum(1 for _, path in measured if path == p) for p in ("gpu", "exact")}
    summary = {
        "label": args.label,
        "config": {k: getattr(args, k) for k in ("rows", "dim", "fold_rows", "pending_rows", "k", "limit",
                                                 "precision", "queries", "warmup", "bf_wait", "seed")},
        "environment": meta_info,
        "index": {"build_s": round(build_s, 2), "fold_s": round(fold_s, 2), "compact_calls": compact_calls,
                  "n_slots": meta["n_slots"], "folded": meta["folded"], "base_slots": meta["base_slots"]},
        "bf_copy": {"expected_bytes": copy_bytes, "vram_before": status_before["vram_bytes"],
                    "vram_after_wait": status["vram_bytes"], "vram_after_measure": status_after["vram_bytes"],
                    "ready_after_wait": bf_ready, "wait_s": round(wait_s, 2), "wait_scans": wait_scans},
        "first_query": {"latency_ms": round(records[0][2] / 1000.0, 4), "path": records[0][3]},
        "measure": stats([lat for lat, _ in measured]),
        "measure_paths": paths,
        "measure_by_path": {p: stats([lat for lat, path in measured if path == p]) for p in paths if paths[p]},
        "daemon_hits": {"before": status_before["hits"], "after": status_after["hits"]},
        "verify": {"queries": verify, "order_match": order_match, "set_match": set_match},
    }
    with open(os.path.join(args.out, f"{args.label}-queries.tsv"), "w") as tsv:
        tsv.write("label\tphase\tseq\tlatency_us\tpath\n")
        for phase, seq, latency, path in records:
            tsv.write(f"{args.label}\t{phase}\t{seq}\t{latency:.1f}\t{path}\n")
    with open(os.path.join(args.out, f"{args.label}-summary.json"), "w") as out:
        json.dump(summary, out, indent=2, sort_keys=True, default=json_text)
        out.write("\n")
    json.dump(summary, sys.stdout, indent=2, sort_keys=True, default=json_text)
    print()
    conn.close()


if __name__ == "__main__":
    main()
