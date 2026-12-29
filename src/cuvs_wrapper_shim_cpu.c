/*
 * cuvs_wrapper_shim_cpu.c — CPU-reference shim for cuvs_wrapper.h (CI Tier 1).
 *
 * Replaces the real cuVS/CUDA wrapper (cuvs_wrapper.cu) with a pure-C, CUDA-free
 * implementation so the daemon + extension build and run on a hosted GitHub
 * runner with no GPU. Selected by `make PGCUVS_CPU_SHIM=1` (see Makefile).
 *
 * Design (design/ci-strategy.md, ADR-067):
 *   - opaque handles (CuvsCagraIndex/BfIndex/IvfPqIndex/HnswIndex) = host copy of
 *     the corpus { float *vecs; int64_t n; int dim; uint32_t metric; }.
 *   - every search is EXACT brute-force k-NN → it is the ground truth, so SQL
 *     recall asserts pass and search_mode/IPC/fail-closed logic is exercised for
 *     real. Graph/PQ params are ignored (approximate-recall regression is a
 *     Tier-2-only concern).
 *   - VRAM accounting is a deterministic in-process counter so evict_lru / VRAM
 *     budget / OOM logic runs without a GPU (ADR-065: budget is daemon
 *     self-accounting, so a fake total is all the daemon needs).
 *
 * Metric conventions MATCH cuvs_wrapper.cu (cuvs_distance_type): L2 -> squared L2
 * (L2Expanded), COSINE -> 1 - cosine_sim (CosineExpanded), IP -> raw +dot
 * (InnerProduct, measured on an A100 in #102 — the GPU hands back the dot
 * product unnegated). So L2/cosine are smaller-is-nearer and sort ascending
 * while IP is larger-is-nearer and sorts descending, matching delta_cand_cmp in
 * the daemon. Ties broken by item_id for determinism.
 */

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "cuvs_wrapper.h"
#include "cuvs_cagra_fold.h"

CuvsCagraResidentSearchStatus
cuvs_legacy_graph_prepare(CuvsCagraIndex index, int device, const CuvsLegacyGraphShape *shape,
                          CuvsExtraSearchStop should_yield, void *arg, CuvsLegacyGraphSlot **out)
{
    (void) index;
    (void) device;
    (void) shape;
    (void) should_yield;
    (void) arg;
    *out = NULL;
    return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
}

CuvsCagraResidentSearchStatus
cuvs_legacy_graph_replay(CuvsLegacyGraphSlot *slot, const float *query, CuvsSearchResult *out)
{
    (void) slot;
    (void) query;
    (void) out;
    return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
}

bool
cuvs_legacy_graph_free(CuvsLegacyGraphSlot *slot)
{
    return slot == NULL;
}
#include "cuvs_ipc.h"   /* CUVS_METRIC_* */
#include "cuvs_util.h"  /* cuvs_cagra_itopk_size, cuvs_cagra_degree_searchable */

/* ---- host index ---------------------------------------------------------- */
typedef struct ShimIndex {
    float   *vecs;   /* row-major [n*dim] */
    int64_t  n;
    int      dim;
    uint32_t metric;
    int      degree;  /* nominal graph_degree (the shim keeps no graph); 0 = unknown */
} ShimIndex;

static ShimIndex *
shim_new(const float *vecs, int64_t n, int dim, uint32_t metric)
{
    ShimIndex *ix = (ShimIndex *) calloc(1, sizeof(ShimIndex));
    if (!ix) return NULL;
    ix->n = n; ix->dim = dim; ix->metric = metric;
    if (n > 0 && dim > 0) {
        size_t bytes = (size_t)n * (size_t)dim * sizeof(float);
        ix->vecs = (float *) malloc(bytes);
        if (!ix->vecs) { free(ix); return NULL; }
        if (vecs) memcpy(ix->vecs, vecs, bytes);
        else      memset(ix->vecs, 0, bytes);
    }
    return ix;
}

static void
shim_free(ShimIndex *ix)
{
    if (!ix) return;
    free(ix->vecs);
    free(ix);
}

/* ---- exact metric distance, matches cuvs_distance_type ------------------- */
static float
shim_dist(const float *a, const float *b, int dim, uint32_t metric)
{
    if (metric == CUVS_METRIC_IP) {
        double dot = 0.0;
        for (int d = 0; d < dim; d++) dot += (double)a[d] * (double)b[d];
        return (float)dot;                         /* raw inner product */
    }
    if (metric == CUVS_METRIC_COSINE) {
        double dot = 0.0, na = 0.0, nb = 0.0;
        for (int d = 0; d < dim; d++) {
            dot += (double)a[d] * (double)b[d];
            na  += (double)a[d] * (double)a[d];
            nb  += (double)b[d] * (double)b[d];
        }
        double denom = sqrt(na) * sqrt(nb);
        if (denom == 0.0) return 1.0f;
        return (float)(1.0 - dot / denom);
    }
    /* L2Expanded = squared L2 */
    double s = 0.0;
    for (int d = 0; d < dim; d++) {
        double diff = (double)a[d] - (double)b[d];
        s += diff * diff;
    }
    return (float)s;
}

/* (distance, item_id) for sorting */
typedef struct { float dist; int64_t id; } ShimPair;

static int
shim_pair_cmp(const void *pa, const void *pb)
{
    const ShimPair *a = (const ShimPair *)pa, *b = (const ShimPair *)pb;
    if (a->dist < b->dist) return -1;
    if (a->dist > b->dist) return 1;
    if (a->id   < b->id)   return -1;   /* deterministic tiebreak */
    if (a->id   > b->id)   return 1;
    return 0;
}

/* IP only: distances are raw inner products, so nearest = LARGEST (#102). */
static int
shim_pair_cmp_ip(const void *pa, const void *pb)
{
    const ShimPair *a = (const ShimPair *)pa, *b = (const ShimPair *)pb;
    if (a->dist > b->dist) return -1;
    if (a->dist < b->dist) return 1;
    if (a->id   < b->id)   return -1;   /* deterministic tiebreak */
    if (a->id   > b->id)   return 1;
    return 0;
}

/* Exact top-k over ix, optionally excluding items whose bitset bit is set
 * (bit[id]=1 => EXCLUDE, pg_cuvs convention). Pads the tail per the TAIL
 * CONTRACT in cuvs_wrapper.h. */
