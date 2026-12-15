/* WBS 1.4.7 unit tests for page recovery GPU busy vs capacity distinction.
 *
 * Exercises the real daemon page recovery device classifier and
 * install_page_recovery() wait/defer paths under PGCUVS_CPU_SHIM:
 *   1. page_recovery_device_status_locked() classification (recovery_busy,
 *      build_busy, genuine no_capacity, statically oversized during busy,
 *      and multi-GPU free-device selection without waiting).
 *   2. install_page_recovery() waits when g_page_recovery_active[0]=true with
 *      ample headroom, wakes on page_recovery_finish_claim_locked(), and
 *      succeeds (CUVS_STATUS_OK, [page_recovery_wait] reason=recovery_busy,
 *      no false no_capacity=1).
 *   3. install_page_recovery() waits when g_pending_build_vram[0]>0, wakes on
 *      release_build_vram(), and succeeds ([page_recovery_wait] reason=build_busy).
 *   4. Sustained recovery occupancy past CUVS_TEST_PAGE_RECOVERY_WAIT_MS
 *      defers with CUVS_STATUS_PAGE_RECOVERY_BUSY and
 *      [page_recovery_defer] ... no_capacity=0 recovery_busy=1 build_busy=0 reason=recovery_busy.
 *   5. Genuine VRAM exhaustion fails fast (no wait) with CUVS_STATUS_OOM_FALLBACK
 *      and [page_recovery_defer] ... no_capacity=1 recovery_busy=0 build_busy=0 reason=no_capacity.
 *   6. Shutdown wakes a waiting install_page_recovery() promptly without
 *      leaking g_page_recovery_owners.
 */
#define _GNU_SOURCE
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main

#include <sys/socket.h>

#define CHECK(cond, msg) \
    do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", (msg)); exit(1); } } while (0)

typedef struct LogCapture {
    int saved_fd;
    int tmp_fd;
} LogCapture;

static void
log_capture_begin(LogCapture *cap)
{
    char tmpl[] = "/tmp/wbs147-log-XXXXXX";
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
        if (e->handle)
            cuvs_cagra_free(e->handle, e->gpu);
        free(e);
    }
    g_n_page_graphs = 0;
    g_n_indexes = 0;
    g_max_indexes = 16;
    g_n_gpus = n_gpus;
    g_n_allowed_gpus = 0;
    g_shutdown = 0;
    g_page_recovery_owners = 0;
    g_peer_uid = geteuid();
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
    }
    pthread_mutex_unlock(&g_index_mutex);
}

static int
make_corpus_fd(uint64_t rows, uint32_t dim)
{
    char tmpl[] = "/tmp/wbs147-corpus-XXXXXX";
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
} UnblockArg;

