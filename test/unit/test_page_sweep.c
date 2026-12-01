/* The daemon's answer to the recovery launcher's sweep query, against the
 * real registry with a CPU shim. A wrong "nothing to do" leaves a page-format
 * index without its GPU graph; a wrong "work" starts sweeps whose snapshots
 * hold back VACUUM. */
#ifndef CUVS_CAGRA_FOLD_ENABLED
#error "the recovery sweep query exists only with the native fold"
#endif
#define _GNU_SOURCE
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main

#define CHECK(condition, message) \
    do { if (!(condition)) { fprintf(stderr, "FAIL: %s\n", message); exit(1); } } while (0)

#define SYSTEM 11
#define BOOT 21
#define DB 31

void __wrap_cuvs_cagra_free(CuvsCagraIndex index, int device);

/* Recovery installs need the GPU fold library; a CHECK never reaches it. */
int
cuvs_cagra_fold_shape(CuvsCagraIndex source, CuvsCagraFoldShape *shape)
{
    (void) source;
    (void) shape;
    return -1;
}

void
__wrap_cuvs_cagra_free(CuvsCagraIndex index, int device)
{
    (void) index;
    (void) device;
}

typedef struct SweepAnswer
{
    uint32_t status;
    bool work;
    uint64_t generation;
} SweepAnswer;

static SweepAnswer
sweep(uint32_t operation, uint32_t db, uint64_t boot, uint64_t generation)
{
    CuvsCmdFrame cmd = {.op = CUVS_OP_PAGE_SWEEP, .db_oid = db};
    CuvsPageSweepRequest request = {
        .length = sizeof(request), .operation = operation, .system_identifier = SYSTEM,
        .boot_id = boot, .generation = generation,
    };
    CuvsReplyHeader reply;
    SweepAnswer answer = {0};
    int peers[2];

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, peers) == 0, "create sweep peers");
    CHECK(send_all(peers[0], &request, sizeof(request)) == 0, "send sweep request");
    handle_page_sweep(peers[1], &cmd);
    CHECK(recv_all(peers[0], &reply, sizeof(reply)) == 0, "receive sweep reply");
    answer.status = reply.status;
    answer.work = reply.n_results != 0;
    if (reply.status == CUVS_STATUS_OK && operation == CUVS_PAGE_SWEEP_QUERY)
        CHECK(recv_all(peers[0], &answer.generation, sizeof(answer.generation)) == 0,
              "receive sweep generation");
    close(peers[0]);
    close(peers[1]);
    return answer;
}

/* A sweep found nothing to recover: the database is quiet afterwards. */
static void
settle(uint32_t db, uint64_t boot)
{
    SweepAnswer query = sweep(CUVS_PAGE_SWEEP_QUERY, db, boot, 0);

    CHECK(query.status == CUVS_STATUS_OK, "query failed");
    CHECK(sweep(CUVS_PAGE_SWEEP_DONE, db, boot, query.generation).status == CUVS_STATUS_OK,
          "a sweep at the current generation was not accepted");
}

static bool
work(uint32_t db, uint64_t boot)
{
    SweepAnswer query = sweep(CUVS_PAGE_SWEEP_QUERY, db, boot, 0);

    CHECK(query.status == CUVS_STATUS_OK, "query failed");
    return query.work;
}

/* A graph a recovery check of this PostgreSQL life adopted, with no
 * reconciliation due. */
static PageCagraGraph *
add_graph(uint32_t index, uint64_t boot)
{
    PageCagraGraph *entry = calloc(1, sizeof(*entry));

    CHECK(entry, "allocate graph");
    entry->system_identifier = SYSTEM;
    entry->db_oid = DB;
    entry->index_oid = index;
    entry->index_nonce = index;
    entry->graph_nonce = 1;
    entry->n_slots = 64;
    entry->overlay.boot_id = boot;
    entry->reconcile_after_us = admission_mono_us() + PAGE_SWEEP_QUIET_US;
    pthread_mutex_lock(&g_index_mutex);
    entry->next = g_page_graphs;
    g_page_graphs = entry;
    ++g_n_page_graphs;
    pthread_mutex_unlock(&g_index_mutex);
    return entry;
}

