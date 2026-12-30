#!/usr/bin/env python3
"""Verify TRUNCATE write-policy behavior across:
  1. On-demand loading (shared_preload_libraries='') — B2 false negatives
     (DO / PL/pgSQL fn / SQL fn / CALL proc / partition / CASCADE TRUNCATE)
     and false positives (BEFORE TRUNCATE trigger running empty CREATE INDEX /
     REINDEX / ALTER rewrite / CLUSTER, empty sharded CREATE INDEX, new empty
     partition, AFTER TRUNCATE REINDEX, track_activities=off SET TABLESPACE +
     REINDEX), plus B1 rollback/commit without preload.
  2. Two-phase commit (PREPARE TRANSACTION -> ROLLBACK PREPARED / COMMIT PREPARED)
     for B1 (ALTER TABLE SET TABLESPACE + TRUNCATE) on IVF-PQ and sharded CAGRA.
  3. Immediate crash recovery (pg_ctl -m immediate) for B1 uncommitted vs
     committed TRUNCATE (permanent and UNLOGGED).

Run inside the CPU shim container (after `make install` and with the shim daemon
running at SOCK, index_dir IDX):

    python3 -I test/truncate_write_ondemand.py /tmp/.s.pg_cuvs /tmp/cuvs_indexes [pf:1|0]
"""
import os
import random
import shutil
import subprocess
import sys
import tempfile

SOCK = sys.argv[1] if len(sys.argv) > 1 else "/tmp/.s.pg_cuvs"
IDX = sys.argv[2] if len(sys.argv) > 2 else "/tmp/cuvs_indexes"
PF = sys.argv[3] if len(sys.argv) > 3 else "1"
PG = (
    subprocess.check_output([shutil.which("pg_config") or "pg_config", "--bindir"], text=True).strip()
    if shutil.which("pg_config")
    else "/usr/lib/postgresql/16/bin"
)


def as_pg(cmd):
    return ["runuser", "-u", "postgres", "--"] + cmd


def run_cmd(cmd, **kw):
    r = subprocess.run(cmd, text=True, capture_output=True, **kw)
    if r.returncode != 0:
        raise RuntimeError(f"cmd failed ({r.returncode}): {cmd}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")
    return r


class Cluster:
    def __init__(self, root, preload="", port=5444):
        self.root = root
        self.data = os.path.join(root, "data")
        self.ts = os.path.join(root, "ts")
        self.sockdir = os.path.join(root, "sock")
        self.log = os.path.join(root, "pg.log")
        self.port = port
        self.preload = preload
        for d in (self.data, self.ts, self.sockdir):
            os.makedirs(d, exist_ok=True)
        run_cmd(["chown", "-R", "postgres:postgres", root])
        os.chmod(self.data, 0o700)
        os.chmod(self.ts, 0o700)
        run_cmd(as_pg([f"{PG}/initdb", "-D", self.data, "--auth=trust", "--no-locale"]))
        # The daemon keys builds by (database oid, index oid) and keeps them after this
        # throw-away cluster is gone. A fresh initdb always hands out the same OIDs, so a second run
        # (or the CI cluster's indexes) would collide with them: BUILD failed (status 6). Start
        # every run in its own OID range.
        run_cmd(as_pg([f"{PG}/pg_resetwal", "-D", self.data, "-o",
                       str(random.randint(2_000_000, 3_000_000_000))]))
        with open(os.path.join(self.data, "postgresql.conf"), "a", encoding="utf-8") as f:
            f.write(f"listen_addresses = ''\n")
            f.write(f"port = {self.port}\n")
            f.write(f"unix_socket_directories = '{self.sockdir}'\n")
            f.write("max_prepared_transactions = 8\n")
            if self.preload:
                f.write(f"shared_preload_libraries = '{self.preload}'\n")
                f.write(f"cuvs.index_dir = '{IDX}'\n")
                f.write(f"cuvs.socket_path = '{SOCK}'\n")

    def start(self):
        run_cmd(as_pg([f"{PG}/pg_ctl", "-D", self.data, "-l", self.log, "-w", "start"]))

    def drop_all(self):
        """Best effort: drop the tables so the daemon releases this cluster's builds."""
        self.psql("DO $$ DECLARE r record; BEGIN FOR r IN SELECT tablename FROM pg_tables "
                  "WHERE schemaname = 'public' LOOP "
                  "EXECUTE format('DROP TABLE IF EXISTS %I CASCADE', r.tablename); END LOOP; END $$;",
                  check=False)

    def stop(self, mode="fast"):
        subprocess.run(as_pg([f"{PG}/pg_ctl", "-D", self.data, "-m", mode, "-w", "stop"]),
                       text=True, capture_output=True)

    def psql(self, sql, db="postgres", check=True):
        cmd = as_pg([f"{PG}/psql", "-X", "-qAt", "-v", "ON_ERROR_STOP=1",
                     "-h", self.sockdir, "-p", str(self.port), "-d", db])
        r = subprocess.run(cmd, input=sql, text=True, capture_output=True, timeout=120)
        if check and r.returncode != 0:
            raise RuntimeError(f"psql failed:\nSQL: {sql[:200]}\nSTDERR: {r.stderr}")
        return r


