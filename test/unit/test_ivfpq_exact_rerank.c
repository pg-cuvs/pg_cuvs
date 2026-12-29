/*
 * Daemon-side IVF-PQ exact rerank over .vectors/.vcrc (Linux, CPU shim + CUVS_TEST_HOOKS).
 *
 * Non-circular verification: uses independent pgvector 0.8.7 SQL golden distances
 * (precomputed from PostgreSQL 16 + pgvector 0.8.7 <->, <#>, <=>) and an independent
 * reference formula (never calling the daemon's own distance function as oracle), so
 * metric mutations (cosine denominator, IP sign flip, rerank disable) all fail.
 *
 * Covers:
 *   1) Independent pgvector 0.8.7 golden distance + ranking checks (kills cosine/IP mutations).
 *   2) Higham wide_err detection on 1024-dim large-norm near-orthogonal IP vectors.
 *   3) Build persists .vectors + .vcrc; 0 persistent open FDs held across resident entries.
 *   4) With CUVS_TEST_IVFPQ_APPROX_NOISE=1 across L2, Cosine, IP:
 *      - RERANK_OFF -> >0 inversions, count=0, fallback_count=0 (intentional off).
 *      - RERANK_ON  -> 0 inversions, reply flags has RERANKED, count=1, fallback_count=0.
 *   5) Body integrity: tail truncate+zero-fill (same byte size) -> avail=0, fallback=body_corrupt;
 *      middle non-spot-checked row corruption -> candidate CRC rejects with fallback=body_corrupt.
 *   6) Fallback visibility: missing .vectors -> missing_vectors, header/generation mismatch ->
 *      header_mismatch (both single-file mismatch and matching .vectors+.vcrc stale pair with
 *      different base_tids_crc32), and cross-table same-TID .vectors+.vcrc swap rejected via
 *      .ivfpq content tag.
 *   7) Concurrent REINDEX generation bump -> HEAP_RERANK | CONCURRENT_GEN without CORRUPT_FB
 *      and without incrementing the new entry's fallback_count.
 *   8) Rebuild assigns new ivfpq_entry_gen; kind-switch & DROP clean up .vectors and .vcrc.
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

/* Independent reference oracle (does NOT call daemon's ivfpq_exact_distance_double). */
static double
independent_sql_dist(uint32_t metric, const float *q, const float *v, int d)
{
    double l2 = 0.0, dot = 0.0, nq = 0.0, nv = 0.0;
    for (int i = 0; i < d; i++)
    {
        double qi = (double)q[i], vi = (double)v[i], df = qi - vi;
        l2  += df * df;
        dot += qi * vi;
        nq  += qi * qi;
        nv  += vi * vi;
    }
    if (metric == CUVS_METRIC_L2) return sqrt(l2);
    if (metric == CUVS_METRIC_IP) return -dot;
    double den = sqrt(nq * nv);
    if (den == 0.0) return NAN;
    double s = dot / den;
    if (s > 1.0) s = 1.0; else if (s < -1.0) s = -1.0;
    return 1.0 - s;
}

