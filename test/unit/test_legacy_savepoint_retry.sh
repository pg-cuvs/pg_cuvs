#!/bin/sh
# Regression test:
#   (1) Automatic recovery of SAVEPOINT REINDEX + ROLLBACK TO for legacy CAGRA
#       (plain column on PF=0 and expression index on PF=0/1), flat, and ivfpq
#       across same-UID, split-UID (sticky 1777), 2PC, and immediate PG crash.
#   (2) Deferred legacy REINDEX recovery immediately followed by retry without
#       prior scan across same-UID and split-UID (plain & expression CAGRA,
#       flat, ivfpq), including SAVEPOINT retry, expression EXTEND/pending.delta
#       replay, deferred CAGRA TRUNCATE+INSERT, and split-UID sharded->single
#       savepoint rollback + INSERT write-lock settlement.
#
# Scenarios:
#   1) same-sp-all-ams:          Same-UID SAVEPOINT + ROLLBACK TO + same-txn SELECT + sequential SP (all AMs)
#   2) split-sp-all-ams:         Split-UID sticky 1777 SAVEPOINT + ROLLBACK TO + same-txn SELECT + sequential SP
#   3) same-2pc-sp:              ROLLBACK TO then PREPARE succeeds; RELEASE then PREPARE raises 0A000 + immediate REINDEX
#   4) split-deferred-retry:     Split-UID deferred ROLLBACK & 2PC 0A000 -> immediate REINDEX & SAVEPOINT REINDEX (all AMs)
#   5) same-sp-crash:            Immediate PG crash after ROLLBACK TO / RELEASE / RELEASE+COMMIT + XID reuse probe
#   6) expr-cagra-dirty-replay:  Same-UID & split-UID expression legacy CAGRA with EXTEND + pending.delta + aborted row
#   7) deferred-cagra-trunc-ins: Same-UID & split-UID deferred legacy CAGRA -> TRUNCATE + INSERT (ROLLBACK & COMMIT)
#   8) split-sharded-sp-insert:  Split-UID sharded->single SAVEPOINT ROLLBACK TO -> immediate INSERT settles to write lock
#   9) sp-release-outer-rb:      Inner SAVEPOINT RELEASE + outer SAVEPOINT ROLLBACK TO (same & split UID, COMMIT & sequential retry)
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

STAGE_DIR=$(mktemp -d /tmp/cuvs_savepoint_retry_bin.XXXXXX) || exit 1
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
PG_PORT="${SAVEPOINT_RETRY_PORT:-5447}"
PG_UID=$(id -u postgres)
FAILS=0
PASSED=0

run_pg_cmd() {
  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' $1"
}
PSQL="run_pg_cmd"

setup_env() {
  NAME="$1"; DUSER="$2"; DIR_OWNER="$3"; DIR_MODE="$4"; DUID="$5"; MAX_PREP="${6:-4}"
  PGDATA="/tmp/pgdata_1325_${NAME}"
  IDXDIR="/tmp/idx_1325_${NAME}"
  SOCKDIR="/tmp/sock_1325_${NAME}"
  SOCK="$SOCKDIR/cuvs.sock"
  rm -rf "$PGDATA" "$IDXDIR" "$SOCKDIR" "/tmp/pg_1325_${NAME}.log" "/tmp/daemon_1325_${NAME}.log" "/tmp/initdb_1325_${NAME}.log"
  mkdir -p "$PGDATA" "$IDXDIR" "$SOCKDIR"
  touch "/tmp/pg_1325_${NAME}.log" "/tmp/daemon_1325_${NAME}.log"
  chown -R postgres:postgres "$PGDATA" "/tmp/pg_1325_${NAME}.log"
  chown "$DIR_OWNER" "$IDXDIR"
  chmod "$DIR_MODE" "$IDXDIR"
  if [ "$DUSER" = "postgres" ]; then
    chown postgres:postgres "$SOCKDIR" "/tmp/daemon_1325_${NAME}.log"
    chmod 0700 "$SOCKDIR"
  else
    chown cuvsd:cuvsgrp "$SOCKDIR" "/tmp/daemon_1325_${NAME}.log"
    chmod 0770 "$SOCKDIR"
  fi
  su -s /bin/sh postgres -c "'$PG_BIN/initdb' -D '$PGDATA' --no-locale --encoding=UTF8 >'/tmp/initdb_1325_${NAME}.log' 2>&1" || return 1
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
  su -s /bin/sh "$DUSER" -c "umask 007; echo \$\$ > '$DAEMON_PIDFILE'; exec '$SERVER_BIN' --socket '$SOCK' --index-dir '$IDXDIR' >>'/tmp/daemon_1325_${NAME}.log' 2>&1" &
  for _ in $(seq 1 30); do
    [ -S "$SOCK" ] && { chmod 0660 "$SOCK"; return 0; }
    sleep 0.2
  done
  return 1
}

