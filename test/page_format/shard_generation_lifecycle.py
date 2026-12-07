"""End-to-end WBS 1.3.19 lifecycle verification on Linux CPU shim:
- GC lifetime: multi-REINDEX preservation, committed DROP INDEX cleanup,
  and PREPARE TRANSACTION / ROLLBACK PREPARED preservation.
- Mixed-version fail-closed: future manifest format (fmt=2), non-zero pad
  bytes, and old backend (index_relfilenode=0) against *.generations/.
- Power-loss / crash-cut durability: strict LD_PRELOAD fsync ordering trace
  and 4 hard SIGKILL crash-cut recovery points + peer search continuity.
"""

import argparse
import os
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run import Cluster


def run_sql(pg, sql, *, must=True):
    r = subprocess.run(
        ["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-c", sql],
        env=pg.env,
        text=True,
        capture_output=True,
        timeout=35,
    )
    if must and r.returncode != 0:
        raise RuntimeError(f"SQL failed ({r.returncode}): {sql}\n{r.stderr}")
    return r


def start_daemon(daemon_bin, pg, log_path, extra_env=None, extra_args=None):
    env = dict(pg.env)
    if extra_env:
        env.update(extra_env)
    f = log_path.open("w")
    cmd = [daemon_bin, "--socket", pg.socket, "--index-dir", pg.indexdir]
    if extra_args is None:
        cmd += ["--gpu-devices", "0"]
    else:
        cmd += list(extra_args)
    p = subprocess.Popen(
        cmd,
        env=env,
        stdout=f,
        stderr=f,
    )
    for _ in range(500):
        if pg.socket.is_socket():
            return p, f
        if p.poll() is not None:
            f.close()
            raise RuntimeError(f"daemon exited early ({p.returncode}): {log_path.read_text()}")
        time.sleep(0.02)
    p.terminate()
    f.close()
    raise TimeoutError("daemon startup timeout")


def stop_daemon(p, f):
    if p.poll() is None:
        p.terminate()
        p.wait(timeout=20)
    f.close()


def check_ann(pg, table, want_id):
    q = f"SELECT id FROM {table} ORDER BY v <-> '[200.1,1,2,3]'::vector LIMIT 1"
    r = run_sql(pg, f"SET enable_seqscan=off; SET cuvs.k=1; SET cuvs.debug=on; {q}")
    assert r.stdout.strip() == str(want_id), f"{table} got {r.stdout!r}, want {want_id}"
    assert "daemon_candidates" in r.stderr, f"{table} did not use daemon_candidates: {r.stderr}"


def setup_base(pg):
    run_sql(pg, "CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;")
    for t in ("victim", "peer"):
        run_sql(
            pg,
            f"SET cuvs.shard_count=2; "
            f"CREATE TABLE {t} AS SELECT i AS id, ARRAY[i::real,1,2,3]::vector(4) AS v "
            f"FROM generate_series(1,512) i; "
            f"CREATE INDEX {t}_ix ON {t} USING cagra(v vector_l2_ops);",
        )
    oid = int(run_sql(pg, "SELECT 'victim_ix'::regclass::oid").stdout.strip())
    rfn = int(run_sql(pg, "SELECT pg_relation_filenode('victim_ix'::regclass)").stdout.strip())
    return oid, rfn


