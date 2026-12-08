/* Unit + concurrency tests for separate page checkpoint thread (WBS: checkpoint/fold split).
 * Exercises the real pg_cuvs_server.c registry, page_fold_thread, page_checkpoint_thread,
 * page_checkpoint_run, page_fold_run, persist_page_checkpoint, reap_page_checkpoint_staging,
 * and shutdown_join with deterministic synchronization gates.
 */
#define _GNU_SOURCE
#define CUVS_CAGRA_FOLD_ENABLED 1
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main

#include <pthread.h>

#define CHECK(cond, msg) \
    do { if (!(cond)) { fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, (msg)); exit(1); } } while (0)

/* ---- Gate controls for cuvs_cagra_serialize and fold ---- */
static pthread_mutex_t g_test_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_test_cv = PTHREAD_COND_INITIALIZER;
static bool g_block_serialize = false;
static bool g_in_serialize = false;
static bool g_release_serialize = false;
static int  g_serialize_calls = 0;
static int  g_fold_calls = 0;
static int  g_free_calls = 0;

/* Linker wraps cuvs_cagra_serialize and cuvs_cagra_free; we also provide
 * cuvs_cagra_fold_shape and cuvs_cagra_fold_reuse_with_yield directly (the
 * Makefile links without cuvs_cagra_fold_unavailable.o). */
int __real_cuvs_cagra_serialize(CuvsCagraIndex index, const char *path, int device_id);
void __real_cuvs_cagra_free(CuvsCagraIndex index, int device_id);

int
__wrap_cuvs_cagra_serialize(CuvsCagraIndex index, const char *path, int device_id)
{
    pthread_mutex_lock(&g_test_mu);
    ++g_serialize_calls;
    if (g_block_serialize)
    {
        g_in_serialize = true;
        pthread_cond_broadcast(&g_test_cv);
        while (!g_release_serialize)
            pthread_cond_wait(&g_test_cv, &g_test_mu);
        g_in_serialize = false;
    }
    pthread_mutex_unlock(&g_test_mu);
    return __real_cuvs_cagra_serialize(index, path, device_id);
}

void
__wrap_cuvs_cagra_free(CuvsCagraIndex index, int device_id)
{
    pthread_mutex_lock(&g_test_mu);
    ++g_free_calls;
    pthread_mutex_unlock(&g_test_mu);
    __real_cuvs_cagra_free(index, device_id);
}

int
cuvs_cagra_fold_shape(CuvsCagraIndex source, CuvsCagraFoldShape *shape)
{
    (void) source;
    if (!shape)
        return -1;
    shape->rows = 64;
    shape->dim = 4;
    shape->stride = 4;
    shape->degree = 16;
    return 0;
}

CuvsCagraFoldStatus
cuvs_cagra_fold_reuse(CuvsCagraIndex source, const float *new_vectors,
                      int64_t n_new, int dim, int device_id, CuvsCagraIndex *result)
{
    return cuvs_cagra_fold_reuse_with_yield(source, new_vectors, n_new, dim, device_id, result, NULL);
}

CuvsCagraFoldStatus
cuvs_cagra_fold_reuse_with_yield(CuvsCagraIndex source, const float *new_vectors,
                                 int64_t n_new, int dim, int device_id, CuvsCagraIndex *result,
                                 const CuvsCagraFoldControl *control)
{
    (void) source; (void) new_vectors; (void) n_new; (void) dim; (void) device_id; (void) control;
    pthread_mutex_lock(&g_test_mu);
    ++g_fold_calls;
    pthread_cond_broadcast(&g_test_cv);
    pthread_mutex_unlock(&g_test_mu);
    /* Build a tiny valid shim index as the folded result. */
    float vecs[4 * 4] = {0};
    for (int i = 0; i < 4; ++i) vecs[i * 4] = (float) (i + 1);
    *result = cuvs_cagra_build(vecs, 4, 4, 0, 16, 32, 0, 0, 0, NULL);
    return *result ? CUVS_CAGRA_FOLD_OK : CUVS_CAGRA_FOLD_ERROR;
}

static CuvsCagraIndex
make_tiny_index(void)
{
    float vecs[64 * 4] = {0};
    for (int i = 0; i < 64; ++i) vecs[i * 4] = (float) (i + 1);
    CuvsCagraIndex h = cuvs_cagra_build(vecs, 64, 4, 0, 16, 32, 0, 0, 0, NULL);
    CHECK(h != NULL, "cuvs_cagra_build failed");
    return h;
}