static void
shim_topk(const ShimIndex *ix, const float *query, int dim, int top_k,
          const uint32_t *bitset, int64_t bitset_bits,
          CuvsSearchResult *results)
{
    uint32_t metric = ix ? ix->metric : CUVS_METRIC_L2;
    int64_t n = (ix && dim == ix->dim) ? ix->n : 0;
    ShimPair *pairs = (n > 0) ? (ShimPair *) malloc((size_t)n * sizeof(ShimPair)) : NULL;
    int64_t m = 0;

    for (int64_t i = 0; i < n; i++) {
        if (bitset && i < bitset_bits &&
            (bitset[i >> 5] & (1u << (i & 31))) != 0)
            continue;   /* excluded */
        pairs[m].dist = shim_dist(ix->vecs + (size_t)i * dim, query, dim, ix->metric);
        pairs[m].id   = i;
        m++;
    }
    if (m > 0)
        qsort(pairs, (size_t)m, sizeof(ShimPair),
              (metric == CUVS_METRIC_IP) ? shim_pair_cmp_ip : shim_pair_cmp);

    for (int j = 0; j < top_k; j++) {
        if (j < m) { results[j].item_id = pairs[j].id;  results[j].distance = pairs[j].dist; }
        else       { results[j].item_id = CUVS_PAD_ITEM_ID;
                     results[j].distance = cuvs_pad_distance(metric); }
    }
    free(pairs);
}

/* ---- serialize format (self-describing) --------------------------------- */
#define SHIM_MAGIC 0x53484d31u   /* "SHM1" */