def test_gc_and_prepared(bindir, daemon_bin, logs):
    print("=== [TEST A] GC lifetime + DROP INDEX + PREPARE TRANSACTION ===", flush=True)
    with tempfile.TemporaryDirectory(prefix="shard-gc-") as tmp:
        (logs / "gc").mkdir(parents=True, exist_ok=True)
        pg = Cluster(Path(tmp) / "pg", bindir, logs / "gc")
        with (pg.data / "postgresql.conf").open("a") as conf:
            conf.write("max_prepared_transactions = 4\n")
        d, df = start_daemon(daemon_bin, pg, logs / "gc" / "daemon.log")
        try:
            pg.start()
            oid, rfn1 = setup_base(pg)
            gen_parent = pg.indexdir / f"5_{oid}.generations"

            # REINDEX #1 (committed -> g<rfn2>)
            run_sql(pg, "BEGIN; SET cuvs.shard_count=2; DELETE FROM victim WHERE id=200; REINDEX INDEX victim_ix; COMMIT;")
            rfn2 = int(run_sql(pg, "SELECT pg_relation_filenode('victim_ix'::regclass)").stdout.strip())
            assert rfn2 != rfn1 and (gen_parent / f"g{rfn2}").is_dir()
            check_ann(pg, "victim", 201)

            # Prepared transaction with REINDEX #2 -> ROLLBACK PREPARED must restore g<rfn2>
            run_sql(
                pg,
                "BEGIN; SET cuvs.shard_count=2; DELETE FROM victim WHERE id=201; "
                "REINDEX INDEX victim_ix; PREPARE TRANSACTION 'wbs1319_prep';",
            )
            check_ann(pg, "peer", 200)
            run_sql(pg, "ROLLBACK PREPARED 'wbs1319_prep';")
            assert int(run_sql(pg, "SELECT pg_relation_filenode('victim_ix'::regclass)").stdout.strip()) == rfn2
            check_ann(pg, "victim", 201)

            # REINDEX #3 (committed -> g<rfn3>): g<rfn2> must NOT be auto-pruned during REINDEX
            run_sql(pg, "BEGIN; SET cuvs.shard_count=2; DELETE FROM victim WHERE id=201; REINDEX INDEX victim_ix; COMMIT;")
            rfn3 = int(run_sql(pg, "SELECT pg_relation_filenode('victim_ix'::regclass)").stdout.strip())
            assert rfn3 != rfn2 and (gen_parent / f"g{rfn2}").is_dir() and (gen_parent / f"g{rfn3}").is_dir()
            check_ann(pg, "victim", 199)  # |199 - 200.1| = 1.1 < |202 - 200.1| = 1.9

            # Committed DROP INDEX must remove fixed-name artifacts AND *.generations/
            run_sql(pg, "DROP INDEX victim_ix;")
            assert not gen_parent.exists(), f"DROP INDEX left generations dir: {list(gen_parent.iterdir())}"
            check_ann(pg, "peer", 200)
        finally:
            pg.stop()
            stop_daemon(d, df)
    print("PASS [TEST A] GC lifetime + DROP INDEX + PREPARE TRANSACTION", flush=True)