static void
remove_graphs(void)
{
    pthread_mutex_lock(&g_index_mutex);
    while (g_page_graphs)
        free_page_graph(&g_page_graphs);
    while (g_page_sweep_missing)
        page_sweep_found_locked(0, g_page_sweep_missing->db_oid, g_page_sweep_missing->index_oid, 0);
    pthread_mutex_unlock(&g_index_mutex);
}

/* A recovery CHECK of one incarnation through the daemon's handler. */
static uint32_t
check_index(uint32_t index, uint64_t nonce)
{
    CuvsCmdFrame cmd = {.op = CUVS_OP_PAGE_RECOVERY, .db_oid = DB, .index_oid = index, .dim = 8,
                        .graph_degree = 32, .intermediate_graph_degree = 64};
    CuvsPageRecoveryRequest request = {
        .length = sizeof(request), .operation = CUVS_PAGE_RECOVERY_CHECK,
        .system_identifier = SYSTEM, .index_nonce = nonce, .base_nonce = 1, .boot_id = BOOT,
        .target = {.graph_nonce = 1, .n_slots = 64},
    };
    char root[CUVS_PAGE_INDEX_DIR_SIZE] = "/nonexistent";
    CuvsReplyHeader reply;
    int peers[2];

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, peers) == 0, "create CHECK peers");
    CHECK(send_all(peers[0], &request, sizeof(request)) == 0 &&
          cuvs_fd_send(peers[0], -1, root, sizeof(root)) == 0, "send CHECK");
    handle_page_recovery(peers[1], &cmd);
    CHECK(recv_all(peers[0], &reply, sizeof(reply)) == 0, "receive CHECK reply");
    close(peers[0]);
    close(peers[1]);
    return reply.status;
}

/* PostgreSQL acknowledges a fold the daemon no longer holds. */
static uint32_t
commit_unknown_fold(uint32_t index, uint64_t nonce)
{
    CuvsCmdFrame cmd = {.op = CUVS_OP_FOLD_COMMITTED, .db_oid = DB, .index_oid = index};
    CuvsPageFoldResult result = {
        .event = {.length = sizeof(result.event), .db_oid = DB, .index_oid = index, .positions = 1,
                  .system_identifier = SYSTEM, .boot_id = BOOT, .index_nonce = nonce, .base_nonce = 1,
                  .parent_graph_nonce = 1, .graph_nonce = 2, .parent_n_slots = 64},
        .transition_lsn = 1,
    };
    CuvsReplyHeader reply;
    int peers[2];

    (void) pthread_once(&g_page_daemon_once, initialize_page_daemon_id);
    result.event.daemon_id = g_page_daemon_id;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, peers) == 0, "create COMMITTED peers");
    CHECK(send_all(peers[0], &result, sizeof(result)) == 0, "send COMMITTED");
    handle_page_fold_result(peers[1], &cmd);
    CHECK(recv_all(peers[0], &reply, sizeof(reply)) == 0, "receive COMMITTED reply");
    close(peers[0]);
    close(peers[1]);
    return reply.status;
}

/* A page scan of one incarnation's head through the daemon's search
 * handlers; the daemon holds no matching graph, so it answers NOT_FOUND. */
