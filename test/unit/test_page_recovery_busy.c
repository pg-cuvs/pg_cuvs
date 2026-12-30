/* Unit tests for page recovery GPU busy vs capacity distinction, status view
 * reporting, broadcast wake latency, scope gate release, and overlay budget
 * deferral during wait.
 *
 * Exercises the real daemon page recovery device classifier and
 * install_page_recovery() wait/defer paths under PGCUVS_CPU_SHIM:
 *   1. page_recovery_device_status_locked() classification (recovery_busy,
 *      build_busy, genuine no_capacity, statically oversized during busy,
 *      limit==0 physical VRAM exhaustion during busy, and multi-GPU selection).
 *   2. install_page_recovery() waits when g_page_recovery_active[0]=true,
 *      wakes promptly via condvar broadcast (< 25 ms after release), succeeds,
 *      and clears transient status.
 *   3. install_page_recovery() waits when g_pending_build_vram[0]>0, wakes
 *      promptly via release_build_vram() broadcast, and succeeds.
 *   4. Sustained recovery occupancy past CUVS_TEST_PAGE_RECOVERY_WAIT_MS
 *      defers with CUVS_STATUS_PAGE_RECOVERY_BUSY, logs reason=recovery_busy,
 *      and surfaces last_status=page_recovery_busy in handle_stats().
 *   5. Genuine VRAM exhaustion fails fast with CUVS_STATUS_OOM_FALLBACK,
 *      logs reason=no_capacity, and surfaces last_status=oom_fallback in
 *      handle_stats().
 *   6. Shutdown wakes a waiting install_page_recovery() promptly without
 *      leaking g_page_recovery_owners or leaving a stale loading status row.
 *   7. Waiting install_page_recovery() does NOT hold scope->gate (same-index
 *      rebuild can acquire gate and release pending_build_vram without waiting).
 *   8. Waiting proxy install_page_recovery() does NOT charge host overlay
 *      budget (g_page_overlay_budget.used == 0 while waiting).
 */
#define _GNU_SOURCE
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main

#include <sys/socket.h>

#define CHECK(cond, msg) \
    do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", (msg)); exit(1); } } while (0)

#ifdef CUVS_CAGRA_FOLD_ENABLED
int
cuvs_cagra_fold_shape(CuvsCagraIndex source, CuvsCagraFoldShape *shape)
{
    (void) source;
    if (!shape)
        return -1;
    shape->rows = 64;
    shape->dim = 4;
    shape->stride = 4;
    shape->degree = 32;
    return 0;
}

CuvsCagraFoldStatus
cuvs_cagra_fold_reuse_with_yield(CuvsCagraIndex source, const float *new_vectors,
                                 int64_t n_new, int dim, int device_id, CuvsCagraIndex *result,
                                 const CuvsCagraFoldControl *control)
{
    (void) source; (void) new_vectors; (void) n_new; (void) dim; (void) device_id; (void) control;
    if (result) *result = NULL;
    return CUVS_CAGRA_FOLD_UNAVAILABLE;
}
#endif

typedef struct LogCapture {
    int saved_fd;
    int tmp_fd;
} LogCapture;

static void
log_capture_begin(LogCapture *cap)
{
    char tmpl[] = "/tmp/pgcuvs-rec-log-XXXXXX";
    fflush(stderr);
    cap->saved_fd = dup(STDERR_FILENO);
    CHECK(cap->saved_fd >= 0, "dup stderr");
    cap->tmp_fd = mkstemp(tmpl);
    CHECK(cap->tmp_fd >= 0, "mkstemp stderr capture");
    unlink(tmpl);
    CHECK(dup2(cap->tmp_fd, STDERR_FILENO) >= 0, "dup2 stderr capture");
}

static void
log_capture_end(LogCapture *cap, char *buf, size_t cap_bytes)
{
    fflush(stderr);
    CHECK(dup2(cap->saved_fd, STDERR_FILENO) >= 0, "restore stderr");
    close(cap->saved_fd);
    lseek(cap->tmp_fd, 0, SEEK_SET);
    ssize_t n = read(cap->tmp_fd, buf, cap_bytes - 1);
    close(cap->tmp_fd);
    buf[n > 0 ? (size_t)n : 0] = '\0';
}

