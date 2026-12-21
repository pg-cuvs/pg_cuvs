#!/bin/sh
# Regression test for WBS 1.3.23: flat and ivfpq transactional REINDEX recovery
# across crash + restart, split-UID, immediate post-crash INSERT on flat,
# PREPARE TRANSACTION 0A000 refusal, and ivfpq .tombstone cleanup/restore.
#
# Scenarios:
#   1) flat-same-crash:    flat with .delta+.tombstone, BEGIN;REINDEX;ROLLBACK + immediate PG crash + XID reuse probe
#   2) ivfpq-same-crash:   ivfpq with .tombstone, BEGIN;REINDEX;ROLLBACK + immediate PG crash + XID reuse probe
#   3) flat-split-crash:   flat split-UID (postgres/cuvsd, 0770), ROLLBACK + daemon/PG restart + immediate INSERT
#   4) ivfpq-split-crash:  ivfpq split-UID (postgres/cuvsd, sticky 1777), ROLLBACK + daemon/PG restart + committed REINDEX
#   5) flat-2pc-refusal:   flat BEGIN; REINDEX; PREPARE TRANSACTION -> 0A000 refusal, prior index intact
#   6) ivfpq-2pc-refusal:  ivfpq BEGIN; REINDEX; PREPARE TRANSACTION -> 0A000 refusal, prior index intact
#   7) flat-daemon-crash:  flat REINDEX uncommitted when BOTH daemon and PG crash -> auto-recovery on first query
#   8) ivfpq-daemon-crash: ivfpq REINDEX uncommitted (with .tombstone) when BOTH daemon and PG crash -> auto-recovery
set -u

BUILD_DIR="${BUILD_DIR:-$(pwd)}"
PKGLIBDIR=$(pg_config --pkglibdir)
EXTDIR="$(pg_config --sharedir)/extension"
if ! cmp -s "$BUILD_DIR/pg_cuvs.so" "$PKGLIBDIR/pg_cuvs.so" 2>/dev/null; then
  install -m 755 "$BUILD_DIR/pg_cuvs.so" "$PKGLIBDIR/pg_cuvs.so" || exit 1
fi
if ! cmp -s "$BUILD_DIR/pg_cuvs.control" "$EXTDIR/pg_cuvs.control" 2>/dev/null; then
  install -m 644 "$BUILD_DIR/pg_cuvs.control" "$EXTDIR/pg_cuvs.control" || exit 1
fi
if [ -d "$BUILD_DIR/sql" ]; then
  for f in "$BUILD_DIR"/sql/*.sql; do
    [ -f "$f" ] || continue
    bn=$(basename "$f")
    cmp -s "$f" "$EXTDIR/$bn" 2>/dev/null || install -m 644 "$f" "$EXTDIR/$bn" || true
  done
fi

STAGE_DIR=$(mktemp -d /tmp/cuvs_wbs1323_bin.XXXXXX) || exit 1
chmod 0755 "$STAGE_DIR"
SERVER_BIN="$STAGE_DIR/pg_cuvs_server_test"
DAEMON_PIDFILE="$STAGE_DIR/daemon.pid"
install -m 755 "$BUILD_DIR/pg_cuvs_server_test" "$SERVER_BIN" || { rm -rf "$STAGE_DIR"; exit 1; }
kill_daemons() {
  if [ -f "$DAEMON_PIDFILE" ]; then
    dpid=$(cat "$DAEMON_PIDFILE" 2>/dev/null || true)
    [ -n "$dpid" ] && kill -9 "$dpid" 2>/dev/null || true
    rm -f "$DAEMON_PIDFILE"
  fi
  for p in /proc/[0-9]*/cmdline; do
    [ -r "$p" ] || continue
    if tr '\0' ' ' < "$p" 2>/dev/null | grep -Fq "$SERVER_BIN"; then
      pid=${p#/proc/}; pid=${pid%/cmdline}
      kill -9 "$pid" 2>/dev/null || true
    fi
  done
  [ -n "${SOCK:-}" ] && rm -f "$SOCK"
}
trap 'kill_daemons; rm -rf "$STAGE_DIR"' EXIT

