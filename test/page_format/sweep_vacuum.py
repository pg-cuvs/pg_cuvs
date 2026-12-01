"""Check that the page-format recovery sweep does not hold back VACUUM.

The recovery launcher starts sweep workers per database (before #326, the next
one as soon as the previous one exited); the worker checks every CAGRA index
with the daemon. If it holds a snapshot while it does, a VACUUM that overlaps the sweep cannot remove rows
deleted just before it, a page-format index keeps those rows as live graph
slots, and a scan whose top cuvs.k are those rows returns nothing.

This repeats delta_recall's steps (delete the 10 rows nearest the probe,
VACUUM, search with cuvs.k = 10) in a database with many other CAGRA indexes,
so sweeps are long enough to overlap VACUUM. No other session holds a
snapshot. Every VACUUM must remove all 10 rows and every search must return
5 rows. Once the first sweeps have found nothing to recover, none of the
iterations leaves an index without its GPU graph, so a database is swept only
once per quiet interval: at most one sweep per database per started interval
may start while the iterations run. Run it with a native page-format build
and the production daemon; a build without the native fold has no sweep and
also passes.

The quiet interval leaves the first part with no sweep to overlap once the
database is quiet, so it cannot see a sweep that holds a snapshot, nor a
daemon that never asks for a sweep. The second part restarts the daemon while
PostgreSQL keeps running: every index lost its GPU graph, the daemon asks for
a sweep at once, and the iterations run again while that sweep recovers the
indexes. It requires that a sweep started during those iterations, that the
sweeps recovered every index within RECOVERY_LIMIT seconds of the restart,
and the same VACUUM and search results.
"""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import time

from run import Cluster, fold_query


ITERATION = """
CREATE TABLE dr (id bigint, embedding vector(4));
INSERT INTO dr SELECT g, ('['||(g*0.001)||',0,0,0]')::vector FROM generate_series(1,10) g;
INSERT INTO dr SELECT g, ('['||(1000+g)||',0,0,0]')::vector FROM generate_series(11,400) g;
CREATE INDEX dr_cagra ON dr USING cagra (embedding vector_l2_ops);
DELETE FROM dr WHERE id <= 10;
VACUUM (VERBOSE) dr;
SELECT 'live_topk=' || count(*)
  FROM (SELECT id FROM dr ORDER BY embedding <-> '[0,0,0,0]'::vector LIMIT 5) s;
DROP TABLE dr;
"""

# The postmaster logs each worker start at DEBUG1; the launcher's own name
# continues past this quote.
SWEEP_STARTED = 'starting background worker process "pg_cuvs CAGRA recovery"'

QUIET_INTERVAL = 60  # PAGE_SWEEP_QUIET_US in the daemon
# A new daemon asks for a sweep at once; the slack covers the launcher's pass
# and the recovery of every index.
RECOVERY_LIMIT = QUIET_INTERVAL
RECOVERED = re.compile(r"^(?:\[INFO\] )?\[page_recovery\] db=\d+ index=(\d+) ", re.M)


def run_iterations(cluster, work, label, iterations):
    """Run the iterations; return (elapsed seconds, sweeps started, VACUUMs that
    left deleted rows, searches short of 5 rows)."""
    before = cluster.log.read_text().count(SWEEP_STARTED)
    script = Path(work) / f"{label}.sql"
    script.write_text("SET cuvs.k = 10;\nSET enable_seqscan = off;\n" + ITERATION * iterations)
    started = time.monotonic()
    cluster.sql("sweep", label, "-qAt", "-f", script)
    elapsed = time.monotonic() - started
    sweeps = cluster.log.read_text().count(SWEEP_STARTED) - before
    output = (cluster.logs / f"{cluster.data.parent.name}-{label}.log").read_text()
    # VERBOSE reports the table and then its TOAST table; count the table.
    remaining = [int(n) for n in re.findall(
        r'finished vacuuming "[^"]*\.public\.dr":.*?(\d+) are dead but not yet removable', output, re.S)]
    live = [int(n) for n in re.findall(r"^live_topk=(\d+)$", output, re.M)]
    if len(remaining) != iterations or len(live) != iterations:
        raise RuntimeError(f"{label}: expected {iterations} VACUUM and search results, got "
                           f"{len(remaining)} and {len(live)}")
    return elapsed, sweeps, sum(1 for n in remaining if n), sum(1 for n in live if n != 5)


def recovered_indexes(log, oids):
    return len(oids & {int(n) for n in RECOVERED.findall(log.read_text())})