static void
reset_daemon_state(int n_gpus, size_t vram_per_gpu)
{
    pthread_mutex_lock(&g_index_mutex);
    while (g_page_graphs)
    {
        PageCagraGraph *e = g_page_graphs;
        g_page_graphs = e->next;
        if (e->proxy_rows)
            cuvs_page_overlay_release(e->proxy_rows);
        if (e->handle)
            cuvs_cagra_free(e->handle, e->gpu);
        free(e);
    }
    memset(g_page_recovery_status, 0, sizeof(g_page_recovery_status));
    g_page_recovery_status_seq = 0;
    g_n_page_graphs = 0;
    g_n_indexes = 0;
    g_max_indexes = 16;
    g_n_gpus = n_gpus;
    g_n_allowed_gpus = 0;
    g_shutdown = 0;
    g_page_recovery_owners = 0;
    g_peer_uid = geteuid();
    g_page_overlay_budget.limit = (size_t) 16 * 1024 * 1024;
    g_page_overlay_budget.used = 0;
    for (int d = 0; d < CUVS_MAX_GPUS; ++d)
    {
        g_max_vram_per_gpu[d] = (d < n_gpus) ? vram_per_gpu : 0;
        g_page_graph_bytes[d] = 0;
        g_pending_build_vram[d] = 0;
        g_pending_build_count[d] = 0;
        g_pending_rmm_build_vram[d] = 0;
        g_page_recovery_active[d] = false;
        g_rmm_pool_limits[d] = 0;
        g_legacy_graph_reserved[d] = 0;
        cuvs_free_vram(d);
    }
    pthread_mutex_unlock(&g_index_mutex);
}

static int
make_corpus_fd(uint64_t rows, uint32_t dim)
{
    char tmpl[] = "/tmp/pgcuvs-rec-corpus-XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(fd >= 0, "mkstemp corpus");
    unlink(tmpl);
    size_t n = (size_t)rows * dim;
    float *buf = calloc(n, sizeof(float));
    CHECK(buf != NULL, "calloc corpus");
    for (uint64_t i = 0; i < rows; ++i)
        buf[i * dim] = (float)(i + 1);
    size_t bytes = n * sizeof(float);
    ssize_t w = write(fd, buf, bytes);
    free(buf);
    CHECK(w == (ssize_t)bytes, "write corpus");
    return fd;
}

typedef struct {
    int peer_fd;
    int grants_completed;
} GrantPeer;

static void *
grant_peer_thread(void *arg)
{
    GrantPeer *p = arg;
    CuvsReplyHeader ready;
    CuvsPageRecoveryOffer offer;
    if (recv_all(p->peer_fd, &ready, sizeof(ready)) == 0 &&
        ready.status == CUVS_STATUS_OK && ready.n_results == 1 &&
        recv_all(p->peer_fd, &offer, sizeof(offer)) == 0 &&
        send_all(p->peer_fd, &offer, sizeof(offer)) == 0)
        p->grants_completed++;
    return NULL;
}

typedef struct {
    int mode; /* 0 = recovery_finish_claim, 1 = release_build_vram, 2 = shutdown */
    int device;
    size_t claim;
    int delay_ms;
    uint64_t unblocked_at_us;
} UnblockArg;

static void *
unblock_thread(void *arg)
{
    UnblockArg *u = arg;
    usleep((useconds_t)u->delay_ms * 1000U);
    pthread_mutex_lock(&g_index_mutex);
    u->unblocked_at_us = admission_mono_us();
    if (u->mode == 0)
        page_recovery_finish_claim_locked(u->device, u->claim, 4096);
    else if (u->mode == 1)
        release_build_vram(u->claim, u->device);
    else
    {
        g_shutdown = 1;
        pthread_cond_broadcast(&g_page_recovery_finished);
    }
    pthread_mutex_unlock(&g_index_mutex);
    return NULL;
}

static bool
query_stats_one(uint32_t db_oid, uint32_t index_oid, CuvsIndexStats *out)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair stats");
    CuvsCmdFrame cmd = {.op = CUVS_OP_STATUS, .db_oid = db_oid, .index_oid = index_oid};
    handle_stats(sv[0], &cmd);
    shutdown(sv[0], SHUT_WR);

    CuvsReplyHeader hdr = {0};
    bool found = false;
    if (recv_all(sv[1], &hdr, sizeof(hdr)) == 0 && hdr.status == CUVS_STATUS_OK &&
        hdr.n_results >= 1)
    {
        CuvsIndexStats tmp;
        for (uint32_t i = 0; i < hdr.n_results; ++i)
        {
            CHECK(recv_all(sv[1], &tmp, sizeof(tmp)) == 0, "recv stats row");
            if (tmp.db_oid == db_oid && tmp.index_oid == index_oid)
            {
                *out = tmp;
                found = true;
            }
        }
    }
    close(sv[0]);
    close(sv[1]);
    return found;
}

