#!/usr/bin/env python3
"""Cross-major-version pg_upgrade regression suite for pg_cuvs (CPU shim).

Exercises pg_upgrade across PostgreSQL major versions (for example 16->17,
16->18, 16->19) in isolated, disposable clusters with pg_cuvs and pgvector
installed in both old and new PostgreSQL installations.

For each upgrade pair, verifies:
  1. Page-format CAGRA index (including post-build pending rows persisted in
     index pages) survives pg_upgrade and serves exact results plus new writes
     against a fresh daemon directory.
  2. pg_cuvs_hnsw index retains its certified cover state and serves exact
     ordered results, new inserts, VACUUM, and recertification after upgrade.
  3. UNLOGGED pg_cuvs_hnsw index survives pg_upgrade (init fork) and accepts
     new inserts and queries after upgrade.
  4. Exported native pgvector ivfflat index survives pg_upgrade and matches
     the exact oracle via Index Scan.
  5. Legacy sidecar-backed flat and ivfpq indexes answer safely on CPU when
     upgraded into a fresh daemon index directory and serve on the GPU daemon
     again after REINDEX INDEX.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


def run_cmd(cmd, *, cwd=None, env=None, timeout=180):
    res = subprocess.run(
        [str(c) for c in cmd],
        cwd=str(cwd) if cwd else None,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=timeout,
    )
    return res


def psql(pg_bin, sock, port, sql, *, db="postgres", user="pgup", on_error_stop=True):
    cmd = [
        str(pg_bin / "psql"),
        "-XAtq",
        "-h", str(sock),
        "-p", str(port),
        "-U", user,
        "-d", db,
    ]
    if on_error_stop:
        cmd.extend(["-v", "ON_ERROR_STOP=1"])
    cmd.extend(["-c", sql])
    res = run_cmd(cmd)
    if res.returncode != 0:
        raise RuntimeError(f"psql failed (rc={res.returncode}): {sql}\n{res.stdout}")
    return res.stdout.strip()


class TempCluster:
    def __init__(self, pg_bin: Path, root: Path, port: int, daemon_sock: Path, index_dir: Path,
                 *, preload: bool = True, user: str = "pgup"):
        self.pg_bin = pg_bin
        self.root = root
        self.data = root / "data"
        self.sock = root / "sock"
        self.log = root / "postgres.log"
        self.port = port
        self.user = user
        self.sock.mkdir(parents=True, exist_ok=True)
        index_dir.mkdir(parents=True, exist_ok=True)

        # Use explicit --data-checksums on every major version so PG 16/17
        # (off by default) and PG 18/19 (on by default) match during pg_upgrade.
        res = run_cmd([
            pg_bin / "initdb",
            "-D", self.data,
            "-U", user,
            "--auth=trust",
            "--no-locale",
            "--encoding=UTF8",
            "--data-checksums",
            "--no-sync",
        ])
        if res.returncode != 0:
            raise RuntimeError(f"initdb failed for {pg_bin}:\n{res.stdout}")

        conf_lines = [
            "listen_addresses = ''",
            f"port = {port}",
            f"unix_socket_directories = '{self.sock}'",
            "autovacuum = off",
            f"cuvs.socket_path = '{daemon_sock}'",
            f"cuvs.index_dir = '{index_dir}'",
        ]
        if preload:
            conf_lines.append("shared_preload_libraries = 'pg_cuvs'")
        with (self.data / "postgresql.conf").open("a", encoding="utf-8") as fh:
            fh.write("\n" + "\n".join(conf_lines) + "\n")

    def start(self):
        res = run_cmd([self.pg_bin / "pg_ctl", "-D", self.data, "-l", self.log, "-w", "start"])
        if res.returncode != 0:
            log_tail = self.log.read_text(errors="replace")[-2000:] if self.log.exists() else ""
            raise RuntimeError(f"pg_ctl start failed ({self.pg_bin}):\n{res.stdout}\nLOG:\n{log_tail}")

    def stop(self, mode="fast"):
        if (self.data / "postmaster.pid").exists():
            run_cmd([self.pg_bin / "pg_ctl", "-D", self.data, "-m", mode, "-w", "stop"])

    def q(self, sql):
        return psql(self.pg_bin, self.sock, self.port, sql, user=self.user)


class ShimDaemon:
    def __init__(self, binary: Path, sock: Path, index_dir: Path, log_path: Path):
        self.binary = binary
        self.sock = sock
        self.index_dir = index_dir
        self.log_path = log_path
        self.proc = None
        self.log_fh = None

    def __enter__(self):
        self.index_dir.mkdir(parents=True, exist_ok=True)
        if self.sock.exists():
            self.sock.unlink()
        self.log_fh = self.log_path.open("w", encoding="utf-8")
        self.proc = subprocess.Popen(
            [
                str(self.binary),
                "--socket", str(self.sock),
                "--index-dir", str(self.index_dir),
                "--max-vram-mb", "4096",
            ],
            stdout=self.log_fh,
            stderr=subprocess.STDOUT,
        )
        deadline = time.monotonic() + 30.0
        while time.monotonic() < deadline:
            if self.sock.exists():
                return self
            if self.proc.poll() is not None:
                break
            time.sleep(0.1)
        log = self.log_path.read_text(errors="replace")[-2000:] if self.log_path.exists() else ""
        raise RuntimeError(f"daemon {self.binary} failed to open {self.sock}:\n{log}")

    def __exit__(self, exc_type, exc, tb):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        if self.log_fh:
            self.log_fh.close()
        if self.sock.exists():
            try:
                self.sock.unlink()
            except OSError:
                pass


def require(checks, name, cond, detail=""):
    checks.append({"name": name, "passed": bool(cond), "detail": detail})
    if not cond:
        raise AssertionError(f"CHECK FAILED [{name}]: {detail}")


def test_upgrade_pair(old_ver: int, new_ver: int, old_bin: Path, new_bin: Path,
                      work_root: Path, base_port: int, *, link_mode: bool = False):
    pair_dir = work_root / f"pg{old_ver}_to_pg{new_ver}"
    pair_dir.mkdir(parents=True, exist_ok=True)
    checks = []

    old_sock = pair_dir / "old_daemon.sock"
    old_idx = pair_dir / "old_indexes"
    new_sock = pair_dir / "new_daemon.sock"
    new_idx = pair_dir / "new_indexes"

    old_cl = TempCluster(old_bin, pair_dir / "old", base_port, old_sock, old_idx)
    new_cl = TempCluster(new_bin, pair_dir / "new", base_port + 1, new_sock, new_idx)

    old_daemon_bin = old_bin / "pg_cuvs_server"
    new_daemon_bin = new_bin / "pg_cuvs_server"
    if not old_daemon_bin.is_file():
        raise RuntimeError(f"missing old daemon binary: {old_daemon_bin}")
    if not new_daemon_bin.is_file():
        raise RuntimeError(f"missing new daemon binary: {new_daemon_bin}")

    try:
        # 1. Populate the old cluster across all pg_cuvs index types.
        with ShimDaemon(old_daemon_bin, old_sock, old_idx, pair_dir / "old_daemon.log"):
            old_cl.start()
            try:
                got_old = int(old_cl.q("SELECT current_setting('server_version_num')::int / 10000"))
                require(checks, "old_major_version", got_old == old_ver, f"{got_old} != {old_ver}")

                old_cl.q("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;")
                ext_ver = old_cl.q("SELECT extversion FROM pg_extension WHERE extname = 'pg_cuvs'")

                # Page-format CAGRA + pending inserts
                old_cl.q("""
                    CREATE TABLE t_cagra (id int primary key, v vector(4));
                    INSERT INTO t_cagra
                    SELECT g, ARRAY[g::real, (g % 7)::real, (g % 5)::real, 0.5]::vector(4)
                    FROM generate_series(1, 40) g;
                    CREATE INDEX idx_cagra ON t_cagra USING cagra (v vector_l2_ops);
                    INSERT INTO t_cagra VALUES
                        (101, '[0.1,0.1,0.1,0.5]'),
                        (102, '[0.2,0.1,0.1,0.5]'),
                        (103, '[0.3,0.1,0.1,0.5]');
                """)
                pre_cagra = old_cl.q("""
                    SET enable_seqscan = off;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_cagra ORDER BY v <-> '[0.1,0.1,0.1,0.5]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]
                require(checks, "pre_cagra_pending_top1", pre_cagra.startswith("101,"), pre_cagra)

                # pg_cuvs_hnsw (certified cover + ledger)
                old_cl.q("""
                    CREATE TABLE t_hnsw (id int primary key, v vector(4));
                    CREATE INDEX idx_hnsw ON t_hnsw USING pg_cuvs_hnsw (v vector_l2_ops);
                    INSERT INTO t_hnsw
                    SELECT g, ARRAY[g::real, (g % 11)::real, (g % 3)::real, 1.0]::vector(4)
                    FROM generate_series(1, 60) g;
                """)
                pre_hnsw_st = json.loads(old_cl.q("SELECT pg_cuvs_hnsw_cover_status('idx_hnsw')::text"))
                require(checks, "pre_hnsw_certified",
                        pre_hnsw_st.get("class") == "certified" and pre_hnsw_st.get("guarantee_in_force") is True,
                        str(pre_hnsw_st))
                pre_hnsw = old_cl.q("""
                    SET enable_seqscan = off;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_hnsw ORDER BY v <-> '[1,1,1,1]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]

                # UNLOGGED pg_cuvs_hnsw (init fork)
                old_cl.q("""
                    CREATE UNLOGGED TABLE t_unlogged (id int primary key, v vector(4));
                    CREATE INDEX idx_unlogged ON t_unlogged USING pg_cuvs_hnsw (v vector_l2_ops);
                    INSERT INTO t_unlogged VALUES (1, '[1,0,0,0]'), (2, '[0,1,0,0]');
                """)

                # Exported native pgvector ivfflat (L2)
                old_cl.q("""
                    CREATE TABLE t_ivfflat (id int primary key, v vector(4));
                    INSERT INTO t_ivfflat
                    SELECT g, ARRAY[
                        ((g * 37) % 101)::real / 100.0 + 0.05,
                        ((g * 53) % 97)::real / 100.0 + 0.05,
                        ((g * 71) % 89)::real / 100.0 + 0.05,
                        ((g * 83) % 83)::real / 100.0 + 0.05
                    ]::vector(4)
                    FROM generate_series(1, 60) g;
                    SELECT pg_cuvs_build_ivfflat('t_ivfflat'::regclass, 'v', 'idx_ivfflat', 4, 'vector_l2_ops');
                """)
                pre_ivfflat = old_cl.q("""
                    SET enable_seqscan = off;
                    SET ivfflat.probes = 4;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_ivfflat ORDER BY v <-> '[0.2,0.4,0.6,0.8]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]

                # Legacy sidecar-backed flat and ivfpq
                old_cl.q("""
                    CREATE TABLE t_flat (id int primary key, v vector(4));
                    INSERT INTO t_flat
                    SELECT g, ARRAY[g::real, 0, 0, 0]::vector(4) FROM generate_series(1, 40) g;
                    CREATE INDEX idx_flat ON t_flat USING flat (v vector_l2_ops);

                    CREATE TABLE t_ivfpq (id int primary key, v vector(4));
                    INSERT INTO t_ivfpq
                    SELECT g, ARRAY[g::real, (g % 5)::real, 0, 0]::vector(4) FROM generate_series(1, 40) g;
                    CREATE INDEX idx_ivfpq ON t_ivfpq USING ivfpq (v vector_l2_ops)
                        WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
                """)
                pre_flat = old_cl.q("""
                    SET enable_seqscan = off;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_flat ORDER BY v <-> '[1,0,0,0]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]
                pre_ivfpq = old_cl.q("""
                    SET enable_seqscan = off;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_ivfpq ORDER BY v <-> '[1,1,0,0]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]

                old_cl.q("CHECKPOINT;")
            finally:
                old_cl.stop("fast")

        # 2. Run pg_upgrade from old cluster to new cluster.
        up_sock = Path(tempfile.mkdtemp(prefix=f"pgup_{old_ver}_{new_ver}_"))
        up_cmd = [
            new_bin / "pg_upgrade",
            "-b", old_bin,
            "-B", new_bin,
            "-d", old_cl.data,
            "-D", new_cl.data,
            "-p", str(base_port + 10),
            "-P", str(base_port + 11),
            "-s", up_sock,
            "-U", "pgup",
        ]
        if link_mode:
            up_cmd.append("--link")
        up_res = run_cmd(up_cmd, cwd=pair_dir, timeout=240)
        (pair_dir / "pg_upgrade.log").write_text(up_res.stdout, encoding="utf-8")
        if up_res.returncode != 0:
            srv_logs = "\n".join(
                p.read_text(errors="replace")[-1500:]
                for p in sorted(new_cl.data.glob("pg_upgrade_output.d/*/log/*.log"))
            )
            require(checks, "pg_upgrade_exit_0", False, f"rc={up_res.returncode}\n{up_res.stdout[-1500:]}\n{srv_logs}")
        require(checks, "pg_upgrade_exit_0", True, f"{old_ver}->{new_ver}")
        shutil.rmtree(up_sock, ignore_errors=True)

        # 3. Start the upgraded cluster with a FRESH daemon index directory.
        with ShimDaemon(new_daemon_bin, new_sock, new_idx, pair_dir / "new_daemon.log"):
            new_cl.start()
            try:
                got_new = int(new_cl.q("SELECT current_setting('server_version_num')::int / 10000"))
                require(checks, "new_major_version", got_new == new_ver, f"{got_new} != {new_ver}")

                new_ext_ver = new_cl.q("SELECT extversion FROM pg_extension WHERE extname = 'pg_cuvs'")
                require(checks, "extension_version_preserved", new_ext_ver == ext_ver, f"{new_ext_ver} vs {ext_ver}")

                ams = new_cl.q(
                    "SELECT string_agg(amname, ',' ORDER BY amname) FROM pg_am "
                    "WHERE amname IN ('cagra', 'flat', 'ivfpq', 'pg_cuvs_hnsw')"
                )
                require(checks, "all_4_ams_present", ams == "cagra,flat,ivfpq,pg_cuvs_hnsw", ams)

                # Page-format CAGRA: queries + pending rows + new insert + vacuum
                post_cagra_plan = new_cl.q("""
                    SET enable_seqscan = off;
                    EXPLAIN (COSTS OFF)
                    SELECT id FROM t_cagra ORDER BY v <-> '[0.1,0.1,0.1,0.5]'::vector(4) LIMIT 5;
                """)
                require(checks, "post_cagra_uses_index",
                        "idx_cagra" in post_cagra_plan, post_cagra_plan)
                post_cagra = new_cl.q("""
                    SET enable_seqscan = off;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_cagra ORDER BY v <-> '[0.1,0.1,0.1,0.5]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]
                require(checks, "post_cagra_parity", post_cagra == pre_cagra, f"{post_cagra} vs {pre_cagra}")

                new_cl.q("INSERT INTO t_cagra VALUES (1000, '[0,0,0,0]');")
                post_cagra_top1 = new_cl.q("""
                    SET enable_seqscan = off;
                    SELECT id FROM t_cagra ORDER BY v <-> '[0,0,0,0]'::vector(4) LIMIT 1;
                """).splitlines()[-1]
                require(checks, "post_cagra_new_insert", post_cagra_top1 == "1000", post_cagra_top1)
                new_cl.q("VACUUM t_cagra;")

                # pg_cuvs_hnsw: cover state + ordered query + insert + vacuum + recertify
                post_hnsw_st = json.loads(new_cl.q("SELECT pg_cuvs_hnsw_cover_status('idx_hnsw')::text"))
                require(checks, "post_hnsw_certified",
                        post_hnsw_st.get("class") == "certified" and post_hnsw_st.get("guarantee_in_force") is True,
                        str(post_hnsw_st))
                post_hnsw_plan = new_cl.q("""
                    SET enable_seqscan = off;
                    EXPLAIN (COSTS OFF)
                    SELECT id FROM t_hnsw ORDER BY v <-> '[1,1,1,1]'::vector(4) LIMIT 5;
                """)
                require(checks, "post_hnsw_uses_index",
                        "Index Scan using idx_hnsw" in post_hnsw_plan, post_hnsw_plan)
                post_hnsw = new_cl.q("""
                    SET enable_seqscan = off;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_hnsw ORDER BY v <-> '[1,1,1,1]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]
                require(checks, "post_hnsw_parity", post_hnsw == pre_hnsw, f"{post_hnsw} vs {pre_hnsw}")

                new_cl.q("INSERT INTO t_hnsw VALUES (1000, '[0,0,0,0]');")
                post_hnsw_top1 = new_cl.q("""
                    SET enable_seqscan = off;
                    SELECT id FROM t_hnsw ORDER BY v <-> '[0,0,0,0]'::vector(4) LIMIT 1;
                """).splitlines()[-1]
                require(checks, "post_hnsw_new_insert", post_hnsw_top1 == "1000", post_hnsw_top1)
                new_cl.q("DELETE FROM t_hnsw WHERE id = 60;")
                new_cl.q("VACUUM t_hnsw;")
                recert = json.loads(new_cl.q("SELECT pg_cuvs_cover_recertify('idx_hnsw')::text"))
                post_hnsw_st2 = json.loads(new_cl.q("SELECT pg_cuvs_hnsw_cover_status('idx_hnsw')::text"))
                require(checks, "post_hnsw_recertify",
                        recert.get("result") in ("done", "not_applicable")
                        and post_hnsw_st2.get("guarantee_in_force") is True,
                        f"{recert} / {post_hnsw_st2}")

                # UNLOGGED pg_cuvs_hnsw: clean pg_upgrade preserves rows and init fork
                unlogged_cnt = new_cl.q("SELECT count(*) FROM t_unlogged")
                require(checks, "post_unlogged_preserved", unlogged_cnt == "2", unlogged_cnt)
                new_cl.q("INSERT INTO t_unlogged VALUES (7, '[0,0,1,0]');")
                unlogged_top1 = new_cl.q("""
                    SET enable_seqscan = off;
                    SELECT id FROM t_unlogged ORDER BY v <-> '[0,0,1,0]'::vector(4) LIMIT 1;
                """).splitlines()[-1]
                require(checks, "post_unlogged_usable", unlogged_top1 == "7", unlogged_top1)

                # Exported native ivfflat (L2): uses Index Scan and matches pre-upgrade & exact heap oracle
                post_ivfflat_plan = new_cl.q("""
                    SET enable_seqscan = off;
                    SET ivfflat.probes = 4;
                    EXPLAIN (COSTS OFF)
                    SELECT id FROM t_ivfflat ORDER BY v <-> '[0.2,0.4,0.6,0.8]'::vector(4) LIMIT 5;
                """)
                require(checks, "post_ivfflat_uses_index",
                        "Index Scan using idx_ivfflat" in post_ivfflat_plan, post_ivfflat_plan)
                post_ivfflat = new_cl.q("""
                    SET enable_seqscan = off;
                    SET ivfflat.probes = 4;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_ivfflat ORDER BY v <-> '[0.2,0.4,0.6,0.8]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]
                oracle_ivfflat = new_cl.q("""
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_ivfflat ORDER BY (v <-> '[0.2,0.4,0.6,0.8]'::vector(4)) + 0.0 LIMIT 5
                    ) s;
                """)
                require(checks, "post_ivfflat_parity",
                        post_ivfflat == pre_ivfflat and post_ivfflat == oracle_ivfflat,
                        f"post={post_ivfflat} pre={pre_ivfflat} oracle={oracle_ivfflat}")

                # Legacy flat & ivfpq: non-current before REINDEX (safe CPU fallback), current + GPU scan after REINDEX
                pre_reidx_id = new_cl.q("""
                    SELECT string_agg(index::text || '=' || current::text, ',' ORDER BY index::text)
                    FROM pg_cuvs_build_identity_status()
                    WHERE index IN ('idx_flat'::regclass, 'idx_ivfpq'::regclass);
                """)
                require(checks, "post_legacy_noncurrent_before_reindex",
                        pre_reidx_id == "idx_flat=false,idx_ivfpq=false", pre_reidx_id)

                post_flat_fb = new_cl.q("""
                    SET enable_seqscan = off;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_flat ORDER BY v <-> '[1,0,0,0]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]
                require(checks, "post_flat_fallback_safe", post_flat_fb == pre_flat, f"{post_flat_fb} vs {pre_flat}")

                post_ivfpq_fb = new_cl.q("""
                    SET enable_seqscan = off;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_ivfpq ORDER BY v <-> '[1,1,0,0]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]
                require(checks, "post_ivfpq_fallback_safe", post_ivfpq_fb == pre_ivfpq, f"{post_ivfpq_fb} vs {pre_ivfpq}")

                new_cl.q("REINDEX INDEX idx_flat;")
                new_cl.q("REINDEX INDEX idx_ivfpq;")
                post_reidx_id = new_cl.q("""
                    SELECT string_agg(index::text || '=' || current::text, ',' ORDER BY index::text)
                    FROM pg_cuvs_build_identity_status()
                    WHERE index IN ('idx_flat'::regclass, 'idx_ivfpq'::regclass);
                """)
                require(checks, "post_legacy_current_after_reindex",
                        post_reidx_id == "idx_flat=true,idx_ivfpq=true", post_reidx_id)
                post_flat_plan = new_cl.q("""
                    SET enable_seqscan = off;
                    EXPLAIN (COSTS OFF)
                    SELECT id FROM t_flat ORDER BY v <-> '[1,0,0,0]'::vector(4) LIMIT 5;
                """)
                require(checks, "post_flat_uses_index", "idx_flat" in post_flat_plan, post_flat_plan)
                post_ivfpq_plan = new_cl.q("""
                    SET enable_seqscan = off;
                    EXPLAIN (COSTS OFF)
                    SELECT id FROM t_ivfpq ORDER BY v <-> '[1,1,0,0]'::vector(4) LIMIT 5;
                """)
                require(checks, "post_ivfpq_uses_index", "idx_ivfpq" in post_ivfpq_plan, post_ivfpq_plan)
                post_flat_gpu = new_cl.q("""
                    SET enable_seqscan = off;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_flat ORDER BY v <-> '[1,0,0,0]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]
                post_ivfpq_gpu = new_cl.q("""
                    SET enable_seqscan = off;
                    SELECT string_agg(id::text, ',') FROM (
                        SELECT id FROM t_ivfpq ORDER BY v <-> '[1,1,0,0]'::vector(4) LIMIT 5
                    ) s;
                """).splitlines()[-1]
                require(checks, "post_flat_reindex_gpu", post_flat_gpu == pre_flat, f"{post_flat_gpu} vs {pre_flat}")
                require(checks, "post_ivfpq_reindex_gpu", post_ivfpq_gpu == pre_ivfpq, f"{post_ivfpq_gpu} vs {pre_ivfpq}")

                # Crash-restart upgraded cluster to verify UNLOGGED init fork survived pg_upgrade
                new_cl.stop("immediate")
                new_cl.start()
                crash_cnt = new_cl.q("SELECT count(*) FROM t_unlogged")
                require(checks, "post_unlogged_init_fork_reset", crash_cnt == "0", crash_cnt)
                new_cl.q("INSERT INTO t_unlogged VALUES (9, '[0,0,0,1]');")
                crash_top1 = new_cl.q("""
                    SET enable_seqscan = off;
                    SELECT id FROM t_unlogged ORDER BY v <-> '[0,0,0,1]'::vector(4) LIMIT 1;
                """).splitlines()[-1]
                require(checks, "post_unlogged_init_fork_usable", crash_top1 == "9", crash_top1)
            finally:
                new_cl.stop("fast")
    finally:
        old_cl.stop("immediate")
        new_cl.stop("immediate")

    return {
        "pair": f"{old_ver}->{new_ver}",
        "link_mode": link_mode,
        "checks_passed": len(checks),
        "checks": checks,
        "verdict": "PASS",
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--pairs", nargs="+", default=["16:17", "16:18", "16:19"],
                    help="Major version pairs old:new (default: 16:17 16:18 16:19)")
    ap.add_argument("--pg-root", type=Path, default=Path("/usr/lib/postgresql"),
                    help="Parent directory containing <ver>/bin (default: /usr/lib/postgresql)")
    ap.add_argument("--output", type=Path, help="Directory for logs and result.json")
    ap.add_argument("--base-port", type=int, default=5610)
    ap.add_argument("--link", action="store_true", help="Pass --link to pg_upgrade")
    args = ap.parse_args()

    if os.geteuid() == 0:
        print("ERROR: pg_upgrade cannot run as root; run as a non-root user (e.g. tester or postgres).",
              file=sys.stderr)
        return 2

    work_root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix="pgcuvs_upgrade_"))
    work_root.mkdir(parents=True, exist_ok=True)

    results = []
    failed = False
    for idx, spec in enumerate(args.pairs):
        old_s, new_s = spec.split(":", 1)
        old_ver, new_ver = int(old_s), int(new_s)
        old_bin = args.pg_root / str(old_ver) / "bin"
        new_bin = args.pg_root / str(new_ver) / "bin"
        for b in (old_bin, new_bin):
            if not (b / "pg_upgrade").is_file():
                raise SystemExit(f"missing PostgreSQL binaries under {b}")
        print(f"=== pg_upgrade {old_ver} -> {new_ver} (link={args.link}) ===", flush=True)
        try:
            res = test_upgrade_pair(old_ver, new_ver, old_bin, new_bin, work_root,
                                    args.base_port + idx * 30, link_mode=args.link)
            results.append(res)
            print(f"PASS pg_upgrade {old_ver} -> {new_ver} ({res['checks_passed']} checks)", flush=True)
        except Exception as exc:
            failed = True
            results.append({"pair": f"{old_ver}->{new_ver}", "verdict": "FAIL", "error": str(exc)})
            print(f"FAIL pg_upgrade {old_ver} -> {new_ver}: {exc}", file=sys.stderr, flush=True)

    summary = {"verdict": "FAIL" if failed else "PASS", "results": results}
    (work_root / "result.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(summary, indent=2))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
