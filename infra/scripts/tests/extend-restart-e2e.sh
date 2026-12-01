#!/usr/bin/env bash
# extend-restart-e2e.sh: rows that EXTEND added to a cagra index, across a daemon stop and
# across the compaction of VACUUM. pg_regress cannot stop the daemon, so this script runs
# its own cluster and its own daemon in a temporary directory and stops only those.
#
#   sigkill, sigterm        committed rows are found after the daemon stopped
#   race, retry, after      the compaction removes the dead row, not the one in its slot
#   again, again_no_daemon  a row that died in a reused slot leaves no entry behind
#   died_unsaved            the same for a row that died before any save
#   failed_save             the compaction cannot save, the daemon stops, the slot is reused
#   slash                   the daemon's directory is spelled with a trailing slash
#   own_dir                 an index with its own index_dir compacts more than once
#   reindex_old_cagra       a REINDEX that reordered the heap, then the old .cagra is put
#                           back: the index is marked stale and no answer is wrong (#235)
#   failed_save_twice       failed saves preserve the old graph and block inserts until
#                           restart, which replays rows acknowledged before VACUUM
#   compact_left_tombstone  the compaction saved and the daemon ended before it removed
#                           the tombstone and its .absorbed: a row in the dead row's slot
#                           is still found
#   between_renames         a SIGTERM save, then the old .cagra and the old journal are
#                           put back (a stop between the two renames): marked stale, no
#                           answer is wrong
#   delta_delete_reuse      a deleted .delta row's slot is reused: the old vector must
#                           not rank the new row (#259 case 1)
#   delta_rollback_reuse    a rolled-back .delta row's slot is reused: the old vector
#                           must not rank the new row (#259 case 3)
#   delta_shard_rollback_reuse
#                           the same rollback in a sharded index, whose inserts use
#                           .delta without a VRAM restriction (#259 case 2)
#   extend_rollback_reuse   a rolled-back EXTEND row's slot is reused: VACUUM sees the
#                           journal row and the new row keeps its own distance (#259 case 4)
#
# Not in the default run (name them in CASES):
#   torn                    a torn record at the end of the extend journal is dropped
#   damaged                 a damaged record in its middle marks the index stale
#   replay_batch            batches of 200, 256 and 400 rows after a replay are found
#   fault_fsync             the journal's fdatasync fails: the row goes to .delta and is
#                           returned once, before and after a SIGKILL (a CUVS_TEST_HOOKS server)
#   fault_count             same fallback when writing the durable count fails
#   fault_replay            the replay fails three times: the index is marked stale
#                           (a CUVS_TEST_HOOKS server)
#   vacuum_tentative_tail   VACUUM rejects a bound covering an unconfirmed append
#   unreadable_journal      VACUUM with the daemon down refuses to free unseen journal TIDs
#   reindex_same_tids       a leftover journal cannot replay onto a rebuilt graph
#   saved_tombstone_plan    a cached plan cannot skip a tombstone after a save
#   publish_order          a later sync can finish first, without acknowledging the stalled INSERT
#   publish_retired        a sync that finishes after compaction cannot publish to the old journal
#   publish_unrelated      a search of another index does not wait for a journal count write
#                           (all three publish cases need a CUVS_TEST_HOOKS server)
#
# A case is PASS, FAIL (a wrong answer) or INVALID (its precondition did not hold, or a
# statement failed); only PASS counts. Exit 0: all PASS. 1: a FAIL. 2: no FAIL, an INVALID.
#
# Needs a GPU, pg_cuvs and pgvector installed for PG_CONFIG's server, and a user that
# initdb accepts (not root).
#   usage: [PG_CONFIG=pg_config] [REPS=3] [CASES="sigkill retry"] extend-restart-e2e.sh [pg_cuvs_server]
set -u

SERVER=${1:-./pg_cuvs_server}
PG_CONFIG=${PG_CONFIG:-pg_config}
REPS=${REPS:-3}
ALL="sigkill sigterm race retry after again again_no_daemon died_unsaved failed_save slash own_dir"
ALL="$ALL reindex_old_cagra failed_save_twice compact_left_tombstone between_renames"
ALL="$ALL delta_delete_reuse delta_rollback_reuse delta_shard_rollback_reuse extend_rollback_reuse"
ALL="$ALL crash_uncommitted_extend crash_uncommitted_delta"
EXTRA="torn damaged replay_batch fault_fsync fault_replay fault_count"
EXTRA="$EXTRA vacuum_tentative_tail unreadable_journal reindex_same_tids saved_tombstone_plan"
EXTRA="$EXTRA publish_order publish_retired publish_unrelated"
CASES=${CASES:-$ALL}
DAEMON_ENV=          # VAR=value words for the next start_daemon (test-hook faults)

[ -x "$SERVER" ] || { echo "no server binary: $SERVER"; exit 2; }
BIN=$("$PG_CONFIG" --bindir) || exit 2
R=$(mktemp -d "${TMPDIR:-/tmp}/cuvs-er.XXXXXX") || exit 2
mkdir "$R/idx" "$R/own"
export PGHOST=$R PGPORT=5432 PGDATABASE=postgres PGUSER=runner
DP=
HP=
VP=

stop_daemon() {     # stop_daemon <TERM|KILL>
    [ -n "$DP" ] || return 0
    kill -"$1" "$DP" 2>/dev/null
    for _ in $(seq 300); do
        kill -0 "$DP" 2>/dev/null || break
        case "$(ps -o stat= -p "$DP" 2>/dev/null)" in ''|Z*) break ;; esac
        sleep 0.1
    done
    kill -9 "$DP" 2>/dev/null
    wait "$DP" 2>/dev/null
    DP=
}

start_daemon() {    # start_daemon [the index directory as the daemon is given it]
    rm -f "$R/s"
    env $DAEMON_ENV "$SERVER" --socket "$R/s" --index-dir "${1:-$R/idx}" >> "$R/daemon.log" 2>&1 &
    DP=$!
    for _ in $(seq 300); do
        [ -S "$R/s" ] && return 0
        sleep 0.1
    done
    echo "the daemon did not start"
    tail -5 "$R/daemon.log"
    exit 2
}