static int
shim_write(const ShimIndex *ix, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint32_t magic = SHIM_MAGIC;
    int ok = (fwrite(&magic, sizeof(magic), 1, f) == 1)
          && (fwrite(&ix->metric, sizeof(ix->metric), 1, f) == 1)
          && (fwrite(&ix->dim, sizeof(ix->dim), 1, f) == 1)
          && (fwrite(&ix->n, sizeof(ix->n), 1, f) == 1);
    if (ok && ix->n > 0)
        ok = (fwrite(ix->vecs, sizeof(float), (size_t)ix->n * ix->dim, f)
              == (size_t)ix->n * ix->dim);
    /* Optional trailer: the nominal graph degree (files without it read as 0). */
    if (ok) ok = fwrite(&ix->degree, sizeof(ix->degree), 1, f) == 1;
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

static ShimIndex *
shim_read_file(FILE *f)
{
    uint32_t magic = 0, metric = 0;
    int dim = 0; int64_t n = 0;
    if (fread(&magic, sizeof(magic), 1, f) != 1 || magic != SHIM_MAGIC ||
        fread(&metric, sizeof(metric), 1, f) != 1 ||
        fread(&dim, sizeof(dim), 1, f) != 1 ||
        fread(&n, sizeof(n), 1, f) != 1) return NULL;
    ShimIndex *ix = shim_new(NULL, n, dim, metric);
    if (ix && n > 0 &&
        fread(ix->vecs, sizeof(float), (size_t)n * dim, f) != (size_t)n * dim) {
        shim_free(ix); return NULL;
    }
    if (ix && fread(&ix->degree, sizeof(ix->degree), 1, f) != 1)
        ix->degree = 0;
    return ix;
}

static ShimIndex *
shim_read(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    ShimIndex *ix = shim_read_file(f);
    fclose(f);
    return ix;
}

int
cuvs_rmm_pool_init(int device_id, size_t initial_pool_bytes, uint32_t maximum_percent)
{
    (void)device_id;
    (void)maximum_percent;
    /* A CPU shim must not claim it applied a GPU allocator. */
    return initial_pool_bytes == 0 ? 0 : 1;
}

size_t
cuvs_fold_prepare_prefix(CuvsCagraIndex *handle, uint64_t rows, int device)
{
    (void) handle;
    (void) rows;
    (void) device;
    return 0;
}

bool
cuvs_fold_prefix_available(CuvsCagraIndex handle, uint64_t rows)
{
    (void) handle;
    (void) rows;
    return false;
}

bool
cuvs_fold_prefix_expose(CuvsCagraIndex handle)
{
    (void) handle;
    return false;
}

size_t cuvs_rmm_pool_admission_used(int device_id, size_t sampled_used)
{
    (void)device_id;
    return sampled_used;
}
void *cuvs_fold_dataset_take(int device_id, size_t bytes, size_t *capacity)
{
    (void) device_id;
    (void) bytes;
    *capacity = 0;
    return NULL;
}
void cuvs_fold_dataset_release(int device_id, void *lease)
{
    (void) device_id;
    (void) lease;
}
void cuvs_fold_dataset_prime(int device_id, size_t bytes)
{
    (void) device_id;
    (void) bytes;
}
void cuvs_fold_dataset_enable(int enabled) { (void)enabled; }

size_t cuvs_fold_dataset_idle_bytes(int device_id)
{
    (void) device_id;
    return 0;
}

int
cuvs_rmm_pool_stats(int device_id, CuvsRmmPoolStats *out)
{
    (void)device_id;
    (void)out;
    return 1;  /* no GPU allocator to report */
}

size_t
cuvs_rmm_pool_peak_bytes(int device_id)
{
    (void)device_id;
    return 0;  /* no pool on the CPU shim */
}

void
cuvs_rmm_pool_peak_reset(int device_id)
{
    (void)device_id;
}

/* ======================================================================== */
/* build / free                                                             */
/* ======================================================================== */
CuvsBfIndex
cuvs_bf_build(const float *vecs, int64_t n, int dim, uint32_t metric,
              uint32_t precision, int device_id)
{ (void)precision; (void)device_id; return (CuvsBfIndex) shim_new(vecs, n, dim, metric); }

CuvsBfBuildStatus
cuvs_bf_build_from_cagra(CuvsCagraIndex source, int64_t n, int dim, uint32_t metric,
                        uint32_t precision, int device_id, CuvsBfIndex *result)
{
    const ShimIndex *base = (const ShimIndex *) source;

    if (!result || *result || !base || base->n != n || base->dim != dim ||
        base->metric != metric || precision > 1)
        return CUVS_BF_BUILD_FAILED;
    *result = cuvs_bf_build(base->vecs, n, dim, metric, precision, device_id);
    return *result ? CUVS_BF_BUILD_OK : CUVS_BF_BUILD_FAILED;
}

void cuvs_bf_free(CuvsBfIndex index, int device_id)
{ (void)device_id; shim_free((ShimIndex *)index); }

/* ADR-070 Bug #3: synthetic build-OOM seam, mirrors the GPU wrapper. */
/* Per thread, like the GPU wrapper (I3): the daemon reads it on the thread
 * that ran the build, and a concurrent build must not set or clear it. */
static __thread int g_last_build_oom = 0;
static int g_inject_build_oom = 0;
int  cuvs_last_build_was_oom(void) { int v = g_last_build_oom; g_last_build_oom = 0; return v; }
int64_t cuvs_last_failed_allocation_bytes(void) { return -1; } /* no RMM allocation in the shim */
/* The CPU shim keeps the corpus itself; a dataset attach cannot fail. */
int  cuvs_last_build_attach_failed(void) { return 0; }
void cuvs_set_inject_build_oom(int n_fail) { g_inject_build_oom = n_fail; }

/* Return 1 (and arm g_last_build_oom) when a build should fake an OOM.
 * Called at the entry of every cagra build, and clears the flag first — the GPU
 * wrapper resets it per build attempt (cuvs_wrapper.cu, cuvs_cagra_build_multi),
 * so without this a non-OOM failure after an injected OOM would still report
 * OOM=1 here and 0 on GPU, sending the daemon down different retry paths (#110). */
static int
shim_build_oom_armed(void)
{
    g_last_build_oom = 0;
    if (g_inject_build_oom > 0) {
        g_inject_build_oom--;
        g_last_build_oom = 1;
        return 1;
    }
    return 0;
}

/* I4 / CK-28: the shim has no large_workspace. It records which policy each
 * cagra build received (the daemon must pass the active policy only from
 * handle_build/handle_build_multi) and reports a configurable lw_peak so the
 * daemon's spill/NOTICE path runs on CPU. Test-only accessors below. */
static uint32_t g_shim_lw_calls[2];
static uint32_t g_shim_lw_last = UINT32_MAX;
static uint64_t g_shim_lw_peak, g_shim_lw_free_at_peak = UINT64_MAX;

void cuvs_shim_lw_reset(void)
{
    g_shim_lw_calls[0] = g_shim_lw_calls[1] = 0;
    g_shim_lw_last = UINT32_MAX;
    g_shim_lw_peak = 0;
    g_shim_lw_free_at_peak = UINT64_MAX;
}
uint32_t cuvs_shim_lw_calls(uint32_t policy) { return policy < 2 ? __atomic_load_n(&g_shim_lw_calls[policy], __ATOMIC_RELAXED) : 0; }
uint32_t cuvs_shim_lw_last_policy(void) { return __atomic_load_n(&g_shim_lw_last, __ATOMIC_RELAXED); }
void cuvs_shim_lw_set_peak(uint64_t peak, uint64_t free_at_peak)
{
    g_shim_lw_peak = peak;
    g_shim_lw_free_at_peak = free_at_peak;
}

static void
shim_lw_record(uint32_t lw_overflow, CuvsLwBuildStats *lw_out)
{
    int managed = lw_overflow == 1u;   /* CUVS_LW_OVERFLOW_MANAGED */
    /* Atomic: the shards of a sharded build run on one thread per GPU. */
    __atomic_fetch_add(&g_shim_lw_calls[managed], 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_shim_lw_last, lw_overflow, __ATOMIC_RELAXED);
    if (!lw_out) return;
    memset(lw_out, 0, sizeof(*lw_out));
    lw_out->free_at_peak = UINT64_MAX;
    if (managed)
    {
        lw_out->applied = lw_out->restored = 1;
        lw_out->lw_peak = g_shim_lw_peak;
        lw_out->free_at_peak = g_shim_lw_free_at_peak;
    }
}

CuvsCagraIndex
cuvs_cagra_build(const float *vecs, int64_t n_vecs, int dim, uint32_t metric,
                 int graph_degree, int intermediate_graph_degree,
                 uint32_t build_algo, int device_id,
                 uint32_t lw_overflow, CuvsLwBuildStats *lw_out)
{ (void)intermediate_graph_degree; (void)build_algo; (void)device_id;
  shim_lw_record(lw_overflow, lw_out);
  if (shim_build_oom_armed()) return NULL;
  /* Test seam (CPU shim only): hold the build so a test can act while its
   * VRAM reservation is pending (I3-B reload-under-build scenario). */
  { const char *d = getenv("CUVS_SHIM_BUILD_DELAY_MS");
    if (d && atol(d) > 0) usleep((useconds_t)(atol(d) * 1000)); }
  ShimIndex *ix = shim_new(vecs, n_vecs, dim, metric);
  if (ix) {
    int degree = graph_degree > 0 ? graph_degree : 64;
    if (n_vecs > 1 && degree > n_vecs - 1) degree = (int) n_vecs - 1;   /* cuVS builds a graph at most rows-1 wide */
    ix->degree = degree;
  }
  return (CuvsCagraIndex) ix; }

CuvsCagraIndex
cuvs_cagra_build_multi(const float **vecs, const int64_t *n_each, int n_parts,
                       int64_t total, int dim, uint32_t metric,
                       int graph_degree, int intermediate_graph_degree,
                       uint32_t build_algo, int device_id,
                       uint32_t lw_overflow, CuvsLwBuildStats *lw_out)
{
    (void)intermediate_graph_degree; (void)build_algo; (void)device_id;
    shim_lw_record(lw_overflow, lw_out);
    if (shim_build_oom_armed()) return NULL;
    ShimIndex *ix = shim_new(NULL, total, dim, metric);
    if (!ix) return NULL;
    ix->degree = graph_degree > 0 ? graph_degree : 64;
    if (total > 1 && ix->degree > total - 1) ix->degree = (int) total - 1;
    int64_t off = 0;
    for (int p = 0; p < n_parts; p++) {
        size_t rows;
        if (n_each[p] <= 0) continue;   /* empty worker share, as in the GPU path */
        rows = (size_t)n_each[p];
        memcpy(ix->vecs + (size_t)off * dim, vecs[p], rows * (size_t)dim * sizeof(float));
        off += n_each[p];
    }
    return (CuvsCagraIndex) ix;
}

int cuvs_cagra_graph_degree(CuvsCagraIndex index)
{ return index ? ((ShimIndex *)index)->degree : 0; }

void cuvs_cagra_free(CuvsCagraIndex index, int device_id)
{ (void)device_id; shim_free((ShimIndex *)index); }

/* ======================================================================== */
/* search (exact)                                                           */
/* ======================================================================== */
int
cuvs_brute_force_search(const float *corpus_vecs, const float *query_vec,
                        int64_t n_corpus, int dim, int top_k, uint32_t metric,
                        CuvsSearchResult *results, int device_id)
{
    (void)device_id;
    ShimIndex tmp = { (float *)corpus_vecs, n_corpus, dim, metric, 0 };
    shim_topk(&tmp, query_vec, dim, top_k, NULL, 0, results);
    return 0;
}

/* Text of the last failed shim search on this thread (cuvs_last_search_error). */
static __thread char g_shim_search_error[200];
const char *cuvs_last_search_error(void) { return g_shim_search_error; }

/* Test double, CUVS_SHIM_SEARCH_FAIL=error|oom: every CAGRA and brute-force search
 * fails the way a CUDA kernel error (1) or a GPU out-of-memory (CUVS_SEARCH_FAILED_OOM)
 * does on a GPU, so the daemon's and the backend's report of each can be checked
 * without a GPU. Unset: no effect. */
static int
shim_search_fault(void)
{
    const char *f = getenv("CUVS_SHIM_SEARCH_FAIL");

    g_shim_search_error[0] = '\0';
    if (!f || !*f)
        return 0;
    if (strcmp(f, "oom") == 0) {
        snprintf(g_shim_search_error, sizeof g_shim_search_error,
                 "std::bad_alloc: out_of_memory (CUVS_SHIM_SEARCH_FAIL)");
        return CUVS_SEARCH_FAILED_OOM;
    }
    snprintf(g_shim_search_error, sizeof g_shim_search_error,
             "cudaErrorInvalidValue:invalid argument (CUVS_SHIM_SEARCH_FAIL)");
    return 1;
}

int
cuvs_bf_search(CuvsBfIndex index, const float *query_vec, int dim, int top_k,
               CuvsSearchResult *results, int device_id)
{
    (void)device_id;
    ShimIndex *ix = (ShimIndex *)index;
    int fault = shim_search_fault();
    if (fault) return fault;
    if (!ix) return 1;
    if (dim != ix->dim) return 2;
    shim_topk(ix, query_vec, dim, top_k, NULL, 0, results);
    return 0;
}

/* The shim has no device stream; keep the same exact search and fault path. */
void
cuvs_set_legacy_reader_priority(bool high)
{
    (void)high;
}

int
cuvs_bf_search_on_stream(CuvsBfIndex index, const float *query, int dim, int k,
                         CuvsSearchResult *out, int device, bool legacy_reader)
{
    (void)legacy_reader;
    return cuvs_bf_search(index, query, dim, k, out, device);
}

int
cuvs_bf_search_filtered(CuvsBfIndex index, const float *query_vec, int dim,
                        int top_k, const uint32_t *bitset_words,
                        int64_t bitset_bits, CuvsSearchResult *results,
                        int device_id)
{
    (void)device_id;
    ShimIndex *ix = (ShimIndex *)index;
    if (!ix) return 1;
    if (dim != ix->dim) return 2;
    /* The GPU wrapper dereferences bitset_words unconditionally; refuse NULL on
     * both sides rather than treating it as "no filter" here (#110). */
    if (!bitset_words) return 1;
    shim_topk(ix, query_vec, dim, top_k, bitset_words, bitset_bits, results);
    return 0;
}

/* The real CAGRA search throws for more than 1024 results (cuVS topk limit); the shim refuses the same requests so that
 * the tests find a caller that asks for more. The request is first reduced to the number of rows the corpus has, as the
 * wrapper does. The brute-force searches have no such limit. */
static int shim_cagra_too_many(CuvsCagraIndex index, int top_k)
{
    const ShimIndex *ix = (const ShimIndex *)index;
    int bk = (ix && (int64_t)top_k > ix->n) ? (int)ix->n : top_k;
    return bk > CUVS_CAGRA_MAX_K;
}

/* A successful ANN dispatch can return a padded result short of k. */
static void
shim_cagra_short_fill(const ShimIndex *ix, int n_queries, int top_k, CuvsSearchResult *results)
{
    const char *cap = getenv("CUVS_SHIM_CAGRA_RETURN_AT_MOST");
    int keep = cap ? atoi(cap) : 0;

    if (keep <= 0 || keep >= top_k)
        return;
    for (int q = 0; q < n_queries; q++)
        for (int j = keep; j < top_k; j++) {
            results[(size_t) q * top_k + j].item_id = CUVS_PAD_ITEM_ID;
            results[(size_t) q * top_k + j].distance = cuvs_pad_distance(ix->metric);
        }
}

int
cuvs_cagra_search(CuvsCagraIndex index, const float *query_vec, int dim,
                  int top_k, CuvsSearchResult *results, int device_id,
                  uint32_t itopk_size, uint32_t search_width)
{
    (void)search_width;
    if (cuvs_cagra_unsearchable_degree(index, 1, top_k, itopk_size, device_id))
        return CUVS_SEARCH_FAILED_GRAPH_DEGREE;   /* as the GPU wrapper: the graph is too wide for this search */
    int fault = shim_search_fault();
    if (fault) return fault;
    if (shim_cagra_too_many(index, top_k)) {
        snprintf(g_shim_search_error, sizeof g_shim_search_error,
                 "refused: a CAGRA search returns at most %d results, %d asked",
                 CUVS_CAGRA_MAX_K, top_k);
        return 1;
    }
    int rc = cuvs_bf_search((CuvsBfIndex)index, query_vec, dim, top_k, results, device_id);
    if (rc == 0)
        shim_cagra_short_fill((const ShimIndex *) index, 1, top_k, results);
    return rc;
}

int
cuvs_cagra_extra_search_supported(CuvsCagraIndex index, int64_t n_vecs, int dim)
{
    const ShimIndex *ix = (const ShimIndex *) index;
    return ix && ix->vecs && n_vecs > 0 && dim > 0 &&
           ix->metric == CUVS_METRIC_L2 && ix->n == n_vecs && ix->dim == dim;
}

CuvsCagraScoreStatus
cuvs_cagra_score_range(CuvsCagraIndex index, const float *query, int dim,
                       uint32_t offset, uint32_t rows, double *distances,
                       int device_id, CuvsExtraSearchStop stop, void *stop_arg,
                       CuvsExtraSearchProgress *progress)
{
    const ShimIndex *ix = (const ShimIndex *) index;
    (void) device_id;
    *progress = (CuvsExtraSearchProgress) {0};
    if (!ix || dim <= 0 || rows == 0 || rows > CUVS_EXTRA_SEARCH_CHUNK_ROWS ||
        rows > CUVS_EXTRA_SEARCH_CHUNK_COMPONENTS / (uint32_t) dim ||
        offset > CUVS_EXTRA_SEARCH_MAX_ROWS - rows ||
        offset + rows > ix->n || !cuvs_cagra_extra_search_supported(index, ix->n, dim))
        return CUVS_CAGRA_SCORE_ERROR;
    if (stop(stop_arg))
        return CUVS_CAGRA_SCORE_STOPPED;

    progress->submitted = 1;
    for (uint32_t row = 0; row < rows; row++) {
        const float *vec = ix->vecs + (size_t) (offset + row) * dim;
        double distance = 0.0;
        for (int d = 0; d < dim; d++) {
            double diff = (double) vec[d] - query[d];
            distance += diff * diff;
        }
        distances[row] = distance;
    }
    progress->completed = 1;
    return CUVS_CAGRA_SCORE_OK;
}

int
cuvs_cagra_search_filtered(CuvsCagraIndex index, const float *query_vec, int dim,
                           int top_k, const uint32_t *bitset_words,
                           int64_t bitset_bits, CuvsSearchResult *results,
                           int device_id, uint32_t itopk_size, uint32_t search_width)
{
    (void)search_width;
    if (cuvs_cagra_unsearchable_degree(index, 1, top_k, itopk_size, device_id))
        return CUVS_SEARCH_FAILED_GRAPH_DEGREE;
    if (shim_cagra_too_many(index, top_k)) return 1;
    return cuvs_bf_search_filtered((CuvsBfIndex)index, query_vec, dim, top_k,
                                  bitset_words, bitset_bits, results, device_id);
}

CuvsCagraResidentSearchStatus
cuvs_cagra_search_resident_batch(CuvsCagraIndex index, const float *queries, int n_queries,
                                 int dim, int k, CuvsSearchResult *results, int device,
                                 uint32_t itopk_size, uint32_t search_width)
{
    if (n_queries < 1 || n_queries > CUVS_RESIDENT_CAGRA_BATCH_MAX)
        return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
    int rc = cuvs_cagra_search_batch(index, queries, n_queries, dim, k, results, device,
                                    itopk_size, search_width);
    return rc == 0 ? CUVS_CAGRA_RESIDENT_SEARCH_OK : CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
}

static int
shim_search_batch(ShimIndex *ix, const float *queries, int n_queries, int dim,
                  int top_k, CuvsSearchResult *results)
{
    if (!ix) return 1;
    if (dim != ix->dim) return 2;
    for (int q = 0; q < n_queries; q++)
        shim_topk(ix, queries + (size_t)q * dim, dim, top_k, NULL, 0,
                  results + (size_t)q * top_k);
    return 0;
}

int cuvs_cagra_search_batch(CuvsCagraIndex index, const float *queries,
                            int n_queries, int dim, int top_k,
                            CuvsSearchResult *results, int device_id,
                            uint32_t itopk_size, uint32_t search_width)
{
    int rc;
    (void)search_width;
    if (cuvs_cagra_unsearchable_degree(index, (uint32_t) n_queries, top_k, itopk_size, device_id))
        return CUVS_SEARCH_FAILED_GRAPH_DEGREE;
    if (shim_cagra_too_many(index, top_k)) return 1;   /* as the real CAGRA search: it cannot return more */
    rc = shim_search_batch((ShimIndex *)index, queries, n_queries, dim, top_k, results);
    if (rc == 0)
        shim_cagra_short_fill((const ShimIndex *) index, n_queries, top_k, results);
    return rc;
}

int cuvs_bf_search_batch(CuvsBfIndex index, const float *queries, int n_queries,
                         int dim, int top_k, CuvsSearchResult *results, int device_id)
{ (void)device_id; return shim_search_batch((ShimIndex *)index, queries, n_queries, dim, top_k, results); }

/* ======================================================================== */
/* streaming / compaction                                                   */
/* ======================================================================== */
static int g_inject_extend_oom = 0;

void cuvs_set_inject_extend_oom(int enable) { g_inject_extend_oom = enable ? 1 : 0; }

int
cuvs_cagra_extend(CuvsCagraIndex index, const float *new_vecs, int64_t n_new,
                  int dim, uint32_t max_chunk_size, int device_id)
{
    (void)max_chunk_size; (void)device_id;
    ShimIndex *ix = (ShimIndex *)index;
    if (!ix || !new_vecs || n_new <= 0) return 1;
    if (dim != ix->dim) return 2;
    if (g_inject_extend_oom) { g_inject_extend_oom = 0; return 1; }  /* simulate OOM */
    size_t old = (size_t)ix->n * dim, add = (size_t)n_new * dim;
    float *grown = (float *) realloc(ix->vecs, (old + add) * sizeof(float));
    if (!grown) return 1;
    ix->vecs = grown;
    memcpy(ix->vecs + old, new_vecs, add * sizeof(float));
    ix->n += n_new;
    return 0;
}

CuvsCagraIndex
cuvs_cagra_compact(CuvsCagraIndex index, const uint32_t *keep_bits_words,
                   int64_t n_total, uint32_t metric, int graph_degree,
                   int intermediate_graph_degree, int device_id, int *ivfpq_retry)
{
    if (ivfpq_retry) *ivfpq_retry = 0;
    (void)intermediate_graph_degree;
    (void)device_id;
    ShimIndex *ix = (ShimIndex *)index;
    if (!ix) return NULL;
    ShimIndex *out = shim_new(NULL, 0, ix->dim, metric);
    if (!out) return NULL;
    out->degree = graph_degree > 0 ? graph_degree : ix->degree;
    int64_t kept = 0;
    for (int64_t i = 0; i < n_total && i < ix->n; i++)
        if (keep_bits_words[i >> 5] & (1u << (i & 31))) kept++;
    if (kept > 1 && out->degree > kept - 1) out->degree = (int) kept - 1;
    out->vecs = (kept > 0) ? (float *) malloc((size_t)kept * ix->dim * sizeof(float)) : NULL;
    int64_t w = 0;
    for (int64_t i = 0; i < n_total && i < ix->n; i++)
        if (keep_bits_words[i >> 5] & (1u << (i & 31))) {
            memcpy(out->vecs + (size_t)w * ix->dim, ix->vecs + (size_t)i * ix->dim,
                   (size_t)ix->dim * sizeof(float));
            w++;
        }
    out->n = kept;
    return (CuvsCagraIndex) out;
}

/* ======================================================================== */
/* serialize / deserialize                                                  */
/* ======================================================================== */
int cuvs_cagra_serialize(CuvsCagraIndex index, const char *path, int device_id)
{ (void)device_id; return shim_write((ShimIndex *)index, path); }

CuvsCagraIndex cuvs_cagra_deserialize(const char *path, int dim, int device_id)
{
    (void)dim; (void)device_id;
    { const char *d = getenv("CUVS_SHIM_LOAD_DELAY_MS");
      long ms = (d && d[0]) ? atol(d) : 0;
      if (ms > 0) { struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&ts, NULL); } }
    return (CuvsCagraIndex) shim_read(path);
}