static uint32_t
run_install_once(uint32_t db_oid, uint32_t index_oid, uint64_t nonce,
                 uint64_t *elapsed_ms_out, uint64_t *finish_us_out, int *grants_out)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
    GrantPeer peer = {.peer_fd = sv[1], .grants_completed = 0};
    pthread_t peer_tid;
    CHECK(pthread_create(&peer_tid, NULL, grant_peer_thread, &peer) == 0, "create peer thread");

    CuvsCmdFrame cmd = {
        .op = CUVS_OP_PAGE_RECOVERY, .db_oid = db_oid, .index_oid = index_oid,
        .dim = 4, .metric = CUVS_METRIC_L2,
        .graph_degree = 32, .intermediate_graph_degree = 64,
        .build_algo = 0,
    };
    CuvsPageRecoveryRequest req = {
        .length = sizeof(req),
        .operation = CUVS_PAGE_RECOVERY_INSTALL_AUTHORIZED,
        .system_identifier = 12345,
        .boot_id = 1,
        .index_nonce = nonce,
        .base_nonce = nonce + 1,
        .target = {.graph_nonce = nonce + 1, .n_slots = 64, .folded = 0},
        .build_xid = 500,
    };
    CuvsPageRecoveryAuthority auth = {
        .wal_lsn = 1, .database_oid = db_oid, .rel_number = index_oid,
    };
    int corpus_fd = make_corpus_fd(64, 4);

    uint64_t t0 = admission_mono_us();
    uint32_t st = install_page_recovery(sv[0], &cmd, "/tmp", &req, &auth, corpus_fd);
    uint64_t t1 = admission_mono_us();
    uint64_t elapsed_ms = (t1 - t0) / 1000ULL;

    shutdown(sv[0], SHUT_RDWR);
    close(sv[0]);
    pthread_join(peer_tid, NULL);
    close(sv[1]);
    close(corpus_fd);

    if (elapsed_ms_out)
        *elapsed_ms_out = elapsed_ms;
    if (finish_us_out)
        *finish_us_out = t1;
    if (grants_out)
        *grants_out = peer.grants_completed;
    return st;
}

static void
wait_for_loading_status(uint32_t db_oid, uint32_t index_oid)
{
    for (int i = 0; i < 400; ++i)
    {
        bool waiting = false;
        pthread_mutex_lock(&g_index_mutex);
        for (int s = 0; s < CUVS_PAGE_RECOVERY_STATUS_SLOTS; ++s)
            if (g_page_recovery_status[s].valid &&
                g_page_recovery_status[s].db_oid == db_oid &&
                g_page_recovery_status[s].index_oid == index_oid &&
                g_page_recovery_status[s].warmup_state == WARMUP_LOADING)
                waiting = true;
        pthread_mutex_unlock(&g_index_mutex);
        if (waiting)
            return;
        usleep(5000);
    }
    CHECK(false, "timed out waiting for install_page_recovery to enter wait loop");
}

