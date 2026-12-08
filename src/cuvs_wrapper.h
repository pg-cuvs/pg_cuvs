#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <math.h>

#include "cuvs_ipc.h"   /* CUVS_METRIC_* (PG-free, CUDA-free defines) */

/* The shared per-device capacity is CUVS_MAX_GPUS in cuvs_ipc.h. */

typedef struct CuvsGpuDeviceInfo {
    int     device_id;
    size_t  total_vram_bytes;
    char    name[64];
} CuvsGpuDeviceInfo;

/* Detect available CUDA GPUs. Fills up to max_devices entries in out[].
 * Returns the number of GPUs found (0 if none). */
int cuvs_detect_gpus(CuvsGpuDeviceInfo *out, int max_devices);

/* Daemon startup only, before any cuVS/RMM allocations or worker threads.
 * Initial pool reservation in bytes; 0 leaves the default resource untouched.
 * Pool grows through an upstream quota of total device memory * maximum_percent.
 * Returns nonzero on init failure. */
int cuvs_rmm_pool_init(int device_id, size_t initial_pool_bytes, uint32_t maximum_percent);
int cuvs_rmm_pool_stats(int device_id, CuvsRmmPoolStats *out);
/* Admission view of live pool bytes, excluding reclaimable idle fold storage. */
size_t cuvs_rmm_pool_admission_used(int device_id, size_t sampled_used);
void *cuvs_fold_dataset_take(int device_id, size_t bytes, size_t *capacity);
void cuvs_fold_dataset_release(int device_id, void *lease);
void cuvs_fold_dataset_prime(int device_id, size_t bytes);
void cuvs_fold_dataset_enable(int enabled);
size_t cuvs_fold_dataset_idle_bytes(int device_id);
/* I3-B (UC-6): always-on lock-free peak of live pool bytes (0 without a
 * pool); reset sets the peak to the current live bytes. */
size_t cuvs_rmm_pool_peak_bytes(int device_id);
void   cuvs_rmm_pool_peak_reset(int device_id);

/* I3-D (UC-6 A): each pooled raft::device_resources owns a dedicated RMM
 * stream (on) or uses the per-thread default stream (off, the I2 behaviour).
 * Daemon flag --rmm-dedicated-stream; set before any GPU work. Returns -1
 * when a different mode is requested after resources were handed out. */
#ifndef CUVS_RMM_DEDICATED_STREAM_DEFAULT
#define CUVS_RMM_DEDICATED_STREAM_DEFAULT 1
#endif
int cuvs_rmm_set_dedicated_stream(int on);

/* ADR-075 Phase 1: measure physical hardware constants on `device_id`.
 *   link_bw_bpus  -- CPU->GPU H2D bandwidth, bytes per microsecond
 *   hbm_bw_bpus   -- GPU device-memory bandwidth, bytes per microsecond
 *   gpu_bf_tput      -- brute-force throughput, (vectors*dim) per microsecond
 *   gpu_cagra_lat_us -- CAGRA per-query graph-search latency floor, microseconds
 * Best-effort: each output is OVERWRITTEN only if its probe succeeds, with the
 * matching CUVS_HWPROBE_* bit OR'd into *probe_status (defined in cuvs_util.h);
 * on any CUDA failure that field is left untouched (caller keeps its DEFAULT) and
 * the bit stays clear. Never aborts; returns 0. The CPU-shim build stubs this to
 * a no-op so every coefficient falls back to DEFAULT. */
int cuvs_probe_hw(int device_id, double *link_bw_bpus, double *hbm_bw_bpus,
                  double *gpu_bf_tput, double *gpu_cagra_lat_us,
                  unsigned int *probe_status);

/* Result from GPU search: top-K (item_id, distance) pairs. */
typedef struct CuvsSearchResult {
    int64_t  item_id;
    float    distance;
} CuvsSearchResult;

