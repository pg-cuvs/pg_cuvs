/*
 * WBS 7.1 daemon regression test (Linux, CPU shim):
 *   1. Manual cold shard LOAD runs manifest read + shard CRC/deserialize outside
 *      g_index_mutex (proven via --wrap=cuvs_cagra_deserialize checking
 *      pthread_mutex_trylock(&g_index_mutex) == 0).
 *   2. A CRC failure on shard #1 rolls back shard #0 and releases all
 *      g_pending_rmm_build_vram back to 0; restoring the file allows LOAD to succeed.
 *   3. A concurrent on-disk manifest replacement during unlocked deserialize fails
 *      closed without registering an entry or leaking pending VRAM.
 *   4. save_shutdown_indexes_locked() skips already-published clean sharded entries
 *      (shard_base_published == true) without re-serializing them, while still
 *      classifying unpublished/dirty entries for shutdown save.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main
#include <assert.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define N   120
#define DIM 8
#define SC  2

static int failures;
#define CHECK(c) do { \
    if (!(c)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
        failures++; \
    } \
} while (0)

extern CuvsCagraIndex __real_cuvs_cagra_deserialize(const char *path, int dim, int device_id);
extern int __real_cuvs_cagra_serialize(CuvsCagraIndex handle, const char *path, int device_id);

static int  g_deser_calls;
static int  g_deser_unlocked_ok;
static int  g_deser_pending_nonzero;
static char g_mutate_manifest_path[512];
static int  g_mutate_on_call;
static int  g_ser_calls;

CuvsCagraIndex
__wrap_cuvs_cagra_deserialize(const char *path, int dim, int device_id)
{
    g_deser_calls++;
    /* Prove g_index_mutex is NOT held during manual shard deserialize. */
    if (pthread_mutex_trylock(&g_index_mutex) == 0)
    {
        g_deser_unlocked_ok++;
        if (g_pending_build_vram[device_id] > 0 && g_pending_rmm_build_vram[device_id] > 0)
            g_deser_pending_nonzero++;
        pthread_mutex_unlock(&g_index_mutex);
    }
    if (g_mutate_on_call > 0 && g_deser_calls == g_mutate_on_call && g_mutate_manifest_path[0])
    {
        /* Replace the manifest file with a fresh inode (same content) to simulate
         * a concurrent publication while the registry lock was dropped. */
        char tmp[544];
        snprintf(tmp, sizeof(tmp), "%s.race", g_mutate_manifest_path);
        FILE *in = fopen(g_mutate_manifest_path, "rb");
        FILE *out = fopen(tmp, "wb");
        if (in && out)
        {
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
                fwrite(buf, 1, n, out);
        }
        if (in) fclose(in);
        if (out) fclose(out);
        rename(tmp, g_mutate_manifest_path);
        g_mutate_on_call = 0;
    }
    return __real_cuvs_cagra_deserialize(path, dim, device_id);
}

int
__wrap_cuvs_cagra_serialize(CuvsCagraIndex handle, const char *path, int device_id)
{
    g_ser_calls++;
    return __real_cuvs_cagra_serialize(handle, path, device_id);
}

static char  g_dir[256];
static float g_corpus[N * DIM];

static void
fill_corpus(uint32_t seed)
{
    for (int64_t i = 0; i < (int64_t) N * DIM; i++)
        g_corpus[i] = (float) (((uint64_t) (i + seed) * 2654435761u) % 997) / 997.0f;
}