cleanup() {
    local rc=$?

    "$BIN/pg_ctl" -D "$R/p" -m immediate stop > /dev/null 2>&1
    stop_daemon KILL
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
client_min_messages = error
unix_socket_directories = '$R'
listen_addresses = ''
autovacuum = off
wal_writer_delay = 10000
CONF
start_daemon
"$BIN/pg_ctl" -D "$R/p" -l "$R/pg.log" -w start > /dev/null || { echo "PostgreSQL did not start"; exit 2; }

: > "$R/case.err"
q() { "$BIN/psql" -qAtX -v ON_ERROR_STOP=1 "$@" 2>> "$R/case.err"; }

q -c "CREATE EXTENSION vector" -c "CREATE EXTENSION pg_cuvs" -c "
CREATE FUNCTION public.er_pause(i int) RETURNS int LANGUAGE plpgsql IMMUTABLE AS \$f\$
BEGIN
  IF current_setting('application_name') = 'er_vacuum' THEN
    PERFORM pg_catalog.pg_advisory_lock_shared(4142);
    PERFORM pg_catalog.pg_advisory_unlock_shared(4142);
  END IF;
  RETURN i;
END \$f\$" || { echo "setup failed"; cat "$R/case.err"; exit 2; }
DB=$(q -c "SELECT oid FROM pg_database WHERE datname = current_database()")

# --- helpers: T is the table of the running case, WHY says why its result is not usable

make_table() {      # make_table [index options]; ROWS rows (400)
    q -c "CREATE TABLE $T (id int, v vector(4)) WITH (autovacuum_enabled = false)" \
      -c "INSERT INTO $T SELECT g, ('['||g||',1,0,0]')::vector FROM generate_series(1,${ROWS:-400}) g" \
      -c "CREATE INDEX ${T}_i ON $T USING cagra (v vector_l2_ops) ${1:-}"
}
slot_of()  { q -c "SELECT ctid FROM $T WHERE id = $1"; }
delete()   { q -c "DELETE FROM $T WHERE id = $1"; }
vacuum()   { q -c "VACUUM (INDEX_CLEANUP ON, TRUNCATE OFF) $T"; }
vacuum_without_daemon() { q -c "SET cuvs.socket_path = ''" -c "VACUUM (INDEX_CLEANUP ON, TRUNCATE OFF) $T"; }
compact()  { q -c "SELECT pg_cuvs_compact('${T}_i'::regclass)" > /dev/null; }
stat_of()  { q -c "SELECT $1 FROM pg_stat_gpu_search WHERE index_oid = '${T}_i'::regclass"; }
index_top() {
    q -c "SET enable_seqscan = off" -c "SET enable_bitmapscan = off" \
      -c "SELECT id FROM $T ORDER BY v <-> '[$1,1,0,0]'::vector LIMIT 1"
}
heap_top() {
    q -c "SET enable_indexscan = off" \
      -c "SELECT id FROM $T ORDER BY v <-> '[$1,1,0,0]'::vector LIMIT 1"
}
need() {            # need <what> <test ...>
    local what=$1

    shift
    "$@" || WHY="$WHY [$what]"
}
reuse() {           # reuse <ctid> <first id> <x>: insert until a row sits in that slot
    local n c

    NEW=
    for n in 0 1 2 3 4; do
        c=$(q -c "INSERT INTO $T (id, v) VALUES ($(($2 + n)), '[$(($3 + 100 * n)),1,0,0]') RETURNING ctid")
        if [ "$c" = "$1" ]; then
            NEW=$(($2 + n))
            NEW_X=$(($3 + 100 * n))
            return 0
        fi
    done
    WHY="$WHY [the slot was not reused]"
    return 1
}
expect() {          # expect <x>: the index scan answers as the heap does
    local got want plan

    plan=$(q -c "SET enable_seqscan = off" -c "SET enable_bitmapscan = off" \
             -c "EXPLAIN SELECT id FROM $T ORDER BY v <-> '[$1,1,0,0]'::vector LIMIT 1")
    case "$plan" in
        *"Index Scan using ${T}_i"*) ;;
        *) SEEN="$SEEN x=$1:no_index_plan"; WRONG=1; return ;;
    esac
    got=$(index_top "$1")
    want=$(heap_top "$1")
    SEEN="$SEEN x=$1:got=$got,want=$want"
    [ "$got" = "$want" ] || WRONG=1
}

# --- helpers for #259: dead .delta and rolled-back EXTEND items must not follow a
# reused heap slot. psql runs one session per q call, so planner SET statements are
# repeated where they matter; the VRAM budget itself is daemon-wide.

make_259_table() {  # make_259_table [shard_count]: the issue's 200-row table
    q -c "CREATE TABLE $T (id int, v vector(4)) WITH (autovacuum_enabled = false)" \
      -c "INSERT INTO $T SELECT g, ('['||g||',1,0,0]')::vector FROM generate_series(1,200) g" \
      -c "SET cuvs.search_mode = brute_force" \
      -c "SET cuvs.shard_count = ${1:-1}" \
      -c "CREATE INDEX ${T}_i ON $T USING cagra (v vector_l2_ops)" \
      -c "RESET cuvs.search_mode" \
      -c "RESET cuvs.shard_count"
}

force_delta() {     # force_delta: make the next non-sharded EXTEND fall back to .delta
    local vb

    vb=$(stat_of vram_bytes)
    [ -n "$vb" ] || return 1
    q -c "SELECT pg_cuvs_set_vram_budget($vb)" > /dev/null
}

allow_extend() {    # allow_extend: undo force_delta
    q -c "SELECT pg_cuvs_set_vram_budget(0)" > /dev/null
}

