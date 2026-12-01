"""Native page-format CAGRA indexes as pg_cuvs_hnsw sources on Linux.

Build the extension and its daemon from one source with
CUVS_PAGE_FORMAT=1 PGCUVS_BETA3A_GPU_FOLD=1 and install pgvector. Each case
runs in its own private cluster and daemon:

    python3 -B test/page_format/hnsw_source.py "$PG16_BIN" "$DAEMON" \
        --case base --logs "$LOG_ROOT/hnsw-source-base"

base     a source without pending rows converts in modes nsw, hnswlib and the
         deprecated function; recall against the heap's exact answer
pending  pending inserts refuse CREATE, CREATE CONCURRENTLY and the function
         with a fold hint; REINDEX of an existing target rebuilds from the heap
fold     pg_cuvs_compact folds the pending rows; the folded head converts and
         the daemon exports exactly that head
dead     VACUUM dead slots refuse a conversion; after REINDEX of the source the
         deleted rows are gone from the converted index
restart  a folded head converts after a daemon restart restores its checkpoint;
         with no daemon the conversion fails with its own message
file     mode hnswlib_file imports the hnswlib file of a base built with
         cuvs.cpu_hnsw_fallback, also after a daemon restart; a folded head
         and a base built without the file refuse it, and REINDEX of an
         existing target rebuilds from the heap
proxy    the daemon dies before it saves a folded head, and recovery restores
         the base checkpoint with the folded rows as proxy rows, two of them
         deleted; nsw, hnswlib, the function and REINDEX of a target import
         the base's graph rows and insert the folded rows from the heap:
         every slot but the dead deleted ones is an element, every visible
         row finds itself, and recall matches the heap
placeholders
         recovery finds no checkpoint and rebuilds the graph from the heap
         with placeholder rows for deleted rows; the conversion refuses it
"""

import argparse
import os
from pathlib import Path
import re
import struct
import tempfile
import time

from run import Cluster, fold_query, fold_raw_page


DIM = 32
BASE_ROWS = 3000
FOLD_ROWS = 128          # above the default fold eligibility of 100 positions
PROBES = 40
K = 10
MIN_RECALL = 0.95
MIN_SELF_HITS = 0.98
DB = "postgres"
SOURCE = "src_cagra"
EXPORT_OPS = {"nsw": "upper", "hnsw": "upper", "hnswlib": "hnswlib", "hnswlib_file": "hnswlib_file"}
NO_FILE = "hnswlib_file sidecar has no matching CAGRA generation binding"
PLACEHOLDERS = "was rebuilt with placeholder rows"
DELETED = (BASE_ROWS + 7, BASE_ROWS + 77)   # folded rows deleted before recovery


def vector_sql(seed):
    return (f"(SELECT array_agg(((hashtext(({seed})::text || ':' || d) & 65535) / 65536.0)::real "
            f"ORDER BY d) FROM generate_series(1, {DIM}) d)::vector({DIM})")


def query(cluster, label, sql):
    return fold_query(cluster, DB, label, sql)


def execute(cluster, label, sql, **kwargs):
    cluster.sql(DB, label, "-qAt", "-c", sql, **kwargs)
    return (cluster.logs / f"{cluster.data.parent.name}-{label}.log").read_text()


def head(cluster):
    """(index_nonce, base_nonce, graph_nonce, n_slots, folded, dead_slots)."""
    raw = fold_raw_page(cluster, DB, 0, SOURCE)
    index_nonce, base_nonce, graph_nonce, slots, folded = struct.unpack_from("=5Q", raw, 48)
    dead, = struct.unpack_from("=Q", raw, 104)
    return index_nonce, base_nonce, graph_nonce, slots, folded, dead


def wait_for(check, label, timeout=90):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if check():
            return
        time.sleep(0.2)
    raise RuntimeError(label)