static PageCagraGraph *
make_page_entry(const char *root, uint32_t db, uint32_t idx, uint64_t inc, uint64_t nonce,
                uint64_t n_slots, uint64_t folded)
{
    PageCagraGraph *e = calloc(1, sizeof(*e));
    CHECK(e != NULL, "calloc PageCagraGraph");
    e->system_identifier = 42;
    e->db_oid = db;
    e->index_oid = idx;
    e->index_nonce = inc;
    e->base_nonce = inc;
    e->build_xid = 100;
    e->graph_nonce = nonce;
    e->n_slots = n_slots;
    e->boundary.graph_rows = n_slots;
    e->folded = folded;
    e->dim = 4;
    e->metric = 0;
    e->gpu = 0;
    e->handle = make_tiny_index();
    e->bytes = 4096;
    e->registered_order = ++g_page_access;
    snprintf(e->storage_root, sizeof(e->storage_root), "%s", root);
    /* Configure overlay so page_fold_pick_locked sees pending rows to fold. */
    e->overlay.boot_id = 1;
    e->overlay.covered_upto = folded + 4;
    return e;
}

static void
reset_globals(const char *root)
{
    g_shutdown = 0;
    g_n_gpus = 1;
    g_gpus[0].device_id = 0;
    g_gpus[0].total_vram_bytes = (size_t) 4ULL << 30;
    g_max_vram_per_gpu[0] = (size_t) 4ULL << 30;
    snprintf(g_index_dir, sizeof(g_index_dir), "%s", root);
    g_page_overlay_budget.limit = (size_t) 256ULL << 20;
    g_page_overlay_budget.used = 0;
    g_page_fold_batch_rows = 64;
    pthread_mutex_lock(&g_test_mu);
    g_block_serialize = false;
    g_in_serialize = false;
    g_release_serialize = false;
    g_serialize_calls = 0;
    g_fold_calls = 0;
    g_free_calls = 0;
    pthread_mutex_unlock(&g_test_mu);
}

static void
clear_registry(void)
{
    pthread_mutex_lock(&g_index_mutex);
    while (g_page_graphs)
    {
        PageCagraGraph *e = g_page_graphs;
        g_page_graphs = e->next;
        --g_n_page_graphs;
        if (e->handle)
            __real_cuvs_cagra_free(e->handle, 0);
        free(e);
    }
    g_page_graph_bytes[0] = 0;
    pthread_mutex_unlock(&g_index_mutex);
}

static bool
wait_cond_until(bool (*pred)(void), int timeout_ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long) (timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&g_test_mu);
    while (!pred())
    {
        if (pthread_cond_timedwait(&g_test_cv, &g_test_mu, &ts) == ETIMEDOUT)
        {
            pthread_mutex_unlock(&g_test_mu);
            return false;
        }
    }
    pthread_mutex_unlock(&g_test_mu);
    return true;
}

static bool pred_in_serialize(void) { return g_in_serialize; }
static bool pred_fold_ran(void) { return g_fold_calls > 0; }

/* TEST 1 (RED before fix, GREEN after fix):
 * While checkpoint is blocked inside cuvs_cagra_serialize, page_fold_thread
 * must still run page_fold_run and invoke cuvs_cagra_fold_reuse_with_yield.
 */