ids_at() {          # ids_at <x>: the four nearest ids by the index scan
    q -c "SET enable_seqscan = off" -c "SET enable_bitmapscan = off" \
      -c "SELECT string_agg(id::text, ',' ORDER BY d) FROM (SELECT id, v <-> '[$1,1,0,0]'::vector AS d FROM $T ORDER BY v <-> '[$1,1,0,0]'::vector LIMIT 4) s"
}
heap_ids_at() {     # heap_ids_at <x>: the same four ids by the exact heap scan
    q -c "SET enable_indexscan = off" \
      -c "SELECT string_agg(id::text, ',' ORDER BY d) FROM (SELECT id, v <-> '[$1,1,0,0]'::vector AS d FROM $T ORDER BY v <-> '[$1,1,0,0]'::vector LIMIT 4) s"
}
expect4() {         # expect4 <x>: the index scan's four nearest rows are the heap's
    local got want plan

    plan=$(q -c "SET enable_seqscan = off" -c "SET enable_bitmapscan = off" \
             -c "EXPLAIN SELECT id FROM $T ORDER BY v <-> '[$1,1,0,0]'::vector LIMIT 4")
    case "$plan" in
        *"Index Scan using ${T}_i"*) ;;
        *) SEEN="$SEEN x=$1:no_index_plan"; WRONG=1; return ;;
    esac
    got=$(ids_at "$1")
    want=$(heap_ids_at "$1")
    SEEN="$SEEN x=$1:got=$got,want=$want"
    [ "$got" = "$want" ] || WRONG=1
}

crash_pg_restart() {  # crash_pg_restart: kill the postmaster tree, then restart it
    local pm children

    pm=$(head -1 "$R/p/postmaster.pid")
    children=$(ps -o pid= --ppid "$pm" 2>/dev/null | tr '\n' ' ')
    kill -9 $pm $children 2>/dev/null
    sleep 0.2
    "$BIN/pg_ctl" -D "$R/p" -l "$R/pg.log" -w start > /dev/null || {
        WHY="$WHY [PostgreSQL did not restart]"
        return 1
    }
}

start_uncommitted_insert() {  # start_uncommitted_insert <id> <x>: leave one INSERT open
    rm -f "$R/inserted" "$R/uncommitted.out" "$R/uncommitted.err"
    "$BIN/psql" -qAtX -v ON_ERROR_STOP=1 \
        -c "BEGIN" \
        -c "INSERT INTO $T VALUES ($1,'[$2,1,0,0]') RETURNING ctid" \
        -c "\! touch '$R/inserted'" \
        -c "SELECT pg_sleep(30)" > "$R/uncommitted.out" 2> "$R/uncommitted.err" &
    UPID=$!
    for _ in $(seq 100); do
        [ -f "$R/inserted" ] && return 0
        sleep 0.05
    done
    WHY="$WHY [the uncommitted INSERT did not run]"
    return 1
}

# A crash before commit must not make the index entry more durable than the heap
# row. When the heap insert's WAL is flushed before the external index write,
# crash recovery leaves a dead tuple for VACUUM and the slot cannot be reused
# underneath that entry.
crash_uncommitted_reuse() {     # crash_uncommitted_reuse extend|delta
    local oldslot newslot

    make_259_table
    q -c "INSERT INTO $T VALUES (901,'[400,1,0,0]'),(902,'[500,1,0,0]'),(903,'[590,1,0,0]')"
    if [ "$1" = delta ]; then
        force_delta
    else
        need "the rows were not extended" [ "$(stat_of 'extend_count > 0')" = t ]
    fi
    start_uncommitted_insert 905 401 || { allow_extend; return; }
    oldslot=$(head -1 "$R/uncommitted.out")
    crash_pg_restart || { allow_extend; return; }
    wait "$UPID" 2>/dev/null
    if [ "$1" = delta ]; then
        need "the INSERT did not use .delta" [ -s "$(file_of delta)" ]
    fi
    newslot=$(q -c "INSERT INTO $T VALUES (906,'[2000,1,0,0]') RETURNING ctid")
    [ "$1" = delta ] && allow_extend
    SEEN="$SEEN oldslot=$oldslot newslot=$newslot"
    [ "$newslot" != "$oldslot" ] || WRONG=1
    expect4 401
    expect 2000
}

case_crash_uncommitted_extend() { crash_uncommitted_reuse extend; }
case_crash_uncommitted_delta()  { crash_uncommitted_reuse delta; }

# --- cases

stopped() {         # stopped <TERM|KILL>
    make_table
    q -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]'),(902,'[2500,1,0,0]'),(903,'[2600,1,0,0]')"
    need "the rows were not extended" [ "$(stat_of 'extend_count > 0')" = t ]
    need "the row was not found before the stop" [ "$(index_top 2600)" = 903 ]
    stop_daemon "$1"
    start_daemon
    expect 2400
    expect 2500
    expect 2600
}
case_sigkill() { stopped KILL; }
case_sigterm() { stopped TERM; }

case_race() {
    local s waited=

    q -c "CREATE TABLE $T (id int, v vector(4), pad text) WITH (autovacuum_enabled = false)" \
      -c "INSERT INTO $T SELECT g, ('['||g||',1,0,0]')::vector, repeat('x',100) FROM generate_series(1,200) g" \
      -c "CREATE INDEX ${T}_brin ON $T USING brin ((public.er_pause(id))) WITH (pages_per_range = 1)" \
      -c "INSERT INTO $T SELECT g, ('['||g||',1,0,0]')::vector, repeat('x',100) FROM generate_series(201,400) g" \
      -c "CREATE INDEX ${T}_i ON $T USING cagra (v vector_l2_ops)"
    s=$(slot_of 400)
    delete 400
    # the holder is terminated below, so its error is not the case's
    PGAPPNAME=er_hold "$BIN/psql" -qAtX -c "SELECT pg_advisory_lock(4142)" -c "SELECT pg_sleep(90)" > "$R/hold.log" 2>&1 &
    HP=$!
    for _ in $(seq 100); do
        [ "$(q -c "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND granted")" = 1 ] && break
        sleep 0.1
    done
    PGAPPNAME=er_vacuum q -c "VACUUM (INDEX_CLEANUP ON, TRUNCATE OFF) $T" &
    VP=$!
    for _ in $(seq 150); do
        if [ "$(q -c "SELECT count(*) FROM pg_stat_activity WHERE application_name = 'er_vacuum' AND wait_event = 'advisory'")" = 1 ]; then
            waited=1
            break
        fi
        sleep 0.2
    done
    need "VACUUM did not pause in its cleanup" [ -n "$waited" ]
    reuse "$s" 901 2400
    q -c "SELECT pg_terminate_backend(pid) FROM pg_stat_activity WHERE application_name = 'er_hold'" > /dev/null
    wait "$VP"
    wait "$HP" 2>/dev/null
    [ -n "$NEW" ] && expect "$NEW_X"
}

