#pragma once

/*
 * cuvs_ipc.h — UDS + shm_open IPC protocol between PostgreSQL backends
 * and the pg_cuvs_server GPU sidecar daemon (ADR-008).
 *
 * Transport split:
 *   UDS socket  — small command/reply frames (metadata only)
 *   shm_open    — large vector payloads (zero-copy)
 *
 * Default socket path: /tmp/.s.pg_cuvs.<postmaster_pid>
 * Configured via cuvs.socket_path GUC.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include "cuvs_admission_contract.h"

#define CUVS_MAX_GPUS 16

/* ----------------------------------------------------------------
 * Protocol identity (#77)
 *
 * CuvsCmdFrame grows by appending fields, so a daemon and an extension built
 * from different revisions of this header disagree on the frame layout AND on
 * sizeof(CuvsCmdFrame). Without a marker the daemon would simply reinterpret
 * the bytes it got — a silent wrong-answer failure. The magic and version are
 * therefore the FIRST two fields of the frame, and the daemon validates them
 * before reading the rest (see connection_thread), which detects skew in both
 * directions:
 *   old extension -> new daemon: the magic slot holds the old frame's `op`
 *                                (a small integer) -> magic mismatch -> refused.
 *   new extension -> old daemon: the old daemon reads the magic as `op`
 *                                -> no such op -> "unknown op" error.
 *
 * Bump CUVS_PROTO_VERSION whenever CuvsCmdFrame or CuvsReplyHeader layout
 * changes. Deploy the extension and daemon together:
 *   make install && make install-server
 * ---------------------------------------------------------------- */
