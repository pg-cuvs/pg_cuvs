"""SIGTERM while a resident cursor holds its snapshot filter lease.

The PostgreSQL worker pauses inside the lease and keeps the cursor alive with
keepalives. Shutdown must not wait for that client: the daemon releases the
cursor, drains its GPU owners and exits normally well before the drain limit.
"""

import argparse
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import time

from run import Cluster
import resident_overlay as ro


PAUSE_MS = 20000


def check(cluster, binary):
    log = cluster.logs / "daemon-resident.log"
    with (cluster.data / "postgresql.conf").open("a") as config:
        config.write("cuvs.page_resident_search = 'on'\n")
    with cluster.daemon(binary, "resident", overlay_host_bytes=128 << 20) as daemon:
        cluster.start()
        try:
            ro.setup(cluster, {"cuvs.page_resident_search": "on"}, base_rows=4352)
            with ro.session(cluster, "write") as writer, ro.session(cluster, "held") as reader:
                ro.insert_range(writer, 10001, 1300, 1)
                physical = ro.state(writer)
                ro.require(physical["n_slots"] == 4352 and physical["tail"] == 1300,
                           f"resident lease fixture moved: {physical}")
                ro.supply(writer, 1300, physical)
                writer.sql(f"DELETE FROM {ro.TABLE} WHERE id <= 2100 OR id BETWEEN 10001 AND 11299")
                ro.begin(reader)
                reader.sql("SET LOCAL enable_seqscan=off; SET LOCAL cuvs.k=2000; "
                           f"SET LOCAL cuvs.test_resident_filter_pause_ms={PAUSE_MS}")
                reader.send(ro.INDEX_QUERY)
                time.sleep(3)
                # The query can only still be running inside the paused lease.
                ro.require(not select.select([reader.process.stdout], [], [], 0)[0] and
                           reader.process.poll() is None,
                           "the resident query finished before the lease could be held")
                started = time.monotonic()
                daemon.terminate()
                try:
                    status = daemon.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    status = None
                elapsed = time.monotonic() - started
                output = log.read_text()
                print(f"resident cursor shutdown: exit={status} elapsed={elapsed:.3f}s", flush=True)
                ro.expect(status == 0 and elapsed < 5 and "shutdown complete" in output and
                          "shutdown timed out" not in output,
                          "a held resident cursor delayed daemon shutdown")
        finally:
            cluster.stop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pg_config", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("logs", type=Path)
    args = parser.parse_args()
    logs = args.logs.resolve()
    logs.mkdir(parents=True, exist_ok=True)
    try:
        bindir = subprocess.check_output([args.pg_config, "--bindir"], text=True).strip()
        with tempfile.TemporaryDirectory(prefix="resident-shutdown-", dir="/tmp") as work:
            check(Cluster(Path(work) / "pg", bindir, logs), args.daemon.resolve())
    except AssertionError as err:
        ro.emit(case="resident-shutdown", status="FAIL", message=str(err))
        return 1
    except (RuntimeError, OSError, ValueError, subprocess.SubprocessError) as err:
        ro.emit(case="resident-shutdown", status="INVALID", message=str(err))
        return 2
    ro.emit(case="resident-shutdown", status="PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