left_then_vacuum() {    # left_then_vacuum [the daemon's directory]
    local s

    if [ -n "${1:-}" ]; then
        stop_daemon TERM
        start_daemon "$1"
    fi
    make_table
    s=$(slot_of 400)
    delete 400
    vacuum_without_daemon
    if reuse "$s" 901 2400; then
        delete 1
        vacuum
        expect "$NEW_X"
    fi
    if [ -n "${1:-}" ]; then
        stop_daemon TERM
        start_daemon
    fi
}
case_retry() { left_then_vacuum; }
case_slash() { left_then_vacuum "$R/idx/"; }

case_after() {
    local s

    make_table
    s=$(slot_of 400)
    delete 400
    vacuum
    reuse "$s" 901 2400 && expect "$NEW_X"
}

died_in_reused_slot() {     # died_in_reused_slot <how the second VACUUM runs>
    local s x

    make_table
    s=$(slot_of 400)
    delete 400
    vacuum_without_daemon
    reuse "$s" 901 2400 || return
    x=$NEW_X
    delete "$NEW"
    "$1"
    [ "$1" = vacuum ] || compact
    reuse "$s" 951 7000 && expect "$x"
}
case_again()           { died_in_reused_slot vacuum; }
case_again_no_daemon() { died_in_reused_slot vacuum_without_daemon; }

case_died_unsaved() {
    local s

    make_table
    q -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]')"
    need "the row was not found before it died" [ "$(index_top 2400)" = 901 ]
    s=$(slot_of 901)
    delete 901
    vacuum
    reuse "$s" 951 7000 && expect 2400
}

case_failed_save() {
    local s ix block

    make_table
    q -c "INSERT INTO $T SELECT g, ('['||(g*10)||',1,0,0]')::vector FROM generate_series(901,905) g"
    need "the rows were not extended" [ "$(stat_of 'extend_count > 0')" = t ]
    ix=$(q -c "SELECT '${T}_i'::regclass::oid")
    block=$R/idx/${DB}_$ix.cagra.tmp
    s=$(slot_of 400)
    delete 400
    mkdir "$block"          # the save of the compaction cannot write its file
    vacuum
    need "the compaction did not fail" [ -f "$R/idx/${DB}_$ix.tombstone" ]
    stop_daemon KILL
    rmdir "$block"
    start_daemon
    index_top 300 > /dev/null
    if reuse "$s" 951 2400; then
        compact
        expect "$NEW_X"
        expect 9050         # a row that was committed before the stop
    fi
}

case_own_dir() {
    local s

    make_table "WITH (index_dir = '$R/own')"
    delete 1
    vacuum
    need "the first compaction did not run" [ "$(stat_of compact_count)" = 1 ]
    s=$(slot_of 400)
    delete 400
    vacuum
    reuse "$s" 901 2400 && expect "$NEW_X"
}

# A dead .delta record is not in .tids. VACUUM must still account for it before
# PostgreSQL hands its heap slot to another row.
case_delta_delete_reuse() {
    local s

    make_259_table
    force_delta
    q -c "INSERT INTO $T VALUES (901,'[400,1,0,0]'),(902,'[500,1,0,0]'),(903,'[590,1,0,0]')"
    allow_extend
    need "the INSERTs did not use .delta" [ -s "$(file_of delta)" ]
    s=$(slot_of 901)
    delete 901
    vacuum
    if reuse "$s" 951 2000; then
        expect4 400
        expect "$NEW_X"
    fi
}

# A rolled-back INSERT writes its .delta record before the rollback. After VACUUM
# frees the heap tuple, that record must not describe the next row in the slot.
case_delta_rollback_reuse() {
    local s

    make_259_table
    force_delta
    q -c "INSERT INTO $T VALUES (901,'[400,1,0,0]'),(902,'[500,1,0,0]'),(903,'[590,1,0,0]')"
    s=$(q -c "BEGIN" -c "INSERT INTO $T VALUES (905,'[401,1,0,0]') RETURNING ctid" -c "ROLLBACK" | head -1)
    allow_extend
    need "the INSERTs did not use .delta" [ -s "$(file_of delta)" ]
    vacuum
    force_delta
    if reuse "$s" 951 2000; then
        allow_extend
        expect4 401
        expect "$NEW_X"
    else
        allow_extend
    fi
}

# A sharded index uses .delta for ordinary INSERTs, so this case needs no VRAM
# restriction. It is the same rolled-back record in the path sharded indexes take.
case_delta_shard_rollback_reuse() {
    local s

    make_259_table 2
    q -c "INSERT INTO $T VALUES (901,'[400,1,0,0]'),(902,'[500,1,0,0]'),(903,'[590,1,0,0]')"
    s=$(q -c "BEGIN" -c "INSERT INTO $T VALUES (905,'[401,1,0,0]') RETURNING ctid" -c "ROLLBACK" | head -1)
    need "the sharded INSERTs did not use .delta" [ -s "$(file_of delta)" ]
    vacuum
    if reuse "$s" 951 2000; then
        expect4 401
        expect "$NEW_X"
    fi
}