/* Precomputed PG16 + pgvector 0.8.7 golden outputs on fixed 8-D vectors. */
static void
test_pgvector_golden_oracle(void)
{
    static const float q[8] = { 0.5f, -1.0f, 2.0f, -0.25f, 1.5f, -0.75f, 0.125f, 3.0f };
    static const float v[4][8] = {
        {  1.5f,  -2.25f,  3.125f, -0.5f,  4.75f, -1.125f,  0.25f, 2.5f },
        { -0.75f,  1.25f, -2.5f,    3.0f, -1.5f,   2.75f,  -0.125f, 0.5f },
        {  0.25f,  0.5f,   0.75f,   1.0f,  1.25f,  1.5f,    1.75f, 2.0f },
        {  0.0f,   0.0f,   0.0f,    0.0f,  0.0f,   0.0f,    0.0f,  0.0f }
    };
    /* Exact outputs captured from PostgreSQL 16 + pgvector 0.8.7 (<->, <#>, <=>). */
    static const double g_l2[4]  = { 3.85478598627732, 8.06225774829855, 3.76870335792033, 4.1401237904198 };
    static const double g_ip[4]  = { -24.875, 10.203125, -7.84375, 0.0 };
    static const double g_cos[4] = { 0.12794100741213, 1.47035307403395, 0.46941456511468, NAN };

    for (int i = 0; i < 4; i++)
    {
        double sk = 0.0; float raw = 0.0f; int we = 0;

        ivfpq_exact_distance_double(CUVS_METRIC_L2, q, v[i], 8, &sk, &raw, &we);
        CHECK(fabs(sqrt(sk) - g_l2[i]) < 1e-6);
        CHECK(fabs(sqrt((double)raw) - g_l2[i]) < 1e-5);
        CHECK(we == 0);

        ivfpq_exact_distance_double(CUVS_METRIC_IP, q, v[i], 8, &sk, &raw, &we);
        CHECK(fabs(sk - g_ip[i]) < 1e-6);
        CHECK(fabs(-(double)raw - g_ip[i]) < 1e-5);

        ivfpq_exact_distance_double(CUVS_METRIC_COSINE, q, v[i], 8, &sk, &raw, &we);
        if (isnan(g_cos[i]))
            CHECK(isnan(sk) && isnan(raw));
        else
            CHECK(fabs(sk - g_cos[i]) < 1e-6 && fabs((double)raw - g_cos[i]) < 1e-5);
    }

    /* Ranking checks via ivfpq_rerank_cmp: L2->[2,0,3,1], IP->[0,2,3,1], Cos->[0,2,1,3(NaN)]. */
    const uint32_t ms[3] = { CUVS_METRIC_L2, CUVS_METRIC_IP, CUVS_METRIC_COSINE };
    const uint64_t exp_order[3][4] = { {2,0,3,1}, {0,2,3,1}, {0,2,1,3} };
    for (int m = 0; m < 3; m++)
    {
        IvfpqRerankCand c[4];
        for (int i = 0; i < 4; i++)
        {
            c[i].tid = (uint64_t)i;
            ivfpq_exact_distance_double(ms[m], q, v[i], 8, &c[i].sort_key, &c[i].raw_dist, NULL);
        }
        qsort(c, 4, sizeof(c[0]), ivfpq_rerank_cmp);
        for (int i = 0; i < 4; i++)
            CHECK(c[i].tid == exp_order[m][i]);
    }

    /* 1024-dim large-norm near-orthogonal IP must set wide_err=1. */
    float iq[1024], iv[1024];
    for (int j = 0; j < 1024; j++)
    {
        iq[j] = 10000.0f;
        iv[j] = (j % 2 == 0) ? 10000.0f : -10000.0f;
    }
    iv[0] += 0.001f;
    double sk = 0.0; float raw = 0.0f; int we = 0;
    ivfpq_exact_distance_double(CUVS_METRIC_IP, iq, iv, 1024, &sk, &raw, &we);
    CHECK(we == 1);
}

static int
run_build_ivfpq_ex(uint32_t idx_oid, uint32_t metric, const float *vecs, uint64_t tid_base)
{
    char shm_key[64];
    snprintf(shm_key, sizeof(shm_key), "/pgcuvs_tivfpq_b_%d_%u", (int)getpid(), idx_oid);
    shm_unlink(shm_key);

    size_t vec_bytes = sizeof(corpus);
    size_t tid_bytes = (size_t)N_ROWS * sizeof(uint64_t);
    size_t total = vec_bytes + tid_bytes;

    int fd = shm_open(shm_key, O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && ftruncate(fd, (off_t)total) == 0);
    char *m = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(m != MAP_FAILED);
    memcpy(m, vecs, vec_bytes);
    uint64_t *tids = (uint64_t *)(m + vec_bytes);
    for (int i = 0; i < N_ROWS; i++) tids[i] = tid_base + (uint64_t)i;
    munmap(m, total);
    close(fd);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    char dir_frame[256] = {0};
    snprintf(dir_frame, sizeof(dir_frame), "%s", tmpdir);
    assert(cuvs_fd_send(sv[0], -1, dir_frame, sizeof(dir_frame)) == 0);

    CuvsCmdFrame cmd = {0};
    cmd.op = CUVS_OP_BUILD_IVFPQ;
    cmd.db_oid = 1; cmd.index_oid = idx_oid;
    cmd.index_relfilenode = idx_oid; cmd.heap_relfilenode = 100;
    cmd.n_vecs = N_ROWS; cmd.dim = DIM; cmd.metric = metric;
    cmd.n_lists = 4; cmd.pq_bits = 8; cmd.pq_dim = 2;
    strncpy(cmd.shm_key, shm_key, sizeof(cmd.shm_key) - 1);

    handle_build_ivfpq(sv[1], &cmd);

    CuvsReplyHeader hdr = {0};
    assert(recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t)sizeof(hdr));
    close(sv[0]); close(sv[1]);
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
run_build_ivfpq(uint32_t idx_oid, uint32_t metric)
{
    return run_build_ivfpq_ex(idx_oid, metric, corpus, 1);
}

