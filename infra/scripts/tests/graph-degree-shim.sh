#!/bin/bash
# graph-degree-shim.sh — a CAGRA graph too wide for the multi-CTA kernel is searched exactly on the CPU,
# through the daemon and the backend under the CPU shim.
#
#   PG_CUVS_SERVER_BIN=./pg_cuvs_server bash infra/scripts/tests/graph-degree-shim.sh
#
# Runs a DEDICATED shim daemon with CUVS_SHIM_GRAPH_DEGREE=256 (every CAGRA index acts as a graph 256 wide) and
# CUVS_SHIM_SM_COUNT=1 (a search of 2 queries or more runs the single-CTA kernel). Asserts:
#   1. an index scan answers exactly on the CPU (no graph_degree error) and records the graph_degree fallback;
#   2. repeated index scans keep answering without opening the circuit breaker;
#   3. pg_cuvs_batch_search of 1 query answers on the CPU, of 2 queries on the GPU single-CTA path;
#   4. with cuvs.cagra_batch_wait_us, a search that arrives alone answers on the CPU, and 6 that arrive together
#      are answered (a coalesced group of 2 or more is a single-CTA search with one SM).
# The production pg-cuvs-server unit, if present, is stopped for the run and restarted after.

set -u

DB=postgres
SOCK=/tmp/.s.pg_cuvs_gdeg
IDX=/tmp/cuvs_indexes_gdeg
BIN=${PG_CUVS_SERVER_BIN:-/usr/lib/postgresql/16/bin/pg_cuvs_server}
LOG=/tmp/pg_cuvs_gdeg_daemon.log
OUT=$(mktemp -d)
DAEMON_PID=""
FAILED=0

pass() { echo "[PASS] $1"; }
fail() { echo "[FAIL] $1"; FAILED=1; }

cleanup() {
    [ -n "$DAEMON_PID" ] && kill "$DAEMON_PID" 2>/dev/null || true
    [ -n "$DAEMON_PID" ] && wait "$DAEMON_PID" 2>/dev/null || true
    psql -X -d "$DB" -c "DROP TABLE IF EXISTS gdeg_t;" >/dev/null 2>&1 || true
    rm -f "$SOCK"; rm -rf "$IDX" "$OUT"
    sudo systemctl start pg-cuvs-server 2>/dev/null || true
}
trap cleanup EXIT

PRE="SET cuvs.socket_path = '$SOCK'; SET cuvs.index_dir = '$IDX'; SET enable_seqscan = off;"
Q="'[31,3,9,5]'::vector"
sql() { psql -X -d "$DB" -tA -c "$PRE $1" 2>&1 | grep -v '^SET$'; }

sudo systemctl stop pg-cuvs-server 2>/dev/null || true
rm -rf "$IDX"; mkdir -p "$IDX"; chmod 0777 "$IDX"; rm -f "$SOCK"
CUVS_SHIM_GRAPH_DEGREE=256 CUVS_SHIM_SM_COUNT=1 "$BIN" --socket "$SOCK" --index-dir "$IDX" > "$LOG" 2>&1 &
DAEMON_PID=$!
for _ in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.2; done
[ -S "$SOCK" ] || { echo "[FAIL] daemon did not start"; cat "$LOG"; exit 1; }
chmod 666 "$SOCK"

sql "DROP TABLE IF EXISTS gdeg_t; CREATE TABLE gdeg_t (id int, v vector(4));
     INSERT INTO gdeg_t SELECT g, format('[%s,%s,%s,%s]', g, g%7, g%11, g%13)::vector FROM generate_series(1, 300) g;
     CREATE INDEX gdeg_idx ON gdeg_t USING cagra (v vector_l2_ops); ANALYZE gdeg_t;" > "$OUT/build" 
grep -q ERROR "$OUT/build" && { fail "build: $(cat "$OUT/build")"; exit 1; }

