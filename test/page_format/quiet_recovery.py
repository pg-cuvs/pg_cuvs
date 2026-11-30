"""Recover a page-format index that a settled recovery sweep could not see.

A recovery sweep cannot see an index whose build has not committed, and it
skips one that CREATE INDEX CONCURRENTLY has not validated. When the daemon
restarts while such an index exists, the new daemon's first sweep settles the
database without it, and nothing the daemon observes afterwards has to name
the index: scans answer from the heap without asking the daemon once the
pending rows exceed one overlay batch. Quiet only postpones the next sweep,
so a later sweep must find the index and recover its graph within one quiet
interval.

Cases:
  uncommitted   BEGIN; CREATE INDEX; INSERT more rows than one overlay batch;
                restart the daemon; wait until the new daemon reports the
                database quiet; COMMIT.
  concurrently  CREATE INDEX CONCURRENTLY waits for an older snapshot after
                its build; restart the daemon; wait for quiet; release it.

Run it with a native page-format build and the production daemon.
"""

import argparse
from pathlib import Path
import select
import subprocess
import tempfile
import time

from run import Cluster, fold_query


QUIET_INTERVAL = 60      # PAGE_SWEEP_QUIET_US in the daemon
MARGIN = 45              # launcher pass, worker start and the recovery itself


class Session:
    """One psql session kept open across steps."""

    def __init__(self, cluster, label):
        self.log = (cluster.logs / f"session-{label}.log").open("w")
        self.proc = subprocess.Popen(
            ["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-d", "postgres"],
            env=cluster.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=self.log, text=True)

    def run(self, sql, marker, timeout=120):
        """Send sql, then wait for the line `marker` that it prints last."""
        self.proc.stdin.write(f"{sql}\nSELECT '{marker}';\n")
        self.proc.stdin.flush()
        lines = []
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if not select.select([self.proc.stdout], [], [], 1)[0]:
                if self.proc.poll() is not None:
                    break
                continue
            line = self.proc.stdout.readline()
            if not line:
                break
            line = line.rstrip("\n")
            if line == marker:
                return lines
            lines.append(line)
        raise RuntimeError(f"session did not reach {marker}; see {self.log.name}")

    def send(self, sql):
        self.proc.stdin.write(sql + "\n")
        self.proc.stdin.flush()

    def close(self):
        if self.proc.poll() is None:
            self.proc.stdin.close()
            try:
                self.proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.log.close()


def wait_for(check, label, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = check()
        if value:
            return value
        time.sleep(0.5)
    raise RuntimeError(label)


def daemon_log(cluster, label):
    return (cluster.logs / f"daemon-{label}.log").read_text()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("pg_config", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("logs", type=Path)
    parser.add_argument("--case", choices=("uncommitted", "concurrently"), required=True)
    args = parser.parse_args()
    args.logs.mkdir(parents=True, exist_ok=True)
    logs = args.logs.resolve()
    binary = args.daemon.resolve()
    bindir = subprocess.check_output([args.pg_config, "--bindir"], text=True).strip()
    with tempfile.TemporaryDirectory(prefix="quiet-recovery-", dir="/tmp") as work:
        cluster = Cluster(Path(work) / "quiet", bindir, logs)
        sessions = []
        try:
            with cluster.daemon(binary, "first"):
                cluster.start()
                cluster.sql("postgres", "setup", "-q", "-c", """
                    CREATE EXTENSION vector;
                    CREATE EXTENSION pg_cuvs;
                    CREATE TABLE q (id integer, v vector(4));
                    INSERT INTO q SELECT g, format('[%s,1,2,3]', g)::vector FROM generate_series(1, 1000) g;
                """)
                db = fold_query(cluster, "postgres", "db", "SELECT oid FROM pg_database WHERE datname = 'postgres'")
                builder = Session(cluster, "builder")
                sessions.append(builder)
                if args.case == "uncommitted":
                    builder.run("""
                        BEGIN;
                        CREATE INDEX q_idx ON q USING cagra (v vector_l2_ops);
                        INSERT INTO q SELECT g, format('[%s,1,2,3]', g)::vector
                          FROM generate_series(1001, 7000) g;
                    """, "built")
                    index = builder.run("SELECT 'q_idx'::regclass::oid;", "oid")[-1]
                else:
                    holder = Session(cluster, "holder")
                    sessions.append(holder)
                    holder.run("BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT count(*) FROM q;", "snapshot")
                    builder.send("CREATE INDEX CONCURRENTLY q_idx ON q USING cagra (v vector_l2_ops);"
                                 "\nSELECT 'concurrent-done';")

                    def waiting():
                        return fold_query(cluster, "postgres", "phase", """
                            SELECT phase FROM pg_stat_progress_create_index
                        """) == "waiting for old snapshots"

                    wait_for(waiting, "CREATE INDEX CONCURRENTLY never waited for the old snapshot", 120)
                    index = fold_query(cluster, "postgres", "oid", """
                        SELECT c.oid FROM pg_class c JOIN pg_index i ON i.indexrelid = c.oid
                         WHERE c.relname = 'q_idx' AND NOT i.indisvalid
                    """)
                if not index.isdecimal():
                    raise RuntimeError(f"no index OID: {index!r}")

            # The first daemon is gone with the index's graph; the new one
            # has never seen the index.
            with cluster.daemon(binary, "restarted"):
                quiet = f"[page_sweep] db={db} quiet"
                wait_for(lambda: quiet in daemon_log(cluster, "restarted"),
                         "the new daemon never reported the database quiet", 120)
                if f"[page_recovery] db={db} index={index} " in daemon_log(cluster, "restarted"):
                    raise RuntimeError("a sweep saw the index before it was committed or valid")
                released = time.monotonic()
                if args.case == "uncommitted":
                    builder.run("COMMIT;", "committed")
                else:
                    holder.run("COMMIT;", "released")
                    builder.run("", "concurrent-done", timeout=300)
                recovered = f"[page_recovery] db={db} index={index} "
                limit = QUIET_INTERVAL + MARGIN
                wait_for(lambda: recovered in daemon_log(cluster, "restarted"),
                         f"the index was not recovered within {limit} seconds of becoming visible", limit)
                elapsed = time.monotonic() - released
                print(f"case: {args.case}; index {index} recovered {elapsed:.1f} s after it became visible "
                      f"(limit {limit} s)", flush=True)
                for session in sessions:
                    session.close()
                sessions.clear()
                cluster.stop()
        finally:
            for session in sessions:
                session.close()
            cluster.stop()
    print(f"PASS: {args.case}", flush=True)


if __name__ == "__main__":
    main()