def test_mixed_version(bindir, daemon_bin, old_client_bin, logs):
    print("=== [TEST B] Mixed-version fail-closed (future fmt, pad, old backend rfn=0) ===", flush=True)
    with tempfile.TemporaryDirectory(prefix="shard-mixed-") as tmp:
        (logs / "mixed").mkdir(parents=True, exist_ok=True)
        pg = Cluster(Path(tmp) / "pg", bindir, logs / "mixed")
        d, df = start_daemon(daemon_bin, pg, logs / "mixed" / "daemon.log")
        try:
            pg.start()
            oid, _ = setup_base(pg)
            run_sql(pg, "BEGIN; SET cuvs.shard_count=2; DELETE FROM victim WHERE id=200; REINDEX INDEX victim_ix; COMMIT;")
            rfn2 = int(run_sql(pg, "SELECT pg_relation_filenode('victim_ix'::regclass)").stdout.strip())
            desc = pg.indexdir / f"5_{oid}.generations" / f"g{rfn2}" / f"5_{oid}.g{rfn2}.manifest"
            saved = desc.read_bytes()
            assert len(saved) == 76

            # B3: Old backend (index_relfilenode=0) sending CUVS_OP_LOAD when *.generations/ exists
            r_old = subprocess.run(
                [old_client_bin, str(pg.socket), "5", str(oid)],
                text=True,
                capture_output=True,
                timeout=15,
            )
            assert r_old.returncode == 0, f"old_client check failed: {r_old.stdout} {r_old.stderr}"

            # B1: Future format version fmt=2 with valid CRC -> fail closed in planner AND daemon
            assert run_sql(pg, "SELECT pg_cuvs_unload('victim_ix')").stdout.strip() == "unloaded"
            fut = bytearray(saved)
            struct.pack_into("<I", fut, 4, 2)
            struct.pack_into("<I", fut, 72, zlib.crc32(fut[:72]) & 0xFFFFFFFF)
            desc.write_bytes(fut)
            r_plan = run_sql(pg, "SET enable_seqscan=off; EXPLAIN SELECT id FROM victim ORDER BY v <-> '[200.1,1,2,3]'::vector LIMIT 1", must=False)
            assert r_plan.returncode != 0, "planner must reject future manifest fmt=2"
            r_load = run_sql(pg, "SELECT pg_cuvs_load('victim_ix')", must=False)
            assert r_load.returncode != 0, "daemon LOAD must reject future manifest fmt=2"

            # B2: Non-zero reserved pad byte (offset 68) with valid CRC -> fail closed
            pad = bytearray(saved)
            pad[68] = 1
            struct.pack_into("<I", pad, 72, zlib.crc32(pad[:72]) & 0xFFFFFFFF)
            desc.write_bytes(pad)
            r_plan2 = run_sql(pg, "SET enable_seqscan=off; EXPLAIN SELECT id FROM victim ORDER BY v <-> '[200.1,1,2,3]'::vector LIMIT 1", must=False)
            assert r_plan2.returncode != 0, "planner must reject non-zero manifest pad"
            r_load2 = run_sql(pg, "SELECT pg_cuvs_load('victim_ix')", must=False)
            assert r_load2.returncode != 0, "daemon LOAD must reject non-zero manifest pad"

            # Peer unaffected throughout, and restoring descriptor recovers cleanly
            check_ann(pg, "peer", 200)
            desc.write_bytes(saved)
            assert run_sql(pg, "SELECT pg_cuvs_load('victim_ix')").stdout.strip() == "loaded"
            check_ann(pg, "victim", 201)
        finally:
            pg.stop()
            stop_daemon(d, df)
    print("PASS [TEST B] Mixed-version fail-closed", flush=True)