def setup(cluster, cpu_hnsw=False):
    execute(cluster, "setup", f"""
        CREATE EXTENSION vector;
        CREATE EXTENSION pg_cuvs;
        CREATE EXTENSION pageinspect;
        CREATE TABLE src (id integer PRIMARY KEY, v vector({DIM})) WITH (autovacuum_enabled = off);
        INSERT INTO src SELECT i, {vector_sql('i')} FROM generate_series(1, {BASE_ROWS}) i;
        SET cuvs.cpu_hnsw_fallback = {'on' if cpu_hnsw else 'off'};
        CREATE INDEX {SOURCE} ON src USING cagra (v vector_l2_ops);
        RESET cuvs.cpu_hnsw_fallback;
        CREATE TABLE probes AS SELECT j, {vector_sql("'probe' || j")} AS v
            FROM generate_series(1, {PROBES}) j;
        -- Recall of the target's own scan against the exact heap answer, and
        -- the share of sampled rows whose own vector returns them first.
        CREATE FUNCTION hnsw_quality(target regclass, sample text,
                                     OUT recall float8, OUT self_hits float8, OUT plan_ok boolean)
        LANGUAGE plpgsql AS $fn$
        DECLARE
            p record;
            exact integer[];
            approx integer[];
            line text;
            hits integer := 0;
            total integer := 0;
            found integer;
            rows_seen integer := 0;
            rows_hit integer := 0;
            probe text := 'SELECT array_agg(id) FROM (SELECT id FROM src ORDER BY v <-> %L LIMIT {K}) s';
        BEGIN
            PERFORM set_config('enable_cuvs', 'off', true);
            PERFORM set_config('hnsw.ef_search', '200', true);
            plan_ok := false;
            -- A page-format CAGRA index keeps its plan cost under
            -- enable_cuvs = off, so it can win over the target. Drop the
            -- source in a subtransaction that the final RAISE rolls back.
            -- The variables keep their values; the drop never commits.
            BEGIN
                DROP INDEX {SOURCE};
                PERFORM set_config('enable_seqscan', 'off', true);
                FOR line IN EXECUTE format('EXPLAIN (COSTS OFF) SELECT id FROM src ORDER BY v <-> %L LIMIT {K}',
                                           (SELECT v FROM probes WHERE j = 1)) LOOP
                    plan_ok := plan_ok OR position('Index Scan using ' || target::text || ' ' IN line) > 0;
                END LOOP;
                FOR p IN SELECT v FROM probes ORDER BY j LOOP
                    PERFORM set_config('enable_seqscan', 'on', true);
                    PERFORM set_config('enable_indexscan', 'off', true);
                    PERFORM set_config('enable_bitmapscan', 'off', true);
                    EXECUTE format(probe, p.v) INTO exact;
                    PERFORM set_config('enable_seqscan', 'off', true);
                    PERFORM set_config('enable_indexscan', 'on', true);
                    EXECUTE format(probe, p.v) INTO approx;
                    hits := hits + cardinality(ARRAY(SELECT unnest(exact) INTERSECT SELECT unnest(approx)));
                    total := total + cardinality(exact);
                END LOOP;
                recall := hits::float8 / total;
                FOR p IN EXECUTE format('SELECT id, v FROM src WHERE %s ORDER BY id', sample) LOOP
                    EXECUTE format('SELECT id FROM src ORDER BY v <-> %L LIMIT 1', p.v) INTO found;
                    rows_seen := rows_seen + 1;
                    rows_hit := rows_hit + (found = p.id)::integer;
                END LOOP;
                self_hits := rows_hit::float8 / rows_seen;
                RAISE SQLSTATE 'PCHQ1';
            EXCEPTION WHEN SQLSTATE 'PCHQ1' THEN
                NULL;
            END;
        END;
        $fn$;
    """)
    if query(cluster, "page-format", f"SELECT pg_relation_size('{SOURCE}') > 0") != "t":
        raise RuntimeError("the source CAGRA index is not page format; rebuild with CUVS_PAGE_FORMAT=1")
    state = head(cluster)
    if state[3:] != (BASE_ROWS, 0, 0) or not state[2]:
        raise RuntimeError(f"unexpected base head: {state}")


def ids(cluster):
    return tuple(int(x) for x in query(cluster, "ids", """
        SELECT (SELECT oid FROM pg_database WHERE datname = current_database()) || ' ' ||
               'src_cagra'::regclass::oid
    """).split())