/*
 * TAIL CONTRACT (#103) — binding on every search entry point below:
 *   cuvs_brute_force_search, cuvs_bf_search, cuvs_bf_search_filtered,
 *   cuvs_cagra_search, cuvs_cagra_search_filtered, cuvs_ivfpq_search,
 *   cuvs_cagra_search_batch, cuvs_bf_search_batch.
 *
 * On a success return (0), EVERY slot of results[0, top_k) is written (per
 * query for the batch entry points). A slot the corpus cannot fill — because
 * it holds fewer than top_k vectors, or a prefilter excluded them — carries
 *     item_id  = CUVS_PAD_ITEM_ID
 *     distance = cuvs_pad_distance(metric)
 * Callers may therefore pass a malloc'd (uninitialized) buffer and detect
 * unfilled slots by item_id alone; padded slots are always the trailing ones.
 * On a non-zero return nothing about results[] is guaranteed.
 *
 * The padding distance is metric-dependent because the daemon re-sorts merged
 * base+delta candidates by distance and IP orders DESCENDING (distances are
 * raw inner products, larger = nearer — measured on GPU, see #102) while
 * L2/cosine order ascending. -INFINITY / +INFINITY respectively keeps a padded
 * slot last under either order, so a pad that escapes an item_id filter still
 * cannot displace a real neighbour.
 */
#define CUVS_PAD_ITEM_ID ((int64_t) -1)

static inline float
cuvs_pad_distance(uint32_t metric)
{
    return (metric == CUVS_METRIC_IP) ? -INFINITY : INFINITY;
}

/*
 * cuvs_brute_force_search
 *
 * Runs exact cosine/L2 search on the GPU via cuVS BruteForce API.
 * corpus_vecs  -- row-major float32 matrix, shape [n_corpus, dim]
 * query_vec    -- float32 vector, length dim
 * n_corpus     -- number of vectors in corpus
 * dim          -- vector dimension
 * top_k        -- number of results to return
 * results      -- caller-allocated array of CuvsSearchResult[top_k]
 * metric       -- CUVS_METRIC_* (see cuvs_ipc.h)
 * device_id    -- CUDA device to run on
 *
 * Returns 0 on success, non-zero on failure.
 */
int cuvs_brute_force_search(
    const float    *corpus_vecs,
    const float    *query_vec,
    int64_t         n_corpus,
    int             dim,
    int             top_k,
    uint32_t        metric,
    CuvsSearchResult *results,
    int             device_id
);

/*
 * Resident brute-force index (Phase 3B delta cache).
 *
 * cuvs_bf_build uploads the corpus once and keeps it device-resident inside an
 * opaque handle, so repeated searches reuse it (build-once / search-many). Used
 * by the daemon to hold a per-index GPU brute-force index over the pending
 * `.delta` vectors. metric is a CUVS_METRIC_* value (same scale as the CAGRA
 * base index). cuvs_bf_search returns 0 on success, 2 on dim mismatch, 1 on
 * other failure; a top_k larger than the corpus is clamped and the tail padded
 * per the TAIL CONTRACT above.
 *
 * Phase 3L: `precision` selects the resident numeric type — 0 = float32,
 * 1 = float16. float16 halves the dataset VRAM and raises throughput; the
 * search path converts the query to the matching type. The `.vectors` sidecar
 * on disk is always float32; precision only affects the device-resident copy.
 * The delta cache always uses float32 (precision=0) for CPU-exact equivalence.
 */
typedef void *CuvsBfIndex;

CuvsBfIndex cuvs_bf_build(
    const float *vecs,
    int64_t      n,
    int          dim,
    uint32_t     metric,
    uint32_t     precision,   /* 0 = float32, 1 = float16 */
    int          device_id
);

typedef enum CuvsBfBuildStatus {
    CUVS_BF_BUILD_OK,
    CUVS_BF_BUILD_FAILED,
    CUVS_BF_BUILD_CUDA_UNCONFIRMED
} CuvsBfBuildStatus;

int cuvs_bf_search(
    CuvsBfIndex      index,
    const float     *query_vec,
    int              dim,
    int              top_k,
    CuvsSearchResult *results,
    int              device_id
);

/* Startup configuration. The optional reader pool is used only by the
 * resident legacy graph's public BF prefix, never by a writer. */
void cuvs_set_legacy_reader_priority(bool high);
int cuvs_bf_search_on_stream(CuvsBfIndex index, const float *query, int dim, int k,
                             CuvsSearchResult *out, int device, bool legacy_reader);
void cuvs_bf_free(CuvsBfIndex index, int device_id);

/*
 * cuvs_bf_search_filtered — GPU BF search with host-side BITSET prefilter (3O).
 *
 * bitset_words : host uint32_t[] following pg_cuvs convention: bit[item_id]=1 means
 *               EXCLUDE that item from search; bit=0 means include.
 * bitset_bits  : total bit count = n_vecs.
 *
 * Returns 0 on success, 2 on dim mismatch, 1 on failure. A NULL bitset_words
 * is a failure (1), not "no filter": the unfiltered entry point exists for
 * that, and accepting NULL here made the CPU shim silently succeed where the
 * GPU wrapper dereferenced it (#110).
 */