# The journal added for EXTEND makes this form visible to VACUUM. Keep it here as
# the fixed counterpart of the .delta cases above.
case_extend_rollback_reuse() {
    local s

    make_259_table
    q -c "INSERT INTO $T VALUES (901,'[400,1,0,0]'),(902,'[500,1,0,0]'),(903,'[590,1,0,0]')"
    need "the rows were not extended" [ "$(stat_of 'extend_count > 0')" = t ]
    s=$(q -c "BEGIN" -c "INSERT INTO $T VALUES (905,'[401,1,0,0]') RETURNING ctid" -c "ROLLBACK" | head -1)
    vacuum
    if reuse "$s" 951 2000; then
        expect4 401
        expect "$NEW_X"
    fi
}

journal_of() { echo "$R/idx/${DB}_$(q -c "SELECT '${T}_i'::regclass::oid").xlog"; }
stale_of()   { echo "$R/idx/${DB}_$(q -c "SELECT '${T}_i'::regclass::oid").stale"; }
# The nearest rows are compared by their distances (3 decimals), not their ids: two rows at the same
# distance may be cut either way by the LIMIT. A row that should not be there moves a distance.
nearest() {         # nearest <x> <n> <SET ...>: the distances of the n nearest rows, nearest first
    q -c "$3" -c "SET enable_bitmapscan = off" \
      -c "SELECT string_agg(round(d::numeric, 3)::text, ',' ORDER BY d) FROM (SELECT v <-> '[$1,1,0,0]'::vector d FROM $T ORDER BY v <-> '[$1,1,0,0]'::vector LIMIT $2) s"
}
expect2() {         # expect2 <x>: the two nearest rows by the index scan are the heap's (no copy twice)
    local got want

    got=$(nearest "$1" 2 "SET enable_seqscan = off")
    want=$(nearest "$1" 2 "SET enable_indexscan = off")
    SEEN="$SEEN x=$1:got=$got,want=$want"
    [ "$got" = "$want" ] || WRONG=1
}
three_rows_then_kill() {
    make_table
    q -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]'),(902,'[2500,1,0,0]'),(903,'[2600,1,0,0]')"
    need "the rows were not extended" [ "$(stat_of 'extend_count > 0')" = t ]
    J=$(journal_of)
    need "no extend journal" [ -s "$J" ]
    stop_daemon KILL
}

case_torn() {
    three_rows_then_kill
    printf 'torn-record' >> "$J"        # shorter than a record: a write the crash cut
    start_daemon
    expect 2400
    expect 2500
    expect 2600
}

case_damaged() {
    local st

    three_rows_then_kill
    st=$(stale_of)
    # flip a byte in the vector of the first record (header 48 bytes, then item, tid, durable)
    python3 -c "import sys; f=open(sys.argv[1],'r+b'); f.seek(48+24); b=f.read(1); f.seek(48+24); f.write(bytes([b[0]^1]))" "$J"
    start_daemon
    index_top 300 > /dev/null
    if [ -e "$st" ]; then SEEN="$SEEN stale=yes"; else SEEN="$SEEN stale=no"; WRONG=1; fi
}

case_replay_batch() {
    local base n x

    three_rows_then_kill
    start_daemon
    expect 2600
    base=10000
    for n in 200 256 400; do
        q -c "INSERT INTO $T SELECT $base + g, ('['||($base + g)||',1,0,0]')::vector FROM generate_series(1,$n) g"
        for x in 1 $((n / 4)) $((n / 2)) $((n - 1)) $n; do
            expect $((base + x))
        done
        base=$((base + 1000))
    done
}

xlog_fault_falls_back() {    # xlog_fault_falls_back <daemon env assignment> <operation>
    local extended

    make_table
    stop_daemon TERM
    DAEMON_ENV=$1
    start_daemon
    DAEMON_ENV=
    index_top 300 > /dev/null
    q -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]')"
    need "the injected error was not observed" grep -Fq "extend journal $2 failed" "$R/daemon.log"
    expect_synced_rows "$(journal_of)" 0
    expect2 2400
    q -c "INSERT INTO $T VALUES (902,'[2500,1,0,0]')"     # refused until a save: .delta only
    extended=$(stat_of extend_count)
    SEEN="$SEEN extended=$extended,want=1"
    [ "$extended" = 1 ] && [ -s "$(file_of delta)" ] || WRONG=1
    expect2 2500
    stop_daemon KILL
    start_daemon
    expect2 2400
    expect2 2500
}
case_fault_fsync() { xlog_fault_falls_back CUVS_FAULT_XLOG_FSYNC=1 fdatasync; }
case_fault_count() { xlog_fault_falls_back CUVS_FAULT_XLOG_COUNT_WRITE=1 "durable count write"; }

case_fault_replay() {
    local st

    three_rows_then_kill
    st=$(stale_of)
    DAEMON_ENV=CUVS_FAULT_XLOG_REPLAY=1
    start_daemon
    DAEMON_ENV=
    for _ in 1 2 3 4; do
        [ -e "$st" ] && break
        index_top 300 > /dev/null
    done
    # until the third failed replay a search finds the index not loaded and errors; that is expected here
    grep -v -E "cagra index not loaded on GPU daemon|REINDEX the index to reload it on the daemon" "$R/case.err" > "$R/case.err.kept"
    mv "$R/case.err.kept" "$R/case.err"
    need "the server has no test hooks" grep -q "replaying 3 extend journal rows failed" "$R/daemon.log"
    if [ -e "$st" ]; then SEEN="$SEEN stale=yes"; else SEEN="$SEEN stale=no"; WRONG=1; fi
    stop_daemon TERM
    start_daemon
}

wait_for_file() {
    for _ in $(seq 150); do
        [ ! -f "$1" ] || return 0
        sleep 0.1
    done
    return 1
}