static void
test_fold_runs_while_checkpoint_blocked(void)
{
    char tmp[] = "/tmp/ckpt-thr-t1-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL, "mkdtemp t1");
    reset_globals(tmp);

    /* Register an entry eligible for BOTH checkpoint (saved_head.graph_nonce==0)
     * and fold (overlay.covered_upto > folded). Supply 4 live vectors in overlay. */
    PageCagraGraph *e = make_page_entry(tmp, 5, 100, 0x1111, 0x2222, 64, 0);
    e->overlay = (CuvsPageOverlay) {0};
    cuvs_page_overlay_release(cuvs_page_overlay_start_boot(&e->overlay, 1, 0));
    CuvsPageOverlayRequest req = {
        .base = {.folded = 0, .tail = 4},
        .boot_id = 1, .from = 0, .positions = 4, .vector_rows = 4
    };
    size_t chunk_bytes = 4 * sizeof(CuvsPagePosition) + 4 * 4 * sizeof(float);
    CuvsPageOverlayChunk *chunk = NULL, *obsolete = NULL;
    CHECK(cuvs_page_overlay_alloc(&g_page_overlay_budget, &req, chunk_bytes, &chunk) == CUVS_STATUS_OK,
          "overlay alloc failed");
    float *vecs = (float *) (chunk->marks + 4);
    for (int i = 0; i < 4; ++i)
    {
        chunk->marks[i] = (CuvsPagePosition) {.block = (uint32_t)(i + 1), .state = CUVS_PAGE_POSITION_VECTOR};
        for (int d = 0; d < 4; ++d)
            vecs[i * 4 + d] = (float)(i + 1);
    }
    CHECK(cuvs_page_overlay_supply(&e->overlay, &req, &chunk, &obsolete) == CUVS_STATUS_OK,
          "overlay supply failed");
    cuvs_page_overlay_release(chunk);
    cuvs_page_overlay_release(obsolete);

    pthread_mutex_lock(&g_index_mutex);
    e->next = g_page_graphs;
    g_page_graphs = e;
    g_n_page_graphs = 1;
    g_page_graph_bytes[0] = e->bytes;
    pthread_mutex_unlock(&g_index_mutex);

    pthread_mutex_lock(&g_test_mu);
    g_block_serialize = true;
    g_release_serialize = false;
    pthread_mutex_unlock(&g_test_mu);

    pthread_t fold_tid, ckpt_tid;
    CHECK(pthread_create(&ckpt_tid, NULL, page_checkpoint_thread, (void *)(intptr_t)0) == 0,
          "spawn page_checkpoint_thread");

    CHECK(wait_cond_until(pred_in_serialize, 3000),
          "checkpoint did not enter cuvs_cagra_serialize");

    /* Spawn page_fold_thread ONLY AFTER checkpoint is confirmed blocked in
     * cuvs_cagra_serialize so fold_ran proves concurrent progress during serialize. */
    CHECK(pthread_create(&fold_tid, NULL, page_fold_thread, (void *)(intptr_t)0) == 0,
          "spawn page_fold_thread");

    /* While checkpoint is still blocked in serialize, fold MUST run within 1.5s. */
    bool fold_ran = wait_cond_until(pred_fold_ran, 1500);

    /* Release checkpoint and shut down cleanly before asserting. */
    g_shutdown = 1;
    pthread_mutex_lock(&g_test_mu);
    g_release_serialize = true;
    pthread_cond_broadcast(&g_test_cv);
    pthread_mutex_unlock(&g_test_mu);

    pthread_join(fold_tid, NULL);
    pthread_join(ckpt_tid, NULL);

    CHECK(fold_ran, "RED: page_fold_run was blocked while page_checkpoint_run was in cuvs_cagra_serialize");
    CHECK(e->saved_head.graph_nonce == 0x2222 && e->saved_head.n_slots == 64,
          "saved_head was not updated after checkpoint completed");

    clear_registry();
    printf("PASS test_fold_runs_while_checkpoint_blocked\n");
}

/* TEST 2: saved_head snapshot rule when fold ACK advances lineage during checkpoint,
 * plus source->fold_pins keeps retired source alive until checkpoint finishes. */