int cuvs_bf_search_filtered(
    CuvsBfIndex       index,
    const float      *query_vec,
    int               dim,
    int               top_k,
    const uint32_t   *bitset_words,
    int64_t           bitset_bits,
    CuvsSearchResult *results,
    int               device_id
);

/*
 * cuvs_cagra_build / cuvs_cagra_search
 *
 * CAGRA index operations managed by the pg_cuvs_server sidecar daemon.
 * All operations are pinned to a specific CUDA device.
 */
typedef void *CuvsCagraIndex;

/* Build a resident BF copy of the CAGRA dataset in slot order. Set result
 * only on success. An unconfirmed stream still borrows the source graph. */
CuvsBfBuildStatus cuvs_bf_build_from_cagra(
    CuvsCagraIndex source, int64_t n, int dim, uint32_t metric,
    uint32_t precision, int device_id, CuvsBfIndex *result);

/* I4 / ADR-088: lw_overflow is a CuvsLwOverflow value (cuvs_lw_policy.h).
 * CUVS_LW_OVERFLOW_MANAGED installs a build-only, counted managed resource as
 * the large_workspace for this build only and restores the default before the
 * device_resources returns to its free list (exception paths included). The
 * policy is never read from wrapper globals: the daemon passes the active
 * policy from handle_build/handle_build_multi only; sharded builds, startup
 * warmup and every other caller pass CUVS_LW_OVERFLOW_ERROR (CK-28).
 * lw_out may be NULL; it is zeroed on entry and filled on every exit. */
typedef struct CuvsLwBuildStats {
    uint32_t applied;        /* 1 when the managed resource was installed */
    uint32_t restored;       /* 1 when the default was restored */
    uint64_t lw_peak;        /* max live bytes of the build-only resource */
    uint64_t lw_live_end;    /* live bytes at restore; nonzero is a leak */
    uint64_t free_at_peak;   /* physical free observed at the last peak update */
} CuvsLwBuildStats;

/* metric is a CUVS_METRIC_* value (see cuvs_ipc.h). It is baked into the
 * CAGRA graph at build time; search inherits it. 3R: graph_degree /
 * intermediate_graph_degree (<=0 keep cuVS defaults 64/128) and build_algo
 * (CUVS_CAGRA_BUILD_*; AUTO keeps cuVS heuristic) come from index reloptions. */
CuvsCagraIndex cuvs_cagra_build(
    const float *vecs,
    int64_t      n_vecs,
    int          dim,
    uint32_t     metric,
    int          graph_degree,
    int          intermediate_graph_degree,
    uint32_t     build_algo,
    int          device_id,
    uint32_t     lw_overflow,
    CuvsLwBuildStats *lw_out
);

/*
 * ADR-059: build a CAGRA index from N host partitions without host-side
 * concatenation. d_corpus[total][dim] is allocated once and each partition i
 * ([n_each[i]][dim] at vecs[i]) is copied to its row offset. Σ n_each == total.
 * Used by the daemon to stream parallel-build worker partials straight to the
 * GPU (no leader merge copy). cuvs_cagra_build is the n_parts==1 special case.
 * 3R build params as in cuvs_cagra_build.
 */
CuvsCagraIndex cuvs_cagra_build_multi(
    const float **vecs,
    const int64_t *n_each,
    int           n_parts,
    int64_t       total,
    int           dim,
    uint32_t      metric,
    int           graph_degree,
    int           intermediate_graph_degree,
    uint32_t      build_algo,
    int           device_id,
    uint32_t      lw_overflow,
    CuvsLwBuildStats *lw_out
);

/* The most results one CAGRA search can return (cuVS: topk <= 1024); a request for more is refused by the wrapper and answered by
 * the daemon from the brute-force data instead. */
#define CUVS_CAGRA_MAX_K 1024

/* Returns 0 on success, 2 on dim mismatch, CUVS_SEARCH_FAILED_OOM on GPU OOM,
 * CUVS_SEARCH_FAILED_GRAPH_DEGREE when the graph is too wide for the search
 * (cuvs_cagra_unsearchable_degree), 1 on failure. */
int cuvs_cagra_search(
    CuvsCagraIndex   index,
    const float     *query_vec,
    int              dim,
    int              top_k,
    CuvsSearchResult *results,
    int              device_id,
    uint32_t         itopk_size,
    uint32_t         search_width
);