/* Direct .cagra write: the shim has no cuVS file format, so there is nothing to lay out:
 * the daemon sees -1 and keeps using cuvs_cagra_serialize. */
int cuvs_cagra_file_layout(int64_t n_rows, int dim, int graph_degree, uint32_t metric,
                           CuvsCagraFileLayout *out)
{ (void)n_rows; (void)dim; (void)graph_degree; (void)metric; (void)out; return -1; }

int cuvs_cagra_write_prefix(CuvsCagraIndex index, int fd, const CuvsCagraFileLayout *layout,
                            int device_id)
{ (void)index; (void)fd; (void)layout; (void)device_id; return -1; }

/* The shim's own file (shim_write): magic, metric, dim, n, then the rows. */
int cuvs_cagra_file_rows(const char *path, int64_t n_rows, int dim, uint32_t metric,
                         uint64_t *rows_off)
{
    FILE *f = path && rows_off ? fopen(path, "rb") : NULL;
    uint32_t magic = 0, fmetric = 0;
    int fdim = 0; int64_t n = 0;
    int ok;
    if (!f) return -1;
    ok = fread(&magic, sizeof(magic), 1, f) == 1 && fread(&fmetric, sizeof(fmetric), 1, f) == 1 &&
         fread(&fdim, sizeof(fdim), 1, f) == 1 && fread(&n, sizeof(n), 1, f) == 1;
    fclose(f);
    if (!ok || magic != SHIM_MAGIC || fmetric != metric || fdim != dim || n != n_rows) return 1;
    *rows_off = sizeof(magic) + sizeof(fmetric) + sizeof(fdim) + sizeof(n);
    return 0;
}

