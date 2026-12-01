#!/usr/bin/env bash
# auto-compact-worker-e2e.sh: the background worker must really execute
# REINDEX INDEX CONCURRENTLY when extend_count crosses its threshold (#240).
# usage: [PG_CONFIG=pg_config] auto-compact-worker-e2e.sh [pg_cuvs_server]
set -u

SERVER=${1:-./pg_cuvs_server}
PG_CONFIG=${PG_CONFIG:-pg_config}
[ -x "$SERVER" ] || { echo "no server binary: $SERVER"; exit 2; }
BIN=$("$PG_CONFIG" --bindir) || exit 2
R=$(mktemp -d "${TMPDIR:-/tmp}/cuvs-acw.XXXXXX") || exit 2
mkdir "$R/idx"
export PGHOST=$R PGPORT=5432 PGDATABASE=postgres PGUSER=runner
DP=

cleanup() {
    local rc=$?
    "$BIN/pg_ctl" -D "$R/p" -m immediate stop > /dev/null 2>&1
    [ -z "$DP" ] || kill -9 "$DP" 2>/dev/null
    [ -z "$DP" ] || wait "$DP" 2>/dev/null
    if [ "$rc" = 0 ]; then rm -rf "$R"; else echo "logs kept in $R"; fi
}
trap cleanup EXIT

"$BIN/initdb" -D "$R/p" -U runner -A trust > "$R/initdb.log" 2>&1 || { echo "initdb failed"; exit 2; }
cat >> "$R/p/postgresql.conf" <<CONF
shared_preload_libraries = 'pg_cuvs'
cuvs.socket_path = '$R/s'
cuvs.index_dir = '$R/idx'
cuvs.itopk_size = 512
cuvs.max_stale_fraction = 1
cuvs.auto_compact = on
cuvs.auto_compact_database = 'postgres'
cuvs.auto_compact_check_interval = 1
cuvs.auto_compact_threshold = 0.01
client_min_messages = warning
log_min_messages = info
unix_socket_directories = '$R'
listen_addresses = ''
autovacuum = off
CONF
"$SERVER" --socket "$R/s" --index-dir "$R/idx" > "$R/daemon.log" 2>&1 &
DP=$!
for _ in $(seq 100); do [ -S "$R/s" ] && break; sleep 0.1; done
[ -S "$R/s" ] || { echo "the daemon did not start"; tail -5 "$R/daemon.log"; exit 2; }
"$BIN/pg_ctl" -D "$R/p" -l "$R/pg.log" -w start > /dev/null || { echo "PostgreSQL did not start"; exit 2; }

q() { "$BIN/psql" -qAtX -v ON_ERROR_STOP=1 "$@"; }
q -c "CREATE EXTENSION vector" -c "CREATE EXTENSION pg_cuvs" \
  -c "CREATE TABLE acw (id int, v vector(4)) WITH (autovacuum_enabled = false)" \
  -c "INSERT INTO acw SELECT g, ('['||g||',1,0,0]')::vector FROM generate_series(1,100) g" \
  -c "CREATE INDEX acw_i ON acw USING cagra (v vector_l2_ops)" || { echo "setup failed"; exit 2; }
q -c "INSERT INTO acw SELECT g, ('['||(g*10)||',1,0,0]')::vector FROM generate_series(101,105) g" \
  -c "SET enable_seqscan = off" \
  -c "SELECT count(*) FROM acw WHERE v <-> '[10,1,0,0]'::vector < 100000" > /dev/null
before=$(q -c "SELECT 'acw_i'::regclass::oid") || exit 2
[ -n "$before" ] || { echo "no index oid before"; exit 2; }

after=$before
for _ in $(seq 300); do
    after=$(q -c "SELECT 'acw_i'::regclass::oid" 2>/dev/null || echo unknown)
    [ "$after" != "$before" ] && break
    sleep 0.1
done
if [ "$after" = "$before" ]; then
    echo "FAIL auto_compact_worker oid stayed $before"
    grep -E "compaction|REINDEX|cannot execute" "$R/pg.log" | tail -10 || true
    exit 1
fi
rows=$(q -c "SELECT count(*) FROM acw") || exit 2
[ "$rows" = 105 ] || { echo "INVALID row count $rows"; exit 2; }
echo "PASS auto_compact_worker oid:$before->$after rows=$rows"
exit 0