/* Metadata-only check that ANN IDs and dataset rows share the TID map's shape. */
int cuvs_cagra_extra_search_supported(CuvsCagraIndex index, int64_t n_vecs, int dim);

#define CUVS_EXTRA_SEARCH_CHUNK_ROWS 1024u
#define CUVS_EXTRA_SEARCH_CHUNK_COMPONENTS 262144u

typedef int (*CuvsExtraSearchStop)(void *);

typedef struct CuvsExtraSearchProgress {
    int submitted;
    int completed;
} CuvsExtraSearchProgress;

typedef enum CuvsCagraScoreStatus {
    CUVS_CAGRA_SCORE_OK,
    CUVS_CAGRA_SCORE_ERROR,
    CUVS_CAGRA_SCORE_STOPPED
} CuvsCagraScoreStatus;

/* Score one row range of the attached L2 dataset into distances[rows].
 * The caller holds the graph stable throughout. The stop callback is required
 * and checked before GPU work and again before the scoring kernel. Progress
 * describes that kernel. */
CuvsCagraScoreStatus cuvs_cagra_score_range(CuvsCagraIndex index, const float *query, int dim,
                                           uint32_t offset, uint32_t rows, double *distances,
                                           int device_id, CuvsExtraSearchStop stop, void *stop_arg,
                                           CuvsExtraSearchProgress *progress);

/*
 * cuvs_cagra_search_filtered — GPU CAGRA search with BITSET prefilter (3O).
 *
 * bitset_words : host uint32_t[] following pg_cuvs convention: bit[item_id]=1 means
 *               EXCLUDE that item from search; bit=0 means include.
 * bitset_bits  : total bit count = n_vecs.
 *
 * Returns 0 on success, 2 on dim mismatch, CUVS_SEARCH_FAILED_OOM on GPU OOM,
 * CUVS_SEARCH_FAILED_GRAPH_DEGREE when the graph is too wide for the
 * search (cuvs_cagra_unsearchable_degree), 1 on failure. NULL bitset_words is
 * a failure (1), as in cuvs_bf_search_filtered.
 * Approximate (graph-based); faster than BF prefilter at large N.
 */
int cuvs_cagra_search_filtered(
    CuvsCagraIndex    index,
    const float      *query_vec,
    int               dim,
    int               top_k,
    const uint32_t   *bitset_words,
    int64_t           bitset_bits,
    CuvsSearchResult *results,
    int               device_id,
    uint32_t          itopk_size,
    uint32_t          search_width
);

#define CUVS_RESIDENT_CAGRA_BATCH_MAX 64

typedef enum {
    CUVS_CAGRA_RESIDENT_SEARCH_OK = 0,
    CUVS_CAGRA_RESIDENT_SEARCH_FAILED,
    CUVS_CAGRA_RESIDENT_SEARCH_CUDA_UNCONFIRMED
} CuvsCagraResidentSearchStatus;

#define CUVS_LEGACY_GRAPH_PROBE_BYTES (8u * 1024u * 1024u)
#define CUVS_LEGACY_GRAPH_WIKI_BYTES (128u * 1024u)
typedef struct {
    int64_t rows;
    uint32_t dim, k, itopk, width, degree;
    size_t backing_bytes;
} CuvsLegacyGraphShape;
typedef struct CuvsLegacyGraphSlot CuvsLegacyGraphSlot;

/* Caller retains the owning index and serializes prepare/replay/free. If CUDA
 * completion is unconfirmed, the slot and its index must remain live. */
CuvsCagraResidentSearchStatus cuvs_legacy_graph_prepare(
    CuvsCagraIndex index, int device, const CuvsLegacyGraphShape *shape,
    CuvsExtraSearchStop should_yield, void *arg, CuvsLegacyGraphSlot **slot);
CuvsCagraResidentSearchStatus cuvs_legacy_graph_replay(
    CuvsLegacyGraphSlot *slot, const float *query, CuvsSearchResult *out);
bool cuvs_legacy_graph_free(CuvsLegacyGraphSlot *slot);

/* Caller retains the pinned graph and input until completion is confirmed.
 * CUDA_UNCONFIRMED requires the daemon to terminate without releasing them. */
CuvsCagraResidentSearchStatus cuvs_cagra_search_resident_batch(
    CuvsCagraIndex index, const float *queries, int n_queries, int dim, int k,
    CuvsSearchResult *results, int device, uint32_t itopk_size, uint32_t search_width);