static void
test_device_status_classification(void)
{
    bool rec_busy = false, bld_busy = false;
    int dev;

    reset_daemon_state(1, 1024 * 1024); /* 1 MiB budget */
    pthread_mutex_lock(&g_index_mutex);

    /* Free GPU fits 256 KiB */
    dev = page_recovery_device_status_locked(256 * 1024, &rec_busy, &bld_busy);
    CHECK(dev == 0 && !rec_busy && !bld_busy, "free GPU should be selected immediately");

    /* Active recovery on GPU 0 with headroom -> recovery_busy */
    page_recovery_reserve_locked(0, 256 * 1024);
    dev = page_recovery_device_status_locked(256 * 1024, &rec_busy, &bld_busy);
    CHECK(dev < 0 && rec_busy && !bld_busy, "active recovery should classify as recovery_busy");

    /* Oversized request during active recovery -> still no_capacity (not busy!) */
    dev = page_recovery_device_status_locked(2 * 1024 * 1024, &rec_busy, &bld_busy);
    CHECK(dev < 0 && !rec_busy && !bld_busy, "oversized request during recovery must classify as no_capacity");

    /* Finish recovery, start build-only claim -> build_busy */
    page_recovery_finish_claim_locked(0, 256 * 1024, 0);
    reserve_build_vram(256 * 1024, 0);
    dev = page_recovery_device_status_locked(256 * 1024, &rec_busy, &bld_busy);
    CHECK(dev < 0 && !rec_busy && bld_busy, "pending build should classify as build_busy");
    release_build_vram(256 * 1024, 0);

    /* Genuine capacity exhaustion (resident fills budget) -> no_capacity */
    g_page_graph_bytes[0] = 900 * 1024;
    dev = page_recovery_device_status_locked(256 * 1024, &rec_busy, &bld_busy);
    CHECK(dev < 0 && !rec_busy && !bld_busy, "full resident VRAM should classify as no_capacity");
    pthread_mutex_unlock(&g_index_mutex);

    /* Unlimited daemon budget (limit==0) but low physical free VRAM during active recovery -> no_capacity */
    reset_daemon_state(1, 0);
    pthread_mutex_lock(&g_index_mutex);
    cuvs_eat_vram(1024, 0);
    page_recovery_reserve_locked(0, 4096);
    dev = page_recovery_device_status_locked(256 * 1024, &rec_busy, &bld_busy);
    CHECK(dev < 0 && !rec_busy && !bld_busy,
          "limit==0 with insufficient physical free VRAM must classify as no_capacity, not busy");
    page_recovery_finish_claim_locked(0, 4096, 0);
    cuvs_free_vram(0);
    pthread_mutex_unlock(&g_index_mutex);

    /* Multi-GPU: GPU 0 busy, GPU 1 free -> select GPU 1 immediately */
    reset_daemon_state(2, 1024 * 1024);
    pthread_mutex_lock(&g_index_mutex);
    page_recovery_reserve_locked(0, 256 * 1024);
    dev = page_recovery_device_status_locked(256 * 1024, &rec_busy, &bld_busy);
    CHECK(dev == 1 && !rec_busy && !bld_busy, "free GPU 1 should be chosen without waiting on busy GPU 0");
    page_recovery_finish_claim_locked(0, 256 * 1024, 0);
    pthread_mutex_unlock(&g_index_mutex);

    puts("PASS test_device_status_classification");
}

static void
test_install_waits_for_recovery_busy(void)
{
    reset_daemon_state(1, (size_t)16 * 1024 * 1024 * 1024ULL);
    setenv("CUVS_TEST_PAGE_RECOVERY_WAIT_MS", "3000", 1);

    const size_t claim = 1024 * 1024;
    pthread_mutex_lock(&g_index_mutex);
    page_recovery_reserve_locked(0, claim);
    pthread_mutex_unlock(&g_index_mutex);

    /* 20 ms sits well inside the 50 ms poll slice so waking quickly proves
     * pthread_cond_broadcast() rather than timer polling. */
    UnblockArg u = {.mode = 0, .device = 0, .claim = claim, .delay_ms = 20};
    pthread_t tid;
    CHECK(pthread_create(&tid, NULL, unblock_thread, &u) == 0, "create unblock thread");

    LogCapture cap;
    char logs[4096];
    uint64_t elapsed_ms = 0, finish_us = 0;
    int grants = 0;
    log_capture_begin(&cap);
    uint32_t st = run_install_once(100, 2002, 0x2002ULL, &elapsed_ms, &finish_us, &grants);
    log_capture_end(&cap, logs, sizeof(logs));
    pthread_join(tid, NULL);

    uint64_t wake_ms = (finish_us > u.unblocked_at_us) ? (finish_us - u.unblocked_at_us) / 1000ULL : 0;
    CHECK(st == CUVS_STATUS_OK, "install_page_recovery must wait and succeed after recovery releases GPU");
    CHECK(grants == 1, "expected 1 grant completion");
    CHECK(elapsed_ms >= 15, "install_page_recovery returned before recovery released");
    CHECK(wake_ms < 25, "install_page_recovery waited for poll timer instead of waking on broadcast");
    CHECK(strstr(logs, "[page_recovery_wait]") && strstr(logs, "reason=recovery_busy"),
          "missing [page_recovery_wait] reason=recovery_busy log");
    CHECK(strstr(logs, "no_capacity=1") == NULL, "must not log false no_capacity=1 on recovery_busy");

    CuvsIndexStats row = {0};
    CHECK(query_stats_one(100, 2002, &row) && row.resident == 1 && row.last_status == CUVS_STATUS_OK,
          "stats row after successful wait must be resident with ok status");
    printf("PASS test_install_waits_for_recovery_busy (elapsed_ms=%llu wake_ms=%llu)\n",
           (unsigned long long)elapsed_ms, (unsigned long long)wake_ms);
}