int cuvs_ivfpq_build(const float *vecs, int64_t n_vecs, int dim, uint32_t metric,
                     uint32_t n_lists, uint32_t pq_bits, uint32_t pq_dim,
                     int device_id, CuvsIvfPqIndex *out)
{ (void)n_lists; (void)pq_bits; (void)pq_dim; (void)device_id;
  /* Same rejection as the GPU path (cuvs_wrapper.cu, cuvs_ivfpq_build): an
   * empty corpus must not yield a valid handle here and a failure there. */
  if (!vecs || !out || n_vecs <= 0 || dim <= 0) return 1;
  *out = (CuvsIvfPqIndex) shim_new(vecs, n_vecs, dim, metric);
  return *out ? 0 : 1; }

#ifdef CUVS_TEST_HOOKS
static int shim_ivfpq_noise_cmp_asc(const void *pa, const void *pb)
{
    const CuvsSearchResult *a = (const CuvsSearchResult *)pa;
    const CuvsSearchResult *b = (const CuvsSearchResult *)pb;
    if (a->distance < b->distance) return -1;
    if (a->distance > b->distance) return 1;
    return (a->item_id > b->item_id) - (a->item_id < b->item_id);
}

static int shim_ivfpq_noise_cmp_desc(const void *pa, const void *pb)
{
    const CuvsSearchResult *a = (const CuvsSearchResult *)pa;
    const CuvsSearchResult *b = (const CuvsSearchResult *)pb;
    if (a->distance > b->distance) return -1;
    if (a->distance < b->distance) return 1;
    return (a->item_id > b->item_id) - (a->item_id < b->item_id);
}
#endif