def test_fsync_order_and_crash_cuts(bindir, daemon_bin, trace_so, logs):
    print("=== [TEST C] fsync durability ordering + 4 hard crash-cut SIGKILL tests ===", flush=True)
    # C1: Strict fsync ordering trace
    with tempfile.TemporaryDirectory(prefix="shard-trace-") as tmp:
        (logs / "trace").mkdir(parents=True, exist_ok=True)
        pg = Cluster(Path(tmp) / "pg", bindir, logs / "trace")
        trace_log = logs / "trace" / "syscalls.log"
        d, df = start_daemon(
            daemon_bin,
            pg,
            logs / "trace" / "daemon.log",
            extra_env={
                "LD_PRELOAD": str(trace_so),
                "TRACE_ROOT": str(pg.indexdir),
                "TRACE_LOG": str(trace_log),
            },
        )
        try:
            pg.start()
            oid, _ = setup_base(pg)
            trace_log.write_text("")  # trace only the REINDEX generation publication
            run_sql(pg, "BEGIN; SET cuvs.shard_count=2; DELETE FROM victim WHERE id=200; REINDEX INDEX victim_ix; COMMIT;")
            rfn2 = int(run_sql(pg, "SELECT pg_relation_filenode('victim_ix'::regclass)").stdout.strip())
            events = [l.strip() for l in trace_log.read_text().splitlines() if l.strip()]

            def idx_of(pred, start=0):
                for i in range(start, len(events)):
                    if pred(events[i]):
                        return i
                raise AssertionError(f"missing expected syscall event after {start}; log:\n" + "\n".join(events))

            parent = f"5_{oid}.generations"
            gen = f"{parent}/g{rfn2}"
            i_mk_p = idx_of(lambda e: e.startswith("MKDIR ") and e.endswith(parent))
            i_fs_r = idx_of(lambda e: e == f"FSYNC {pg.indexdir}", i_mk_p + 1)
            i_mk_g = idx_of(lambda e: e.startswith("MKDIR ") and e.endswith(gen), i_fs_r + 1)
            i_fs_p = idx_of(lambda e: e.startswith("FSYNC ") and e.endswith(parent), i_mk_g + 1)
            i_fs_s0 = idx_of(lambda e: e.startswith("FSYNC ") and gen in e and ".s000.cagra.tmp" in e, i_fs_p + 1)
            i_fs_tids = idx_of(lambda e: e.startswith("FSYNC ") and gen in e and ".tids.tmp" in e, i_fs_s0 + 1)
            i_fs_sh = idx_of(lambda e: e.startswith("FSYNC ") and gen in e and ".shards.tmp" in e, i_fs_tids + 1)
            i_rn_tids = idx_of(lambda e: e.startswith("RENAME ") and gen in e and e.endswith(".tids"), i_fs_sh + 1)
            i_fs_rfn = idx_of(lambda e: e.startswith("FSYNC ") and gen in e and e.endswith(".relfilenode"), i_rn_tids + 1)
            i_fs_mf = idx_of(lambda e: e.startswith("FSYNC ") and gen in e and e.endswith(".manifest"), i_fs_rfn + 1)
            i_fs_g1 = idx_of(lambda e: e.startswith("FSYNC ") and e.endswith(gen), i_fs_mf + 1)
            i_rn_sh = idx_of(lambda e: e.startswith("RENAME ") and gen in e and e.endswith(".shards"), i_fs_g1 + 1)
            i_fs_g2 = idx_of(lambda e: e.startswith("FSYNC ") and e.endswith(gen), i_rn_sh + 1)
            assert i_mk_p < i_fs_r < i_mk_g < i_fs_p < i_fs_s0 < i_fs_tids < i_fs_sh < i_rn_tids < i_fs_rfn < i_fs_mf < i_fs_g1 < i_rn_sh < i_fs_g2
            print("PASS [TEST C1] strict fsync durability ordering verified", flush=True)
        finally:
            pg.stop()
            stop_daemon(d, df)

    # C2: 4 hard SIGKILL crash-cut recovery points
    cuts = [
        "after_mkdir_gen",
        "after_tids_rename",
        "after_manifest_fsync",
        "after_shards_rename_before_dir_fsync",
    ]
    for cut in cuts:
        with tempfile.TemporaryDirectory(prefix=f"shard-cut-{cut[:10]}-") as tmp:
            cut_logs = logs / f"cut_{cut}"
            cut_logs.mkdir(parents=True, exist_ok=True)
            pg = Cluster(Path(tmp) / "pg", bindir, cut_logs)
            d, df = start_daemon(
                daemon_bin,
                pg,
                cut_logs / "daemon-before.log",
                extra_env={
                    "LD_PRELOAD": str(trace_so),
                    "TRACE_ROOT": str(pg.indexdir),
                    "CRASH_CUT": cut,
                },
            )
            try:
                pg.start()
                oid, rfn1 = setup_base(pg)
                # Trigger REINDEX -> daemon receives SIGKILL at exact cut point
                r = run_sql(
                    pg,
                    "BEGIN; SET cuvs.shard_count=2; DELETE FROM victim WHERE id=200; REINDEX INDEX victim_ix; COMMIT;",
                    must=False,
                )
                assert r.returncode != 0, f"cut {cut}: REINDEX unexpectedly succeeded"
                d.wait(timeout=15)
                assert d.returncode == -9, f"cut {cut}: expected SIGKILL (-9), got {d.returncode}"
                df.close()
                # Clean stale socket & restart daemon + PG cleanly (no CRASH_CUT)
                pg.socket.unlink(missing_ok=True)
                pg.stop()
                d, df = start_daemon(daemon_bin, pg, cut_logs / "daemon-after.log")
                pg.start("restart")
                assert int(run_sql(pg, "SELECT pg_relation_filenode('victim_ix'::regclass)").stdout.strip()) == rfn1
                check_ann(pg, "victim", 200)
                check_ann(pg, "peer", 200)
                # Subsequent REINDEX must succeed cleanly
                run_sql(pg, "BEGIN; SET cuvs.shard_count=2; DELETE FROM victim WHERE id=200; REINDEX INDEX victim_ix; COMMIT;")
                check_ann(pg, "victim", 201)
                print(f"PASS [TEST C2] crash-cut={cut} -> recovered prior (200), peer=200, retry=201", flush=True)
            finally:
                pg.stop()
                stop_daemon(d, df)