def check_target(cluster, target, rows, sample, label):
    """The element count of a pg_cuvs_hnsw target; the function form builds a
    pgvector hnsw index, whose count the caller takes from the import NOTICE."""
    am = query(cluster, f"{label}-am",
               f"SELECT amname FROM pg_class c JOIN pg_am a ON a.oid = c.relam "
               f"WHERE c.oid = '{target}'::regclass")
    if am == "pg_cuvs_hnsw":
        elements = query(cluster, f"{label}-elements",
                         f"SELECT elements FROM pg_cuvs_hnsw_layer_counts('{target}')")
        if int(elements) != rows:
            raise RuntimeError(f"{label}: {target} has {elements} elements, expected {rows}")
    elif am != "hnsw":
        raise RuntimeError(f"{label}: {target} uses access method {am}")
    recall, self_hits, plan_ok = query(cluster, f"{label}-quality",
        f"SELECT * FROM hnsw_quality('{target}', $${sample}$$)").split("|")
    if plan_ok != "t":
        raise RuntimeError(f"{label}: the probe did not scan {target}")
    if float(recall) < MIN_RECALL or float(self_hits) < MIN_SELF_HITS:
        raise RuntimeError(f"{label}: recall@{K}={recall} self={self_hits}, "
                           f"expected >= {MIN_RECALL} and >= {MIN_SELF_HITS}")
    print(f"{label}: {target} elements={rows} recall@{K}={float(recall):.4f} "
          f"self={float(self_hits):.4f}", flush=True)


def daemon_log(cluster, label):
    return (cluster.logs / f"daemon-{label}.log").read_text()


def check_exported_head(cluster, daemon_label, op, state, before):
    """The daemon pinned exactly this published head (graph nonce and slots)."""
    db, oid = ids(cluster)
    line = (f"[page_hnsw_export] op={op} db={db} index={oid} "
            f"graph_nonce={state[2]:016x} slots={state[3]} pinned")
    log = daemon_log(cluster, daemon_label)
    if log.count(line) <= before.count(line):
        raise RuntimeError(f"the daemon did not export the published head: missing {line!r}")


def imported_notice(mode, rows):
    return f"direct import {rows} elements" if mode in ("nsw", "hnsw") else f"imported {rows} elements"


def convert(cluster, daemon_label, name, mode, rows, sample, state, keep=False):
    """Convert with the DDL and prove the import came from the source graph.
    The probe plan must use this target, so drop it unless the case keeps it."""
    before = daemon_log(cluster, daemon_label)
    output = execute(cluster, f"create-{name}", f"""
        SET client_min_messages = notice;
        CREATE INDEX {name} ON src USING pg_cuvs_hnsw (v vector_l2_ops)
            WITH (source = {SOURCE}, mode = '{mode}');
    """)
    if imported_notice(mode, rows) not in output or "rebuilt from the heap" in output:
        raise RuntimeError(f"{name}: the target was not imported from the source graph:\n{output}")
    check_exported_head(cluster, daemon_label, EXPORT_OPS[mode], state, before)
    check_target(cluster, name, rows, sample, name)
    if not keep:
        execute(cluster, f"drop-{name}", f"DROP INDEX {name}")


def convert_function(cluster, daemon_label, rows, sample, state, mode="nsw"):
    before = daemon_log(cluster, daemon_label)
    output = execute(cluster, f"function-convert-{mode}", f"""
        SET client_min_messages = notice;
        SELECT pg_cuvs_build_hnsw('{SOURCE}', '{mode}');
    """)
    if imported_notice(mode, rows) not in output:
        raise RuntimeError(f"function {mode}: the target was not imported from the source graph:\n{output}")
    # The function form builds a pgvector hnsw index, the only one on src here.
    target = query(cluster, f"function-target-{mode}", """
        SELECT c.oid::regclass::text FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid
        JOIN pg_am a ON a.oid = c.relam WHERE i.indrelid = 'src'::regclass AND a.amname = 'hnsw'
    """)
    check_exported_head(cluster, daemon_label, EXPORT_OPS[mode], state, before)
    check_target(cluster, target, rows, sample, "function")
    execute(cluster, "function-drop", f"DROP INDEX {target}")


def refuse(cluster, label, sql, *expect):
    execute(cluster, label, sql, expect=list(expect))


def insert_pending(cluster):
    execute(cluster, "insert-pending", f"""
        INSERT INTO src SELECT i, {vector_sql('i')}
        FROM generate_series({BASE_ROWS + 1}, {BASE_ROWS + FOLD_ROWS}) i;
    """)
    state = head(cluster)
    if state[3:5] != (BASE_ROWS, 0):
        raise RuntimeError(f"the inserts changed the published head: {state}")


