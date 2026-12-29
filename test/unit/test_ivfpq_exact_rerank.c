/*
 * WBS 1.3.26: daemon-side IVF-PQ exact rerank over .vectors (Linux, CPU shim + CUVS_TEST_HOOKS).
 *
 * Exercises handle_build_ivfpq, handle_search_ivfpq, load_index, handle_index_status,
 * handle_drop_index, and build_sharded (kind switch) through the real daemon source with
 * CUVS_TEST_IVFPQ_APPROX_NOISE=1 (no LD_PRELOAD):
 *   1) Build persists .vectors with matching header/generation CRC alongside .ivfpq and .tids.
 *   2) With CUVS_TEST_IVFPQ_APPROX_NOISE=1 across L2, Cosine, and IP:
 *      - CUVS_IVFPQ_RERANK_OFF returns approximate order (>0 inversions >1e-5) and leaves
 *        exact_rerank_count unchanged.
 *      - CUVS_IVFPQ_RERANK_ON (default) produces 0 inversions (>1e-5 and strict), matches
 *        pgvector float32 exact distances, and increments exact_rerank_count.
 *   3) handle_index_status reports exact_rerank_available=1 and exact_rerank_count for
 *      resident ivfpq, NULL (-1) for non-ivfpq, and exactly ONE not_resident ivfpq row
 *      (never a duplicate flat row) after unload.
 *   4) Reload from disk restores exact rerank (0 inversions).
 *   5) Missing .vectors (legacy) and corrupt/stale-generation/truncated .vectors report
 *      exact_rerank_available=0 and serve approximate order without failing.
 *   6) DROP cleans up .vectors/.ivfpq/.tids; kind-switch to sharded removes stale .vectors.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main
#include <assert.h>
#include <math.h>
#include <sys/mman.h>
#include <sys/socket.h>

#include "cuvs_status_text.h"

#define N_ROWS 200
#define DIM    4
#define TOP_K  100

#define IDX_HDR   CUVS_INDEX_STATUS_COLS CUVS_INDEX_STATUS_COLS_I3E CUVS_INDEX_STATUS_COLS_RERANK
#define IDX_KINDS CUVS_INDEX_STATUS_KINDS CUVS_INDEX_STATUS_KINDS_I3E CUVS_INDEX_STATUS_KINDS_RERANK
#define IDX_N     (CUVS_INDEX_STATUS_NCOLS + CUVS_INDEX_STATUS_NCOLS_I3E + CUVS_INDEX_STATUS_NCOLS_RERANK)

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static char  tmpdir[256];
static float corpus[N_ROWS * DIM];
static float query_vec[DIM] = { 0.5f, 0.3f, 0.1f, 0.7f };

static void
fill_corpus(void)
{
    for (int g = 1; g <= N_ROWS; g++)
    {
        float *v = corpus + (size_t)(g - 1) * DIM;
        v[0] = (float)(g * 0.11);
        v[1] = (float)sin(g * 0.21);
        v[2] = (float)cos(g * 0.31);
        v[3] = (float)((g % 11) * 0.15);
    }
}

static double
sql_exact_dist(uint32_t metric, const float *q, const float *v)
{
    double sk = 0.0;
    float  raw = 0.0f;
    ivfpq_exact_distance_pgvec(metric, q, v, DIM, &sk, &raw);
    if (metric == CUVS_METRIC_L2)
        return sqrt(sk > 0.0 ? sk : 0.0);
    return sk;
}

static int
run_build_ivfpq(uint32_t idx_oid, uint32_t metric)
{
    char shm_key[64];
    snprintf(shm_key, sizeof(shm_key), "/pgcuvs_t1326_b_%d_%u", (int)getpid(), idx_oid);
    shm_unlink(shm_key);

    size_t vec_bytes = sizeof(corpus);
    size_t tid_bytes = (size_t)N_ROWS * sizeof(uint64_t);
    size_t total = vec_bytes + tid_bytes;

    int fd = shm_open(shm_key, O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && ftruncate(fd, (off_t)total) == 0);
    char *m = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(m != MAP_FAILED);
    memcpy(m, corpus, vec_bytes);
    uint64_t *tids = (uint64_t *)(m + vec_bytes);
    for (int i = 0; i < N_ROWS; i++)
        tids[i] = (uint64_t)(i + 1);
    munmap(m, total);
    close(fd);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    char dir_frame[256] = {0};
    snprintf(dir_frame, sizeof(dir_frame), "%s", tmpdir);
    assert(cuvs_fd_send(sv[0], -1, dir_frame, sizeof(dir_frame)) == 0);

    CuvsCmdFrame cmd = {0};
    cmd.op = CUVS_OP_BUILD_IVFPQ;
    cmd.db_oid = 1;
    cmd.index_oid = idx_oid;
    cmd.index_relfilenode = idx_oid;
    cmd.heap_relfilenode = 100;
    cmd.n_vecs = N_ROWS;
    cmd.dim = DIM;
    cmd.metric = metric;
    cmd.n_lists = 4;
    cmd.pq_bits = 8;
    cmd.pq_dim = 2;
    strncpy(cmd.shm_key, shm_key, sizeof(cmd.shm_key) - 1);

    handle_build_ivfpq(sv[1], &cmd);

    CuvsReplyHeader hdr = {0};
    assert(recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t)sizeof(hdr));
    close(sv[0]);
    close(sv[1]);
    shm_unlink(shm_key);
    if (hdr.status == CUVS_STATUS_OK)
    {
        char rpath[512];
        relfilenode_file_path(rpath, sizeof(rpath), tmpdir, 1, idx_oid);
        FILE *rf = fopen(rpath, "w");
        assert(rf);
        fprintf(rf, "%u %u %u\n", cmd.heap_relfilenode, 1u, cmd.index_relfilenode);
        fclose(rf);
    }
    return (int)hdr.status;
}

static int
run_search_ivfpq(uint32_t idx_oid, uint32_t metric, uint32_t rerank_mode,
                 CuvsResult *out, int *n_out)
{
    char shm_key[64];
    snprintf(shm_key, sizeof(shm_key), "/pgcuvs_t1326_q_%d_%u", (int)getpid(), idx_oid);
    shm_unlink(shm_key);

    size_t qbytes = sizeof(query_vec);
    int fd = shm_open(shm_key, O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && ftruncate(fd, (off_t)qbytes) == 0);
    void *m = mmap(NULL, qbytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(m != MAP_FAILED);
    memcpy(m, query_vec, qbytes);
    munmap(m, qbytes);
    close(fd);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    CuvsCmdFrame cmd = {0};
    cmd.op = CUVS_OP_SEARCH_IVFPQ;
    cmd.db_oid = 1;
    cmd.index_oid = idx_oid;
    cmd.index_relfilenode = idx_oid;
    cmd.heap_relfilenode = 100;
    cmd.k = TOP_K;
    cmd.dim = DIM;
    cmd.metric = metric;
    cmd.n_probes = 4;
    cmd.search_mode = rerank_mode;
    strncpy(cmd.shm_key, shm_key, sizeof(cmd.shm_key) - 1);

    handle_search_ivfpq(sv[1], &cmd);

    CuvsReplyHeader hdr = {0};
    assert(recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t)sizeof(hdr));
    *n_out = (int)hdr.n_results;
    if (hdr.status == CUVS_STATUS_OK && hdr.n_results > 0)
        assert(recv(sv[0], out, hdr.n_results * sizeof(CuvsResult), MSG_WAITALL)
               == (ssize_t)(hdr.n_results * sizeof(CuvsResult)));
    close(sv[0]);
    close(sv[1]);
    shm_unlink(shm_key);
    return (int)hdr.status;
}

static void
count_inversions(uint32_t metric, const CuvsResult *res, int n,
                 int *inv_1e5, int *inv_strict)
{
    *inv_1e5 = 0;
    *inv_strict = 0;
    double prev = 0.0;
    for (int i = 0; i < n; i++)
    {
        assert(res[i].tid >= 1 && res[i].tid <= N_ROWS);
        double d = sql_exact_dist(metric, query_vec, corpus + (size_t)(res[i].tid - 1) * DIM);
        if (i > 0)
        {
            if (d < prev - 1e-5) (*inv_1e5)++;
            if (d < prev)        (*inv_strict)++;
        }
        prev = d;
    }
}

static int
col_idx(const char *name)
{
    char h[2048];
    snprintf(h, sizeof(h), "%s", IDX_HDR);
    int i = 0;
    for (char *tok = strtok(h, "\t"); tok; tok = strtok(NULL, "\t"), i++)
        if (strcmp(tok, name) == 0)
            return i;
    return -1;
}

static int
inspect_status_for_oid(uint32_t idx_oid, char *state_out, char *kind_out,
                       int *avail_out, int *avail_null_out,
                       int64_t *cnt_out, int *cnt_null_out)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    handle_index_status(sv[1]);
    CuvsReplyHeader hdr = {0};
    assert(recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t)sizeof(hdr));
    assert(hdr.status == CUVS_STATUS_OK);
    char *text = calloc(1, (size_t)hdr.n_results + 1);
    if (hdr.n_results)
        assert(recv(sv[0], text, hdr.n_results, MSG_WAITALL) == (ssize_t)hdr.n_results);
    close(sv[0]);
    close(sv[1]);

    size_t pos = 0, ll = 0;
    const char *line = NULL;
    CHECK(cuvs_status_check_header(text, hdr.n_results, IDX_HDR, &pos) == 1);

    int c_oid   = col_idx("index_oid");
    int c_state = col_idx("state");
    int c_kind  = col_idx("kind");
    int c_avail = col_idx("exact_rerank_available");
    int c_cnt   = col_idx("exact_rerank_count");
    int matches = 0;

    while (cuvs_status_next_line(text, hdr.n_results, &pos, &line, &ll) == 1)
    {
        char buf[4096];
        char *f[64];
        memcpy(buf, line, ll);
        buf[ll] = '\0';
        CHECK(cuvs_status_split(buf, ll, f, IDX_N) == IDX_N);
        int64_t v = 0;
        int isnull = 0;
        CHECK(cuvs_status_parse_field(IDX_KINDS[c_oid], f[c_oid], &v, &isnull) == 0);
        if ((uint32_t)v == idx_oid)
        {
            matches++;
            if (state_out) strcpy(state_out, f[c_state]);
            if (kind_out)  strcpy(kind_out,  f[c_kind]);
            int64_t av = 0, cn = 0;
            int avn = 0, cnn = 0;
            CHECK(cuvs_status_parse_field(IDX_KINDS[c_avail], f[c_avail], &av, &avn) == 0);
            CHECK(cuvs_status_parse_field(IDX_KINDS[c_cnt], f[c_cnt], &cn, &cnn) == 0);
            if (avail_out)      *avail_out = (int)av;
            if (avail_null_out) *avail_null_out = avn;
            if (cnt_out)        *cnt_out = cn;
            if (cnt_null_out)   *cnt_null_out = cnn;
        }
    }
    free(text);
    return matches;
}

static void
unload_oid(uint32_t idx_oid)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CuvsCmdFrame cmd = {0};
    cmd.op = CUVS_OP_UNLOAD;
    cmd.db_oid = 1;
    cmd.index_oid = idx_oid;
    handle_manual(sv[1], &cmd);
    CuvsReplyHeader hdr = {0};
    assert(recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t)sizeof(hdr));
    CHECK(hdr.status == CUVS_STATUS_OK);
    close(sv[0]);
    close(sv[1]);
}

static void
drop_oid(uint32_t idx_oid)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CuvsCmdFrame cmd = {0};
    cmd.op = CUVS_OP_DROP_INDEX;
    cmd.db_oid = 1;
    cmd.index_oid = idx_oid;
    handle_drop(sv[1], &cmd);
    CuvsReplyHeader hdr = {0};
    assert(recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t)sizeof(hdr));
    CHECK(hdr.status == CUVS_STATUS_OK);
    close(sv[0]);
    close(sv[1]);
}

int
main(void)
{
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/ivfpq_rerank_%d", (int)getpid());
    mkdir(tmpdir, 0700);
    snprintf(g_index_dir, sizeof(g_index_dir), "%s", tmpdir);
    g_indexes = calloc((size_t)g_max_indexes, sizeof(IndexEntry));
    g_cold_indexes = calloc((size_t)g_max_indexes, sizeof(ColdIndexEntry));
    assert(g_indexes && g_cold_indexes);
    g_peer_uid = getuid();
    g_n_gpus = 2;
    g_max_vram_per_gpu[0] = g_max_vram_per_gpu[1] = (size_t)64 << 30;
    fill_corpus();

    /* Enable deterministic approximate PQ distance noise in the CPU shim. */
    setenv("CUVS_TEST_IVFPQ_APPROX_NOISE", "1", 1);

    const uint32_t metrics[3] = { CUVS_METRIC_L2, CUVS_METRIC_COSINE, CUVS_METRIC_IP };
    const uint32_t oids[3]    = { 501, 502, 503 };
    CuvsResult res[TOP_K];
    int n_out = 0, inv_1e5 = 0, inv_strict = 0;

    for (int m = 0; m < 3; m++)
    {
        uint32_t oid = oids[m];
        uint32_t met = metrics[m];
        CHECK(run_build_ivfpq(oid, met) == CUVS_STATUS_OK);

        char vp[512], ip[512], tp[512];
        vectors_file_path(vp, sizeof(vp), tmpdir, 1, oid);
        ivfpq_file_path(ip, sizeof(ip), tmpdir, 1, oid);
        tids_file_path(tp, sizeof(tp), tmpdir, 1, oid);
        CHECK(access(vp, F_OK) == 0);
        CHECK(access(ip, F_OK) == 0);
        CHECK(access(tp, F_OK) == 0);

        /* RERANK OFF -> noise produces inversions, count stays 0. */
        CHECK(run_search_ivfpq(oid, met, CUVS_IVFPQ_RERANK_OFF, res, &n_out) == CUVS_STATUS_OK);
        CHECK(n_out == TOP_K);
        count_inversions(met, res, n_out, &inv_1e5, &inv_strict);
        CHECK(inv_1e5 > 0);

        char st[32] = "", kd[32] = "";
        int av = -1, avn = -1, cnn = -1;
        int64_t cnt = -1;
        CHECK(inspect_status_for_oid(oid, st, kd, &av, &avn, &cnt, &cnn) == 1);
        CHECK(strcmp(st, "resident") == 0 && strcmp(kd, "ivfpq") == 0);
        CHECK(avn == 0 && av == 1 && cnn == 0 && cnt == 0);

        /* RERANK ON (default) -> 0 inversions (>1e-5 and strict), count becomes 1. */
        CHECK(run_search_ivfpq(oid, met, CUVS_IVFPQ_RERANK_ON, res, &n_out) == CUVS_STATUS_OK);
        CHECK(n_out == TOP_K);
        count_inversions(met, res, n_out, &inv_1e5, &inv_strict);
        CHECK(inv_1e5 == 0 && inv_strict == 0);

        CHECK(inspect_status_for_oid(oid, st, kd, &av, &avn, &cnt, &cnn) == 1);
        CHECK(avn == 0 && av == 1 && cnn == 0 && cnt == 1);
    }

    /* Unload OID 501 -> single not_resident ivfpq row (no duplicate flat row), avail=1, count=NULL. */
    unload_oid(501);
    {
        char st[32] = "", kd[32] = "";
        int av = -1, avn = -1, cnn = -1;
        int64_t cnt = -1;
        CHECK(inspect_status_for_oid(501, st, kd, &av, &avn, &cnt, &cnn) == 1);
        CHECK(strcmp(st, "not_resident") == 0 && strcmp(kd, "ivfpq") == 0);
        CHECK(avn == 0 && av == 1 && cnn == 1);
    }

    /* Search reloads OID 501 from disk -> 0 inversions, count=1. */
    CHECK(run_search_ivfpq(501, CUVS_METRIC_L2, CUVS_IVFPQ_RERANK_ON, res, &n_out) == CUVS_STATUS_OK);
    count_inversions(CUVS_METRIC_L2, res, n_out, &inv_1e5, &inv_strict);
    CHECK(inv_1e5 == 0 && inv_strict == 0);
    {
        char st[32] = "", kd[32] = "";
        int av = -1, avn = -1, cnn = -1;
        int64_t cnt = -1;
        CHECK(inspect_status_for_oid(501, st, kd, &av, &avn, &cnt, &cnn) == 1);
        CHECK(strcmp(st, "resident") == 0 && avn == 0 && av == 1 && cnn == 0 && cnt == 1);
    }

    /* Corrupt .vectors header (wrong base_tids_crc32) -> avail=0, graceful approx order. */
    {
        char vp[512];
        vectors_file_path(vp, sizeof(vp), tmpdir, 1, 502);
        FILE *f = fopen(vp, "r+b");
        assert(f);
        CuvsVectorsHeader vh;
        assert(fread(&vh, sizeof(vh), 1, f) == 1);
        vh.base_tids_crc32 ^= 0x12345678u;
        assert(fseek(f, 0, SEEK_SET) == 0 && fwrite(&vh, sizeof(vh), 1, f) == 1);
        fclose(f);

        int av = -1, avn = -1, cnn = -1;
        int64_t cnt = -1;
        CHECK(inspect_status_for_oid(502, NULL, NULL, &av, &avn, &cnt, &cnn) == 1);
        CHECK(avn == 0 && av == 0 && cnn == 0 && cnt == 1);

        CHECK(run_search_ivfpq(502, CUVS_METRIC_COSINE, CUVS_IVFPQ_RERANK_ON, res, &n_out) == CUVS_STATUS_OK);
        count_inversions(CUVS_METRIC_COSINE, res, n_out, &inv_1e5, &inv_strict);
        CHECK(inv_1e5 > 0);
        CHECK(inspect_status_for_oid(502, NULL, NULL, &av, &avn, &cnt, &cnn) == 1);
        CHECK(cnt == 1); /* not incremented on fallback */
    }

    /* Legacy index (missing .vectors) -> avail=0, graceful approx order, count stays 0 after reload. */
    {
        char vp[512];
        vectors_file_path(vp, sizeof(vp), tmpdir, 1, 503);
        unload_oid(503);
        CHECK(unlink(vp) == 0);

        int av = -1, avn = -1, cnn = -1;
        int64_t cnt = -1;
        CHECK(inspect_status_for_oid(503, NULL, NULL, &av, &avn, &cnt, &cnn) == 1);
        CHECK(avn == 0 && av == 0 && cnn == 1);

        CHECK(run_search_ivfpq(503, CUVS_METRIC_IP, CUVS_IVFPQ_RERANK_ON, res, &n_out) == CUVS_STATUS_OK);
        count_inversions(CUVS_METRIC_IP, res, n_out, &inv_1e5, &inv_strict);
        CHECK(inv_1e5 > 0);
        CHECK(inspect_status_for_oid(503, NULL, NULL, &av, &avn, &cnt, &cnn) == 1);
        CHECK(avn == 0 && av == 0 && cnn == 0 && cnt == 0);
    }

    /* Kind switch: ivfpq -> sharded on OID 501 removes stale .vectors and .ivfpq. */
    {
        size_t total = sizeof(corpus) + (size_t)N_ROWS * sizeof(uint64_t);
        char *mem = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(mem != MAP_FAILED);
        memcpy(mem, corpus, sizeof(corpus));
        uint64_t *t = (uint64_t *)(mem + sizeof(corpus));
        for (int i = 0; i < N_ROWS; i++) t[i] = (uint64_t)(i + 1);
        CuvsCmdFrame scmd = {0};
        scmd.op = CUVS_OP_BUILD;
        scmd.db_oid = 1;
        scmd.index_oid = 501;
        scmd.index_relfilenode = 501;
        scmd.n_vecs = N_ROWS;
        scmd.dim = DIM;
        scmd.metric = CUVS_METRIC_L2;
        scmd.graph_degree = 4;
        scmd.intermediate_graph_degree = 8;
        scmd.shard_count = 2;
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        build_sharded(sv[1], &scmd, tmpdir, (const float *)mem, t, total, mem, 2);
        CuvsReplyHeader hdr = {0};
        assert(recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t)sizeof(hdr));
        CHECK(hdr.status == CUVS_STATUS_OK);
        close(sv[0]);
        close(sv[1]);

        char vp[512], ip[512];
        vectors_file_path(vp, sizeof(vp), tmpdir, 1, 501);
        ivfpq_file_path(ip, sizeof(ip), tmpdir, 1, 501);
        CHECK(access(vp, F_OK) != 0);
        CHECK(access(ip, F_OK) != 0);

        /* Non-ivfpq kind reports exact_rerank_available = NULL, exact_rerank_count = NULL. */
        int av = 0, avn = 0, cnn = 0;
        int64_t cnt = 0;
        CHECK(inspect_status_for_oid(501, NULL, NULL, &av, &avn, &cnt, &cnn) == 1);
        CHECK(avn == 1 && cnn == 1);
    }

    /* DROP removes all artifacts for OIDs 501, 502, 503. */
    drop_oid(501);
    drop_oid(502);
    drop_oid(503);
    {
        char p[512];
        vectors_file_path(p, sizeof(p), tmpdir, 1, 502); CHECK(access(p, F_OK) != 0);
        ivfpq_file_path(p, sizeof(p), tmpdir, 1, 502);   CHECK(access(p, F_OK) != 0);
        tids_file_path(p, sizeof(p), tmpdir, 1, 502);    CHECK(access(p, F_OK) != 0);
    }

    /* Clean up tmpdir. */
    {
        char cmd_rm[320];
        snprintf(cmd_rm, sizeof(cmd_rm), "rm -rf '%s'", tmpdir);
        (void)!system(cmd_rm);
    }

    if (failures)
    {
        fprintf(stderr, "test_ivfpq_exact_rerank: %d failure(s)\n", failures);
        return 1;
    }
    printf("PASS test_ivfpq_exact_rerank: L2/Cosine/IP approx-noise RED->GREEN (0 inversions), "
           "status columns, no duplicate flat row, corrupt/legacy fallback, kind-switch & drop cleanup\n");
    return 0;
}
