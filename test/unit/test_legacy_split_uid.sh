#!/bin/sh
# Regression test for split-UID transactional legacy REINDEX recovery:
#   1) F5: sharded (shards=2) non-sticky 0770 with cuvs.daemon_uid=10001
#   2) Finding1-sharded-duid-1: sharded non-sticky 0770 with default cuvs.daemon_uid=-1
#   3) Finding1-unsharded-duid-1: unsharded non-sticky 0770 with default cuvs.daemon_uid=-1
#   4) F6-first-try: sticky root:root 1777 + PG .delta + interrupted BUILD recovers on 1st query (0 failed exchanges)
#   5) Finding3-self-heal: pre-existing daemon-owned 0644 .relfilenode in non-sticky 0770 self-heals to PG-owned 0644
#   6) F7-single: .relfilenode ENOENT in sticky 1777 (SELECT mode) recreates 0644 PG-owned record and recovers
#   7) F7-sharded: .relfilenode ENOENT in sticky 1777 (RESTORE mode, shards=2) recreates 0644 PG-owned record and recovers
#
# Runs all 7 scenarios without aborting on the first failure and reports every
# scenario's GREEN/RED verdict. Requires root privileges (to run postgres and
# a separate cuvsd UID) and BUILD_DIR pointing to built pg_cuvs.so and
# pg_cuvs_server_test (default: current directory).
set -u

