#!/usr/bin/env python3
"""Comprehensive end-to-end integration test for IVFFlat cosine complete update
audit, build-time DDL clean recording, fail-closed planner exclusion (unknown is
never clean), background batched snapshot-free audit & OID-pinned REINDEX INDEX
CONCURRENTLY recovery, concurrency cap, non-blocking DROP/CREATE DATABASE
worker exit, exact _ccnew matching, retry without restart, pg_upgrade,
dump/restore, SET TABLESPACE, >64 partition O(1) cache, standby, temp,
no-preload, non-blocking REINDEX lock scope, DDL rewrites, REINDEX SCHEMA race,
post-hook error isolation, and unrecognized metapage fail-closed guard.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
import time


def run(cmd, *, cwd=None, env=None, check=True, timeout=180):
    res = subprocess.run(
        [str(c) for c in cmd],
        cwd=str(cwd) if cwd else None,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=timeout,
    )
    if check and res.returncode != 0:
        raise RuntimeError(f"cmd failed (rc={res.returncode}): {cmd}\n{res.stdout}")
    return res


class PgOverlay:
    """Private relocated copy of PostgreSQL bin/lib/share (no root needed)."""

    def __init__(self, root: Path, pg_bin: Path, sql_dir: Path, control: Path):
        pg_cfg = pg_bin / "pg_config"
        pkglib = Path(run([pg_cfg, "--pkglibdir"]).stdout.strip())
        share = Path(run([pg_cfg, "--sharedir"]).stdout.strip())
        prefix = pg_bin.parent
        self.root = root
        self.bin = root / str(pg_bin).lstrip("/")
        self.lib = root / str(pkglib).lstrip("/")
        self.ext = root / str(share).lstrip("/") / "extension"
        shutil.copytree(prefix, root / str(prefix).lstrip("/"), symlinks=True)
        shutil.copytree(share, root / str(share).lstrip("/"), symlinks=True)
        for old in self.ext.glob("pg_cuvs*"):
            old.unlink()
        for f in sorted(sql_dir.glob("pg_cuvs--*.sql")):
            shutil.copy2(f, self.ext / f.name)
        shutil.copy2(control, self.ext / "pg_cuvs.control")
        self.pg_version = run([self.bin / "pg_config", "--version"]).stdout.strip()

    def install_so(self, so_path: Path):
        tmp = self.lib / "pg_cuvs.so.tmp"
        shutil.copy2(so_path, tmp)
        os.replace(tmp, self.lib / "pg_cuvs.so")


class PgCluster:
    def __init__(self, overlay: PgOverlay, base: Path, name: str, port: int,
                 user: str, daemon_sock: Path, idx_dir: Path):
        self.o = overlay
        self.data = base / f"data-{name}"
        self.sock = base / f"sock-{name}"
        self.log = base / f"pg-{name}.log"
        self.port = port
        self.user = user
        self.daemon_sock = daemon_sock
        self.idx_dir = idx_dir
        self.sock.mkdir(parents=True, exist_ok=True)
        self.up = False

    def initdb(self, extra_conf: str = ""):
        run([self.o.bin / "initdb", "-D", self.data, "-U", self.user,
             "--auth=trust", "--no-locale", "--encoding=UTF8",
             "--data-checksums", "--no-sync"])
        with (self.data / "postgresql.conf").open("a") as fh:
            fh.write(
                f"\nlisten_addresses = ''\nport = {self.port}\n"
                f"unix_socket_directories = '{self.sock}'\n"
                f"max_worker_processes = 16\n"
                f"cuvs.socket_path = '{self.daemon_sock}'\n"
                f"cuvs.index_dir = '{self.idx_dir}'\n"
                f"{extra_conf}\n"
            )

    def set_conf(self, kv: dict):
        lines = (self.data / "postgresql.conf").read_text().splitlines()
        out = []
        for l in lines:
            key = l.split("=", 1)[0].strip() if "=" in l else ""
            if key in kv:
                continue
            out.append(l)
        for k, v in kv.items():
            out.append(f"{k} = {v}")
        (self.data / "postgresql.conf").write_text("\n".join(out) + "\n")

    def start(self):
        run([self.o.bin / "pg_ctl", "-D", self.data, "-l", self.log, "-w", "start"])
        self.up = True

    def stop(self, mode: str = "fast"):
        if self.up or (self.data / "postmaster.pid").exists():
            run([self.o.bin / "pg_ctl", "-D", self.data, "-m", mode, "-w", "stop"], check=False)
            self.up = False

    def psql(self, sql: str, *, user=None, db="postgres", check=True):
        res = run([
            self.o.bin / "psql", "-XAtq", "-v", "ON_ERROR_STOP=1",
            "-h", str(self.sock), "-p", str(self.port),
            "-U", user or self.user, "-d", db, "-c", sql,
        ], check=check)
        return res.stdout.strip() if check else (res.returncode, res.stdout.strip())

    def explain_uses(self, query: str, pattern: str, *,
                     setup_sql="SET enable_seqscan = off; SET ivfflat.probes = 2;",
                     user=None, db="postgres") -> bool:
        out = self.psql(f"{setup_sql} EXPLAIN (COSTS OFF) {query}", user=user, db=db)
        plan = "\n".join(l for l in out.splitlines() if not l.startswith(("WARNING:", "HINT:", "NOTICE:")))
        return pattern in plan

    def query_ids(self, tbl: str, col: str, typ: str, *,
                  setup_sql="SET enable_seqscan = off; SET ivfflat.probes = 2;",
                  user=None, db="postgres") -> str:
        q = f"SELECT string_agg(id::text, ',') FROM (SELECT id FROM {tbl} ORDER BY {col} <=> '[1,0,0,0]'::{typ}(4) LIMIT 10) s;"
        out = self.psql(f"{setup_sql} {q}", user=user, db=db)
        rows = [l for l in out.splitlines() if l and not l.startswith(("WARNING:", "HINT:", "NOTICE:"))]
        return rows[-1] if rows else ""

    def wait_state(self, idx_pat: str, target_state: str, *, timeout_s: float = 20.0, db="postgres") -> str:
        deadline = time.monotonic() + timeout_s
        last = ""
        while time.monotonic() < deadline:
            last = self.psql(
                f"SELECT state || '|' || excluded_plans || '|' || attempts || '|' || "
                f"(detected_at IS NOT NULL) || '|' || (rebuild_started_at IS NOT NULL) || '|' || "
                f"(recovered_at IS NOT NULL) || '|' || coalesce(last_error, '') "
                f"FROM pg_cuvs_ivfflat_cosine_recovery_status() "
                f"WHERE db_oid = (SELECT oid FROM pg_database WHERE datname = current_database()) "
                f"  AND index_name LIKE '%{idx_pat}%' ORDER BY detected_at NULLS LAST, relfilenode;",
                db=db,
            )
            for line in last.splitlines():
                if line.startswith(target_state + "|"):
                    return line
            time.sleep(0.1)
        all_rows = self.psql("SELECT * FROM pg_cuvs_ivfflat_cosine_recovery_status();", db=db)
        raise RuntimeError(f"timeout waiting for {idx_pat} -> {target_state}; last=\n{last}\nall_rows=\n{all_rows}")

    def hold_lock(self, tables_sql: str):
        """Hold ROW EXCLUSIVE lock in a background psql so REINDEX CONCURRENTLY pauses in WaitForLockers."""
        ready = threading.Event()
        release = threading.Event()
        errs = []

        def _worker():
            try:
                p = subprocess.Popen(
                    [str(self.o.bin / "psql"), "-XAtq", "-h", str(self.sock), "-p", str(self.port),
                     "-U", self.user, "-d", "postgres"],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                )
                p.stdin.write(f"BEGIN; LOCK TABLE {tables_sql} IN ROW EXCLUSIVE MODE; SELECT 'HELD';\n")
                p.stdin.flush()
                for line in p.stdout:
                    if "HELD" in line:
                        ready.set()
                        break
                release.wait(timeout=30.0)
                p.stdin.write("COMMIT;\n\\q\n")
                p.stdin.flush()
                p.wait(timeout=10)
            except Exception as exc:
                errs.append(str(exc))
                ready.set()

        th = threading.Thread(target=_worker, daemon=True)
        th.start()
        assert ready.wait(timeout=10.0), "lock holder did not start"

        def _release():
            release.set()
            th.join(timeout=10)
            assert not errs, errs

        return _release


def seed_contaminated_table(cl: PgCluster, schema_tbl: str, idx_name: str, *,
                            col="v", typ="vector", opclass="vector_cosine_ops",
                            owner=None, lists=1, db="postgres"):
    set_role = f"SET ROLE {owner};" if owner else ""
    reset_role = "RESET ROLE;" if owner else ""
    cl.psql(f"""
        {set_role}
        CREATE TABLE {schema_tbl} (id int PRIMARY KEY, {col} {typ}(4));
        INSERT INTO {schema_tbl} VALUES
            (1, '[0.01, 0.001, 0, 0]'),
            (2, '[0.5,  0.1,   0, 0]'),
            (3, '[100,  100,   0, 0]'),
            (4, '[-1,   0,     0, 0]'),
            (5, '[0,    0,     0, 0]'),
            (6, NULL);
        {reset_role}
        SET cuvs.test_ivfflat_skip_cosine_norm = on;
        {set_role}
        SELECT pg_cuvs_build_ivfflat('{schema_tbl}'::regclass, '{col}', '{idx_name}', {lists}, '{opclass}');
        {reset_role}
        SET cuvs.test_ivfflat_skip_cosine_norm = off;
    """, db=db)


def wait_for_ccnew_and_worker(cl: PgCluster, idx_base: str, timeout_s: float = 15.0):
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        pid = cl.psql(
            "SELECT pid FROM pg_stat_activity "
            "WHERE backend_type = 'pg_cuvs ivfflat cosine recover' LIMIT 1;"
        )
        ccnew = cl.psql(
            f"SELECT c.relname FROM pg_class c JOIN pg_index i ON i.indexrelid = c.oid "
            f"WHERE NOT i.indisvalid AND c.relname LIKE '{idx_base}_ccnew%' LIMIT 1;"
        )
        if pid and ccnew:
            return int(pid), ccnew
        time.sleep(0.05)
    raise RuntimeError(f"timed out waiting for worker + {idx_base}_ccnew")


def run_s1_core_and_sparse(o: PgOverlay, root: Path, user: str, prod_so: Path, hooks_so: Path,
                           daemon_sock: Path, idx_dir: Path, port: int) -> dict:
    """S1: Full 0.9.5->0.9.6 upgrade, old-SQL guard, 6 states, sparse lists=128,
    build-time clean recording, non-superuser background trigger, PREPARE auto-replan."""
    cl = PgCluster(o, root, "s1", port, user, daemon_sock, idx_dir)
    res = {}
    prep_proc = None
    try:
        o.install_so(hooks_so)
        cl.initdb("shared_preload_libraries = 'pg_cuvs'\ncuvs.ivfflat_cosine_auto_recover = off")
        cl.start()

        cl.psql("""
            CREATE EXTENSION vector;
            CREATE EXTENSION pg_cuvs VERSION '0.9.5';
            CREATE ROLE app_owner LOGIN;
            CREATE SCHEMA app_sc AUTHORIZATION app_owner;
            CREATE TABLE app_sc.vec_nat (id int PRIMARY KEY, v vector(4));
            INSERT INTO app_sc.vec_nat VALUES
                (1, '[0.01, 0.001, 0, 0]'), (2, '[0.5, 0.1, 0, 0]'),
                (3, '[100, 100, 0, 0]'), (4, '[-1, 0, 0, 0]'),
                (5, '[0, 0, 0, 0]'), (6, NULL), (7, '[1e-40, 2e-40, 0, 0]');
            ALTER TABLE app_sc.vec_nat OWNER TO app_owner;
            CREATE INDEX idx_vec_nat ON app_sc.vec_nat USING ivfflat (v vector_cosine_ops) WITH (lists = 2);

            CREATE TABLE app_sc.hv_nat (id int PRIMARY KEY, h halfvec(4));
            INSERT INTO app_sc.hv_nat VALUES
                (1, '[0.01, 0.001, 0, 0]'), (2, '[0.5, 0.1, 0, 0]'),
                (3, '[100, 100, 0, 0]'), (4, '[-1, 0, 0, 0]'),
                (5, '[0, 0, 0, 0]'), (6, NULL);
            ALTER TABLE app_sc.hv_nat OWNER TO app_owner;
            CREATE INDEX idx_hv_nat ON app_sc.hv_nat USING ivfflat (h halfvec_cosine_ops) WITH (lists = 2);
        """)
        seed_contaminated_table(cl, "app_sc.vec_pre", "idx_vec_pre", owner="app_owner")
        seed_contaminated_table(cl, "app_sc.hv_pre", "idx_hv_pre", col="h", typ="halfvec",
                                opclass="halfvec_cosine_ops", owner="app_owner")
        seed_contaminated_table(cl, "app_sc.vec_mix", "idx_vec_mix", owner="app_owner")
        cl.psql("""
            INSERT INTO app_sc.vec_mix VALUES (100, '[10, 0, 0, 0]'), (101, '[0, 0, 0, 0]');
            SET ROLE app_owner;
            CREATE TABLE app_sc.vec_sparse (id int PRIMARY KEY, v vector(4));
            INSERT INTO app_sc.vec_sparse
            SELECT g, format('[%s,%s,0,0]', cos(g * 0.05), sin(g * 0.05))::vector(4)
            FROM generate_series(1, 200) g;
            INSERT INTO app_sc.vec_sparse VALUES (9991, '[0,0,0,0]'), (9992, '[0,0,0,0]');
            RESET ROLE;
            SET cuvs.test_ivfflat_skip_cosine_norm = on;
            SET ROLE app_owner;
            SELECT pg_cuvs_build_ivfflat('app_sc.vec_sparse'::regclass, 'v', 'idx_vec_sparse', 128, 'vector_cosine_ops');
            RESET ROLE;
            SET cuvs.test_ivfflat_skip_cosine_norm = off;
        """)

        vec_off = cl.query_ids("app_sc.vec_pre", "v", "vector")
        hv_off = cl.query_ids("app_sc.hv_pre", "h", "halfvec")
        mix_off = cl.query_ids("app_sc.vec_mix", "v", "vector")
        assert vec_off == "3,2,1,5,4", vec_off
        assert hv_off == "3,2,1,5,4", hv_off
        assert mix_off == "3,100,2,1,5,4", mix_off
        sparse_blocks = int(cl.psql("SELECT pg_relation_size('app_sc.idx_vec_sparse'::regclass) / 8192;"))
        assert sparse_blocks >= 130, sparse_blocks
        res["1_prefix_off"] = {"vec": vec_off, "hv": hv_off, "mix_off": mix_off, "sparse_blocks": sparse_blocks}

        cl.stop()
        o.install_so(prod_so)
        cl.set_conf({"cuvs.ivfflat_cosine_auto_recover": "on", "cuvs.ivfflat_cosine_max_workers": "4"})
        cl.start()

        # State 0: old SQL 0.9.5 + new prod .so -> excluded + WARNING
        rc0, out0 = cl.psql(
            "SET enable_seqscan = off; SET ivfflat.probes = 2; "
            "EXPLAIN (COSTS OFF) SELECT id FROM app_sc.vec_pre ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10;",
            check=False,
        )
        assert rc0 == 0 and "Seq Scan" in out0 and "Index Scan" not in out0, out0
        assert "WARNING:" in out0 and "ALTER EXTENSION pg_cuvs UPDATE" in out0, out0
        s0_vec = cl.query_ids("app_sc.vec_pre", "v", "vector")
        assert s0_vec == "1,2,3,4,5,6", s0_vec
        res["0_old_sql_new_so"] = {"vec": s0_vec, "warning_seen": True}

        cl.psql("ALTER EXTENSION pg_cuvs UPDATE TO '0.9.6';")
        st_rows = cl.psql(
            "SELECT c.relnamespace::regnamespace || '.' || c.relname || '|' || s.status "
            "FROM pg_cuvs_ivfflat_cosine_state s JOIN pg_class c ON c.oid = s.index_oid ORDER BY 1;"
        ).splitlines()
        st_map = dict(r.split("|", 1) for r in st_rows)
        assert st_map["app_sc.idx_vec_pre"] == "contaminated", st_map
        assert st_map["app_sc.idx_hv_pre"] == "contaminated", st_map
        assert st_map["app_sc.idx_vec_mix"] == "contaminated", st_map
        assert st_map["app_sc.idx_vec_sparse"] == "contaminated", st_map
        assert st_map["app_sc.idx_vec_nat"] == "clean", st_map
        assert st_map["app_sc.idx_hv_nat"] == "clean", st_map
        res["state_table_after_update"] = st_map

        rc_su, out_su = cl.psql("SET cuvs.ivfflat_cosine_auto_recover = off;", user="app_owner", check=False)
        assert rc_su != 0 and "permission denied" in out_su, out_su

        # State 6: native & post-update build-time tracked indexes -> 0 exclusions
        cl.psql("""
            SET ROLE app_owner;
            CREATE TABLE app_sc.vec_post (id int PRIMARY KEY, v vector(4));
            INSERT INTO app_sc.vec_post VALUES (1, '[10,0,0,0]'), (2, '[0.1,1,0,0]');
            SELECT pg_cuvs_build_ivfflat('app_sc.vec_post'::regclass, 'v', 'idx_vec_post', 1, 'vector_cosine_ops');
            CREATE TABLE app_sc.vec_nat_post (id int PRIMARY KEY, v vector(4));
            INSERT INTO app_sc.vec_nat_post VALUES (1, '[10,0,0,0]'), (2, '[0.1,1,0,0]');
            CREATE INDEX idx_vec_nat_post ON app_sc.vec_nat_post USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
            RESET ROLE;
        """)
        assert cl.explain_uses("SELECT id FROM app_sc.vec_nat ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan", user="app_owner")
        assert cl.explain_uses("SELECT id FROM app_sc.hv_nat ORDER BY h <=> '[1,0,0,0]'::halfvec(4) LIMIT 10", "Index Scan", user="app_owner")
        assert cl.explain_uses("SELECT id FROM app_sc.vec_post ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan", user="app_owner")
        assert cl.explain_uses("SELECT id FROM app_sc.vec_nat_post ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan", user="app_owner")
        res["6_native_clean"] = {
            "vec": cl.query_ids("app_sc.vec_nat", "v", "vector", user="app_owner"),
            "hv": cl.query_ids("app_sc.hv_nat", "h", "halfvec", user="app_owner"),
            "status": cl.psql(
                "SELECT index_name || '|' || state || '|' || excluded_plans || '|' || attempts "
                "FROM pg_cuvs_ivfflat_cosine_recovery_status() "
                "WHERE index_name IN ('app_sc.idx_vec_nat','app_sc.idx_hv_nat','app_sc.idx_vec_post','app_sc.idx_vec_nat_post') "
                "ORDER BY index_name;"
            ).splitlines(),
        }
        assert all(r.endswith("|clean|0|0") for r in res["6_native_clean"]["status"]), res["6_native_clean"]

        # States 2, 3, 4: Hold lock so background rebuild stays in 'rebuilding', trigger via non-superuser app_owner
        release_lock = cl.hold_lock("app_sc.vec_pre, app_sc.hv_pre, app_sc.vec_mix, app_sc.vec_sparse")
        try:
            q2_vec = cl.query_ids("app_sc.vec_pre", "v", "vector", user="app_owner")
            q2_hv = cl.query_ids("app_sc.hv_pre", "h", "halfvec", user="app_owner")
            q3_mix = cl.query_ids("app_sc.vec_mix", "v", "vector", user="app_owner")
            assert cl.explain_uses("SELECT id FROM app_sc.vec_sparse ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Seq Scan", user="app_owner")
            assert q2_vec == "1,2,3,4,5,6", q2_vec
            assert q2_hv == "1,2,3,4,5,6", q2_hv
            assert q3_mix == "100,1,2,3,4,101,5,6", q3_mix

            st_reb = cl.wait_state("idx_vec_pre", "rebuilding", timeout_s=10.0)
            q4_vec = cl.query_ids("app_sc.vec_pre", "v", "vector", user="app_owner")
            assert q4_vec == "1,2,3,4,5,6", q4_vec

            # Persistent PREPARE session planned as Seq Scan during rebuild -> auto-replan to Index Scan after
            prep_proc = subprocess.Popen(
                [str(o.bin / "psql"), "-XAtq", "-h", str(cl.sock), "-p", str(cl.port),
                 "-U", "app_owner", "-d", "postgres"],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
            )
            prep_proc.stdin.write(
                "SET enable_seqscan = off; SET ivfflat.probes = 2;\n"
                "PREPARE q_vec AS SELECT id FROM app_sc.vec_pre ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10;\n"
                "EXPLAIN (COSTS OFF) EXECUTE q_vec;\nSELECT 'PREP_BEFORE_DONE';\n"
            )
            prep_proc.stdin.flush()
            pb_lines = []
            for line in prep_proc.stdout:
                if "PREP_BEFORE_DONE" in line:
                    break
                pb_lines.append(line.strip())
            pb = " | ".join(pb_lines)
            assert "Seq Scan" in pb and "Index Scan" not in pb, pb
            res["2_4_during_rebuild"] = {"first_query_vec": q2_vec, "first_query_hv": q2_hv,
                                         "during_rebuild_vec": q4_vec, "status_line": st_reb, "prepared_plan_before": pb}
        finally:
            release_lock()

        # State 5: All 4 contaminated indexes recover in background
        rec_vec = cl.wait_state("idx_vec_pre", "recovered", timeout_s=20.0)
        rec_hv = cl.wait_state("idx_hv_pre", "recovered", timeout_s=20.0)
        rec_mix = cl.wait_state("idx_vec_mix", "recovered", timeout_s=20.0)
        rec_sp = cl.wait_state("idx_vec_sparse", "recovered", timeout_s=20.0)

        assert cl.explain_uses("SELECT id FROM app_sc.vec_pre ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan", user="app_owner")
        assert cl.explain_uses("SELECT id FROM app_sc.hv_pre ORDER BY h <=> '[1,0,0,0]'::halfvec(4) LIMIT 10", "Index Scan", user="app_owner")
        assert cl.explain_uses("SELECT id FROM app_sc.vec_mix ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan", user="app_owner")
        assert cl.explain_uses("SELECT id FROM app_sc.vec_sparse ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan", user="app_owner")
        q5_vec = cl.query_ids("app_sc.vec_pre", "v", "vector", user="app_owner")
        q5_hv = cl.query_ids("app_sc.hv_pre", "h", "halfvec", user="app_owner")
        q5_mix = cl.query_ids("app_sc.vec_mix", "v", "vector", user="app_owner")
        assert q5_vec == "1,2,3,4", q5_vec
        assert q5_hv == "1,2,3,4", q5_hv
        assert q5_mix == "100,1,2,3,4", q5_mix

        prep_proc.stdin.write(
            "EXPLAIN (COSTS OFF) EXECUTE q_vec;\nSELECT 'PREP_PLAN_DONE';\n"
            "SELECT string_agg(id::text, ',') FROM (SELECT id FROM app_sc.vec_pre ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10) s;\n"
            "\\q\n"
        )
        prep_proc.stdin.flush()
        pa_out = prep_proc.communicate(timeout=10)[0].splitlines()
        prep_proc = None
        split_idx = pa_out.index("PREP_PLAN_DONE")
        pa_plan = " | ".join(l.strip() for l in pa_out[:split_idx])
        pa_ids = pa_out[split_idx + 1].strip()
        assert "Index Scan" in pa_plan and "idx_vec_pre" in pa_plan, pa_plan
        assert pa_ids == "1,2,3,4", pa_ids

        # Owner preserved & 0 invalid leftovers & post-audit clean
        assert cl.psql("SELECT pg_get_userbyid(relowner) FROM pg_class WHERE oid = 'app_sc.idx_vec_pre'::regclass;") == "app_owner"
        assert cl.psql("SELECT count(*) FROM pg_index WHERE NOT indisvalid;") == "0"
        aud_post = cl.psql("SELECT index_name || '|' || needs_reindex || '|' || non_unit_tuples || '|' || zero_norm_tuples FROM pg_cuvs_audit_ivfflat_cosine() ORDER BY index_name;").splitlines()
        assert all("|false|0|0" in r for r in aud_post), aud_post
        res["3_mixed"] = {"off": mix_off, "on_seq": q3_mix, "after_rebuild": q5_mix}
        res["5_after_rebuild"] = {"vec": q5_vec, "hv": q5_hv, "mix": q5_mix,
                                  "prepared_plan_after": pa_plan, "prepared_after_ids": pa_ids,
                                  "recovered_vec": rec_vec, "recovered_hv": rec_hv,
                                  "recovered_mix": rec_mix, "recovered_sparse": rec_sp}
        return res
    finally:
        if prep_proc and prep_proc.poll() is None:
            prep_proc.kill()
        cl.stop("immediate")


def run_s2_tablespace_upgrade_dump_unknown(o: PgOverlay, root: Path, user: str,
                                           prod_so: Path, hooks_so: Path,
                                           daemon_sock: Path, idx_dir: Path, port: int) -> dict:
    """S2: SET TABLESPACE, pg_upgrade, unknown background audit, native new index, and dump/restore."""
    cl = PgCluster(o, root, "s2-old", port, user, daemon_sock, idx_dir)
    cl_new = PgCluster(o, root, "s2-new", port + 1, user, daemon_sock, idx_dir)
    cl_rst = PgCluster(o, root, "s2-rst", port + 2, user, daemon_sock, idx_dir)
    cl_rst_np = PgCluster(o, root, "s2-rst-np", port + 3, user, daemon_sock, idx_dir)
    ts_dir = root / "ts_alt"
    ts_dir.mkdir(parents=True, exist_ok=True)
    res = {}
    try:
        o.install_so(hooks_so)
        cl.initdb("shared_preload_libraries = 'pg_cuvs'\ncuvs.ivfflat_cosine_auto_recover = off")
        cl.start()
        cl.psql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs VERSION '0.9.5';")
        seed_contaminated_table(cl, "public.t_ts_contam", "idx_ts_contam")
        seed_contaminated_table(cl, "public.t_up_contam", "idx_up_contam")
        seed_contaminated_table(cl, "public.t_up_lost_contam", "idx_up_lost_contam")
        cl.psql("""
            CREATE TABLE public.t_ts_clean (id int PRIMARY KEY, v vector(4));
            INSERT INTO public.t_ts_clean VALUES (1, '[1,0,0,0]'), (2, '[0.5,0.5,0,0]'), (3, '[-1,0,0,0]');
            CREATE INDEX idx_ts_clean ON public.t_ts_clean USING ivfflat (v vector_cosine_ops) WITH (lists = 1);

            CREATE TABLE public.t_up_clean (id int PRIMARY KEY, v vector(4));
            INSERT INTO public.t_up_clean VALUES (1, '[1,0,0,0]'), (2, '[0.5,0.5,0,0]'), (3, '[-1,0,0,0]');
            CREATE INDEX idx_up_clean ON public.t_up_clean USING ivfflat (v vector_cosine_ops) WITH (lists = 1);

            CREATE TABLE public.t_up_lost_clean (id int PRIMARY KEY, v vector(4));
            INSERT INTO public.t_up_lost_clean VALUES (1, '[1,0,0,0]'), (2, '[0.5,0.5,0,0]'), (3, '[-1,0,0,0]');
            CREATE INDEX idx_up_lost_clean ON public.t_up_lost_clean USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
        """)
        cl.stop()

        o.install_so(prod_so)
        cl.set_conf({"cuvs.ivfflat_cosine_auto_recover": "on"})
        cl.start()
        cl.psql("ALTER EXTENSION pg_cuvs UPDATE TO '0.9.6';")
        cl.psql(f"CREATE TABLESPACE ts_alt LOCATION '{ts_dir}';")

        # ALTER INDEX SET TABLESPACE on contaminated index MUST stay excluded & trigger background rebuild!
        old_rel = cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_ts_contam'::regclass;")
        cl.psql("ALTER INDEX public.idx_ts_contam SET TABLESPACE ts_alt;")
        new_rel = cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_ts_contam'::regclass;")
        assert old_rel != new_rel, (old_rel, new_rel)
        rel_ts = cl.hold_lock("public.t_ts_contam")
        try:
            assert cl.explain_uses("SELECT id FROM public.t_ts_contam ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Seq Scan")
            assert not cl.explain_uses("SELECT id FROM public.t_ts_contam ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan")
            ts_ans = cl.query_ids("public.t_ts_contam", "v", "vector")
            assert ts_ans == "1,2,3,4,5,6", ts_ans
            cl.wait_state("idx_ts_contam", "rebuilding", timeout_s=10.0)
        finally:
            rel_ts()
        ts_rec = cl.wait_state("idx_ts_contam", "recovered", timeout_s=20.0)
        assert cl.explain_uses("SELECT id FROM public.t_ts_contam ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan")
        assert cl.query_ids("public.t_ts_contam", "v", "vector") == "1,2,3,4"

        # SET TABLESPACE on clean index -> unknown -> background audit confirms clean without rebuilding!
        cl.psql("ALTER INDEX public.idx_ts_clean SET TABLESPACE ts_alt;")
        clean_rel_after_ts = cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_ts_clean'::regclass;")
        assert cl.explain_uses("SELECT id FROM public.t_ts_clean ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Seq Scan")
        cl.wait_state("idx_ts_clean", "clean", timeout_s=15.0)
        assert cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_ts_clean'::regclass;") == clean_rel_after_ts
        assert cl.explain_uses("SELECT id FROM public.t_ts_clean ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan")
        res["set_tablespace"] = {"contam_rel_changed": f"{old_rel}->{new_rel}", "contam_excluded_ans": ts_ans,
                                 "contam_recovered": ts_rec, "clean_audited_without_rebuild": True}

        # Native new index created WITHOUT preload -> restarted WITH preload -> excluded only for audit duration -> Index Scan!
        cl.psql("DROP TABLE public.t_ts_contam, public.t_ts_clean;")
        cl.psql("DROP TABLESPACE ts_alt;")
        cl.stop()
        cl.set_conf({"shared_preload_libraries": "''"})
        cl.start()
        cl.psql("""
            CREATE TABLE public.t_untracked_nat (id int PRIMARY KEY, v vector(4));
            INSERT INTO public.t_untracked_nat VALUES (1, '[1,0,0,0]'), (2, '[0.5,0.5,0,0]'), (3, '[-1,0,0,0]');
            CREATE INDEX idx_untracked_nat ON public.t_untracked_nat USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
        """)
        untracked_rel = cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_untracked_nat'::regclass;")
        cl.stop()
        cl.set_conf({"shared_preload_libraries": "'pg_cuvs'", "cuvs.ivfflat_cosine_auto_recover": "on"})
        cl.start()
        assert cl.explain_uses("SELECT id FROM public.t_untracked_nat ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Seq Scan")
        untracked_clean = cl.wait_state("idx_untracked_nat", "clean", timeout_s=15.0)
        assert cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_untracked_nat'::regclass;") == untracked_rel
        assert cl.explain_uses("SELECT id FROM public.t_untracked_nat ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan")
        res["unknown_native_bg_audit"] = {"clean_status": untracked_clean, "relfilenode_unchanged": True}

        # Logical pg_dump before deleting lost-state rows for pg_upgrade
        dump_sql = root / "logical_dump.sql"
        dump_pre = root / "logical_pre_data.sql"
        dump_post = root / "logical_post_data.sql"
        extcfg = cl.psql(
            "SELECT count(*) FROM pg_extension "
            "WHERE extname = 'pg_cuvs' AND 'pg_cuvs_ivfflat_cosine_state'::regclass = ANY(extconfig);"
        )
        assert extcfg == "1", f"pg_cuvs_ivfflat_cosine_state not in pg_extension.extconfig: {extcfg}"

        run([o.bin / "pg_dump", "-h", str(cl.sock), "-p", str(cl.port), "-U", user, "-f", dump_sql, "postgres"])
        assert "COPY public.pg_cuvs_ivfflat_cosine_state " in dump_sql.read_text(), "logical pg_dump missing config table COPY"
        run([o.bin / "pg_dump", "-h", str(cl.sock), "-p", str(cl.port), "-U", user,
             "--section=pre-data", "--section=data", "-f", dump_pre, "postgres"])
        run([o.bin / "pg_dump", "-h", str(cl.sock), "-p", str(cl.port), "-U", user,
             "--section=post-data", "-f", dump_post, "postgres"])

        cl.psql("DELETE FROM pg_cuvs_ivfflat_cosine_state WHERE index_oid IN ('public.idx_up_lost_contam'::regclass, 'public.idx_up_lost_clean'::regclass);")
        cl.stop()

        # Real pg_upgrade of already-updated 0.9.6 cluster
        cl_new.initdb("shared_preload_libraries = 'pg_cuvs'\ncuvs.ivfflat_cosine_auto_recover = on")
        up_work = root / "pg_upgrade_work"
        up_work.mkdir()
        run([
            o.bin / "pg_upgrade",
            "-b", o.bin, "-B", o.bin,
            "-d", cl.data, "-D", cl_new.data,
            "-U", user, "-p", str(port + 12), "-P", str(port + 13),
            "--socketdir", str(up_work),
        ], cwd=up_work)
        cl_new.start()

        up_st = dict(r.split("|", 1) for r in cl_new.psql(
            "SELECT c.relname || '|' || s.status || ':' || (s.relfilenode = c.relfilenode) "
            "FROM pg_cuvs_ivfflat_cosine_state s JOIN pg_class c ON c.oid = s.index_oid ORDER BY 1;"
        ).splitlines())
        assert up_st.get("idx_up_clean") == "clean:true", up_st
        assert up_st.get("idx_up_contam") == "contaminated:true", up_st
        assert "idx_up_lost_contam" not in up_st and "idx_up_lost_clean" not in up_st, up_st

        assert cl_new.explain_uses("SELECT id FROM public.t_up_clean ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan")
        assert cl_new.query_ids("public.t_up_contam", "v", "vector") == "1,2,3,4,5,6"
        up_contam_rec = cl_new.wait_state("idx_up_contam", "recovered", timeout_s=20.0)
        assert cl_new.explain_uses("SELECT id FROM public.t_up_contam ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan")
        assert cl_new.query_ids("public.t_up_contam", "v", "vector") == "1,2,3,4"

        lost_clean_rel = cl_new.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_up_lost_clean'::regclass;")
        assert cl_new.explain_uses("SELECT id FROM public.t_up_lost_clean ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Seq Scan")
        cl_new.wait_state("idx_up_lost_clean", "clean", timeout_s=15.0)
        assert cl_new.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_up_lost_clean'::regclass;") == lost_clean_rel
        assert cl_new.explain_uses("SELECT id FROM public.t_up_lost_clean ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan")

        assert cl_new.query_ids("public.t_up_lost_contam", "v", "vector") == "1,2,3,4,5,6"
        up_lost_rec = cl_new.wait_state("idx_up_lost_contam", "recovered", timeout_s=20.0)
        assert cl_new.explain_uses("SELECT id FROM public.t_up_lost_contam ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan")
        assert cl_new.query_ids("public.t_up_lost_contam", "v", "vector") == "1,2,3,4"
        res["pg_upgrade"] = {"preserved_state": up_st, "contam_recovered": up_contam_rec,
                             "lost_clean_audited_clean": True, "lost_contam_recovered": up_lost_rec}
        cl_new.stop()

        # Logical dump/restore (preloaded target -> immediate clean via build-time hook)
        cl_rst.initdb("shared_preload_libraries = 'pg_cuvs'\ncuvs.ivfflat_cosine_auto_recover = on")
        cl_rst.start()
        run([o.bin / "psql", "-X", "-v", "ON_ERROR_STOP=1",
             "-h", str(cl_rst.sock), "-p", str(cl_rst.port), "-U", user, "-d", "postgres", "-f", dump_sql])
        assert cl_rst.explain_uses("SELECT id FROM public.t_up_clean ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan")
        assert cl_rst.explain_uses("SELECT id FROM public.t_up_contam ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan")
        cl_rst.stop()

        # Logical dump/restore (unpreloaded split-session -> unknown -> bg audit -> clean!)
        cl_rst_np.initdb("shared_preload_libraries = ''")
        cl_rst_np.start()
        run([o.bin / "psql", "-X", "-v", "ON_ERROR_STOP=1",
             "-h", str(cl_rst_np.sock), "-p", str(cl_rst_np.port), "-U", user, "-d", "postgres", "-f", dump_pre])
        run([o.bin / "psql", "-X", "-v", "ON_ERROR_STOP=1",
             "-h", str(cl_rst_np.sock), "-p", str(cl_rst_np.port), "-U", user, "-d", "postgres", "-f", dump_post])
        cl_rst_np.stop()
        cl_rst_np.set_conf({"shared_preload_libraries": "'pg_cuvs'", "cuvs.ivfflat_cosine_auto_recover": "on"})
        cl_rst_np.start()
        assert cl_rst_np.explain_uses("SELECT id FROM public.t_up_clean ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Seq Scan")
        cl_rst_np.wait_state("idx_up_clean", "clean", timeout_s=15.0)
        assert cl_rst_np.explain_uses("SELECT id FROM public.t_up_clean ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan")
        res["logical_dump_restore"] = {"preloaded_immediate_clean": True, "split_session_unpreloaded_bg_audited_clean": True}
        return res
    finally:
        for c in (cl, cl_new, cl_rst, cl_rst_np):
            c.stop("immediate")


def run_s3_fail_cancel_term_crash_retry(o: PgOverlay, root: Path, user: str, hooks_so: Path,
                                        daemon_sock: Path, idx_dir: Path, port: int) -> dict:
    """S3: Cancel, terminate (FATAL), crash/restart, 3-attempt cap,
    manual pg_cuvs_retry_ivfflat_cosine_recovery() without restart, and automatic
    long-backoff retry without restart; unrelated invalid indexes preserved."""
    cl = PgCluster(o, root, "s3", port, user, daemon_sock, idx_dir)
    res = {}
    try:
        o.install_so(hooks_so)
        cl.initdb(
            "shared_preload_libraries = 'pg_cuvs'\n"
            "cuvs.ivfflat_cosine_auto_recover = off\n"
            "cuvs.test_ivfflat_recover_retry_ms = 250\n"
            "cuvs.test_ivfflat_recover_lease_ms = 1000"
        )
        cl.start()
        cl.psql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs VERSION '0.9.5';")
        for tname, iname in [
            ("t_cancel", "idx_cancel"),
            ("t_term", "idx_term"),
            ("t_crash", "idx_crash"),
            ("t_exhaust", "idx_exhaust"),
            ("t_long", "idx_long"),
        ]:
            seed_contaminated_table(cl, f"public.{tname}", iname)
            cl.psql(f"""
                CREATE INDEX idx_unrelated_{tname} ON public.{tname} (id);
                UPDATE pg_index SET indisvalid = false
                WHERE indexrelid = 'public.idx_unrelated_{tname}'::regclass;
            """)
        cl.psql("ALTER EXTENSION pg_cuvs UPDATE TO '0.9.6';")
        cl.stop()
        cl.set_conf({"cuvs.ivfflat_cosine_auto_recover": "on"})
        cl.start()

        # 3a: pg_cancel_backend -> cleans _ccnew, recovers on retry
        rel = cl.hold_lock("public.t_cancel")
        try:
            assert cl.query_ids("public.t_cancel", "v", "vector") == "1,2,3,4,5,6"
            wpid, _ = wait_for_ccnew_and_worker(cl, "idx_cancel")
            cl.psql(f"SELECT pg_cancel_backend({wpid});")
            cl.wait_state("idx_cancel", "failed", timeout_s=10.0)
        finally:
            rel()
        time.sleep(0.35)
        assert cl.query_ids("public.t_cancel", "v", "vector") == "1,2,3,4,5,6"
        rec_cancel = cl.wait_state("idx_cancel", "recovered", timeout_s=15.0)
        assert cl.psql("SELECT count(*) FROM pg_class WHERE relname LIKE 'idx_cancel_ccnew%';") == "0"
        res["cancel_recovered"] = rec_cancel

        # 3b: pg_terminate_backend (FATAL) -> on_shmem_exit frees REBUILDING -> recovers on retry
        rel = cl.hold_lock("public.t_term")
        try:
            assert cl.query_ids("public.t_term", "v", "vector") == "1,2,3,4,5,6"
            wpid, _ = wait_for_ccnew_and_worker(cl, "idx_term")
            cl.psql(f"SELECT pg_terminate_backend({wpid});")
            term_fail = cl.wait_state("idx_term", "failed", timeout_s=10.0)
            assert "terminated" in term_fail, term_fail
        finally:
            rel()
        time.sleep(0.35)
        assert cl.query_ids("public.t_term", "v", "vector") == "1,2,3,4,5,6"
        rec_term = cl.wait_state("idx_term", "recovered", timeout_s=15.0)
        assert cl.psql("SELECT count(*) FROM pg_class WHERE relname LIKE 'idx_term_ccnew%';") == "0"
        res["terminate_failed_then_recovered"] = [term_fail, rec_term]

        # 3c: Crash (pg_ctl -m immediate) mid-rebuild -> cleans orphan _ccnew on restart -> recovers
        rel = cl.hold_lock("public.t_crash")
        try:
            assert cl.query_ids("public.t_crash", "v", "vector") == "1,2,3,4,5,6"
            wait_for_ccnew_and_worker(cl, "idx_crash")
            cl.stop("immediate")
        finally:
            rel()
        cl.start()
        assert cl.psql("SELECT count(*) FROM pg_class WHERE relname LIKE 'idx_crash_ccnew%';") == "1"
        assert cl.query_ids("public.t_crash", "v", "vector") == "1,2,3,4,5,6"
        rec_crash = cl.wait_state("idx_crash", "recovered", timeout_s=15.0)
        assert cl.psql("SELECT count(*) FROM pg_class WHERE relname LIKE 'idx_crash_ccnew%';") == "0"
        res["crash_recovered"] = rec_crash

        # 3d: 3-attempt exhaust -> failed with 1h backoff, then manual retry SRF without restart!
        rel = cl.hold_lock("public.t_exhaust")
        try:
            for _ in range(3):
                assert cl.query_ids("public.t_exhaust", "v", "vector") == "1,2,3,4,5,6"
                wpid, _ = wait_for_ccnew_and_worker(cl, "idx_exhaust")
                cl.psql(f"SELECT pg_cancel_backend({wpid});")
                cl.wait_state("idx_exhaust", "failed", timeout_s=10.0)
                time.sleep(0.35)
        finally:
            rel()
        for _ in range(2):
            assert cl.query_ids("public.t_exhaust", "v", "vector") == "1,2,3,4,5,6"
            time.sleep(0.25)
        st_f = cl.wait_state("idx_exhaust", "failed", timeout_s=5.0)
        assert "|3|" in st_f and "max retry attempts (3) reached" in st_f, st_f
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if cl.psql("SELECT count(*) FROM pg_class WHERE relname LIKE 'idx_exhaust_ccnew%';") == "0":
                break
            time.sleep(0.1)
        assert cl.psql("SELECT count(*) FROM pg_class WHERE relname LIKE 'idx_exhaust_ccnew%';") == "0"

        retry_row = cl.psql("SELECT previous_state || '->' || new_state FROM pg_cuvs_retry_ivfflat_cosine_recovery('public.idx_exhaust'::regclass);")
        assert retry_row == "failed->rebuilding", retry_row
        rec_ex_manual = cl.wait_state("idx_exhaust", "recovered", timeout_s=15.0)
        assert cl.explain_uses("SELECT id FROM public.t_exhaust ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan")
        assert cl.query_ids("public.t_exhaust", "v", "vector") == "1,2,3,4"
        res["exhaust_then_manual_retry"] = {"exhaust_failed": st_f, "retry_srf": retry_row, "recovered": rec_ex_manual}

        # Automatic retry after long backoff (configured to 500ms via test hook) WITHOUT restart!
        cl.psql("ALTER SYSTEM SET cuvs.test_ivfflat_recover_long_retry_ms = 500;")
        cl.psql("SELECT pg_reload_conf();")
        rel = cl.hold_lock("public.t_long")
        try:
            for _ in range(3):
                assert cl.query_ids("public.t_long", "v", "vector") == "1,2,3,4,5,6"
                wpid, _ = wait_for_ccnew_and_worker(cl, "idx_long")
                cl.psql(f"SELECT pg_cancel_backend({wpid});")
                cl.wait_state("idx_long", "failed", timeout_s=10.0)
                time.sleep(0.35)
        finally:
            rel()
        st_long_f = cl.wait_state("idx_long", "failed", timeout_s=5.0)
        assert "|3|" in st_long_f and "max retry attempts (3) reached" in st_long_f, st_long_f
        time.sleep(0.65)
        assert cl.query_ids("public.t_long", "v", "vector") == "1,2,3,4,5,6"
        rec_long = cl.wait_state("idx_long", "recovered", timeout_s=15.0)
        assert cl.explain_uses("SELECT id FROM public.t_long ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan")
        assert cl.query_ids("public.t_long", "v", "vector") == "1,2,3,4"
        res["auto_long_backoff_retry"] = {"exhaust_failed": st_long_f, "recovered": rec_long}

        unrel = cl.psql(
            "SELECT count(*) FROM pg_class c JOIN pg_index i ON i.indexrelid = c.oid "
            "WHERE NOT i.indisvalid AND c.relname LIKE 'idx_unrelated_%';"
        )
        assert unrel == "5", unrel
        leaked_locks = cl.psql("SELECT count(*) FROM pg_locks WHERE objsubid = 22096;")
        assert leaked_locks == "0", f"leaked worker locks: {leaked_locks}"
        res["unrelated_invalids_preserved"] = True
        res["leaked_worker_locks"] = 0
        return res
    finally:
        cl.stop("immediate")


def run_s4_partitions_cache_multidb_temp(o: PgOverlay, root: Path, user: str, prod_so: Path, hooks_so: Path,
                                         daemon_sock: Path, idx_dir: Path, port: int) -> dict:
    """S4: Partitions, >64 partitions O(1) cache (70 partitions), multi-DB, own & other-session temp."""
    cl = PgCluster(o, root, "s4", port, user, daemon_sock, idx_dir)
    temp_proc = None
    try:
        o.install_so(hooks_so)
        cl.initdb("shared_preload_libraries = 'pg_cuvs'\ncuvs.ivfflat_cosine_auto_recover = off")
        cl.start()
        cl.psql("""
            CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs VERSION '0.9.5';
            CREATE TABLE part_t (id int, p int, v vector(4)) PARTITION BY LIST (p);
            CREATE TABLE part_p1 PARTITION OF part_t FOR VALUES IN (1);
            CREATE TABLE part_p2 PARTITION OF part_t FOR VALUES IN (2);
            INSERT INTO part_p1 VALUES (1,1,'[0.01,0.001,0,0]'), (2,1,'[0.5,0.1,0,0]'), (3,1,'[100,100,0,0]'), (4,1,'[-1,0,0,0]'), (5,1,'[0,0,0,0]');
            INSERT INTO part_p2 VALUES (11,2,'[0.01,0.001,0,0]'), (12,2,'[0.5,0.1,0,0]'), (13,2,'[100,100,0,0]');
            CREATE INDEX idx_part_p2 ON part_p2 USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
            SET cuvs.test_ivfflat_skip_cosine_norm = on;
            SELECT pg_cuvs_build_ivfflat('part_p1'::regclass, 'v', 'idx_part_p1', 1, 'vector_cosine_ops');
            SET cuvs.test_ivfflat_skip_cosine_norm = off;
        """)
        cl.psql("CREATE DATABASE db_b;")
        cl.psql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs VERSION '0.9.5';", db="db_b")
        cl.psql("""
            CREATE TABLE t_b (id int PRIMARY KEY, v vector(4));
            INSERT INTO t_b VALUES (1,'[0.01,0.001,0,0]'), (2,'[0.5,0.1,0,0]'), (3,'[100,100,0,0]'), (4,'[-1,0,0,0]'), (5,'[0,0,0,0]');
            SET cuvs.test_ivfflat_skip_cosine_norm = on;
            SELECT pg_cuvs_build_ivfflat('t_b'::regclass, 'v', 'idx_b', 1, 'vector_cosine_ops');
            SET cuvs.test_ivfflat_skip_cosine_norm = off;
        """, db="db_b")
        cl.stop()

        o.install_so(prod_so)
        cl.set_conf({"cuvs.ivfflat_cosine_auto_recover": "on"})
        cl.start()
        cl.psql("ALTER EXTENSION pg_cuvs UPDATE TO '0.9.6';")
        assert cl.explain_uses("SELECT id FROM part_p2 ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan")
        assert cl.query_ids("part_p1", "v", "vector") == "1,2,3,4,5"
        rec_p1 = cl.wait_state("idx_part_p1", "recovered", timeout_s=15.0)
        assert cl.explain_uses("SELECT id FROM part_p1 ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan")

        # >64 cosine IVFFlat partitions (70 partitions)
        cl.psql("""
            CREATE TABLE bigp (id int, p int, v vector(4)) PARTITION BY LIST (p);
            DO $$
            DECLARE i int;
            BEGIN
                FOR i IN 1..70 LOOP
                    EXECUTE format('CREATE TABLE bigp_%s PARTITION OF bigp FOR VALUES IN (%s);', i, i);
                    EXECUTE format('INSERT INTO bigp_%s VALUES (%s, %s, ''[1,0,0,0]'');', i, i, i);
                END LOOP;
            END $$;
            CREATE INDEX idx_bigp ON bigp USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
        """)
        n_clean_70 = int(cl.psql(
            "SELECT count(*) FROM pg_cuvs_ivfflat_cosine_state s JOIN pg_class c ON c.oid = s.index_oid "
            "WHERE c.relname LIKE 'bigp_%_v_idx' AND s.status = 'clean' AND s.relfilenode = c.relfilenode;"
        ))
        assert n_clean_70 == 70, n_clean_70
        for pno in (1, 35, 70):
            assert cl.explain_uses(f"SELECT id FROM bigp_{pno} ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 1", "Index Scan")

        # Multi-DB db_b
        rc_b0, out_b0 = cl.psql("SET enable_seqscan = off; EXPLAIN (COSTS OFF) SELECT id FROM t_b ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5;", db="db_b", check=False)
        assert rc_b0 == 0 and "Seq Scan" in out_b0 and "ALTER EXTENSION pg_cuvs UPDATE" in out_b0, out_b0
        cl.psql("ALTER EXTENSION pg_cuvs UPDATE TO '0.9.6';", db="db_b")
        assert cl.query_ids("t_b", "v", "vector", db="db_b") == "1,2,3,4,5"
        rec_b = cl.wait_state("idx_b", "recovered", timeout_s=15.0, db="db_b")
        assert cl.query_ids("t_b", "v", "vector", db="db_b") == "1,2,3,4"

        # Other-session temp index skipped cleanly by audit & init_audit
        temp_proc = subprocess.Popen(
            [str(o.bin / "psql"), "-XAtq", "-h", str(cl.sock), "-p", str(cl.port), "-U", user, "-d", "postgres"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        )
        temp_proc.stdin.write(
            "CREATE TEMP TABLE t_other_tmp (id int, v vector(4));\n"
            "INSERT INTO t_other_tmp VALUES (1,'[1,0,0,0]'), (2,'[0,1,0,0]');\n"
            "CREATE INDEX idx_other_tmp ON t_other_tmp USING ivfflat (v vector_cosine_ops) WITH (lists = 1);\n"
            "SELECT 'TEMP_READY';\n"
        )
        temp_proc.stdin.flush()
        for line in temp_proc.stdout:
            if "TEMP_READY" in line:
                break
        cl.psql("SELECT count(*) FROM pg_cuvs_audit_ivfflat_cosine();")
        cl.psql("SELECT pg_cuvs_init_ivfflat_cosine_audit();")
        temp_proc.stdin.write("\\q\n")
        temp_proc.stdin.flush()
        temp_proc.wait(timeout=10)
        temp_proc = None

        # Own temp contaminated index: excluded, no bgworker (attempts=0), recoverable via sync SRF in owning session
        cl.stop()
        o.install_so(hooks_so)
        cl.start()
        own_out = cl.psql("""
            CREATE TEMP TABLE t_own_tmp (id int PRIMARY KEY, v vector(4));
            INSERT INTO t_own_tmp VALUES (1,'[0.01,0.001,0,0]'), (2,'[0.5,0.1,0,0]'), (3,'[100,100,0,0]'), (4,'[-1,0,0,0]'), (5,'[0,0,0,0]');
            SET cuvs.test_ivfflat_skip_cosine_norm = on;
            SELECT pg_cuvs_build_ivfflat('t_own_tmp'::regclass, 'v', 'idx_own_tmp', 1, 'vector_cosine_ops');
            SET cuvs.test_ivfflat_skip_cosine_norm = off;
            SELECT pg_cuvs_init_ivfflat_cosine_audit();
            SET enable_seqscan = off; SET ivfflat.probes = 2;
            SELECT string_agg(id::text, ',') FROM (SELECT id FROM t_own_tmp ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10) s;
            SELECT state || '|' || attempts || '|' || coalesce(last_error, '')
            FROM pg_cuvs_ivfflat_cosine_recovery_status() WHERE index_name LIKE '%idx_own_tmp%';
            SELECT action FROM pg_cuvs_recover_ivfflat_cosine('idx_own_tmp'::regclass);
        """)
        assert "1,2,3,4,5" in own_out and "contaminated|0|temporary index" in own_out and "rebuilt" in own_out, own_out
        return {"partition_p1_recovered": rec_p1, "bigp_70_clean_rows": n_clean_70,
                "multidb_b_recovered": rec_b, "other_session_temp_audit_ok": True,
                "own_temp_excluded_and_manual_recovered": True}
    finally:
        if temp_proc and temp_proc.poll() is None:
            temp_proc.kill()
        cl.stop("immediate")


def run_s5_standby(o: PgOverlay, root: Path, user: str, prod_so: Path, hooks_so: Path,
                   daemon_sock: Path, idx_dir: Path, port: int) -> dict:
    """S5: Real physical hot standby — exclusion holds, 0 rebuild attempts, read-only audit works,
    Index Scan resumes automatically after primary background rebuild replicates."""
    pri = PgCluster(o, root, "s5-pri", port, user, daemon_sock, idx_dir)
    sby = PgCluster(o, root, "s5-sby", port + 1, user, daemon_sock, idx_dir)
    try:
        o.install_so(hooks_so)
        pri.initdb("shared_preload_libraries = 'pg_cuvs'\ncuvs.ivfflat_cosine_auto_recover = off\n"
                   "wal_level = replica\nmax_wal_senders = 4\nhot_standby = on")
        with (pri.data / "pg_hba.conf").open("a") as fh:
            fh.write(f"local replication {user} trust\n")
        pri.start()
        pri.psql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs VERSION '0.9.5';")
        seed_contaminated_table(pri, "public.st_t", "idx_st_pre")
        pri.stop()

        o.install_so(prod_so)
        pri.set_conf({"cuvs.ivfflat_cosine_auto_recover": "on"})
        pri.start()
        pri.psql("ALTER EXTENSION pg_cuvs UPDATE TO '0.9.6';")

        run([o.bin / "pg_basebackup", "-h", str(pri.sock), "-p", str(pri.port),
             "-U", user, "-D", sby.data, "-R", "-X", "stream", "--checkpoint=fast"])
        sby.set_conf({
            "port": str(sby.port),
            "unix_socket_directories": f"'{sby.sock}'",
            "shared_preload_libraries": "'pg_cuvs'",
            "cuvs.ivfflat_cosine_auto_recover": "on",
            "hot_standby": "on",
        })
        sby.start()
        assert sby.psql("SELECT pg_is_in_recovery();") == "t"

        assert sby.explain_uses("SELECT id FROM public.st_t ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Seq Scan")
        sby_ans = sby.query_ids("public.st_t", "v", "vector")
        assert sby_ans == "1,2,3,4,5,6", sby_ans
        sby_st = sby.wait_state("idx_st_pre", "contaminated", timeout_s=5.0)
        assert "|0|" in sby_st and "standby in recovery" in sby_st, sby_st
        assert sby.psql("SELECT needs_reindex FROM pg_cuvs_audit_ivfflat_cosine('public.idx_st_pre'::regclass);") == "t"
        rc_ro1, out_ro1 = sby.psql("SELECT * FROM pg_cuvs_recover_ivfflat_cosine('public.idx_st_pre'::regclass);", check=False)
        rc_ro2, out_ro2 = sby.psql("SELECT * FROM pg_cuvs_retry_ivfflat_cosine_recovery('public.idx_st_pre'::regclass);", check=False)
        assert rc_ro1 != 0 and "during recovery" in out_ro1, out_ro1
        assert rc_ro2 != 0 and "during recovery" in out_ro2, out_ro2

        assert pri.query_ids("public.st_t", "v", "vector") == "1,2,3,4,5,6"
        pri_rec = pri.wait_state("idx_st_pre", "recovered", timeout_s=15.0)
        pri_lsn = pri.psql("SELECT pg_current_wal_lsn();")
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            if sby.psql(f"SELECT pg_last_wal_replay_lsn() >= '{pri_lsn}'::pg_lsn;") == "t":
                break
            time.sleep(0.1)
        assert sby.explain_uses("SELECT id FROM public.st_t ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan")
        sby_after = sby.query_ids("public.st_t", "v", "vector")
        assert sby_after == "1,2,3,4", sby_after
        return {"standby_before_ans": sby_ans, "standby_status": sby_st,
                "primary_recovered": pri_rec, "standby_after_ans": sby_after}
    finally:
        sby.stop("immediate")
        pri.stop("immediate")


def run_s6_nopreload_and_error_iso(o: PgOverlay, root: Path, user: str, prod_so: Path, hooks_so: Path,
                                   daemon_sock: Path, idx_dir: Path, port: int) -> dict:
    """S6: No-preload WARNING + unpreloaded recovery_status() visibility + planner hook error isolation."""
    cl = PgCluster(o, root, "s6", port, user, daemon_sock, idx_dir)
    try:
        o.install_so(hooks_so)
        cl.initdb("shared_preload_libraries = 'pg_cuvs'\ncuvs.ivfflat_cosine_auto_recover = off")
        cl.start()
        cl.psql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs VERSION '0.9.5';")
        seed_contaminated_table(cl, "public.np_t", "idx_np_pre")
        cl.stop()

        o.install_so(prod_so)
        cl.set_conf({"shared_preload_libraries": "''", "cuvs.ivfflat_cosine_auto_recover": "on"})
        cl.start()
        rc_up, out_up = cl.psql("ALTER EXTENSION pg_cuvs UPDATE TO '0.9.6';", check=False)
        assert rc_up == 0 and "WARNING:" in out_up and "public.idx_np_pre" in out_up and "shared_preload_libraries" in out_up, out_up

        # Pooled/unpreloaded observability: recovery_status() surfaces contaminated indexes even without shmem!
        np_st = cl.psql(
            "SELECT index_name || '|' || state FROM pg_cuvs_ivfflat_cosine_recovery_status() "
            "WHERE index_name = 'public.idx_np_pre';"
        )
        assert np_st == "public.idx_np_pre|contaminated", np_st

        np_out = cl.psql(
            "LOAD 'pg_cuvs'; SET enable_seqscan = off; SET ivfflat.probes = 2; "
            "SELECT string_agg(id::text, ',') FROM (SELECT id FROM public.np_t ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10) s;"
        )
        assert "1,2,3,4,5,6" in np_out, np_out
        cl.stop()

        o.install_so(hooks_so)
        cl.set_conf({"shared_preload_libraries": "'pg_cuvs'", "cuvs.ivfflat_cosine_auto_recover": "on"})
        cl.start()
        rc_iso, out_iso = cl.psql(
            "SET cuvs.test_ivfflat_hook_inject_error = on; "
            "SET enable_seqscan = off; SET ivfflat.probes = 2; "
            "SELECT count(*) FROM public.np_t; "
            "EXPLAIN (COSTS OFF) SELECT id FROM public.np_t ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10; "
            "SELECT string_agg(id::text, ',') FROM (SELECT id FROM public.np_t ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10) s;",
            check=False,
        )
        assert rc_iso == 0 and out_iso.count("WARNING:") == 1, out_iso
        assert "Seq Scan" in out_iso and "Index Scan" not in out_iso and "1,2,3,4,5,6" in out_iso, out_iso
        return {"nopreload_warning_listed_index": True, "nopreload_status_visible": np_st,
                "hook_error_isolated_exact": True, "hook_error_warning_count": out_iso.count("WARNING:")}
    finally:
        cl.stop("immediate")


def run_s7_ddl_lockscope_race_and_guards(o: PgOverlay, root: Path, user: str, hooks_so: Path,
                                         daemon_sock: Path, idx_dir: Path, port: int) -> dict:
    """S7: Non-blocking REINDEX lock scope, all rewrite/rebuild DDLs (VACUUM FULL, CLUSTER,
    TRUNCATE, rewriting ALTER TABLE, REINDEX CONCURRENTLY swap window, PG 19 REPACK),
    contaminated VACUUM FULL/CLUSTER cleanup, rolled-back REINDEX, REINDEX SCHEMA +
    concurrent SET TABLESPACE/SET SCHEMA race, post-hook error isolation, and
    unrecognized metapage format fail-closed guard."""
    cl = PgCluster(o, root, "s7", port, user, daemon_sock, idx_dir)
    ts_dir = root / "ts_s7"
    ts_dir.mkdir()
    res = {}
    pg_major = int(o.pg_version.split()[1].split(".")[0])
    try:
        o.install_so(hooks_so)
        cl.initdb("shared_preload_libraries = 'pg_cuvs'\ncuvs.ivfflat_cosine_auto_recover = on")
        cl.start()
        cl.psql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs VERSION '0.9.6';")
        cl.psql(f"CREATE TABLESPACE ts_s7 LOCATION '{ts_dir}';")

        # 1. REINDEX lock scope: unrelated REINDEX INDEX must NOT block on AccessExclusiveLock held on a cosine IVFFlat index
        cl.psql("""
            CREATE TABLE public.t_lock_cos (id int PRIMARY KEY, v vector(4));
            INSERT INTO public.t_lock_cos VALUES (1,'[0.01,0.001,0,0]'),(2,'[0.5,0.1,0,0]');
            CREATE INDEX idx_lock_cos ON public.t_lock_cos USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
            CREATE TABLE public.t_lock_other (id int PRIMARY KEY, x int, v vector(4));
            INSERT INTO public.t_lock_other VALUES (1,10,'[0.01,0.001,0,0]'),(2,20,'[0.5,0.1,0,0]');
            CREATE INDEX idx_lock_btree ON public.t_lock_other (x);
            CREATE INDEX idx_lock_cos2 ON public.t_lock_other USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
        """)
        holder = subprocess.Popen(
            [str(o.bin / "psql"), "-X", "-h", str(cl.sock), "-p", str(cl.port), "-U", user, "-d", "postgres"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        )
        try:
            holder.stdin.write("BEGIN; LOCK TABLE public.t_lock_cos IN ACCESS EXCLUSIVE MODE; REINDEX INDEX public.idx_lock_cos; SELECT 'LOCKED';\n")
            holder.stdin.flush()
            while True:
                line = holder.stdout.readline()
                if "LOCKED" in line or not line:
                    break
            rc_b, out_b = cl.psql("SET lock_timeout = '500ms'; REINDEX INDEX public.idx_lock_btree;", check=False)
            assert rc_b == 0, f"REINDEX on unrelated btree blocked: {out_b}"
            rc_c, out_c = cl.psql("SET lock_timeout = '500ms'; REINDEX INDEX public.idx_lock_cos2;", check=False)
            assert rc_c == 0, f"REINDEX on unrelated cosine IVFFlat blocked: {out_c}"
            assert cl.explain_uses("SELECT id FROM public.t_lock_other ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan")
        finally:
            try:
                holder.stdin.write("ROLLBACK;\n\\q\n")
                holder.stdin.flush()
            except Exception:
                pass
            holder.wait(timeout=5)
        res["reindex_nonblocking_scope"] = True

        # 2. All rewrite/rebuild DDLs on healthy cosine IVFFlat index -> immediate Index Scan, excluded_plans = 0
        cl.psql("""
            CREATE TABLE public.t_ddl (id int PRIMARY KEY, pad int DEFAULT 1, v vector(4));
            INSERT INTO public.t_ddl VALUES
                (1,1,'[0.01,0.001,0,0]'), (2,2,'[0.5,0.1,0,0]'),
                (3,3,'[100,100,0,0]'), (4,4,'[-1,0,0,0]');
            CREATE INDEX idx_ddl ON public.t_ddl USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
        """)
        ddl_checks = {}
        for label, stmt in [
            ("vacuum_full", "VACUUM FULL public.t_ddl;"),
            ("cluster", "CLUSTER public.t_ddl USING t_ddl_pkey;"),
            ("truncate", "TRUNCATE public.t_ddl; INSERT INTO public.t_ddl VALUES (1,1,'[0.01,0.001,0,0]'),(2,2,'[0.5,0.1,0,0]'),(3,3,'[100,100,0,0]'),(4,4,'[-1,0,0,0]');"),
            ("alter_unlogged", "ALTER TABLE public.t_ddl SET UNLOGGED;"),
            ("alter_logged", "ALTER TABLE public.t_ddl SET LOGGED;"),
            ("alter_col_rewrite", "ALTER TABLE public.t_ddl ALTER COLUMN pad TYPE bigint;"),
            ("alter_vec_type", "ALTER TABLE public.t_ddl ALTER COLUMN v TYPE vector(4);"),
        ]:
            rel_before = cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_ddl'::regclass;")
            cl.psql(stmt)
            rel_after = cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_ddl'::regclass;")
            assert cl.explain_uses("SELECT id FROM public.t_ddl ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan"), label
            assert cl.query_ids("public.t_ddl", "v", "vector") == "1,2,3,4", label
            excl = cl.psql(
                "SELECT COALESCE(sum(excluded_plans), 0) FROM pg_cuvs_ivfflat_cosine_recovery_status() "
                "WHERE index_name = 'public.idx_ddl';"
            )
            assert excl == "0", f"{label}: excluded_plans={excl}"
            ddl_checks[label] = f"{rel_before}->{rel_after}"

        if pg_major >= 19:
            for label, stmt in [
                ("repack", "REPACK public.t_ddl;"),
                ("repack_concurrently", "REPACK (CONCURRENTLY) public.t_ddl;"),
            ]:
                rel_before = cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_ddl'::regclass;")
                cl.psql(stmt)
                rel_after = cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 'public.idx_ddl'::regclass;")
                assert cl.explain_uses("SELECT id FROM public.t_ddl ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan"), label
                assert cl.query_ids("public.t_ddl", "v", "vector") == "1,2,3,4", label
                excl = cl.psql(
                    "SELECT COALESCE(sum(excluded_plans), 0) FROM pg_cuvs_ivfflat_cosine_recovery_status() "
                    "WHERE index_name = 'public.idx_ddl';"
                )
                assert excl == "0", f"{label}: excluded_plans={excl}"
                ddl_checks[label] = f"{rel_before}->{rel_after}"

        # 3. REINDEX CONCURRENTLY swap window (WaitForLockers paused) -> ZERO exclusion window!
        cl.psql("""
            CREATE TABLE public.t_rc_win (id int PRIMARY KEY, v vector(4));
            INSERT INTO public.t_rc_win VALUES
                (1,'[0.01,0.001,0,0]'), (2,'[0.5,0.1,0,0]'),
                (3,'[100,100,0,0]'), (4,'[-1,0,0,0]');
            CREATE INDEX idx_rc_win ON public.t_rc_win USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
        """)
        old_rc_oid = cl.psql("SELECT oid FROM pg_class WHERE relname = 'idx_rc_win';")
        snap_holder = subprocess.Popen(
            [str(o.bin / "psql"), "-X", "-h", str(cl.sock), "-p", str(cl.port), "-U", user, "-d", "postgres"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        )
        rc_proc = None
        try:
            snap_holder.stdin.write("BEGIN; LOCK TABLE public.t_rc_win IN ACCESS SHARE MODE; SELECT 'SNAP_READY';\n")
            snap_holder.stdin.flush()
            while True:
                ln = snap_holder.stdout.readline()
                if "SNAP_READY" in ln or not ln:
                    break
            rc_proc = subprocess.Popen(
                [str(o.bin / "psql"), "-X", "-v", "ON_ERROR_STOP=1",
                 "-h", str(cl.sock), "-p", str(cl.port), "-U", user, "-d", "postgres",
                 "-c", "REINDEX INDEX CONCURRENTLY public.idx_rc_win;"],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
            )
            deadline = time.monotonic() + 15.0
            swapped = False
            cur_oid = old_rc_oid
            while time.monotonic() < deadline:
                cur_oid = cl.psql("SELECT oid FROM pg_class WHERE relname = 'idx_rc_win';")
                ccold = cl.psql("SELECT count(*) FROM pg_class WHERE relname LIKE 'idx_rc_win_ccold%';")
                if cur_oid != old_rc_oid and ccold == "1":
                    swapped = True
                    break
                time.sleep(0.05)
            assert swapped, "REINDEX CONCURRENTLY did not reach post-swap WaitForLockers window"
            assert cl.explain_uses("SELECT id FROM public.t_rc_win ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan")
            assert cl.query_ids("public.t_rc_win", "v", "vector") == "1,2,3,4"
            rc_excl = cl.psql(
                "SELECT COALESCE(sum(excluded_plans), 0) FROM pg_cuvs_ivfflat_cosine_recovery_status() "
                "WHERE index_name = 'public.idx_rc_win';"
            )
            assert rc_excl == "0", f"REINDEX CONCURRENTLY post-swap excluded_plans={rc_excl}"
            ddl_checks["reindex_concurrently_post_swap_window"] = f"{old_rc_oid}->{cur_oid} (excluded=0)"
        finally:
            try:
                snap_holder.stdin.write("COMMIT;\n\\q\n")
                snap_holder.stdin.flush()
            except Exception:
                pass
            snap_holder.wait(timeout=5)
            if rc_proc:
                out_rc, _ = rc_proc.communicate(timeout=15)
                assert rc_proc.returncode == 0, out_rc
        res["ddl_checks"] = ddl_checks

        # 4. Contaminated index rebuilt via VACUUM FULL & CLUSTER becomes legitimately clean immediately!
        seed_contaminated_table(cl, "public.t_contam_vf", "idx_contam_vf")
        seed_contaminated_table(cl, "public.t_contam_cl", "idx_contam_cl")
        seed_contaminated_table(cl, "public.t_contam_rb", "idx_contam_rb")
        cl.psql("SELECT pg_cuvs_init_ivfflat_cosine_audit();")
        assert cl.psql("SELECT needs_reindex FROM pg_cuvs_audit_ivfflat_cosine('public.idx_contam_vf'::regclass);") == "t"
        assert cl.psql("SELECT needs_reindex FROM pg_cuvs_audit_ivfflat_cosine('public.idx_contam_cl'::regclass);") == "t"

        cl.psql("VACUUM FULL public.t_contam_vf;")
        assert cl.explain_uses("SELECT id FROM public.t_contam_vf ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan")
        assert cl.query_ids("public.t_contam_vf", "v", "vector") == "1,2,3,4"
        assert cl.psql("SELECT needs_reindex FROM pg_cuvs_audit_ivfflat_cosine('public.idx_contam_vf'::regclass);") == "f"

        cl.psql("CLUSTER public.t_contam_cl USING t_contam_cl_pkey;")
        assert cl.explain_uses("SELECT id FROM public.t_contam_cl ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Index Scan")
        assert cl.query_ids("public.t_contam_cl", "v", "vector") == "1,2,3,4"
        assert cl.psql("SELECT needs_reindex FROM pg_cuvs_audit_ivfflat_cosine('public.idx_contam_cl'::regclass);") == "f"

        # Rolled-back REINDEX on contaminated index MUST keep it contaminated/excluded!
        cl.psql("BEGIN; REINDEX INDEX public.idx_contam_rb; ROLLBACK;")
        rel_rb = cl.hold_lock("public.t_contam_rb")
        try:
            assert cl.explain_uses("SELECT id FROM public.t_contam_rb ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Seq Scan")
            assert cl.query_ids("public.t_contam_rb", "v", "vector") == "1,2,3,4,5,6"
        finally:
            rel_rb()
        cl.wait_state("idx_contam_rb", "recovered", timeout_s=15.0)
        res["contaminated_vacuum_full_and_cluster_clean"] = True
        res["rolled_back_reindex_stays_contaminated"] = True

        # 5. REINDEX SCHEMA + concurrent SET TABLESPACE / SET SCHEMA on an unindexed contaminated index
        cl.psql("CREATE SCHEMA s_race; CREATE SCHEMA s_other;")
        seed_contaminated_table(cl, "s_other.t_skip", "idx_skip")
        cl.psql("""
            CREATE TABLE s_race.t_bob (id int PRIMARY KEY, v vector(4));
            INSERT INTO s_race.t_bob VALUES (1,'[0.01,0.001,0,0]'),(2,'[0.5,0.1,0,0]');
            CREATE INDEX idx_bob ON s_race.t_bob USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
            SELECT pg_cuvs_init_ivfflat_cosine_audit();
        """)
        skip_old_rn = cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 's_other.idx_skip'::regclass;")
        bob_lock = subprocess.Popen(
            [str(o.bin / "psql"), "-X", "-h", str(cl.sock), "-p", str(cl.port), "-U", user, "-d", "postgres"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        )
        bob_proc = None
        try:
            bob_lock.stdin.write("BEGIN; LOCK TABLE s_race.t_bob IN EXCLUSIVE MODE; SELECT 'BOB_LOCKED';\n")
            bob_lock.stdin.flush()
            while True:
                ln = bob_lock.stdout.readline()
                if "BOB_LOCKED" in ln or not ln:
                    break
            bob_proc = subprocess.Popen(
                [str(o.bin / "psql"), "-X", "-h", str(cl.sock), "-p", str(cl.port), "-U", user, "-d", "postgres",
                 "-c", "REINDEX SCHEMA s_race;"],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
            )
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline:
                if cl.psql("SELECT count(*) FROM pg_locks WHERE relation = 's_race.t_bob'::regclass AND NOT granted;") != "0":
                    break
                time.sleep(0.05)
            else:
                raise AssertionError("REINDEX SCHEMA did not block on s_race.t_bob")
            cl.psql(
                "ALTER INDEX s_other.idx_skip SET TABLESPACE ts_s7; "
                "ALTER TABLE s_other.t_skip SET SCHEMA s_race;"
            )
        finally:
            try:
                bob_lock.stdin.write("ROLLBACK;\n\\q\n")
                bob_lock.stdin.flush()
            except Exception:
                pass
            bob_lock.wait(timeout=5)
            if bob_proc:
                bob_out, _ = bob_proc.communicate(timeout=15)
                assert bob_proc.returncode == 0, bob_out

        skip_new_rn = cl.psql("SELECT relfilenode FROM pg_class WHERE oid = 's_race.idx_skip'::regclass;")
        assert skip_new_rn != skip_old_rn, f"SET TABLESPACE did not change relfilenode: {skip_old_rn}"
        skip_st = cl.psql("SELECT status, relfilenode FROM pg_cuvs_ivfflat_cosine_state WHERE index_oid = 's_race.idx_skip'::regclass;")
        assert skip_st == f"contaminated|{skip_old_rn}", f"RACE BUG: skipped idx_skip state={skip_st}"
        assert cl.psql("SELECT status FROM pg_cuvs_ivfflat_cosine_state WHERE index_oid = 's_race.idx_bob'::regclass;") == "clean"
        rel_skip = cl.hold_lock("s_race.t_skip")
        try:
            assert cl.explain_uses("SELECT id FROM s_race.t_skip ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10", "Seq Scan")
            assert cl.query_ids("s_race.t_skip", "v", "vector") == "1,2,3,4,5,6"
        finally:
            rel_skip()
        cl.wait_state("idx_skip", "recovered", timeout_s=15.0)
        res["reindex_schema_skip_tablespace_race_safe"] = True

        # 6. Post-hook error isolation: injected error MUST NOT fail CREATE INDEX; index stays UNKNOWN (fail-closed) then bg-audited clean!
        cl.psql("""
            CREATE TABLE public.t_post_err (id int PRIMARY KEY, v vector(4));
            INSERT INTO public.t_post_err VALUES (1,'[0.01,0.001,0,0]'),(2,'[0.5,0.1,0,0]');
        """)
        rc_pe, out_pe = cl.psql(
            "SET cuvs.test_ivfflat_post_hook_inject_error = on; "
            "CREATE INDEX idx_post_err ON public.t_post_err USING ivfflat (v vector_cosine_ops) WITH (lists = 1);",
            check=False,
        )
        assert rc_pe == 0 and "WARNING:" in out_pe and "injected post-hook" in out_pe, out_pe
        assert cl.psql("SELECT count(*) FROM pg_cuvs_ivfflat_cosine_state WHERE index_oid = 'public.idx_post_err'::regclass;") == "0"
        assert cl.explain_uses("SELECT id FROM public.t_post_err ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Seq Scan")
        cl.wait_state("idx_post_err", "clean", timeout_s=15.0)
        assert cl.explain_uses("SELECT id FROM public.t_post_err ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Index Scan")
        # DROP INDEX CONCURRENTLY on a tracked cosine IVFFlat index MUST succeed (OAT_DROP must not assign XID)
        post_err_oid = cl.psql("SELECT 'public.idx_post_err'::regclass::oid;")
        cl.psql("DROP INDEX CONCURRENTLY public.idx_post_err;")
        assert cl.psql(f"SELECT count(*) FROM pg_cuvs_ivfflat_cosine_state WHERE index_oid = {post_err_oid};") == "0"
        res["post_hook_error_isolated_fail_closed"] = True
        res["drop_index_concurrently_cleans_state"] = True

        # 7. Unrecognized metapage format -> UNKNOWN/failed/excluded (NEVER clean, even under bg audit!)
        cl.psql("""
            CREATE TABLE public.t_meta (id int PRIMARY KEY, v vector(4));
            INSERT INTO public.t_meta VALUES (1,'[0.01,0.001,0,0]'),(2,'[0.5,0.1,0,0]');
            CREATE INDEX idx_meta ON public.t_meta USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
        """)
        cl.psql("ALTER SYSTEM SET cuvs.test_ivfflat_fake_meta_version = 99;")
        cl.psql("SELECT pg_reload_conf();")
        rc_m, out_m = cl.psql(
            "SELECT needs_reindex FROM pg_cuvs_audit_ivfflat_cosine('public.idx_meta'::regclass); "
            "SELECT pg_cuvs_init_ivfflat_cosine_audit(); "
            "SELECT action FROM pg_cuvs_recover_ivfflat_cosine('public.idx_meta'::regclass);",
            check=False,
        )
        assert rc_m == 0 and "unrecognized metapage" in out_m and "\nt\n" in ("\n" + out_m + "\n") and "skipped" in out_m, out_m
        assert cl.psql("SELECT count(*) FROM pg_cuvs_ivfflat_cosine_state WHERE index_oid = 'public.idx_meta'::regclass;") == "0"
        assert cl.explain_uses("SELECT id FROM public.t_meta ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Seq Scan")
        meta_bg = cl.wait_state("idx_meta", "failed", timeout_s=15.0)
        assert "unrecognized IVFFlat metapage format" in meta_bg, meta_bg
        assert cl.explain_uses("SELECT id FROM public.t_meta ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 5", "Seq Scan")
        cl.psql("ALTER SYSTEM RESET cuvs.test_ivfflat_fake_meta_version;")
        cl.psql("SELECT pg_reload_conf();")
        res["unrecognized_metapage_fail_closed"] = True

        return res
    finally:
        cl.stop("immediate")


def run_s8_worker_operational_guards(o: PgOverlay, root: Path, user: str, hooks_so: Path,
                                     daemon_sock: Path, idx_dir: Path, port: int) -> dict:
    """S8: Unit B operational guards:
    - Concurrency cap (cuvs.ivfflat_cosine_max_workers)
    - Snapshot-free batched background audit (backend_xmin IS NULL while auditing)
    - Non-FORCE DROP DATABASE & CREATE DATABASE ... TEMPLATE do not block on active workers
    - Exact _ccnew matching (unrelated shorter-prefix idx_ccnew5 preserved when idx_emb cleans up)
    """
    cl = PgCluster(o, root, "s8", port, user, daemon_sock, idx_dir)
    res = {}
    try:
        o.install_so(hooks_so)
        cl.initdb(
            "shared_preload_libraries = 'pg_cuvs'\n"
            "cuvs.ivfflat_cosine_auto_recover = on\n"
            "cuvs.ivfflat_cosine_max_workers = 1\n"
            "cuvs.test_ivfflat_recover_retry_ms = 150\n"
            "cuvs.test_ivfflat_audit_delay_ms = 900"
        )
        cl.start()
        cl.psql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs VERSION '0.9.6';")

        # 1. Concurrency cap (max_workers = 1) + snapshot-free audit check (backend_xmin IS NULL)
        for i in (1, 2, 3):
            cl.psql(f"""
                CREATE TABLE public.t_cap_{i} (id int PRIMARY KEY, v vector(4));
                INSERT INTO public.t_cap_{i} VALUES (1,'[1,0,0,0]'),(2,'[0,1,0,0]');
                CREATE INDEX idx_cap_{i} ON public.t_cap_{i} USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
            """)
        cl.psql("DELETE FROM pg_cuvs_ivfflat_cosine_state WHERE index_oid IN ('public.idx_cap_1'::regclass, 'public.idx_cap_2'::regclass, 'public.idx_cap_3'::regclass);")
        cl.stop()
        cl.start()

        # Trigger all 3 unknown indexes immediately; only 1 may enter auditing concurrently!
        for i in (1, 2, 3):
            assert cl.explain_uses(f"SELECT id FROM public.t_cap_{i} ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 2", "Seq Scan")
        active_cnt = int(cl.psql(
            "SELECT count(*) FROM pg_cuvs_ivfflat_cosine_recovery_status() "
            "WHERE index_name LIKE 'public.idx_cap_%' AND state IN ('auditing', 'rebuilding');"
        ))
        cap_wait_cnt = int(cl.psql(
            "SELECT count(*) FROM pg_cuvs_ivfflat_cosine_recovery_status() "
            "WHERE index_name LIKE 'public.idx_cap_%' AND state = 'unknown' AND last_error LIKE '%concurrency cap%';"
        ))
        assert active_cnt <= 1, f"concurrency cap violated: active_cnt={active_cnt}"
        assert cap_wait_cnt >= 2, f"expected >=2 indexes queued at cap: cap_wait_cnt={cap_wait_cnt}"

        # Verify background audit worker holds NO ActiveSnapshot (backend_xmin IS NULL) during batch delay!
        deadline = time.monotonic() + 5.0
        worker_xmin_checked = False
        while time.monotonic() < deadline:
            wrow = cl.psql(
                "SELECT count(*) || '|' || count(backend_xmin) "
                "FROM pg_stat_activity WHERE backend_type = 'pg_cuvs ivfflat cosine recover';"
            )
            wcnt, wxmin = [int(x) for x in wrow.split("|")]
            if wcnt >= 1:
                assert wcnt <= 1, f"too many concurrent bgworkers: {wcnt}"
                assert wxmin == 0, f"audit worker held snapshot xmin: {wrow}"
                worker_xmin_checked = True
                break
            time.sleep(0.05)
        assert worker_xmin_checked, "did not observe active audit worker"

        # Disable delay and verify all 3 eventually complete audit and return to Index Scan
        cl.psql("ALTER SYSTEM SET cuvs.test_ivfflat_audit_delay_ms = 0;")
        cl.psql("SELECT pg_reload_conf();")
        cl.wait_state("idx_cap_1", "clean", timeout_s=15.0)
        for i in (2, 3):
            deadline = time.monotonic() + 15.0
            while time.monotonic() < deadline:
                if cl.explain_uses(f"SELECT id FROM public.t_cap_{i} ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 2", "Index Scan"):
                    break
                time.sleep(0.2)
            else:
                raise AssertionError(f"idx_cap_{i} did not return to Index Scan after cap freed")
        res["concurrency_cap_and_snapshot_free_audit"] = {
            "observed_active": active_cnt, "observed_capped_waiting": cap_wait_cnt,
            "worker_backend_xmin_null": True, "all_recovered_clean": True,
        }

        # 2. Non-FORCE CREATE DATABASE ... TEMPLATE and DROP DATABASE do not block on active worker
        cl.psql("CREATE DATABASE db_drop_bg;")
        cl.psql("""
            CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs VERSION '0.9.6';
            CREATE TABLE public.t_dbg (id int PRIMARY KEY, v vector(4));
            INSERT INTO public.t_dbg VALUES (1,'[1,0,0,0]'),(2,'[0,1,0,0]');
            CREATE INDEX idx_dbg ON public.t_dbg USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
            DELETE FROM pg_cuvs_ivfflat_cosine_state WHERE index_oid = 'public.idx_dbg'::regclass;
        """, db="db_drop_bg")
        cl.psql("ALTER SYSTEM SET cuvs.test_ivfflat_audit_delay_ms = 15000;")
        cl.stop()
        cl.start()

        assert cl.explain_uses("SELECT id FROM public.t_dbg ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 2", "Seq Scan", db="db_drop_bg")
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if cl.psql("SELECT count(*) FROM pg_stat_activity WHERE datname = 'db_drop_bg' AND backend_type = 'pg_cuvs ivfflat cosine recover';") == "1":
                break
            time.sleep(0.05)
        else:
            raise AssertionError("background audit worker did not attach to db_drop_bg")

        # Non-FORCE CREATE DATABASE ... TEMPLATE db_drop_bg MUST terminate worker & succeed quickly!
        t0 = time.monotonic()
        cl.psql("CREATE DATABASE db_drop_clone TEMPLATE db_drop_bg;")
        t_tpl = time.monotonic() - t0
        assert t_tpl < 5.0, f"CREATE DATABASE TEMPLATE blocked too long: {t_tpl:.2f}s"

        # Re-trigger worker on db_drop_bg, then run non-FORCE DROP DATABASE db_drop_bg!
        time.sleep(0.25)
        assert cl.explain_uses("SELECT id FROM public.t_dbg ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 2", "Seq Scan", db="db_drop_bg")
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if cl.psql("SELECT count(*) FROM pg_stat_activity WHERE datname = 'db_drop_bg' AND backend_type = 'pg_cuvs ivfflat cosine recover';") == "1":
                break
            time.sleep(0.05)
        else:
            raise AssertionError("background audit worker did not re-attach to db_drop_bg")

        db_drop_oid = cl.psql("SELECT oid FROM pg_database WHERE datname = 'db_drop_bg';")
        t1 = time.monotonic()
        cl.psql("DROP DATABASE db_drop_bg;")
        t_drop = time.monotonic() - t1
        assert t_drop < 5.0, f"DROP DATABASE blocked too long: {t_drop:.2f}s"
        rem_slots = cl.psql(f"SELECT count(*) FROM pg_cuvs_ivfflat_cosine_recovery_status() WHERE db_oid = {db_drop_oid};")
        assert rem_slots == "0", f"stale shmem slots left after DROP DATABASE: {rem_slots}"
        cl.psql("DROP DATABASE db_drop_clone;")
        cl.psql("ALTER SYSTEM SET cuvs.test_ivfflat_audit_delay_ms = 0;")
        cl.psql("SELECT pg_reload_conf();")
        res["nonblocking_drop_and_template_db"] = {
            "template_db_secs": round(t_tpl, 3), "drop_db_secs": round(t_drop, 3), "stale_slots_after_drop": 0,
        }

        # 3. Exact _ccnew matching: unrelated invalid IVFFlat index 'idx_ccnew5' (prefix 'idx' of 'idx_emb')
        #    MUST NOT be dropped when idx_emb cleans up its own leftover idx_emb_ccnew*!
        cl.psql("ALTER SYSTEM SET cuvs.ivfflat_cosine_max_workers = 2;")
        cl.psql("SELECT pg_reload_conf();")
        seed_contaminated_table(cl, "public.t_cc_exact", "idx_emb")
        cl.psql("SELECT pg_cuvs_init_ivfflat_cosine_audit();")

        # Interrupt first rebuild mid-flight (leaving idx_emb_ccnew* + rebuild_in_progress=true, pre_invalids='{}')
        rel = cl.hold_lock("public.t_cc_exact")
        try:
            assert cl.query_ids("public.t_cc_exact", "v", "vector") == "1,2,3,4,5,6"
            wpid, _ = wait_for_ccnew_and_worker(cl, "idx_emb")
            cl.psql(f"SELECT pg_terminate_backend({wpid});")
            cl.wait_state("idx_emb", "failed", timeout_s=10.0)
        finally:
            rel()

        # Now create an unrelated invalid IVFFlat index named 'idx_ccnew5' on the SAME table
        # (NOT in pre_invalids!) before the retry worker runs ivf_cleanup_own_ccnew("idx_emb")!
        cl.psql("""
            CREATE INDEX idx_ccnew5 ON public.t_cc_exact USING ivfflat (v vector_cosine_ops) WITH (lists = 1);
            UPDATE pg_index SET indisvalid = false WHERE indexrelid = 'public.idx_ccnew5'::regclass;
        """)
        assert cl.psql("SELECT count(*) FROM pg_class WHERE relname LIKE 'idx_emb_ccnew%';") == "1"
        assert cl.psql("SELECT count(*) FROM pg_class WHERE relname = 'idx_ccnew5';") == "1"

        time.sleep(0.25)
        assert cl.query_ids("public.t_cc_exact", "v", "vector") == "1,2,3,4,5,6"
        cl.wait_state("idx_emb", "recovered", timeout_s=15.0)

        assert cl.psql("SELECT count(*) FROM pg_class WHERE relname LIKE 'idx_emb_ccnew%';") == "0"
        assert cl.psql("SELECT count(*) FROM pg_class WHERE relname = 'idx_ccnew5';") == "1", "BUG: unrelated idx_ccnew5 was dropped!"
        res["exact_ccnew_match_preserved_idx_ccnew5"] = True

        return res
    finally:
        cl.stop("immediate")


def main():
    ap = argparse.ArgumentParser()
    repo = Path(__file__).resolve().parents[2]
    ap.add_argument("--pg-bin", required=True)
    ap.add_argument("--prod-so", required=True)
    ap.add_argument("--hooks-so", required=True)
    ap.add_argument("--daemon-bin", required=True)
    ap.add_argument("--sql-dir", default=str(repo / "sql"))
    ap.add_argument("--control", default=str(repo / "pg_cuvs.control"))
    ap.add_argument("--user", default=os.environ.get("USER", "postgres"))
    ap.add_argument("--base-port", type=int, default=55450)
    ap.add_argument("--output", default="")
    args = ap.parse_args()

    root = Path(tempfile.mkdtemp(prefix="pgcuvs-ivf-autorec-"))
    idx_dir = root / "cuvs_indexes"
    daemon_sock = root / "cuvs.sock"
    d_log = root / "daemon.log"
    daemon_proc = None
    try:
        idx_dir.mkdir(parents=True)
        overlay = PgOverlay(root / "overlay", Path(args.pg_bin), Path(args.sql_dir), Path(args.control))
        d_fh = d_log.open("w")
        daemon_proc = subprocess.Popen(
            [str(Path(args.daemon_bin).resolve()), "--socket", str(daemon_sock),
             "--index-dir", str(idx_dir), "--max-vram-mb", "4096"],
            stdout=d_fh, stderr=subprocess.STDOUT,
        )
        for _ in range(50):
            if daemon_sock.exists():
                break
            time.sleep(0.1)
        if not daemon_sock.exists():
            raise RuntimeError(f"daemon failed to start:\n{d_log.read_text()}")

        prod_so = Path(args.prod_so).resolve()
        hooks_so = Path(args.hooks_so).resolve()

        report = {
            "mode": "unit_b_full",
            "pg_version": overlay.pg_version,
            "S1_core_and_sparse": run_s1_core_and_sparse(
                overlay, root, args.user, prod_so, hooks_so, daemon_sock, idx_dir, args.base_port),
            "S2_tablespace_upgrade_dump_unknown": run_s2_tablespace_upgrade_dump_unknown(
                overlay, root, args.user, prod_so, hooks_so, daemon_sock, idx_dir, args.base_port + 2),
            "S3_fail_cancel_term_crash_retry": run_s3_fail_cancel_term_crash_retry(
                overlay, root, args.user, hooks_so, daemon_sock, idx_dir, args.base_port + 20),
            "S4_partitions_cache_multidb_temp": run_s4_partitions_cache_multidb_temp(
                overlay, root, args.user, prod_so, hooks_so, daemon_sock, idx_dir, args.base_port + 22),
            "S5_standby": run_s5_standby(
                overlay, root, args.user, prod_so, hooks_so, daemon_sock, idx_dir, args.base_port + 24),
            "S6_nopreload_and_error_iso": run_s6_nopreload_and_error_iso(
                overlay, root, args.user, prod_so, hooks_so, daemon_sock, idx_dir, args.base_port + 27),
            "S7_ddl_lockscope_race_and_guards": run_s7_ddl_lockscope_race_and_guards(
                overlay, root, args.user, hooks_so, daemon_sock, idx_dir, args.base_port + 30),
            "S8_worker_operational_guards": run_s8_worker_operational_guards(
                overlay, root, args.user, hooks_so, daemon_sock, idx_dir, args.base_port + 34),
            "verdict": "PASS",
        }
        print(json.dumps(report, indent=2))
        if args.output:
            Path(args.output).write_text(json.dumps(report, indent=2) + "\n")
    finally:
        if daemon_proc and daemon_proc.poll() is None:
            daemon_proc.terminate()
            try:
                daemon_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                daemon_proc.kill()
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    main()