def fold_all(cluster):
    """Publish every pending row: repeat pg_cuvs_compact until the head moves."""
    before = head(cluster)

    def published():
        execute(cluster, "fold", f"SELECT pg_cuvs_compact('{SOURCE}');")
        return head(cluster)[3:5] == (BASE_ROWS + FOLD_ROWS, FOLD_ROWS)

    wait_for(published, "the pending rows were never folded", 60)
    after = head(cluster)
    if after[:2] != before[:2] or after[2] == before[2] or after[5] != 0:
        raise RuntimeError(f"the fold did not publish a new graph of the same base: {before} -> {after}")
    return after


def check_base(cluster, daemon_label):
    state = head(cluster)
    sample = "id % 30 = 0"
    convert(cluster, daemon_label, "src_nsw", "nsw", BASE_ROWS, sample, state)
    convert(cluster, daemon_label, "src_hnswlib", "hnswlib", BASE_ROWS, sample, state)
    convert_function(cluster, daemon_label, BASE_ROWS, sample, state)
    # Built without cuvs.cpu_hnsw_fallback, the base has no hnswlib file.
    refuse(cluster, "hnswlib-file",
           f"CREATE INDEX src_file ON src USING pg_cuvs_hnsw (v vector_l2_ops) "
           f"WITH (source = {SOURCE}, mode = 'hnswlib_file')", NO_FILE)
    print("PASS page-format HNSW source: nsw, hnswlib, function", flush=True)


def check_pending(cluster, daemon_label):
    state = head(cluster)
    convert(cluster, daemon_label, "src_kept", "nsw", BASE_ROWS, "id % 30 = 0", state, keep=True)
    insert_pending(cluster)
    hint = f"pg_cuvs_compact('public.{SOURCE}')"
    message = f'source CAGRA index "{SOURCE}" has pending inserts'
    refuse(cluster, "pending-create",
           f"CREATE INDEX src_pending ON src USING pg_cuvs_hnsw (v vector_l2_ops) WITH (source = {SOURCE})",
           message, hint)
    refuse(cluster, "pending-concurrent",
           f"CREATE INDEX CONCURRENTLY src_pending_cic ON src USING pg_cuvs_hnsw (v vector_l2_ops) "
           f"WITH (source = {SOURCE})", message, hint)
    refuse(cluster, "pending-function", f"SELECT pg_cuvs_build_hnsw('{SOURCE}', 'hnswlib')", message, hint)
    output = execute(cluster, "pending-reindex", "SET client_min_messages = notice; REINDEX INDEX src_kept;")
    if f"rebuilt from the heap because {message}" not in output:
        raise RuntimeError(f"REINDEX with pending source rows did not rebuild from the heap:\n{output}")
    check_target(cluster, "src_kept", BASE_ROWS + FOLD_ROWS, f"id > {BASE_ROWS}", "pending-reindex")
    print("PASS page-format HNSW source: pending rows refused, REINDEX rebuilt from the heap", flush=True)


def check_fold(cluster, daemon_label):
    insert_pending(cluster)
    state = fold_all(cluster)
    sample = f"id % 30 = 0 OR id > {BASE_ROWS}"
    convert(cluster, daemon_label, "src_folded", "nsw", BASE_ROWS + FOLD_ROWS, sample, state)
    convert(cluster, daemon_label, "src_folded_hnswlib", "hnswlib", BASE_ROWS + FOLD_ROWS, sample, state)
    print("PASS page-format HNSW source: folded head converted", flush=True)
    return state


