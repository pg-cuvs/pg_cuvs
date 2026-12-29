#!/usr/bin/env python3
"""WBS 1.4.7 regression: pg_cuvs_load() during active page recovery or GPU build.

Works against both CPU-shim (PGCUVS_CPU_SHIM=1) and native CUDA fold-enabled daemons
built with -DCUVS_TEST_HOOKS.

Cases:
  1. build_busy_wait:
       Concurrent CREATE INDEX holds g_pending_build_vram[0] at CUVS_TEST_SHUTDOWN_BUILD_FIFO
       (an existing unmodified-1b24e9e8 hook) while GPU VRAM has ample headroom.
       Foreground pg_cuvs_load('load_rec_b_idx') must wait (log [page_recovery_wait] reason=build_busy,
       no no_capacity=1), succeed ('loaded'), and serve accurate GPU search.
  2. recovery_busy_wait:
       Another page recovery holds g_page_recovery_active[0] at
       CUVS_TEST_PAGE_RECOVERY_INSTALL_FIFO (proxy mode on native fold builds) or
       CUVS_TEST_PAGE_RECOVERY_HOLD_FIFO (hydrate mode on CPU-shim / native builds).
       Foreground pg_cuvs_load('load_rec_b_idx') must wait (log [page_recovery_wait] reason=recovery_busy,
       no no_capacity=1), succeed ('loaded'), and serve accurate GPU search.
  3. busy_timeout:
       Sustained g_page_recovery_active[0] hold past CUVS_TEST_PAGE_RECOVERY_WAIT_MS=120
       defers with [page_recovery_defer] reason=recovery_busy no_capacity=0 recovery_busy=1
       and SQL DETAIL mentioning recovery or GPU build.
  4. real_oom:
       Genuine VRAM shortage (--max-vram-mb 1, no active recovery) fails promptly (< 2.0 s)
       with [page_recovery_defer] reason=no_capacity no_capacity=1 recovery_busy=0
       and SQL DETAIL mentioning Insufficient GPU capacity.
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
        prefix = f"OMP_NUM_THREADS={omp} "
        if ld:
            prefix += f"LD_LIBRARY_PATH={ld} "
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
    def __init__(self, root: Path, pg_bin: Path, ld_lib: str, port: int):
        self.root = root
        self.pg_bin = pg_bin
        self.ld_lib = ld_lib
        self.port = port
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
        if p is not None and p.poll() is None:
            p.terminate()
            try:
                p.wait(timeout=20)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait(timeout=10)
        if f is not None:
            f.close()
        self.daemon_sock.unlink(missing_ok=True)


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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pg-bin", required=True, type=Path)
    ap.add_argument("--daemon", required=True, type=Path)
    ap.add_argument("--ld-library-path", default="")
    ap.add_argument("--gpu-devices", default="0")
    ap.add_argument("--cuda-visible-devices", default=None)
    ap.add_argument("--port", type=int, default=55436)
    ap.add_argument("--out-dir", type=Path, default=None)
    ap.add_argument("--mode", choices=("cpu", "gpu-proxy"), default="cpu")
    ap.add_argument("--cases", default="build_busy_wait,recovery_busy_wait,busy_timeout,real_oom")
    args = ap.parse_args()

    cases = [c.strip() for c in args.cases.split(",") if c.strip()]
    tmp_ctx = tempfile.TemporaryDirectory(prefix="wbs147-run-", dir="/tmp")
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

    cluster = DisposableCluster(run_dir / "cluster", args.pg_bin, args.ld_library_path, args.port)
    cluster.init_and_start()
    report = {"mode": args.mode, "cases": {}}

    try:
        # Setup tables and base page-format indexes load_rec_a, load_rec_b, plus load_rec_c (unindexed)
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
            assert oid_a < oid_b, f"expected oid_a ({oid_a}) < oid_b ({oid_b})"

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
        # Case 1: build_busy_wait — existing CUVS_TEST_SHUTDOWN_BUILD_FIFO hook
        # (reproduces bug on 100% unmodified 1b24e9e8 in CPU shim too!)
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
                # Ensure load_rec_b_idx is not already resident from a startup recovery sweep
                # that beat CREATE INDEX load_rec_c_idx to the GPU.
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
                report["cases"]["build_busy_wait"] = {
                    **load_out,
                    "build_rc": build_res.get("rc"),
                    "waited_while_build_held": waited,
                    "search_after_load_ok": search_ok,
                    "log_has_wait_build_busy": bool(re.search(r"\[page_recovery_wait\][^\n]*reason=build_busy", log_txt)),
                    "log_has_no_capacity_1": "no_capacity=1" in log_txt,
                }
                print(f"[build_busy_wait] {json.dumps(report['cases']['build_busy_wait'])}", flush=True)
                assert load_out["rc"] == 0, f"build_busy_wait FAILED (RED): {load_out['stderr']}"
                assert load_out["stdout"] in ("loaded", "already resident"), f"unexpected output: {load_out}"
                assert waited, "pg_cuvs_load did not wait while build held GPU"
                assert search_ok, "GPU search after load failed"
                assert report["cases"]["build_busy_wait"]["log_has_wait_build_busy"], f"missing [page_recovery_wait] reason=build_busy:\n{log_txt}"
                assert not report["cases"]["build_busy_wait"]["log_has_no_capacity_1"], "false no_capacity=1 logged"
            finally:
                if wfd >= 0:
                    try:
                        os.write(wfd, b"1")
                        os.close(wfd)
                    except OSError:
                        pass
                fifo.unlink(missing_ok=True)
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 2: recovery_busy_wait — g_page_recovery_active[0]=true held
        # =====================================================================
        if "recovery_busy_wait" in cases:
            fifo = run_dir / "case_recovery_busy.fifo"
            fifo.unlink(missing_ok=True)
            os.mkfifo(fifo)
            log_r = out_dir / "daemon_recovery_busy_wait.log"
            hook_env = (
                "CUVS_TEST_PAGE_RECOVERY_INSTALL_FIFO"
                if args.mode == "gpu-proxy"
                else "CUVS_TEST_PAGE_RECOVERY_HOLD_FIFO"
            )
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
                assert load_out["rc"] == 0, f"recovery_busy_wait FAILED (RED): {load_out['stderr']}"
                assert load_out["stdout"] in ("loaded", "already resident"), f"unexpected output: {load_out}"
                assert waited, "pg_cuvs_load did not wait while recovery held GPU"
                assert search_ok, "GPU search after load failed"
                assert report["cases"]["recovery_busy_wait"]["log_has_wait_recovery_busy"], f"missing [page_recovery_wait] reason=recovery_busy:\n{log_txt}"
                assert not report["cases"]["recovery_busy_wait"]["log_has_no_capacity_1"], "false no_capacity=1 logged"
            finally:
                if wfd >= 0:
                    try:
                        os.write(wfd, b"1")
                        os.close(wfd)
                    except OSError:
                        pass
                fifo.unlink(missing_ok=True)
                if t_hold is not None:
                    t_hold.join(timeout=15)
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 3: busy_timeout — sustained hold past daemon wait -> recovery_busy
        # =====================================================================
        if "busy_timeout" in cases:
            fifo = run_dir / "case_timeout.fifo"
            fifo.unlink(missing_ok=True)
            os.mkfifo(fifo)
            log_t = out_dir / "daemon_busy_timeout.log"
            hook_env = (
                "CUVS_TEST_PAGE_RECOVERY_INSTALL_FIFO"
                if args.mode == "gpu-proxy"
                else "CUVS_TEST_PAGE_RECOVERY_HOLD_FIFO"
            )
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

                os.write(wfd, b"1")
                os.close(wfd)
                wfd = -1
                if t_hold is not None:
                    t_hold.join(timeout=30)
                time.sleep(0.2)

                log_txt = log_t.read_text(errors="replace")
                report["cases"]["busy_timeout"] = {
                    "rc": r.returncode,
                    "elapsed_s": elapsed,
                    "stderr": r.stderr.strip(),
                    "log_has_defer_recovery_busy": bool(
                        re.search(r"\[page_recovery_defer\][^\n]*no_capacity=0 recovery_busy=1 build_busy=0 reason=recovery_busy", log_txt)
                    ),
                    "log_has_no_capacity_1": "no_capacity=1" in log_txt,
                    "stderr_has_busy_detail": "recovery or GPU build" in r.stderr,
                }
                print(f"[busy_timeout] {json.dumps(report['cases']['busy_timeout'])}", flush=True)
                assert r.returncode != 0, "expected busy timeout error when recovery held past retries"
                assert "could not load the committed page-format graph" in r.stderr
                assert report["cases"]["busy_timeout"]["stderr_has_busy_detail"], f"missing busy DETAIL: {r.stderr}"
                assert report["cases"]["busy_timeout"]["log_has_defer_recovery_busy"], f"missing recovery_busy defer log:\n{log_txt}"
                assert not report["cases"]["busy_timeout"]["log_has_no_capacity_1"], "false no_capacity=1 on busy_timeout"
            finally:
                if wfd >= 0:
                    try:
                        os.write(wfd, b"1")
                        os.close(wfd)
                    except OSError:
                        pass
                fifo.unlink(missing_ok=True)
                if t_hold is not None:
                    t_hold.join(timeout=15)
                cluster.stop_daemon(d, df)

        # =====================================================================
        # Case 4: real_oom — genuine VRAM shortage (no active recovery) -> immediate no_capacity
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
                log_txt = log_o.read_text(errors="replace")
                report["cases"]["real_oom"] = {
                    "rc": r.returncode,
                    "elapsed_s": elapsed,
                    "stderr": r.stderr.strip(),
                    "fast_fail_no_wait": elapsed < 2.0,
                    "log_has_defer_no_capacity": bool(
                        re.search(r"\[page_recovery_defer\][^\n]*no_capacity=1 recovery_busy=0 build_busy=0 reason=no_capacity", log_txt)
                    ),
                    "stderr_has_capacity_detail": "Insufficient GPU capacity" in r.stderr,
                }
                print(f"[real_oom] {json.dumps(report['cases']['real_oom'])}", flush=True)
                assert r.returncode != 0, "expected OOM failure under --max-vram-mb 1"
                assert "could not load the committed page-format graph" in r.stderr
                assert report["cases"]["real_oom"]["fast_fail_no_wait"], f"real_oom waited too long: {elapsed}s"
                assert report["cases"]["real_oom"]["stderr_has_capacity_detail"], f"missing capacity DETAIL: {r.stderr}"
                assert report["cases"]["real_oom"]["log_has_defer_no_capacity"], f"missing no_capacity defer log:\n{log_txt}"
            finally:
                cluster.stop_daemon(d, df)

    finally:
        cluster.stop()
        (out_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n")
        if tmp_ctx is not None:
            tmp_ctx.cleanup()

    print("[ALL CASES PASS]", flush=True)


if __name__ == "__main__":
    main()