# Documented limit (docs/reference.md, "Known limit without shared_preload_libraries"):
# SET TABLESPACE + TRUNCATE + ROLLBACK on a session that has not loaded pg_cuvs yet.
# D1  = sharded index created empty (write lock, no manifest): the lock is lost (unsafe).
# D1b = IVF-PQ index in the refill state: the refill permission is lost (safe, 0A000).
# The expectations below pin the CURRENT behavior of that limit, they are not the contract.
# With the library loaded first (preload, or LOAD 'pg_cuvs') the previous policy is kept.
LIMIT_KINDS = ("d1", "d1b", "d1_sp", "d1b_sp")


def limit_setup(index_dir, suffix):
    out = []
    for kind in LIMIT_KINDS:
        t = f"lim_{kind}{suffix}"
        out.append(f"CREATE TABLE {t} (id int, v vector(4));")
        if kind.startswith("d1b"):
            opt = f",index_dir='{index_dir}'" if index_dir else ""
            out.append(f"INSERT INTO {t} SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;")
            out.append(f"CREATE INDEX {t}_i ON {t} USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2{opt});")
            out.append(f"TRUNCATE {t};")
            out.append(f"INSERT INTO {t} VALUES (1, '[1,0,0,0]');")
        else:
            opt = f" WITH (index_dir='{index_dir}')" if index_dir else ""
            out.append("SET cuvs.shard_count = 2;")
            out.append(f"CREATE INDEX {t}_i ON {t} USING cagra (sr_vec(v) vector_l2_ops){opt};")
            out.append("RESET cuvs.shard_count;")
    return "\n".join(out)


def limit_cases(ts, suffix, kept, prefix_sql=""):
    """(name, action, table, expected) tuples. kept: the library saw the TRUNCATE."""
    bad = "ALTER TABLE {t} SET TABLESPACE %s; TRUNCATE {t};" % ts
    cases = []
    for kind in LIMIT_KINDS:
        t = f"lim_{kind}{suffix}"
        lock_kind = not kind.startswith("d1b")
        expect = ("0A000" if lock_kind else "ALLOW") if kept else ("ALLOW" if lock_kind else "0A000")
        if kind.endswith("_sp"):
            act = f"{prefix_sql}BEGIN; SAVEPOINT s; {bad.format(t=t)} ROLLBACK TO s; COMMIT;"
        else:
            act = f"{prefix_sql}BEGIN; {bad.format(t=t)} ROLLBACK;"
        cases.append((f"{'lim' if not kept else 'lim-kept'}-{kind}{suffix}", act, t, expect))
    return cases