def test_auto_shard_second_reindex(bindir, daemon_bin, logs):
    print("=== [TEST D] Auto-sharding (shard_count=0) multi-REINDEX + ROLLBACK ===", flush=True)
    with tempfile.TemporaryDirectory(prefix="shard-auto-") as tmp:
        (logs / "auto").mkdir(parents=True, exist_ok=True)
        pg = Cluster(Path(tmp) / "pg", bindir, logs / "auto")
        # 2 virtual GPUs + 2 MiB budget (scratch=0): 8000 x dim=64 (~2.44 MiB) resolves auto-sharding to 2 shards.
        d, df = start_daemon(
            daemon_bin,
            pg,
            logs / "auto" / "daemon.log",
            extra_env={"CUVS_SHIM_GPU_COUNT": "2"},
            extra_args=["--max-vram-mb", "2", "--rmm-scratch-permille", "0", "--build-evict-scope", "lru"],
        )
        try:
            pg.start()
            run_sql(pg, "CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;")
            # 8000 vectors of dim=64: [id, 0, 0, ..., 0]
            run_sql(
                pg,
                "SET cuvs.shard_count=0; "
                "CREATE TABLE auto_v AS "
                "SELECT i AS id, (ARRAY[i::real] || array_fill(0::real, ARRAY[63]))::vector(64) AS v "
                "FROM generate_series(1, 8000) i; "
                "CREATE INDEX auto_v_ix ON auto_v USING cagra(v vector_l2_ops) "
                "WITH (graph_degree = 16, intermediate_graph_degree = 32);",
            )
            oid = int(run_sql(pg, "SELECT 'auto_v_ix'::regclass::oid").stdout.strip())
            rfn1 = int(run_sql(pg, "SELECT pg_relation_filenode('auto_v_ix'::regclass)").stdout.strip())
            assert (pg.indexdir / f"5_{oid}.shards").is_file(), "auto-sharding initial build did not create .shards"
            gen_parent = pg.indexdir / f"5_{oid}.generations"
            qvec = "[" + ",".join(["200.1"] + ["0"] * 63) + "]"

            def check_auto(want_id):
                r = run_sql(
                    pg,
                    f"SET enable_seqscan=off; SET cuvs.k=1; SET cuvs.debug=on; "
                    f"SELECT id FROM auto_v ORDER BY v <-> '{qvec}'::vector LIMIT 1",
                )
                assert r.stdout.strip() == str(want_id), f"auto_v got {r.stdout!r}, want {want_id}"
                assert "daemon_candidates" in r.stderr, f"auto_v did not use daemon_candidates: {r.stderr}"

            check_auto(200)

            # 1st auto-sharding REINDEX -> g<rfn2>
            run_sql(pg, "BEGIN; SET cuvs.shard_count=0; DELETE FROM auto_v WHERE id=200; REINDEX INDEX auto_v_ix; COMMIT;")
            rfn2 = int(run_sql(pg, "SELECT pg_relation_filenode('auto_v_ix'::regclass)").stdout.strip())
            assert rfn2 != rfn1 and (gen_parent / f"g{rfn2}").is_dir()
            check_auto(201)

            # 2nd auto-sharding REINDEX -> g<rfn3> (must not fail with stale 1.3.20 recovery journal)
            run_sql(pg, "BEGIN; SET cuvs.shard_count=0; DELETE FROM auto_v WHERE id=201; REINDEX INDEX auto_v_ix; COMMIT;")
            rfn3 = int(run_sql(pg, "SELECT pg_relation_filenode('auto_v_ix'::regclass)").stdout.strip())
            assert rfn3 != rfn2 and (gen_parent / f"g{rfn3}").is_dir()
            check_auto(199)

            # 3rd auto-sharding REINDEX -> ROLLBACK must preserve g<rfn3> and leave no stale journal
            run_sql(pg, "BEGIN; SET cuvs.shard_count=0; DELETE FROM auto_v WHERE id=199; REINDEX INDEX auto_v_ix; ROLLBACK;")
            assert int(run_sql(pg, "SELECT pg_relation_filenode('auto_v_ix'::regclass)").stdout.strip()) == rfn3
            check_auto(199)

            # 4th auto-sharding REINDEX after ROLLBACK -> COMMIT -> g<rfn4>
            run_sql(pg, "BEGIN; SET cuvs.shard_count=0; DELETE FROM auto_v WHERE id=199; REINDEX INDEX auto_v_ix; COMMIT;")
            rfn4 = int(run_sql(pg, "SELECT pg_relation_filenode('auto_v_ix'::regclass)").stdout.strip())
            assert rfn4 != rfn3 and (gen_parent / f"g{rfn4}").is_dir()
            check_auto(202)

            # Verify no leftover 1.3.20 legacy journals on either side
            leftover = [p.name for p in pg.indexdir.iterdir() if p.name.startswith(".legacy-reindex")]
            assert not leftover, f"leftover legacy reindex journals: {leftover}"
        finally:
            pg.stop()
            stop_daemon(d, df)
    print("PASS [TEST D] Auto-sharding (shard_count=0) multi-REINDEX + ROLLBACK", flush=True)