def check_dead(cluster, daemon_label):
    deleted = "id % 50 = 0"
    execute(cluster, "kept", f"CREATE INDEX src_dead_kept ON src USING pg_cuvs_hnsw (v vector_l2_ops) "
                             f"WITH (source = {SOURCE})")
    execute(cluster, "delete", f"DELETE FROM src WHERE {deleted}")
    # With native folding, VACUUM compacts a graph that has dead slots. Keep
    # them, so the source refuses conversion for rows removed by VACUUM.
    execute(cluster, "no-rebuild", "ALTER SYSTEM SET cuvs.test_page_rebuild = off")
    execute(cluster, "no-rebuild-reload", "SELECT pg_reload_conf()")
    execute(cluster, "vacuum", "VACUUM (INDEX_CLEANUP ON, TRUNCATE OFF) src")
    execute(cluster, "rebuild", "ALTER SYSTEM RESET cuvs.test_page_rebuild")
    execute(cluster, "rebuild-reload", "SELECT pg_reload_conf()")
    state = head(cluster)
    if state[5] != BASE_ROWS // 50:
        raise RuntimeError(f"VACUUM did not mark {BASE_ROWS // 50} dead slots: {state}")
    message = f'source CAGRA index "{SOURCE}" has rows removed by VACUUM'
    refuse(cluster, "dead-create",
           f"CREATE INDEX src_dead ON src USING pg_cuvs_hnsw (v vector_l2_ops) WITH (source = {SOURCE})",
           message, "REINDEX the source CAGRA index")
    refuse(cluster, "dead-function", f"SELECT pg_cuvs_build_hnsw('{SOURCE}', 'nsw')",
           message, "REINDEX the source CAGRA index")
    live = BASE_ROWS - BASE_ROWS // 50
    output = execute(cluster, "dead-reindex", "SET client_min_messages = notice; REINDEX INDEX src_dead_kept;")
    if f"rebuilt from the heap because {message}" not in output:
        raise RuntimeError(f"REINDEX with dead source slots did not rebuild from the heap:\n{output}")
    execute(cluster, "drop-dead-kept", "DROP INDEX src_dead_kept")
    execute(cluster, "reindex-source", f"REINDEX INDEX {SOURCE}")
    state = head(cluster)
    if state[3:] != (live, 0, 0):
        raise RuntimeError(f"REINDEX of the source did not drop the dead slots: {state}")
    convert(cluster, daemon_label, "src_after_reindex", "nsw", live, "id % 30 = 0", state)
    print("PASS page-format HNSW source: dead slots refused, REINDEX of the source converts", flush=True)


def check_restart(cluster, binary, logs_label):
    with cluster.daemon(binary, f"{logs_label}-build", overlay_host_bytes=4 * 1024**3):
        setup(cluster)
        insert_pending(cluster)
        state = fold_all(cluster)
        db, oid = ids(cluster)
        checkpoint = f"[page_checkpoint] db={db} index={oid} nonce={state[2]:016x} slots={state[3]}"
        wait_for(lambda: checkpoint in daemon_log(cluster, f"{logs_label}-build"),
                 "no checkpoint of the folded head", 150)

    refuse(cluster, "daemon-absent",
           f"CREATE INDEX src_absent ON src USING pg_cuvs_hnsw (v vector_l2_ops) WITH (source = {SOURCE})",
           f'pg_cuvs_server is unavailable to export source CAGRA index "{SOURCE}"')

    label = f"{logs_label}-restart"
    with cluster.daemon(binary, label, overlay_host_bytes=4 * 1024**3):
        restored = (f"[page_recovery] db={db} index={oid} nonce={state[2]:016x} mode=checkpoint "
                    f"graph_rows={state[3]} slots={state[3]}")
        wait_for(lambda: restored in daemon_log(cluster, label),
                 "the daemon did not restore the folded head from its checkpoint", 150)
        if head(cluster) != state:
            raise RuntimeError("recovery changed the published head")
        sample = f"id % 30 = 0 OR id > {BASE_ROWS}"
        convert(cluster, label, "src_restarted", "nsw", BASE_ROWS + FOLD_ROWS, sample, state)
        convert(cluster, label, "src_restarted_hnswlib", "hnswlib", BASE_ROWS + FOLD_ROWS, sample, state)
    print("PASS page-format HNSW source: folded head converted after a daemon restart", flush=True)


