/*
 * Parallel shard builds through the actual daemon source (Linux, CPU shim).
 *
 * build_sharded used to build, serialize, fsync and checksum every shard on one
 * thread, one after another, so N GPUs built no faster than one (8x A100,
 * 30M x 768: 8 shards 590 s against 48.8 s for cuVS's own multi-GPU build).
 * It now builds in rounds of at most one shard per GPU, the shards of a round in
 * parallel, one thread per GPU, each admitted on this thread first, in shard
 * order, as before.
 *
 * Only the wrapper's cuvs_cagra_build (a fixture that counts concurrent builds,
 * per GPU and in all, holds each build for BUILD_HOLD_MS and then calls the CPU
 * shim) and the raw free-memory reader (for the per-GPU refusal case) are
 * replaced; the registry, admission, the shard loop and serialization are
 * production code. The shim reports one GPU; the test sets g_n_gpus itself.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include "../../src/cuvs_wrapper.h"
CuvsCagraIndex fixture_build(const float *vecs, int64_t n_vecs, int dim, uint32_t metric,
                             int graph_degree, int intermediate_graph_degree, uint32_t build_algo,
                             int device_id, uint32_t lw_overflow, CuvsLwBuildStats *lw_out);
uint64_t fixture_raw_free(int device_id);
#define cuvs_cagra_build fixture_build
#define cuvs_vram_raw_free_bytes_on fixture_raw_free
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main
#undef cuvs_cagra_build
#undef cuvs_vram_raw_free_bytes_on
#include <assert.h>
#include <dirent.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/socket.h>

#define N             240
#define DIM           8
#define BUILD_HOLD_MS 300

static atomic_int t_in_flight, t_max_in_flight, t_builds;
static atomic_int t_dev_in_flight[CUVS_MAX_GPUS], t_dev_max[CUVS_MAX_GPUS];
static int        t_fail_dev = -1;
static uint64_t   t_raw_free[CUVS_MAX_GPUS];

static void
raise_max(atomic_int *max, int v)
{
    int cur = atomic_load(max);
    while (v > cur && !atomic_compare_exchange_weak(max, &cur, v))
        ;
}

CuvsCagraIndex
fixture_build(const float *vecs, int64_t n_vecs, int dim, uint32_t metric, int graph_degree,
              int intermediate_graph_degree, uint32_t build_algo, int device_id,
              uint32_t lw_overflow, CuvsLwBuildStats *lw_out)
{
    raise_max(&t_max_in_flight, atomic_fetch_add(&t_in_flight, 1) + 1);
    raise_max(&t_dev_max[device_id], atomic_fetch_add(&t_dev_in_flight[device_id], 1) + 1);
    atomic_fetch_add(&t_builds, 1);
    usleep(BUILD_HOLD_MS * 1000);
    CuvsCagraIndex h = device_id == t_fail_dev ? NULL
        : cuvs_cagra_build(vecs, n_vecs, dim, metric, graph_degree, intermediate_graph_degree,
                           build_algo, device_id, lw_overflow, lw_out);
    atomic_fetch_sub(&t_dev_in_flight[device_id], 1);
    atomic_fetch_sub(&t_in_flight, 1);
    return h;
}

uint64_t
fixture_raw_free(int device_id)
{
    return t_raw_free[device_id];
}

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static char tmpdir[256];
static CuvsReplyHeader last_reply;

static void
reset_counts(void)
{
    atomic_store(&t_in_flight, 0);
    atomic_store(&t_max_in_flight, 0);
    atomic_store(&t_builds, 0);
    for (int d = 0; d < CUVS_MAX_GPUS; d++)
    {
        atomic_store(&t_dev_in_flight[d], 0);
        atomic_store(&t_dev_max[d], 0);
        t_raw_free[d] = (uint64_t) 64 << 30;
    }
    t_fail_dev = -1;
}

static int
max_per_gpu(void)
{
    int m = 0;
    for (int d = 0; d < CUVS_MAX_GPUS; d++)
        if (atomic_load(&t_dev_max[d]) > m)
            m = atomic_load(&t_dev_max[d]);
    return m;
}

/* Number of files in the index directory whose name contains `part`. */
static int
count_files(const char *dir, const char *part)
{
    int n = 0;
    DIR *d = opendir(dir);
    struct dirent *de;
    if (!d)
        return 0;
    while ((de = readdir(d)) != NULL)
        if (strstr(de->d_name, part))
            n++;
    closedir(d);
    return n;
}

static int
run_build_sharded(uint32_t index_oid, int shard_count, double *secs)
{
    int sv[2], st;
    size_t total = (size_t) N * DIM * sizeof(float) + (size_t) N * sizeof(uint64_t);
    char dir[256];
    CuvsCmdFrame cmd;
    char *mem = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    float *v = (float *) mem;
    uint64_t *t = (uint64_t *) (mem + (size_t) N * DIM * sizeof(float));
    struct timespec a, b;

    assert(mem != MAP_FAILED);
    for (int64_t i = 0; i < (int64_t) N * DIM; i++)
        v[i] = (float) ((i * 2654435761u) % 997) / 997.0f;
    for (int64_t i = 0; i < N; i++)
        t[i] = (uint64_t) i + 1;
    memset(&cmd, 0, sizeof(cmd));
    cmd.op = CUVS_OP_BUILD;
    cmd.db_oid = 1;
    cmd.index_oid = index_oid;
    cmd.n_vecs = N;
    cmd.dim = DIM;
    cmd.metric = CUVS_METRIC_L2;
    cmd.graph_degree = 4;
    cmd.intermediate_graph_degree = 8;
    cmd.shard_count = (uint32_t) shard_count;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    snprintf(dir, sizeof(dir), "%s/idx", tmpdir);
    clock_gettime(CLOCK_MONOTONIC, &a);
    build_sharded(sv[1], &cmd, dir, (const float *) mem, t, total, mem, shard_count);
    clock_gettime(CLOCK_MONOTONIC, &b);
    if (secs)
        *secs = (double) (b.tv_sec - a.tv_sec) + (double) (b.tv_nsec - a.tv_nsec) / 1e9;
    st = recv(sv[0], &last_reply, sizeof(last_reply), MSG_WAITALL) == (ssize_t) sizeof(last_reply)
         ? (int) last_reply.status : -1;
    close(sv[0]);
    close(sv[1]);
    return st;
}