if command -v groupadd >/dev/null 2>&1; then
  getent group cuvsgrp >/dev/null 2>&1 || groupadd -g 10050 cuvsgrp
  id -u cuvsd >/dev/null 2>&1 || useradd -M -N -u 10001 -g cuvsgrp -s /bin/sh cuvsd
  usermod -aG cuvsgrp postgres >/dev/null 2>&1 || true
else
  addgroup -g 10050 cuvsgrp 2>/dev/null || true
  adduser -D -u 10001 -G cuvsgrp cuvsd 2>/dev/null || true
  addgroup postgres cuvsgrp 2>/dev/null || true
fi

PG_BIN="$(pg_config --bindir 2>/dev/null || echo /usr/lib/postgresql/16/bin)"
PG_PORT="${WBS1323_RECOVERY_PORT:-5441}"
PG_UID=$(id -u postgres)
FAILS=0
PASSED=0

run_pg_cmd() {
  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' $1"
}
PSQL="run_pg_cmd"

setup_env() {
  NAME="$1"; DUSER="$2"; DIR_OWNER="$3"; DIR_MODE="$4"; DUID="$5"; MAX_PREP="${6:-0}"
  PGDATA="/tmp/pgdata_1323_${NAME}"
  IDXDIR="/tmp/idx_1323_${NAME}"
  SOCKDIR="/tmp/sock_1323_${NAME}"
  SOCK="$SOCKDIR/cuvs.sock"
  rm -rf "$PGDATA" "$IDXDIR" "$SOCKDIR" "/tmp/pg_1323_${NAME}.log" "/tmp/daemon_1323_${NAME}.log" "/tmp/initdb_1323_${NAME}.log"
  mkdir -p "$PGDATA" "$IDXDIR" "$SOCKDIR"
  touch "/tmp/pg_1323_${NAME}.log" "/tmp/daemon_1323_${NAME}.log"
  chown -R postgres:postgres "$PGDATA" "/tmp/pg_1323_${NAME}.log"
  chown "$DIR_OWNER" "$IDXDIR"
  chmod "$DIR_MODE" "$IDXDIR"
  if [ "$DUSER" = "postgres" ]; then
    chown postgres:postgres "$SOCKDIR" "/tmp/daemon_1323_${NAME}.log"
    chmod 0700 "$SOCKDIR"
  else
    chown cuvsd:cuvsgrp "$SOCKDIR" "/tmp/daemon_1323_${NAME}.log"
    chmod 0770 "$SOCKDIR"
  fi
  su -s /bin/sh postgres -c "'$PG_BIN/initdb' -D '$PGDATA' --no-locale --encoding=UTF8 >'/tmp/initdb_1323_${NAME}.log' 2>&1" || return 1
  cat >> "$PGDATA/postgresql.conf" <<EOF
listen_addresses = ''
unix_socket_directories = '$PGDATA'
port = $PG_PORT
shared_preload_libraries = 'pg_cuvs'
max_prepared_transactions = $MAX_PREP
cuvs.socket_path = '$SOCK'
cuvs.index_dir = '$IDXDIR'
cuvs.daemon_uid = $DUID
EOF
  return 0
}

start_d() {
  NAME="$1"; DUSER="$2"
  kill_daemons
  sleep 0.2
  rm -f "$SOCK" "$DAEMON_PIDFILE"
  touch "$DAEMON_PIDFILE" && chown "$DUSER" "$DAEMON_PIDFILE"
  su -s /bin/sh "$DUSER" -c "umask 007; echo \$\$ > '$DAEMON_PIDFILE'; exec '$SERVER_BIN' --socket '$SOCK' --index-dir '$IDXDIR' >>'/tmp/daemon_1323_${NAME}.log' 2>&1" &
  for _ in $(seq 1 25); do
    [ -S "$SOCK" ] && { chmod 0660 "$SOCK"; return 0; }
    sleep 0.2
  done
  return 1
}