def test_b2_ondemand(root):
    c = Cluster(os.path.join(root, "ondemand"), preload="", port=5445)
    c.start()
    failures = []

    def check(cond, name, detail=""):
        if cond:
            print(f"ok {name}", flush=True)
        else:
            print(f"FAIL {name}: {detail}", flush=True)
            failures.append(f"{name}: {detail}")

    try:
        if PF == "0":
            r = c.psql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;", check=False)
            check(r.returncode != 0 and "PGC_POSTMASTER" in r.stderr,
                  "pf0-ondemand-postmaster-guc", r.stderr.strip())
            return failures

        LIMIT_DDL = limit_setup(IDX, "") + "\n" + limit_setup(IDX, "_x")
        c.psql(f"""
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLESPACE od_ts LOCATION '{c.ts}';
SET cuvs.socket_path = '{SOCK}';
SET cuvs.index_dir = '{IDX}';

CREATE FUNCTION sr_vec(v vector) RETURNS vector LANGUAGE plpgsql IMMUTABLE STRICT
AS $$ BEGIN RETURN v; END $$;

CREATE TABLE t_direct (id int, v vector(4));
CREATE TABLE t_do     (id int, v vector(4));
CREATE TABLE t_plfn   (id int, v vector(4));
CREATE TABLE t_sqlfn  (id int, v vector(4));
CREATE TABLE t_proc   (id int, v vector(4));
CREATE TABLE t_b1_rb  (id int, v vector(4));
CREATE TABLE t_b1_cm  (id int, v vector(4));
CREATE TABLE t_part   (id int, v vector(4)) PARTITION BY RANGE(id);
CREATE TABLE t_part_1 PARTITION OF t_part FOR VALUES FROM (0) TO (1000);
CREATE TABLE t_fk_p   (id int PRIMARY KEY);
CREATE TABLE t_fk_c   (id int REFERENCES t_fk_p(id), v vector(4));
CREATE TABLE t_after  (id int, v vector(4));
CREATE TABLE t_sh_do  (id int, v vector(4));
CREATE TABLE t_sh_b1  (id int, v vector(4));
CREATE TABLE t_sh_emp (id int, v vector(4));
CREATE TABLE t_sh_cc  (id int, v vector(4));

INSERT INTO t_direct SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO t_do     SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO t_plfn   SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO t_sqlfn  SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO t_proc   SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO t_b1_rb  SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO t_b1_cm  SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO t_part   SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO t_fk_p   SELECT g FROM generate_series(1,512) g;
INSERT INTO t_fk_c   SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO t_after  SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO t_sh_do  SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO t_sh_b1  SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;

CREATE INDEX t_direct_i ON t_direct USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE INDEX t_do_i     ON t_do     USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE INDEX t_plfn_i   ON t_plfn   USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE INDEX t_sqlfn_i  ON t_sqlfn  USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE INDEX t_proc_i   ON t_proc   USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE INDEX t_b1_rb_i  ON t_b1_rb  USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE INDEX t_b1_cm_i  ON t_b1_cm  USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE INDEX t_part_i   ON t_part   USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE INDEX t_fk_c_i   ON t_fk_c   USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE INDEX t_after_i  ON t_after  USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');

SET cuvs.shard_count = 2;
CREATE INDEX t_sh_do_i  ON t_sh_do  USING cagra (sr_vec(v) vector_l2_ops) WITH (index_dir='{IDX}');
CREATE INDEX t_sh_b1_i  ON t_sh_b1  USING cagra (sr_vec(v) vector_l2_ops) WITH (index_dir='{IDX}');
RESET cuvs.shard_count;

CREATE FUNCTION fn_trunc_pl() RETURNS void LANGUAGE plpgsql AS $$ BEGIN TRUNCATE t_plfn; END $$;
CREATE FUNCTION fn_trunc_sql() RETURNS void LANGUAGE sql AS $$ TRUNCATE t_sqlfn; $$;
CREATE PROCEDURE proc_trunc() LANGUAGE plpgsql AS $$ BEGIN TRUNCATE t_proc; END $$;

CREATE FUNCTION trig_after_reindex() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    REINDEX INDEX t_after_i;
    RETURN NULL;
END $$;
CREATE TRIGGER tr_after AFTER TRUNCATE ON t_after FOR EACH STATEMENT EXECUTE FUNCTION trig_after_reindex();

CREATE TABLE plain_trig_create (id int);
CREATE TABLE emp_trig_create (id int, v vector(4));
CREATE FUNCTION trig_fn_create() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    CREATE INDEX emp_trig_create_i ON emp_trig_create USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
    RETURN NULL;
END $$;
CREATE TRIGGER tr_create BEFORE TRUNCATE ON plain_trig_create FOR EACH STATEMENT EXECUTE FUNCTION trig_fn_create();

CREATE TABLE plain_trig_reindex (id int);
CREATE TABLE emp_trig_reindex (id int, v vector(4));
CREATE INDEX emp_trig_reindex_i ON emp_trig_reindex USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE FUNCTION trig_fn_reindex() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    REINDEX INDEX emp_trig_reindex_i;
    RETURN NULL;
END $$;
CREATE TRIGGER tr_reindex BEFORE TRUNCATE ON plain_trig_reindex FOR EACH STATEMENT EXECUTE FUNCTION trig_fn_reindex();

CREATE TABLE plain_trig_reindextab (id int);
CREATE TABLE emp_trig_reindextab (id int, v vector(4));
CREATE INDEX emp_trig_reindextab_i ON emp_trig_reindextab USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE FUNCTION trig_fn_reindextab() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    REINDEX TABLE emp_trig_reindextab;
    RETURN NULL;
END $$;
CREATE TRIGGER tr_reindextab BEFORE TRUNCATE ON plain_trig_reindextab FOR EACH STATEMENT EXECUTE FUNCTION trig_fn_reindextab();

CREATE TABLE plain_trig_alter (id int);
CREATE TABLE emp_trig_alter (id int, pad int, v vector(4));
CREATE INDEX emp_trig_alter_i ON emp_trig_alter USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE FUNCTION trig_fn_alter() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    ALTER TABLE emp_trig_alter ALTER COLUMN pad TYPE bigint;
    RETURN NULL;
END $$;
CREATE TRIGGER tr_alter BEFORE TRUNCATE ON plain_trig_alter FOR EACH STATEMENT EXECUTE FUNCTION trig_fn_alter();

CREATE TABLE plain_trig_cluster (id int);
CREATE TABLE emp_trig_cluster (id int, v vector(4));
CREATE INDEX emp_trig_cluster_id ON emp_trig_cluster (id);
CREATE INDEX emp_trig_cluster_i ON emp_trig_cluster USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');
CREATE FUNCTION trig_fn_cluster() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    CLUSTER emp_trig_cluster USING emp_trig_cluster_id;
    RETURN NULL;
END $$;
CREATE TRIGGER tr_cluster BEFORE TRUNCATE ON plain_trig_cluster FOR EACH STATEMENT EXECUTE FUNCTION trig_fn_cluster();

CREATE TABLE plain_trig_sh_reindex (id int);
CREATE TABLE emp_trig_sh_reindex (id int, v vector(4));
SET cuvs.shard_count = 2;
CREATE INDEX emp_trig_sh_reindex_i ON emp_trig_sh_reindex USING cagra (sr_vec(v) vector_l2_ops) WITH (index_dir='{IDX}');
RESET cuvs.shard_count;
CREATE FUNCTION trig_fn_sh_reindex() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    REINDEX INDEX emp_trig_sh_reindex_i;
    RETURN NULL;
END $$;
CREATE TRIGGER tr_sh_reindex BEFORE TRUNCATE ON plain_trig_sh_reindex FOR EACH STATEMENT EXECUTE FUNCTION trig_fn_sh_reindex();

CREATE TABLE emp_notrack_ts (id int, v vector(4));
CREATE INDEX emp_notrack_ts_i ON emp_notrack_ts USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2,index_dir='{IDX}');

-- Documented limit (docs/reference.md "Known limit without shared_preload_libraries"):
-- D1 = write-locked empty sharded index, D1b = IVF-PQ in the refill state.
{LIMIT_DDL}
""")

        cases = [
            ("od-direct-truncate", "TRUNCATE t_direct;", "t_direct", "ALLOW", 1001),
            ("od-do-truncate", "DO $$ BEGIN TRUNCATE t_do; END $$;", "t_do", "ALLOW", 1001),
            ("od-plpgsql-fn-truncate", "SELECT fn_trunc_pl();", "t_plfn", "ALLOW", 1001),
            ("od-sql-fn-truncate", "SELECT fn_trunc_sql();", "t_sqlfn", "ALLOW", 1001),
            ("od-proc-truncate", "CALL proc_trunc();", "t_proc", "ALLOW", 1001),
            ("od-part-do-truncate", "DO $$ BEGIN TRUNCATE t_part; END $$;", "t_part_1", "ALLOW", 500),
            ("od-part-new-child", "CREATE TABLE t_part_2 PARTITION OF t_part FOR VALUES FROM (1000) TO (2000);", "t_part_2", "0A000", 1500),
            ("od-fk-cascade-do", "DO $$ BEGIN TRUNCATE t_fk_p CASCADE; END $$;", "t_fk_c", "ALLOW", 1001),
            ("od-after-trig-reindex", "TRUNCATE t_after;", "t_after", "0A000", 1001),
            ("od-trigger-empty-create", "TRUNCATE plain_trig_create;", "emp_trig_create", "0A000", 1001),
            ("od-trigger-empty-reindex", "TRUNCATE plain_trig_reindex;", "emp_trig_reindex", "0A000", 1001),
            ("od-trigger-empty-reindextab", "TRUNCATE plain_trig_reindextab;", "emp_trig_reindextab", "0A000", 1001),
            ("od-trigger-empty-alter", "TRUNCATE plain_trig_alter;", "emp_trig_alter", "0A000", 1001),
            ("od-trigger-empty-cluster", "TRUNCATE plain_trig_cluster;", "emp_trig_cluster", "0A000", 1001),
            ("od-notrack-ts-reindex", "SET track_activities = off; BEGIN; ALTER TABLE emp_notrack_ts SET TABLESPACE od_ts; REINDEX INDEX emp_notrack_ts_i; COMMIT;", "emp_notrack_ts", "0A000", 1001),
            ("od-b1-nopreload-rb", "BEGIN; ALTER TABLE t_b1_rb SET TABLESPACE od_ts; TRUNCATE t_b1_rb; ROLLBACK;", "t_b1_rb", "0A000", 1001),
            ("od-b1-nopreload-cm", "BEGIN; ALTER TABLE t_b1_cm SET TABLESPACE od_ts; TRUNCATE t_b1_cm; COMMIT;", "t_b1_cm", "ALLOW", 1001),
            ("od-shard-empty-create", f"SET cuvs.shard_count = 2; CREATE INDEX t_sh_emp_i ON t_sh_emp USING cagra (sr_vec(v) vector_l2_ops) WITH (index_dir='{IDX}');", "t_sh_emp", "0A000", 1001),
            ("od-shard-empty-create-cc", f"SET cuvs.shard_count = 2; CREATE INDEX CONCURRENTLY t_sh_cc_i ON t_sh_cc USING cagra (sr_vec(v) vector_l2_ops) WITH (index_dir='{IDX}');", "t_sh_cc", "0A000", 1001),
            ("od-shard-do-truncate", "DO $$ BEGIN TRUNCATE t_sh_do; END $$;", "t_sh_do", "ALLOW", 1001),
            ("od-shard-trig-reindex", "TRUNCATE plain_trig_sh_reindex;", "emp_trig_sh_reindex", "0A000", 1001),
            ("od-shard-b1-nopreload-rb", "BEGIN; ALTER TABLE t_sh_b1 SET TABLESPACE od_ts; TRUNCATE t_sh_b1; ROLLBACK;", "t_sh_b1", "0A000", 1001),
        ]

        # documented limit: first TRUNCATE of a new session without preload, then with an
        # explicit LOAD 'pg_cuvs' at the start of the session (policy kept)
        for name, action, tbl, expect in (limit_cases("od_ts", "", False) +
                                          limit_cases("od_ts", "_x", True, "LOAD 'pg_cuvs'; ")):
            cases.append((name, action, tbl, expect, 1001))

        for name, action, tbl, expect, rid in cases:
            # Fresh session 1: action
            if tbl == "t_fk_c":
                c.psql(action)
                c.psql("INSERT INTO t_fk_p VALUES (1001);")
            else:
                c.psql(action)
            # Fresh session 2: verify INSERT
            r = c.psql(f"INSERT INTO {tbl} (id, v) VALUES ({rid}, '[0.2,0,0,0]');", check=False)
            if expect == "ALLOW":
                check(r.returncode == 0, name, r.stderr.strip())
            else:
                check(r.returncode != 0 and "does not accept new rows" in r.stderr,
                      name, "got ALLOW" if r.returncode == 0 else r.stderr.strip())
    finally:
        c.drop_all()
        c.stop("fast")
    return failures


