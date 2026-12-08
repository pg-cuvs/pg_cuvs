/*
 * Where a sharded index's brute-force rows come from, through the actual daemon source (Linux, CPU shim).
 *
 * A sharded build wrote the whole corpus to a `.vectors` sidecar besides the shard files, which hold the
 * same rows (cagra::serialize keeps the dataset); on an 8x A100 host that second copy was an estimated
 * 150 s of a 590 s 30M x 768 build. It now writes no sidecar, and the per-shard brute-force indexes read
 * their rows from the shard files. An index built before keeps its sidecar and is served from it.
 *
 * Nothing is replaced: build_sharded, refresh_shard_bf_caches, the registry and the CPU shim's file
 * format and brute-force search are production code. The shim reports one GPU; the test sets g_n_gpus.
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

#define N    120
#define DIM  8
#define SC   3

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static char  dir[256];
static float corpus[N * DIM];

static void
fill(uint32_t seed)
{
    for (int64_t i = 0; i < (int64_t) N * DIM; i++)
        corpus[i] = (float) (((uint64_t) (i + seed) * 2654435761u) % 997) / 997.0f;
}

static int
build_rfn(uint32_t index_oid, uint32_t relfilenode)
{
    int sv[2];
    CuvsReplyHeader hdr;
    size_t total = sizeof(corpus) + (size_t) N * sizeof(uint64_t);
    char *mem = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint64_t *t = (uint64_t *) (mem + sizeof(corpus));
    CuvsCmdFrame cmd;

    assert(mem != MAP_FAILED);
    memcpy(mem, corpus, sizeof(corpus));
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
    build_sharded(sv[1], &cmd, dir, (const float *) mem, t, total, mem, SC);
    int st = recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t) sizeof(hdr) ? (int) hdr.status : -1;
    close(sv[0]);
    close(sv[1]);
    return st;
}

static int
build(uint32_t index_oid)
{
    return build_rfn(index_oid, index_oid);
}

static int
has_vectors_in(const char *d, uint32_t index_oid)
{
    char p[512];
    vectors_file_path(p, sizeof(p), d, 1, index_oid);
    return access(p, F_OK) == 0;
}

static int
has_vectors(uint32_t index_oid)
{
    return has_vectors_in(dir, index_oid);
}

/* Every row of every shard finds itself first, at distance 0, in its shard's brute-force index. */
static int
rows_match(IndexEntry *e)
{
    for (int s = 0; s < e->shard_count; s++)
    {
        ShardEntry *sh = &e->shards[s];
        if (!sh->bf_idx)
            return 0;
        for (int64_t r = 0; r < sh->n_vecs; r++)
        {
            CuvsSearchResult res[1];
            const float *q = corpus + (size_t) (sh->tid_offset + r) * DIM;
            if (cuvs_bf_search(sh->bf_idx, q, DIM, 1, res, (int) sh->gpu_device_id) != 0
                || res[0].item_id != r || res[0].distance != 0.0f)
                return 0;
        }
    }
    return 1;
}

static int
refresh(uint32_t index_oid, uint32_t precision, IndexEntry **out)
{
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = find_index(1, index_oid);
    int rc = e ? refresh_shard_bf_caches(e, precision) : -1;
    pthread_mutex_unlock(&g_index_mutex);
    *out = e;
    return rc;
}

/* The `.vectors` an older build wrote: the whole corpus, bound to the .tids by its body CRC. */
static void
write_legacy_vectors(uint32_t index_oid)
{
    char p[512], tp[512];
    CuvsTidsHeader th;
    FILE *tf, *vf;

    tids_file_path(tp, sizeof(tp), dir, 1, index_oid);
    tf = fopen(tp, "rb");
    assert(tf && fread(&th, 1, sizeof(th), tf) == sizeof(th));
    fclose(tf);
    vectors_file_path(p, sizeof(p), dir, 1, index_oid);
    vf = fopen(p, "wb");
    assert(vf && cuvs_vectors_write(vf, N, DIM, CUVS_METRIC_L2, th.body_crc32, corpus) == 0);
    fclose(vf);
}