expect_synced_rows() {    # expect_synced_rows <journal> <count>
    local got

    got=$(python3 -c '
import struct, sys, zlib
with open(sys.argv[1], "rb") as f:
    f.seek(40)
    count = f.read(8)
rows, crc = struct.unpack("<II", count)
print(rows if crc == zlib.crc32(count[:4]) else "bad_crc")
' "$1") || got=unreadable
    SEEN="$SEEN $(basename "$1"):synced=$got,want=$2"
    [ "$got" = "$2" ] || WRONG=1
}

start_publish_case() {   # start_publish_case <test hook>
    stop_daemon TERM
    DAEMON_ENV="$1=$R/$T.gate"
    start_daemon
    DAEMON_ENV=
    make_table
}

case_publish_order() {
    local a j ack

    start_publish_case CUVS_TEST_XLOG_BEFORE_SYNC
    j=$(journal_of)
    q -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]')" &
    a=$!
    need "the first EXTEND did not reach the sync gate" wait_for_file "$R/$T.gate"
    if [ -z "$WHY" ]; then
        expect_synced_rows "$j" 0
        need "the second INSERT failed" q -c "INSERT INTO $T VALUES (902,'[2500,1,0,0]')"
        expect_synced_rows "$j" 2
        ack=$(q -c "SELECT count(*) FROM $T WHERE id = 901")
        SEEN="$SEEN first_visible_before_own_sync=$ack"
        [ "$ack" = 0 ] || WRONG=1
    fi
    touch "$R/$T.gate.go"
    need "the first INSERT failed" wait "$a"
    [ -z "$WHY" ] || return
    expect_synced_rows "$j" 2
    [ ! -s "$(file_of delta)" ] || WRONG=1
    stop_daemon KILL
    start_daemon
    expect2 2400
    expect2 2500
}

case_publish_retired() {
    local a j old

    start_publish_case CUVS_TEST_XLOG_BEFORE_SYNC
    delete 30
    vacuum_without_daemon
    need "VACUUM wrote no tombstone" [ -s "$(file_of tombstone)" ]
    [ -z "$WHY" ] || return
    j=$(journal_of)
    old="$R/$T.retired"
    q -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]')" &
    a=$!
    need "the first EXTEND did not reach the sync gate" wait_for_file "$R/$T.gate"
    if [ -z "$WHY" ]; then
        need "cannot retain the old journal inode for inspection" ln "$j" "$old"
        need "compaction failed" compact
        need "compaction did not retire the old journal" [ ! -e "$j" ]
        need "INSERT in the new generation failed" q -c "INSERT INTO $T VALUES (902,'[2500,1,0,0]')"
        need "no new journal inode" [ -s "$j" ]
        if [ "$j" -ef "$old" ]; then
            WHY="$WHY [compaction reused the journal inode]"
        fi
    fi
    touch "$R/$T.gate.go"
    need "INSERT from the old generation failed" wait "$a"
    [ -z "$WHY" ] || return
    expect_synced_rows "$old" 0
    expect_synced_rows "$j" 1
    [ ! -s "$(file_of delta)" ] || WRONG=1
    stop_daemon KILL
    start_daemon
    expect2 2400
    expect2 2500
}

case_publish_unrelated() {
    local a b before after got plan ready
    local other="${T}_other" out="$R/$T.search"

    start_publish_case CUVS_TEST_XLOG_BEFORE_PUBLISH
    T="$other" make_table
    plan=$(q -c "SET enable_seqscan = off" -c "SET enable_bitmapscan = off" \
             -c "EXPLAIN SELECT id FROM $other ORDER BY v <-> '[300,1,0,0]'::vector LIMIT 1")
    need "no unrelated index scan plan" [ "${plan#*"Index Scan using ${other}_i"}" != "$plan" ]
    before=$(T="$other" stat_of search_count)
    need "no unrelated index search counter" test -n "$before"
    [ -z "$WHY" ] || return
    q -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]')" &
    a=$!
    need "the first EXTEND did not reach the publish gate" wait_for_file "$R/$T.gate"
    if [ -z "$WHY" ]; then
        (
            T="$other" index_top 300 > "$out" &&
                touch "$out.done"
        ) &
        b=$!
        ready=no
        if wait_for_file "$out.done"; then
            ready=yes
        else
            WRONG=1
        fi
        SEEN="$SEEN unrelated_search_finished_while_publishing=$ready"
        expect_synced_rows "$(journal_of)" 0
    fi
    touch "$R/$T.gate.go"
    need "INSERT failed" wait "$a"
    [ -z "$WHY" ] || return
    need "unrelated search failed" wait "$b"
    got=$(cat "$out")
    after=$(T="$other" stat_of search_count)
    SEEN="$SEEN unrelated_id=$got,want=300 unrelated_search_count=$before:$after"
    [ "$got" = 300 ] && [ "$after" = "$((before + 1))" ] || WRONG=1
    expect_synced_rows "$(journal_of)" 1
    expect2 2400
}

# The crash windows below are emulated by putting files back as they were at that moment.
file_of()  { echo "$R/idx/${DB}_$(q -c "SELECT '${T}_i'::regclass::oid").$1"; }
expect9() {         # expect9 <x> [any]: the nine nearest rows by the index scan are the heap's (nearest);
                    # with "any" the plan may be on the CPU (a stale index)
    local got want plan

    if [ "${2:-}" != any ]; then
        plan=$(q -c "SET enable_seqscan = off" -c "SET enable_bitmapscan = off" \
                 -c "EXPLAIN SELECT id FROM $T ORDER BY v <-> '[$1,1,0,0]'::vector LIMIT 9")
        case "$plan" in
            *"Index Scan using ${T}_i"*) ;;
            *) SEEN="$SEEN x=$1:no_index_plan"; WRONG=1; return ;;
        esac
    fi
    got=$(nearest "$1" 9 "SET enable_seqscan = off")
    want=$(nearest "$1" 9 "SET enable_indexscan = off")
    [ "$got" = "$want" ] || { SEEN="$SEEN x=$1:got=$got,want=$want"; WRONG=1; return; }
    SEEN="$SEEN x=$1:same"
}
refused_stale() {   # the daemon refused the files: the index is marked stale
    index_top 300 > /dev/null
    # a search that came before the marker finds the index not loaded and errors; that is expected
    grep -v -E "cagra index not loaded on GPU daemon|REINDEX the index to reload it on the daemon" "$R/case.err" > "$R/case.err.kept"
    mv "$R/case.err.kept" "$R/case.err"
    if [ -e "$(stale_of)" ]; then SEEN="$SEEN stale=yes"; else SEEN="$SEEN stale=no"; WRONG=1; fi
}