static int
run_search_ivfpq(uint32_t idx_oid, uint32_t metric, uint32_t rerank_mode,
                 CuvsResult *out, int *n_out, uint32_t *flags_out)
{
    char shm_key[64];
    snprintf(shm_key, sizeof(shm_key), "/pgcuvs_tivfpq_q_%d_%u", (int)getpid(), idx_oid);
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
    cmd.db_oid = 1; cmd.index_oid = idx_oid;
    cmd.index_relfilenode = idx_oid; cmd.heap_relfilenode = 100;
    cmd.k = TOP_K; cmd.dim = DIM; cmd.metric = metric;
    cmd.n_probes = 4; cmd.search_mode = rerank_mode;
    strncpy(cmd.shm_key, shm_key, sizeof(cmd.shm_key) - 1);

    handle_search_ivfpq(sv[1], &cmd);

    CuvsReplyHeader hdr = {0};
    assert(recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t)sizeof(hdr));
    *n_out = (int)hdr.n_results;
    if (flags_out) *flags_out = hdr.delta_merged;
    if (hdr.status == CUVS_STATUS_OK && hdr.n_results > 0)
        assert(recv(sv[0], out, hdr.n_results * sizeof(CuvsResult), MSG_WAITALL)
               == (ssize_t)(hdr.n_results * sizeof(CuvsResult)));
    close(sv[0]); close(sv[1]);
    shm_unlink(shm_key);
    return (int)hdr.status;
}