static uint32_t
search_index(bool overlay, uint32_t index, uint64_t nonce, uint32_t n_slots)
{
    CuvsCmdFrame cmd = {.op = overlay ? CUVS_OP_SEARCH_PAGE_OVERLAY : CUVS_OP_SEARCH_PAGES,
                        .db_oid = DB, .index_oid = index, .n_vecs = 1, .dim = 8, .k = 3};
    CuvsPageOverlayRequest request = {
        .base = {.system_identifier = SYSTEM, .index_nonce = nonce, .base_nonce = 1,
                 .graph_nonce = 1, .n_slots = n_slots},
        .boot_id = BOOT,
    };
    CuvsReplyHeader reply;
    float query[8] = {0};
    void *mapping;
    int peers[2], fd;

    snprintf(cmd.shm_key, sizeof(cmd.shm_key), "/cuvs-sweep-%ld", (long) getpid());
    fd = shm_open(cmd.shm_key, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && ftruncate(fd, sizeof(query)) == 0, "create search query");
    mapping = mmap(NULL, sizeof(query), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(mapping != MAP_FAILED, "map search query");
    memcpy(mapping, query, sizeof(query));
    CHECK(munmap(mapping, sizeof(query)) == 0, "unmap search query");
    close(fd);
    g_peer_uid = getuid();
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, peers) == 0, "create search peers");
    request.base.length = overlay ? sizeof(request) : sizeof(request.base);
    CHECK(send_all(peers[0], &request, request.base.length) == 0, "send search");
    if (overlay)
        handle_page_overlay_search(peers[1], &cmd);
    else
        handle_page_search(peers[1], &cmd);
    close(peers[1]);
    CHECK(shm_unlink(cmd.shm_key) == 0, "unlink search query");
    CHECK(recv_all(peers[0], &reply, sizeof(reply)) == 0, "receive search reply");
    close(peers[0]);
    return reply.status;
}

/* T passed since the last scan miss asked for a sweep. */
static void
expire_absent(void)
{
    pthread_mutex_lock(&g_index_mutex);
    for (PageSweepState *state = g_page_sweeps; state; state = state->next)
        state->absent_at_us = 0;
    pthread_mutex_unlock(&g_index_mutex);
}

/* T passed since every quiet database was last settled. */
static void
expire_quiet(void)
{
    pthread_mutex_lock(&g_index_mutex);
    for (PageSweepState *state = g_page_sweeps; state; state = state->next)
        state->quiet_until_us = 0;
    pthread_mutex_unlock(&g_index_mutex);
}

static bool
missing_record(uint32_t index, uint64_t nonce)
{
    bool found = false;

    pthread_mutex_lock(&g_index_mutex);
    for (PageSweepMissing *missing = g_page_sweep_missing; missing; missing = missing->next)
        found |= missing->index_oid == index && missing->index_nonce == nonce;
    pthread_mutex_unlock(&g_index_mutex);
    return found;
}

static void
expire_missing(void)
{
    pthread_mutex_lock(&g_index_mutex);
    for (PageSweepMissing *missing = g_page_sweep_missing; missing; missing = missing->next)
        missing->quiet_until_us = 0;
    pthread_mutex_unlock(&g_index_mutex);
}

static void
test_quiet_after_a_sweep(void)
{
    CHECK(work(DB, BOOT), "an unknown database was reported quiet");
    settle(DB, BOOT);
    CHECK(!work(DB, BOOT), "a database stayed busy after a sweep found nothing to do");
    CHECK(work(DB + 1, BOOT), "a sweep of one database quieted another");
    puts("PASS a database is quiet only after its own sweep");
}

static void
test_quiet_is_bounded(void)
{
    /* Quiet postpones the next sweep; it never stops sweeps. A trigger the
     * daemon could not see costs at most one interval. */
    settle(DB, BOOT);
    CHECK(!work(DB, BOOT), "a settled database asked for a sweep at once");
    expire_quiet();
    CHECK(work(DB, BOOT), "a quiet database was not swept after the interval");
    settle(DB, BOOT);
    CHECK(!work(DB, BOOT), "a sweep after the interval did not settle the database again");
    puts("PASS a quiet database is swept again after the interval");
}