static void *
unblock_thread(void *arg)
{
    UnblockArg *u = arg;
    usleep((useconds_t)u->delay_ms * 1000U);
    pthread_mutex_lock(&g_index_mutex);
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

static uint32_t
run_install_once(uint32_t db_oid, uint32_t index_oid, uint64_t nonce,
                 uint64_t *elapsed_ms_out, int *grants_out)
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
    uint64_t elapsed_ms = (admission_mono_us() - t0) / 1000ULL;

    shutdown(sv[0], SHUT_RDWR);
    close(sv[0]);
    pthread_join(peer_tid, NULL);
    close(sv[1]);
    close(corpus_fd);

    if (elapsed_ms_out)
        *elapsed_ms_out = elapsed_ms;
    if (grants_out)
        *grants_out = peer.grants_completed;
    return st;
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

    UnblockArg u = {.mode = 0, .device = 0, .claim = claim, .delay_ms = 120};
    pthread_t tid;
    CHECK(pthread_create(&tid, NULL, unblock_thread, &u) == 0, "create unblock thread");

    LogCapture cap;
    char logs[4096];
    uint64_t elapsed_ms = 0;
    int grants = 0;
    log_capture_begin(&cap);
    uint32_t st = run_install_once(100, 2002, 0x2002ULL, &elapsed_ms, &grants);
    log_capture_end(&cap, logs, sizeof(logs));
    pthread_join(tid, NULL);

    CHECK(st == CUVS_STATUS_OK, "install_page_recovery must wait and succeed after recovery releases GPU");
    CHECK(grants == 1, "expected 1 grant completion");
    CHECK(elapsed_ms >= 90, "install_page_recovery returned before recovery released");
    CHECK(strstr(logs, "[page_recovery_wait]") && strstr(logs, "reason=recovery_busy"),
          "missing [page_recovery_wait] reason=recovery_busy log");
    CHECK(strstr(logs, "no_capacity=1") == NULL, "must not log false no_capacity=1 on recovery_busy");
    printf("PASS test_install_waits_for_recovery_busy (elapsed_ms=%llu)\n",
           (unsigned long long)elapsed_ms);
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

    UnblockArg u = {.mode = 1, .device = 0, .claim = claim, .delay_ms = 120};
    pthread_t tid;
    CHECK(pthread_create(&tid, NULL, unblock_thread, &u) == 0, "create build unblock thread");

    LogCapture cap;
    char logs[4096];
    uint64_t elapsed_ms = 0;
    int grants = 0;
    log_capture_begin(&cap);
    uint32_t st = run_install_once(100, 2003, 0x2003ULL, &elapsed_ms, &grants);
    log_capture_end(&cap, logs, sizeof(logs));
    pthread_join(tid, NULL);

    CHECK(st == CUVS_STATUS_OK, "install_page_recovery must wait and succeed after build releases GPU");
    CHECK(grants == 1, "expected 1 grant completion");
    CHECK(elapsed_ms >= 90, "install_page_recovery returned before build released");
    CHECK(strstr(logs, "[page_recovery_wait]") && strstr(logs, "reason=build_busy"),
          "missing [page_recovery_wait] reason=build_busy log");
    CHECK(strstr(logs, "no_capacity=1") == NULL, "must not log false no_capacity=1 on build_busy");
    printf("PASS test_install_waits_for_build_busy (elapsed_ms=%llu)\n",
           (unsigned long long)elapsed_ms);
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
    uint32_t st = run_install_once(100, 2004, 0x2004ULL, &elapsed_ms, NULL);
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
    uint32_t st = run_install_once(100, 2005, 0x2005ULL, &elapsed_ms, NULL);
    log_capture_end(&cap, logs, sizeof(logs));

    CHECK(st == CUVS_STATUS_OOM_FALLBACK, "genuine capacity shortage must return CUVS_STATUS_OOM_FALLBACK");
    CHECK(elapsed_ms < 250, "genuine capacity shortage must fail fast without waiting");
    CHECK(strstr(logs, "[page_recovery_defer]") &&
          strstr(logs, "no_capacity=1 recovery_busy=0 build_busy=0 reason=no_capacity"),
          "missing no_capacity defer log");
    CHECK(strstr(logs, "[page_recovery_wait]") == NULL, "must not wait on genuine no_capacity");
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
    uint32_t st = run_install_once(100, 2006, 0x2006ULL, &elapsed_ms, NULL);
    pthread_join(tid, NULL);

    pthread_mutex_lock(&g_index_mutex);
    page_recovery_finish_claim_locked(0, claim, 0);
    unsigned owners = g_page_recovery_owners;
    g_shutdown = 0;
    pthread_mutex_unlock(&g_index_mutex);

    CHECK(st == CUVS_STATUS_ERROR, "shutdown during wait must abort cleanly with CUVS_STATUS_ERROR");
    CHECK(elapsed_ms < 500, "shutdown did not wake waiting recovery promptly");
    CHECK(owners == 0, "waiting recovery leaked g_page_recovery_owners");
    printf("PASS test_install_wait_wakes_on_shutdown (elapsed_ms=%llu)\n",
           (unsigned long long)elapsed_ms);
}

int
main(void)
{
    test_device_status_classification();
    test_install_waits_for_recovery_busy();
    test_install_waits_for_build_busy();
    test_install_busy_timeout_distinguished_from_oom();
    test_install_real_oom_fails_fast();
    test_install_wait_wakes_on_shutdown();
    reset_daemon_state(1, (size_t)16 * 1024 * 1024 * 1024ULL);
    puts("PASS test_page_recovery_busy (6/6)");
    return 0;
}