#define CUVS_PROTO_MAGIC   0x50435556u  /* 'VUCP' LE — "PG CUVS" tag */
#define CUVS_PROTO_VERSION 7u   /* 7: + index_relfilenode and heap_relfilenode (the build identity), CUVS_STATUS_NOT_CURRENT.
                                 * 6: + delta_search_mode (the daemon honors cuvs.delta_search).
                                 * 5: I3 set (ADR-081, ADR-086): CuvsReplyHeader
                                 * + err_out (admission payload) + notice_out.
                                 * 4: + CAGRA itopk_size / search_width.
                                 * 3: daemon replies for EXPORT_ADJACENCY /
                                 * EXPORT_HNSW_SHM / SEARCH_BATCH now carry the
                                 * payload as an SCM_RIGHTS fd instead of a
                                 * /dev/shm name (#165). The frame layout is
                                 * unchanged, but a mixed pair would clear the
                                 * handshake and then fail mid-request, so the
                                 * version carries the reply contract too.
                                 * 2: + cagra_batch_wait_us (#160) */

/* ----------------------------------------------------------------
 * Op codes
 * ---------------------------------------------------------------- */
#define CUVS_OP_SEARCH    1
#define CUVS_OP_BUILD     2
#define CUVS_OP_STATUS    3   /* per-index search stats; index_oid==0 = all in db */
#define CUVS_OP_MARK_STALE 4  /* flag an index stale after a heap write */
#define CUVS_OP_CACHE_STATS 5 /* daemon-global VRAM cache counters */
#define CUVS_OP_SHARD_STATS 6 /* Phase 3F: per-shard stats for sharded indexes */
#define CUVS_OP_DROP_INDEX  7 /* Phase 3G.1: free a dropped index + unlink its artifacts */
#define CUVS_OP_EXPORT_ADJACENCY 8 /* Phase 3J: export CAGRA adjacency+vecs via shm */
#define CUVS_OP_EXPORT_HNSW_SHM  9 /* Phase 3J: run from_cagra() → /dev/shm, return path */
#define CUVS_OP_SEARCH_BATCH    10 /* Phase 3M: Q queries in one request, Q×K reply via shm */
#define CUVS_OP_BUILD_IVFPQ    11 /* 3P: build an IVF-PQ index */
#define CUVS_OP_SEARCH_IVFPQ   12 /* 3P: search an IVF-PQ index */
#define CUVS_OP_EXTEND         13 /* 3Q: cagra::extend CAGRA index in-place */
#define CUVS_OP_COMPACT        14 /* 3Q: cagra::merge with tombstone filter */
#define CUVS_OP_SET_VRAM_BUDGET 15 /* admin/test: set per-GPU VRAM budget (bytes); 0=unlimited */
#define CUVS_OP_EAT_VRAM        16 /* test: cudaMalloc to leave only n_vecs bytes free on GPU dim */
#define CUVS_OP_FREE_VRAM       17 /* test: release the g_vram_eaten allocation on GPU dim */
#define CUVS_OP_INJECT_EXTEND_OOM 18 /* test: make next cuvs_cagra_extend throw bad_alloc (0=off,1=on) */
#define CUVS_OP_SEARCH_STREAM_BF 19 /* ADR-064: out-of-core filtered BF — gather filter-passing
                                     * vectors from the .vectors sidecar (pread), chunked GPU BF,
                                     * running top-k merge. cmd.n_vecs carries the per-chunk cap. */
#define CUVS_OP_INJECT_BUILD_OOM 20 /* ADR-070: arm synthetic OOM for the next N cuvs_cagra_build
                                     * calls (cmd.dim = N; 0 = disarm) to test evict-and-retry. */
#define CUVS_OP_BUILD_FLAT       21 /* ADR-073: build a standalone `flat` GPU exact brute-force
                                     * index — persists .tids + .vectors only (no .cagra graph).
                                     * Same [vectors][tids] corpus payload as CUVS_OP_BUILD. */
#define CUVS_OP_SEARCH_BF_TRANSIENT 22 /* ADR-073 (B): one-shot GPU exact BF over a per-query corpus
                                     * supplied by the backend (no resident IndexEntry). Corpus
                                     * [vectors][tids] handed off via SCM_RIGHTS memfd (filter_shm_key
                                     * names the SHM-tier fallback); query in shm_key. Non-evicting
                                     * VRAM admission; returns top-k (tid,distance). */
#define CUVS_OP_BUILD_HNSW_FILE 23 /* temporary, private HNSW build; no registry entry */

/* New op-specific payload: leaves the legacy v3 command/reply ABI intact.
 * First SCM_RIGHTS frame: this struct + raw float32 vector file FD.
 * Second frame: one byte + separate owner socket FD. Reply: readiness byte,
 * then CuvsReplyHeader + read-only regular HNSW file FD (success only).
 * Owner channel: C=cancel, EOF=owner lost, A=result handoff acknowledged. */
#include "cuvs_hnsw_policy.h"
/* v4 (2026-11-09): the reply appends CuvsHnswBudgetSnapshot, so a v3 peer
 * is refused with the co-deploy message instead of a short read.
 * v5 (2026-11-10): the reply appends CuvsHnswAceReadback after the budget.
 * v6 appends NN readback, refusing mixed-size extension/daemon pairs. */
#define CUVS_HNSW_FILE_VERSION 6u
typedef struct CuvsHnswFileRequest {
    uint32_t version;
    uint32_t hierarchy;        /* 0=NONE (nsw), 1=GPU; never CPU */
    uint64_t host_budget;      /* nonzero admission budget, not an RSS guarantee */
    uint32_t build_algo;
    uint32_t ef_construction;
} CuvsHnswFileRequest;

static inline int cuvs_hnsw_file_version_supported(uint32_t version)
{
    return version == CUVS_HNSW_FILE_VERSION;
}

static inline int cuvs_hnsw_file_request_supported(const CuvsHnswFileRequest *r)
{
    return r && cuvs_hnsw_file_version_supported(r->version) && r->hierarchy <= 1
        && r->host_budget && cuvs_hnsw_algo_supported(r->build_algo)
        && r->ef_construction >= 4 && r->ef_construction <= 1000;
}

/* budget (nullable) receives the daemon's decision bytes from any reply,
 * including a refusal; it is zeroed when no reply arrived. */
struct CuvsHnswBudgetSnapshot;
int cuvs_ipc_build_hnsw_file(const char *socket_path, int vectors_fd,
    uint64_t n_vecs, uint32_t dim, uint32_t metric, uint32_t graph_degree,
    uint32_t intermediate_degree, uint32_t hierarchy, uint64_t host_budget,
    uint32_t build_algo, uint32_t ef_construction, CuvsHnswPolicy *policy,
    struct CuvsHnswBudgetSnapshot *budget, CuvsHnswAceReadback *ace_readback,
    CuvsHnswNnReadback *nn_readback,
    int *hnsw_fd, char *error, size_t error_len);
/* Work the backend runs while it waits for the build reply. Returns nonzero
 * while more work remains. It runs between socket polls on the calling
 * thread and MUST NOT longjmp (no ereport/CHECK_FOR_INTERRUPTS): this
 * function owns the socket and owner FDs until it returns. Interrupts are
 * still observed through the wait callback before every poll. */
typedef int (*CuvsIpcIdleWork)(void *arg);
/* 1 when the last cuvs_ipc_build_hnsw_file_idle() call stopped because the
 * wait callback reported a backend interrupt and the backend sent its cancel
 * token; 0 otherwise, including a daemon reply whose status is CANCELED. */
int cuvs_ipc_hnsw_backend_cancelled(void);
int cuvs_ipc_build_hnsw_file_idle(const char *socket_path, int vectors_fd,
    uint64_t n_vecs, uint32_t dim, uint32_t metric, uint32_t graph_degree,
    uint32_t intermediate_degree, uint32_t hierarchy, uint64_t host_budget,
    uint32_t build_algo, uint32_t ef_construction, CuvsHnswPolicy *policy,
    struct CuvsHnswBudgetSnapshot *budget, CuvsHnswAceReadback *ace_readback,
    CuvsHnswNnReadback *nn_readback,
    int *hnsw_fd, char *error, size_t error_len,
    CuvsIpcIdleWork idle, void *idle_arg, uint32_t db_oid, uint32_t table_oid);
#define CUVS_OP_SERVER_SETTINGS    24 /* read-only daemon startup settings */
#define CUVS_OP_RMM_POOL_STATUS    25 /* quota and live pool counters */

/* I3-C (UC-5, ADR-087 decision 4; opcode range 40..44). Read-only forecasts
 * the backend asks for BEFORE its heap scan, from table statistics. Neither
 * op admits, reserves or locks anything for later; the build op re-decides
 * from the spooled row count and stays authoritative. */
#define CUVS_OP_HNSW_ROUTE_PREFLIGHT 40 /* hnsw route + disk precheck forecast */
#define CUVS_OP_CAGRA_AR0_PREFLIGHT  41 /* CAGRA per-GPU admission limit for AR0 */

/* Page-format requests keep the v6 command and reply layouts. BUILD_PAGES
 * carries this length-prefixed frame before the ordinary corpus handoff. */
#define CUVS_OP_BUILD_PAGES   45
#define CUVS_OP_SEARCH_PAGES          46
#define CUVS_OP_SEARCH_PAGES_BATCH    47
#define CUVS_OP_SEARCH_PAGES_FILTERED 48
#define CUVS_OP_MARK_PAGES_EMPTY      49
#define CUVS_OP_UNLOAD_PAGE_LEGACY    50
#define CUVS_OP_SUPPLY_PAGES          51
#define CUVS_OP_DROP_PAGES_INDEX      52 /* fixed index_dir after the v6 command */
#define CUVS_OP_SEARCH_PAGE_OVERLAY   56
#define CUVS_OP_SEARCH_PAGE_OVERLAY_BATCH 57
#define CUVS_OP_FOLD_READY            58
#define CUVS_OP_FOLD_COMMITTED        59
#define CUVS_OP_FOLD_DISCARD          60

/* An opt-in legacy CAGRA command. The v6 command and reply headers stay fixed.
 * The command is followed by CuvsExtraSearchRequest and dim floats.
 * An OK reply carries CuvsExtraSearchReply followed by n_results CuvsResults. */
#define CUVS_OP_SEARCH_EXTRA             61
#define CUVS_OP_SEARCH_PAGE_RESIDENT     62
#define CUVS_OP_FOLD_RESIDENT_COMMITTED  63
#define CUVS_OP_FOLD_RESIDENT_READY      66
#define CUVS_OP_PAGE_HISTORY_PRUNE       68
/* These use their corresponding BUILD payloads and require publication
 * approval on the request socket. Distinct operations fail closed against
 * daemons that only understand the original BUILD protocol. */
#define CUVS_OP_BUILD_APPROVAL           70
#define CUVS_OP_BUILD_PAGES_APPROVAL     71
#define CUVS_OP_BUILD_FLAT_APPROVAL      72
#define CUVS_OP_BUILD_IVFPQ_APPROVAL     73

/* Page-format HNSW source exports. Each keeps the command frame and the
 * reply of its legacy opcode: EXPORT_ADJACENCY, EXPORT_HNSW_SHM (always
 * paired) and EXPORT_HNSW_UPPER. The command carries the index dim and metric.
 * After it the backend sends one CuvsPageSearchRequest naming the exact
 * published head (tail == folded, dead_slots == 0, resume fields zero) with one
 * SCM_RIGHTS descriptor: a CuvsTidsHeader file whose n_vecs == n_slots TIDs are
 * the heap TIDs of slots [0, n_slots), read by PostgreSQL from the TID pages.
 * The daemon pins that registered graph and exports it with those TIDs. A
 * daemon without these opcodes replies "unknown op" (CUVS_STATUS_ERROR).
 *
 * Recovery from an older checkpoint registers a graph whose rows end at the
 * checkpoint's slot count L_g < n_slots, with slots [L_g, n_slots) kept as
 * proxy vectors. cmd->n_vecs == CUVS_PAGE_EXPORT_PREFIX_OK says the backend
 * inserts such slots from the heap itself: the daemon then exports the graph
 * rows [0, L_g) with the first L_g TIDs, and the reply's row count tells the
 * backend L_g. A backend that leaves n_vecs zero expects every slot, and gets
 * CUVS_STATUS_PAGE_GRAPH_PARTIAL instead. A daemon older than this flag
 * ignores n_vecs and answers that status for such a graph. */
#define CUVS_OP_EXPORT_PAGE_ADJACENCY    76
#define CUVS_OP_EXPORT_PAGE_HNSW_SHM     77
#define CUVS_OP_EXPORT_PAGE_HNSW_UPPER   78
/* Mode hnswlib_file: the reply of EXPORT_HNSW_SHM, carrying the hnswlib file
 * the head's build serialized (cuvs.cpu_hnsw_fallback) instead of a new one.
 * Only a base head (graph_nonce == base_nonce, folded == 0) has that file. */
#define CUVS_OP_EXPORT_PAGE_HNSW_FILE    79
#define CUVS_PAGE_EXPORT_PREFIX_OK        1

#define CUVS_EXTRA_SEARCH_VERSION         1u
#define CUVS_EXTRA_SEARCH_MAX_K         512u
#define CUVS_EXTRA_SEARCH_MAX_DIM      3072u
#define CUVS_EXTRA_SEARCH_MAX_ROWS    32768u
#define CUVS_EXTRA_SEARCH_MAX_COMPONENTS (8u * 1024u * 1024u)
#define CUVS_EXTRA_SEARCH_TIMEOUT_MS   3000

typedef struct CuvsExtraSearchRequest {
    uint32_t version;
    uint32_t max_components;  /* zero for the first, ordinary CAGRA search */
    uint64_t generation;      /* zero for first, exact first-reply token for extra */
    uint64_t dir_dev;         /* heap backend's sidecar-directory device */
    uint64_t dir_ino;         /* sidecar-directory inode, nonzero */
    int64_t  deadline_ms;     /* shared statement CLOCK_MONOTONIC deadline */
} CuvsExtraSearchRequest;

typedef struct CuvsExtraSearchReply {
    uint64_t generation;
    uint32_t scored_rows;     /* extra search only */
    uint32_t components;      /* completed row × dimension evaluations */
} CuvsExtraSearchReply;
#define CUVS_PAGE_INDEX_DIR_SIZE 256 /* fixed path field on the wire */
#define CUVS_PAGE_SLOT_INVALID UINT64_MAX
#define CUVS_PAGE_BUILD_DEFER_LEGACY 1U
#define CUVS_PAGE_SEARCH_MAX_K 4000
/* Per-RPC query cap for page-format search opcodes (inline UDS reply).
 * Larger SQL batches up to cuvs.max_batch_queries are split into balanced
 * chunks of at most this size in pg_cuvs.c so daemon/backend allocations,
 * UDS reply bursts, and g_index_mutex hold time stay bounded without
 * changing IPC protocol v6. */
#define CUVS_PAGE_SEARCH_MAX_QUERIES 1024
/* The resident cursor can continue pending ranks independently of the
 * supported cuVS CAGRA kernel output width for its base graph. */
#define CUVS_PAGE_RESIDENT_BASE_MAX_K 1024U
#define CUVS_PAGE_BATCH_MAX 4096U
#define CUVS_PAGE_OVERLAY_MAX 200000U

typedef struct CuvsPageBuildRequest
{
    uint32_t length;
    uint32_t flags;
    uint64_t index_nonce;
    uint64_t build_xid;
    uint64_t system_identifier;
} CuvsPageBuildRequest;

int cuvs_ipc_mark_pages_empty(const char *socket_path, uint32_t db_oid,
    uint32_t index_oid, const char *index_dir, const CuvsPageBuildRequest *request);

/* Both requests use the unchanged v6 envelope. This unit serves the base
 * range only. The resume fields must be zero until continuation is enabled. */
typedef struct CuvsPageSearchRequest
{
    uint32_t length;
    uint32_t resume_count;
    uint64_t system_identifier;
    uint64_t index_nonce;
    uint64_t base_nonce;
    uint64_t graph_nonce;
    uint64_t n_slots;
    uint64_t folded;
    uint64_t tail;
    uint64_t dead_slots;
    float    resume_distance;
    uint32_t reserved; /* Fold-enabled SUPPLY_PAGES carries a one-based live base slot hint. */
} CuvsPageSearchRequest;

/* Only new overlay opcodes use this extended frame. Existing page search
 * opcodes keep their original request and result layouts. */
typedef struct CuvsPageOverlayRequest
{
    CuvsPageSearchRequest base;
    uint64_t boot_id;
    uint64_t from;
    uint32_t positions;
    uint32_t vector_rows;
    char supplement_shm[64];
} CuvsPageOverlayRequest;

enum CuvsPagePositionState
{
    CUVS_PAGE_POSITION_DEAD = 0,
    CUVS_PAGE_POSITION_VECTOR = 1,
    CUVS_PAGE_POSITION_INVISIBLE = 2
};

typedef struct CuvsPagePosition
{
    uint32_t block;
    uint32_t state;
} CuvsPagePosition;

typedef struct CuvsPageSupplement
{
    const CuvsPagePosition *marks;
    const float *vectors;
    uint32_t positions;
    uint32_t vector_rows;
} CuvsPageSupplement;

typedef struct CuvsPageProgress
{
    uint64_t daemon_id;
    uint64_t covered_upto;
} CuvsPageProgress;

/* Overlay SEARCH replies use the v6 header's delta_merged field for this
 * route-local flag. Legacy .delta commands retain their existing meaning. */
#define CUVS_PAGE_OVERLAY_RECOVERY_PLACEHOLDERS 1U

/* SUPPLY_PAGES requests carry this route-local flag in the frame's
 * shard_overfetch field, which the opcode otherwise leaves unused and older
 * daemons ignore. It makes the covered pending range eligible for a fold
 * without the default policy's minimum size or idle wait. */
#define CUVS_PAGE_SUPPLY_FOLD_NOW 1U

typedef struct CuvsPageOverlayResult
{
    uint64_t slot;
    float distance;
    uint32_t block;
} CuvsPageOverlayResult;

/* Op 62 appends this window and the base and pending arrays after an OK
 * reply's progress. Each count is bounded by CUVS_PAGE_SEARCH_MAX_K.
 * The reply header's n_results is the sum of the two counts. */
typedef struct CuvsPageResidentWindow
{
    uint32_t base_count;
    uint32_t pending_count;
    uint32_t pending_left;
    uint32_t base_k;
} CuvsPageResidentWindow;

/* The first window uses cmd.k for both limits. Later windows take this
 * frame on the same socket. Zero base_k retains the previous base list. */
typedef struct CuvsPageResidentAdvance
{
    uint32_t base_k;
    uint32_t pending_limit;
    uint32_t filter_words; /* optional PG snapshot exclusion bitmap follows */
    uint32_t reserved;
} CuvsPageResidentAdvance;

#define CUVS_PAGE_RESIDENT_KEEPALIVE 1u

typedef struct CuvsPageResidentCursor
{
    int fd;
} CuvsPageResidentCursor;

int cuvs_ipc_supply_pages(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    const CuvsPageOverlayRequest *request, int dim, uint32_t metric,
    const CuvsPageSupplement *supplement, CuvsPageProgress *progress);
int cuvs_ipc_query_page_supply(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    const CuvsPageOverlayRequest *request, int dim, uint32_t metric, CuvsPageProgress *progress);
/* Supply, or query when supplement is NULL, with an optional FOLD_NOW flag. */
int cuvs_ipc_fold_supply_pages(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    const CuvsPageOverlayRequest *request, int dim, uint32_t metric,
    const CuvsPageSupplement *supplement, bool fold_now, CuvsPageProgress *progress);

/* results must hold nq * k entries. Batch rows pad unused positions with
 * CUVS_PAGE_SLOT_INVALID; base graph rows use block=0 (no heap block hint). */
int cuvs_ipc_search_page_overlay(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    const CuvsPageOverlayRequest *request, const float *queries, int nq, int dim, int k,
    uint32_t metric, uint32_t itopk_size, uint32_t search_width, uint32_t use_cpu_hnsw,
    uint32_t search_mode, uint32_t bf_precision, const CuvsPageSupplement *supplement,
    CuvsPageOverlayResult *results, int *count, uint32_t *latency_us, CuvsPageProgress *progress, uint32_t cold_exact_table_oid);

/* Initialize cursor with .fd = -1. It owns the socket after a complete OK
 * reply. Capacities are counts of elements and must cover the requested
 * limits. Window and result arrays are usable on OK. */
int cuvs_ipc_search_page_resident(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    const CuvsPageOverlayRequest *request, const float *query, int dim, int k,
    uint32_t metric, uint32_t itopk_size, uint32_t search_width, uint32_t use_cpu_hnsw,
    uint32_t search_mode, uint32_t bf_precision,
    uint32_t cagra_batch_wait_us, uint32_t bf_batch_wait_us,
    const CuvsPageSupplement *supplement,
    CuvsPageResidentCursor *cursor,
    CuvsPageOverlayResult *base_results, size_t base_capacity,
    CuvsPageOverlayResult *pending_results, size_t pending_capacity,
    CuvsPageResidentWindow *window, uint32_t *latency_us, CuvsPageProgress *progress, uint32_t cold_exact_table_oid);

/* Pass the window from the previous OK reply. A positive base_k must exceed
 * the previous base_k and returns a replacement base list. A zero limit
 * permits a NULL array and returns zero rows for that array. Keep the
 * preceding base array and its count when base_k is zero. Any non-OK return
 * closes the cursor. */
int cuvs_ipc_advance_page_resident(CuvsPageResidentCursor *cursor,
    uint32_t base_k, uint32_t pending_limit,
    const uint32_t *excluded, uint32_t filter_words,
    CuvsPageOverlayResult *base_results, size_t base_capacity,
    CuvsPageOverlayResult *pending_results, size_t pending_capacity,
    CuvsPageResidentWindow *window, uint32_t *latency_us, CuvsPageProgress *progress);

/* Idempotent cleanup for normal completion and caller exception paths. */
void cuvs_ipc_close_page_resident(CuvsPageResidentCursor *cursor);
/* Extend the idle wait while PostgreSQL is visiting base index slots. */
bool cuvs_ipc_hold_page_resident(CuvsPageResidentCursor *cursor);

bool cuvs_ipc_page_overlay_used_recovery_placeholders(void);

typedef struct CuvsPageFoldQuery
{
    uint32_t length;
    uint32_t reserved;
    uint64_t system_identifier;
    uint64_t boot_id;
} CuvsPageFoldQuery;

typedef struct CuvsPageResidentFoldQuery
{
    CuvsPageFoldQuery query;
    uint64_t index_nonce;
    uint64_t boot_started_us;
} CuvsPageResidentFoldQuery;

typedef struct CuvsPageFoldEvent
{
    uint32_t length;
    uint32_t db_oid;
    uint32_t index_oid;
    uint32_t positions;
    uint64_t system_identifier;
    uint64_t boot_id;
    uint64_t daemon_id;
    uint64_t index_nonce;
    uint64_t base_nonce;
    uint64_t parent_graph_nonce;
    uint64_t graph_nonce;
    uint64_t parent_n_slots;
    uint64_t parent_folded;
} CuvsPageFoldEvent;

typedef struct CuvsPageFoldResult
{
    CuvsPageFoldEvent event;
    uint64_t transition_lsn;
} CuvsPageFoldResult;

typedef struct CuvsPageResidentFoldResult
{
    CuvsPageFoldResult fold;
    uint32_t transition_xid;
    uint32_t reserved;
} CuvsPageResidentFoldResult;

typedef struct CuvsPageHistoryPrune
{
    CuvsPageSearchRequest base;
    uint64_t boot_id;
    uint64_t boot_started_us;
} CuvsPageHistoryPrune;

bool cuvs_page_fold_event_valid(const CuvsPageFoldEvent *event);

/* READY returns one fixed event on OK and no payload on NOT_FOUND.
 * The output is written only after a complete, validated OK reply. */
int cuvs_ipc_page_fold_ready(const char *socket_path, uint32_t db_oid,
    uint64_t system_identifier, uint64_t boot_id, CuvsPageFoldEvent *event);
/* An index-specific consumer receives events only for that incarnation. */
int cuvs_ipc_page_fold_ready_index(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    uint64_t index_nonce, uint64_t system_identifier, uint64_t boot_id, CuvsPageFoldEvent *event);
/* A resident READY proves support for the matching resident ACK before WAL publication. */
int cuvs_ipc_page_fold_resident_ready(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    uint64_t index_nonce, uint64_t system_identifier, uint64_t boot_id,
    uint64_t boot_started_us, CuvsPageFoldEvent *event);

/* A nonzero LSN sends COMMITTED. Zero sends DISCARD. Both replies are status-only. */
int cuvs_ipc_page_fold_result(const char *socket_path, const CuvsPageFoldEvent *event,
    uint64_t transition_lsn);
int cuvs_ipc_page_fold_resident_result(const char *socket_path, const CuvsPageFoldEvent *event,
    uint64_t transition_lsn, uint32_t transition_xid);
int cuvs_ipc_page_history_prune(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    const CuvsPageOverlayRequest *request, uint32_t horizon, uint64_t boot_started_us);



/* Recovery uses v6 with a separate length-prefixed request. Only the PG
 * worker supplies authoritative heads, from the metapage and its fold log. */
#define CUVS_OP_PAGE_RECOVERY 69
#define CUVS_PAGE_RECOVERY_BATCH 128U

enum CuvsPageRecoveryOperation
{
    CUVS_PAGE_RECOVERY_CHECK = 1,
    CUVS_PAGE_RECOVERY_FIND,
    CUVS_PAGE_RECOVERY_INSTALL,
    CUVS_PAGE_RECOVERY_LIST,
    CUVS_PAGE_RECOVERY_PRUNE,
    CUVS_PAGE_RECOVERY_INSTALL_AUTHORIZED,
    CUVS_PAGE_RECOVERY_RETIRE_AUTHORIZED
};

typedef struct CuvsPageRecoveryHead
{
    uint64_t graph_nonce;
    uint64_t n_slots;
    uint64_t folded;
} CuvsPageRecoveryHead;

/* HNSW export boundary: graph IDs are [0, graph_rows). The consumer reads
 * slot rows [graph_rows, L) and pending positions [F, T) from PostgreSQL. */
typedef struct CuvsPageGraphBoundary
{
    uint64_t graph_rows;
} CuvsPageGraphBoundary;

typedef struct CuvsPageRecoveryRequest
{
    uint32_t length;
    uint32_t operation;
    uint64_t system_identifier;
    uint64_t index_nonce;
    uint64_t base_nonce;
    uint64_t boot_id;
    uint64_t build_xid;
    CuvsPageRecoveryHead target;
    CuvsPageRecoveryHead source;
    uint32_t count;
    uint32_t placeholder_rows;
} CuvsPageRecoveryRequest;

/* Authorized recovery requests carry this frame after the FD handoff.
 * The daemon waits on the same socket for PG's grant before retiring an
 * obsolete boot or registering a prepared graph. */
typedef struct CuvsPageRecoveryAuthority
{
    uint64_t wal_lsn;
    uint32_t tablespace_oid;
    uint32_t database_oid;
    uint32_t rel_number;
    uint32_t physical_dead_slots;
} CuvsPageRecoveryAuthority;

typedef struct CuvsPageRecoveryOffer
{
    uint64_t daemon_id;
    uint64_t challenge;
    uint32_t db_oid;
    uint32_t index_oid;
    uint64_t system_identifier;
    uint64_t boot_id;
    uint64_t index_nonce;
    uint64_t base_nonce;
    CuvsPageRecoveryHead target;
    CuvsPageRecoveryHead source;
    CuvsPageRecoveryAuthority authority;
} CuvsPageRecoveryOffer;

enum CuvsPageCheckpointAction
{
    CUVS_PAGE_CHECKPOINT_KEEP,
    CUVS_PAGE_CHECKPOINT_PRUNE_FOREIGN,
    CUVS_PAGE_CHECKPOINT_PRUNE_ANCESTOR
};

/* LIST identifies one exact directory version. The PG worker returns only
 * approved entries to PRUNE and includes its WAL classification. */
typedef struct CuvsPageCheckpointRef
{
    CuvsPageRecoveryHead head;
    uint64_t build_xid;
    uint64_t device;
    uint64_t inode;
    int64_t change_sec;
    uint32_t change_nsec;
    uint32_t manifest_crc;
    uint32_t action;
    uint32_t reserved;
} CuvsPageCheckpointRef;

/* Compaction rebuild of a page-format graph. The command frame carries dim,
 * metric and the graph_degree and intermediate_graph_degree to build at
 * (zero keeps the resident width). REBUILD sends this frame and then
 * (n_slots + 31) / 32 keep words, bit i set for each live slot i. An OK
 * reply carries CuvsPageRebuildReply. A zero graph_nonce means the graph
 * already has no dead slots and the requested width. Otherwise the daemon
 * holds the new graph unpublished until REBUILD_RESULT names it. */
#define CUVS_OP_PAGE_REBUILD        74
#define CUVS_OP_PAGE_REBUILD_RESULT 75

typedef struct CuvsPageRebuildRequest
{
    uint32_t length;
    uint32_t flags;
    uint64_t system_identifier;
    uint64_t boot_id;
    uint64_t index_nonce;
    uint64_t base_nonce;
    uint64_t graph_nonce;
    uint64_t n_slots;
    uint64_t folded;
    uint64_t live_slots;
    uint64_t build_xid;
} CuvsPageRebuildRequest;

typedef struct CuvsPageRebuildReply
{
    uint64_t graph_nonce;
    uint64_t n_slots;
    uint32_t width_before;
    uint32_t width_after;
} CuvsPageRebuildReply;

/* A nonzero LSN reports publication: the daemon retires the graphs of the
 * replaced parent base. Zero discards the unpublished graph. */
typedef struct CuvsPageRebuildResult
{
    uint32_t length;
    uint32_t reserved;
    uint64_t system_identifier;
    uint64_t index_nonce;
    uint64_t parent_base_nonce;
    uint64_t graph_nonce;
    uint64_t transition_lsn;
} CuvsPageRebuildResult;

/* The recovery launcher asks before it starts a sweep of one database.
 * QUERY: the reply's n_results is 1 when the database is due for a sweep, and
 * a uint64_t generation follows an OK reply. DONE: the worker checked every
 * CAGRA index it could see with that generation and found no recovery to do;
 * the daemon then postpones the database's next sweep for at most one quiet
 * interval, or until it observes a lost graph there. */
#define CUVS_OP_PAGE_SWEEP 80
/* After a page-format rebuild that built no graph commits: the daemon frees the graphs it holds for the index under any other
 * index nonce (memory only; the files and the empty-build marker stay). An older daemon answers it as an unknown op. */
#define CUVS_OP_RECLAIM_PAGE_GRAPHS 81
#define CUVS_OP_PAGE_MANUAL 82
#define CUVS_OP_PAGE_PIN_PUBLICATION 83
/* D-07(a): Train IVF-Flat centroids and list assignments on GPU for pgvector export. */
#define CUVS_OP_TRAIN_IVF_FLAT 84
/* Local legacy same-OID generation resolution. Existing frame layout. */
#define CUVS_OP_LEGACY_REINDEX 86
#define CUVS_LEGACY_REINDEX_PREPARE 1
#define CUVS_LEGACY_REINDEX_COMMIT  2
#define CUVS_LEGACY_REINDEX_ABORT   3
#define CUVS_LEGACY_REINDEX_QUERY   4
#define CUVS_LEGACY_REINDEX_CLEANUP 5
#define CUVS_LEGACY_REINDEX_EXCHANGE 6
#define CUVS_LEGACY_REINDEX_DISCARD 7
#define CUVS_LEGACY_EXCHANGE_SELECT 0
#define CUVS_LEGACY_EXCHANGE_CLEANUP 1
#define CUVS_LEGACY_EXCHANGE_RESTORE 2
int cuvs_ipc_legacy_export(const char *socket_path, uint32_t db, uint32_t index, uint32_t new_rfn,
                           uint32_t heap_rfn, uint64_t xid, uint64_t sysid, int *sources, size_t count, uint32_t *mode);
int cuvs_ipc_legacy_import(int sock, int manifest, int journal, int identity, int delta, int delta_proof);
int cuvs_ipc_legacy_reindex(const char *socket_path, uint32_t phase, uint32_t db,
                           uint32_t index, uint32_t new_rfn, uint32_t heap_rfn,
                           uint64_t xid, uint64_t sysid, char *intent, size_t intent_len);


typedef struct CuvsPageReclaimRequest
{
    uint64_t system_identifier;
    uint64_t index_nonce;   /* the committed index's nonce: its graphs are kept */
} CuvsPageReclaimRequest;

int cuvs_ipc_reclaim_page_graphs(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    const CuvsPageReclaimRequest *request);

enum CuvsPagePinPublication
{
    CUVS_PAGE_PIN_PREPARE = 1,
    CUVS_PAGE_PIN_COMMIT,
    CUVS_PAGE_PIN_ABORT
};
int cuvs_ipc_page_pin_publication(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    uint32_t phase, const CuvsPageReclaimRequest *request);

enum CuvsPageSweepOperation
{
    CUVS_PAGE_SWEEP_QUERY = 1,
    CUVS_PAGE_SWEEP_DONE
};

typedef struct CuvsPageSweepRequest
{
    uint32_t length;
    uint32_t operation;
    uint64_t system_identifier;
    uint64_t boot_id;
    uint64_t generation;
} CuvsPageSweepRequest;

#ifdef CUVS_CAGRA_FOLD_ENABLED
/* Seconds a rebuild request waits for the daemon (600). Tests may lower it. */
extern int cuvs_ipc_page_rebuild_timeout_sec;
int cuvs_ipc_page_rebuild(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    uint32_t dim, uint32_t metric, uint32_t degree, uint32_t intermediate,
    const CuvsPageRebuildRequest *request, const uint32_t *keep, CuvsPageRebuildReply *reply);
int cuvs_ipc_page_rebuild_result(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    const CuvsPageRebuildResult *result);
/* QUERY fills request->generation. Any reply other than OK, including an
 * older daemon's unknown op, leaves *work true. */
int cuvs_ipc_page_sweep(const char *socket_path, uint32_t db_oid,
    CuvsPageSweepRequest *request, bool *work);
#endif
#if defined(CUVS_PAGE_FORMAT) || defined(CUVS_CAGRA_FOLD_ENABLED)
int cuvs_ipc_page_recover(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    uint32_t dim, uint32_t metric, uint32_t degree, uint32_t intermediate,
    uint32_t algo, const char *root, const CuvsPageRecoveryRequest *request,
    const CuvsPageRecoveryHead *lineage, int rows_fd, CuvsPageRecoveryHead *found,
    bool *reconcile_due);
int cuvs_ipc_page_install_begin(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    uint32_t dim, uint32_t metric, uint32_t degree, uint32_t intermediate,
    uint32_t algo, const char *root, const CuvsPageRecoveryRequest *request, int rows_fd,
    const CuvsPageRecoveryAuthority *authority, CuvsPageRecoveryOffer *offer, int *connection);
int cuvs_ipc_page_install_confirm(int connection, const CuvsPageRecoveryOffer *offer);
int cuvs_ipc_page_reconcile(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    uint32_t dim, uint32_t metric, uint32_t degree, uint32_t intermediate,
    uint32_t algo, const char *root, const CuvsPageRecoveryRequest *request,
    CuvsPageCheckpointRef *entries, uint32_t *listed);
#endif

/* ----------------------------------------------------------------
 * Distance metrics (mirror pgvector operator names)
 * ---------------------------------------------------------------- */
#define CUVS_METRIC_L2      0
#define CUVS_METRIC_COSINE  1
#define CUVS_METRIC_IP      2

/* 3R: CAGRA graph-construction algorithm (cuVS 26.04 graph_build_params variant).
 * AUTO leaves cuVS's heuristic (ivf_pq for large datasets, nn_descent for small). */
#define CUVS_CAGRA_BUILD_AUTO        0
#define CUVS_CAGRA_BUILD_IVF_PQ      1
#define CUVS_CAGRA_BUILD_NN_DESCENT  2
/* Daemon-internal (ADR-091), never sent by the backend: an AUTO build whose
 * NN-descent footprint would not fit the GPU, resolved before admission to the
 * IVF-PQ parameters cuVS itself falls back to (ivf_pq_params(shape, metric)). */
#define CUVS_CAGRA_BUILD_AUTO_IVF_PQ 3

/* ----------------------------------------------------------------
 * Reply status codes
 * ---------------------------------------------------------------- */
#define CUVS_STATUS_OK           0
#define CUVS_STATUS_ERROR        1   /* daemon up but operation failed */
#define CUVS_STATUS_OOM_FALLBACK 2   /* VRAM exhausted → caller must use CPU */
#define CUVS_STATUS_NOT_FOUND    3   /* index OID not loaded */
#define CUVS_STATUS_UNAVAILABLE  4   /* daemon unreachable (connect failed) */
#define CUVS_STATUS_BUILD_FAILED   5   /* GPU index build failed */
#define CUVS_STATUS_PERSIST_FAILED 6   /* build OK, disk persist failed */
#define CUVS_STATUS_DIM_MISMATCH   7   /* query dim != index dim → user error */
#define CUVS_STATUS_METRIC_MISMATCH 8  /* index built with a different metric → REINDEX */
#define CUVS_STATUS_STALE          9   /* index stale (writes since build) → CPU fallback */
#define CUVS_STATUS_NO_VECTORS    10   /* Phase 3L: brute_force requested but .vectors sidecar missing → REINDEX */
#define CUVS_STATUS_CANCELED      11   /* 3S: backend aborted the wait (statement_timeout / query cancel) */
#define CUVS_STATUS_PROTO_MISMATCH 12  /* #77: daemon/extension wire-protocol skew (co-deploy both) */
#define CUVS_STATUS_HNSW_RESIDENT_BUDGET_EXCEEDED 13 /* AUTO/explicit IVF estimate only; not tiny/ACE/OOM */
#define CUVS_STATUS_NOT_CURRENT    14  /* the build is not the one for the index the request names (its
                                     * relfilenode, or for an export the table's); not the writes-since-build STALE */
#define CUVS_STATUS_GRAPH_DEGREE  15   /* the CAGRA graph is too wide for the search kernel this search runs → CPU search */
#define CUVS_STATUS_HNSW_UPPER_SKIPPED 16 /* EXPORT_HNSW_UPPER built no upper layers (the
                                           * graph degree is below 4, so M < 2); the backend
                                           * keeps its own level assignment */

#define CUVS_STATUS_INVALID_PAGE_ROOT 17 /* page-format index_dir rejected */

/* 14/15 are reserved by other changes. 17 is INVALID_PAGE_ROOT. */
#define CUVS_STATUS_PAGE_NEED          18
#define CUVS_STATUS_PAGE_OVERLAY_FULL  19
#define CUVS_STATUS_PAGE_OVERLAY_HOST_FULL 20 /* daemon host budget: use exact heap search */

#define CUVS_EXTRA_SEARCH_UNSUPPORTED 21
#define CUVS_EXTRA_SEARCH_GENERATION  22
#define CUVS_EXTRA_SEARCH_BUDGET      23
#define CUVS_EXTRA_SEARCH_DEADLINE    24
#define CUVS_EXTRA_SEARCH_ANN_FAILED  25 /* initial ANN ran and failed */
#define CUVS_STATUS_SEARCH_RETRY      26 /* index changed during CAGRA search */
#define CUVS_STATUS_BUILD_READY       27 /* intermediate reply; approval byte follows from client */
#define CUVS_STATUS_BUILD_ACCEPTED    28 /* approval-aware command accepted; payload may follow */
#define CUVS_BUILD_APPROVE_BYTE       1u

/* Page-format HNSW export: the registered graph of that head does not hold
 * every slot as a graph row with its own vector (recovery proxy or
 * placeholder rows), and the request did not set CUVS_PAGE_EXPORT_PREFIX_OK.
 * SEARCH_PAGE_RESIDENT also uses this status when its window cannot carry
 * that recovery state but the ordinary overlay may serve the graph. */
#define CUVS_STATUS_PAGE_GRAPH_PARTIAL 32
/* A GPU search (CAGRA or brute force, one index or one shard) failed for a reason
 * other than GPU memory, for example a CUDA kernel launch error; hdr.error says which
 * search and why. Until this status the daemon replied OOM_FALLBACK, which the backend
 * reports as "GPU VRAM exhausted". The backend's breaker treats it as OOM_FALLBACK. */
#define CUVS_STATUS_GPU_SEARCH_FAILED 33
#define CUVS_STATUS_HNSW_COLD_EXACT 34 /* opted-in SELECT should use its native exact plan */
#define CUVS_STATUS_LEGACY_REINDEX_DEFERRED 35 /* backend will choose rows on subsequent access */
#define CUVS_STATUS_PAGE_RECOVERY_BUSY 36 /* another page recovery or GPU build holds the GPU; retry */
/* EXPORT_PAGE_HNSW_FILE: the head has no build-time hnswlib file, or the
 * file no longer matches the identity, size and CRC-32 its build recorded. */
#define CUVS_STATUS_PAGE_HNSW_FILE_ABSENT 29
/* EXPORT_PAGE_HNSW_FILE: reading or copying that file failed (see the daemon log). */
#define CUVS_STATUS_PAGE_HNSW_FILE_IO 30
/* Page-format HNSW export with CUVS_PAGE_EXPORT_PREFIX_OK: recovery rebuilt
 * graph rows of that head with placeholder vectors for rows it found dead. */
#define CUVS_STATUS_PAGE_GRAPH_PLACEHOLDERS 31

/* ----------------------------------------------------------------
 * Command frame (sent over UDS, fixed size)
 * ---------------------------------------------------------------- */
/* cuvs.delta_search, as the GUC and CuvsCmdFrame.delta_search_mode carry it */
#define CUVS_DELTA_SEARCH_AUTO 0u
#define CUVS_DELTA_SEARCH_CPU  1u
#define CUVS_DELTA_SEARCH_GPU  2u

#define CUVS_SEARCH_HNSW_COLD_EXACT (UINT32_C(1) << 31) /* CAGRA SEARCH: n_probes flag */

typedef struct CuvsCmdFrame {
    /* #77: must stay the first two fields — the daemon reads and validates them
     * before reading the rest of the frame. Stamped by send_cmd(). */
    uint32_t proto_magic;   /* CUVS_PROTO_MAGIC */
    uint32_t proto_version; /* CUVS_PROTO_VERSION */
    uint32_t op;            /* CUVS_OP_* */
    uint32_t db_oid;        /* PostgreSQL database OID */
    uint32_t index_oid;     /* PostgreSQL index OID */
    uint32_t k;             /* top-k for SEARCH / SEARCH_BATCH */
    uint32_t metric;        /* CUVS_METRIC_* */
    uint32_t dim;           /* vector dimension */
    int64_t  n_vecs;        /* BUILD: corpus size; SEARCH_BATCH: Q query count; SEARCH: unused */
    char     shm_key[64];   /* shm_open name for payload data */
    uint32_t table_oid;     /* BUILD: heap OID; opted-in CAGRA SEARCH: heap for HNSW owner comparison */
    uint32_t relfilenode;   /* BUILD: heap relfilenode (heap compat identity, ADR-013) */
    uint32_t shard_count;   /* BUILD: Phase 3F; 0=auto (3G), 1=unsharded, >=2 = N shards */
    uint32_t shard_overfetch; /* SEARCH: Phase 3G; per-shard request k = k + this (recall slop) */
    uint32_t parallel_fanout; /* SEARCH: Phase 3G; 1 = dispatch shards concurrently, 0 = sequential */
    uint32_t use_cpu_hnsw;  /* SEARCH: Phase 3I-1; 1 = use CPU HNSW instead of GPU CAGRA */
    uint32_t search_mode;   /* SEARCH/SEARCH_BATCH: Phase 3L; 0=cagra (default), 1=brute_force */
    uint32_t bf_precision;  /* SEARCH/SEARCH_BATCH: Phase 3L; 0=float32, 1=float16 (BF only) */
    uint32_t bf_batch_wait_us; /* SEARCH: Phase 3L; daemon BF micro-batch window (0=off) */
    uint32_t n_partials;    /* BUILD: ADR-059; 0 = single corpus (shm_key/passed fd),
                             * >0 = N worker partials follow the index_dir frame as a
                             * CuvsPartialDesc list (daemon mmaps each → direct H2D). */
    uint32_t graph_degree;             /* BUILD, COMPACT: 3R; 0 = cuVS default (64);
                                        * COMPACT: 0 = keep the resident width */
    uint32_t intermediate_graph_degree;/* BUILD, COMPACT: 3R; 0 = cuVS default (128) */
    uint32_t build_algo;               /* BUILD: 3R; CUVS_CAGRA_BUILD_* (0=AUTO) */
    /* D-wedge filter (Option A Custom Scan / Option B Function API).
     * 0 = no filter; >0 = sorted uint64_t TID array in filter_shm_key shm.
     * use_prefilter=0: daemon post-filters BF results to only those TIDs (D-wedge).
     * use_prefilter=1: daemon converts TIDs to GPU BITSET and calls cuVS prefilter (3O). */
    uint32_t n_filter_tids;            /* SEARCH: filter set size; 0=no filter */
    char     filter_shm_key[64];       /* SEARCH: shm_open name for sorted uint64_t TIDs */
    uint32_t use_prefilter;            /* SEARCH: 3O: 1=GPU BITSET prefilter, 0=D-wedge */
    /* 3P: IVF-PQ params (appended at end to preserve ABI for existing ops) */
    uint32_t n_lists;   /* BUILD_IVFPQ: IVF cluster count (0 = auto -> 1024) */
    uint32_t pq_bits;   /* BUILD_IVFPQ: bits per PQ code (0 = auto -> 8) */
    uint32_t pq_dim;    /* BUILD_IVFPQ: PQ subspace count (0 = auto -> ceil(dim/2)) */
    uint32_t n_probes;  /* SEARCH_IVFPQ: clusters to probe; CAGRA SEARCH: CUVS_SEARCH_* flags */
    /* 3Q: EXTEND params */
    uint32_t max_chunk_size; /* EXTEND: 0 = auto (cagra::extend_params.max_chunk_size) */
    /* #160: CAGRA micro-batch window, the cagra-path twin of bf_batch_wait_us.
     * A separate field rather than a reinterpretation of bf_batch_wait_us: the
     * daemon can route one request onto the brute-force path regardless of what
     * the backend asked for (ADR-073 forces is_flat indexes there), so a single
     * overloaded field would silently apply the cagra tuning to a BF dispatch.
     * Two fields keep the two gates independently observable and tunable. */
    uint32_t cagra_batch_wait_us; /* SEARCH and first PAGE_RESIDENT: CAGRA micro-batch window */
    uint32_t itopk_size;    /* SEARCH/SEARCH_BATCH: CAGRA buffer floor; 0=legacy auto */
    uint32_t search_width;  /* SEARCH/SEARCH_BATCH: CAGRA width; 0=SDK default */
    uint32_t delta_search_mode; /* SEARCH: CUVS_DELTA_SEARCH_*; CPU = the daemon neither refreshes nor
                                 * merges its GPU delta cache, the backend merges .delta alone */
    /* 7: the index relfilenode the backend's catalog has now. BUILD*: the build is for it; SEARCH*, EXTEND, COMPACT: the
     * daemon answers only if its build was made for the same value (0 never matches). Stamped by send_cmd (and by
     * cuvs_ipc_search_extra, which writes its own frame) from cuvs_ipc_set_index_identity, for the one next frame of that index. */
    uint32_t index_relfilenode;
    /* 7: the heap relfilenode of the index's table now. BUILD*: the build is of that heap; requests: a build made
     * for another heap (the table rewritten by VACUUM FULL, CLUSTER, ALTER TABLE) does not answer, and a build loaded with a record of
     * an earlier version (heap relfilenode and table oid only) answers only a request for the same heap. Stamped with
     * index_relfilenode. */
    uint32_t heap_relfilenode;
    /* shm_key reused: EXTEND payload = [float32 vecs: n_vecs×dim][uint64_t tids: n_vecs]
     * COMPACT has no extra payload — daemon reads .tombstone directly. */
} CuvsCmdFrame;

/*
 * shm layout for BUILD (single corpus, n_partials == 0):
 *   [float32 vectors: n_vecs × dim]  (row-major)
 *   [uint64_t tids:   n_vecs]        (block << 16 | offset)
 *
 * shm layout for SEARCH:
 *   [float32 query:   dim]
 *
 * ADR-059 multi-partial BUILD (n_partials > 0): after the cmd frame and the
 * index_dir frame, the leader sends n_partials × CuvsPartialDesc. Each names a
 * worker's named-shm partial with the same [vectors][tids] layout above (sized
 * to that partial's n_vecs). Σ desc.n_vecs == cmd.n_vecs.
 */
typedef struct CuvsPartialDesc {
    char     shm_name[64];  /* named-shm segment (shm_open by the daemon) */
    int64_t  n_vecs;        /* vectors in this partial; 0 = skip */
} CuvsPartialDesc;

/* ----------------------------------------------------------------
 * Reply frame (sent over UDS, variable size)
 *
 * Fixed header is followed by n_results × CuvsResult entries.
 * ---------------------------------------------------------------- */
/* SEARCH success can mark a short legacy CAGRA dispatch in error[].
 * Older clients use status and ignore this field on a successful reply. */
#define CUVS_LEGACY_ANN_SHORT "cagra_short_fill"
typedef struct CuvsReplyHeader {
    uint32_t status;        /* CUVS_STATUS_* */
    uint32_t n_results;
    uint32_t latency_us;
    uint32_t delta_merged;  /* Search-specific flags. BUILD_PAGES success returns
                             * the built graph degree here; zero means unknown. */
    char     error[128];
    /* 5 (I3): admission rejection payload (grammar in cuvs_admission_contract.h,
     * "" when the reply is not an admission rejection) and up to three NOTICE/DETAIL
     * pairs for the requester (1024 B total; "" when none). Every reply carries both; the client clears
     * its copy at the start of each request (cuvs_ipc_last_err_out). */
    char     err_out[CUVS_ADMISSION_ERR_OUT_BYTES];
    char     notice_out[CUVS_NOTICE_OUT_BYTES];
} CuvsReplyHeader;

#if defined(__cplusplus)
static_assert(CUVS_PROTO_VERSION == CUVS_ADMISSION_IPC_VERSION,
              "the I3 wire version is the shared admission contract version");
static_assert(sizeof(CuvsPageFoldQuery) == 24 && sizeof(CuvsPageFoldEvent) == 88 &&
              sizeof(CuvsPageFoldResult) == 96, "page fold wire sizes");
static_assert(sizeof(CuvsPageResidentFoldQuery) == 40 &&
              sizeof(CuvsPageResidentFoldResult) == 104, "resident page fold wire sizes");
static_assert(sizeof(CuvsPageResidentWindow) == 16 && sizeof(CuvsPageResidentAdvance) == 16,
              "page resident search wire sizes");
static_assert(sizeof(CuvsPageSearchRequest) == 80 &&
              offsetof(CuvsPageSearchRequest, graph_nonce) == 32 &&
              offsetof(CuvsPageSearchRequest, n_slots) == 40 &&
              offsetof(CuvsPageSearchRequest, tail) == 56 &&
              offsetof(CuvsPageSearchRequest, dead_slots) == 64 &&
              offsetof(CuvsPageSearchRequest, reserved) == 76,
              "page search request wire layout");
static_assert(offsetof(CuvsCmdFrame, n_vecs) == 32,
              "page HNSW exports carry CUVS_PAGE_EXPORT_PREFIX_OK in n_vecs");
static_assert(sizeof(CuvsPageSweepRequest) == 32, "page sweep wire size");
static_assert(sizeof(CuvsPageReclaimRequest) == 16, "page reclaim wire size");
#else
_Static_assert(CUVS_PROTO_VERSION == CUVS_ADMISSION_IPC_VERSION,
               "the I3 wire version is the shared admission contract version");
_Static_assert(sizeof(CuvsPageFoldQuery) == 24 && sizeof(CuvsPageFoldEvent) == 88 &&
               sizeof(CuvsPageFoldResult) == 96, "page fold wire sizes");
_Static_assert(sizeof(CuvsPageResidentFoldQuery) == 40 &&
               sizeof(CuvsPageResidentFoldResult) == 104, "resident page fold wire sizes");
_Static_assert(sizeof(CuvsPageResidentWindow) == 16 && sizeof(CuvsPageResidentAdvance) == 16,
               "page resident search wire sizes");
/* Page search and page HNSW export requests share this frame. */
_Static_assert(sizeof(CuvsPageSearchRequest) == 80 &&
               offsetof(CuvsPageSearchRequest, graph_nonce) == 32 &&
               offsetof(CuvsPageSearchRequest, n_slots) == 40 &&
               offsetof(CuvsPageSearchRequest, tail) == 56 &&
               offsetof(CuvsPageSearchRequest, dead_slots) == 64 &&
               offsetof(CuvsPageSearchRequest, reserved) == 76,
               "page search request wire layout");
/* A daemon that predates CUVS_PAGE_EXPORT_PREFIX_OK ignores this field. */
_Static_assert(offsetof(CuvsCmdFrame, n_vecs) == 32,
               "page HNSW exports carry CUVS_PAGE_EXPORT_PREFIX_OK in n_vecs");
_Static_assert(sizeof(CuvsPageSweepRequest) == 32, "page sweep wire size");
_Static_assert(sizeof(CuvsPageReclaimRequest) == 16, "page reclaim wire size");
#endif

/* err_out / notice_out of the last reply header this thread received through
 * cuvs_ipc.c, NUL-terminated within the field size. Both are "" after a
 * request that got no reply header (connect or send failure). Valid until
 * the next IPC call on the same thread. */
const char *cuvs_ipc_last_err_out(void);
const char *cuvs_ipc_last_notice_out(void);
/* hdr.error of the last reply on this thread ("" if none). */
const char *cuvs_ipc_last_error(void);

/* The bytes an hnsw route decision used, for the status-13 DETAIL (v5 C5:
 * he hb ge gb rp rl). pool_used = RMM pool used_bytes at the decision (0
 * without a pool); logical_used = total_vram_used, the logical use the GPU
 * budget subtracted (0 when the preflight could not take the registry lock,
 * gpu_static = 1). All zero when the request failed before a decision. */
typedef struct CuvsHnswBudgetSnapshot {
    uint64_t host_estimate, host_budget;
    uint64_t gpu_estimate, gpu_budget;
    uint64_t pool_used, logical_used;
} CuvsHnswBudgetSnapshot;

/* Only BUILD_HNSW_FILE (payload v4) uses this receipt; global v3 stays unchanged.
 * budget is appended after the stored receipt (the receipt layout is not
 * touched); extension and daemon are deployed together (ADR-081). */
typedef struct CuvsHnswFileReply {
    CuvsReplyHeader header;
    CuvsHnswPolicy policy;
    CuvsHnswBudgetSnapshot budget;
    CuvsHnswAceReadback ace;    /* v5: ACE route only, else zero */
    CuvsHnswNnReadback nn;      /* v6: resident NN route only, else zero */
} CuvsHnswFileReply;

/* I3-C pre-spool forecast payloads (ops 40, 41 above). Version 2 appends
 * pool_used and logical_used to the reply (status-13 DETAIL rp, rl). */
#define CUVS_HNSW_PREFLIGHT_VERSION 2u
/* Sent after the command frame. n_estimate is ceil(pg_class.reltuples). */
typedef struct CuvsHnswPreflightRequest {
    uint32_t version;
    uint32_t hierarchy;
    uint32_t build_algo;
    uint32_t ef_construction;
    uint32_t dim;
    uint32_t graph_degree;
    uint32_t intermediate_degree;
    uint32_t after_scan;       /* 0: from reltuples; 1: after the heap scan, spooled count */
    uint64_t n_estimate;
    uint64_t host_budget;      /* backend cap, same value the build op sends */
} CuvsHnswPreflightRequest;

/* header.status is the forecast status: OK, 13 (resident budget exceeded,
 * overflow=error or explicit ivf_pq) or 5 (other route or disk failure);
 * header.error carries the resolver/disk text. gpu_static=1 means the GPU
 * registry lock was busy, so resident usage was not subtracted (GPU budget
 * static at preflight, ADR-087 decision 4; the build op reads it live). */
typedef struct CuvsHnswPreflightReply {
    CuvsReplyHeader header;
    uint32_t version;
    uint32_t auto_overflow;    /* CUVS_HNSW_OVERFLOW_* of this daemon */
    uint32_t route;            /* CUVS_HNSW_ROUTE_*; 0 when status != OK */
    uint32_t partitions;
    uint32_t overflowed;
    uint32_t disk_ok;
    uint32_t disk_regular;
    uint32_t gpu_static;
    uint64_t n_estimate;
    uint64_t host_estimate, gpu_estimate, host_budget, gpu_budget;
    uint64_t disk_need, disk_avail;
    char     index_dir[256];   /* where the daemon's private workdir is made */
    uint64_t pool_used, logical_used;  /* as CuvsHnswBudgetSnapshot (v2) */
} CuvsHnswPreflightReply;

int cuvs_ipc_hnsw_route_preflight(const char *socket_path,
    const CuvsHnswPreflightRequest *request, CuvsHnswPreflightReply *reply);

#define CUVS_CAGRA_PREFLIGHT_VERSION 1u
/* Static startup values only: limit = min(logical budget, pool quota) per
 * usable GPU (ensure_vram/pick_gpu_for_index use the same pair). max_limit
 * is the largest such limit; 0 means no configured limit on some GPU, so no
 * pre-spool AR0 can be proven. */
typedef struct CuvsCagraPreflightReply {
    uint32_t version;
    uint32_t n_devices;
    uint64_t max_limit;
} CuvsCagraPreflightReply;

int cuvs_ipc_cagra_ar0_preflight(const char *socket_path, CuvsCagraPreflightReply *out);

typedef struct CuvsResult {
    uint64_t tid;           /* heap TID encoded as block<<16|offset */
    float    distance;
} CuvsResult;

/* A single absolute monotonic deadline covers both optional-path requests. */
int64_t cuvs_ipc_extra_search_deadline_ms(void);
int cuvs_ipc_search_extra(const char *socket_path, uint32_t db_oid,
                          uint32_t index_oid, const float *query, int dim, int k,
                          uint64_t generation, uint32_t max_components,
                          uint64_t dir_dev, uint64_t dir_ino,
                          int64_t deadline_ms, CuvsResult *results, int *count,
                          CuvsExtraSearchReply *details, uint32_t *latency_us);

int cuvs_ipc_search_pages(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    const CuvsPageSearchRequest *request, const float *queries, int nq, int dim, int k,
    uint32_t metric, uint32_t itopk_size, uint32_t search_width, uint32_t use_cpu_hnsw,
    uint32_t search_mode, uint32_t bf_precision, uint32_t bf_batch_wait_us,
    const uint32_t *excluded, uint32_t words,
    CuvsResult *results, int *count, uint32_t *latency_us, uint32_t cold_exact_table_oid);

/* SEARCH_PAGES_FILTERED carries the filter strategy in use_prefilter, chosen by the
 * backend from cuvs.stream_bf_selectivity_threshold and cuvs.filter_auto_threshold
 * as for a legacy index. A daemon that predates the field ignores it and answers
 * with the brute-force filter. */
#define CUVS_PAGE_FILTER_BF     0U  /* brute force over the filter set (search_mode brute_force) */
#define CUVS_PAGE_FILTER_CAGRA  1U  /* CAGRA with the filter bitset, BF retry on a short fill (cagra_prefilter) */
#define CUVS_PAGE_FILTER_STREAM 2U  /* exact distances over the filter set (stream_bf) */

int cuvs_ipc_search_pages_filtered(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
    const CuvsPageSearchRequest *request, const float *queries, int nq, int dim, int k,
    uint32_t metric, uint32_t itopk_size, uint32_t search_width, uint32_t use_cpu_hnsw,
    uint32_t search_mode, uint32_t bf_precision, uint32_t bf_batch_wait_us, uint32_t strategy,
    const uint32_t *excluded, uint32_t words,
    CuvsResult *results, int *count, uint32_t *latency_us, uint32_t cold_exact_table_oid);

/* ----------------------------------------------------------------
 * STATS reply payload (CUVS_OP_STATUS).
 *
 * Reply is the standard CuvsReplyHeader (status=OK, n_results = number of
 * index entries) followed by n_results × CuvsIndexStats. The daemon owns
 * the per-index latency histogram and sends pre-computed percentiles, so
 * the bucket count is not part of the wire ABI.
 *
 * CuvsIndexStats is NOT covered by CUVS_PROTO_VERSION above (that guards
 * CuvsCmdFrame/CuvsReplyHeader only) -- it has its own convention, marked
 * inline at each addition as "wire ABI extension — co-deploy daemon+
 * extension": new fields are appended at the STRUCT TAIL ONLY, never
 * inserted mid-struct. A mid-struct insert shifts every field after it,
 * so an old extension reading a new daemon's reply (or vice versa) would
 * silently misread every trailing field as garbage rather than failing
 * loudly; a tail append at worst leaves an old reader ignorant of the new
 * field (harmless) or a new reader zero-filled for it (memset'd before
 * populating, see handle_stats). Still requires co-deployment for the new
 * field itself to be meaningful, but does not corrupt the fields around it.
 * ---------------------------------------------------------------- */
typedef struct CuvsIndexStats {
    uint32_t db_oid;
    uint32_t index_oid;
    uint32_t dim;
    uint32_t metric;            /* CUVS_METRIC_* */
    int64_t  n_vecs;
    uint64_t vram_bytes;
    uint32_t resident;          /* 1 if currently VRAM-resident (IndexEntry.valid) */
    uint32_t last_status;       /* CUVS_STATUS_* of the most recent search */
    uint64_t search_count;      /* successful (CUVS_STATUS_OK) searches */
    uint64_t error_count;       /* searches that ended non-OK and were attributable */
    uint64_t total_latency_us;  /* avg = total_latency_us / search_count */
    uint32_t last_requested_k;  /* top-k of the most recent OK search (reflects cuvs.k) */
    uint32_t last_returned_k;   /* rows the most recent OK search actually returned */
    uint32_t p50_us;
    uint32_t p95_us;
    uint32_t p99_us;
    int64_t  last_search_at;    /* epoch seconds; 0 if never searched */
    uint32_t stale;             /* 1 if writes happened since build (REINDEX needed) */
    int64_t  stale_since;       /* epoch seconds the index was first marked stale; 0 if fresh */
    char     last_error[128];
    /* Phase 3A-3 delta stats (wire ABI extension — co-deploy daemon+extension) */
    int64_t  delta_rows;         /* pending-delta rows in daemon GPU cache */
    uint32_t delta_generation;   /* base_tids_crc32 the delta cache was built on */
    uint64_t delta_vram_bytes;   /* VRAM held by the delta brute-force cache */
    uint64_t delta_merged_count; /* searches where daemon merged delta on GPU */
    uint32_t delta_search_mode;  /* per index, not per session; not CuvsCmdFrame's encoding:
                                  * 1=cpu (the last CAGRA search asked for cpu; BF/flat/HNSW searches
                                  * do not change it), else 2=gpu (delta cache resident), else 0=none */
    /* Phase 3D: warmup stats (wire ABI extension — co-deploy daemon+extension) */
    uint32_t warmup_state;       /* WarmupState enum value (0=hot..5=failed) */
    int64_t  last_warmup_at;     /* epoch seconds of last completed warmup; 0 if never */
    uint32_t warmup_duration_ms; /* wall-clock ms of last download+load cycle */
    uint32_t download_count;     /* GCS downloads for this index */
    uint64_t cache_miss_count;   /* searches that found this index not resident */
    /* Phase 3E: multi-GPU */
    uint32_t gpu_device_id;      /* CUDA device this index lives on; 0xFFFFFFFF if cold or sharded */
    /* Phase 3F: 0/1 = unsharded; >=2 = sharded logical index spanning N GPUs */
    uint32_t shard_count;
    /* Phase 3I-1/3L: 0=gpu_cagra, 1=cpu_hnsw, 2=cpu_fallback, 3=gpu_bf */
    uint32_t search_mode;
    /* 1 for a page-format CAGRA graph row, 0 for a legacy registry row. This
     * field fills the alignment hole before bf_batch_count, so the struct size
     * and every other offset are unchanged (asserted below). An older daemon
     * memsets each row, so its rows read 0; an older extension ignores it. */
    uint32_t page_format;
    /* Phase 3L-9: coalesced brute_force micro-batch dispatches for this index */
    uint64_t bf_batch_count;
    /* Phase 4C: streaming update and compaction counters */
    int64_t  n_extended;        /* vectors added via EXTEND since last build/compact */
    uint64_t compact_count;     /* cuvsCagraMerge compact ops since last build */
    int64_t  last_compact_at;   /* epoch seconds of last compact; 0 if never */
    /* #133/ADR-083: searches where the 3O CAGRA prefilter returned a
     * materially short fill (mean_returned<<k, a signal of anti-correlated
     * filter collapse) and were retried on the GPU exact BF prefilter
     * (`gpu_bf_prefilter`, mode 3 -- see cuvs_bf_search_filtered) instead of
     * the approximate CAGRA path. Appended at the struct TAIL, not inserted
     * mid-struct (wire ABI extension — co-deploy daemon+extension; see the
     * struct-level comment above on why tail-only matters here). */
    uint64_t prefilter_fallback_count;
    /* #160: coalesced CAGRA micro-batch dispatches for this index -- the
     * cagra-path twin of bf_batch_count above, advanced once per
     * cuvs_cagra_search_batch the batch worker issues (a dispatch may serve
     * many requests). Appended at the struct TAIL per the convention above. */
    uint64_t cagra_batch_count;
} CuvsIndexStats;

/* page_format occupies the 4 bytes that alignment left before bf_batch_count. */
#if defined(__cplusplus)
static_assert(offsetof(CuvsIndexStats, page_format) % 8 == 4 &&
              offsetof(CuvsIndexStats, bf_batch_count) ==
                  offsetof(CuvsIndexStats, page_format) + sizeof(uint32_t),
              "CuvsIndexStats.page_format must not move later fields");
#else
_Static_assert(offsetof(CuvsIndexStats, page_format) % 8 == 4 &&
               offsetof(CuvsIndexStats, bf_batch_count) ==
                   offsetof(CuvsIndexStats, page_format) + sizeof(uint32_t),
               "CuvsIndexStats.page_format must not move later fields");
#endif

/* ----------------------------------------------------------------
 * Client API (used by pg_cuvs.c)
 * ---------------------------------------------------------------- */

/*
 * cuvs_ipc_search — send a SEARCH command to the daemon.
 *
 * query_vec: caller's float32 query vector of length dim
 * tids_out:  caller-allocated array of n_results uint64_t TIDs
 * dist_out:  caller-allocated array of n_results float distances
 * n_out:     actual number of results returned
 *
 * Returns CUVS_STATUS_OK on success.
 * Returns CUVS_STATUS_OOM_FALLBACK if daemon has no VRAM → use CPU.
 * Returns CUVS_STATUS_UNAVAILABLE if the daemon could not be reached (the
 *   connect failed or the cuvs.daemon_uid check refused the socket; a connect
 *   that waits for the listen backlog is retried within the 30 s budget, #224).
 * Returns CUVS_STATUS_NOT_FOUND if index not loaded → use CPU.
 * Returns CUVS_STATUS_CANCELED if the wait callback (3S) aborted the connect
 *   or the reply wait.
 */

/* 3S: register a callback the search reply-wait polls (~250ms) to detect a
 * pending query cancel / statement_timeout. Return nonzero to abort the wait
 * (cuvs_ipc_search then returns CUVS_STATUS_CANCELED after cleanup). Every
 * connect() is asked about after each failed attempt as well (#224; a wait for
 * the listen backlog runs in 250 ms slices, so a pending cancel is seen within
 * one slice); a nonzero answer ends that connect as a failure, which
 * cuvs_ipc_search reports as CUVS_STATUS_CANCELED and the other calls as their
 * usual connect-failure status. The callback must NOT longjmp (no CHECK_FOR_INTERRUPTS) — it only inspects flags; the PG
 * caller raises the interrupt after cuvs_ipc_search returns. NULL = no cancel
 * checking (blocking wait, legacy behavior). */
void cuvs_ipc_set_wait_callback(int (*cb)(void));
/* Called after an approved BUILD's complete terminal reply has been read. */
void cuvs_ipc_set_build_terminal_callback(void (*cb)(void));

/* #119: register the expected owner uid of cuvs.socket_path. Backend refuses
 * to connect() if the socket is owned by a different uid (pre-bind squat —
 * SO_PEERCRED alone can't catch this, since it only verifies the peer after
 * a connection is already made to whoever holds the path). -1 (default) =
 * no check. Set from cuvs.daemon_uid via _PG_init. */
/* the index relfilenode the next request for index_oid carries (one frame). */
void cuvs_ipc_set_index_identity(uint32_t index_oid, uint32_t index_relfilenode, uint32_t heap_relfilenode);
void cuvs_ipc_set_daemon_uid(int uid);

/* Backend-local GUC assign hooks update these values. send_cmd stamps them on
 * every SEARCH/SEARCH_BATCH, including filtered search; no daemon-global state. */
void cuvs_ipc_set_cagra_search_params(uint32_t itopk_size, uint32_t search_width);

typedef struct CuvsServerSettings {
    uint32_t rmm_pool_mb;  /* applied initial reservation per GPU; 0=disabled */
} CuvsServerSettings;

int cuvs_ipc_server_settings(const char *socket_path, CuvsServerSettings *out);

typedef struct CuvsRmmPoolStats {
    uint32_t device_id;
    uint32_t reserved;
    uint64_t maximum_bytes;
    uint64_t reserved_bytes;
    uint64_t used_bytes;
    /* I3-B (append-only, ADR-086 decision 9): lock-free pool peak since the
     * last reset, and solo = 1 when at most one build was in flight on the
     * GPU at reporting time (a peak shared by concurrent builds is not one
     * build's peak). Filled by the daemon. */
    uint64_t peak_bytes;
    uint32_t solo;
    uint32_t pad_i3b;
} CuvsRmmPoolStats;

/* 2 (I3): + scratch_permille. Fields are append-only, I3-A first, then
 * I3-B, I3-C, I4, each PR appending its own after the previous PR's. */
#define CUVS_RMM_POOL_STATUS_VERSION 4u   /* 3: rejects_no_gpu gained AR8 (ADR-089); 4: scratch cap (ADR-091) */
/* I4 / ADR-088 per-GPU managed large_workspace counters (C8). */
typedef struct CuvsLwDeviceStatus {
    uint32_t device_id;
    uint32_t reserved;
    uint64_t lw_pending_bytes;         /* admitted managed builds' lw_ub sum */
    uint64_t managed_spill_builds;     /* builds with spill = 1 */
    uint64_t managed_spill_bytes_max;  /* largest lw_peak among them */
} CuvsLwDeviceStatus;

/* I3-E / C8: one in-flight CAGRA build that runs unlocked (handle_build and
 * handle_build_multi), registered in the critical section that reserves its
 * N and removed in the one that releases it. Sharded and IVF-PQ builds hold
 * g_index_mutex for the whole build and never appear. */
#define CUVS_MAX_ACTIVE_BUILDS 32
#define CUVS_I3E_N_REJECT_REASONS 9    /* AR0..AR8 */
typedef struct CuvsBuildStatusRow {
    int32_t  gpu;
    uint32_t db_oid;
    uint32_t index_oid;
    uint32_t dim;
    int64_t  n;
    int64_t  started_at_us;    /* wall clock (CLOCK_REALTIME) epoch microseconds */
    uint64_t final_bytes;
    uint64_t scratch_bytes;    /* reserved_n_bytes - final_bytes */
    uint64_t reserved_n_bytes; /* N reserved in pending_logical */
    uint64_t lw_ub_bytes;      /* the lw_ub this build added to lw_pending */
    uint32_t policy;           /* CuvsLwOverflow passed to the wrapper */
    uint32_t lw_ub_valid;      /* 1: lw_ub from this build's admission workspace */
    char     algo[16];
    char     path[16];         /* single / multi */
    char     phase[16];        /* building */
} CuvsBuildStatusRow;

typedef struct CuvsRmmPoolStatus {
    uint32_t version;
    uint32_t initial_mb;
    uint32_t maximum_percent;  /* applied percentage; 0 when disabled */
    uint32_t n_devices;
    CuvsRmmPoolStats devices[CUVS_MAX_GPUS];
    uint32_t scratch_permille; /* I3-A: --rmm-scratch-permille (C3 rho) */
    /* I3-C, append-only: CUVS_HNSW_OVERFLOW_* (--hnsw-auto-overflow). */
    uint32_t hnsw_auto_overflow;
    uint32_t hnsw_reserved;
    /* I4 (append-only, after I3-A..C additions on stack rebase): KB-4/5/6/24. */
    uint32_t cagra_build_overflow;     /* CuvsLwOverflow: 0 error, 1 managed */
    uint32_t managed_overcommit;       /* 1 = on */
    uint32_t lw_margin_permille;
    int32_t  oom_score_adj;            /* configured --oom-score-adj */
    int32_t  oom_score_adj_effective;  /* value after startup; -1 = not read */
    uint32_t lw_n_devices;
    char     oom_score_adj_result[96]; /* startup line text (C8 second channel) */
    CuvsLwDeviceStatus lw_devices[CUVS_MAX_GPUS];
    /* I3-E (append-only, after I4): C8 in-flight builds for
     * pg_cuvs_build_status and the admission rejections that had no GPU. */
    uint32_t n_builds;                 /* rows in builds[] */
    uint32_t pad_i3e;                  /* always 0 */
    uint64_t builds_unlisted;          /* builds not listed: table full */
    uint64_t rejects_no_gpu[CUVS_I3E_N_REJECT_REASONS]; /* AR0..AR8, gpu = -1 */
    CuvsBuildStatusRow builds[CUVS_MAX_ACTIVE_BUILDS];
    /* ADR-091 (append-only, v4): the measured large-build cap on the C3 term. */
    uint32_t scratch_cap_permille;     /* --rmm-scratch-cap-permille */
    uint32_t scratch_cap_mb;           /* --rmm-scratch-cap-mb */
} CuvsRmmPoolStatus;

int cuvs_ipc_rmm_pool_status(const char *socket_path, CuvsRmmPoolStatus *out);

/*
 * cuvs_ipc_search_filtered — D-wedge spike: filtered BF search.
 *
 * filter_tids: sorted uint64_t array of heap TIDs to include; NULL = no filter.
 * n_filter:    length of filter_tids (0 = no filter, ignored if filter_tids NULL).
 *
 * The daemon post-filters BF results to only the provided TID set.
 * UNSHARDED ONLY: the sharded fanout does not consume the whitelist, so a
 * filtered request against a sharded index is refused rather than answered
 * with unfiltered rows. (The per-shard post-filter this once promised was
 * never implemented.)
 * Returns same status codes as cuvs_ipc_search.
 */
int cuvs_ipc_search_filtered(
    const char   *socket_path,
    uint32_t      db_oid,
    uint32_t      index_oid,
    const float  *query_vec,
    int           dim,
    int           k,
    uint32_t      metric,
    uint32_t      search_mode,
    uint32_t      bf_precision,
    const uint64_t *filter_tids,   /* sorted; NULL = no filter */
    uint32_t      n_filter,
    uint64_t     *tids_out,
    float        *dist_out,
    int          *n_out,
    uint32_t     *latency_us_out,
    int          *delta_merged_out, /* OUT: 1 if daemon merged .delta; may be NULL */
    int           use_prefilter,    /* 3O: 1=GPU BITSET prefilter, 0=D-wedge post-filter */
    int           exact_chunk_cap
);

/*
 * cuvs_ipc_search_stream_bf — ADR-064: out-of-core filtered brute force.
 *
 * Like cuvs_ipc_search_filtered but the daemon does NOT require the whole
 * `.vectors` sidecar resident in VRAM: it converts filter TIDs to item_ids via
 * the 3O reverse map, gathers ONLY the filter-passing vectors from the sidecar
 * with pread, and runs chunked GPU brute force (chunk_cap vectors per GPU
 * dispatch) merging a running exact top-k. chunk_cap is a footprint knob only —
 * the result is identical for any chunk size. Exact (float32); no overfetch.
 *
 * Returns CUVS_STATUS_OK on success; CUVS_STATUS_NO_VECTORS if the sidecar or
 * reverse map is unavailable (caller should fall back); CUVS_STATUS_UNAVAILABLE
 * if the daemon is unreachable.
 */
int cuvs_ipc_search_stream_bf(
    const char     *socket_path,
    uint32_t        db_oid,
    uint32_t        index_oid,
    const float    *query_vec,
    int             dim,
    int             k,
    uint32_t        metric,
    const uint64_t *filter_tids,   /* daemon converts to item_ids and sorts */
    uint32_t        n_filter,
    int             chunk_cap,     /* max vectors per GPU chunk (cuvs.stream_bf_chunk_vectors) */
    uint64_t       *tids_out,
    float          *dist_out,
    int            *n_out,
    uint32_t       *latency_us_out
);

/*
 * cuvs_ipc_search_bf_transient — ADR-073 (B): one-shot GPU exact brute force over
 * a per-query corpus the backend supplies (no resident index). The corpus
 * [float32 vecs n×dim][uint64_t tids n] is staged into a memfd (SCM_RIGHTS) — or
 * a named shm fallback — and handed to the daemon, which runs cuvs_brute_force_search
 * once and returns top-k (tid, distance). The daemon admits VRAM non-evictingly:
 * it NEVER evicts a resident flat/cagra index for a transient corpus.
 *
 * Returns CUVS_STATUS_OK on success; CUVS_STATUS_OOM_FALLBACK if the corpus does
 * not fit the VRAM budget (err_out carries an actionable message); CUVS_STATUS_*
 * (DIM_MISMATCH, ERROR) otherwise; CUVS_STATUS_UNAVAILABLE if the daemon is down.
 * The caller treats any non-OK status as a hard error (B has no CPU fallback).
 */
int cuvs_ipc_search_bf_transient(
    const char     *socket_path,
    uint32_t        db_oid,
    const float    *corpus_vecs,   /* row-major n×dim float32 */
    const uint64_t *corpus_tids,   /* n encoded TIDs (block<<16|offset) */
    int64_t         n,
    const float    *query_vec,
    int             dim,
    int             k,
    uint32_t        metric,
    uint64_t       *tids_out,       /* caller-allocated [k] */
    float          *dist_out,       /* caller-allocated [k] */
    int            *n_out,
    uint32_t       *latency_us_out,
    char           *err_out,        /* daemon error message on failure (may be NULL) */
    size_t          err_len
);

int cuvs_ipc_search(
    const char   *socket_path,
    uint32_t      db_oid,
    uint32_t      index_oid,
    const float  *query_vec,
    int           dim,
    int           k,
    uint32_t      metric,
    uint32_t      shard_overfetch, /* Phase 3G: per-shard k+slop; ignored if unsharded */
    int           parallel_fanout, /* Phase 3G: 1=concurrent shard dispatch, 0=sequential */
    uint32_t      use_cpu_hnsw,    /* Phase 3I-1: 1=prefer CPU HNSW over GPU CAGRA */
    uint32_t      search_mode,     /* Phase 3L: 0=cagra (default), 1=brute_force */
    uint32_t      bf_precision,    /* Phase 3L: 0=float32, 1=float16 (BF only) */
    uint32_t      bf_batch_wait_us,/* Phase 3L: daemon BF micro-batch window μs (0=off) */
    uint32_t      cagra_batch_wait_us,/* #160: daemon CAGRA micro-batch window μs (0=off) */
    uint32_t      delta_search_mode, /* CUVS_DELTA_SEARCH_*: cpu keeps the daemon out of the delta merge */
    uint64_t     *tids_out,
    float        *dist_out,
    int          *n_out,
    uint32_t     *latency_us_out,  /* daemon-reported wall-clock; 0 if unknown */
    uint32_t      cold_exact_table_oid,
    int          *delta_merged_out /* OUT: 1 if daemon merged .delta (may be NULL) */
);

/*
 * cuvs_ipc_search_batch — Phase 3M batch search (Q queries, one round-trip).
 *
 * queries is [n_queries][dim] row-major. The daemon runs one batched GPU
 * dispatch and returns up to K = min(k, corpus) neighbors per query into
 * tids_out / dist_out (each must hold n_queries*k; only the first
 * n_queries*(*k_out) entries are written, row-major [q*(*k_out) + j]).
 * Returns CUVS_STATUS_OK on success, or the same status codes as cuvs_ipc_search.
 */
int cuvs_ipc_search_batch(
    const char   *socket_path,
    uint32_t      db_oid,
    uint32_t      index_oid,
    const float  *queries,         /* n_queries * dim, row-major */
    uint32_t      n_queries,
    int           dim,
    int           k,
    uint32_t      metric,
    uint32_t      shard_overfetch, /* Phase 3G: per-shard k+slop; ignored if unsharded */
    int           parallel_fanout, /* Phase 3G: 1=concurrent shard dispatch */
    uint32_t      search_mode,     /* Phase 3L: 0=cagra, 1=brute_force */
    uint32_t      bf_precision,    /* Phase 3L: 0=float32, 1=float16 (BF only) */
    uint64_t     *tids_out,        /* n_queries * k */
    float        *dist_out,        /* n_queries * k */
    uint32_t     *k_out,           /* OUT: per-query result stride K (<= k) */
    uint32_t     *latency_us_out   /* daemon wall-clock; 0 if unknown (may be NULL) */
);

/*
 * cuvs_ipc_build — send a BUILD command to the daemon (ADR-057).
 *
 * The corpus ([vectors][tids] contiguous) is handed off by tier:
 *   CORPUS_MEMFD — corpus->fd is passed to the daemon via SCM_RIGHTS (no name,
 *                  no orphan possible); heap_vecs/heap_tids ignored.
 *   CORPUS_SHM   — corpus->shm_name carries the segment; caller owns its
 *                  lifetime (this fn does not unlink it).
 *   CORPUS_HEAP  — heap_vecs/heap_tids are copied into a fresh named shm here
 *                  and unlinked here before returning (legacy path).
 *
 * Returns CUVS_STATUS_OK on success.
 */
struct CuvsBuildCorpus;   /* full definition in cuvs_build_corpus.h */
int cuvs_ipc_build(
    const char    *socket_path,
    uint32_t       db_oid,
    uint32_t       index_oid,
    const struct CuvsBuildCorpus *corpus, /* tier + fd + shm_name */
    const float   *heap_vecs,   /* CORPUS_HEAP only; NULL otherwise */
    const uint64_t *heap_tids,  /* CORPUS_HEAP only; NULL otherwise */
    int64_t        n_vecs,
    int            dim,
    uint32_t       metric,
    const char    *index_dir,   /* daemon saves index here */
    uint32_t       table_oid,   /* heap relation OID */
    uint32_t       relfilenode, /* heap relfilenode (heap compat identity) */
    uint32_t       shard_count, /* Phase 3F: 0/1 = unsharded, >=2 = N shards */
    uint32_t       use_cpu_hnsw,/* Phase 3I-1: 1 = serialize .hnsw sidecar */
    uint32_t       graph_degree,             /* 3R; 0 = cuVS default (64) */
    uint32_t       intermediate_graph_degree,/* 3R; 0 = cuVS default (128) */
    uint32_t       build_algo                /* 3R; CUVS_CAGRA_BUILD_* (0=AUTO) */
,
    const CuvsPageBuildRequest *page_build,
    uint64_t *graph_nonce_out, bool *page_pin_out, uint32_t *page_degree_out);

/*
 * cuvs_ipc_build_flat — ADR-073: send a BUILD_FLAT command to the daemon.
 *
 * Identical corpus handoff to cuvs_ipc_build (memfd/shm/heap tiers, [vectors][tids]
 * contiguous payload), but the daemon persists only .tids + .vectors (no .cagra
 * graph) and registers a brute-force-only IndexEntry. Flat is always unsharded and
 * has no graph/HNSW params, so this signature drops shard_count/use_cpu_hnsw and the
 * 3R graph-build tuning. Returns CUVS_STATUS_OK on success.
 */
int cuvs_ipc_build_flat(
    const char    *socket_path,
    uint32_t       db_oid,
    uint32_t       index_oid,
    const struct CuvsBuildCorpus *corpus, /* tier + fd + shm_name */
    const float   *heap_vecs,   /* CORPUS_HEAP only; NULL otherwise */
    const uint64_t *heap_tids,  /* CORPUS_HEAP only; NULL otherwise */
    int64_t        n_vecs,
    int            dim,
    uint32_t       metric,
    const char    *index_dir,   /* daemon saves .tids + .vectors here */
    uint32_t       table_oid,   /* heap relation OID */
    uint32_t       relfilenode  /* heap relfilenode (heap compat identity) */
);

/*
 * cuvs_ipc_build_multi — ADR-059: send a BUILD command referencing N worker
 * named-shm partials instead of one merged corpus. The daemon shm_open's each
 * partial and streams it straight to the GPU (cuvs_cagra_build_multi), removing
 * the leader's merge copy. The caller (parallel-build leader) owns the partials'
 * lifetime — it unlinks them after this returns.
 *
 * No SCM_RIGHTS fd is passed (pass_fd = -1); partials are named. Σ partials[i].
 * n_vecs must equal total. Empty partials (n_vecs == 0) may be included and are
 * skipped by the daemon. Returns CUVS_STATUS_OK on success.
 */
int cuvs_ipc_build_multi(
    const char    *socket_path,
    uint32_t       db_oid,
    uint32_t       index_oid,
    const CuvsPartialDesc *partials,
    uint32_t       n_partials,
    int64_t        total,       /* Σ partials[i].n_vecs */
    int            dim,
    uint32_t       metric,
    const char    *index_dir,
    uint32_t       table_oid,
    uint32_t       relfilenode,
    uint32_t       shard_count,
    uint32_t       use_cpu_hnsw,
    uint32_t       graph_degree,             /* 3R; 0 = cuVS default (64) */
    uint32_t       intermediate_graph_degree,/* 3R; 0 = cuVS default (128) */
    uint32_t       build_algo                /* 3R; CUVS_CAGRA_BUILD_* (0=AUTO) */
);

/*
 * cuvs_ipc_export_adjacency — Phase 3J: request CAGRA adjacency list + corpus
 * vectors from the daemon for a loaded index (CUVS_OP_EXPORT_ADJACENCY).
 *
 * Daemon copies the graph and vectors from VRAM to a shared memory segment,
 * and writes the shm_key into the reply header. The caller receives caller-
 * owned malloc'd buffers (free() each when done).
 *
 * Returns CUVS_STATUS_OK on success, CUVS_STATUS_NOT_FOUND if the index is
 * not loaded, or CUVS_STATUS_ERROR on other failures.
 *
 * shm layout (daemon-written):
 *   [uint32_t n_vecs]  [uint32_t graph_degree]  [uint32_t dim]  [uint32_t _pad]
 *   [uint32_t adj[n_vecs * graph_degree]]   row-major CAGRA adjacency
 *   [float    vecs[n_vecs * dim]]           corpus vectors (row-major float32)
 *   [uint64_t tids[n_vecs]]                 heap TIDs (block<<16|offset)
 */
/*
 * cuvs_ipc_export_hnsw_shm — Phase 3J: run from_cagra() on the loaded CAGRA
 * index and serialize the resulting multi-level HNSW to /dev/shm (no disk I/O).
 * #165: the sidecar is handed over as an SCM_RIGHTS fd with its /dev/shm name
 * already unlinked daemon-side — there is nothing for the caller to unlink, and
 * the caller could not have done so anyway (different uid, sticky /dev/shm).
 * Requests with k = CUVS_HNSW_EXPORT_PAIRED receive a second, sealed fd for
 * the matching CAGRA TIDs. The caller closes both returned descriptors.
 * shm_path_out
 * receives the daemon's former path for diagnostics only — it no longer exists,
 * and a "/proc/self/fd/N" substitute would not work either: reopening that
 * symlink re-checks inode permissions and fails EACCES cross-uid whenever the
 * daemon's umask leaves the segment 0600 (#166 review).
 * Returns CUVS_STATUS_OK on success, NOT_FOUND if index not loaded.
 */
#define CUVS_HNSW_EXPORT_PAIRED 1

/* A page-format source for the three HNSW exports below (NULL: legacy). The
 * caller keeps tids_fd open until the call returns and closes it. */
#define CUVS_PAGE_EXPORT_HNSW_FILE 1u  /* cuvs_ipc_export_hnsw_shm: send op 79 */
/* The caller inserts the slots past the exported graph rows from the heap:
 * send CUVS_PAGE_EXPORT_PREFIX_OK. Check the reply's row count against it. */
#define CUVS_PAGE_EXPORT_GRAPH_PREFIX 2u

typedef struct CuvsPageExportSource
{
    CuvsPageSearchRequest head;
    int      tids_fd;
    uint32_t dim;
    uint32_t metric;
    uint32_t flags;    /* CUVS_PAGE_EXPORT_* */
} CuvsPageExportSource;

int cuvs_ipc_export_hnsw_shm(
    const char *socket_path,
    uint32_t    db_oid,
    uint32_t    index_oid,
    char       *shm_path_out,  /* caller-allocated, at least 128 chars */
    size_t      shm_path_len,
    int        *fd_out,
    int        *tids_fd_out,
    const CuvsPageExportSource *page
);

/* The reason the last request segment (query, batch, filter, build rows) could not be allocated in /dev/shm, or "";
 * reading it clears it. */
const char *cuvs_ipc_take_shm_error(void);

int cuvs_ipc_export_adjacency(
    const char  *socket_path,
    uint32_t     db_oid,
    uint32_t     index_oid,
    uint32_t   **adj_out,        /* [n_vecs * graph_degree], caller-freed */
    float      **vecs_out,       /* [n_vecs * dim],          caller-freed */
    uint64_t   **tids_out,       /* [n_vecs],                caller-freed */
    size_t      *n_vecs_out,
    int         *graph_degree_out,
    int         *dim_out,
    uint32_t    *metric_out,     /* CUVS_METRIC_* of the source CAGRA index */
    const CuvsPageExportSource *page,
    char        *err_out,        /* the daemon's reason on failure (may be NULL) */
    size_t       err_len
);

/* CUVS_OP_EXPORT_HNSW_UPPER. On CUVS_STATUS_OK the caller owns and
 * closes *hnsw_fd_out and *tids_fd_out; on any other status both are -1. */
int cuvs_ipc_export_hnsw_upper(
    const char  *socket_path,
    uint32_t     db_oid,
    uint32_t     index_oid,
    int         *hnsw_fd_out,
    int         *tids_fd_out,
    size_t      *n_vecs_out,
    int         *degree_out,
    int         *dim_out,
    const CuvsPageExportSource *page
);

/*
 * cuvs_ipc_stats — fetch per-index search statistics (CUVS_OP_STATUS).
 *
 * index_oid == 0 requests every resident index in db_oid; otherwise just
 * that one. Fills up to `max` CuvsIndexStats into `out` and sets *n_out.
 *
 * Returns CUVS_STATUS_OK on success (including zero rows). Returns
 * CUVS_STATUS_UNAVAILABLE if the daemon is unreachable — callers (e.g. the
 * pg_stat_gpu_search view) should treat that as an empty result, never an
 * error, so monitoring keeps working while the daemon restarts.
 */
int cuvs_ipc_stats(
    const char     *socket_path,
    uint32_t        db_oid,
    uint32_t        index_oid,
    CuvsIndexStats *out,
    int             max,
    int            *n_out
);

/* ----------------------------------------------------------------
 * CACHE_STATS reply payload (CUVS_OP_CACHE_STATS): per-GPU VRAM cache
 * counters. Reply is CuvsReplyHeader (status=OK, n_results=N_GPUs) + N structs.
 * ---------------------------------------------------------------- */
typedef struct CuvsCacheStats {
    uint32_t gpu_device_id;     /* Phase 3E: which GPU this row describes */
    uint32_t resident_count;    /* indexes currently VRAM-resident on this GPU */
    uint64_t hits;              /* searches served from a resident index */
    uint64_t misses;            /* searches whose index was not resident */
    uint64_t evictions;         /* LRU evictions performed */
    uint64_t reloads;           /* indexes reloaded from disk after a miss */
    uint64_t persist_failures;  /* eviction aborted because save_index failed */
    uint64_t vram_used_bytes;   /* sum of resident vram_bytes */
    uint64_t vram_budget_bytes; /* g_max_vram_bytes; 0 = unlimited */
    uint64_t bf_vram_bytes;     /* Phase 3L: VRAM held by resident brute-force indexes */
    uint32_t bf_precision;      /* Phase 3L: precision of resident BF indexes (0=f32, 1=f16) */
} CuvsCacheStats;

int cuvs_ipc_cache_stats(const char *socket_path, CuvsCacheStats *out,
                         int max, int *n_out);

/* ----------------------------------------------------------------
 * SHARD_STATS reply payload (CUVS_OP_SHARD_STATS): one row per shard of every
 * resident sharded index in the requesting database (Phase 3F). Reply is
 * CuvsReplyHeader (status=OK, n_results=total shard rows) + N structs.
 * cmd.index_oid == 0 => all sharded indexes in db; otherwise just that one.
 * ---------------------------------------------------------------- */
typedef struct CuvsShardStats {
    uint32_t db_oid;
    uint32_t index_oid;
    uint32_t shard_id;
    uint32_t gpu_device_id;     /* CUDA device this shard is resident on */
    int64_t  n_vecs;            /* vectors in this shard */
    int64_t  tid_offset;        /* global TID start offset of the shard range */
    uint64_t vram_bytes;        /* estimated VRAM held by this shard */
    uint64_t search_count;      /* OK searches dispatched to this shard */
    uint64_t error_count;       /* failed shard searches */
    uint32_t resident;          /* 1 if the shard handle is loaded */
    uint32_t last_status;       /* CUVS_STATUS_* of this shard's last search */
} CuvsShardStats;

int cuvs_ipc_shard_stats(const char *socket_path, uint32_t db_oid,
                         uint32_t index_oid, CuvsShardStats *out,
                         int max, int *n_out);

/*
 * cuvs_ipc_mark_stale — flag an index stale after a heap write (CUVS_OP_MARK_STALE).
 * Best-effort: returns CUVS_STATUS_UNAVAILABLE if the daemon is down (the write
 * itself must not fail because the GPU sidecar is unreachable).
 */
int cuvs_ipc_mark_stale(
    const char *socket_path,
    uint32_t    db_oid,
    uint32_t    index_oid
);

/*
 * cuvs_ipc_drop — tell the daemon a DROP INDEX committed (CUVS_OP_DROP_INDEX).
 * The daemon frees the index from VRAM and unlinks its on-disk artifacts.
 * Best-effort, like cuvs_ipc_mark_stale: returns CUVS_STATUS_UNAVAILABLE if the
 * daemon is down — the caller must NOT fail the (already committed) DROP.
 */
int cuvs_ipc_drop(
    const char *socket_path,
    uint32_t    db_oid,
    uint32_t    index_oid
);

/* Committed page-format DROP with the index directory resolved by the daemon. */
int cuvs_ipc_drop_pages(const char *socket_path, uint32_t db_oid, uint32_t index_oid,
                        const char *index_dir);

/* 3P: IVF-PQ build — heap-tier corpus (vecs+tids direct pointers). */
int cuvs_ipc_build_ivfpq(
    const char     *socket_path,
    uint32_t        db_oid,
    uint32_t        index_oid,
    const float    *vecs,
    const uint64_t *tids,
    int64_t         n_vecs,
    int             dim,
    uint32_t        metric,
    const char     *index_dir,
    uint32_t        table_oid,
    uint32_t        relfilenode,
    uint32_t        n_lists,
    uint32_t        pq_bits,
    uint32_t        pq_dim
);

/* D-07(a): Train IVF-Flat clusters on the daemon and return centroids + labels.
 * centers_out: [n_lists * dim] float32; labels_out: [n_vecs] uint32_t. */
int cuvs_ipc_train_ivfflat(
    const char *socket_path,
    const float *vecs,
    int64_t      n_vecs,
    int          dim,
    uint32_t     metric,
    uint32_t     n_lists,
    int          binary_mode,
    float       *centers_out,
    uint32_t    *labels_out
);

/* 3P: IVF-PQ search (search_mode carries CUVS_IVFPQ_RERANK_*;
 * reply delta_merged carries CUVS_IVFPQ_REPLY_*). */
#define CUVS_IVFPQ_RERANK_ON  0u
#define CUVS_IVFPQ_RERANK_OFF 1u
#define CUVS_IVFPQ_REPLY_RERANKED       1u
#define CUVS_IVFPQ_REPLY_WIDE_ERR       2u
#define CUVS_IVFPQ_REPLY_HEAP_RERANK    4u
#define CUVS_IVFPQ_REPLY_CORRUPT_FB     8u
#define CUVS_IVFPQ_REPLY_CONCURRENT_GEN 16u

int cuvs_ipc_search_ivfpq(
    const char   *socket_path,
    uint32_t      db_oid,
    uint32_t      index_oid,
    const float  *query_vec,
    int           dim,
    int           k,
    uint32_t      metric,
    uint32_t      n_probes,
    uint32_t      rerank_mode,
    uint64_t     *tids_out,
    float        *dist_out,
    int          *n_out,
    uint32_t     *latency_us_out,
    uint32_t     *flags_out
);

/* 3Q: EXTEND — write n_new vectors (+ their TIDs) to shm and ask the daemon
 * to call cagra::extend in-place on the loaded CAGRA index.
 * max_chunk_size: 0 = auto. index_dir: where the daemon finds the index on disk.
 * Returns CUVS_STATUS_OK on success, CUVS_STATUS_NOT_FOUND if the index is not
 * loaded, CUVS_STATUS_UNAVAILABLE if the daemon is unreachable. */
int cuvs_ipc_extend(
    const char     *socket_path,
    uint32_t        db_oid,
    uint32_t        index_oid,
    const float    *new_vecs,     /* host float32 [n_new × dim] */
    const uint64_t *new_tids,     /* host uint64_t [n_new] */
    int64_t         n_new,
    int             dim,
    uint32_t        max_chunk_size,
    const char     *index_dir
);

/* 3Q: COMPACT — ask the daemon to compact a loaded CAGRA index by removing
 * tombstoned vectors via cagra::merge. No payload: the daemon reads the
 * .tombstone sidecar directly from index_dir. Returns CUVS_STATUS_OK on
 * success or if there is nothing to compact (no .tombstone file).
 * #261: graph_degree / intermediate_graph_degree are the index's reloptions,
 * sent in the frame's BUILD fields; the merge rebuilds with them. */
int cuvs_ipc_compact(
    const char *socket_path,
    uint32_t    db_oid,
    uint32_t    index_oid,
    const char *index_dir,
    uint32_t    graph_degree,              /* 0 = keep the resident width */
    uint32_t    intermediate_graph_degree, /* 0 = 128 */
    uint32_t   *width_before,              /* out, nullable: graph width before, 0 = none */
    uint32_t   *width_after                /* out, nullable: graph width after, 0 = none */
);

int cuvs_ipc_set_vram_budget(
    const char *socket_path,
    int64_t     budget_bytes    /* bytes; 0 = unlimited */
);

int cuvs_ipc_eat_vram(
    const char *socket_path,
    int64_t     leave_bytes,    /* bytes to leave free; 0 = eat everything */
    int         device_id
);

int cuvs_ipc_free_vram(
    const char *socket_path,
    int         device_id
);

/* test: enable (enable=1) or clear (enable=0) the inject_extend_oom flag in the daemon.
 * When set, the next cuvs_cagra_extend call throws bad_alloc → exercises _pr.poison() path. */
int cuvs_ipc_inject_extend_oom(
    const char *socket_path,
    int         enable          /* 1 = inject OOM on next extend, 0 = clear */
);

/* test (ADR-070 Bug #3): arm synthetic OOM for the next n_fail cuvs_cagra_build
 * calls in the daemon (0 = disarm), to exercise the build evict-and-retry path. */
int cuvs_ipc_inject_build_oom(
    const char *socket_path,
    int         n_fail          /* number of subsequent builds to fail with OOM */
);

/* Circuit breaker state machine moved to cuvs_util.h (structural commit). */

/* ----------------------------------------------------------------
 * I3-B ops (30..39, append-only; coordination rule 2026-11-03). Same frame
 * and reply header as every op, so no protocol bump beyond I3-A's 5.
 *
 * Manual ops (UNLOAD/LOAD/PIN/UNPIN): cmd.db_oid, cmd.index_oid. Reply is a
 * header only; status OK or ERROR, and error[] carries the result text the
 * SQL function returns or raises (C7 strings).
 *
 * RECLAIM_SET: cmd.shm_key = parameter name (flag spelling without "--"),
 * cmd.filter_shm_key = value. Reply as for manual ops.
 *
 * Text ops (INDEX_STATUS, MEMORY_STATUS, RECLAIM_STATUS): header with
 * n_results = byte length of the text that follows (no NUL), at most
 * CUVS_IPC_TEXT_MAX. INDEX_STATUS/MEMORY_STATUS rows are '\n'-terminated,
 * '\t'-separated, columns in the order of the *_COLS strings below (the
 * backend checks the first line equals the column header). RECLAIM_STATUS
 * is one JSON object (no header line) whose keys the backend appends to
 * SHOW cuvs.rmm_pool_status.
 * ---------------------------------------------------------------- */
#define CUVS_OP_UNLOAD          30
#define CUVS_OP_LOAD            31
#define CUVS_OP_PIN             32
#define CUVS_OP_UNPIN           33
#define CUVS_OP_INDEX_STATUS    34
#define CUVS_OP_MEMORY_STATUS   35
#define CUVS_OP_RECLAIM_SET     36
#define CUVS_OP_RECLAIM_STATUS  37

/* a loaded CAGRA index as an hnswlib file with upper layers. The daemon
 * copies the graph, vectors and TIDs under the registry lock exactly as
 * CUVS_OP_EXPORT_ADJACENCY does, releases it, and builds the upper layers on
 * the host over those copies (cuvs_hnsw_upper.c; one such build at a time,
 * stopped when the client goes); level 0 is the CAGRA graph cut to
 * min(graph_degree, 64) rounded down to even, without self links or duplicates.
 * The client waits for the reply without a receive timeout, asking its wait
 * callback, and closes the socket on a cancel. Reply: the header with
 * n_results = rows, latency_us = level-0 degree, delta_merged = dim and the
 * hnswlib file as an SCM_RIGHTS memfd, then one byte with a second memfd
 * holding a CuvsTidsHeader (its metric is the source metric) and the TIDs in
 * hnswlib label order. CUVS_STATUS_HNSW_UPPER_SKIPPED carries no fd. */
#define CUVS_OP_EXPORT_HNSW_UPPER 38

#define CUVS_IPC_TEXT_MAX (8u * 1024u * 1024u)

#define CUVS_INDEX_STATUS_COLS \
    "db_oid\tindex_oid\tstate\tkind\tgpu\tvram_bytes\tlast_use\tloaded_at\t" \
    "hits\tpinned\tin_use\tprotect_until\teligible\treclaim_exempt\t" \
    "file_current\textend_count\twarmup_state\tevict_count\tlast_evict_at\t" \
    "last_evict_reason\tlast_build_self_replace\tlast_build_unloaded"
#define CUVS_INDEX_STATUS_NCOLS 22

#define CUVS_MEMORY_STATUS_COLS \
    "gpu\tbudget_eff\tresident_bytes\tpending_bytes\tpinned_bytes\t" \
    "n_resident\tn_pinned\treclaim_mode\treclaim_f_bytes\treclaim_f_src\t" \
    "last_reclaim_at\tlast_reclaim_trigger\treclaim_runs\treclaim_skip_sidecar\t" \
    "persist_failures\tevict_admit_build\tevict_reload\tevict_soft_evict\t" \
    "evict_reclaim\tevict_manual_unload\tevict_slot\tevictions\tdrops\t" \
    "history_dropped\tpeak_bytes"
#define CUVS_MEMORY_STATUS_NCOLS 25

/* I3-E (append-only, after the I3-B columns): C8 fields no earlier tip
 * carried. The daemon's header line is *_COLS followed by *_COLS_I3E; the
 * I3-E SQL block redefines the two functions with the joined column list. */
#define CUVS_MEMORY_STATUS_COLS_I3E \
    "\tbudget_bytes\tquota_bytes\tpool_used\tpool_reserved\tpending_rmm\t" \
    "lw_pending\tbuilds_active\trejects_ar0\trejects_ar1\trejects_ar2\t" \
    "rejects_ar3\trejects_ar4\trejects_ar5\trejects_ar6\trejects_ar7\t" \
    "rejects_ar8\t" \
    "last_reject_reason\tlast_reject_at\tmanaged_spill_builds\t" \
    "managed_spill_bytes_max"
#define CUVS_MEMORY_STATUS_NCOLS_I3E 20
#define CUVS_INDEX_STATUS_COLS_I3E "\tdataset_attached"
#define CUVS_INDEX_STATUS_NCOLS_I3E 1
/* Append-only after I3-E: IVF-PQ exact rerank observability. */
#define CUVS_INDEX_STATUS_COLS_RERANK \
    "\texact_rerank_available\texact_rerank_count\texact_rerank_fallback_count\tlast_rerank_fallback_reason"
#define CUVS_INDEX_STATUS_NCOLS_RERANK 4

/* Manual op: returns CUVS_STATUS_*; msg receives the daemon's text. */
int cuvs_ipc_manual(const char *socket_path, uint32_t op, uint32_t db_oid,
                    uint32_t index_oid, char *msg, size_t msglen);
int cuvs_ipc_reclaim_set(const char *socket_path, const char *name,
                         const char *value, char *msg, size_t msglen);
/* Text op: on OK *text is malloc'd (NUL-terminated, caller frees). */
int cuvs_ipc_text(const char *socket_path, uint32_t op, char **text,
                  size_t *len);
int cuvs_ipc_page_manual(const char *socket_path, uint32_t op, uint32_t db_oid,
                         uint32_t index_oid, const CuvsPageSearchRequest *request,
                         char *msg, size_t msglen);