static void
test_grant_of_another_daemon(void)
{
    /* A worker that a launcher started against an earlier daemon reports
     * DONE with that daemon's generation. A new daemon's first state must
     * not take it. */
    SweepAnswer query = sweep(CUVS_PAGE_SWEEP_QUERY, DB + 1, BOOT, 0);

    CHECK(query.status == CUVS_STATUS_OK && query.work, "a new database was not swept");
    CHECK(sweep(CUVS_PAGE_SWEEP_DONE, DB + 1, BOOT, 1).status != CUVS_STATUS_OK,
          "a new daemon accepted the first generation of another daemon");
    puts("PASS a daemon does not accept a sweep granted by another daemon");
}

static void
test_new_postgres_life(void)
{
    settle(DB, BOOT);
    CHECK(work(DB, BOOT + 1), "a new PostgreSQL life inherited the quiet database");
    settle(DB, BOOT + 1);
    CHECK(!work(DB, BOOT + 1), "the new life did not settle");
    puts("PASS a new PostgreSQL life sweeps again");
}

static void
test_stale_sweep(void)
{
    SweepAnswer query;

    add_graph(41, BOOT);
    settle(DB, BOOT);
    query = sweep(CUVS_PAGE_SWEEP_QUERY, DB, BOOT, 0);
    CHECK(!query.work, "the adopted graph kept the database busy");
    pthread_mutex_lock(&g_index_mutex);
    free_page_graph(&g_page_graphs);
    pthread_mutex_unlock(&g_index_mutex);
    CHECK(work(DB, BOOT), "an evicted graph left the database quiet");
    CHECK(sweep(CUVS_PAGE_SWEEP_DONE, DB, BOOT, query.generation).status == CUVS_STATUS_NOT_FOUND,
          "a sweep that started before the eviction quieted the database");
    CHECK(work(DB, BOOT), "a stale sweep result cleared the eviction");
    remove_graphs();
    puts("PASS a sweep that started before an eviction does not quiet the database");
}

static void
test_evicted_until_checked(void)
{
    PageCagraGraph *graph;

    add_graph(42, BOOT);
    settle(DB, BOOT);
    pthread_mutex_lock(&g_index_mutex);
    free_page_graph(&g_page_graphs);
    pthread_mutex_unlock(&g_index_mutex);
    /* A sweep that cannot see the index yet (its build has not committed)
     * settles the database, but the evicted index asks again after the
     * interval. */
    settle(DB, BOOT);
    CHECK(!work(DB, BOOT), "an unseen evicted index did not wait after a settled sweep");
    expire_missing();
    CHECK(work(DB, BOOT), "an evicted index was forgotten before a check saw it");
    settle(DB, BOOT);
    CHECK(missing_record(42, 42) && !work(DB, BOOT), "an unseen evicted index did not wait again");
    expire_missing();
    /* REINDEX keeps the OID: a check of another incarnation leaves it due. */
    CHECK(check_index(42, 43) == CUVS_STATUS_NOT_FOUND, "CHECK of an absent graph");
    CHECK(missing_record(42, 42), "a check of another incarnation cleared the evicted one");
    /* The database is quiet again when a later sweep checks the evicted
     * incarnation. A check that misses its graph keeps the database busy, so a
     * recovery that fails after the check is tried again. */
    settle(DB, BOOT);
    CHECK(!work(DB, BOOT), "the evicted index did not wait after a settled sweep");
    CHECK(check_index(42, 42) == CUVS_STATUS_NOT_FOUND, "CHECK of the evicted graph");
    CHECK(work(DB, BOOT), "a check that missed the graph left the database quiet");
    settle(DB, BOOT);
    expire_missing();
    CHECK(missing_record(42, 42) && work(DB, BOOT), "a check that missed the graph cleared the evicted index");
    /* Recovery installed the graph: a check of it settles the index. */
    graph = add_graph(42, BOOT);
    graph->base_nonce = 1;
    graph->dim = 8;
    CHECK(check_index(42, 42) == CUVS_STATUS_OK, "CHECK of the recovered graph");
    CHECK(!missing_record(42, 42), "a recovery check did not clear the evicted index");
    settle(DB, BOOT);
    expire_missing();
    CHECK(!missing_record(42, 42), "a settled sweep brought back the recovered index");
    remove_graphs();
    puts("PASS an evicted incarnation stays due, once per interval, until a check finds it resident");
}

