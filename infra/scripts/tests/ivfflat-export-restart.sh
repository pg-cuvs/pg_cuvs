#!/usr/bin/env bash
# ivfflat-export-restart.sh — Axis 3 (daemon independence, clean restart,
# and immediate crash WAL recovery) for D-07a (pg_cuvs_build_ivfflat).
#
# Usage:
#   bash infra/scripts/tests/ivfflat-export-restart.sh
#
# Expects `pg_config`, `initdb`, `pg_ctl`, `psql`, and `./pg_cuvs_server`
# (or PG_CUVS_SERVER env var) to be available on the test host (VM / CI).

set -euo pipefail

PG_BIN="${PG_BIN:-$(pg_config --bindir)}"
SERVER_BIN="${PG_CUVS_SERVER:-$(pwd)/pg_cuvs_server}"
WORKDIR="$(mktemp -d "${TMPDIR:-/tmp}/ivfflat-restart.XXXXXX")"
PGDATA="$WORKDIR/pgdata"
SOCK_DIR="$WORKDIR/sock"
IDX_DIR="$WORKDIR/idx"
DAEMON_SOCK="$WORKDIR/pg_cuvs.sock"
PGPORT="${PGPORT:-55492}"
DAEMON_PID=""

cleanup() {
    set +e
    if [ -n "$DAEMON_PID" ] && kill -0 "$DAEMON_PID" 2>/dev/null; then
        kill "$DAEMON_PID" 2>/dev/null || true
        wait "$DAEMON_PID" 2>/dev/null || true
    fi
    if [ -d "$PGDATA" ]; then
        "$PG_BIN/pg_ctl" -D "$PGDATA" -m immediate stop >/dev/null 2>&1 || true
    fi
    rm -rf "$WORKDIR"
}
trap cleanup EXIT

mkdir -p "$SOCK_DIR" "$IDX_DIR"

echo "== [1/6] Init temporary PostgreSQL cluster and start pg_cuvs_server"
"$PG_BIN/initdb" -D "$PGDATA" --auth=trust --no-locale --encoding=UTF8 >/dev/null
cat >> "$PGDATA/postgresql.conf" <<EOF
listen_addresses = ''
unix_socket_directories = '$SOCK_DIR'
port = $PGPORT
shared_preload_libraries = 'pg_cuvs'
cuvs.socket_path = '$DAEMON_SOCK'
cuvs.index_dir = '$IDX_DIR'
EOF

"$SERVER_BIN" --socket "$DAEMON_SOCK" --index-dir "$IDX_DIR" >"$WORKDIR/daemon.log" 2>&1 &
DAEMON_PID=$!
for _ in $(seq 1 50); do
    [ -S "$DAEMON_SOCK" ] && break
    sleep 0.1
done
[ -S "$DAEMON_SOCK" ] || { echo "FAIL: pg_cuvs_server socket not ready"; cat "$WORKDIR/daemon.log"; exit 1; }

"$PG_BIN/pg_ctl" -D "$PGDATA" -l "$WORKDIR/pg.log" start >/dev/null

PSQL="$PG_BIN/psql -h $SOCK_DIR -p $PGPORT -d postgres -v ON_ERROR_STOP=1 -Atq"

echo "== [2/6] Build vector / halfvec / bit (column + expression) ivfflat indexes"
$PSQL <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;

CREATE TABLE t_vec (id int primary key, v vector(4));
INSERT INTO t_vec
SELECT g, ARRAY[((g*37)%101)::real/100.0 + 0.05, ((g*53)%97)::real/100.0 + 0.05,
                ((g*71)%89)::real/100.0 + 0.05, ((g*83)%83)::real/100.0 + 0.05]::vector(4)
FROM generate_series(1, 80) g;

CREATE TABLE t_hv (id int primary key, h halfvec(4));
INSERT INTO t_hv SELECT id, v::halfvec(4) FROM t_vec;

CREATE TABLE t_bit (id int primary key, b bit(8), v vector(8));
INSERT INTO t_bit
SELECT g, ((g*19+7)%256)::bit(8),
       ARRAY[
           CASE WHEN ((g*19+7)&128)<>0 THEN 1.0 ELSE -1.0 END,
           CASE WHEN ((g*19+7)&64)<>0  THEN 1.0 ELSE -1.0 END,
           CASE WHEN ((g*19+7)&32)<>0  THEN 1.0 ELSE -1.0 END,
           CASE WHEN ((g*19+7)&16)<>0  THEN 1.0 ELSE -1.0 END,
           CASE WHEN ((g*19+7)&8)<>0   THEN 1.0 ELSE -1.0 END,
           CASE WHEN ((g*19+7)&4)<>0   THEN 1.0 ELSE -1.0 END,
           CASE WHEN ((g*19+7)&2)<>0   THEN 1.0 ELSE -1.0 END,
           CASE WHEN ((g*19+7)&1)<>0   THEN 1.0 ELSE -1.0 END
       ]::vector(8)
FROM generate_series(1, 80) g;

SELECT pg_cuvs_build_ivfflat('t_vec'::regclass, 'v', 't_vec_ivf', 4, 'vector_l2_ops');
SELECT pg_cuvs_build_ivfflat('t_hv'::regclass,  'h', 't_hv_ivf',  4, 'halfvec_cosine_ops');
SELECT pg_cuvs_build_ivfflat('t_bit'::regclass, 'b', 't_bit_col_ivf', 4, 'bit_hamming_ops');
SELECT pg_cuvs_build_ivfflat('t_bit'::regclass, 'binary_quantize(v)::bit(8)', 't_bit_expr_ivf', 4, 'bit_hamming_ops');
SQL