def wait_until_quiet(cluster, seconds=5, timeout=60):
    """Return once no sweep has started for `seconds`, or False at `timeout`."""
    deadline = time.monotonic() + timeout
    seen, since = cluster.log.read_text().count(SWEEP_STARTED), time.monotonic()
    while time.monotonic() < deadline:
        time.sleep(0.25)
        now = cluster.log.read_text().count(SWEEP_STARTED)
        if now != seen:
            seen, since = now, time.monotonic()
        elif time.monotonic() - since >= seconds:
            return True
    return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pg_config", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("logs", type=Path)
    parser.add_argument("--indexes", type=int, default=200)
    parser.add_argument("--iterations", type=int, default=100)
    parser.add_argument("--port", type=int, default=55432)
    args = parser.parse_args()
    args.logs.mkdir(parents=True, exist_ok=True)
    logs = args.logs.resolve()
    bindir = subprocess.check_output([args.pg_config, "--bindir"], text=True).strip()
    with tempfile.TemporaryDirectory(prefix="sweep-vacuum-", dir="/tmp") as work:
        cluster = Cluster(Path(work) / "sweep", bindir, logs)
        with (cluster.data / "postgresql.conf").open("a") as config:
            config.write(f"log_min_messages = debug1\nport = {args.port}\n")
        cluster.env["PGPORT"] = str(args.port)
        with cluster.daemon(args.daemon.resolve(), "sweep-vacuum"):
            cluster.start()
            try:
                cluster.run("createdb", ["sweep"], "createdb")
                cluster.sql("sweep", "setup", "-q", "-c", f"""
                    CREATE EXTENSION vector;
                    CREATE EXTENSION pg_cuvs;
                    DO $$
                    BEGIN
                        FOR i IN 1..{args.indexes} LOOP
                            EXECUTE format('CREATE TABLE sw_%s (v vector(4))', i);
                            EXECUTE format('INSERT INTO sw_%s SELECT (''['' || g || '','' || %s || '',0,0]'')::vector '
                                           'FROM generate_series(1, 16) g', i, i);
                            EXECUTE format('CREATE INDEX sw_%s_idx ON sw_%s USING cagra (v vector_l2_ops)', i, i);
                        END LOOP;
                    END $$;
                """)
                launcher = fold_query(cluster, "sweep", "launcher", """
                    SELECT count(*) FROM pg_stat_activity
                     WHERE backend_type = 'pg_cuvs CAGRA recovery launcher'
                """)
                databases = int(fold_query(cluster, "sweep", "databases",
                                           "SELECT count(*) FROM pg_database WHERE datallowconn"))
                quiet = wait_until_quiet(cluster)
                elapsed, sweeps, held, short = run_iterations(cluster, work, "iterations", args.iterations)
                oids = {int(n) for n in fold_query(cluster, "sweep", "oids", """
                    SELECT string_agg(c.oid::text, ' ') FROM pg_class c JOIN pg_am a ON a.oid = c.relam
                     WHERE a.amname = 'cagra' AND c.relname LIKE 'sw\\_%'
                """).split()}
            except BaseException:
                cluster.stop()
                raise
        # The second part: a new daemon while PostgreSQL keeps running.
        restart_log = logs / "daemon-sweep-vacuum-restart.log"
        try:
            with cluster.daemon(args.daemon.resolve(), "sweep-vacuum-restart"):
                restarted = time.monotonic()
                elapsed2, sweeps2, held2, short2 = run_iterations(
                    cluster, work, "iterations-restart", args.iterations)
                while (recovered_indexes(restart_log, oids) < len(oids) and
                       time.monotonic() - restarted < RECOVERY_LIMIT):
                    time.sleep(0.25)
                latency = time.monotonic() - restarted
                recovered = recovered_indexes(restart_log, oids)
        finally:
            cluster.stop()
    # Each quiet interval the iterations reach may start one sweep in each database.
    allowed = databases * (int(elapsed // QUIET_INTERVAL) + 1) if launcher != "0" else 0
    print(f"recovery launcher running: {launcher}; indexes: {args.indexes}; iterations: {args.iterations}; "
          f"quiet before the iterations: {quiet}; iterations took {elapsed:.1f} s; "
          f"sweeps started during them: {sweeps} (at most {allowed}); "
          f"VACUUMs that left deleted rows: {held}; searches short of 5 rows: {short}", flush=True)
    print(f"after the daemon restart: iterations took {elapsed2:.1f} s; sweeps started during them: {sweeps2}; "
          f"indexes recovered: {recovered} of {len(oids)} after {latency:.1f} s (limit {RECOVERY_LIMIT} s); "
          f"VACUUMs that left deleted rows: {held2}; searches short of 5 rows: {short2}", flush=True)
    failures = []
    if held or held2:
        failures.append(f"{held} + {held2} VACUUMs could not remove the deleted rows")
    if short or short2:
        failures.append(f"{short} + {short2} searches returned fewer than 5 rows")
    if sweeps > allowed:
        failures.append(f"{sweeps} recovery sweeps started where at most {allowed} may")
    if launcher != "0" and not sweeps2:
        failures.append("no sweep started during the iterations after the daemon restart")
    if launcher != "0" and recovered < len(oids):
        failures.append(f"{recovered} of {len(oids)} indexes recovered within {RECOVERY_LIMIT} s of the restart")
    if failures:
        raise SystemExit("FAIL: " + "; ".join(failures))
    print(f"PASS: {sweeps} sweeps started (at most {allowed}); after the daemon restart {sweeps2} sweeps "
          f"overlapped the iterations and recovered {recovered} indexes in {latency:.1f} s; every VACUUM "
          f"removed the deleted rows and every search returned 5 rows", flush=True)


if __name__ == "__main__":
    main()