def check_file(cluster, binary, logs_label):
    sample = "id % 30 = 0"
    build = f"{logs_label}-build"
    with cluster.daemon(binary, build, overlay_host_bytes=4 * 1024**3):
        setup(cluster, cpu_hnsw=True)
        base = head(cluster)
        convert(cluster, build, "src_file", "hnswlib_file", BASE_ROWS, sample, base)
        db, oid = ids(cluster)
        # The build writes the base checkpoint and the hnswlib file together.
        graph = cluster.indexdir / f"{db}_{oid}" / f"{base[0]:016x}" / f"{base[2]:016x}"
        if not (graph / "manifest").is_file() or not (graph / "index.hnsw").is_file():
            raise RuntimeError(f"the base build left no checkpoint or hnswlib file in {graph}")
        restored = (f"[page_recovery] db={db} index={oid} nonce={base[2]:016x} mode=checkpoint "
                    f"graph_rows={base[3]} slots={base[3]}")

    # The restored base reopens the file its build wrote next to the checkpoint.
    label = f"{logs_label}-restart"
    with cluster.daemon(binary, label, overlay_host_bytes=4 * 1024**3) as daemon:
        wait_for(lambda: restored in daemon_log(cluster, label),
                 "the daemon did not restore the base head from its checkpoint", 150)
        convert(cluster, label, "src_file_restarted", "hnswlib_file", BASE_ROWS, sample, base)
        convert_function(cluster, label, BASE_ROWS, sample, base, mode="hnswlib_file")

        # Each rebuilt base records its file without keeping it open, so
        # REINDEX and conversion cycles leave the daemon's descriptors flat.
        def open_fds():
            return len(os.listdir(f"/proc/{daemon.pid}/fd"))

        fds = open_fds()
        for cycle in range(5):
            execute(cluster, f"fd-reindex-{cycle}",
                    f"SET cuvs.cpu_hnsw_fallback = on; REINDEX INDEX {SOURCE};")
            convert(cluster, label, f"src_fd_{cycle}", "hnswlib_file", BASE_ROWS, sample, head(cluster))
        if open_fds() > fds + 2:
            raise RuntimeError(f"daemon descriptors grew from {fds} to {open_fds()} over five REINDEX cycles")
        base = head(cluster)
        convert(cluster, label, "src_file_kept", "hnswlib_file", BASE_ROWS, sample, base, keep=True)

        # A folded head is not the build's graph, so it has no such file.
        insert_pending(cluster)
        folded = fold_all(cluster)
        refuse(cluster, "folded-file",
               f"CREATE INDEX src_folded_file ON src USING pg_cuvs_hnsw (v vector_l2_ops) "
               f"WITH (source = {SOURCE}, mode = 'hnswlib_file')", NO_FILE)
        refuse(cluster, "folded-file-function",
               f"SELECT pg_cuvs_build_hnsw('{SOURCE}', 'hnswlib_file')", NO_FILE)
        output = execute(cluster, "folded-file-reindex",
                         "SET client_min_messages = notice; REINDEX INDEX src_file_kept;")
        reason = f'source CAGRA index "{SOURCE}" has no matching HNSW file binding'
        if f"rebuilt from the heap because {reason}" not in output:
            raise RuntimeError(f"REINDEX without a source file did not rebuild from the heap:\n{output}")
        check_target(cluster, "src_file_kept", BASE_ROWS + FOLD_ROWS, f"id > {BASE_ROWS}",
                     "folded-file-reindex")
        execute(cluster, "drop-file-kept", "DROP INDEX src_file_kept")

        # REINDEX with the fallback writes a new base and its file.
        execute(cluster, "reindex-with-file",
                f"SET cuvs.cpu_hnsw_fallback = on; REINDEX INDEX {SOURCE};")
        rebuilt = head(cluster)
        if rebuilt[3:] != (BASE_ROWS + FOLD_ROWS, 0, 0) or rebuilt[2] in (base[2], folded[2]):
            raise RuntimeError(f"REINDEX did not publish a new base: {rebuilt}")
        convert(cluster, label, "src_file_reindexed", "hnswlib_file", BASE_ROWS + FOLD_ROWS,
                f"id % 30 = 0 OR id > {BASE_ROWS}", rebuilt)
    print("PASS page-format HNSW source: hnswlib_file from the build's file, after a restart, "
          "refused for a folded head", flush=True)