def test_b1_2pc_and_crash(root):
    c = Cluster(os.path.join(root, "preloaded"), preload="pg_cuvs", port=5446)
    c.start()
    failures = []

    def check(cond, name, detail=""):
        if cond:
            print(f"ok {name}", flush=True)
        else:
            print(f"FAIL {name}: {detail}", flush=True)
            failures.append(f"{name}: {detail}")

    try:
        LIMIT_DDL = limit_setup(None, "_p")
        c.psql(f"""
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLESPACE pc_ts LOCATION '{c.ts}';
CREATE FUNCTION sr_vec(v vector) RETURNS vector LANGUAGE plpgsql IMMUTABLE STRICT
AS $$ BEGIN RETURN v; END $$;

CREATE TABLE pq_2pc (id int, v vector(4));
CREATE TABLE sh_2pc (id int, v vector(4));
CREATE TABLE pq_crash_u (id int, v vector(4));
CREATE TABLE pq_crash_c (id int, v vector(4));
CREATE TABLE sh_crash_u (id int, v vector(4));
CREATE TABLE sh_crash_c (id int, v vector(4));
CREATE UNLOGGED TABLE pq_unlog (id int, v vector(4));
CREATE UNLOGGED TABLE sh_unlog (id int, v vector(4));

INSERT INTO pq_2pc     SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO sh_2pc     SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO pq_crash_u SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO pq_crash_c SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO sh_crash_u SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO sh_crash_c SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO pq_unlog   SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
INSERT INTO sh_unlog   SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;

CREATE INDEX pq_2pc_i     ON pq_2pc     USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
CREATE INDEX pq_crash_u_i ON pq_crash_u USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
CREATE INDEX pq_crash_c_i ON pq_crash_c USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
CREATE INDEX pq_unlog_i   ON pq_unlog   USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);

{LIMIT_DDL}
SET cuvs.shard_count = 2;
CREATE INDEX sh_2pc_i     ON sh_2pc     USING cagra (sr_vec(v) vector_l2_ops);
CREATE INDEX sh_crash_u_i ON sh_crash_u USING cagra (sr_vec(v) vector_l2_ops);
CREATE INDEX sh_crash_c_i ON sh_crash_c USING cagra (sr_vec(v) vector_l2_ops);
CREATE INDEX sh_unlog_i   ON sh_unlog   USING cagra (sr_vec(v) vector_l2_ops);
RESET cuvs.shard_count;
""")

        # With the library preloaded the previous policy survives the rollback (D1/D1b do not occur).
        for name, action, tbl, expect in limit_cases("pc_ts", "_p", True):
            c.psql(action)
            r = c.psql(f"INSERT INTO {tbl} (id, v) VALUES (1001, '[0.2,0,0,0]');", check=False)
            if expect == "ALLOW":
                check(r.returncode == 0, name, r.stderr.strip())
            else:
                check(r.returncode != 0 and "does not accept new rows" in r.stderr,
                      name, "got ALLOW" if r.returncode == 0 else r.stderr.strip())

        # 2PC ROLLBACK PREPARED & COMMIT PREPARED for B1 (IVF-PQ & sharded CAGRA)
        c.psql("BEGIN; ALTER TABLE pq_2pc SET TABLESPACE pc_ts; TRUNCATE pq_2pc; PREPARE TRANSACTION 'pq_rb';")
        c.psql("ROLLBACK PREPARED 'pq_rb';")
        r = c.psql("INSERT INTO pq_2pc VALUES (999, '[0.1,0,0,0]');", check=False)
        sz = c.psql("SELECT pg_relation_size('pq_2pc_i');").stdout.strip()
        check(r.returncode != 0 and "does not accept new rows" in r.stderr and sz == "0",
              "b1-2pc-ivfpq-rollback", f"sz={sz} err={r.stderr.strip()}")

        c.psql("BEGIN; ALTER TABLE pq_2pc SET TABLESPACE pc_ts; TRUNCATE pq_2pc; PREPARE TRANSACTION 'pq_cm';")
        c.psql("COMMIT PREPARED 'pq_cm';")
        r = c.psql("INSERT INTO pq_2pc VALUES (999, '[0.1,0,0,0]');", check=False)
        check(r.returncode == 0, "b1-2pc-ivfpq-commit", r.stderr.strip())

        c.psql("BEGIN; ALTER TABLE sh_2pc SET TABLESPACE pc_ts; TRUNCATE sh_2pc; PREPARE TRANSACTION 'sh_rb';")
        c.psql("ROLLBACK PREPARED 'sh_rb';")
        r = c.psql("INSERT INTO sh_2pc VALUES (999, '[0.1,0,0,0]');", check=False)
        sz = c.psql("SELECT pg_relation_size('sh_2pc_i');").stdout.strip()
        check(r.returncode != 0 and "does not accept new rows" in r.stderr and sz == "8192",
              "b1-2pc-shard-rollback", f"sz={sz} err={r.stderr.strip()}")

        c.psql("BEGIN; ALTER TABLE sh_2pc SET TABLESPACE pc_ts; TRUNCATE sh_2pc; PREPARE TRANSACTION 'sh_cm';")
        c.psql("COMMIT PREPARED 'sh_cm';")
        r = c.psql("INSERT INTO sh_2pc VALUES (999, '[0.1,0,0,0]');", check=False)
        check(r.returncode == 0, "b1-2pc-shard-commit", r.stderr.strip())

        # Crash recovery: committed B1 (perm + unlogged) and uncommitted B1 (held open across immediate stop)
        c.psql("BEGIN; ALTER TABLE pq_crash_c SET TABLESPACE pc_ts; TRUNCATE pq_crash_c; COMMIT;")
        c.psql("BEGIN; ALTER TABLE sh_crash_c SET TABLESPACE pc_ts; TRUNCATE sh_crash_c; COMMIT;")
        c.psql("BEGIN; ALTER TABLE pq_unlog SET TABLESPACE pc_ts; TRUNCATE pq_unlog; COMMIT;")
        c.psql("BEGIN; ALTER TABLE sh_unlog SET TABLESPACE pc_ts; TRUNCATE sh_unlog; COMMIT;")

        # Hold an open uncommitted B1 transaction while crashing PG immediately
        holder = subprocess.Popen(
            as_pg([f"{PG}/psql", "-X", "-h", c.sockdir, "-p", str(c.port), "-d", "postgres"]),
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        holder.stdin.write(
            "BEGIN;\n"
            "ALTER TABLE pq_crash_u SET TABLESPACE pc_ts; TRUNCATE pq_crash_u;\n"
            "ALTER TABLE sh_crash_u SET TABLESPACE pc_ts; TRUNCATE sh_crash_u;\n"
            "SELECT 'READY_TO_CRASH';\n"
        )
        holder.stdin.flush()
        for line in holder.stdout:
            if "READY_TO_CRASH" in line:
                break

        c.stop("immediate")
        holder.stdin.close()
        holder.wait(timeout=15)
        c.start()

        # Uncommitted B1 must be locked after crash recovery
        for tbl, idx, expect_sz, label in [
            ("pq_crash_u", "pq_crash_u_i", "0", "b1-crash-uncommitted-ivfpq"),
            ("sh_crash_u", "sh_crash_u_i", "8192", "b1-crash-uncommitted-shard"),
            ("pq_unlog", "pq_unlog_i", "0", "b1-crash-unlogged-ivfpq"),
            ("sh_unlog", "sh_unlog_i", "8192", "b1-crash-unlogged-shard"),
        ]:
            r = c.psql(f"INSERT INTO {tbl} VALUES (999, '[0.1,0,0,0]');", check=False)
            sz = c.psql(f"SELECT pg_relation_size('{idx}');").stdout.strip()
            check(r.returncode != 0 and "does not accept new rows" in r.stderr and sz == expect_sz,
                  label, f"sz={sz} err={r.stderr.strip()}")

        # Committed permanent B1 must remain refillable after crash recovery
        for tbl, label in [
            ("pq_crash_c", "b1-crash-committed-ivfpq"),
            ("sh_crash_c", "b1-crash-committed-shard"),
        ]:
            r = c.psql(f"INSERT INTO {tbl} VALUES (999, '[0.1,0,0,0]');", check=False)
            check(r.returncode == 0, label, r.stderr.strip())
    finally:
        c.drop_all()
        c.stop("fast")
    return failures


def main():
    root = tempfile.mkdtemp(prefix="cuvs_tw_od_", dir="/tmp")
    os.chmod(root, 0o755)
    try:
        failures = []
        failures.extend(test_b2_ondemand(root))
        failures.extend(test_b1_2pc_and_crash(root))
        if failures:
            sys.exit("FAIL: " + "; ".join(failures))
        print(f"PASS truncate_write_ondemand (PF={PF})", flush=True)
    finally:
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    main()
