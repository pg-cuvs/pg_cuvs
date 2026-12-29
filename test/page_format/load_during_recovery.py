#!/usr/bin/env python3
"""E2E regression for pg_cuvs_load()/pg_cuvs_pin() during active page recovery,
concurrent GPU builds, table ShareUpdateExclusiveLock contention, cancellation,
daemon shutdown, and CUVS_PAGE_FORMAT=0 builds.

Works against both CPU-shim (PGCUVS_CPU_SHIM=1) and native CUDA fold-enabled
daemons built with -DCUVS_TEST_HOOKS.

Default cases (--mode cpu / --mode gpu-proxy):
  1. build_busy_wait:
       Concurrent CREATE INDEX holds g_pending_build_vram[0] at
       CUVS_TEST_SHUTDOWN_BUILD_FIFO while VRAM headroom is ample.
       pg_cuvs_load() waits ([page_recovery_wait] reason=build_busy, no
       no_capacity=1), returns 'loaded', and serves GPU search.
  2. recovery_busy_wait:
       Another page recovery holds g_page_recovery_active[0]. pg_cuvs_load()
       waits ([page_recovery_wait] reason=recovery_busy), succeeds, and serves
       GPU search.
  3. busy_timeout:
       Sustained GPU occupancy past CUVS_TEST_PAGE_RECOVERY_WAIT_MS=120
       exercises the backend retry loop (4 attempts), fails with SQLSTATE 55P03,
       distinct busy errmsg/DETAIL/HINT, [page_recovery_defer] reason=recovery_busy,
       and pg_stat_gpu_search last_status='page_recovery_busy'.
  4. real_oom:
       Genuine VRAM shortage (--max-vram-mb 1) fails fast (< 2.0 s) with
       SQLSTATE 53200, distinct capacity errmsg/DETAIL, [page_recovery_defer]
       reason=no_capacity, and pg_stat_gpu_search last_status='oom_fallback'.
  5. heap_lock_wait:
       Concurrent ShareUpdateExclusiveLock on the heap (same mode as autovacuum,
       VACUUM, and background worker spool) overlaps pg_cuvs_load(). Loader
       waits until lock release, installs the graph, and serves GPU search.
  6. heap_lock_timeout:
       Sustained ShareUpdateExclusiveLock past lock_timeout fails cleanly with
       SQLSTATE 55P03 and table-lock busy errmsg/DETAIL (never returns a fake
       'loaded' while leaving the graph non-resident).
  7. concurrent_loads:
       Multiple concurrent pg_cuvs_load() calls on the same index and on two
       page indexes sharing the same heap table all succeed with both indexes
       resident and searchable.
  8. backend_retry_succeeds:
       Daemon WAIT_MS=150 with 260 ms GPU hold forces attempt 0 to defer with
       BUSY and attempt 1 to succeed, clearing pg_stat_gpu_search to resident/ok.
  9. cancel_during_wait:
       statement_timeout and pg_cancel_backend() cancel waiting pg_cuvs_load()
       promptly with SQLSTATE 57014 and leave the daemon healthy.
  10. cancel_during_heap_lock_wait:
       statement_timeout and pg_cancel_backend() cancel pg_cuvs_load() while
       waiting on heap ShareUpdateExclusiveLock promptly with SQLSTATE 57014,
       and a subsequent load succeeds once the lock is released.
  11. drop_index_during_heap_lock_wait:
       Concurrent DROP INDEX and an unrelated SELECT on the same table do not
       stall for 60 s behind pg_cuvs_load() in either arrival order (loader
       before DROP or DROP before loader) or while the loader waits on daemon
       GPU occupancy.
  12. daemon_shutdown_during_wait:
       Daemon SIGTERM while pg_cuvs_load() waits exits cleanly and wakes the
       backend with a prompt error instead of retrying until 60 s.
  13. pin_during_busy:
       pg_cuvs_pin() waits through recovery busy, pins the graph, and reports
       pg_cuvs_pin() in HINT on busy timeout.

Optional case (when PG backend is also built with -DCUVS_TEST_HOOKS):
  14. bg_spool_overlap:
       Pauses a recovery worker/session inside heap spool via
       CUVS_TEST_PAGE_RECOVERY_SPOOL_GATE while holding ShareUpdateExclusiveLock
       and verifies foreground pg_cuvs_load() waits and succeeds.

Page-format-off mode (--mode page-off):
  Verifies legacy pg_cuvs_unload/load/pin/unpin paths under CUVS_PAGE_FORMAT=0.
"""
import argparse
import errno
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

ROWS = 1024
FOLD_ADD = 128
DIM = 384

DEFAULT_CASES = (
    "build_busy_wait,"
    "recovery_busy_wait,"
    "busy_timeout,"
    "real_oom,"
    "heap_lock_wait,"
    "heap_lock_timeout,"
    "concurrent_loads,"
    "backend_retry_succeeds,"
    "cancel_during_wait,"
    "cancel_during_heap_lock_wait,"
    "drop_index_during_heap_lock_wait,"
    "daemon_shutdown_during_wait,"
    "pin_during_busy"
)


def run_cmd(cmd, env=None, check=True, timeout=180):
    r = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise RuntimeError(
            f"Command failed ({r.returncode}): {cmd}\nSTDOUT:\n{r.stdout}\nSTDERR:\n{r.stderr}"
        )
    return r


def as_pg_user(cmd_str: str, env: dict):
    if os.geteuid() == 0:
        ld = env.get("LD_LIBRARY_PATH", "")
        omp = env.get("OMP_NUM_THREADS", "8")
        spool_gate = env.get("CUVS_TEST_PAGE_RECOVERY_SPOOL_GATE", "")
        prefix = f"OMP_NUM_THREADS={omp} "
        if ld:
            prefix += f"LD_LIBRARY_PATH={ld} "
        if spool_gate:
            prefix += f"CUVS_TEST_PAGE_RECOVERY_SPOOL_GATE={spool_gate} "
        return ["su", "-s", "/bin/bash", "postgres", "-c", prefix + cmd_str]
    return ["/bin/bash", "-c", cmd_str]


def open_gate_nonblock(path: Path):
    try:
        return os.open(str(path), os.O_WRONLY | os.O_NONBLOCK)
    except OSError as exc:
        if exc.errno in (errno.ENXIO, errno.ENOENT):
            return -1
        raise


def wait_for(pred, label: str, timeout: float = 30.0, step: float = 0.05):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        val = pred()
        if val:
            return val
        time.sleep(step)
    raise RuntimeError(f"timeout waiting for: {label}")