def test_p2_1_cold_generation_mark_stale(bindir, daemon_bin, logs):
    print("=== [TEST E1] P2-1: handle_mark_stale writes .stale into cold generation dir ===", flush=True)
    with tempfile.TemporaryDirectory(prefix="shard-p2-1-") as tmp:
        (logs / "p2_1").mkdir(parents=True, exist_ok=True)
        pg = Cluster(Path(tmp) / "pg", bindir, logs / "p2_1")
        d, df = start_daemon(daemon_bin, pg, logs / "p2_1" / "daemon.log")
        try:
            pg.start()
            oid, _ = setup_base(pg)
            # Move victim_ix to an immutable generation g<rfn2>
            run_sql(pg, "BEGIN; SET cuvs.shard_count=2; DELETE FROM victim WHERE id=200; REINDEX INDEX victim_ix; COMMIT;")
            rfn2 = int(run_sql(pg, "SELECT pg_relation_filenode('victim_ix'::regclass)").stdout.strip())
            gen_dir = pg.indexdir / f"5_{oid}.generations" / f"g{rfn2}"
            assert gen_dir.is_dir()

            # Evict victim_ix so daemon has e == NULL (cold generation)
            assert run_sql(pg, "SELECT pg_cuvs_unload('victim_ix')").stdout.strip() == "unloaded"

            # Trigger cuvs_mark_index_stale via ambulkdelete (cuvs.max_delta_rows=0)
            run_sql(pg, "DELETE FROM victim WHERE id=10;")
            vac_env = dict(pg.env)
            vac_env["PGOPTIONS"] = "-c cuvs.max_delta_rows=0"
            r_vac = subprocess.run(
                ["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-c", "VACUUM victim;"],
                env=vac_env, text=True, capture_output=True, timeout=35,
            )
            assert r_vac.returncode == 0, f"VACUUM failed: {r_vac.stderr}"

            gen_stale = gen_dir / f"5_{oid}.stale"
            fixed_stale = pg.indexdir / f"5_{oid}.stale"
            assert gen_stale.is_file(), f"cold generation .stale missing at {gen_stale} (fixed_stale exists={fixed_stale.exists()})"
            assert not fixed_stale.exists(), f"stale marker leaked into fixed dir {fixed_stale}"

            # Reloading the generation must observe stale = true
            assert run_sql(pg, "SELECT pg_cuvs_load('victim_ix')").stdout.strip() == "loaded"
            stale_flag = run_sql(
                pg,
                "SELECT stale FROM pg_cuvs_gpu_search_stats() WHERE index_oid = 'victim_ix'::regclass::oid",
            ).stdout.strip()
            assert stale_flag == "t", f"reloaded generation lost stale state: stale={stale_flag!r}"

            # Also verify mismatched resident generation (rolled-back REINDEX leaves aborted gen resident):
            # commit a clean g<rfn3>, then run a rolled-back REINDEX so daemon holds g<rfn_aborted>,
            # then trigger mark_stale -> must mark live g<rfn3>, NOT g<rfn_aborted>.
            run_sql(pg, "BEGIN; SET cuvs.shard_count=2; REINDEX INDEX victim_ix; COMMIT;")
            rfn3 = int(run_sql(pg, "SELECT pg_relation_filenode('victim_ix'::regclass)").stdout.strip())
            gen3_dir = pg.indexdir / f"5_{oid}.generations" / f"g{rfn3}"
            assert gen3_dir.is_dir() and not (gen3_dir / f"5_{oid}.stale").exists()
            run_sql(pg, "BEGIN; SET cuvs.shard_count=2; REINDEX INDEX victim_ix; ROLLBACK;")
            assert int(run_sql(pg, "SELECT pg_relation_filenode('victim_ix'::regclass)").stdout.strip()) == rfn3
            run_sql(pg, "DELETE FROM victim WHERE id=11;")
            r_vac2 = subprocess.run(
                ["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-c", "VACUUM victim;"],
                env=vac_env, text=True, capture_output=True, timeout=35,
            )
            assert r_vac2.returncode == 0, f"VACUUM #2 failed: {r_vac2.stderr}"
            assert (gen3_dir / f"5_{oid}.stale").is_file(), f"live g{rfn3} missed .stale when aborted gen was resident"
            assert run_sql(pg, "SELECT pg_cuvs_load('victim_ix')").stdout.strip() == "loaded"
            stale_flag3 = run_sql(
                pg,
                "SELECT stale FROM pg_cuvs_gpu_search_stats() WHERE index_oid = 'victim_ix'::regclass::oid",
            ).stdout.strip()
            assert stale_flag3 == "t", f"live g{rfn3} lost stale state after reload: stale={stale_flag3!r}"
        finally:
            pg.stop()
            stop_daemon(d, df)
    print("PASS [TEST E1] P2-1: cold generation .stale persisted and preserved across reload", flush=True)