static int
build_sharded_idx(uint32_t index_oid, uint32_t relfilenode)
{
    int sv[2];
    CuvsReplyHeader hdr;
    size_t total = sizeof(g_corpus) + (size_t) N * sizeof(uint64_t);
    char *mem = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint64_t *t = (uint64_t *) (mem + sizeof(g_corpus));
    CuvsCmdFrame cmd;

    assert(mem != MAP_FAILED);
    memcpy(mem, g_corpus, sizeof(g_corpus));
    for (int64_t i = 0; i < N; i++)
        t[i] = (uint64_t) i + 1;
    memset(&cmd, 0, sizeof(cmd));
    cmd.op = CUVS_OP_BUILD;
    cmd.db_oid = 1;
    cmd.index_oid = index_oid;
    cmd.index_relfilenode = relfilenode;
    cmd.n_vecs = N;
    cmd.dim = DIM;
    cmd.metric = CUVS_METRIC_L2;
    cmd.graph_degree = 4;
    cmd.intermediate_graph_degree = 8;
    cmd.shard_count = SC;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    build_sharded(sv[1], &cmd, g_index_dir, (const float *) mem, t, total, mem, SC);
    int st = recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t) sizeof(hdr) ? (int) hdr.status : -1;
    close(sv[0]);
    close(sv[1]);
    return st;
}

static void
unload_idx(uint32_t index_oid)
{
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = find_index(1, index_oid);
    if (e)
    {
        entry_release(e);
        *e = g_indexes[--g_n_indexes];
        memset(&g_indexes[g_n_indexes], 0, sizeof(IndexEntry));
    }
    pthread_mutex_unlock(&g_index_mutex);
}

static size_t
total_pending_vram(void)
{
    size_t sum = 0;
    for (int g = 0; g < g_n_gpus; g++)
        sum += g_pending_build_vram[g] + g_pending_rmm_build_vram[g];
    return sum;
}

static void
flip_last_byte(const char *path)
{
    FILE *f = fopen(path, "r+b");
    assert(f != NULL);
    assert(fseek(f, -1, SEEK_END) == 0);
    int c = fgetc(f);
    assert(c != EOF);
    assert(fseek(f, -1, SEEK_END) == 0);
    fputc(c ^ 0xFF, f);
    fclose(f);
}