static void
test_saved_head_advances_and_pin_lifetime(void)
{
    char tmp[] = "/tmp/ckpt-thr-t2-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL, "mkdtemp t2");
    reset_globals(tmp);

    PageCagraGraph *src = make_page_entry(tmp, 5, 200, 0xaaaa, 0x1001, 64, 0);
    src->saved_head = (CuvsPageRecoveryHead) {.graph_nonce = 0x1000, .n_slots = 32};
    src->saved_at_us = 1; /* force interval expiry */
    pthread_mutex_lock(&g_index_mutex);
    src->next = g_page_graphs;
    g_page_graphs = src;
    g_n_page_graphs = 1;
    g_page_graph_bytes[0] = src->bytes;
    pthread_mutex_unlock(&g_index_mutex);

    pthread_mutex_lock(&g_test_mu);
    g_block_serialize = true;
    g_release_serialize = false;
    pthread_mutex_unlock(&g_test_mu);

    pthread_t ckpt_tid;
    CHECK(pthread_create(&ckpt_tid, NULL, page_checkpoint_thread, (void *)(intptr_t)0) == 0,
          "spawn ckpt_tid");
    CHECK(wait_cond_until(pred_in_serialize, 3000), "ckpt did not enter serialize");

    /* Simulate fold ACK advancing the same lineage while checkpoint is in flight:
     * replace src in g_page_graphs with newer gen (n_slots=96, graph_nonce=0x1002)
     * inheriting saved_head={0x1000, 32}, and retire src. */
    PageCagraGraph *newer = make_page_entry(tmp, 5, 200, 0xaaaa, 0x1002, 96, 32);
    newer->saved_head = src->saved_head;
    newer->saved_at_us = src->saved_at_us;
    pthread_mutex_lock(&g_index_mutex);
    g_page_graphs = newer;
    retire_page_graph_locked(src, true);
    /* Because checkpoint holds fold_pins > 0, src must NOT be freed yet! */
    pthread_mutex_lock(&g_test_mu);
    int frees_while_pinned = g_free_calls;
    pthread_mutex_unlock(&g_test_mu);
    pthread_mutex_unlock(&g_index_mutex);
    CHECK(frees_while_pinned == 0, "retired source was freed while checkpoint still held fold_pins");

    /* Release checkpoint and stop worker. */
    g_shutdown = 1;
    pthread_mutex_lock(&g_test_mu);
    g_release_serialize = true;
    pthread_cond_broadcast(&g_test_cv);
    pthread_mutex_unlock(&g_test_mu);
    pthread_join(ckpt_tid, NULL);

    /* Checkpoint must have updated newer->saved_head to {0x1001, 64} and freed retired src. */
    CHECK(newer->saved_head.graph_nonce == 0x1001 && newer->saved_head.n_slots == 64,
          "newer generation did not receive saved_head update from in-flight checkpoint");
    CHECK(g_free_calls >= 1, "retired source was not freed on checkpoint unpin");

    clear_registry();
    printf("PASS test_saved_head_advances_and_pin_lifetime\n");
}

/* TEST 3: Concurrent DROP / REINDEX serialization via scope->gate + retired skip. */
static void
test_drop_and_reindex_serialization(void)
{
    char tmp[] = "/tmp/ckpt-thr-t3-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL, "mkdtemp t3");
    reset_globals(tmp);

    /* Hold scope->gate before checkpoint runs, retire the entry (simulating DROP/REINDEX),
     * then release scope->gate -> checkpoint must skip serialize and write 0 files. */
    PageCagraGraph *src = make_page_entry(tmp, 5, 300, 0xbbbb, 0x2001, 64, 0);
    pthread_mutex_lock(&g_index_mutex);
    src->next = g_page_graphs;
    g_page_graphs = src;
    g_n_page_graphs = 1;
    g_page_graph_bytes[0] = src->bytes;
    pthread_mutex_unlock(&g_index_mutex);

    PageStorageScope *scope = page_storage_get(5, 300);
    CHECK(scope != NULL, "page_storage_get");
    pthread_mutex_lock(&scope->gate);

    pthread_t ckpt_tid;
    CHECK(pthread_create(&ckpt_tid, NULL, page_checkpoint_thread, (void *)(intptr_t)0) == 0,
          "spawn ckpt_tid");
    /* Wait until checkpoint pins src and blocks on scope->gate. */
    for (int i = 0; i < 200; ++i)
    {
        pthread_mutex_lock(&g_index_mutex);
        bool pinned = src->fold_pins > 0;
        pthread_mutex_unlock(&g_index_mutex);
        if (pinned) break;
        usleep(10000);
    }
    pthread_mutex_lock(&g_index_mutex);
    CHECK(src->fold_pins > 0, "checkpoint did not pin src before blocking on scope->gate");
    g_page_graphs = NULL;
    g_n_page_graphs = 0;
    retire_page_graph_locked(src, true);
    pthread_mutex_unlock(&g_index_mutex);

    g_shutdown = 1;
    pthread_mutex_unlock(&scope->gate);
    page_storage_put(scope);
    pthread_join(ckpt_tid, NULL);

    CHECK(g_serialize_calls == 0, "retired entry should not be serialized after DROP/REINDEX");
    CHECK(g_free_calls >= 1, "retired entry was not freed after unpin");

    clear_registry();
    printf("PASS test_drop_and_reindex_serialization\n");
}

/* TEST 4: Crash-cut staging directory cleanup (reap_page_checkpoint_staging)
 * preserves prior committed checkpoint and removes leftover .save-XXXXXX. */