static void
test_install_waits_for_build_busy(void)
{
    reset_daemon_state(1, (size_t)16 * 1024 * 1024 * 1024ULL);
    setenv("CUVS_TEST_PAGE_RECOVERY_WAIT_MS", "3000", 1);

    const size_t claim = 1024 * 1024;
    pthread_mutex_lock(&g_index_mutex);
    reserve_build_vram(claim, 0);
    pthread_mutex_unlock(&g_index_mutex);

    UnblockArg u = {.mode = 1, .device = 0, .claim = claim, .delay_ms = 20};
    pthread_t tid;
    CHECK(pthread_create(&tid, NULL, unblock_thread, &u) == 0, "create build unblock thread");

    LogCapture cap;
    char logs[4096];
    uint64_t elapsed_ms = 0, finish_us = 0;
    int grants = 0;
    log_capture_begin(&cap);
    uint32_t st = run_install_once(100, 2003, 0x2003ULL, &elapsed_ms, &finish_us, &grants);
    log_capture_end(&cap, logs, sizeof(logs));
    pthread_join(tid, NULL);

    uint64_t wake_ms = (finish_us > u.unblocked_at_us) ? (finish_us - u.unblocked_at_us) / 1000ULL : 0;
    CHECK(st == CUVS_STATUS_OK, "install_page_recovery must wait and succeed after build releases GPU");
    CHECK(grants == 1, "expected 1 grant completion");
    CHECK(elapsed_ms >= 15, "install_page_recovery returned before build released");
    CHECK(wake_ms < 25, "install_page_recovery waited for poll timer instead of waking on build release broadcast");
    CHECK(strstr(logs, "[page_recovery_wait]") && strstr(logs, "reason=build_busy"),
          "missing [page_recovery_wait] reason=build_busy log");
    CHECK(strstr(logs, "no_capacity=1") == NULL, "must not log false no_capacity=1 on build_busy");
    printf("PASS test_install_waits_for_build_busy (elapsed_ms=%llu wake_ms=%llu)\n",
           (unsigned long long)elapsed_ms, (unsigned long long)wake_ms);
}

static void
test_install_busy_timeout_distinguished_from_oom(void)
{
    reset_daemon_state(1, (size_t)16 * 1024 * 1024 * 1024ULL);
    setenv("CUVS_TEST_PAGE_RECOVERY_WAIT_MS", "90", 1);

    const size_t claim = 1024 * 1024;
    pthread_mutex_lock(&g_index_mutex);
    page_recovery_reserve_locked(0, claim);
    pthread_mutex_unlock(&g_index_mutex);

    LogCapture cap;
    char logs[4096];
    uint64_t elapsed_ms = 0;
    log_capture_begin(&cap);
    uint32_t st = run_install_once(100, 2004, 0x2004ULL, &elapsed_ms, NULL, NULL);
    log_capture_end(&cap, logs, sizeof(logs));

    pthread_mutex_lock(&g_index_mutex);
    page_recovery_finish_claim_locked(0, claim, 0);
    pthread_mutex_unlock(&g_index_mutex);

    CHECK(st == CUVS_STATUS_PAGE_RECOVERY_BUSY,
          "sustained recovery occupancy must return CUVS_STATUS_PAGE_RECOVERY_BUSY, not OOM_FALLBACK");
    CHECK(strcmp(cuvs_status_str((int)st), "page_recovery_busy") == 0,
          "cuvs_status_str mismatch for CUVS_STATUS_PAGE_RECOVERY_BUSY");
    CHECK(strstr(logs, "[page_recovery_defer]") &&
          strstr(logs, "no_capacity=0 recovery_busy=1 build_busy=0 reason=recovery_busy"),
          "missing distinguished recovery_busy defer log");

    CuvsIndexStats row = {0};
    CHECK(query_stats_one(100, 2004, &row), "expected non-resident stats row after busy defer");
    CHECK(row.resident == 0 && row.page_format == 1 &&
          row.last_status == CUVS_STATUS_PAGE_RECOVERY_BUSY &&
          strstr(row.last_error, "recovery_busy") != NULL,
          "stats row must report last_status=page_recovery_busy and recovery_busy detail");
    printf("PASS test_install_busy_timeout_distinguished_from_oom (elapsed_ms=%llu)\n",
           (unsigned long long)elapsed_ms);
}