int cuvs_ivfpq_search(CuvsIvfPqIndex index, const float *query_vec, int dim,
                      int top_k, uint32_t n_probes, CuvsSearchResult *results,
                      int device_id)
{
    (void)n_probes;
    int rc = cuvs_bf_search((CuvsBfIndex)index, query_vec, dim, top_k, results, device_id);
#ifdef CUVS_TEST_HOOKS
    if (rc == 0 && index) {
        const char *noise = getenv("CUVS_TEST_IVFPQ_APPROX_NOISE");
        if (noise && noise[0] == '1') {
            ShimIndex *si = (ShimIndex *)index;
            int valid = 0;
            while (valid < top_k && results[valid].item_id >= 0) valid++;
            for (int i = 0; i < valid; i++) {
                uint64_t h = (uint64_t)results[i].item_id * 6364136223846793005ULL + 1442695040888963407ULL;
                float delta = ((float)((h >> 33) % 2001) - 1000.0f) * 0.0005f;
                float d = results[i].distance + delta;
                if (si->metric != CUVS_METRIC_IP && d < 0.0f) d = 0.0f;
                results[i].distance = d;
            }
            if (valid > 1)
                qsort(results, (size_t)valid, sizeof(*results),
                      si->metric == CUVS_METRIC_IP ? shim_ivfpq_noise_cmp_desc
                                                   : shim_ivfpq_noise_cmp_asc);
        }
    }
#endif
    return rc;
}

int cuvs_ivfpq_serialize(CuvsIvfPqIndex index, const char *path, int device_id)
{ (void)device_id; return shim_write((ShimIndex *)index, path); }

CuvsIvfPqIndex cuvs_ivfpq_deserialize(const char *path, int device_id)
{ (void)device_id; return (CuvsIvfPqIndex) shim_read(path); }

CuvsIvfPqIndex
cuvs_ivfpq_deserialize_fd(int fd, int device_id)
{
    (void)device_id;
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "rb");
    if (!f) {
        close(fd);
        return NULL;
    }
    CuvsIvfPqIndex index = (CuvsIvfPqIndex) shim_read_file(f);
    fclose(f);
    return index;
}

void cuvs_ivfpq_free(CuvsIvfPqIndex index, int device_id)
{ (void)device_id; shim_free((ShimIndex *)index); }