verify_all_formats() {
    local phase="$1"
    local out
    out="$($PSQL <<'SQL'
SET enable_seqscan = off;
SET ivfflat.probes = 4;

WITH a AS (SELECT array_agg(id) ids FROM (SELECT id FROM t_vec ORDER BY v <-> '[0.2,0.4,0.6,0.8]'::vector(4), id LIMIT 5) s),
     b AS (SELECT array_agg(id) ids FROM (SELECT id FROM t_vec ORDER BY (v <-> '[0.2,0.4,0.6,0.8]'::vector(4))+0.0, id LIMIT 5) s)
SELECT 'vec=' || (a.ids = b.ids)::text FROM a, b;

WITH a AS (SELECT array_agg(id) ids FROM (SELECT id FROM t_hv ORDER BY h <=> '[0.2,0.4,0.6,0.8]'::halfvec(4), id LIMIT 5) s),
     b AS (SELECT array_agg(id) ids FROM (SELECT id FROM t_hv ORDER BY (h <=> '[0.2,0.4,0.6,0.8]'::halfvec(4))+0.0, id LIMIT 5) s)
SELECT 'hv=' || (a.ids = b.ids)::text FROM a, b;

WITH a AS (SELECT array_agg(id) ids FROM (SELECT id FROM t_bit ORDER BY b <~> B'10101010', id LIMIT 5) s),
     b AS (SELECT array_agg(id) ids FROM (SELECT id FROM t_bit ORDER BY (b <~> B'10101010')+0, id LIMIT 5) s)
SELECT 'bit_col=' || (a.ids = b.ids)::text FROM a, b;

WITH a AS (SELECT array_agg(id) ids FROM (SELECT id FROM t_bit ORDER BY binary_quantize(v)::bit(8) <~> B'10101010', id LIMIT 5) s),
     b AS (SELECT array_agg(id) ids FROM (SELECT id FROM t_bit ORDER BY (binary_quantize(v)::bit(8) <~> B'10101010')+0, id LIMIT 5) s)
SELECT 'bit_expr=' || (a.ids = b.ids)::text FROM a, b;
SQL
)"
    echo "   [$phase] $out"
    for key in vec hv bit_col bit_expr; do
        echo "$out" | grep -qx "${key}=true" || { echo "FAIL [$phase]: ${key} mismatch"; exit 1; }
    done
}

echo "== [3/6] Stop pg_cuvs_server and verify daemon-independent search + DML"
kill "$DAEMON_PID"
wait "$DAEMON_PID" 2>/dev/null || true
DAEMON_PID=""
rm -f "$DAEMON_SOCK"

verify_all_formats "daemon_stopped"
$PSQL -c "INSERT INTO t_vec VALUES (9001, '[0.2,0.4,0.6,0.8]');" >/dev/null
top1="$($PSQL -c "SET enable_seqscan = off; SET ivfflat.probes = 4; SELECT id FROM t_vec ORDER BY v <-> '[0.2,0.4,0.6,0.8]'::vector(4) LIMIT 1;")"
[ "$top1" = "9001" ] || { echo "FAIL [daemon_stopped DML]: expected top1=9001, got $top1"; exit 1; }

echo "== [4/6] CHECKPOINT + clean pg_ctl restart (daemon still stopped)"
$PSQL -c "CHECKPOINT;" >/dev/null
"$PG_BIN/pg_ctl" -D "$PGDATA" -l "$WORKDIR/pg.log" restart >/dev/null
verify_all_formats "clean_restart"

echo "== [5/6] Restart daemon, build fresh index + INSERT WITHOUT CHECKPOINT, then pg_ctl -m immediate crash"
"$SERVER_BIN" --socket "$DAEMON_SOCK" --index-dir "$IDX_DIR" >"$WORKDIR/daemon2.log" 2>&1 &
DAEMON_PID=$!
for _ in $(seq 1 50); do
    [ -S "$DAEMON_SOCK" ] && break
    sleep 0.1
done
[ -S "$DAEMON_SOCK" ] || { echo "FAIL: daemon restart failed"; exit 1; }

$PSQL <<'SQL'
CREATE TABLE t_crash (id int primary key, v vector(4));
INSERT INTO t_crash SELECT id, v FROM t_vec WHERE id <= 80;
SELECT pg_cuvs_build_ivfflat('t_crash'::regclass, 'v', 't_crash_ivf', 4, 'vector_l2_ops');
INSERT INTO t_crash VALUES (9999, '[0.1,0.1,0.1,0.1]');
SQL

kill "$DAEMON_PID"
wait "$DAEMON_PID" 2>/dev/null || true
DAEMON_PID=""
rm -f "$DAEMON_SOCK"

"$PG_BIN/pg_ctl" -D "$PGDATA" -m immediate stop >/dev/null
"$PG_BIN/pg_ctl" -D "$PGDATA" -l "$WORKDIR/pg.log" start >/dev/null

echo "== [6/6] Verify WAL crash recovery (daemon stopped)"
verify_all_formats "crash_recovery"
crash_top1="$($PSQL -c "SET enable_seqscan = off; SET ivfflat.probes = 4; SELECT id FROM t_crash ORDER BY v <-> '[0.1,0.1,0.1,0.1]'::vector(4) LIMIT 1;")"
[ "$crash_top1" = "9999" ] || { echo "FAIL [crash_recovery]: expected top1=9999, got $crash_top1"; exit 1; }

echo "PASS: ivfflat-export-restart.sh (daemon independence + clean restart + immediate crash WAL recovery)"