static void
test_install_real_oom_fails_fast(void)
{
    reset_daemon_state(1, 4096); /* 4 KiB budget << ~97 KiB needed */
    setenv("CUVS_TEST_PAGE_RECOVERY_WAIT_MS", "5000", 1);

    LogCapture cap;
    char logs[4096];
    uint64_t elapsed_ms = 0;
    log_capture_begin(&cap);
    uint32_t st = run_install_once(100, 2005, 0x2005ULL, &elapsed_ms, NULL, NULL);
    log_capture_end(&cap, logs, sizeof(logs));

    CHECK(st == CUVS_STATUS_OOM_FALLBACK, "genuine capacity shortage must return CUVS_STATUS_OOM_FALLBACK");
    CHECK(elapsed_ms < 250, "genuine capacity shortage must fail fast without waiting");
    CHECK(strstr(logs, "[page_recovery_defer]") &&
          strstr(logs, "no_capacity=1 recovery_busy=0 build_busy=0 reason=no_capacity"),
          "missing no_capacity defer log");
    CHECK(strstr(logs, "[page_recovery_wait]") == NULL, "must not wait on genuine no_capacity");

    CuvsIndexStats row = {0};
    CHECK(query_stats_one(100, 2005, &row), "expected non-resident stats row after OOM defer");
    CHECK(row.resident == 0 && row.page_format == 1 &&
          row.last_status == CUVS_STATUS_OOM_FALLBACK &&
          strstr(row.last_error, "no_capacity") != NULL,
          "stats row must report last_status=oom_fallback and no_capacity detail");
    printf("PASS test_install_real_oom_fails_fast (elapsed_ms=%llu)\n",
           (unsigned long long)elapsed_ms);
}

static void
test_install_wait_wakes_on_shutdown(void)
{
    reset_daemon_state(1, (size_t)16 * 1024 * 1024 * 1024ULL);
    setenv("CUVS_TEST_PAGE_RECOVERY_WAIT_MS", "5000", 1);

    const size_t claim = 1024 * 1024;
    pthread_mutex_lock(&g_index_mutex);
    page_recovery_reserve_locked(0, claim);
    pthread_mutex_unlock(&g_index_mutex);

    UnblockArg u = {.mode = 2, .device = 0, .claim = 0, .delay_ms = 80};
    pthread_t tid;
    CHECK(pthread_create(&tid, NULL, unblock_thread, &u) == 0, "create shutdown thread");

    uint64_t elapsed_ms = 0;
    uint32_t st = run_install_once(100, 2006, 0x2006ULL, &elapsed_ms, NULL, NULL);
    pthread_join(tid, NULL);

    pthread_mutex_lock(&g_index_mutex);
    page_recovery_finish_claim_locked(0, claim, 0);
    unsigned owners = g_page_recovery_owners;
    g_shutdown = 0;
    pthread_mutex_unlock(&g_index_mutex);

    CHECK(st == CUVS_STATUS_ERROR, "shutdown during wait must abort cleanly with CUVS_STATUS_ERROR");
    CHECK(elapsed_ms < 500, "shutdown did not wake waiting recovery promptly");
    CHECK(owners == 0, "waiting recovery leaked g_page_recovery_owners");
    CuvsIndexStats row = {0};
    CHECK(!query_stats_one(100, 2006, &row), "shutdown abort must clear transient loading status row");
    printf("PASS test_install_wait_wakes_on_shutdown (elapsed_ms=%llu)\n",
           (unsigned long long)elapsed_ms);
}

typedef struct {
    uint32_t db_oid;
    uint32_t index_oid;
    uint64_t nonce;
    const char *root;
    bool proxy_restore;
    uint32_t status;
    uint64_t elapsed_ms;
} WaiterArg;