int
cuvs_ivfflat_train(const float *vecs, int64_t n_vecs, int dim,
                   uint32_t metric, uint32_t n_lists, int binary_mode,
                   int device_id, float *centers_out, uint32_t *labels_out)
{
    (void) device_id;
    if (!vecs || !centers_out || !labels_out || n_vecs <= 0 || dim <= 0 ||
        n_lists == 0 || (int64_t) n_lists > n_vecs)
        return -1;

    /* Deterministic initial centroids: evenly spaced rows. */
    for (uint32_t c = 0; c < n_lists; c++) {
        int64_t row = ((int64_t) c * n_vecs) / (int64_t) n_lists;
        memcpy(centers_out + (size_t) c * (size_t) dim,
               vecs + (size_t) row * (size_t) dim,
               (size_t) dim * sizeof(float));
        if (binary_mode) {
            for (int j = 0; j < dim; j++) {
                float *p = centers_out + (size_t) c * (size_t) dim + j;
                *p = (*p > 0.5f) ? 1.0f : 0.0f;
            }
        }
    }

    double *sums = calloc((size_t) n_lists * (size_t) dim, sizeof(double));
    uint64_t *counts = calloc(n_lists, sizeof(uint64_t));
    if (!sums || !counts) {
        free(sums);
        free(counts);
        return -1;
    }

    uint32_t eff_metric = binary_mode ? CUVS_METRIC_L2 : metric;
    for (int iter = 0; iter < 10; iter++) {
        int changed = 0;
        memset(sums, 0, (size_t) n_lists * (size_t) dim * sizeof(double));
        memset(counts, 0, (size_t) n_lists * sizeof(uint64_t));

        for (int64_t r = 0; r < n_vecs; r++) {
            const float *v = vecs + (size_t) r * (size_t) dim;
            uint32_t best = 0;
            float best_d = 1e30f;
            for (uint32_t c = 0; c < n_lists; c++) {
                const float *ctr = centers_out + (size_t) c * (size_t) dim;
                float d = 0.0f;
                if (eff_metric == CUVS_METRIC_IP) {
                    float dot = 0.0f;
                    for (int j = 0; j < dim; j++)
                        dot += v[j] * ctr[j];
                    d = -dot;
                } else {
                    for (int j = 0; j < dim; j++) {
                        float diff = v[j] - ctr[j];
                        d += diff * diff;
                    }
                }
                if (d < best_d) {
                    best_d = d;
                    best = c;
                }
            }
            if (iter == 0 || labels_out[r] != best)
                changed = 1;
            labels_out[r] = best;
            counts[best]++;
            double *s = sums + (size_t) best * (size_t) dim;
            for (int j = 0; j < dim; j++)
                s[j] += (double) v[j];
        }

        for (uint32_t c = 0; c < n_lists; c++) {
            if (counts[c] == 0)
                continue;
            float *ctr = centers_out + (size_t) c * (size_t) dim;
            const double *s = sums + (size_t) c * (size_t) dim;
            double inv = 1.0 / (double) counts[c];
            for (int j = 0; j < dim; j++) {
                float val = (float) (s[j] * inv);
                ctr[j] = binary_mode ? ((val > 0.5f) ? 1.0f : 0.0f) : val;
            }
            if (!binary_mode && eff_metric == CUVS_METRIC_COSINE) {
                double n2 = 0.0;
                for (int j = 0; j < dim; j++)
                    n2 += (double) ctr[j] * (double) ctr[j];
                if (n2 > 0.0) {
                    float invn = (float) (1.0 / sqrt(n2));
                    for (int j = 0; j < dim; j++)
                        ctr[j] *= invn;
                }
            }
        }
        if (!changed)
            break;
    }

    /* Final assignment pass against the finalized centroids (exact B2 for bit). */
    for (int64_t r = 0; r < n_vecs; r++) {
        const float *v = vecs + (size_t) r * (size_t) dim;
        uint32_t best = 0;
        float best_d = 1e30f;
        for (uint32_t c = 0; c < n_lists; c++) {
            const float *ctr = centers_out + (size_t) c * (size_t) dim;
            float d = 0.0f;
            if (eff_metric == CUVS_METRIC_IP) {
                float dot = 0.0f;
                for (int j = 0; j < dim; j++)
                    dot += v[j] * ctr[j];
                d = -dot;
            } else {
                for (int j = 0; j < dim; j++) {
                    float diff = v[j] - ctr[j];
                    d += diff * diff;
                }
            }
            if (d < best_d) {
                best_d = d;
                best = c;
            }
        }
        labels_out[r] = best;
    }

    free(sums);
    free(counts);
    return 0;
}

/* ======================================================================== */
/* CPU HNSW (Phase 3I-1) — exact kNN over the same host copy                 */
/* ======================================================================== */
int cuvs_hnsw_serialize(CuvsCagraIndex cagra_idx, const char *path, int device_id)
{ (void)device_id;
  ShimIndex *ix = (ShimIndex *)cagra_idx;
  if (!ix || !path) return -1;
  /* Mirror the GPU wrapper's hnswlib floor so the "no sidecar was written"
   * outcome is reachable on Tier-1 (#106) instead of only on a real GPU. */
  if (ix->n < CUVS_HNSW_MIN_ELEMENTS) return CUVS_HNSW_SERIALIZE_SKIPPED;
  return shim_write(ix, path); }

CuvsHnswIndex cuvs_hnsw_deserialize(const char *path, int dim, uint32_t metric, int device_id)
{ (void)dim; (void)metric; (void)device_id; return (CuvsHnswIndex) shim_read(path); }

int cuvs_hnsw_search(CuvsHnswIndex hidx, const float *query, int dim, int k,
                     int ef, CuvsSearchResult *out)
{ (void)ef;
  ShimIndex *ix = (ShimIndex *)hidx;
  if (!ix) return 1;
  if (dim != ix->dim) return 2;
  shim_topk(ix, query, dim, k, NULL, 0, out);
  /* cuVS HNSW exposes hnswlib InnerProductSpace distance: 1 - dot.
   * Keep the raw-dot contract of the CAGRA/BF shim entry points. */
  if (ix->metric == CUVS_METRIC_IP)
      for (int i = 0; i < k; ++i)
          if (out[i].item_id != CUVS_PAD_ITEM_ID)
              out[i].distance = 1.0f - out[i].distance;
  return 0; }

void cuvs_hnsw_free(CuvsHnswIndex hidx) { shim_free((ShimIndex *)hidx); }