case_reindex_old_cagra() {
    local cagra x

    ROWS=2000 make_table
    q -c "UPDATE $T SET id = id WHERE id % 2 = 0"      # the REINDEX reads the heap in another order
    cagra=$(file_of cagra)
    cp "$cagra" "$R/old.cagra"
    q -c "REINDEX INDEX ${T}_i"
    need "the build wrote no .pair" [ -f "$(file_of pair)" ]
    stop_daemon KILL
    cp "$R/old.cagra" "$cagra"
    rm -f "$R/old.cagra"
    start_daemon
    refused_stale
    for x in 100 700 1300 1900; do expect9 "$x" any; done
}

case_failed_save_twice() {
    local block x

    ROWS=2000 make_table
    q -c "INSERT INTO $T VALUES (100001,'[5001,1,0,0]')"
    need "the row was not journaled" [ -s "$(journal_of)" ]
    q -c "DELETE FROM $T WHERE id % 20 = 0"
    block="$(file_of cagra).tmp"
    mkdir "$block"          # no save of a compaction can write its file
    vacuum
    for _ in 1 2; do
        if "$BIN/psql" -qAtX -v ON_ERROR_STOP=1 \
            -c "SELECT pg_cuvs_compact('${T}_i'::regclass)" > "$R/$T.compact" 2>&1; then
            WRONG=1
        fi
        need "unexpected compaction failure" grep -Fq "pg_cuvs_compact: daemon returned status 6" "$R/$T.compact"
    done
    rmdir "$block"
    if "$BIN/psql" -qAtX -v ON_ERROR_STOP=1 \
        -c "INSERT INTO $T VALUES (100002,'[5002,1,0,0]')" > "$R/$T.insert" 2>&1; then
        WRONG=1
    else
        need "unexpected INSERT failure" grep -Fq "CAGRA compaction is pending" "$R/$T.insert"
    fi
    stop_daemon KILL
    start_daemon
    for x in 20 400 1000 1600; do expect9 "$x"; done
    expect9 5001
    compact
    q -c "INSERT INTO $T VALUES (100002,'[5002,1,0,0]')"
    expect9 5002
}

case_compact_left_tombstone() {
    local s tomb

    make_table
    s=$(q -c "BEGIN" -c "INSERT INTO $T VALUES (901, '[2400,1,0,0]') RETURNING ctid" -c "ROLLBACK" | head -1)
    need "the row was not extended" [ "$(stat_of 'extend_count > 0')" = t ]
    vacuum_without_daemon
    tomb=$(file_of tombstone)
    need "VACUUM wrote no tombstone" cp "$tomb" "$R/tomb.copy"
    compact
    need "the compaction left its tombstone" [ ! -e "$tomb" ]
    need "the compaction left its absorbed mark" [ ! -e "$(file_of absorbed)" ]
    stop_daemon KILL
    # the files as they were between the save and the unlinks: the tombstone, and the .absorbed
    # naming the .tids the save wrote (magic 'ABSB', version 1, the body_crc32 at offset 24 of the
    # .tids header, crc32 of those 12 bytes)
    python3 -I -c "import struct, sys, zlib; t=open(sys.argv[1],'rb').read(28); b=struct.pack('<II', 0x42534241, 1)+t[24:28]; open(sys.argv[2],'wb').write(b+struct.pack('<I', zlib.crc32(b)))" \
        "$(file_of tids)" "$(file_of absorbed)"
    cp "$R/tomb.copy" "$tomb"
    rm -f "$R/tomb.copy"
    start_daemon
    if reuse "$s" 951 7000; then
        compact
        expect "$NEW_X"
    fi
}

case_between_renames() {
    local cagra j x

    make_table
    q -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]'),(902,'[2500,1,0,0]'),(903,'[2600,1,0,0]')"
    need "the rows were not extended" [ "$(stat_of 'extend_count > 0')" = t ]
    cagra=$(file_of cagra)
    j=$(journal_of)
    need "no extend journal" [ -s "$j" ]
    cp "$cagra" "$R/old.cagra"
    cp "$j" "$R/old.xlog" 2>/dev/null
    stop_daemon TERM        # saves: the new .tids and .cagra, the journal goes
    need "the stop did not save" [ ! -e "$j" ]
    cp "$R/old.cagra" "$cagra"
    cp "$R/old.xlog" "$j" 2>/dev/null
    rm -f "$R/old.cagra" "$R/old.xlog"
    start_daemon
    refused_stale
    for x in 2400 2500 2600; do expect9 "$x" any; done
}

case_unreadable_journal() {
    local j s got want err

    make_table
    q -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]')"
    s=$(slot_of 901)
    delete 901
    j=$(journal_of)
    need "the row was not journaled" [ -s "$j" ]
    stop_daemon KILL
    chmod 000 "$j"
    err="$R/$T.vacuum.err"
    if "$BIN/psql" -qAtX -v ON_ERROR_STOP=1 \
        -c "VACUUM (INDEX_CLEANUP ON, TRUNCATE OFF) $T" >"$err" 2>&1; then
        SEEN="$SEEN vacuum_with_unreadable_journal=succeeded"
        WRONG=1
        chmod 644 "$j"
        start_daemon
        if reuse "$s" 951 7000; then
            got=$(index_top 2400)
            want=$(heap_top 2400)
            SEEN="$SEEN reused_slot=$s index=$got heap=$want"
        fi
    else
        need "unexpected VACUUM failure" grep -Fq "cannot read the extend journal for VACUUM" "$err"
        SEEN="$SEEN vacuum_with_unreadable_journal=refused"
        chmod 644 "$j"
        start_daemon
        index_top 300 > /dev/null
        vacuum
        if reuse "$s" 951 7000; then
            expect 2400
            expect "$NEW_X"
        fi
    fi
}

