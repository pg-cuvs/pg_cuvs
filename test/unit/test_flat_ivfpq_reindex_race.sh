#!/bin/sh
# Deterministic concurrency, lifecycle, and crash-overlap regression test for
# WBS 1.3.23 (flat & ivfpq transactional legacy REINDEX recovery).
# Uses CUVS_TEST_HOOKS FIFO/latch gates (no LD_PRELOAD).
#
# Scenarios:
#   1) race-flat-delta-mid-restore:  Reader A paused before link(saved->stage) on .delta while Reader B runs
#   2) race-flat-delta-prelock:      Reader A paused after QUERY and before restore.lock while Reader B completes recovery
#   3) race-ivfpq-tombstone-race:    Reader A paused before link(saved->stage) on .tombstone while Reader B runs
#   4) flat-insert-after-reindex:    BEGIN; REINDEX; INSERT; COMMIT; and BEGIN; REINDEX; INSERT; ROLLBACK;
#   5) crash-then-vacuum-first:      Crash-restart then VACUUM (daemon down -> fail-closed; daemon up -> auto-recover)
#   6) crash-then-reindex-first:     Crash-restart then immediate REINDEX (flat & ivfpq) without prior SELECT
#   7) crash-then-drop-and-truncate: Crash-restart then DROP INDEX, committed TRUNCATE, and TRUNCATE+INSERT+REINDEX
#   8) manifest-missing-fail-closed: Damaged/missing PG archive manifest must fence to heap without unlinking live .delta
#   9) crash-then-prepare-and-rb:    Crash-restart then PREPARE TRANSACTION (0A000) and BEGIN; REINDEX; ROLLBACK;
#  10) crash-then-heap-rewrite-rb:   Crash-restart then rolled-back TRUNCATE+REINDEX (flat) / CLUSTER (ivfpq) must auto-recover
#  11) crash-delete-drift-recover:   Crash after INSERT+REINDEX then ANALYZE must not let stale delete_drift block recovery
#  12) crash-daemon-down-trunc-vac:  Crash then daemon-down committed TRUNCATE then daemon-up VACUUM must discard & pass
#  13) manifest-missing-reindex-rec: Damaged PG archive manifest must fence SELECT yet allow fresh REINDEX INDEX recovery
#  14) crash-daemon-down-drop-gc:    Crash then daemon-down DROP clears PG journal and pg_cuvs_gc_orphans(true) clears daemon dir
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

STAGE_DIR=$(mktemp -d /tmp/cuvs_wbs1323_race.XXXXXX) || exit 1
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

PG_BIN="$(pg_config --bindir 2>/dev/null || echo /usr/lib/postgresql/16/bin)"
PG_PORT="${WBS1323_RACE_PORT:-5443}"
FAILS=0
PASSED=0

run_pg_cmd() {
  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' $1"
}
PSQL="run_pg_cmd"

setup_env() {
  NAME="$1"
  PGDATA="/tmp/pgdata_1323r_${NAME}"
  IDXDIR="/tmp/idx_1323r_${NAME}"
  SOCKDIR="/tmp/sock_1323r_${NAME}"
  GATEDIR="/tmp/gate_1323r_${NAME}"
  SOCK="$SOCKDIR/cuvs.sock"
  rm -rf "$PGDATA" "$IDXDIR" "$SOCKDIR" "$GATEDIR" "/tmp/pg_1323r_${NAME}.log" "/tmp/daemon_1323r_${NAME}.log" "/tmp/initdb_1323r_${NAME}.log"
  mkdir -p "$PGDATA" "$IDXDIR" "$SOCKDIR" "$GATEDIR"
  touch "/tmp/pg_1323r_${NAME}.log" "/tmp/daemon_1323r_${NAME}.log"
  chown -R postgres:postgres "$PGDATA" "$IDXDIR" "$SOCKDIR" "$GATEDIR" "/tmp/pg_1323r_${NAME}.log" "/tmp/daemon_1323r_${NAME}.log"
  chmod 0700 "$IDXDIR" "$SOCKDIR" "$GATEDIR"
  su -s /bin/sh postgres -c "'$PG_BIN/initdb' -D '$PGDATA' --no-locale --encoding=UTF8 >'/tmp/initdb_1323r_${NAME}.log' 2>&1" || return 1
  cat >> "$PGDATA/postgresql.conf" <<EOF
listen_addresses = ''
unix_socket_directories = '$PGDATA'
port = $PG_PORT
max_prepared_transactions = 4
shared_preload_libraries = 'pg_cuvs'
cuvs.socket_path = '$SOCK'
cuvs.index_dir = '$IDXDIR'
EOF
  return 0
}

