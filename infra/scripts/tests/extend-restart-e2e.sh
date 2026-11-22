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
CASES=${CASES:-$ALL}

[ -x "$SERVER" ] || { echo "no server binary: $SERVER"; exit 2; }
BIN=$("$PG_CONFIG" --bindir) || exit 2
R=$(mktemp -d /tmp/cuvs-er.XXXXXX) || exit 2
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
    "$SERVER" --socket "$R/s" --index-dir "${1:-$R/idx}" >> "$R/daemon.log" 2>&1 &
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

make_table() {      # make_table [index options]
    q -c "CREATE TABLE $T (id int, v vector(4)) WITH (autovacuum_enabled = false)" \
      -c "INSERT INTO $T SELECT g, ('['||g||',1,0,0]')::vector FROM generate_series(1,400) g" \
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

# --- run

n_pass=0
n_fail=0
n_invalid=0
for c in $CASES; do
    case " $ALL " in *" $c "*) ;; *) echo "unknown case: $c"; exit 2 ;; esac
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