void cuvs_cagra_free(CuvsCagraIndex index, int device_id);

/* Width (graph_degree) of the index's graph; 0 if unknown. Host metadata only. */
int cuvs_cagra_graph_degree(CuvsCagraIndex index);

/* 3Q: Extend a CAGRA index in-place with n_new additional vectors.
 * new_vecs: row-major float32 [n_new × dim] on host.
 * max_chunk_size: 0 = auto (cagra::extend_params.max_chunk_size).
 * Returns 0 on success, 2 on dim mismatch, 1 on other failure. */
int cuvs_cagra_extend(CuvsCagraIndex index,
                      const float   *new_vecs,
                      int64_t        n_new,
                      int            dim,
                      uint32_t       max_chunk_size,
                      int            device_id);

/* 3Q: Compact a CAGRA index by removing tombstoned vectors.
 * keep_bits_words: host uint32_t bitset (bit[i]=1 → keep vector i).
 * n_total: total vector count (= bitset width = current index size).
 * metric: CUVS_METRIC_* — preserved in the rebuilt graph.
 * graph_degree / intermediate_graph_degree: the index's reloptions, with
 * which the kept rows are rebuilt (#261). graph_degree <= 0 keeps the
 * resident graph's width; intermediate <= 0 means 128; the intermediate
 * degree is raised to graph_degree if below it. The builder is cuVS auto.
 * Returns a NEW CuvsCagraIndex; caller must cuvs_cagra_free the old one.
 * Returns NULL on failure. */
CuvsCagraIndex cuvs_cagra_compact(CuvsCagraIndex  index,
                                   const uint32_t *keep_bits_words,
                                   int64_t         n_total,
                                   uint32_t        metric,
                                   int             graph_degree,
                                   int             intermediate_graph_degree,
                                   int             device_id,
                                   int            *ivfpq_retry);
/* Optional ivfpq_retry output: 0 = no retry selected, 1 = fp16 IVF-PQ retry,
 * 2 = fp32 IVF-PQ retry; populated even if that merge attempt fails.
 * One retry after memory exhaustion, unless already using explicit IVF-PQ. */

/*
 * 3P: GPU IVF-PQ index — product quantization, 10-100× less VRAM than CAGRA.
 * IdxT = int64_t; results map directly to CuvsSearchResult.item_id.
 * n_lists/pq_bits/pq_dim: 0 = auto (1024 / 8 / ceil(dim/2)).
 */
typedef void *CuvsIvfPqIndex;

int            cuvs_ivfpq_build(const float *vecs, int64_t n_vecs, int dim,
                                 uint32_t metric, uint32_t n_lists,
                                 uint32_t pq_bits, uint32_t pq_dim,
                                 int device_id, CuvsIvfPqIndex *out);
int            cuvs_ivfpq_search(CuvsIvfPqIndex index, const float *query_vec,
                                  int dim, int top_k, uint32_t n_probes,
                                  CuvsSearchResult *results, int device_id);
int            cuvs_ivfpq_serialize(CuvsIvfPqIndex index, const char *path,
                                     int device_id);
CuvsIvfPqIndex cuvs_ivfpq_deserialize(const char *path, int device_id);
/* Consume the open index file at its current offset and close it on return. */
CuvsIvfPqIndex cuvs_ivfpq_deserialize_fd(int fd, int device_id);
void           cuvs_ivfpq_free(CuvsIvfPqIndex index, int device_id);

/*
 * D-07(a): Train IVF-Flat clusters (centroids + per-row list assignments) for
 * exporting a pgvector IVFFlat index.
 *   vecs        : [n_vecs][dim] float32 (normalized for cosine; {0.0,1.0} for bit)
 *   n_lists     : number of clusters (1 <= n_lists <= n_vecs)
 *   binary_mode : non-zero rounds centroids (> 0.5 ? 1 : 0) and reassigns by Hamming/L2
 *   centers_out : caller buffer [n_lists * dim] float32
 *   labels_out  : caller buffer [n_vecs] uint32_t (each in 0..n_lists-1)
 * Returns 0 on success, -1 on error.
 */
int            cuvs_ivfflat_train(const float *vecs, int64_t n_vecs, int dim,
                                   uint32_t metric, uint32_t n_lists,
                                   int binary_mode, int device_id,
                                   float *centers_out, uint32_t *labels_out);