static IndexEntry *
entry_of(uint32_t index_oid)
{
    IndexEntry *e;
    pthread_mutex_lock(&g_index_mutex);
    e = find_index(1, index_oid);
    pthread_mutex_unlock(&g_index_mutex);
    return e;
}

int
main(void)
{
    char dir[256];
    double secs = 0;

    snprintf(tmpdir, sizeof(tmpdir), "/tmp/shard_parallel_%d", (int) getpid());
    mkdir(tmpdir, 0700);
    snprintf(dir, sizeof(dir), "%s/idx", tmpdir);
    snprintf(g_index_dir, sizeof(g_index_dir), "%s", dir);
    g_indexes = calloc((size_t) g_max_indexes, sizeof(IndexEntry));
    g_cold_indexes = calloc((size_t) g_max_indexes, sizeof(ColdIndexEntry));
    assert(g_indexes && g_cold_indexes);
    g_peer_uid = getuid();

    /* Four shards, four GPUs: one round, all four built at once, one per GPU. */
    g_n_gpus = 4;
    for (int d = 0; d < 4; d++)
        g_max_vram_per_gpu[d] = (size_t) 64 << 30;
    reset_counts();
    CHECK(run_build_sharded(201, 4, &secs) == CUVS_STATUS_OK);
    CHECK(atomic_load(&t_builds) == 4);
    CHECK(atomic_load(&t_max_in_flight) == 4);
    CHECK(max_per_gpu() == 1);
    CHECK(secs < 4 * BUILD_HOLD_MS / 1000.0);
    {
        IndexEntry *e = entry_of(201);
        CHECK(e && e->shard_count == 4);
        for (int s = 0; e && s < 4; s++)
            CHECK(e->shards[s].gpu_device_id == (uint32_t) s && e->shards[s].tid_offset == (int64_t) s * (N / 4));
    }
    CHECK(count_files(dir, "1_201.s00") == 4);
    CHECK(count_files(dir, ".tmp") == 0);

    /* Six shards, four GPUs: two rounds; shards 4 and 5 go to GPUs 0 and 1. */
    reset_counts();
    CHECK(run_build_sharded(202, 6, NULL) == CUVS_STATUS_OK);
    CHECK(atomic_load(&t_builds) == 6);
    CHECK(atomic_load(&t_max_in_flight) == 4);
    CHECK(max_per_gpu() == 1);
    {
        IndexEntry *e = entry_of(202);
        CHECK(e && e->shard_count == 6);
        for (int s = 0; e && s < 6; s++)
            CHECK(e->shards[s].gpu_device_id == (uint32_t) (s % 4));
    }

    /* A failed build on one GPU fails the whole index: no registry entry, no files. */
    reset_counts();
    t_fail_dev = 2;
    CHECK(run_build_sharded(203, 4, NULL) == CUVS_STATUS_BUILD_FAILED);
    CHECK(atomic_load(&t_builds) == 4);
    CHECK(entry_of(203) == NULL);
    CHECK(count_files(dir, "1_203.") == 0);

    /* A shard refused on admission (GPU 3 under physical memory pressure) ends the
     * build before its round runs: shards 0-2 were admitted but none is built. */
    reset_counts();
    t_raw_free[3] = 0;
    CHECK(run_build_sharded(204, 4, NULL) == CUVS_STATUS_OOM_FALLBACK);
    CHECK(atomic_load(&t_builds) == 0);
    {
        CuvsAdmissionFields f;
        CHECK(cuvs_admission_decode(last_reply.err_out, sizeof(last_reply.err_out), &f) == 0);
        CHECK(f.reason == CUVS_ADMISSION_PHYS && (f.present & CUVS_ADM_F_I) && f.i == 3);
    }
    CHECK(entry_of(204) == NULL);
    CHECK(count_files(dir, "1_204.") == 0);

    /* One GPU: rounds of one shard, built one after another as before. */
    g_n_gpus = 1;
    reset_counts();
    CHECK(run_build_sharded(205, 3, NULL) == CUVS_STATUS_OK);
    CHECK(atomic_load(&t_builds) == 3);
    CHECK(atomic_load(&t_max_in_flight) == 1);

    if (failures)
    {
        fprintf(stderr, "test_shard_parallel_daemon: %d failure(s)\n", failures);
        return 1;
    }
    printf("PASS shard parallel build: 4 shards/4 GPUs at once (%.2f s for 4 x %d ms builds), "
           "6 shards/4 GPUs in two rounds, one build per GPU at a time, failed build and "
           "refused round leave nothing, one GPU stays sequential\n", secs, BUILD_HOLD_MS);
    return 0;
}