def test_p2_2_early_build_failure_cleans_empty_gen_dir(bindir, daemon_bin, logs):
    print("=== [TEST E2] P2-2: build_sharded early failure removes empty g<rfn> dir ===", flush=True)
    with tempfile.TemporaryDirectory(prefix="shard-p2-2-") as tmp:
        (logs / "p2_2").mkdir(parents=True, exist_ok=True)
        pg = Cluster(Path(tmp) / "pg", bindir, logs / "p2_2")
        # Tight 2 MiB budget + default build-evict-scope (none): initial build fits,
        # REINDEX creates g<rfn> then fails early in shard admission (before commit_ok).
        d, df = start_daemon(
            daemon_bin,
            pg,
            logs / "p2_2" / "daemon.log",
            extra_env={"CUVS_SHIM_GPU_COUNT": "2"},
            extra_args=["--max-vram-mb", "2", "--rmm-scratch-permille", "0"],
        )
        try:
            pg.start()
            run_sql(pg, "CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;")
            run_sql(
                pg,
                "SET cuvs.shard_count=2; "
                "CREATE TABLE p2_v AS "
                "SELECT i AS id, (ARRAY[i::real] || array_fill(0::real, ARRAY[63]))::vector(64) AS v "
                "FROM generate_series(1, 8000) i; "
                "CREATE INDEX p2_v_ix ON p2_v USING cagra(v vector_l2_ops) "
                "WITH (graph_degree = 16, intermediate_graph_degree = 32);",
            )
            oid = int(run_sql(pg, "SELECT 'p2_v_ix'::regclass::oid").stdout.strip())
            gen_parent = pg.indexdir / f"5_{oid}.generations"

            r = run_sql(pg, "SET cuvs.shard_count=2; REINDEX INDEX p2_v_ix;", must=False)
            assert r.returncode != 0, "expected early admission failure on REINDEX"
            assert "evicting resident indexes" in r.stderr, f"unexpected error: {r.stderr}"

            leftover = sorted(p.name for p in gen_parent.iterdir()) if gen_parent.exists() else []
            assert not leftover, f"early build_sharded failure left empty generation dir(s): {leftover}"
        finally:
            pg.stop()
            stop_daemon(d, df)
    print("PASS [TEST E2] P2-2: build_sharded early failure left no empty g<rfn> dir", flush=True)


