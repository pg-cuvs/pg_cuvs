#!/usr/bin/env python3
"""shm-partials.py: a parallel build's /dev/shm partials do not outlive it.

Each participant of a parallel cagra build writes its share into a named /dev/shm segment (a partial). The leader and
worker detach callbacks unlink every partial when the build ends without handing them to the daemon, and a restart
reaps the partials of this instance (its tag) that a crash left. Asserts, counting pg_cuvs_bld_* in /dev/shm:
  nofit   10 parallel builds that cannot fit /dev/shm fail with the reservation error and leave 0 partials each time;
  fit     a parallel build that fits builds and its index scan answers;
  cancel  3 parallel builds cancelled while partials exist end with a cancel and leave 0 partials;
  kill9   the leader killed with SIGKILL while partials exist: after the crash reset, 0 partials.
Needs a cluster with pg_cuvs and its daemon (the CPU shim is enough), max_worker_processes >= 6, a /dev/shm of at most
128 MiB (docker --shm-size 64m), nothing else creating pg_cuvs_bld_* there, and `sudo -n kill` for the kill9 case.
Usage: python3 infra/scripts/tests/shm-partials.py [DB]   (exit 0 when every case passes)"""
import glob, os, subprocess, sys, threading, time
DB = sys.argv[1] if len(sys.argv) > 1 else 'postgres'
FAILED = []
def psql(sql, db=DB, timeout=600):
    r = subprocess.run(['psql', '-X', '-qAt', '-d', db], input=sql, text=True, capture_output=True, timeout=timeout)
    return r.returncode, r.stdout.strip(), r.stderr.strip()
def partials(): return sorted(os.path.basename(p) for p in glob.glob('/dev/shm/pg_cuvs_bld_*'))
def check(name, ok, info=''):
    print(f"[{'PASS' if ok else 'FAIL'}] {name}" + (f": {info}" if info and not ok else ''), flush=True)
    if not ok: FAILED.append(name)
def up():
    for _ in range(120):
        if psql('SELECT 1;', db='postgres')[0] == 0: return True
        time.sleep(0.5)
    return False
def leader(app):
    return psql(f"SELECT pid FROM pg_stat_activity WHERE application_name = '{app}' AND state = 'active';", db='postgres')[1].strip()
GEN = lambda dim: f"(SELECT array_agg(random()::float4) FROM generate_series(1, {dim}) j WHERE g > 0)::vector"
PAR = "SET max_parallel_maintenance_workers = 4; SET maintenance_work_mem = '1GB'; SET min_parallel_table_scan_size = 0; "

st = os.statvfs('/dev/shm'); shm_mb = st.f_blocks * st.f_frsize / 2**20
if shm_mb > 128:
    print(f"[SKIP] /dev/shm is {shm_mb:.0f} MiB; run where it is at most 128 MiB (docker --shm-size 64m)"); sys.exit(2)
if partials():
    print(f"[SKIP] pg_cuvs_bld_* already in /dev/shm: {partials()[:3]}"); sys.exit(2)
psql("CREATE EXTENSION IF NOT EXISTS vector; CREATE EXTENSION IF NOT EXISTS pg_cuvs; DROP TABLE IF EXISTS shp_n, shp_f, shp_c;")
psql(f"SELECT setseed(0.42); CREATE TABLE shp_n(id int, v vector(192)) WITH (parallel_workers = 4); "
     f"INSERT INTO shp_n SELECT g, {GEN(192)} FROM generate_series(1, 100000) g; ANALYZE shp_n;")   # 77 MB
psql(f"SELECT setseed(0.43); CREATE TABLE shp_f(id int, v vector(32)) WITH (parallel_workers = 4); "
     f"INSERT INTO shp_f SELECT g, {GEN(32)} FROM generate_series(1, 40000) g; ANALYZE shp_f;")      # 5 MB
psql(f"SELECT setseed(0.44); CREATE TABLE shp_c(id int, v vector(64)) WITH (parallel_workers = 4); "
     f"INSERT INTO shp_c SELECT g, {GEN(64)} FROM generate_series(1, 160000) g; ANALYZE shp_c;")     # 42 MB

left = []
for i in range(10):
    r = psql(PAR + "CREATE INDEX shp_n_c ON shp_n USING cagra (v vector_l2_ops);")
    time.sleep(0.3); left.append(len(partials()))
    if i == 0: first = r
check('nofit: the parallel build that cannot fit fails with the reservation error', 'could not take more rows' in first[2], first[2][-300:])   # psql from stdin exits 0 on an ERROR
check('nofit: no partial left after each of 10 failures', left == [0] * 10, left)

r = psql(PAR + "CREATE INDEX shp_f_c ON shp_f USING cagra (v vector_l2_ops); "
         "SET enable_seqscan = off; SELECT id FROM shp_f ORDER BY v <-> (SELECT v FROM shp_f WHERE id = 777) LIMIT 1;")
check('fit: the parallel build that fits builds and answers', r[0] == 0 and r[1].endswith('777'), r)
check('fit: no partial left', partials() == [], partials())

def run_bg(app, idx):
    out = {}
    th = threading.Thread(target=lambda: out.update(r=psql(PAR + f"SET application_name = '{app}'; CREATE INDEX {idx} ON shp_c USING cagra (v vector_l2_ops);")))
    th.start(); t0 = time.time(); pid = ''
    while time.time() - t0 < 30 and not pid.isdigit():
        pid = leader(app); time.sleep(0.005)
    return th, out, pid
def wait_partials(n, th, limit=30):
    t0 = time.time()
    while th.is_alive() and time.time() - t0 < limit:
        if len(partials()) >= n: return True
        time.sleep(0.002)
    return False

for i in range(3):
    th, out, pid = run_bg(f'shpcancel{i}', f'shp_c_{i}')
    seen = wait_partials(1, th)
    while th.is_alive():
        psql(f"SELECT pg_cancel_backend({pid});", db='postgres'); time.sleep(0.02)
    th.join(); time.sleep(0.5)
    r = out.get('r', (None, '', ''))
    check(f'cancel {i + 1}: partials existed, the build ended with a cancel, no partial left',
          seen and 'canceling statement' in r[2] and partials() == [], dict(seen=seen, err=r[2][-200:], left=partials()))
    psql(f"DROP INDEX IF EXISTS shp_c_{i};")

th, out, pid = run_bg('shpkill', 'shp_c_k')
seen = wait_partials(2, th)
if seen: subprocess.run(['sudo', '-n', 'kill', '-9', pid])
th.join(); up(); time.sleep(3)
check('kill9: partials existed when the leader was killed', seen)
check('kill9: no partial left after the crash reset', partials() == [], partials())

psql("DROP TABLE IF EXISTS shp_n, shp_f, shp_c;")
print('shm-partials: ' + ('PASS' if not FAILED else 'FAIL ' + ', '.join(FAILED)))
sys.exit(1 if FAILED else 0)