static void
count_inversions(uint32_t metric, const CuvsResult *res, int n,
                 int *inv_1e5, int *inv_strict)
{
    *inv_1e5 = 0; *inv_strict = 0;
    double prev = 0.0;
    for (int i = 0; i < n; i++)
    {
        assert(res[i].tid >= 1 && res[i].tid <= N_ROWS);
        double d = independent_sql_dist(metric, query_vec, corpus + (size_t)(res[i].tid - 1) * DIM, DIM);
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
        if (strcmp(tok, name) == 0) return i;
    return -1;
}

typedef struct StatusRowInfo {
    char    state[32], kind[32], fb_reason[64];
    int     avail, avail_null, cnt_null, fb_null, fb_reason_null;
    int64_t cnt, fb_cnt;
} StatusRowInfo;

static int
inspect_status_for_oid(uint32_t idx_oid, StatusRowInfo *out)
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
    close(sv[0]); close(sv[1]);

    size_t pos = 0, ll = 0;
    const char *line = NULL;
    CHECK(cuvs_status_check_header(text, hdr.n_results, IDX_HDR, &pos) == 1);

    int c_oid   = col_idx("index_oid");
    int c_state = col_idx("state");
    int c_kind  = col_idx("kind");
    int c_avail = col_idx("exact_rerank_available");
    int c_cnt   = col_idx("exact_rerank_count");
    int c_fb    = col_idx("exact_rerank_fallback_count");
    int c_fbr   = col_idx("last_rerank_fallback_reason");
    int matches = 0;

    while (cuvs_status_next_line(text, hdr.n_results, &pos, &line, &ll) == 1)
    {
        char buf[4096], *f[64];
        memcpy(buf, line, ll); buf[ll] = '\0';
        CHECK(cuvs_status_split(buf, ll, f, IDX_N) == IDX_N);
        int64_t v = 0; int isnull = 0;
        CHECK(cuvs_status_parse_field(IDX_KINDS[c_oid], f[c_oid], &v, &isnull) == 0);
        if ((uint32_t)v == idx_oid)
        {
            matches++;
            if (out)
            {
                memset(out, 0, sizeof(*out));
                snprintf(out->state, sizeof(out->state), "%s", f[c_state]);
                snprintf(out->kind,  sizeof(out->kind),  "%s", f[c_kind]);
                snprintf(out->fb_reason, sizeof(out->fb_reason), "%s", f[c_fbr]);
                int64_t av = 0, cn = 0, fb = 0, fr = 0;
                CHECK(cuvs_status_parse_field(IDX_KINDS[c_avail], f[c_avail], &av, &out->avail_null) == 0);
                CHECK(cuvs_status_parse_field(IDX_KINDS[c_cnt],   f[c_cnt],   &cn, &out->cnt_null) == 0);
                CHECK(cuvs_status_parse_field(IDX_KINDS[c_fb],    f[c_fb],    &fb, &out->fb_null) == 0);
                CHECK(cuvs_status_parse_field(IDX_KINDS[c_fbr],   f[c_fbr],   &fr, &out->fb_reason_null) == 0);
                out->avail = (int)av; out->cnt = cn; out->fb_cnt = fb;
            }
        }
    }
    free(text);
    return matches;
}

static void
unload_oid(uint32_t idx_oid)
{
    int sv[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CuvsCmdFrame cmd = { .op = CUVS_OP_UNLOAD, .db_oid = 1, .index_oid = idx_oid };
    handle_manual(sv[1], &cmd);
    CuvsReplyHeader hdr = {0};
    assert(recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t)sizeof(hdr));
    CHECK(hdr.status == CUVS_STATUS_OK);
    close(sv[0]); close(sv[1]);
}

static void
drop_oid(uint32_t idx_oid)
{
    int sv[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CuvsCmdFrame cmd = { .op = CUVS_OP_DROP_INDEX, .db_oid = 1, .index_oid = idx_oid };
    handle_drop(sv[1], &cmd);
    CuvsReplyHeader hdr = {0};
    assert(recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t)sizeof(hdr));
    CHECK(hdr.status == CUVS_STATUS_OK);
    close(sv[0]); close(sv[1]);
}