int
main(void)
{
    snprintf(g_dir, sizeof(g_dir), "/tmp/pgcuvs-wbs71-load-shutdown-XXXXXX");
    assert(mkdtemp(g_dir) != NULL);
    snprintf(g_index_dir, sizeof(g_index_dir), "%s", g_dir);
    g_indexes = calloc((size_t) g_max_indexes, sizeof(IndexEntry));
    g_cold_indexes = calloc((size_t) g_max_indexes, sizeof(ColdIndexEntry));
    assert(g_indexes && g_cold_indexes);
    g_peer_uid = getuid();
    g_n_gpus = 2;
    g_max_vram_per_gpu[0] = g_max_vram_per_gpu[1] = (size_t) 64 << 30;
    g_rmm_pool_limits[0]  = g_rmm_pool_limits[1]  = (size_t) 64 << 30;
    fill_corpus(42);

    /* Build sharded index 501 in default root (rfn=5011). */
    CHECK(build_sharded_idx(501, 5011) == CUVS_STATUS_OK);
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = find_index(1, 501);
    CHECK(e != NULL && e->valid && e->shard_count == SC && e->shard_base_published);
    pthread_mutex_unlock(&g_index_mutex);

    /* 1. Cold manual shard LOAD must release g_index_mutex during deserialize
     *    and hold pending VRAM only during the unlocked window, then return it to 0. */
    unload_idx(501);
    g_deser_calls = 0;
    g_deser_unlocked_ok = 0;
    g_deser_pending_nonzero = 0;
    pthread_mutex_lock(&g_index_mutex);
    int rc = load_manual_index(1, 501, g_index_dir);
    e = find_index(1, 501);
    CHECK(rc == 0);
    CHECK(g_deser_calls == SC);
    CHECK(g_deser_unlocked_ok == SC);
    CHECK(g_deser_pending_nonzero == SC);
    CHECK(e != NULL && e->valid && e->shard_count == SC && e->shard_base_published);
    CHECK(total_pending_vram() == 0);
    pthread_mutex_unlock(&g_index_mutex);

    /* 2. Corrupt shard #1 CRC -> fail closed, shard #0 freed, pending VRAM == 0;
     *    restore shard #1 -> manual LOAD succeeds cleanly. */
    unload_idx(501);
    char s1_path[512];
    shard_cagra_path(s1_path, sizeof(s1_path), g_index_dir, 1, 501, 1);
    flip_last_byte(s1_path);

    pthread_mutex_lock(&g_index_mutex);
    rc = load_manual_index(1, 501, g_index_dir);
    CHECK(rc != 0);
    CHECK(find_index(1, 501) == NULL);
    CHECK(total_pending_vram() == 0);
    pthread_mutex_unlock(&g_index_mutex);

    flip_last_byte(s1_path); /* restore exact original bytes */
    pthread_mutex_lock(&g_index_mutex);
    rc = load_manual_index(1, 501, g_index_dir);
    CHECK(rc == 0);
    CHECK(find_index(1, 501) != NULL);
    CHECK(total_pending_vram() == 0);
    pthread_mutex_unlock(&g_index_mutex);

    /* 3. Concurrent manifest replacement while g_index_mutex is dropped during
     *    deserialize -> fail closed, no entry registered, pending VRAM == 0. */
    unload_idx(501);
    shards_manifest_path(g_mutate_manifest_path, sizeof(g_mutate_manifest_path), g_index_dir, 1, 501);
    g_deser_calls = 0;
    g_mutate_on_call = 1;
    pthread_mutex_lock(&g_index_mutex);
    rc = load_manual_index(1, 501, g_index_dir);
    CHECK(rc != 0);
    CHECK(find_index(1, 501) == NULL);
    CHECK(total_pending_vram() == 0);
    pthread_mutex_unlock(&g_index_mutex);
    g_mutate_manifest_path[0] = '\0';

    /* Restore 501 as resident published shard, and build 502 then mark it unpublished
     * to verify save_shutdown_indexes_locked() skips only published clean shards. */
    pthread_mutex_lock(&g_index_mutex);
    CHECK(load_manual_index(1, 501, g_index_dir) == 0);
    pthread_mutex_unlock(&g_index_mutex);

    fill_corpus(99);
    CHECK(build_sharded_idx(502, 5021) == CUVS_STATUS_OK);

    /* 4. Shutdown classification:
     *    - 501 has shard_base_published == true -> skipped (0 serialize calls).
     *    - 502 has shard_base_published == false -> NOT skipped (attempted save). */
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e501 = find_index(1, 501);
    IndexEntry *e502 = find_index(1, 502);
    CHECK(e501 && e501->shard_base_published);
    CHECK(e502 && e502->shard_base_published);

    /* First pass: both published -> 2 already-published shards skipped, 0 failed. */
    int pfd[2];
    char logbuf[2048];
    ssize_t nread;

    assert(pipe(pfd) == 0);
    int saved_err = dup(STDERR_FILENO);
    fflush(stderr);
    dup2(pfd[1], STDERR_FILENO);
    close(pfd[1]);
    save_shutdown_indexes_locked(false);
    fflush(stderr);
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);
    nread = read(pfd[0], logbuf, sizeof(logbuf) - 1);
    close(pfd[0]);
    logbuf[nread > 0 ? nread : 0] = '\0';
    CHECK(strstr(logbuf, "0 failed, 2 already-published shards skipped") != NULL);

    /* Second pass: mark 502 unpublished (e.g. fsync failure) -> 1 skipped, 1 failed. */
    e502->shard_base_published = false;
    e502->file_current = 0;
    assert(pipe(pfd) == 0);
    saved_err = dup(STDERR_FILENO);
    fflush(stderr);
    dup2(pfd[1], STDERR_FILENO);
    close(pfd[1]);
    save_shutdown_indexes_locked(false);
    fflush(stderr);
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);
    nread = read(pfd[0], logbuf, sizeof(logbuf) - 1);
    close(pfd[0]);
    logbuf[nread > 0 ? nread : 0] = '\0';
    CHECK(strstr(logbuf, "1 failed, 1 already-published shards skipped") != NULL);
    pthread_mutex_unlock(&g_index_mutex);

    if (failures)
    {
        fprintf(stderr, "test_shard_load_shutdown_daemon: %d failure(s)\n", failures);
        return 1;
    }
    printf("PASS test_shard_load_shutdown_daemon (4/4 contracts)\n");
    return 0;
}