/*
 * Phase 3M: batched search — n_queries queries in one GPU dispatch.
 * queries is [n_queries][dim] row-major; results is [n_queries][top_k] row-major
 * (results[q*top_k + j] = j-th neighbor of query q). cuVS cagra/brute_force
 * search accept a Q×dim query matrix, so the whole batch is one kernel launch.
 * A top_k larger than the corpus is clamped and each query's tail padded per
 * the TAIL CONTRACT above.
 * Both return 0 on success, 2 on dim mismatch, CUVS_SEARCH_FAILED_OOM on GPU OOM,
 * 1 on other failure; the CAGRA one also CUVS_SEARCH_FAILED_GRAPH_DEGREE when the
 * graph is too wide for the batch (cuvs_cagra_unsearchable_degree).
 */
int cuvs_cagra_search_batch(
    CuvsCagraIndex   index,
    const float     *queries,
    int              n_queries,
    int              dim,
    int              top_k,
    CuvsSearchResult *results,
    int              device_id,
    uint32_t         itopk_size,
    uint32_t         search_width
);

int cuvs_bf_search_batch(
    CuvsBfIndex      index,
    const float     *queries,
    int              n_queries,
    int              dim,
    int              top_k,
    CuvsSearchResult *results,
    int              device_id
);

/*
 * cuVS CPU HNSW index (Phase 3I-1)
 *
 * After CAGRA build, cuvs_hnsw_serialize() converts the GPU graph to a
 * CPU hnswlib index and writes it to `path` (.hnsw sidecar).  The daemon
 * can then load and search it without a GPU when cpu_hnsw_fallback is on.
 *
 * #106: hnswlib aborts on graphs smaller than CUVS_HNSW_MIN_ELEMENTS, so those
 * are skipped rather than written. That is NOT success — a caller that reads
 * rc == 0 as "the sidecar exists" then hands out a path to a file nobody
 * created. The three outcomes are distinct:
 *   CUVS_HNSW_SERIALIZE_OK      (0)  file written at `path`
 *   CUVS_HNSW_SERIALIZE_SKIPPED (1)  nothing written, corpus too small; the
 *                                    CAGRA index stays usable for GPU search
 *   negative                         failure, nothing usable written
 * Both the GPU wrapper and the CPU shim apply the same threshold so the skip
 * is reproducible without a GPU.
 */
typedef void *CuvsHnswIndex;

/* Private HNSW build; no mutable index handle or permanent registry entry.
 * owner_fd is a separate lifecycle socket. out_fd is read-only disk storage,
 * unlinked before return. The caller supplies a request-private workdir. */
typedef struct CuvsHnswFileBuild {
    uint64_t n_vecs;
    uint64_t host_budget;
    uint64_t gpu_budget;
    uint32_t dim;
    uint32_t metric;
    uint32_t graph_degree;
    uint32_t intermediate_degree;
    uint32_t hierarchy;
    uint32_t build_algo;
    uint32_t ef_construction;
    uint32_t auto_overflow; /* CUVS_HNSW_OVERFLOW_*: daemon --hnsw-auto-overflow */
    uint32_t ace_quality;   /* CUVS_HNSW_ACE_QUALITY_AUTO or Q: daemon --hnsw-ace-build-quality */
    CuvsHnswPolicy *policy; /* successful actual build receipt; caller-owned */
    CuvsHnswNnReadback *nn_readback; /* successful direct NN consumed settings */
    /* Internal safe-boundary observer. Never received from IPC; only a
     * CUVS_TEST_HOOKS daemon installs it for controlled failure fixtures. */
    int (*phase_hook)(void *arg, const char *phase);
    void *phase_arg;
} CuvsHnswFileBuild;

uint32_t cuvs_hnsw_sdk_nn_default_iterations(void);

int cuvs_hnsw_build_file(int vectors_fd, int owner_fd,
    const CuvsHnswFileBuild *params, const char *workdir, int device_id,
    int *out_fd, char *error, size_t error_len);

/* Reap only private temporary directories whose daemon lease lock is gone. */
int cuvs_hnsw_reap_workdirs(const char *root);

#define CUVS_HNSW_SERIALIZE_OK        0
#define CUVS_HNSW_SERIALIZE_SKIPPED   1

int           cuvs_hnsw_serialize(CuvsCagraIndex cagra_idx,
                                   const char *path, int device_id);
CuvsHnswIndex cuvs_hnsw_deserialize(const char *path, int dim,
                                     uint32_t metric, int device_id);
/* ef <= 0 => use max(200, k) */
int           cuvs_hnsw_search(CuvsHnswIndex hidx, const float *query,
                                int dim, int k, int ef,
                                CuvsSearchResult *out);