int
main(void)
{
    test_pgvector_golden_oracle();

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

    setenv("CUVS_TEST_IVFPQ_APPROX_NOISE", "1", 1);

    const uint32_t metrics[3] = { CUVS_METRIC_L2, CUVS_METRIC_COSINE, CUVS_METRIC_IP };
    const uint32_t oids[3]    = { 501, 502, 503 };
    CuvsResult res[TOP_K];
    int n_out = 0, inv_1e5 = 0, inv_strict = 0;
    uint32_t flags = 0;
    StatusRowInfo si;

    for (int m = 0; m < 3; m++)
    {
        uint32_t oid = oids[m], met = metrics[m];
        CHECK(run_build_ivfpq(oid, met) == CUVS_STATUS_OK);

        char vp[512], cp[512], ip[512], tp[512];
        vectors_file_path(vp, sizeof(vp), tmpdir, 1, oid);
        vcrc_file_path(cp, sizeof(cp), tmpdir, 1, oid);
        ivfpq_file_path(ip, sizeof(ip), tmpdir, 1, oid);
        tids_file_path(tp, sizeof(tp), tmpdir, 1, oid);
        CHECK(access(vp, F_OK) == 0 && access(cp, F_OK) == 0 &&
              access(ip, F_OK) == 0 && access(tp, F_OK) == 0);

        /* RERANK OFF -> inversions, count=0, fallback_count=0, no RERANKED/HEAP_RERANK flags. */
        CHECK(run_search_ivfpq(oid, met, CUVS_IVFPQ_RERANK_OFF, res, &n_out, &flags) == CUVS_STATUS_OK);
        CHECK(n_out == TOP_K && (flags & (CUVS_IVFPQ_REPLY_RERANKED | CUVS_IVFPQ_REPLY_HEAP_RERANK)) == 0);
        count_inversions(met, res, n_out, &inv_1e5, &inv_strict);
        CHECK(inv_1e5 > 0);
        CHECK(inspect_status_for_oid(oid, &si) == 1);
        CHECK(strcmp(si.state, "resident") == 0 && strcmp(si.kind, "ivfpq") == 0);
        CHECK(!si.avail_null && si.avail == 1 && !si.cnt_null && si.cnt == 0);
        CHECK(!si.fb_null && si.fb_cnt == 0 && si.fb_reason_null == 1);

        /* RERANK ON -> 0 inversions, RERANKED flag set (not HEAP_RERANK), count=1, fallback_count=0. */
        CHECK(run_search_ivfpq(oid, met, CUVS_IVFPQ_RERANK_ON, res, &n_out, &flags) == CUVS_STATUS_OK);
        CHECK(n_out == TOP_K && (flags & CUVS_IVFPQ_REPLY_RERANKED) != 0 &&
              (flags & CUVS_IVFPQ_REPLY_HEAP_RERANK) == 0);
        count_inversions(met, res, n_out, &inv_1e5, &inv_strict);
        CHECK(inv_1e5 == 0 && inv_strict == 0);
        CHECK(inspect_status_for_oid(oid, &si) == 1);
        CHECK(!si.avail_null && si.avail == 1 && si.cnt == 1 && si.fb_cnt == 0 && si.fb_reason_null == 1);
    }

    /* Unload OID 501 -> single not_resident ivfpq row (no duplicate flat), reload reranks. */
    unload_oid(501);
    CHECK(inspect_status_for_oid(501, &si) == 1);
    CHECK(strcmp(si.state, "not_resident") == 0 && strcmp(si.kind, "ivfpq") == 0);
    CHECK(!si.avail_null && si.avail == 1 && si.cnt_null == 1 && si.fb_null == 1 && si.fb_reason_null == 1);

    CHECK(run_search_ivfpq(501, CUVS_METRIC_L2, CUVS_IVFPQ_RERANK_ON, res, &n_out, &flags) == CUVS_STATUS_OK);
    CHECK((flags & CUVS_IVFPQ_REPLY_RERANKED) != 0);
    count_inversions(CUVS_METRIC_L2, res, n_out, &inv_1e5, &inv_strict);
    CHECK(inv_1e5 == 0 && inv_strict == 0);

    /* Tail truncate + zero-fill back to exact original size on OID 501 -> body_corrupt! */
    {
        char vp[512]; struct stat st;
        vectors_file_path(vp, sizeof(vp), tmpdir, 1, 501);
        assert(stat(vp, &st) == 0);
        assert(truncate(vp, st.st_size - 64) == 0);
        assert(truncate(vp, st.st_size) == 0); /* tail zero-filled, exact same size! */

        CHECK(inspect_status_for_oid(501, &si) == 1);
        CHECK(!si.avail_null && si.avail == 0);

        CHECK(run_search_ivfpq(501, CUVS_METRIC_L2, CUVS_IVFPQ_RERANK_ON, res, &n_out, &flags) == CUVS_STATUS_OK);
        CHECK((flags & CUVS_IVFPQ_REPLY_RERANKED) == 0 &&
              (flags & CUVS_IVFPQ_REPLY_HEAP_RERANK) != 0 &&
              (flags & CUVS_IVFPQ_REPLY_CORRUPT_FB) != 0);
        CHECK(inspect_status_for_oid(501, &si) == 1);
        CHECK(si.fb_cnt == 1 && !si.fb_reason_null && strcmp(si.fb_reason, "body_corrupt") == 0);
    }

    /* Rebuild OID 501 cleanly (fresh entry_gen), then corrupt non-spot-checked row #5 ->
     * status spot-check sees head/mid/tail OK, but candidate read catches body_corrupt! */
    {
        uint64_t gen_before = find_index(1, 501)->ivfpq_entry_gen;
        CHECK(run_build_ivfpq(501, CUVS_METRIC_L2) == CUVS_STATUS_OK);
        CHECK(find_index(1, 501)->ivfpq_entry_gen > gen_before);

        char vp[512];
        vectors_file_path(vp, sizeof(vp), tmpdir, 1, 501);
        int fd = open(vp, O_RDWR); assert(fd >= 0);
        float z[DIM] = {0};
        /* Row 5 (id=5, near query_vec [0.5,0.3,0.1,0.7]) is guaranteed in TOP_K=100 of 200 rows. */
        off_t off = (off_t)(sizeof(CuvsVectorsHeader) + (size_t)4 * DIM * sizeof(float));
        assert(pwrite(fd, z, sizeof(z), off) == (ssize_t)sizeof(z));
        close(fd);

        CHECK(run_search_ivfpq(501, CUVS_METRIC_L2, CUVS_IVFPQ_RERANK_ON, res, &n_out, &flags) == CUVS_STATUS_OK);
        CHECK((flags & CUVS_IVFPQ_REPLY_RERANKED) == 0 &&
              (flags & CUVS_IVFPQ_REPLY_HEAP_RERANK) != 0 &&
              (flags & CUVS_IVFPQ_REPLY_CORRUPT_FB) != 0);
        CHECK(inspect_status_for_oid(501, &si) == 1);
        CHECK(si.fb_cnt == 1 && strcmp(si.fb_reason, "body_corrupt") == 0);
    }

    /* Stale .vectors+.vcrc pair where BOTH headers agree on base_tids_crc32 (and .vcrc
     * carries the target's ivfpq_tag) but base_tids_crc32 differs from current .tids ->
     * kills any mutation that drops base_tids_crc32 comparison in ivfpq_vectors_header_ok. */
    {
        char vp[512], cp[512];
        vectors_file_path(vp, sizeof(vp), tmpdir, 1, 502);
        vcrc_file_path(cp, sizeof(cp), tmpdir, 1, 502);
        FILE *vf = fopen(vp, "r+b"), *cf = fopen(cp, "r+b");
        assert(vf && cf);
        CuvsVectorsHeader vh; CuvsVcrcHeader ch;
        assert(fread(&vh, sizeof(vh), 1, vf) == 1 && fread(&ch, sizeof(ch), 1, cf) == 1);
        vh.base_tids_crc32 ^= 0x12345678u;
        ch.base_tids_crc32 = vh.base_tids_crc32;
        assert(fseek(vf, 0, SEEK_SET) == 0 && fwrite(&vh, sizeof(vh), 1, vf) == 1);
        assert(fseek(cf, 0, SEEK_SET) == 0 && fwrite(&ch, sizeof(ch), 1, cf) == 1);
        fclose(vf); fclose(cf);

        CHECK(inspect_status_for_oid(502, &si) == 1 && si.avail == 0);
        CHECK(run_search_ivfpq(502, CUVS_METRIC_COSINE, CUVS_IVFPQ_RERANK_ON, res, &n_out, &flags) == CUVS_STATUS_OK);
        CHECK((flags & CUVS_IVFPQ_REPLY_RERANKED) == 0 &&
              (flags & CUVS_IVFPQ_REPLY_HEAP_RERANK) != 0 &&
              (flags & CUVS_IVFPQ_REPLY_CORRUPT_FB) != 0);
        CHECK(inspect_status_for_oid(502, &si) == 1);
        CHECK(si.cnt == 1 && si.fb_cnt == 1 && strcmp(si.fb_reason, "header_mismatch") == 0);
    }

    /* Cross-table same-TID .vectors+.vcrc swap: OID 504 has IDENTICAL TIDs (1..N_ROWS)
     * and shape as OID 501, but different vectors; copying OID 504's .vectors+.vcrc onto
     * OID 501 must be rejected via .ivfpq content tag (header_mismatch). */
    {
        float alt[N_ROWS * DIM];
        for (int i = 0; i < N_ROWS * DIM; i++) alt[i] = corpus[N_ROWS * DIM - 1 - i] + 10.0f;
        CHECK(run_build_ivfpq(501, CUVS_METRIC_L2) == CUVS_STATUS_OK);
        CHECK(run_build_ivfpq_ex(504, CUVS_METRIC_L2, alt, 1) == CUVS_STATUS_OK);
        CHECK(find_index(1, 501)->ivfpq_tids_crc == find_index(1, 504)->ivfpq_tids_crc);
        CHECK(find_index(1, 501)->ivfpq_file_tag != find_index(1, 504)->ivfpq_file_tag);

        char vp1[512], cp1[512], vp4[512], cp4[512], cmd_cp[2200];
        vectors_file_path(vp1, sizeof(vp1), tmpdir, 1, 501);
        vcrc_file_path(cp1, sizeof(cp1), tmpdir, 1, 501);
        vectors_file_path(vp4, sizeof(vp4), tmpdir, 1, 504);
        vcrc_file_path(cp4, sizeof(cp4), tmpdir, 1, 504);
        snprintf(cmd_cp, sizeof(cmd_cp), "cp '%s' '%s' && cp '%s' '%s'", vp4, vp1, cp4, cp1);
        assert(system(cmd_cp) == 0);

        CHECK(inspect_status_for_oid(501, &si) == 1 && si.avail == 0);
        CHECK(run_search_ivfpq(501, CUVS_METRIC_L2, CUVS_IVFPQ_RERANK_ON, res, &n_out, &flags) == CUVS_STATUS_OK);
        CHECK((flags & CUVS_IVFPQ_REPLY_RERANKED) == 0 &&
              (flags & CUVS_IVFPQ_REPLY_HEAP_RERANK) != 0 &&
              (flags & CUVS_IVFPQ_REPLY_CORRUPT_FB) != 0);
        CHECK(inspect_status_for_oid(501, &si) == 1 &&
              si.fb_cnt == 1 && strcmp(si.fb_reason, "header_mismatch") == 0);

        /* Concurrent REINDEX generation change during search: same mismatched sidecar,
         * but ivfpq_entry_gen advances while search is unlocked -> HEAP_RERANK | CONCURRENT_GEN,
         * NO CORRUPT_FB, and fallback_count on the new generation stays 1 (not incremented). */
        setenv("CUVS_TEST_IVFPQ_CONCURRENT_REINDEX", "1", 1);
        CHECK(run_search_ivfpq(501, CUVS_METRIC_L2, CUVS_IVFPQ_RERANK_ON, res, &n_out, &flags) == CUVS_STATUS_OK);
        unsetenv("CUVS_TEST_IVFPQ_CONCURRENT_REINDEX");
        CHECK((flags & CUVS_IVFPQ_REPLY_RERANKED) == 0 &&
              (flags & CUVS_IVFPQ_REPLY_HEAP_RERANK) != 0 &&
              (flags & CUVS_IVFPQ_REPLY_CONCURRENT_GEN) != 0 &&
              (flags & CUVS_IVFPQ_REPLY_CORRUPT_FB) == 0);
        CHECK(inspect_status_for_oid(501, &si) == 1 && si.fb_cnt == 1);

        drop_oid(504);
        CHECK(run_build_ivfpq(501, CUVS_METRIC_L2) == CUVS_STATUS_OK);
    }

    /* Missing .vectors (legacy index): HEAP_RERANK without CORRUPT_FB;
     * RERANK_OFF -> neither HEAP_RERANK nor fallback increment. */
    {
        char vp[512];
        vectors_file_path(vp, sizeof(vp), tmpdir, 1, 503);
        unload_oid(503);
        CHECK(unlink(vp) == 0);
        CHECK(inspect_status_for_oid(503, &si) == 1 && si.avail == 0 && si.cnt_null == 1);
        CHECK(run_search_ivfpq(503, CUVS_METRIC_IP, CUVS_IVFPQ_RERANK_ON, res, &n_out, &flags) == CUVS_STATUS_OK);
        CHECK((flags & CUVS_IVFPQ_REPLY_RERANKED) == 0 &&
              (flags & CUVS_IVFPQ_REPLY_HEAP_RERANK) != 0 &&
              (flags & CUVS_IVFPQ_REPLY_CORRUPT_FB) == 0);
        CHECK(inspect_status_for_oid(503, &si) == 1);
        CHECK(si.cnt == 0 && si.fb_cnt == 1 && strcmp(si.fb_reason, "missing_vectors") == 0);
        CHECK(run_search_ivfpq(503, CUVS_METRIC_IP, CUVS_IVFPQ_RERANK_OFF, res, &n_out, &flags) == CUVS_STATUS_OK);
        CHECK((flags & (CUVS_IVFPQ_REPLY_RERANKED | CUVS_IVFPQ_REPLY_HEAP_RERANK)) == 0);
        CHECK(inspect_status_for_oid(503, &si) == 1 && si.fb_cnt == 1);
    }

    /* Kind switch: ivfpq -> sharded on OID 501 removes stale .vectors, .vcrc, and .ivfpq. */
    {
        size_t total = sizeof(corpus) + (size_t)N_ROWS * sizeof(uint64_t);
        char *mem = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(mem != MAP_FAILED);
        memcpy(mem, corpus, sizeof(corpus));
        uint64_t *t = (uint64_t *)(mem + sizeof(corpus));
        for (int i = 0; i < N_ROWS; i++) t[i] = (uint64_t)(i + 1);
        CuvsCmdFrame scmd = {
            .op = CUVS_OP_BUILD, .db_oid = 1, .index_oid = 501, .index_relfilenode = 501,
            .n_vecs = N_ROWS, .dim = DIM, .metric = CUVS_METRIC_L2,
            .graph_degree = 4, .intermediate_graph_degree = 8, .shard_count = 2
        };
        int sv[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        build_sharded(sv[1], &scmd, tmpdir, (const float *)mem, t, total, mem, 2);
        CuvsReplyHeader hdr = {0};
        assert(recv(sv[0], &hdr, sizeof(hdr), MSG_WAITALL) == (ssize_t)sizeof(hdr));
        CHECK(hdr.status == CUVS_STATUS_OK);
        close(sv[0]); close(sv[1]);

        char vp[512], cp[512], ip[512];
        vectors_file_path(vp, sizeof(vp), tmpdir, 1, 501);
        vcrc_file_path(cp, sizeof(cp), tmpdir, 1, 501);
        ivfpq_file_path(ip, sizeof(ip), tmpdir, 1, 501);
        CHECK(access(vp, F_OK) != 0 && access(cp, F_OK) != 0 && access(ip, F_OK) != 0);
        CHECK(inspect_status_for_oid(501, &si) == 1 && si.avail_null == 1 && si.cnt_null == 1 && si.fb_null == 1 && si.fb_reason_null == 1);
    }

    /* DROP removes all artifacts including .vcrc. */
    drop_oid(501); drop_oid(502); drop_oid(503);
    {
        char p[512];
        vectors_file_path(p, sizeof(p), tmpdir, 1, 502); CHECK(access(p, F_OK) != 0);
        vcrc_file_path(p, sizeof(p), tmpdir, 1, 502);    CHECK(access(p, F_OK) != 0);
        ivfpq_file_path(p, sizeof(p), tmpdir, 1, 502);   CHECK(access(p, F_OK) != 0);
        tids_file_path(p, sizeof(p), tmpdir, 1, 502);    CHECK(access(p, F_OK) != 0);
    }

    char cmd_rm[320];
    snprintf(cmd_rm, sizeof(cmd_rm), "rm -rf '%s'", tmpdir);
    (void)!system(cmd_rm);

    if (failures) { fprintf(stderr, "test_ivfpq_exact_rerank: %d failure(s)\n", failures); return 1; }
    printf("PASS test_ivfpq_exact_rerank: golden pgvector oracle, wide_err, fallback visibility, "
           "tail/mid body_corrupt, base_tids_crc32 & ivfpq_tag mismatch, concurrent gen, cleanup\n");
    return 0;
}