case_vacuum_tentative_tail() {
    local j error_log

    make_table
    q -c "BEGIN" -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]')" -c "ROLLBACK"
    need "the row was not extended" [ "$(stat_of 'extend_count > 0')" = t ]
    j=$(journal_of)
    need "no extend journal" [ -s "$j" ]
    [ -z "$WHY" ] || return
    stop_daemon KILL
    # The record's bytes are intact, but this snapshot excludes the completed
    # sync count, as when VACUUM sees a write before it becomes durable.
    need "could not clear the journal's sync count" python3 -c '
import struct, sys, zlib
def mark(count):
    prefix = struct.pack("<I", count)
    return prefix + struct.pack("<I", zlib.crc32(prefix))
with open(sys.argv[1], "r+b") as journal:
    journal.seek(40)
    if journal.read(8) != mark(1):
        sys.exit("no proof that the first EXTEND became durable")
    journal.seek(40)
    journal.write(mark(0))
' "$j"
    error_log="$R/$T.vacuum.err"
    if "$BIN/psql" -qAtX -v ON_ERROR_STOP=1 -c "SET cuvs.socket_path = ''" \
         -c "VACUUM (INDEX_CLEANUP ON, TRUNCATE OFF) $T" 2> "$error_log"; then
        SEEN="$SEEN vacuum_released_unconfirmed_slot"
        WRONG=1
    else
        need "VACUUM failed for another reason" grep -q "^ERROR:  pg_cuvs: cannot vacuum an unconfirmed extend journal position$" "$error_log"
        SEEN="$SEEN vacuum_refused_unconfirmed_slot"
    fi
    start_daemon
}

case_reindex_same_tids() {
    local j graph tids old_inode

    make_table
    q -c "BEGIN" -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]')" -c "ROLLBACK"
    need "the row was not extended" [ "$(stat_of 'extend_count > 0')" = t ]
    j=$(journal_of)
    graph=$(file_of cagra)
    tids=$(file_of tids)
    old_inode=$(stat -c %i "$graph")
    need "no journal to preserve" cp "$j" "$R/journal-before-reindex"
    need "no TIDs to compare" cp "$tids" "$R/tids-before-reindex"
    [ -z "$WHY" ] || return
    q -c "REINDEX INDEX ${T}_i"
    need "the rebuild changed the TIDs" cmp -s "$tids" "$R/tids-before-reindex"
    need "the rebuild did not replace the graph" [ "$(stat -c %i "$graph")" != "$old_inode" ]
    need "the rebuild did not retire the journal" [ ! -e "$j" ]
    stop_daemon KILL
    need "could not restore the previous journal" mv "$R/journal-before-reindex" "$j"
    start_daemon
    refused_stale
    expect9 300 any
}

case_saved_tombstone_plan() {
    local runner cached_error

    make_table
    q -c "INSERT INTO $T VALUES (901,'[2400,1,0,0]')"
    need "the row was not extended" [ "$(stat_of 'extend_count > 0')" = t ]
    delete 30
    vacuum_without_daemon
    need "VACUUM wrote no tombstone" [ -f "$(file_of tombstone)" ]
    [ -z "$WHY" ] || return
    rm -f "$R/cached-ready" "$R/cached-go"
    cached_error="$R/$T.cached.err"
    "$BIN/psql" -qAtX -v ON_ERROR_STOP=1 \
        -c "SET enable_seqscan = off; SET enable_bitmapscan = off; SET plan_cache_mode = force_generic_plan" \
        -c "PREPARE lookup AS SELECT id FROM $T ORDER BY v <-> '[30,1,0,0]'::vector LIMIT 1" \
        -c "EXPLAIN EXECUTE lookup" \
        -c "\! touch '$R/cached-ready'; for i in \$(seq 600); do [ ! -f '$R/cached-go' ] || exit 0; sleep 0.1; done; exit 1" \
        -c "EXECUTE lookup" > "$R/$T.cached.out" 2> "$cached_error" &
    runner=$!
    for _ in $(seq 200); do [ ! -f "$R/cached-ready" ] || break; sleep 0.1; done
    need "cached plan was not prepared" grep -q "Index Scan using ${T}_i" "$R/$T.cached.out"
    stop_daemon TERM
    need "TERM did not save the extended row" [ ! -e "$(journal_of)" ]
    start_daemon
    touch "$R/cached-go"
    if wait "$runner"; then
        SEEN="$SEEN returned=$(tail -1 "$R/$T.cached.out")"
        WRONG=1
    else
        need "cached search failed for another reason" grep -q "tombstone generation changed during search" "$cached_error"
        SEEN="$SEEN rejected_stale_tombstone"
    fi
}

# --- run

n_pass=0
n_fail=0
n_invalid=0
for c in $CASES; do
    case " $ALL $EXTRA " in *" $c "*) ;; *) echo "unknown case: $c"; exit 2 ;; esac
    for rep in $(seq "$REPS"); do
        T=er_${c}_$rep
        WHY=
        SEEN=
        WRONG=
        NEW=
        : > "$R/case.err"
        "case_$c"
        if [ -s "$R/case.err" ]; then
            WHY="$WHY [$(head -1 "$R/case.err")]"
        elif [ -z "$SEEN" ] && [ -z "$WHY" ]; then
            WHY=" [nothing was checked]"
        fi
        if [ -n "$WHY" ]; then
            echo "INVALID $c rep=$rep$WHY"
            n_invalid=$((n_invalid + 1))
        elif [ -n "$WRONG" ]; then
            echo "FAIL $c rep=$rep$SEEN"
            n_fail=$((n_fail + 1))
        else
            echo "PASS $c rep=$rep$SEEN"
            n_pass=$((n_pass + 1))
        fi
    done
done
echo "extend-restart: pass=$n_pass fail=$n_fail invalid=$n_invalid"
[ "$n_fail" = 0 ] || exit 1
[ "$n_invalid" = 0 ] || exit 2
exit 0