static void *
waiter_install_thread(void *arg)
{
    WaiterArg *w = arg;
    g_peer_uid = geteuid();
    if (!w->proxy_restore)
    {
        w->status = run_install_once(w->db_oid, w->index_oid, w->nonce, &w->elapsed_ms, NULL, NULL);
        return NULL;
    }
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair proxy");
    GrantPeer peer = {.peer_fd = sv[1], .grants_completed = 0};
    pthread_t peer_tid;
    CHECK(pthread_create(&peer_tid, NULL, grant_peer_thread, &peer) == 0, "create proxy peer");

    CuvsCmdFrame cmd = {
        .op = CUVS_OP_PAGE_RECOVERY, .db_oid = w->db_oid, .index_oid = w->index_oid,
        .dim = 4, .metric = CUVS_METRIC_L2,
        .graph_degree = 32, .intermediate_graph_degree = 64,
        .build_algo = 0,
    };
    CuvsPageRecoveryRequest req = {
        .length = sizeof(req),
        .operation = CUVS_PAGE_RECOVERY_INSTALL_AUTHORIZED,
        .system_identifier = 12345,
        .boot_id = 1,
        .index_nonce = w->nonce,
        .base_nonce = w->nonce + 1,
        .source = {.graph_nonce = w->nonce + 1, .n_slots = 64, .folded = 0},
        .target = {.graph_nonce = w->nonce + 2, .n_slots = 72, .folded = 8},
        .build_xid = 500,
    };
    CuvsPageRecoveryAuthority auth = {
        .wal_lsn = 2, .database_oid = w->db_oid, .rel_number = w->index_oid,
    };
    int corpus_fd = make_corpus_fd(8, 4);
    uint64_t t0 = admission_mono_us();
    w->status = install_page_recovery(sv[0], &cmd, w->root, &req, &auth, corpus_fd);
    w->elapsed_ms = (admission_mono_us() - t0) / 1000ULL;

    shutdown(sv[0], SHUT_RDWR);
    close(sv[0]);
    pthread_join(peer_tid, NULL);
    close(sv[1]);
    close(corpus_fd);
    return NULL;
}

static void
test_install_wait_releases_scope_gate(void)
{
    reset_daemon_state(1, (size_t)16 * 1024 * 1024 * 1024ULL);
    setenv("CUVS_TEST_PAGE_RECOVERY_WAIT_MS", "5000", 1);

    const size_t claim = 1024 * 1024;
    pthread_mutex_lock(&g_index_mutex);
    reserve_build_vram(claim, 0);
    pthread_mutex_unlock(&g_index_mutex);

    WaiterArg w = {.db_oid = 100, .index_oid = 2007, .nonce = 0x2007ULL, .proxy_restore = false};
    pthread_t tid;
    CHECK(pthread_create(&tid, NULL, waiter_install_thread, &w) == 0, "create gate waiter");

    wait_for_loading_status(100, 2007);

    /* Simulate same-index page_rebuild taking scope->gate while holding
     * pending_build_vram, then releasing build VRAM. */
    PageStorageScope *scope = page_storage_get(100, 2007);
    CHECK(scope != NULL, "page_storage_get");
    int trylock_rc = pthread_mutex_trylock(&scope->gate);
    CHECK(trylock_rc == 0, "waiting install_page_recovery must NOT hold scope->gate");
    pthread_mutex_unlock(&scope->gate);
    page_storage_put(scope);

    pthread_mutex_lock(&g_index_mutex);
    release_build_vram(claim, 0);
    pthread_mutex_unlock(&g_index_mutex);

    pthread_join(tid, NULL);
    CHECK(w.status == CUVS_STATUS_OK, "waiter must succeed once same-index build releases VRAM");
    CHECK(w.elapsed_ms < 500, "waiter stalled instead of completing promptly after gate/VRAM release");
    printf("PASS test_install_wait_releases_scope_gate (elapsed_ms=%llu)\n",
           (unsigned long long)w.elapsed_ms);
}