start_d() {
  NAME="$1"
  kill_daemons
  sleep 0.2
  rm -f "$SOCK" "$DAEMON_PIDFILE"
  touch "$DAEMON_PIDFILE" && chown postgres:postgres "$DAEMON_PIDFILE"
  su -s /bin/sh postgres -c "umask 007; echo \$\$ > '$DAEMON_PIDFILE'; exec '$SERVER_BIN' --socket '$SOCK' --index-dir '$IDXDIR' >>'/tmp/daemon_1323r_${NAME}.log' 2>&1" &
  for _ in $(seq 1 25); do
    [ -S "$SOCK" ] && { chmod 0660 "$SOCK"; return 0; }
    sleep 0.2
  done
  return 1
}

start_pg() {
  NAME="$1"; EXTRA_ENV="${2:-}"
  su -s /bin/sh postgres -c "$EXTRA_ENV '$PG_BIN/pg_ctl' -D '$PGDATA' -l '/tmp/pg_1323r_${NAME}.log' -w start >/dev/null"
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

explain_uses_index() {
  TBL="$1"; QVEC="$2"
  $PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 10; SET cuvs.ivfpq_n_probes = 4; EXPLAIN (COSTS OFF) SELECT id FROM ${TBL} ORDER BY v <-> '${QVEC}'::vector LIMIT 1;\"" 2>/dev/null | grep -q "Index Scan" && echo "1" || echo "0"
}

trigger_uncommitted_reindex_crash() {
  IDX="$1"; NAME="$2"; RESTART_ENV="${3:-}"
  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' psql -qAt" >/tmp/urc_${NAME}.out 2>&1 <<SQL &
BEGIN;
REINDEX INDEX ${IDX};
SELECT 'BUILT';
SELECT pg_sleep(30);
SQL
  HPID=$!
  BUILT=0
  for _ in $(seq 1 50); do
    if grep -q "BUILT" /tmp/urc_${NAME}.out 2>/dev/null; then BUILT=1; break; fi
    sleep 0.2
  done
  kill_daemons
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -m immediate stop >/dev/null" 2>/dev/null || true
  wait "$HPID" 2>/dev/null || true
  rm -f /tmp/urc_${NAME}.out
  [ "$BUILT" = "1" ] || return 1
  if [ "$RESTART_ENV" != "NO_RESTART" ]; then
    start_d "$NAME" && start_pg "$NAME" "$RESTART_ENV" || return 1
  fi
  return 0
}

# 1. Codex BLOCK repro: Reader A paused inside cuvs_legacy_pg_restore_file before link(saved->stage) on .delta
run_race_flat_delta_mid_restore() {
  setup_env "r1" && start_d "r1" && start_pg "r1" || { check_case "race-flat-delta-mid-restore" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE rx (id int primary key, v vector(4));
INSERT INTO rx SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
CREATE INDEX rx_i ON rx USING flat (v vector_l2_ops);
INSERT INTO rx VALUES (201, '[0.4,0,0,0]');
SQL
  RC=$?
  # Arm latch before restarting PG with CUVS_TEST_HOOKS gate active
  su -s /bin/sh postgres -c "touch '$GATEDIR/armed'"
  trigger_uncommitted_reindex_crash "rx_i" "r1" "CUVS_TEST_LEGACY_PG_RESTORE_GATE='$GATEDIR'" || RC=1

  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM rx ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" >/tmp/r1_a.out 2>/tmp/r1_a.err &
  APID=$!
  ENTERED=0
  for _ in $(seq 1 50); do
    if [ -e "$GATEDIR/entered" ]; then ENTERED=1; break; fi
    sleep 0.1
  done
  B_PLAN_IDX=$(explain_uses_index "rx" "[0.4,0,0,0]")
  B_ID=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM rx ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT_DURING_A=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  su -s /bin/sh postgres -c "touch '$GATEDIR/release'"
  wait "$APID" || RC=1
  A_ID=$(cat /tmp/r1_a.out 2>/dev/null | tr -d '[:space:]')
  rm -f /tmp/r1_a.out /tmp/r1_a.err

  DELTA_LEFT=$(ls "$IDXDIR"/*.delta 2>/dev/null | wc -l | tr -d ' ')
  INTENT_LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  IDX_USED=$(explain_uses_index "rx" "[0.4,0,0,0]")
  NEXT_GPU=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM rx ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  HEAP_ID=$($PSQL "psql -qAt -c \"SET enable_indexscan = off; SET enable_bitmapscan = off; SELECT id FROM rx ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$ENTERED" = "1" ] && [ "$B_PLAN_IDX" = "0" ] && [ "$LEFT_DURING_A" -ge 1 ] && \
    [ "$B_ID" = "201" ] && [ "$A_ID" = "201" ] && \
    [ "$DELTA_LEFT" = "1" ] && [ "$INTENT_LEFT" = "0" ] && [ "$IDX_USED" = "1" ] && \
    [ "$NEXT_GPU" = "201" ] && [ "$HEAP_ID" = "201" ] && OK=1
  check_case "race-flat-delta-mid-restore" "$OK" "rc=$RC entered=$ENTERED b_fenced=$((1 - B_PLAN_IDX)) left_mid=$LEFT_DURING_A B=$B_ID A=$A_ID delta=$DELTA_LEFT left=$INTENT_LEFT idx_used=$IDX_USED next_gpu=$NEXT_GPU heap=$HEAP_ID"
  stop_env
}

# 2. Second interleaving: Reader A paused AFTER QUERY and BEFORE restore.lock while Reader B finishes recovery
run_race_flat_delta_prelock() {
  setup_env "r2" && start_d "r2" && start_pg "r2" || { check_case "race-flat-delta-prelock" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE rx2 (id int primary key, v vector(4));
INSERT INTO rx2 SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
CREATE INDEX rx2_i ON rx2 USING flat (v vector_l2_ops);
INSERT INTO rx2 VALUES (201, '[0.4,0,0,0]');
SQL
  RC=$?
  su -s /bin/sh postgres -c "touch '$GATEDIR/armed'"
  trigger_uncommitted_reindex_crash "rx2_i" "r2" "CUVS_TEST_LEGACY_REPLAY_PRELOCK_GATE='$GATEDIR'" || RC=1

  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM rx2 ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" >/tmp/r2_a.out 2>/tmp/r2_a.err &
  APID=$!
  ENTERED=0
  for _ in $(seq 1 50); do
    if [ -e "$GATEDIR/entered" ]; then ENTERED=1; break; fi
    sleep 0.1
  done
  # Reader B runs and completes recovery while Reader A is paused pre-lock
  B_ID=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM rx2 ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT_AFTER_B=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  # Now release Reader A: must NOT unlink restored .delta
  su -s /bin/sh postgres -c "touch '$GATEDIR/release'"
  wait "$APID" || RC=1
  A_ID=$(cat /tmp/r2_a.out 2>/dev/null | tr -d '[:space:]')
  rm -f /tmp/r2_a.out /tmp/r2_a.err

  DELTA_LEFT=$(ls "$IDXDIR"/*.delta 2>/dev/null | wc -l | tr -d ' ')
  IDX_USED=$(explain_uses_index "rx2" "[0.4,0,0,0]")
  NEXT_GPU=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM rx2 ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$ENTERED" = "1" ] && [ "$B_ID" = "201" ] && [ "$LEFT_AFTER_B" = "0" ] && \
    [ "$A_ID" = "201" ] && [ "$DELTA_LEFT" = "1" ] && [ "$IDX_USED" = "1" ] && [ "$NEXT_GPU" = "201" ] && OK=1
  check_case "race-flat-delta-prelock" "$OK" "rc=$RC entered=$ENTERED B=$B_ID left_after_B=$LEFT_AFTER_B A=$A_ID delta=$DELTA_LEFT idx_used=$IDX_USED next_gpu=$NEXT_GPU"
  stop_env
}

# 3. IVF-PQ tombstone concurrent recovery race
run_race_ivfpq_tombstone() {
  setup_env "r3" && start_d "r3" && start_pg "r3" || { check_case "race-ivfpq-tombstone" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE rq (id int primary key, v vector(4));
INSERT INTO rq SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX rq_i ON rq USING ivfpq (v vector_l2_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
DELETE FROM rq WHERE id <= 3;
VACUUM rq;
SQL
  RC=$?
  su -s /bin/sh postgres -c "touch '$GATEDIR/armed'"
  trigger_uncommitted_reindex_crash "rq_i" "r3" "CUVS_TEST_LEGACY_PG_RESTORE_GATE='$GATEDIR'" || RC=1

  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 8; SET cuvs.ivfpq_n_probes = 4; SELECT id FROM rq ORDER BY v <-> '[1,0,0,0]'::vector LIMIT 1;\"" >/tmp/r3_a.out 2>/tmp/r3_a.err &
  APID=$!
  ENTERED=0
  for _ in $(seq 1 50); do
    if [ -e "$GATEDIR/entered" ]; then ENTERED=1; break; fi
    sleep 0.1
  done
  B_ID=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 8; SET cuvs.ivfpq_n_probes = 4; SELECT id FROM rq ORDER BY v <-> '[1,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  su -s /bin/sh postgres -c "touch '$GATEDIR/release'"
  wait "$APID" || RC=1
  A_ID=$(cat /tmp/r3_a.out 2>/dev/null | tr -d '[:space:]')
  rm -f /tmp/r3_a.out /tmp/r3_a.err

  TOMB_LEFT=$(ls "$IDXDIR"/*.tombstone 2>/dev/null | wc -l | tr -d ' ')
  INTENT_LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  IDX_USED=$(explain_uses_index "rq" "[1,0,0,0]")
  NEXT_GPU=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 8; SET cuvs.ivfpq_n_probes = 4; SELECT id FROM rq ORDER BY v <-> '[1,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$ENTERED" = "1" ] && [ "$B_ID" = "4" ] && [ "$A_ID" = "4" ] && \
    [ "$TOMB_LEFT" = "1" ] && [ "$INTENT_LEFT" = "0" ] && [ "$IDX_USED" = "1" ] && [ "$NEXT_GPU" = "4" ] && OK=1
  check_case "race-ivfpq-tombstone" "$OK" "rc=$RC entered=$ENTERED B=$B_ID A=$A_ID tomb=$TOMB_LEFT left=$INTENT_LEFT idx_used=$IDX_USED next_gpu=$NEXT_GPU"
  stop_env
}

# 4. Self-audit: BEGIN; REINDEX INDEX flat_i; INSERT ...; COMMIT / ROLLBACK
run_flat_insert_after_reindex() {
  setup_env "r4" && start_d "r4" && start_pg "r4" || { check_case "flat-insert-after-reindex" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE wr (id int primary key, v vector(4));
INSERT INTO wr SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
CREATE INDEX wr_i ON wr USING flat (v vector_l2_ops);
BEGIN;
REINDEX INDEX wr_i;
INSERT INTO wr VALUES (99, '[0.1,0,0,0]');
COMMIT;
SQL
  RC1=$?
  IDX1=$(explain_uses_index "wr" "[0.1,0,0,0]")
  ANS1=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM wr ORDER BY v <-> '[0.1,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT1=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')

  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
BEGIN;
REINDEX INDEX wr_i;
INSERT INTO wr VALUES (98, '[0.05,0,0,0]');
ROLLBACK;
SQL
  RC2=$?
  IDX2=$(explain_uses_index "wr" "[0.05,0,0,0]")
  ANS2=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM wr ORDER BY v <-> '[0.05,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT2=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC1" = "0" ] && [ "$IDX1" = "1" ] && [ "$ANS1" = "99" ] && [ "$LEFT1" = "0" ] && \
    [ "$RC2" = "0" ] && [ "$IDX2" = "1" ] && [ "$ANS2" = "99" ] && [ "$LEFT2" = "0" ] && OK=1
  check_case "flat-insert-after-reindex" "$OK" "commit=($RC1,$IDX1,$ANS1,left=$LEFT1) rb=($RC2,$IDX2,$ANS2,left=$LEFT2)"
  stop_env
}

# 5. Self-audit: Crash-restart then VACUUM before any SELECT (daemon down -> fail-closed; daemon up -> recover + vacuum)
run_crash_then_vacuum() {
  setup_env "r5" && start_d "r5" && start_pg "r5" || { check_case "crash-then-vacuum-first" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE tv (id int primary key, v vector(4));
INSERT INTO tv SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
CREATE INDEX tv_i ON tv USING flat (v vector_l2_ops);
INSERT INTO tv VALUES (201, '[0.4,0,0,0]');
DELETE FROM tv WHERE id = 1;
SQL
  RC=$?
  trigger_uncommitted_reindex_crash "tv_i" "r5" "NO_RESTART" || RC=1
  # Start PG WITHOUT daemon first: VACUUM must fail closed instead of corrupting unrestored .delta/.tids!
  start_pg "r5" "" || RC=1
  VAC_DOWN_ERR=$($PSQL "psql -v VERBOSITY=verbose -c 'VACUUM tv;'" 2>&1 || true)
  FAIL_CLOSED=0
  echo "$VAC_DOWN_ERR" | grep -q "55000" && echo "$VAC_DOWN_ERR" | grep -q "cannot vacuum while legacy REINDEX recovery is pending" && FAIL_CLOSED=1
  # Now start daemon and retry VACUUM before any SELECT: must auto-recover then vacuum cleanly
  start_d "r5" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'VACUUM tv;'" >/dev/null 2>&1 || RC=1
  IDX_USED=$(explain_uses_index "tv" "[0.4,0,0,0]")
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT string_agg(id::text, ',' ORDER BY d, id) FROM (SELECT id, v <-> '[0.4,0,0,0]'::vector AS d FROM tv ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 3) s;\"" 2>/dev/null || echo "err")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$FAIL_CLOSED" = "1" ] && [ "$IDX_USED" = "1" ] && [ "$ANS" = "201,2,3" ] && [ "$LEFT" = "0" ] && OK=1
  check_case "crash-then-vacuum-first" "$OK" "rc=$RC fail_closed=$FAIL_CLOSED idx_used=$IDX_USED ans=$ANS left=$LEFT"
  stop_env
}

# 6. Self-audit: Crash-restart then immediate REINDEX (no prior SELECT) on flat & ivfpq
run_crash_then_reindex() {
  setup_env "r6" && start_d "r6" && start_pg "r6" || { check_case "crash-then-reindex-first" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE trf (id int primary key, v vector(4));
INSERT INTO trf SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 50) i;
CREATE INDEX trf_i ON trf USING flat (v vector_l2_ops);
INSERT INTO trf VALUES (201, '[0.4,0,0,0]');
CREATE TABLE trq (id int primary key, v vector(4));
INSERT INTO trq SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX trq_i ON trq USING ivfpq (v vector_l2_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
DELETE FROM trq WHERE id <= 2;
VACUUM trq;
SQL
  RC=$?
  trigger_uncommitted_reindex_crash "trf_i" "r6" "" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX trf_i;'" >/dev/null 2>&1 || RC=1
  IDXF=$(explain_uses_index "trf" "[0.4,0,0,0]")
  ANSF=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM trf ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")

  trigger_uncommitted_reindex_crash "trq_i" "r6" "" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX trq_i;'" >/dev/null 2>&1 || RC=1
  IDXQ=$(explain_uses_index "trq" "[1,0,0,0]")
  ANSQ=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 8; SET cuvs.ivfpq_n_probes = 4; SELECT id FROM trq ORDER BY v <-> '[1,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  TOMB=$(ls "$IDXDIR"/*.tombstone 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$IDXF" = "1" ] && [ "$ANSF" = "201" ] && [ "$IDXQ" = "1" ] && [ "$ANSQ" = "3" ] && [ "$LEFT" = "0" ] && [ "$TOMB" = "0" ] && OK=1
  check_case "crash-then-reindex-first" "$OK" "rc=$RC flat=($IDXF,$ANSF) ivfpq=($IDXQ,$ANSQ) left=$LEFT tomb=$TOMB"
  stop_env
}

# 7. Self-audit: Crash-restart then DROP INDEX, committed TRUNCATE, and TRUNCATE+INSERT+REINDEX
run_crash_then_drop_and_truncate() {
  setup_env "r7" && start_d "r7" && start_pg "r7" || { check_case "crash-then-drop-and-truncate" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE td (id int primary key, v vector(4));
INSERT INTO td SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 30) i;
CREATE INDEX td_i ON td USING flat (v vector_l2_ops);
INSERT INTO td VALUES (201, '[0.4,0,0,0]');
SQL
  RC=$?
  # 7a. Crash then DROP INDEX -> zero leftover .legacy-reindex-* or .legacy-pg-reindex-*
  trigger_uncommitted_reindex_crash "td_i" "r7" "" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'DROP INDEX td_i;'" >/dev/null 2>&1 || RC=1
  LEFT_DROP=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')

  # 7b. Crash then committed TRUNCATE -> zero leftover files, subsequent INSERT+REINDEX serves via GPU
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE INDEX td_i2 ON td USING flat (v vector_l2_ops);'" >/dev/null 2>&1 || RC=1
  trigger_uncommitted_reindex_crash "td_i2" "r7" "" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'TRUNCATE td;'" >/dev/null 2>&1 || RC=1
  LEFT_TRUNC=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL' || RC=1
INSERT INTO td SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
REINDEX INDEX td_i2;
SQL
  IDX_T1=$(explain_uses_index "td" "[1,0,0,0]")

  # 7c. Crash then BEGIN; TRUNCATE; INSERT; REINDEX; COMMIT; (heap rewrite in same txn)
  trigger_uncommitted_reindex_crash "td_i2" "r7" "" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL' || RC=1
BEGIN;
TRUNCATE td;
INSERT INTO td SELECT 500 + i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
REINDEX INDEX td_i2;
COMMIT;
SQL
  LEFT_TR2=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  IDX_T2=$(explain_uses_index "td" "[1,0,0,0]")
  ANS_T2=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM td ORDER BY v <-> '[1,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")

  OK=0
  [ "$RC" = "0" ] && [ "$LEFT_DROP" = "0" ] && [ "$LEFT_TRUNC" = "0" ] && [ "$IDX_T1" = "1" ] && \
    [ "$LEFT_TR2" = "0" ] && [ "$IDX_T2" = "1" ] && [ "$ANS_T2" = "501" ] && OK=1
  check_case "crash-then-drop-and-truncate" "$OK" "rc=$RC left_drop=$LEFT_DROP left_trunc=$LEFT_TRUNC idx1=$IDX_T1 left_tr2=$LEFT_TR2 idx2=$IDX_T2 ans2=$ANS_T2"
  stop_env
}

# 8. Damaged/missing manifest must fail closed to exact heap and NEVER unlink live .delta
run_manifest_missing_fail_closed() {
  setup_env "r8" && start_d "r8" && start_pg "r8" || { check_case "manifest-missing-fail-closed" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE rm (id int primary key, v vector(4));
INSERT INTO rm SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
CREATE INDEX rm_i ON rm USING flat (v vector_l2_ops);
INSERT INTO rm VALUES (201, '[0.4,0,0,0]');
SQL
  RC=$?
  trigger_uncommitted_reindex_crash "rm_i" "r8" "" || RC=1
  # Remove manifest from PG archive and simulate a surviving live .delta (e.g. partial crash)
  MANIFEST_REMOVED=0
  for m in "$IDXDIR"/.legacy-pg-reindex-*/manifest; do
    if [ -f "$m" ]; then rm -f "$m"; MANIFEST_REMOVED=1; fi
  done
  # Ensure a live .delta is present (link from saved copy if REINDEX already unlinked it)
  for d in "$IDXDIR"/.legacy-pg-reindex-*/delta; do
    if [ -f "$d" ]; then
      base=$(ls "$IDXDIR"/*.relfilenode 2>/dev/null | head -n 1 | sed 's/\.relfilenode$//')
      [ -n "$base" ] && [ ! -f "${base}.delta" ] && cp "$d" "${base}.delta" && chown postgres:postgres "${base}.delta"
    fi
  done
  IDX_USED=$(explain_uses_index "rm" "[0.4,0,0,0]")
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM rm ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  DELTA_LEFT=$(ls "$IDXDIR"/*.delta 2>/dev/null | wc -l | tr -d ' ')
  INTENT_LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$MANIFEST_REMOVED" = "1" ] && [ "$IDX_USED" = "0" ] && \
    [ "$ANS" = "201" ] && [ "$DELTA_LEFT" = "1" ] && [ "$INTENT_LEFT" -ge 1 ] && OK=1
  check_case "manifest-missing-fail-closed" "$OK" "rc=$RC removed=$MANIFEST_REMOVED idx_used=$IDX_USED ans=$ANS delta=$DELTA_LEFT intent=$INTENT_LEFT"
  stop_env
}

# 9. Crash-restart overlapped with PREPARE TRANSACTION (0A000) and BEGIN; REINDEX; ROLLBACK;
run_crash_then_prepare_and_rb() {
  setup_env "r9" && start_d "r9" && start_pg "r9" || { check_case "crash-then-prepare-and-rb" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE tp (id int primary key, v vector(4));
INSERT INTO tp SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
CREATE INDEX tp_i ON tp USING flat (v vector_l2_ops);
INSERT INTO tp VALUES (201, '[0.4,0,0,0]');
SQL
  RC=$?
  # 9a. Crash then BEGIN; REINDEX; PREPARE TRANSACTION -> 0A000, prior generation stays intact via GPU
  trigger_uncommitted_reindex_crash "tp_i" "r9" "" || RC=1
  PREP_ERR=$($PSQL "psql -v VERBOSITY=verbose" 2>&1 <<'SQL' || true
BEGIN;
REINDEX INDEX tp_i;
PREPARE TRANSACTION 'wbs1323_prep';
SQL
)
  PREP_0A000=0
  echo "$PREP_ERR" | grep -q "0A000" && echo "$PREP_ERR" | grep -q "prepared transactions" && PREP_0A000=1
  IDX1=$(explain_uses_index "tp" "[0.4,0,0,0]")
  ANS1=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM tp ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT1=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  DELTA1=$(ls "$IDXDIR"/*.delta 2>/dev/null | wc -l | tr -d ' ')

  # 9b. Crash then BEGIN; REINDEX; ROLLBACK; -> settles prior crash and restores prior generation cleanly
  trigger_uncommitted_reindex_crash "tp_i" "r9" "" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL' || RC=1
BEGIN;
REINDEX INDEX tp_i;
ROLLBACK;
SQL
  IDX2=$(explain_uses_index "tp" "[0.4,0,0,0]")
  ANS2=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM tp ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT2=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  DELTA2=$(ls "$IDXDIR"/*.delta 2>/dev/null | wc -l | tr -d ' ')

  OK=0
  [ "$RC" = "0" ] && [ "$PREP_0A000" = "1" ] && [ "$IDX1" = "1" ] && [ "$ANS1" = "201" ] && [ "$LEFT1" = "0" ] && [ "$DELTA1" = "1" ] && \
    [ "$IDX2" = "1" ] && [ "$ANS2" = "201" ] && [ "$LEFT2" = "0" ] && [ "$DELTA2" = "1" ] && OK=1
  check_case "crash-then-prepare-and-rb" "$OK" "rc=$RC prep0a000=$PREP_0A000 p1=($IDX1,$ANS1,l=$LEFT1,d=$DELTA1) p2=($IDX2,$ANS2,l=$LEFT2,d=$DELTA2)"
  stop_env
}

# 10. Crash-restart then rolled-back TRUNCATE+INSERT+REINDEX (flat) and CLUSTER (ivfpq) must not brick the index
run_crash_then_heap_rewrite_rb() {
  setup_env "r10" && start_d "r10" && start_pg "r10" || { check_case "crash-then-heap-rewrite-rb" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE thf (id int primary key, v vector(4));
INSERT INTO thf SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
CREATE INDEX thf_i ON thf USING flat (v vector_l2_ops);
INSERT INTO thf VALUES (201, '[0.4,0,0,0]');
CREATE TABLE thq (id int primary key, v vector(4));
INSERT INTO thq SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX thq_i ON thq USING ivfpq (v vector_l2_ops) WITH (n_lists = 4, pq_bits = 8, pq_dim = 2);
SQL
  RC=$?
  trigger_uncommitted_reindex_crash "thf_i" "r10" "" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL' || RC=1
BEGIN;
TRUNCATE thf;
INSERT INTO thf SELECT 500 + i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
REINDEX INDEX thf_i;
ROLLBACK;
SQL
  IDXF=$(explain_uses_index "thf" "[0.4,0,0,0]")
  ANSF=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM thf ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL' || RC=1
VACUUM thf;
INSERT INTO thf VALUES (202, '[0.3,0,0,0]');
REINDEX INDEX thf_i;
SQL
  LEFTF=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')

  trigger_uncommitted_reindex_crash "thq_i" "r10" "" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL' || RC=1
BEGIN;
CLUSTER thq USING thq_pkey;
ROLLBACK;
SQL
  IDXQ=$(explain_uses_index "thq" "[1,0,0,0]")
  ANSQ=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 8; SET cuvs.ivfpq_n_probes = 4; SELECT id FROM thq ORDER BY v <-> '[1,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL' || RC=1
VACUUM thq;
REINDEX INDEX thq_i;
SQL
  LEFTQ=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')

  OK=0
  [ "$RC" = "0" ] && [ "$IDXF" = "1" ] && [ "$ANSF" = "201" ] && [ "$LEFTF" = "0" ] && \
    [ "$IDXQ" = "1" ] && [ "$ANSQ" = "1" ] && [ "$LEFTQ" = "0" ] && OK=1
  check_case "crash-then-heap-rewrite-rb" "$OK" "rc=$RC flat=($IDXF,$ANSF,l=$LEFTF) ivfpq=($IDXQ,$ANSQ,l=$LEFTQ)"
  stop_env
}

# 11. Crash after large uncommitted INSERT + REINDEX then ANALYZE must not let fake delete_drift block recovery
run_crash_delete_drift_recover() {
  setup_env "r11" && start_d "r11" && start_pg "r11" || { check_case "crash-delete-drift-recover" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE tdr (id int primary key, v vector(4));
INSERT INTO tdr SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 50) i;
CREATE INDEX tdr_i ON tdr USING flat (v vector_l2_ops);
ANALYZE tdr;
SQL
  RC=$?
  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' psql -qAt" >/tmp/urc_r11.out 2>&1 <<'SQL' &
BEGIN;
INSERT INTO tdr SELECT 100 + i, ARRAY[(100 + i)::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
REINDEX INDEX tdr_i;
SELECT 'BUILT';
SELECT pg_sleep(30);
SQL
  HPID=$!
  BUILT=0
  for _ in $(seq 1 50); do
    if grep -q "BUILT" /tmp/urc_r11.out 2>/dev/null; then BUILT=1; break; fi
    sleep 0.2
  done
  kill_daemons
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -m immediate stop >/dev/null" 2>/dev/null || true
  wait "$HPID" 2>/dev/null || true
  rm -f /tmp/urc_r11.out
  [ "$BUILT" = "1" ] && start_d "r11" && start_pg "r11" || RC=1

  $PSQL "psql -v ON_ERROR_STOP=1 -c 'ANALYZE tdr;'" >/dev/null 2>&1 || RC=1
  IDX_USED=$(explain_uses_index "tdr" "[1,0,0,0]")
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM tdr ORDER BY v <-> '[1,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  FB=$($PSQL "psql -qAt -c \"SELECT coalesce(sum(fallback_count), 0) FROM pg_stat_gpu_fallback WHERE index_oid = 'tdr_i'::regclass;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$IDX_USED" = "1" ] && [ "$ANS" = "1" ] && [ "$LEFT" = "0" ] && [ "$FB" = "0" ] && OK=1
  check_case "crash-delete-drift-recover" "$OK" "rc=$RC idx_used=$IDX_USED ans=$ANS left=$LEFT fb=$FB"
  stop_env
}

# 12. Crash then daemon-down committed TRUNCATE then daemon restart then VACUUM must discard obsolete intent
run_crash_daemon_down_trunc_vac() {
  setup_env "r12" && start_d "r12" && start_pg "r12" || { check_case "crash-daemon-down-trunc-vac" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE tdt (id int primary key, v vector(4));
INSERT INTO tdt SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
CREATE INDEX tdt_i ON tdt USING flat (v vector_l2_ops);
SQL
  RC=$?
  trigger_uncommitted_reindex_crash "tdt_i" "r12" "NO_RESTART" || RC=1
  start_pg "r12" "" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'TRUNCATE tdt;'" >/dev/null 2>&1 || RC=1
  start_d "r12" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'VACUUM tdt;'" >/dev/null 2>&1 || RC=1
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$LEFT" = "0" ] && OK=1
  check_case "crash-daemon-down-trunc-vac" "$OK" "rc=$RC left=$LEFT"
  stop_env
}

# 13. Damaged manifest fences SELECT to exact heap yet allows fresh REINDEX INDEX to recover GPU serving
run_manifest_missing_reindex_rec() {
  setup_env "r13" && start_d "r13" && start_pg "r13" || { check_case "manifest-missing-reindex-rec" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE tmr (id int primary key, v vector(4));
INSERT INTO tmr SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
CREATE INDEX tmr_i ON tmr USING flat (v vector_l2_ops);
INSERT INTO tmr VALUES (201, '[0.4,0,0,0]');
SQL
  RC=$?
  trigger_uncommitted_reindex_crash "tmr_i" "r13" "" || RC=1
  MANIFEST_REMOVED=0
  for m in "$IDXDIR"/.legacy-pg-reindex-*/manifest; do
    if [ -f "$m" ]; then rm -f "$m"; MANIFEST_REMOVED=1; fi
  done
  IDX_BEFORE=$(explain_uses_index "tmr" "[0.4,0,0,0]")
  ANS_BEFORE=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM tmr ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX tmr_i;'" >/dev/null 2>&1 || RC=1
  IDX_AFTER=$(explain_uses_index "tmr" "[0.4,0,0,0]")
  ANS_AFTER=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SET cuvs.k = 5; SELECT id FROM tmr ORDER BY v <-> '[0.4,0,0,0]'::vector LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$MANIFEST_REMOVED" = "1" ] && [ "$IDX_BEFORE" = "0" ] && [ "$ANS_BEFORE" = "201" ] && \
    [ "$IDX_AFTER" = "1" ] && [ "$ANS_AFTER" = "201" ] && [ "$LEFT" = "0" ] && OK=1
  check_case "manifest-missing-reindex-rec" "$OK" "rc=$RC removed=$MANIFEST_REMOVED before=($IDX_BEFORE,$ANS_BEFORE) after=($IDX_AFTER,$ANS_AFTER) left=$LEFT"
  stop_env
}

# 14. Crash then daemon-down DROP clears PG journals immediately and pg_cuvs_gc_orphans(true) clears daemon journal
run_crash_daemon_down_drop_gc() {
  setup_env "r14" && start_d "r14" && start_pg "r14" || { check_case "crash-daemon-down-drop-gc" 0 "setup failed"; stop_env; return; }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE TABLE tdd (id int primary key, v vector(4));
INSERT INTO tdd SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 20) i;
CREATE INDEX tdd_i ON tdd USING flat (v vector_l2_ops);
SQL
  RC=$?
  trigger_uncommitted_reindex_crash "tdd_i" "r14" "NO_RESTART" || RC=1
  start_pg "r14" "" || RC=1
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'DROP INDEX tdd_i;'" >/dev/null 2>&1 || RC=1
  PG_LEFT=$(ls -d "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  DAEMON_LEFT_PRE=$(ls -d "$IDXDIR"/.legacy-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  start_d "r14" || RC=1
  GC_OUT=$($PSQL "psql -qAt" <<'SQL' 2>/dev/null || echo "err"
SELECT reason || ':' || action FROM pg_cuvs_gc_orphans(true);
SQL
)
  LEFT_POST=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$PG_LEFT" = "0" ] && [ "$DAEMON_LEFT_PRE" = "1" ] && \
    echo "$GC_OUT" | grep -q "missing_in_catalog:deleted" && [ "$LEFT_POST" = "0" ] && OK=1
  check_case "crash-daemon-down-drop-gc" "$OK" "rc=$RC pg_left=$PG_LEFT pre=$DAEMON_LEFT_PRE gc=$GC_OUT post=$LEFT_POST"
  stop_env
}

run_race_flat_delta_mid_restore
run_race_flat_delta_prelock
run_race_ivfpq_tombstone
run_flat_insert_after_reindex
run_crash_then_vacuum
run_crash_then_reindex
run_crash_then_drop_and_truncate
run_manifest_missing_fail_closed
run_crash_then_prepare_and_rb
run_crash_then_heap_rewrite_rb
run_crash_delete_drift_recover
run_crash_daemon_down_trunc_vac
run_manifest_missing_reindex_rec
run_crash_daemon_down_drop_gc

TOTAL=$((PASSED + FAILS))
echo "============================================================"
echo "FLAT/IVFPQ RACE & LIFECYCLE SUMMARY: ${PASSED}/${TOTAL} GREEN, ${FAILS}/${TOTAL} RED"
echo "============================================================"
exit $FAILS