start_pg() {
  NAME="$1"
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -l '/tmp/pg_1323_${NAME}.log' -w start >/dev/null"
}

stop_env() {
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -m fast stop >/dev/null" 2>/dev/null || true
  kill_daemons
}

check_case() {
  LABEL="$1"; COND="$2"; DETAIL="$3"
  echo "$LABEL: $DETAIL"
  if [ "$COND" = "1" ]; then
    echo "RESULT $LABEL: GREEN (PASS)"
    PASSED=$((PASSED + 1))
  else
    echo "RESULT $LABEL: RED (FAIL)"
    FAILS=$((FAILS + 1))
  fi
}

query_gpu_check() {
  TBL="$1"; IDX="$2"; QVEC="$3"
  $PSQL "psql -qAt" <<SQL 2>/dev/null || echo "err"
SET enable_seqscan = off;
SET cuvs.k = 10;
SET cuvs.ivfpq_n_probes = 4;
WITH ans AS (
  SELECT string_agg(id::text, ',' ORDER BY d, id) AS v
  FROM (SELECT id, v <-> '${QVEC}'::vector AS d FROM ${TBL} ORDER BY v <-> '${QVEC}'::vector LIMIT 5) s
),
plan AS (
  SELECT EXISTS (
    SELECT 1 FROM pg_catalog.pg_class WHERE relname = '${IDX}'
  ) AS ok
)
SELECT
  (SELECT v FROM ans) || '|' ||
  (SELECT current || ':' || reason FROM pg_cuvs_build_identity_status() WHERE index = '${IDX}'::regclass) || '|' ||
  coalesce((SELECT fallback_count::text || ':' || last_reason FROM pg_stat_gpu_fallback WHERE index_oid = '${IDX}'::regclass), '0:none');
SQL
}

explain_uses_index() {
  TBL="$1"; QVEC="$2"
  $PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 10; SET cuvs.ivfpq_n_probes = 4; EXPLAIN (COSTS OFF) SELECT id FROM ${TBL} ORDER BY v <-> '${QVEC}'::vector LIMIT 5;\"" 2>/dev/null | grep -q "Index Scan" && echo "1" || echo "0"
}

# 1. flat-same-crash: flat with .delta + .tombstone, ROLLBACK + immediate PG crash + XID reuse probe
run_flat_same_crash() {
  setup_env "fsc" postgres "postgres:postgres" 0700 -1 && start_d "fsc" postgres && start_pg "fsc" || {
    check_case "flat-same-crash" 0 "setup failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE t_fsc (id int primary key, v vector(4));
INSERT INTO t_fsc SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 100) i;
CREATE INDEX i_fsc ON t_fsc USING flat (v vector_l2_ops);
INSERT INTO t_fsc VALUES (201, '[0.5,0,0,0]');
DELETE FROM t_fsc WHERE id = 1;
VACUUM t_fsc;
BEGIN; REINDEX INDEX i_fsc; ROLLBACK;
SQL
  RC=$?
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -m immediate stop >/dev/null" 2>/dev/null || true
  start_pg "fsc" || RC=1
  $PSQL "psql -qAt -c 'CREATE TABLE reuse_probe(a int);'" >/dev/null 2>&1 || RC=1
  IDX_USED=$(explain_uses_index "t_fsc" "[0.5,0,0,0]")
  RES=$(query_gpu_check "t_fsc" "i_fsc" "[0.5,0,0,0]")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$IDX_USED" = "1" ] && [ "$RES" = "201,2,3,4,5|true:current|0:none" ] && [ "$LEFT" = "0" ] && OK=1
  check_case "flat-same-crash" "$OK" "rc=$RC idx_used=$IDX_USED res=$RES left=$LEFT"
  stop_env
}