/* 3J export: real exact-kNN adjacency so the exported pgvector HNSW is correct. */
int
cuvs_cagra_extract_adjacency(CuvsCagraIndex handle, uint32_t **adj_out,
                             float **vecs_out, size_t *n_vecs_out,
                             int *graph_degree_out, int *dim_out, int device_id)
{
    (void)device_id;
    ShimIndex *ix = (ShimIndex *)handle;
    if (!ix) return -1;
    int gd = (ix->n > 32) ? 32 : (ix->n > 1 ? (int)ix->n - 1 : 1);
    if (gd < 1) gd = 1;
    uint32_t *adj  = (uint32_t *) malloc((size_t)ix->n * gd * sizeof(uint32_t));
    float    *vecs = (float *) malloc((size_t)ix->n * ix->dim * sizeof(float));
    if (!adj || !vecs) { free(adj); free(vecs); return -1; }
    memcpy(vecs, ix->vecs, (size_t)ix->n * ix->dim * sizeof(float));

    CuvsSearchResult *nbr = (CuvsSearchResult *) malloc((size_t)(gd + 1) * sizeof(CuvsSearchResult));
    for (int64_t i = 0; i < ix->n; i++) {
        shim_topk(ix, ix->vecs + (size_t)i * ix->dim, ix->dim, gd + 1, NULL, 0, nbr);
        int w = 0;
        for (int j = 0; j < gd + 1 && w < gd; j++) {
            if (nbr[j].item_id == i || nbr[j].item_id < 0) continue;  /* skip self/pad */
            adj[(size_t)i * gd + w++] = (uint32_t) nbr[j].item_id;
        }
        while (w < gd) adj[(size_t)i * gd + w++] = (uint32_t) i;       /* pad */
    }
    free(nbr);
    *adj_out = adj; *vecs_out = vecs; *n_vecs_out = (size_t)ix->n; *graph_degree_out = gd;
    *dim_out = ix->dim;
    return 0;
}

/* ======================================================================== */
/* VRAM / device accounting (deterministic fake)                            */
/* ======================================================================== */
static size_t
shim_vram_total(void)
{
    const char *e = getenv("CUVS_SHIM_VRAM_MB");
    long mb = (e && e[0]) ? atol(e) : 40960;   /* default ~40 GB */
    if (mb < 1) mb = 40960;
    return (size_t)mb * 1024 * 1024;
}

static int64_t g_shim_vram_free = -1;   /* -1 = uninitialized */

static size_t shim_vram_free_get(void)
{
    if (g_shim_vram_free < 0) g_shim_vram_free = (int64_t) shim_vram_total();
    return (size_t) g_shim_vram_free;
}

int cuvs_detect_gpus(CuvsGpuDeviceInfo *out, int max_devices)
{
    if (max_devices < 1) return 0;
    const char *e = getenv("CUVS_SHIM_GPU_COUNT");
    int n = (e && e[0]) ? atoi(e) : 1;
    if (n < 1) n = 1;
    if (n > max_devices) n = max_devices;
    for (int i = 0; i < n; i++)
    {
        out[i].device_id = i;
        out[i].total_vram_bytes = shim_vram_total();
        snprintf(out[i].name, sizeof(out[i].name), "shim-cpu-%d (PGCUVS_CPU_SHIM)", i);
    }
    return n;
}

int    cuvs_gpu_available(void) { return 1; }
/* Test seam: the shim has no graph, so it has no width. CUVS_SHIM_GRAPH_DEGREE=N makes every CAGRA index of this
 * daemon act as a graph N wide, and CUVS_SHIM_SM_COUNT=M as a GPU of M SMs, so the refusal of a graph too wide for the
 * multi-CTA kernel runs through the daemon and the backend under the CPU shim (review R1 M5). Unset: 0 and 0 (no graph,
 * no SM count) as before. */
static int shim_env_int(const char *name) { const char *v = getenv(name); return v ? atoi(v) : 0; }
int    cuvs_gpu_sm_count(int device_id) { (void)device_id; return shim_env_int("CUVS_SHIM_SM_COUNT"); }
int    cuvs_cagra_unsearchable_degree(CuvsCagraIndex index, uint32_t n_queries, int top_k, uint32_t itopk_size,
                                      int device_id)
{
    int degree = shim_env_int("CUVS_SHIM_GRAPH_DEGREE");
    if (!index || n_queries == 0 || top_k <= 0 || degree <= CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE)
        return 0;
    return cuvs_cagra_degree_searchable(degree, cuvs_cagra_itopk_size(itopk_size, (uint32_t) top_k), n_queries,
                                        cuvs_gpu_sm_count(device_id)) ? 0 : degree;
}

/* ADR-075: no real hardware to probe under the CPU shim — leave every output
 * untouched and probe_status clear so the caller keeps its compiled DEFAULTs. */
int cuvs_probe_hw(int device_id, double *link_bw_bpus, double *hbm_bw_bpus,
                  double *gpu_bf_tput, double *gpu_cagra_lat_us,
                  unsigned int *probe_status)
{
    (void)device_id; (void)link_bw_bpus; (void)hbm_bw_bpus;
    (void)gpu_bf_tput; (void)gpu_cagra_lat_us; (void)probe_status;
    return 0;
}

size_t cuvs_vram_free_bytes_on(int device_id) { (void)device_id; return shim_vram_free_get(); }
size_t cuvs_vram_physical_free_bytes_on(int device_id) { (void)device_id; return shim_vram_free_get(); }
size_t cuvs_vram_raw_free_bytes_on(int device_id) { (void)device_id; return shim_vram_free_get(); }
size_t cuvs_vram_free_bytes(void) { return shim_vram_free_get(); }
void   cuvs_warmup_device(int device_id) { (void)device_id; }
void   cuvs_warmup(void) {}

int cuvs_eat_vram(int64_t leave_bytes, int device_id)
{ (void)device_id; if (leave_bytes < 0) leave_bytes = 0; g_shim_vram_free = leave_bytes; return 0; }

int cuvs_free_vram(int device_id)
{ (void)device_id; g_shim_vram_free = (int64_t) shim_vram_total(); return 0; }

/* I3-D: the shim has no CUDA streams; record the mode with the GPU wrapper's
 * "fixed after first use" contract so the daemon wiring is exercised. */
static int g_shim_dedicated_stream = CUVS_RMM_DEDICATED_STREAM_DEFAULT;
int cuvs_rmm_set_dedicated_stream(int on)
{
    g_shim_dedicated_stream = on != 0;
    return 0;
}

/* No SDK: the shim never builds an HNSW graph, so no ACE quality is consumed. */
uint32_t
cuvs_hnsw_sdk_nn_default_iterations(void)
{
    return 0;
}

/* The CPU reference shim cannot prove graph construction or SDK identity. */
int
cuvs_hnsw_build_file(int vectors_fd, int owner_fd,
    const CuvsHnswFileBuild *params, const char *workdir, int device_id,
    int *out_fd, char *error, size_t error_len)
{
    (void)vectors_fd; (void)owner_fd; (void)params; (void)workdir; (void)device_id;
    *out_fd = -1;
    if (error_len) snprintf(error, error_len, "temporary HNSW build requires verified GPU SDK; CPU shim unsupported");
    return CUVS_STATUS_BUILD_FAILED;
}

int
cuvs_hnsw_reap_workdirs(const char *root)
{
    (void)root; /* shim never creates GPU build workdirs */
    return 0;
}