static void
test_search_of_an_unknown_incarnation(void)
{
    PageCagraGraph *graph;

    /* A daemon restarted while an index's build had not committed: the sweep
     * could not see the index and settled the database without it. */
    settle(DB, BOOT);
    CHECK(!work(DB, BOOT), "a settled database without graphs asked for a sweep");
    CHECK(search_index(false, 46, 46, 64) == CUVS_STATUS_NOT_FOUND, "search of an unknown graph");
    CHECK(work(DB, BOOT), "a search of a graph the daemon lacks left the database quiet");
    remove_graphs();
    settle(DB, BOOT);
    expire_absent();
    CHECK(search_index(true, 46, 46, 64) == CUVS_STATUS_NOT_FOUND, "overlay search of an unknown graph");
    CHECK(work(DB, BOOT), "an overlay search of a graph the daemon lacks left the database quiet");
    /* Repeated misses within the interval do not restart sweeps each time:
     * a sweep that settles after the first one still counts. */
    {
        SweepAnswer first = sweep(CUVS_PAGE_SWEEP_QUERY, DB, BOOT, 0);

        CHECK(search_index(false, 46, 46, 64) == CUVS_STATUS_NOT_FOUND, "repeated search of an unknown graph");
        CHECK(sweep(CUVS_PAGE_SWEEP_QUERY, DB, BOOT, 0).generation == first.generation,
              "every search miss advanced the generation");
        /* Misses of other incarnations in the same database share the limit,
         * so a quiet database is swept once per interval however many
         * indexes a sweep cannot give a graph (unlogged ones never get one). */
        CHECK(search_index(false, 48, 48, 64) == CUVS_STATUS_NOT_FOUND, "search of another unknown graph");
        CHECK(sweep(CUVS_PAGE_SWEEP_QUERY, DB, BOOT, 0).generation == first.generation,
              "a miss of another index restarted sweeps within the interval");
        expire_absent();
        CHECK(search_index(false, 48, 48, 64) == CUVS_STATUS_NOT_FOUND, "search after the interval");
        CHECK(sweep(CUVS_PAGE_SWEEP_QUERY, DB, BOOT, 0).generation != first.generation,
              "a miss after the interval did not ask for a sweep");
    }
    remove_graphs();

    /* A search of another head of an incarnation the daemon holds asks for nothing. */
    graph = add_graph(47, BOOT);
    graph->base_nonce = 1;
    graph->dim = 8;
    settle(DB, BOOT);
    CHECK(search_index(false, 47, 47, 65) == CUVS_STATUS_NOT_FOUND, "search of another head");
    CHECK(!work(DB, BOOT), "a search of another head of a held graph asked for a sweep");
    remove_graphs();
    puts("PASS a search of an incarnation the daemon does not hold asks for a sweep");
}

static void
test_drop_clears_evicted(void)
{
    add_graph(43, BOOT);
    settle(DB, BOOT);
    pthread_mutex_lock(&g_index_mutex);
    free_page_graph(&g_page_graphs);
    drop_page_graphs(DB, 43);
    pthread_mutex_unlock(&g_index_mutex);
    settle(DB, BOOT);
    pthread_mutex_lock(&g_index_mutex);
    CHECK(!g_page_sweep_missing, "DROP left the evicted index due");
    pthread_mutex_unlock(&g_index_mutex);
    CHECK(!work(DB, BOOT), "a dropped index kept the database busy");
    puts("PASS DROP clears an evicted index");
}