class DisposableCluster:
    def __init__(self, root: Path, pg_bin: Path, ld_lib: str, port: int, pg_env=None):
        self.root = root
        self.pg_bin = pg_bin
        self.ld_lib = ld_lib
        self.port = port
        self.pg_env = dict(pg_env or {})
        self.pgdata = root / "pgdata"
        self.pgsock = root / "pgsock"
        self.idx_dir = root / "indexes"
        self.daemon_sock = root / "daemon.sock"
        self.pg_log = self.pgsock / "postgres.log"
        self.pg_user = "postgres" if os.geteuid() == 0 else os.environ.get("USER", "postgres")

    def client_env(self):
        env = os.environ.copy()
        env["PATH"] = f"{self.pg_bin}:{env.get('PATH', '')}"
        if self.ld_lib:
            env["LD_LIBRARY_PATH"] = self.ld_lib
        env["OMP_NUM_THREADS"] = "8"
        env["PGHOST"] = str(self.pgsock)
        env["PGPORT"] = str(self.port)
        env["PGUSER"] = self.pg_user
        env["PGDATABASE"] = "postgres"
        env["LC_ALL"] = "C"
        for k in ("PGOPTIONS", "PGSERVICE", "PGSERVICEFILE", "PGHOSTADDR"):
            env.pop(k, None)
        env.update(self.pg_env)
        return env

    def init_and_start(self):
        self.root.mkdir(parents=True, exist_ok=True)
        os.chmod(self.root, 0o755)
        for d in (self.pgdata, self.pgsock, self.idx_dir):
            if d.exists():
                shutil.rmtree(d)
            d.mkdir(parents=True, exist_ok=True)
        os.chmod(self.idx_dir, 0o1777)
        if os.geteuid() == 0:
            run_cmd(["chown", "-R", "postgres:postgres", str(self.pgdata), str(self.pgsock)])
        os.chmod(self.pgdata, 0o700)
        os.chmod(self.pgsock, 0o755)

        env = self.client_env()
        run_cmd(
            as_pg_user(
                f"{self.pg_bin}/initdb -D {self.pgdata} -U {self.pg_user} "
                f"--auth=trust --no-locale --no-sync --no-instructions",
                env,
            ),
            env=env,
        )
        with (self.pgdata / "postgresql.conf").open("a") as conf:
            conf.write(
                f"\nlisten_addresses = ''\n"
                f"port = {self.port}\n"
                f"unix_socket_directories = '{self.pgsock}'\n"
                f"shared_preload_libraries = 'pg_cuvs'\n"
                f"cuvs.socket_path = '{self.daemon_sock}'\n"
                f"cuvs.index_dir = '{self.idx_dir}'\n"
                f"cuvs.daemon_uid = {os.geteuid()}\n"
                f"autovacuum = off\n"
            )
        run_cmd(
            as_pg_user(
                f"{self.pg_bin}/pg_ctl -D {self.pgdata} -l {self.pg_log} -w start",
                env,
            ),
            env=env,
        )

    def stop(self):
        if (self.pgdata / "postmaster.pid").exists():
            env = self.client_env()
            subprocess.run(
                as_pg_user(f"{self.pg_bin}/pg_ctl -D {self.pgdata} -m fast -w stop", env),
                env=env,
                check=False,
                capture_output=True,
            )

    def psql(self, sql: str, check: bool = True, timeout: int = 120):
        r = subprocess.run(
            [str(self.pg_bin / "psql"), "-XqAt", "-v", "ON_ERROR_STOP=1"],
            input="\\set VERBOSITY verbose\n" + sql + "\n",
            env=self.client_env(),
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        if check and r.returncode != 0:
            raise RuntimeError(f"psql failed ({r.returncode}):\nSQL: {sql}\nSTDERR:\n{r.stderr}")
        return r

    def start_daemon(self, daemon_bin: Path, log_path: Path, gpu_devices: str,
                     extra_args=None, extra_env=None):
        self.daemon_sock.unlink(missing_ok=True)
        cmd = [
            str(daemon_bin),
            "--socket", str(self.daemon_sock),
            "--index-dir", str(self.idx_dir),
            "--gpu-devices", gpu_devices,
            "--page-overlay-host-bytes", str(4 * 1024**3),
        ]
        if extra_args:
            cmd.extend(extra_args)
        env = os.environ.copy()
        if self.ld_lib:
            env["LD_LIBRARY_PATH"] = self.ld_lib
        env["OMP_NUM_THREADS"] = "8"
        env["OPENBLAS_NUM_THREADS"] = "8"
        env["MKL_NUM_THREADS"] = "8"
        env["RAFT_NUM_THREADS"] = "8"
        if extra_env:
            env.update(extra_env)
        f = log_path.open("w")
        p = subprocess.Popen(cmd, env=env, stdout=f, stderr=f)
        for _ in range(600):
            if self.daemon_sock.is_socket():
                os.chmod(self.daemon_sock, 0o666)
                if "listening on" in log_path.read_text(errors="replace"):
                    return p, f
            if p.poll() is not None:
                f.close()
                raise RuntimeError(
                    f"daemon exited early ({p.returncode}):\n{log_path.read_text(errors='replace')[-2000:]}"
                )
            time.sleep(0.05)
        p.terminate()
        f.close()
        raise TimeoutError("daemon startup timeout")

    def stop_daemon(self, p, f):
        rc = None
        if p is not None:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait(timeout=10)
            rc = p.returncode
        if f is not None:
            f.close()
        self.daemon_sock.unlink(missing_ok=True)
        return rc


def keep_only_base_checkpoint(idx_dir: Path, db_oid: int, idx_oid: int):
    parent = idx_dir / f"{db_oid}_{idx_oid}"
    incarnations = [p for p in parent.iterdir() if p.is_dir()]
    assert len(incarnations) == 1, f"expected 1 incarnation in {parent}, got {incarnations}"
    inc = incarnations[0]
    ckpts = sorted(
        [p for p in inc.iterdir() if p.is_dir() and (p / "manifest").is_file()],
        key=lambda p: (p / "manifest").stat().st_mtime,
    )
    assert len(ckpts) >= 1, f"expected >=1 base checkpoint in {inc}, got {ckpts}"
    for newer in ckpts[1:]:
        shutil.rmtree(newer)
    return ckpts[0].name


def verify_gpu_search_b(cluster: DisposableCluster) -> bool:
    q_b = cluster.psql("""
        SET enable_seqscan = off;
        SET cuvs.k = 1;
        SELECT id FROM load_rec_b
        ORDER BY v <-> (SELECT v FROM load_rec_b WHERE id = 77) LIMIT 1;
        SELECT coalesce(pg_cuvs_last_search_k()::text, 'exact');
    """).stdout.strip().splitlines()
    return len(q_b) >= 2 and q_b[-2] == "77" and q_b[-1].isdigit()


def query_search_status(cluster: DisposableCluster, idx_name: str):
    out = cluster.psql(f"""
        SELECT (CASE WHEN resident THEN 't' ELSE 'f' END)
               || '|' || warmup_state || '|' || last_status || '|' || coalesce(last_error, '')
        FROM pg_stat_gpu_search
        WHERE index_oid = '{idx_name}'::regclass;
    """).stdout.strip()
    if not out:
        return None
    parts = out.splitlines()[0].split("|", 3)
    return {
        "resident": parts[0] == "t",
        "warmup_state": parts[1],
        "last_status": parts[2],
        "last_error": parts[3],
    }


def is_resident(cluster: DisposableCluster, idx_name: str) -> bool:
    out = cluster.psql(f"""
        SELECT count(*) FROM pg_cuvs_index_status()
        WHERE index_oid = '{idx_name}'::regclass AND state = 'resident';
    """).stdout.strip()
    return int(out) >= 1


def hold_table_lock(cluster: DisposableCluster, table: str):
    p = subprocess.Popen(
        [str(cluster.pg_bin / "psql"), "-XqAt", "-v", "ON_ERROR_STOP=1"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        env=cluster.client_env(), text=True,
    )
    p.stdin.write(f"BEGIN;\nLOCK TABLE {table} IN SHARE UPDATE EXCLUSIVE MODE;\nSELECT 'LOCKED';\n")
    p.stdin.flush()
    line = p.stdout.readline().strip()
    if line != "LOCKED":
        err = p.stderr.read()
        p.kill()
        raise RuntimeError(f"failed to lock {table}: line={line!r} err={err}")
    return p


def release_table_lock(p):
    if p is None:
        return
    try:
        p.stdin.write("COMMIT;\n")
        p.stdin.flush()
        p.stdin.close()
    except OSError:
        pass
    p.wait(timeout=15)


def run_page_off(args, run_dir: Path, out_dir: Path, base_env: dict):
    cluster = DisposableCluster(run_dir / "cluster", args.pg_bin, args.ld_library_path, args.port)
    cluster.init_and_start()
    report = {"mode": "page-off", "cases": {}}
    try:
        log_p = out_dir / "daemon_page_off.log"
        d, df = cluster.start_daemon(args.daemon, log_p, args.gpu_devices, extra_env=base_env)
        try:
            cluster.psql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;")
            cluster.psql("""
                CREATE TABLE load_off_t (id int PRIMARY KEY, v vector(16) NOT NULL);
                INSERT INTO load_off_t
                SELECT i, (SELECT array_agg(CASE WHEN k = 1 THEN i::real ELSE ((i + k) % 5)::real END)
                           FROM generate_series(1, 16) k)::vector(16)
                FROM generate_series(1, 128) i;
                CREATE INDEX load_off_idx ON load_off_t USING cagra (v vector_l2_ops);
            """)
            u = cluster.psql("SELECT pg_cuvs_unload('load_off_idx');").stdout.strip()
            l1 = cluster.psql("SELECT pg_cuvs_load('load_off_idx');").stdout.strip()
            l2 = cluster.psql("SELECT pg_cuvs_load('load_off_idx');").stdout.strip()
            p1 = cluster.psql("SELECT pg_cuvs_pin('load_off_idx');").stdout.strip()
            up = cluster.psql("SELECT pg_cuvs_unpin('load_off_idx');").stdout.strip()
            report["cases"]["page_off"] = {
                "unload": u, "load1": l1, "load2": l2, "pin": p1, "unpin": up,
            }
            print(f"[page_off] {json.dumps(report['cases']['page_off'])}", flush=True)
            assert u.startswith("unloaded"), f"unexpected unload: {u}"
            assert l1 == "loaded", f"unexpected load1: {l1}"
            assert l2 == "already resident", f"unexpected load2: {l2}"
            assert p1 == "pinned", f"unexpected pin: {p1}"
            assert up == "unpinned", f"unexpected unpin: {up}"
        finally:
            cluster.stop_daemon(d, df)
    finally:
        cluster.stop()
        (out_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print("[ALL CASES PASS]", flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pg-bin", required=True, type=Path)
    ap.add_argument("--daemon", required=True, type=Path)
    ap.add_argument("--ld-library-path", default="")
    ap.add_argument("--gpu-devices", default="0")
    ap.add_argument("--cuda-visible-devices", default=None)
    ap.add_argument("--port", type=int, default=55436)
    ap.add_argument("--out-dir", type=Path, default=None)
    ap.add_argument("--mode", choices=("cpu", "gpu-proxy", "page-off"), default="cpu")
    ap.add_argument("--cases", default=DEFAULT_CASES)
    args = ap.parse_args()

    cases = [c.strip() for c in args.cases.split(",") if c.strip()]
    tmp_ctx = tempfile.TemporaryDirectory(prefix="pgcuvs-load-rec-", dir="/tmp")
    run_dir = Path(tmp_ctx.name)
    os.chmod(run_dir, 0o755)
    if args.out_dir is None:
        out_dir = run_dir / "out"
        out_dir.mkdir(parents=True, exist_ok=True)
    else:
        out_dir = args.out_dir
        out_dir.mkdir(parents=True, exist_ok=True)

    base_env = {}
    if args.cuda_visible_devices is not None:
        base_env["CUDA_VISIBLE_DEVICES"] = args.cuda_visible_devices

    if args.mode == "page-off":
        try:
            run_page_off(args, run_dir, out_dir, base_env)
        finally:
            tmp_ctx.cleanup()
        return

    spool_gate_dir = run_dir / "spool_gate"
    spool_gate_dir.mkdir(parents=True, exist_ok=True)
    os.chmod(spool_gate_dir, 0o777)
    if os.geteuid() == 0:
        run_cmd(["chown", "postgres:postgres", str(spool_gate_dir)])
    pg_env = {}
    if "bg_spool_overlap" in cases:
        pg_env["CUVS_TEST_PAGE_RECOVERY_SPOOL_GATE"] = str(spool_gate_dir)

    cluster = DisposableCluster(
        run_dir / "cluster", args.pg_bin, args.ld_library_path, args.port, pg_env=pg_env,
    )
    cluster.init_and_start()
    report = {"mode": args.mode, "cases": {}}
    hook_env = (
        "CUVS_TEST_PAGE_RECOVERY_INSTALL_FIFO"
        if args.mode == "gpu-proxy"
        else "CUVS_TEST_PAGE_RECOVERY_HOLD_FIFO"
    )

    try:
        # Setup tables and base page-format indexes load_rec_a, load_rec_b (+ second index on load_rec_b), load_rec_c
        log0 = out_dir / "daemon_setup.log"
        d, df = cluster.start_daemon(args.daemon, log0, args.gpu_devices, extra_env=base_env)
        try:
            cluster.psql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;")
            cluster.psql(f"""
                CREATE TABLE load_rec_a (id int PRIMARY KEY, v vector({DIM}) NOT NULL);
                INSERT INTO load_rec_a
                SELECT i, (SELECT array_agg(CASE WHEN k = 1 THEN i::real ELSE ((i + k) % 7)::real END)
                           FROM generate_series(1, {DIM}) k)::vector({DIM})
                FROM generate_series(1, {ROWS}) i;
                CREATE INDEX load_rec_a_idx ON load_rec_a USING cagra (v vector_l2_ops);

                CREATE TABLE load_rec_b (id int PRIMARY KEY, v vector({DIM}) NOT NULL);
                INSERT INTO load_rec_b
                SELECT i, (SELECT array_agg(CASE WHEN k = 1 THEN (i * 2)::real ELSE ((i + k) % 5)::real END)
                           FROM generate_series(1, {DIM}) k)::vector({DIM})
                FROM generate_series(1, {ROWS}) i;
                CREATE INDEX load_rec_b_idx ON load_rec_b USING cagra (v vector_l2_ops);

                CREATE TABLE load_rec_c (id int PRIMARY KEY, v vector({DIM}) NOT NULL);
                INSERT INTO load_rec_c
                SELECT i, (SELECT array_agg(CASE WHEN k = 1 THEN (i * 3)::real ELSE ((i + k) % 11)::real END)
                           FROM generate_series(1, {DIM}) k)::vector({DIM})
                FROM generate_series(1, 256) i;
            """)
            db_oid = int(cluster.psql("SELECT oid FROM pg_database WHERE datname = current_database();").stdout.strip())
            oid_a = int(cluster.psql("SELECT 'load_rec_a_idx'::regclass::oid;").stdout.strip())
            oid_b = int(cluster.psql("SELECT 'load_rec_b_idx'::regclass::oid;").stdout.strip())
            assert oid_a < oid_b, f"unexpected oid order: {oid_a}, {oid_b}"

            kept = None
            if args.mode == "gpu-proxy":
                wait_for(
                    lambda: len(list((cluster.idx_dir / f"{db_oid}_{oid_a}").glob("*/*/manifest"))) >= 1
                    and len(list((cluster.idx_dir / f"{db_oid}_{oid_b}").glob("*/*/manifest"))) >= 1,
                    "base checkpoints for load_rec_a and load_rec_b",
                    timeout=30,
                )
                cluster.psql(f"""
                    INSERT INTO load_rec_a
                    SELECT i, (SELECT array_agg(CASE WHEN k = 1 THEN i::real ELSE ((i + k) % 7)::real END)
                               FROM generate_series(1, {DIM}) k)::vector({DIM})
                    FROM generate_series({ROWS + 1}, {ROWS + FOLD_ADD}) i;
                """)
                def folded():
                    cluster.psql("SELECT pg_cuvs_compact('load_rec_a_idx');")
                    return f"[page_fold_commit] db={db_oid} index={oid_a} " in log0.read_text(errors="replace")
                wait_for(folded, "post-fold commit for load_rec_a_idx", timeout=45, step=0.25)
        finally:
            cluster.stop_daemon(d, df)

        if args.mode == "gpu-proxy":
            kept = keep_only_base_checkpoint(cluster.idx_dir, db_oid, oid_a)
        report["setup"] = {"db_oid": db_oid, "oid_a": oid_a, "oid_b": oid_b, "kept_base_nonce_a": kept}
        print(f"[setup mode={args.mode}] db={db_oid} oid_a={oid_a} oid_b={oid_b}", flush=True)

        # =====================================================================
        # Case 1: build_busy_wait
        # =====================================================================
        if "build_busy_wait" in cases:
            fifo = run_dir / "case_build_busy.fifo"
            fifo.unlink(missing_ok=True)
            os.mkfifo(fifo)
            log_b = out_dir / "daemon_build_busy_wait.log"
            env_b = dict(base_env, CUVS_TEST_SHUTDOWN_BUILD_FIFO=str(fifo))
            d, df = cluster.start_daemon(args.daemon, log_b, args.gpu_devices, extra_env=env_b)
            wfd = -1
            try:
                build_res = {}
                def run_build():
                    r = cluster.psql(
                        "DROP INDEX IF EXISTS load_rec_c_idx; "
                        "CREATE INDEX load_rec_c_idx ON load_rec_c USING cagra (v vector_l2_ops);",
                        check=False, timeout=60,
                    )
                    build_res["rc"] = r.returncode
                    build_res["stderr"] = r.stderr.strip()

                t_build = threading.Thread(target=run_build)
                t_build.start()
                wfd = wait_for(
                    lambda: (fd if (fd := open_gate_nonblock(fifo)) >= 0 else None),
                    "CREATE INDEX load_rec_c_idx hitting CUVS_TEST_SHUTDOWN_BUILD_FIFO",
                    timeout=30, step=0.02,
                )
                fifo.unlink(missing_ok=True)
                cluster.psql("SELECT pg_cuvs_unload('load_rec_b_idx');", check=False, timeout=15)

                load_out = {}
                t0 = time.monotonic()
                def call_load_b():
                    r = cluster.psql("SELECT pg_cuvs_load('load_rec_b_idx');", check=False, timeout=45)
                    load_out["rc"] = r.returncode
                    load_out["stdout"] = r.stdout.strip()
                    load_out["stderr"] = r.stderr.strip()
                    load_out["elapsed_s"] = round(time.monotonic() - t0, 3)

                t_load = threading.Thread(target=call_load_b)
                t_load.start()
                time.sleep(0.45)
                waited = t_load.is_alive()
                os.write(wfd, b"1")
                os.close(wfd)
                wfd = -1
                t_build.join(timeout=30)
                t_load.join(timeout=30)
                assert not t_build.is_alive() and not t_load.is_alive(), "threads hung"

                log_txt = log_b.read_text(errors="replace")
                search_ok = verify_gpu_search_b(cluster) if load_out["rc"] == 0 else False
                status_after = query_search_status(cluster, "load_rec_b_idx")
                report["cases"]["build_busy_wait"] = {
                    **load_out,
                    "build_rc": build_res.get("rc"),
                    "waited_while_build_held": waited,
                    "search_after_load_ok": search_ok,
                    "status_after": status_after,
                    "log_has_wait_build_busy": bool(re.search(r"\[page_recovery_wait\][^\n]*reason=build_busy", log_txt)),
                    "log_has_no_capacity_1": "no_capacity=1" in log_txt,
                }
                print(f"[build_busy_wait] {json.dumps(report['cases']['build_busy_wait'])}", flush=True)
                assert load_out["rc"] == 0, f"build_busy_wait FAILED: {load_out['stderr']}"
                assert load_out["stdout"] in ("loaded", "already resident"), f"unexpected output: {load_out}"
                assert waited, "pg_cuvs_load did not wait while build held GPU"
                assert search_ok, "GPU search after load failed"
                assert status_after and status_after["resident"] and status_after["last_status"] == "ok"
                assert report["cases"]["build_busy_wait"]["log_has_wait_build_busy"]
                assert not report["cases"]["build_busy_wait"]["log_has_no_capacity_1"]
            finally:
                if wfd >= 0:
                    try:
                        os.write(wfd, b"1"); os.close(wfd)
                    except OSError:
                        pass
                fifo.unlink(missing_ok=True)
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 2: recovery_busy_wait
        # =====================================================================
        if "recovery_busy_wait" in cases:
            fifo = run_dir / "case_recovery_busy.fifo"
            fifo.unlink(missing_ok=True)
            os.mkfifo(fifo)
            log_r = out_dir / "daemon_recovery_busy_wait.log"
            env_r = dict(base_env, **{hook_env: str(fifo)})
            d, df = cluster.start_daemon(args.daemon, log_r, args.gpu_devices, extra_env=env_r)
            wfd = -1
            t_hold = None
            try:
                hold_res = {}
                if args.mode != "gpu-proxy":
                    def run_load_a():
                        r = cluster.psql("SELECT pg_cuvs_load('load_rec_a_idx');", check=False, timeout=45)
                        hold_res["rc"] = r.returncode
                        hold_res["stdout"] = r.stdout.strip()
                        hold_res["stderr"] = r.stderr.strip()
                    t_hold = threading.Thread(target=run_load_a)
                    t_hold.start()

                wfd = wait_for(
                    lambda: (fd if (fd := open_gate_nonblock(fifo)) >= 0 else None),
                    f"load_rec_a recovery hitting {hook_env}",
                    timeout=30, step=0.02,
                )
                fifo.unlink(missing_ok=True)

                load_out = {}
                t0 = time.monotonic()
                def call_load_b():
                    r = cluster.psql("SELECT pg_cuvs_load('load_rec_b_idx');", check=False, timeout=45)
                    load_out["rc"] = r.returncode
                    load_out["stdout"] = r.stdout.strip()
                    load_out["stderr"] = r.stderr.strip()
                    load_out["elapsed_s"] = round(time.monotonic() - t0, 3)

                t_load = threading.Thread(target=call_load_b)
                t_load.start()
                time.sleep(0.45)
                waited = t_load.is_alive()
                os.write(wfd, b"1")
                os.close(wfd)
                wfd = -1
                if t_hold is not None:
                    t_hold.join(timeout=30)
                t_load.join(timeout=30)
                assert not t_load.is_alive(), "pg_cuvs_load thread hung"

                log_txt = log_r.read_text(errors="replace")
                search_ok = verify_gpu_search_b(cluster) if load_out["rc"] == 0 else False
                report["cases"]["recovery_busy_wait"] = {
                    **load_out,
                    "holder_result": hold_res,
                    "waited_while_recovery_held": waited,
                    "search_after_load_ok": search_ok,
                    "log_has_wait_recovery_busy": bool(re.search(r"\[page_recovery_wait\][^\n]*reason=recovery_busy", log_txt)),
                    "log_has_no_capacity_1": "no_capacity=1" in log_txt,
                }
                print(f"[recovery_busy_wait] {json.dumps(report['cases']['recovery_busy_wait'])}", flush=True)
                assert load_out["rc"] == 0, f"recovery_busy_wait FAILED: {load_out['stderr']}"
                assert load_out["stdout"] in ("loaded", "already resident")
                assert waited, "pg_cuvs_load did not wait while recovery held GPU"
                assert search_ok, "GPU search after load failed"
                assert report["cases"]["recovery_busy_wait"]["log_has_wait_recovery_busy"]
                assert not report["cases"]["recovery_busy_wait"]["log_has_no_capacity_1"]
            finally:
                if wfd >= 0:
                    try:
                        os.write(wfd, b"1"); os.close(wfd)
                    except OSError:
                        pass
                fifo.unlink(missing_ok=True)
                if t_hold is not None:
                    t_hold.join(timeout=15)
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 3: busy_timeout — SQLSTATE 55P03 + distinct errmsg + 4 attempts + status view
        # =====================================================================
        if "busy_timeout" in cases:
            fifo = run_dir / "case_timeout.fifo"
            fifo.unlink(missing_ok=True)
            os.mkfifo(fifo)
            log_t = out_dir / "daemon_busy_timeout.log"
            env_t = dict(
                base_env,
                **{hook_env: str(fifo), "CUVS_TEST_PAGE_RECOVERY_WAIT_MS": "120"},
            )
            d, df = cluster.start_daemon(args.daemon, log_t, args.gpu_devices, extra_env=env_t)
            wfd = -1
            t_hold = None
            try:
                if args.mode != "gpu-proxy":
                    t_hold = threading.Thread(
                        target=lambda: cluster.psql("SELECT pg_cuvs_load('load_rec_a_idx');", check=False, timeout=45)
                    )
                    t_hold.start()

                wfd = wait_for(
                    lambda: (fd if (fd := open_gate_nonblock(fifo)) >= 0 else None),
                    f"busy_timeout holder hitting {hook_env}",
                    timeout=30, step=0.02,
                )
                fifo.unlink(missing_ok=True)

                t0 = time.monotonic()
                r = cluster.psql("SELECT pg_cuvs_load('load_rec_b_idx');", check=False, timeout=30)
                elapsed = round(time.monotonic() - t0, 3)
                status_while_deferred = query_search_status(cluster, "load_rec_b_idx")

                os.write(wfd, b"1")
                os.close(wfd)
                wfd = -1
                if t_hold is not None:
                    t_hold.join(timeout=30)
                time.sleep(0.2)

                log_txt = log_t.read_text(errors="replace")
                wait_lines = re.findall(rf"\[page_recovery_wait\] db={db_oid} index={oid_b} ", log_txt)
                report["cases"]["busy_timeout"] = {
                    "rc": r.returncode,
                    "elapsed_s": elapsed,
                    "stderr": r.stderr.strip(),
                    "wait_attempts": len(wait_lines),
                    "status_view": status_while_deferred,
                    "sqlstate_55P03": "55P03:" in r.stderr,
                    "errmsg_distinguishes_busy": "recovery or GPU build is busy" in r.stderr,
                    "stderr_has_busy_detail": "recovery or GPU build" in r.stderr,
                    "log_has_defer_recovery_busy": bool(
                        re.search(r"\[page_recovery_defer\][^\n]*no_capacity=0 recovery_busy=1 build_busy=0 reason=recovery_busy", log_txt)
                    ),
                    "log_has_no_capacity_1": "no_capacity=1" in log_txt,
                }
                print(f"[busy_timeout] {json.dumps(report['cases']['busy_timeout'])}", flush=True)
                assert r.returncode != 0, "expected busy timeout error when recovery held past retries"
                assert report["cases"]["busy_timeout"]["sqlstate_55P03"], f"expected SQLSTATE 55P03: {r.stderr}"
                assert report["cases"]["busy_timeout"]["errmsg_distinguishes_busy"], f"missing busy errmsg: {r.stderr}"
                assert len(wait_lines) >= 4, f"expected 4 backend retry attempts, saw {len(wait_lines)}:\n{log_txt}"
                assert status_while_deferred is not None, "missing pg_stat_gpu_search row after busy_timeout"
                assert not status_while_deferred["resident"]
                assert status_while_deferred["last_status"] == "page_recovery_busy", f"unexpected status: {status_while_deferred}"
                assert "recovery_busy" in status_while_deferred["last_error"]
                assert report["cases"]["busy_timeout"]["log_has_defer_recovery_busy"]
                assert not report["cases"]["busy_timeout"]["log_has_no_capacity_1"]
            finally:
                if wfd >= 0:
                    try:
                        os.write(wfd, b"1"); os.close(wfd)
                    except OSError:
                        pass
                fifo.unlink(missing_ok=True)
                if t_hold is not None:
                    t_hold.join(timeout=15)
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 4: real_oom — SQLSTATE 53200 + distinct errmsg + fast fail + status view
        # =====================================================================
        if "real_oom" in cases:
            log_o = out_dir / "daemon_real_oom.log"
            d, df = cluster.start_daemon(
                args.daemon, log_o, args.gpu_devices,
                extra_args=["--max-vram-mb", "1"],
                extra_env=base_env,
            )
            try:
                t0 = time.monotonic()
                r = cluster.psql("SELECT pg_cuvs_load('load_rec_b_idx');", check=False, timeout=20)
                elapsed = round(time.monotonic() - t0, 3)
                status_oom = query_search_status(cluster, "load_rec_b_idx")
                log_txt = log_o.read_text(errors="replace")
                report["cases"]["real_oom"] = {
                    "rc": r.returncode,
                    "elapsed_s": elapsed,
                    "stderr": r.stderr.strip(),
                    "fast_fail_no_wait": elapsed < 2.0,
                    "sqlstate_53200": "53200:" in r.stderr,
                    "errmsg_distinguishes_oom": "insufficient GPU capacity" in r.stderr,
                    "stderr_has_capacity_detail": "Insufficient GPU capacity" in r.stderr,
                    "status_view": status_oom,
                    "log_has_defer_no_capacity": bool(
                        re.search(r"\[page_recovery_defer\][^\n]*no_capacity=1 recovery_busy=0 build_busy=0 reason=no_capacity", log_txt)
                    ),
                }
                print(f"[real_oom] {json.dumps(report['cases']['real_oom'])}", flush=True)
                assert r.returncode != 0, "expected OOM failure under --max-vram-mb 1"
                assert report["cases"]["real_oom"]["sqlstate_53200"], f"expected SQLSTATE 53200: {r.stderr}"
                assert report["cases"]["real_oom"]["errmsg_distinguishes_oom"], f"missing OOM errmsg: {r.stderr}"
                assert report["cases"]["real_oom"]["fast_fail_no_wait"], f"real_oom waited too long: {elapsed}s"
                assert status_oom is not None, "missing pg_stat_gpu_search row after real_oom"
                assert not status_oom["resident"]
                assert status_oom["last_status"] == "oom_fallback", f"unexpected status: {status_oom}"
                assert "no_capacity" in status_oom["last_error"]
                assert report["cases"]["real_oom"]["log_has_defer_no_capacity"]
            finally:
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 5 & 6: heap_lock_wait + heap_lock_timeout (ShareUpdateExclusiveLock overlap)
        # =====================================================================
        if "heap_lock_wait" in cases or "heap_lock_timeout" in cases:
            # Remove load_rec_b_idx checkpoints before starting daemon so fold-enabled
            # GPU mode must spool the heap (from < meta.n_slots) and take ShareUpdateExclusiveLock.
            ckpt_b = cluster.idx_dir / f"{db_oid}_{oid_b}"
            if ckpt_b.exists():
                shutil.rmtree(ckpt_b)
            log_l = out_dir / "daemon_heap_lock.log"
            d, df = cluster.start_daemon(args.daemon, log_l, args.gpu_devices, extra_env=base_env)
            try:
                if "heap_lock_wait" in cases:
                    # Acquire ShareUpdateExclusiveLock BEFORE unloading so a background
                    # recovery sweep cannot rehydrate load_rec_b_idx before pg_cuvs_load().
                    p_lock = hold_table_lock(cluster, "load_rec_b")
                    load_out = {}
                    t0 = time.monotonic()
                    try:
                        if ckpt_b.exists():
                            shutil.rmtree(ckpt_b)
                        cluster.psql("SELECT pg_cuvs_unload('load_rec_b_idx');", check=False)
                        def call_load_lock():
                            r = cluster.psql("SELECT pg_cuvs_load('load_rec_b_idx');", check=False, timeout=45)
                            load_out.update(
                                rc=r.returncode, stdout=r.stdout.strip(),
                                stderr=r.stderr.strip(), elapsed_s=round(time.monotonic() - t0, 3),
                            )
                        t_l = threading.Thread(target=call_load_lock)
                        t_l.start()
                        time.sleep(0.35)
                        waited = t_l.is_alive()
                        release_table_lock(p_lock)
                        p_lock = None
                        t_l.join(timeout=30)
                        assert not t_l.is_alive(), "heap_lock_wait thread hung"
                    finally:
                        release_table_lock(p_lock)

                    res_ok = is_resident(cluster, "load_rec_b_idx")
                    search_ok = verify_gpu_search_b(cluster) if res_ok else False
                    report["cases"]["heap_lock_wait"] = {
                        **load_out,
                        "waited_while_locked": waited,
                        "resident_after": res_ok,
                        "search_after_load_ok": search_ok,
                    }
                    print(f"[heap_lock_wait] {json.dumps(report['cases']['heap_lock_wait'])}", flush=True)
                    assert waited, "pg_cuvs_load did not wait while ShareUpdateExclusiveLock held"
                    assert load_out["rc"] == 0 and load_out["stdout"] in ("loaded", "already resident")
                    assert "WARNING:" not in load_out["stderr"], f"unexpected lock warning: {load_out['stderr']}"
                    assert res_ok, "load_rec_b_idx not resident after heap_lock_wait"
                    assert search_ok, "GPU search failed after heap_lock_wait"

                if "heap_lock_timeout" in cases:
                    p_lock = hold_table_lock(cluster, "load_rec_b")
                    try:
                        if ckpt_b.exists():
                            shutil.rmtree(ckpt_b)
                        cluster.psql("SELECT pg_cuvs_unload('load_rec_b_idx');", check=False)
                        t0 = time.monotonic()
                        r = cluster.psql(
                            "SET lock_timeout = '300ms'; SELECT pg_cuvs_load('load_rec_b_idx');",
                            check=False, timeout=20,
                        )
                        elapsed = round(time.monotonic() - t0, 3)
                        res_after = is_resident(cluster, "load_rec_b_idx")
                    finally:
                        release_table_lock(p_lock)
                    report["cases"]["heap_lock_timeout"] = {
                        "rc": r.returncode,
                        "elapsed_s": elapsed,
                        "stdout": r.stdout.strip(),
                        "stderr": r.stderr.strip(),
                        "sqlstate_55P03": "55P03:" in r.stderr,
                        "errmsg_table_lock_busy": "table lock is busy" in r.stderr,
                        "resident_after": res_after,
                    }
                    print(f"[heap_lock_timeout] {json.dumps(report['cases']['heap_lock_timeout'])}", flush=True)
                    assert r.returncode != 0, f"expected 55P03 on heap lock timeout, got rc=0 stdout={r.stdout!r}"
                    assert elapsed >= 0.25, f"heap_lock_timeout returned too early: {elapsed}s"
                    assert report["cases"]["heap_lock_timeout"]["sqlstate_55P03"], f"expected 55P03: {r.stderr}"
                    assert report["cases"]["heap_lock_timeout"]["errmsg_table_lock_busy"], f"missing table lock busy errmsg: {r.stderr}"
                    assert not res_after, "graph unexpectedly resident after timed-out load"
            finally:
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 7: concurrent_loads — 4 concurrent loads on same index + 2 indexes on same heap
        # =====================================================================
        if "concurrent_loads" in cases:
            log_c = out_dir / "daemon_concurrent_loads.log"
            d, df = cluster.start_daemon(args.daemon, log_c, args.gpu_devices, extra_env=base_env)
            try:
                cluster.psql(
                    "DROP INDEX IF EXISTS load_rec_b_idx2; "
                    "CREATE INDEX load_rec_b_idx2 ON load_rec_b USING cagra (v vector_l2_ops);"
                )
                oid_b2 = int(cluster.psql("SELECT 'load_rec_b_idx2'::regclass::oid;").stdout.strip())
                for oid_x in (oid_b, oid_b2):
                    ckpt_x = cluster.idx_dir / f"{db_oid}_{oid_x}"
                    if ckpt_x.exists():
                        shutil.rmtree(ckpt_x)

                # Sub-test A: 2 concurrent loads on two page indexes sharing heap load_rec_b
                cluster.psql("SELECT pg_cuvs_unload('load_rec_b_idx'); SELECT pg_cuvs_unload('load_rec_b_idx2');", check=False)
                bar2 = threading.Barrier(2)
                pair_res = {}
                def load_pair(name):
                    bar2.wait()
                    r = cluster.psql(f"SELECT pg_cuvs_load('{name}');", check=False, timeout=60)
                    pair_res[name] = {"rc": r.returncode, "stdout": r.stdout.strip(), "stderr": r.stderr.strip()}
                th_p = [threading.Thread(target=load_pair, args=(n,)) for n in ("load_rec_b_idx", "load_rec_b_idx2")]
                for t in th_p: t.start()
                for t in th_p: t.join(timeout=60)
                res_b1 = is_resident(cluster, "load_rec_b_idx")
                res_b2 = is_resident(cluster, "load_rec_b_idx2")
                cluster.psql("DROP INDEX IF EXISTS load_rec_b_idx2;")

                # Sub-test B: 4 concurrent loads on the same index load_rec_b_idx
                cluster.psql("SELECT pg_cuvs_unload('load_rec_b_idx');", check=False)
                bar4 = threading.Barrier(4)
                quad_res = [None] * 4
                def load_quad(i):
                    bar4.wait()
                    r = cluster.psql("SELECT pg_cuvs_load('load_rec_b_idx');", check=False, timeout=60)
                    quad_res[i] = {"rc": r.returncode, "stdout": r.stdout.strip(), "stderr": r.stderr.strip()}
                th_q = [threading.Thread(target=load_quad, args=(i,)) for i in range(4)]
                for t in th_q: t.start()
                for t in th_q: t.join(timeout=60)
                res_quad = is_resident(cluster, "load_rec_b_idx")
                search_ok = verify_gpu_search_b(cluster)

                report["cases"]["concurrent_loads"] = {
                    "pair_same_heap": pair_res,
                    "res_b1": res_b1,
                    "res_b2": res_b2,
                    "quad_same_index": quad_res,
                    "res_quad": res_quad,
                    "search_ok": search_ok,
                }
                print(f"[concurrent_loads] {json.dumps(report['cases']['concurrent_loads'])}", flush=True)
                assert all(v["rc"] == 0 and "WARNING:" not in v["stderr"] for v in pair_res.values()), f"same-heap concurrent load failed/warned: {pair_res}"
                assert res_b1 and res_b2, f"both indexes must be resident: b1={res_b1} b2={res_b2}"
                assert all(v and v["rc"] == 0 and "WARNING:" not in v["stderr"] and v["stdout"] in ("loaded", "already resident") for v in quad_res), f"quad load failed/warned: {quad_res}"
                assert res_quad and search_ok
            finally:
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 8: backend_retry_succeeds — attempt 0 defers (WAIT_MS=150), attempt 1 succeeds
        # =====================================================================
        if "backend_retry_succeeds" in cases:
            fifo = run_dir / "case_retry_ok.fifo"
            fifo.unlink(missing_ok=True)
            os.mkfifo(fifo)
            log_rt = out_dir / "daemon_backend_retry_succeeds.log"
            env_rt = dict(base_env, **{hook_env: str(fifo), "CUVS_TEST_PAGE_RECOVERY_WAIT_MS": "150"})
            d, df = cluster.start_daemon(args.daemon, log_rt, args.gpu_devices, extra_env=env_rt)
            wfd = -1
            t_hold = None
            try:
                if args.mode != "gpu-proxy":
                    t_hold = threading.Thread(
                        target=lambda: cluster.psql("SELECT pg_cuvs_load('load_rec_a_idx');", check=False, timeout=45)
                    )
                    t_hold.start()
                wfd = wait_for(
                    lambda: (fd if (fd := open_gate_nonblock(fifo)) >= 0 else None),
                    f"backend_retry_succeeds holder hitting {hook_env}",
                    timeout=30, step=0.02,
                )
                fifo.unlink(missing_ok=True)

                load_out = {}
                t0 = time.monotonic()
                def call_load_retry():
                    r = cluster.psql("SELECT pg_cuvs_load('load_rec_b_idx');", check=False, timeout=45)
                    load_out.update(
                        rc=r.returncode, stdout=r.stdout.strip(),
                        stderr=r.stderr.strip(), elapsed_s=round(time.monotonic() - t0, 3),
                    )
                t_l = threading.Thread(target=call_load_retry)
                t_l.start()
                # Wait until attempt 0 defers with recovery_busy, then release GPU so attempt 1 succeeds!
                wait_for(
                    lambda: f"[page_recovery_defer] db={db_oid} index={oid_b} " in log_rt.read_text(errors="replace"),
                    "attempt 0 [page_recovery_defer] before releasing GPU",
                    timeout=10, step=0.02,
                )
                os.write(wfd, b"1")
                os.close(wfd)
                wfd = -1
                if t_hold is not None:
                    t_hold.join(timeout=30)
                t_l.join(timeout=30)
                assert not t_l.is_alive(), "backend_retry_succeeds hung"

                log_txt = log_rt.read_text(errors="replace")
                status_after = query_search_status(cluster, "load_rec_b_idx")
                search_ok = verify_gpu_search_b(cluster) if load_out["rc"] == 0 else False
                report["cases"]["backend_retry_succeeds"] = {
                    **load_out,
                    "had_attempt0_defer": f"[page_recovery_defer] db={db_oid} index={oid_b} " in log_txt,
                    "status_after": status_after,
                    "search_ok": search_ok,
                }
                print(f"[backend_retry_succeeds] {json.dumps(report['cases']['backend_retry_succeeds'])}", flush=True)
                assert load_out["rc"] == 0 and load_out["stdout"] in ("loaded", "already resident")
                assert report["cases"]["backend_retry_succeeds"]["had_attempt0_defer"]
                assert status_after and status_after["resident"] and status_after["last_status"] == "ok"
                assert search_ok
            finally:
                if wfd >= 0:
                    try:
                        os.write(wfd, b"1"); os.close(wfd)
                    except OSError:
                        pass
                fifo.unlink(missing_ok=True)
                if t_hold is not None:
                    t_hold.join(timeout=15)
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 9: cancel_during_wait — statement_timeout + pg_cancel_backend()
        # =====================================================================
        if "cancel_during_wait" in cases:
            fifo = run_dir / "case_cancel.fifo"
            fifo.unlink(missing_ok=True)
            os.mkfifo(fifo)
            log_cn = out_dir / "daemon_cancel_during_wait.log"
            env_cn = dict(base_env, **{hook_env: str(fifo)})
            d, df = cluster.start_daemon(args.daemon, log_cn, args.gpu_devices, extra_env=env_cn)
            wfd = -1
            t_hold = None
            try:
                if args.mode != "gpu-proxy":
                    t_hold = threading.Thread(
                        target=lambda: cluster.psql("SELECT pg_cuvs_load('load_rec_a_idx');", check=False, timeout=45)
                    )
                    t_hold.start()
                wfd = wait_for(
                    lambda: (fd if (fd := open_gate_nonblock(fifo)) >= 0 else None),
                    f"cancel_during_wait holder hitting {hook_env}",
                    timeout=30, step=0.02,
                )
                fifo.unlink(missing_ok=True)

                # Sub-case A: statement_timeout
                t0 = time.monotonic()
                r_st = cluster.psql(
                    "SET statement_timeout = '300ms'; SELECT pg_cuvs_load('load_rec_b_idx');",
                    check=False, timeout=15,
                )
                st_elapsed = round(time.monotonic() - t0, 3)

                # Sub-case B: pg_cancel_backend()
                cancel_out = {}
                t1 = time.monotonic()
                def run_cancel_target():
                    r = cluster.psql(
                        "SET application_name = 'load_cancel_target'; SELECT pg_cuvs_load('load_rec_b_idx');",
                        check=False, timeout=20,
                    )
                    cancel_out.update(
                        rc=r.returncode, stderr=r.stderr.strip(),
                        elapsed_s=round(time.monotonic() - t1, 3),
                    )
                t_cn = threading.Thread(target=run_cancel_target)
                t_cn.start()
                pid = wait_for(
                    lambda: cluster.psql(
                        "SELECT pid FROM pg_stat_activity "
                        "WHERE application_name = 'load_cancel_target' AND state = 'active' LIMIT 1;"
                    ).stdout.strip(),
                    "cancel target backend in pg_stat_activity",
                    timeout=10, step=0.05,
                )
                time.sleep(0.15)
                cluster.psql(f"SELECT pg_cancel_backend({pid});")
                t_cn.join(timeout=15)
                assert not t_cn.is_alive(), "pg_cancel_backend target hung"

                os.write(wfd, b"1")
                os.close(wfd)
                wfd = -1
                if t_hold is not None:
                    t_hold.join(timeout=30)

                # Daemon must still be healthy and able to load afterward.
                r_post = cluster.psql("SELECT pg_cuvs_load('load_rec_b_idx');", check=False, timeout=30)
                report["cases"]["cancel_during_wait"] = {
                    "stmt_timeout_rc": r_st.returncode,
                    "stmt_timeout_elapsed_s": st_elapsed,
                    "stmt_timeout_57014": "57014:" in r_st.stderr,
                    "cancel_backend": cancel_out,
                    "cancel_backend_57014": "57014:" in cancel_out.get("stderr", ""),
                    "post_cancel_load_rc": r_post.returncode,
                    "post_cancel_load_out": r_post.stdout.strip(),
                }
                print(f"[cancel_during_wait] {json.dumps(report['cases']['cancel_during_wait'])}", flush=True)
                assert r_st.returncode != 0 and "57014:" in r_st.stderr and st_elapsed < 3.0
                assert cancel_out["rc"] != 0 and "57014:" in cancel_out["stderr"] and cancel_out["elapsed_s"] < 3.0
                assert r_post.returncode == 0 and r_post.stdout.strip() in ("loaded", "already resident")
            finally:
                if wfd >= 0:
                    try:
                        os.write(wfd, b"1"); os.close(wfd)
                    except OSError:
                        pass
                fifo.unlink(missing_ok=True)
                if t_hold is not None:
                    t_hold.join(timeout=15)
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 10: cancel_during_heap_lock_wait — statement_timeout + pg_cancel_backend()
        # =====================================================================
        if "cancel_during_heap_lock_wait" in cases:
            ckpt_b = cluster.idx_dir / f"{db_oid}_{oid_b}"
            if ckpt_b.exists():
                shutil.rmtree(ckpt_b)
            log_cl = out_dir / "daemon_cancel_heap_lock.log"
            d, df = cluster.start_daemon(args.daemon, log_cl, args.gpu_devices, extra_env=base_env)
            p_lock = None
            try:
                p_lock = hold_table_lock(cluster, "load_rec_b")
                if ckpt_b.exists():
                    shutil.rmtree(ckpt_b)
                cluster.psql("SELECT pg_cuvs_unload('load_rec_b_idx');", check=False)

                # Sub-case A: statement_timeout during heap ShareUpdateExclusiveLock wait
                t0 = time.monotonic()
                r_st = cluster.psql(
                    "SET statement_timeout = '300ms'; SELECT pg_cuvs_load('load_rec_b_idx');",
                    check=False, timeout=15,
                )
                st_elapsed = round(time.monotonic() - t0, 3)

                # Sub-case B: pg_cancel_backend() during heap ShareUpdateExclusiveLock wait
                cancel_out = {}
                t1 = time.monotonic()
                def run_heap_cancel_target():
                    r = cluster.psql(
                        "SET application_name = 'heap_lock_cancel_target'; "
                        "SELECT pg_cuvs_load('load_rec_b_idx');",
                        check=False, timeout=20,
                    )
                    cancel_out.update(
                        rc=r.returncode, stderr=r.stderr.strip(),
                        elapsed_s=round(time.monotonic() - t1, 3),
                    )
                t_cn = threading.Thread(target=run_heap_cancel_target)
                t_cn.start()
                act = wait_for(
                    lambda: cluster.psql(
                        "SELECT pid || '|' || coalesce(wait_event_type, '') "
                        "FROM pg_stat_activity "
                        "WHERE application_name = 'heap_lock_cancel_target' "
                        "AND state = 'active' LIMIT 1;"
                    ).stdout.strip(),
                    "heap_lock_cancel_target in pg_stat_activity",
                    timeout=10, step=0.05,
                )
                time.sleep(0.15)
                act_now = cluster.psql(
                    "SELECT pid || '|' || coalesce(wait_event_type, '') || '|' || coalesce(wait_event, '') "
                    "FROM pg_stat_activity "
                    "WHERE application_name = 'heap_lock_cancel_target' LIMIT 1;"
                ).stdout.strip()
                pid = act.split("|", 1)[0]
                cluster.psql(f"SELECT pg_cancel_backend({pid});")
                t_cn.join(timeout=15)
                assert not t_cn.is_alive(), "heap_lock_cancel_target hung"

                release_table_lock(p_lock)
                p_lock = None

                r_post = cluster.psql("SELECT pg_cuvs_load('load_rec_b_idx');", check=False, timeout=30)
                res_post = is_resident(cluster, "load_rec_b_idx")
                report["cases"]["cancel_during_heap_lock_wait"] = {
                    "stmt_timeout_rc": r_st.returncode,
                    "stmt_timeout_elapsed_s": st_elapsed,
                    "stmt_timeout_57014": "57014:" in r_st.stderr,
                    "cancel_backend_activity": act_now,
                    "cancel_backend": cancel_out,
                    "cancel_backend_57014": "57014:" in cancel_out.get("stderr", ""),
                    "post_cancel_load_rc": r_post.returncode,
                    "post_cancel_load_out": r_post.stdout.strip(),
                    "resident_after": res_post,
                }
                print(f"[cancel_during_heap_lock_wait] {json.dumps(report['cases']['cancel_during_heap_lock_wait'])}", flush=True)
                assert r_st.returncode != 0 and "57014:" in r_st.stderr and st_elapsed < 3.0, r_st.stderr
                assert cancel_out["rc"] != 0 and "57014:" in cancel_out["stderr"] and cancel_out["elapsed_s"] < 3.0, cancel_out
                assert r_post.returncode == 0 and r_post.stdout.strip() in ("loaded", "already resident") and res_post
            finally:
                release_table_lock(p_lock)
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 11: drop_index_during_heap_lock_wait — DROP INDEX + unrelated SELECT
        # must not hit a hidden 60 s deadlock during heap lock or daemon wait.
        # =====================================================================
        if "drop_index_during_heap_lock_wait" in cases:
            fifo = run_dir / "case_drop_daemon.fifo"
            fifo.unlink(missing_ok=True)
            os.mkfifo(fifo)
            log_dr = out_dir / "daemon_drop_index_cross.log"
            env_dr = dict(base_env)
            d, df = cluster.start_daemon(args.daemon, log_dr, args.gpu_devices, extra_env=env_dr)
            p_lock = None
            wfd = -1
            t_hold = None
            try:
                cluster.psql(f"""
                    DROP TABLE IF EXISTS load_rec_drop;
                    CREATE TABLE load_rec_drop (id int PRIMARY KEY, v vector({DIM}) NOT NULL);
                    INSERT INTO load_rec_drop
                    SELECT i, (SELECT array_agg(CASE WHEN k = 1 THEN (i * 5)::real ELSE ((i + k) % 13)::real END)
                               FROM generate_series(1, {DIM}) k)::vector({DIM})
                    FROM generate_series(1, 256) i;
                """)

                def run_drop_cross(order: str):
                    cluster.psql(
                        "DROP INDEX IF EXISTS load_rec_drop_idx; "
                        "CREATE INDEX load_rec_drop_idx ON load_rec_drop USING cagra (v vector_l2_ops);"
                    )
                    oid_d = int(cluster.psql("SELECT 'load_rec_drop_idx'::regclass::oid;").stdout.strip())
                    ckpt_d = cluster.idx_dir / f"{db_oid}_{oid_d}"
                    lp = hold_table_lock(cluster, "load_rec_drop")
                    load_res, drop_res, sel_res = {}, {}, {}
                    t_rel_holder = [0.0]
                    try:
                        if ckpt_d.exists():
                            shutil.rmtree(ckpt_d)
                        cluster.psql("SELECT pg_cuvs_unload('load_rec_drop_idx');", check=False)

                        def run_loader():
                            t_s = time.monotonic()
                            r = cluster.psql(
                                "SET application_name = 'drop_cross_loader'; "
                                "SELECT pg_cuvs_load('load_rec_drop_idx');",
                                check=False, timeout=90,
                            )
                            load_res.update(
                                rc=r.returncode, stdout=r.stdout.strip(), stderr=r.stderr.strip(),
                                total_s=round(time.monotonic() - t_s, 3),
                                after_release_s=round(time.monotonic() - t_rel_holder[0], 3)
                                if t_rel_holder[0] else None,
                            )

                        def run_drop():
                            t_s = time.monotonic()
                            r = cluster.psql(
                                "SET application_name = 'drop_cross_drop'; "
                                "DROP INDEX load_rec_drop_idx;",
                                check=False, timeout=90,
                            )
                            drop_res.update(
                                rc=r.returncode, stdout=r.stdout.strip(), stderr=r.stderr.strip(),
                                total_s=round(time.monotonic() - t_s, 3),
                                after_release_s=round(time.monotonic() - t_rel_holder[0], 3)
                                if t_rel_holder[0] else None,
                            )

                        def run_select():
                            t_s = time.monotonic()
                            r = cluster.psql(
                                "SET application_name = 'drop_cross_select'; "
                                "SELECT count(*) FROM load_rec_drop;",
                                check=False, timeout=90,
                            )
                            sel_res.update(
                                rc=r.returncode, stdout=r.stdout.strip(), stderr=r.stderr.strip(),
                                total_s=round(time.monotonic() - t_s, 3),
                                after_release_s=round(time.monotonic() - t_rel_holder[0], 3)
                                if t_rel_holder[0] else None,
                            )

                        t_l = threading.Thread(target=run_loader)
                        t_r = threading.Thread(target=run_drop)
                        t_s = threading.Thread(target=run_select)
                        if order == "loader_first":
                            t_l.start()
                            wait_for(
                                lambda: cluster.psql(
                                    "SELECT pid FROM pg_stat_activity "
                                    "WHERE application_name = 'drop_cross_loader' AND state = 'active' LIMIT 1;"
                                ).stdout.strip(),
                                "drop_cross_loader active",
                                timeout=10, step=0.05,
                            )
                            time.sleep(0.35)
                            t_r.start()
                            wait_for(
                                lambda: cluster.psql(
                                    "SELECT pid FROM pg_stat_activity "
                                    "WHERE application_name = 'drop_cross_drop' AND wait_event_type = 'Lock' LIMIT 1;"
                                ).stdout.strip(),
                                "drop_cross_drop queued on Lock",
                                timeout=10, step=0.05,
                            )
                        else:
                            t_r.start()
                            wait_for(
                                lambda: cluster.psql(
                                    "SELECT pid FROM pg_stat_activity "
                                    "WHERE application_name = 'drop_cross_drop' AND wait_event_type = 'Lock' LIMIT 1;"
                                ).stdout.strip(),
                                "drop_cross_drop queued on Lock (reverse)",
                                timeout=10, step=0.05,
                            )
                            t_l.start()
                            wait_for(
                                lambda: cluster.psql(
                                    "SELECT pid FROM pg_stat_activity "
                                    "WHERE application_name = 'drop_cross_loader' AND state = 'active' LIMIT 1;"
                                ).stdout.strip(),
                                "drop_cross_loader active (reverse)",
                                timeout=10, step=0.05,
                            )
                            time.sleep(0.35)

                        t_s.start()
                        wait_for(
                            lambda: cluster.psql(
                                "SELECT pid FROM pg_stat_activity "
                                "WHERE application_name = 'drop_cross_select' AND wait_event_type = 'Lock' LIMIT 1;"
                            ).stdout.strip(),
                            "drop_cross_select queued behind DROP INDEX",
                            timeout=10, step=0.05,
                        )
                        t_rel_holder[0] = time.monotonic()
                        release_table_lock(lp)
                        lp = None
                        t_r.join(timeout=85)
                        t_s.join(timeout=85)
                        t_l.join(timeout=85)
                        assert not t_r.is_alive() and not t_s.is_alive() and not t_l.is_alive(), "threads hung"
                    finally:
                        release_table_lock(lp)
                    return {"loader": load_res, "drop": drop_res, "select": sel_res}

                res_lf = run_drop_cross("loader_first")
                print(f"[drop_index_during_heap_lock_wait:loader_first] {json.dumps(res_lf)}", flush=True)
                assert res_lf["drop"]["rc"] == 0, f"DROP INDEX failed (loader_first): {res_lf}"
                assert res_lf["drop"]["after_release_s"] < 5.0, f"DROP INDEX stalled (loader_first): {res_lf}"
                assert res_lf["select"]["rc"] == 0 and res_lf["select"]["stdout"] == "256", f"SELECT failed: {res_lf}"
                assert res_lf["select"]["after_release_s"] < 5.0, f"SELECT stalled (loader_first): {res_lf}"
                assert res_lf["loader"]["after_release_s"] < 5.0, f"loader stalled (loader_first): {res_lf}"
                assert "WARNING:" not in res_lf["loader"]["stderr"], f"unexpected lock warning (loader_first): {res_lf}"
                assert "40P01" not in res_lf["loader"]["stderr"] and "deadlock detected" not in res_lf["loader"]["stderr"], f"loader died in a deadlock (loader_first): {res_lf}"

                res_df = run_drop_cross("drop_first")
                print(f"[drop_index_during_heap_lock_wait:drop_first] {json.dumps(res_df)}", flush=True)
                assert res_df["drop"]["rc"] == 0, f"DROP INDEX failed (drop_first): {res_df}"
                assert res_df["drop"]["after_release_s"] < 5.0, f"DROP INDEX stalled (drop_first): {res_df}"
                assert res_df["select"]["rc"] == 0 and res_df["select"]["stdout"] == "256", f"SELECT failed: {res_df}"
                assert res_df["select"]["after_release_s"] < 5.0, f"SELECT stalled (drop_first): {res_df}"
                assert res_df["loader"]["after_release_s"] < 5.0, f"loader stalled (drop_first): {res_df}"
                assert res_df["loader"]["rc"] != 0, f"loader should not succeed on dropped index: {res_df}"
                assert "WARNING:" not in res_df["loader"]["stderr"], f"unexpected lock warning (drop_first): {res_df}"
                assert "40P01" not in res_df["loader"]["stderr"] and "deadlock detected" not in res_df["loader"]["stderr"], f"loader died in a deadlock (drop_first): {res_df}"

                # Sub-case C: DROP INDEX + SELECT while loader waits in daemon GPU busy
                cluster.psql(
                    "DROP INDEX IF EXISTS load_rec_drop_idx; "
                    "CREATE INDEX load_rec_drop_idx ON load_rec_drop USING cagra (v vector_l2_ops);"
                )
                oid_d3 = int(cluster.psql("SELECT 'load_rec_drop_idx'::regclass::oid;").stdout.strip())
                cluster.stop_daemon(d, df)
                d, df = None, None
                log_dr3 = out_dir / "daemon_drop_index_daemon_wait.log"
                env_dr3 = dict(base_env, **{hook_env: str(fifo)})
                d, df = cluster.start_daemon(args.daemon, log_dr3, args.gpu_devices, extra_env=env_dr3)
                if args.mode != "gpu-proxy":
                    t_hold = threading.Thread(
                        target=lambda: cluster.psql("SELECT pg_cuvs_load('load_rec_a_idx');", check=False, timeout=45)
                    )
                    t_hold.start()
                wfd = wait_for(
                    lambda: (fd if (fd := open_gate_nonblock(fifo)) >= 0 else None),
                    f"drop_during_daemon_wait holder hitting {hook_env}",
                    timeout=30, step=0.02,
                )
                fifo.unlink(missing_ok=True)
                cluster.psql("SELECT pg_cuvs_unload('load_rec_drop_idx');", check=False)

                load3 = {}
                def run_loader3():
                    t_s = time.monotonic()
                    r = cluster.psql("SELECT pg_cuvs_load('load_rec_drop_idx');", check=False, timeout=45)
                    load3.update(
                        rc=r.returncode, stdout=r.stdout.strip(), stderr=r.stderr.strip(),
                        elapsed_s=round(time.monotonic() - t_s, 3),
                    )
                t_l3 = threading.Thread(target=run_loader3)
                t_l3.start()
                wait_for(
                    lambda: f"[page_recovery_wait] db={db_oid} index={oid_d3} " in log_dr3.read_text(errors="replace"),
                    "load_rec_drop_idx entering [page_recovery_wait]",
                    timeout=15, step=0.02,
                )
                t_d3 = time.monotonic()
                r_d3 = cluster.psql("DROP INDEX load_rec_drop_idx;", check=False, timeout=15)
                drop3_s = round(time.monotonic() - t_d3, 3)
                t_s3 = time.monotonic()
                r_s3 = cluster.psql("SELECT count(*) FROM load_rec_drop;", check=False, timeout=15)
                sel3_s = round(time.monotonic() - t_s3, 3)
                os.write(wfd, b"1")
                os.close(wfd)
                wfd = -1
                if t_hold is not None:
                    t_hold.join(timeout=30)
                t_l3.join(timeout=30)
                assert not t_l3.is_alive(), "loader3 hung"

                res_dw = {
                    "drop_rc": r_d3.returncode, "drop_s": drop3_s, "drop_stderr": r_d3.stderr.strip(),
                    "select_rc": r_s3.returncode, "select_out": r_s3.stdout.strip(), "select_s": sel3_s,
                    "loader": load3,
                }
                print(f"[drop_index_during_heap_lock_wait:daemon_wait] {json.dumps(res_dw)}", flush=True)
                report["cases"]["drop_index_during_heap_lock_wait"] = {
                    "loader_first": res_lf,
                    "drop_first": res_df,
                    "daemon_wait": res_dw,
                }
                assert r_d3.returncode == 0 and drop3_s < 3.0, f"DROP INDEX blocked during daemon wait: {res_dw}"
                assert r_s3.returncode == 0 and r_s3.stdout.strip() == "256" and sel3_s < 3.0, f"SELECT blocked: {res_dw}"
                assert load3["rc"] != 0, f"loader should not succeed after index dropped during daemon wait: {res_dw}"
                assert "WARNING:" not in load3["stderr"], f"unexpected lock warning (daemon_wait): {res_dw}"
                assert "40P01" not in load3["stderr"] and "deadlock detected" not in load3["stderr"], f"loader died in a deadlock (daemon_wait): {res_dw}"

                # Sub-case D: REINDEX INDEX queued ahead of loader exercises canonical
                # heap -> index ordering (no deadlock) AND NOT_CURRENT head-change retry.
                cluster.psql(
                    "DROP INDEX IF EXISTS load_rec_drop_idx; "
                    "CREATE INDEX load_rec_drop_idx ON load_rec_drop USING cagra (v vector_l2_ops);"
                )
                oid_d4 = int(cluster.psql("SELECT 'load_rec_drop_idx'::regclass::oid;").stdout.strip())
                ckpt_d4 = cluster.idx_dir / f"{db_oid}_{oid_d4}"
                lp4 = hold_table_lock(cluster, "load_rec_drop")
                reidx_res, load4_res = {}, {}
                t_rel4 = [0.0]
                try:
                    if ckpt_d4.exists():
                        shutil.rmtree(ckpt_d4)
                    cluster.psql("SELECT pg_cuvs_unload('load_rec_drop_idx');", check=False)

                    def run_reidx():
                        r = cluster.psql(
                            "SET application_name = 'reindex_cross_reindex'; REINDEX INDEX load_rec_drop_idx;",
                            check=False, timeout=60,
                        )
                        reidx_res.update(
                            rc=r.returncode, stderr=r.stderr.strip(),
                            after_release_s=round(time.monotonic() - t_rel4[0], 3) if t_rel4[0] else None,
                        )

                    def run_load4():
                        r = cluster.psql(
                            "SET application_name = 'reindex_cross_loader'; SELECT pg_cuvs_load('load_rec_drop_idx');",
                            check=False, timeout=60,
                        )
                        load4_res.update(
                            rc=r.returncode, stdout=r.stdout.strip(), stderr=r.stderr.strip(),
                            after_release_s=round(time.monotonic() - t_rel4[0], 3) if t_rel4[0] else None,
                        )

                    t_rx = threading.Thread(target=run_reidx)
                    t_l4 = threading.Thread(target=run_load4)
                    t_rx.start()
                    wait_for(
                        lambda: cluster.psql(
                            "SELECT pid FROM pg_stat_activity "
                            "WHERE application_name = 'reindex_cross_reindex' AND wait_event_type = 'Lock' LIMIT 1;"
                        ).stdout.strip(),
                        "reindex_cross_reindex queued on Lock",
                        timeout=10, step=0.05,
                    )
                    t_l4.start()
                    wait_for(
                        lambda: cluster.psql(
                            "SELECT pid FROM pg_stat_activity "
                            "WHERE application_name = 'reindex_cross_loader' AND wait_event_type = 'Lock' LIMIT 1;"
                        ).stdout.strip(),
                        "reindex_cross_loader queued on Lock",
                        timeout=10, step=0.05,
                    )
                    t_rel4[0] = time.monotonic()
                    release_table_lock(lp4)
                    lp4 = None
                    t_rx.join(timeout=45)
                    t_l4.join(timeout=45)
                    assert not t_rx.is_alive() and not t_l4.is_alive(), "reindex cross threads hung"
                finally:
                    release_table_lock(lp4)
                res_rx = {"reindex": reidx_res, "loader": load4_res}
                print(f"[drop_index_during_heap_lock_wait:reindex_not_current] {json.dumps(res_rx)}", flush=True)
                report["cases"]["drop_index_during_heap_lock_wait"]["reindex_not_current"] = res_rx
                assert reidx_res["rc"] == 0 and reidx_res["after_release_s"] < 5.0, f"REINDEX failed/stalled: {res_rx}"
                assert load4_res["rc"] == 0 and load4_res["stdout"] in ("loaded", "already resident"), f"NOT_CURRENT retry failed: {res_rx}"
                assert "WARNING:" not in load4_res["stderr"], f"unexpected lock warning (reindex_not_current): {res_rx}"
                assert load4_res["after_release_s"] < 5.0, f"loader after REINDEX stalled: {res_rx}"
                cluster.psql("DROP TABLE IF EXISTS load_rec_drop;")
            finally:
                if wfd >= 0:
                    try:
                        os.write(wfd, b"1"); os.close(wfd)
                    except OSError:
                        pass
                fifo.unlink(missing_ok=True)
                if t_hold is not None:
                    t_hold.join(timeout=15)
                if d is not None:
                    cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 10: daemon_shutdown_during_wait — daemon SIGTERM wakes waiting backend promptly
        # =====================================================================
        if "daemon_shutdown_during_wait" in cases:
            fifo = run_dir / "case_shutdown.fifo"
            fifo.unlink(missing_ok=True)
            os.mkfifo(fifo)
            log_sd = out_dir / "daemon_shutdown_during_wait.log"
            env_sd = dict(base_env, **{hook_env: str(fifo)})
            d, df = cluster.start_daemon(args.daemon, log_sd, args.gpu_devices, extra_env=env_sd)
            wfd = -1
            t_hold = None
            try:
                if args.mode != "gpu-proxy":
                    t_hold = threading.Thread(
                        target=lambda: cluster.psql("SELECT pg_cuvs_load('load_rec_a_idx');", check=False, timeout=45)
                    )
                    t_hold.start()
                wfd = wait_for(
                    lambda: (fd if (fd := open_gate_nonblock(fifo)) >= 0 else None),
                    f"daemon_shutdown_during_wait holder hitting {hook_env}",
                    timeout=30, step=0.02,
                )
                fifo.unlink(missing_ok=True)

                sd_out = {}
                t0 = time.monotonic()
                def call_load_sd():
                    r = cluster.psql("SELECT pg_cuvs_load('load_rec_b_idx');", check=False, timeout=30)
                    sd_out.update(
                        rc=r.returncode, stderr=r.stderr.strip(),
                        elapsed_s=round(time.monotonic() - t0, 3),
                    )
                t_sd = threading.Thread(target=call_load_sd)
                t_sd.start()
                wait_for(
                    lambda: f"[page_recovery_wait] db={db_oid} index={oid_b} " in log_sd.read_text(errors="replace"),
                    "backend entering [page_recovery_wait] before daemon SIGTERM",
                    timeout=10, step=0.02,
                )
                # Send SIGTERM to daemon, release holder gate so daemon drains cleanly
                d.terminate()
                os.write(wfd, b"1")
                os.close(wfd)
                wfd = -1
                t_sd.join(timeout=15)
                if t_hold is not None:
                    t_hold.join(timeout=15)
                d_rc = cluster.stop_daemon(d, df)
                d, df = None, None
                report["cases"]["daemon_shutdown_during_wait"] = {
                    **sd_out,
                    "daemon_exit_code": d_rc,
                    "no_busy_retry_hang": sd_out.get("elapsed_s", 99) < 5.0,
                }
                print(f"[daemon_shutdown_during_wait] {json.dumps(report['cases']['daemon_shutdown_during_wait'])}", flush=True)
                assert not t_sd.is_alive(), "backend hung after daemon shutdown"
                assert sd_out["rc"] != 0, "expected error when daemon shut down mid-wait"
                assert sd_out["elapsed_s"] < 5.0, f"backend retried too long after daemon stop: {sd_out}"
                assert "55P03:" not in sd_out["stderr"], f"shutdown should not misreport BUSY: {sd_out}"
            finally:
                if wfd >= 0:
                    try:
                        os.write(wfd, b"1"); os.close(wfd)
                    except OSError:
                        pass
                fifo.unlink(missing_ok=True)
                if t_hold is not None:
                    t_hold.join(timeout=15)
                if d is not None:
                    cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 11: pin_during_busy — pg_cuvs_pin() waits & pins; timeout names pg_cuvs_pin()
        # =====================================================================
        if "pin_during_busy" in cases:
            fifo = run_dir / "case_pin.fifo"
            fifo.unlink(missing_ok=True)
            os.mkfifo(fifo)
            log_pn = out_dir / "daemon_pin_during_busy.log"
            env_pn = dict(base_env, **{hook_env: str(fifo)})
            d, df = cluster.start_daemon(args.daemon, log_pn, args.gpu_devices, extra_env=env_pn)
            wfd = -1
            t_hold = None
            try:
                if args.mode != "gpu-proxy":
                    t_hold = threading.Thread(
                        target=lambda: cluster.psql("SELECT pg_cuvs_load('load_rec_a_idx');", check=False, timeout=45)
                    )
                    t_hold.start()
                wfd = wait_for(
                    lambda: (fd if (fd := open_gate_nonblock(fifo)) >= 0 else None),
                    f"pin_during_busy holder hitting {hook_env}",
                    timeout=30, step=0.02,
                )
                fifo.unlink(missing_ok=True)

                pin_out = {}
                t0 = time.monotonic()
                def call_pin_b():
                    r = cluster.psql("SELECT pg_cuvs_pin('load_rec_b_idx');", check=False, timeout=45)
                    pin_out.update(
                        rc=r.returncode, stdout=r.stdout.strip(),
                        stderr=r.stderr.strip(), elapsed_s=round(time.monotonic() - t0, 3),
                    )
                t_p = threading.Thread(target=call_pin_b)
                t_p.start()
                time.sleep(0.4)
                waited = t_p.is_alive()
                os.write(wfd, b"1")
                os.close(wfd)
                wfd = -1
                if t_hold is not None:
                    t_hold.join(timeout=30)
                t_p.join(timeout=30)
                assert not t_p.is_alive(), "pg_cuvs_pin thread hung"

                pinned = cluster.psql(
                    "SELECT count(*) FROM pg_cuvs_index_status() "
                    "WHERE index_oid = 'load_rec_b_idx'::regclass AND state = 'resident' AND pinned;"
                ).stdout.strip()
                unpin = cluster.psql("SELECT pg_cuvs_unpin('load_rec_b_idx');").stdout.strip()

                # Also check pg_cuvs_pin() timeout hint with lock_timeout on heap lock.
                # Lock table BEFORE removing checkpoint & unloading to prevent bg sweep race.
                ckpt_b = cluster.idx_dir / f"{db_oid}_{oid_b}"
                p_lock = hold_table_lock(cluster, "load_rec_b")
                try:
                    if ckpt_b.exists():
                        shutil.rmtree(ckpt_b)
                    cluster.psql("SELECT pg_cuvs_unload('load_rec_b_idx');", check=False)
                    r_pt = cluster.psql(
                        "SET lock_timeout = '250ms'; SELECT pg_cuvs_pin('load_rec_b_idx');",
                        check=False, timeout=20,
                    )
                finally:
                    release_table_lock(p_lock)

                report["cases"]["pin_during_busy"] = {
                    **pin_out,
                    "waited": waited,
                    "pinned_rows": int(pinned),
                    "unpin": unpin,
                    "pin_timeout_55P03": "55P03:" in r_pt.stderr,
                    "pin_timeout_hint_names_pin": "pg_cuvs_pin()" in r_pt.stderr,
                }
                print(f"[pin_during_busy] {json.dumps(report['cases']['pin_during_busy'])}", flush=True)
                assert waited and pin_out["rc"] == 0
                assert pin_out["stdout"] in ("loaded and pinned", "pinned")
                assert int(pinned) == 1 and unpin == "unpinned"
                assert report["cases"]["pin_during_busy"]["pin_timeout_55P03"]
                assert report["cases"]["pin_during_busy"]["pin_timeout_hint_names_pin"], r_pt.stderr
            finally:
                if wfd >= 0:
                    try:
                        os.write(wfd, b"1"); os.close(wfd)
                    except OSError:
                        pass
                fifo.unlink(missing_ok=True)
                if t_hold is not None:
                    t_hold.join(timeout=15)
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 12 (optional, requires PG built with -DCUVS_TEST_HOOKS): bg_spool_overlap
        # =====================================================================
        if "bg_spool_overlap" in cases:
            for f in ("armed", "entered", "release"):
                (spool_gate_dir / f).unlink(missing_ok=True)
            (spool_gate_dir / "armed").write_text("1")
            os.chmod(spool_gate_dir / "armed", 0o666)
            if os.geteuid() == 0:
                run_cmd(["chown", "postgres:postgres", str(spool_gate_dir / "armed")])
            log_sp = out_dir / "daemon_bg_spool_overlap.log"
            d, df = cluster.start_daemon(args.daemon, log_sp, args.gpu_devices, extra_env=base_env)
            t_hold = None
            try:
                if args.mode != "gpu-proxy":
                    t_hold = threading.Thread(
                        target=lambda: cluster.psql("SELECT pg_cuvs_load('load_rec_a_idx');", check=False, timeout=45)
                    )
                    t_hold.start()
                # In gpu-proxy mode, the background recovery launcher automatically
                # starts spooling load_rec_a_idx (base checkpoint + folded rows) and
                # pauses inside spool while holding ShareUpdateExclusiveLock on load_rec_a.
                wait_for(
                    lambda: (spool_gate_dir / "entered").exists(),
                    "recovery worker entering spool gate (holding ShareUpdateExclusiveLock)",
                    timeout=30, step=0.02,
                )
                fg_out = {}
                t0 = time.monotonic()
                def call_fg_a():
                    r = cluster.psql("SELECT pg_cuvs_load('load_rec_a_idx');", check=False, timeout=45)
                    fg_out.update(
                        rc=r.returncode, stdout=r.stdout.strip(),
                        stderr=r.stderr.strip(), elapsed_s=round(time.monotonic() - t0, 3),
                    )
                t_fg = threading.Thread(target=call_fg_a)
                t_fg.start()
                time.sleep(0.35)
                waited = t_fg.is_alive()
                (spool_gate_dir / "release").write_text("1")
                os.chmod(spool_gate_dir / "release", 0o666)
                if t_hold is not None:
                    t_hold.join(timeout=30)
                t_fg.join(timeout=30)
                assert not t_fg.is_alive(), "bg_spool_overlap foreground load hung"
                res_a = is_resident(cluster, "load_rec_a_idx")
                report["cases"]["bg_spool_overlap"] = {
                    **fg_out,
                    "waited_while_bg_spooling": waited,
                    "resident_after": res_a,
                }
                print(f"[bg_spool_overlap] {json.dumps(report['cases']['bg_spool_overlap'])}", flush=True)
                assert waited, "foreground load did not wait while worker held spool ShareUpdateExclusiveLock"
                assert fg_out["rc"] == 0 and fg_out["stdout"] in ("loaded", "already resident")
                assert res_a
            finally:
                (spool_gate_dir / "release").write_text("1")
                if t_hold is not None:
                    t_hold.join(timeout=15)
                cluster.stop_daemon(d, df)

    finally:
        cluster.stop()
        (out_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n")
        if tmp_ctx is not None:
            tmp_ctx.cleanup()

    print("[ALL CASES PASS]", flush=True)


if __name__ == "__main__":
    main()