static void
test_crash_cut_staging_reap(void)
{
    char tmp[] = "/tmp/ckpt-thr-t4-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL, "mkdtemp t4");
    reset_globals(tmp);

    /* Commit a valid checkpoint first. */
    PageCagraGraph *src = make_page_entry(tmp, 5, 400, 0xcccc, 0x3001, 64, 0);
    pthread_mutex_lock(&g_index_mutex);
    src->next = g_page_graphs;
    g_page_graphs = src;
    g_n_page_graphs = 1;
    g_page_graph_bytes[0] = src->bytes;
    pthread_mutex_unlock(&g_index_mutex);

    page_checkpoint_run(0);
    CHECK(src->saved_head.graph_nonce == 0x3001, "initial checkpoint did not commit");

    /* Simulate a crash-cut leaving a .save-AbCd12 staging dir with partial index.cagra. */
    char inc_dir[512], stage_dir[576], partial[640];
    snprintf(inc_dir, sizeof(inc_dir), "%s/5_400/%016llx", tmp, (unsigned long long) 0xcccc);
    snprintf(stage_dir, sizeof(stage_dir), "%s/.save-AbCd12", inc_dir);
    CHECK(mkdir(stage_dir, 0700) == 0, "mkdir staging");
    snprintf(partial, sizeof(partial), "%s/index.cagra", stage_dir);
    int fd = open(partial, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && write(fd, "partial", 7) == 7 && close(fd) == 0, "write partial");

    int inc_fd = open(inc_dir, O_RDONLY | O_DIRECTORY);
    CHECK(inc_fd >= 0, "open inc_dir");
    CHECK(reap_page_checkpoint_staging(inc_fd, ".save-AbCd12"), "reap_page_checkpoint_staging failed");
    close(inc_fd);

    struct stat st;
    CHECK(lstat(stage_dir, &st) != 0 && errno == ENOENT, "staging dir still exists after reap");
    char committed[640];
    snprintf(committed, sizeof(committed), "%s/%016llx/manifest", inc_dir, (unsigned long long) 0x3001);
    CHECK(lstat(committed, &st) == 0 && S_ISREG(st.st_mode), "prior committed checkpoint damaged");

    clear_registry();
    printf("PASS test_crash_cut_staging_reap\n");
}

static void *
delayed_release_worker(void *arg)
{
    (void) arg;
    usleep(100000);
    pthread_mutex_lock(&g_test_mu);
    g_release_serialize = true;
    pthread_cond_broadcast(&g_test_cv);
    pthread_mutex_unlock(&g_test_mu);
    return NULL;
}

/* TEST 5: Graceful shutdown joins an in-flight page_checkpoint_thread via shutdown_join. */
static void
test_shutdown_join_checkpoint_thread(void)
{
    char tmp[] = "/tmp/ckpt-thr-t5-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL, "mkdtemp t5");
    reset_globals(tmp);

    PageCagraGraph *src = make_page_entry(tmp, 5, 500, 0xdddd, 0x4001, 64, 0);
    pthread_mutex_lock(&g_index_mutex);
    src->next = g_page_graphs;
    g_page_graphs = src;
    g_n_page_graphs = 1;
    g_page_graph_bytes[0] = src->bytes;
    pthread_mutex_unlock(&g_index_mutex);

    pthread_mutex_lock(&g_test_mu);
    g_block_serialize = true;
    g_release_serialize = false;
    pthread_mutex_unlock(&g_test_mu);

    CHECK(pthread_create(&g_checkpoint_threads[0], NULL, page_checkpoint_thread, (void *)(intptr_t)0) == 0,
          "spawn g_checkpoint_threads[0]");
    g_checkpoint_thread_started[0] = true;
    CHECK(wait_cond_until(pred_in_serialize, 3000), "ckpt did not enter serialize for shutdown test");

    /* Signal shutdown while checkpoint is active, release after 100ms, join via shutdown_join. */
    g_shutdown = 1;
    pthread_t releaser;
    CHECK(pthread_create(&releaser, NULL, delayed_release_worker, NULL) == 0, "spawn releaser");
    uint64_t deadline = shutdown_deadline(5);
    shutdown_join(g_checkpoint_threads[0], deadline, "page checkpoint worker");
    g_checkpoint_thread_started[0] = false;
    pthread_join(releaser, NULL);

    CHECK(src->saved_head.graph_nonce == 0x4001, "checkpoint did not finish cleanly before shutdown_join returned");
    clear_registry();
    printf("PASS test_shutdown_join_checkpoint_thread\n");
}

int
main(void)
{
    test_fold_runs_while_checkpoint_blocked();
    test_saved_head_advances_and_pin_lifetime();
    test_drop_and_reindex_serialization();
    test_crash_cut_staging_reap();
    test_shutdown_join_checkpoint_thread();
    printf("ALL page checkpoint thread tests PASSED\n");
    return 0;
}