BUILD_DIR="${BUILD_DIR:-$(pwd)}"
PKGLIBDIR=$(pg_config --pkglibdir)
EXTDIR="$(pg_config --sharedir)/extension"
# Never overwrite pg_cuvs.so in place with `cp` (O_TRUNC), which crashes any
# already-running PostgreSQL cluster that has mmap'd the library. `install`
# unlinks the destination before writing a new inode; skip altogether if identical.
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
else
  for f in "$BUILD_DIR"/*.sql; do
    [ -f "$f" ] || continue
    bn=$(basename "$f")
    cmp -s "$f" "$EXTDIR/$bn" 2>/dev/null || install -m 644 "$f" "$EXTDIR/$bn" || true
  done
fi

# Stage pg_cuvs_server_test into a world-traversable temp dir so unprivileged
# cuvsd/postgres users can exec it even when BUILD_DIR lives under a 0750 home
# directory (e.g. /home/runner/work/... on GitHub Actions).
STAGE_DIR=$(mktemp -d /tmp/cuvs_split_uid_bin.XXXXXX) || exit 1
chmod 0755 "$STAGE_DIR"
SERVER_BIN="$STAGE_DIR/pg_cuvs_server_test"
install -m 755 "$BUILD_DIR/pg_cuvs_server_test" "$SERVER_BIN" || { rm -rf "$STAGE_DIR"; exit 1; }
trap 'pkill -9 -f "$SERVER_BIN" 2>/dev/null || true; rm -rf "$STAGE_DIR"' EXIT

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
PG_PORT="${LEGACY_SPLIT_UID_PORT:-5439}"
PG_UID=$(id -u postgres)
FAILS=0
PASSED=0
run_pg_cmd() {
  su -s /bin/sh postgres -c "PATH='$PG_BIN':\$PATH PGHOST='$PGDATA' PGPORT='$PG_PORT' $1"
}
PSQL="run_pg_cmd"

setup_env() {
  NAME="$1"; DIR_OWNER="$2"; DIR_MODE="$3"; SHARD_CNT="$4"; DUID="${5:-10001}"
  PGDATA="/tmp/pgdata_${NAME}"
  IDXDIR="/tmp/idx_${NAME}"
  SOCKDIR="/tmp/sock_${NAME}"
  SOCK="$SOCKDIR/cuvs.sock"
  rm -rf "$PGDATA" "$IDXDIR" "$SOCKDIR" "/tmp/pg_${NAME}.log" "/tmp/daemon_${NAME}.log" "/tmp/initdb_${NAME}.log"
  mkdir -p "$PGDATA" "$IDXDIR" "$SOCKDIR"
  touch "/tmp/pg_${NAME}.log" "/tmp/daemon_${NAME}.log"
  chown -R postgres:postgres "$PGDATA" "/tmp/pg_${NAME}.log"
  chown "$DIR_OWNER" "$IDXDIR"
  chown cuvsd:cuvsgrp "$SOCKDIR" "/tmp/daemon_${NAME}.log"
  chmod "$DIR_MODE" "$IDXDIR"
  chmod 0770 "$SOCKDIR"

  su -s /bin/sh postgres -c "'$PG_BIN/initdb' -D '$PGDATA' --no-locale --encoding=UTF8 >'/tmp/initdb_${NAME}.log' 2>&1" || {
    echo "[$NAME] initdb failed:"
    cat "/tmp/initdb_${NAME}.log" 2>/dev/null || true
    return 1
  }
  cat >> "$PGDATA/postgresql.conf" <<EOF
listen_addresses = ''
unix_socket_directories = '$PGDATA'
port = $PG_PORT
shared_preload_libraries = 'pg_cuvs'
cuvs.socket_path = '$SOCK'
cuvs.index_dir = '$IDXDIR'
cuvs.daemon_uid = $DUID
cuvs.shard_count = $SHARD_CNT
EOF
  return 0
}

kill_daemons() {
  pkill -9 -f "$SERVER_BIN" 2>/dev/null || true
}

start_d() {
  NAME="$1"; EXTRA_ENV="${2:-}"
  kill_daemons
  sleep 0.2
  rm -f "$SOCK"
  su -s /bin/sh cuvsd -c "umask 007; $EXTRA_ENV '$SERVER_BIN' --socket '$SOCK' --index-dir '$IDXDIR' >>'/tmp/daemon_${NAME}.log' 2>&1 &"
  for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    [ -S "$SOCK" ] && { chmod 0660 "$SOCK"; return 0; }
    sleep 0.2
  done
  echo "[$NAME] daemon start failed (socket=$SOCK):"
  cat "/tmp/daemon_${NAME}.log" 2>/dev/null || true
  return 1
}

start_pg() {
  if ! su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -l '/tmp/pg_${NAME}.log' -w start >/dev/null"; then
    echo "[$NAME] pg_ctl start failed:"
    cat "/tmp/pg_${NAME}.log" 2>/dev/null || true
    return 1
  fi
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

# 1. F5 (daemon_uid=10001, 0770, shards=2)
run_f5() {
  setup_env "f5" "cuvsd:cuvsgrp" "0770" "2" "10001" && start_d "f5" "" && start_pg || {
    check_case "F5" "0" "setup/start failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;'" >/dev/null 2>&1 &&
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE tf5 (id int primary key, v vector(4));
INSERT INTO tf5 SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX idxf5 ON tf5 USING cagra (v vector_l2_ops);
BEGIN; REINDEX INDEX idxf5; ROLLBACK;
SET enable_seqscan = off;
SELECT id FROM tf5 ORDER BY v <-> '[50,0,0,0]' LIMIT 1;
SQL
  RC=$?
  UID_V=$(stat -c '%u' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  MODE_V=$(stat -c '%a' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  RE_RC=1
  if [ "$RC" = "0" ]; then
    $PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX idxf5;'" >/dev/null 2>&1
    RE_RC=$?
  fi
  CUR=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxf5'::regclass;\"" 2>/dev/null || echo "err")
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf5 ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$RE_RC" = "0" ] && [ "$UID_V" = "$PG_UID" ] && [ "$MODE_V" = "644" ] && [ "$CUR" = "true|current" ] && [ "$ANS" = "50" ] && OK=1
  check_case "F5" "$OK" "rc=$RC reindex_rc=$RE_RC uid=$UID_V mode=$MODE_V post_reindex=$CUR ans=$ANS"
  stop_env
}

# 2. Finding 1 (default cuvs.daemon_uid=-1, 0770, shards=2)
run_f1s() {
  setup_env "f1s" "cuvsd:cuvsgrp" "0770" "2" "-1" && start_d "f1s" "" && start_pg || {
    check_case "Finding1-sharded-duid-1" "0" "setup/start failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;'" >/dev/null 2>&1 &&
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE tf1s (id int primary key, v vector(4));
INSERT INTO tf1s SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX idxf1s ON tf1s USING cagra (v vector_l2_ops);
BEGIN; REINDEX INDEX idxf1s; ROLLBACK;
SQL
  RC=$?
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf1s ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  UID_V=$(stat -c '%u' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  RE_RC=1
  if [ "$RC" = "0" ]; then
    $PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX idxf1s;'" >/dev/null 2>&1
    RE_RC=$?
  fi
  CUR=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxf1s'::regclass;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$RE_RC" = "0" ] && [ "$UID_V" = "$PG_UID" ] && [ "$LEFT" = "0" ] && [ "$CUR" = "true|current" ] && [ "$ANS" = "50" ] && OK=1
  check_case "Finding1-sharded-duid-1" "$OK" "rc=$RC reindex_rc=$RE_RC uid=$UID_V left=$LEFT post_reindex=$CUR ans=$ANS"
  stop_env
}

# 3. Finding 1 (default cuvs.daemon_uid=-1, 0770, shards=0)
run_f1u() {
  setup_env "f1u" "cuvsd:cuvsgrp" "0770" "0" "-1" && start_d "f1u" "" && start_pg || {
    check_case "Finding1-unsharded-duid-1" "0" "setup/start failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;'" >/dev/null 2>&1 &&
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE tf1u (id int primary key, v vector(4));
INSERT INTO tf1u SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 100) i;
CREATE INDEX idxf1u ON tf1u USING cagra (v vector_l2_ops);
BEGIN; REINDEX INDEX idxf1u; ROLLBACK;
SQL
  RC=$?
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf1u ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  UID_V=$(stat -c '%u' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  CUR=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxf1u'::regclass;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$UID_V" = "$PG_UID" ] && [ "$LEFT" = "0" ] && [ "$CUR" = "true|current" ] && [ "$ANS" = "50" ] && OK=1
  check_case "Finding1-unsharded-duid-1" "$OK" "rc=$RC uid=$UID_V left=$LEFT status=$CUR ans=$ANS"
  stop_env
}

# 4. F6 + Finding 2 (sticky root:root 1777 + PG .delta + interrupted BUILD -> FIRST attempt succeeds!)
run_f6() {
  setup_env "f6" "root:root" "1777" "0" "10001" && start_d "f6" "" && start_pg || {
    check_case "F6-first-try" "0" "setup/start failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;'" >/dev/null 2>&1 &&
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE tf6 (id int primary key, v vector(4));
INSERT INTO tf6 SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 100) i;
CREATE INDEX idxf6 ON tf6 USING cagra (v vector_l2_ops);
SQL
  RC=$?
  kill_daemons; sleep 0.2; rm -f "$SOCK"
  $PSQL "psql -v ON_ERROR_STOP=1 -c \"INSERT INTO tf6 VALUES (301, '[301,0,0,0]');\"" >/dev/null 2>&1 || RC=1
  start_d "f6" "CUVS_FAULT_BUILD_PUBLISH_DELAY_MS=3000" || RC=1
  $PSQL "psql" >/dev/null 2>&1 <<'SQL' || true
SET statement_timeout = '400ms';
REINDEX INDEX idxf6;
SQL
  start_d "f6" "" || RC=1
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf6 ORDER BY v <-> '[301,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  FAIL_EXCH=$(grep -c "split exchange peer uid=${PG_UID} status=1" /tmp/daemon_f6.log 2>/dev/null || true)
  OK_EXCH=$(grep -c "split exchange peer uid=${PG_UID} status=0" /tmp/daemon_f6.log 2>/dev/null || true)
  RFN_SZ=$(stat -c '%s' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "0")
  RFN_UID=$(stat -c '%u' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  RFN_MODE=$(stat -c '%a' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  CUR=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxf6'::regclass;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$RFN_SZ" != "0" ] && [ "$RFN_UID" = "$PG_UID" ] && [ "$RFN_MODE" = "644" ] && \
    [ "$CUR" = "true|current" ] && [ "$ANS" = "301" ] && [ "$LEFT" = "0" ] && \
    [ "$FAIL_EXCH" = "0" ] && [ "$OK_EXCH" = "1" ] && OK=1
  check_case "F6-first-try" "$OK" "rc=$RC rfn_sz=$RFN_SZ uid=$RFN_UID mode=$RFN_MODE status=$CUR ans=$ANS left=$LEFT exch_ok=$OK_EXCH exch_fail=$FAIL_EXCH"
  stop_env
}

# 5. Finding 3 (unsharded: pre-existing daemon-owned 0644 .relfilenode in non-sticky 0770 self-heals)
run_f3heal() {
  setup_env "f3heal" "cuvsd:cuvsgrp" "0770" "0" "10001" && start_d "f3heal" "" && start_pg || {
    check_case "Finding3-self-heal" "0" "setup/start failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;'" >/dev/null 2>&1 &&
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE tf3 (id int primary key, v vector(4));
INSERT INTO tf3 SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX idxf3 ON tf3 USING cagra (v vector_l2_ops);
BEGIN; REINDEX INDEX idxf3; ROLLBACK;
SQL
  RC=$?
  chown cuvsd:cuvsgrp "$IDXDIR"/*.relfilenode 2>/dev/null || RC=1
  chmod 0644 "$IDXDIR"/*.relfilenode 2>/dev/null || RC=1
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf3 ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  UID_V=$(stat -c '%u' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  MODE_V=$(stat -c '%a' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  RE_RC=1
  if [ "$RC" = "0" ]; then
    $PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX idxf3;'" >/dev/null 2>&1
    RE_RC=$?
  fi
  CUR=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxf3'::regclass;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$RE_RC" = "0" ] && [ "$UID_V" = "$PG_UID" ] && [ "$MODE_V" = "644" ] && [ "$LEFT" = "0" ] && [ "$CUR" = "true|current" ] && [ "$ANS" = "50" ] && OK=1
  check_case "Finding3-self-heal" "$OK" "rc=$RC reindex_rc=$RE_RC uid=$UID_V mode=$MODE_V left=$LEFT post_reindex=$CUR ans=$ANS"
  stop_env
}

# 5b. Finding 3 sharded (1.3.19): daemon-owned fixed-name .relfilenode never blocks search or next REINDEX
run_f3_sharded() {
  setup_env "f3s" "cuvsd:cuvsgrp" "0770" "2" "10001" && start_d "f3s" "" && start_pg || {
    check_case "Finding3-sharded" "0" "setup/start failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;'" >/dev/null 2>&1 &&
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE tf3s (id int primary key, v vector(4));
INSERT INTO tf3s SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX idxf3s ON tf3s USING cagra (v vector_l2_ops);
BEGIN; REINDEX INDEX idxf3s; ROLLBACK;
SQL
  RC=$?
  chown cuvsd:cuvsgrp "$IDXDIR"/*.relfilenode 2>/dev/null || RC=1
  chmod 0644 "$IDXDIR"/*.relfilenode 2>/dev/null || RC=1
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf3s ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  RE_RC=1
  if [ "$RC" = "0" ]; then
    $PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX idxf3s;'" >/dev/null 2>&1
    RE_RC=$?
  fi
  CUR=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxf3s'::regclass;\"" 2>/dev/null || echo "err")
  ANS2=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf3s ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$RE_RC" = "0" ] && [ "$LEFT" = "0" ] && [ "$CUR" = "true|current" ] && [ "$ANS" = "50" ] && [ "$ANS2" = "50" ] && OK=1
  check_case "Finding3-sharded" "$OK" "rc=$RC reindex_rc=$RE_RC left=$LEFT post_reindex=$CUR ans=$ANS ans2=$ANS2"
  stop_env
}

# 5c. Finding 3 sharded upgrade-polluted (pre-1.3.20 F5 state: .relfilenode already daemon-owned before first REINDEX)
run_f3_sharded_upgrade() {
  setup_env "f3su" "cuvsd:cuvsgrp" "0770" "2" "10001" && start_d "f3su" "" && start_pg || {
    check_case "Finding3-sharded-upgrade" "0" "setup/start failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;'" >/dev/null 2>&1 &&
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE tf3su (id int primary key, v vector(4));
INSERT INTO tf3su SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX idxf3su ON tf3su USING cagra (v vector_l2_ops);
SQL
  RC=$?
  # Pre-existing daemon-owned .relfilenode left by an older release before upgrade
  chown cuvsd:cuvsgrp "$IDXDIR"/*.relfilenode 2>/dev/null || RC=1
  chmod 0644 "$IDXDIR"/*.relfilenode 2>/dev/null || RC=1
  if [ "$RC" = "0" ]; then
    $PSQL "psql -v ON_ERROR_STOP=1 -c 'BEGIN; REINDEX INDEX idxf3su; ROLLBACK;'" >/dev/null 2>&1 || RC=1
  fi
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf3su ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  RE_RC=1
  if [ "$RC" = "0" ]; then
    $PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX idxf3su;'" >/dev/null 2>&1
    RE_RC=$?
  fi
  CUR=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxf3su'::regclass;\"" 2>/dev/null || echo "err")
  ANS2=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf3su ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$RE_RC" = "0" ] && [ "$LEFT" = "0" ] && [ "$CUR" = "true|current" ] && [ "$ANS" = "50" ] && [ "$ANS2" = "50" ] && OK=1
  check_case "Finding3-sharded-upgrade" "$OK" "rc=$RC reindex_rc=$RE_RC left=$LEFT post_reindex=$CUR ans=$ANS ans2=$ANS2"
  stop_env
}

# 6. F7-single (.relfilenode ENOENT in sticky 1777, SELECT mode)
run_f7_single() {
  setup_env "f7" "root:root" "1777" "0" "10001" && start_d "f7" "" && start_pg || {
    check_case "F7-single" "0" "setup/start failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;'" >/dev/null 2>&1 &&
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE tf7 (id int primary key, v vector(4));
INSERT INTO tf7 SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 100) i;
CREATE INDEX idxf7 ON tf7 USING cagra (v vector_l2_ops);
BEGIN; REINDEX INDEX idxf7; ROLLBACK;
SQL
  RC=$?
  rm -f "$IDXDIR"/*.relfilenode
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf7 ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  UID_V=$(stat -c '%u' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  MODE_V=$(stat -c '%a' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  CUR=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxf7'::regclass;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$UID_V" = "$PG_UID" ] && [ "$MODE_V" = "644" ] && [ "$LEFT" = "0" ] && [ "$CUR" = "true|current" ] && [ "$ANS" = "50" ] && OK=1
  check_case "F7-single" "$OK" "rc=$RC uid=$UID_V mode=$MODE_V left=$LEFT status=$CUR ans=$ANS"
  stop_env
}

# 7. F7-sharded (.relfilenode removed between REINDEX and ROLLBACK in sticky 1777, shards=2)
run_f7_sharded() {
  setup_env "f7s" "root:root" "1777" "2" "10001" && start_d "f7s" "" && start_pg || {
    check_case "F7-sharded" "0" "setup/start failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;'" >/dev/null 2>&1 &&
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE tf7s (id int primary key, v vector(4));
INSERT INTO tf7s SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX idxf7s ON tf7s USING cagra (v vector_l2_ops);
SQL
  RC=$?
  if [ "$RC" = "0" ]; then
    # Remove fixed-name .relfilenode between REINDEX and ROLLBACK (mid-transaction)
    $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<SQL
BEGIN;
REINDEX INDEX idxf7s;
\! rm -f '$IDXDIR'/*.relfilenode
ROLLBACK;
SQL
    RC=$?
  fi
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf7s ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  # Verify automatic recovery to true|current via next REINDEX without manual cleanup
  RE_RC=1
  if [ "$RC" = "0" ]; then
    $PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX idxf7s;'" >/dev/null 2>&1
    RE_RC=$?
  fi
  CUR=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxf7s'::regclass;\"" 2>/dev/null || echo "err")
  ANS2=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf7s ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$RE_RC" = "0" ] && [ "$LEFT" = "0" ] && [ "$CUR" = "true|current" ] && [ "$ANS" = "50" ] && [ "$ANS2" = "50" ] && OK=1
  check_case "F7-sharded" "$OK" "rc=$RC reindex_rc=$RE_RC left=$LEFT post_reindex=$CUR ans=$ANS ans2=$ANS2"
  stop_env
}

# 7b. F7-sharded-live-delete: deleting .relfilenode on an already-recovered live index
# honestly reports status=false and auto-heals to true|current on next REINDEX.
run_f7_sharded_live_delete() {
  setup_env "f7sl" "root:root" "1777" "2" "10001" && start_d "f7sl" "" && start_pg || {
    check_case "F7-sharded-live-delete" "0" "setup/start failed"; stop_env; return
  }
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;'" >/dev/null 2>&1 &&
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE tf7sl (id int primary key, v vector(4));
INSERT INTO tf7sl SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX idxf7sl ON tf7sl USING cagra (v vector_l2_ops);
BEGIN; REINDEX INDEX idxf7sl; ROLLBACK;
SQL
  RC=$?
  rm -f "$IDXDIR"/*.relfilenode
  CUR_BEFORE=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxf7sl'::regclass;\"" 2>/dev/null || echo "err")
  ANS_BEFORE=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf7sl ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  RE_RC=1
  if [ "$RC" = "0" ]; then
    $PSQL "psql -v ON_ERROR_STOP=1 -c 'REINDEX INDEX idxf7sl;'" >/dev/null 2>&1
    RE_RC=$?
  fi
  CUR_AFTER=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxf7sl'::regclass;\"" 2>/dev/null || echo "err")
  ANS_AFTER=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tf7sl ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  OK=0
  [ "$RC" = "0" ] && [ "$CUR_BEFORE" = "false|no build record" ] && [ "$ANS_BEFORE" = "50" ] && \
    [ "$RE_RC" = "0" ] && [ "$CUR_AFTER" = "true|current" ] && [ "$ANS_AFTER" = "50" ] && OK=1
  check_case "F7-sharded-live-delete" "$OK" "rc=$RC before=$CUR_BEFORE/$ANS_BEFORE reindex_rc=$RE_RC after=$CUR_AFTER/$ANS_AFTER"
  stop_env
}

# 8-11. Immediate PG crash right after ROLLBACK + XID reuse probe (same/split x shards 0/2)
run_crash_case() {
  LABEL="$1"; DUSER="$2"; SHARDS="$3"
  NAME="$LABEL"
  PGDATA="/tmp/pgdata_${NAME}"
  IDXDIR="/tmp/idx_${NAME}"
  SOCKDIR="/tmp/sock_${NAME}"
  SOCK="$SOCKDIR/cuvs.sock"
  rm -rf "$PGDATA" "$IDXDIR" "$SOCKDIR" "/tmp/pg_${NAME}.log" "/tmp/daemon_${NAME}.log" "/tmp/initdb_${NAME}.log"
  mkdir -p "$PGDATA" "$IDXDIR" "$SOCKDIR"
  touch "/tmp/pg_${NAME}.log" "/tmp/daemon_${NAME}.log"
  chown -R postgres:postgres "$PGDATA" "/tmp/pg_${NAME}.log"
  if [ "$DUSER" = "postgres" ]; then
    chown postgres:postgres "$IDXDIR" "$SOCKDIR" "/tmp/daemon_${NAME}.log"
    chmod 0700 "$IDXDIR" "$SOCKDIR"
    DUID="-1"
  else
    chown cuvsd:cuvsgrp "$IDXDIR" "$SOCKDIR" "/tmp/daemon_${NAME}.log"
    chmod 0770 "$IDXDIR" "$SOCKDIR"
    DUID="10001"
  fi
  su -s /bin/sh postgres -c "'$PG_BIN/initdb' -D '$PGDATA' --no-locale --encoding=UTF8 >'/tmp/initdb_${NAME}.log' 2>&1" || {
    echo "[$LABEL] initdb failed:"
    cat "/tmp/initdb_${NAME}.log" 2>/dev/null || true
    check_case "$LABEL" "0" "initdb failed"; stop_env; return
  }
  cat >> "$PGDATA/postgresql.conf" <<EOF
listen_addresses = ''
unix_socket_directories = '$PGDATA'
port = $PG_PORT
shared_preload_libraries = 'pg_cuvs'
cuvs.socket_path = '$SOCK'
cuvs.index_dir = '$IDXDIR'
cuvs.daemon_uid = $DUID
cuvs.shard_count = $SHARDS
EOF
  kill_daemons; sleep 0.2; rm -f "$SOCK"
  su -s /bin/sh "$DUSER" -c "umask 007; '$SERVER_BIN' --socket '$SOCK' --index-dir '$IDXDIR' >>'/tmp/daemon_${NAME}.log' 2>&1 &"
  READY=0
  for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    if [ -S "$SOCK" ]; then chmod 0660 "$SOCK"; READY=1; break; fi
    sleep 0.2
  done
  if [ "$READY" != "1" ]; then
    echo "[$LABEL] daemon start failed (user=$DUSER socket=$SOCK):"
    cat "/tmp/daemon_${NAME}.log" 2>/dev/null || true
  fi
  if [ "$READY" != "1" ] || ! start_pg; then
    check_case "$LABEL" "0" "daemon/pg start failed"; stop_env; return
  fi
  $PSQL "psql -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs;'" >/dev/null 2>&1 &&
  $PSQL "psql -v ON_ERROR_STOP=1" >/dev/null 2>&1 <<'SQL'
CREATE TABLE tc (id int primary key, v vector(4));
INSERT INTO tc SELECT i, ARRAY[i::float4, 0, 0, 0]::vector(4) FROM generate_series(1, 200) i;
CREATE INDEX idxc ON tc USING cagra (v vector_l2_ops);
BEGIN; REINDEX INDEX idxc; ROLLBACK;
SQL
  RC=$?
  # Immediate crash right after ROLLBACK before any WAL flush or recovery query
  su -s /bin/sh postgres -c "'$PG_BIN/pg_ctl' -D '$PGDATA' -m immediate stop >/dev/null" 2>/dev/null || true
  start_pg || RC=1
  # Trigger an unrelated committed write transaction to probe XID reuse
  $PSQL "psql -qAt -c 'CREATE TABLE reuse_probe(a int);'" >/dev/null 2>&1 || RC=1
  ANS=$($PSQL "psql -qAt -c \"SET enable_seqscan = off; SELECT id FROM tc ORDER BY v <-> '[50,0,0,0]' LIMIT 1;\"" 2>/dev/null || echo "err")
  LEFT=$(ls -d "$IDXDIR"/.legacy-reindex-* "$IDXDIR"/.legacy-pg-reindex-* 2>/dev/null | wc -l | tr -d ' ')
  CUR=$($PSQL "psql -qAt -c \"SELECT current || '|' || reason FROM pg_cuvs_build_identity_status() WHERE index = 'idxc'::regclass;\"" 2>/dev/null || echo "err")
  UID_V=$(stat -c '%u' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  MODE_V=$(stat -c '%a' "$IDXDIR"/*.relfilenode 2>/dev/null || echo "none")
  OK=0
  [ "$RC" = "0" ] && [ "$UID_V" = "$PG_UID" ] && [ "$MODE_V" = "644" ] && [ "$LEFT" = "0" ] && [ "$CUR" = "true|current" ] && [ "$ANS" = "50" ] && OK=1
  check_case "$LABEL" "$OK" "rc=$RC uid=$UID_V mode=$MODE_V left=$LEFT status=$CUR ans=$ANS"
  stop_env
}

run_f5
run_f1s
run_f1u
run_f6
run_f3heal
run_f3_sharded
run_f3_sharded_upgrade
run_f7_single
run_f7_sharded
run_f7_sharded_live_delete
run_crash_case "Crash-same-s0" postgres 0
run_crash_case "Crash-same-s2" postgres 2
run_crash_case "Crash-split-s0" cuvsd 0
run_crash_case "Crash-split-s2" cuvsd 2

TOTAL=$((PASSED + FAILS))
echo "============================================================"
echo "SPLIT-UID REGRESSION SUMMARY: ${PASSED}/${TOTAL} GREEN, ${FAILS}/${TOTAL} RED"
echo "============================================================"
exit $FAILS