void          cuvs_hnsw_free(CuvsHnswIndex hidx);

/*
 * cuvs_cagra_extract_adjacency — Phase 3J: direct CAGRA→pgvector path.
 *
 * Copies the CAGRA graph adjacency list and corpus vectors from GPU VRAM to
 * caller-allocated CPU buffers (freed by the caller with free()).
 *
 * adj_out       : [n_vecs * graph_degree] uint32_t row-major adjacency matrix
 * vecs_out      : [n_vecs * dim] float32 corpus vectors
 * n_vecs_out    : number of vectors
 * graph_degree_out : adjacency list width (CAGRA build parameter)
 * dim_out       : width of each row of vecs_out (the index's dataset)
 *
 * Returns 0 on success, -1 on failure (logs to stderr).
 */
int cuvs_cagra_extract_adjacency(
    CuvsCagraIndex  handle,
    uint32_t      **adj_out,
    float         **vecs_out,
    size_t         *n_vecs_out,
    int            *graph_degree_out,
    int            *dim_out,
    int             device_id
);

/*
 * cuvs_cagra_serialize / cuvs_cagra_deserialize
 * Persist/restore a CAGRA index to/from a file path using cuVS native format.
 */
int            cuvs_cagra_serialize(CuvsCagraIndex index, const char *path,
                                    int device_id);
CuvsCagraIndex cuvs_cagra_deserialize(const char *path, int dim,
                                       int device_id);

/*
 * Write a .cagra file that is meant to be byte for byte the file
 * cagra::serialize(include_dataset=true) writes for a float32 strided dataset
 * (the layout follows the cuVS 26.04 source; the daemon's
 * PG_CUVS_DIRECT_CAGRA_VERIFY=1 compares the two files), so the daemon can
 * write the dataset body (most of the file: n*dim*4 bytes against
 * n*degree*4 for the graph) from host memory while the GPU builds and only
 * the head, the graph and the middle after the build.
 *
 * File: [head][graph body n*degree*4][middle][dataset body n*dim*4].
 * `head` and `middle` are the numpy-framed scalars and npy headers; their
 * bytes are produced by the same RAFT serializer calls and C++ types that
 * cuVS uses (cuvs_wrapper.cu), never spelled out by hand.
 */
typedef struct CuvsCagraFileLayout {
    int64_t  n_rows;
    uint32_t dim, graph_degree, stride, metric;  /* metric = CUVS_METRIC_* */
    uint64_t graph_body_off;     /* start of the graph body (= head length) */
    uint64_t middle_off;         /* content_map scalar = graph_body_off + n*degree*4 */
    uint64_t dataset_body_off;   /* start of the dataset body */
    uint64_t total_bytes;
} CuvsCagraFileLayout;

/* Compute the layout on the host, no GPU. stride = round_up(dim, 4) (the
 * dataset row stride cuvs_cagra_build_multi attaches). graph_degree <= 0 means
 * the build default 64. Returns 0, or -1 (bad argument, no cuVS format in this
 * build). */
int cuvs_cagra_file_layout(int64_t n_rows, int dim, int graph_degree, uint32_t metric,
                           CuvsCagraFileLayout *out);

/* Where the file at `path`, written by cagra::serialize(include_dataset=true) for an index of n_rows
 * x dim float32 rows (cuvs_cagra_serialize, as every shard is), keeps those rows: *rows_off is the
 * first byte of n_rows x dim unpadded floats. The graph degree is the one the file size leaves room
 * for, and the file's head and middle bytes must equal those of that layout. Host only, no GPU.
 * Returns 0, 1 when the file is not in that layout (a cuVS format change, another file), or -1 on an
 * I/O error or a bad argument. */
int cuvs_cagra_file_rows(const char *path, int64_t n_rows, int dim, uint32_t metric,
                         uint64_t *rows_off);

/* After the build: check the index really has the shape `layout` was computed
 * for (size, dim, graph_degree, metric, a strided float32 dataset of n_rows x
 * dim with that stride, no source_indices), write the head, the graph body
 * and the middle at their offsets of `fd` (pwrite) and fsync it. The dataset
 * body is the caller's.
 * Must be called with the daemon's g_index_mutex held (it shares one static
 * pinned staging buffer). Returns 0 on success, 1 when the shape differs (the
 * caller falls back to cuvs_cagra_serialize), -1 on an I/O or CUDA error. */