#ifdef CUVS_CAGRA_FOLD_ENABLED
static void
test_install_wait_does_not_hold_overlay_budget(void)
{
    reset_daemon_state(1, (size_t)16 * 1024 * 1024 * 1024ULL);
    setenv("CUVS_TEST_PAGE_RECOVERY_WAIT_MS", "5000", 1);

    char root_tmpl[] = "/tmp/pgcuvs-rec-root-XXXXXX";
    char *root = mkdtemp(root_tmpl);
    CHECK(root != NULL, "mkdtemp checkpoint root");

    /* Persist a valid 64-row base checkpoint so proxy restore (64 -> 72 slots)
     * exercises the restore + overlay allocation path. */
    float vecs[64 * 4] = {0};
    for (int i = 0; i < 64; ++i)
        vecs[i * 4] = (float)(i + 1);
    CuvsCagraIndex base = cuvs_cagra_build(vecs, 64, 4, CUVS_METRIC_L2, 32, 64, 0, 0, 0, NULL);
    CHECK(base != NULL, "build base graph for checkpoint");

    CuvsCmdFrame pcmd = {.db_oid = 100, .index_oid = 2008, .dim = 4, .metric = CUVS_METRIC_L2};
    CuvsPageManifest manifest = {
        .system_identifier = 12345,
        .index_nonce = 0x2008ULL,
        .base_nonce = 0x2009ULL,
        .build_xid = 500,
        .head = {.graph_nonce = 0x2009ULL, .n_slots = 64, .folded = 0},
        .db_oid = 100,
        .index_oid = 2008,
        .dim = 4,
        .metric = CUVS_METRIC_L2,
    };
    CHECK(persist_page_checkpoint(&pcmd, root, base, 0, &manifest, false) == 0,
          "persist_page_checkpoint for proxy wait test");
    cuvs_cagra_free(base, 0);

    const size_t claim = 1024 * 1024;
    pthread_mutex_lock(&g_index_mutex);
    page_recovery_reserve_locked(0, claim);
    pthread_mutex_unlock(&g_index_mutex);

    WaiterArg w = {
        .db_oid = 100, .index_oid = 2008, .nonce = 0x2008ULL,
        .root = root, .proxy_restore = true,
    };
    pthread_t tid;
    CHECK(pthread_create(&tid, NULL, waiter_install_thread, &w) == 0, "create proxy waiter");

    wait_for_loading_status(100, 2008);

    size_t used_while_waiting = __atomic_load_n(&g_page_overlay_budget.used, __ATOMIC_SEQ_CST);
    CHECK(used_while_waiting == 0,
          "waiting proxy install_page_recovery must NOT charge host overlay budget");

    PageStorageScope *scope = page_storage_get(100, 2008);
    CHECK(scope != NULL, "page_storage_get proxy");
    CHECK(pthread_mutex_trylock(&scope->gate) == 0,
          "waiting proxy install_page_recovery must NOT hold scope->gate");
    pthread_mutex_unlock(&scope->gate);
    page_storage_put(scope);

    pthread_mutex_lock(&g_index_mutex);
    page_recovery_finish_claim_locked(0, claim, 0);
    pthread_mutex_unlock(&g_index_mutex);

    pthread_join(tid, NULL);
    CHECK(w.status == CUVS_STATUS_OK, "proxy waiter must succeed after recovery releases GPU");
    size_t used_after = __atomic_load_n(&g_page_overlay_budget.used, __ATOMIC_SEQ_CST);
    CHECK(used_after > 0, "registered proxy graph should charge overlay budget only after GPU claim");

    /* Clean up temp checkpoint tree */
    int rootfd = open(root, O_RDONLY | O_DIRECTORY);
    if (rootfd >= 0)
    {
        remove_page_tree_at(rootfd, "100_2008");
        close(rootfd);
    }
    rmdir(root);
    printf("PASS test_install_wait_does_not_hold_overlay_budget (used_waiting=%zu used_after=%zu elapsed_ms=%llu)\n",
           used_while_waiting, used_after, (unsigned long long)w.elapsed_ms);
}
#endif

int
main(void)
{
    test_device_status_classification();
    test_install_waits_for_recovery_busy();
    test_install_waits_for_build_busy();
    test_install_busy_timeout_distinguished_from_oom();
    test_install_real_oom_fails_fast();
    test_install_wait_wakes_on_shutdown();
    test_install_wait_releases_scope_gate();
#ifdef CUVS_CAGRA_FOLD_ENABLED
    test_install_wait_does_not_hold_overlay_budget();
#endif
    reset_daemon_state(1, (size_t)16 * 1024 * 1024 * 1024ULL);
    puts("PASS test_page_recovery_busy (8/8)");
    return 0;
}