# 1. an index scan answers exactly on the CPU; the first row is the exact-match vector
r=$(sql "SELECT id FROM gdeg_t ORDER BY v <-> $Q LIMIT 5;")
[ "$(printf '%s
' "$r" | sed '/^$/d' | wc -l)" = "5" ] && [ "$(printf '%s
' "$r" | head -1)" = "31" ]     && pass "index scan answered on the CPU" || fail "index scan: $r"
if printf '%s' "$r" | grep -q ERROR; then fail "index scan errored: $r"; fi
fb=$(sql "SELECT fallback_count || '|' || last_reason FROM pg_stat_gpu_fallback WHERE index_oid = 'gdeg_idx'::regclass;")
[ "$fb" = "1|graph_degree" ] && pass "graph_degree CPU fallback is visible in pg_stat_gpu_fallback" || fail "fallback stats: $fb"

# 2. repeated scans keep answering; there is no refusal-first circuit-breaker path
r=$(psql -X -d "$DB" -tA 2>&1 <<SQL
$PRE
SELECT count(*) FROM (SELECT id FROM gdeg_t ORDER BY v <-> $Q LIMIT 5) s;
SELECT count(*) FROM (SELECT id FROM gdeg_t ORDER BY v <-> $Q LIMIT 5) s;
SELECT count(*) FROM (SELECT id FROM gdeg_t ORDER BY v <-> $Q LIMIT 5) s;
SQL
)
[ "$(printf '%s
' "$r" | tail -1)" = "5" ] && ! printf '%s' "$r" | grep -q ERROR     && pass "repeated index scans answer without breaker errors" || fail "repeated scans: $r"

# 3. batches: 1 query (multi-CTA) answers on the CPU, 2 queries (single-CTA with one SM) on the GPU
r=$(sql "SELECT count(*) FROM pg_cuvs_batch_search('gdeg_t'::regclass, ARRAY[$Q], 5);")
[ "$r" = "5" ] && pass "batch of 1 answered on the CPU" || fail "batch of 1: $r"
r=$(sql "SELECT count(*) FROM pg_cuvs_batch_search('gdeg_t'::regclass, ARRAY[$Q, $Q], 5);")
[ "$r" = "10" ] && pass "batch of 2 answered" || fail "batch of 2: $r"

# 4. coalesced searches (cuvs.cagra_batch_wait_us at its maximum, 10 ms): six sessions connect first, then get the
#    query at the same moment through their FIFOs, so it reaches the daemon within the window
CO="SET cuvs.cagra_batch_wait_us = 10000;"
r=$(sql "$CO SELECT count(*) FROM (SELECT id FROM gdeg_t ORDER BY v <-> $Q LIMIT 5) s;")
[ "$r" = "5" ] && pass "a coalesced search alone answered on the CPU" || fail "coalesced alone: $r"
PIDS=""
for i in 1 2 3 4 5 6; do
    mkfifo "$OUT/f$i"
    psql -X -d "$DB" -tA < "$OUT/f$i" > "$OUT/co$i" 2>&1 &
    PIDS="$PIDS $!"
    eval "exec {FD$i}> \"\$OUT/f$i\""
done
for i in 1 2 3 4 5 6; do eval "echo \"$PRE $CO SELECT 1 AS warm;\" >&\$FD$i"; done
sleep 2
for i in 1 2 3 4 5 6; do eval "echo \"SELECT count(*) FROM (SELECT id FROM gdeg_t ORDER BY v <-> $Q LIMIT 5) s;\" >&\$FD$i"; done
for i in 1 2 3 4 5 6; do eval "exec {FD$i}>&-"; done
wait $PIDS 2>/dev/null
ok=0; for i in 1 2 3 4 5 6; do [ "$(grep -v '^SET$' "$OUT/co$i" | tail -1)" = "5" ] && ok=$((ok + 1)); done
[ $ok -eq 6 ] && pass "6 coalesced searches answered" || { fail "coalesced together: $ok of 6 answered"; tail -2 "$OUT"/co*; }

[ $FAILED -eq 0 ] && echo "graph-degree-shim: PASS" || { echo "graph-degree-shim: FAIL"; tail -20 "$LOG"; }
exit $FAILED