int cuvs_cagra_write_prefix(CuvsCagraIndex index, int fd, const CuvsCagraFileLayout *layout,
                            int device_id);

/* VRAM query -- returns free VRAM bytes on the specified CUDA device. */
size_t cuvs_vram_free_bytes_on(int device_id);

/* I4 / FACT-45 phys_free: cudaMemGetInfo free + async mempool reclaimable,
 * without the RMM pool headroom adjustment and without subtracting other
 * builds' pending claims. Used only by AR6/AR7. 0 on any CUDA failure. */
size_t cuvs_vram_physical_free_bytes_on(int device_id);
/* cudaMemGetInfo only: excludes reusable pool/async cache; 0 on query error.
 * Used before SDK builds whose HMM faults need backing outside those pools. */
size_t cuvs_vram_raw_free_bytes_on(int device_id);

/* Legacy: free VRAM on device 0 (used by unit test binary). */
size_t cuvs_vram_free_bytes(void);

/* GPU availability check -- returns 1 if any CUDA device is accessible. */
int cuvs_gpu_available(void);

/* The number of SMs of a device (cached), or 0 when it cannot be read. The CPU shim has none. */
int cuvs_gpu_sm_count(int device_id);

/* The graph_degree of a CAGRA index when a search of n_queries queries for top_k rows (itopk_size as passed to the
 * search) would run the multi-CTA kernel, which cannot search that graph (cuvs_cagra_degree_searchable), else 0. The
 * CAGRA searches below refuse such a search with CUVS_SEARCH_FAILED_GRAPH_DEGREE before they reach the GPU. The CPU shim has no graph: 0. */
int cuvs_cagra_unsearchable_degree(CuvsCagraIndex index, uint32_t n_queries, int top_k, uint32_t itopk_size,
                                   int device_id);

/* Warm-up a specific GPU device: trigger one-time context/RMM/cuBLAS init. */
void cuvs_warmup_device(int device_id);

/* Legacy: warm-up device 0 (used by unit test binary). */
void cuvs_warmup(void);

/* test/admin: eat/free raw VRAM to trigger physical CUDA OOM */
int cuvs_eat_vram(int64_t leave_bytes, int device_id);
int cuvs_free_vram(int device_id);

/* test: arm (enable=1) or disarm (enable=0) synthetic OOM injection in cuvs_cagra_extend.
 * When armed, the next extend call throws bad_alloc and self-clears the flag. */
void cuvs_set_inject_extend_oom(int enable);

/* Was the most recent cuvs_cagra_build[_multi] failure (NULL return) on this
 * thread caused by an out-of-memory condition? Returns 1 and clears the flag,
 * so the daemon can report an after-admission OOM (ADR-086: no eviction, no
 * retry) apart from a non-OOM build failure. */
int cuvs_last_build_was_oom(void);
/* cuvs_cagra_search and cuvs_bf_search return 0 on success, 2 for a query whose
 * dimension differs from the index, CUVS_SEARCH_FAILED_OOM when the search ran out
 * of GPU memory (std::bad_alloc, incl. RMM out_of_memory), and 1 for any other
 * failure, for example a CUDA kernel launch error. The daemon reports only the
 * OOM case as "GPU VRAM exhausted". cuvs_last_search_error() returns the reason of
 * the most recent failed search on the calling thread ("" when none), for example
 * "cudaErrorInvalidValue:invalid argument at search_multi_cta.cuh:241". */
#define CUVS_SEARCH_FAILED_OOM 3
#define CUVS_SEARCH_FAILED_GRAPH_DEGREE 4
const char *cuvs_last_search_error(void);
/* Pool-upstream growth request matched to the final build exception, not the caller's logical bytes.
 * Per request thread; read and clear. No captured request (including synthetic
 * OOM or an exception propagated from another host thread) returns -1. */
int64_t cuvs_last_failed_allocation_bytes(void);
/* I3 (C5 ATT): 1 if the last cuvs_cagra_build[_multi] on this thread failed
 * because the built index did not hold all n rows of its dataset (cuVS only
 * warns and returns a graph-only index). Read and clear, per thread. */
int cuvs_last_build_attach_failed(void);

/* test: arm synthetic build OOM — the next n_fail cuvs_cagra_build[_multi] calls
 * fail with OOM (each decrements the counter), then builds succeed. Lets a Tier-1
 * test exercise the daemon's evict-and-retry path deterministically. */
void cuvs_set_inject_build_oom(int n_fail);

#ifdef __cplusplus
}
#endif