int
main(void)
{
    IndexEntry *e = NULL;
    CuvsBfIndex first[SC];
    char p[512];

    snprintf(dir, sizeof(dir), "/tmp/shard_bf_source_%d", (int) getpid());
    mkdir(dir, 0700);
    snprintf(g_index_dir, sizeof(g_index_dir), "%s", dir);
    g_indexes = calloc((size_t) g_max_indexes, sizeof(IndexEntry));
    g_cold_indexes = calloc((size_t) g_max_indexes, sizeof(ColdIndexEntry));
    assert(g_indexes && g_cold_indexes);
    g_peer_uid = getuid();
    g_n_gpus = 2;
    g_max_vram_per_gpu[0] = g_max_vram_per_gpu[1] = (size_t) 64 << 30;

    /* A new sharded build writes the shard files and no `.vectors`. */
    fill(0);
    CHECK(build(301) == CUVS_STATUS_OK);
    CHECK(!has_vectors(301));

    /* Brute force reads each shard's rows from its own file. */
    CHECK(refresh(301, 0, &e) == 1);
    CHECK(e && e->main_bf_mtime == CUVS_SHARD_BF_FROM_SHARD_FILES && rows_match(e));
    for (int s = 0; e && s < SC; s++)
        first[s] = e->shards[s].bf_idx;
    /* Ready and same precision: kept, not rebuilt. */
    CHECK(refresh(301, 0, &e) == 1);
    for (int s = 0; e && s < SC; s++)
        CHECK(e->shards[s].bf_idx == first[s]);
    /* Another precision rebuilds from the shard files. */
    CHECK(refresh(301, 1, &e) == 1);
    CHECK(e && e->bf_precision == 1 && e->main_bf_mtime == CUVS_SHARD_BF_FROM_SHARD_FILES);

    /* A shard file that is not in its layout leaves brute force unavailable, all shards freed. */
    shard_cagra_path(p, sizeof(p), dir, 1, 301, 1);
    {
        FILE *f = fopen(p, "r+b");
        uint32_t bad = 0;
        assert(f && fwrite(&bad, sizeof(bad), 1, f) == 1);
        fclose(f);
    }
    CHECK(refresh(301, 0, &e) == 0);
    for (int s = 0; e && s < SC; s++)
        CHECK(e->shards[s].bf_idx == NULL);

    /* An index built before keeps its `.vectors` and is served from it. */
    fill(7);
    CHECK(build(302) == CUVS_STATUS_OK);
    write_legacy_vectors(302);
    CHECK(refresh(302, 0, &e) == 1);
    CHECK(e && e->main_bf_mtime != CUVS_SHARD_BF_FROM_SHARD_FILES && e->main_bf_mtime != 0 && rows_match(e));

    /* Rebuilding it (REINDEX, new relfilenode) publishes a new generation with no `.vectors`;
     * brute force then reads the new shard files (prior fixed-name generation stays intact for rollback). */
    fill(13);
    CHECK(build_rfn(302, 3022) == CUVS_STATUS_OK);
    CHECK(refresh(302, 0, &e) == 1);
    CHECK(e && !has_vectors_in(shard_entry_dir(e), 302));
    CHECK(e && e->main_bf_mtime == CUVS_SHARD_BF_FROM_SHARD_FILES && rows_match(e));

    if (failures)
    {
        fprintf(stderr, "test_shard_bf_source_daemon: %d failure(s)\n", failures);
        return 1;
    }
    printf("PASS shard BF source: sharded build writes no .vectors, every shard's rows read from its own "
           "file (self-match at 0 for all %d rows), kept when ready, rebuilt on precision change, unusable "
           "shard file fails closed, older index served from its .vectors, REINDEX retires it\n", N);
    return 0;
}