static void
test_graph_states(void)
{
    PageCagraGraph *graph = add_graph(44, BOOT);
    PageCagraGraph candidate = {0};

    /* Routine work on resident graphs (a due checkpoint reconciliation, a
     * fold offered to PostgreSQL, a build no check adopted yet) waits for the
     * next periodic sweep, so a quiet database is swept once per interval
     * however the graphs' timers fall. */
    settle(DB, BOOT);
    CHECK(!work(DB, BOOT), "an adopted graph kept the database busy");
    graph->fold_candidate = &candidate;
    candidate.fold_protected_us = 1;
    graph->reconcile_after_us = 0;
    graph->overlay.boot_id = 0;
    CHECK(!work(DB, BOOT), "routine graph work asked for a sweep before the interval");
    expire_quiet();
    CHECK(work(DB, BOOT), "routine graph work was not swept after the interval");
    graph->fold_candidate = NULL;
    remove_graphs();
    puts("PASS routine graph work waits for the periodic sweep");
}

static void
test_discard_and_missing_build(void)
{
    PageCagraGraph *graph = add_graph(45, BOOT);
    PageCagraGraph *candidate = calloc(1, sizeof(*candidate));

    CHECK(candidate, "allocate candidate");
    settle(DB, BOOT);
    pthread_mutex_lock(&g_index_mutex);
    graph->fold_candidate = candidate;
    candidate->fold_seen_by_pg = true;
    discard_page_fold_locked(graph, "test");
    pthread_mutex_unlock(&g_index_mutex);
    CHECK(work(DB, BOOT), "a discarded fold left the database quiet");
    remove_graphs();
    release_retired_fold_graphs();

    settle(DB, BOOT);
    CHECK(commit_unknown_fold(46, 46) == CUVS_STATUS_NOT_FOUND, "COMMITTED of a fold the daemon lacks");
    CHECK(work(DB, BOOT), "a committed fold the daemon could not apply left the database quiet");
    CHECK(g_page_sweep_missing && g_page_sweep_missing->index_oid == 46 &&
          g_page_sweep_missing->index_nonce == 46, "the unapplied fold did not mark its incarnation");
    remove_graphs();
    puts("PASS a discarded fold or an unapplied committed fold asks for a sweep");
}

static void
test_malformed(void)
{
    CuvsCmdFrame cmd = {.op = CUVS_OP_PAGE_SWEEP, .db_oid = DB};
    CuvsPageSweepRequest request = {
        .length = sizeof(request) - 1, .operation = CUVS_PAGE_SWEEP_QUERY,
        .system_identifier = SYSTEM, .boot_id = BOOT,
    };
    CuvsReplyHeader reply;
    int peers[2];

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, peers) == 0, "create sweep peers");
    CHECK(send_all(peers[0], &request, sizeof(request)) == 0, "send sweep request");
    handle_page_sweep(peers[1], &cmd);
    CHECK(recv_all(peers[0], &reply, sizeof(reply)) == 0 && reply.status == CUVS_STATUS_ERROR,
          "a malformed sweep request was accepted");
    close(peers[0]);
    close(peers[1]);
    CHECK(sweep(CUVS_PAGE_SWEEP_QUERY, DB, 0, 0).status == CUVS_STATUS_ERROR,
          "a sweep query without a PostgreSQL life was accepted");
    puts("PASS malformed sweep requests are refused");
}

int
main(void)
{
    alarm(10);
    test_quiet_after_a_sweep();
    test_quiet_is_bounded();
    test_grant_of_another_daemon();
    test_new_postgres_life();
    test_stale_sweep();
    test_evicted_until_checked();
    test_search_of_an_unknown_incarnation();
    test_drop_clears_evicted();
    test_graph_states();
    test_discard_and_missing_build();
    test_malformed();
    alarm(0);
    return 0;
}