def test_p2_3_concurrent_fixed_shard_cold_load(bindir, daemon_bin, logs):
    print("=== [TEST E3] P2-3: concurrent cold pg_cuvs_load on fixed-name sharded index ===", flush=True)
    with tempfile.TemporaryDirectory(prefix="shard-p2-3-") as tmp:
        (logs / "p2_3").mkdir(parents=True, exist_ok=True)
        pg = Cluster(Path(tmp) / "pg", bindir, logs / "p2_3")
        d, df = start_daemon(
            daemon_bin,
            pg,
            logs / "p2_3" / "daemon.log",
            extra_env={"CUVS_SHIM_LOAD_DELAY_MS": "200"},
        )
        try:
            pg.start()
            setup_base(pg)
            # Keep victim_ix in fixed-name sharded layout (dir == g_index_dir, no REINDEX yet)
            assert run_sql(pg, "SELECT pg_cuvs_unload('victim_ix')").stdout.strip() == "unloaded"

            # Fire two concurrent pg_cuvs_load calls against the cold fixed-name sharded index
            p1 = subprocess.Popen(
                ["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-c", "SELECT pg_cuvs_load('victim_ix')"],
                env=pg.env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            )
            time.sleep(0.05)
            p2 = subprocess.Popen(
                ["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-c", "SELECT pg_cuvs_load('victim_ix')"],
                env=pg.env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            )
            out1, err1 = p1.communicate(timeout=30)
            out2, err2 = p2.communicate(timeout=30)
            assert p1.returncode == 0, f"concurrent load #1 failed ({p1.returncode}): {err1}"
            assert p2.returncode == 0, f"concurrent load #2 failed ({p2.returncode}): {err2}"
            assert out1.strip() == "loaded", f"expected concurrent load #1 to report 'loaded', got: {out1!r}"
            assert out2.strip() == "loaded", f"expected concurrent load #2 to hit cold-load race and report 'loaded', got: {out2!r}"
            check_ann(pg, "victim", 200)
        finally:
            pg.stop()
            stop_daemon(d, df)
    print("PASS [TEST E3] P2-3: concurrent fixed-name sharded cold load succeeded for both callers", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("bindir", type=Path)
    p.add_argument("daemon", type=Path)
    p.add_argument("trace_so", type=Path)
    p.add_argument("old_client", type=Path)
    p.add_argument("logs", type=Path)
    p.add_argument("--only", choices=["A", "B", "C", "D", "E1", "E2", "E3"], default=None)
    args = p.parse_args()
    args.logs.mkdir(parents=True, exist_ok=True)
    if args.only in (None, "A"):
        test_gc_and_prepared(args.bindir.resolve(), args.daemon.resolve(), args.logs.resolve())
    if args.only in (None, "B"):
        test_mixed_version(args.bindir.resolve(), args.daemon.resolve(), args.old_client.resolve(), args.logs.resolve())
    if args.only in (None, "C"):
        test_fsync_order_and_crash_cuts(args.bindir.resolve(), args.daemon.resolve(), args.trace_so.resolve(), args.logs.resolve())
    if args.only in (None, "D"):
        test_auto_shard_second_reindex(args.bindir.resolve(), args.daemon.resolve(), args.logs.resolve())
    if args.only in (None, "E1"):
        test_p2_1_cold_generation_mark_stale(args.bindir.resolve(), args.daemon.resolve(), args.logs.resolve())
    if args.only in (None, "E2"):
        test_p2_2_early_build_failure_cleans_empty_gen_dir(args.bindir.resolve(), args.daemon.resolve(), args.logs.resolve())
    if args.only in (None, "E3"):
        test_p2_3_concurrent_fixed_shard_cold_load(args.bindir.resolve(), args.daemon.resolve(), args.logs.resolve())


if __name__ == "__main__":
    main()