def recover_without_checkpoints(cluster, binary, logs_label, keep_base):
    """Fold, delete two folded rows and kill the daemon before it saves the
    folded head, then keep the base checkpoint or none. Return the head, the
    deleted ids, the label for the next daemon and the recovery log line it
    must write: proxy rows past the base, or a graph rebuilt from the heap,
    each with placeholders for the deleted rows."""
    deleted = DELETED
    with cluster.daemon(binary, f"{logs_label}-build", overlay_host_bytes=4 * 1024**3) as daemon:
        setup(cluster)
        base = head(cluster)
        db, oid = ids(cluster)
        incarnation = cluster.indexdir / f"{db}_{oid}" / f"{base[0]:016x}"
        graph = incarnation / f"{base[2]:016x}"
        # Copy the base checkpoint now: a durable checkpoint of the folded
        # head lets the daemon reclaim it, as restart_recovery.py's proxy does.
        if not (graph / "manifest").is_file() or not (graph / "index.cagra").is_file():
            raise RuntimeError(f"the base build left no checkpoint in {graph}")
        saved = {name: (graph / name).read_bytes() for name in ("manifest", "index.cagra")}
        insert_pending(cluster)
        state = fold_all(cluster)
        # No VACUUM: the slots keep their TIDs, and recovery finds the rows dead.
        execute(cluster, "delete-folded", f"DELETE FROM src WHERE id IN {deleted}")
        daemon.kill()
        daemon.wait(timeout=15)

    archived = incarnation.parent / "archived-checkpoints"
    archived.mkdir()
    for child in incarnation.iterdir():
        if child.is_dir():
            child.rename(archived / child.name)
    if keep_base:
        graph.mkdir()
        for name, data in saved.items():
            (graph / name).write_bytes(data)

    label = f"{logs_label}-restart"
    mode, graph_rows = ("proxy", BASE_ROWS) if keep_base else ("hydrate", state[3])
    restored = (f"[page_recovery] db={db} index={oid} nonce={state[2]:016x} mode={mode} "
                f"graph_rows={graph_rows} slots={state[3]} placeholders=1")
    return state, deleted, label, restored


def convert_proxy(cluster, label, name, mode, state, keep=False, reindex=False):
    """Convert with the DDL (name), the function (name None) or a REINDEX of
    the existing target name. The daemon exports the base's graph rows, and
    PostgreSQL inserts the folded slots."""
    before = daemon_log(cluster, label)
    if reindex:
        output = execute(cluster, f"reindex-{name}",
                         f"SET client_min_messages = notice; REINDEX INDEX {name};")
    elif name is None:
        output = execute(cluster, "function-proxy", f"""
            SET client_min_messages = notice;
            SELECT pg_cuvs_build_hnsw('{SOURCE}', '{mode}')::text;
        """)
        name = re.findall(r"^pg_cuvs_hnsw_\d+_\d+$", output, re.M)[-1]
    else:
        output = execute(cluster, f"create-{name}", f"""
            SET client_min_messages = notice;
            CREATE INDEX {name} ON src USING pg_cuvs_hnsw (v vector_l2_ops)
                WITH (source = {SOURCE}, mode = '{mode}');
        """)
    imported = (f"direct import {BASE_ROWS} elements" if mode in ("nsw", "hnsw")
                else f"imported {BASE_ROWS} elements")
    inserted = re.search(rf"inserted (\d+) rows from the heap after the {BASE_ROWS} graph rows "
                         rf"of source CAGRA index \"{SOURCE}\"", output)
    dead = re.search(r"(\d+) slots point to rows that no transaction can see any longer", output)
    dead = int(dead.group(1)) if dead else 0
    if imported not in output or inserted is None or "rebuilt from the heap" in output:
        raise RuntimeError(f"{name}: the base graph rows were not imported with the folded rows:\n{output}")
    if int(inserted.group(1)) + dead != FOLD_ROWS or dead > len(DELETED):
        raise RuntimeError(f"{name}: inserted {inserted.group(1)} and skipped {dead} of {FOLD_ROWS} folded slots")
    db, oid = ids(cluster)
    line = (f"[page_hnsw_export] op={EXPORT_OPS[mode]} db={db} index={oid} graph_nonce={state[2]:016x} "
            f"slots={state[3]} pinned graph_rows={BASE_ROWS}")
    if daemon_log(cluster, label).count(line) <= before.count(line):
        raise RuntimeError(f"{name}: the daemon did not export the base's graph rows: missing {line!r}")
    # Every slot is an element, except deleted rows that no transaction can
    # see any longer, which a heap build skips too.
    check_target(cluster, name, state[3] - dead, "true", name)
    _, self_hits, _ = query(cluster, f"{name}-folded",
                            f"SELECT * FROM hnsw_quality('{name}', $$id > {BASE_ROWS}$$)").split("|")
    if float(self_hits) != 1.0:
        raise RuntimeError(f"{name}: a folded row does not find itself (self={self_hits})")
    if not keep:
        execute(cluster, f"drop-{name}", f"DROP INDEX {name}")