start_pg() {
  NAME="$1"
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -l '/tmp/pg_1325_${NAME}.log' -w start >/dev/null"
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

install_helpers() {
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE EXTENSION vector;
CREATE EXTENSION pg_cuvs;
CREATE FUNCTION expr_vec(v vector) RETURNS vector LANGUAGE plpgsql IMMUTABLE STRICT
AS $$ BEGIN RETURN v; END $$;
CREATE FUNCTION gpu_chk(tbl text, idx regclass, qexpr text, qvec text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
  q text := format('SELECT string_agg(id::text, '','' ORDER BY d, id) FROM (SELECT id, %s <-> %L::vector AS d FROM %I ORDER BY %s <-> %L::vector LIMIT 3) s', qexpr, qvec, tbl, qexpr, qvec);
  p text; used boolean := false; ans text; cur boolean; rsn text; fb bigint; fbr text;
BEGIN
  SET LOCAL enable_seqscan = off;
  SET LOCAL cuvs.k = 10;
  SET LOCAL cuvs.ivfpq_n_probes = 4;
  FOR p IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
    IF p LIKE '%Index Scan%' THEN used := true; END IF;
  END LOOP;
  EXECUTE q INTO ans;
  SELECT s.current, s.reason INTO cur, rsn FROM pg_cuvs_build_identity_status() s WHERE s.index = idx;
  SELECT coalesce(f.fallback_count,0), coalesce(f.last_reason,'none') INTO fb, fbr
  FROM (SELECT idx AS oid) k LEFT JOIN pg_stat_gpu_fallback f ON f.index_oid = k.oid;
  RETURN format('%s|%s:%s|%s:%s|%s', used, cur, rsn, fb, fbr, ans);
END $$;
SQL
}

# 1-2. Same-UID and Split-UID SAVEPOINT + ROLLBACK TO + same-txn SELECT + sequential SP across all AMs
run_sp_all_ams() {
  LABEL="$1"; DUSER="$2"; DIR_OWNER="$3"; DIR_MODE="$4"; DUID="$5"
  setup_env "$LABEL" "$DUSER" "$DIR_OWNER" "$DIR_MODE" "$DUID" && start_d "$LABEL" "$DUSER" && start_pg "$LABEL" && install_helpers || {
    check_case "$LABEL" 0 "setup failed"; stop_env; return
  }
  OUT=$($PSQL "psql -qAt -v ON_ERROR_STOP=1" 2>&1 <<'SQL'
CREATE TABLE tc (id int primary key, v vector(4));
INSERT INTO tc SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX ic ON tc USING cagra (v vector_l2_ops);
INSERT INTO tc VALUES (201, '[0.5,0,0,0]');

CREATE TABLE te (id int primary key, v vector(4));
INSERT INTO te SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX ie ON te USING cagra (expr_vec(v) vector_l2_ops);
INSERT INTO te VALUES (201, '[0.5,0,0,0]');

CREATE TABLE tf (id int primary key, v vector(4));
INSERT INTO tf SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX if_i ON tf USING flat (v vector_l2_ops);
INSERT INTO tf VALUES (201, '[0.5,0,0,0]');
DELETE FROM tf WHERE id = 1; VACUUM tf;

CREATE TABLE tq (id int primary key, v vector(4));
INSERT INTO tq SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,200) g;
CREATE INDEX iq ON tq USING ivfpq (v vector_l2_ops) WITH (n_lists=4, pq_bits=8, pq_dim=2);
DELETE FROM tq WHERE id <= 2; VACUUM tq;

BEGIN;
SAVEPOINT s1; REINDEX INDEX ic; ROLLBACK TO s1;
SELECT 'c_in=' || gpu_chk('tc','ic','v','[0.5,0,0,0]');
SAVEPOINT s2; REINDEX INDEX ic; ROLLBACK TO s2;
COMMIT;
SELECT 'c_out=' || gpu_chk('tc','ic','v','[0.5,0,0,0]');

BEGIN;
SAVEPOINT s1; REINDEX INDEX ie; ROLLBACK TO s1;
SELECT 'e_in=' || gpu_chk('te','ie','expr_vec(v)','[0.5,0,0,0]');
SAVEPOINT s2; REINDEX INDEX ie; ROLLBACK TO s2;
COMMIT;
SELECT 'e_out=' || gpu_chk('te','ie','expr_vec(v)','[0.5,0,0,0]');

BEGIN;
SAVEPOINT s1; REINDEX INDEX if_i; ROLLBACK TO s1;
SELECT 'f_in=' || gpu_chk('tf','if_i','v','[0.5,0,0,0]');
SAVEPOINT s2; REINDEX INDEX if_i; ROLLBACK TO s2;
COMMIT;
SELECT 'f_out=' || gpu_chk('tf','if_i','v','[0.5,0,0,0]');

BEGIN;
SAVEPOINT s1; REINDEX INDEX iq; ROLLBACK TO s1;
SELECT 'q_in=' || gpu_chk('tq','iq','v','[1,0,0,0]');
SAVEPOINT s2; REINDEX INDEX iq; ROLLBACK TO s2;
COMMIT;
SELECT 'q_out=' || gpu_chk('tq','iq','v','[1,0,0,0]');
SQL
)
  RC=$?
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  if [ "$RC" = "0" ] && [ "$LEFT" = "0" ] &&
     echo "$OUT" | grep -q "c_in=t|t:current|0:none|201,1,2" &&
     echo "$OUT" | grep -q "c_out=t|t:current|0:none|201,1,2" &&
     echo "$OUT" | grep -q "e_in=t|t:current|0:none|201,1,2" &&
     echo "$OUT" | grep -q "e_out=t|t:current|0:none|201,1,2" &&
     echo "$OUT" | grep -q "f_in=t|t:current|0:none|201,2,3" &&
     echo "$OUT" | grep -q "f_out=t|t:current|0:none|201,2,3" &&
     echo "$OUT" | grep -q "q_in=t|t:current|0:none|3,4,5" &&
     echo "$OUT" | grep -q "q_out=t|t:current|0:none|3,4,5"; then
    OK=1
  fi
  check_case "$LABEL" "$OK" "rc=$RC left=$LEFT out=$(echo "$OUT" | tr '\n' ' ')"
  stop_env
}

# 3. 2PC interaction with SAVEPOINT (ROLLBACK TO clears active entry -> PREPARE ok; RELEASE keeps -> 0A000 + immediate REINDEX ok)
run_same_2pc_sp() {
  setup_env "s2pc" postgres "postgres:postgres" 0700 -1 4 && start_d "s2pc" postgres && start_pg "s2pc" && install_helpers || {
    check_case "same-2pc-sp" 0 "setup failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE te (id int primary key, v vector(4));
INSERT INTO te SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX ie ON te USING cagra (expr_vec(v) vector_l2_ops);
CREATE TABLE tf (id int primary key, v vector(4));
INSERT INTO tf SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX if_i ON tf USING flat (v vector_l2_ops);
SQL
  RC=$?
  # 3a. ROLLBACK TO sp -> PREPARE TRANSACTION succeeds and COMMIT PREPARED keeps prior GPU gen
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL' || RC=1
BEGIN; SAVEPOINT s1; REINDEX INDEX ie; ROLLBACK TO s1; PREPARE TRANSACTION 'p_e_ok';
COMMIT PREPARED 'p_e_ok';
BEGIN; SAVEPOINT s1; REINDEX INDEX if_i; ROLLBACK TO s1; PREPARE TRANSACTION 'p_f_ok';
COMMIT PREPARED 'p_f_ok';
SQL
  R_E1=$($PSQL "psql -qAt -c \"SELECT gpu_chk('te','ie','expr_vec(v)','[1,0,0,0]');\"" 2>/dev/null)
  R_F1=$($PSQL "psql -qAt -c \"SELECT gpu_chk('tf','if_i','v','[1,0,0,0]');\"" 2>/dev/null)

  # 3b. RELEASE sp -> PREPARE TRANSACTION raises 0A000 -> immediate REINDEX without SELECT succeeds (0 warnings)
  ERR_E=$($PSQL "psql -v VERBOSITY=verbose" 2>&1 <<'SQL' || true
BEGIN; SAVEPOINT s1; REINDEX INDEX ie; RELEASE SAVEPOINT s1; PREPARE TRANSACTION 'p_e_no';
SQL
)
  E_0A000=0
  echo "$ERR_E" | grep -q "0A000" && echo "$ERR_E" | grep -q "prepared transactions" && E_0A000=1
  if [ "$E_0A000" = "0" ]; then $PSQL "psql -c \"ROLLBACK PREPARED 'p_e_no';\"" >/dev/null 2>&1 || true; fi
  # Immediate REINDEX right after 2PC 0A000 (deferred .legacy-reindex-* still on disk!)
  INTENT_PRE=$(ls -d "$IDXDIR"/.legacy-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  RETRY_OUT=$($PSQL "psql -v ON_ERROR_STOP=1 -v VERBOSITY=verbose -c 'REINDEX INDEX ie;'" 2>&1) || RC=1
  WARN_CNT=$(echo "$RETRY_OUT" | grep -c "WARNING:" || true)
  R_E2=$($PSQL "psql -qAt -c \"SELECT gpu_chk('te','ie','expr_vec(v)','[1,0,0,0]');\"" 2>/dev/null)

  ERR_F=$($PSQL "psql -v VERBOSITY=verbose" 2>&1 <<'SQL' || true
BEGIN; SAVEPOINT s1; REINDEX INDEX if_i; RELEASE SAVEPOINT s1; PREPARE TRANSACTION 'p_f_no';
SQL
)
  F_0A000=0
  echo "$ERR_F" | grep -q "0A000" && echo "$ERR_F" | grep -q "prepared transactions" && F_0A000=1
  if [ "$F_0A000" = "0" ]; then $PSQL "psql -c \"ROLLBACK PREPARED 'p_f_no';\"" >/dev/null 2>&1 || true; fi
  R_F2=$($PSQL "psql -qAt -c \"SELECT gpu_chk('tf','if_i','v','[1,0,0,0]');\"" 2>/dev/null)
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$R_E1" = "t|t:current|0:none|1,2,3" ] && [ "$R_F1" = "t|t:current|0:none|1,2,3" ] && \
    [ "$E_0A000" = "1" ] && [ "$INTENT_PRE" = "1" ] && [ "$WARN_CNT" = "0" ] && [ "$R_E2" = "t|t:current|0:none|1,2,3" ] && \
    [ "$F_0A000" = "1" ] && [ "$R_F2" = "t|t:current|0:none|1,2,3" ] && [ "$LEFT" = "0" ] && OK=1
  check_case "same-2pc-sp" "$OK" "rc=$RC e1=$R_E1 f1=$R_F1 e0a=$E_0A000 pre=$INTENT_PRE warn=$WARN_CNT e2=$R_E2 f0a=$F_0A000 f2=$R_F2 left=$LEFT"
  stop_env
}

# 4. Split-UID deferred recovery (ROLLBACK and 2PC 0A000) -> immediate REINDEX and SAVEPOINT REINDEX (all 3 AMs)
run_split_deferred_retry() {
  setup_env "sdef" cuvsd "root:root" 1777 10001 4 && start_d "sdef" cuvsd && start_pg "sdef" && install_helpers || {
    check_case "split-deferred-retry" 0 "setup failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE te (id int primary key, v vector(4));
INSERT INTO te SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX ie ON te USING cagra (expr_vec(v) vector_l2_ops);

CREATE TABLE tf (id int primary key, v vector(4));
INSERT INTO tf SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX if_i ON tf USING flat (v vector_l2_ops);
INSERT INTO tf VALUES (201, '[0.5,0,0,0]');

CREATE TABLE tq (id int primary key, v vector(4));
INSERT INTO tq SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,200) g;
CREATE INDEX iq ON tq USING ivfpq (v vector_l2_ops) WITH (n_lists=4, pq_bits=8, pq_dim=2);
DELETE FROM tq WHERE id <= 2; VACUUM tq;
SQL
  RC=$?
  # Deferred ROLLBACK -> verify intent exists -> immediate REINDEX (no prior SELECT, 0 warnings)
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'BEGIN; REINDEX INDEX ie; ROLLBACK;'" >/dev/null 2>&1 || RC=1
  PRE_E=$(ls -d "$IDXDIR"/.legacy-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OUT_E=$($PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX ie;'" 2>&1) || RC=1
  WE=$(echo "$OUT_E" | grep -c "WARNING:" || true)

  $PSQL "psql -v ON_ERROR_STOP=1 -c 'BEGIN; REINDEX INDEX if_i; ROLLBACK;'" >/dev/null 2>&1 || RC=1
  PRE_F=$(ls -d "$IDXDIR"/.legacy-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OUT_F=$($PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX if_i;'" 2>&1) || RC=1
  WF=$(echo "$OUT_F" | grep -c "WARNING:" || true)

  $PSQL "psql -v ON_ERROR_STOP=1 -c 'BEGIN; REINDEX INDEX iq; ROLLBACK;'" >/dev/null 2>&1 || RC=1
  PRE_Q=$(ls -d "$IDXDIR"/.legacy-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OUT_Q=$($PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX iq;'" 2>&1) || RC=1
  WQ=$(echo "$OUT_Q" | grep -c "WARNING:" || true)

  # Deferred ROLLBACK -> immediate SAVEPOINT REINDEX + ROLLBACK TO + COMMIT (all 3 AMs)
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL' || RC=1
BEGIN; REINDEX INDEX ie; ROLLBACK;
BEGIN; SAVEPOINT s; REINDEX INDEX ie; ROLLBACK TO s; COMMIT;
BEGIN; REINDEX INDEX if_i; ROLLBACK;
BEGIN; SAVEPOINT s; REINDEX INDEX if_i; ROLLBACK TO s; COMMIT;
BEGIN; REINDEX INDEX iq; ROLLBACK;
BEGIN; SAVEPOINT s; REINDEX INDEX iq; ROLLBACK TO s; COMMIT;
SQL
  R_E=$($PSQL "psql -qAt -c \"SELECT gpu_chk('te','ie','expr_vec(v)','[1,0,0,0]');\"" 2>/dev/null)
  R_F=$($PSQL "psql -qAt -c \"SELECT gpu_chk('tf','if_i','v','[0.5,0,0,0]');\"" 2>/dev/null)
  R_Q=$($PSQL "psql -qAt -c \"SELECT gpu_chk('tq','iq','v','[1,0,0,0]');\"" 2>/dev/null)
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$PRE_E" = "1" ] && [ "$PRE_F" = "1" ] && [ "$PRE_Q" = "1" ] && \
    [ "$WE" = "0" ] && [ "$WF" = "0" ] && [ "$WQ" = "0" ] && \
    [ "$R_E" = "t|t:current|0:none|1,2,3" ] && [ "$R_F" = "t|t:current|0:none|201,1,2" ] && \
    [ "$R_Q" = "t|t:current|0:none|3,4,5" ] && [ "$LEFT" = "0" ] && OK=1
  check_case "split-deferred-retry" "$OK" "rc=$RC pre=($PRE_E,$PRE_F,$PRE_Q) warn=($WE,$WF,$WQ) e=$R_E f=$R_F q=$R_Q left=$LEFT"
  stop_env
}

# 5. Immediate PG crash after ROLLBACK TO / RELEASE / RELEASE+COMMIT + XID reuse probe
run_same_sp_crash() {
  setup_env "spcr" postgres "postgres:postgres" 0700 -1 4 && start_d "spcr" postgres && start_pg "spcr" && install_helpers || {
    check_case "same-sp-crash" 0 "setup failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE te (id int primary key, v vector(4));
INSERT INTO te SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX ie ON te USING cagra (expr_vec(v) vector_l2_ops);
CREATE TABLE tf (id int primary key, v vector(4));
INSERT INTO tf SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX if_i ON tf USING flat (v vector_l2_ops);
INSERT INTO tf VALUES (201, '[0.5,0,0,0]');
SQL
  RC=$?
  # 5a. Crash while outer txn is open AFTER SAVEPOINT REINDEX + ROLLBACK TO
  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' psql -qAt" >/tmp/spcr_a.out 2>&1 <<'SQL' &
BEGIN;
SAVEPOINT s1; REINDEX INDEX ie; ROLLBACK TO s1;
SELECT 'READY_A';
SELECT pg_sleep(30);
SQL
  HPID=$!
  for _ in $(seq 1 50); do grep -q "READY_A" /tmp/spcr_a.out 2>/dev/null && break; sleep 0.1; done
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -m immediate stop >/dev/null" 2>/dev/null || true
  wait "$HPID" 2>/dev/null || true; rm -f /tmp/spcr_a.out
  start_pg "spcr" || RC=1
  $PSQL "psql -qAt -c 'CREATE TABLE reuse_a(a int);'" >/dev/null 2>&1 || RC=1
  R_A=$($PSQL "psql -qAt -c \"SELECT gpu_chk('te','ie','expr_vec(v)','[1,0,0,0]');\"" 2>/dev/null)

  # 5b. Crash while outer txn is open AFTER SAVEPOINT REINDEX + RELEASE SAVEPOINT
  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' psql -qAt" >/tmp/spcr_b.out 2>&1 <<'SQL' &
BEGIN;
SAVEPOINT s1; REINDEX INDEX if_i; RELEASE SAVEPOINT s1;
SELECT 'READY_B';
SELECT pg_sleep(30);
SQL
  HPID=$!
  for _ in $(seq 1 50); do grep -q "READY_B" /tmp/spcr_b.out 2>/dev/null && break; sleep 0.1; done
  kill_daemons
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -m immediate stop >/dev/null" 2>/dev/null || true
  wait "$HPID" 2>/dev/null || true; rm -f /tmp/spcr_b.out
  start_d "spcr" postgres && start_pg "spcr" || RC=1
  $PSQL "psql -qAt -c 'CREATE TABLE reuse_b(a int);'" >/dev/null 2>&1 || RC=1
  R_B=$($PSQL "psql -qAt -c \"SELECT gpu_chk('tf','if_i','v','[0.5,0,0,0]');\"" 2>/dev/null)

  # 5c. RELEASE SAVEPOINT + COMMIT while daemon is down -> restart daemon -> commit replay completes
  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' psql -qAt" >/tmp/spcr_c.out 2>&1 <<'SQL' &
BEGIN;
SAVEPOINT s1; REINDEX INDEX if_i; RELEASE SAVEPOINT s1;
SELECT 'READY_C';
SELECT pg_sleep(2);
COMMIT;
SQL
  HPID=$!
  for _ in $(seq 1 50); do grep -q "READY_C" /tmp/spcr_c.out 2>/dev/null && break; sleep 0.1; done
  kill_daemons
  wait "$HPID" 2>/dev/null || true; rm -f /tmp/spcr_c.out
  INTENT_C=$(ls -d "$IDXDIR"/.legacy-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  start_d "spcr" postgres || RC=1
  R_C=$($PSQL "psql -qAt -c \"SELECT gpu_chk('tf','if_i','v','[0.5,0,0,0]');\"" 2>/dev/null)
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$R_A" = "t|t:current|0:none|1,2,3" ] && [ "$R_B" = "t|t:current|0:none|201,1,2" ] && \
    [ "$INTENT_C" = "1" ] && [ "$R_C" = "t|t:current|0:none|201,1,2" ] && [ "$LEFT" = "0" ] && OK=1
  check_case "same-sp-crash" "$OK" "rc=$RC a=$R_A b=$R_B intc=$INTENT_C c=$R_C left=$LEFT"
  stop_env
}

# 6. Expression legacy CAGRA dirty replay (EXTEND + pending.delta + aborted row excluded) same-UID & split-UID
run_expr_dirty_replay() {
  for MODE in same split; do
    if [ "$MODE" = "same" ]; then
      setup_env "edr_${MODE}" postgres "postgres:postgres" 0700 -1 4 && start_d "edr_${MODE}" postgres && start_pg "edr_${MODE}" && install_helpers
    else
      setup_env "edr_${MODE}" cuvsd "root:root" 1777 10001 4 && start_d "edr_${MODE}" cuvsd && start_pg "edr_${MODE}" && install_helpers
    fi || { check_case "expr-cagra-dirty-${MODE}" 0 "setup failed"; stop_env; continue; }

    $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE ted (id int primary key, v vector(4));
INSERT INTO ted SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX ied ON ted USING cagra (expr_vec(v) vector_l2_ops);
-- Live EXTEND row + aborted row before REINDEX
INSERT INTO ted VALUES (201, '[0.4,0,0,0]');
BEGIN; INSERT INTO ted VALUES (299, '[0.05,0,0,0]'); ROLLBACK;
-- Deferred REINDEX rollback via SAVEPOINT
BEGIN; SAVEPOINT s1; REINDEX INDEX ied; ROLLBACK TO s1; COMMIT;
-- Pending delta row inserted while deferred recovery is still on disk
INSERT INTO ted VALUES (202, '[0.2,0,0,0]');
BEGIN; INSERT INTO ted VALUES (298, '[0.01,0,0,0]'); ROLLBACK;
SQL
    RC=$?
    R=$($PSQL "psql -qAt -c \"SELECT gpu_chk('ted','ied','expr_vec(v)','[0.01,0,0,0]');\"" 2>/dev/null)
    LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
    OK=0
    [ "$RC" = "0" ] && [ "$R" = "t|t:current|0:none|202,201,1" ] && [ "$LEFT" = "0" ] && OK=1
    check_case "expr-cagra-dirty-${MODE}" "$OK" "rc=$RC res=$R left=$LEFT"
    stop_env
  done
}

# 7. Deferred legacy CAGRA -> BEGIN; TRUNCATE; INSERT; ROLLBACK / COMMIT (no 55000) same-UID & split-UID
run_deferred_cagra_trunc_ins() {
  for MODE in same split; do
    if [ "$MODE" = "same" ]; then
      setup_env "dct_${MODE}" postgres "postgres:postgres" 0700 -1 4 && start_d "dct_${MODE}" postgres && start_pg "dct_${MODE}" && install_helpers
    else
      setup_env "dct_${MODE}" cuvsd "root:root" 1777 10001 4 && start_d "dct_${MODE}" cuvsd && start_pg "dct_${MODE}" && install_helpers
    fi || { check_case "deferred-cagra-trunc-ins-${MODE}" 0 "setup failed"; stop_env; continue; }

    $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE td (id int primary key, v vector(4));
INSERT INTO td SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX id_i ON td USING cagra (expr_vec(v) vector_l2_ops);
BEGIN; REINDEX INDEX id_i; ROLLBACK;
BEGIN; TRUNCATE td; INSERT INTO td VALUES (501, '[0.1,0,0,0]'); ROLLBACK;
SQL
    RC=$?
    R_RB=$($PSQL "psql -qAt -c \"SELECT gpu_chk('td','id_i','expr_vec(v)','[1,0,0,0]');\"" 2>/dev/null)
    $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL' || RC=1
BEGIN; REINDEX INDEX id_i; ROLLBACK;
BEGIN; TRUNCATE td; INSERT INTO td VALUES (501, '[0.1,0,0,0]'); COMMIT;
SQL
    R_CM=$($PSQL "psql -qAt -c \"SELECT gpu_chk('td','id_i','expr_vec(v)','[0.1,0,0,0]');\"" 2>/dev/null)
    LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
    OK=0
    [ "$RC" = "0" ] && [ "$R_RB" = "t|t:current|0:none|1,2,3" ] && \
      echo "$R_CM" | grep -q "^f|f:.*|501$" && [ "$LEFT" = "0" ] && OK=1
    check_case "deferred-cagra-trunc-ins-${MODE}" "$OK" "rc=$RC rb=$R_RB cm=$R_CM left=$LEFT"
    stop_env
  done
}

# 8. Split-UID sharded->single SAVEPOINT ROLLBACK TO -> immediate INSERT settles to standard write lock
run_split_sharded_sp_insert() {
  setup_env "shsp" cuvsd "root:root" 1777 10001 4 && start_d "shsp" cuvsd && start_pg "shsp" && install_helpers || {
    check_case "split-sharded-sp-insert" 0 "setup failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE ts (id int primary key, v vector(4));
INSERT INTO ts SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
SET cuvs.shard_count = 2;
CREATE INDEX is_i ON ts USING cagra (expr_vec(v) vector_l2_ops);
RESET cuvs.shard_count;
BEGIN;
SAVEPOINT old_shard;
SET LOCAL cuvs.shard_count = 1;
REINDEX INDEX is_i;
ROLLBACK TO SAVEPOINT old_shard;
COMMIT;
SQL
  RC=$?
  PRE=$(ls -d "$IDXDIR"/.legacy-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  INS_ERR=$($PSQL "psql -v VERBOSITY=verbose -c \"INSERT INTO ts VALUES (999, '[1,0,0,0]');\"" 2>&1 || true)
  STD_LOCK=0
  echo "$INS_ERR" | grep -q "0A000" && echo "$INS_ERR" | grep -q 'sharded index "is_i" does not accept new rows' && STD_LOCK=1
  R=$($PSQL "psql -qAt -c \"SELECT gpu_chk('ts','is_i','expr_vec(v)','[1,0,0,0]');\"" 2>/dev/null)
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  OK=0
  [ "$RC" = "0" ] && [ "$PRE" = "1" ] && [ "$STD_LOCK" = "1" ] && [ "$R" = "t|t:current|0:none|1,2,3" ] && [ "$LEFT" = "0" ] && OK=1
  check_case "split-sharded-sp-insert" "$OK" "rc=$RC pre=$PRE std_lock=$STD_LOCK res=$R left=$LEFT"
  stop_env
}

# 9. Inner SAVEPOINT RELEASE + outer SAVEPOINT ROLLBACK TO (verifies COMMIT_SUB subid reparenting)
run_sp_release_outer_rollback() {
  for MODE in same split; do
    if [ "$MODE" = "same" ]; then
      setup_env "sror_${MODE}" postgres "postgres:postgres" 0700 -1 4 && start_d "sror_${MODE}" postgres && start_pg "sror_${MODE}" && install_helpers
    else
      setup_env "sror_${MODE}" cuvsd "cuvsd:cuvsgrp" 1777 10001 4 && start_d "sror_${MODE}" cuvsd && start_pg "sror_${MODE}" && install_helpers
    fi || { check_case "sp-release-outer-rb-${MODE}" 0 "setup failed"; stop_env; continue; }

    OUT=$($PSQL "psql -qAt -v ON_ERROR_STOP=1" 2>&1 <<'SQL'
CREATE TABLE tc (id int primary key, v vector(4));
INSERT INTO tc SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX ic ON tc USING cagra (v vector_l2_ops);
INSERT INTO tc VALUES (201, '[0.5,0,0,0]');

CREATE TABLE te (id int primary key, v vector(4));
INSERT INTO te SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX ie ON te USING cagra (expr_vec(v) vector_l2_ops);
INSERT INTO te VALUES (201, '[0.5,0,0,0]');

CREATE TABLE tf (id int primary key, v vector(4));
INSERT INTO tf SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,100) g;
CREATE INDEX if_i ON tf USING flat (v vector_l2_ops);
INSERT INTO tf VALUES (201, '[0.5,0,0,0]');
DELETE FROM tf WHERE id = 1; VACUUM tf;

CREATE TABLE tq (id int primary key, v vector(4));
INSERT INTO tq SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,200) g;
CREATE INDEX iq ON tq USING ivfpq (v vector_l2_ops) WITH (n_lists=4, pq_bits=8, pq_dim=2);
DELETE FROM tq WHERE id <= 2; VACUUM tq;

-- 9a. Inner RELEASE + outer ROLLBACK TO + COMMIT (no heap-fallback wedge; also observe immediate vs deferred status)
BEGIN;
SAVEPOINT s1; SAVEPOINT s2; REINDEX INDEX ic; RELEASE SAVEPOINT s2; ROLLBACK TO SAVEPOINT s1;
COMMIT;
SELECT 'c_cm=' || gpu_chk('tc','ic','v','[0.5,0,0,0]');

BEGIN;
SAVEPOINT s1; SAVEPOINT s2; REINDEX INDEX ie; RELEASE SAVEPOINT s2; ROLLBACK TO SAVEPOINT s1;
SELECT 'e_pre=' || s.current || ':' || s.reason FROM pg_cuvs_build_identity_status() s WHERE s.index = 'ie'::regclass;
COMMIT;
SELECT 'e_cm=' || gpu_chk('te','ie','expr_vec(v)','[0.5,0,0,0]');

BEGIN;
SAVEPOINT s1; SAVEPOINT s2; REINDEX INDEX if_i; RELEASE SAVEPOINT s2; ROLLBACK TO SAVEPOINT s1;
SELECT 'f_pre=' || s.current || ':' || s.reason FROM pg_cuvs_build_identity_status() s WHERE s.index = 'if_i'::regclass;
COMMIT;
SELECT 'f_cm=' || gpu_chk('tf','if_i','v','[0.5,0,0,0]');

BEGIN;
SAVEPOINT s1; SAVEPOINT s2; REINDEX INDEX iq; RELEASE SAVEPOINT s2; ROLLBACK TO SAVEPOINT s1;
SELECT 'q_pre=' || s.current || ':' || s.reason FROM pg_cuvs_build_identity_status() s WHERE s.index = 'iq'::regclass;
COMMIT;
SELECT 'q_cm=' || gpu_chk('tq','iq','v','[1,0,0,0]');

-- 9b. Inner RELEASE + outer ROLLBACK TO + sequential REINDEX in same outer txn (must not raise false 0A000)
BEGIN;
SAVEPOINT s1; SAVEPOINT s2; REINDEX INDEX ic; RELEASE SAVEPOINT s2; ROLLBACK TO SAVEPOINT s1;
SAVEPOINT s3; REINDEX INDEX ic; ROLLBACK TO SAVEPOINT s3;
COMMIT;
SELECT 'c_rt=' || gpu_chk('tc','ic','v','[0.5,0,0,0]');

BEGIN;
SAVEPOINT s1; SAVEPOINT s2; REINDEX INDEX ie; RELEASE SAVEPOINT s2; ROLLBACK TO SAVEPOINT s1;
SAVEPOINT s3; REINDEX INDEX ie; ROLLBACK TO SAVEPOINT s3;
COMMIT;
SELECT 'e_rt=' || gpu_chk('te','ie','expr_vec(v)','[0.5,0,0,0]');

BEGIN;
SAVEPOINT s1; SAVEPOINT s2; REINDEX INDEX if_i; RELEASE SAVEPOINT s2; ROLLBACK TO SAVEPOINT s1;
SAVEPOINT s3; REINDEX INDEX if_i; ROLLBACK TO SAVEPOINT s3;
COMMIT;
SELECT 'f_rt=' || gpu_chk('tf','if_i','v','[0.5,0,0,0]');

BEGIN;
SAVEPOINT s1; SAVEPOINT s2; REINDEX INDEX iq; RELEASE SAVEPOINT s2; ROLLBACK TO SAVEPOINT s1;
SAVEPOINT s3; REINDEX INDEX iq; ROLLBACK TO SAVEPOINT s3;
COMMIT;
SELECT 'q_rt=' || gpu_chk('tq','iq','v','[1,0,0,0]');
SQL
)
    RC=$?
    WARN_CNT=$(echo "$OUT" | grep -c "WARNING:" || true)
    LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
    PRE_OK=0
    if [ "$MODE" = "same" ]; then
      echo "$OUT" | grep -q "e_pre=false:built for another relfilenode" && \
        echo "$OUT" | grep -q "f_pre=true:current" && \
        echo "$OUT" | grep -q "q_pre=true:current" && PRE_OK=1
    else
      echo "$OUT" | grep -q "e_pre=false:built for another relfilenode" && \
        echo "$OUT" | grep -q "f_pre=false:built for another relfilenode" && \
        echo "$OUT" | grep -q "q_pre=false:built for another relfilenode" && PRE_OK=1
    fi
    OK=0
    if [ "$RC" = "0" ] && [ "$WARN_CNT" = "0" ] && [ "$LEFT" = "0" ] && [ "$PRE_OK" = "1" ] &&
       echo "$OUT" | grep -q "c_cm=t|t:current|0:none|201,1,2" &&
       echo "$OUT" | grep -q "e_cm=t|t:current|0:none|201,1,2" &&
       echo "$OUT" | grep -q "f_cm=t|t:current|0:none|201,2,3" &&
       echo "$OUT" | grep -q "q_cm=t|t:current|0:none|3,4,5" &&
       echo "$OUT" | grep -q "c_rt=t|t:current|0:none|201,1,2" &&
       echo "$OUT" | grep -q "e_rt=t|t:current|0:none|201,1,2" &&
       echo "$OUT" | grep -q "f_rt=t|t:current|0:none|201,2,3" &&
       echo "$OUT" | grep -q "q_rt=t|t:current|0:none|3,4,5"; then
      OK=1
    fi
    check_case "sp-release-outer-rb-${MODE}" "$OK" "rc=$RC warn=$WARN_CNT pre=$PRE_OK left=$LEFT out=$(echo "$OUT" | tr '\n' ' ')"
    stop_env
  done
}

run_sp_all_ams "same-sp-all-ams" postgres "postgres:postgres" 0700 -1
run_sp_all_ams "split-sp-all-ams" cuvsd "cuvsd:cuvsgrp" 1777 10001
run_same_2pc_sp
run_split_deferred_retry
run_same_sp_crash
run_expr_dirty_replay
run_deferred_cagra_trunc_ins
run_split_sharded_sp_insert
run_sp_release_outer_rollback

TOTAL=$((PASSED + FAILS))
echo "============================================================"
echo "SAVEPOINT & DEFERRED RETRY SUMMARY: ${PASSED}/${TOTAL} GREEN, ${FAILS}/${TOTAL} RED"
echo "============================================================"
exit $FAILS