# 2. ivfpq-same-crash: ivfpq with .tombstone, ROLLBACK + immediate PG crash + XID reuse probe
run_ivfpq_same_crash() {
  setup_env "qsc" postgres "postgres:postgres" 0700 -1 && start_d "qsc" postgres && start_pg "qsc" || {
    check_case "ivfpq-same-crash" 0 "setup failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE t_qsc (id int primary key, v vector(4));
INSERT INTO t_qsc SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX i_qsc ON t_qsc USING ivfpq (v vector_l2_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
DELETE FROM t_qsc WHERE id <= 2;
VACUUM t_qsc;
BEGIN; REINDEX INDEX i_qsc; ROLLBACK;
SQL
  RC=$?
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -m immediate stop >/dev/null" 2>/dev/null || true
  start_pg "qsc" || RC=1
  $PSQL "psql -qAt -c 'CREATE TABLE reuse_probe(a int);'" >/dev/null 2>&1 || RC=1
  IDX_USED=$(explain_uses_index "t_qsc" "[1,0,0,0]")
  RES=$(query_gpu_check "t_qsc" "i_qsc" "[1,0,0,0]")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$IDX_USED" = "1" ] && [ "$RES" = "3,4,5,6,7|true:current|0:none" ] && [ "$LEFT" = "0" ] && OK=1
  check_case "ivfpq-same-crash" "$OK" "rc=$RC idx_used=$IDX_USED res=$RES left=$LEFT"
  stop_env
}

# 3. flat-split-crash: split-UID 0770 + ROLLBACK (deferred) + daemon/PG restart + immediate INSERT before first SELECT
run_flat_split_crash() {
  setup_env "fspl" cuvsd "cuvsd:cuvsgrp" 0770 10001 && start_d "fspl" cuvsd && start_pg "fspl" || {
    check_case "flat-split-crash" 0 "setup failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE t_fspl (id int primary key, v vector(4));
INSERT INTO t_fspl SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 100) i;
CREATE INDEX i_fspl ON t_fspl USING flat (v vector_l2_ops);
INSERT INTO t_fspl VALUES (201, '[0.6,0,0,0]');
BEGIN; REINDEX INDEX i_fspl; ROLLBACK;
SQL
  RC=$?
  # Restart both daemon and PG while split-UID rollback intent is still deferred on disk
  kill_daemons
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -m immediate stop >/dev/null" 2>/dev/null || true
  start_d "fspl" cuvsd && start_pg "fspl" || RC=1
  # Immediate INSERT while intent is pending: must recover and record row (or never silently drop row)
  $PSQL "psql -v ON_ERROR_STOP=1 -c \"INSERT INTO t_fspl VALUES (202, '[0.2,0,0,0]');\"" >/dev/null 2>&1 || RC=1
  IDX_USED=$(explain_uses_index "t_fspl" "[0.2,0,0,0]")
  RES=$(query_gpu_check "t_fspl" "i_fspl" "[0.2,0,0,0]")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  UID_V=$(stat -c '%u' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  OK=0
  [ "$RC" = "0" ] && [ "$IDX_USED" = "1" ] && [ "$RES" = "202,201,1,2,3|true:current|0:none" ] && [ "$LEFT" = "0" ] && [ "$UID_V" = "$PG_UID" ] && OK=1
  check_case "flat-split-crash" "$OK" "rc=$RC idx_used=$IDX_USED res=$RES left=$LEFT uid=$UID_V"
  stop_env
}

# 4. ivfpq-split-crash: split-UID sticky 1777 + .tombstone + ROLLBACK + restart + committed REINDEX cleans .tombstone
run_ivfpq_split_crash() {
  setup_env "qspl" cuvsd "root:root" 1777 10001 && start_d "qspl" cuvsd && start_pg "qspl" || {
    check_case "ivfpq-split-crash" 0 "setup failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE t_qspl (id int primary key, v vector(4));
INSERT INTO t_qspl SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX i_qspl ON t_qspl USING ivfpq (v vector_l2_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
DELETE FROM t_qspl WHERE id <= 3;
VACUUM t_qspl;
BEGIN; REINDEX INDEX i_qspl; ROLLBACK;
SQL
  RC=$?
  kill_daemons
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -m immediate stop >/dev/null" 2>/dev/null || true
  start_d "qspl" cuvsd && start_pg "qspl" || RC=1
  IDX_USED=$(explain_uses_index "t_qspl" "[1,0,0,0]")
  RES=$(query_gpu_check "t_qspl" "i_qspl" "[1,0,0,0]")
  TOMB_RB=$(ls "$IDXDIR"/*.tombstone 2>/dev/null | wc -l | tr -d ' ')
  LEFT_RB=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  # Now run a committed REINDEX: must remove .tombstone and serve via GPU
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX i_qspl;'" >/dev/null 2>&1 || RC=1
  IDX_USED2=$(explain_uses_index "t_qspl" "[1,0,0,0]")
  RES2=$(query_gpu_check "t_qspl" "i_qspl" "[1,0,0,0]")
  TOMB_CM=$(ls "$IDXDIR"/*.tombstone 2>/dev/null | wc -l | tr -d ' ')
  LEFT_CM=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$IDX_USED" = "1" ] && [ "$RES" = "4,5,6,7,8|true:current|0:none" ] && [ "$TOMB_RB" = "1" ] && [ "$LEFT_RB" = "0" ] && \
    [ "$IDX_USED2" = "1" ] && [ "$RES2" = "4,5,6,7,8|true:current|0:none" ] && [ "$TOMB_CM" = "0" ] && [ "$LEFT_CM" = "0" ] && OK=1
  check_case "ivfpq-split-crash" "$OK" "rc=$RC rb=($IDX_USED,$RES,tomb=$TOMB_RB,left=$LEFT_RB) cm=($IDX_USED2,$RES2,tomb=$TOMB_CM,left=$LEFT_CM)"
  stop_env
}

# 5-6. PREPARE TRANSACTION 0A000 refusal for flat and ivfpq (matching legacy CAGRA)
run_2pc_case() {
  LABEL="$1"; AM="$2"; WITH_CLAUSE="$3"
  setup_env "$LABEL" postgres "postgres:postgres" 0700 -1 4 && start_d "$LABEL" postgres && start_pg "$LABEL" || {
    check_case "$LABEL" 0 "setup failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<SQL
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE t_2pc (id int primary key, v vector(4));
INSERT INTO t_2pc SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX i_2pc ON t_2pc USING ${AM} (v vector_l2_ops) ${WITH_CLAUSE};
SQL
  RC=$?
  ERR=$($PSQL "psql -v VERBOSITY=verbose" 2>&1 <<SQL || true
BEGIN;
REINDEX INDEX i_2pc;
PREPARE TRANSACTION 'p_1323_${LABEL}';
SQL
)
  HAS_0A000=0
  echo "$ERR" | grep -q "0A000" && echo "$ERR" | grep -q "transactional legacy REINDEX does not support prepared transactions" && HAS_0A000=1
  # If PREPARE TRANSACTION unexpectedly succeeded (e.g. unpatched main / mutation),
  # release its AccessExclusiveLock so post-check queries do not hang.
  if [ "$HAS_0A000" = "0" ]; then
    $PSQL "psql -c \"ROLLBACK PREPARED 'p_1323_${LABEL}';\"" >/dev/null 2>&1 || true
  fi
  # Because PREPARE TRANSACTION errored and rolled back the transaction, prior generation must be restored!
  IDX_USED=$(explain_uses_index "t_2pc" "[1,0,0,0]")
  RES=$(query_gpu_check "t_2pc" "i_2pc" "[1,0,0,0]")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$HAS_0A000" = "1" ] && [ "$IDX_USED" = "1" ] && [ "$RES" = "1,2,3,4,5|true:current|0:none" ] && [ "$LEFT" = "0" ] && OK=1
  check_case "$LABEL" "$OK" "rc=$RC has_0a000=$HAS_0A000 idx_used=$IDX_USED res=$RES left=$LEFT"
  stop_env
}

# 7-8. Uncommitted REINDEX crashed mid-transaction (PG -m immediate + daemon kill -9 BEFORE ROLLBACK)
run_uncommitted_crash_case() {
  LABEL="$1"; AM="$2"; WITH_CLAUSE="$3"; EXTRA_PREP="$4"; EXPECT_ANS="$5"
  setup_env "$LABEL" postgres "postgres:postgres" 0700 -1 && start_d "$LABEL" postgres && start_pg "$LABEL" || {
    check_case "$LABEL" 0 "setup failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<SQL
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE t_uc (id int primary key, v vector(4));
INSERT INTO t_uc SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX i_uc ON t_uc USING ${AM} (v vector_l2_ops) ${WITH_CLAUSE};
${EXTRA_PREP}
SQL
  RC=$?
  # Hold an open transaction AFTER REINDEX finished building on disk, then crash both daemon and PG
  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' psql -qAt" >/tmp/uc_${LABEL}.out 2>&1 <<'SQL' &
BEGIN;
REINDEX INDEX i_uc;
SELECT 'BUILT';
SELECT pg_sleep(30);
SQL
  HOLDER_PID=$!
  BUILT=0
  for _ in $(seq 1 50); do
    if grep -q "BUILT" /tmp/uc_${LABEL}.out 2>/dev/null; then BUILT=1; break; fi
    sleep 0.2
  done
  kill_daemons
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -m immediate stop >/dev/null" 2>/dev/null || true
  wait "$HOLDER_PID" 2>/dev/null || true
  rm -f /tmp/uc_${LABEL}.out
  # Verify intent directory survived the crash before recovery
  INTENT_BEFORE=$(ls -d "$IDXDIR"/.legacy-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  start_d "$LABEL" postgres && start_pg "$LABEL" || RC=1
  IDX_USED=$(explain_uses_index "t_uc" "[1,0,0,0]")
  RES=$(query_gpu_check "t_uc" "i_uc" "[1,0,0,0]")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$BUILT" = "1" ] && [ "$INTENT_BEFORE" = "1" ] && [ "$IDX_USED" = "1" ] && [ "$RES" = "${EXPECT_ANS}|true:current|0:none" ] && [ "$LEFT" = "0" ] && OK=1
  check_case "$LABEL" "$OK" "rc=$RC built=$BUILT intent_before=$INTENT_BEFORE idx_used=$IDX_USED res=$RES left=$LEFT"
  stop_env
}

run_flat_same_crash
run_ivfpq_same_crash
run_flat_split_crash
run_ivfpq_split_crash
run_2pc_case "flat-2pc-refusal" "flat" ""
run_2pc_case "ivfpq-2pc-refusal" "ivfpq" "WITH (n_lists = 4, pq_bits = 8, pq_dim = 2)"
run_uncommitted_crash_case "flat-daemon-crash" "flat" "" "INSERT INTO t_uc VALUES (201, '[0.5,0,0,0]'); DELETE FROM t_uc WHERE id = 1; VACUUM t_uc;" "201,2,3,4,5"
run_uncommitted_crash_case "ivfpq-daemon-crash" "ivfpq" "WITH (n_lists = 4, pq_bits = 8, pq_dim = 2)" "DELETE FROM t_uc WHERE id <= 2; VACUUM t_uc;" "3,4,5,6,7"

TOTAL=$((PASSED + FAILS))
echo "============================================================"
echo "FLAT/IVFPQ REINDEX RECOVERY SUMMARY: ${PASSED}/${TOTAL} GREEN, ${FAILS}/${TOTAL} RED"
echo "============================================================"
exit $FAILS