def check_proxy(cluster, binary, logs_label):
    state, deleted, label, restored = recover_without_checkpoints(cluster, binary, logs_label, True)
    with cluster.daemon(binary, label, overlay_host_bytes=4 * 1024**3):
        wait_for(lambda: restored in daemon_log(cluster, label),
                 f"the daemon did not restore the base with proxy rows: missing {restored!r}", 150)
        if head(cluster) != state:
            raise RuntimeError("recovery changed the published head")
        if query(cluster, "deleted", f"SELECT count(*) FROM src WHERE id IN {deleted}") != "0":
            raise RuntimeError("the folded rows were not deleted")
        convert_proxy(cluster, label, "src_proxy_nsw", "nsw", state)
        convert_proxy(cluster, label, "src_proxy_hnswlib", "hnswlib", state)
        convert_proxy(cluster, label, None, "nsw", state)
        # REINDEX marks the target as being rebuilt while the rows go in.
        convert_proxy(cluster, label, "src_proxy_kept", "nsw", state, keep=True)
        convert_proxy(cluster, label, "src_proxy_kept", "nsw", state, reindex=True)
        # The base's hnswlib file, had the build written one, is not this head's.
        refuse(cluster, "proxy-file",
               f"CREATE INDEX src_proxy_file ON src USING pg_cuvs_hnsw (v vector_l2_ops) "
               f"WITH (source = {SOURCE}, mode = 'hnswlib_file')", NO_FILE)
    print("PASS page-format HNSW source: a graph restored with proxy rows converts every slot", flush=True)


def check_placeholders(cluster, binary, logs_label):
    state, _, label, restored = recover_without_checkpoints(cluster, binary, logs_label, False)
    with cluster.daemon(binary, label, overlay_host_bytes=4 * 1024**3):
        wait_for(lambda: restored in daemon_log(cluster, label),
                 f"the daemon did not rehydrate with placeholder rows: missing {restored!r}", 150)
        if head(cluster) != state:
            raise RuntimeError("recovery changed the published head")
        message = f'the GPU graph of source CAGRA index "{SOURCE}" {PLACEHOLDERS}'
        refuse(cluster, "placeholders-create",
               f"CREATE INDEX src_placeholders ON src USING pg_cuvs_hnsw (v vector_l2_ops) "
               f"WITH (source = {SOURCE})", message, "REINDEX the source CAGRA index")
        refuse(cluster, "placeholders-function", f"SELECT pg_cuvs_build_hnsw('{SOURCE}', 'hnswlib')",
               message, "REINDEX the source CAGRA index")
    print("PASS page-format HNSW source: a graph rebuilt with placeholder rows is refused", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("pg_bindir", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("--case", choices=("base", "pending", "fold", "dead", "restart", "file",
                                           "proxy", "placeholders"),
                        required=True)
    parser.add_argument("--logs", type=Path, required=True)
    args = parser.parse_args()
    args.logs.mkdir(parents=True)
    binary = args.daemon.resolve()
    with tempfile.TemporaryDirectory(prefix="pgcuvs-hnsw-source-") as scratch:
        cluster = Cluster(Path(scratch) / "pg", args.pg_bindir.resolve(), args.logs.resolve())
        cluster.start()
        try:
            if args.case == "restart":
                check_restart(cluster, binary, args.case)
                return
            if args.case == "file":
                check_file(cluster, binary, args.case)
                return
            if args.case == "proxy":
                check_proxy(cluster, binary, args.case)
                return
            if args.case == "placeholders":
                check_placeholders(cluster, binary, args.case)
                return
            with cluster.daemon(binary, args.case, overlay_host_bytes=4 * 1024**3):
                setup(cluster)
                if args.case == "base":
                    check_base(cluster, args.case)
                elif args.case == "pending":
                    check_pending(cluster, args.case)
                elif args.case == "fold":
                    check_fold(cluster, args.case)
                else:
                    check_dead(cluster, args.case)
        finally:
            cluster.stop()


if __name__ == "__main__":
    main()
