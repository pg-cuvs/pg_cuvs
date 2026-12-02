/*
 * pg_cuvs_server.c — GPU sidecar daemon for pg_cuvs.
 *
 * Standalone C program (NOT a PostgreSQL extension). Compiled separately
 * from the .so and linked against libcuvs + CUDA.
 *
 * Responsibilities:
 *   - Listen on UDS socket for SEARCH and BUILD commands
 *   - Manage CAGRA indexes in VRAM (LRU eviction)
 *   - Serialize indexes to disk on SIGTERM; reload on startup
 *   - Serve >=2 concurrent PG backends (pthread-per-connection)
 *
 * Usage:
 *   pg_cuvs_server --socket /tmp/.s.pg_cuvs.12345 \
 *                  --index-dir /var/lib/postgresql/16/main/cuvs_indexes \
 *                  --max-vram-mb 20480
 */

/* The Makefile builds with -D_POSIX_C_SOURCE=200809L, which hides glibc's
 * __USE_MISC extensions (e.g. MAP_ANONYMOUS, used by the ADR-059 multi-shard
 * fallback) and, on this glibc, also `struct ucred`/SO_PEERCRED (#87 finding
 * 1) — __USE_MISC alone (_DEFAULT_SOURCE) wasn't enough to expose those in
 * CI; _GNU_SOURCE is the strict superset that reliably does. Re-enable them;
 * additive alongside _POSIX_C_SOURCE. Must precede any system header. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "cuvs_ipc.h"
#include "cuvs_page_overlay.h"
#ifdef CUVS_PAGE_OVERLAY_GPU
#include "cuvs_page_overlay_gpu.h"
#endif
#include "cuvs_util.h"
#include "cuvs_ivfpq_format.h"
#include "cuvs_hnsw_source.h"
#include "cuvs_cache_policy.h"
#include "cuvs_bf_verdict.h"     /* #238: remembered brute_force unavailable verdict */
#include "cuvs_peak_meter.h"
#include <stdarg.h>
#include "cuvs_wrapper.h"
#include "cuvs_cagra_fold.h"
#ifdef CUVS_CAGRA_FOLD_ENABLED
#include "cuvs_cagra_fold_capacity.h"
#include "cuvs_page_recovery.h"
#include <limits.h>
#endif
#include "cuvs_hnsw_build_common.h"
#include "cuvs_hnsw_upper.h"
#include "cuvs_objstore.h"
#include "cuvs_build_corpus.h"   /* ADR-057: cuvs_fd_recv (SCM_RIGHTS build payload) */
#include "cuvs_lw_policy.h"      /* I4 / ADR-088: large_workspace overflow policy */
#include <curl/curl.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Leveled logging (LOG_ERROR/WARN/INFO unconditional, LOG_DEBUG gated by
 * PG_CUVS_DEBUG) is provided by cuvs_util.h. Enable hot-path traces via
 * -DPG_CUVS_DEBUG=1 in the Makefile or env. */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <pthread.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/random.h>   /* getrandom(2): CSPRNG suffix for reply shm key names, #87 */
#include <fcntl.h>
#include <math.h>
#include <time.h>
#include <stdint.h>
#include <poll.h>
#include <sys/statvfs.h>
#include <sys/file.h>
#include <sys/sendfile.h>

/* CSPRNG fill for reply-shm key suffixes (#87). getrandom(2) is Linux-only;
 * fall back to arc4random_buf() on macOS/BSD (never fails) so this file still
 * builds wherever `make` runs locally. Returns 0 on success, -1 if the CSPRNG
 * source itself failed (Linux only). #87 finding 2: callers must fail closed
 * on -1 (refuse to create the reply segment), not degrade to an all-zero,
 * predictable suffix. */
static int
shm_key_random(unsigned char *buf, size_t len)
{
#ifdef __linux__
    if (getrandom(buf, len, 0) != (ssize_t) len)
        return -1;
#else
    arc4random_buf(buf, len);
#endif
    return 0;
}

/* #87 finding 1: SO_PEERCRED owner verification.
 *
 * The daemon and the PG backend run as different uids, so the shm handoff
 * has to be 0644 (world-readable) for the daemon to read backend-created
 * segments at all (see the 0600->0644 fix above). On a non-sticky /dev/shm
 * host that reopens the CSPRNG-name/O_EXCL vuln from a different angle: an
 * attacker can readdir() /dev/shm, discover the (unguessable but not
 * secret-once-listed) segment name, unlink it, and recreate one under their
 * own uid with the same name — the daemon would then read attacker-chosen
 * bytes back as if they were the real backend's query/corpus/filter data.
 *
 * SO_PEERCRED gives the kernel-verified uid of whoever connect()ed this UDS
 * socket. Every PG backend and background worker is a postmaster fork, so
 * they all share postgres's uid — a segment the real backend created has
 * st_uid == g_peer_uid; an attacker-recreated one does not (different uid),
 * so the read is refused. Linux-only (SO_PEERCRED + struct ucred); this file
 * is daemon-only and Linux-only in production, so other platforms just skip
 * the check rather than fail closed. */
static __thread uid_t g_peer_uid = (uid_t) -1;
static _Thread_local bool t_build_publish_approval;
static __thread int   g_peer_fd = -1;     /* the fd shm_check_peer_owner last checked, and its size */
static __thread off_t g_peer_size = -1;

static int
shm_check_peer_owner(int fd, uid_t expected_uid)
{
#ifdef __linux__
    struct stat st;
    if (fstat(fd, &st) != 0)
        return 0;
    g_peer_fd = fd; g_peer_size = st.st_size;   /* shm_map_read's length check reuses this fstat */
    return st.st_uid == expected_uid;
#else
    struct stat st;
    (void) expected_uid;
    if (fstat(fd, &st) != 0)
        return 0;
    g_peer_fd = fd; g_peer_size = st.st_size;   /* no uid check off Linux; shm_map_read still needs the size */
    return 1;
#endif
}

/* Map a segment the backend created and sized, for reading. A mapping longer than the file faults on the first read past
 * its end (SIGBUS), so the length the request names is checked against the file first; a short segment is MAP_FAILED,
 * which every caller already answers with an error. */
/* Whether n rows of dim floats and a TID each would overflow the byte count of a request segment (a request whose
 * product wraps around would map and read a shorter length than its rows). */
static int
rows_bytes_overflow(uint64_t n, uint64_t dim)
{
    uint64_t row = dim * sizeof(float) + sizeof(uint64_t);
    return dim > (uint64_t) INT32_MAX || n > (uint64_t) (SIZE_MAX / 2) / row;
}

static void *
shm_map_read(int fd, size_t bytes)
{
    off_t size;
    /* Only right after shm_check_peer_owner on this fd: its fstat gives the size, so the normal path makes no further
     * call. Used once; a call without that check fails closed instead of judging by another fd's size. */
    if (fd < 0 || fd != g_peer_fd || g_peer_size < 0)
    {
        LOG_ERROR("pg_cuvs_server: refusing to map a request segment whose owner was not checked (fd %d)\n", fd);
        errno = EINVAL;
        return MAP_FAILED;
    }
    size = g_peer_size;
    g_peer_fd = -1; g_peer_size = -1;
    if ((uint64_t) size < (uint64_t) bytes)
    {
        LOG_ERROR("pg_cuvs_server: refusing to map a request segment of %lld bytes as %zu\n", (long long) size, bytes);
        errno = EINVAL;
        return MAP_FAILED;
    }
    return mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);
}

/* A small request segment (a query, a filter, a batch's queries) read into memory of the daemon's own, so a segment shrunk
 * after its size was checked cannot end the daemon with SIGBUS while it is read (review R3 L4). Same owner check and
 * length check as shm_map_read; the result is unmapped with munmap(ptr, bytes) as a mapping is. */
static void *
shm_copy_read(int fd, size_t bytes)
{
    off_t  size;
    size_t off = 0;
    void  *p;
    if (fd < 0 || fd != g_peer_fd || g_peer_size < 0)
    {
        LOG_ERROR("pg_cuvs_server: refusing to read a request segment whose owner was not checked (fd %d)\n", fd);
        errno = EINVAL;
        return MAP_FAILED;
    }
    size = g_peer_size;
    g_peer_fd = -1; g_peer_size = -1;
    if ((uint64_t) size < (uint64_t) bytes)
    {
        LOG_ERROR("pg_cuvs_server: refusing to read a request segment of %lld bytes as %zu\n", (long long) size, bytes);
        errno = EINVAL;
        return MAP_FAILED;
    }
    p = mmap(NULL, bytes ? bytes : 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
        return MAP_FAILED;
    while (off < bytes)
    {
        ssize_t r = pread(fd, (char *) p + off, bytes - off, (off_t) off);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
        {
            LOG_ERROR("pg_cuvs_server: a request segment of %zu bytes held %zu when it was read\n", bytes, off);
            munmap(p, bytes ? bytes : 1);
            errno = EINVAL;
            return MAP_FAILED;
        }
        off += (size_t) r;
    }
    return p;
}

/* The same for an fd the backend passed over the socket (SCM_RIGHTS, a memfd corpus): no name, so no owner check; the
 * length is checked with an fstat of its own. */
static void *
shm_map_read_passed(int fd, size_t bytes)
{
    char msg[200];
    if (cuvs_shm_check_size(fd, bytes, msg, sizeof(msg)) != 0)
    {
        LOG_ERROR("pg_cuvs_server: refusing to map a passed corpus: %s\n", msg);
        errno = EINVAL;
        return MAP_FAILED;
    }
    return mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);
}

/* ----------------------------------------------------------------
 * Index registry
 *
 * The registry is a soft LRU working-set cap, NOT a hard wall: up to
 * g_max_indexes indexes stay resident; beyond that the LRU is evicted to disk
 * (durable) and reloaded on demand by the search-miss path. Sized once at
 * startup from --max-indexes (default 1024, was a hard 64) — allocated with
 * calloc and never realloc'd, so &g_indexes[i] addresses and the compacting-shift
 * removal stay valid for the daemon's life.
 * ---------------------------------------------------------------- */
#define CUVS_DEFAULT_MAX_INDEXES 1024

/* Phase 3D: per-index warmup lifecycle state. */
typedef enum WarmupState {
    WARMUP_HOT          = 0,
    WARMUP_COLD         = 1,
    WARMUP_QUEUED       = 2,
    WARMUP_DOWNLOADING  = 3,
    WARMUP_LOADING      = 4,
    WARMUP_FAILED       = 5,
} WarmupState;

/* Phase 3F: one shard of a sharded logical CAGRA index. A shard is a standalone
 * CAGRA artifact resident on one GPU, covering the contiguous global TID range
 * [tid_offset, tid_offset + n_vecs). Shard-local item_ids map to global TIDs via
 * IndexEntry.tids[tid_offset + item_id]. */
typedef struct ShardEntry {
    uint32_t        shard_id;
    CuvsCagraIndex  handle;        /* cuVS opaque index for this shard */
    int64_t         tid_offset;    /* global TID start offset */
    int64_t         n_vecs;        /* vectors in this shard */
    uint32_t        gpu_device_id; /* CUDA device this shard lives on */
    size_t          vram_bytes;    /* estimated VRAM held by this shard */
    uint64_t        search_count;  /* OK searches dispatched to this shard */
    uint64_t        error_count;   /* failed shard searches */
    uint32_t        last_status;   /* CUVS_STATUS_* of the last shard search */
    int             valid;         /* 1 once the shard is built/loaded */

    /* Phase 3L: resident GPU brute-force index over this shard's vector range
     * [tid_offset, tid_offset + n_vecs). Lazily built on the first BF search;
     * NULL until then. Freed with the shard. */
    CuvsBfIndex     bf_idx;
    size_t          bf_vram_bytes; /* estimated VRAM held by bf_idx */
} ShardEntry;

/* Stable across registry shifts. The entry and each syncing request own a
 * reference. mutex serializes count writes with retirement; append snapshots
 * synced_rows and sync_failed atomically without holding this mutex. */
typedef struct XlogPublish {
    pthread_mutex_t mutex;
    unsigned int    refs;
    int64_t         synced_rows;
    bool            sync_failed;
    bool            retired;
} XlogPublish;

typedef struct DeltaRows {
    unsigned refs;                 /* atomic: a search releases its tail without g_index_mutex */
    int64_t capacity;
    uint64_t *tids;
    float *vectors;
} DeltaRows;

typedef struct DeltaFileStamp {
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec mtime;
    struct timespec ctime;
} DeltaFileStamp;

/* Search stats (pg_stat_gpu_search) shared by a legacy IndexEntry and a
 * page-format graph lineage. record_search_stat / record_page_search_stat
 * update them under g_index_mutex. */
typedef struct SearchStats {
    uint64_t        search_count;     /* CUVS_STATUS_OK searches */
    uint64_t        error_count;      /* attributable non-OK searches */
    uint64_t        total_latency_us; /* sum of OK latencies (for avg) */
    uint32_t        lat_buckets[CUVS_LAT_BUCKETS];
    uint32_t        last_status;       /* CUVS_STATUS_* of most recent search */
    char            last_error[128];
} SearchStats;

typedef struct IndexEntry {
    uint32_t        db_oid;
    uint32_t        index_oid;
    uint32_t        index_rfn;    /* the index relfilenode this build was made for (build frame, or the .relfilenode record
                                   * at load); 0 = unknown. Searches, EXTEND and COMPACT are refused unless the request carries the same
                                   * value (entry_current). */
    uint32_t        heap_rfn;     /* the heap relfilenode of the table the build was made from (same sources) */
    uint8_t         identity_legacy;   /* the record at load was of an earlier version (heap relfilenode and table oid only) */
    uint32_t        dim;
    uint32_t        metric;
    int64_t         n_vecs;
    int             graph_degree;  /* CAGRA graph_degree for VRAM estimation; set at
                                    * build (cmd->graph_degree, 0 => default 64). Not
                                    * persisted: cold reload falls back to 64. */
    CuvsCagraIndex  handle;       /* cuVS opaque index (unsharded only; NULL if sharded) */
    uint64_t       *tids;         /* global TID array [n_vecs] (shared by all shards) */

    /* Phase 3F multi-GPU sharding. shard_count <= 1 => unsharded: use `handle`
     * and `gpu_device_id`. shard_count >= 2 => sharded: `handle` is NULL,
     * `shards`[shard_count] holds the per-GPU CAGRA artifacts, and
     * `gpu_device_id` is set to 0xFFFFFFFF (no single device) so LRU eviction
     * (which matches on exact device id) never partially evicts the index. */
    int             shard_count;  /* 0/1 = unsharded; >=2 = sharded */
    ShardEntry     *shards;       /* [shard_count] when sharded; NULL otherwise */
    int             inflight;     /* Phase 3G.4: in-flight lock-free sharded searches;
                                   * >0 blocks whole-unit eviction of this entry */
    size_t          vram_bytes;   /* estimated VRAM usage */
    time_t          last_search;  /* for LRU eviction; also stats last_search_at */
    int             valid;
    int             stale;        /* 1 if heap writes happened since build (REINDEX needed) */
    time_t          stale_since;  /* when first marked stale; 0 if fresh */

    /* ADR-073: this is a standalone `flat` index — GPU exact brute-force only,
     * NO CAGRA graph. handle == NULL and shard_count == 0 (breaks the old
     * "handle==NULL => sharded" assumption). Every search MUST take the
     * brute-force path (main_bf_idx over .vectors); the cagra `handle` is never
     * dereferenced. Set in handle_build_flat and load_index's flat branch; reset
     * to 0 by reset_entry_stats for every cagra/ivfpq/sharded (re)init. */
    int             is_flat;

    /* Phase 3B delta cache: resident GPU brute-force index over the pending
     * `.delta` vectors. Lazily (re)built in handle_search when the .delta file
     * appears/changes; freed on eviction. delta_idx==NULL means no GPU delta. */
    CuvsBfIndex     delta_idx;        /* resident brute-force index; NULL if none */
    DeltaRows      *delta_rows;       /* immutable published prefix; append beyond n_delta */
    int64_t         n_delta;          /* delta vectors in the cache */
    uint32_t        delta_generation; /* base .tids body_crc32 the cache was built on */
    DeltaFileStamp  delta_file;       /* last complete .delta observed, or size 0 */
    DeltaFileStamp  delta_tids_file;  /* .tids version paired with delta_file */
    size_t          delta_vram_bytes; /* estimated VRAM held by the delta cache */
    int64_t         delta_n_indexed; /* prefix of them in delta_idx; the tail is scanned on the CPU */
    uint64_t        delta_revision;  /* changes when the cache coverage changes */
    uint64_t        delta_residency; /* identity of the resident base across registry compaction */
    uint64_t        delta_tail_since; /* monotonic us: when the cache last changed, or a rebuild was last tried */
    uint64_t        delta_build_failed; /* monotonic us of the last failed delta index build; 0 after a success */
    uint64_t        delta_build_tried;  /* monotonic us of the last delta index build tried */

    /* Phase 3L: resident GPU brute-force index over the full base vector matrix
     * (the `.vectors` sidecar), used when a search request sets search_mode=BF.
     * Lazily (re)built in handle_search when `.vectors` appears/changes; freed
     * on eviction. main_bf_idx==NULL means no resident BF index. */
    CuvsBfIndex     main_bf_idx;        /* unsharded BF index; NULL if none */
    int64_t         main_bf_n;          /* vectors in the BF index */
    size_t          main_bf_vram_bytes; /* estimated VRAM held by main_bf_idx */
    int64_t         main_bf_mtime;      /* .vectors st_mtime when the BF was built */
    uint32_t        main_bf_generation; /* base .tids body_crc32 the BF was built on */
    bool            legacy_vectors_stale; /* default .vectors cannot serve this graph */
    uint32_t        bf_precision;       /* precision of the resident BF index(es):
                                         * 0=float32, 1=float16 (cuvs.bf_precision) */
    /* #238: remembered "brute_force unavailable" verdict for the unsharded BF
     * cache (cuvs_bf_verdict.h): what the last read of `.vectors` found, tied
     * to that file's identity. While the identity is unchanged,
     * refresh_main_bf_cache re-decides from it against the entry's current
     * shape and `.tids` crc without reading `.vectors` again (it used to
     * re-read and re-CRC the whole file under g_index_mutex on every failing
     * brute_force search). The sharded BF path does not use it. */
    CuvsBfVerdict   bf_verdict;

    /* 3O pre-filter: TID-sorted reverse map for query-time BITSET construction.
     * rev_tids[i] is sorted ascending; rev_item_ids[i] is the corresponding item_id.
     * Built once at load time (O(n log n)); NULL until built or on malloc failure. */
    uint64_t       *rev_tids;           /* sorted TID values [n_vecs] */
    int32_t        *rev_item_ids;       /* item_id for rev_tids[i] [n_vecs] */

    /* Search stats (pg_stat_gpu_search). Reset on (re)build/load — they
     * describe the currently resident index instance, not a persisted total. */
    SearchStats     stats;
    uint32_t        last_requested_k;  /* top-k of last OK search (reflects cuvs.k) */
    uint32_t        last_returned_k;   /* rows last OK search returned */
    uint64_t        delta_merged_count; /* searches where daemon merged delta on GPU */
    uint64_t        bf_batch_count;     /* Phase 3L-9: coalesced BF batch dispatches */
    uint64_t        cagra_batch_count;  /* #160: coalesced CAGRA batch dispatches */
    uint32_t        delta_cpu_last;     /* the last CAGRA search asked for cuvs.delta_search=cpu */
    uint64_t        prefilter_fallback_count; /* #133/ADR-083: 3O->gpu_bf_prefilter retries
                                                * after a short-fill (mean_returned<<k)
                                                * detection actually falls back (not merely
                                                * detects; see the handle_search comment) */
    WarmupState      warmup_state;     /* Phase 3D: WARMUP_HOT for resident indexes */
    /* Phase 3D: warmup observability — populated when an index is hydrated from
     * GCS by the warmup worker; stays 0 for locally-built indexes (never warmed). */
    time_t          last_warmup_at;
    uint32_t        warmup_duration_ms;
    uint64_t        download_count;
    uint64_t        cache_miss_count;
    uint32_t        gpu_device_id;    /* Phase 3E: which CUDA device this index lives on */

    /* Phase 3I-1: CPU HNSW fallback. Loaded lazily when use_cpu_hnsw=1. */
    CuvsHnswIndex   hnsw_idx;        /* NULL until first cpu_hnsw search request */
    uint32_t        last_search_mode; /* 0=gpu_cagra, 1=cpu_hnsw, 2=cpu_fallback, 3=gpu_bf, 4=cagra_prefilter, 5=ivfpq */

    /* 3P: IVF-PQ sidecar (mutually exclusive with CAGRA handle for same entry) */
    CuvsIvfPqIndex  ivfpq_handle;       /* NULL if not loaded */
    int64_t         ivfpq_n_vecs;       /* corpus size (mirrors n_vecs) */
    size_t          ivfpq_vram_bytes;   /* estimated VRAM for IVF-PQ PQ codes */
    /* 3Q: streaming update counters */
    int64_t         n_extended;         /* vectors added via EXTEND since last build/compact */
    /* 4C: compaction observability */
    uint64_t        compact_count;      /* cuvsCagraMerge compact ops since last build */
    time_t          last_compact_at;    /* epoch seconds of last compact; 0 if never */
    /* I3-B cache policy (v6 C1 EV-1/EV-2). `last_search` doubles as last_use:
     * 0 = never searched since registration (UC-1 3b). `inflight` is the
     * EV-1 (b) in-use count for every entry, not only sharded ones. */
    uint32_t        hits;               /* OK searches since registration */
    int             pinned;             /* daemon-lifetime pin; kept by REINDEX */
    time_t          loaded_at;          /* registration time (order key) */
    int             file_current;       /* I-FC: 1 iff graph/tids == .cagra/.tids */
    bool            compact_save_pending; /* failed compact must finish before accepting EXTEND */
    bool            compact_tombstones_unapplied; /* resident graph still has deleted slots */
    dev_t           compact_tombstone_dev;
    ino_t           compact_tombstone_ino;
    uint64_t        extra_search_generation; /* optional opcode, protected by g_index_mutex */
    int             extra_search_default_dir;
    dev_t           extra_search_dir_dev;
    ino_t           extra_search_dir_ino;
    /* Extend journal "<db>_<idx>.xlog" in g_index_dir. xlog_base_n == 0 means
     * this entry does not journal. The first append creates xlog from the
     * replayed count; search-only entries need no publishing state. */
    int64_t         xlog_base_n;
    uint32_t        xlog_base_crc;
    int64_t         xlog_rows;
    int64_t         xlog_replayed_synced;
    bool            xlog_broken;      /* replay or append failure, under g_index_mutex */
    XlogPublish    *xlog;
} IndexEntry;

static void
xlog_unref(XlogPublish *xlog)
{
    if (__atomic_sub_fetch(&xlog->refs, 1, __ATOMIC_ACQ_REL) == 0)
    {
        pthread_mutex_destroy(&xlog->mutex);
        free(xlog);
    }
}

/* Caller holds g_index_mutex. A publisher never takes g_index_mutex, so
 * retirement may wait for its current count write, but not for its data sync. */
static void
xlog_retire(IndexEntry *e)
{
    XlogPublish *xlog = e->xlog;

    if (!xlog)
        return;
    pthread_mutex_lock(&xlog->mutex);
    xlog->retired = true;
    pthread_mutex_unlock(&xlog->mutex);
    e->xlog = NULL;
    xlog_unref(xlog);
}

/* Zero just the stat counters of a (re)initialized entry. The slot may carry
 * stale stats from a previously evicted index, and a rebuild starts fresh. */
static void
reset_entry_stats(IndexEntry *e)
{
    memset(&e->stats, 0, sizeof(e->stats));
    e->last_requested_k    = 0;
    e->last_returned_k    = 0;
    e->delta_merged_count = 0;
    e->delta_residency    = 0;
    e->delta_build_failed = 0;
    e->delta_build_tried  = 0;
    e->delta_cpu_last     = 0;
    e->bf_batch_count     = 0;
    e->cagra_batch_count  = 0;
    e->prefilter_fallback_count = 0;
    e->last_warmup_at     = 0;   /* Phase 3D warmup observability */
    e->warmup_duration_ms = 0;
    e->download_count     = 0;
    e->cache_miss_count   = 0;
    /* ADR-073: default to non-flat. Every cagra/ivfpq/sharded (re)init funnels
     * through reset_entry_stats, so this clears a reused slot's stale is_flat;
     * the flat build/load paths set is_flat = 1 AFTER calling reset_entry_stats. */
    e->is_flat            = 0;
    /* Default graph_degree to 0 (=> estimate_vram_bytes treats as cuVS default
     * 64), clearing a reused slot's stale value. CAGRA build paths set the real
     * cmd->graph_degree AFTER this call; flat/ivfpq/reload leave it 0. */
    e->graph_degree       = 0;
    /* I3-B: a fresh instance has no use history (UC-1 3b: last_use 0 is
     * eligible; order key falls back to loaded_at). `pinned` is deliberately
     * NOT cleared: REINDEX of the same OID keeps the pin (C7 7.2-N3). New
     * slots clear it in registry_new_slot(). file_current starts 0; callers
     * set 1 only after a successful save or load (I-FC). */
    e->hits               = 0;
    e->last_search        = 0;
    e->loaded_at          = time(NULL);
    e->file_current       = 0;
    e->compact_save_pending = false;
    e->compact_tombstones_unapplied = false;
    e->legacy_vectors_stale = false;
    e->extra_search_generation = 0;
    e->extra_search_default_dir = 0;
    /* A fresh instance journals nothing until its load, build or save names the .tids on disk. */
    xlog_retire(e);
    e->xlog_base_n        = 0;
    e->xlog_base_crc      = 0;
    e->xlog_rows          = 0;
    e->xlog_replayed_synced = 0;
    e->xlog_broken        = false;
}

/* Count one completed search. Caller MUST hold g_index_mutex. */
static void
search_stats_record(SearchStats *st, uint32_t status, uint32_t latency_us,
                    const char *err)
{
    st->last_status = status;
    if (status == CUVS_STATUS_OK)
    {
        st->search_count++;
        st->total_latency_us += latency_us;
        st->lat_buckets[cuvs_lat_bucket_index(latency_us)]++;
    }
    else
    {
        st->error_count++;
        if (err)
        {
            strncpy(st->last_error, err, sizeof(st->last_error) - 1);
            st->last_error[sizeof(st->last_error) - 1] = '\0';
        }
    }
}

/* Record a completed search on an entry. Caller MUST hold g_index_mutex. */
static void
record_search_stat(IndexEntry *e, uint32_t status, uint32_t latency_us,
                   const char *err)
{
    e->last_search = time(NULL);
    if (status == CUVS_STATUS_OK)
        e->hits++;
    search_stats_record(&e->stats, status, latency_us, err);
}

static int         g_max_indexes = CUVS_DEFAULT_MAX_INDEXES;  /* registry capacity; --max-indexes */
static IndexEntry *g_indexes      = NULL;   /* calloc(g_max_indexes) at startup */
static int         g_n_indexes   = 0;
static pthread_mutex_t g_index_mutex = PTHREAD_MUTEX_INITIALIZER;

typedef struct PageCagraRetiredBoot
{
    struct PageCagraRetiredBoot *next;
    uint64_t boot_id;
} PageCagraRetiredBoot;

/* The hnswlib file a page-format base build serialized next to its
 * checkpoint (cuvs.cpu_hnsw_fallback), for mode hnswlib_file. The graph keeps
 * no descriptor: an export opens the path and requires the recorded file
 * identity and content. An empty path means the head has no such file. */
typedef struct PageHnswFile
{
    char path[512];
    uint64_t device;
    uint64_t inode;
    uint64_t bytes;
    uint32_t crc;
} PageHnswFile;

/* index.hnsw.crc: the size and CRC-32 of index.hnsw, written and synced
 * with the file before the BUILD reply so recovery can trust it. */
#define PAGE_HNSW_FILE_MAGIC   0x43534e48u /* 'HNSC' LE */
#define PAGE_HNSW_FILE_VERSION 1u
typedef struct PageHnswFileRecord
{
    uint32_t magic;
    uint32_t version;
    uint64_t bytes;
    uint32_t crc;
    uint32_t record_crc;  /* of the fields above */
} PageHnswFileRecord;
_Static_assert(sizeof(PageHnswFileRecord) == 24, "page hnswlib file record layout");

/* Page-format graphs never participate in the OID-only legacy registry. */
typedef struct PageCagraGraph
{
    struct PageCagraGraph *next;
    uint64_t system_identifier;
    uint32_t db_oid;
    uint32_t index_oid;
    uint64_t index_nonce;
    uint64_t graph_nonce;
    uint64_t build_xid;
    uint64_t n_slots;
    uint64_t base_nonce;
    uint64_t folded;
    uint32_t dim;
    uint32_t metric;
    int gpu;
    CuvsCagraIndex handle;
    CuvsHnswIndex cpu_hnsw;
    /* Only a base head (no folded rows) built with the CPU HNSW has one. */
    PageHnswFile hnsw_file;
    CuvsBfIndex bf[2];
    size_t bf_bytes[2];
    uint32_t bf_miss_reported;
    uint64_t bf_retry_after[2];
    size_t bytes;
    uint64_t registered_order;
    uint64_t last_use;
    time_t loaded_at;
    time_t last_search;
    uint32_t hits;
    /* pg_stat_gpu_search for the logical index. Searches served by a fold
     * candidate or an ancestor count on the registered graph of the lineage,
     * and a fold publication moves them to its child. */
    SearchStats stats;
    time_t last_search_at;
    uint32_t last_requested_k, last_returned_k, last_search_mode;
    CuvsPageOverlay overlay;
    PageCagraRetiredBoot *retired_boots;
    uint32_t fold_pins;
    bool fold_retired;
    bool search_invalidated;
    uint32_t ancestor_until_xid;
    uint64_t pg_boot_started_us;
    struct PageCagraGraph *fold_candidate;
    CuvsPageFoldEvent fold_event;
    uint64_t fold_lsn;
    uint64_t fold_offer_order;
    bool fold_seen_by_pg;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    CuvsPageGraphBoundary boundary;
    CuvsPageOverlayChunk *proxy_rows;
    uint64_t placeholder_boot;
    uint64_t producer_boot; /* physical graph provenance, independent of overlay rollover */
    bool recovery_placeholders;
    /* Recovery from an older checkpoint put every placeholder in proxy_rows:
     * the graph rows themselves carry their own vectors. */
    bool proxy_placeholders_only;
    bool recovery_retire_owner;
    uint32_t recovery_physical_dead;
    CuvsPageRecoveryHead saved_head;
    uint64_t saved_at_us;
    uint64_t save_retry_us;
    uint64_t reconcile_after_us;
    char storage_root[CUVS_PAGE_INDEX_DIR_SIZE];
    uint64_t fold_pending_since;
    uint64_t fold_urgent_upto; /* a manual fold asked for this covered prefix */
    uint64_t fold_retry_after;
    uint32_t fold_live_base_slot;
    uint64_t fold_protected_us;
#endif
} PageCagraGraph;

/* An initialized token belongs to one fold and must be released on all
 * exits. It keeps the exact source object, even after OID replacement. */
typedef struct PageGraphFoldRef
{
    PageCagraGraph *entry;
    uint64_t overlay_generation;
} PageGraphFoldRef;

static PageCagraGraph *g_page_graphs;
static PageCagraGraph *g_page_ancestors;
static int g_n_page_graphs;

/* Under g_index_mutex. A feature without producers leaves its counter at zero. */
static unsigned g_page_recovery_owners;
static unsigned g_page_bf_owners;
static unsigned g_shutdown_commands;
#ifdef CUVS_CAGRA_FOLD_ENABLED
/* How long a database stays quiet after a sweep found nothing to do: the
 * longest a committed index the daemon has no record of waits for a sweep,
 * and the interval of routine reconciliation sweeps. A lost graph of an
 * index a sweep could not see asks again after the same wait. A sweep that
 * sees an index but cannot recover it reports no DONE, so the launcher
 * sweeps that database again on its next pass. */
#define PAGE_SWEEP_QUIET_US (UINT64_C(60) * 1000000)

/* Recovery sweeps of one database, under g_index_mutex. A database is quiet
 * once a sweep checked every CAGRA index it could see and found nothing to
 * recover. Quiet only postpones the next sweep, for PAGE_SWEEP_QUIET_US: a
 * sweep cannot see an index whose build has not committed or that CREATE
 * INDEX CONCURRENTLY has not validated, and such an index may lack its graph
 * without any later event the daemon observes. A change that can leave a
 * PostgreSQL head without its resident graph advances the generation and
 * asks for a sweep at once, and a sweep that started before the change
 * cannot report the database quiet. An unknown database, a new PostgreSQL
 * life and a daemon restart start not quiet. */
typedef struct PageSweepState
{
    struct PageSweepState *next;
    uint64_t system_identifier;
    uint64_t boot_id;
    uint64_t generation;
    uint64_t quiet_until_us;
    uint64_t absent_at_us;   /* last scan miss that asked for a sweep */
    uint32_t db_oid;
    bool quiet;
} PageSweepState;

/* An index incarnation whose graph left the registry while PostgreSQL may
 * still need it. A sweep cannot see an index whose build has not committed,
 * so only a recovery check of that incarnation, or a DROP of the index,
 * clears the record. A REINDEX keeps the OID, so the nonce tells them apart. */
typedef struct PageSweepMissing
{
    struct PageSweepMissing *next;
    uint64_t system_identifier;
    uint64_t index_nonce;
    uint64_t quiet_until_us;
    uint32_t db_oid;
    uint32_t index_oid;
} PageSweepMissing;

static PageSweepState *g_page_sweeps;
static PageSweepMissing *g_page_sweep_missing;
static bool g_page_sweep_untracked; /* a record could not be allocated: never quiet */

static void
page_sweep_lost_locked(uint64_t system, uint32_t db, uint32_t index, uint64_t nonce)
{
    PageSweepMissing *missing;

    for (PageSweepState *state = g_page_sweeps; state; state = state->next)
        if (state->system_identifier == system && state->db_oid == db)
        {
            ++state->generation;
            state->quiet = false;
        }
    for (missing = g_page_sweep_missing; missing; missing = missing->next)
        if (missing->system_identifier == system && missing->db_oid == db &&
            missing->index_oid == index && missing->index_nonce == nonce)
            break;
    if (!missing && (missing = calloc(1, sizeof(*missing))) != NULL)
    {
        missing->system_identifier = system;
        missing->db_oid = db;
        missing->index_oid = index;
        missing->index_nonce = nonce;
        missing->next = g_page_sweep_missing;
        g_page_sweep_missing = missing;
    }
    if (missing)
        missing->quiet_until_us = 0;
    else
        g_page_sweep_untracked = true;
}

/* Zero system identifier and nonce match every cluster and incarnation
 * (DROP carries neither). */
static void
page_sweep_found_locked(uint64_t system, uint32_t db, uint32_t index, uint64_t nonce)
{
    PageSweepMissing **link = &g_page_sweep_missing;

    while (*link)
    {
        PageSweepMissing *missing = *link;

        if ((!system || missing->system_identifier == system) &&
            missing->db_oid == db && missing->index_oid == index &&
            (!nonce || missing->index_nonce == nonce))
        {
            *link = missing->next;
            free(missing);
        }
        else
            link = &missing->next;
    }
}

static uint64_t admission_mono_us(void);

/* PostgreSQL searched an incarnation the daemon holds no graph of. A sweep
 * may have settled the database while the index was not visible to it, such
 * as a build that committed after a daemon restart, so ask for one, at most
 * once per PAGE_SWEEP_QUIET_US for each database: scans keep missing until a
 * sweep recovers the graph, and some indexes (unlogged ones) never get one. */
static void
page_sweep_absent_locked(uint32_t db, uint32_t index, const CuvsPageSearchRequest *head)
{
    uint64_t now = admission_mono_us();

    for (const PageCagraGraph *entry = g_page_graphs; entry; entry = entry->next)
        if (entry->system_identifier == head->system_identifier && entry->db_oid == db &&
            entry->index_oid == index && entry->index_nonce == head->index_nonce)
            return;
    for (PageSweepState *state = g_page_sweeps; state; state = state->next)
        if (state->system_identifier == head->system_identifier && state->db_oid == db)
        {
            if (state->absent_at_us && now - state->absent_at_us < PAGE_SWEEP_QUIET_US)
                return;
            state->absent_at_us = now;
        }
    page_sweep_lost_locked(head->system_identifier, db, index, head->index_nonce);
}
#endif
#ifdef CUVS_CAGRA_FOLD_ENABLED
/* A gate protects one (db, index) namespace. File operations within it
 * always select an exact incarnation. A page DROP covers that namespace. */
typedef struct PageStorageScope
{
    struct PageStorageScope *next;
    uint32_t db_oid, index_oid;
    unsigned refs;
    uint64_t authority_epoch;
    uint64_t authority_sysid, authority_index_nonce, authority_base_nonce, authority_boot_id;
    CuvsPageRecoveryHead authority_target;
    pthread_mutex_t gate;
} PageStorageScope;

static pthread_mutex_t g_page_storage_scopes_mutex = PTHREAD_MUTEX_INITIALIZER;
static PageStorageScope *g_page_storage_scopes;

static PageStorageScope *
page_storage_get(uint32_t db, uint32_t index)
{
    PageStorageScope *scope;

    pthread_mutex_lock(&g_page_storage_scopes_mutex);
    for (scope = g_page_storage_scopes; scope; scope = scope->next)
        if (scope->db_oid == db && scope->index_oid == index)
            break;
    if (!scope)
    {
        scope = calloc(1, sizeof(*scope));
        if (scope && pthread_mutex_init(&scope->gate, NULL) != 0)
        {
            free(scope);
            scope = NULL;
        }
        if (scope)
        {
            scope->db_oid = db;
            scope->index_oid = index;
            scope->next = g_page_storage_scopes;
            g_page_storage_scopes = scope;
        }
    }
    if (scope)
        ++scope->refs;
    pthread_mutex_unlock(&g_page_storage_scopes_mutex);
    return scope;
}

static void
page_storage_put(PageStorageScope *scope)
{
    if (!scope)
        return;
    pthread_mutex_lock(&g_page_storage_scopes_mutex);
    if (--scope->refs == 0)
    {
        PageStorageScope **link = &g_page_storage_scopes;

        while (*link != scope)
            link = &(*link)->next;
        *link = scope->next;
        pthread_mutex_destroy(&scope->gate);
        free(scope);
    }
    pthread_mutex_unlock(&g_page_storage_scopes_mutex);
}

/* The caller holds L0. Legacy DROP revokes a same-OID job without
 * waiting on its gate. No unrelated namespace takes that gate. */
static void
page_storage_invalidate(uint32_t db, uint32_t index)
{
    pthread_mutex_lock(&g_page_storage_scopes_mutex);
    for (PageStorageScope *scope = g_page_storage_scopes; scope; scope = scope->next)
        if (scope->db_oid == db && scope->index_oid == index)
        {
            ++scope->authority_epoch;
            break;
        }
    pthread_mutex_unlock(&g_page_storage_scopes_mutex);
}

static bool g_page_recovery_active[CUVS_MAX_GPUS];
#endif
static uint64_t g_page_access;
static uint64_t g_page_fold_offer_order;
static uint64_t g_page_daemon_id;
static pthread_once_t g_page_daemon_once = PTHREAD_ONCE_INIT;
static size_t g_page_graph_bytes[CUVS_MAX_GPUS];
static CuvsPageOverlayBudget g_page_overlay_budget;
#ifdef CUVS_PAGE_OVERLAY_GPU
static uint32_t g_page_gpu_min_rows;
static uint32_t g_page_gpu_cache_mib = 1024;
static bool g_page_gpu_trace;
static size_t g_page_gpu_live[CUVS_MAX_GPUS];
static size_t g_page_gpu_reserved[CUVS_MAX_GPUS];
/* A hold belongs to the registered graph that failed admission. */
static uint64_t g_page_gpu_fold_waiting[CUVS_MAX_GPUS];
static int g_page_gpu_host_fold_device = -1;
static uint64_t g_page_gpu_host_fold_order; /* under g_index_mutex */
#endif
static CuvsPageOverlayChunk *g_retired_page_overlays;
static _Thread_local PageCagraGraph *g_retired_fold_graphs;

#ifdef CUVS_CAGRA_FOLD_ENABLED
static uint64_t admission_mono_us(void);
static void initialize_page_daemon_id(void);
#define FOLD_EVENT_LOG " daemon_id=%llu system_identifier=%llu boot_id=%llu index_nonce=%llu graph_nonce=%llu"
#define FOLD_EVENT_FIELDS(event) \
    (unsigned long long) (event).daemon_id, (unsigned long long) (event).system_identifier, \
    (unsigned long long) (event).boot_id, (unsigned long long) (event).index_nonce, \
    (unsigned long long) (event).graph_nonce

static uint64_t g_fold_request_sequence;
static _Thread_local const CuvsCmdFrame *t_fold_request;
static _Thread_local const char *t_fold_request_op;
static _Thread_local uint64_t t_fold_request_id;
static _Thread_local uint64_t t_fold_request_started;
#endif

static void
defer_page_overlay_release(CuvsPageOverlayChunk *head)
{
    /* The registry lock serializes both queuing and detaching the work.
     * Distinct graphs can place separate references to one head here. */
    if (head && head->deferred_releases++ == 0)
    {
        head->retired_next = __atomic_load_n(&g_retired_page_overlays, __ATOMIC_RELAXED);
        __atomic_store_n(&g_retired_page_overlays, head, __ATOMIC_RELEASE);
    }
}

/* A graph removal only detaches its overlay under the registry lock. The
 * connection or worker drains these references after leaving the registry. */
static void
release_retired_page_overlays(void)
{
    for (;;)
    {
        CuvsPageOverlayChunk *head;
        size_t releases;

        if (!__atomic_load_n(&g_retired_page_overlays, __ATOMIC_ACQUIRE))
            return;
        pthread_mutex_lock(&g_index_mutex);
        head = __atomic_load_n(&g_retired_page_overlays, __ATOMIC_RELAXED);
        if (!head)
        {
            pthread_mutex_unlock(&g_index_mutex);
            return;
        }
        __atomic_store_n(&g_retired_page_overlays, head->retired_next, __ATOMIC_RELEASE);
        releases = head->deferred_releases;
        head->retired_next = NULL;
        head->deferred_releases = 0;
        pthread_mutex_unlock(&g_index_mutex);
        while (releases--)
            cuvs_page_overlay_release(head);
    }
}

static void
release_page_graph_resources(PageCagraGraph *entry)
{
    for (int precision = 0; precision < 2; ++precision)
        if (entry->bf[precision])
            cuvs_bf_free(entry->bf[precision], entry->gpu);
    if (entry->cpu_hnsw) cuvs_hnsw_free(entry->cpu_hnsw);
    cuvs_cagra_free(entry->handle, entry->gpu);
}

/* Under the registry lock, after the resource destructors return. Disk
 * directories are still reconciled against the committed catalog. */
static void
finish_page_graph_dispose(PageCagraGraph *entry)
{
    while (entry->retired_boots)
    {
        PageCagraRetiredBoot *boot = entry->retired_boots;

        entry->retired_boots = boot->next;
        free(boot);
    }
    g_page_graph_bytes[entry->gpu] -= entry->bytes + entry->bf_bytes[0] + entry->bf_bytes[1];
    defer_page_overlay_release(entry->overlay.head);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    defer_page_overlay_release(entry->proxy_rows);
    if (entry->recovery_retire_owner)
        --g_page_recovery_owners;
#endif
    free(entry);
}

static void
defer_fold_graph_dispose(PageCagraGraph *entry)
{
    entry->next = g_retired_fold_graphs;
    g_retired_fold_graphs = entry;
}

/* A detached graph remains charged until its handle has been freed. */
static void
release_retired_fold_graphs(void)
{
    while (g_retired_fold_graphs)
    {
        PageCagraGraph *entry = g_retired_fold_graphs;

        g_retired_fold_graphs = entry->next;
        release_page_graph_resources(entry);
        pthread_mutex_lock(&g_index_mutex);
        finish_page_graph_dispose(entry);
        pthread_mutex_unlock(&g_index_mutex);
    }
}

/* Candidates are owned by their parent until an ACK installs them in the
 * registry. A resident search can pin a candidate before that ACK. */
static void
discard_page_fold_locked(PageCagraGraph *parent, const char *reason)
{
    PageCagraGraph *candidate = parent->fold_candidate;

    if (candidate)
    {
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (candidate->fold_protected_us || candidate->fold_seen_by_pg)
            LOG_INFO("[page_fold_end] db=%u index=%u gpu=%d reason=%s mono_us=%llu" FOLD_EVENT_LOG "\n",
                     candidate->db_oid, candidate->index_oid, candidate->gpu, reason,
                     (unsigned long long) admission_mono_us(), FOLD_EVENT_FIELDS(candidate->fold_event));
#else
        (void) reason;
#endif
        parent->fold_candidate = NULL;
        candidate->fold_retired = true;
        candidate->search_invalidated = true;
        if (candidate->fold_pins == 0)
            defer_fold_graph_dispose(candidate);
#ifdef CUVS_CAGRA_FOLD_ENABLED
        /* PostgreSQL may have committed the discarded head. */
        page_sweep_lost_locked(parent->system_identifier, parent->db_oid, parent->index_oid,
                               parent->index_nonce);
#endif
    }
}

static void
retire_page_graph_locked(PageCagraGraph *entry, bool defer_dispose)
{
    entry->next = NULL;
    entry->fold_retired = true;
    entry->search_invalidated = !defer_dispose;
    discard_page_fold_locked(entry, "retired");
    if (entry->fold_pins == 0)
    {
        if (defer_dispose)
            defer_fold_graph_dispose(entry);
        else
        {
            release_page_graph_resources(entry);
            finish_page_graph_dispose(entry);
        }
    }
}

static void
free_page_graph(PageCagraGraph **link)
{
    PageCagraGraph *entry = *link;

    *link = entry->next;
    --g_n_page_graphs;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    page_sweep_lost_locked(entry->system_identifier, entry->db_oid, entry->index_oid, entry->index_nonce);
#endif
    retire_page_graph_locked(entry, false);
}

/* Normal XIDs use PostgreSQL's wraparound comparison. A zero horizon
 * retires the entire matching scope on DROP or a postmaster change. */
static void
prune_page_ancestors_locked(uint32_t db, uint32_t index, uint64_t system,
                            uint64_t nonce, uint64_t base, uint64_t boot, uint32_t horizon)
{
    PageCagraGraph **link = &g_page_ancestors;

    while (*link)
    {
        PageCagraGraph *old = *link;

        if (old->db_oid == db && old->index_oid == index &&
            (!system || old->system_identifier == system) &&
            (!nonce || old->index_nonce == nonce) && (!base || old->base_nonce == base) &&
            (!boot || old->overlay.boot_id == boot) &&
            (!horizon || (int32_t) (old->ancestor_until_xid - horizon) < 0))
        {
            *link = old->next;
            retire_page_graph_locked(old, true);
            old->search_invalidated = horizon == 0;
        }
        else
            link = &old->next;
    }
}

/* Caller holds g_index_mutex and supplies the selected registered graph.
 * The handle remains usable outside the mutex until this token is released. */
static inline CuvsCagraIndex
page_graph_fold_pin_locked(PageCagraGraph *entry, PageGraphFoldRef *ref)
{
    if (!entry || !entry->handle || entry->fold_retired || ref->entry ||
        entry->fold_pins == UINT32_MAX)
        return NULL;

    ++entry->fold_pins;
    ref->entry = entry;
    ref->overlay_generation = entry->overlay.generation;
    return entry->handle;
}

/* Called outside g_index_mutex. The last pin of a detached graph owns
 * reclamation, and the VRAM charge stays in place while it frees it. */
static inline void
page_graph_fold_unpin(PageGraphFoldRef *ref)
{
    PageCagraGraph *entry = ref->entry;
    bool dispose;

    if (!entry)
        return;
    ref->entry = NULL;
    pthread_mutex_lock(&g_index_mutex);
    dispose = --entry->fold_pins == 0 && entry->fold_retired;
    pthread_mutex_unlock(&g_index_mutex);
    if (dispose)
    {
        release_page_graph_resources(entry);
        pthread_mutex_lock(&g_index_mutex);
        finish_page_graph_dispose(entry);
        pthread_mutex_unlock(&g_index_mutex);
        release_retired_page_overlays();
    }
}

/* Called by the clone producer with g_index_mutex held and its source pin
 * still active. Ownership of handle moves only on success. The caller has
 * reserved device capacity and built the same contiguous prefix. */
static inline bool
page_graph_register_fold_locked(const PageGraphFoldRef *source,
                                 const CuvsPageFoldEvent *event,
                                 CuvsCagraIndex handle, size_t bytes)
{
    const PageCagraGraph *entry;
    PageCagraGraph *parent = source->entry;
    PageCagraGraph *candidate;

    if (!parent || parent->fold_retired || parent->fold_candidate || !handle ||
        !cuvs_page_fold_event_valid(event) ||
        event->system_identifier != parent->system_identifier ||
        event->db_oid != parent->db_oid || event->index_oid != parent->index_oid ||
        event->index_nonce != parent->index_nonce || event->base_nonce != parent->base_nonce ||
        event->parent_graph_nonce != parent->graph_nonce ||
        event->parent_n_slots != parent->n_slots || event->parent_folded != parent->folded ||
        event->boot_id != parent->overlay.boot_id ||
        source->overlay_generation != parent->overlay.generation ||
        event->daemon_id != g_page_daemon_id ||
        event->parent_folded + event->positions > parent->overlay.covered_upto ||
        event->graph_nonce == parent->base_nonce ||
        bytes > SIZE_MAX - g_page_graph_bytes[parent->gpu])
        return false;

    for (entry = g_page_graphs; entry; entry = entry->next)
    {
        if (entry->handle == handle ||
            (entry->fold_candidate && entry->fold_candidate->handle == handle))
            return false;
        if (entry->system_identifier == event->system_identifier &&
            entry->db_oid == event->db_oid && entry->index_oid == event->index_oid &&
            entry->index_nonce == event->index_nonce &&
            (entry->graph_nonce == event->graph_nonce ||
             (entry->fold_candidate && entry->fold_candidate->graph_nonce == event->graph_nonce)))
            return false;
    }

    candidate = calloc(1, sizeof(*candidate));
    if (!candidate)
        return false;
    candidate->system_identifier = event->system_identifier;
    candidate->db_oid = event->db_oid;
    candidate->index_oid = event->index_oid;
    candidate->index_nonce = event->index_nonce;
    candidate->base_nonce = event->base_nonce;
    candidate->graph_nonce = event->graph_nonce;
    candidate->n_slots = event->parent_n_slots + event->positions;
    candidate->folded = event->parent_folded + event->positions;
    candidate->build_xid = parent->build_xid;
    candidate->dim = parent->dim;
    candidate->metric = parent->metric;
    candidate->gpu = parent->gpu;
    candidate->handle = handle;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    candidate->boundary.graph_rows = candidate->n_slots;
    candidate->placeholder_boot = parent->placeholder_boot;
    candidate->producer_boot = event->boot_id;
    candidate->recovery_placeholders = parent->recovery_placeholders;
    candidate->recovery_physical_dead = parent->recovery_physical_dead;
    memcpy(candidate->storage_root, parent->storage_root, sizeof(candidate->storage_root));
#endif
    candidate->bytes = bytes;
    candidate->registered_order = ++g_page_access;
    candidate->fold_event = *event;
    candidate->fold_offer_order = ++g_page_fold_offer_order;
    g_page_graph_bytes[parent->gpu] += bytes;
    parent->fold_candidate = candidate;
    return true;
}

/* A boot ID is opaque. Remember replaced IDs for this graph lineage so a
 * delayed request cannot restore an earlier overlay lifetime. */
static bool
page_graph_use_boot_locked(PageCagraGraph *graph, uint64_t boot_id,
                           CuvsPageOverlayChunk **obsolete)
{
    *obsolete = NULL;
    if (graph->overlay.boot_id == boot_id)
        return true;
    for (const PageCagraRetiredBoot *boot = graph->retired_boots; boot; boot = boot->next)
        if (boot->boot_id == boot_id)
            return false;

    if (graph->overlay.boot_id)
    {
        PageCagraRetiredBoot *boot = malloc(sizeof(*boot));

        if (!boot)
            return false;
        boot->boot_id = graph->overlay.boot_id;
        boot->next = graph->retired_boots;
        graph->retired_boots = boot;
    }
    discard_page_fold_locked(graph, "pg_lifetime");
    if (graph->overlay.boot_id)
        prune_page_ancestors_locked(graph->db_oid, graph->index_oid, graph->system_identifier,
                                    graph->index_nonce, graph->base_nonce, graph->overlay.boot_id, 0);
    *obsolete = cuvs_page_overlay_start_boot(&graph->overlay, boot_id, graph->folded);
    graph->pg_boot_started_us = 0;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (!graph->producer_boot)
        graph->producer_boot = boot_id;
    graph->fold_pending_since = 0;
    graph->fold_urgent_upto = 0;
    graph->fold_retry_after = 0;
    graph->fold_live_base_slot = 0;
#endif
    return true;
}

/* Returns whether the daemon held a graph of the index. */
static bool
drop_page_graphs(uint32_t db_oid, uint32_t index_oid)
{
    PageCagraGraph **link = &g_page_graphs;
    bool dropped = false;

    prune_page_ancestors_locked(db_oid, index_oid, 0, 0, 0, 0, 0);
    while (*link)
    {
        PageCagraGraph *entry = *link;
        if (entry->db_oid == db_oid && entry->index_oid == index_oid)
        {
            dropped = true;
#ifdef CUVS_CAGRA_FOLD_ENABLED
            *link = entry->next;
            --g_n_page_graphs;
            retire_page_graph_locked(entry, true);
            entry->search_invalidated = true;
#else
            free_page_graph(link);
#endif
        }
        else
            link = &entry->next;
    }
#ifdef CUVS_CAGRA_FOLD_ENABLED
    page_sweep_found_locked(0, db_oid, index_oid, 0);
#endif
    return dropped;
}

/* CUVS_OP_RECLAIM_PAGE_GRAPHS: free the graphs of the index held under another index nonce. Its committed rebuild built no
 * graph, so none of them can answer a search (page_graph_matches needs the nonce). Returns whether one was freed. */
static bool
reclaim_page_graphs_locked(uint64_t system, uint32_t db_oid, uint32_t index_oid, uint64_t keep_nonce)
{
    PageCagraGraph **link = &g_page_graphs;
    bool freed = false;

    while (*link)
    {
        PageCagraGraph *entry = *link;
        if (entry->system_identifier == system && entry->db_oid == db_oid &&
            entry->index_oid == index_oid && entry->index_nonce != keep_nonce)
        {
            freed = true;
#ifdef CUVS_CAGRA_FOLD_ENABLED
            *link = entry->next;
            --g_n_page_graphs;
            retire_page_graph_locked(entry, true);
            entry->search_invalidated = true;
#else
            free_page_graph(link);
#endif
        }
        else
            link = &entry->next;
    }
    return freed;
}

static bool
page_superseded_since_use(const PageCagraGraph *page)
{
    for (const PageCagraGraph *p = g_page_graphs; p; p = p->next)
        if (p->system_identifier == page->system_identifier &&
            p->db_oid == page->db_oid && p->index_oid == page->index_oid &&
            p->index_nonce != page->index_nonce &&
            p->registered_order > page->registered_order &&
            p->registered_order > page->last_use)
            return true;
    return false;
}

static bool
page_evicted_before(const PageCagraGraph *candidate, const PageCagraGraph *previous)
{
    bool candidate_old = page_superseded_since_use(candidate);
    bool previous_old = page_superseded_since_use(previous);
    uint64_t candidate_age = candidate->last_use ? candidate->last_use : candidate->registered_order;
    uint64_t previous_age = previous->last_use ? previous->last_use : previous->registered_order;

    return candidate_old != previous_old ? candidate_old : candidate_age < previous_age;
}

static bool
page_graph_reclaimable(const PageCagraGraph *entry)
{
    return !entry->fold_pins && !entry->fold_candidate;
}

static bool
evict_page_graph(int gpu)
{
    PageCagraGraph **victim = NULL;

    for (PageCagraGraph **link = &g_page_graphs; *link; link = &(*link)->next)
        if ((gpu < 0 || (*link)->gpu == gpu) && page_graph_reclaimable(*link) &&
            (!victim || page_evicted_before(*link, *victim)))
            victim = link;
    if (!victim)
        return false;
    free_page_graph(victim);
    return true;
}

/* pg_cuvs_unload of a page-format index: release its graphs from memory
 * like an eviction does. The saved checkpoint stays, so the next search
 * reloads through page recovery. Returns how many graphs were released and
 * sets *busy when a graph is pinned by a fold and stays resident. */
static int
unload_page_graphs_locked(uint32_t db_oid, uint32_t index_oid, bool *busy)
{
    PageCagraGraph **link = &g_page_graphs;
    int released = 0;

    *busy = false;
    while (*link)
    {
        PageCagraGraph *entry = *link;

        if (entry->db_oid != db_oid || entry->index_oid != index_oid)
            link = &entry->next;
        else if (!page_graph_reclaimable(entry))
        {
            *busy = true;
            link = &entry->next;
        }
        else
        {
            free_page_graph(link);
            ++released;
        }
    }
    return released;
}

static bool
page_graph_matches(const PageCagraGraph *entry, const CuvsCmdFrame *cmd,
                   const CuvsPageSearchRequest *request)
{
    return entry->system_identifier == request->system_identifier &&
        entry->db_oid == cmd->db_oid && entry->index_oid == cmd->index_oid &&
        entry->index_nonce == request->index_nonce &&
        entry->graph_nonce == request->graph_nonce &&
        (entry->folded ? entry->base_nonce : entry->graph_nonce) == request->base_nonce &&
        entry->n_slots == request->n_slots && entry->folded == request->folded;
}

static PageCagraGraph *
find_page_graph(const CuvsCmdFrame *cmd, const CuvsPageSearchRequest *request)
{
    for (PageCagraGraph *entry = g_page_graphs; entry; entry = entry->next)
        if (page_graph_matches(entry, cmd, request))
            return entry;
    return NULL;
}

/* Record a completed page search on the registered graph of its lineage:
 * itself, the parent of a fold candidate, or the current head for an
 * ancestor. Caller holds g_index_mutex. */
static void
record_page_search_stat(PageCagraGraph *graph, const CuvsCmdFrame *cmd, uint32_t status,
                        uint32_t latency_us, uint32_t returned_k, const char *err)
{
    PageCagraGraph *owner = NULL;

    for (PageCagraGraph *entry = g_page_graphs; entry && !owner; entry = entry->next)
        if (entry == graph || entry->fold_candidate == graph)
            owner = entry;
    for (PageCagraGraph *entry = g_page_graphs; entry && !owner; entry = entry->next)
        if (entry->system_identifier == graph->system_identifier &&
            entry->db_oid == graph->db_oid && entry->index_oid == graph->index_oid &&
            entry->index_nonce == graph->index_nonce && entry->base_nonce == graph->base_nonce)
            owner = entry;
    if (!owner)
        owner = graph;   /* a lineage that is no longer registered is not reported */
    search_stats_record(&owner->stats, status, latency_us, err);
    owner->last_search_at = time(NULL);
    if (status == CUVS_STATUS_OK)
    {
        owner->last_requested_k = cmd->k;
        owner->last_returned_k  = returned_k;
        /* pg_stat_gpu_search.search_mode codes: 3=brute_force, 1=cpu_hnsw, 0=gpu_cagra */
        owner->last_search_mode =
            (cmd->op == CUVS_OP_SEARCH_PAGES_FILTERED || cmd->search_mode == 1) ? 3 :
            (cmd->use_cpu_hnsw && graph->cpu_hnsw) ? 1 : 0;
    }
}

/* Phase 3D: cold index registry — indexes known from .relfilenode sidecars but
 * not yet VRAM-resident. Protected by g_index_mutex. When warmup completes,
 * the entry is removed here and load_index() adds it to g_indexes. */
typedef struct ColdIndexEntry {
    uint32_t    db_oid;
    uint32_t    index_oid;
    uint32_t    relfilenode;
    uint32_t    table_oid;
    WarmupState warmup_state;
    time_t      last_warmup_at;
    uint32_t    warmup_duration_ms;
    uint64_t    download_count;
    uint64_t    cache_miss_count;
    uint32_t    gpu_device_id;
    int         valid;
} ColdIndexEntry;

static ColdIndexEntry *g_cold_indexes = NULL;   /* calloc(g_max_indexes) at startup */
static int            g_n_cold_indexes = 0;

/* Daemon-global VRAM cache counters (mutated under g_index_mutex). Exposed via
 * CUVS_OP_CACHE_STATS / pg_stat_gpu_cache. Per-index counters can't track this
 * because eviction destroys the IndexEntry. */
static uint64_t g_cache_hits[CUVS_MAX_GPUS];
static uint64_t g_cache_misses[CUVS_MAX_GPUS];
static uint64_t g_cache_evictions[CUVS_MAX_GPUS];
static uint64_t g_cache_reloads[CUVS_MAX_GPUS];
static uint64_t g_cache_persist_fail[CUVS_MAX_GPUS];

/* ADR-070 Bug #2: VRAM reserved by in-flight builds that have released
 * g_index_mutex for the (multi-minute) GPU build. The built index is not yet in
 * g_indexes, so total_vram_used() adds this so concurrent admission/eviction
 * still accounts for the build's VRAM. Mutated under g_index_mutex. */
static size_t   g_pending_build_vram[CUVS_MAX_GPUS];
static size_t   g_page_bf_claim[CUVS_MAX_GPUS];
static unsigned g_page_bf_waiters[CUVS_MAX_GPUS];
static pthread_cond_t g_page_bf_finished = PTHREAD_COND_INITIALIZER;
#ifdef CUVS_CAGRA_FOLD_ENABLED
/* One producer per device. Admission waits with the registry unlocked. */
static bool g_fold_active[CUVS_MAX_GPUS];
static size_t g_fold_claim[CUVS_MAX_GPUS];
static unsigned g_fold_waiters[CUVS_MAX_GPUS];
static pthread_cond_t g_fold_finished = PTHREAD_COND_INITIALIZER;
static pthread_t g_fold_threads[CUVS_MAX_GPUS];
static bool g_fold_thread_started[CUVS_MAX_GPUS];
#endif
static int      g_pending_build_count[CUVS_MAX_GPUS];   /* I3-B: solo flag */

/* Existing lock-free shard searches and HNSW exports may allocate GPU scratch
 * after dropping the registry lock. New HNSW admission drains these scopes.
 * The global count survives registry slot removal/replacement. Mutex protected. */
static unsigned g_unlocked_gpu_jobs;

/* Phase 3E: per-device GPU state. */
static CuvsGpuDeviceInfo g_gpus[CUVS_MAX_GPUS];
static int      g_n_gpus          = 0;
static int      g_allowed_gpus[CUVS_MAX_GPUS];
static int      g_n_allowed_gpus  = 0;   /* 0 = use all detected */
static size_t   g_max_vram_per_gpu[CUVS_MAX_GPUS];

/* ----------------------------------------------------------------
 * Configuration
 * ---------------------------------------------------------------- */
static char   g_socket_path[256]  = "/tmp/.s.pg_cuvs.server";
static struct stat g_bound_socket;
static bool g_bound_socket_known;
static char   g_index_dir[256]    = "/tmp/pg_cuvs_indexes";

/* Acknowledged page builds publish the durable marker before advancing this
 * counter under the registry lock. */
static uint64_t g_page_deferral_epoch;

static bool
page_xid_complete(int dirfd, const char *name)
{
    char text[32];
    char *end;
    struct stat st;
    int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    ssize_t len;

    if (fd < 0)
        return false;
    len = (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) ? read(fd, text, sizeof(text) - 1) : -1;
    close(fd);
    if (len < 2 || st.st_size != len || text[0] < '1' || text[0] > '9')
        return false;
    text[len] = '\0';
    errno = 0;
    (void) strtoull(text, &end, 10);
    return errno == 0 && end == text + len - 1 && *end == '\n';
}

/* Consume fd. Older development graphs put build.xid one level below the
 * incarnation, so check both layouts while those artifacts may remain. */
static bool
page_has_completed_xid(int fd, unsigned depth)
{
    bool complete = depth < 2 &&
        (page_xid_complete(fd, "build.xid") || page_xid_complete(fd, "empty.xid"));
    DIR *dir;
    struct dirent *ent;

    if (complete || depth == 0 || !(dir = fdopendir(fd)))
    {
        close(fd);
        return complete;
    }
    while (!complete && (ent = readdir(dir)))
    {
        int child;

        if (strlen(ent->d_name) != 16 || strspn(ent->d_name, "0123456789abcdef") != 16)
            continue;
        child = openat(fd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (child >= 0)
            complete = page_has_completed_xid(child, depth - 1);
    }
    closedir(dir);
    return complete;
}

static bool
page_legacy_deferred(uint32_t db_oid, uint32_t index_oid)
{
    char path[512];
    int len = snprintf(path, sizeof(path), "%s/%u_%u", g_index_dir, db_oid, index_oid);
    int fd;

    if (len < 0 || len >= (int) sizeof(path))
        return false;
    fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    return fd >= 0 && page_has_completed_xid(fd, 2);
}

/* Drop and failed-build cleanup use the selected index root. Do not follow
 * symlinks inside it, even for artifacts created by an older build. */
static void
remove_page_tree_at(int parent, const char *name)
{
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    DIR *dir;
    struct dirent *ent;

    if (fd < 0)
    {
        if (errno == ENOTDIR || errno == ELOOP)
            unlinkat(parent, name, 0);
        return;
    }
    dir = fdopendir(fd);
    if (!dir)
    {
        close(fd);
        return;
    }
    while ((ent = readdir(dir)))
        if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0)
            remove_page_tree_at(fd, ent->d_name);
    closedir(dir);
    unlinkat(parent, name, AT_REMOVEDIR);
}

static size_t g_max_vram_bytes    = 0;   /* 0 = use default fraction; >0 = explicit --max-vram-mb */
#ifdef PGCUVS_CPU_SHIM
static uint32_t g_rmm_pool_mb     = 0;   /* CPU fixture has no GPU allocator */
#else
static uint32_t g_rmm_pool_mb     = 512; /* initial reservation per usable GPU */
#endif
static uint32_t g_rmm_pool_max_percent = CUVS_RMM_POOL_MAX_PERCENT_DEFAULT;
/* C3 coefficient rho. Released default = Q1 rho* (A100-SXM4-80GB, overflow
 * managed), changed only on this line (C6); the only numeric default. */
#define CUVS_RMM_SCRATCH_PERMILLE_DEFAULT 9593
/* The overflow policy rho* was measured under. A daemon started with another
 * --cagra-build-overflow logs "scratch model unvalidated" at startup. */
#define CUVS_RMM_SCRATCH_VALIDATED_OVERFLOW_POLICY CUVS_LW_OVERFLOW_MANAGED
static uint32_t g_scratch_permille = CUVS_RMM_SCRATCH_PERMILLE_DEFAULT;
/* ADR-091: the measured large-build cap on the C3 scratch term; the defaults
 * and their measurement live in cuvs_admission_contract.h. */
static uint32_t g_scratch_cap_permille = CUVS_RMM_SCRATCH_CAP_PERMILLE_DEFAULT;
static uint32_t g_scratch_cap_mb = CUVS_RMM_SCRATCH_CAP_MB_DEFAULT;
/* ADR-087 (UC-5): build_algo=auto over the resident budget spills to ACE
 * (default) or fails with status 13. Startup-only; explicit ivf_pq/ace
 * never read it. */
static uint32_t g_hnsw_auto_overflow = CUVS_HNSW_AUTO_OVERFLOW_DEFAULT;
/* UC-5 ACE quality: auto (the SDK's ace_params default scaled with
 * ef_construction) or a pinned SDK quality Q. Startup-only; read only by
 * ACE builds (cuvs_hnsw_ace_ef). */
static uint32_t g_hnsw_ace_quality = CUVS_HNSW_ACE_QUALITY_AUTO;
/* I3-D (UC-6 A): pooled RAFT resources own a dedicated RMM stream (on) or use
 * the per-thread default stream (off = I2 behaviour). Startup-only. */
static int g_rmm_dedicated_stream = CUVS_RMM_DEDICATED_STREAM_DEFAULT;
static size_t g_rmm_pool_limits[CUVS_MAX_GPUS];
/* Estimated quota reservations for unlocked builds, separate from logical
 * residency. Protected by g_index_mutex; allocator counters cannot see these
 * until the build allocates. Kept until return, conservatively even then. */
static size_t g_pending_rmm_build_vram[CUVS_MAX_GPUS];

/* I4 / ADR-088 knobs (KB-4 --cagra-build-overflow, KB-5 --managed-overcommit,
 * KB-6 --managed-lw-margin-permille, KB-24 --oom-score-adj). Startup flags
 * only: pool accounting reads them (UC-7), so no runtime change path. */
static uint32_t g_cagra_build_overflow       = CUVS_CAGRA_BUILD_OVERFLOW_DEFAULT;
static int      g_managed_overcommit         = CUVS_MANAGED_OVERCOMMIT_DEFAULT;
static uint32_t g_managed_lw_margin_permille = CUVS_MANAGED_LW_MARGIN_PERMILLE_DEFAULT;
static int      g_oom_score_adj              = CUVS_OOM_SCORE_ADJ_DEFAULT;
/* ADR-089 --rmm-build-headroom-permille: AR8 headroom over N_m.
 * Startup flag only, like the I4 knobs above. */
static uint32_t g_rmm_build_headroom_permille = CUVS_RMM_BUILD_HEADROOM_PERMILLE_DEFAULT;
static int      g_oom_score_adj_effective    = -1;   /* -1 = not read */
static char     g_oom_score_adj_result[CUVS_LW_OOM_RESULT_LEN] = "oom_score_adj not evaluated";
/* Per GPU, under g_index_mutex: sum of lw_ub over admitted managed builds
 * (added at admission, removed at release), and spill counters (C8). */
static uint64_t g_lw_pending[CUVS_MAX_GPUS];
static uint64_t g_managed_spill_builds[CUVS_MAX_GPUS];
static uint64_t g_managed_spill_bytes_max[CUVS_MAX_GPUS];
/* Request-local victim notices; background reclaim never queues them. */
static __thread char t_evict_notices[CUVS_NOTICE_OUT_BYTES];
static void record_eviction_notice(uint32_t db, uint32_t idx, int64_t idle,
                                   int64_t protect, CuvsEvictReason why);


/* ADR-065: default per-device budget when --max-vram-mb is omitted — a fraction
 * of total VRAM, leaving headroom for the untracked cuVS workspace + CUDA
 * context so an unset budget cannot OOM the device. */
#define CUVS_DEFAULT_VRAM_FRACTION 0.90
static int    g_server_fd         = -1;
static volatile int g_shutdown    = 0;
#ifdef CUVS_TEST_HOOKS
static void page_overlay_test_gate(const char *name);
#endif
static CuvsReclaimParams g_reclaim;  /* I3-B knobs; defined with the policy state */
/* index_oid of the request now being admitted ([evict] requester_idx; 0 for
 * reclaim and manual unload). Set under g_index_mutex by each requester. */
static uint32_t g_cur_requester_idx;
/* Provisional reason of the last ensure_vram reject (I3-A replaces this with
 * its AR classifier; the reclaim F log only needs AR0/AR7 vs the rest). */
static int      g_last_admit_reason = CUVS_ADMISSION_NONE;
static char   g_snapshot_uri[512] = ""; /* "gs://bucket[/prefix]"; empty = disabled */
static char   g_cluster_id[128]   = ""; /* multi-node identifier for GCS path */
static char   g_gcs_key_file[512] = ""; /* service account JSON; empty = instance metadata */

/* ----------------------------------------------------------------
 * Phase 3D: background warmup thread pool + queue
 * ---------------------------------------------------------------- */
typedef struct WarmupJob {
    uint32_t db_oid;
    uint32_t index_oid;
    uint32_t relfilenode;
    uint32_t table_oid;
    int      from_cache_miss;
} WarmupJob;

#define WARMUP_QUEUE_MAX 64

static WarmupJob       g_warmup_queue[WARMUP_QUEUE_MAX];
static int             g_warmup_head  = 0;
static int             g_warmup_tail  = 0;
static int             g_warmup_count = 0;
static pthread_mutex_t g_warmup_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_warmup_cond  = PTHREAD_COND_INITIALIZER;
static int             g_warmup_nthreads = 2;
static pthread_t       g_warmup_tids[8];
static int             g_warmup_started;

/* ----------------------------------------------------------------
 * Phase 3L-9 / #160: single-query micro-batch worker (single consumer).
 *
 * When a connection thread runs an unsharded search with a batch window set for
 * its path — cmd->bf_batch_wait_us for brute_force (3L-9), cmd->
 * cagra_batch_wait_us for cagra (#160) — it enqueues a request here (instead of
 * dispatching immediately) and blocks on the request's `done` flag. One
 * dedicated worker thread coalesces queued requests that share a
 * (db,index,precision,dim,mode) key into a single batched GPU dispatch —
 * cuvs_bf_search_batch or cuvs_cagra_search_batch — then wakes each producer.
 * The `mode` component of the key is what keeps the two algorithms in separate
 * dispatches while sharing one queue and one worker.
 *
 * Lock order (no thread ever holds both): a producer takes g_index_mutex for
 * the cheap stale/metric/dim preamble, RELEASES it, then takes g_batch_mtx to
 * enqueue; the worker moves the queue out under g_batch_mtx, RELEASES it, then
 * takes g_index_mutex for the GPU work. Gated entirely by a window > 0 — with
 * both defaults at 0 nothing is ever enqueued and this subsystem is inert.
 * ---------------------------------------------------------------- */
#define CUVS_BATCH_MAX 256          /* cap on concurrently queued requests */
/* listen() backlog of the daemon socket (#224, see the listen() call):
 * room for several batches of simultaneous reconnects. */
#define PG_CUVS_LISTEN_BACKLOG 1024

typedef struct CuvsBatchRequest {
    CuvsBatchKey key;          /* db_oid, index_oid, precision, dim, mode */
    const float *query;        /* producer-owned, dim floats, valid until done */
    int          k;            /* requested top-k */
    uint32_t     wait_us;      /* this request's batch window hint */
    CuvsResult  *out;          /* producer-owned [k]; worker writes n_out results */
    int          n_out;        /* results written by the worker */
    int          status;       /* CUVS_STATUS_* set by the worker */
    int          delta_merged; /* #160: 1 if the worker folded the .delta in */
    uint32_t     latency_us;   /* #160: dispatch wall-clock, for the reply header */
    int          done;         /* 0 = pending, 1 = worker finished this request */
} CuvsBatchRequest;

static pthread_mutex_t   g_batch_mtx       = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    g_batch_cond      = PTHREAD_COND_INITIALIZER; /* signaled on enqueue */
static pthread_cond_t    g_batch_done_cond = PTHREAD_COND_INITIALIZER; /* signaled on completion */
static CuvsBatchRequest *g_batch_queue[CUVS_BATCH_MAX];
static int               g_batch_queue_n   = 0;
static pthread_t         g_batch_worker_tid;
static int               g_batch_worker_started = 0;

static int
warmup_enqueue(uint32_t db_oid, uint32_t index_oid,
               uint32_t relfilenode, uint32_t table_oid,
               int from_cache_miss)
{
    pthread_mutex_lock(&g_warmup_mutex);

    /* Duplicate check: skip if already queued or downloading. */
    for (int i = 0; i < g_warmup_count; i++)
    {
        int idx = (g_warmup_head + i) % WARMUP_QUEUE_MAX;
        if (g_warmup_queue[idx].db_oid == db_oid &&
            g_warmup_queue[idx].index_oid == index_oid)
        {
            pthread_mutex_unlock(&g_warmup_mutex);
            return -1;
        }
    }

    if (g_warmup_count >= WARMUP_QUEUE_MAX)
    {
        pthread_mutex_unlock(&g_warmup_mutex);
        return -1;
    }

    WarmupJob *j = &g_warmup_queue[g_warmup_tail];
    j->db_oid         = db_oid;
    j->index_oid      = index_oid;
    j->relfilenode    = relfilenode;
    j->table_oid      = table_oid;
    j->from_cache_miss = from_cache_miss;
    g_warmup_tail = (g_warmup_tail + 1) % WARMUP_QUEUE_MAX;
    g_warmup_count++;

    pthread_cond_signal(&g_warmup_cond);
    pthread_mutex_unlock(&g_warmup_mutex);
    return 0;
}

static int
warmup_dequeue(WarmupJob *out)
{
    pthread_mutex_lock(&g_warmup_mutex);
    while (g_warmup_count == 0 && !g_shutdown)
        pthread_cond_wait(&g_warmup_cond, &g_warmup_mutex);

    if (g_shutdown)
    {
        pthread_mutex_unlock(&g_warmup_mutex);
        return -1;
    }

    *out = g_warmup_queue[g_warmup_head];
    g_warmup_head = (g_warmup_head + 1) % WARMUP_QUEUE_MAX;
    g_warmup_count--;
    pthread_mutex_unlock(&g_warmup_mutex);
    return 0;
}

/* Forward declarations for warmup worker. */
static int  load_index(uint32_t db_oid, uint32_t index_oid, CuvsRequester rq);
static void pair_file_path(char *out, size_t outlen,
                           const char *dir, uint32_t db_oid, uint32_t index_oid);
static void build_rev_tid_map(IndexEntry *e);  /* 3O: TID→item_id reverse map */
/* Release in one place: every path that lets go of what an entry holds goes through these (defined after free_index_shards). */
static void entry_release(IndexEntry *e);
static void entry_detach(IndexEntry *e, IndexEntry *old);
static void registry_remove(IndexEntry *e);
static uint32_t delta_gpu_of(const IndexEntry *e);

/* Returns with g_index_mutex held. Recheck after a concurrent publication
 * without performing a filesystem lookup under that lock. */
static bool
lock_warmup_registry(const WarmupJob *job)
{
    pthread_mutex_lock(&g_index_mutex);
    while (!job->from_cache_miss)
    {
        uint64_t epoch = g_page_deferral_epoch;
        bool deferred;

        pthread_mutex_unlock(&g_index_mutex);
        deferred = page_legacy_deferred(job->db_oid, job->index_oid);
        pthread_mutex_lock(&g_index_mutex);
        if (epoch == g_page_deferral_epoch)
            return !deferred;
    }
    return true;
}

static void *
warmup_worker_thread(void *arg)
{
    (void)arg;
    while (!g_shutdown)
    {
        WarmupJob job;
        if (warmup_dequeue(&job) != 0)
            break;
        /* Update cold entry state -> DOWNLOADING (under g_index_mutex). */
        bool allowed = lock_warmup_registry(&job);
        for (int i = 0; i < g_n_cold_indexes; i++)
        {
            ColdIndexEntry *ce = &g_cold_indexes[i];
            if (ce->valid && ce->db_oid == job.db_oid &&
                ce->index_oid == job.index_oid)
            {
                ce->warmup_state = allowed ? WARMUP_DOWNLOADING : WARMUP_COLD;
                break;
            }
        }
        pthread_mutex_unlock(&g_index_mutex);
        if (!allowed)
            continue;
        LOG_INFO("warmup: downloading %u/%u from GCS\n", job.db_oid, job.index_oid);

        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);

        int rc = cuvs_objstore_download(
            g_snapshot_uri, g_cluster_id, g_gcs_key_file,
            g_index_dir, job.db_oid, job.index_oid,
            job.relfilenode, NULL);

        if (rc != 0)
        {
            LOG_WARN("warmup: GCS download failed for %u/%u\n",
                     job.db_oid, job.index_oid);
            pthread_mutex_lock(&g_index_mutex);
            for (int i = 0; i < g_n_cold_indexes; i++)
            {
                ColdIndexEntry *ce = &g_cold_indexes[i];
                if (ce->valid && ce->db_oid == job.db_oid &&
                    ce->index_oid == job.index_oid)
                {
                    ce->warmup_state = WARMUP_FAILED;
                    break;
                }
            }
            pthread_mutex_unlock(&g_index_mutex);
            continue;
        }

        /* Download succeeded — load into VRAM. */
        allowed = lock_warmup_registry(&job);

        /* Mark LOADING. */
        ColdIndexEntry *target_ce = NULL;
        for (int i = 0; i < g_n_cold_indexes; i++)
        {
            ColdIndexEntry *ce = &g_cold_indexes[i];
            if (ce->valid && ce->db_oid == job.db_oid &&
                ce->index_oid == job.index_oid)
            {
                ce->warmup_state = allowed ? WARMUP_LOADING : WARMUP_COLD;
                target_ce = ce;
                break;
            }
        }

        if (!allowed)
        {
            pthread_mutex_unlock(&g_index_mutex);
            continue;
        }

        /* The downloaded copy supersedes the local pair marker. */
        {
            char pp[512];
            pair_file_path(pp, sizeof(pp), g_index_dir, job.db_oid, job.index_oid);
            unlink(pp);
        }

        if (load_index(job.db_oid, job.index_oid, CUVS_RQ_LOAD_WARMUP) != 0)
        {
            LOG_WARN("warmup: VRAM load failed for %u/%u\n",
                     job.db_oid, job.index_oid);
            if (target_ce)
                target_ce->warmup_state = WARMUP_FAILED;
            pthread_mutex_unlock(&g_index_mutex);
            release_retired_page_overlays();
            continue;
        }

        clock_gettime(CLOCK_MONOTONIC, &t1);
        uint32_t dur_ms = (uint32_t)((t1.tv_sec - t0.tv_sec) * 1000 +
                                     (t1.tv_nsec - t0.tv_nsec) / 1000000);

        /* Propagate warmup stats to the hot entry. */
        IndexEntry *he = NULL;
        for (int i = 0; i < g_n_indexes; i++)
        {
            if (g_indexes[i].valid && g_indexes[i].db_oid == job.db_oid &&
                g_indexes[i].index_oid == job.index_oid)
            {
                he = &g_indexes[i];
                break;
            }
        }
        if (he)
        {
            he->warmup_state       = WARMUP_HOT;
            he->last_warmup_at     = time(NULL);
            he->warmup_duration_ms = dur_ms;
            he->download_count     = (target_ce ? target_ce->download_count : 0) + 1;
            he->cache_miss_count   = (target_ce ? target_ce->cache_miss_count : 0);
        }

        /* Remove from cold registry (shift down). */
        if (target_ce)
        {
            int ci = (int)(target_ce - g_cold_indexes);
            for (int i = ci; i < g_n_cold_indexes - 1; i++)
                g_cold_indexes[i] = g_cold_indexes[i + 1];
            g_n_cold_indexes--;
        }

        pthread_mutex_unlock(&g_index_mutex);
        release_retired_page_overlays();

        /* Clean up stale delta/tombstone sidecars from a previous generation. */
        {
            char path[512];
            snprintf(path, sizeof(path), "%s/%u_%u.delta",
                     g_index_dir, job.db_oid, job.index_oid);
            unlink(path);
            snprintf(path, sizeof(path), "%s/%u_%u.tombstone",
                     g_index_dir, job.db_oid, job.index_oid);
            unlink(path);
            snprintf(path, sizeof(path), "%s/%u_%u.stale",
                     g_index_dir, job.db_oid, job.index_oid);
            unlink(path);
        }

        LOG_INFO("warmup: %u/%u loaded into VRAM in %u ms\n",
                 job.db_oid, job.index_oid, dur_ms);
    }
    return NULL;
}

/* ----------------------------------------------------------------
 * VRAM helpers
 * ---------------------------------------------------------------- */
static size_t
estimate_vram_bytes(int64_t n_vecs, int dim, int graph_degree)
{
    /* CAGRA graph: graph_degree edges × 4 bytes (uint32 adjacency) per node,
     * plus float vectors. graph_degree <= 0 means "cuVS default" (64) — mirrors
     * the >0 ? : 64 mapping in cuvs_wrapper.cu and the reloption default in
     * pg_cuvs.c. Reload/extend/compact paths that lack the per-index degree pass
     * 64 (the default); a non-default-degree index reloaded after a daemon
     * restart is estimated at 64 (graph_degree is not persisted in .tids/.shards). */
    /* I3 (C3, CK-30): the shared estimate rounds dim up to the 4-float stride
     * the wrapper allocates; equal to n*(dim*4 + gd*4) when dim % 4 == 0. */
    return (size_t) cuvs_admission_estimate_final_bytes(n_vecs, dim, graph_degree);
}

/* CAGRA build admission value (C3, capped per kNN algorithm by ADR-091):
 * N = final + min(ceil(final x rho / 1000), cap(build_algo)); see
 * cuvs_admission_cagra_build_needed_bytes(). Use it for admission,
 * reservation, release and GPU choice of a CAGRA build; residency uses final.
 * build_algo is CUVS_CAGRA_BUILD_* (AUTO when the caller has none). */
static size_t
admission_needed_bytes(size_t final, int64_t n, int dim, uint32_t build_algo)
{
    return (size_t) cuvs_admission_cagra_build_needed_bytes(final, n, dim, build_algo,
                                                            g_scratch_permille,
                                                            g_scratch_cap_permille,
                                                            (uint64_t) g_scratch_cap_mb << 20);
}

static size_t
total_vram_used(int device_id)
{
    size_t total = 0;
    for (int i = 0; i < g_n_indexes; i++)
    {
        IndexEntry *e = &g_indexes[i];
        if (!e->valid)
            continue;
        if (e->shard_count >= 2)
        {
            /* Sharded: sum only the shards resident on this device. Include the
             * per-shard resident BF index (Phase 3L): it is freed on eviction
             * (free_index_shards) so it must be accounted, else eviction
             * over-commits VRAM. */
            for (int s = 0; s < e->shard_count; s++)
                if (e->shards[s].valid &&
                    e->shards[s].gpu_device_id == (uint32_t)device_id)
                    total += e->shards[s].vram_bytes
                           + e->shards[s].bf_vram_bytes;
            /* the delta cache of a sharded index lives on shard 0's GPU (delta_gpu_of) and was not counted anywhere. */
            if (delta_gpu_of(e) == (uint32_t)device_id)
                total += e->delta_vram_bytes;
        }
        else if (e->gpu_device_id == (uint32_t)device_id)
        {
            /* Include the resident main BF index (Phase 3L). NOT ivfpq_vram_bytes:
             * an IVF-PQ entry sets both vram_bytes and ivfpq_vram_bytes to the
             * same `needed`, so counting the latter would double-count. */
            total += e->vram_bytes + e->delta_vram_bytes + e->main_bf_vram_bytes;
        }
    }
    /* ADR-070 Bug #2: include VRAM reserved by in-flight builds on this device
     * (released the mutex for the GPU build; not yet in g_indexes). */
    if (device_id >= 0 && device_id < CUVS_MAX_GPUS)
    {
        total += g_pending_build_vram[device_id] + g_page_graph_bytes[device_id];
#ifdef CUVS_PAGE_OVERLAY_GPU
        total += g_page_gpu_live[device_id];
#endif
    }
    return total;
}

/* All admission callers hold g_index_mutex. Include unallocated build claims
 * for cache/transient-BF admissions as well as ensure_vram(). The wrapper's
 * physical/pool counters alone cannot account for these reservations. */
static size_t
gpu_free_vram_bytes(int device_id)
{
    size_t available = cuvs_vram_free_bytes_on(device_id);
    size_t pending = g_rmm_pool_limits[device_id] > 0
        ? g_pending_rmm_build_vram[device_id] : 0;
    bool page_claim = g_page_bf_claim[device_id] != 0;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    page_claim = page_claim || g_fold_claim[device_id] != 0;
#endif
    if (g_rmm_pool_limits[device_id] == 0 && page_claim)
        pending = g_pending_build_vram[device_id];
    return pending < available ? available - pending : 0;
}

/* Phase 3E: return the allowed GPU index (in g_allowed_gpus) for a device_id,
 * or the device_id itself if no restriction is configured. */
static int
is_gpu_allowed(int device_id)
{
    if (g_n_allowed_gpus == 0)
        return 1;
    for (int i = 0; i < g_n_allowed_gpus; i++)
        if (g_allowed_gpus[i] == device_id)
            return 1;
    return 0;
}

static int
n_usable_gpus(void)
{
    return (g_n_allowed_gpus > 0) ? g_n_allowed_gpus : g_n_gpus;
}

static int
usable_gpu(int i)
{
    return (g_n_allowed_gpus > 0) ? g_allowed_gpus[i] : i;
}

/* ----------------------------------------------------------------
 * I3 admission (v6 r18 C3, C5, ADR-086): rejection reasons, err_out fields
 * and the [admit] / [release] / [build_oom] log lines. All helpers below run
 * with g_index_mutex held, like the admission callers.
 * ---------------------------------------------------------------- */
static uint64_t
admission_mono_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t) t.tv_sec * 1000000u + (uint64_t) t.tv_nsec / 1000u;
}

static size_t entry_bytes_on(const IndexEntry *e, int device_id);

/* Bytes an entry holds on `dev`, in total_vram_used() terms (the same function, not a copy of its terms). */
static size_t
admission_entry_bytes_on(const IndexEntry *e, int dev)
{
    return e->valid ? entry_bytes_on(e, dev) : 0;
}

static size_t
admission_same_resident(uint32_t db, uint32_t idx, int dev)
{
    for (int i = 0; i < g_n_indexes; i++)
        if (g_indexes[i].db_oid == db && g_indexes[i].index_oid == idx)
            return admission_entry_bytes_on(&g_indexes[i], dev);
    return 0;
}

/* Resident total and count on `dev`, without in-flight build reservations. */
static void
admission_resident(int dev, size_t *bytes, uint32_t *count)
{
    *bytes = 0;
    *count = 0;
    for (int i = 0; i < g_n_indexes; i++)
    {
        size_t b = admission_entry_bytes_on(&g_indexes[i], dev);
        if (b > 0)
        {
            *bytes += b;
            (*count)++;
        }
    }
}

/* Single-build limit on `dev`: min(logical budget, pool quota), 0 = none. */
static size_t
admission_limit(int dev)
{
    size_t budget = g_max_vram_per_gpu[dev];
    size_t quota = g_rmm_pool_limits[dev];
    if (quota > 0 && (budget == 0 || quota < budget))
        return quota;
    return budget;
}

typedef struct AdmissionCacheTotals {
    uint64_t lru, eligible, pinned, busy, reclaimable;
    uint32_t lru_count, pinned_count, busy_count;
} AdmissionCacheTotals;
static void admission_cache_totals(int dev, AdmissionCacheTotals *out);

/* Resident candidates: oldest first, excluding pinned and in-use entries. */
static void
admission_candidates(int dev, CuvsAdmissionFields *f)
{
    int    picked[CUVS_ADMISSION_MAX_CANDIDATES];
    time_t now = time(NULL);

    f->n_cand = 0;
    while (f->n_cand < CUVS_ADMISSION_MAX_CANDIDATES)
    {
        int best = -1;
        for (int i = 0; i < g_n_indexes; i++)
        {
            const IndexEntry *e = &g_indexes[i];
            int dup = 0;
            if (admission_entry_bytes_on(e, dev) == 0 ||
                e->pinned || e->inflight > 0)
                continue;
            for (uint32_t k = 0; k < f->n_cand; k++)
                dup |= picked[k] == i;
            if (!dup && (best < 0 || e->last_search < g_indexes[best].last_search))
                best = i;
        }
        if (best < 0)
            break;
        {
            const IndexEntry *e = &g_indexes[best];
            CuvsAdmissionCandidate *c = &f->cand[f->n_cand];
            c->db_oid = e->db_oid;
            c->index_oid = e->index_oid;
            c->mib = cuvs_admission_mib(admission_entry_bytes_on(e, dev));
            if (e->last_search == 0)
                c->idle_s = CUVS_ADMISSION_IDLE_NEVER;
            else
            {
                double idle = difftime(now, e->last_search);
                c->idle_s = idle <= 0 ? 0
                          : idle >= (double) CUVS_ADMISSION_SCALAR_MAX
                            ? (int32_t) CUVS_ADMISSION_SCALAR_MAX : (int32_t) idle;
            }
            picked[f->n_cand++] = best;
        }
    }
}

/* Fill the C5 per-reason fields from the current B cache policy. */
static void
admission_fill(CuvsAdmissionFields *f, CuvsAdmissionReason reason, size_t needed,
               int dev)
{
    size_t   res_bytes = 0;
    uint32_t res_n = 0;

    memset(f, 0, sizeof(*f));
    f->reason = reason;
    f->n = cuvs_admission_mib(needed);
    f->present = CUVS_ADM_F_N;
    switch (reason)
    {
        case CUVS_ADMISSION_AR0:
        {
            size_t limit = 0;
            if (dev >= 0)
                limit = admission_limit(dev);
            else
                for (int i = 0; i < n_usable_gpus(); i++)
                {
                    size_t l = admission_limit(usable_gpu(i));
                    if (l > limit)
                        limit = l;
                }
            f->q = cuvs_admission_mib(limit);
            f->present |= CUVS_ADM_F_Q;
            break;
        }
        case CUVS_ADMISSION_AR1:
        case CUVS_ADMISSION_AR2:
        {
            size_t quota = g_rmm_pool_limits[dev] > 0 ? g_rmm_pool_limits[dev]
                                                      : g_max_vram_per_gpu[dev];
            f->q = cuvs_admission_mib(quota);
            f->p = cuvs_admission_mib(g_pending_rmm_build_vram[dev]);
            f->f = cuvs_admission_mib(gpu_free_vram_bytes(dev));
            f->present |= CUVS_ADM_F_Q | CUVS_ADM_F_P | CUVS_ADM_F_F;
            break;
        }
        case CUVS_ADMISSION_AR3:
        case CUVS_ADMISSION_AR4:
        case CUVS_ADMISSION_AR5:
            admission_resident(dev, &res_bytes, &res_n);
            f->f = cuvs_admission_mib(gpu_free_vram_bytes(dev));
            f->h_mib = cuvs_admission_mib(res_bytes);
            f->h_cnt = cuvs_admission_count(res_n);
            f->present |= CUVS_ADM_F_F | CUVS_ADM_F_H | CUVS_ADM_F_E | CUVS_ADM_F_K |
                          CUVS_ADM_F_R;
            {
                AdmissionCacheTotals totals;
                uint64_t budget = admission_limit(dev);
                uint64_t cap = budget / 100 * g_reclaim.f_cap_pct +
                    (budget % 100) * g_reclaim.f_cap_pct / 100;
                uint64_t floor = budget / 100 * g_reclaim.floor_pct +
                    (budget % 100) * g_reclaim.floor_pct / 100;
                admission_cache_totals(dev, &totals);
                f->e_mib = cuvs_admission_mib(totals.lru);
                f->e_cnt = cuvs_admission_count(totals.lru_count);
                f->k_mib = cuvs_admission_mib(totals.pinned);
                f->k_cnt = cuvs_admission_count(totals.pinned_count);
                f->r = cuvs_reclaim_wait_hint(g_reclaim.mode,
                    gpu_free_vram_bytes(dev), totals.reclaimable, needed,
                    cap, res_bytes, floor);
                if (reason == CUVS_ADMISSION_AR5)
                {
                    f->present &= ~CUVS_ADM_F_H;
                    f->present |= CUVS_ADM_F_S;
                }
            }
            admission_candidates(dev, f);
            break;
        case CUVS_ADMISSION_OOM:
            admission_resident(dev, &res_bytes, &res_n);
            f->f = cuvs_admission_mib(gpu_free_vram_bytes(dev));
            f->h_mib = cuvs_admission_mib(res_bytes);
            f->h_cnt = cuvs_admission_count(res_n);
            f->present |= CUVS_ADM_F_F | CUVS_ADM_F_H;
            break;
        default:   /* ATT and the I3-B/I4 reasons carry n only here */
            break;
    }
}

static void
admission_workspace_fields(CuvsAdmissionFields *f,
                           const CuvsAdmissionWorkspaceInput *ws)
{
    if (f->reason == CUVS_ADMISSION_AR6 || f->reason == CUVS_ADMISSION_AR7)
    {
        char raw[CUVS_ADMISSION_ERR_OUT_BYTES];
        CuvsAdmissionFields decoded;
        int n = cuvs_lw_reject_fields(ws, f->reason, raw, sizeof(raw));
        if (n >= 0 && (size_t)n < sizeof(raw) &&
            cuvs_admission_decode(raw, (size_t)n + 1, &decoded) == 0)
            *f = decoded;
    }
}

/* Last search-path reload rejection on this thread (reason NONE when the
 * last load_index failed for another cause or succeeded). */
static __thread CuvsAdmissionFields t_reload_rej;
/* LOAD shares the cache policy for search and manual operations, but C8
 * emits successful admission lines only for the explicit manual operation. */
static __thread int t_manual_loading;
static const char *
admission_load_path(CuvsRequester rq)
{
    if (rq == CUVS_RQ_LOAD_STARTUP) return "startup";
    if (rq == CUVS_RQ_LOAD_WARMUP) return "warmup";
    return t_manual_loading ? "load" : "reload";
}

typedef struct AdmitLine {
    const char *op, *path, *algo;
    const char *shape;           /* cuvs_build_shape_class(); NULL = na */
    int         gpu;
    uint32_t    db, idx, dim, gd, igd;
    uint32_t    knn;             /* CUVS_CAGRA_BUILD_* the build runs (ADR-092); 0 = AUTO */
    int64_t     n;
    size_t      final, needed;
    size_t      pending_before;
    uint64_t    evictions_before, self_res;
    uint64_t    used_before, build_started_us, build_finished_us;
    AdmissionCacheTotals cache;
    int         cache_valid;
    CuvsAdmissionWorkspaceInput workspace;
    int         workspace_valid;
    /* ADR-089 AR8 inputs, set by ensure_vram for a CAGRA build. */
    int         pool_valid;
    uint64_t    pool_need, pool_headroom, pool_pending, pool_used;
    /* Last evaluation's pool shortfall (0 = the pool fits) and whether it
     * was the largest of the three shortfalls make_room was asked for. */
    uint64_t    pool_short;
    int         pool_bound;
} AdmitLine;

/* AR8 err_out subset: n = N_m, q = pool quota, p = pending, o = pool used
 * (read again after an eviction), d = headroom (ADR-089). An AR5 decided by
 * the pool shortfall keeps the AR5 fields but r = 0: background reclaim
 * targets the logical budget, not the pool, so no wait hint. Other reasons
 * are left as filled. */
static void
admission_pool_fields(CuvsAdmissionFields *f, const AdmitLine *a, int dev)
{
    if (f->reason == CUVS_ADMISSION_AR5 && a->pool_valid && a->pool_bound)
        f->r = 0;
    if (f->reason != CUVS_ADMISSION_AR8 || !a->pool_valid)
        return;
    f->n = cuvs_admission_mib(a->pool_need);
    f->q = cuvs_admission_mib(g_rmm_pool_limits[dev]);
    f->p = cuvs_admission_mib(a->pool_pending);
    f->d = cuvs_admission_mib(a->pool_headroom);
    f->o = cuvs_admission_mib(a->pool_used);
    f->present = CUVS_ADM_F_N | CUVS_ADM_F_Q | CUVS_ADM_F_P | CUVS_ADM_F_D | CUVS_ADM_F_O;
}

/* ---- I3-E observation (C8): rejection counters and in-flight builds ----
 * Every variable here is read and written under g_index_mutex. Counters are
 * cumulative and never reset by a read (C8); only a daemon restart clears
 * them. */
static uint64_t g_rejects[CUVS_MAX_GPUS][CUVS_I3E_N_REJECT_REASONS];
static uint64_t g_rejects_no_gpu[CUVS_I3E_N_REJECT_REASONS];
static int      g_last_reject_reason1[CUVS_MAX_GPUS];   /* reason + 1; 0 = none */
static time_t   g_last_reject_at[CUVS_MAX_GPUS];
static CuvsBuildStatusRow g_builds[CUVS_MAX_ACTIVE_BUILDS];
static int      g_builds_used[CUVS_MAX_ACTIVE_BUILDS];
static uint64_t g_builds_unlisted;

/* One count per emitted [admit] rejection (log_admit), never in
 * admission_fill, which also formats replies and rechecks. */
static void
observe_reject(int dev, CuvsAdmissionReason reason)
{
    if ((int)reason < (int)CUVS_ADMISSION_AR0 || (int)reason > (int)CUVS_ADMISSION_AR8)
        return;
    if (dev < 0 || dev >= CUVS_MAX_GPUS)
    {
        g_rejects_no_gpu[reason]++;
        return;
    }
    g_rejects[dev][reason]++;
    g_last_reject_reason1[dev] = (int)reason + 1;
    g_last_reject_at[dev] = time(NULL);
}

/* Registers an admitted unlocked CAGRA build in the critical section that
 * reserves its N (reserve_build_vram). The row copies the AdmitLine, so it
 * outlives the builder's stack frame. Returns the slot, or -1 when the table
 * is full (the build runs unlisted and builds_unlisted counts it). */
static int
build_status_register(const AdmitLine *a, uint32_t policy, uint64_t lw_ub)
{
    struct timespec ts;
    for (int slot = 0; slot < CUVS_MAX_ACTIVE_BUILDS; slot++)
    {
        CuvsBuildStatusRow *r = &g_builds[slot];
        if (g_builds_used[slot])
            continue;
        memset(r, 0, sizeof(*r));
        clock_gettime(CLOCK_REALTIME, &ts);
        r->gpu = a->gpu;
        r->db_oid = a->db;
        r->index_oid = a->idx;
        r->dim = a->dim;
        r->n = a->n;
        r->started_at_us = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
        r->final_bytes = a->final;
        r->scratch_bytes = a->needed > a->final ? a->needed - a->final : 0;
        r->reserved_n_bytes = a->needed;
        r->lw_ub_bytes = lw_ub;
        r->lw_ub_valid = (uint32_t)(a->workspace_valid != 0);
        r->policy = policy;
        snprintf(r->algo, sizeof(r->algo), "%s", a->algo ? a->algo : "");
        snprintf(r->path, sizeof(r->path), "%s", a->path ? a->path : "");
        snprintf(r->phase, sizeof(r->phase), "%s", "building");
        g_builds_used[slot] = 1;
        return slot;
    }
    g_builds_unlisted++;
    return -1;
}

/* In the critical section that releases the build's N (release_build_vram). */
static void
build_status_unregister(int slot)
{
    if (slot >= 0 && slot < CUVS_MAX_ACTIVE_BUILDS)
        g_builds_used[slot] = 0;
}

/* Pool status append (I3-E). Takes g_index_mutex for one snapshot. */
static void
i3e_fill_pool_status(CuvsRmmPoolStatus *status)
{
    pthread_mutex_lock(&g_index_mutex);
    status->builds_unlisted = g_builds_unlisted;
    memcpy(status->rejects_no_gpu, g_rejects_no_gpu, sizeof(status->rejects_no_gpu));
    for (int slot = 0; slot < CUVS_MAX_ACTIVE_BUILDS; slot++)
        if (g_builds_used[slot])
            status->builds[status->n_builds++] = g_builds[slot];
    pthread_mutex_unlock(&g_index_mutex);
}

/* B's device meter is observed under g_index_mutex. solo follows C8:
 * at most one in-flight build at the point the line is emitted. */

static void
log_build_begin(AdmitLine *a)
{
    CuvsRmmPoolStats st = {0};
    (void)cuvs_rmm_pool_stats(a->gpu, &st);
    a->used_before = st.used_bytes;
    if (g_pending_build_count[a->gpu] == 0)
        cuvs_rmm_pool_peak_reset(a->gpu);
    a->build_started_us = admission_mono_us();
}

static void
log_build_end(const AdmitLine *a, const CuvsLwBuildStats *lw, int attached,
              const char *outcome)
{
    CuvsRmmPoolStats st = {0};
    uint64_t lw_peak = lw ? lw->lw_peak : 0;
    int managed = a->workspace_valid && a->workspace.managed;
    int spill = lw ? cuvs_lw_spill_flag(managed ? CUVS_LW_OVERFLOW_MANAGED :
                                      CUVS_LW_OVERFLOW_ERROR,
                                      lw->lw_peak, lw->free_at_peak) : 0;
    const char *route = strcmp(a->op, "BUILD_IVFPQ") == 0 ? "ivfpq" :
                        managed ? "cagra_managed" : "cagra";
    (void)cuvs_rmm_pool_stats(a->gpu, &st);
    if (g_rmm_pool_limits[a->gpu] > 0 && g_reclaim.peak_meter)
        LOG_INFO("[build_peak] op=%s gpu=%d db=%u idx=%u final=%zu "
                 "used_before=%llu peak_used=%llu used_after=%llu reserved_after=%llu "
                 "solo=%d outcome=%s lw_peak=%llu spill=%d mono_us=%llu\n",
                 a->op, a->gpu, a->db, a->idx, a->final,
                 (unsigned long long)a->used_before,
                 (unsigned long long)cuvs_rmm_pool_peak_bytes(a->gpu),
                 (unsigned long long)st.used_bytes, (unsigned long long)st.reserved_bytes,
                 g_pending_build_count[a->gpu] <= 1,
                 outcome, (unsigned long long)lw_peak, spill,
                 (unsigned long long)admission_mono_us());
    LOG_INFO("[build_result] op=%s gpu=%d db=%u idx=%u algo=%s n=%lld dim=%u "
             "gd=%u igd=%u dataset_attached=%d route=%s build_ms=%.3f outcome=%s "
             "self_replace=%d unloaded=%llu mono_us=%llu\n",
             a->op, a->gpu, a->db, a->idx, a->algo, (long long)a->n, a->dim,
             a->gd, a->igd, attached, route,
             (double)(a->build_finished_us - a->build_started_us) / 1000.0,
             outcome, a->self_res > 0, (unsigned long long)a->self_res,
             (unsigned long long)admission_mono_us());
}

/* [admit] with the 41 v6 fields in schema order. I3-A tip: the I3-B/I4
 * fields consume B cache and I4 workspace observations. auto_probe remains
 * na (the v5 rule's "not implementable" value). */
static void
log_admit(const AdmitLine *a, CuvsAdmissionReason reason)
{
    int      dev = a->gpu;
    size_t   budget = 0, quota = 0, limit = 0, pending_after = 0;
    size_t   headroom_raw = 0, free_net = 0, logical_used = 0, res_bytes = 0;
    uint32_t res_n = 0;
    uint64_t pool_used = 0, reserved = 0, phys_free = 0;
    AdmissionCacheTotals totals = {0};
    int cagra = strcmp(a->op, "BUILD") == 0 && strcmp(a->path, "sharded") != 0;
    const char *policy = cagra ? cuvs_lw_overflow_name(g_cagra_build_overflow) : "na";
    const char *overcommit = cagra ? (g_managed_overcommit ? "on" : "off") : "na";
    uint64_t lw_ub = 0, lw_pending = 0, host_guard = 0;
    char shape[96];
    snprintf(shape, sizeof(shape), "%s%s", a->shape ? a->shape : "na",
             cagra && g_cagra_build_overflow == CUVS_LW_OVERFLOW_MANAGED &&
             !cuvs_lw_shape_checked(a->n, a->dim, a->igd) ? "+lw_extrapolated" : "");
    size_t   scratch = a->needed > a->final ? a->needed - a->final : 0;

    if (dev >= 0)
    {
        CuvsRmmPoolStats st;
        budget = g_max_vram_per_gpu[dev];
        quota = g_rmm_pool_limits[dev];
        limit = admission_limit(dev);
        pending_after = g_pending_rmm_build_vram[dev];
        headroom_raw = cuvs_vram_free_bytes_on(dev);
        free_net = gpu_free_vram_bytes(dev);
        logical_used = total_vram_used(dev);
        admission_resident(dev, &res_bytes, &res_n);
        if (a->cache_valid)
            totals = a->cache;
        else
            admission_cache_totals(dev, &totals);
        phys_free = cuvs_vram_physical_free_bytes_on(dev);
        if (quota > 0 && cuvs_rmm_pool_stats(dev, &st) == 0)
        {
            pool_used = st.used_bytes;
            reserved = st.reserved_bytes;
        }
    }
    if (dev < 0)
        for (int i = 0; i < n_usable_gpus(); i++)
        {
            int candidate = usable_gpu(i);
            size_t candidate_limit = admission_limit(candidate);
            if (candidate_limit > limit)
            {
                limit = candidate_limit;
                budget = g_max_vram_per_gpu[candidate];
                quota = g_rmm_pool_limits[candidate];
            }
        }
    if (a->workspace_valid)
    {
        reserved = a->workspace.reserved;
        pool_used = a->workspace.pool_used;
        phys_free = a->workspace.phys_free;
        lw_ub = a->workspace.lw_ub;
        lw_pending = a->workspace.lw_pending;
        host_guard = a->workspace.host_guard;
    }
    LOG_INFO("[admit] op=%s path=%s gpu=%d db=%u idx=%u algo=%s shape_class=%s "
             "auto_probe=na n=%lld dim=%u gd=%u igd=%u final=%zu scratch=%zu needed=%zu "
             "limit=%zu budget=%zu pending_before=%zu pending_after=%zu quota=%zu "
             "headroom_raw=%zu free_net=%zu pool_used=%llu logical_used=%zu evicted=%d "
             "verdict=%s reason=%s res_bytes=%zu res_n=%u lru_free=%llu elig_free=%llu "
             "pin_bytes=%llu policy=%s overcommit=%s reserved=%llu phys_free=%llu lw_ub=%llu "
             "lw_pending=%llu host_guard=%llu self_res=%llu mono_us=%llu "
             "pool_need=%llu headroom=%llu pool_quota=%zu pending=%llu\n",
             a->op, a->path, dev, a->db, a->idx, a->algo, shape,
             (long long) a->n, a->dim,
             a->gd, a->igd, a->final, scratch, a->needed, limit, budget,
             a->pending_before, pending_after, quota, headroom_raw, free_net,
             (unsigned long long) pool_used, logical_used, dev < 0 ? 0 : (int)(g_cache_evictions[dev] - a->evictions_before),
             reason == CUVS_ADMISSION_NONE ? "admit" : "reject",
             reason == CUVS_ADMISSION_NONE ? "none" : cuvs_admission_reason_name(reason),
             res_bytes, res_n, (unsigned long long)totals.lru,
             (unsigned long long)totals.eligible, (unsigned long long)totals.pinned,
             policy, overcommit, (unsigned long long)reserved,
             (unsigned long long)phys_free, (unsigned long long)lw_ub,
             (unsigned long long)lw_pending, (unsigned long long)host_guard,
             (unsigned long long)a->self_res, (unsigned long long)admission_mono_us(),
             (unsigned long long)(a->pool_valid ? a->pool_need : 0),
             (unsigned long long)(a->pool_valid ? a->pool_headroom : 0), quota,
             (unsigned long long)(a->pool_valid ? a->pool_pending : 0));
    if (reason != CUVS_ADMISSION_NONE)
        observe_reject(dev, reason);   /* I3-E: one count per emitted rejection */
    if (a->shape && strcmp(a->shape, "extrapolated") == 0)
        LOG_WARN("scratch model unvalidated: n=%lld dim=%u gd=%u igd=%u algo=%s\n",
                 (long long) a->n, a->dim, a->gd, a->igd, a->algo);
}

/* Pick the GPU with the most VRAM headroom for a new index of `needed` bytes.
 * Returns device_id or -1 if no device can fit even in principle (needed >
 * budget). Does NOT reject based on current usage -- ensure_vram handles
 * eviction to make room. */
static int
pick_gpu_for_index(size_t needed)
{
    int best = -1;
    size_t best_headroom = 0;
    int n = n_usable_gpus();
    for (int i = 0; i < n; i++)
    {
        int dev = usable_gpu(i);
        size_t budget = g_max_vram_per_gpu[dev];
        if (g_rmm_pool_limits[dev] > 0 &&
            (budget == 0 || g_rmm_pool_limits[dev] < budget))
            budget = g_rmm_pool_limits[dev];
        if (budget > 0 && needed > budget)
            continue;
        size_t used = total_vram_used(dev);
        size_t headroom = budget > 0 ? (budget > used ? budget - used : 0)
                                    : gpu_free_vram_bytes(dev);
        if (best < 0 || headroom > best_headroom) {
            best_headroom = headroom;
            best = dev;
        }
    }
    return best;
}

/* ----------------------------------------------------------------
 * Index persistence helpers
 * ---------------------------------------------------------------- */
static void
index_file_path(char *out, size_t outlen,
                const char *dir, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.cagra", dir, db_oid, index_oid);
}

static void
tids_file_path(char *out, size_t outlen,
               const char *dir, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.tids", dir, db_oid, index_oid);
}

/* Phase 3I-1: CPU HNSW fallback sidecar. */
static void
hnsw_file_path(char *out, size_t outlen,
               const char *dir, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.hnsw", dir, db_oid, index_oid);
}

/* Invalidation is durable before the GPU graph can change. Keep the invalid
 * record so a sync failure can be retried before accepting another EXTEND. */
static int
invalidate_hnsw_source(const char *dir, uint32_t db, uint32_t index)
{
    char path[576];
    uint32_t zero = 0;
    int fd;
    int rc;

    snprintf(path, sizeof(path), "%s/%u_%u.hnsw%s", dir, db, index,
             CUVS_HNSW_SOURCE_SUFFIX);
    fd = open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    rc = (pwrite(fd, &zero, sizeof(zero), 0) == sizeof(zero)) ? fsync(fd) : -1;
    close(fd);
    return rc;
}

/* The pair file naming the .tids and .cagra that belong together (format in cuvs_util.h). */
static void
pair_file_path(char *out, size_t outlen,
               const char *dir, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.pair", dir, db_oid, index_oid);
}

/* 3P: IVF-PQ serialized index. */
static void
ivfpq_file_path(char *out, size_t outlen,
                const char *dir, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.ivfpq", dir, db_oid, index_oid);
}

/* Sidecar marking an index stale; persists staleness across daemon restarts. */
static void
stale_file_path(char *out, size_t outlen,
                const char *dir, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.stale", dir, db_oid, index_oid);
}

/* Phase 3F: manifest sidecar marking a logical index as sharded; the commit
 * marker for a sharded build (renamed last). */
static void
shards_manifest_path(char *out, size_t outlen,
                     const char *dir, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.shards", dir, db_oid, index_oid);
}

/* Phase 3F: per-shard CAGRA artifact, e.g. "<db>_<idx>.s000.cagra". */
static void
shard_cagra_path(char *out, size_t outlen,
                 const char *dir, uint32_t db_oid, uint32_t index_oid,
                 uint32_t shard_id)
{
    snprintf(out, outlen, "%s/%u_%u.s%03u.cagra", dir, db_oid, index_oid, shard_id);
}

/* Pending-insert delta sidecar (Phase 3B); written by the PG backend, replayed
 * here into a resident GPU brute-force cache. */
static void
delta_file_path(char *out, size_t outlen,
                const char *dir, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.delta", dir, db_oid, index_oid);
}

typedef struct ExtraSearchRoot {
    int fd;
    struct stat identity;
    char path[32];
} ExtraSearchRoot;

/* Keep the directory behind SDK pathname I/O stable across renames. When
 * descriptor paths are unavailable the ordinary path can still run. */
static bool
extra_search_open_root(const char *dir, ExtraSearchRoot *root)
{
    struct stat st;
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (fd < 0)
        return false;
    snprintf(root->path, sizeof(root->path), "/proc/self/fd/%d", fd);
    if (fstat(fd, &root->identity) != 0 || stat(root->path, &st) != 0 ||
        st.st_dev != root->identity.st_dev || st.st_ino != root->identity.st_ino)
    {
        close(fd);
        return false;
    }
    root->fd = fd;
    return true;
}

static void
extra_search_attest_directory(IndexEntry *e, const ExtraSearchRoot *root)
{
    if (!root)
        return;
    e->extra_search_dir_dev = root->identity.st_dev;
    e->extra_search_dir_ino = root->identity.st_ino;
    e->extra_search_default_dir = 1;
}

static const char *
extra_search_build_dir(const CuvsCmdFrame *cmd, const char *dir, ExtraSearchRoot *root)
{
    if (cmd->op == CUVS_OP_BUILD && cmd->metric == CUVS_METRIC_L2 &&
        strcmp(dir, g_index_dir) == 0 && extra_search_open_root(dir, root))
        return root->path;
    return dir;
}

/* The held FD anchors I/O. BUILD can only publish a resident entry when
 * the configured path also names that directory at the commit boundary. */
static bool
extra_search_build_root_matches(const ExtraSearchRoot *root, const char *dir)
{
    struct stat st;

    return !root ||
           (lstat(dir, &st) == 0 && S_ISDIR(st.st_mode) &&
            st.st_dev == root->identity.st_dev && st.st_ino == root->identity.st_ino);
}

/* LOAD attests only files opened directly in the held directory. Follow
 * symlinks only on the ordinary, unattested fallback path. */
static int
extra_search_open_base_file(int root_fd, const char *name)
{
    struct stat st;
    int fd = openat(root_fd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

    if (fd >= 0 && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)))
    {
        close(fd);
        fd = -1;
    }
    return fd;
}

/* Phase 3L: raw vector matrix sidecar for GPU brute-force search; written at
 * build time alongside `.cagra`/`.tids`, loaded into a resident CuvsBfIndex. */
static void
vectors_file_path(char *out, size_t outlen,
                  const char *dir, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.vectors", dir, db_oid, index_oid);
}

/* Phase 3C: heap compatibility sidecar; written by the extension at build time.
 * Format: "<relfilenode> <table_oid>\n" */
static void
relfilenode_file_path(char *out, size_t outlen,
                      const char *dir, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.relfilenode", dir, db_oid, index_oid);
}

/* the artifacts that make load_index take one kind of index, as one table. A build of one kind removes, in the directory it saved
 * to, the artifacts of the other kinds an earlier build of the same OID may have left, and the .stale marker; DROP removes everything
 * by prefix instead (drop_unlink_index_files). Each build used to keep its own list, and the lists had drifted: an IVF-PQ build left
 * .shards (the next load tried the sharded path first), a sharded build left .ivfpq and .hnsw, a flat build left the .sNNN graphs,
 * and no build removed an old .hnsw (a CAGRA build replaces it only when it writes one), which a cpu_hnsw search would load.
 *
 *   build            removes
 *   CAGRA            .stale, .shards + every .sNNN.cagra, .ivfpq, .hnsw (a new .hnsw is written after, when asked for)
 *   sharded (sc)     .stale, .cagra, .sNNN.cagra from sc up (the new manifest stays), .ivfpq, .hnsw
 *   flat             .stale, .cagra, .shards + every .sNNN.cagra, .ivfpq, .hnsw
 *   IVF-PQ           .stale, .cagra, .shards + every .sNNN.cagra, .hnsw
 */
#define ART_STALE   0x01u
#define ART_CAGRA   0x02u
#define ART_SHARDS  0x04u   /* the manifest when shards_from == 0, and the .sNNN.cagra graphs from shards_from up */
#define ART_IVFPQ   0x08u
#define ART_HNSW    0x10u
#define ART_REMOVED_BY_BUILD_CAGRA   (ART_STALE | ART_SHARDS | ART_IVFPQ | ART_HNSW)
#define ART_REMOVED_BY_BUILD_SHARDED (ART_STALE | ART_CAGRA | ART_SHARDS | ART_IVFPQ | ART_HNSW)
#define ART_REMOVED_BY_BUILD_FLAT    (ART_STALE | ART_CAGRA | ART_SHARDS | ART_IVFPQ | ART_HNSW)
#define ART_REMOVED_BY_BUILD_IVFPQ   (ART_STALE | ART_CAGRA | ART_SHARDS | ART_HNSW)
static void
remove_other_kind_artifacts(const char *dir, uint32_t db, uint32_t idx, unsigned what, uint32_t shards_from)
{
    char p[512];
    if (what & ART_STALE)  { stale_file_path(p, sizeof(p), dir, db, idx); unlink(p); }
    if (what & ART_SHARDS)
    {
        /* The manifest first, so a reload can never take the sharded path with graphs half gone. */
        if (shards_from == 0) { shards_manifest_path(p, sizeof(p), dir, db, idx); unlink(p); }
        for (uint32_t s = shards_from; s < CUVS_SHARDS_MAX; s++)
        {
            shard_cagra_path(p, sizeof(p), dir, db, idx, s);
            if (unlink(p) != 0)
                break;   /* contiguous ids: first miss => no more shards */
        }
    }
    if (what & ART_CAGRA)
    {
        index_file_path(p, sizeof(p), dir, db, idx);
        unlink(p);
        pair_file_path(p, sizeof(p), dir, db, idx);
        unlink(p);
        snprintf(p, sizeof(p), "%s/%u_%u.xlog", dir, db, idx);
        unlink(p);
        snprintf(p, sizeof(p), "%s/%u_%u.absorbed", dir, db, idx);
        unlink(p);
    }
    if (what & ART_IVFPQ)  { ivfpq_file_path(p, sizeof(p), dir, db, idx); unlink(p); }
    if (what & ART_HNSW)
    {
        hnsw_file_path(p, sizeof(p), dir, db, idx);
        unlink(p);
        snprintf(p, sizeof(p), "%s/%u_%u.hnsw%s", dir, db, idx, CUVS_HNSW_SOURCE_SUFFIX);
        unlink(p);
    }
}

static int
read_relfilenode_sidecar(const char *dir, uint32_t db_oid, uint32_t index_oid,
                         uint32_t *rfn_out, uint32_t *table_oid_out)
{
    char path[512];
    relfilenode_file_path(path, sizeof(path), dir, db_oid, index_oid);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int ok = (fscanf(f, "%u %u", rfn_out, table_oid_out) == 2);
    fclose(f);
    return ok ? 0 : -1;
}

/* what the .relfilenode record on disk says the build was made for: "<heap relfilenode> <table oid> <index relfilenode> ...".
 * A record of an earlier version has the first two fields only (identity_legacy); a missing or unreadable record leaves 0, which
 * never answers. A record emptied in place ("<heap> <oid> 0 0") has four fields and index 0: it never answers either. */
static void
read_index_identity(const char *dir, uint32_t db_oid, uint32_t index_oid, IndexEntry *e)
{
    char path[512];
    unsigned heap_rfn = 0, table_oid = 0, index_rfn = 0;
    int n;
    FILE *f;

    e->index_rfn = 0;
    e->heap_rfn = 0;
    e->identity_legacy = 0;
    relfilenode_file_path(path, sizeof(path), dir, db_oid, index_oid);
    f = fopen(path, "r");
    if (!f)
        return;
    n = fscanf(f, "%u %u %u", &heap_rfn, &table_oid, &index_rfn);
    fclose(f);
    if (n == 3)
    {
        e->index_rfn = index_rfn;
        e->heap_rfn = heap_rfn;
    }
    else if (n == 2)
    {
        e->heap_rfn = heap_rfn;
        e->identity_legacy = 1;
    }
}

/* a build answers a request only if both name the same index relfilenode. The catalog gives an index a new relfilenode
 * whenever its contents are rebuilt (REINDEX, TRUNCATE, CLUSTER, VACUUM FULL, a rewriting ALTER TABLE) and gives the old one back when
 * that is rolled back, so a build of another heap, or of a rolled-back state, never matches. The heap relfilenode is compared too
 * when strict, for the exports of a build as another index's source (in a rewrite the indexes are rebuilt one by
 * one, and one not rebuilt yet still has its own relfilenode with the new heap), and never otherwise (ALTER TABLE
 * SET TABLESPACE gives the table a new relfilenode with the same rows and TIDs and leaves the indexes alone). A build loaded with a
 * record of an earlier version knows only the heap relfilenode; it answers a request for that heap (the backend accepts such a
 * record by the same rule, cuvs_build_identity). 0 on either side never matches. Caller holds g_index_mutex. */
static int
entry_current_as(IndexEntry *e, const CuvsCmdFrame *cmd, int strict)
{
    /* An entry that knows nothing of its build (the record could not be read at load: a record of an earlier version left 0600 and
     * a daemon of another uid; the backend that accepts such a record makes it readable, cuvs_build_identity): read the record again,
     * only for such an entry and only when the request carries an identity. */
    if (e->heap_rfn == 0 && e->index_rfn == 0 && cmd->heap_relfilenode != 0)
        read_index_identity(g_index_dir, e->db_oid, e->index_oid, e);
    if (e->identity_legacy)
        return cmd->heap_relfilenode != 0 && e->heap_rfn == cmd->heap_relfilenode;
    if (strict && (cmd->heap_relfilenode == 0 || e->heap_rfn != cmd->heap_relfilenode))
        return 0;
    return e->index_rfn != 0 && e->index_rfn == cmd->index_relfilenode;
}
#define entry_current(e, cmd) entry_current_as((e), (cmd), 0)

#define ENTRY_NOT_CURRENT_TEXT "the build does not match the index's current relfilenode (rebuilt, truncated or rolled back since)"

/* 1 when two directory names are the same directory (st_dev and st_ino), so a trailing slash or
 * another spelling of g_index_dir still counts as it. A name that cannot be stat'ed is another one. */
static int
same_dir(const char *a, const char *b)
{
    struct stat sa, sb;

    return stat(a, &sa) == 0 && stat(b, &sb) == 0
           && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

/* ----------------------------------------------------------------
 * Extend journal "<db>_<idx>.xlog" (format in cuvs_util.h). Only the daemon
 * writes it, always in g_index_dir, where save_index and load_index keep the
 * files. VACUUM reads it to see the TIDs of rows no save has written yet.
 * ---------------------------------------------------------------- */
static int pwrite_all(int fd, const void *buf, size_t len, uint64_t off);

static void
xlog_file_path(char *out, size_t outlen,
               const char *dir, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.xlog", dir, db_oid, index_oid);
}

/* Lazily allocate stable publishing state. Caller holds g_index_mutex. */
static int
xlog_start_publishing(IndexEntry *e)
{
    XlogPublish *xlog = calloc(1, sizeof(*xlog));
    int rc;

    if (!xlog)
        return -1;
    rc = pthread_mutex_init(&xlog->mutex, NULL);
    if (rc != 0)
    {
        free(xlog);
        errno = rc;
        return -1;
    }
    xlog->refs        = 1;
    xlog->synced_rows = e->xlog_replayed_synced;
    e->xlog           = xlog;
    return 0;
}

/* The whole journal in memory; NULL with errno (ENOENT when there is none). *len = its size. */
static unsigned char *
xlog_slurp(const char *path, size_t *len)
{
    int            fd = open(path, O_RDONLY);
    struct stat    st;
    unsigned char *buf;
    size_t         got = 0;
    int            e;

    *len = 0;
    if (fd < 0)
        return NULL;
    if (fstat(fd, &st) != 0)
    {
        e = errno;
        close(fd);
        errno = e;
        return NULL;
    }
    buf = malloc((size_t) st.st_size + 1);
    if (!buf)
    {
        close(fd);
        errno = ENOMEM;
        return NULL;
    }
    while (got < (size_t) st.st_size)
    {
        ssize_t r = read(fd, buf + got, (size_t) st.st_size - got);

        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
        {
            e = errno;
            free(buf);
            close(fd);
            errno = e;
            return NULL;
        }
        if (r == 0)
            break;
        got += (size_t) r;
    }
    close(fd);
    *len = got;
    return buf;
}

/* A journal with only its header for the .tids of e, in place of whatever has the name: tmp + fsync +
 * rename + directory fsync, so the name is durable before the first row is acknowledged. */
static int
xlog_create(const IndexEntry *e, const char *path, uint64_t graph_inode)
{
    char           tmp[600];
    CuvsXlogHeader h;
    int            fd, ok, err;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    cuvs_xlog_header_init(&h, e->dim, e->metric, e->xlog_base_n, e->xlog_base_crc, graph_inode);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    (void) fchmod(fd, 0644);        /* VACUUM reads it as another user, like the other sidecars */
    ok = write(fd, &h, sizeof(h)) == (ssize_t) sizeof(h) && fsync(fd) == 0;
    err = errno;
    close(fd);
    if (!ok || rename(tmp, path) != 0)
    {
        err = ok ? errno : err;
        unlink(tmp);
        errno = err ? err : EIO;
        return -1;
    }
    fd = open(g_index_dir, O_RDONLY);
    if (fd < 0)
        return -1;
    ok = fsync(fd) == 0;
    err = errno;
    close(fd);
    errno = err;
    return ok ? 0 : -1;
}

/* Append rows first_item .. first_item + n - 1 to the journal of e (the caller checked that first_item
 * follows its records). Drops a torn tail first; refuses (EIO) a journal whose records are not the ones
 * e counts, so a replay never skips an acknowledged row. Returns an fd for xlog_sync, or -1 with errno.
 * Caller holds g_index_mutex (journal order = graph order). */
static int
xlog_append(IndexEntry *e, uint64_t first_item, int64_t n,
            const uint64_t *tids, const float *vecs)
{
    char            path[512];
    size_t          rb = cuvs_xlog_record_bytes(e->dim);
    CuvsXlogHeader  h;
    struct stat     st;
    off_t           end = (off_t) sizeof(h) + (off_t) e->xlog_rows * (off_t) rb;
    unsigned char  *buf;
    uint64_t        graph_inode = 0;
    int             fd, err;

    /* The durable prefix must fit the on-disk synced_rows field. */
    if (n > (int64_t) UINT32_MAX - e->xlog_rows)
    {
        errno = EOVERFLOW;
        return -1;
    }
    if (!e->xlog && xlog_start_publishing(e) != 0)
        return -1;
    xlog_file_path(path, sizeof(path), g_index_dir, e->db_oid, e->index_oid);
#ifdef CUVS_TEST_HOOKS
    if (cuvs_fault("CUVS_FAULT_XLOG_WRITE"))
    {
        errno = ENOSPC;
        return -1;
    }
#endif
    if (e->xlog_rows == 0)
    {
        char graph[512];

        index_file_path(graph, sizeof(graph), g_index_dir, e->db_oid, e->index_oid);
        if (stat(graph, &st) != 0)
            return -1;
        graph_inode = (uint64_t) st.st_ino;
    }
    fd = open(path, O_RDWR);
    if (fd >= 0 && e->xlog_rows == 0
        && (pread(fd, &h, sizeof(h), 0) != (ssize_t) sizeof(h) || !cuvs_xlog_header_ok(&h)
            || h.base_graph_inode != graph_inode
            || h.base_n_vecs != e->xlog_base_n || h.base_tids_crc32 != e->xlog_base_crc))
    {
        close(fd);                  /* a journal a save absorbed, or another build's: start a new one */
        fd = -1;
        errno = ENOENT;
    }
    if (fd < 0 && errno == ENOENT && e->xlog_rows == 0)
    {
        if (xlog_create(e, path, graph_inode) != 0)
            return -1;
        fd = open(path, O_RDWR);
    }
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) != 0 || st.st_size < end
        || pread(fd, &h, sizeof(h), 0) != (ssize_t) sizeof(h) || !cuvs_xlog_header_ok(&h)
        || h.base_n_vecs != e->xlog_base_n || h.base_tids_crc32 != e->xlog_base_crc
        || h.dim != e->dim || h.metric != e->metric)
    {
        close(fd);
        errno = EIO;
        return -1;
    }
    if (e->xlog_rows > 0)
    {
        uint64_t item, tid, dur;
        unsigned char *last = malloc(rb);
        int ok = last && pread(fd, last, rb, end - (off_t) rb) == (ssize_t) rb
                 && cuvs_xlog_record_decode(last, e->dim, &item, &tid, &dur, NULL) == 0
                 && item + 1 == first_item;

        free(last);
        if (!ok)
        {
            close(fd);
            errno = EIO;
            return -1;
        }
    }
    if (st.st_size != end && ftruncate(fd, end) != 0)
    {
        err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    buf = malloc((size_t) n * rb);
    if (!buf)
    {
        close(fd);
        errno = ENOMEM;
        return -1;
    }
    int64_t synced_rows = __atomic_load_n(&e->xlog->synced_rows, __ATOMIC_ACQUIRE);
    for (int64_t i = 0; i < n; i++)
        cuvs_xlog_record_encode(buf + (size_t) i * rb, e->dim, first_item + (uint64_t) i, tids[i],
                                (uint64_t) synced_rows, vecs + (size_t) i * e->dim);
    for (size_t done = 0, total = (size_t) n * rb; done < total; )
    {
        ssize_t w = pwrite(fd, buf + done, total - done, end + (off_t) done);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
        {
            err = errno ? errno : EIO;
            if (ftruncate(fd, end) != 0)    /* best effort; the next append drops the tail anyway */
                LOG_WARN("xlog: truncating %s after a failed write failed errno=%d\n", path, errno);
            free(buf);
            close(fd);
            errno = err;
            return -1;
        }
        done += (size_t) w;
    }
    free(buf);
    return fd;
}

/* Take back the records an xlog_append just wrote (the graph refused the rows) and close its fd
 * (-1: nothing was appended). A journal that cannot be cut back stops taking rows. Caller holds
 * g_index_mutex. */
static void
xlog_unappend(IndexEntry *e, int fd)
{
    if (fd < 0)
        return;
    if (ftruncate(fd, (off_t) sizeof(CuvsXlogHeader)
                      + (off_t) e->xlog_rows * (off_t) cuvs_xlog_record_bytes(e->dim)) != 0)
    {
        LOG_ERROR("xlog: %u/%u: cannot take back refused rows errno=%d; EXTEND is refused until the "
                  "next save\n", e->db_oid, e->index_oid, errno);
        e->xlog_broken = true;
    }
    close(fd);
}

#ifdef CUVS_TEST_HOOKS
/* Announce arrival at a boundary once per daemon; wait for the test to release it. */
static void
xlog_test_gate(const char *name)
{
    const char *ready = getenv(name);
    char go[512];
    int fd;

    if (!ready || snprintf(go, sizeof(go), "%s.go", ready) >= (int) sizeof(go))
        return;
    fd = open(ready, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return;
    close(fd);
    for (int i = 0; i < 2500; i++)
    {
        if (access(go, F_OK) == 0)
            return;
        usleep(10000);
    }
    LOG_ERROR("xlog: timed out waiting for test gate %s\n", name);
}
#endif

/* Sync the data without holding g_index_mutex. The caller keeps the fd
 * until it has published the count for VACUUM on this same journal inode. */
static int
xlog_sync(int fd)
{
#ifdef CUVS_TEST_HOOKS
    xlog_test_gate("CUVS_TEST_XLOG_BEFORE_SYNC");
    if (cuvs_fault("CUVS_FAULT_XLOG_FSYNC"))
    {
        errno = EIO;
        return -1;
    }
#endif
#ifdef __APPLE__
    return fsync(fd);
#else
    return fdatasync(fd);
#endif
}

/* The count only proves a completed data sync. If power loss drops this write,
 * VACUUM can still treat the tail as unconfirmed even when it can be replayed. */
static int
xlog_write_count(int fd, uint32_t rows)
{
    uint32_t count[] = {rows, cuvs_crc32(&rows, sizeof(rows))};

#ifdef CUVS_TEST_HOOKS
    xlog_test_gate("CUVS_TEST_XLOG_BEFORE_PUBLISH");
    if (cuvs_fault("CUVS_FAULT_XLOG_COUNT_WRITE"))
    {
        errno = EIO;
        return -1;
    }
#endif
    return pwrite_all(fd, count, sizeof(count), offsetof(CuvsXlogHeader, synced_rows));
}

/* The journal no longer continues e: every row is in the files (a save) or a build replaced them.
 * A journal left behind by a crash before this unlink names the old graph inode.
 * tids_crc = body_crc32 of the .tids now on disk for e (0 with base_n 0: no journal). */
static void
xlog_reset(IndexEntry *e, int64_t base_n, uint32_t tids_crc)
{
    char path[512];

    xlog_retire(e);
    xlog_file_path(path, sizeof(path), g_index_dir, e->db_oid, e->index_oid);
    if (unlink(path) != 0 && errno != ENOENT)
        LOG_WARN("xlog: unlink %s failed errno=%d (%s)\n", path, errno, strerror(errno));
    e->xlog_base_n         = base_n;
    e->xlog_base_crc       = tids_crc;
    e->xlog_rows           = 0;
    e->xlog_replayed_synced = 0;
    e->xlog_broken         = false;
}

/* Failed replays of a journal, per index, for the .tids it continues. A replay that fails three times
 * in a row marks the index stale (REINDEX rebuilds it from the heap). Caller holds g_index_mutex. */
#define XLOG_REPLAY_TRIES 3
static struct { uint32_t db_oid, index_oid, tids_crc; int fails; } g_xlog_replay_fails[64];

static int
xlog_replay_failed(uint32_t db_oid, uint32_t index_oid, uint32_t tids_crc)
{
    int free_slot = -1;

    for (int i = 0; i < 64; i++)
    {
        if (g_xlog_replay_fails[i].fails > 0 && g_xlog_replay_fails[i].db_oid == db_oid
            && g_xlog_replay_fails[i].index_oid == index_oid)
        {
            if (g_xlog_replay_fails[i].tids_crc != tids_crc)
            {
                g_xlog_replay_fails[i].tids_crc = tids_crc;
                g_xlog_replay_fails[i].fails = 0;
            }
            return ++g_xlog_replay_fails[i].fails;
        }
        if (g_xlog_replay_fails[i].fails == 0)
            free_slot = i;
    }
    if (free_slot < 0)
        return 1;       /* every slot counts another index: this one is not counted (it stays unloaded) */
    g_xlog_replay_fails[free_slot].db_oid    = db_oid;
    g_xlog_replay_fails[free_slot].index_oid = index_oid;
    g_xlog_replay_fails[free_slot].tids_crc  = tids_crc;
    g_xlog_replay_fails[free_slot].fails     = 1;
    return 1;
}

static void
xlog_replay_done(uint32_t db_oid, uint32_t index_oid)
{
    for (int i = 0; i < 64; i++)
        if (g_xlog_replay_fails[i].db_oid == db_oid && g_xlog_replay_fails[i].index_oid == index_oid)
            g_xlog_replay_fails[i].fails = 0;
}

/* Persist a stale marker for an index (as handle_mark_stale does), so the backend takes the CPU path. */
static void
touch_stale_file(uint32_t db_oid, uint32_t index_oid)
{
    char path[512];
    int  fd;

    stale_file_path(path, sizeof(path), g_index_dir, db_oid, index_oid);
    fd = open(path, O_WRONLY | O_CREAT, 0600);
    if (fd >= 0)
        close(fd);
}

/* The .pair for the .cagra at cagra_path as it is now and a .tids of (n_vecs, tids_crc). -1 when the
 * .cagra cannot be stat'ed. */
static int
pair_describe(const char *cagra_path, int64_t n_vecs, uint32_t tids_crc, CuvsPair *out)
{
    struct stat st;

    if (stat(cagra_path, &st) != 0)
        return -1;
    cuvs_pair_init(out, n_vecs, tids_crc, (uint64_t) st.st_size, (int64_t) st.st_mtim.tv_sec,
                   (int64_t) st.st_mtim.tv_nsec, (uint64_t) st.st_ino);
    return 0;
}

/* Write "<dir>/<db>_<idx>.pair" for the .tids (n_vecs, tids_crc) and the .cagra now in dir: tmp, fsync,
 * rename, directory fsync. Called after both renames and the directory fsync of a save or a build. On
 * failure the previous .pair is removed (it names the files that were replaced), so the index loads
 * unchecked, as one written by an older version. */
static void
pair_write(const char *dir, uint32_t db_oid, uint32_t index_oid, int64_t n_vecs, uint32_t tids_crc)
{
    char     cagra[512], path[512], tmp[576];
    CuvsPair p;
    int      fd, ok = 0;

    index_file_path(cagra, sizeof(cagra), dir, db_oid, index_oid);
    pair_file_path(path, sizeof(path), dir, db_oid, index_oid);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (pair_describe(cagra, n_vecs, tids_crc, &p) == 0
        && (fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644)) >= 0)
    {
        ok = write(fd, &p, sizeof(p)) == (ssize_t) sizeof(p) && fsync(fd) == 0;
        ok &= close(fd) == 0;
        ok = ok && rename(tmp, path) == 0;
    }
    if (!ok)
    {
        LOG_WARN("pg_cuvs_server: %u/%u: writing %s failed errno=%d (%s); the pair is not checked at load\n",
                 db_oid, index_oid, path, errno, strerror(errno));
        unlink(tmp);
        unlink(path);
    }
    fd = open(dir, O_RDONLY);
    if (fd >= 0) { fsync(fd); close(fd); }
}

/* "<g_index_dir>/<db>_<idx>.absorbed": the mark a compaction writes before its save (cuvs_util.h). */
static void
absorbed_file_path(char *out, size_t outlen, uint32_t db_oid, uint32_t index_oid)
{
    snprintf(out, outlen, "%s/%u_%u.absorbed", g_index_dir, db_oid, index_oid);
}

/* Before a compaction's save: write the .absorbed naming the .tids it is about to save (body_crc32
 * new_tids_crc): tmp, fsync, rename, directory fsync. The tombstone is the backend's file and is not
 * written. -1 on any failure. */
static int
absorbed_write(uint32_t db_oid, uint32_t index_oid, uint32_t new_tids_crc)
{
    char         path[512], tmp[576];
    CuvsAbsorbed a;
    int          fd, ok;

    absorbed_file_path(path, sizeof(path), db_oid, index_oid);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    cuvs_absorbed_init(&a, new_tids_crc);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    ok = write(fd, &a, sizeof(a)) == (ssize_t) sizeof(a) && fsync(fd) == 0;
    ok &= close(fd) == 0;
    ok = ok && rename(tmp, path) == 0;
    if (!ok)
    {
        unlink(tmp);
        return -1;
    }
    fd = open(g_index_dir, O_RDONLY);
    if (fd < 0)
        return -1;
    ok = fsync(fd) == 0;
    close(fd);
    return ok ? 0 : -1;
}

/* The tids_body_crc32 the .absorbed names, or 0 when there is none or it cannot be read (no mark). */
static uint32_t
absorbed_read(uint32_t db_oid, uint32_t index_oid)
{
    char          path[512];
    unsigned char buf[sizeof(CuvsAbsorbed) + 1];
    ssize_t       got;
    int           fd;

    absorbed_file_path(path, sizeof(path), db_oid, index_oid);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    got = read(fd, buf, sizeof(buf));
    close(fd);
    return got < 0 ? 0 : cuvs_absorbed_tids_crc(buf, (size_t) got);
}

static void
absorbed_unlink(uint32_t db_oid, uint32_t index_oid)
{
    char path[512];

    absorbed_file_path(path, sizeof(path), db_oid, index_oid);
    if (unlink(path) != 0 && errno != ENOENT)
        LOG_WARN("pg_cuvs_server: unlink %s failed errno=%d (%s)\n", path, errno, strerror(errno));
}

/* Drop the tombstone in g_index_dir, and then the .absorbed, when a compaction saved its records away
 * and the tombstone stayed behind (cuvs_tombstone_absorbed): tids_crc is the .tids on disk,
 * journal_rows the journal records that continue it. The mark is read under the flock VACUUM takes,
 * and only while the path still names the locked file, so a tombstone VACUUM has just started stays. */
static void
tombstone_drop_absorbed(uint32_t db_oid, uint32_t index_oid, uint32_t tids_crc, int64_t journal_rows)
{
    char        path[512];
    struct stat st_fd, st_path;
    int         fd;

    snprintf(path, sizeof(path), "%s/%u_%u.tombstone", g_index_dir, db_oid, index_oid);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return;
    if (flock(fd, LOCK_EX) == 0)
    {
        if (fstat(fd, &st_fd) == 0 && stat(path, &st_path) == 0
            && st_fd.st_dev == st_path.st_dev && st_fd.st_ino == st_path.st_ino
            && cuvs_tombstone_absorbed(absorbed_read(db_oid, index_oid), tids_crc, journal_rows)
            && unlink(path) == 0)
        {
            absorbed_unlink(db_oid, index_oid);
            LOG_INFO("pg_cuvs_server: %u/%u: dropped a tombstone a saved compaction left behind\n",
                     db_oid, index_oid);
        }
        flock(fd, LOCK_UN);
    }
    close(fd);
}

/* Does the .pair in dir name the .tids (n_vecs, tids_crc) and the .cagra on disk? 1 yes or no
 * .pair (an index written by an older version), 0 no, -1 cannot tell (the .pair cannot be read). */
static int
pair_check(const char *dir, uint32_t db_oid, uint32_t index_oid, int64_t n_vecs,
           uint32_t tids_crc, const struct stat *graph)
{
    char          path[512];
    unsigned char buf[sizeof(CuvsPair) + 1];
    CuvsPair      now;
    ssize_t       got;
    int           fd;

    pair_file_path(path, sizeof(path), dir, db_oid, index_oid);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return errno == ENOENT ? 1 : -1;
    got = read(fd, buf, sizeof(buf));
    close(fd);
    if (got < 0)
        return -1;
    cuvs_pair_init(&now, n_vecs, tids_crc, (uint64_t) graph->st_size,
                   (int64_t) graph->st_mtim.tv_sec, (int64_t) graph->st_mtim.tv_nsec,
                   (uint64_t) graph->st_ino);
    return cuvs_pair_matches(buf, (size_t) got, &now);
}

/* ----------------------------------------------------------------
 * Phase 3B delta cache: resident GPU brute-force over the pending `.delta`.
 * ----------------------------------------------------------------
 * The order depends only on the search metric, including outside the lock. */
static IndexEntry *find_index(uint32_t db_oid, uint32_t index_oid);
static uint64_t g_delta_residency;  /* under g_index_mutex */

static int
delta_cand_cmp_dist(const void *a, const void *b)
{
    const CuvsResult *x = (const CuvsResult *) a;
    const CuvsResult *y = (const CuvsResult *) b;

    return (x->distance > y->distance) - (x->distance < y->distance);
}

static int
delta_cand_cmp_ip(const void *a, const void *b)
{
    return delta_cand_cmp_dist(b, a);
}

static void
delta_sort_candidates(CuvsResult *cand, int n, uint32_t metric)
{
    qsort(cand, (size_t) n, sizeof(*cand),
          metric == CUVS_METRIC_IP ? delta_cand_cmp_ip : delta_cand_cmp_dist);
}

/* GPU that hosts the delta brute-force cache for an entry. Unsharded indexes
 * use their single device; a sharded index has no single device (gpu_device_id
 * is the 0xFFFFFFFF sentinel), so the global delta cache lives on shard 0's GPU
 * (Phase 3G.3). Caller holds g_index_mutex (reads e->shards). */
static uint32_t
delta_gpu_of(const IndexEntry *e)
{
    if (e->shard_count >= 2 && e->shards)
        return e->shards[0].gpu_device_id;
    return e->gpu_device_id;
}

static DeltaRows *
delta_rows_alloc(int64_t capacity, uint32_t dim)
{
    if (dim == 0 || (uint64_t) capacity > SIZE_MAX / sizeof(uint64_t) ||
        (uint64_t) capacity > SIZE_MAX / sizeof(float) / dim)
        return NULL;
    DeltaRows *rows = malloc(sizeof(*rows));
    if (!rows)
        return NULL;
    rows->refs = 1;
    rows->capacity = capacity;
    rows->tids = malloc((size_t) capacity * sizeof(*rows->tids));
    rows->vectors = malloc((size_t) capacity * dim * sizeof(*rows->vectors));
    if (!rows->tids || !rows->vectors)
    {
        free(rows->tids);
        free(rows->vectors);
        free(rows);
        return NULL;
    }
    return rows;
}

static void
delta_rows_pin(DeltaRows *rows)
{
    __atomic_add_fetch(&rows->refs, 1, __ATOMIC_RELAXED);
}

/* Callable without g_index_mutex: a search drops its tail after scoring it. */
static void
delta_rows_release(DeltaRows *rows)
{
    if (rows && __atomic_sub_fetch(&rows->refs, 1, __ATOMIC_ACQ_REL) == 0)
    {
        free(rows->tids);
        free(rows->vectors);
        free(rows);
    }
}

/* Release the entry's ownership; detached searches may still hold the rows. */
static void
free_delta_cache(IndexEntry *e)
{
    if (e->delta_idx) { cuvs_bf_free(e->delta_idx, delta_gpu_of(e)); e->delta_idx = NULL; }
    delta_rows_release(e->delta_rows);
    e->delta_rows       = NULL;
    e->n_delta          = 0;
    e->delta_n_indexed  = 0;
    e->delta_generation = 0;
    e->delta_file       = (DeltaFileStamp) {0};
    e->delta_tids_file  = (DeltaFileStamp) {0};
    e->delta_vram_bytes = 0;
    e->delta_revision++;
}

/* Phase 3L: release an entry's resident GPU brute-force index over the full
 * base vector matrix. Unsharded only — sharded per-shard bf_idx is freed in
 * free_index_shards. Caller holds g_index_mutex. */
static void
free_main_bf_cache(IndexEntry *e)
{
    if (e->main_bf_idx) { cuvs_bf_free(e->main_bf_idx, delta_gpu_of(e)); e->main_bf_idx = NULL; }
    e->main_bf_n          = 0;
    e->main_bf_vram_bytes = 0;
    e->main_bf_mtime      = 0;
    e->main_bf_generation = 0;
}

/* The appended rows that delta_idx does not cover yet (the tail) stay below this; past it the index is rebuilt.
 * An append under search costs one record read, and each search one distance per tail row, not an upload of the
 * whole delta under g_index_mutex. With no room for the rebuild the tail may reach twice this. */
static int64_t
delta_tail_max(int64_t n_indexed)
{
    return 32 + n_indexed / 128;
}

/* A tail that has not changed for this long is moved into the index by the next search. */
#define DELTA_TAIL_QUIET_US     1000000u
/* A micro-batch that would spend more than this many tail operations (rows x queries x dim) rebuilds first. */
#define DELTA_TAIL_BATCH_OPS    (1 << 20)

/* The scales cuVS returns: squared L2, 1 - cosine similarity, raw inner product. */
static float
delta_tail_distance(uint32_t metric, const float *q, const float *v, int dim)
{
    double a = 0.0, b = 0.0, c = 0.0;

    if (metric == CUVS_METRIC_IP)
    {
        for (int i = 0; i < dim; i++) a += (double) q[i] * (double) v[i];
        return (float) a;
    }
    if (metric == CUVS_METRIC_COSINE)
    {
        for (int i = 0; i < dim; i++)
        {
            a += (double) q[i] * (double) v[i];
            b += (double) q[i] * (double) q[i];
            c += (double) v[i] * (double) v[i];
        }
        c = sqrt(b) * sqrt(c);
        return c > 0.0 ? (float) (1.0 - a / c) : 1.0f;
    }
    for (int i = 0; i < dim; i++)
    {
        double d = (double) q[i] - (double) v[i];
        a += d * d;
    }
    return (float) a;
}

/* Is there room for a delta index of n rows? Best-effort, NON-evicting (never evict a base index for the delta).
 * With keep, the index e holds stays allocated while the new one is built; otherwise it is freed first. */
static int
delta_vram_fits(const IndexEntry *e, uint32_t dg, int64_t n, bool keep)
{
    size_t needed = (size_t) n * ((size_t) e->dim * sizeof(float) + sizeof(uint64_t));
    size_t held   = keep ? 0 : e->delta_vram_bytes;

    if (g_max_vram_per_gpu[dg] > 0 && total_vram_used(dg) + needed > g_max_vram_per_gpu[dg] + held)
        return 0;
    return needed <= gpu_free_vram_bytes(dg) + held;
}

/* A failed build is not tried again for DELTA_TAIL_QUIET_US: a lasting failure would otherwise repeat a whole
 * upload under g_index_mutex for every search or micro-batch. */
static bool
delta_build_backoff(const IndexEntry *e)
{
    return e->delta_build_failed != 0 && admission_mono_us() - e->delta_build_failed < DELTA_TAIL_QUIET_US;
}

/* A rebuild that only moves the tail into the index (the index over the prefix serves meanwhile, the rest is scored
 * on the CPU) is tried at most once per DELTA_TAIL_QUIET_US for an index, so a steady writer does not rebuild at
 * every threshold crossing. A cache with no index yet is always built: none of its rows would be searched. */
static bool
delta_rebuild_recent(const IndexEntry *e)
{
    return e->delta_build_tried != 0 && admission_mono_us() - e->delta_build_tried < DELTA_TAIL_QUIET_US;
}

/* Build the replacement beside the index over the prefix, so a failed build keeps it serving with the rest on the
 * CPU, while no more than twice the threshold waits or there is room for both. Past that with no room for both,
 * the index is freed before the build, and a failed build drops the cache. */
static bool
delta_keep_index(const IndexEntry *e, uint32_t dg, int64_t n, int64_t indexed)
{
    return indexed > 0 && (n - indexed <= 2 * delta_tail_max(indexed) || delta_vram_fits(e, dg, n, true));
}

/* Is a rebuild due for n cached rows of which the first indexed are in the index? */
static int
delta_rebuild_due(const IndexEntry *e, int64_t n, int64_t indexed)
{
    if (n <= 0)
        return 0;
    if (indexed == 0)
        return 1;
    return n - indexed > delta_tail_max(indexed) && !delta_rebuild_recent(e);
}

/* Build delta_idx over all n_delta cached rows; the caller found room (delta_vram_fits with the same keep).
 * With keep, the current index is replaced only once the new one is built: a failed build leaves it serving its
 * prefix, with the rows past it scored on the CPU, so a rebuild that was only an optimization never loses a
 * working cache. Without keep, the current index is freed first, and a failed build drops the cache and forgets
 * the file, so the next search reads it again: a remembered file with no index would make every later search
 * miss these rows, and cuvs.delta_search = gpu does not merge them in PostgreSQL. */
static int
delta_reindex(IndexEntry *e, uint32_t dg, bool keep)
{
    int64_t from = e->delta_n_indexed;
    size_t  needed = (size_t) e->n_delta * ((size_t) e->dim * sizeof(float) + sizeof(uint64_t));

    keep = keep && e->delta_idx;
    e->delta_build_tried = admission_mono_us();
    if (!keep && e->delta_idx)
    {
        cuvs_bf_free(e->delta_idx, dg);
        e->delta_idx = NULL;
        e->delta_n_indexed = 0;
        e->delta_vram_bytes = 0;
    }
    CuvsBfIndex built = cuvs_bf_build(e->delta_rows->vectors, e->n_delta, (int) e->dim, e->metric,
                                      0 /* float32: CPU-exact equivalence */, dg);
    if (!built)
    {
        e->delta_build_failed = admission_mono_us();
        if (keep)
        {
            LOG_WARN("pg_cuvs_server: delta cache %u/%u rebuild failed; %lld rows stay indexed, %lld on the CPU\n",
                     e->db_oid, e->index_oid, (long long) from, (long long) (e->n_delta - from));
            return -1;
        }
        free_delta_cache(e);
        return -1;
    }
    if (e->delta_idx)
        cuvs_bf_free(e->delta_idx, dg);
    e->delta_idx        = built;
    e->delta_n_indexed  = e->n_delta;
    e->delta_vram_bytes = needed;
    e->delta_build_failed = 0;
    if (from > 0)
        LOG_INFO("pg_cuvs_server: delta cache %u/%u incremental (%lld -> %lld rows)\n",
                e->db_oid, e->index_oid, (long long) from, (long long) e->n_delta);
    else
        LOG_INFO("pg_cuvs_server: delta cache %u/%u built (%lld rows, %zu KB VRAM)\n",
                e->db_oid, e->index_oid, (long long) e->n_delta, needed / 1024);
    return 0;
}


static DeltaFileStamp
delta_file_stamp(const struct stat *st)
{
    return (DeltaFileStamp) {st->st_dev, st->st_ino, st->st_size, st->st_mtim, st->st_ctim};
}

static int
delta_same_file(DeltaFileStamp a, DeltaFileStamp b)
{
    return a.dev == b.dev && a.ino == b.ino;
}

static int
delta_same_stamp(DeltaFileStamp a, DeltaFileStamp b)
{
    return delta_same_file(a, b) && a.size == b.size &&
           a.mtime.tv_sec == b.mtime.tv_sec && a.mtime.tv_nsec == b.mtime.tv_nsec &&
           a.ctime.tv_sec == b.ctime.tv_sec && a.ctime.tv_nsec == b.ctime.tv_nsec;
}

/* Called with the registry locked. This token follows an entry when slots move,
 * and a replacement/reloaded base receives a different token. */
static uint64_t
delta_residency(IndexEntry *e)
{
    if (e->delta_residency == 0)
        e->delta_residency = ++g_delta_residency;
    return e->delta_residency;
}

typedef struct DeltaRead {
    DeltaRows *rows;
    DeltaFileStamp file, tids_file;
    bool have_file;
    bool open_missing;
    int64_t n, from;
    uint32_t generation;
    int replace_rows;
} DeltaRead;

typedef enum DeltaCacheResult {
    DELTA_CACHE_MISS,
    DELTA_CACHE_READY,
    DELTA_CACHE_RETRY
} DeltaCacheResult;

#ifdef CUVS_TEST_HOOKS
/* A test can stop one search at each unlocked phase and mutate the fixture. */
static void
delta_test_pause(const char *phase)
{
    const char *dir = getenv("CUVS_TEST_DELTA_BARRIER_DIR");
    if (!dir)
        return;
    char arm[1024], reached[1024];
    snprintf(arm, sizeof(arm), "%s/%s.arm", dir, phase);
    snprintf(reached, sizeof(reached), "%s/%s.reached", dir, phase);
    if (unlink(arm) != 0)
        return;
    int fd = open(reached, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return;
    close(fd);
    uint64_t deadline = admission_mono_us() + 10000000;
    while (access(reached, F_OK) == 0 && admission_mono_us() < deadline)
        (void) poll(NULL, 0, 2);
}
#endif

/* Read the latest complete file from f, which holds LOCK_SH, or, with lock_free, while a backend holds LOCK_EX for an
 * append. An append writes its record, then the header that counts it, and releases LOCK_EX after fsync, before its
 * transaction commits: the rows the header counts are complete, and a row whose append still holds the lock is not
 * committed yet. Without the lock the file may already hold the record of that append, so the stamp published for
 * this read has the size the header accounts for; the append's own writes make the file differ from it, whatever
 * the timestamps' resolution, and the next search reads it again. */
static int
delta_read_locked(FILE *f, const char *tids_path, DeltaFileStamp cached_file,
                  int64_t max_rows, uint32_t dim, uint32_t metric,
                  const DeltaRows *prefix, int64_t from, uint32_t generation,
                  bool try_same_size_prefix, int read_body, bool lock_free, DeltaRead *read)
{
    int fd = fileno(f);
    CuvsDeltaHeader hdr;
    CuvsTidsHeader th;
    struct stat st;
    char *rec = NULL;
    int ready = 0;
    size_t rec_bytes = cuvs_delta_record_bytes(dim);
    size_t vec_bytes = (size_t) dim * sizeof(float);

    if (lock_free)
    {
        /* The header first, then the stamp: the file then holds at least every record the header counts. The
         * appender rewrites the header in place, so two equal reads rule out a torn one. Both are pread: the stdio
         * buffer would hand back the first read. The records are read after the header (acquire fence), and the
         * appender wrote them before it (two pwrite calls, ordered on x86). */
        CuvsDeltaHeader again;
        int stable = 0;

        for (int attempt = 0; attempt < 3 && !stable; attempt++)
            stable = pread(fd, &hdr, sizeof(hdr), 0) == (ssize_t) sizeof(hdr)
                     && pread(fd, &again, sizeof(again), 0) == (ssize_t) sizeof(again)
                     && memcmp(&hdr, &again, sizeof(hdr)) == 0;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (!stable || hdr.n_rows < 0 || hdr.n_rows > CUVS_TIDS_MAX_VECS
            || fseeko(f, (off_t) sizeof(hdr), SEEK_SET) != 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
            return 0;
        read->file = delta_file_stamp(&st);
        read->have_file = true;
        if (hdr.dim != dim || hdr.metric != metric
            || cuvs_delta_validate(&hdr, (int64_t) hdr.n_rows * (int64_t) rec_bytes) != 0
            || read->file.size < (off_t) sizeof(hdr) + (off_t) hdr.n_rows * (off_t) rec_bytes)
            return 0;
        read->file.size = (off_t) sizeof(hdr) + (off_t) hdr.n_rows * (off_t) rec_bytes;
    }
    else
    {
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
            return 0;
        read->file = delta_file_stamp(&st);
        read->have_file = true;
        if (read->file.size < (off_t) sizeof(hdr) || cuvs_delta_read_header(f, &hdr) != 0
            || hdr.dim != dim || hdr.metric != metric
            || cuvs_delta_validate(&hdr, read->file.size - (off_t) sizeof(hdr)) != 0)
            return 0;
    }

    int64_t n = hdr.n_rows;
    if (!delta_same_file(read->file, cached_file) || n <= from)
        from = 0;
    read->n = n;
    read->from = from;

    FILE *tf = fopen(tids_path, "rb");
    if (!tf)
        goto done;
    int tids_ok = fread(&th, sizeof(th), 1, tf) == 1
        && th.magic == CUVS_TIDS_MAGIC && th.version == CUVS_TIDS_VERSION
        && th.body_crc32 == hdr.base_tids_crc32 && fstat(fileno(tf), &st) == 0;
    fclose(tf);
    if (!tids_ok)
        goto done;
    read->tids_file = delta_file_stamp(&st);
    read->generation = hdr.base_tids_crc32;
    if (n == 0 || !read_body || n > max_rows)
    {
        ready = 1;
        goto done;
    }

    rec = malloc(rec_bytes);
    if (!rec)
        goto done;
    if (from > 0)
    {
        off_t boundary = (off_t) sizeof(hdr) + (off_t) (from - 1) * (off_t) rec_bytes;

        /* Supported appends never rewrite a published row. Check the prefix
         * boundary before extending it, including when the path kept its inode. */
        if (hdr.base_tids_crc32 != generation || fseeko(f, boundary, SEEK_SET) != 0
            || fread(rec, rec_bytes, 1, f) != 1
            || memcmp(rec, &prefix->tids[from - 1], sizeof(uint64_t)) != 0
            || memcmp(rec + sizeof(uint64_t), prefix->vectors + (size_t) (from - 1) * dim,
                      vec_bytes) != 0)
        {
            if (!try_same_size_prefix)
            {
                ready = -1;       /* rebuild from row zero */
                goto done;
            }
            /* The preflight already allowed a full read for this case. */
            from = 0;
            read->from = 0;
            if (fseeko(f, (off_t) sizeof(hdr), SEEK_SET) != 0)
                goto done;
        }
    }

    read->replace_rows = from == 0 || n > prefix->capacity;
    int64_t capacity = read->replace_rows ? n + 2 * delta_tail_max(n) : n - from;
    read->rows = delta_rows_alloc(capacity, dim);
    if (!read->rows)
        goto done;
    if (read->replace_rows && from > 0)
    {
        memcpy(read->rows->tids, prefix->tids, (size_t) from * sizeof(uint64_t));
        memcpy(read->rows->vectors, prefix->vectors, (size_t) from * vec_bytes);
    }
    for (int64_t i = read->replace_rows ? from : 0;
         i < (read->replace_rows ? n : n - from); i++)
    {
        if (fread(rec, rec_bytes, 1, f) != 1)
            goto done;
        memcpy(&read->rows->tids[i], rec, sizeof(uint64_t));
        memcpy(read->rows->vectors + (size_t) i * dim, rec + sizeof(uint64_t), vec_bytes);
    }
    ready = 1;

done:
    /* Catch a truncate or rewrite during the read even if it did not flock. Without the lock the appender keeps
     * writing past the rows read, which only grows the file. */
    if (fstat(fd, &st) != 0)
    {
        read->have_file = false;
        ready = 0;
    }
    else if (lock_free ? !delta_same_file(read->file, delta_file_stamp(&st)) || st.st_size < read->file.size
                       : !delta_same_stamp(read->file, delta_file_stamp(&st)))
        ready = 0;
    free(rec);
    return ready;
}

/* Read the latest complete file under LOCK_SH, or without it while an append
 * holds LOCK_EX, with no registry lock, and release LOCK_SH before returning.
 * Waiting for that append would add its fsync to the search for a row that is
 * not committed yet. The caller waits for g_index_mutex next:
 * an appender blocked in flock(LOCK_EX) behind this reader must not also wait
 * for whatever holds the registry, which can be a long compaction or load.
 * The snapshot stays a complete prefix of the file while the file keeps its
 * inode and does not shrink; later appends change the stamp it publishes, so
 * the next search reads them. */
static int
delta_read_change(const char *path, const char *tids_path, DeltaFileStamp cached_file,
                  int64_t max_rows, uint32_t dim, uint32_t metric,
                  const DeltaRows *prefix, int64_t from, uint32_t generation,
                  bool try_same_size_prefix, int read_body, DeltaRead *read)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
    {
        read->open_missing = errno == ENOENT;
        return 0;
    }
    FILE *f = fdopen(fd, "rb");
    if (!f)
    {
        close(fd);
        return 0;
    }
    /* A backend holds LOCK_EX through the fsync of an append: do not wait for it (see delta_read_locked). */
    bool lock_free = false;
    int locked = flock(fd, LOCK_SH | LOCK_NB);
    if (locked != 0 && errno == EWOULDBLOCK)
    {
#ifdef CUVS_TEST_HOOKS
        delta_test_pause("wait-file-lock");
#endif
        lock_free = true;
    }
    else if (locked != 0)
    {
        do {
            locked = flock(fd, LOCK_SH);
        } while (locked != 0 && errno == EINTR);
    }
    int ready = locked == 0 || lock_free
        ? delta_read_locked(f, tids_path, cached_file, max_rows, dim, metric, prefix, from,
                            generation, try_same_size_prefix, read_body, lock_free, read)
        : 0;
    fclose(f);   /* releases LOCK_SH */
    return ready;
}

/* Returns with the lock held, refreshing *entry after any unlocked window.
 * A miss means this search cannot claim a daemon merge; auto mode merges the
 * delta in PostgreSQL. A missing delta costs one stat; a cached delta also
 * checks its .tids generation. Stage changed rows outside the registry lock
 * and compare both file identities and the cache revision before publishing. */
static DeltaCacheResult
refresh_delta_cache(IndexEntry **entry)
{
    IndexEntry *e = *entry;
    uint32_t db_oid = e->db_oid, index_oid = e->index_oid;
    char path[512], tids_path[512];
    struct stat st, tids_st;

    delta_file_path(path, sizeof(path), g_index_dir, db_oid, index_oid);
    for (int attempt = 0; attempt < 3; attempt++)
    {
        if (stat(path, &st) != 0)
        {
            if (errno == ENOENT && (e->delta_rows || e->delta_file.size != 0))
                free_delta_cache(e);
            return DELTA_CACHE_MISS;
        }
        DeltaFileStamp file = delta_file_stamp(&st);
        uint32_t dg = delta_gpu_of(e);
        tids_file_path(tids_path, sizeof(tids_path), g_index_dir, db_oid, index_oid);
        if (delta_same_stamp(file, e->delta_file))
        {
            if (stat(tids_path, &tids_st) == 0 &&
                delta_same_stamp(delta_file_stamp(&tids_st), e->delta_tids_file))
            {
                if (e->delta_idx && e->n_delta > e->delta_n_indexed)
                {
                    uint64_t now = admission_mono_us();
                    if (now - e->delta_tail_since >= DELTA_TAIL_QUIET_US)
                    {
                        /* Optional: a failed rebuild beside the index keeps it, tried again a second later. */
                        bool keep = delta_keep_index(e, dg, e->n_delta, e->delta_n_indexed);
                        e->delta_tail_since = now;
                        if (delta_vram_fits(e, dg, e->n_delta, keep))
                            (void) delta_reindex(e, dg, keep);
                    }
                }
                return e->delta_idx ? DELTA_CACHE_READY : DELTA_CACHE_MISS;
            }
            free_delta_cache(e);
        }

        uint32_t dim = e->dim, metric = e->metric;
        size_t rec_bytes = cuvs_delta_record_bytes(dim);
        if (!S_ISREG(st.st_mode))
            return DELTA_CACHE_MISS;
        off_t body = file.size - (off_t) sizeof(CuvsDeltaHeader);
        int64_t n = body > 0 ? body / (off_t) rec_bytes : 0;
        if (n > CUVS_TIDS_MAX_VECS)
            return DELTA_CACHE_MISS;

        int64_t from = e->delta_idx && file.size > e->delta_file.size
                       && delta_same_file(file, e->delta_file) ? e->n_delta : 0;
        int64_t indexed = from > 0 ? e->delta_n_indexed : 0;
        int rebuild = delta_rebuild_due(e, n, indexed);
        int read_body = !rebuild || (indexed > 0 && n - indexed <= 2 * delta_tail_max(indexed))
                        || delta_vram_fits(e, dg, n, false);

        uint64_t resident = delta_residency(e), revision = e->delta_revision;
        uint32_t generation = e->delta_generation;
        DeltaFileStamp cached_file = e->delta_file;
        int64_t max_rows = n + 2 * delta_tail_max(indexed);
        /* A writer can change ctime before growing the file. Keep the
         * original full-read preflight and let the locked snapshot decide
         * whether the cached rows are a verified append prefix. */
        bool try_same_size_prefix = e->delta_idx && delta_same_file(file, cached_file) &&
                                    file.size == cached_file.size &&
                                    file.mtime.tv_sec == cached_file.mtime.tv_sec &&
                                    file.mtime.tv_nsec == cached_file.mtime.tv_nsec;
        if (try_same_size_prefix)
            from = e->n_delta;
        DeltaRows *prefix = from > 0 ? e->delta_rows : NULL;
        if (prefix)
            delta_rows_pin(prefix);
        DeltaRead read = {0};

        pthread_mutex_unlock(&g_index_mutex);
        int ready = delta_read_change(path, tids_path, cached_file, max_rows, dim, metric,
                                      prefix, from, generation, try_same_size_prefix,
                                      read_body, &read);
#ifdef CUVS_TEST_HOOKS
        delta_test_pause("read");
#endif
        pthread_mutex_lock(&g_index_mutex);
        delta_rows_release(prefix);
        e = find_index(db_oid, index_oid);
        int same_entry = e && e->delta_residency == resident && !e->stale;
        int can_check_path = same_entry && (read.have_file || read.open_missing);
        int path_stat = can_check_path ? stat(path, &st) : -1;
        int path_missing = can_check_path && path_stat != 0 && errno == ENOENT;
        /* The file lock was released before the registry lock, so appends may
         * have landed since the read. The snapshot still covers every append
         * committed before the query began while the path names the same file
         * and it did not shrink; a replaced or truncated file is read again. */
        int same_delta = path_stat == 0 && read.have_file
                         && delta_same_file(read.file, delta_file_stamp(&st))
                         && st.st_size >= read.file.size;
        int same_tids = same_delta && ready > 0 && stat(tids_path, &tids_st) == 0
                        && delta_same_stamp(read.tids_file, delta_file_stamp(&tids_st));
        *entry = same_entry ? e : NULL;
        if (!same_entry)
        {
            delta_rows_release(read.rows);
            return DELTA_CACHE_RETRY;
        }
        /* An I/O failure before we had a file stamp is a cache miss.
         * ENOENT during open can still identify a disappearing path. */
        if (can_check_path &&
            (e->delta_revision != revision || path_missing || (path_stat == 0 && !same_delta)))
        {
            delta_rows_release(read.rows);
            continue;
        }
        if (path_stat != 0 || !ready)
        {
            delta_rows_release(read.rows);
            return DELTA_CACHE_MISS;
        }
        if (ready < 0)
        {
            free_delta_cache(e);
            continue;
        }
        if (!same_tids)
        {
            delta_rows_release(read.rows);
            continue;
        }

        /* A concurrent quiet rebuild may have changed the indexed prefix,
         * and a different index can have consumed our initial VRAM headroom. */
        n = read.n;
        from = read.from;
        indexed = from > 0 ? e->delta_n_indexed : 0;
        rebuild = delta_rebuild_due(e, n, indexed);
        if (n > 0 && (!read_body || n > max_rows))
        {
            if (!delta_vram_fits(e, dg, n, false))
            {
                free_delta_cache(e);
                e->delta_file = read.file;
                e->delta_tids_file = read.tids_file;
                return DELTA_CACHE_MISS;
            }
            continue;
        }
        /* While no more than twice the threshold waits, the index over the prefix stays usable with the rest
         * on the CPU: build its replacement beside it, or keep it when there is no room for both. */
        bool keep = delta_keep_index(e, dg, n, indexed);
        if (rebuild && !delta_vram_fits(e, dg, n, keep))
        {
            if (!keep)
            {
                free_delta_cache(e);
                e->delta_file = read.file;
                e->delta_tids_file = read.tids_file;
                delta_rows_release(read.rows);
                return DELTA_CACHE_MISS;
            }
            rebuild = 0;
        }
        /* Shortly after a failed build: keep the index and the tail while they serve, else miss without
         * remembering the file, so a search after the backoff builds again. */
        if (rebuild && delta_build_backoff(e))
        {
            if (!keep)
            {
                free_delta_cache(e);
                delta_rows_release(read.rows);
                return DELTA_CACHE_MISS;
            }
            rebuild = 0;
        }

        if (from == 0)
            free_delta_cache(e);
        if (read.replace_rows)
        {
            delta_rows_release(e->delta_rows);
            e->delta_rows = read.rows;
        }
        else if (read.rows)
        {
            memcpy(e->delta_rows->tids + from, read.rows->tids, (size_t) (n - from) * sizeof(uint64_t));
            memcpy(e->delta_rows->vectors + (size_t) from * dim, read.rows->vectors,
                   (size_t) (n - from) * dim * sizeof(float));
            delta_rows_release(read.rows);
        }
        e->n_delta = n;
        e->delta_generation = read.generation;
        e->delta_file = read.file;
        e->delta_tids_file = read.tids_file;
        e->delta_revision++;
        e->delta_tail_since = admission_mono_us();
        if (rebuild)
            (void) delta_reindex(e, dg, keep);
        return e->delta_idx ? DELTA_CACHE_READY : DELTA_CACHE_MISS;
    }
    return DELTA_CACHE_RETRY;
}

/* #238: current `.tids` body crc (the generation token a `.vectors` sidecar is
 * tied to). Reads only the 32-byte header. Returns 0 on success, -1 if the
 * file is missing or its header is invalid. */
static int
tids_body_crc_of(const IndexEntry *e, uint32_t *crc_out)
{
    char           path[512];
    CuvsTidsHeader th;
    FILE          *f;
    size_t         got;

    tids_file_path(path, sizeof(path), g_index_dir, e->db_oid, e->index_oid);
    f = fopen(path, "rb");
    if (!f)
        return -1;
    got = fread(&th, 1, sizeof(th), f);
    fclose(f);
    if (got != sizeof(th) || th.magic != CUVS_TIDS_MAGIC)
        return -1;
    *crc_out = th.body_crc32;
    return 0;
}

static int64_t
stat_mtime_ns(const struct stat *st)
{
    return (int64_t) st->st_mtim.tv_sec * 1000000000LL + (int64_t) st->st_mtim.tv_nsec;
}

/* Phase 3L: make e's resident main brute-force index match the current base
 * and the requested precision. Lazily built from the `.vectors` sidecar.
 * Leaves main_bf_idx == NULL (so the caller fails closed with NO_VECTORS) when
 * the sidecar is missing, stale (generation mismatch with the current .tids),
 * corrupt, shape-mismatched, or cannot fit. Best-effort, NON-evicting:
 * brute_force must never evict a base CAGRA index. Caller holds g_index_mutex.
 * Unsharded only — sharded BF uses per-shard caches (refresh_shard_bf_caches). */
static void
refresh_main_bf_cache(IndexEntry *e, uint32_t want_precision)
{
    char              path[512], tids_path[512];
    struct stat       st;
    FILE             *f;
    CuvsVectorsHeader vh;
    CuvsTidsHeader    th;
    float            *vecs = NULL;
    size_t            got, needed;
    uint32_t          dg = delta_gpu_of(e);   /* unsharded: the index's GPU */
    int               rc;

    /* After EXTEND or COMPACT, build-time vectors may no longer match the
     * resident graph even if the old sidecars still agree with each other. */
    if (e->legacy_vectors_stale)
    {
        free_main_bf_cache(e);
        return;
    }

    vectors_file_path(path, sizeof(path), g_index_dir, e->db_oid, e->index_oid);
    if (stat(path, &st) != 0)
    {
        free_main_bf_cache(e);          /* no sidecar -> brute_force unavailable */
        return;
    }
    if (e->main_bf_idx
        && (int64_t) st.st_mtime == e->main_bf_mtime
        && e->bf_precision == want_precision
        && e->main_bf_n == e->n_vecs)
    {
        uint32_t cur_tids_crc;

        if (tids_body_crc_of(e, &cur_tids_crc) == 0 &&
            cur_tids_crc == e->main_bf_generation)
            return;
    }

    /* #238: the same `.vectors` file as the last "unavailable" verdict -> decide
     * from what that read found, against the current row count, shape and
     * `.tids` crc, without reading the file. An extend or a new `.tids`
     * re-decides here; a new sidecar (REINDEX) has another identity and is
     * read. */
    if (!e->main_bf_idx)
    {
        uint32_t cur_tids_crc = 0;
        int      tids_ok = (tids_body_crc_of(e, &cur_tids_crc) == 0);
        if (cuvs_bf_verdict_unavailable(&e->bf_verdict, (uint64_t) st.st_ino,
                                        (int64_t) st.st_size, stat_mtime_ns(&st),
                                        e->n_vecs, e->dim, e->metric,
                                        tids_ok, cur_tids_crc))
            return;
    }

    /* The cached index cannot be reused: drop it and try to rebuild.
     * A failure below leaves main_bf_idx NULL, so the next search comes back
     * here; the read is skipped then only for a failure noted in bf_verdict
     * or when the VRAM pre-check below fails (which is checked again on every
     * search, not remembered). */
    free_main_bf_cache(e);
    e->main_bf_mtime = (int64_t) st.st_mtime;
    e->bf_precision  = want_precision;

    /* #238: VRAM pre-check from the entry's shape before reading the file, so a
     * VRAM-starved index does not read the whole sidecar per search. Not
     * remembered as a negative verdict: VRAM can free up later. */
    needed = (size_t) e->n_vecs * (size_t) e->dim * (want_precision == 1 ? 2 : 4);
    if ((g_max_vram_per_gpu[dg] > 0
         && total_vram_used(dg) + needed > g_max_vram_per_gpu[dg])
        || needed > gpu_free_vram_bytes(dg))
        return;                         /* no spare VRAM -> brute_force unavailable */

    f = fopen(path, "rb");
    if (!f)
        return;
    rc = cuvs_vectors_read(f, &vh, &vecs);
    fclose(f);
    if (rc != 0)
    {
        /* Remembered only for defective content (a truncated file included);
         * malloc / short header / read error are retried on the next search. */
        (void) cuvs_bf_verdict_note(&e->bf_verdict, rc, NULL, (uint64_t) st.st_ino,
                                    (int64_t) st.st_size, stat_mtime_ns(&st));
        return;                         /* corrupt / truncated / I/O -> unavailable */
    }
    if (vh.dim != e->dim || vh.metric != e->metric || vh.n_vecs != e->n_vecs)
    {
        free(vecs);
        (void) cuvs_bf_verdict_note(&e->bf_verdict, 0, &vh, (uint64_t) st.st_ino,
                                    (int64_t) st.st_size, stat_mtime_ns(&st));
        return;                         /* shape mismatch -> unavailable */
    }

    /* Generation: the sidecar must belong to the current base build's .tids. */
    tids_file_path(tids_path, sizeof(tids_path), g_index_dir, e->db_oid, e->index_oid);
    {
        FILE *tf = fopen(tids_path, "rb");
        if (!tf) { free(vecs); return; }
        got = fread(&th, 1, sizeof(th), tf);
        fclose(tf);
    }
    if (got != sizeof(th) || th.magic != CUVS_TIDS_MAGIC
        || th.body_crc32 != vh.base_tids_crc32)
    {
        free(vecs);
        (void) cuvs_bf_verdict_note(&e->bf_verdict, 0, &vh, (uint64_t) st.st_ino,
                                    (int64_t) st.st_size, stat_mtime_ns(&st));
        return;                         /* stale sidecar (torn build) -> unavailable */
    }

    /* VRAM: best-effort, NON-evicting (never evict a base index for BF). */
    needed = (size_t) vh.n_vecs * (size_t) vh.dim * (want_precision == 1 ? 2 : 4);
    if ((g_max_vram_per_gpu[dg] > 0
         && total_vram_used(dg) + needed > g_max_vram_per_gpu[dg])
        || needed > gpu_free_vram_bytes(dg))
    {
        free(vecs);
        return;                         /* no spare VRAM -> brute_force unavailable */
    }

    e->main_bf_idx = cuvs_bf_build(vecs, vh.n_vecs, (int) vh.dim, vh.metric,
                                   want_precision, dg);
    free(vecs);
    if (e->main_bf_idx)
    {
        e->bf_verdict.valid   = 0;      /* #238 */
        e->main_bf_n          = vh.n_vecs;
        e->main_bf_generation = vh.base_tids_crc32;
        e->main_bf_vram_bytes = needed;
        LOG_INFO("pg_cuvs_server: main BF cache %u/%u built (%lld vecs, %s, %zu MB VRAM)\n",
                 e->db_oid, e->index_oid, (long long) vh.n_vecs,
                 want_precision == 1 ? "float16" : "float32", needed / (1024 * 1024));
    }
}

/* Phase 3L: free every shard's resident brute-force index. Caller holds the
 * mutex. */
static void
free_shard_bf_caches(IndexEntry *e)
{
    if (!e->shards) return;
    for (int s = 0; s < e->shard_count; s++)
        if (e->shards[s].bf_idx)
        {
            cuvs_bf_free(e->shards[s].bf_idx, e->shards[s].gpu_device_id);
            e->shards[s].bf_idx = NULL;
            e->shards[s].bf_vram_bytes = 0;
        }
}

/* Phase 3L: ensure every shard of e has a resident brute-force index over its
 * vector range, built at want_precision by slicing the single global `.vectors`
 * sidecar at each shard's tid_offset. Returns 1 if all shards are ready, 0 if
 * the sidecar is missing / stale (generation mismatch) / shape-mismatched / a
 * shard won't fit — in which case the caller fails closed with NO_VECTORS.
 * Lazily (re)builds when the sidecar mtime or the precision changes; reuses
 * main_bf_mtime/bf_precision as the generation tracker (main_bf_idx is unused
 * for sharded). Best-effort, NON-evicting, all-or-nothing. Caller holds mutex. */
static int
refresh_shard_bf_caches(IndexEntry *e, uint32_t want_precision)
{
    char              path[512], tids_path[512];
    struct stat       st;
    FILE             *f;
    CuvsVectorsHeader vh;
    CuvsTidsHeader    th;
    float            *vecs = NULL;
    size_t            got;

    if (e->shard_count < 2 || !e->shards)
        return 0;

    vectors_file_path(path, sizeof(path), g_index_dir, e->db_oid, e->index_oid);
    if (stat(path, &st) != 0)
    {
        free_shard_bf_caches(e);        /* sidecar gone -> brute_force unavailable */
        e->main_bf_mtime = 0;
        return 0;
    }
    if ((int64_t) st.st_mtime == e->main_bf_mtime && e->bf_precision == want_precision)
    {
        int ready = 1;
        for (int s = 0; s < e->shard_count; s++)
            if (!e->shards[s].bf_idx) { ready = 0; break; }
        if (ready)
            return 1;                   /* unchanged + same precision + all built */
    }

    /* (Re)build: drop existing per-shard BF, load once, slice, build each. */
    free_shard_bf_caches(e);
    e->main_bf_mtime = (int64_t) st.st_mtime;
    e->bf_precision  = want_precision;

    f = fopen(path, "rb");
    if (!f)
        return 0;
    if (cuvs_vectors_read(f, &vh, &vecs) != 0) { fclose(f); return 0; }
    fclose(f);
    if (vh.dim != e->dim || vh.metric != e->metric || vh.n_vecs != e->n_vecs)
    {
        free(vecs);
        return 0;
    }

    /* Generation: the sidecar must belong to the current base build's .tids. */
    tids_file_path(tids_path, sizeof(tids_path), g_index_dir, e->db_oid, e->index_oid);
    {
        FILE *tf = fopen(tids_path, "rb");
        if (!tf) { free(vecs); return 0; }
        got = fread(&th, 1, sizeof(th), tf);
        fclose(tf);
    }
    if (got != sizeof(th) || th.magic != CUVS_TIDS_MAGIC
        || th.body_crc32 != vh.base_tids_crc32)
    {
        free(vecs);
        return 0;
    }

    /* Build each shard's BF over its contiguous [tid_offset, +n_vecs) range.
     * VRAM best-effort, NON-evicting per shard GPU; any failure rolls back all
     * shards and reports unavailable (fail closed). */
    int ok = 1;
    for (int s = 0; s < e->shard_count; s++)
    {
        ShardEntry *sh  = &e->shards[s];
        int         dev = (int) sh->gpu_device_id;
        size_t      needed = (size_t) sh->n_vecs * (size_t) vh.dim
                             * (want_precision == 1 ? 2 : 4);
        if ((g_max_vram_per_gpu[dev] > 0
             && total_vram_used(dev) + needed > g_max_vram_per_gpu[dev])
            || needed > gpu_free_vram_bytes(dev))
        {
            ok = 0;
            break;
        }
        sh->bf_idx = cuvs_bf_build(vecs + (size_t) sh->tid_offset * vh.dim,
                                   sh->n_vecs, (int) vh.dim, vh.metric,
                                   want_precision, dev);
        if (!sh->bf_idx) { ok = 0; break; }
        sh->bf_vram_bytes = needed;
    }
    free(vecs);

    if (!ok)
    {
        free_shard_bf_caches(e);
        return 0;
    }
    LOG_INFO("pg_cuvs_server: sharded BF cache %u/%u built (%d shards, %s)\n",
             e->db_oid, e->index_oid, e->shard_count,
             want_precision == 1 ? "float16" : "float32");
    return 1;
}

/* Forward decls used by save_index. */
static int crc32_file(const char *path, uint32_t *out);
static void free_index_shards(IndexEntry *e);
static IndexEntry *find_index(uint32_t db_oid, uint32_t index_oid);
static int write_tids_atomic(const char *tids_tmp,
                             int64_t n_vecs, uint32_t dim, uint32_t metric,
                             const uint64_t *tids);
static int fsync_path(const char *path);
static bool read_hnsw_source(const char *graph_path, const char *tids_path,
                             CuvsHnswSourceBinding *binding);
static int bind_hnsw_source(const char *dir, const char *graph_path, const char *tids_path,
                            const CuvsHnswFileIdentity *previous_graph);
static void fchmod_sidecar(FILE *f, const char *path);
static void chmod_sidecar(const char *path);
static CuvsAdmissionReason lw_admission_check(int device_id, uint64_t needed, uint32_t knn_algo,
    int64_t n, uint32_t dim, int intermediate_graph_degree,
    CuvsAdmissionWorkspaceInput *ws);

static int ensure_vram(size_t needed, int device_id, CuvsRequester rq,
                       CuvsAdmissionFields *rej, AdmitLine *line); /* after the LRU section */
static size_t evict_lru(int device_id, CuvsRequester rq);
static int make_slot(int device_id, CuvsRequester rq);
static IndexEntry *registry_new_slot(void);
static size_t entry_bytes_on(const IndexEntry *e, int device_id);
static bool page_bf_reload_short_locked(int device_id, size_t needed);

/* save_index: persist a registry entry to disk.
 * Same contract as handle_build's persistence path: tmp + rename + fsync.
 * Returns 0 on success, -1 before either rename, and SAVE_INDEX_PUBLISH_FAILED
 * after publishing .tids. Eviction must retain the entry on either failure. */
enum { SAVE_INDEX_PUBLISH_FAILED = -2 };

static int
save_index_files(const IndexEntry *e)
{
    /* Only COMPACT may publish a candidate while its tombstones are pending. */
    if (e->compact_save_pending)
        return -1;
#ifdef CUVS_TEST_HOOKS
    if (cuvs_fault("CUVS_FAULT_SAVE_INDEX")) {
        LOG_ERROR("save_index: CUVS_FAULT_SAVE_INDEX -> forced failure for %u/%u\n",
                e->db_oid, e->index_oid);
        return -1;
    }
#endif
    /* Defensive (ADR-070): save_index serializes a CAGRA handle. An IVF-PQ or
     * sharded entry has e->handle == NULL; serializing it would deref NULL.
     * Callers must route those to their own (save-free) eviction paths; fail
     * closed here rather than crash if one ever reaches us. */
    if (e->handle == NULL) {
        LOG_ERROR("save_index: %u/%u has no CAGRA handle (ivfpq/sharded?); refusing\n",
                  e->db_oid, e->index_oid);
        return -1;
    }

    char idx_final[512],  idx_tmp[576];
    char tids_final[512], tids_tmp[576];
    char hnsw_final[512];
    CuvsHnswSourceBinding old_binding;
    bool preserve_binding = false;
    index_file_path(idx_final,  sizeof(idx_final),  g_index_dir, e->db_oid, e->index_oid);
    tids_file_path(tids_final,  sizeof(tids_final), g_index_dir, e->db_oid, e->index_oid);
    if (e->file_current)
    {
        /* SIGTERM rewrites even an unchanged TID file. Carry forward only
         * a binding that matched the current file before the rewrite. */
        hnsw_file_path(hnsw_final, sizeof(hnsw_final), g_index_dir, e->db_oid, e->index_oid);
        preserve_binding = read_hnsw_source(hnsw_final, tids_final, &old_binding);
    }
    snprintf(idx_tmp,  sizeof(idx_tmp),  "%s.tmp", idx_final);
    snprintf(tids_tmp, sizeof(tids_tmp), "%s.tmp", tids_final);

    if (write_tids_atomic(tids_tmp, e->n_vecs, e->dim, e->metric, e->tids) != 0)
        return -1;

    if (cuvs_cagra_serialize(e->handle, idx_tmp, e->gpu_device_id) != 0) {
        LOG_ERROR("save_index: cuvs_cagra_serialize FAILED for %u/%u\n",
                e->db_oid, e->index_oid);
        unlink(tids_tmp);
        return -1;
    }
    chmod_sidecar(idx_tmp);
    if (fsync_path(idx_tmp) != 0)
    {
        LOG_ERROR("save_index: fsync %s failed errno=%d\n", idx_tmp, errno);
        unlink(tids_tmp);
        unlink(idx_tmp);
        return -1;
    }

    /* Retire the build vectors durably before publishing a changed graph.
     * Reused heap slots can leave the TID array and its CRC unchanged even
     * though the new graph contains different vectors. */
    if (e->legacy_vectors_stale)
    {
        char vectors_path[512];
        vectors_file_path(vectors_path, sizeof(vectors_path), g_index_dir,
                          e->db_oid, e->index_oid);
        if ((unlink(vectors_path) != 0 && errno != ENOENT) || fsync_path(g_index_dir) != 0)
        {
            LOG_ERROR("save_index: cannot retire %s errno=%d\n", vectors_path, errno);
            unlink(tids_tmp);
            unlink(idx_tmp);
            return -1;
        }
    }

    if (rename(tids_tmp, tids_final) != 0) {
        LOG_ERROR("save_index: rename %s -> %s FAILED errno=%d (%s)\n",
                tids_tmp, tids_final, errno, strerror(errno));
        unlink(tids_tmp);
        unlink(idx_tmp);
        return -1;
    }
    if (rename(idx_tmp, idx_final) != 0) {
        LOG_ERROR("save_index: rename %s -> %s FAILED errno=%d (%s); "
                  "unlinking tids to avoid mismatch\n",
                idx_tmp, idx_final, errno, strerror(errno));
        unlink(tids_final);
        unlink(idx_tmp);
        return SAVE_INDEX_PUBLISH_FAILED;
    }
    if (fsync_path(g_index_dir) != 0)
    {
        LOG_ERROR("save_index: fsync %s failed errno=%d\n", g_index_dir, errno);
        return SAVE_INDEX_PUBLISH_FAILED;
    }

    if (preserve_binding &&
        bind_hnsw_source(g_index_dir, hnsw_final, tids_final, &old_binding.graph) != 0)
        LOG_WARN("save_index: cannot renew the HNSW binding for %u/%u\n", e->db_oid, e->index_oid);

    /* Every row is in the files now: the journal goes. An end of the daemon between the two renames
     * leaves the new .tids with the old .cagra (and the journal of the old .tids, which no longer
     * matches); the .pair, written last, names the new pair, so load_index refuses the mixed one and
     * marks the index stale. Files without a .pair (an older version wrote them) are not checked. */
    uint32_t saved_crc = cuvs_crc32(e->tids, (size_t) e->n_vecs * sizeof(uint64_t));
    pair_write(g_index_dir, e->db_oid, e->index_oid, e->n_vecs, saved_crc);
    LOG_INFO("pg_cuvs_server: saved index %u/%u (%lld vecs)\n",
            e->db_oid, e->index_oid, (long long)e->n_vecs);
    return 0;
}

/* Update the owning registry entry only after publishing the graph and TIDs. */
static void
finish_saved_index(IndexEntry *e)
{
    xlog_reset(e, e->n_vecs, cuvs_crc32(e->tids, (size_t) e->n_vecs * sizeof(uint64_t)));
    e->file_current = 1;
}

static int
save_index(IndexEntry *e)
{
    int rc = save_index_files(e);
    if (rc == 0)
        finish_saved_index(e);
    return rc;
}

/* Save the resident graph without clearing the tombstone guard. */
static int
save_pending_compact(IndexEntry *e)
{
    IndexEntry resident = *e;
    resident.compact_save_pending = false;
    int rc = save_index_files(&resident);
    if (rc == 0)
        finish_saved_index(e);
    return rc;
}

/* The old graph cannot be made searchable or extendable without its
 * tombstones. Publish the existing stale marker before a shutdown save. */
static int
mark_unapplied_compact_stale(IndexEntry *e)
{
    e->extra_search_generation = 0;
    if (!e->stale)
    {
        e->stale = 1;
        e->stale_since = time(NULL);
    }

    char path[512];
    stale_file_path(path, sizeof(path), g_index_dir, e->db_oid, e->index_oid);
    int fd = open(path, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    int rc = fsync(fd);
    if (close(fd) != 0)
        rc = -1;
    return rc == 0 ? fsync_path(g_index_dir) : rc;
}

/* Phase 3F: reload a sharded logical index from its `.shards` manifest. The
 * caller has already read + validated the global `.tids` (thdr, tids). On
 * success registers a sharded IndexEntry, takes ownership of `tids`, and
 * returns 0. Returns 1 when no manifest exists (caller uses the unsharded
 * path; `tids` untouched). Returns -1 (corrupt/mismatch) or -2 (VRAM) on
 * failure WITHOUT consuming `tids` — fail closed, never a partial index.
 * Caller holds g_index_mutex. */
static int
load_index_sharded(uint32_t db_oid, uint32_t index_oid,
                   const CuvsTidsHeader *thdr, uint64_t *tids, CuvsRequester rq)
{
    /* A search-side reload of a sharded index is LOAD_SHARD (C1 RQ table). */
    if (rq == CUVS_RQ_LOAD)
        rq = CUVS_RQ_LOAD_SHARD;
    char manifest_path[512];
    shards_manifest_path(manifest_path, sizeof(manifest_path), g_index_dir, db_oid, index_oid);

    FILE *mf = fopen(manifest_path, "rb");
    if (!mf)
        return 1;   /* no manifest => unsharded */

    CuvsShardsHeader shdr;
    CuvsShardRecord *recs = NULL;
    if (cuvs_shards_read(mf, &shdr, &recs) != 0)
    {
        fclose(mf);
        LOG_ERROR("pg_cuvs_server: .shards validation failed for %u/%u, skip (fail closed)\n",
                  db_oid, index_oid);
        return -1;
    }
    fclose(mf);

    /* Generation + geometry must match the .tids we already validated. */
    if (shdr.base_tids_crc32 != thdr->body_crc32 ||
        shdr.n_vecs != thdr->n_vecs ||
        shdr.dim != thdr->dim ||
        shdr.metric != thdr->metric)
    {
        LOG_ERROR("pg_cuvs_server: .shards generation/geometry mismatch for %u/%u, skip\n",
                  db_oid, index_oid);
        free(recs);
        return -1;
    }

    /* A later shard on a device held by page BF would be refused after
     * earlier shards evicted. Check every target before any eviction. */
    {
        size_t wanted[CUVS_MAX_GPUS] = {0};
        int n_targets = n_usable_gpus();

        for (uint32_t s = 0; s < shdr.shard_count; s++)
            wanted[usable_gpu((int) s % n_targets)] +=
                estimate_vram_bytes(recs[s].n_vecs, (int) recs[s].dim, 64);
        for (int device = 0; device < CUVS_MAX_GPUS; ++device)
            if (wanted[device] && page_bf_reload_short_locked(device, wanted[device]))
            {
                g_last_admit_reason = CUVS_ADMISSION_AR2;
                admission_fill(&t_reload_rej, CUVS_ADMISSION_AR2, wanted[device], device);
                free(recs);
                return -2;
            }
    }

    /* Soft cap: evict the LRU to free a slot so a sharded reload succeeds. */
    if (g_n_indexes >= g_max_indexes)
        (void) make_slot(usable_gpu(0), rq);
    if (g_n_indexes >= g_max_indexes)
    {
        free(recs);
        return -1;
    }

    int         sc      = (int)shdr.shard_count;
    ShardEntry *shards  = calloc((size_t)sc, sizeof(ShardEntry));
    if (!shards)
    {
        free(recs);
        return -1;
    }

    int n_gpus  = n_usable_gpus();
    int ok      = 1;
    int rc_fail = -1;
    int i;
    for (i = 0; i < sc; i++)
    {
        /* cold reload: graph_degree not persisted in .shards -> default 64 */
        size_t needed = estimate_vram_bytes(recs[i].n_vecs, (int)recs[i].dim, 64);
        int    dev    = usable_gpu(i % n_gpus);   /* re-place on reload */
        AdmitLine al = {.op = "LOAD_SHARD", .path = admission_load_path(rq),
                        .algo = "cagra", .gpu = dev, .db = db_oid, .idx = index_oid,
                        .dim = recs[i].dim, .gd = 64, .igd = 128, .n = recs[i].n_vecs,
                        .final = needed, .needed = needed,
                        .pending_before = g_pending_rmm_build_vram[dev],
                        .evictions_before = g_cache_evictions[dev]};
        if (ensure_vram(needed, dev, rq, NULL, &al) != 0)
        {
            int alt = pick_gpu_for_index(needed);
            al.gpu = alt;
            al.cache_valid = 0;
            if (alt >= 0)
            {
                al.pending_before = g_pending_rmm_build_vram[alt];
                al.evictions_before = g_cache_evictions[alt];
            }
            else
                admission_fill(&t_reload_rej, CUVS_ADMISSION_AR0, needed, -1);
            if (alt < 0 || ensure_vram(needed, alt, rq, &t_reload_rej, &al) != 0)
            {
                log_admit(&al, t_reload_rej.reason);
                rc_fail = -2;
                ok = 0;
                break;
            }
            dev = alt;
        }
        if (t_manual_loading)
            log_admit(&al, CUVS_ADMISSION_NONE);

        char sp[512];
        shard_cagra_path(sp, sizeof(sp), g_index_dir, db_oid, index_oid, recs[i].shard_id);

        /* Verify shard artifact CRC before deserialize (fail closed). */
        uint32_t acrc = 0;
        if (crc32_file(sp, &acrc) != 0 || acrc != recs[i].artifact_crc32)
        {
            LOG_ERROR("pg_cuvs_server: shard %u artifact crc mismatch for %u/%u, skip\n",
                      recs[i].shard_id, db_oid, index_oid);
            ok = 0;
            break;
        }

        CuvsCagraIndex h = cuvs_cagra_deserialize(sp, (int)recs[i].dim, dev);
        if (!h)
        {
            ok = 0;
            break;
        }

        shards[i].shard_id      = recs[i].shard_id;
        shards[i].handle        = h;
        shards[i].tid_offset    = recs[i].tid_offset;
        shards[i].n_vecs        = recs[i].n_vecs;
        shards[i].gpu_device_id = (uint32_t)dev;
        shards[i].vram_bytes    = needed;
        shards[i].valid         = 1;
    }

    if (!ok)
    {
        for (int j = 0; j < i && j < sc; j++)
            if (shards[j].valid && shards[j].handle)
                cuvs_cagra_free(shards[j].handle, shards[j].gpu_device_id);
        free(shards);
        free(recs);
        return rc_fail;   /* fail closed: no partial sharded index registered */
    }

    IndexEntry *e = registry_new_slot();
    memset(e, 0, sizeof(*e));
    e->db_oid        = db_oid;
    e->index_oid     = index_oid;
    e->dim           = thdr->dim;
    e->metric        = thdr->metric;
    e->n_vecs        = thdr->n_vecs;
    e->handle        = NULL;
    e->tids          = tids;          /* take ownership */
    build_rev_tid_map(e);             /* 3O: TID → item_id reverse map */
    e->vram_bytes    = 0;
    e->last_search   = time(NULL);
    read_index_identity(g_index_dir, db_oid, index_oid, e);
    e->valid         = 1;
    e->warmup_state  = WARMUP_HOT;
    e->gpu_device_id = 0xFFFFFFFFu;    /* sharded: not LRU-evictable */
    e->shard_count   = sc;
    e->shards        = shards;
    reset_entry_stats(e);

    {
        char stale_path[512];
        struct stat st;
        stale_file_path(stale_path, sizeof(stale_path), g_index_dir, db_oid, index_oid);
        if (stat(stale_path, &st) == 0) { e->stale = 1; e->stale_since = st.st_mtime; }
        else { e->stale = 0; e->stale_since = 0; }
    }

    free(recs);
    LOG_INFO("pg_cuvs_server: loaded sharded index %u/%u (%lld vecs, %d shards)\n",
             db_oid, index_oid, (long long)thdr->n_vecs, sc);
    for (int j = 0; j < sc; j++)
        LOG_INFO("  shard %d -> GPU %u (%lld vecs)\n",
                 j, e->shards[j].gpu_device_id, (long long)e->shards[j].n_vecs);
    return 0;
}

/* ----------------------------------------------------------------
 * 3O: Build sorted (TID → item_id) reverse map for BITSET prefilter.
 * Called after e->tids is populated; safe to call with n_vecs==0.
 * ---------------------------------------------------------------- */
typedef struct { uint64_t tid; int32_t item_id; } RevTidPair;
static int
cmp_rev_tid(const void *a, const void *b)
{
    uint64_t ta = ((const RevTidPair *)a)->tid;
    uint64_t tb = ((const RevTidPair *)b)->tid;
    return (ta > tb) - (ta < tb);
}

static void
build_rev_tid_map(IndexEntry *e)
{
    if (!e->tids || e->n_vecs <= 0)
        return;

    RevTidPair *pairs   = malloc((size_t)e->n_vecs * sizeof(RevTidPair));
    uint64_t   *rt      = malloc((size_t)e->n_vecs * sizeof(uint64_t));
    int32_t    *ri      = malloc((size_t)e->n_vecs * sizeof(int32_t));

    if (!pairs || !rt || !ri) {
        free(pairs); free(rt); free(ri);
        e->rev_tids     = NULL;
        e->rev_item_ids = NULL;
        LOG_WARN("[3O] build_rev_tid_map: malloc failed for index %u/%u\n",
                 e->db_oid, e->index_oid);
        return;
    }

    for (int64_t i = 0; i < e->n_vecs; i++) {
        pairs[i].tid     = e->tids[i];
        pairs[i].item_id = (int32_t)i;
    }
    qsort(pairs, (size_t)e->n_vecs, sizeof(RevTidPair), cmp_rev_tid);
    for (int64_t i = 0; i < e->n_vecs; i++) {
        rt[i] = pairs[i].tid;
        ri[i] = pairs[i].item_id;
    }
    free(pairs);

    e->rev_tids     = rt;
    e->rev_item_ids = ri;
}

typedef struct ExtraSearchLoad {
    ExtraSearchRoot root;
    int graph_fd;
    int tids_fd;
} ExtraSearchLoad;

/* For the optional path, classify and open the base under a single root.
 * The caller takes ownership of all three FDs on success. */
static bool
extra_search_pin_load(uint32_t db_oid, uint32_t index_oid, ExtraSearchLoad *load,
                      char idx_path[512], char tids_path[512])
{
    if (!extra_search_open_root(g_index_dir, &load->root))
        return false;

    char manifest[512];
    struct stat st;
    shards_manifest_path(manifest, sizeof(manifest), load->root.path, db_oid, index_oid);
    if (lstat(manifest, &st) != 0 && errno == ENOENT)
    {
        char graph_name[64], tids_name[64];
        snprintf(graph_name, sizeof(graph_name), "%u_%u.cagra", db_oid, index_oid);
        snprintf(tids_name, sizeof(tids_name), "%u_%u.tids", db_oid, index_oid);
        load->graph_fd = extra_search_open_base_file(load->root.fd, graph_name);
        if (load->graph_fd >= 0)
        {
            load->tids_fd = extra_search_open_base_file(load->root.fd, tids_name);
            if (load->tids_fd >= 0)
            {
                snprintf(idx_path, 512, "/proc/self/fd/%d", load->graph_fd);
                snprintf(tids_path, 512, "/proc/self/fd/%d", load->tids_fd);
                return true;
            }
            close(load->graph_fd);
        }
    }
    close(load->root.fd);
    return false;
}

static int
load_index(uint32_t db_oid, uint32_t index_oid, CuvsRequester rq)
{
    int ivfpq_fd = -1;
    ExtraSearchLoad load;
    char idx_path[512], tids_path[512];
    const ExtraSearchRoot *root;
    const char *io_dir;
    int rc = -1;

    memset(&t_reload_rej, 0, sizeof(t_reload_rej));
    t_reload_rej.reason = CUVS_ADMISSION_NONE;
    g_cur_requester_idx = index_oid;
    g_last_admit_reason = CUVS_ADMISSION_NONE;   /* never report a stale reason */
    root = extra_search_pin_load(db_oid, index_oid, &load, idx_path, tids_path) ? &load.root : NULL;
    io_dir = root ? root->path : g_index_dir;
    if (!root)
    {
        index_file_path(idx_path, sizeof(idx_path), g_index_dir, db_oid, index_oid);
        tids_file_path(tids_path, sizeof(tids_path), g_index_dir, db_oid, index_oid);
    }

    /* Read + validate the versioned, checksummed .tids sidecar. A reject
     * (bad magic/version/range/crc, legacy headerless format) means this
     * pair must be skipped; the index must be REINDEXed. */
    FILE *f = fopen(tids_path, "rb");
    if (!f)
        goto done;

    CuvsTidsHeader thdr;
    uint64_t *tids = NULL;
    if (cuvs_tids_read(f, &thdr, &tids) != 0)
    {
        fclose(f);
        LOG_ERROR("pg_cuvs_server: .tids validation failed for %u/%u, skip\n",
                db_oid, index_oid);
        goto done;
    }
    fclose(f);

    int64_t  n_vecs = thdr.n_vecs;
    uint32_t dim    = thdr.dim;
    uint32_t metric = thdr.metric;

    /* Header sanity: n_vecs already validated > 0 by cuvs_tids_read; require
     * a non-zero dimension before trusting the cagra side. */
    if (dim == 0)
    {
        LOG_ERROR("pg_cuvs_server: .tids header dim=0 for %u/%u, skip\n",
                db_oid, index_oid);
        free(tids);
        goto done;
    }

    /* The anchored caller already selected an unsharded base in its held
     * directory. Never consult the logical path with those pinned TIDs.
     * Phase 3F: if a `.shards` manifest exists, this is a sharded logical index.
     * Load via the shard path (which takes ownership of tids on success). A
     * present-but-invalid manifest fails closed (no unsharded fallback — there
     * is no single .cagra to fall back to). */
    if (!root)
    {
        int src = load_index_sharded(db_oid, index_oid, &thdr, tids, rq);
        if (src == 0)
            return 0;            /* sharded load OK; tids ownership transferred */
        if (src < 0)
        {
            free(tids);
            return src;          /* -1 corrupt/mismatch, -2 VRAM: fail closed */
        }
        /* src == 1: no manifest -> unsharded path below (tids still owned here) */
    }

    /* ADR-073: flat index — .tids + .vectors present, but NO .cagra and NO
     * .ivfpq. Register brute-force-only (handle == NULL, is_flat = 1). The
     * resident BF over .vectors is (re)built lazily + non-evictingly on the first
     * search (refresh_main_bf_cache), so we reserve no graph VRAM here. Detected
     * before the cagra VRAM make-room so a flat load never over-reserves or evicts
     * a cagra index for a graph it will not allocate. */
    if (!root)
    {
        char fcagra[512], fivfpq[512], fvecs[512];
        index_file_path(fcagra, sizeof(fcagra), g_index_dir, db_oid, index_oid);
        ivfpq_file_path(fivfpq, sizeof(fivfpq), g_index_dir, db_oid, index_oid);
        vectors_file_path(fvecs, sizeof(fvecs), g_index_dir, db_oid, index_oid);
        if (access(fcagra, F_OK) != 0 && access(fivfpq, F_OK) != 0
            && access(fvecs, F_OK) == 0)
        {
            int fgpu = pick_gpu_for_index(0);
            if (fgpu < 0) fgpu = usable_gpu(0);

            /* Soft cap: free a slot if the registry is full (search-miss reload). */
            if (g_n_indexes >= g_max_indexes)
                (void) make_slot(fgpu, rq);
            if (g_n_indexes >= g_max_indexes)
            {
                free(tids);
                return -1;
            }

            IndexEntry *e = registry_new_slot();
            e->db_oid       = db_oid;
            e->index_oid    = index_oid;
            e->dim          = dim;
            e->metric       = metric;
            e->n_vecs       = n_vecs;
            e->handle       = NULL;          /* no CAGRA graph — brute-force only */
            e->ivfpq_handle = NULL;
            e->ivfpq_n_vecs = 0;
            e->ivfpq_vram_bytes = 0;
            e->tids         = tids;          /* ownership transferred */
            e->rev_tids     = NULL;
            e->rev_item_ids = NULL;
            build_rev_tid_map(e);            /* 3O: TID -> item_id reverse map */
            e->vram_bytes   = 0;             /* BF is lazy; tracked in main_bf_vram_bytes */
            e->last_search  = time(NULL);
            read_index_identity(g_index_dir, db_oid, index_oid, e);
            e->valid        = 1;
            e->gpu_device_id = (uint32_t) fgpu;
            e->shard_count  = 0;
            e->shards       = NULL;
            e->inflight     = 0;
            e->delta_idx = NULL; e->delta_rows = NULL; e->n_delta = 0;
            e->delta_generation = 0; e->delta_file = (DeltaFileStamp) {0}; e->delta_vram_bytes = 0;
            e->delta_tids_file = (DeltaFileStamp) {0};
            e->delta_n_indexed = 0; e->delta_revision = 0;
            e->main_bf_idx = NULL; e->main_bf_n = 0; e->main_bf_vram_bytes = 0;
            e->main_bf_mtime = 0; e->main_bf_generation = 0; e->bf_precision = 0;
            e->bf_verdict.valid = 0; /* #238 */
            e->hnsw_idx     = NULL;
            e->n_extended   = 0;
            e->compact_count = 0;
            e->last_compact_at = 0;
            e->warmup_state = WARMUP_HOT;
            reset_entry_stats(e);
            e->is_flat      = 1;             /* MUST be after reset_entry_stats */
            e->last_search_mode = 3;         /* gpu_bf */

            /* Restore staleness from the .stale sidecar (same as cagra). */
            {
                char stale_path[512];
                struct stat st;
                stale_file_path(stale_path, sizeof(stale_path), g_index_dir, db_oid, index_oid);
                if (stat(stale_path, &st) == 0) { e->stale = 1; e->stale_since = st.st_mtime; }
                else { e->stale = 0; e->stale_since = 0; }
            }

            if (t_manual_loading)
            {
                AdmitLine al = {.op = "LOAD", .path = "load", .algo = "flat",
                    .gpu = fgpu, .db = db_oid, .idx = index_oid,
                    .dim = dim, .n = n_vecs,
                    .pending_before = g_pending_rmm_build_vram[fgpu],
                    .evictions_before = g_cache_evictions[fgpu]};
                log_admit(&al, CUVS_ADMISSION_NONE);
            }
            LOG_INFO("pg_cuvs_server: loaded flat index %u/%u (%lld vecs, BF built lazily)\n",
                     db_oid, index_oid, (long long) n_vecs);
            return 0;
        }
    }

    /* The extend journal: rows EXTEND added after the last save (the daemon ended before the next
     * one). It continues this .tids only if its header names it; then its rows are replayed onto the
     * graph before the entry is registered. Damage that loses acknowledged rows marks the index stale. */
    char           xlog_path[512];
    size_t         xlog_len = 0;
    CuvsXlogScan   xs;
    unsigned char *xbuf;
    int64_t        xl_replay = 0;

    memset(&xs, 0, sizeof(xs));

    /* A single CAGRA index whose .pair does not name these files: a save or a build ended between its
     * renames, or a file was put back from another copy. Its graph's item ids would name other TIDs. */
    struct stat graph_stat;
    bool have_graph = stat(idx_path, &graph_stat) == 0;
    if (have_graph)
    {
        int pc = pair_check(io_dir, db_oid, index_oid, n_vecs, thdr.body_crc32, &graph_stat);

        if (pc < 0)
        {
            LOG_WARN("pg_cuvs_server: %u/%u: cannot read the .pair errno=%d (%s); not loaded\n",
                     db_oid, index_oid, errno, strerror(errno));
            free(tids);
            goto done;
        }
        if (pc == 0)
        {
            LOG_ERROR("pg_cuvs_server: %u/%u: the .cagra and .tids on disk are not the pair the last save "
                      "or build wrote; not loaded, the index is marked stale (REINDEX it)\n",
                      db_oid, index_oid);
            touch_stale_file(db_oid, index_oid);
            free(tids);
            goto done;
        }
    }

    xlog_file_path(xlog_path, sizeof(xlog_path), io_dir, db_oid, index_oid);
    xbuf = have_graph ? xlog_slurp(xlog_path, &xlog_len) : NULL;
    int xlog_err = xbuf ? 0 : (have_graph ? errno : ENOENT);
    if (!xbuf && xlog_err != ENOENT)
    {
        /* says nothing about the journal: not loaded now, never as "no journal" */
        LOG_WARN("pg_cuvs_server: %u/%u: cannot read the extend journal errno=%d (%s); not loaded\n",
                 db_oid, index_oid, xlog_err, strerror(xlog_err));
        free(tids);
        goto done;
    }
    if (xbuf)
        cuvs_xlog_scan(xbuf, xlog_len, dim, metric, n_vecs, thdr.body_crc32, &xs);
    if (xs.cls == CUVS_XLOG_REPLAY && xs.n_rows > 0 && have_graph
        && xs.base_graph_inode != (uint64_t) graph_stat.st_ino)
    {
        LOG_ERROR("pg_cuvs_server: %u/%u: the extend journal names a different saved graph; "
                  "the index is marked stale (REINDEX it)\n", db_oid, index_oid);
        touch_stale_file(db_oid, index_oid);
        free(xbuf);
        free(tids);
        goto done;
    }
    if (xs.cls == CUVS_XLOG_REPLAY)
    {
        xl_replay = xs.n_rows;
        if (xs.n_dropped > 0)
            LOG_INFO("pg_cuvs_server: %u/%u: dropped %lld bytes of a torn extend journal record\n",
                     db_oid, index_oid, (long long) xs.n_dropped);
    }
    else if (xs.cls == CUVS_XLOG_CORRUPT)
    {
        LOG_ERROR("pg_cuvs_server: %u/%u: the extend journal is damaged; rows added since the last "
                  "save cannot be restored, the index is marked stale (REINDEX it)\n",
                  db_oid, index_oid);
        touch_stale_file(db_oid, index_oid);
    }

    /* VRAM make-room: evict LRU resident indexes to fit (tiered cache). Same
     * path as build, so a search miss on a non-resident index reloads it by
     * evicting the least-recently-used one. If it still won't fit after full
     * eviction, skip (caller falls back to CPU). */
    char ivfpq_path[512];
    struct stat st;
    uint64_t reload_bytes;
    ivfpq_file_path(ivfpq_path, sizeof(ivfpq_path), io_dir, db_oid, index_oid);
    if (!root && lstat(idx_path, &st) != 0 && errno == ENOENT)
    {
        /* Size and deserialize the same IVF-PQ file. Only use its estimate
         * after establishing that the legacy CAGRA artifact is absent. */
        ivfpq_fd = open(ivfpq_path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (ivfpq_fd < 0 || fstat(ivfpq_fd, &st) != 0 ||
            !S_ISREG(st.st_mode) || st.st_size <= 0)
        {
            free(xbuf);
            free(tids);
            goto done;
        }
#ifdef PGCUVS_CPU_SHIM
        /* The CPU reference shim persists its own self-describing corpus, not
         * cuVS serialization v4; its resident corpus is the persisted corpus. */
        reload_bytes = (uint64_t) st.st_size;
#else
        CuvsIvfPqResidentEstimate estimate;
        if (cuvs_ivfpq_estimate_resident_fd(ivfpq_fd, (uint64_t) st.st_size, &estimate) != 0)
        {
            LOG_WARN("pg_cuvs_server: could not parse IVF-PQ metadata for %u/%u; refusing load\n",
                     db_oid, index_oid);
            free(xbuf);
            free(tids);
            goto done;
        }
        reload_bytes = estimate.bytes;
#endif
    }
    else
        /* CAGRA graph_degree is not persisted in .tids: use the default. */
        reload_bytes = estimate_vram_bytes(n_vecs + xl_replay, (int)dim, 64);

    bool ivfpq_reload = ivfpq_fd >= 0;
    size_t needed = reload_bytes > SIZE_MAX ? SIZE_MAX : (size_t) reload_bytes;
    int target_gpu = ivfpq_reload &&
        (reload_bytes >= CUVS_ADMISSION_BYTES_SATURATED || reload_bytes > SIZE_MAX)
        ? -1 : pick_gpu_for_index(needed);
    AdmitLine al = {.op = "LOAD", .path = admission_load_path(rq),
                    .algo = ivfpq_reload ? "ivf_pq" : "cagra", .gpu = target_gpu,
                    .db = db_oid, .idx = index_oid, .dim = dim,
                    .gd = ivfpq_reload ? 0 : 64, .igd = ivfpq_reload ? 0 : 128,
                    .n = n_vecs + xl_replay, .final = needed, .needed = needed};
    if (target_gpu < 0)
    {
        admission_fill(&t_reload_rej, CUVS_ADMISSION_AR0, needed, -1);
        log_admit(&al, CUVS_ADMISSION_AR0);
        LOG_WARN("pg_cuvs_server: no GPU can fit %u/%u (%zu bytes), skip\n",
                 db_oid, index_oid, needed);
        free(xbuf);
        free(tids);
        rc = -2;  /* VRAM: index too large for any GPU budget */
        goto done;
    }
    al.pending_before = g_pending_rmm_build_vram[target_gpu];
    al.evictions_before = g_cache_evictions[target_gpu];
    if (ensure_vram(needed, target_gpu, rq, &t_reload_rej, &al) != 0)
    {
        log_admit(&al, t_reload_rej.reason);
        LOG_WARN("pg_cuvs_server: VRAM exhausted on GPU %d loading %u/%u "
                 "(budget %zu MB, used %zu MB, needed %zu MB)\n",
                 target_gpu, db_oid, index_oid,
                 g_max_vram_per_gpu[target_gpu] / (1024*1024),
                 total_vram_used(target_gpu) / (1024*1024),
                 needed / (1024*1024));
        free(xbuf);
        free(tids);
        rc = -2;  /* VRAM: exhausted after eviction */
        goto done;
    }

    if (t_manual_loading)
        log_admit(&al, CUVS_ADMISSION_NONE);

    CuvsCagraIndex handle       = ivfpq_reload ? NULL :
                                 cuvs_cagra_deserialize(idx_path, (int)dim, target_gpu);
    CuvsIvfPqIndex ivfpq_handle = NULL;
    if (!handle)
    {
        if (ivfpq_reload)
        {
            ivfpq_handle = cuvs_ivfpq_deserialize_fd(ivfpq_fd, target_gpu);
            ivfpq_fd = -1;    /* consumed by the deserializer */
        }
        else if (access(ivfpq_path, F_OK) == 0)
            ivfpq_handle = cuvs_ivfpq_deserialize(ivfpq_path, target_gpu);
        if (!ivfpq_handle)
        {
            free(xbuf);
            free(tids);
            goto done;
        }
    }

    /* Replay the journal's rows in one call (cuVS copies the dataset on every extend call), with
     * max_chunk_size 64: cuVS links them to the graph 64 at a time. The result is not the graph the
     * acknowledged EXTENDs built (their batches differ), only one that holds the same rows. */
    if (handle && xl_replay > 0)
    {
        size_t    rb    = cuvs_xlog_record_bytes(dim);
        uint64_t *grown = realloc(tids, (size_t) (n_vecs + xl_replay) * sizeof(uint64_t));
        float    *xv    = malloc((size_t) xl_replay * dim * sizeof(float));
        int       xr    = (grown && xv) ? 0 : -1;

        if (grown)
            tids = grown;
        for (int64_t i = 0; xr == 0 && i < xl_replay; i++)
        {
            uint64_t item, dur;

            xr = cuvs_xlog_record_decode(xbuf + sizeof(CuvsXlogHeader) + (size_t) i * rb, dim, &item,
                                         &tids[n_vecs + i], &dur, xv + (size_t) i * dim);
        }
        if (xr == 0)
            xr = cuvs_cagra_extend(handle, xv, xl_replay, (int) dim, 64, target_gpu);
#ifdef CUVS_TEST_HOOKS
        if (xr == 0 && cuvs_fault("CUVS_FAULT_XLOG_REPLAY"))
            xr = -1;
#endif
        free(xv);
        if (xr != 0)
        {
            int nfail = xlog_replay_failed(db_oid, index_oid, thdr.body_crc32);

            LOG_ERROR("pg_cuvs_server: %u/%u: replaying %lld extend journal rows failed (%d of %d)\n",
                      db_oid, index_oid, (long long) xl_replay, nfail, XLOG_REPLAY_TRIES);
            if (nfail >= XLOG_REPLAY_TRIES)
            {
                LOG_ERROR("pg_cuvs_server: %u/%u: the extend journal cannot be replayed; the index is "
                          "marked stale (REINDEX it)\n", db_oid, index_oid);
                touch_stale_file(db_oid, index_oid);
                xlog_replay_done(db_oid, index_oid);
            }
            cuvs_cagra_free(handle, target_gpu);
            free(xbuf);
            free(tids);
            goto done;
        }
        xlog_replay_done(db_oid, index_oid);
        LOG_INFO("pg_cuvs_server: %u/%u: replayed %lld extended rows from the journal\n",
                 db_oid, index_oid, (long long) xl_replay);
        n_vecs += xl_replay;
    }
    free(xbuf);

    /* Soft cap: if the registry is full, evict the LRU to free a slot so this
     * reload (search-miss auto-reload) succeeds. ensure_vram above only evicts
     * under VRAM pressure; with spare VRAM but full slots it would not, leaving
     * an evicted index unable to return. */
    if (g_n_indexes >= g_max_indexes)
        (void) make_slot(target_gpu, rq);
    if (g_n_indexes >= g_max_indexes)
    {
        if (handle)       cuvs_cagra_free(handle, target_gpu);
        if (ivfpq_handle) cuvs_ivfpq_free(ivfpq_handle, target_gpu);
        free(tids);
        goto done;
    }

    IndexEntry *e = registry_new_slot();
    e->db_oid       = db_oid;
    e->index_oid    = index_oid;
    e->dim          = dim;
    e->metric       = metric;
    e->n_vecs       = n_vecs;
    e->handle       = handle;
    e->ivfpq_handle = ivfpq_handle;
    e->ivfpq_n_vecs = ivfpq_handle ? n_vecs : 0;
    e->ivfpq_vram_bytes = ivfpq_handle ? needed : 0;
    e->tids         = tids;
    build_rev_tid_map(e);   /* 3O: TID → item_id reverse map */
    e->vram_bytes  = needed;
    e->last_search = time(NULL);
    read_index_identity(g_index_dir, db_oid, index_oid, e);
    e->valid       = 1;
    e->gpu_device_id = (uint32_t)target_gpu;
    e->shard_count = 0;     /* unsharded; slot may be reused post-eviction */
    e->shards      = NULL;
    /* Delta cache starts empty; this slot may carry stale delta fields from a
     * previously evicted index. It is lazily (re)built in handle_search. */
    e->delta_idx = NULL; e->delta_rows = NULL; e->n_delta = 0;
    e->delta_generation = 0; e->delta_file = (DeltaFileStamp) {0}; e->delta_vram_bytes = 0;
    e->delta_tids_file = (DeltaFileStamp) {0};
    e->delta_n_indexed = 0; e->delta_revision = 0;
    /* Phase 3L: main BF cache starts empty; lazily built on a BF search. */
    e->main_bf_idx = NULL; e->main_bf_n = 0; e->main_bf_vram_bytes = 0;
    e->main_bf_mtime = 0; e->main_bf_generation = 0; e->bf_precision = 0;
    e->bf_verdict.valid = 0; /* #238 */
    e->warmup_state = WARMUP_HOT;
    reset_entry_stats(e);
    /* I3-B defect 3 (FACT-47): a reused slot must not carry the previous
     * occupant's EXTEND/compact counters into the reloaded instance. */
    e->n_extended      = 0;
    e->compact_count   = 0;
    e->last_compact_at = 0;
    /* I-FC (ii): just loaded from the files. Only CAGRA single is ever saved
     * by eviction; other kinds keep 0 (unused). */
    e->file_current = handle != NULL;
    if (handle && metric == CUVS_METRIC_L2)
        extra_search_attest_directory(e, root);
    if (handle)
    {
        /* the journal continues this .tids; a damaged one takes no rows (the index is stale).
         * Replayed rows are not in the files. */
        if (xl_replay > 0)
            e->file_current = 0;
        e->n_extended    = xl_replay;
        e->xlog_base_n         = thdr.n_vecs;
        e->xlog_base_crc       = thdr.body_crc32;
        e->xlog_rows           = xl_replay;
        e->xlog_replayed_synced = xs.n_durable;
        e->xlog_broken         = xs.cls == CUVS_XLOG_CORRUPT;

        /* A tombstone a compaction left behind after its save (the daemon ended before the unlink): drop
         * it now, before an EXTEND can journal a row that reuses a slot it names. */
        if (xs.cls != CUVS_XLOG_CORRUPT)
            tombstone_drop_absorbed(db_oid, index_oid, thdr.body_crc32, xl_replay);
    }

    /* Restore staleness from the .stale sidecar so a daemon restart does not
     * silently resurrect a write-stale index as fresh. */
    {
        char stale_path[512];
        struct stat st;
        stale_file_path(stale_path, sizeof(stale_path), io_dir, db_oid, index_oid);
        if (stat(stale_path, &st) == 0)
        {
            e->stale = 1;
            e->stale_since = st.st_mtime;
        }
        else
        {
            e->stale = 0;
            e->stale_since = 0;
        }
    }

    LOG_INFO("pg_cuvs_server: loaded index %u/%u (%lld vecs, %zu MB VRAM)\n",
            db_oid, index_oid, (long long)n_vecs, needed / (1024*1024));
    rc = 0;
done:
    if (ivfpq_fd >= 0)
        close(ivfpq_fd);
    if (root)
    {
        close(load.tids_fd);
        close(load.graph_fd);
        close(load.root.fd);
    }
    return rc;
}

/* I3-B usage stats file (UC-1 4c): beside the index files, a dot-name so
 * cuvs_parse_index_filename, gc_orphans and the not_resident enumeration
 * never see it as an index artifact. Written by the reclaim thread each
 * tick (tmp + fsync + rename), read once at startup. */
static void
usage_stats_path(char *out, size_t outlen, int tmp)
{
    snprintf(out, outlen, "%s/.pg_cuvs_usage_stats%s", g_index_dir, tmp ? ".tmp" : "");
}

/* Read the previous run's usage stats. Returns the count, or -1 (missing,
 * unreadable or corrupt: caller falls back to OID order) with why set. */
static int
usage_stats_load(CuvsUsageStat *out, int max, char *why, size_t whylen)
{
    char path[512];
    usage_stats_path(path, sizeof(path), 0);
    FILE *f = fopen(path, "rb");
    if (!f)
    {
        snprintf(why, whylen, "no usage stats file");
        return -1;
    }
    size_t cap = (size_t)CUVS_USAGE_STATS_MAX * 64 + 128, len = 0;
    char *buf = malloc(cap);
    if (!buf)
    {
        fclose(f);
        snprintf(why, whylen, "out of memory");
        return -1;
    }
    len = fread(buf, 1, cap, f);
    int too_big = !feof(f);
    fclose(f);
    int n = 0;
    if (too_big)
    {
        snprintf(why, whylen, "usage stats file too large");
        free(buf);
        return -1;
    }
    if (cuvs_usage_stats_parse(buf, len, out, max, &n, why, whylen) != 0)
    {
        free(buf);
        return -1;
    }
    free(buf);
    return n;
}

/* Load the keys of one startup pass in the C1 order (hot first from the
 * usage stats, else (db, idx) ascending), never evicting (LOAD_STARTUP). */
static void
startup_load_ordered(CuvsLoadKey *keys, int n, const CuvsUsageStat *st,
                     int n_st, int *loaded, int *skipped)
{
    if (n <= 0)
        return;
    int *perm = calloc((size_t)n, sizeof(int));
    if (!perm)
        return;
    cuvs_startup_order(keys, n, st, n_st, perm);
    for (int i = 0; i < n; i++)
    {
        const CuvsLoadKey *k = &keys[perm[i]];
        if (find_index(k->db_oid, k->index_oid) ||
            page_legacy_deferred(k->db_oid, k->index_oid))
            continue;
        if (load_index(k->db_oid, k->index_oid, CUVS_RQ_LOAD_STARTUP) == 0)
            (*loaded)++;
        else
        {
            (*skipped)++;
            LOG_INFO("[startup] %u/%u not loaded (no room without eviction or "
                     "invalid files); first query reloads it\n",
                     k->db_oid, k->index_oid);
        }
    }
    free(perm);
}

/* Collect "<db>_<idx>.<ext>" keys of one pass. */
static int
startup_collect(const char *ext, CuvsLoadKey **keys_out)
{
    DIR *dir = opendir(g_index_dir);
    int n = 0, cap = 64;
    CuvsLoadKey *keys = malloc(sizeof(CuvsLoadKey) * (size_t)cap);
    *keys_out = keys;
    if (!dir || !keys)
    {
        if (dir) closedir(dir);
        return 0;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL)
    {
        uint32_t db_oid, index_oid;
        int ok;
        if (strcmp(ext, "cagra") == 0)
            /* "<db_oid>_<index_oid>.cagra" only (rejects .tids and shard
             * artifacts). See cuvs_parse_index_filename. */
            ok = cuvs_parse_index_filename(ent->d_name, &db_oid, &index_oid) == 0;
        else
        {
            char tail[16] = {0};
            ok = sscanf(ent->d_name, "%u_%u.%15s", &db_oid, &index_oid, tail) == 3
                 && strcmp(tail, ext) == 0;
        }
        if (!ok)
            continue;
        if (n == cap)
        {
            CuvsLoadKey *nk = realloc(keys, sizeof(CuvsLoadKey) * (size_t)cap * 2);
            if (!nk)
                break;
            keys = nk;
            cap *= 2;
        }
        keys[n].db_oid = db_oid;
        keys[n].index_oid = index_oid;
        n++;
    }
    closedir(dir);
    *keys_out = keys;
    return n;
}

/* Scan index_dir on startup and load valid indexes without evicting any
 * (LOAD_STARTUP). The three passes keep their order (.cagra, .shards,
 * .vectors); inside a pass the previous run's usage stats decide (hot
 * first), else (db_oid, index_oid) ascending, so the resident set depends on
 * the order key and capacity only, never on readdir order (CK-36 (e)). */
static void
startup_load_indexes(void)
{
    mkdir(g_index_dir, 0700);

    CuvsUsageStat *st = NULL;
    int n_st = -1;
    char why[128] = "usage stats file disabled";
    if (g_reclaim.usage_file)
    {
        st = calloc(CUVS_USAGE_STATS_MAX, sizeof(CuvsUsageStat));
        if (st)
            n_st = usage_stats_load(st, CUVS_USAGE_STATS_MAX, why, sizeof(why));
    }
    if (n_st >= 0)
        LOG_INFO("[startup] load order: usage stats file (%d entries), hot first\n", n_st);
    else
        LOG_INFO("[startup] load order: (db_oid, index_oid) ascending (%s)\n", why);

    /* Phase 3F: sharded indexes have no base "<db>_<idx>.cagra" — discover
     * them via the ".shards" manifest. ADR-073: flat indexes have only
     * ".vectors" + ".tids". load_index branches on the files present. */
    static const char *passes[] = { "cagra", "shards", "vectors" };
    int loaded = 0, skipped = 0;
    for (int p = 0; p < 3; p++)
    {
        CuvsLoadKey *keys = NULL;
        int n = startup_collect(passes[p], &keys);
        startup_load_ordered(keys, n, st, n_st, &loaded, &skipped);
        free(keys);
    }
    free(st);
    LOG_INFO("[startup] loaded %d index(es), %d left not resident\n", loaded, skipped);

    DIR *dir;
    struct dirent *ent;

    /* Phase 3D: second pass — for indexes that have a .relfilenode sidecar
     * but no local .cagra, register as COLD and enqueue background download.
     * The daemon opens its UDS socket before these downloads complete, so
     * queries for COLD indexes get NOT_FOUND -> CPU fallback until warmup
     * finishes. */
    if (g_snapshot_uri[0] == '\0')
        return;

    dir = opendir(g_index_dir);
    if (!dir)
        return;

    while ((ent = readdir(dir)) != NULL)
    {
        uint32_t db_oid, index_oid;
        if (sscanf(ent->d_name, "%u_%u.relfilenode", &db_oid, &index_oid) != 2 ||
            page_legacy_deferred(db_oid, index_oid))
            continue;

        int already_loaded = 0;
        for (int i = 0; i < g_n_indexes; i++)
        {
            if (g_indexes[i].valid &&
                g_indexes[i].db_oid    == db_oid &&
                g_indexes[i].index_oid == index_oid)
            {
                already_loaded = 1;
                break;
            }
        }
        if (already_loaded)
            continue;

        uint32_t local_rfn = 0, local_table_oid = 0;
        read_relfilenode_sidecar(g_index_dir, db_oid, index_oid,
                                 &local_rfn, &local_table_oid);

        if (g_n_cold_indexes < g_max_indexes)
        {
            ColdIndexEntry *ce = &g_cold_indexes[g_n_cold_indexes++];
            ce->db_oid            = db_oid;
            ce->index_oid         = index_oid;
            ce->relfilenode       = local_rfn;
            ce->table_oid         = local_table_oid;
            ce->warmup_state      = WARMUP_QUEUED;
            ce->last_warmup_at    = 0;
            ce->warmup_duration_ms = 0;
            ce->download_count    = 0;
            ce->cache_miss_count  = 0;
            ce->valid             = 1;
        }

        warmup_enqueue(db_oid, index_oid, local_rfn, local_table_oid, 0);
        LOG_INFO("warmup: enqueued background download for %u/%u\n",
                 db_oid, index_oid);
    }
    closedir(dir);
}

/* ----------------------------------------------------------------
 * LRU eviction
 * ---------------------------------------------------------------- */
/* Is `e` (partly) resident on device_id? Unsharded: its single GPU. Sharded: any
 * of its shards (Phase 3G.4). */
static int
entry_on_device(const IndexEntry *e, int device_id)
{
    if (e->shard_count >= 2)
    {
        for (int s = 0; s < e->shard_count; s++)
            if (e->shards[s].valid &&
                e->shards[s].gpu_device_id == (uint32_t)device_id)
                return 1;
        return 0;
    }
    return e->gpu_device_id == (uint32_t)device_id;
}

/* ----------------------------------------------------------------
 * I3-B cache policy state (all under g_index_mutex unless noted).
 * ---------------------------------------------------------------- */
static CuvsReclaimParams g_reclaim;               /* flags + pg_cuvs_reclaim_set (tentative) */
static char     g_reclaim_src[16][16];            /* per runtime knob: flag/function */
static time_t   g_reclaim_changed_at[16];
static CuvsAdmitLog g_admit_log;                  /* BUILD_* verdicts driving F */
static uint64_t g_evict_by_reason[CUVS_MAX_GPUS][CUVS_EVICT__COUNT];
static uint64_t g_cache_drops;                    /* DROP INDEX cleanups (not evictions) */
static uint64_t g_reclaim_runs[CUVS_MAX_GPUS];
static uint64_t g_reclaim_skip_sidecar[CUVS_MAX_GPUS];
static time_t   g_last_reclaim_at[CUVS_MAX_GPUS];
static CuvsReclaimTrigger g_last_reclaim_trigger[CUVS_MAX_GPUS];
static CuvsFreeTarget g_reclaim_f[CUVS_MAX_GPUS];

static uint64_t
mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* Eviction history (C8): survives the registry entry, dropped with DROP
 * INDEX, bounded; oldest key dropped first (history_dropped). */
#define CUVS_EVICT_HISTORY_MAX 65536
typedef struct EvictHistory {
    uint32_t db_oid, index_oid;
    uint64_t evict_count;
    time_t   last_evict_at;
    int      last_evict_reason;      /* CuvsEvictReason, -1 none */
    int      last_build_self_replace;/* -1 no build recorded */
    uint64_t last_build_unloaded;
    uint64_t seq;                    /* insertion order for eviction */
} EvictHistory;
static EvictHistory *g_evict_hist;
static int      g_n_evict_hist;
static uint64_t g_evict_hist_seq;
static uint64_t g_history_dropped;

static EvictHistory *
evict_history(uint32_t db_oid, uint32_t index_oid, int create)
{
    for (int i = 0; i < g_n_evict_hist; i++)
        if (g_evict_hist[i].db_oid == db_oid && g_evict_hist[i].index_oid == index_oid)
            return &g_evict_hist[i];
    if (!create)
        return NULL;
    if (!g_evict_hist)
    {
        g_evict_hist = calloc(CUVS_EVICT_HISTORY_MAX, sizeof(EvictHistory));
        if (!g_evict_hist)
            return NULL;
    }
    int slot = g_n_evict_hist;
    if (g_n_evict_hist == CUVS_EVICT_HISTORY_MAX)
    {
        slot = 0;
        for (int i = 1; i < g_n_evict_hist; i++)
            if (g_evict_hist[i].seq < g_evict_hist[slot].seq)
                slot = i;
        g_history_dropped++;
    }
    else
        g_n_evict_hist++;
    EvictHistory *h = &g_evict_hist[slot];
    memset(h, 0, sizeof(*h));
    h->db_oid = db_oid;
    h->index_oid = index_oid;
    h->last_evict_reason = -1;
    h->last_build_self_replace = -1;
    h->seq = ++g_evict_hist_seq;
    return h;
}

static void
evict_history_drop(uint32_t db_oid, uint32_t index_oid)
{
    EvictHistory *h = evict_history(db_oid, index_oid, 0);
    if (!h)
        return;
    *h = g_evict_hist[--g_n_evict_hist];
}

/* Registry slot for a NEW entry: the slot may hold a shifted copy of another
 * index, so per-index policy state must not leak (pin, in-use count). */
static IndexEntry *
registry_new_slot(void)
{
    IndexEntry *e = &g_indexes[g_n_indexes++];
    /* registry_remove zeroes the slot past the end, so this slot is zero
     * unless it was never used; the fields are still set here so that a new
     * entry starts with no owned pointers and no per-index policy state (the
     * CAGRA reload path does not assign them all). */
    e->hnsw_idx     = NULL;
    e->rev_tids     = NULL;
    e->rev_item_ids = NULL;
    e->xlog         = NULL;
    e->pinned       = 0;
    e->inflight     = 0;
    e->file_current = 0;
    e->extra_search_generation = 0;
    e->extra_search_default_dir = 0;
    e->bf_verdict.valid = 0;            /* #238: never another index's verdict */
    e->hits         = 0;
    e->last_search  = 0;
    e->loaded_at    = time(NULL);
    return e;
}

/* Bytes evicting `e` frees on device_id: the same terms as total_vram_used. */
static size_t
entry_bytes_on(const IndexEntry *e, int device_id)
{
    size_t b = 0;
    if (e->shard_count >= 2)
    {
        for (int s = 0; s < e->shard_count; s++)
            if (e->shards[s].valid &&
                e->shards[s].gpu_device_id == (uint32_t)device_id)
                b += e->shards[s].vram_bytes + e->shards[s].bf_vram_bytes;
        if (delta_gpu_of(e) == (uint32_t)device_id)   /* same term as total_vram_used */
            b += e->delta_vram_bytes;
        return b;
    }
    if (e->gpu_device_id == (uint32_t)device_id)
        b = e->vram_bytes + e->delta_vram_bytes + e->main_bf_vram_bytes;
    return b;
}

/* EV-5 resident_bytes: registry only, build reservations excluded (R1). */
static size_t
resident_bytes(int device_id)
{
    size_t t = 0;
    for (int i = 0; i < g_n_indexes; i++)
        if (g_indexes[i].valid)
            t += entry_bytes_on(&g_indexes[i], device_id);
    return t;
}

/* Effective budget the reclaim fences use: min(logical budget, quota). */
static size_t
budget_eff_bytes(int device_id)
{
    size_t b = g_max_vram_per_gpu[device_id];
    size_t q = g_rmm_pool_limits[device_id];
    if (q > 0 && (b == 0 || q < b))
        b = q;
    return b;
}

/* ADR-091: AUTO resolved against the largest admission limit of any usable
 * GPU (cuvs_admission_resolve_auto_knn). lw is the sort large workspace
 * whichever policy holds it: managed spills it, error puts it in the pool. */
static uint32_t
cagra_resolve_auto_knn(uint32_t build_algo, int64_t n, int dim, int igd, size_t final)
{
    size_t limit = 0;

    for (int i = 0; i < n_usable_gpus(); i++)
    {
        size_t b = budget_eff_bytes(usable_gpu(i));
        if (b > limit)
            limit = b;
    }
    return cuvs_admission_resolve_auto_knn(
        build_algo, final, n, dim, g_scratch_permille, g_scratch_cap_permille,
        (uint64_t) g_scratch_cap_mb << 20,
        cuvs_lw_ub_bytes(cuvs_lw_shape_bytes(n, (uint32_t) dim, igd), g_managed_lw_margin_permille),
        limit);
}

static int
entry_is_cagra_single(const IndexEntry *e)
{
    return e->shard_count < 2 && e->handle != NULL && !e->ivfpq_handle && !e->is_flat;
}

static CuvsEvictParams
evict_params_now(void)
{
    CuvsEvictParams p = { g_reclaim.t_min_s, g_reclaim.bonus_s, g_reclaim.hits_cap };
    return p;
}

static CuvsEvictCand
entry_cand(const IndexEntry *e, int device_id)
{
    CuvsEvictCand c;
    c.db_oid    = e->db_oid;
    c.index_oid = e->index_oid;
    c.last_use  = (int64_t)e->last_search;
    c.loaded_at = (int64_t)e->loaded_at;
    c.hits      = e->hits;
    c.pinned    = e->pinned;
    c.in_use    = e->inflight;
    c.bytes     = entry_bytes_on(e, device_id);
    return c;
}

/* Bind C5/C8 observations to the same B policy state; no policy copy. */
static void
admission_cache_totals(int dev, AdmissionCacheTotals *out)
{
    CuvsEvictParams params = evict_params_now();
    int64_t now = (int64_t)time(NULL);
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < g_n_indexes; i++)
    {
        IndexEntry *e = &g_indexes[i];
        if (!e->valid || !entry_on_device(e, dev))
            continue;
        CuvsEvictCand c = entry_cand(e, dev);
        if (c.pinned)
        {
            out->pinned += c.bytes;
            out->pinned_count++;
        }
        else if (c.in_use)
        {
            out->busy += c.bytes;
            out->busy_count++;
        }
        if (!cuvs_evict_protected(&c))
        {
            out->lru += c.bytes;
            out->lru_count++;
        }
        if (cuvs_evict_eligible(&c, now, &params))
        {
            out->eligible += c.bytes;
            if (!cuvs_reclaim_skip_sidecar(cuvs_entry_sidecar_kind(g_index_dir,
                    e->db_oid, e->index_oid), entry_is_cagra_single(e), e->file_current))
                out->reclaimable += c.bytes;
        }
    }
}

/* Free `e` (index into g_indexes is compacted). Returns bytes freed on
 * device_id, or 0 with *persist_failed = 1 when its save failed (the entry
 * stays resident). Writes the [evict] line and the counters (EV-7). */
static size_t
evict_entry(IndexEntry *e, int device_id, CuvsEvictReason why, int self_replace,
            CuvsRequester rq, int *persist_failed, bool save_legacy)
{
    CuvsEvictParams pp = evict_params_now();
    CuvsEvictCand   c = entry_cand(e, device_id);
    time_t now = time(NULL);
    int eligible = cuvs_evict_eligible(&c, (int64_t)now, &pp);
    int saved = 0;
    uint64_t saved_ms = 0;
    uint32_t db = e->db_oid, idx = e->index_oid;
    size_t freed;

    if (persist_failed)
        *persist_failed = 0;
    if (save_legacy && e->compact_save_pending)
    {
        if (persist_failed)
            *persist_failed = 1;
        return 0;
    }
    freed = entry_bytes_on(e, device_id);

    if (e->shard_count >= 2)
    {
        /* Sharded: every artifact (.tids/.shards/.sNNN.cagra/.delta/.tombstone)
         * is already durable on disk, so eviction needs no save — just free the
         * whole logical index (all shards across their GPUs) as a unit. A later
         * query reloads it from the .shards manifest. `freed` counts only this
         * device's shards; freeing also releases the index's other shards. */
    }
    else if (e->ivfpq_handle)
    {
        /* 3P IVF-PQ: `.ivfpq`/`.tids` are durable on disk, so eviction needs
         * no save (save_index assumes a CAGRA handle: ADR-070). */
    }
    else if (e->is_flat)
    {
        /* ADR-073: flat's .tids + .vectors are durable on disk; MUST NOT call
         * save_index (handle == NULL -> refuses -> un-evictable). */
    }
    else
    {
        /* I-FC (v6 C1 impact 3): the files already equal the graph only when
         * file_current == 1; then the save is skipped. This is the ONLY place
         * the skip is decided (SIGTERM always saves). */
        if (save_legacy && !e->file_current)
        {
            uint64_t t0 = mono_us();
            int src = save_index(e);
            saved_ms = (mono_us() - t0) / 1000u;
            if (src != 0) {
                LOG_ERROR("[evict] save_index FAILED for %u/%u on GPU %u; skipping victim "
                          "(VRAM still holds index)\n",
                        e->db_oid, e->index_oid, e->gpu_device_id);
                g_cache_persist_fail[device_id]++;
                if (persist_failed)
                    *persist_failed = 1;
                return 0;
            }
            saved = 1;
        }
    }

    /* everything the entry holds (graph or shards, delta and main BF caches, IVF-PQ handle, CPU HNSW, TIDs, reverse map). */
    entry_release(e);

    /* ADR-086 [evict] schema (13): op gpu db idx reason requester_idx idle_s
     * protect_s hits vram_bytes saved_ms mono_us self_replace. idle_s = -1
     * for a never-searched victim. op = requester kind. */
    LOG_INFO("[evict] op=%s gpu=%d db=%u idx=%u reason=%s requester_idx=%u idle_s=%lld "
             "protect_s=%lld hits=%u vram_bytes=%zu saved_ms=%llu mono_us=%llu "
             "self_replace=%d\n",
             cuvs_requester_name(rq), device_id, db, idx, cuvs_evict_reason_name(why),
             (rq == CUVS_RQ_RECLAIM || rq == CUVS_RQ_MANUAL) ? 0u : g_cur_requester_idx,
             c.last_use ? (long long)(now - c.last_use) : -1LL,
             (long long)cuvs_evict_protect_s(c.hits, pp.t_min_s, pp.bonus_s, pp.hits_cap),
             c.hits, freed, (unsigned long long)saved_ms,
             (unsigned long long)mono_us(), self_replace);
    (void) eligible;
    (void) saved;

    if (!self_replace && rq != CUVS_RQ_RECLAIM && rq != CUVS_RQ_MANUAL)
        record_eviction_notice(db, idx, c.last_use ? (int64_t)(now - c.last_use) : -1,
            cuvs_evict_protect_s(c.hits, pp.t_min_s, pp.bonus_s, pp.hits_cap), why);

    registry_remove(e);

    g_cache_evictions[device_id]++;
    g_evict_by_reason[device_id][why]++;
    {
        EvictHistory *h = evict_history(db, idx, 1);
        if (h)
        {
            h->evict_count++;
            h->last_evict_at = now;
            h->last_evict_reason = (int)why;
        }
    }
    return freed;
}

/* Keys a make-room pass must not pick again (their save failed). */
typedef struct EvictSkip { uint32_t db_oid, index_oid; } EvictSkip;
typedef struct EvictTarget
{
    EvictSkip legacy;
    PageCagraGraph *page;
} EvictTarget;

static int
evict_skipped(const EvictSkip *sk, int n, const IndexEntry *e)
{
    for (int i = 0; i < n; i++)
        if (sk[i].db_oid == e->db_oid && sk[i].index_oid == e->index_oid)
            return 1;
    return 0;
}

#ifdef CUVS_CAGRA_FOLD_ENABLED
static uint64_t page_fold_unoffered_bytes_locked(int device);
static size_t page_fold_reclaim_unoffered_locked(int device);
#endif

/*
 * Free `need` bytes on device_id for requester rq under the C1 RQ table:
 * one pre-summed pick (nothing evicted on a reject), then victims in order.
 * A victim whose save fails is skipped and the pick is redone for the
 * remainder (EV-3/EV-4 save-failure rule). slot_mode treats every entry as
 * 1 "byte" so the same rules choose a registry slot (reason `slot`).
 * A preview stops after the policy pick, before returning any resources.
 * Returns 0 when satisfied, -1 otherwise; *pick_out gets the last pick.
 */
static int
make_room(int device_id, CuvsRequester rq, uint64_t need, int slot_mode,
          CuvsEvictPick *pick_out, bool allow_fold_candidates, bool preview)
{
    EvictSkip skip[64];
    int n_skip = 0;
    CuvsEvictPick dummy;
    if (!pick_out)
        pick_out = &dummy;
    memset(pick_out, 0, sizeof(*pick_out));

    for (int round = 0; round < 64 && need > 0; round++)
    {
        int n = 0;
        size_t capacity = (size_t) g_n_indexes + g_n_page_graphs + 1;
        CuvsEvictCand *cands = calloc(capacity, sizeof(*cands));
        int *victims = calloc(capacity, sizeof(*victims));
        CuvsEvictReason *reasons = calloc(capacity, sizeof(*reasons));
        EvictTarget *keys = calloc(capacity, sizeof(*keys));
        if (!cands || !victims || !reasons || !keys)
        {
            free(cands); free(victims); free(reasons); free(keys);
            return -1;
        }
        for (int i = 0; i < g_n_indexes; i++)
        {
            IndexEntry *e = &g_indexes[i];
            if (!e->valid || !entry_on_device(e, device_id) || evict_skipped(skip, n_skip, e))
                continue;
            cands[n] = entry_cand(e, device_id);
            if (slot_mode)
                cands[n].bytes = 1;
            else if (cands[n].bytes == 0)
                continue;   /* evicting it frees no VRAM on this device */
            keys[n].legacy.db_oid = e->db_oid;
            keys[n].legacy.index_oid = e->index_oid;
            n++;
        }
        for (PageCagraGraph *page = slot_mode ? NULL : g_page_graphs; page; page = page->next)
        {
            bool superseded;

            if (page->gpu != device_id || !page_graph_reclaimable(page))
                continue;
            superseded = page_superseded_since_use(page);
            cands[n] = (CuvsEvictCand) {
                .db_oid = page->db_oid, .index_oid = page->index_oid,
                .last_use = superseded ? 0 : page->last_search,
                .loaded_at = superseded ? 0 : page->loaded_at,
                .hits = page->hits,
                .bytes = page->bytes + page->bf_bytes[0] + page->bf_bytes[1],
            };
            keys[n].page = page;
            n++;
        }
        CuvsEvictRequest req;
        memset(&req, 0, sizeof(req));
        req.rq = rq;
        req.scope = g_reclaim.scope;
        req.soft_evict = g_reclaim.soft_evict;
        req.need = need;
#ifdef CUVS_CAGRA_FOLD_ENABLED
        uint64_t fold_bytes = allow_fold_candidates ? page_fold_unoffered_bytes_locked(device_id) : 0;
        req.need -= fold_bytes < need ? fold_bytes : need;
#else
        (void) allow_fold_candidates;
#endif
        req.now = (int64_t)time(NULL);
        CuvsEvictParams pp = evict_params_now();
        cuvs_evict_pick(cands, n, &pp, &req, victims, reasons, pick_out);
        if (pick_out->verdict != CUVS_EVICT_OK)
        {
            free(cands); free(victims); free(reasons); free(keys);
            return -1;
        }
        if (preview)
        {
            free(cands); free(victims); free(reasons); free(keys);
            return 0;
        }
        int failed = 0;
#ifdef CUVS_CAGRA_FOLD_ENABLED
        /* Only apply the credit after the ordinary policy approves the
         * remainder. Its candidate list still excludes both fold parents. */
        while (need > req.need)
        {
            size_t reclaimed = page_fold_reclaim_unoffered_locked(device_id);

            if (!reclaimed)
            {
                free(cands); free(victims); free(reasons); free(keys);
                return -1;
            }
            need = reclaimed >= need ? 0 : need - reclaimed;
        }
#endif
        for (int v = 0; v < pick_out->n_victims && need; v++)
        {
            EvictTarget key = keys[victims[v]];
            uint64_t unit = slot_mode ? 1 : cands[victims[v]].bytes;
            if (key.page)
            {
                PageCagraGraph **link = &g_page_graphs;

                while (*link && *link != key.page)
                    link = &(*link)->next;
                if (*link && page_graph_reclaimable(*link))
                {
                    LOG_INFO("[page-evict] %u/%u incarnation=%016llx bytes=%llu\n",
                             key.page->db_oid, key.page->index_oid,
                             (unsigned long long) key.page->index_nonce,
                             (unsigned long long) unit);
                    free_page_graph(link);
                    need = unit >= need ? 0 : need - unit;
                }
                continue;
            }
            EvictSkip k = key.legacy;
            IndexEntry *e = find_index(k.db_oid, k.index_oid);
            int pf = 0;
            if (!e)
                continue;
            CuvsEvictReason why = reasons[v];
            if (slot_mode && why != CUVS_EVICT_SOFT)
                why = CUVS_EVICT_SLOT;
            if (evict_entry(e, device_id, why, 0, rq, &pf, true) == 0 && pf)
            {
                /* Stop here and re-pick the remainder: victims not yet
                 * evicted stay candidates, and a re-pick that rejects leaves
                 * them resident (nothing evicted on a reject). */
                if (n_skip < 64)
                    skip[n_skip++] = k;
                failed = 1;
                break;
            }
            need = unit >= need ? 0 : need - unit;
        }
        free(cands); free(victims); free(reasons); free(keys);
        if (!failed)
            return need == 0 ? 0 : -1;
    }
    return need == 0 ? 0 : -1;
}

/* Registry slot cap (soft LRU working-set cap). Returns 1 if a slot is free
 * afterwards. BUILD_* with scope none never evicts (registry-full fallback). */
static int
make_slot(int device_id, CuvsRequester rq)
{
    if (g_n_indexes < g_max_indexes)
        return 1;
    (void) make_room(device_id, rq, 1, 1, NULL, false, false);
    return g_n_indexes < g_max_indexes;
}

/* Evict one victim the rules allow for rq on device_id; bytes freed or 0.
 * Kept for the post-admission OOM retry loops I3-A removes: with build
 * scope none it frees nothing, so those loops no longer evict residents. */
static size_t
evict_lru(int device_id, CuvsRequester rq)
{
    size_t before = resident_bytes(device_id) + g_page_graph_bytes[device_id];
    if (make_room(device_id, rq, 1, 0, NULL, false, false) != 0)
        return 0;
    size_t after = resident_bytes(device_id) + g_page_graph_bytes[device_id];
    return before > after ? before - after : 0;
}

/* Call under g_index_mutex, immediately after successful admission and before
 * unlocking for a build; release under the same mutex on success or failure. */
static void
reserve_build_vram(size_t needed, int device_id)
{
    g_pending_build_vram[device_id] += needed;
    g_pending_build_count[device_id]++;
    if (g_rmm_pool_limits[device_id] > 0)
        g_pending_rmm_build_vram[device_id] += needed;
}

static void
release_build_vram(size_t needed, int device_id)
{
    g_pending_build_vram[device_id] -= needed;
    if (g_pending_build_count[device_id] > 0)
        g_pending_build_count[device_id]--;
    if (g_rmm_pool_limits[device_id] > 0)
        g_pending_rmm_build_vram[device_id] -= needed;
}

#ifdef CUVS_CAGRA_FOLD_ENABLED
static int
page_fold_should_yield(void *context)
{
    const int device = *(const int *) context;

    return __atomic_load_n(&g_fold_waiters[device], __ATOMIC_SEQ_CST) != 0;
}

static uint32_t
page_fold_active_devices_locked(void)
{
    uint32_t devices = 0;

    for (int dev = 0; dev < CUVS_MAX_GPUS; ++dev)
        if (g_fold_active[dev])
            devices |= UINT32_C(1) << dev;
    return devices;
}

static PageCagraGraph *
page_fold_unoffered_parent_locked(int device)
{
    for (PageCagraGraph *parent = g_page_graphs; parent; parent = parent->next)
    {
        const PageCagraGraph *candidate = parent->fold_candidate;

        if (parent->gpu == device && candidate && candidate->bytes &&
            !candidate->fold_protected_us && !candidate->fold_seen_by_pg)
            return parent;
    }
    return NULL;
}

static uint64_t
page_fold_unoffered_bytes_locked(int device)
{
    uint64_t bytes = 0;

    for (const PageCagraGraph *parent = g_page_graphs; parent; parent = parent->next)
    {
        const PageCagraGraph *candidate = parent->fold_candidate;

        if (parent->gpu == device && candidate &&
            !candidate->fold_protected_us && !candidate->fold_seen_by_pg)
            bytes = cuvs_admission_sat_add(bytes, candidate->bytes);
    }
    return bytes;
}

/* Leave ordinary placement alone if that device can fit. If it cannot,
 * consider devices whose reclaimable READY candidates cover the shortfall. */
static int
pick_gpu_for_build(size_t needed, CuvsRequester rq)
{
    int preferred = pick_gpu_for_index(needed);
    int alternative = -1;
    uint64_t best_room = 0;

    for (int i = 0; preferred >= 0 && i < n_usable_gpus(); ++i)
    {
        int dev = usable_gpu(i);
        uint64_t reclaimable = page_fold_unoffered_bytes_locked(dev);
        uint64_t limit = budget_eff_bytes(dev);

        if (!reclaimable || (limit && needed > limit))
            continue;
        uint64_t free = gpu_free_vram_bytes(dev);
        uint64_t projected_used = cuvs_admission_sat_add(total_vram_used(dev), needed);
        uint64_t physical_short = needed > free ? needed - free : 0;
        uint64_t budget_short = limit && projected_used > limit ? projected_used - limit : 0;
        uint64_t room = cuvs_admission_sat_add(free, reclaimable);
        if (limit)
        {
            uint64_t used = total_vram_used(dev);
            uint64_t still_used = used > reclaimable ? used - reclaimable : 0;
            uint64_t remaining = still_used < limit ? limit - still_used : 0;

            if (remaining < room)
                room = remaining;
        }
        if (room < needed)
        {
            uint64_t shortfall = physical_short > budget_short ? physical_short : budget_short;

            /* A child that cannot cover the shortfall alone can still fit
             * together with the victims already allowed by this request's
             * policy. Use the same pick as admission, without freeing here. */
            if (make_room(dev, rq, shortfall, 0, NULL, true, true) != 0)
                continue;
            room = needed;
        }
        if (room >= needed && room > best_room)
        {
            best_room = room;
            alternative = dev;
        }
    }
    if (alternative >= 0)
    {
        uint64_t limit = budget_eff_bytes(preferred);
        uint64_t used = total_vram_used(preferred);

        if (gpu_free_vram_bytes(preferred) < needed ||
            (limit && (used >= limit || needed > limit - used)))
            return alternative;
    }
    return preferred;
}

/* Under admission pressure only. READY and preview lookup use the same
 * mutex. Free the unexposed child before returning its charge to admission. */
static size_t
page_fold_reclaim_unoffered_locked(int device)
{
    PageCagraGraph *parent = page_fold_unoffered_parent_locked(device);

    if (!parent)
        return 0;
    PageCagraGraph *candidate = parent->fold_candidate;
    size_t bytes = candidate->bytes;
    parent->fold_candidate = NULL;
    parent->fold_retry_after = admission_mono_us() + UINT64_C(1000000);
    LOG_INFO("[page_fold_reclaim] gpu=%d db=%u index=%u bytes=%zu\n",
             device, parent->db_oid, parent->index_oid, candidate->bytes);
    release_page_graph_resources(candidate);
    finish_page_graph_dispose(candidate);
    return bytes;
}

/* Call with the registry lock held. After a wait, callers re-resolve all
 * registry pointers and admission state while still holding the lock.
 * A sharded build can use any allowed device, including its fallback. */
static bool
page_fold_wait_locked(int device, int client_fd, const CuvsCmdFrame *cmd, const char *op)
{
    uint64_t start;
    uint32_t devices = 0;
    bool withdrawn = false;

    if (device >= 0)
        devices = UINT32_C(1) << device;
    else
        for (int i = 0; i < n_usable_gpus(); ++i)
            devices |= UINT32_C(1) << usable_gpu(i);
    if (!(page_fold_active_devices_locked() & devices))
        return true;
    start = admission_mono_us();
    for (int dev = 0; dev < CUVS_MAX_GPUS; ++dev)
        if (devices & (UINT32_C(1) << dev))
            __atomic_fetch_add(&g_fold_waiters[dev], 1, __ATOMIC_SEQ_CST);
    for (;;)
    {
        struct timespec wake;
        struct pollfd peer = {.fd = client_fd, .events = 0};

        if (poll(&peer, 1, 0) > 0 && (peer.revents & (POLLHUP | POLLERR | POLLNVAL)))
        {
            withdrawn = true;
            break;
        }
        if (!(page_fold_active_devices_locked() & devices))
            break;
        clock_gettime(CLOCK_REALTIME, &wake);
        wake.tv_nsec += 100000000;
        if (wake.tv_nsec >= 1000000000)
        {
            wake.tv_nsec -= 1000000000;
            ++wake.tv_sec;
        }
        pthread_cond_timedwait(&g_fold_finished, &g_index_mutex, &wake);
    }
    for (int dev = 0; dev < CUVS_MAX_GPUS; ++dev)
        if (devices & (UINT32_C(1) << dev))
            __atomic_fetch_sub(&g_fold_waiters[dev], 1, __ATOMIC_SEQ_CST);
    uint64_t finished = admission_mono_us();
    LOG_INFO("[page_fold_admission] op=%s db=%u index=%u gpu=%d wait_us=%llu withdrawn=%d gpu_mask=%X"
             " daemon_id=%llu request_id=%llu wait_started_us=%llu mono_us=%llu\n",
             op, cmd->db_oid, cmd->index_oid, device,
             (unsigned long long) (finished - start), withdrawn, devices,
             (unsigned long long) g_page_daemon_id, (unsigned long long) t_fold_request_id,
             (unsigned long long) start, (unsigned long long) finished);
    return !withdrawn;
}
#else
#define pick_gpu_for_build(needed, rq) pick_gpu_for_index(needed)
#endif

static bool
page_bf_busy_locked(uint32_t devices)
{
    for (int device = 0; device < CUVS_MAX_GPUS; ++device)
        if ((devices & (UINT32_C(1) << device)) && g_page_bf_claim[device])
            return true;
    return false;
}

static uint32_t
page_bf_usable_devices(void)
{
    uint32_t devices = 0;

    for (int i = 0; i < n_usable_gpus(); ++i)
        devices |= UINT32_C(1) << usable_gpu(i);
    return devices;
}

/* Give foreground admission priority over another optional copy. Check the
 * peer even on the wake that clears the last claim. */
static bool
page_bf_wait_locked(uint32_t devices, int client_fd)
{
    bool withdrawn = false;

    for (int device = 0; device < CUVS_MAX_GPUS; ++device)
        if (devices & (UINT32_C(1) << device))
            ++g_page_bf_waiters[device];
    while (!g_shutdown)
    {
        struct timespec wake;
        struct pollfd peer = {.fd = client_fd, .events = 0};

        if (poll(&peer, 1, 0) > 0 && (peer.revents & (POLLHUP | POLLERR | POLLNVAL)))
        {
            withdrawn = true;
            break;
        }
        if (!page_bf_busy_locked(devices))
            break;
        clock_gettime(CLOCK_REALTIME, &wake);
        wake.tv_nsec += 100000000;
        if (wake.tv_nsec >= 1000000000)
        {
            wake.tv_nsec -= 1000000000;
            ++wake.tv_sec;
        }
        pthread_cond_timedwait(&g_page_bf_finished, &g_index_mutex, &wake);
    }
    for (int device = 0; device < CUVS_MAX_GPUS; ++device)
        if (devices & (UINT32_C(1) << device))
            --g_page_bf_waiters[device];
    return !withdrawn && !g_shutdown;
}

/* Resolve placement and free capacity after waiting, before any eviction.
 * BUILD may choose any usable GPU, including a fallback device. */
static bool
page_wait_before_build_locked(int client_fd, const CuvsCmdFrame *cmd, const char *op)
{
    uint32_t devices = page_bf_usable_devices();

#ifndef CUVS_CAGRA_FOLD_ENABLED
    (void) cmd;
    (void) op;
#endif
    for (;;)
    {
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (!page_fold_wait_locked(-1, client_fd, cmd, op))
            return false;
#endif
        if (!page_bf_busy_locked(devices))
            return true;
        if (!page_bf_wait_locked(devices, client_fd))
            return false;
    }
}

/* EXTEND and COMPACT currently allocate without a separate physical
 * reservation. Drain page work before they enter the SDK, and resolve the
 * legacy entry again after every wait because its registry slot may move. */
static bool
page_wait_before_legacy_mutation_locked(int client_fd, const CuvsCmdFrame *cmd,
                                         const char *op, IndexEntry **result,
                                         int *fold_waited_device)
{
#ifndef CUVS_CAGRA_FOLD_ENABLED
    (void) op;
    (void) fold_waited_device;
#endif
    for (;;)
    {
        IndexEntry *entry = find_index(cmd->db_oid, cmd->index_oid);

        if (entry && entry->handle)
        {
            int device = (int) entry->gpu_device_id;

#ifdef CUVS_CAGRA_FOLD_ENABLED
            if (g_fold_active[device])
            {
                if (fold_waited_device)
                    *fold_waited_device = device;
                if (!page_fold_wait_locked(device, client_fd, cmd, op))
                    return false;
                continue;
            }
#endif
            if (g_page_bf_claim[device])
            {
                if (!page_bf_wait_locked(UINT32_C(1) << device, client_fd))
                    return false;
                continue;
            }
        }
        *result = entry;
        return true;
    }
}

/* Reason for a failed pre-summed pick (nothing was evicted). AR5: the
 * requester's set is short but the EV-1-only set would fit. Otherwise the
 * part no permissible eviction can free decides: the pool shortfall when it
 * exceeds every evictable byte (AR8, owner decision 2026-11-09), else the
 * physical (AR4) or logical-budget (AR3) shortfall, whichever is larger. */
static int
pick_reason(const CuvsEvictPick *pk, int physical_phase, uint64_t pool_short)
{
    if (pk->verdict == CUVS_EVICT_AR5)
        return CUVS_ADMISSION_AR5;
    if (pool_short > 0 && pk->lru_total < pool_short)
        return CUVS_ADMISSION_AR8;
    return physical_phase ? CUVS_ADMISSION_AR4 : CUVS_ADMISSION_AR3;
}

/* RMM pool used bytes now (0 without a pool): the AR8 pool_used when the
 * admission re-evaluates after an eviction or a self-replace unload. */
static uint64_t
admission_pool_used_now(int device_id)
{
    CuvsRmmPoolStats st;
    return cuvs_rmm_pool_stats(device_id, &st) == 0 ? st.used_bytes : 0;
}

/* For a pool shortfall (ADR-089 amendment, SR-B1): no allocator
 * outside admission may grow this device's pool between the shortfall
 * snapshot, make_room and the post-eviction re-read. Those allocators are
 * admitted CAGRA builds (g_pending_rmm_build_vram, g_lw_pending) and the
 * lock-free GPU jobs (g_unlocked_gpu_jobs, entry inflight); every other
 * allocation path is admitted under g_index_mutex, held here. */
static int
pool_allocators_quiet(int device_id)
{
    unsigned bf_allocators = 0;

    if (g_pending_rmm_build_vram[device_id] != 0 || g_lw_pending[device_id] != 0 ||
        g_page_bf_claim[device_id] != 0)
        return 0;
    /* BF reservations identify their CUDA device; unrelated unlocked jobs
     * still prevent using an optimistic allocator snapshot. */
    for (int dev = 0; dev < CUVS_MAX_GPUS; ++dev)
        bf_allocators += g_page_bf_claim[dev] != 0;
    if (g_unlocked_gpu_jobs != bf_allocators)
        return 0;
    for (int i = 0; i < g_n_indexes; i++)
        if (g_indexes[i].valid && g_indexes[i].inflight > 0 &&
            entry_on_device(&g_indexes[i], device_id))
            return 0;
    return 1;
}

/* True when a page BF copy holds capacity on a device that cannot also
 * take this reload without evicting. */
static bool
page_bf_reload_short_locked(int device_id, size_t needed)
{
    size_t budget = g_max_vram_per_gpu[device_id];
    size_t used = total_vram_used(device_id);

    if (!g_page_bf_claim[device_id])
        return false;
    return (budget > 0 && used + needed > budget) || needed > gpu_free_vram_bytes(device_id);
}

/* Ensure there is enough VRAM on `device_id` for `needed` bytes, evicting
 * only what the requester's rules allow (v6 C1 RQ table). The requester is
 * mandatory: a caller that omits it does not compile (CK-36 (a)). */
static int
ensure_vram(size_t needed, int device_id, CuvsRequester rq, CuvsAdmissionFields *rej,
            AdmitLine *line)
{
    size_t budget = g_max_vram_per_gpu[device_id];
    size_t quota = g_rmm_pool_limits[device_id];
    size_t pending = quota > 0 ? g_pending_rmm_build_vram[device_id] : 0;
    size_t beff = budget_eff_bytes(device_id);
#ifdef CUVS_CAGRA_FOLD_ENABLED
retry_fold_reclaim:
#endif
    if (line && !line->cache_valid)
    {
        admission_cache_totals(device_id, &line->cache);
        line->cache_valid = 1;
    }
    /* UC-1 6b / r18 B-9: a reload softly evicts even when another build's
     * pending reservation is what makes it short. */
    int soft_load = (rq == CUVS_RQ_LOAD || rq == CUVS_RQ_LOAD_SHARD) &&
                    g_reclaim.soft_evict;
    CuvsEvictPick pk;
    memset(&pk, 0, sizeof(pk));

    g_last_admit_reason = CUVS_ADMISSION_NONE;
    /* Cannot fit in any state: evict nothing (AR0). */
    if (beff > 0 && needed > beff)
    {
        g_last_admit_reason = CUVS_ADMISSION_AR0;
        goto admission_rejected;
    }
    /* Reject impossible concurrent reservations before touching healthy LRUs.
     * Allocation may already reflect part of pending: retaining it until the
     * build returns deliberately makes admission conservative, never looser. */
    if (quota > 0 && (pending > quota || needed > quota - pending))
    {
        g_last_admit_reason = CUVS_ADMISSION_AR1;
        goto admission_rejected;
    }
    /* Both shortfalls shrink together when an index is evicted, so one
     * pre-summed pick covers the larger of them: no partial eviction followed
     * by a reject from a later check (ADR-086 "nothing evicted on reject"). */
    size_t used = total_vram_used(device_id);
    uint64_t budget_short = (budget > 0 && used + needed > budget) ? used + needed - budget : 0;
    size_t fr = gpu_free_vram_bytes(device_id);
    uint64_t phys_short = needed > fr ? needed - fr : 0;
    /* Optional BF must not make a reload evict an entry. A reload can use
     * the selected device if its headroom covers both allocations. */
    if ((rq == CUVS_RQ_LOAD || rq == CUVS_RQ_LOAD_SHARD ||
         rq == CUVS_RQ_LOAD_WARMUP || rq == CUVS_RQ_LOAD_STARTUP) &&
        page_bf_reload_short_locked(device_id, needed))
    {
        g_last_admit_reason = CUVS_ADMISSION_AR2;
        goto admission_rejected;
    }
    /* An unlocked builder can allocate between observations: do not evict on
     * that transient pressure, except for a soft reload (UC-1 6b, r18 B-9). */
    if (phys_short > 0 && pending > 0 && !soft_load)
    {
        g_last_admit_reason = CUVS_ADMISSION_AR2;
        goto admission_rejected;
    }
    /* AR6/7 consume the original pre-eviction observation once per build.
     * A self-replace second admission reuses it, never a more permissive one. */
    uint64_t pool_short = 0;
    if (rq == CUVS_RQ_BUILD_CAGRA && line)
    {
        CuvsAdmissionReason wr;
        if (!line->workspace_valid)
        {
            wr = lw_admission_check(device_id, needed, line->knn, line->n, line->dim,
                                     (int)line->igd, &line->workspace);
            line->workspace_valid = 1;
        }
        else
            wr = cuvs_admission_workspace_check(&line->workspace);
        /* AR8 inputs (ADR-089): the pool must hold what is resident now
         * (pool_used), what admitted builds hold (N_m in
         * g_pending_rmm_build_vram, lw_ub in g_lw_pending), and this build's
         * N_m plus headroom. lw_ub of this build is not a term: the managed
         * large_workspace is not pool memory. pool_used is the pre-eviction
         * snapshot AR6/AR7 read; a re-evaluation (self-replace after its
         * unload) reads the pool again. */
        line->pool_need = needed;
        line->pool_used = line->pool_valid ? admission_pool_used_now(device_id)
                                           : line->workspace.pool_used;
        line->pool_headroom = cuvs_admission_build_headroom(needed,
                                                            g_rmm_build_headroom_permille);
        line->pool_pending = cuvs_admission_sat_add(pending, g_lw_pending[device_id]);
        line->pool_valid = 1;
        /* AR6/AR7 before any eviction: a refusal evicts nothing. */
        if (wr != CUVS_ADMISSION_NONE)
        {
#ifdef CUVS_CAGRA_FOLD_ENABLED
            uint64_t reclaimable = page_fold_unoffered_bytes_locked(device_id);
            CuvsAdmissionWorkspaceInput projected = line->workspace;

            if (quota)
                projected.pool_used -= reclaimable < projected.pool_used ? reclaimable : projected.pool_used;
            else
                projected.phys_free = cuvs_admission_sat_add(projected.phys_free, reclaimable);
            if (!line->self_res && reclaimable &&
                cuvs_admission_workspace_check(&projected) == CUVS_ADMISSION_NONE &&
                page_fold_reclaim_unoffered_locked(device_id))
            {
                line->cache_valid = line->workspace_valid = line->pool_valid = 0;
                goto retry_fold_reclaim;
            }
#endif
            g_last_admit_reason = wr;
            goto admission_rejected;
        }
        /* Owner decision 2026-11-09: a pool shortfall goes to the scope pick
         * below with the other two, so the scope may evict for it. Eviction
         * frees resident pool bytes only: a shortfall above pool_used is AR8
         * now, nothing evicted. */
        pool_short = cuvs_admission_pool_shortfall(quota, line->pool_pending, line->pool_used,
                                                   needed, line->pool_headroom);
        line->pool_short = pool_short;
        line->pool_bound = pool_short > budget_short && pool_short > phys_short;
        if (pool_short > line->pool_used)
        {
            g_last_admit_reason = CUVS_ADMISSION_AR8;
            goto admission_rejected;
        }
        /* While another pool allocator is active, a post-eviction AR8
         * would not mean the eviction under-delivered, and the eviction would
         * be a false one (ADR-086: nothing evicted on reject). AR8 now. */
        if (pool_short > 0 && !pool_allocators_quiet(device_id))
        {
            g_last_admit_reason = CUVS_ADMISSION_AR8;
            goto admission_rejected;
        }
    }
    uint64_t need = budget_short > phys_short ? budget_short : phys_short;
    if (pool_short > need)
        need = pool_short;
    bool allow_fold_candidates = false;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    allow_fold_candidates = (!line || !line->self_res) &&
        (rq == CUVS_RQ_BUILD_CAGRA || rq == CUVS_RQ_BUILD_IVFPQ || rq == CUVS_RQ_BUILD_SHARD);
#endif
    if (need > 0 && make_room(device_id, rq, need, 0, &pk, allow_fold_candidates, false) != 0)
    {
        g_last_admit_reason = pick_reason(&pk, phys_short > budget_short, pool_short);
        goto admission_rejected;
    }
    /* AR8 after eviction: the freed entry bytes need not equal the pool bytes
     * returned (a reloaded index is registered at a graph_degree-64 estimate),
     * so the pool is read again. */
    if (pool_short > 0)
    {
        line->pool_used = admission_pool_used_now(device_id);
        if (cuvs_admission_pool_refuses(quota, line->pool_pending, line->pool_used,
                                        needed, line->pool_headroom))
        {
            g_last_admit_reason = CUVS_ADMISSION_AR8;
            goto admission_rejected;
        }
    }
    if (budget > 0 && total_vram_used(device_id) + needed > budget)
    {
        g_last_admit_reason = CUVS_ADMISSION_AR3;
        goto admission_rejected;
    }
    if (needed > gpu_free_vram_bytes(device_id))
    {
        g_last_admit_reason = CUVS_ADMISSION_AR4;
        goto admission_rejected;
    }
    return 0;
admission_rejected:
    if (rej)
    {
        admission_fill(rej, (CuvsAdmissionReason)g_last_admit_reason,
                       needed, device_id);
        if (line && line->workspace_valid)
            admission_workspace_fields(rej, &line->workspace);
        if (line)
            admission_pool_fields(rej, line, device_id);
        if (g_last_admit_reason == CUVS_ADMISSION_AR5 &&
            (rq == CUVS_RQ_LOAD || rq == CUVS_RQ_LOAD_SHARD))
        {
            AdmissionCacheTotals totals;
            admission_cache_totals(device_id, &totals);
            rej->present &= ~(CUVS_ADM_F_S | CUVS_ADM_F_R);
            rej->present |= CUVS_ADM_F_W;
            rej->w = pk.wait;
            rej->e_mib = cuvs_admission_mib(totals.pinned + totals.busy);
            rej->e_cnt = cuvs_admission_count(totals.pinned_count + totals.busy_count);
        }
    }
    return -1;
}

static void note_self_replace_failure(uint32_t index_oid, uint64_t self_unloaded);

/* NOTICE text for REINDEX self-replace (decision UC-1 2a, exact wording).
 * Delivered through I3-A's notice_out; until that lands it is logged. */
static __thread char g_build_notice[512];
static __thread char g_build_notice_detail[512];
static __thread char t_lw_notice[512];
static __thread uint32_t t_notice_index_oid;
static __thread uint64_t t_notice_self_unloaded;
static __thread int t_self_replace_failure_noted;

static void
clear_build_notices(void)
{
    g_build_notice[0] = g_build_notice_detail[0] = t_lw_notice[0] = '\0';
    t_evict_notices[0] = '\0';
    t_notice_index_oid = 0;
    t_notice_self_unloaded = 0;
    t_self_replace_failure_noted = 0;
}


/*
 * BUILD_CAGRA admission with REINDEX self-replace (UC-1 2a, KB-26): when the
 * build does not fit, the same (db, index) resident copy on this GPU counts
 * as free (self_free) if it is not pinned or in use; the copy is then
 * unloaded (saved first unless file_current) and the build admitted. Other
 * indexes are never evicted by this path. *unloaded = bytes freed (0 = no
 * self-replace).
 */
static int
admit_build_cagra(size_t needed, int device_id, uint32_t db_oid,
                  uint32_t index_oid, uint64_t *unloaded, AdmitLine *line)
{
    *unloaded = 0;
    line->workspace_valid = 0;
    line->pool_valid = 0;
    line->pool_short = 0;
    line->pool_bound = 0;
    line->cache_valid = 0;
    line->self_res = 0;
    g_build_notice[0] = '\0';
    g_build_notice_detail[0] = '\0';
    t_notice_index_oid = index_oid;
    g_cur_requester_idx = index_oid;
    if (ensure_vram(needed, device_id, CUVS_RQ_BUILD_CAGRA, NULL, line) == 0)
        return 0;
    int reason = g_last_admit_reason;
    IndexEntry *old = find_index(db_oid, index_oid);
    int has_old = old && old->valid && entry_on_device(old, device_id) &&
                  old->inflight == 0;
    uint64_t old_bytes = has_old ? entry_bytes_on(old, device_id) : 0;

    /* Shortfall without the old copy, under the same three checks as
     * ensure_vram (quota/pending are unaffected by residents). */
    size_t budget = g_max_vram_per_gpu[device_id];
    size_t used = total_vram_used(device_id);
    size_t fr = gpu_free_vram_bytes(device_id);
    uint64_t shortfall = 0;
    if (budget > 0 && used + needed > budget)
        shortfall = used + needed - budget;
    if (needed > fr && needed - fr > shortfall)
        shortfall = needed - fr;
    /* ADR-089 open decision (self_res against the pool) stays conservative:
     * a build whose pool is short never self-replaces, whatever the reason
     * (AR8, or AR5/AR3/AR4 since the 2026-11-09 order); shortfall above
     * counts no pool term, so unloading could not be shown to suffice. */
    if (reason == CUVS_ADMISSION_AR0 || reason == CUVS_ADMISSION_AR1 ||
        reason == CUVS_ADMISSION_AR2 || reason == CUVS_ADMISSION_AR6 ||
        reason == CUVS_ADMISSION_AR7 || reason == CUVS_ADMISSION_AR8 ||
        line->pool_short > 0 ||
        cuvs_self_replace_decide(shortfall, has_old, has_old && old->pinned,
                                 old_bytes, g_reclaim.self_replace)
            != CUVS_SELF_REPLACE)
    {
        g_last_admit_reason = reason;
        return -1;
    }
    int pf = 0;
    size_t freed = evict_entry(old, device_id, CUVS_EVICT_ADMIT_BUILD, 1,
                               CUVS_RQ_BUILD_CAGRA, &pf, true);
    if (pf)
    {
        g_last_admit_reason = reason;
        return -1;
    }
    *unloaded = freed;
    t_notice_self_unloaded = freed;
    line->self_res = freed;
    {
        char label[32];
        /* Room for the build before the old copy was counted: the smaller of
         * the logical-budget room and the physical free bytes. */
        uint64_t room = fr;
        if (budget > 0)
        {
            uint64_t lroom = budget > used ? budget - used : 0;
            if (lroom < room)
                room = lroom;
        }
        snprintf(label, sizeof(label), "index %u", index_oid);
        (void) cuvs_self_replace_notice(g_build_notice, sizeof(g_build_notice),
                                        g_build_notice_detail, sizeof(g_build_notice_detail),
                                        label, needed, room);
    }
    LOG_INFO("[self_replace] db=%u idx=%u unloaded=%zu notice=\"%s\" detail=\"%s\"\n",
             db_oid, index_oid, freed, g_build_notice, g_build_notice_detail);
    if (ensure_vram(needed, device_id, CUVS_RQ_BUILD_CAGRA, NULL, line) == 0)
        return 0;
    /* The estimate said the old copy was enough but the device disagrees:
     * the copy is gone and the build is refused. Say so (the next query
     * reloads it) and keep the receipt. */
    note_self_replace_failure(index_oid, freed);
    {
        EvictHistory *h = evict_history(db_oid, index_oid, 1);
        if (h)
        {
            h->last_build_self_replace = 1;
            h->last_build_unloaded = freed;
        }
    }
    return -1;
}

/* UC-1 2a: a build that fails after its old copy was unloaded says so and
 * that the next query reloads the old copy (notice_out text; logged until
 * I3-A's notice_out carries it). */
static void
note_self_replace_failure(uint32_t index_oid, uint64_t self_unloaded)
{
    char label[32];
    if (self_unloaded == 0 || t_self_replace_failure_noted)
        return;
    t_self_replace_failure_noted = 1;
    snprintf(label, sizeof(label), "index %u", index_oid);
    (void) cuvs_self_replace_fail_notice(g_build_notice, sizeof(g_build_notice),
                                         g_build_notice_detail, sizeof(g_build_notice_detail),
                                         label);
    LOG_INFO("[self_replace] idx=%u build_failed=1 notice=\"%s\" detail=\"%s\"\n",
             index_oid, g_build_notice, g_build_notice_detail);
}

/* Record a BUILD_* verdict for the reclaim free target F (fences F-1, F-3)
 * and the last-build receipt fields. Caller holds g_index_mutex. */
static void
note_build_admission(uint32_t db_oid, uint32_t index_oid, size_t needed,
                     int device_id, int admitted, uint64_t self_unloaded)
{
    CuvsAdmitRecord r;
    r.db_oid = db_oid;
    r.index_oid = index_oid;
    r.needed = needed;
    r.reason = admitted ? CUVS_ADMISSION_NONE : g_last_admit_reason;
    r.gpu = device_id;
    r.at = (int64_t)time(NULL);
    cuvs_admit_log_add(&g_admit_log, &r);
    if (admitted)
    {
        EvictHistory *h = evict_history(db_oid, index_oid, 1);
        if (h)
        {
            h->last_build_self_replace = self_unloaded > 0;
            h->last_build_unloaded = self_unloaded;
        }
    }
}

/* ----------------------------------------------------------------
 * I4 / ADR-088: large_workspace managed accounting. The admission formula
 * (ensure_vram, N_m) belongs to I3-A; these helpers only add the managed
 * part. Call every function here under g_index_mutex.
 * ---------------------------------------------------------------- */

_Static_assert(CUVS_LW_KNN_IVF_PQ == CUVS_CAGRA_BUILD_IVF_PQ &&
               CUVS_LW_KNN_AUTO_IVF_PQ == CUVS_CAGRA_BUILD_AUTO_IVF_PQ,
               "cuvs_lw_shape_bytes_for() knows the IVF-PQ build values");
/* lw_ub of one cagra build; 0 under policy error (no lw_pending is held).
 * knn_algo is the CUVS_CAGRA_BUILD_* value the build runs (ADR-092). */
static uint64_t
lw_ub_for_build(int64_t n, uint32_t dim, int intermediate_graph_degree, uint32_t knn_algo)
{
    if (g_cagra_build_overflow != CUVS_LW_OVERFLOW_MANAGED)
        return 0;
    return cuvs_lw_ub_bytes(cuvs_lw_shape_bytes_for(n, dim, intermediate_graph_degree, knn_algo),
                            g_managed_lw_margin_permille);
}

/* Admission-time WARN for shapes outside the LW-8 grid (C3). The [admit]
 * shape_class "+lw_extrapolated" suffix is appended by the I3-A line. */
static void
lw_warn_shape(int64_t n, uint32_t dim, int intermediate_graph_degree,
              uint32_t db_oid, uint32_t index_oid)
{
    if (g_cagra_build_overflow != CUVS_LW_OVERFLOW_MANAGED ||
        cuvs_lw_shape_checked(n, dim, intermediate_graph_degree))
        return;
    LOG_WARN("[managed_lw] %u/%u shape_class=+lw_extrapolated (n=%lld dim=%u igd=%d): "
             "lw_margin_permille=%u is not known to cover lw_peak outside the LW-8 grid\n",
             db_oid, index_oid, (long long)n, dim,
             intermediate_graph_degree > 0 ? intermediate_graph_degree : (int)CUVS_LW_DEFAULT_IGD,
             g_managed_lw_margin_permille);
}

static void
lw_pending_reserve(uint64_t lw_ub, int device_id)
{
    g_lw_pending[device_id] = cuvs_lw_sat_add(g_lw_pending[device_id], lw_ub);
}

static void
lw_pending_release(uint64_t lw_ub, int device_id)
{
    g_lw_pending[device_id] = lw_ub < g_lw_pending[device_id]
        ? g_lw_pending[device_id] - lw_ub : 0;
}

static uint64_t hnsw_host_headroom(uint64_t requested, char *error, size_t error_len);
/* host_guard = min(MemAvailable/2, each cgroup ancestor's remaining/2), where remaining counts the reclaimable page cache
 * and slab of memory.current as room (cuvs_cgroup_reclaimable_at); 0 on a
 * cgroup v1 memory controller or any read failure (ADR-088 decision 5). */
static uint64_t
lw_host_guard_bytes(void)
{
    char error[160] = "";
    return hnsw_host_headroom(UINT64_MAX, error, sizeof(error));
}
/* AR7 reads the guard through this pointer; only unit tests repoint it. */
static uint64_t (*g_lw_host_guard_fn)(void) = lw_host_guard_bytes;

/* AR6/AR7 pre-admission (ADR-088 decisions 3 and 5): the one call the I3-A
 * admission function makes for a CAGRA build, after AR2 and before scope
 * eviction, with pre-eviction snapshots (not re-run after eviction). needed
 * is the in-pool N_m I3-A computed. Fills *ws (the [admit]/err_out inputs;
 * ws->lw_ub is what the caller reserves with lw_pending_reserve once the
 * build is admitted) and returns NONE, AR6 or AR7 from the shared hook. */
static __attribute__((unused)) CuvsAdmissionReason   /* called by the I3-A admission */
lw_admission_check(int device_id, uint64_t needed, uint32_t knn_algo, int64_t n, uint32_t dim,
                   int intermediate_graph_degree, CuvsAdmissionWorkspaceInput *ws)
{
    CuvsRmmPoolStats pool;
    memset(ws, 0, sizeof(*ws));
    ws->managed = g_cagra_build_overflow == CUVS_LW_OVERFLOW_MANAGED;
    ws->overcommit = (uint32_t)g_managed_overcommit;
    ws->needed = needed;
    if (cuvs_rmm_pool_stats(device_id, &pool) == 0)
    {
        ws->reserved = pool.reserved_bytes;
        ws->pool_used = pool.used_bytes;
    }
    ws->phys_free = cuvs_vram_physical_free_bytes_on(device_id);
    ws->lw_ub = lw_ub_for_build(n, dim, intermediate_graph_degree, knn_algo);
    ws->lw_pending = g_lw_pending[device_id];
    ws->host_guard = g_lw_host_guard_fn();
    return cuvs_admission_workspace_check(ws);
}

/* Build end (success or failure), after lw_pending_release. Updates the C8
 * spill counters, logs the I4 line and returns 1 with the requester NOTICE
 * text when the build spilled (delivered through notice_out by I3-A). */
static int
lw_build_finish(const char *op, int device_id, uint32_t db_oid, uint32_t index_oid,
                uint32_t policy, uint64_t lw_ub, const CuvsLwBuildStats *st,
                char *notice, size_t notice_len)
{
    int spill = cuvs_lw_spill_flag(policy, st->lw_peak, st->free_at_peak);
    if (spill)
    {
        g_managed_spill_builds[device_id]++;
        if (st->lw_peak > g_managed_spill_bytes_max[device_id])
            g_managed_spill_bytes_max[device_id] = st->lw_peak;
    }
    LOG_INFO("[managed_lw] op=%s gpu=%d db=%u idx=%u policy=%s lw_ub=%llu lw_peak=%llu "
             "spill=%d free_at_peak=%llu lw_pending_after=%llu applied=%u restored=%u "
             "live_end=%llu\n",
             op, device_id, db_oid, index_oid, cuvs_lw_overflow_name(policy),
             (unsigned long long)lw_ub, (unsigned long long)st->lw_peak, spill,
             (unsigned long long)(st->free_at_peak == UINT64_MAX ? 0 : st->free_at_peak),
             (unsigned long long)g_lw_pending[device_id], st->applied, st->restored,
             (unsigned long long)st->lw_live_end);
    if (st->applied && !st->restored)
        LOG_WARN("[managed_lw] GPU %d: large_workspace default not restored; resources poisoned\n",
                 device_id);
    if (st->lw_live_end != 0)
        LOG_WARN("[managed_lw] GPU %d: %llu managed bytes still live at restore\n",
                 device_id, (unsigned long long)st->lw_live_end);
    if (!cuvs_lw_spill_notice(spill, st->lw_peak, st->free_at_peak, notice, notice_len))
        return 0;
    snprintf(t_lw_notice, sizeof(t_lw_notice), "%s", notice);
    LOG_INFO("[managed_lw] NOTICE %u/%u: %s\n", db_oid, index_oid, notice);
    return 1;
}

/* Pool status append (I4 keys). Takes g_index_mutex for the counters. */
static void
lw_fill_pool_status(CuvsRmmPoolStatus *status)
{
    _Static_assert(sizeof(status->oom_score_adj_result) >= CUVS_LW_OOM_RESULT_LEN,
                   "oom_score_adj_result must hold the startup line");
    status->cagra_build_overflow = g_cagra_build_overflow;
    status->managed_overcommit = (uint32_t)g_managed_overcommit;
    status->lw_margin_permille = g_managed_lw_margin_permille;
    status->oom_score_adj = g_oom_score_adj;
    status->oom_score_adj_effective = g_oom_score_adj_effective;
    snprintf(status->oom_score_adj_result, sizeof(status->oom_score_adj_result), "%s",
             g_oom_score_adj_result);
    pthread_mutex_lock(&g_index_mutex);
    for (int i = 0; i < n_usable_gpus(); i++)
    {
        int dev = usable_gpu(i);
        CuvsLwDeviceStatus *d = &status->lw_devices[status->lw_n_devices++];
        d->device_id = (uint32_t)dev;
        d->lw_pending_bytes = g_lw_pending[dev];
        d->managed_spill_builds = g_managed_spill_builds[dev];
        d->managed_spill_bytes_max = g_managed_spill_bytes_max[dev];
    }
    pthread_mutex_unlock(&g_index_mutex);
}

/* KB-4/5/6/24 parser. Returns 1 when argv[*i] is an I4 flag (consuming its
 * value), 0 when it is not, -1 on a missing or out-of-range value (startup
 * refuses). */
static int
parse_lw_flag(int argc, char **argv, int *i)
{
    const char *flag = argv[*i];
    const char *value = *i + 1 < argc ? argv[*i + 1] : NULL;
    int ok;
    if (strcmp(flag, "--cagra-build-overflow") == 0)
        ok = cuvs_lw_parse_overflow(value, &g_cagra_build_overflow) == 0;
    else if (strcmp(flag, "--managed-overcommit") == 0)
        ok = cuvs_lw_parse_on_off(value, &g_managed_overcommit) == 0;
    else if (strcmp(flag, "--managed-lw-margin-permille") == 0)
        ok = cuvs_lw_parse_margin(value, &g_managed_lw_margin_permille) == 0;
    else if (strcmp(flag, "--oom-score-adj") == 0)
        ok = cuvs_lw_parse_oom_score_adj(value, &g_oom_score_adj) == 0;
    else
        return 0;
    if (!ok)
    {
        LOG_ERROR("%s: invalid value '%s' (--cagra-build-overflow error|managed, "
                  "--managed-overcommit on|off, --managed-lw-margin-permille %u..%u, "
                  "--oom-score-adj 0..%d)\n", flag, value ? value : "",
                  CUVS_MANAGED_LW_MARGIN_PERMILLE_MIN, CUVS_MANAGED_LW_MARGIN_PERMILLE_MAX,
                  CUVS_OOM_SCORE_ADJ_MAX);
        return -1;
    }
    (*i)++;
    return 1;
}

/* KB-24 / UC-3 (d): raise the daemon's oom_score_adj once at startup so the
 * kernel OOM killer prefers it over PostgreSQL under host RAM pressure. Never
 * lowers (kept current N), never writes when the setting is 0, and a failure
 * never stops the daemon: the result text goes to the log and pool status. */
static void
apply_oom_score_adj(const char *path)
{
    int current = -1, err = 0;
    CuvsOomAdjAction action = cuvs_oom_adj_action(g_oom_score_adj, INT32_MIN);
#ifdef __linux__
    if (g_oom_score_adj != 0)
    {
        FILE *f;
        errno = 0;
        f = fopen(path, "r");
        if (!f || fscanf(f, "%d", &current) != 1)
            err = errno ? errno : EIO;
        if (f) fclose(f);
        if (!err)
        {
            action = cuvs_oom_adj_action(g_oom_score_adj, current);
            if (action == CUVS_OOM_ADJ_WRITE)
            {
                char text[16];
                int len = snprintf(text, sizeof(text), "%d", g_oom_score_adj);
                int fd = open(path, O_WRONLY);
                if (fd < 0 || write(fd, text, (size_t)len) != len)
                    err = errno ? errno : EIO;
                if (fd >= 0) close(fd);
            }
        }
        else
            action = CUVS_OOM_ADJ_WRITE;   /* describe the read failure */
    }
    g_oom_score_adj_effective = (action == CUVS_OOM_ADJ_WRITE && !err) ? g_oom_score_adj : current;
    cuvs_oom_adj_describe(action, g_oom_score_adj, current, err, 1,
                          g_oom_score_adj_result, sizeof(g_oom_score_adj_result));
#else
    (void)path;
    cuvs_oom_adj_describe(action, g_oom_score_adj, current, err, 0,
                          g_oom_score_adj_result, sizeof(g_oom_score_adj_result));
#endif
    LOG_INFO("pg_cuvs_server: %s (--oom-score-adj %d)\n", g_oom_score_adj_result, g_oom_score_adj);
}

/* ----------------------------------------------------------------
 * Index lookup
 * ---------------------------------------------------------------- */
static IndexEntry *
find_index(uint32_t db_oid, uint32_t index_oid)
{
    for (int i = 0; i < g_n_indexes; i++)
    {
        if (g_indexes[i].valid &&
            g_indexes[i].db_oid    == db_oid &&
            g_indexes[i].index_oid == index_oid)
            return &g_indexes[i];
    }
    return NULL;
}

/* Called before issuing the base search. If the file read lost its resident
 * base, retry once with the current base of the same search shape. */
static int
prepare_delta_cache(IndexEntry **entry, uint32_t mode, int *delta_ready)
{
    *delta_ready = 0;
    if (mode == CUVS_DELTA_SEARCH_CPU)
        return CUVS_STATUS_OK;
    IndexEntry *e = *entry;
    uint32_t db_oid = e->db_oid, index_oid = e->index_oid;
    uint32_t dim = e->dim, metric = e->metric;
    int shards = e->shard_count;
    for (int attempt = 0; attempt < 2; attempt++)
    {
        DeltaCacheResult result = refresh_delta_cache(entry);
        if (*entry)
        {
            *delta_ready = result == DELTA_CACHE_READY;
            if (result == DELTA_CACHE_RETRY && mode == CUVS_DELTA_SEARCH_GPU)
                return CUVS_STATUS_SEARCH_RETRY;
            return CUVS_STATUS_OK;
        }

        e = find_index(db_oid, index_oid);
        if (e && e->stale)
            return CUVS_STATUS_STALE;
        if (attempt != 0)
            break;
        if (!e)
        {
            int rc = load_index(db_oid, index_oid, CUVS_RQ_LOAD);
            if (rc != 0)
                return rc == -2 ? CUVS_STATUS_OOM_FALLBACK : CUVS_STATUS_SEARCH_RETRY;
            e = find_index(db_oid, index_oid);
        }
        if (e && e->stale)
            return CUVS_STATUS_STALE;
        if (!e || e->dim != dim || e->metric != metric || e->shard_count != shards
            || (shards < 2 && !e->handle))
            break;
        *entry = e;
    }
    return CUVS_STATUS_SEARCH_RETRY;
}

static int send_all(int fd, const void *buf, size_t len);

static void
send_delta_prepare_error(int client_fd, int status)
{
    CuvsReplyHeader hdr = {.status = (uint32_t) status};
    if (status == CUVS_STATUS_OOM_FALLBACK && t_reload_rej.reason != CUVS_ADMISSION_NONE &&
        cuvs_admission_encode(&t_reload_rej, hdr.err_out, sizeof(hdr.err_out)) < 0)
        hdr.err_out[0] = '\0';
    send_all(client_fd, &hdr, sizeof(hdr));
}

/* Phase 3F: bump a per-GPU cache counter for every GPU a logical index
 * occupies — each shard's GPU for a sharded index, or the single GPU for an
 * unsharded one. Guards the sharded sentinel gpu_device_id (0xFFFFFFFF) so it
 * never indexes the per-GPU counter arrays out of bounds. Caller holds the
 * mutex. */
static void
cache_counter_bump(uint64_t *counters, const IndexEntry *e)
{
    if (e->shard_count >= 2)
    {
        for (int s = 0; s < e->shard_count; s++)
        {
            uint32_t g = e->shards[s].gpu_device_id;
            if (g < CUVS_MAX_GPUS)
                counters[g]++;
        }
    }
    else if (e->gpu_device_id < CUVS_MAX_GPUS)
    {
        counters[e->gpu_device_id]++;
    }
}

/* ----------------------------------------------------------------
 * Socket I/O helpers (same as client)
 * ---------------------------------------------------------------- */
static int
send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    size_t sent = 0;
    while (sent < len)
    {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n <= 0)
            return -1;
        sent += n;
    }
    return 0;
}

static int
recv_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    size_t received = 0;
    while (received < len)
    {
        ssize_t n = read(fd, p + received, len - received);
        if (n <= 0)
            return -1;
        received += n;
    }
    return 0;
}

#ifdef CUVS_CAGRA_FOLD_ENABLED
static const char *
page_fold_request_operation(const CuvsCmdFrame *cmd)
{
    switch (cmd->op)
    {
        case CUVS_OP_BUILD: return cmd->n_partials ? "BUILD_MULTI" : "BUILD";
        case CUVS_OP_BUILD_PAGES: return "BUILD_PAGES";
        case CUVS_OP_BUILD_IVFPQ: return "BUILD_IVFPQ";
        case CUVS_OP_BUILD_HNSW_FILE: return "HNSW";
        case CUVS_OP_HNSW_ROUTE_PREFLIGHT: return "HNSW_PREFLIGHT";
        case CUVS_OP_EXTEND: return "EXTEND";
        case CUVS_OP_COMPACT: return "COMPACT";
        default: return NULL;
    }
}

static void
page_fold_log_hex(char *out, const char *value, size_t len)
{
    const char digits[] = "0123456789abcdef";

    for (size_t i = 0; i < len && value[i]; ++i)
    {
        unsigned char b = (unsigned char) value[i];
        *out++ = digits[b >> 4];
        *out++ = digits[b & 15];
    }
    *out = '\0';
}

static void
page_fold_log_reply(const CuvsReplyHeader *reply, bool sent, uint64_t when)
{
    if (!t_fold_request)
        return;
    char error[2 * sizeof(reply->error) + 1] = {0};
    char err_out[2 * sizeof(reply->err_out) + 1] = {0};

    if (reply)
    {
        page_fold_log_hex(error, reply->error, sizeof(reply->error));
        page_fold_log_hex(err_out, reply->err_out, sizeof(reply->err_out));
    }
    LOG_INFO("[page_fold_foreground] op=%s db=%u index=%u daemon_id=%llu request_id=%llu "
             "started_us=%llu mono_us=%llu response=%s status=%lld error_hex=%s err_out_hex=%s\n",
             t_fold_request_op, t_fold_request->db_oid, t_fold_request->index_oid,
             (unsigned long long) g_page_daemon_id, (unsigned long long) t_fold_request_id,
             (unsigned long long) t_fold_request_started, (unsigned long long) when,
             !reply ? "missing" : sent ? "sent" : "send_failed", reply ? (long long) reply->status : -1,
             error, err_out);
    t_fold_request = NULL;  /* one terminal result for this connection */
}
#endif

static int
send_foreground_reply(int fd, const CuvsReplyHeader *reply)
{
#ifdef CUVS_CAGRA_FOLD_ENABLED
    uint64_t when = t_fold_request ? admission_mono_us() : 0;
#endif
    int rc = send_all(fd, reply, sizeof(*reply));
#ifdef CUVS_CAGRA_FOLD_ENABLED
    page_fold_log_reply(reply, rc == 0, when);
#endif
    return rc;
}

static void
send_page_build_reply(int fd, const CuvsReplyHeader *reply, uint64_t graph_nonce)
{
#ifdef CUVS_CAGRA_FOLD_ENABLED
    uint64_t when = t_fold_request ? admission_mono_us() : 0;
#endif
    bool sent = send_all(fd, reply, sizeof(*reply)) == 0 &&
        send_all(fd, &graph_nonce, sizeof(graph_nonce)) == 0;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    page_fold_log_reply(reply, sent, when);
#else
    (void) sent;
#endif
}

static void
append_notice_logged(CuvsReplyHeader *hdr, const char *msg, const char *detail)
{
    int rc;
    if (!msg || !msg[0])
        return;
    LOG_INFO("[notice_full] idx=%u message=\"%s\" detail=\"%s\"\n",
             t_notice_index_oid, msg, detail ? detail : "");
    rc = cuvs_notice_append(hdr->notice_out, sizeof(hdr->notice_out), msg, detail);
    if (rc != 0)
        LOG_WARN("[notice_overflow] idx=%u wire=\"%s\" complete_pairs=daemon_journal\n",
                 t_notice_index_oid, hdr->notice_out);
}

static void
record_eviction_notice(uint32_t db, uint32_t idx, int64_t idle,
                       int64_t protect, CuvsEvictReason why)
{
    char message[256], idle_text[48];
    if (idle < 0)
        snprintf(idle_text, sizeof(idle_text), "never");
    else
        snprintf(idle_text, sizeof(idle_text), "%lld s", (long long)idle);
    snprintf(message, sizeof(message), "pg_cuvs: evicted index %u:%u "
             "(idle %s, P %lld s, reason %s) to make room", db, idx,
             idle_text, (long long)protect, cuvs_evict_reason_name(why));
    LOG_INFO("[notice_full] db=%u idx=%u message=\"%s\" detail=\"\"\n", db, idx, message);
    (void)cuvs_notice_append(t_evict_notices, sizeof(t_evict_notices), message, "");
}

static void
attach_build_notices(CuvsReplyHeader *hdr)
{
    char existing[CUVS_NOTICE_OUT_BYTES];
    snprintf(existing, sizeof(existing), "%s", hdr->notice_out);
    snprintf(hdr->notice_out, sizeof(hdr->notice_out), "%s", t_evict_notices);
    if (hdr->status != CUVS_STATUS_OK && t_notice_self_unloaded)
        note_self_replace_failure(t_notice_index_oid, t_notice_self_unloaded);
    append_notice_logged(hdr, g_build_notice, g_build_notice_detail);
    append_notice_logged(hdr, t_lw_notice, "");
    append_notice_logged(hdr, existing, "");
}

static void
send_error_code(int client_fd, int status, const char *msg)
{
    CuvsReplyHeader hdr = {0};
    hdr.status = status;
    hdr.n_results = 0;
    strncpy(hdr.error, msg, sizeof(hdr.error) - 1);
    attach_build_notices(&hdr);
    send_foreground_reply(client_fd, &hdr);
}

static void
send_error(int client_fd, const char *msg)
{
    send_error_code(client_fd, CUVS_STATUS_ERROR, msg);
}

static const char *
admission_algo_name(uint32_t build_algo)
{
    return build_algo == CUVS_CAGRA_BUILD_IVF_PQ ? "ivf_pq"
         : build_algo == CUVS_CAGRA_BUILD_NN_DESCENT ? "nn_descent"
         : build_algo == CUVS_CAGRA_BUILD_AUTO_IVF_PQ ? "auto>ivf_pq" : "auto";
}

/* [release] (9 fields), after both reservations have been released. */
static void
log_release(const char *op, int gpu, uint32_t db, uint32_t idx, size_t needed,
            const char *outcome)
{
    LOG_INFO("[release] op=%s gpu=%d db=%u idx=%u needed=%zu pending_after=%zu "
             "outcome=%s lw_pending_after=%llu mono_us=%llu\n", op, gpu, db, idx, needed,
             g_pending_rmm_build_vram[gpu], outcome, (unsigned long long)g_lw_pending[gpu],
             (unsigned long long) admission_mono_us());
}

/* [build_oom] (8 fields): after admission the build ran out of GPU memory and
 * no resident index is evicted. failed_bytes is the final failing upstream
 * growth request, not needed or the logical suballocation; unknown is -1. */
static void
log_build_oom(const char *op, int gpu, uint32_t db, uint32_t idx, size_t needed)
{
    int64_t failed_bytes = cuvs_last_failed_allocation_bytes();
    LOG_WARN("[build_oom] op=%s gpu=%d db=%u idx=%u needed=%zu action=fail_no_evict "
             "mono_us=%llu failed_bytes=%lld\n", op, gpu, db, idx, needed,
             (unsigned long long) admission_mono_us(), (long long)failed_bytes);
}

/* Reply with an admission rejection: legacy status/error plus err_out. */
static void
send_admission_reject(int client_fd, int status, const char *legacy_error,
                      const CuvsAdmissionFields *f)
{
    CuvsReplyHeader hdr = {0};
    hdr.status = (uint32_t) status;
    snprintf(hdr.error, sizeof(hdr.error), "%s", legacy_error);
    if (cuvs_admission_encode(f, hdr.err_out, sizeof(hdr.err_out)) < 0)
        hdr.err_out[0] = '\0';
    LOG_WARN("[admit_reject] status=%d err_out=\"%s\"\n", status, hdr.err_out);
    attach_build_notices(&hdr);
    send_foreground_reply(client_fd, &hdr);
}

/* Call with g_index_mutex held, before entering the SDK build.
 * Raw physical free excludes idle RMM/async-pool memory: the SDK's HMM host
 * memset and directly allocated managed temporaries cannot draw on it.
 * This sample is NOT a reservation against other processes or later growth. */
static uint64_t g_physical_build_rejects[CUVS_MAX_GPUS];
static uint64_t g_physical_build_last_free[CUVS_MAX_GPUS];

static int
physical_build_check(int dev, const char *op, const CuvsCmdFrame *cmd,
                     CuvsAdmissionFields *rej)
{
    uint64_t raw_free = cuvs_vram_raw_free_bytes_on(dev);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (cmd->op == CUVS_OP_BUILD || cmd->op == CUVS_OP_BUILD_PAGES || cmd->op == CUVS_OP_BUILD_IVFPQ)
        while (cuvs_build_physical_refuse(raw_free) &&
               CUVS_BUILD_PHYSICAL_FLOOR_BYTES - raw_free <= page_fold_unoffered_bytes_locked(dev) &&
               page_fold_reclaim_unoffered_locked(dev))
            raw_free = cuvs_vram_raw_free_bytes_on(dev);
#endif
    if (!cuvs_build_physical_refuse(raw_free))
        return 0;
    memset(rej, 0, sizeof(*rej));
    rej->reason = CUVS_ADMISSION_PHYS;
    rej->present = CUVS_ADM_F_N | CUVS_ADM_F_U;
    rej->n = cuvs_admission_mib(CUVS_BUILD_PHYSICAL_FLOOR_BYTES);
    rej->u = cuvs_admission_mib(raw_free);
    g_physical_build_rejects[dev]++;
    g_physical_build_last_free[dev] = raw_free;
    snprintf(g_build_notice, sizeof(g_build_notice),
             "pg_cuvs: %s deferred before cuVS: GPU %d physical memory pressure", op, dev);
    snprintf(g_build_notice_detail, sizeof(g_build_notice_detail),
             "physical free %llu bytes < %llu bytes; retry after other GPU users release memory",
             (unsigned long long)raw_free,
             (unsigned long long)CUVS_BUILD_PHYSICAL_FLOOR_BYTES);
    LOG_WARN("[physical_build_guard] op=%s gpu=%d db=%u idx=%u reason=PHYS "
             "raw_free=%llu floor=%llu retryable=1\n", op, dev, cmd->db_oid, cmd->index_oid,
             (unsigned long long)raw_free,
             (unsigned long long)CUVS_BUILD_PHYSICAL_FLOOR_BYTES);
    return 1;
}


/* Phase 3G: one shard's search, run on its own thread for parallel fanout.
 * Each shard lives on a distinct GPU and uses the per-device cuVS resource pool
 * (cuvs_wrapper.cu), which is independently locked per device — concurrent
 * dispatch across devices is safe, and two shards on the same device serialize
 * correctly on that device's pool mutex. `cudaSetDevice` is per-thread, set
 * inside cuvs_cagra_search via PooledRes, so each worker binds its own device. */
typedef struct ShardSearchArg {
    CuvsCagraIndex    handle;
    CuvsBfIndex       bf_idx;      /* Phase 3L: per-shard BF index (used when use_bf) */
    int               use_bf;      /* Phase 3L: 1 = brute_force, 0 = CAGRA */
    const float      *query;
    int               dim;
    int               sk;          /* per-shard request k (k + overfetch, clamped to n_vecs) */
    uint32_t          gpu_device_id;
    int64_t           tid_offset;  /* snapshot: global TID start of this shard */
    uint32_t          itopk_size;
    uint32_t          search_width;
    int64_t           shard_n_vecs;/* snapshot: vectors in this shard */
    CuvsSearchResult *out;         /* caller-allocated [sk]; NULL when sk==0 */
    int               rc;          /* 0 = OK (also for skipped sk==0 shards) */
    int               threaded;    /* 1 if dispatched on its own pthread */
} ShardSearchArg;

static void *
shard_search_worker(void *p)
{
    ShardSearchArg *a = (ShardSearchArg *) p;
    if (a->use_bf)
        a->rc = cuvs_bf_search(a->bf_idx, a->query, a->dim, a->sk, a->out,
                               (int) a->gpu_device_id);
    else
        a->rc = cuvs_cagra_search(a->handle, a->query, a->dim, a->sk, a->out,
                                  (int) a->gpu_device_id, a->itopk_size, a->search_width);
    return NULL;
}

/* ----------------------------------------------------------------
 * ADR-064: Streaming / out-of-core filtered brute force.
 *
 * Reuses the 3O reverse map (heapTID -> item_id) to gather ONLY the
 * filter-passing vectors from the `.vectors` sidecar via pread (item_id order,
 * random access: offset = sizeof(header) + item_id*dim*4), runs GPU brute force
 * in chunks of `cmd->n_vecs` vectors, and merges a running exact top-k. The
 * whole sidecar is never resident — only one chunk at a time. Chunk size is a
 * footprint knob only; the merged result is identical for any chunking.
 * ---------------------------------------------------------------- */

/* pread `chunk_n` rows (item_ids[0..chunk_n)) from the sidecar body into the
 * contiguous host buffer `out` (row j = item_ids[j]). 0 on success, -1 on any
 * short read / pread error. */
static int
gather_chunk_pread(int fd, uint32_t dim, const int32_t *item_ids,
                   int chunk_n, float *out)
{
    const size_t row_bytes = (size_t)dim * sizeof(float);
    for (int j = 0; j < chunk_n; j++)
    {
        off_t  off = (off_t)sizeof(CuvsVectorsHeader)
                   + (off_t)item_ids[j] * (off_t)row_bytes;
        char  *dst = (char *)(out + (size_t)j * dim);
        size_t got = 0;
        while (got < row_bytes)
        {
            ssize_t r = pread(fd, dst + got, row_bytes - got, off + (off_t)got);
            if (r <= 0)
                return -1;
            got += (size_t)r;
        }
    }
    return 0;
}

/* Insert (tid, dist) into a running top-k kept ascending by distance (smaller =
 * better, matching cuVS L2/IP-as-distance). `*pn` is the current fill (<= k). */
static void
topk_insert(CuvsResult *top, int *pn, int k, uint64_t tid, float dist)
{
    if (*pn >= k && dist >= top[k - 1].distance)
        return;                                /* not better than current worst */
    int pos = (*pn < k) ? (*pn)++ : k - 1;     /* append, or evict worst if full */
    while (pos > 0 && top[pos - 1].distance > dist)
    {
        top[pos] = top[pos - 1];
        pos--;
    }
    top[pos].tid      = tid;
    top[pos].distance = dist;
}

static void *
map_shm_readonly(const char *key, size_t bytes, uid_t expected_uid)
{
    int fd;
    struct stat st;
    void *mem;

    if (!key || key[0] == '\0' || bytes == 0)
        return MAP_FAILED;
    fd = shm_open(key, O_RDONLY, 0);
    if (fd < 0)
        return MAP_FAILED;
    if (!shm_check_peer_owner(fd, expected_uid))   /* #87 finding 1 */
    {
        close(fd);
        return MAP_FAILED;
    }
    g_peer_fd = -1; g_peer_size = -1;   /* this path checks the length itself: leave no record for a later fd number */
    if (fstat(fd, &st) != 0 || st.st_size < 0
        || (uint64_t)st.st_size < (uint64_t)bytes)
    {
        close(fd);
        return MAP_FAILED;
    }
    mem = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);   /* the length is checked just above */
    close(fd);
    return mem;
}

static int
search_filter_exact(IndexEntry *e, const float *query,
                    const uint64_t *filter_tids, uint32_t n_filter,
                    int k, int chunk_cap, CuvsResult *top, int *pn)
{
    int32_t *item_ids = NULL;
    int n_items = 0;
    int vfd = -1;
    float *chunkbuf = NULL;
    CuvsSearchResult *chunk_res = NULL;
    int status = CUVS_STATUS_ERROR;

    *pn = 0;
    if (e->legacy_vectors_stale || !e->rev_tids || !e->rev_item_ids || e->n_vecs <= 0)
        return CUVS_STATUS_NO_VECTORS;

    item_ids = malloc((size_t)n_filter * sizeof(*item_ids));
    if (!item_ids)
        goto cleanup;

    for (uint32_t fi = 0; fi < n_filter; fi++)
    {
        uint64_t want = filter_tids[fi];
        int64_t lo = 0;
        int64_t hi = e->n_vecs - 1;

        if (fi > 0 && want == filter_tids[fi - 1])
            continue;
        while (lo <= hi)
        {
            int64_t mid = lo + (hi - lo) / 2;

            if (e->rev_tids[mid] == want)
            {
                int32_t item_id = e->rev_item_ids[mid];

                if (item_id >= 0 && (int64_t)item_id < e->n_vecs)
                    item_ids[n_items++] = item_id;
                break;
            }
            if (e->rev_tids[mid] < want)
                lo = mid + 1;
            else
                hi = mid - 1;
        }
    }

    if (n_items == 0)
    {
        status = CUVS_STATUS_OK;
        goto cleanup;
    }

    char vpath[512];
    CuvsVectorsHeader vh;
    uint32_t tids_crc;
    vectors_file_path(vpath, sizeof(vpath), g_index_dir, e->db_oid, e->index_oid);
    vfd = open(vpath, O_RDONLY);
    if (vfd < 0
        || pread(vfd, &vh, sizeof(vh), 0) != (ssize_t)sizeof(vh)
        || vh.magic != CUVS_VECTORS_MAGIC
        || vh.dim != e->dim
        || vh.metric != e->metric
        || vh.n_vecs != e->n_vecs
        || tids_body_crc_of(e, &tids_crc) != 0
        || vh.base_tids_crc32 != tids_crc)
    {
        status = CUVS_STATUS_NO_VECTORS;
        goto cleanup;
    }

    if (chunk_cap < 1)
        chunk_cap = 1;
    int cap = chunk_cap < n_items ? chunk_cap : n_items;
    int result_cap = k < cap ? k : cap;
    chunkbuf = malloc((size_t)cap * (size_t)e->dim * sizeof(*chunkbuf));
    chunk_res = malloc((size_t)result_cap * sizeof(*chunk_res));
    if (!chunkbuf || !chunk_res)
        goto cleanup;

    for (int base = 0; base < n_items; base += cap)
    {
        int chunk_n = n_items - base < cap ? n_items - base : cap;
        int search_k = k < chunk_n ? k : chunk_n;

        if (gather_chunk_pread(vfd, e->dim, item_ids + base,
                               chunk_n, chunkbuf) != 0
            || cuvs_brute_force_search(chunkbuf, query, chunk_n, (int)e->dim,
                                       search_k, e->metric, chunk_res,
                                       delta_gpu_of(e)) != 0)
            goto cleanup;

        for (int j = 0; j < search_k; j++)
        {
            int64_t row = chunk_res[j].item_id;

            if (row >= 0 && row < chunk_n)
            {
                int32_t item_id = item_ids[base + row];

                if (item_id >= 0 && (int64_t)item_id < e->n_vecs)
                    topk_insert(top, pn, k, e->tids[item_id],
                                chunk_res[j].distance);
            }
        }
    }
    status = CUVS_STATUS_OK;

cleanup:
    if (vfd >= 0)
        close(vfd);
    free(item_ids);
    free(chunkbuf);
    free(chunk_res);
    return status;
}

static void
handle_search_stream_bf(int client_fd, const CuvsCmdFrame *cmd)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pthread_mutex_lock(&g_index_mutex);

    IndexEntry *e = find_index(cmd->db_oid, cmd->index_oid);
    if (!e && load_index(cmd->db_oid, cmd->index_oid, CUVS_RQ_LOAD) == 0)
        e = find_index(cmd->db_oid, cmd->index_oid);
    if (!e)
    {
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_NOT_FOUND;
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }
    e->last_search = time(NULL);

    /* Stale (heap writes since build): defer to the backend CPU path, same as
     * the in-VRAM filtered path does. */
    if (e->stale)
    {
        record_search_stat(e, CUVS_STATUS_STALE, 0, "index stale (writes since build)");
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_STALE;
        strncpy(hdr.error, "index stale (writes since build)", sizeof(hdr.error) - 1);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }
    if (!entry_current(e, cmd))
    {
        record_search_stat(e, CUVS_STATUS_NOT_CURRENT, 0, ENTRY_NOT_CURRENT_TEXT);
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_NOT_CURRENT;
        strncpy(hdr.error, ENTRY_NOT_CURRENT_TEXT, sizeof(hdr.error) - 1);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    /* Need the 3O reverse map (heapTID -> item_id), built at build/load time.
     * Genuinely absent only if build_rev_tid_map hit a malloc failure -> the
     * backend falls back to its in-VRAM filtered path. */
    if (e->rev_tids == NULL || e->rev_item_ids == NULL || e->n_vecs <= 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_NO_VECTORS;
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }
    if (cmd->metric != e->metric || cmd->dim != e->dim)
    {
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = (cmd->metric != e->metric) ? CUVS_STATUS_METRIC_MISMATCH
                                                : CUVS_STATUS_DIM_MISMATCH;
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    /* Map shm query vector. */
    size_t vec_bytes = (size_t)cmd->dim * sizeof(float);
    int qfd = shm_open(cmd->shm_key, O_RDONLY, 0);
    if (qfd < 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "shm_open failed");
        return;
    }
    if (!shm_check_peer_owner(qfd, g_peer_uid))   /* #87 finding 1 */
    {
        close(qfd);
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "shm owner mismatch");
        return;
    }
    float *query = shm_copy_read(qfd, vec_bytes);
    close(qfd);
    if (query == MAP_FAILED)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "mmap failed");
        return;
    }

    /* Map filter TIDs. */
    uint64_t *flt_tids = NULL;
    void     *flt_mem  = MAP_FAILED;
    size_t    flt_bytes = (size_t)cmd->n_filter_tids * sizeof(uint64_t);
    if (cmd->n_filter_tids > 0)
        flt_mem = map_shm_readonly(cmd->filter_shm_key, flt_bytes, g_peer_uid);
    if (flt_mem != MAP_FAILED)
        flt_tids = (uint64_t *)flt_mem;
    if (cuvs_filter_frame_refuses(cmd->n_filter_tids, flt_tids != NULL))
    {
        munmap(query, vec_bytes);
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_NO_VECTORS;   /* nothing to gather */
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    int k = (int)cmd->k;
    if (k < 1)
        k = 1;
    int chunk_cap = (cmd->n_vecs > 0) ? (int)cmd->n_vecs : 1;
    uint64_t *sorted_tids = malloc(flt_bytes);
    CuvsResult *top = malloc((size_t)k * sizeof(*top));
    int pn = 0;
    int status = CUVS_STATUS_ERROR;
    if (sorted_tids && top)
    {
        memcpy(sorted_tids, flt_tids, flt_bytes);
        cuvs_u64_sort(sorted_tids, cmd->n_filter_tids);
        status = search_filter_exact(e, query, sorted_tids,
                                     cmd->n_filter_tids, k, chunk_cap,
                                     top, &pn);
    }
    if (flt_mem != MAP_FAILED)
        munmap(flt_mem, flt_bytes);
    munmap(query, vec_bytes);
    free(sorted_tids);

    if (status != CUVS_STATUS_OK)
    {
        free(top);
        if (status == CUVS_STATUS_ERROR)
            record_search_stat(e, status, 0, "stream_bf failed");
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = (uint32_t)status;
        if (status == CUVS_STATUS_ERROR)
            strncpy(hdr.error, "stream_bf failed", sizeof(hdr.error) - 1);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint32_t lat = (uint32_t)((t1.tv_sec - t0.tv_sec) * 1000000 +
                              (t1.tv_nsec - t0.tv_nsec) / 1000);
    record_search_stat(e, CUVS_STATUS_OK, lat, NULL);
    e->last_requested_k = cmd->k;
    e->last_returned_k  = (uint32_t)pn;
    e->last_search_mode = 6;   /* stream_bf */
    pthread_mutex_unlock(&g_index_mutex);

    CuvsReplyHeader hdr = {0};
    hdr.status     = CUVS_STATUS_OK;
    hdr.n_results  = (uint32_t)pn;
    hdr.latency_us = lat;
    send_all(client_fd, &hdr, sizeof(hdr));
    if (pn > 0)
        send_all(client_fd, top, (size_t)pn * sizeof(CuvsResult));
    free(top);
}

/* ----------------------------------------------------------------
 * Handle SEARCH_BF_TRANSIENT command (CUVS_OP_SEARCH_BF_TRANSIENT, ADR-073 B)
 *
 * One-shot exact GPU brute force over a per-query corpus the backend supplies —
 * NO resident IndexEntry. The corpus [float32 vecs n×dim][uint64_t tids n] arrives
 * as an SCM_RIGHTS memfd (or a named shm in filter_shm_key); the query is in
 * shm_key. VRAM admission is NON-EVICTING: a transient corpus must NEVER evict a
 * resident flat/cagra index. The short search runs under g_index_mutex so
 * total_vram_used() is consistent without a reservation counter. Touches no
 * IndexEntry (no find_index/load_index/record_search_stat).
 * ---------------------------------------------------------------- */
static void
handle_search_bf_transient(int client_fd, const CuvsCmdFrame *cmd)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    /* Second frame: corpus memfd via SCM_RIGHTS (passed_fd), else shm by name. */
    char dir_buf[256] = {0};
    int  passed_fd = -1;
    if (cuvs_fd_recv(client_fd, dir_buf, sizeof(dir_buf), &passed_fd) < 0)
    {
        send_error(client_fd, "recv corpus frame failed");
        return;
    }

    if (cmd->n_vecs < 1 || cmd->dim == 0)
    {
        if (passed_fd >= 0) close(passed_fd);
        send_error_code(client_fd, CUVS_STATUS_ERROR, "transient BF needs >= 1 vector");
        return;
    }
    {
        size_t per_vec = (size_t)cmd->dim * sizeof(float) + sizeof(uint64_t);
        if ((size_t)cmd->n_vecs > SIZE_MAX / per_vec)
        {
            if (passed_fd >= 0) close(passed_fd);
            send_error_code(client_fd, CUVS_STATUS_ERROR, "transient BF payload overflow");
            return;
        }
    }

    size_t vec_bytes = (size_t)cmd->n_vecs * cmd->dim * sizeof(float);
    size_t tid_bytes = (size_t)cmd->n_vecs * sizeof(uint64_t);
    size_t total     = vec_bytes + tid_bytes;

    /* Map the corpus (memfd tier via SCM_RIGHTS; else named shm). */
    void *mem;
    if (passed_fd >= 0)
    {
        mem = shm_map_read_passed(passed_fd, total);
        close(passed_fd);
    }
    else
    {
        int cfd = shm_open(cmd->filter_shm_key, O_RDONLY, 0);
        if (cfd < 0) { send_error(client_fd, "corpus shm_open failed"); return; }
        if (!shm_check_peer_owner(cfd, g_peer_uid)) { close(cfd); send_error(client_fd, "corpus shm owner mismatch"); return; }   /* #87 finding 1 */
        mem = shm_map_read(cfd, total);
        close(cfd);
    }
    if (mem == MAP_FAILED) { send_error(client_fd, "corpus mmap failed"); return; }

    const float    *vecs = (const float *)mem;
    const uint64_t *tids = (const uint64_t *)((const char *)mem + vec_bytes);

    /* Map the query shm. */
    size_t q_bytes = (size_t)cmd->dim * sizeof(float);
    int qfd = shm_open(cmd->shm_key, O_RDONLY, 0);
    if (qfd < 0) { munmap(mem, total); send_error(client_fd, "query shm_open failed"); return; }
    if (!shm_check_peer_owner(qfd, g_peer_uid)) { close(qfd); munmap(mem, total); send_error(client_fd, "query shm owner mismatch"); return; }   /* #87 finding 1 */
    float *query = shm_copy_read(qfd, q_bytes);
    close(qfd);
    if (query == MAP_FAILED) { munmap(mem, total); send_error(client_fd, "query mmap failed"); return; }

    int k  = (int)cmd->k; if (k < 1) k = 1;
    int sk = (k < (int)cmd->n_vecs) ? k : (int)cmd->n_vecs;

    /* --- VRAM admission (NON-EVICTING). Hold g_index_mutex across the short
     * search so total_vram_used() stays consistent (no reservation counter). --- */
    pthread_mutex_lock(&g_index_mutex);

    size_t needed = vec_bytes;   /* corpus uploaded to the GPU as float32 */
    int    dev    = pick_gpu_for_index(needed);
    if (dev < 0
        || (g_max_vram_per_gpu[dev] > 0
            && total_vram_used(dev) + needed > g_max_vram_per_gpu[dev])
        || needed > gpu_free_vram_bytes(dev))
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(query, q_bytes);
        munmap(mem, total);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_OOM_FALLBACK;
        snprintf(hdr.error, sizeof(hdr.error),
                 "transient BF corpus %zu MB exceeds free GPU VRAM; reduce the WHERE "
                 "selectivity, build a flat index, or use a cagra/ivfpq index",
                 needed / (1024 * 1024));
        LOG_WARN("[handle_search_bf_transient] db=%u %s\n", cmd->db_oid, hdr.error);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    CuvsSearchResult *res = malloc((size_t)sk * sizeof(CuvsSearchResult));
    CuvsResult       *out = malloc((size_t)sk * sizeof(CuvsResult));
    int rc = (!res || !out)
           ? -1
           : cuvs_brute_force_search(vecs, query, cmd->n_vecs, (int)cmd->dim,
                                     sk, cmd->metric, res, dev);

    pthread_mutex_unlock(&g_index_mutex);

    munmap(query, q_bytes);

    if (rc != 0)
    {
        free(res); free(out);
        munmap(mem, total);
        send_error(client_fd, "transient BF search failed");
        return;
    }

    /* Map corpus rows -> TIDs (tids still mapped). */
    int pn = 0;
    for (int j = 0; j < sk; j++)
    {
        int64_t row = res[j].item_id;
        if (row < 0 || row >= cmd->n_vecs)
            continue;
        out[pn].tid      = tids[row];
        out[pn].distance = res[j].distance;
        pn++;
    }
    munmap(mem, total);
    free(res);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint32_t lat = (uint32_t)((t1.tv_sec - t0.tv_sec) * 1000000 +
                              (t1.tv_nsec - t0.tv_nsec) / 1000);

    CuvsReplyHeader hdr = {0};
    hdr.status     = CUVS_STATUS_OK;
    hdr.n_results  = (uint32_t)pn;
    hdr.latency_us = lat;
    send_all(client_fd, &hdr, sizeof(hdr));
    if (pn > 0)
        send_all(client_fd, out, (size_t)pn * sizeof(CuvsResult));
    free(out);
}


/* All result IDs have been converted to TIDs when this snapshot is used.
 * Writers can append beyond end or release their reference to these rows. */
typedef struct DeltaTail {
    DeltaRows *rows;
    int64_t first, end;
    uint32_t dim, metric;
} DeltaTail;

static DeltaTail
delta_tail_pin(const IndexEntry *e)
{
    DeltaTail tail = {NULL, e->delta_n_indexed, e->n_delta, e->dim, e->metric};
    if (tail.end > tail.first)
    {
        tail.rows = e->delta_rows;
        delta_rows_pin(tail.rows);
    }
    return tail;
}

static int
delta_finish_candidates(const DeltaTail *tail, const float *query,
                        CuvsResult *cand, int n, int k, CuvsResult *out)
{
    for (int64_t i = tail->first; i < tail->end; i++, n++)
    {
        cand[n].tid = tail->rows->tids[i];
        cand[n].distance = delta_tail_distance(tail->metric, query,
            tail->rows->vectors + (size_t) i * tail->dim, (int) tail->dim);
    }
    delta_sort_candidates(cand, n, tail->metric);
    int kept = n < k ? n : k;
    int *unique = kept > 0 ? malloc((size_t) kept * sizeof(*unique)) : NULL;
    if (unique)
    {
        kept = cuvs_first_unique_tids(cand, sizeof(*cand), offsetof(CuvsResult, tid),
                                      n, kept, unique);
        for (int i = 0; i < kept; i++)
            out[i] = cand[unique[i]];
        free(unique);
    }
    else
        memcpy(out, cand, (size_t) kept * sizeof(*cand));
    return kept;
}

/* Map base result IDs, dropping GPU padding. */
static int
cagra_finish_one(const IndexEntry *e, const CuvsSearchResult *base, int k, CuvsResult *out)
{
    int n = 0;
    for (int i = 0; i < k; i++)
    {
        int64_t id = base[i].item_id;
        if (id < 0 || id >= e->n_vecs)
            continue;
        out[n++] = (CuvsResult) {.tid = e->tids[id], .distance = base[i].distance};
    }
    return n;
}

/* Map GPU delta IDs under the registry lock. A failed merge allocation
 * leaves the base results available for PostgreSQL's auto-mode merge. */
static int
cagra_collect_candidates(const IndexEntry *e, const CuvsSearchResult *base, int k,
                         const CuvsSearchResult *draw, int n_dc,
                         CuvsResult *out, CuvsResult **merge)
{
    CuvsResult *cand = NULL;
    if (draw && n_dc > 0)
        cand = malloc((size_t) (k + n_dc + (e->n_delta - e->delta_n_indexed)) * sizeof(*cand));
    *merge = cand;
    if (!cand)
        return cagra_finish_one(e, base, k, out);
    int n = cagra_finish_one(e, base, k, cand);
    for (int i = 0; i < n_dc; i++)
    {
        int64_t id = draw[i].item_id;
        if (id < 0 || id >= e->delta_n_indexed)
            continue;
        cand[n++] = (CuvsResult) {.tid = e->delta_rows->tids[id], .distance = draw[i].distance};
    }
    return n;
}

/* The number of results delta_finish_candidates keeps, known before the tail
 * is scored: a search records its statistics, releases g_index_mutex and only
 * then scores, so it does not wait for the registry lock a second time. */
static int
delta_finish_count(const DeltaTail *tail, int n, int k)
{
    int64_t total = (int64_t) n + (tail->end - tail->first);
    return total < k ? (int) total : k;
}

/* Score the tail and merge without g_index_mutex, then drop the pin. The
 * result stays valid if the resident copy is lost meanwhile. */
static int
delta_finish_unlocked(DeltaTail *tail, const float *query,
                      CuvsResult *cand, int n, int k, CuvsResult *out)
{
#ifdef CUVS_TEST_HOOKS
    if (tail->rows)
        delta_test_pause("score");
#endif
    int kept = delta_finish_candidates(tail, query, cand, n, k, out);
    delta_rows_release(tail->rows);
    tail->rows = NULL;
    return kept;
}

/* ----------------------------------------------------------------
 * Handle SEARCH command
 * ---------------------------------------------------------------- */
static void
handle_search(int client_fd, const CuvsCmdFrame *cmd)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

#ifdef CUVS_TEST_HOOKS
    delta_test_pause("request");
    /* 3S test seam: delay the reply (before taking the index lock so other
     * searches are unaffected) to exercise backend cancel + daemon disconnect. */
    {
        const char *d = getenv("CUVS_FAULT_SEARCH_DELAY_MS");
        long ms = (d && d[0]) ? atol(d) : 0;
        if (ms > 0)
        {
            LOG_INFO("[handle_search] fault: delaying reply %ld ms\n", ms);
            usleep((useconds_t) ms * 1000);
        }
    }
#endif

    pthread_mutex_lock(&g_index_mutex);

    IndexEntry *e = find_index(cmd->db_oid, cmd->index_oid);
    if (e)
    {
        cache_counter_bump(g_cache_hits, e);
    }
    else
    {
        int load_rc = load_index(cmd->db_oid, cmd->index_oid, CUVS_RQ_LOAD);
        if (load_rc == 0)
        {
            e = find_index(cmd->db_oid, cmd->index_oid);
            if (e)
            {
                cache_counter_bump(g_cache_reloads, e);
                cache_counter_bump(g_cache_misses, e);
            }
        }
        else
        {
            g_cache_misses[usable_gpu(0)]++;
        }

        if (!e)
        {
            /* Distinguish VRAM exhaustion (-2) from file-not-found (-1). */
            int reply_status;
            if (load_rc == -2)
            {
                reply_status = CUVS_STATUS_OOM_FALLBACK;
            }
            else
            {
                reply_status = CUVS_STATUS_NOT_FOUND;
                /* Phase 3D: check cold registry for GCS download. */
                if (g_snapshot_uri[0] != '\0')
                {
                    for (int i = 0; i < g_n_cold_indexes; i++)
                    {
                        ColdIndexEntry *ce = &g_cold_indexes[i];
                        if (ce->valid && ce->db_oid == cmd->db_oid &&
                            ce->index_oid == cmd->index_oid)
                        {
                            ce->cache_miss_count++;
                            if (ce->warmup_state == WARMUP_COLD ||
                                ce->warmup_state == WARMUP_FAILED)
                            {
                                ce->warmup_state = WARMUP_QUEUED;
                                warmup_enqueue(ce->db_oid, ce->index_oid,
                                               ce->relfilenode, ce->table_oid, 1);
                            }
                            break;
                        }
                    }
                }
            }

            pthread_mutex_unlock(&g_index_mutex);
            CuvsReplyHeader hdr = {0};
            hdr.status = (uint32_t)reply_status;
            if (load_rc == -2 && t_reload_rej.reason != CUVS_ADMISSION_NONE &&
                cuvs_admission_encode(&t_reload_rej, hdr.err_out, sizeof(hdr.err_out)) < 0)
                hdr.err_out[0] = '\0';
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }
    }

    e->last_search = time(NULL);

    /* Stale: heap writes happened since the build, so the CAGRA graph is missing
     * rows. Don't search a stale graph — tell the backend to use the CPU path
     * (correct, current results) until a REINDEX rebuilds the graph. */
    if (e->stale)
    {
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_STALE;
        strncpy(hdr.error, "index stale (writes since build)", sizeof(hdr.error) - 1);
        record_search_stat(e, CUVS_STATUS_STALE, 0, hdr.error);
        pthread_mutex_unlock(&g_index_mutex);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }
    if (!entry_current(e, cmd))
    {
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_NOT_CURRENT;
        strncpy(hdr.error, ENTRY_NOT_CURRENT_TEXT, sizeof(hdr.error) - 1);
        record_search_stat(e, CUVS_STATUS_NOT_CURRENT, 0, hdr.error);
        pthread_mutex_unlock(&g_index_mutex);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    /* The metric is baked into the CAGRA graph at build time. A query carrying
     * a different opclass metric means this index was built before the
     * build-metric fix (always-L2) and must be REINDEXed — otherwise we'd
     * silently return results from a wrong-metric graph. Reject it. */
    if (cmd->metric != e->metric)
    {
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_METRIC_MISMATCH;
        snprintf(hdr.error, sizeof(hdr.error),
                 "index built with metric %u but queried with metric %u; REINDEX required",
                 e->metric, cmd->metric);
        record_search_stat(e, CUVS_STATUS_METRIC_MISMATCH, 0, hdr.error);
        pthread_mutex_unlock(&g_index_mutex);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    /* Map shm query vector */
    size_t vec_bytes = (size_t)cmd->dim * sizeof(float);
    int shm_fd = shm_open(cmd->shm_key, O_RDONLY, 0);
    if (shm_fd < 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "shm_open failed");
        return;
    }
    if (!shm_check_peer_owner(shm_fd, g_peer_uid))   /* #87 finding 1 */
    {
        close(shm_fd);
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "shm owner mismatch");
        return;
    }

    float *query = shm_copy_read(shm_fd, vec_bytes);
    close(shm_fd);
    if (query == MAP_FAILED)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "mmap failed");
        return;
    }

    /* Reject a dimension-mismatched query BEFORE it reaches cuVS. cuVS throws
     * a RAFT failure on mismatch, and the resulting sticky CUDA error has
     * aborted the entire daemon (SIGABRT), taking down every backend. This is
     * a user error: distinct status, no CPU fallback. */
    if (cmd->dim != e->dim)
    {
        munmap(query, vec_bytes);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_DIM_MISMATCH;
        snprintf(hdr.error, sizeof(hdr.error),
                 "query dim %u does not match index dim %u", cmd->dim, e->dim);
        record_search_stat(e, CUVS_STATUS_DIM_MISMATCH, 0, hdr.error);
        pthread_mutex_unlock(&g_index_mutex);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    int k = (int)cmd->k;

    /* Phase 3L: GPU brute-force (exact) search, unsharded. The resident BF index
     * over the `.vectors` sidecar is (re)built lazily at the requested precision.
     * If it is unavailable (sidecar missing / stale generation / won't fit) we
     * fail closed with NO_VECTORS so the backend raises a clear "REINDEX to
     * enable brute_force" error rather than silently returning ANN results.
     * Delta is NOT merged here — `.vectors` already covers the full base corpus
     * exactly. Sharded BF runs in the fanout block below.
     *
     * ADR-073: a flat index (e->is_flat) FORCES this brute-force path regardless
     * of cmd->search_mode. flat has handle == NULL, so the cagra dispatch below
     * would deref NULL; the backend's flat_gettuple already sends search_mode=1,
     * and this is the daemon-side defense-in-depth that also covers any other
     * caller (e.g. a batch path that did not set search_mode). */
    /* A CAGRA search returns at most CUVS_CAGRA_MAX_K results: a request for more is answered here too, exactly. */
    if ((cmd->search_mode == 1 || e->is_flat ||
         ((int64_t)k < e->n_vecs ? (int64_t)k : e->n_vecs) > CUVS_CAGRA_MAX_K) && e->shard_count < 2)
    {
        /* Phase 3L-9: micro-batched path. When bf_batch_wait_us>0 and the batch
         * worker is up, hand this request to the worker instead of dispatching
         * inline: release g_index_mutex (lock order is index-then-bf), enqueue,
         * and block until the worker fills our result. The query shm stays mapped
         * (req.query points at it) until we reply. On a full queue we degrade to
         * the immediate path below by re-acquiring the lock and re-finding e. */
        if (cmd->bf_batch_wait_us > 0 && g_batch_worker_started
            && !(cmd->use_prefilter && cmd->n_filter_tids > 0
                 && e->handle != NULL && e->rev_tids != NULL
                 && e->rev_item_ids != NULL))
        {
            CuvsBatchKey     key  = { cmd->db_oid, cmd->index_oid, cmd->bf_precision,
                                      cmd->dim, 1 /* mode: brute_force */,
                                      0, 0 /* CAGRA tuning is unused */ };
            CuvsResult   *rout = malloc((size_t) k * sizeof(CuvsResult));
            int           enqueued = 0;
            CuvsBatchRequest req;

            pthread_mutex_unlock(&g_index_mutex);   /* release BEFORE taking g_batch_mtx */

            if (rout)
            {
                req.key     = key;   req.query  = query;  req.k = k;
                req.wait_us = cmd->bf_batch_wait_us;
                req.out     = rout;  req.n_out  = 0;
                req.status  = CUVS_STATUS_ERROR; req.done = 0;

                pthread_mutex_lock(&g_batch_mtx);
                if (!g_shutdown && g_batch_queue_n < CUVS_BATCH_MAX)
                {
                    g_batch_queue[g_batch_queue_n++] = &req;
                    enqueued = 1;
                    pthread_cond_signal(&g_batch_cond);
                    while (!req.done)                       /* spurious-wakeup safe */
                        pthread_cond_wait(&g_batch_done_cond, &g_batch_mtx);
                }
                pthread_mutex_unlock(&g_batch_mtx);
            }

            if (enqueued)
            {
                munmap(query, vec_bytes);
                CuvsReplyHeader hdr = {0};
                hdr.status = (uint32_t) req.status;
                if (req.status == CUVS_STATUS_OK)
                {
                    hdr.n_results = (uint32_t) req.n_out;
                    send_all(client_fd, &hdr, sizeof(hdr));
                    if (req.n_out > 0)
                        send_all(client_fd, rout, (size_t) req.n_out * sizeof(CuvsResult));
                }
                else
                {
                    if (req.status == CUVS_STATUS_NO_VECTORS)
                        strncpy(hdr.error,
                                "brute_force requested but the .vectors sidecar is "
                                "missing or stale; REINDEX to enable it",
                                sizeof(hdr.error) - 1);
                    send_all(client_fd, &hdr, sizeof(hdr));
                }
                free(rout);
                return;
            }

            /* Could not enqueue (queue full / malloc fail): degrade to the
             * immediate path. Re-acquire the lock and re-find the entry. */
            free(rout);
            pthread_mutex_lock(&g_index_mutex);
            e = find_index(cmd->db_oid, cmd->index_oid);
            if (!e)
            {
                munmap(query, vec_bytes);
                pthread_mutex_unlock(&g_index_mutex);
                CuvsReplyHeader hdr = {0};
                hdr.status = CUVS_STATUS_NOT_FOUND;
                send_all(client_fd, &hdr, sizeof(hdr));
                return;
            }
            /* fall through to the immediate path with e + the still-mapped query */
        }

        refresh_main_bf_cache(e, cmd->bf_precision);
        if (!e->main_bf_idx
            && !(cmd->use_prefilter && cmd->n_filter_tids > 0
                 && e->handle != NULL && e->rev_tids != NULL
                 && e->rev_item_ids != NULL))
        {
            munmap(query, vec_bytes);
            CuvsReplyHeader hdr = {0};
            hdr.status = CUVS_STATUS_NO_VECTORS;
            strncpy(hdr.error,
                    "brute_force requested but the .vectors sidecar is missing or "
                    "stale; REINDEX to enable it",
                    sizeof(hdr.error) - 1);
            record_search_stat(e, CUVS_STATUS_NO_VECTORS, 0, hdr.error);
            pthread_mutex_unlock(&g_index_mutex);
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }

        /* 3O: GPU BITSET prefilter path.
         * Converts filter TIDs → bitset via rev map, then calls cuVS filtered BF.
         * Falls through to D-wedge below on any allocation or search failure. */
        if (cmd->use_prefilter && cmd->n_filter_tids > 0
            && e->rev_tids != NULL && e->rev_item_ids != NULL)
        {
            size_t    flt_bytes  = (size_t)cmd->n_filter_tids * sizeof(uint64_t);
            void     *flt_mem    = MAP_FAILED;
            uint64_t *flt_tids   = NULL;
            uint32_t *bitset     = NULL;
            CuvsSearchResult *praw     = NULL;
            CuvsResult       *presults = NULL;
            int pn = 0, did_prefilter = 0, used_cagra = 0;

            flt_mem = map_shm_readonly(cmd->filter_shm_key, flt_bytes, g_peer_uid);
            if (flt_mem != MAP_FAILED)
                flt_tids = (uint64_t *)flt_mem;

            if (flt_tids) {
                int64_t  nv      = e->n_vecs;
                uint32_t nwords  = (uint32_t)((nv + 31) / 32);
                bitset   = malloc((size_t)nwords * sizeof(uint32_t));
                praw     = malloc((size_t)(k > 0 ? k : 1) * sizeof(CuvsSearchResult));
                presults = malloc((size_t)(k > 0 ? k : 1) * sizeof(CuvsResult));

                if (bitset && praw && presults) {
                    /* The wrappers now pad slots the corpus cannot fill (TAIL
                     * CONTRACT in cuvs_wrapper.h, #103). Seeding the same
                     * sentinel the loop stops on keeps this loop safe against a
                     * wrapper that returns non-zero after a partial write. */
                    for (int pi = 0; pi < k; pi++)
                        praw[pi].item_id = -1;
                    /* pg_cuvs convention: bit=1 = exclude. Start all excluded;
                     * the cuVS wrapper inverts this to cuVS's bit=1 = include. */
                    memset(bitset, 0xFF, (size_t)nwords * sizeof(uint32_t));
                    /* clear bits for filter items (include them). n_included
                     * counts bits actually cleared -- cmd->n_filter_tids is
                     * the backend's filter TID count, but the binary search
                     * above silently skips a TID this index's rev map can't
                     * find (e.g. a post-build delta row, a tombstoned row),
                     * so n_included <= cmd->n_filter_tids in general (#133
                     * review F2). Used below to size the short-fill guard. */
                    int64_t n_included = 0;
                    for (uint32_t fi = 0; fi < cmd->n_filter_tids; fi++) {
                        uint64_t want = flt_tids[fi];
                        int64_t lo = 0, hi = nv - 1;
                        while (lo <= hi) {
                            int64_t mid = lo + (hi - lo) / 2;
                            if (e->rev_tids[mid] == want) {
                                int32_t iid = e->rev_item_ids[mid];
                                if (iid >= 0 && (int64_t)iid < nv) {
                                    bitset[iid >> 5] &= ~(1u << (iid & 31));
                                    n_included++;
                                }
                                break;
                            }
                            if (e->rev_tids[mid] < want) lo = mid + 1;
                            else                          hi = mid - 1;
                        }
                    }

                    /* CAGRA prefilter first (approx, faster); fall back to BF. */
                    int pret = 1;
                    int short_fill_detected = 0;
                    if (e->handle != NULL && k <= CUVS_CAGRA_MAX_K) {   /* more: the BF fallback below */
                        pret = cuvs_cagra_search_filtered(
                            e->handle, query, (int)cmd->dim, k,
                            bitset, nv, praw, e->gpu_device_id,
                            cmd->itopk_size, cmd->search_width);
                        if (pret == 0) {
                            used_cagra = 1;
                            /* #133 / ADR-083: 3O's BITSET-masked CAGRA traversal
                             * can collapse on anti-correlated filters -- selectivity
                             * does not predict it (measured recall 0.0 across
                             * 0.0001-0.5 selectivity), but the traversal never
                             * reaching the passing rows does: it comes back with
                             * far fewer than k filled slots. Healthy cells returned
                             * exactly min(k, |included filter|); every measured
                             * collapsed cell returned <=2.02 out of k=10. TAIL
                             * CONTRACT (cuvs_wrapper.h, #103) pads unfilled slots
                             * with CUVS_PAD_ITEM_ID; the documented contract says
                             * padding is trailing-only, but cuvs_wrapper.cu's own
                             * comment on store_result() only guarantees the
                             * sentinel lands somewhere in [0, bk) -- so count every
                             * slot rather than stop at the first pad, which stays
                             * correct even if that ever isn't strictly trailing.
                             *
                             * `expect` is what a correct answer could return: k,
                             * or the whole INCLUDED filter set if that is smaller
                             * than k (n_included, not cmd->n_filter_tids -- see
                             * above; a short-but-correct answer must not be
                             * mistaken for a collapse). Strict `filled < expect`
                             * (#133 review F1): every measured healthy cell
                             * returned exactly `expect`, with no observed
                             * in-between case, and the measured collapse ceiling
                             * (2.02/10) is far below even a `expect - 1` floor, so
                             * tightening from the original half-of-expect margin
                             * does not risk misfiring on a real partial fill.
                             *
                             * Gated on e->main_bf_idx != NULL (#133 review F3):
                             * detecting a collapse is only actionable if a BF
                             * fallback target exists. Without this gate, an index
                             * with no `.vectors` sidecar would have pret forced
                             * back to 1 with nothing to retry into, and the
                             * request would fail with CUVS_STATUS_NO_VECTORS
                             * instead of returning 3O's (possibly degraded but
                             * still approximate) results -- turning a recall
                             * problem into an availability regression. */
                            int filled = 0;
                            for (int fi = 0; fi < k; fi++)
                                if (praw[fi].item_id != CUVS_PAD_ITEM_ID)
                                    filled++;
                            int expect = k;
                            if (n_included < (int64_t)expect)
                                expect = (int)n_included;
                            if (filled < expect && e->main_bf_idx != NULL) {
                                pret = 1;
                                used_cagra = 0;
                                short_fill_detected = 1;
                            }
                        }
                    }
                    if (pret != 0 && e->main_bf_idx != NULL) {
                        pret = cuvs_bf_search_filtered(
                            e->main_bf_idx, query, (int)cmd->dim, k,
                            bitset, nv, praw, delta_gpu_of(e));
                        /* Count the retry only once it actually ran (#133
                         * review F3), not merely detected -- a search error
                         * unrelated to the short-fill collapse (e.g. a
                         * concurrent OOM) must not be attributed to it. */
                        if (short_fill_detected)
                            e->prefilter_fallback_count++;
                    }
                    if (pret == 0) {
                        did_prefilter = 1;
                        munmap(query, vec_bytes);  /* unmap before D-wedge path runs */
                        for (int i = 0; i < k; i++) {
                            int64_t id = praw[i].item_id;
                            if (id < 0 || id >= e->n_vecs) break;
                            presults[pn].tid      = e->tids[id];
                            presults[pn].distance = praw[i].distance;
                            pn++;
                        }
                    }
                }
            }

            free(bitset);
            free(praw);
            if (flt_mem != MAP_FAILED) munmap(flt_mem, flt_bytes);

            if (did_prefilter) {
                clock_gettime(CLOCK_MONOTONIC, &t1);
                uint32_t lat3o = (uint32_t)(
                    (t1.tv_sec - t0.tv_sec) * 1000000 +
                    (t1.tv_nsec - t0.tv_nsec) / 1000);
                record_search_stat(e, CUVS_STATUS_OK, lat3o, NULL);
                e->last_requested_k = cmd->k;
                e->last_returned_k  = (uint32_t) pn;
                e->last_search_mode = used_cagra ? 4 : 3; /* 4=cagra_prefilter, 3=gpu_bf_prefilter */
                pthread_mutex_unlock(&g_index_mutex);
                CuvsReplyHeader hdr3o = {0};
                hdr3o.status     = CUVS_STATUS_OK;
                hdr3o.n_results  = (uint32_t) pn;
                hdr3o.latency_us = lat3o;
                send_all(client_fd, &hdr3o, sizeof(hdr3o));
                if (pn > 0)
                    send_all(client_fd, presults, (size_t) pn * sizeof(CuvsResult));
                free(presults);
                return;
            }
            free(presults);
            /* 3O failed (search error or malloc); fall through to D-wedge. */
        }

        if (!e->main_bf_idx)
        {
            munmap(query, vec_bytes);
            CuvsReplyHeader hdr = {0};
            hdr.status = CUVS_STATUS_NO_VECTORS;
            strncpy(hdr.error,
                    "prefilter failed and no brute-force vectors are available",
                    sizeof(hdr.error) - 1);
            record_search_stat(e, hdr.status, 0, hdr.error);
            pthread_mutex_unlock(&g_index_mutex);
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }

        /* D-wedge: exact BF over the whole corpus, then post-filter down to the
         * whitelist -- so the fetch depth must be deep enough that ~k filtered
         * rows survive. For a filter uncorrelated with distance the j-th
         * filtered neighbour sits at unfiltered rank ~ j/sel, so the depth has
         * to scale with 1/sel. A fixed 4x ignores selectivity and collapses:
         * ADR-082 measured recall 0.011 with 0.11 rows returned at sel=0.001.
         * The 2x factor covers the variance of Binomial(bk, sel) so ~k rows
         * survive rather than exactly k in expectation. bk is clamped to the
         * corpus and to the exact-fallback chunk cap below. If that prefix
         * comes up short, the sidecar path scans only whitelist vectors in
         * bounded chunks. */
        int64_t bk_target = (int64_t) k;
        if (cmd->n_filter_tids > 0)
        {
            double sel = (e->main_bf_n > 0)
                ? (double) cmd->n_filter_tids / (double) e->main_bf_n
                : 0.0;
            bk_target = (int64_t) k * 4;
            if (sel > 0.0)
            {
                /* Clamp in double space before converting: a pathologically
                 * small selectivity (a stale reltuples, say) would otherwise
                 * overflow the int64_t conversion, which is undefined. The
                 * corpus is the only meaningful ceiling anyway. */
                double want = (double) k / sel * 2.0;
                double cap  = (double) e->main_bf_n;
                if (want > cap)
                    want = cap;
                if (want > (double) bk_target)
                    bk_target = (int64_t) want;
            }
        }
        int exact_chunk_cap = (cmd->n_vecs > 0 && cmd->n_vecs <= INT32_MAX)
            ? (int)cmd->n_vecs : 1;
        int64_t bk_limit = exact_chunk_cap > k ? exact_chunk_cap : k;
        int64_t bk_value = bk_target < e->main_bf_n ? bk_target : e->main_bf_n;
        if (bk_value > bk_limit)
            bk_value = bk_limit;
        int bk = (int)bk_value;
        CuvsSearchResult *raw     = malloc((size_t)(bk > 0 ? bk : 1) * sizeof(CuvsSearchResult));
        CuvsResult       *results = malloc((size_t)(k  > 0 ? k  : 1) * sizeof(CuvsResult));
        if (!raw || !results)
        {
            free(raw); free(results);
            munmap(query, vec_bytes);
            pthread_mutex_unlock(&g_index_mutex);
            send_error(client_fd, "malloc failed");
            return;
        }

        int ret = (bk > 0)
            ? cuvs_bf_search(e->main_bf_idx, query, (int) cmd->dim, bk, raw, delta_gpu_of(e))
            : 0;
        if (ret != 0)
        {
            free(raw); free(results);
            munmap(query, vec_bytes);
            CuvsReplyHeader hdr = {0};
            hdr.status = (ret == 2) ? CUVS_STATUS_DIM_MISMATCH : CUVS_STATUS_OOM_FALLBACK;
            strncpy(hdr.error,
                    (ret == 2) ? "query dim != index dim" : "brute_force search failed",
                    sizeof(hdr.error) - 1);
            record_search_stat(e, hdr.status, 0, hdr.error);
            pthread_mutex_unlock(&g_index_mutex);
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }

        /* D-wedge spike: open filter shm and mmap the sorted TID array. */
        uint64_t *filter_tids = NULL;
        void     *filter_mem  = MAP_FAILED;
        size_t    filter_bytes = 0;
        if (cmd->n_filter_tids > 0)
        {
            filter_bytes = (size_t)cmd->n_filter_tids * sizeof(uint64_t);
            filter_mem = map_shm_readonly(cmd->filter_shm_key, filter_bytes, g_peer_uid);
            if (filter_mem != MAP_FAILED)
            {
                filter_tids = malloc(filter_bytes);
                if (filter_tids)
                {
                    memcpy(filter_tids, filter_mem, filter_bytes);
                    cuvs_u64_sort(filter_tids, cmd->n_filter_tids);
                }
            }
        }
        if (filter_mem != MAP_FAILED)
        {
            munmap(filter_mem, filter_bytes);
            filter_mem = MAP_FAILED;
        }

        /* Fail closed, keyed on the REQUEST (n_filter_tids) rather than on the
         * shm key. This path exists to confine results to the caller's TID
         * whitelist (tenant isolation, ADR-063); returning the unfiltered top-k
         * with CUVS_STATUS_OK silently hands back rows the caller excluded.
         * Note an empty filter_shm_key with n_filter_tids > 0 must land here
         * too: an earlier version tested only the mmap result *inside* the
         * "key is non-empty" branch, so a frame with no key skipped the check
         * entirely and still produced unfiltered rows. The streaming-BF path
         * already refuses in the same situation — match it. */
        if (cuvs_filter_frame_refuses(cmd->n_filter_tids, filter_tids != NULL))
        {
            free(raw); free(results);
            free(filter_tids);
            munmap(query, vec_bytes);
            CuvsReplyHeader hdr = {0};
            hdr.status = CUVS_STATUS_ERROR;
            strncpy(hdr.error,
                    "filter TID set unavailable; refusing to return unfiltered rows",
                    sizeof(hdr.error) - 1);
            record_search_stat(e, hdr.status, 0, hdr.error);
            pthread_mutex_unlock(&g_index_mutex);
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }

        int n_valid = 0;
        for (int i = 0; i < bk && n_valid < k; i++)
        {
            int64_t id = raw[i].item_id;
            if (id < 0 || id >= e->n_vecs)
                continue;
            uint64_t tid = e->tids[id];
            if (filter_tids
                && !cuvs_u64_contains(filter_tids, cmd->n_filter_tids, tid))
                continue;
            results[n_valid].tid = tid;
            results[n_valid].distance = raw[i].distance;
            n_valid++;
        }
        free(raw);

        int exact_status = CUVS_STATUS_OK;
        int used_exact = 0;
        if (filter_tids && n_valid < k && (int64_t)bk < e->main_bf_n)
        {
            used_exact = 1;
            exact_status = search_filter_exact(
                e, query, filter_tids, cmd->n_filter_tids,
                k, exact_chunk_cap, results, &n_valid);
        }
        free(filter_tids);
        munmap(query, vec_bytes);

        if (exact_status != CUVS_STATUS_OK)
        {
            free(results);
            CuvsReplyHeader hdr = {0};
            hdr.status = (uint32_t)exact_status;
            strncpy(hdr.error,
                    "filtered search could not complete exact fallback",
                    sizeof(hdr.error) - 1);
            record_search_stat(e, hdr.status, 0, hdr.error);
            pthread_mutex_unlock(&g_index_mutex);
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }

        clock_gettime(CLOCK_MONOTONIC, &t1);
        uint32_t latency_us = (uint32_t)(
            (t1.tv_sec - t0.tv_sec) * 1000000 +
            (t1.tv_nsec - t0.tv_nsec) / 1000);

        record_search_stat(e, CUVS_STATUS_OK, latency_us, NULL);
        e->last_requested_k = cmd->k;
        e->last_returned_k  = (uint32_t) n_valid;
        e->last_search_mode = used_exact ? 6 : 3;

        pthread_mutex_unlock(&g_index_mutex);

        CuvsReplyHeader hdr = {0};
        hdr.status       = CUVS_STATUS_OK;
        hdr.n_results    = (uint32_t) n_valid;
        hdr.latency_us   = latency_us;
        hdr.delta_merged = 0;
        send_all(client_fd, &hdr, sizeof(hdr));
        if (n_valid > 0)
            send_all(client_fd, results, (size_t) n_valid * sizeof(CuvsResult));
        free(results);
        return;
    }

    /* Phase 3F/3G: sharded fanout. Search every shard for its top-(k+overfetch),
     * map each shard-local id to a global TID via the shard's tid_offset, merge
     * all candidates by distance (metric-aware), and return the global top-k.
     * One IPC request per logical index; the reply format is unchanged. Phase 3G
     * dispatches the per-shard searches concurrently (one pthread per shard) when
     * cuvs.parallel_fanout is on, cutting latency from sum(shard_i) toward
     * max(shard_i); off runs them sequentially (A/B baseline / kill switch).
     * cuvs.shard_overfetch widens each shard's request for recall at scale.
     * .delta: merged here from shard 0's GPU cache for auto/gpu (delta_merged=1);
     * cpu, or no usable cache, leaves it to the backend. Fail closed: any
     * shard search failure returns OOM_FALLBACK (CPU), never a partial result. */
    if (e->shard_count >= 2)
    {
        int sc        = e->shard_count;
        int overfetch = (int) cmd->shard_overfetch;
        int eff_k     = k + overfetch;
        if (eff_k < k) eff_k = k;            /* guard against overflow */
        int parallel  = (cmd->parallel_fanout != 0);
        int use_bf    = (cmd->search_mode == 1 || eff_k > CUVS_CAGRA_MAX_K);   /* Phase 3L: brute_force over shards */
        uint32_t snap_db  = e->db_oid;
        uint32_t snap_idx = e->index_oid;

        /* The sharded fanout below never consumes cmd->filter_shm_key, and the
         * merge does not re-apply the whitelist, so a filtered request answered
         * here would silently return rows the caller excluded. cuvs_ipc.h used
         * to promise a per-shard post-filter that was never implemented; until
         * it is, refuse rather than widen the result set. */
        if (cmd->n_filter_tids > 0)
        {
            munmap(query, vec_bytes);
            CuvsReplyHeader hdr = {0};
            hdr.status = CUVS_STATUS_ERROR;
            strncpy(hdr.error,
                    "filtered search is not implemented for sharded indexes",
                    sizeof(hdr.error) - 1);
            record_search_stat(e, hdr.status, 0, hdr.error);
            pthread_mutex_unlock(&g_index_mutex);
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }

        int use_gpu_delta = !use_bf && cmd->delta_search_mode != CUVS_DELTA_SEARCH_CPU;
        int delta_ready = 0;
        int delta_status = use_gpu_delta
                           ? prepare_delta_cache(&e, cmd->delta_search_mode, &delta_ready)
                           : CUVS_STATUS_OK;
        if (delta_status != CUVS_STATUS_OK)
        {
            munmap(query, vec_bytes);
            pthread_mutex_unlock(&g_index_mutex);
            send_delta_prepare_error(client_fd, delta_status);
            return;
        }

        /* Phase 3L: brute_force over a sharded index — ensure every shard has a
         * resident BF index over its range. Fail closed (NO_VECTORS) if the
         * global .vectors sidecar is missing/stale, exactly like the unsharded
         * path. Done under the lock before the in-flight window opens. */
        if (use_bf && !refresh_shard_bf_caches(e, cmd->bf_precision))
        {
            munmap(query, vec_bytes);
            CuvsReplyHeader hdr = {0};
            hdr.status = CUVS_STATUS_NO_VECTORS;
            strncpy(hdr.error,
                    "brute_force requested but the .vectors sidecar is missing or "
                    "stale; REINDEX to enable it",
                    sizeof(hdr.error) - 1);
            record_search_stat(e, CUVS_STATUS_NO_VECTORS, 0, hdr.error);
            pthread_mutex_unlock(&g_index_mutex);
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }

        ShardSearchArg *args    = calloc((size_t) sc, sizeof(ShardSearchArg));
        pthread_t      *threads = calloc((size_t) sc, sizeof(pthread_t));
        if (!args || !threads)
        {
            free(args); free(threads);
            munmap(query, vec_bytes);
            pthread_mutex_unlock(&g_index_mutex);
            send_error(client_fd, "malloc failed");
            return;
        }

        /* Snapshot each shard's descriptor and allocate its result buffer, then
         * drop the lock for the GPU dispatch. The shard handles and the `tids`
         * block stay valid lock-free by construction (ADR-022): sharded entries
         * are non-evictable, and same-index REINDEX/DROP is serialized against
         * this search by PostgreSQL's AccessExclusiveLock, so nothing frees them
         * mid-search. We must NOT reuse `e` after unlocking, though: a concurrent
         * eviction of some other index compacts g_indexes[] by value and can move
         * this struct — so we re-find by OID after the parallel window. */
        int64_t total_sk = 0;
        int     alloc_ok = 1;
        for (int s = 0; s < sc; s++)
        {
            ShardEntry *se = &e->shards[s];
            int sk = (int) (se->n_vecs < (int64_t) eff_k ? se->n_vecs : eff_k);
            if (sk < 0) sk = 0;
            args[s].handle        = se->handle;
            args[s].bf_idx        = se->bf_idx;   /* Phase 3L: NULL unless use_bf */
            args[s].use_bf        = use_bf;
            args[s].query         = query;
            args[s].dim           = (int) cmd->dim;
            args[s].sk            = sk;
            args[s].gpu_device_id = se->gpu_device_id;
            args[s].itopk_size    = cmd->itopk_size;
            args[s].search_width  = cmd->search_width;
            args[s].tid_offset    = se->tid_offset;
            args[s].shard_n_vecs  = se->n_vecs;
            args[s].rc            = 0;       /* skipped (sk==0) shards = OK / no candidates */
            if (sk > 0)
            {
                args[s].out = malloc((size_t) sk * sizeof(CuvsSearchResult));
                if (!args[s].out) { alloc_ok = 0; break; }
                total_sk += sk;
            }
        }
        if (!alloc_ok)
        {
            for (int s = 0; s < sc; s++) free(args[s].out);
            free(args); free(threads);
            munmap(query, vec_bytes);
            pthread_mutex_unlock(&g_index_mutex);
            send_error(client_fd, "malloc failed");
            return;
        }

        /* Phase 3G.4: mark this entry in-flight so a concurrent eviction (now
         * that sharded indexes are evictable) cannot free our shard handles
         * while we search them lock-free. Decremented after the re-lock below. */
        uint64_t fanout_residency = delta_residency(e);
        e->inflight++;
        g_unlocked_gpu_jobs++;

        pthread_mutex_unlock(&g_index_mutex);   /* ---- lock-free GPU dispatch ---- */
#ifdef CUVS_TEST_HOOKS
        delta_test_pause("shard-fanout");
        {
            const char *pause = getenv("CUVS_TEST_SHARD_PAUSE_MS");
            if (pause)
            {
                long ms = strtol(pause, NULL, 10);
                if (ms > 0 && ms <= 10000)
                {
                    LOG_INFO("[hnsw_admission_test] phase=shard-registered mono_us=%llu\n",
                        (unsigned long long)cuvs_hnsw_monotonic_us());
                    (void)poll(NULL, 0, (int)ms);
                }
            }
        }
#endif

        /* Parallel spawns one worker per non-empty shard; sequential runs them
         * inline (cuvs.parallel_fanout = off). A pthread_create failure degrades
         * that shard to inline execution (no leak, still correct). */
        for (int s = 0; s < sc; s++)
        {
            if (args[s].sk <= 0) continue;
            if (parallel &&
                pthread_create(&threads[s], NULL, shard_search_worker, &args[s]) == 0)
                args[s].threaded = 1;
            else
                shard_search_worker(&args[s]);
        }
        for (int s = 0; s < sc; s++)
            if (args[s].threaded)
                pthread_join(threads[s], NULL);

        /* Keep `query` mapped past the join: the GPU delta search below
         * (Phase 3G.3) still reads it; munmap after that. Re-acquire the lock to
         * update counters, search the delta cache, and merge. Re-find by
         * OID since the struct may have moved (eviction compaction) while we were
         * unlocked. The delta BF dispatch still runs under the lock. */
        pthread_mutex_lock(&g_index_mutex);
        g_unlocked_gpu_jobs--;
#ifdef CUVS_TEST_HOOKS
        LOG_INFO("[hnsw_admission_test] phase=shard-return mono_us=%llu\n",
            (unsigned long long)cuvs_hnsw_monotonic_us());
#endif
        e = find_index(snap_db, snap_idx);
        int same_resident = e && e->delta_residency == fanout_residency;
        if (same_resident && e->inflight > 0)
            e->inflight--;
        if (!same_resident || (use_gpu_delta && e->stale))
        {
            /* Shard results belong to the original resident base. A GPU
             * delta search also needs that base to stay valid. */
            for (int s = 0; s < sc; s++) free(args[s].out);
            free(args); free(threads);
            munmap(query, vec_bytes);
            pthread_mutex_unlock(&g_index_mutex);
            CuvsReplyHeader hdr = {0};
            hdr.status = same_resident ? CUVS_STATUS_STALE : CUVS_STATUS_SEARCH_RETRY;
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }

        /* Record per-shard outcomes; any shard failure fails the whole query
         * closed (CPU fallback), never a partial ANN result. */
        int shard_err = 0;
        for (int s = 0; s < sc; s++)
        {
            if (args[s].rc != 0)
            {
                e->shards[s].error_count++;
                e->shards[s].last_status = CUVS_STATUS_OOM_FALLBACK;
                shard_err = 1;
            }
            else if (args[s].sk > 0)
            {
                e->shards[s].search_count++;
                e->shards[s].last_status = CUVS_STATUS_OK;
            }
        }

        if (shard_err)
        {
            for (int s = 0; s < sc; s++) free(args[s].out);
            free(args); free(threads);
            munmap(query, vec_bytes);
            CuvsReplyHeader hdr = {0};
            hdr.status = CUVS_STATUS_OOM_FALLBACK;
            strncpy(hdr.error, "sharded search failed on a shard; CPU fallback",
                    sizeof(hdr.error) - 1);
            record_search_stat(e, CUVS_STATUS_OOM_FALLBACK, 0, hdr.error);
            pthread_mutex_unlock(&g_index_mutex);
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }

        /* cand holds base candidates (<= total_sk) plus up to k delta candidates; the delta merge below
         * grows it by the tail rows. */
        CuvsResult *cand = malloc((size_t) (total_sk + (int64_t) k) * sizeof(CuvsResult));
        CuvsResult *out  = malloc((size_t) k * sizeof(CuvsResult));
        if (!cand || !out)
        {
            for (int s = 0; s < sc; s++) free(args[s].out);
            free(args); free(threads); free(cand); free(out);
            munmap(query, vec_bytes);
            pthread_mutex_unlock(&g_index_mutex);
            send_error(client_fd, "malloc failed");
            return;
        }

        /* Collect candidates, mapping each shard-local id to a global TID. Uses
         * the snapshot tid_offset/n_vecs (stable per the invariant) and the
         * re-found entry's tids/n_vecs. */
        int n_total = 0;
        for (int s = 0; s < sc; s++)
        {
            int64_t toff = args[s].tid_offset;
            for (int j = 0; j < args[s].sk; j++)
            {
                int64_t id = args[s].out[j].item_id;
                if (id < 0 || id >= args[s].shard_n_vecs) continue;
                int64_t gid = toff + id;
                if (gid < 0 || gid >= e->n_vecs) continue;
                cand[n_total].tid      = e->tids[gid];
                cand[n_total].distance = args[s].out[j].distance;
                n_total++;
            }
            free(args[s].out);
        }
        free(args); free(threads);

        /* Phase 3G.3: search the resident delta on shard 0's GPU and merge
         * those candidates and the tail into the sharded result. */
        int delta_merged = 0;
        DeltaTail tail = {.metric = e->metric};
        if (delta_ready && e->delta_idx)
        {
            int eff_dk = (int) ((int64_t) k < e->delta_n_indexed ? (int64_t) k : e->delta_n_indexed);
            CuvsSearchResult *draw = malloc((size_t) eff_dk * sizeof(CuvsSearchResult));
            CuvsResult       *room = realloc(cand, (size_t) (n_total + eff_dk + (e->n_delta - e->delta_n_indexed))
                                                   * sizeof(CuvsResult));
            if (room)
                cand = room;
            if (draw && room && cuvs_bf_search(e->delta_idx, query, (int) cmd->dim, eff_dk,
                                       draw, delta_gpu_of(e)) == 0)
            {
                for (int i = 0; i < eff_dk; i++)
                {
                    int64_t id = draw[i].item_id;
                    if (id < 0 || id >= e->delta_n_indexed) continue;
                    cand[n_total].tid      = e->delta_rows->tids[id];
                    cand[n_total].distance = draw[i].distance;
                    n_total++;
                }
                tail = delta_tail_pin(e);
                delta_merged = 1;
            }
            free(draw);
        }
        /* The statistics go in before the merge, which runs without the lock. */
        int n_valid = delta_finish_count(&tail, n_total, k);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        uint32_t latency_us = (uint32_t)(
            (t1.tv_sec - t0.tv_sec) * 1000000 +
            (t1.tv_nsec - t0.tv_nsec) / 1000);
        if (!use_bf)
            e->delta_cpu_last = cmd->delta_search_mode == CUVS_DELTA_SEARCH_CPU;
        e->delta_merged_count += delta_merged;
        record_search_stat(e, CUVS_STATUS_OK, latency_us, NULL);
        e->last_requested_k = cmd->k;
        e->last_returned_k  = (uint32_t) n_valid;
        e->last_search_mode = use_bf ? 3 : 0;   /* Phase 3L: 3=gpu_bf, 0=gpu_cagra */
        pthread_mutex_unlock(&g_index_mutex);
        n_valid = delta_finish_unlocked(&tail, query, cand, n_total, k, out);
        munmap(query, vec_bytes);
        free(cand);

        CuvsReplyHeader hdr = {0};
        hdr.status       = CUVS_STATUS_OK;
        hdr.n_results    = (uint32_t) n_valid;
        hdr.latency_us   = latency_us;
        hdr.delta_merged = (uint32_t) delta_merged;
        send_all(client_fd, &hdr, sizeof(hdr));
        if (n_valid > 0)
            send_all(client_fd, out, (size_t) n_valid * sizeof(CuvsResult));
        free(out);
        return;
    }

    /* Phase 3I-1: CPU HNSW path — bypass GPU CAGRA when requested. */
    if (cmd->use_cpu_hnsw)
    {
        /* Lazy-load the .hnsw sidecar into RAM (held in e->hnsw_idx). */
        if (!e->hnsw_idx)
        {
            char hp[512];
            hnsw_file_path(hp, sizeof(hp), g_index_dir, e->db_oid, e->index_oid);
            e->hnsw_idx = cuvs_hnsw_deserialize(hp, (int)e->dim, e->metric,
                                                 (int)e->gpu_device_id);
            if (!e->hnsw_idx)
                LOG_WARN("[handle_search] HNSW sidecar not loadable for %u/%u; "
                         "using GPU CAGRA\n", e->db_oid, e->index_oid);
        }
        if (e->hnsw_idx)
        {
            CuvsSearchResult *hraw = malloc((size_t)k * sizeof(CuvsSearchResult));
            if (!hraw)
            {
                munmap(query, vec_bytes);
                pthread_mutex_unlock(&g_index_mutex);
                send_error(client_fd, "malloc failed");
                return;
            }
            int hret = cuvs_hnsw_search(e->hnsw_idx, query, (int)cmd->dim,
                                         k, 0, hraw);
            if (hret == 0)
            {
                CuvsResult *hresults = malloc((size_t)k * sizeof(CuvsResult));
                int hn_valid = 0;
                if (hresults)
                {
                    for (int i = 0; i < k; i++)
                    {
                        int64_t id = hraw[i].item_id;
                        if (id < 0 || id >= e->n_vecs) continue;
                        hresults[hn_valid].tid      = e->tids[id];
                        hresults[hn_valid].distance = hraw[i].distance;
                        hn_valid++;
                    }
                }
                free(hraw);
                munmap(query, vec_bytes);
                clock_gettime(CLOCK_MONOTONIC, &t1);
                uint32_t hlat = (uint32_t)((t1.tv_sec  - t0.tv_sec)  * 1000000 +
                                           (t1.tv_nsec - t0.tv_nsec) / 1000);
                record_search_stat(e, CUVS_STATUS_OK, hlat, NULL);
                e->last_requested_k  = cmd->k;
                e->last_returned_k   = (uint32_t)hn_valid;
                e->last_search_mode  = 1; /* cpu_hnsw */
                pthread_mutex_unlock(&g_index_mutex);
                CuvsReplyHeader hdr = {0};
                hdr.status     = CUVS_STATUS_OK;
                hdr.n_results  = (uint32_t)hn_valid;
                hdr.latency_us = hlat;
                send_all(client_fd, &hdr, sizeof(hdr));
                if (hn_valid > 0 && hresults)
                    send_all(client_fd, hresults,
                             (size_t)hn_valid * sizeof(CuvsResult));
                free(hresults);
                return;
            }
            /* HNSW search failed -> fall through to GPU CAGRA. */
            free(hraw);
            LOG_WARN("[handle_search] cuvs_hnsw_search failed for %u/%u; "
                     "retrying with GPU CAGRA\n", e->db_oid, e->index_oid);
        }
    }

    /* #160: micro-batched cagra path, the twin of the 3L-9 block above. Every
     * other unsharded shape has already returned by here (brute_force/flat,
     * sharded fanout, a successful CPU HNSW), so this is exactly the single
     * cagra dispatch point. Filtered requests are excluded: the cagra path's
     * filtering lives in the 3O/D-wedge blocks above, and a coalesced dispatch
     * has no per-request bitset — batching one here would silently drop the
     * whitelist. handle==NULL is left to the ADR-073 guard just below, which
     * fails closed with a clearer status than the worker could.
     *
     * Mechanically identical to the BF enqueue: release g_index_mutex (lock
     * order is index-then-batch), enqueue, block until the worker fills our
     * result. The query shm stays mapped (req.query points at it) until we
     * reply. On a full queue we degrade to the immediate path below by
     * re-acquiring the lock and re-finding e. */
    if (cmd->cagra_batch_wait_us > 0 && g_batch_worker_started
        && cmd->n_filter_tids == 0 && e->handle != NULL)
    {
        CuvsBatchKey     key = { cmd->db_oid, cmd->index_oid, 0 /* n/a */,
                                 cmd->dim, 0 /* mode: cagra */,
                                 cmd->itopk_size, cmd->search_width,
                                 cmd->delta_search_mode };
        CuvsResult      *rout = malloc((size_t) k * sizeof(CuvsResult));
        int              enqueued = 0;
        CuvsBatchRequest req;

        pthread_mutex_unlock(&g_index_mutex);   /* release BEFORE taking g_batch_mtx */

        if (rout)
        {
            req.key     = key;   req.query  = query;  req.k = k;
            req.wait_us = cmd->cagra_batch_wait_us;
            req.out     = rout;  req.n_out  = 0;
            req.status  = CUVS_STATUS_ERROR;
            req.delta_merged = 0; req.latency_us = 0; req.done = 0;

            pthread_mutex_lock(&g_batch_mtx);
            if (!g_shutdown && g_batch_queue_n < CUVS_BATCH_MAX)
            {
                g_batch_queue[g_batch_queue_n++] = &req;
                enqueued = 1;
                pthread_cond_signal(&g_batch_cond);
                while (!req.done)                       /* spurious-wakeup safe */
                    pthread_cond_wait(&g_batch_done_cond, &g_batch_mtx);
            }
            pthread_mutex_unlock(&g_batch_mtx);
        }

        if (enqueued)
        {
            munmap(query, vec_bytes);
            CuvsReplyHeader hdr = {0};
            hdr.status = (uint32_t) req.status;
            if (req.status == CUVS_STATUS_OK)
            {
                hdr.n_results    = (uint32_t) req.n_out;
                hdr.latency_us   = req.latency_us;
                hdr.delta_merged = (uint32_t) req.delta_merged;
                send_all(client_fd, &hdr, sizeof(hdr));
                if (req.n_out > 0)
                    send_all(client_fd, rout, (size_t) req.n_out * sizeof(CuvsResult));
            }
            else
            {
                if (req.status == CUVS_STATUS_STALE)
                    strncpy(hdr.error, "index stale (writes since build)",
                            sizeof(hdr.error) - 1);
                send_all(client_fd, &hdr, sizeof(hdr));
            }
            free(rout);
            return;
        }

        /* Could not enqueue (queue full / malloc fail): degrade to the
         * immediate path. Re-acquire the lock and re-find the entry. */
        free(rout);
        pthread_mutex_lock(&g_index_mutex);
        e = find_index(cmd->db_oid, cmd->index_oid);
        if (!e)
        {
            munmap(query, vec_bytes);
            pthread_mutex_unlock(&g_index_mutex);
            CuvsReplyHeader hdr = {0};
            hdr.status = CUVS_STATUS_SEARCH_RETRY;
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }
        /* fall through to the immediate path with e + the still-mapped query */
    }

    int delta_ready = 0;
    int delta_status = e->stale ? CUVS_STATUS_STALE : CUVS_STATUS_OK;
    if (delta_status == CUVS_STATUS_OK && e->handle)
        delta_status = prepare_delta_cache(&e, cmd->delta_search_mode, &delta_ready);
    if (delta_status != CUVS_STATUS_OK)
    {
        munmap(query, vec_bytes);
        pthread_mutex_unlock(&g_index_mutex);
        send_delta_prepare_error(client_fd, delta_status);
        return;
    }

    CuvsSearchResult *raw = malloc(k * sizeof(CuvsSearchResult));
    if (!raw)
    {
        munmap(query, vec_bytes);
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "malloc failed");
        return;
    }

    /* ADR-073 defense-in-depth: the cagra dispatch requires a non-NULL graph
     * handle. A flat index (is_flat, handle==NULL) must never reach here — the
     * brute-force gate above returns first — but guard structurally so any future
     * path landing here with handle==NULL fails closed instead of dereferencing. */
    if (e->handle == NULL)
    {
        free(raw);
        munmap(query, vec_bytes);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_NO_VECTORS;
        strncpy(hdr.error,
                "index has no CAGRA graph (flat/brute-force only)",
                sizeof(hdr.error) - 1);
        record_search_stat(e, CUVS_STATUS_NO_VECTORS, 0, hdr.error);
        pthread_mutex_unlock(&g_index_mutex);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    LOG_DEBUG("[handle_search] calling cuvs_cagra_search k=%d dim=%u...\n",
            k, cmd->dim);
    int ret = cuvs_cagra_search(e->handle, query, (int)cmd->dim, k, raw,
                                e->gpu_device_id, cmd->itopk_size, cmd->search_width);
    LOG_DEBUG("[handle_search] cuvs_cagra_search rc=%d\n", ret);

    if (ret != 0)
    {
        munmap(query, vec_bytes);
        free(raw);
        CuvsReplyHeader hdr = {0};
        /* ret==2 is the wrapper's own dim-mismatch guard (defense in depth in
         * case the pre-check above is ever bypassed). Everything else maps to
         * OOM_FALLBACK so the backend retries on CPU. */
        hdr.status = (ret == 2) ? CUVS_STATUS_DIM_MISMATCH : CUVS_STATUS_OOM_FALLBACK;
        strncpy(hdr.error,
                (ret == 2) ? "query dim != index dim" : "CAGRA search failed",
                sizeof(hdr.error) - 1);
        record_search_stat(e, hdr.status, 0, hdr.error);
        pthread_mutex_unlock(&g_index_mutex);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    CuvsResult *results = malloc(k * sizeof(CuvsResult));
    if (!results)
    {
        munmap(query, vec_bytes);
        free(raw);
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "malloc failed");
        return;
    }

    /* Search the GPU prefix and materialize candidates before scoring the tail. */
    CuvsSearchResult *draw = NULL;
    int               n_dc = 0;
    if (delta_ready && e->delta_idx)
    {
        n_dc = (int) ((int64_t) k < e->delta_n_indexed ? (int64_t) k : e->delta_n_indexed);
        draw = malloc((size_t) n_dc * sizeof(CuvsSearchResult));
        if (!draw
            || cuvs_bf_search(e->delta_idx, query, (int) cmd->dim, n_dc, draw,
                              e->gpu_device_id) != 0)
        {
            free(draw);             /* no usable delta -> base-only, as before */
            draw = NULL;
            n_dc = 0;
        }
    }
    CuvsResult *cand;
    int n_cand = cagra_collect_candidates(e, raw, k, draw, n_dc, results, &cand);
    int delta_merged = cand != NULL;
    DeltaTail tail = cand ? delta_tail_pin(e) : (DeltaTail) {0};
    int n_valid = cand ? delta_finish_count(&tail, n_cand, k) : n_cand;

    /* The statistics go in before the merge, which runs without the lock. */
    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint32_t latency_us = (uint32_t)(
        (t1.tv_sec - t0.tv_sec) * 1000000 +
        (t1.tv_nsec - t0.tv_nsec) / 1000);
    e->delta_cpu_last = cmd->delta_search_mode == CUVS_DELTA_SEARCH_CPU;
    e->delta_merged_count += delta_merged;
    record_search_stat(e, CUVS_STATUS_OK, latency_us, NULL);
    e->last_requested_k = cmd->k;
    e->last_returned_k  = (uint32_t)n_valid;
    e->last_search_mode = 0; /* gpu_cagra */

    pthread_mutex_unlock(&g_index_mutex);
    if (cand)
    {
        n_valid = delta_finish_unlocked(&tail, query, cand, n_cand, k, results);
        free(cand);
    }
    munmap(query, vec_bytes);
    free(draw);
    free(raw);

    CuvsReplyHeader hdr = {0};
    hdr.status       = CUVS_STATUS_OK;
    hdr.n_results    = (uint32_t)n_valid;
    hdr.latency_us   = latency_us;
    hdr.delta_merged = (uint32_t)delta_merged;

    send_all(client_fd, &hdr, sizeof(hdr));
    if (n_valid > 0)
        send_all(client_fd, results, (size_t)n_valid * sizeof(CuvsResult));

    free(results);
}

/* ----------------------------------------------------------------
 * Handle SEARCH_BATCH command (CUVS_OP_SEARCH_BATCH, Phase 3M)
 *
 * Q queries arrive in one request shm ([Q][dim][Q*dim f32]); the daemon runs
 * one batched GPU dispatch (cuvs_*_search_batch) for unsharded indexes, or a
 * per-query shard fanout+merge for sharded indexes, and returns Q*K results
 * (K = min(k, n_vecs)) in a daemon-allocated reply shm
 * ([Q][K][tids Q*K][dists Q*K]) whose key travels back in reply.error[]. The
 * single-query handle_search path is unchanged. Held under g_index_mutex for
 * the whole call (no lock-free window): correctness over latency for batches.
 * ---------------------------------------------------------------- */
static void
handle_search_batch(int client_fd, const CuvsCmdFrame *cmd)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pthread_mutex_lock(&g_index_mutex);

    /* --- Resolve the index (find or reload), mirroring handle_search. --- */
    IndexEntry *e = find_index(cmd->db_oid, cmd->index_oid);
    if (e)
    {
        cache_counter_bump(g_cache_hits, e);
    }
    else
    {
        int load_rc = load_index(cmd->db_oid, cmd->index_oid, CUVS_RQ_LOAD);
        if (load_rc == 0)
            e = find_index(cmd->db_oid, cmd->index_oid);
        if (!e)
        {
            int st = (load_rc == -2) ? CUVS_STATUS_OOM_FALLBACK : CUVS_STATUS_NOT_FOUND;
            pthread_mutex_unlock(&g_index_mutex);
            CuvsReplyHeader hdr = {0};
            hdr.status = (uint32_t) st;
            if (load_rc == -2 && t_reload_rej.reason != CUVS_ADMISSION_NONE &&
                cuvs_admission_encode(&t_reload_rej, hdr.err_out, sizeof(hdr.err_out)) < 0)
                hdr.err_out[0] = '\0';
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }
        cache_counter_bump(g_cache_reloads, e);
        cache_counter_bump(g_cache_misses, e);
    }
    e->last_search = time(NULL);

    /* --- Stale / metric / dim gates (same statuses as handle_search). --- */
    if (e->stale)
    {
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_STALE;
        strncpy(hdr.error, "index stale (writes since build)", sizeof(hdr.error) - 1);
        record_search_stat(e, CUVS_STATUS_STALE, 0, hdr.error);
        pthread_mutex_unlock(&g_index_mutex);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }
    if (!entry_current(e, cmd))
    {
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_NOT_CURRENT;
        strncpy(hdr.error, ENTRY_NOT_CURRENT_TEXT, sizeof(hdr.error) - 1);
        record_search_stat(e, CUVS_STATUS_NOT_CURRENT, 0, hdr.error);
        pthread_mutex_unlock(&g_index_mutex);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }
    if (cmd->metric != e->metric)
    {
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_METRIC_MISMATCH;
        snprintf(hdr.error, sizeof(hdr.error),
                 "index built with metric %u but queried with metric %u; REINDEX required",
                 e->metric, cmd->metric);
        record_search_stat(e, CUVS_STATUS_METRIC_MISMATCH, 0, hdr.error);
        pthread_mutex_unlock(&g_index_mutex);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }
    if (cmd->dim != e->dim)
    {
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_DIM_MISMATCH;
        snprintf(hdr.error, sizeof(hdr.error),
                 "query dim %u does not match index dim %u", cmd->dim, e->dim);
        record_search_stat(e, CUVS_STATUS_DIM_MISMATCH, 0, hdr.error);
        pthread_mutex_unlock(&g_index_mutex);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    uint32_t Q      = (uint32_t) cmd->n_vecs;   /* SEARCH_BATCH: Q in n_vecs */
    int      dim    = (int) cmd->dim;
    int      k      = (int) cmd->k;
    /* ADR-073 FATAL fix: a flat index (handle==NULL) MUST use brute-force here.
     * Without the e->is_flat term a flat batch search falls to the else branch
     * below — cuvs_cagra_search_batch(e->handle, ...) — and dereferences NULL,
     * crashing the daemon for every backend. */
    int      K      = (int) ((int64_t) k < e->n_vecs ? (int64_t) k : e->n_vecs);
    /* more than a CAGRA search returns (per shard: k + the overfetch): the exact brute-force path answers */
    int      use_bf = (cmd->search_mode == 1 || e->is_flat ||
                       (e->shard_count >= 2 ? K + (int) cmd->shard_overfetch : K) > CUVS_CAGRA_MAX_K);

    if (Q == 0 || K <= 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_ERROR, "empty batch or empty index");
        return;
    }

    /* --- Map the request shm: [Q][dim][Q*dim f32]. --- */
    size_t qhdr_bytes = 2 * sizeof(uint32_t);
    size_t qtotal     = qhdr_bytes + (size_t) Q * (size_t) dim * sizeof(float);
    int    qfd        = shm_open(cmd->shm_key, O_RDONLY, 0666);
    if (qfd < 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "shm_open failed for batch queries");
        return;
    }
    if (!shm_check_peer_owner(qfd, g_peer_uid))   /* #87 finding 1 */
    {
        close(qfd);
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "shm owner mismatch for batch queries");
        return;
    }
    void *qmem = shm_copy_read(qfd, qtotal);
    close(qfd);
    if (qmem == MAP_FAILED)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "mmap failed for batch queries");
        return;
    }
    const float *queries = (const float *) ((const char *) qmem + qhdr_bytes);

    /* --- brute_force: ensure the resident BF cache(s); fail closed if absent. --- */
    if (use_bf)
    {
        int ready;
        if (e->shard_count >= 2)
            ready = refresh_shard_bf_caches(e, cmd->bf_precision);
        else
        {
            refresh_main_bf_cache(e, cmd->bf_precision);
            ready = (e->main_bf_idx != NULL);
        }
        if (!ready)
        {
            munmap(qmem, qtotal);
            CuvsReplyHeader hdr = {0};
            hdr.status = CUVS_STATUS_NO_VECTORS;
            strncpy(hdr.error,
                    "brute_force requested but the .vectors sidecar is missing or "
                    "stale; REINDEX to enable it",
                    sizeof(hdr.error) - 1);
            record_search_stat(e, CUVS_STATUS_NO_VECTORS, 0, hdr.error);
            pthread_mutex_unlock(&g_index_mutex);
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }
    }

    /* --- Run the batched search into out[Q*K] (global TIDs). --- */
    CuvsResult *out = malloc((size_t) Q * (size_t) K * sizeof(CuvsResult));
    if (!out)
    {
        munmap(qmem, qtotal);
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "malloc failed");
        return;
    }
    int ok = 1;

    if (e->shard_count < 2)
    {
        /* Unsharded: one GPU dispatch for the whole batch. */
        CuvsSearchResult *raw = malloc((size_t) Q * (size_t) K * sizeof(CuvsSearchResult));
        if (!raw)
        {
            ok = 0;
        }
        else
        {
            int ret = use_bf
                ? cuvs_bf_search_batch(e->main_bf_idx, queries, (int) Q, dim, K, raw, delta_gpu_of(e))
                : cuvs_cagra_search_batch(e->handle, queries, (int) Q, dim, K, raw,
                                           e->gpu_device_id, cmd->itopk_size, cmd->search_width);
            if (ret != 0)
                ok = 0;
            else
                for (size_t i = 0; i < (size_t) Q * (size_t) K; i++)
                {
                    int64_t id = raw[i].item_id;
                    out[i].tid      = (id < 0 || id >= e->n_vecs) ? 0 : e->tids[id];
                    out[i].distance = raw[i].distance;
                }
            free(raw);
        }
    }
    else
    {
        /* Sharded: per-query fanout + global merge, sequential under the lock. */
        int sc        = e->shard_count;
        int overfetch = (int) cmd->shard_overfetch;
        int eff_k     = k + overfetch;
        if (eff_k < k) eff_k = k;
        CuvsSearchResult *sraw = malloc((size_t) eff_k * sizeof(CuvsSearchResult));
        CuvsResult       *cand = malloc((size_t) sc * (size_t) eff_k * sizeof(CuvsResult));
        if (!sraw || !cand)
        {
            ok = 0;
        }
        else
        {
            for (uint32_t q = 0; q < Q && ok; q++)
            {
                const float *query = queries + (size_t) q * dim;
                int n_total = 0;
                for (int s = 0; s < sc; s++)
                {
                    ShardEntry *sh = &e->shards[s];
                    int sk = (int) (sh->n_vecs < (int64_t) eff_k ? sh->n_vecs : eff_k);
                    if (sk <= 0) continue;
                    int ret = use_bf
                        ? cuvs_bf_search(sh->bf_idx, query, dim, sk, sraw, sh->gpu_device_id)
                        : cuvs_cagra_search(sh->handle, query, dim, sk, sraw,
                                             sh->gpu_device_id, cmd->itopk_size, cmd->search_width);
                    if (ret != 0) { ok = 0; break; }
                    for (int j = 0; j < sk; j++)
                    {
                        int64_t id = sraw[j].item_id;
                        if (id < 0 || id >= sh->n_vecs) continue;
                        int64_t gid = sh->tid_offset + id;
                        if (gid < 0 || gid >= e->n_vecs) continue;
                        cand[n_total].tid      = e->tids[gid];
                        cand[n_total].distance = sraw[j].distance;
                        n_total++;
                    }
                }
                if (!ok) break;
                delta_sort_candidates(cand, n_total, e->metric);
                int nv = (n_total < K) ? n_total : K;
                for (int j = 0; j < K; j++)
                {
                    if (j < nv)
                        out[(size_t) q * K + j] = cand[j];
                    else
                    {
                        out[(size_t) q * K + j].tid      = 0;
                        out[(size_t) q * K + j].distance = 3.402823466e+38f;
                    }
                }
            }
        }
        free(sraw);
        free(cand);
    }

    munmap(qmem, qtotal);

    if (!ok)
    {
        free(out);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_OOM_FALLBACK;
        strncpy(hdr.error, "batch search failed on the GPU; retry on CPU",
                sizeof(hdr.error) - 1);
        record_search_stat(e, CUVS_STATUS_OOM_FALLBACK, 0, hdr.error);
        pthread_mutex_unlock(&g_index_mutex);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint32_t latency_us = (uint32_t) (
        (t1.tv_sec - t0.tv_sec) * 1000000 +
        (t1.tv_nsec - t0.tv_nsec) / 1000);
    record_search_stat(e, CUVS_STATUS_OK, latency_us, NULL);
    e->last_requested_k = cmd->k;
    e->last_returned_k  = (uint32_t) K;
    e->last_search_mode = use_bf ? 3 : 0;

    /* --- Allocate the reply shm: [Q][K][tids Q*K][dists Q*K]. --- */
    /* out[] holds the answer: nothing below reads the registry, so the reply segment is made, reserved and filled without
     * g_index_mutex (a large Q x K reply no longer holds every other search back while its pages are allocated). */
    pthread_mutex_unlock(&g_index_mutex);
    static int bsr_seq = 0;
    char rkey[64];
    {
        unsigned char rnd[8];
        char hex[17];
        if (shm_key_random(rnd, sizeof(rnd)) != 0)   /* #87 finding 2: fail closed */
        {
            free(out);
                send_error_code(client_fd, CUVS_STATUS_ERROR, "csprng failed");
            return;
        }
        for (size_t i = 0; i < sizeof(rnd); i++)
            snprintf(hex + i * 2, 3, "%02x", rnd[i]);
        snprintf(rkey, sizeof(rkey), "/pg_cuvs_bsr_%d_%d_%s",
                 (int) getpid(), __atomic_fetch_add(&bsr_seq, 1, __ATOMIC_RELAXED), hex);
    }
    size_t rhdr   = 2 * sizeof(uint32_t);
    size_t rtids  = (size_t) Q * (size_t) K * sizeof(uint64_t);
    size_t rdists = (size_t) Q * (size_t) K * sizeof(float);
    size_t rtotal = rhdr + rtids + rdists;

    /*
     * #165: handed over as an SCM_RIGHTS fd with the name unlinked before the
     * reply, so nothing survives this call. The backend cannot unlink a
     * daemon-owned name (sticky /dev/shm, different uid) — and this is the
     * per-query path, so the old scheme leaked on every batch search.
     * Second RDONLY descriptor keeps the consumer read-only, as before.
     */
    int rfd = shm_open(rkey, O_CREAT | O_EXCL | O_RDWR, 0644);
    if (rfd < 0)
    {
        free(out);
        send_error(client_fd, "shm_open failed for batch reply");
        return;
    }
    int rpass_fd = shm_open(rkey, O_RDONLY, 0);
    if (rpass_fd < 0)
    {
        close(rfd); shm_unlink(rkey); free(out);
        send_error(client_fd, "shm_open(RDONLY) failed for batch reply");
        return;
    }
    shm_unlink(rkey);          /* name gone before the space is reserved: a daemon that dies now leaves no named segment */
    char rmsg[200];
    if (cuvs_shm_reserve(rfd, 0, rtotal, rmsg, sizeof(rmsg)) != 0)   /* every page now: a write cannot fault later */
    {
        close(rfd); close(rpass_fd); free(out);
        LOG_ERROR("[handle_search_batch] reply: %s\n", rmsg);
        send_error(client_fd, rmsg);
        return;
    }
    void *rmem = mmap(NULL, rtotal, PROT_WRITE, MAP_SHARED, rfd, 0);
    close(rfd);
    if (rmem == MAP_FAILED)
    {
        close(rpass_fd); free(out);
        send_error(client_fd, "mmap failed for batch reply");
        return;
    }
    ((uint32_t *) rmem)[0] = Q;
    ((uint32_t *) rmem)[1] = (uint32_t) K;
    {
        uint64_t *tp = (uint64_t *) ((char *) rmem + rhdr);
        float    *dp = (float *)    ((char *) rmem + rhdr + rtids);
        for (size_t i = 0; i < (size_t) Q * (size_t) K; i++)
        {
            tp[i] = out[i].tid;
            dp[i] = out[i].distance;
        }
    }
    munmap(rmem, rtotal);
    free(out);


    CuvsReplyHeader hdr = {0};
    hdr.status       = CUVS_STATUS_OK;
    hdr.n_results    = Q;
    hdr.latency_us   = latency_us;
    hdr.delta_merged = (uint32_t) K;   /* per-query result stride */
    /* error[] carries the former name for log correlation only (#165). */
    strncpy(hdr.error, rkey, sizeof(hdr.error) - 1);
    if (cuvs_fd_send(client_fd, rpass_fd, &hdr, sizeof(hdr)) != 0)
        LOG_ERROR("[batch_search] reply fd handoff failed\n");
    close(rpass_fd);
}

/* ----------------------------------------------------------------
 * Atomic tids file write helper.
 * Writes to <tids_tmp> path, fsyncs, returns 0 on success, -1 on failure.
 * On failure the tmp file is unlinked.
 * ---------------------------------------------------------------- */
static int
write_tids_atomic(const char *tids_tmp,
                  int64_t n_vecs, uint32_t dim, uint32_t metric,
                  const uint64_t *tids)
{
    FILE *f = fopen(tids_tmp, "wb");
    if (!f) {
        LOG_ERROR("write_tids_atomic: fopen %s FAILED errno=%d (%s)\n",
                tids_tmp, errno, strerror(errno));
        return -1;
    }
    fchmod_sidecar(f, tids_tmp);
    int ok = (cuvs_tids_write(f, n_vecs, dim, metric, tids) == 0);
    if (ok && fflush(f) != 0) {
        LOG_ERROR("write_tids_atomic: fflush %s FAILED errno=%d\n",
                tids_tmp, errno);
        ok = 0;
    }
    if (ok && fsync(fileno(f)) != 0) {
        LOG_ERROR("write_tids_atomic: fsync %s FAILED errno=%d\n",
                tids_tmp, errno);
        ok = 0;
    }
    if (fclose(f) != 0) {
        LOG_ERROR("write_tids_atomic: fclose %s FAILED errno=%d\n",
                tids_tmp, errno);
        ok = 0;
    }
    if (!ok) {
        unlink(tids_tmp);
        return -1;
    }
    return 0;
}

/* fsync a file by path (re-opens it RDONLY). Best-effort; returns 0/-1. */
static int
fsync_path(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

static bool
read_hnsw_source(const char *graph_path, const char *tids_path,
                 CuvsHnswSourceBinding *binding)
{
    char path[576];
    FILE *file;
    int graph_fd;
    int tids_fd;
    bool found;

    snprintf(path, sizeof(path), "%s%s", graph_path, CUVS_HNSW_SOURCE_SUFFIX);
    file = fopen(path, "rb");
    if (file == NULL)
        return false;
    graph_fd = open(graph_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    tids_fd = open(tids_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    found = (graph_fd >= 0 && tids_fd >= 0 &&
             cuvs_hnsw_source_binding_read(file, graph_fd, tids_fd, binding, NULL));
    if (graph_fd >= 0) close(graph_fd);
    if (tids_fd >= 0) close(tids_fd);
    fclose(file);
    return found;
}

/* Publish the binding after both artifact identities are stable. A clean
 * save may replace .tids while leaving the same .hnsw file in place. */
static int
bind_hnsw_source(const char *dir, const char *graph_path, const char *tids_path,
                 const CuvsHnswFileIdentity *previous_graph)
{
    CuvsHnswSourceBinding binding = { .magic = CUVS_HNSW_SOURCE_MAGIC,
                                      .version = CUVS_HNSW_SOURCE_VERSION };
    char path[576];
    char tmp[608];
    int graph_fd = open(graph_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    int tids_fd = open(tids_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    int fd;
    bool ok = graph_fd >= 0 && tids_fd >= 0 &&
              fsync(graph_fd) == 0 &&
              cuvs_hnsw_file_identity(graph_fd, &binding.graph) == 0 &&
              cuvs_hnsw_file_identity(tids_fd, &binding.tids) == 0 &&
              (previous_graph == NULL ||
               memcmp(previous_graph, &binding.graph, sizeof(binding.graph)) == 0);
    if (graph_fd >= 0) close(graph_fd);
    if (tids_fd >= 0) close(tids_fd);
    if (!ok)
        return -1;

    snprintf(path, sizeof(path), "%s%s", graph_path, CUVS_HNSW_SOURCE_SUFFIX);
    snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
    fd = mkstemp(tmp);
    if (fd < 0)
        return -1;
    ok = fchmod(fd, 0644) == 0 &&
         write(fd, &binding, sizeof(binding)) == sizeof(binding) &&
         fsync(fd) == 0;
    if (close(fd) != 0)
        ok = false;
    if (!ok || rename(tmp, path) != 0)
    {
        unlink(tmp);
        return -1;
    }
    return fsync_path(dir);
}

/*
 * #167: force persistent index_dir sidecars (.tids/.vectors/.shards/.cagra/
 * .hnsw) to 0644 regardless of the daemon's umask.
 *
 * fopen(path, "wb") and the cuVS serialize calls both leave the mode at
 * 0666 & ~umask. Under the default umask (022) that is already 0644, so this
 * is a no-op there. Under a hardened daemon (systemd UMask=077, a restrictive
 * launcher, some container defaults) it is 0600 owned by the daemon uid, and
 * the PG backend — a different uid, reading these files by path
 * (hnsw_export.c, pg_cuvs.c) — gets EACCES. #166 closed the equivalent gap
 * for the transient SCM_RIGHTS handoff; these are the persistent files that
 * fd-passing cannot help with, because they must still exist as files after
 * a restart.
 *
 * 0644 matches the existing shm_open(..., 0644) precedent (cuvs_ipc.c) for
 * the transient path, and the current index_dir deployment shape (bootstrap.sh
 * chmod 777s the directory itself — see #167's follow-up on directory
 * permissions, which is what actually gates read/replace access here).
 *
 * Best-effort: a chmod failure is logged, not fatal. The write already
 * succeeded and fsynced; refusing to persist over a chmod problem would
 * trade a mode bug for a durability regression.
 */
static void
fchmod_sidecar(FILE *f, const char *path)
{
    if (fchmod(fileno(f), 0644) != 0)
        LOG_WARN("fchmod_sidecar: fchmod(%s, 0644) failed errno=%d\n", path, errno);
}

static void
chmod_sidecar(const char *path)
{
    if (chmod(path, 0644) != 0)
        LOG_WARN("chmod_sidecar: chmod(%s, 0644) failed errno=%d\n", path, errno);
}

/* Phase 3F: streaming CRC-32 of a whole file (chunked; never loads the entire
 * artifact into RAM). Returns 0 and sets *out on success, -1 on open/read error. */
static int
crc32_file(const char *path, uint32_t *out)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    uint32_t crc = cuvs_crc32_stream_begin();
    unsigned char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        crc = cuvs_crc32_stream_update(crc, buf, n);
    int err = ferror(f);
    fclose(f);
    if (err)
        return -1;
    *out = cuvs_crc32_stream_end(crc);
    return 0;
}

/* Phase 3F: free all GPU shard handles of a sharded entry and the shards array.
 * Caller holds g_index_mutex. Leaves shard_count=0/shards=NULL so the slot can
 * be reused as an unsharded entry. Does NOT free e->tids (caller owns that). */
static void
free_index_shards(IndexEntry *e)
{
    if (!e->shards)
    {
        e->shard_count = 0;
        return;
    }
    for (int s = 0; s < e->shard_count; s++)
    {
        if (e->shards[s].valid && e->shards[s].handle)
            cuvs_cagra_free(e->shards[s].handle, e->shards[s].gpu_device_id);
        /* Phase 3L: release this shard's resident brute-force index, if any. */
        if (e->shards[s].bf_idx)
            cuvs_bf_free(e->shards[s].bf_idx, e->shards[s].gpu_device_id);
    }
    free(e->shards);
    e->shards = NULL;
    e->shard_count = 0;
}

/* the one release of everything an entry owns: the CAGRA graph or the shards (with their BF caches), the delta cache, the main
 * BF cache, the IVF-PQ handle, the CPU HNSW structure, the TID array and the reverse TID map. Every pointer is left NULL. The order
 * matters: the delta and main BF caches live on delta_gpu_of(e), which reads shards[0], so they go before the shards. The entry's
 * slot and its files are not touched (registry_remove, handle_drop). Caller holds g_index_mutex. */
static void
entry_release(IndexEntry *e)
{
    xlog_retire(e);
    free_delta_cache(e);
    free_main_bf_cache(e);
    if (e->shard_count >= 2 || e->shards)
        free_index_shards(e);
    else if (e->handle)
        cuvs_cagra_free(e->handle, e->gpu_device_id);
    e->handle = NULL;
    if (e->ivfpq_handle) { cuvs_ivfpq_free(e->ivfpq_handle, e->gpu_device_id); e->ivfpq_handle = NULL; }
    if (e->hnsw_idx)     { cuvs_hnsw_free(e->hnsw_idx); e->hnsw_idx = NULL; }
    free(e->tids);         e->tids         = NULL;
    free(e->rev_tids);     e->rev_tids     = NULL;
    free(e->rev_item_ids); e->rev_item_ids = NULL;
    e->file_current = 0;   /* CK-37: an entry without its graph no longer equals its files */
}

/* a rebuild that replaces an entry in place takes the old build's resources off it as one unit, installs the new ones, and then
 * releases the old unit with entry_release. `old` is a copy of the entry made before anything changed, so the old resources are
 * freed on the devices they were allocated on even when the rebuild moved the entry to another GPU, and nothing the old build
 * cached (main BF, reverse map, CPU HNSW, IVF-PQ handle, shards) stays on the new one. Release happens where the old code freed:
 * under g_index_mutex, at the swap, never earlier. */
static void
entry_detach(IndexEntry *e, IndexEntry *old)
{
    *old = *e;
    e->xlog = NULL;
    e->handle = NULL;          e->tids = NULL;
    e->shards = NULL;          e->shard_count = 0;
    e->delta_idx = NULL;       e->delta_rows = NULL;    e->n_delta = 0;
    e->delta_n_indexed = 0;    e->delta_generation = 0; e->delta_vram_bytes = 0;
    e->delta_file = (DeltaFileStamp) {0};   e->delta_tids_file = (DeltaFileStamp) {0};
    e->delta_revision++;       /* as free_delta_cache: searches outside the lock see the change */
    e->main_bf_idx = NULL;     e->main_bf_n = 0;        e->main_bf_vram_bytes = 0;
    e->main_bf_mtime = 0;      e->main_bf_generation = 0;
    e->rev_tids = NULL;        e->rev_item_ids = NULL;
    e->hnsw_idx = NULL;        e->ivfpq_handle = NULL;
    e->file_current = 0;       /* CK-37: the caller sets it again for the new build */
}

/* the one removal of an entry from the registry, after entry_release. The entries behind it move down one slot and the slot
 * that falls off the end is zeroed, so it no longer holds a byte copy of a live entry's pointers (registry_new_slot still clears
 * the per-index fields of a new slot). Paths that work outside the lock already found their entry again by key after re-locking,
 * never by an old pointer; that is unchanged. Caller holds g_index_mutex. */
static void
registry_remove(IndexEntry *e)
{
    int slot = (int)(e - g_indexes);
    for (int i = slot; i < g_n_indexes - 1; i++)
        g_indexes[i] = g_indexes[i + 1];
    g_n_indexes--;
    memset(&g_indexes[g_n_indexes], 0, sizeof(g_indexes[0]));
}

/* ----------------------------------------------------------------
 * Phase 3C: detached upload thread — spawned after OK reply so that
 * CREATE INDEX returns immediately. Upload failure is non-fatal; the
 * local artifact is already durable at this point.
 * ---------------------------------------------------------------- */
typedef struct {
    char     snapshot_uri[512];
    char     cluster_id[128];
    char     gcs_key_file[512];
    char     cagra_path[512];
    char     tids_path[512];
    int      artifact_dir_fd;   /* keeps descriptor paths valid for the detached upload */
    uint32_t db_oid;
    uint32_t table_oid;
    uint32_t index_oid;
    uint32_t relfilenode;
    uint32_t metric;
    uint32_t dim;
    int64_t  vector_count;
    uint32_t base_generation;   /* this build's .tids body_crc32 (3C manifest) */
} UploadThreadArgs;

static void *
objstore_upload_thread(void *arg)
{
    UploadThreadArgs *a = (UploadThreadArgs *)arg;
    int rc = cuvs_objstore_upload(
        a->snapshot_uri,
        a->cluster_id,
        a->gcs_key_file,
        a->cagra_path,
        a->tids_path,
        a->db_oid,
        a->table_oid,
        a->index_oid,
        a->relfilenode,
        a->metric,
        a->dim,
        a->vector_count,
        a->base_generation   /* this build's .tids body_crc32 */
    );
    if (rc == 0)
        LOG_INFO("objstore: uploaded index %u/%u to %s\n",
                 a->db_oid, a->index_oid, a->snapshot_uri);
    else
        LOG_WARN("objstore: upload FAILED for index %u/%u (non-fatal, local artifact intact)\n",
                 a->db_oid, a->index_oid);
    if (a->artifact_dir_fd >= 0)
        close(a->artifact_dir_fd);
    free(a);
    return NULL;
}

/* Phase 3G.2: sharded variant — uploads the whole artifact set (.tids + .shards
 * + N .sNNN.cagra) located under index_dir. Detached + non-fatal, like the
 * unsharded path above. */
typedef struct {
    char     snapshot_uri[512];
    char     cluster_id[128];
    char     gcs_key_file[512];
    char     index_dir[512];
    uint32_t db_oid;
    uint32_t table_oid;
    uint32_t index_oid;
    uint32_t relfilenode;
    uint32_t metric;
    uint32_t dim;
    int64_t  vector_count;
    uint32_t shard_count;
    uint32_t base_generation;   /* this build's .tids body_crc32 (3C manifest) */
} ShardedUploadArgs;

static void *
objstore_upload_sharded_thread(void *arg)
{
    ShardedUploadArgs *a = (ShardedUploadArgs *)arg;
    int rc = cuvs_objstore_upload_sharded(
        a->snapshot_uri, a->cluster_id, a->gcs_key_file, a->index_dir,
        a->db_oid, a->table_oid, a->index_oid, a->relfilenode,
        a->metric, a->dim, a->vector_count,
        a->base_generation,   /* this build's .tids body_crc32 */
        a->shard_count);
    if (rc == 0)
        LOG_INFO("objstore: uploaded sharded index %u/%u (%u shards) to %s\n",
                 a->db_oid, a->index_oid, a->shard_count, a->snapshot_uri);
    else
        LOG_WARN("objstore: sharded upload FAILED for %u/%u (non-fatal, local artifacts intact)\n",
                 a->db_oid, a->index_oid);
    free(a);
    return NULL;
}

static bool build_publish_allowed(int fd);

/* Put any prior vector sidecar out of reach of readers before publishing
 * a new shard generation. Keep it available until the first base rename. */
static bool
retire_sharded_vectors(const char *dir, const char *path, char *saved, size_t saved_len)
{
    int len = snprintf(saved, saved_len, "%s/.sharded-vectors-XXXXXX", dir);
    int fd;

    if (len < 0 || (size_t)len >= saved_len || (fd = mkstemp(saved)) < 0)
    {
        saved[0] = '\0';
        return false;
    }
    close(fd);
    if (rename(path, saved) != 0)
    {
        int err = errno;

        unlink(saved);
        saved[0] = '\0';
        if (err != ENOENT)
            return false;
    }
#ifdef CUVS_TEST_HOOKS
    if (cuvs_fault("CUVS_FAULT_SHARD_RETIRE_SYNC"))
        return false;
#endif
    return fsync_path(dir) == 0;
}

static void
restore_sharded_vectors(const char *dir, const char *path, const char *saved)
{
    if (saved[0] == '\0')
        return;
    if (rename(saved, path) != 0)
        LOG_ERROR("[build_sharded] could not restore prior vectors; retained %s\n", saved);
    else if (fsync_path(dir) != 0)
        LOG_ERROR("[build_sharded] could not sync restored vectors %s\n", path);
}

/* ----------------------------------------------------------------
 * Phase 3F: sharded BUILD path (cuvs.shard_count >= 2).
 *
 * Splits the corpus into `shard_count` contiguous build-order ranges, builds a
 * standalone CAGRA artifact per shard placed round-robin across usable GPUs,
 * and commits all-or-nothing: every shard `.cagra.tmp` + global `.tids.tmp` +
 * `.shards.tmp` are fsynced, then renamed (shard cagras, then .tids, then the
 * `.shards` manifest LAST as the commit marker). Self-contained: owns `mem`
 * (munmap) and the client reply. Fail-closed: any failure rolls back all
 * artifacts and resources and returns an error (CREATE INDEX/REINDEX aborts).
 *
 * Builds into LOCAL arrays and registers the entry only on full success — this
 * avoids holding an IndexEntry* across ensure_vram, whose eviction can shift
 * g_indexes[] and invalidate the pointer.
 * ---------------------------------------------------------------- */
static void
build_sharded(int client_fd, const CuvsCmdFrame *cmd, const char *index_dir,
              const float *vecs, const uint64_t *tids_in,
              size_t total, void *mem, int shard_count)
{
    int64_t  n_vecs    = cmd->n_vecs;
    uint32_t dim       = cmd->dim;
    uint32_t metric    = cmd->metric;
    size_t   tid_bytes = (size_t)n_vecs * sizeof(uint64_t);

    /* Clamp shard count so every shard holds >= 2 vectors (CAGRA aborts on 1). */
    int sc = shard_count;
    if (sc > CUVS_SHARDS_MAX)
        sc = CUVS_SHARDS_MAX;
    if ((int64_t)sc > n_vecs / 2)
        sc = (int)(n_vecs / 2);
    if (sc < 2)
    {
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED,
                        "shard_count too high for corpus (need >= 2 vectors per shard)");
        return;
    }
    if (sc != shard_count)
        LOG_WARN("[build_sharded] clamped shard_count %d -> %d for %lld vecs\n",
                 shard_count, sc, (long long)n_vecs);

    const char *save_dir = (index_dir[0] != '\0') ? index_dir : g_index_dir;
    mkdir(save_dir, 0700);

    /* Host copy of the global TID array (shared by all shards), taken before
     * we drop the shm mapping. */
    uint64_t        *new_tids    = malloc(tid_bytes);
    ShardEntry      *shards      = calloc((size_t)sc, sizeof(ShardEntry));
    CuvsShardRecord *recs        = calloc((size_t)sc, sizeof(CuvsShardRecord));
    char           (*shard_tmp)[576]   = malloc((size_t)sc * sizeof(*shard_tmp));
    char           (*shard_final)[512] = malloc((size_t)sc * sizeof(*shard_final));
    if (!new_tids || !shards || !recs || !shard_tmp || !shard_final)
    {
        free(new_tids); free(shards); free(recs); free(shard_tmp); free(shard_final);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "sharded build alloc failed");
        return;
    }
    memcpy(new_tids, tids_in, tid_bytes);

    pthread_mutex_lock(&g_index_mutex);
    /* Drain before the first shard allocates. Both the round-robin devices
     * and the alternative selected by pick_gpu_for_index are covered. */
    if (!page_wait_before_build_locked(client_fd, cmd, "BUILD_SHARD"))
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(new_tids); free(shards); free(recs); free(shard_tmp); free(shard_final);
        munmap(mem, total);
        return;
    }
    /* --- Build + place each shard over a contiguous range. --- */
    int64_t base   = n_vecs / sc;
    int64_t rem    = n_vecs % sc;
    int64_t off    = 0;
    int     n_gpus = n_usable_gpus();
    int     ok     = 1;
    int     i      = 0;
    int     n_reserved = 0;   /* ADR-070 Bug #2: shards with an active VRAM reservation */
    CuvsAdmissionFields shard_rej;   /* I3: per-shard admission rejection */
    int     shard_rejected = 0;
    for (i = 0; i < sc; i++)
    {
        int64_t shard_n = base + (i < rem ? 1 : 0);
        /* C3: shards have no reservation; only their admission value is N. */
        size_t  final   = estimate_vram_bytes(shard_n, (int)dim, (int)cmd->graph_degree);
        /* ADR-091: one kNN choice for this shard's admission, logs and build. */
        uint32_t knn_algo = cagra_resolve_auto_knn(cmd->build_algo, shard_n, (int)dim,
                                                   (int)cmd->intermediate_graph_degree, final);
        size_t  needed  = admission_needed_bytes(final, shard_n, (int)dim, knn_algo);
        int     dev     = usable_gpu(i % n_gpus);   /* round-robin spread */

        shard_cagra_path(shard_final[i], 512, save_dir,
                         cmd->db_oid, cmd->index_oid, (uint32_t)i);
        snprintf(shard_tmp[i], 576, "%s.tmp", shard_final[i]);

        if (physical_build_check(dev, "BUILD_SHARD", cmd, &shard_rej))
        {
            shard_rej.i = (uint32_t)i;
            shard_rej.present |= CUVS_ADM_F_I;
            shard_rejected = 1;
            ok = 0;
            break;
        }

        g_cur_requester_idx = cmd->index_oid;
        AdmitLine al = {.op = "BUILD", .path = "sharded",
                        .algo = admission_algo_name(knn_algo), .knn = knn_algo, .gpu = dev,
                        .db = cmd->db_oid, .idx = cmd->index_oid, .dim = dim,
                        .gd = cmd->graph_degree ? cmd->graph_degree : 64,
                        .igd = cmd->intermediate_graph_degree
                               ? cmd->intermediate_graph_degree : 128,
                        .n = shard_n, .final = final, .needed = needed,
                        .shape = cuvs_build_shape_class(shard_n, dim, metric,
                                                        cmd->graph_degree,
                                                        cmd->intermediate_graph_degree,
                                                        knn_algo)};
        al.pending_before = g_pending_rmm_build_vram[dev];
        al.evictions_before = g_cache_evictions[dev];
        if (ensure_vram(needed, dev, CUVS_RQ_BUILD_SHARD, NULL, &al) != 0)
        {
            int alt = pick_gpu_for_build(needed, CUVS_RQ_BUILD_SHARD);
            al.gpu = alt;
            if (alt < 0)
                admission_fill(&shard_rej, CUVS_ADMISSION_AR0, needed, -1);
            else
            {
                al.pending_before = g_pending_rmm_build_vram[alt];
                al.evictions_before = g_cache_evictions[alt];
            }
            if (alt < 0 || ensure_vram(needed, alt, CUVS_RQ_BUILD_SHARD, &shard_rej, &al) != 0)
            {
                note_build_admission(cmd->db_oid, cmd->index_oid, needed,
                                     alt >= 0 ? alt : dev, 0, 0);
                LOG_WARN("[build_sharded] shard %d (%lld vecs) won't fit on any GPU\n",
                         i, (long long)shard_n);
                log_admit(&al, shard_rej.reason);
                shard_rej.i = (uint32_t) i;
                shard_rej.present |= CUVS_ADM_F_I;
                shard_rejected = 1;
                ok = 0;
                break;
            }
            dev = alt;
            if (physical_build_check(dev, "BUILD_SHARD", cmd, &shard_rej))
            {
                shard_rej.i = (uint32_t)i;
                shard_rej.present |= CUVS_ADM_F_I;
                shard_rejected = 1;
                ok = 0;
                break;
            }
        }
        if (i == 0)   /* F-3: an admitted build drops its earlier rejects */
            note_build_admission(cmd->db_oid, cmd->index_oid, needed, dev, 1, 0);
        log_admit(&al, CUVS_ADMISSION_NONE);   /* one [admit] line per shard (v5) */

        /* I4 / CK-28: shards are not admitted through N_m/AR6/AR7, so they
         * never get the managed large_workspace, whatever the active policy. */
        log_build_begin(&al);
        al.build_started_us = admission_mono_us();
        CuvsCagraIndex h = cuvs_cagra_build(vecs + (size_t)off * dim, shard_n,
                                            (int)dim, metric,
                                            (int)cmd->graph_degree,
                                            (int)cmd->intermediate_graph_degree,
                                            knn_algo, dev,
                                            CUVS_LW_OVERFLOW_ERROR, NULL);
        al.build_finished_us = admission_mono_us();
        log_build_end(&al, NULL, h != NULL,
                      h ? "built" : cuvs_last_build_was_oom() ? "oom" : "failed");
        if (!h)
        {
            LOG_ERROR("[build_sharded] cuvs_cagra_build failed for shard %d\n", i);
            ok = 0;
            break;
        }

        shards[i].shard_id      = (uint32_t)i;
        shards[i].handle        = h;
        shards[i].tid_offset    = off;
        shards[i].n_vecs        = shard_n;
        shards[i].gpu_device_id = (uint32_t)dev;
        shards[i].vram_bytes    = final;
        shards[i].valid         = 1;

        int shard_serialized = (cuvs_cagra_serialize(h, shard_tmp[i], dev) == 0);
        if (shard_serialized)
            chmod_sidecar(shard_tmp[i]);
        if (!shard_serialized || fsync_path(shard_tmp[i]) != 0)
        {
            LOG_ERROR("[build_sharded] serialize/fsync failed for shard %d\n", i);
            ok = 0;
            break;
        }

        uint32_t acrc = 0;
        if (crc32_file(shard_tmp[i], &acrc) != 0)
        {
            ok = 0;
            break;
        }
        recs[i].shard_id       = (uint32_t)i;
        recs[i].gpu_device_id  = (uint32_t)dev;
        recs[i].tid_offset     = off;
        recs[i].n_vecs         = shard_n;
        recs[i].dim            = dim;
        recs[i].metric         = metric;
        recs[i].artifact_crc32 = acrc;
        recs[i].reserved       = 0;

        off += shard_n;
    }

    /* ADR-070 Bug #2: builds done (or aborted) — release every shard reservation.
     * The lock is held continuously from here through the registry insert below,
     * so the shards' VRAM is accounted by the registry entry (success) or freed
     * (error paths) at the next unlock; no reservation must outlive this point.
     * shards[r].gpu_device_id/vram_bytes were set before each build, so this also
     * covers a shard whose build failed. */
    for (int r = 0; r < n_reserved; r++)
        g_pending_build_vram[shards[r].gpu_device_id] -= shards[r].vram_bytes;
    n_reserved = 0;

    /* Phase 3L: persist one global `.vectors` sidecar (same build-order layout
     * as the global `.tids`) while `vecs` is still mapped. Per-shard BF indexes
     * are sliced from this at load time by tid_offset. Best-effort: a failure
     * leaves brute_force unavailable but never fails the sharded build. */
    char vecs_final[512], vecs_tmp[576], vecs_saved[576] = {0};
    int  vectors_committed = 0;
    vectors_file_path(vecs_final, sizeof(vecs_final), save_dir, cmd->db_oid, cmd->index_oid);
    snprintf(vecs_tmp, sizeof(vecs_tmp), "%s.tmp", vecs_final);
    uint32_t base_gen = cuvs_crc32(new_tids, tid_bytes);   /* .tids body_crc32 — also the 3C manifest base_generation */
    if (ok)
    {
        FILE *vf = fopen(vecs_tmp, "wb");
        int vok = (vf != NULL);
        if (vok) fchmod_sidecar(vf, vecs_tmp);
        if (vok && cuvs_vectors_write(vf, n_vecs, dim, metric, base_gen, vecs) != 0) vok = 0;
        if (vok && fflush(vf) != 0) vok = 0;
        if (vok && fsync(fileno(vf)) != 0) vok = 0;
        if (vf && fclose(vf) != 0) vok = 0;
        if (vok) {
            vectors_committed = 1;
        } else {
            if (vf) unlink(vecs_tmp);
            LOG_WARN("[build_sharded] .vectors sidecar not written for %u/%u; "
                     "brute_force unavailable until REINDEX\n",
                     cmd->db_oid, cmd->index_oid);
        }
    }

    munmap(mem, total);   /* vecs no longer needed past the build loop */

    if (!ok)
    {
        for (int j = 0; j <= i && j < sc; j++)
        {
            if (shards[j].valid && shards[j].handle)
                cuvs_cagra_free(shards[j].handle, shards[j].gpu_device_id);
            unlink(shard_tmp[j]);
        }
        pthread_mutex_unlock(&g_index_mutex);
        free(new_tids); free(shards); free(recs); free(shard_tmp); free(shard_final);
        cuvs_set_inject_build_oom(0);   /* #82: see handle_build */
        if (shard_rejected)   /* C5: shard admission rejection, not a build failure */
            send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK,
                                  "sharded build: a shard does not fit", &shard_rej);
        else
            send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "sharded build failed");
        return;
    }

    /* --- Persist global .tids.tmp + .shards.tmp (fsynced). --- */
    char tids_final[512], tids_tmp[576], shards_finalp[512], shards_tmp[576];
    tids_file_path(tids_final, sizeof(tids_final), save_dir, cmd->db_oid, cmd->index_oid);
    shards_manifest_path(shards_finalp, sizeof(shards_finalp), save_dir,
                         cmd->db_oid, cmd->index_oid);
    snprintf(tids_tmp,   sizeof(tids_tmp),   "%s.tmp", tids_final);
    snprintf(shards_tmp, sizeof(shards_tmp), "%s.tmp", shards_finalp);

    uint32_t base_crc = cuvs_crc32(new_tids, tid_bytes);

    int persisted = 0;
    if (write_tids_atomic(tids_tmp, n_vecs, dim, metric, new_tids) == 0)
    {
        FILE *mf = fopen(shards_tmp, "wb");
        if (mf)
        {
            fchmod_sidecar(mf, shards_tmp);
            int wok = (cuvs_shards_write(mf, (uint32_t)sc, n_vecs, dim, metric,
                                         base_crc, recs) == 0);
            if (wok && fflush(mf) != 0) wok = 0;
            if (wok && fsync(fileno(mf)) != 0) wok = 0;
            if (fclose(mf) != 0) wok = 0;
            if (wok) persisted = 1;
            else unlink(shards_tmp);
        }
        if (!persisted)
            unlink(tids_tmp);
    }

    const char *persist_error = NULL;
    int persist_status = CUVS_STATUS_PERSIST_FAILED;

    if (!persisted)
        persist_error = "sharded persist failed";
    else if (!build_publish_allowed(client_fd))
    {
        persist_error = "BUILD publication was not approved";
        persist_status = CUVS_STATUS_ERROR;
    }
    /* Rebuilds can keep the same TID CRC with different vectors. Make the
     * old sidecar durably absent before any new base files can become visible. */
    else if (!retire_sharded_vectors(save_dir, vecs_final, vecs_saved, sizeof(vecs_saved)))
        persist_error = "could not durably retire the prior sharded vectors";

    if (persist_error)
    {
        restore_sharded_vectors(save_dir, vecs_final, vecs_saved);
        for (int j = 0; j < sc; j++)
        {
            cuvs_cagra_free(shards[j].handle, shards[j].gpu_device_id);
            unlink(shard_tmp[j]);
        }
        unlink(tids_tmp);
        unlink(shards_tmp);
        unlink(vecs_tmp);   /* Phase 3L: drop our un-committed sidecar tmp */
        pthread_mutex_unlock(&g_index_mutex);
        free(new_tids); free(shards); free(recs); free(shard_tmp); free(shard_final);
        send_error_code(client_fd, persist_status, persist_error);
        return;
    }

#ifdef CUVS_TEST_HOOKS
    page_overlay_test_gate("CUVS_TEST_SHARD_AFTER_VECTOR_RETIRE_FIFO");
#endif
    /* --- Commit: rename shard cagras, then .tids, then .shards LAST. --- */
    int commit_ok = 1, renamed = 0;
    for (int j = 0; j < sc; j++)
    {
        if (rename(shard_tmp[j], shard_final[j]) != 0) { commit_ok = 0; break; }
        renamed++;
    }
    if (commit_ok && rename(tids_tmp, tids_final) != 0) commit_ok = 0;
    if (commit_ok && rename(shards_tmp, shards_finalp) != 0) commit_ok = 0;

    if (!commit_ok)
    {
        for (int j = 0; j < renamed; j++) unlink(shard_final[j]);
        if (renamed == 0)
            restore_sharded_vectors(save_dir, vecs_final, vecs_saved);
        else
        {
            unlink(tids_final); unlink(shards_finalp);
            if (vecs_saved[0])
                unlink(vecs_saved);
        }
        unlink(tids_tmp);   unlink(shards_tmp);
        unlink(vecs_tmp);   /* Phase 3L: .vectors not yet renamed; drop tmp */
        for (int j = renamed; j < sc; j++) unlink(shard_tmp[j]);
        for (int j = 0; j < sc; j++)
            cuvs_cagra_free(shards[j].handle, shards[j].gpu_device_id);
        pthread_mutex_unlock(&g_index_mutex);
        free(new_tids); free(shards); free(recs); free(shard_tmp); free(shard_final);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED, "sharded commit rename failed");
        return;
    }

    int dir_fd = open(save_dir, O_RDONLY);
    if (dir_fd >= 0) { fsync(dir_fd); close(dir_fd); }
    if (vecs_saved[0])
        unlink(vecs_saved);

    /* Phase 3L: commit the global .vectors sidecar (non-fatal, like unsharded).
     * A crash before this rename leaves no sidecar to pair with the new base. */
    if (vectors_committed) {
        if (rename(vecs_tmp, vecs_final) != 0) {
            LOG_WARN("[build_sharded] rename %s -> %s failed errno=%d; brute_force unavailable\n",
                     vecs_tmp, vecs_final, errno);
            unlink(vecs_tmp); unlink(vecs_final);
            vectors_committed = 0;
        } else {
            int vdir_fd = open(save_dir, O_RDONLY);
            if (vdir_fd >= 0) { fsync(vdir_fd); close(vdir_fd); }
        }
    }

    /* Clear staleness marker and any legacy unsharded .cagra for this OID so a
     * reload sees only the sharded artifacts. Also remove orphan shard files
     * left by a prior build with a HIGHER shard count (e.g. REINDEX 4->2). */
    remove_other_kind_artifacts(save_dir, cmd->db_oid, cmd->index_oid, ART_REMOVED_BY_BUILD_SHARDED, (uint32_t)sc);

    /* --- Register the entry (no more eviction past this point). --- */
    IndexEntry *e = find_index(cmd->db_oid, cmd->index_oid);
    IndexEntry old_build = {0};
    int        had_old = 0;
    if (e)
    {
        entry_detach(e, &old_build);   /* the old build's resources, released after the swap below */
        had_old = 1;
    }
    else
    {
        g_cur_requester_idx = cmd->index_oid;
        if (g_n_indexes >= g_max_indexes)
            (void) make_slot(usable_gpu(0), CUVS_RQ_BUILD_SHARD);
        if (g_n_indexes >= g_max_indexes)
        {
            /* Registry full but artifacts are durable on disk: a later search
             * reloads from the .shards manifest. Free GPU resources now. */
            for (int j = 0; j < sc; j++)
                cuvs_cagra_free(shards[j].handle, shards[j].gpu_device_id);
            pthread_mutex_unlock(&g_index_mutex);
            free(new_tids); free(shards); free(recs); free(shard_tmp); free(shard_final);
            LOG_WARN("[build_sharded] registry full; %u/%u persisted, will reload on demand\n",
                     cmd->db_oid, cmd->index_oid);
            CuvsReplyHeader hdr_ok = {0};
            hdr_ok.status = CUVS_STATUS_OK;
            send_foreground_reply(client_fd, &hdr_ok);
            return;
        }
        e = registry_new_slot();
        memset(e, 0, sizeof(*e));
    }

    e->db_oid       = cmd->db_oid;
    e->index_oid    = cmd->index_oid;
    e->dim          = dim;
    e->metric       = metric;
    e->n_vecs       = n_vecs;
    e->handle       = NULL;
    e->tids         = new_tids;
    e->vram_bytes   = 0;
    e->last_search  = time(NULL);
    e->index_rfn = cmd->index_relfilenode;
    e->heap_rfn = cmd->heap_relfilenode;
    e->identity_legacy = 0;
    e->valid        = 1;
    e->stale        = 0;
    e->stale_since  = 0;
    e->delta_idx = NULL; e->delta_rows = NULL; e->n_delta = 0;
    e->delta_generation = 0; e->delta_file = (DeltaFileStamp) {0}; e->delta_vram_bytes = 0;
    e->delta_tids_file = (DeltaFileStamp) {0};
    e->delta_n_indexed = 0; e->delta_revision = 0;
    /* Phase 3L: main BF cache starts empty; sharded uses per-shard bf_idx. */
    e->main_bf_idx = NULL; e->main_bf_n = 0; e->main_bf_vram_bytes = 0;
    e->main_bf_mtime = 0; e->main_bf_generation = 0; e->bf_precision = 0;
    e->warmup_state  = WARMUP_HOT;
    e->gpu_device_id = 0xFFFFFFFFu;   /* sharded: no single device, not LRU-evictable */
    e->shard_count   = sc;
    e->shards        = shards;        /* transfer ownership of the local array */
    e->inflight      = 0;             /* Phase 3G.4 */
    reset_entry_stats(e);
    if (had_old)
        entry_release(&old_build);    /* graph or shards, caches, reverse map, CPU HNSW, IVF-PQ of the replaced build */

    LOG_INFO("pg_cuvs_server: built sharded index %u/%u (%lld vecs, %d shards)\n",
             cmd->db_oid, cmd->index_oid, (long long)n_vecs, sc);
    for (int j = 0; j < sc; j++)
        LOG_INFO("  shard %d -> GPU %u (%lld vecs, %zu MB)\n",
                 j, e->shards[j].gpu_device_id, (long long)e->shards[j].n_vecs,
                 e->shards[j].vram_bytes / (1024*1024));

    pthread_mutex_unlock(&g_index_mutex);

    /* new_tids ownership moved to e->tids; do not free it here. */
    free(recs); free(shard_tmp); free(shard_final);

    CuvsReplyHeader hdr_ok = {0};
    hdr_ok.status = CUVS_STATUS_OK;
    send_foreground_reply(client_fd, &hdr_ok);

    /* Phase 3G.2: snapshot the whole sharded artifact set to GCS (detached,
     * non-fatal). The local artifacts are already durable; upload failure only
     * costs a replica the warmup fast-path. */
    if (g_snapshot_uri[0] != '\0' && cmd->relfilenode != 0)
    {
        ShardedUploadArgs *sa = malloc(sizeof(*sa));
        if (sa)
        {
            strncpy(sa->snapshot_uri, g_snapshot_uri, sizeof(sa->snapshot_uri) - 1);
            strncpy(sa->cluster_id,   g_cluster_id,   sizeof(sa->cluster_id)   - 1);
            strncpy(sa->gcs_key_file, g_gcs_key_file, sizeof(sa->gcs_key_file) - 1);
            strncpy(sa->index_dir,    save_dir,        sizeof(sa->index_dir)    - 1);
            sa->snapshot_uri[sizeof(sa->snapshot_uri) - 1] = '\0';
            sa->cluster_id[sizeof(sa->cluster_id) - 1]     = '\0';
            sa->gcs_key_file[sizeof(sa->gcs_key_file) - 1] = '\0';
            sa->index_dir[sizeof(sa->index_dir) - 1]       = '\0';
            sa->db_oid       = cmd->db_oid;
            sa->table_oid    = cmd->table_oid;
            sa->index_oid    = cmd->index_oid;
            sa->relfilenode  = cmd->relfilenode;
            sa->metric       = cmd->metric;
            sa->dim          = cmd->dim;
            sa->vector_count = cmd->n_vecs;
            sa->shard_count  = (uint32_t) sc;
            sa->base_generation = base_gen;

            pthread_t up_tid;
            pthread_attr_t up_attr;
            pthread_attr_init(&up_attr);
            pthread_attr_setdetachstate(&up_attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&up_tid, &up_attr, objstore_upload_sharded_thread, sa) != 0)
            {
                LOG_WARN("objstore: failed to spawn sharded upload thread for %u/%u\n",
                         cmd->db_oid, cmd->index_oid);
                free(sa);
            }
            pthread_attr_destroy(&up_attr);
        }
    }
}

/* ----------------------------------------------------------------
 * Handle BUILD command
 *
 * Atomicity contract (B-1 + B-2 + B-3):
 *   Either CREATE INDEX succeeds with VRAM + disk both committed, or it
 *   fails with no state change (existing index, if any, untouched).
 *
 * Sequence:
 *   1. Build new VRAM index (do NOT drop existing yet).
 *   2. Write tids.tmp atomically (fwrite count + fsync + fclose checked).
 *   3. Serialize cagra.tmp and fsync.
 *   4. Atomic rename: tmp -> final.
 *   5. fsync directory.
 *   6. Swap registry: free existing, install new.
 *
 * Any failure before step 4 → unlink tmps, free new resources, error reply.
 * Failure between renames is logged; partial state may persist on disk but
 * registry is rolled back so memory state stays consistent.
 * ---------------------------------------------------------------- */
/* ADR-059: upper bound on parallel-build worker partials accepted from a single
 * BUILD frame (defensive against a malformed n_partials). A real build has at
 * most max_parallel_maintenance_workers + 1 participants. */
#define CUVS_BUILD_MAX_PARTIALS 256

static void handle_build_multi(int client_fd, const CuvsCmdFrame *cmd,
                               const char *index_dir);
static void finish_build_commit(int client_fd, const CuvsCmdFrame *cmd,
                                const char *save_dir, const ExtraSearchRoot *root,
                                CuvsCagraIndex new_handle,
                                uint64_t *new_tids, int target_gpu, size_t needed,
                                int vectors_committed, const char *vecs_tmp,
                                const char *vecs_final, uint32_t base_generation,
                                const char *pre_cagra_tmp, int pre_cagra_fd,
                                const CuvsCagraFileLayout *pre_layout);

/* Auto-shard refusal happens before the ordinary admission path. Keep its
 * permanent AR0 payload and log on both corpus transports (C5). */
static void
admission_auto_shard_rejection(const CuvsCmdFrame *cmd, const char *path,
                                CuvsAdmissionFields *rejection)
{
    size_t final = estimate_vram_bytes(cmd->n_vecs, (int)cmd->dim,
                                       (int)cmd->graph_degree);
    uint32_t knn_algo = cagra_resolve_auto_knn(cmd->build_algo, cmd->n_vecs, (int)cmd->dim,
                                               (int)cmd->intermediate_graph_degree, final);
    size_t needed = admission_needed_bytes(final, cmd->n_vecs, (int)cmd->dim, knn_algo);
    AdmitLine al = {.op = "BUILD", .path = path,
        .algo = admission_algo_name(knn_algo), .knn = knn_algo, .gpu = -1,
        .db = cmd->db_oid, .idx = cmd->index_oid, .dim = cmd->dim,
        .gd = cmd->graph_degree ? cmd->graph_degree : 64,
        .igd = cmd->intermediate_graph_degree ? cmd->intermediate_graph_degree : 128,
        .n = cmd->n_vecs, .final = final, .needed = needed};
    pthread_mutex_lock(&g_index_mutex);
    admission_fill(rejection, CUVS_ADMISSION_AR0, needed, -1);
    log_admit(&al, CUVS_ADMISSION_AR0);
    pthread_mutex_unlock(&g_index_mutex);
}


static int
sync_build_path(const char *path, int flags)
{
    int fd = open(path, O_RDONLY | flags);
    int result;

    if (fd < 0)
        return -1;
    result = fsync(fd);
    if (close(fd) < 0)
        result = -1;
    return result;
}

/* BUILD, the empty marker and targeted DROP all resolve names in the
 * daemon's filesystem. Keep its configured spelling for aliases of its root. */
static bool
resolve_page_root(const char requested[CUVS_PAGE_INDEX_DIR_SIZE],
                  char root[CUVS_PAGE_INDEX_DIR_SIZE])
{
    struct stat selected, configured;
    char *resolved;
    bool valid = false;

    if (!memchr(requested, '\0', CUVS_PAGE_INDEX_DIR_SIZE))
        return false;
    resolved = realpath(requested[0] ? requested : g_index_dir, NULL);
    if (resolved && stat(resolved, &selected) == 0 &&
        S_ISDIR(selected.st_mode) && selected.st_uid == geteuid())
    {
        const char *path = resolved;

        if (stat(g_index_dir, &configured) == 0 &&
            selected.st_dev == configured.st_dev && selected.st_ino == configured.st_ino)
            path = g_index_dir;
        if (strlen(path) < CUVS_PAGE_INDEX_DIR_SIZE)
        {
            strcpy(root, path);
            valid = true;
            LOG_DEBUG("pg_cuvs_server: page-format index_dir %s resolved to %s\n",
                      requested, root);
        }
    }
    free(resolved);
    return valid;
}

static int
page_incarnation_dirs(const CuvsCmdFrame *cmd, const CuvsPageBuildRequest *request,
                      const char *root, char index_path[512], char incarnation[512])
{
    struct stat st;

    if (snprintf(index_path, 512, "%s/%u_%u", root,
                 cmd->db_oid, cmd->index_oid) >= 512 ||
        snprintf(incarnation, 512, "%s/%016llx", index_path,
                 (unsigned long long) request->index_nonce) >= 512 ||
        (mkdir(index_path, 0700) != 0 && errno != EEXIST) ||
        lstat(index_path, &st) != 0 || !S_ISDIR(st.st_mode))
        return -1;
    if ((mkdir(incarnation, 0700) != 0 && errno != EEXIST) ||
        lstat(incarnation, &st) != 0 || !S_ISDIR(st.st_mode))
    {
        rmdir(index_path);
        return -1;
    }
    return 0;
}

/* Publish a complete marker once. The caller synchronizes its directories. */
static int
write_page_build_xid(const char *path, const char *name, uint64_t xid)
{
    char file[512], temporary[512];
    FILE *marker;
    int failed;

    if (snprintf(file, sizeof(file), "%s/%s", path, name) >= (int) sizeof(file) ||
        snprintf(temporary, sizeof(temporary), "%s.tmp", file) >= (int) sizeof(temporary))
        return -1;
    marker = fopen(temporary, "wx");
    if (!marker)
        return -1;
    failed = fprintf(marker, "%llu\n", (unsigned long long) xid) < 0 ||
        fflush(marker) != 0 || fsync(fileno(marker)) != 0;
    if (fclose(marker) != 0)
        failed = 1;
    if (!failed)
    {
#ifdef __linux__
        if (renameat2(AT_FDCWD, temporary, AT_FDCWD, file, RENAME_NOREPLACE) == 0)
            return 0;
        if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP)
            failed = 1;
#endif
        if (!failed && link(temporary, file) == 0)
        {
            unlink(temporary);
            return 0;
        }
    }
    unlink(temporary);
    return -1;
}

static int
sync_page_incarnation(const char *root, const char *index_path, const char *incarnation)
{
    return (sync_build_path(incarnation, O_DIRECTORY) != 0 ||
            sync_build_path(index_path, O_DIRECTORY) != 0 ||
            sync_build_path(root, O_DIRECTORY) != 0) ? -1 : 0;
}

static int
persist_empty_page_build(const CuvsCmdFrame *cmd, const CuvsPageBuildRequest *request,
                         const char *root)
{
    char index_path[512], incarnation[512];

    if (page_incarnation_dirs(cmd, request, root, index_path, incarnation) != 0)
        return -1;
    if (write_page_build_xid(incarnation, "empty.xid", request->build_xid) == 0)
    {
        int dir;
        if (sync_page_incarnation(root, index_path, incarnation) == 0)
            return 0;
        dir = open(incarnation, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (dir >= 0)
        {
            unlinkat(dir, "empty.xid", 0);
            close(dir);
        }
    }
    rmdir(incarnation);
    rmdir(index_path);
    return -1;
}

#ifdef CUVS_CAGRA_FOLD_ENABLED
_Static_assert(sizeof(CuvsPageManifest) == 120, "page manifest layout");
_Static_assert(offsetof(CuvsPageManifest, manifest_crc) == 116, "page manifest CRC position");
_Static_assert(offsetof(CuvsPageManifest, placeholder_boot) == CUVS_PAGE_MANIFEST_V1_SIZE,
               "page manifest v1 prefix");
_Static_assert(sizeof(CuvsPageRecoveryAuthority) == 24 && sizeof(CuvsPageRecoveryOffer) == 128,
               "page recovery grant frame layout");
_Static_assert(sizeof(CuvsPageCheckpointRef) == 72, "page reconciliation frame layout");

static bool
page_checkpoint_paths(const char *root, uint32_t db, uint32_t index, uint64_t incarnation,
                      uint64_t nonce, char graph[512], char artifact[512], char manifest[512])
{
    return snprintf(graph, 512, "%s/%u_%u/%016llx/%016llx", root, db, index,
                    (unsigned long long) incarnation, (unsigned long long) nonce) < 512 &&
        snprintf(artifact, 512, "%s/index.cagra", graph) < 512 &&
        snprintf(manifest, 512, "%s/manifest", graph) < 512;
}

static int
open_page_child_dir(int parent, const char *name)
{
    int child = openat(parent, name, O_RDONLY | O_NOFOLLOW | O_DIRECTORY);

    close(parent);
    return child;
}

static int
open_page_incarnation(const char *root, const CuvsCmdFrame *cmd, uint64_t index_nonce)
{
    char name[32];
    int dir = open(root, O_RDONLY | O_DIRECTORY);

    if (dir < 0)
        return -1;
    snprintf(name, sizeof(name), "%u_%u", cmd->db_oid, cmd->index_oid);
    dir = open_page_child_dir(dir, name);
    if (dir < 0)
        return -1;
    snprintf(name, sizeof(name), "%016llx", (unsigned long long) index_nonce);
    return open_page_child_dir(dir, name);
}

/* any_base admits a checkpoint of another base of the same incarnation,
 * which only reconciliation may list, and then only to remove it. */
static bool
read_page_manifest_at(int dir, const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request,
                      uint64_t nonce, CuvsPageManifest *manifest, bool any_base)
{
    struct stat st;
    bool valid;
    int fd = openat(dir, "manifest", O_RDONLY | O_NOFOLLOW | O_NONBLOCK);

    if (fd < 0)
        return false;
    memset(manifest, 0, sizeof(*manifest));
    valid = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        (st.st_size == sizeof(*manifest) || st.st_size == CUVS_PAGE_MANIFEST_V1_SIZE) &&
        read(fd, manifest, (size_t) st.st_size) == st.st_size;
    close(fd);
    if (!valid)
        return false;
    if (st.st_size == CUVS_PAGE_MANIFEST_V1_SIZE)
    {
        /* v1 lacks protection metadata. Keep its identity and receipt for
         * checked GC, while disallowing native load under any PG boot. */
        if (manifest->version != 1 ||
            manifest->flags != cuvs_crc32(manifest, offsetof(CuvsPageManifest, flags)))
            return false;
        manifest->manifest_crc = manifest->flags;
        manifest->flags = 0;
    }
    else if (manifest->version != CUVS_PAGE_MANIFEST_VERSION ||
             manifest->manifest_crc != cuvs_crc32(manifest, offsetof(CuvsPageManifest, manifest_crc)) ||
             !cuvs_page_manifest_protection_valid(manifest))
        return false;
    return manifest->magic == CUVS_PAGE_MANIFEST_MAGIC &&
        manifest->graph_degree > 0 && manifest->graph_degree <= 512 &&
        manifest->system_identifier == request->system_identifier &&
        manifest->db_oid == cmd->db_oid && manifest->index_oid == cmd->index_oid &&
        manifest->index_nonce == request->index_nonce && manifest->base_nonce &&
        (any_base || manifest->base_nonce == request->base_nonce) &&
        manifest->dim == cmd->dim && manifest->metric == cmd->metric && manifest->build_xid &&
        manifest->head.graph_nonce == nonce &&
        cuvs_page_recovery_lineage(&manifest->head, &manifest->head);
}

static bool
read_page_manifest(const char *root, const CuvsCmdFrame *cmd,
                   const CuvsPageRecoveryRequest *request, const CuvsPageRecoveryHead *head,
                   CuvsPageManifest *manifest, int *artifact_fd)
{
    char name[17];
    struct stat st;
    bool valid;
    int dir = open_page_incarnation(root, cmd, request->index_nonce);
    int fd;

    if (dir < 0)
        return false;
    snprintf(name, sizeof(name), "%016llx", (unsigned long long) head->graph_nonce);
    dir = open_page_child_dir(dir, name);
    if (dir < 0)
        return false;
    valid = read_page_manifest_at(dir, cmd, request, head->graph_nonce, manifest, false) &&
        cuvs_page_manifest_boot_usable(manifest, request->boot_id) &&
        cuvs_page_recovery_head_matches(&manifest->head, head);
    if (valid)
    {
        fd = openat(dir, "index.cagra", O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        valid = fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
            (uint64_t) st.st_size == manifest->artifact_bytes;
        if (valid && artifact_fd)
            *artifact_fd = fd;
        else if (fd >= 0)
            close(fd);
    }
    close(dir);
    return valid;
}

#define PAGE_CHECKPOINT_CRC_BLOCK_BYTES ((size_t) 64 << 20)

/* Keep checkpoint reads bounded and pinned to the caller's /proc/self/fd
 * path. Only background checkpoint verification uses this reader. */
static bool
crc32_page_checkpoint(const char *path, uint64_t artifact_bytes, uint32_t *out)
{
    unsigned char serial_buffer[65536];
    const size_t block_bytes = artifact_bytes < PAGE_CHECKPOINT_CRC_BLOCK_BYTES ?
        (size_t) artifact_bytes : PAGE_CHECKPOINT_CRC_BLOCK_BYTES;
    const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    const int threads = cpus > 1 ? cuvs_crc_threads(cpus > INT_MAX ? INT_MAX : (int) cpus) : 1;
    unsigned char *parallel_buffer;
    unsigned char *buffer;
    size_t capacity;
    uint64_t remaining = artifact_bytes;
    uint32_t crc;
    bool complete;
    FILE *file = fopen(path, "rb");

    if (!file)
        return false;
    parallel_buffer = threads > 1 && block_bytes > CUVS_CRC_CHUNK_BYTES ? malloc(block_bytes) : NULL;
    buffer = parallel_buffer ? parallel_buffer : serial_buffer;
    capacity = parallel_buffer ? block_bytes : sizeof(serial_buffer);
    /* The parallel helper returns a finalized IEEE CRC. Zero is the
     * finalized CRC of an empty prefix for combine(). */
    crc = parallel_buffer ? 0 : cuvs_crc32_stream_begin();
    while (remaining)
    {
        size_t want = remaining < capacity ? (size_t) remaining : capacity;

        if (fread(buffer, 1, want, file) != want)
            break;
        if (parallel_buffer)
            crc = cuvs_crc32_combine(crc, cuvs_crc32_parallel(buffer, want, threads), want);
        else
            crc = cuvs_crc32_stream_update(crc, buffer, want);
        remaining -= want;
    }
    complete = !remaining && fgetc(file) == EOF && !ferror(file);
    if (complete && !parallel_buffer)
        crc = cuvs_crc32_stream_end(crc);
    free(parallel_buffer);
    if (fclose(file) != 0 || !complete)
        return false;
    *out = crc;
    return true;
}

/* Use the same inode for validation and native deserialization. */
static bool
validate_page_checkpoint(int fd, const CuvsPageManifest *manifest, char path[64])
{
    struct stat st;
    uint32_t crc;

    snprintf(path, 64, "/proc/self/fd/%d", fd);
    return crc32_page_checkpoint(path, manifest->artifact_bytes, &crc) && crc == manifest->artifact_crc &&
        fstat(fd, &st) == 0 && (uint64_t) st.st_size == manifest->artifact_bytes;
}

#ifdef CUVS_TEST_HOOKS
static void
page_checkpoint_test_point(const CuvsPageManifest *manifest, const char *phase)
{
    const char *selected = getenv("CUVS_TEST_PAGE_CHECKPOINT_PHASE");

    if (!selected || manifest->head.folded < 256)
        return;
    LOG_INFO("[page_checkpoint_phase] nonce=%016llx phase=%s\n",
             (unsigned long long) manifest->head.graph_nonce, phase);
    if (!strcmp(selected, phase))
        page_overlay_test_gate("CUVS_TEST_PAGE_CHECKPOINT_PHASE_FIFO");
}
#else
#define page_checkpoint_test_point(manifest, phase) ((void) 0)
#endif

static int
persist_page_checkpoint(const CuvsCmdFrame *cmd, const char *root, CuvsCagraIndex handle,
                        int gpu, CuvsPageManifest *manifest, bool replace)
{
    CuvsPageBuildRequest build = {.index_nonce = manifest->index_nonce};
    char index_path[512], incarnation[512], graph[512], temporary[512];
    char artifact[512], filename[512];
    struct stat st;
    int parent, fd, result = -1;
    bool renamed = false, exchanged = false, retain_old = false;

    CuvsCagraFoldShape shape;

    if (!cuvs_page_manifest_protection_valid(manifest) ||
        cuvs_cagra_fold_shape(handle, &shape) != 0 ||
        shape.rows != manifest->head.n_slots || shape.dim != manifest->dim ||
        !shape.degree || shape.degree > 512)
        return -1;
    manifest->graph_degree = (uint32_t) shape.degree;
    if (!page_checkpoint_paths(root, cmd->db_oid, cmd->index_oid, manifest->index_nonce,
                               manifest->head.graph_nonce, graph, artifact, filename) ||
        page_incarnation_dirs(cmd, &build, root, index_path, incarnation) != 0 ||
        snprintf(temporary, sizeof(temporary), "%s/.save-XXXXXX", incarnation) >= (int) sizeof(temporary) ||
        !mkdtemp(temporary))
        return -1;

    if (snprintf(artifact, sizeof(artifact), "%s/index.cagra", temporary) >= (int) sizeof(artifact) ||
        snprintf(filename, sizeof(filename), "%s/manifest", temporary) >= (int) sizeof(filename))
        goto done;
#ifdef CUVS_TEST_HOOKS
    if (cuvs_fault("CUVS_FAULT_PAGE_PERSIST"))
        goto done;
#endif
    if (cuvs_cagra_serialize(handle, artifact, gpu) != 0 ||
        lstat(artifact, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        crc32_file(artifact, &manifest->artifact_crc) != 0 ||
        sync_build_path(artifact, O_NOFOLLOW) != 0)
        goto done;
    page_checkpoint_test_point(manifest, "artifact-fsynced");
    manifest->magic = CUVS_PAGE_MANIFEST_MAGIC;
    manifest->version = CUVS_PAGE_MANIFEST_VERSION;
    manifest->artifact_bytes = (uint64_t) st.st_size;
    manifest->manifest_crc = cuvs_crc32(manifest, offsetof(CuvsPageManifest, manifest_crc));
    fd = open(filename, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0)
        goto done;
    bool synced = write(fd, manifest, sizeof(*manifest)) == sizeof(*manifest) && fsync(fd) == 0;
    if (close(fd) != 0 || !synced ||
        write_page_build_xid(temporary, "build.xid", manifest->build_xid) != 0)
        goto done;
    page_checkpoint_test_point(manifest, "before-staging-fsync");
    if (sync_build_path(temporary, O_DIRECTORY) != 0)
        goto done;
    page_checkpoint_test_point(manifest, "after-staging-fsync");

    /* A rehydration can replace a corrupt checkpoint of the same head.
     * The exchanged directory stays private until it is removed below. */
    if (rename(temporary, graph) == 0)
        renamed = true;
#ifdef __linux__
    else if (replace && renameat2(AT_FDCWD, temporary, AT_FDCWD, graph, RENAME_EXCHANGE) == 0)
        renamed = exchanged = true;
#else
    (void) replace;
#endif
    if (renamed)
    {
        page_checkpoint_test_point(manifest, "after-rename");
        if (sync_page_incarnation(root, index_path, incarnation) == 0)
        {
            page_checkpoint_test_point(manifest, "after-parent-fsync");
            result = 0;
        }
    }
#ifdef __linux__
    if (exchanged && result != 0)
    {
        if (renameat2(AT_FDCWD, temporary, AT_FDCWD, graph, RENAME_EXCHANGE) == 0)
            (void) sync_page_incarnation(root, index_path, incarnation);
        else
            retain_old = true;
    }
#endif
done:
    parent = open(incarnation, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (parent >= 0)
    {
        if (!retain_old)
            remove_page_tree_at(parent, strrchr(temporary, '/') + 1);
        if (renamed && result != 0 && !replace)
            remove_page_tree_at(parent, strrchr(graph, '/') + 1);
        (void) fsync(parent);
        close(parent);
    }
    if (result != 0)
    {
        rmdir(incarnation);
        rmdir(index_path);
    }
    return result;
}
#endif

static int write_all_fd(int fd, const void *buf, size_t len);

static bool
page_hnsw_file_paths(const char *graph, char path[512], char record[512])
{
    return snprintf(path, 512, "%s/index.hnsw", graph) < 512 &&
        snprintf(record, 512, "%s/index.hnsw.crc", graph) < 512;
}

/* Sync the build's hnswlib file, record its size and CRC-32 beside it and
 * sync the graph directory. Records the file's identity on success. */
static bool
page_hnsw_file_seal(const char *graph, PageHnswFile *out)
{
    char path[512], record_path[512], temporary[528];
    PageHnswFileRecord record = {.magic = PAGE_HNSW_FILE_MAGIC, .version = PAGE_HNSW_FILE_VERSION};
    unsigned char buffer[65536];
    uint32_t crc = cuvs_crc32_stream_begin();
    struct stat st;
    off_t offset = 0;
    bool ok;
    int fd;

    memset(out, 0, sizeof(*out));
    if (!page_hnsw_file_paths(graph, path, record_path) ||
        snprintf(temporary, sizeof(temporary), "%s.tmp", record_path) >= (int) sizeof(temporary))
        return false;
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    ok = fsync(fd) == 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
    while (ok && offset < st.st_size)
    {
        size_t want = (size_t) (st.st_size - offset) < sizeof(buffer) ?
            (size_t) (st.st_size - offset) : sizeof(buffer);
        ssize_t n = pread(fd, buffer, want, offset);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            ok = false;
        else
        {
            crc = cuvs_crc32_stream_update(crc, buffer, (size_t) n);
            offset += n;
        }
    }
    close(fd);
    if (!ok)
        return false;
    record.bytes = (uint64_t) st.st_size;
    record.crc = cuvs_crc32_stream_end(crc);
    record.record_crc = cuvs_crc32(&record, offsetof(PageHnswFileRecord, record_crc));
    fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    ok = fd >= 0 && write_all_fd(fd, &record, sizeof(record)) == 0 && fsync(fd) == 0;
    if (fd >= 0 && close(fd) != 0)
        ok = false;
    if (!ok || rename(temporary, record_path) != 0 || sync_build_path(graph, O_DIRECTORY) != 0)
    {
        unlink(temporary);
        return false;
    }
    memcpy(out->path, path, sizeof(out->path));
    out->device = (uint64_t) st.st_dev;
    out->inode = (uint64_t) st.st_ino;
    out->bytes = record.bytes;
    out->crc = record.crc;
    return true;
}

#ifdef CUVS_CAGRA_FOLD_ENABLED
/* Recovery: accept the restored base's hnswlib file only with a valid
 * record of the same size. Its content is checked when it is exported. */
static bool
page_hnsw_file_load(const char *graph, PageHnswFile *out)
{
    char path[512], record_path[512];
    PageHnswFileRecord record;
    struct stat st;
    bool ok;
    int fd;

    memset(out, 0, sizeof(*out));
    if (!page_hnsw_file_paths(graph, path, record_path))
        return false;
    fd = open(record_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    ok = pread(fd, &record, sizeof(record), 0) == (ssize_t) sizeof(record) &&
        fstat(fd, &st) == 0 && st.st_size == (off_t) sizeof(record) &&
        record.magic == PAGE_HNSW_FILE_MAGIC && record.version == PAGE_HNSW_FILE_VERSION &&
        record.bytes > 0 &&
        record.record_crc == cuvs_crc32(&record, offsetof(PageHnswFileRecord, record_crc));
    close(fd);
    if (!ok)
        return false;
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t) st.st_size == record.bytes;
    close(fd);
    if (!ok)
        return false;
    memcpy(out->path, path, sizeof(out->path));
    out->device = (uint64_t) st.st_dev;
    out->inode = (uint64_t) st.st_ino;
    out->bytes = record.bytes;
    out->crc = record.crc;
    return true;
}
#endif

/* An unregistered page-format graph is identified by both nonces. */
static int
persist_page_build(const CuvsCmdFrame *cmd, const CuvsPageBuildRequest *request,
                   const char *root, CuvsCagraIndex handle, int gpu, uint64_t *graph_nonce,
                   CuvsHnswIndex *cpu_hnsw, PageHnswFile *hnsw_file)
{
    char index_path[512], incarnation[512], graph[512], filename[512];
#ifndef CUVS_CAGRA_FOLD_ENABLED
    char graph_name[17];
    bool graph_created = false;
#endif
    uint64_t nonce;

    do {
        if (shm_key_random((unsigned char *) &nonce, sizeof(nonce)) != 0)
            return -1;
    } while (nonce == 0);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    CuvsPageManifest manifest = {
        .system_identifier = request->system_identifier, .index_nonce = request->index_nonce,
        .base_nonce = nonce, .build_xid = request->build_xid,
        .head = {.graph_nonce = nonce, .n_slots = cmd->n_vecs},
        .db_oid = cmd->db_oid, .index_oid = cmd->index_oid, .dim = cmd->dim, .metric = cmd->metric,
    };

    PageStorageScope *scope = page_storage_get(cmd->db_oid, cmd->index_oid);

    if (!scope)
        return -1;
    pthread_mutex_lock(&scope->gate);
    int result = persist_page_checkpoint(cmd, root, handle, gpu, &manifest, false);
    pthread_mutex_unlock(&scope->gate);
    page_storage_put(scope);
    if (result != 0 ||
        !page_checkpoint_paths(root, cmd->db_oid, cmd->index_oid, request->index_nonce,
                               nonce, graph, index_path, incarnation))
        return -1;
#else
    snprintf(graph_name, sizeof(graph_name), "%016llx", (unsigned long long) nonce);
    if (page_incarnation_dirs(cmd, request, root, index_path, incarnation) != 0)
        return -1;
    if (snprintf(graph, sizeof(graph), "%s/%s", incarnation, graph_name) >= (int) sizeof(graph) ||
        snprintf(filename, sizeof(filename), "%s/index.cagra", graph) >= (int) sizeof(filename) ||
        mkdir(graph, 0700) != 0)
        goto failed;
    graph_created = true;
#ifdef CUVS_TEST_HOOKS
    if (cuvs_fault("CUVS_FAULT_PAGE_PERSIST"))
        goto failed;
#endif
    if (cuvs_cagra_serialize(handle, filename, gpu) != 0 ||
        sync_build_path(filename, 0) != 0 ||
        write_page_build_xid(graph, "build.xid", request->build_xid) != 0 ||
        sync_build_path(graph, O_DIRECTORY) != 0 ||
        sync_page_incarnation(root, index_path, incarnation) != 0)
        goto failed;
#endif
    memset(hnsw_file, 0, sizeof(*hnsw_file));
    if (cmd->use_cpu_hnsw &&
        snprintf(filename, sizeof(filename), "%s/index.hnsw", graph) < (int) sizeof(filename) &&
        cuvs_hnsw_serialize(handle, filename, gpu) == CUVS_HNSW_SERIALIZE_OK)
    {
        *cpu_hnsw = cuvs_hnsw_deserialize(filename, (int) cmd->dim, cmd->metric, gpu);
        /* Offer the file to mode hnswlib_file only when it loaded, and only
         * once it and its record are durable. */
        if (*cpu_hnsw && !page_hnsw_file_seal(graph, hnsw_file))
            LOG_WARN("pg_cuvs_server: cannot record the page-format hnswlib file of %u/%u; "
                     "mode hnswlib_file is unavailable for it\n", cmd->db_oid, cmd->index_oid);
    }
    if (cmd->use_cpu_hnsw && !*cpu_hnsw)
        LOG_WARN("pg_cuvs_server: page-format CPU HNSW unavailable for %u/%u; using CAGRA\n",
                 cmd->db_oid, cmd->index_oid);
    *graph_nonce = nonce;
    return 0;

#ifndef CUVS_CAGRA_FOLD_ENABLED
failed:
    if (graph_created)
    {
        int dir = open(incarnation, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (dir >= 0)
        {
            remove_page_tree_at(dir, graph_name);
            close(dir);
        }
    }
    rmdir(incarnation);
    rmdir(index_path);
    return -1;
#endif
}

static bool
receive_page_build(int client_fd, CuvsPageBuildRequest *request)
{
    return recv_all(client_fd, &request->length, sizeof(request->length)) == 0 &&
        request->length == sizeof(*request) &&
        recv_all(client_fd, (char *) request + sizeof(request->length),
                 sizeof(*request) - sizeof(request->length)) == 0 &&
        !(request->flags & ~CUVS_PAGE_BUILD_DEFER_LEGACY) &&
        request->index_nonce && request->build_xid && request->system_identifier;
}

static void
handle_mark_pages_empty(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageBuildRequest request;
    char index_dir[CUVS_PAGE_INDEX_DIR_SIZE], root[CUVS_PAGE_INDEX_DIR_SIZE];
    int fd = -1;
    CuvsReplyHeader reply = {.status = CUVS_STATUS_PERSIST_FAILED};

    if (!receive_page_build(client_fd, &request) ||
        !(request.flags & CUVS_PAGE_BUILD_DEFER_LEGACY) ||
        cuvs_fd_recv(client_fd, index_dir, sizeof(index_dir), &fd) < 0 || fd >= 0)
    {
        if (fd >= 0)
            close(fd);
        send_error(client_fd, "invalid empty page-format BUILD notification");
        return;
    }
    if (!resolve_page_root(index_dir, root))
    {
        send_error_code(client_fd, CUVS_STATUS_INVALID_PAGE_ROOT, "invalid page-format index_dir");
        return;
    }
    if (persist_empty_page_build(cmd, &request, root) == 0)
    {
        pthread_mutex_lock(&g_index_mutex);
        ++g_page_deferral_epoch;
        pthread_mutex_unlock(&g_index_mutex);
        reply.status = CUVS_STATUS_OK;
    }
    send_all(client_fd, &reply, sizeof(reply));
}

static int
page_corpus_fits(int fd, size_t total)
{
    struct stat st;

    return fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0 &&
        (uint64_t) st.st_size >= total;
}

static void
handle_build(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageBuildRequest request;
    const CuvsPageBuildRequest *page_build = NULL;

    if (cmd->op == CUVS_OP_BUILD_PAGES)
    {
        if (!receive_page_build(client_fd, &request))
        {
            send_error(client_fd, "invalid page-format BUILD frame");
            return;
        }
        page_build = &request;
    }
    clear_build_notices();
    LOG_DEBUG("[handle_build] reading index_dir...\n");
    char index_dir[CUVS_PAGE_INDEX_DIR_SIZE] = {0};
    char page_root[CUVS_PAGE_INDEX_DIR_SIZE];
    /* ADR-057: the backend may pass the corpus as an SCM_RIGHTS memfd alongside
     * index_dir (memfd tier); passed_fd is -1 for the shm/heap tiers. */
    int  passed_fd = -1;
    if (cuvs_fd_recv(client_fd, index_dir, sizeof(index_dir), &passed_fd) < 0)
    {
        LOG_ERROR("[handle_build] recv index_dir FAILED errno=%d\n", errno);
        send_error(client_fd, "recv index_dir failed");
        return;
    }
    if (page_build && !resolve_page_root(index_dir, page_root))
    {
        if (passed_fd >= 0)
            close(passed_fd);
        send_error_code(client_fd, CUVS_STATUS_INVALID_PAGE_ROOT, "invalid page-format index_dir");
        return;
    }
    LOG_DEBUG("[handle_build] got index_dir=%s passed_fd=%d\n", index_dir, passed_fd);

    if (page_build && (cmd->n_partials != 0 || cmd->shard_count != 1 ||
                       cmd->use_cpu_hnsw > 1))
    {
        if (passed_fd >= 0)
            close(passed_fd);
        send_error(client_fd, "page-format CAGRA build requires one corpus on one device");
        return;
    }

    /* Reject degenerate or overflowing payload sizes before any allocation.
     * n_vecs*dim*4 can wrap size_t on a 32-bit-ish product (e.g. n_vecs ~2^31,
     * dim ~2^20), producing a tiny mmap that the build then reads past. */
    /* CAGRA cannot build a neighborhood graph from a single point; cuVS
     * ABORTS the process (uncatchable) on n_vecs==1, taking down the daemon
     * for every backend. Require >= 2 and reject cleanly here. (The backend
     * already short-circuits n_vecs==0 without an IPC call.) */
    if (cmd->n_vecs < 2 || cmd->dim == 0)
    {
        LOG_ERROR("[handle_build] invalid payload n_vecs=%lld dim=%u\n",
                  (long long)cmd->n_vecs, cmd->dim);
        if (passed_fd >= 0) close(passed_fd);
        send_error(client_fd, "CAGRA build needs at least 2 vectors");
        return;
    }
    {
        size_t per_vec = (size_t)cmd->dim * sizeof(float) + sizeof(uint64_t);
        if ((size_t)cmd->n_vecs > SIZE_MAX / per_vec)
        {
            LOG_ERROR("[handle_build] payload size overflow n_vecs=%lld dim=%u\n",
                      (long long)cmd->n_vecs, cmd->dim);
            if (passed_fd >= 0) close(passed_fd);
            send_error(client_fd, "build payload size overflow");
            return;
        }
    }

    /* ADR-059: the parallel-build leader can hand off N worker named-shm
     * partials instead of one merged corpus. That path is self-contained
     * (receives the descriptor list, mmaps each partial, builds via direct
     * multi-H2D). The multi path never carries an SCM_RIGHTS fd. */
    if (cmd->n_partials > 0)
    {
        if (passed_fd >= 0)
            close(passed_fd);
        handle_build_multi(client_fd, cmd, index_dir);
        return;
    }

    size_t vec_bytes = (size_t)cmd->n_vecs * cmd->dim * sizeof(float);
    size_t tid_bytes = (size_t)cmd->n_vecs * sizeof(uint64_t);
    size_t total     = vec_bytes + tid_bytes;

    /* ADR-057: memfd tier hands over the corpus as a passed fd (no /dev/shm
     * name, so a crashed build can never leave an orphan); the shm/heap tiers
     * name it in cmd->shm_key. Either way the mapping outlives the fd close. */
    void *mem;
    if (passed_fd >= 0)
    {
        if (page_build && !page_corpus_fits(passed_fd, total))
        {
            close(passed_fd);
            send_error(client_fd, "page-format build corpus has the wrong size");
            return;
        }
        LOG_INFO("[handle_build] corpus via memfd(SCM_RIGHTS) fd=%d total=%zu\n", passed_fd, total);
        mem = shm_map_read_passed(passed_fd, total);
        close(passed_fd);   /* mapping holds the memory; daemon's ref is dropped here */
    }
    else
    {
        LOG_INFO("[handle_build] corpus via shm_open(%s)\n", cmd->shm_key);
        int shm_fd = shm_open(cmd->shm_key, O_RDONLY, 0);
        if (shm_fd < 0)
        {
            LOG_ERROR("[handle_build] shm_open FAILED errno=%d (%s)\n", errno, strerror(errno));
            send_error(client_fd, "shm_open failed");
            return;
        }
        if (!shm_check_peer_owner(shm_fd, g_peer_uid))   /* #87 finding 1 */
        {
            LOG_ERROR("[handle_build] shm owner mismatch for %s\n", cmd->shm_key);
            close(shm_fd);
            send_error(client_fd, "shm owner mismatch");
            return;
        }
        if (page_build && !page_corpus_fits(shm_fd, total))
        {
            close(shm_fd);
            send_error(client_fd, "page-format build corpus has the wrong size");
            return;
        }
        LOG_DEBUG("[handle_build] shm_open OK fd=%d\n", shm_fd);
        mem = shm_map_read(shm_fd, total);
        close(shm_fd);
    }
    if (mem == MAP_FAILED)
    {
        send_error(client_fd, "mmap failed");
        return;
    }

    const float    *vecs    = (const float *)mem;
    const uint64_t *tids_in = (const uint64_t *)((const char *)mem + vec_bytes);

    /* Phase 3F/3G: resolve the shard count, then dispatch.
     *   cmd->shard_count == 0 -> Phase 3G auto: derive from VRAM. Resolves to 1
     *      (unsharded) whenever the index fits one GPU, so small-index behavior
     *      is byte-identical to pre-3G. 0 from the helper means it won't fit even
     *      maximally sharded -> fail closed (CREATE INDEX aborts).
     *   cmd->shard_count == 1 -> forced unsharded.
     *   cmd->shard_count >= 2 -> forced N (build_sharded clamps to the corpus).
     * The build_sharded path is self-contained (owns munmap + reply); the
     * unsharded fall-through below is byte-identical to pre-3F behavior. */
    int resolved_sc = (int)cmd->shard_count;
    if (cmd->shard_count == 0)
    {
        /* Per-GPU budget: the smallest positive budget across usable GPUs (most
         * conservative; 0 if all are unlimited, which the helper treats as
         * "don't auto-shard"). */
        size_t budget = 0;
        int ng = n_usable_gpus();
        for (int i = 0; i < ng; i++)
        {
            size_t b = g_max_vram_per_gpu[usable_gpu(i)];
            if (b > 0 && (budget == 0 || b < budget))
                budget = b;
        }
        resolved_sc = cuvs_auto_shard_count(cmd->n_vecs, (int)cmd->dim, budget,
                                            ng, CUVS_SHARDS_MAX);
        if (resolved_sc == 0)
        {
            CuvsAdmissionFields rejection;
            admission_auto_shard_rejection(cmd, "single", &rejection);
            munmap(mem, total);
            send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK,
                "index too large for GPU VRAM even when fully sharded", &rejection);
            return;
        }
        LOG_INFO("[handle_build] auto shard count: %u/%u %lld vecs dim %u -> %d shard(s)\n",
                 cmd->db_oid, cmd->index_oid, (long long)cmd->n_vecs, cmd->dim, resolved_sc);
    }

    if (resolved_sc >= 2)
    {
        build_sharded(client_fd, cmd, index_dir, vecs, tids_in, total, mem, resolved_sc);
        return;
    }

    pthread_mutex_lock(&g_index_mutex);

    /* VRAM accounting: cuvs_cagra_build allocates BEFORE we free the old
     * index, so peak VRAM = existing + new. Ask for full 'needed' from
     * ensure_vram regardless of same-OID replacement. */
    /* I3 (C3): admit, reserve and release N = final + scratch; the registry
     * records final (finish_build_commit). */
    size_t final  = estimate_vram_bytes(cmd->n_vecs, (int)cmd->dim, (int)cmd->graph_degree);
    /* ADR-091: one kNN choice for admission, logs and the build call. */
    uint32_t knn_algo = cagra_resolve_auto_knn(cmd->build_algo, cmd->n_vecs, (int)cmd->dim,
                                               (int)cmd->intermediate_graph_degree, final);
    size_t needed = admission_needed_bytes(final, cmd->n_vecs, (int)cmd->dim, knn_algo);
    CuvsAdmissionFields rej, oom_rej;
    AdmitLine al = {.op = "BUILD", .path = "single",
                    .algo = admission_algo_name(knn_algo), .knn = knn_algo, .gpu = -1,
                    .db = cmd->db_oid, .idx = cmd->index_oid, .dim = cmd->dim,
                    .gd = cmd->graph_degree ? cmd->graph_degree : 64,
                    .igd = cmd->intermediate_graph_degree ? cmd->intermediate_graph_degree : 128,
                    .n = cmd->n_vecs, .final = final, .needed = needed,
                    .shape = cuvs_build_shape_class(cmd->n_vecs, cmd->dim, cmd->metric,
                                                    cmd->graph_degree,
                                                    cmd->intermediate_graph_degree,
                                                    knn_algo)};
    if (!page_wait_before_build_locked(client_fd, cmd, "BUILD"))
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        return;
    }
#ifdef CUVS_CAGRA_FOLD_ENABLED
    /* The same-OID legacy graph remains available until the new page
     * relation commits, so it cannot finance the placement preview. */
    IndexEntry *preview_legacy = page_build ? find_index(cmd->db_oid, cmd->index_oid) : NULL;
    if (preview_legacy)
        ++preview_legacy->inflight;
#endif
    int target_gpu = pick_gpu_for_build(needed, CUVS_RQ_BUILD_CAGRA);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (preview_legacy)
        --preview_legacy->inflight;
#endif
    if (target_gpu < 0)
    {
        LOG_WARN("[handle_build] index %u/%u (%zu bytes) too large for any GPU budget\n",
                 cmd->db_oid, cmd->index_oid, needed);
        admission_fill(&rej, CUVS_ADMISSION_AR0, needed, -1);
        log_admit(&al, CUVS_ADMISSION_AR0);
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK,
                              "index too large for any GPU VRAM budget", &rej);
        return;
    }
    if (physical_build_check(target_gpu, "BUILD", cmd, &rej))
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK,
                              "GPU physical memory pressure; retry later", &rej);
        return;
    }
    if (page_build)
    {
        size_t budget = g_max_vram_per_gpu[target_gpu];

        while (budget && needed <= budget &&
               total_vram_used(target_gpu) > budget - needed &&
               (
#ifdef CUVS_CAGRA_FOLD_ENABLED
                (total_vram_used(target_gpu) - (budget - needed) <= page_fold_unoffered_bytes_locked(target_gpu) &&
                 page_fold_reclaim_unoffered_locked(target_gpu)) ||
#endif
                evict_page_graph(target_gpu)))
            ;
        while (g_n_indexes + g_n_page_graphs >= g_max_indexes && evict_page_graph(-1))
            ;
    }
    al.gpu = target_gpu;
    al.pending_before = g_pending_rmm_build_vram[target_gpu];
    al.evictions_before = g_cache_evictions[target_gpu];
    uint64_t self_unloaded = 0;
    /* Until the page-format DDL commits, even a dirty legacy graph may be
     * the only copy containing successful EXTENDs. Protect it from the
     * configured legacy admission eviction as well as self-replace. */
    IndexEntry *legacy = page_build ? find_index(cmd->db_oid, cmd->index_oid) : NULL;
    bool protect_legacy = legacy != NULL;
    if (protect_legacy)
        ++legacy->inflight;
    int admit_rc = admit_build_cagra(needed, target_gpu, cmd->db_oid,
                                     page_build ? 0 : cmd->index_oid,
                                     &self_unloaded, &al);
    if (protect_legacy)
    {
        /* Evicting another index may shift the legacy registry. */
        legacy = find_index(cmd->db_oid, cmd->index_oid);
        --legacy->inflight;
    }
    note_build_admission(cmd->db_oid, cmd->index_oid, needed, target_gpu,
                         admit_rc == 0, self_unloaded);
    if (admit_rc < 0)
    {
        admission_fill(&rej, (CuvsAdmissionReason)g_last_admit_reason,
                       needed, target_gpu);
        if (al.workspace_valid)
            admission_workspace_fields(&rej, &al.workspace);
        admission_pool_fields(&rej, &al, target_gpu);
        if (rej.reason == CUVS_ADMISSION_AR5)
            rej.s = cuvs_admission_mib(admission_same_resident(cmd->db_oid, cmd->index_oid, target_gpu));
    }
    if (admit_rc < 0)
    {
        char legacy[128];
        LOG_WARN("[handle_build] VRAM exhausted on GPU %d for %u/%u "
                 "(budget %zu MB, used %zu MB, needed %zu MB)\n",
                 target_gpu, cmd->db_oid, cmd->index_oid,
                 g_max_vram_per_gpu[target_gpu] / (1024*1024),
                 total_vram_used(target_gpu) / (1024*1024),
                 needed / (1024*1024));
        log_admit(&al, rej.reason);
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        snprintf(legacy, sizeof(legacy), "VRAM exhausted on GPU %d after eviction",
                 target_gpu);
        send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK, legacy, &rej);
        return;
    }

    /* Snapshot for a later out-of-memory reply: free and resident at admission. */
    admission_fill(&oom_rej, CUVS_ADMISSION_OOM, needed, target_gpu);

    /* ADR-070 Bug #2: reserve the VRAM, then release g_index_mutex for the
     * multi-minute GPU build so concurrent searches/stats/drops are not blocked.
     * total_vram_used() counts g_pending_build_vram, so concurrent admission and
     * eviction stay correct while we build unlocked. vecs/mem are per-request
     * (not shared state), so reading them unlocked is safe. */
    log_build_begin(&al);
    reserve_build_vram(needed, target_gpu);
    /* I4: the active policy is passed only here and in handle_build_multi. */
    uint32_t lw_policy = g_cagra_build_overflow;
    uint64_t lw_ub = al.workspace.lw_ub;
    CuvsLwBuildStats lw_stats;
    char lw_notice[CUVS_ADMISSION_ERR_OUT_BYTES];
    lw_pending_reserve(lw_ub, target_gpu);
    int build_slot = build_status_register(&al, lw_policy, lw_ub);   /* I3-E */
    lw_warn_shape(cmd->n_vecs, cmd->dim, (int)cmd->intermediate_graph_degree,
                  cmd->db_oid, cmd->index_oid);
    log_admit(&al, CUVS_ADMISSION_NONE);
    pthread_mutex_unlock(&g_index_mutex);
    release_retired_page_overlays();

    LOG_DEBUG("[handle_build] calling cuvs_cagra_build n_vecs=%lld dim=%u gpu=%d...\n",
            (long long)cmd->n_vecs, cmd->dim, target_gpu);
    al.build_started_us = admission_mono_us();
    CuvsCagraIndex new_handle = cuvs_cagra_build(vecs, cmd->n_vecs, (int)cmd->dim, cmd->metric,
                                                 (int)cmd->graph_degree,
                                                 (int)cmd->intermediate_graph_degree,
                                                 knn_algo, target_gpu, lw_policy, &lw_stats);
    al.build_finished_us = admission_mono_us();
    bool force_no_dataset = false;
#ifdef CUVS_TEST_HOOKS
    if (new_handle)
        page_overlay_test_gate("CUVS_TEST_SHUTDOWN_BUILD_FIFO");
    if (page_build && new_handle && cuvs_fault("CUVS_FAULT_PAGE_ATTACH"))
    {
        cuvs_cagra_free(new_handle, target_gpu);
        new_handle = NULL;
        force_no_dataset = true;
    }
#endif
    /* ADR-086 (I3): an out-of-memory build after admission fails without
     * evicting any resident index; ADR-070's evict-to-fit retry is removed. */
    int build_oom = !new_handle && cuvs_last_build_was_oom();
    int build_att = !new_handle && !build_oom &&
        (force_no_dataset || cuvs_last_build_attach_failed());
    uint64_t page_graph_nonce = 0;
    CuvsHnswIndex page_cpu_hnsw = NULL;
    PageHnswFile page_hnsw_file = {{0}};
    bool page_denied = page_build && (new_handle || build_att) &&
        !build_publish_allowed(client_fd);
    int page_status = page_build && new_handle && !page_denied ?
        persist_page_build(cmd, page_build, page_root, new_handle, target_gpu,
                           &page_graph_nonce, &page_cpu_hnsw, &page_hnsw_file) : 0;
    if (page_build && build_att && !page_denied)
        page_status = persist_empty_page_build(cmd, page_build, page_root);
#ifdef CUVS_TEST_HOOKS
    /* Some fixtures need a BF copy from the first query. */
    CuvsBfIndex fixture_bf = NULL;
    if (page_build && new_handle && !page_denied && page_status == 0 && cuvs_fault("CUVS_FAULT_PAGE_BF_FIXTURE"))
        fixture_bf = cuvs_bf_build(vecs, cmd->n_vecs, cmd->dim, cmd->metric, 0, target_gpu);
#endif

    /* Reacquire for the durable-commit + registry tail (finish_build_commit
     * expects the lock held). Release the build reservation now: on success the
     * registry entry below carries vram_bytes; on failure the VRAM is freed. */
    pthread_mutex_lock(&g_index_mutex);
    log_build_end(&al, &lw_stats, new_handle != NULL && !build_att,
                  new_handle ? "built" : build_oom ? "oom" : build_att ? "att" : "failed");
    if (!new_handle)
        note_self_replace_failure(cmd->index_oid, self_unloaded);
    release_build_vram(needed, target_gpu);
    lw_pending_release(lw_ub, target_gpu);
    build_status_unregister(build_slot);   /* I3-E */
    (void)lw_build_finish("build", target_gpu, cmd->db_oid, cmd->index_oid, lw_policy,
                          lw_ub, &lw_stats, lw_notice, sizeof(lw_notice));
    log_release("BUILD", target_gpu, cmd->db_oid, cmd->index_oid, needed,
                new_handle ? "built" : build_oom ? "oom" : build_att ? "att" : "failed");

    if (page_denied)
    {
        if (new_handle)
            cuvs_cagra_free(new_handle, target_gpu);
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_ERROR, "BUILD publication was not approved");
        return;
    }

    if (page_build && build_att && page_status == 0)
    {
        CuvsReplyHeader reply = {.status = CUVS_STATUS_OK};

        if (page_build->flags & CUVS_PAGE_BUILD_DEFER_LEGACY)
            ++g_page_deferral_epoch;
#ifdef CUVS_CAGRA_FOLD_ENABLED
        page_sweep_lost_locked(page_build->system_identifier, cmd->db_oid, cmd->index_oid,
                               page_build->index_nonce);
#endif
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        LOG_WARN("pg_cuvs_server: page-format BUILD %u/%u has no attached dataset; using exact heap search\n",
                 cmd->db_oid, cmd->index_oid);
        send_page_build_reply(client_fd, &reply, page_graph_nonce);
        return;
    }

    if (build_att)
    {
        CuvsAdmissionFields att;
        admission_fill(&att, CUVS_ADMISSION_ATT, needed, target_gpu);
        cuvs_set_inject_build_oom(0);
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK,
                              "dataset not attached to the CAGRA index", &att);
        return;
    }
    if (!new_handle && build_oom)
    {
        log_build_oom("BUILD", target_gpu, cmd->db_oid, cmd->index_oid, needed);
        cuvs_set_inject_build_oom(0);   /* #82: see the failure branch below */
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK,
                              "GPU memory exhausted during build; no index evicted",
                              &oom_rej);
        return;
    }
    if (!new_handle)
    {
        LOG_ERROR("[handle_build] cuvs_cagra_build returned NULL\n");
        note_self_replace_failure(cmd->index_oid, self_unloaded);
        /* #82: the build-OOM injection is daemon-global and outlives the test
         * that armed it — a test that arms N failures then aborts under
         * ON_ERROR_STOP never reaches its disarm call, and the leftover arm
         * kills the next cagra build in an unrelated test. Clear it where a
         * cagra build gives up for good. Deliberately NOT in send_error_code():
         * EXTEND and COMPACT also report BUILD_FAILED, and a generic serializer
         * must not disarm a scenario that belongs to a different operation. */
        cuvs_set_inject_build_oom(0);
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "cuvs_cagra_build failed");
        return;
    }
    LOG_DEBUG("[handle_build] cuvs_cagra_build OK\n");

    if (page_build)
    {
        CuvsReplyHeader reply = {0};

        PageCagraGraph *entry = NULL;

        if (page_status == 0 && g_n_indexes + g_n_page_graphs < g_max_indexes)
            entry = calloc(1, sizeof(*entry));
        if (entry != NULL)
        {
            entry->system_identifier = page_build->system_identifier;
            entry->db_oid = cmd->db_oid;
            entry->index_oid = cmd->index_oid;
            entry->index_nonce = page_build->index_nonce;
            entry->base_nonce = page_graph_nonce;
            entry->graph_nonce = page_graph_nonce;
            entry->build_xid = page_build->build_xid;
            entry->n_slots = cmd->n_vecs;
            entry->dim = cmd->dim;
            entry->metric = cmd->metric;
            entry->gpu = target_gpu;
            entry->handle = new_handle;
            entry->loaded_at = time(NULL);
            entry->registered_order = ++g_page_access;
            entry->cpu_hnsw = page_cpu_hnsw;
            entry->hnsw_file = page_hnsw_file;
            entry->bytes = final;
#ifdef CUVS_CAGRA_FOLD_ENABLED
            entry->boundary.graph_rows = entry->n_slots;
            entry->saved_head = (CuvsPageRecoveryHead) {
                .graph_nonce = entry->graph_nonce, .n_slots = entry->n_slots,
            };
            entry->saved_at_us = admission_mono_us();
            memcpy(entry->storage_root, page_root, sizeof(entry->storage_root));
#endif
            entry->next = g_page_graphs;
            g_page_graphs = entry;
            ++g_n_page_graphs;
            g_page_graph_bytes[target_gpu] += final;
#ifdef CUVS_TEST_HOOKS
            if (fixture_bf)
            {
                entry->bf[0] = fixture_bf;
                entry->bf_bytes[0] = (size_t) cmd->n_vecs * cmd->dim * sizeof(float);
                g_page_graph_bytes[target_gpu] += entry->bf_bytes[0];
            }
#endif
        }
        else
        {
#ifdef CUVS_TEST_HOOKS
            if (fixture_bf)
                cuvs_bf_free(fixture_bf, target_gpu);
#endif
            if (page_cpu_hnsw)
                cuvs_hnsw_free(page_cpu_hnsw);
            cuvs_cagra_free(new_handle, target_gpu);
        }
        if (page_status == 0 && (page_build->flags & CUVS_PAGE_BUILD_DEFER_LEGACY))
            ++g_page_deferral_epoch;
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (page_status == 0 && entry == NULL)
            page_sweep_lost_locked(page_build->system_identifier, cmd->db_oid, cmd->index_oid,
                               page_build->index_nonce);
#endif
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        if (page_status != 0)
        {
            send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED, "could not persist page-format graph");
            return;
        }
        if (entry == NULL)
            LOG_WARN("pg_cuvs_server: page-format graph %u/%u persisted without a resident entry\n",
                     cmd->db_oid, cmd->index_oid);
        reply.status = CUVS_STATUS_OK;
        send_page_build_reply(client_fd, &reply, page_graph_nonce);
        return;
    }

    uint64_t *new_tids = malloc(tid_bytes);
    if (!new_tids)
    {
        cuvs_cagra_free(new_handle, target_gpu);
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "malloc tids failed");
        return;
    }
    memcpy(new_tids, tids_in, tid_bytes);

    /* --- Disk persistence: tmp -> rename pattern --- */
    const char *save_dir = (index_dir[0] != '\0') ? index_dir : g_index_dir;
    mkdir(save_dir, 0700);
    ExtraSearchRoot root = {.fd = -1};
    const char *io_dir = extra_search_build_dir(cmd, save_dir, &root);

    /* Phase 3L: persist the raw vector matrix as a `.vectors` sidecar for GPU
     * brute-force search, written from `vecs` (the shm payload) while it is
     * still mapped — munmap follows. Best-effort: a write failure leaves
     * brute_force unavailable for this index but never fails the CAGRA build.
     * The generation token (this build's .tids body_crc32) lets the daemon
     * reject a stale sidecar after a torn build. Renamed at the commit point. */
    uint32_t tids_gen = cuvs_crc32(new_tids, (size_t)cmd->n_vecs * sizeof(uint64_t));
    char vecs_final[512], vecs_tmp[576];
    int  vectors_committed = 0;
    vectors_file_path(vecs_final, sizeof(vecs_final), io_dir, cmd->db_oid, cmd->index_oid);
    snprintf(vecs_tmp, sizeof(vecs_tmp), "%s.tmp", vecs_final);
    {
        FILE *vf = fopen(vecs_tmp, "wb");
        int vok = (vf != NULL);
        if (vok) fchmod_sidecar(vf, vecs_tmp);
        if (vok && cuvs_vectors_write(vf, cmd->n_vecs, cmd->dim, cmd->metric, tids_gen, vecs) != 0)
            vok = 0;
        if (vok && fflush(vf) != 0) vok = 0;
        if (vok && fsync(fileno(vf)) != 0) vok = 0;
        if (vf && fclose(vf) != 0) vok = 0;
        if (vok) {
            vectors_committed = 1;   /* tmp ready; renamed at the commit point */
        } else {
            if (vf) unlink(vecs_tmp);
            LOG_WARN("[handle_build] .vectors sidecar not written for %u/%u; "
                     "brute_force unavailable until REINDEX\n",
                     cmd->db_oid, cmd->index_oid);
        }
    }
    munmap(mem, total);

    /* ADR-059: the persist/commit/registry/reply sequence is shared with the
     * multi-partial build path (handle_build_multi). */
    finish_build_commit(client_fd, cmd, save_dir, root.fd >= 0 ? &root : NULL, new_handle, new_tids,
                        target_gpu, final, vectors_committed, vecs_tmp, vecs_final,
                        tids_gen, NULL, -1, NULL);
    if (root.fd >= 0)
        close(root.fd);
}

/* Direct .cagra check (PG_CUVS_DIRECT_CAGRA_VERIFY=1): serialize the same index
 * with cuvs_cagra_serialize to "<direct>.ref", compare the two files byte for
 * byte and log the result. Returns 1 when they are equal, 0 when they differ,
 * -1 when the comparison could not be made. The .ref file is always removed;
 * the caller commits the direct file only on 1. Otherwise the caller deletes
 * the direct file and serializes with cuVS again for the committed file, so a
 * mismatch runs cuvs_cagra_serialize twice under g_index_mutex, and a failed
 * reference serialize is retried once with the same input. This is a
 * diagnostic mode, off by default. */
static int
cagra_direct_verify(CuvsCagraIndex handle, const char *direct_path, int target_gpu)
{
    char ref_path[640];
    snprintf(ref_path, sizeof(ref_path), "%s.ref", direct_path);
    if (cuvs_cagra_serialize(handle, ref_path, target_gpu) != 0)
    {
        LOG_WARN("[build] direct_cagra_verify: reference serialize failed\n");
        unlink(ref_path);
        return -1;
    }
    struct stat sta, stb;
    FILE *fa = fopen(direct_path, "rb");
    FILE *fb = fopen(ref_path, "rb");
    int  io_ok = fa && fb && stat(direct_path, &sta) == 0 && stat(ref_path, &stb) == 0;
    long long first_diff = -1;
    long long size_a = io_ok ? (long long)sta.st_size : 0;
    long long size_b = io_ok ? (long long)stb.st_size : 0;
    if (io_ok)
    {
        static unsigned char ba[1 << 20], bb[1 << 20];   /* under g_index_mutex: one caller */
        long long common = size_a < size_b ? size_a : size_b;
        for (long long pos = 0; pos < common && io_ok && first_diff < 0; )
        {
            size_t n = (common - pos) < (long long)sizeof(ba) ? (size_t)(common - pos)
                                                              : sizeof(ba);
            if (fread(ba, 1, n, fa) != n || fread(bb, 1, n, fb) != n)
            {
                io_ok = 0;
                break;
            }
            for (size_t i = 0; i < n; i++)
                if (ba[i] != bb[i]) { first_diff = pos + (long long)i; break; }
            pos += (long long)n;
        }
        if (io_ok && first_diff < 0 && size_a != size_b)
            first_diff = common;   /* one file is a prefix of the other */
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    unlink(ref_path);
    if (!io_ok)
    {
        LOG_WARN("[build] direct_cagra_verify: could not read the files\n");
        return -1;
    }
    LOG_INFO("[build] direct_cagra_verify equal=%d first_diff=%lld size=%lld/%lld\n",
             first_diff < 0, first_diff, size_a, size_b);
    return first_diff < 0 ? 1 : 0;
}

typedef struct CagraBuildBackup {
    char dir[576];
    char tids[592], graph[592], vectors[592];
    bool had_tids, had_graph, had_vectors;
} CagraBuildBackup;

static bool
backup_cagra_file(const char *path, const char *backup, bool *present)
{
    if (linkat(AT_FDCWD, path, AT_FDCWD, backup, 0) == 0)
    {
        *present = true;
        return true;
    }
    /* A missing prior final needs no backup. Preserve symlink entries as
     * entries, including dangling links, rather than following targets. */
    struct stat st;
    return errno == ENOENT && lstat(path, &st) < 0 && errno == ENOENT;
}

static bool
backup_cagra_base(const char *dir, const char *tids, const char *graph,
                  const char *vectors, CagraBuildBackup *backup)
{
    snprintf(backup->dir, sizeof(backup->dir), "%s/.cagra-build-XXXXXX", dir);
    if (!mkdtemp(backup->dir))
    {
        backup->dir[0] = '\0';
        return false;
    }
    snprintf(backup->tids, sizeof(backup->tids), "%s/tids", backup->dir);
    snprintf(backup->graph, sizeof(backup->graph), "%s/graph", backup->dir);
    snprintf(backup->vectors, sizeof(backup->vectors), "%s/vectors", backup->dir);
    return backup_cagra_file(tids, backup->tids, &backup->had_tids) &&
           backup_cagra_file(graph, backup->graph, &backup->had_graph) &&
           backup_cagra_file(vectors, backup->vectors, &backup->had_vectors);
}

static void
discard_cagra_build_backup(const CagraBuildBackup *backup)
{
    if (!backup->dir[0])
        return;
    if (backup->had_tids)
        unlink(backup->tids);
    if (backup->had_graph)
        unlink(backup->graph);
    if (backup->had_vectors)
        unlink(backup->vectors);
    if (rmdir(backup->dir) != 0)
        LOG_WARN("[handle_build] cannot remove backup directory %s: %s\n",
                 backup->dir, strerror(errno));
}

static bool
restore_cagra_file(const char *path, const char *backup, bool had_prior)
{
    int rc = had_prior ? rename(backup, path) : unlink(path);

    if (rc == 0 || (!had_prior && errno == ENOENT))
        return true;
    LOG_ERROR("[handle_build] cannot restore %s: %s\n", path, strerror(errno));
    return false;
}

/* Persist a freshly built CAGRA index (tmp+rename), swap it into the registry,
 * and reply OK — the durable commit tail shared by the single-corpus and ADR-059
 * multi-partial build paths. On entry the caller holds g_index_mutex, has built
 * new_handle, assembled the contiguous new_tids, and staged the .vectors sidecar
 * (vectors_committed + vecs_tmp/vecs_final). If root is present, the caller
 * has staged all its temporaries under root->path and keeps the FD open
 * through this call. save_dir remains the logical path. This releases
 * g_index_mutex.
 *
 * pre_cagra_tmp/pre_cagra_fd/pre_layout (NULL/-1/NULL = none) are a
 * .cagra temp file whose dataset body the caller already wrote at the layout's
 * offset. This function takes the fd (closes it on every path), writes the
 * rest with cuvs_cagra_write_prefix and, on success, commits that file as the
 * index; on a shape mismatch or an error, or when PG_CUVS_DIRECT_CAGRA_VERIFY=1
 * does not confirm the file, it deletes it and serializes with
 * cuvs_cagra_serialize as before. On failure the temp file is deleted. */
/* A BUILD owner that cancelled or disappeared must not receive a late
 * publication. The backend never writes after its request, so readable/EOF,
 * HUP or ERR means the owner is gone; no input means it is still waiting. */
static int
build_owner_connected(int fd)
{
    for (;;)
    {
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        int pr = poll(&pfd, 1, 0);
        if (pr < 0)
        {
            if (errno == EINTR)
                continue;
            return 0;
        }
        if (pr == 0)
            return 1;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
            return 0;
        if (pfd.revents & POLLIN)
        {
            char byte;
            ssize_t n = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
            if (n == 0)
                return 0;
            if (n > 0)
                return 1;
            if (errno == EINTR)
                continue;
            return errno == EAGAIN || errno == EWOULDBLOCK;
        }
        return 1;
    }
}

static bool
build_publish_allowed(int fd)
{
    const CuvsReplyHeader ready = {.status = CUVS_STATUS_BUILD_READY};
    uint64_t expires;

    if (!t_build_publish_approval)
        return build_owner_connected(fd);
#ifdef CUVS_TEST_HOOKS
    page_overlay_test_gate("CUVS_TEST_BUILD_BEFORE_APPROVAL_FIFO");
#endif
    if (send_all(fd, &ready, sizeof(ready)) != 0)
        return false;

    /* Bound the local approval exchange, which may hold the registry lock.
     * This is not a deadline for the build or for its terminal result. */
    expires = admission_mono_us() + UINT64_C(30000000);
    for (;;)
    {
        uint64_t now = admission_mono_us();
        struct pollfd peer = {.fd = fd, .events = POLLIN};
        unsigned char answer;
        int rc;
        ssize_t len;

        if (now >= expires)
            return false;
        rc = poll(&peer, 1, (int)((expires - now + 999) / 1000));
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0 || !(peer.revents & POLLIN))
            return false;
        len = recv(fd, &answer, sizeof(answer), MSG_DONTWAIT);
        if (len < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (len != (ssize_t) sizeof(answer) || answer != CUVS_BUILD_APPROVE_BYTE)
            return false;
#ifdef CUVS_TEST_HOOKS
        page_overlay_test_gate("CUVS_TEST_BUILD_AFTER_APPROVAL_FIFO");
#endif
        return true;
    }
}

static void
finish_build_commit(int client_fd, const CuvsCmdFrame *cmd, const char *save_dir,
                    const ExtraSearchRoot *root,
                    CuvsCagraIndex new_handle, uint64_t *new_tids, int target_gpu,
                    size_t needed, int vectors_committed, const char *vecs_tmp,
                    const char *vecs_final, uint32_t base_generation,
                    const char *pre_cagra_tmp, int pre_cagra_fd,
                    const CuvsCagraFileLayout *pre_layout)
{
    char idx_final[512],  idx_tmp[576];
    char tids_final[512], tids_tmp[576];
    char hnsw_path[512], hnsw_tmp[592] = "";
    int hnsw_rc = CUVS_HNSW_SERIALIZE_SKIPPED;
    const char *io_dir = root ? root->path : save_dir;
    const char *persist_error = "disk persistence failed";
    const ExtraSearchRoot *attested_root = NULL;
    int  cagra_fd = pre_cagra_fd;
    int  cagra_direct = 0;
    bool vectors_retired = false, tids_published = false, graph_published = false;
    CagraBuildBackup backup = {0};
    IndexEntry *previous = find_index(cmd->db_oid, cmd->index_oid);
    int previous_file_current = previous ? previous->file_current : 0;
    index_file_path(idx_final,  sizeof(idx_final),  io_dir, cmd->db_oid, cmd->index_oid);
    tids_file_path(tids_final,  sizeof(tids_final), io_dir, cmd->db_oid, cmd->index_oid);
    snprintf(idx_tmp,  sizeof(idx_tmp),  "%s.tmp", idx_final);
    snprintf(tids_tmp, sizeof(tids_tmp), "%s.tmp", tids_final);

#ifdef CUVS_TEST_HOOKS
    if (cuvs_fault("CUVS_FAULT_TIDS_WRITE")) {
        LOG_ERROR("[handle_build] fault injection: CUVS_FAULT_TIDS_WRITE\n");
        goto persist_fail;
    }
#endif
    if (write_tids_atomic(tids_tmp, cmd->n_vecs, cmd->dim, cmd->metric, new_tids) != 0)
        goto persist_fail;
    LOG_DEBUG("[handle_build] tids.tmp written + fsynced\n");

#ifdef CUVS_TEST_HOOKS
    if (cuvs_fault("CUVS_FAULT_SERIALIZE")) {
        LOG_ERROR("[handle_build] fault injection: CUVS_FAULT_SERIALIZE\n");
        goto persist_fail;
    }
#endif
    if (cagra_fd >= 0 && pre_layout && pre_cagra_tmp) {
        /* The dataset body is already on disk; write head + graph + middle
         * (and fsync) here. Anything but 0 leaves the pre-written file unused. */
        int prc = cuvs_cagra_write_prefix(new_handle, cagra_fd, pre_layout, target_gpu);
        close(cagra_fd);
        cagra_fd = -1;
        if (prc == 0) {
            cagra_direct = 1;
            snprintf(idx_tmp, sizeof(idx_tmp), "%s", pre_cagra_tmp);
            LOG_INFO("[build] direct_cagra=1\n");
            const char *vfy = getenv("PG_CUVS_DIRECT_CAGRA_VERIFY");
            if (vfy && strcmp(vfy, "1") == 0 &&
                cagra_direct_verify(new_handle, idx_tmp, target_gpu) != 1) {
                LOG_WARN("[build] direct_cagra_verify did not confirm the direct file; "
                         "serializing with cuVS instead\n");
                unlink(pre_cagra_tmp);
                cagra_direct = 0;
                snprintf(idx_tmp, sizeof(idx_tmp), "%s.tmp", idx_final);
            }
        } else {
            LOG_WARN("[build] direct_cagra=0 cuvs_cagra_write_prefix rc=%d; "
                     "serializing with cuVS instead\n", prc);
            unlink(pre_cagra_tmp);
        }
    }
    if (!cagra_direct) {
        LOG_DEBUG("[handle_build] cuvs_cagra_serialize(%s)...\n", idx_tmp);
        if (cuvs_cagra_serialize(new_handle, idx_tmp, target_gpu) != 0) {
            LOG_ERROR("[handle_build] cuvs_cagra_serialize FAILED (path=%s)\n", idx_tmp);
            goto persist_fail;
        }
    }
    chmod_sidecar(idx_tmp);
    /* the direct file was fsynced inside cuvs_cagra_write_prefix */
    if (!cagra_direct && fsync_path(idx_tmp) != 0) {
        LOG_ERROR("[handle_build] fsync %s failed errno=%d; aborting commit\n", idx_tmp, errno);
        goto persist_fail;
    }
    LOG_DEBUG("[handle_build] cagra.tmp written + fsynced\n");

#ifdef CUVS_TEST_HOOKS
    {
        const char *delay = getenv("CUVS_FAULT_BUILD_PUBLISH_DELAY_MS");
        if (delay)
            usleep((useconds_t)strtoul(delay, NULL, 10) * 1000u);
    }
#endif

    if (!build_publish_allowed(client_fd))
    {
        persist_error = "BUILD publication was not approved";
        LOG_WARN("[handle_build] %u/%u: %s\n", cmd->db_oid, cmd->index_oid, persist_error);
        goto persist_fail;
    }

    /* Retain the prior files for rollback without copying the corpus. */
#ifdef CUVS_TEST_HOOKS
    if (cuvs_fault("CUVS_FAULT_RENAME_TIDS")) {
        LOG_ERROR("[handle_build] fault injection: CUVS_FAULT_RENAME_TIDS\n");
        goto persist_fail;
    }
#endif
    if (!extra_search_build_root_matches(root, save_dir))
        goto root_changed;
    if (!backup_cagra_base(io_dir, tids_final, idx_final, vecs_final, &backup))
    {
        persist_error = "could not back up the prior CAGRA artifacts";
        LOG_WARN("[handle_build] %u/%u: %s: %s\n",
                 cmd->db_oid, cmd->index_oid, persist_error, strerror(errno));
        goto persist_fail;
    }
    if (!extra_search_build_root_matches(root, save_dir))
        goto root_changed;

    /* A rebuild can keep the same TID array while replacing its vectors.
     * Make the old .vectors name durably absent before publishing either
     * base file, so a restart can never pair it with the new graph. */
    if (previous)
        previous->extra_search_generation = 0;
    if (unlink(vecs_final) == 0)
        vectors_retired = true;
    else if (errno != ENOENT)
    {
        persist_error = "could not retire the prior CAGRA vectors";
        goto persist_fail;
    }
    if (fsync_path(io_dir) != 0)
    {
        persist_error = "could not sync retirement of the prior CAGRA vectors";
        goto persist_fail;
    }

    if (rename(tids_tmp, tids_final) != 0) {
        LOG_ERROR("[handle_build] rename %s -> %s FAILED errno=%d (%s)\n",
                tids_tmp, tids_final, errno, strerror(errno));
        goto persist_fail;
    }
    tids_published = true;
    if (previous)
        previous->file_current = 0;    /* I-FC: the prior pair changed on disk */
    if (!extra_search_build_root_matches(root, save_dir))
        goto root_changed;
#ifdef CUVS_TEST_HOOKS
    if (cuvs_fault("CUVS_FAULT_RENAME_CAGRA")) {
        LOG_ERROR("[handle_build] fault injection: CUVS_FAULT_RENAME_CAGRA\n");
        goto persist_fail;
    }
#endif
    if (rename(idx_tmp, idx_final) != 0) {
        LOG_ERROR("[handle_build] rename %s -> %s FAILED errno=%d (%s); "
                  "recovering tids to avoid mismatch\n",
                idx_tmp, idx_final, errno, strerror(errno));
        goto persist_fail;
    }
    graph_published = true;
    /* The new base must be durable before its .vectors becomes visible. */
    if (fsync_path(io_dir) != 0)
    {
        persist_error = "could not sync the new CAGRA base";
        goto persist_fail;
    }
    if (!extra_search_build_root_matches(root, save_dir))
        goto root_changed;

    /* A temporary symlink can survive rename. Only attest regular files in
     * the held directory after both names have been published. */
    struct stat published;
    if (root && lstat(idx_final, &published) == 0 && S_ISREG(published.st_mode) &&
        lstat(tids_final, &published) == 0 && S_ISREG(published.st_mode))
        attested_root = root;

    /* The HNSW conversion can take time. For an anchored build, stage it
     * inside the private backup directory so the prior sidecar is still
     * available if the root changes before the final publication check. */
    if (cmd->use_cpu_hnsw)
    {
        hnsw_file_path(hnsw_path, sizeof(hnsw_path), io_dir, cmd->db_oid, cmd->index_oid);
        if (root)
        {
            snprintf(hnsw_tmp, sizeof(hnsw_tmp), "%s/staged.hnsw", backup.dir);
            hnsw_rc = cuvs_hnsw_serialize(new_handle, hnsw_tmp, target_gpu);
        }
    }

    IndexEntry *existing = find_index(cmd->db_oid, cmd->index_oid);
    int registry_full = 0;
    if (!existing)
    {
        g_cur_requester_idx = cmd->index_oid;
        if (g_n_indexes >= g_max_indexes)
        {
            if (!extra_search_build_root_matches(root, save_dir))
                goto root_changed;
            (void) make_slot(target_gpu, CUVS_RQ_BUILD_CAGRA);
        }
        registry_full = g_n_indexes >= g_max_indexes;
#ifdef CUVS_TEST_HOOKS
        registry_full |= cuvs_fault("CUVS_FAULT_REGISTRY_FULL");
#endif
    }

    /* Both a resident publish and the registry-full disk-only success
     * depend on this check. The prior base and vectors can still be restored. */
    if (!extra_search_build_root_matches(root, save_dir))
        goto root_changed;

    /* The new build supersedes the previous generation's extend journal. */
    {
        char xlog_path[512];
        if (existing)
            xlog_retire(existing);
        xlog_file_path(xlog_path, sizeof(xlog_path), g_index_dir, cmd->db_oid, cmd->index_oid);
        unlink(xlog_path);
    }
    /* and so does a compaction's absorbed mark, which named a .tids of the previous one */
    absorbed_unlink(cmd->db_oid, cmd->index_oid);
    /* Name the new pair (see save_index). Sharded, IVF-PQ and flat builds write no .pair. */
    pair_write(io_dir, cmd->db_oid, cmd->index_oid, cmd->n_vecs,
               cuvs_crc32(new_tids, (size_t) cmd->n_vecs * sizeof(uint64_t)));

    /* BF reads the daemon directory. A different spelling of the same
     * directory still publishes the vectors where BF can find them. */
    bool vectors_in_daemon_dir = same_dir(io_dir, g_index_dir);

    /* A failed or missing .vectors stage leaves BF unavailable for this
     * newly committed base. The old final name is already absent. */
    if (vectors_committed)
    {
        if (rename(vecs_tmp, vecs_final) != 0)
        {
            LOG_WARN("[handle_build] rename %s -> %s failed errno=%d; brute_force unavailable\n",
                     vecs_tmp, vecs_final, errno);
            unlink(vecs_tmp);
        }
        else if (fsync_path(io_dir) != 0)
            LOG_WARN("[handle_build] cannot sync %s after publishing vectors: %s\n",
                     io_dir, strerror(errno));
    }

    /* Retire old sidecars only after the publication check, in the pinned directory. */
    remove_other_kind_artifacts(io_dir, cmd->db_oid, cmd->index_oid, ART_REMOVED_BY_BUILD_CAGRA, 0);

    /* Phase 3I-1: write CPU HNSW fallback sidecar — only when the backend
     * requested it (cuvs.cpu_hnsw_fallback=on or a 3I import_hnsw flow).
     * Skipping this for CAGRA-only builds avoids ~30s of from_cagra() CPU
     * work that would never be used. */
    if (cmd->use_cpu_hnsw)
    {
        if (root)
        {
            if (hnsw_rc == CUVS_HNSW_SERIALIZE_OK && rename(hnsw_tmp, hnsw_path) != 0)
            {
                LOG_WARN("[handle_build] rename %s -> %s failed errno=%d\n",
                         hnsw_tmp, hnsw_path, errno);
                hnsw_rc = -1;
            }
            unlink(hnsw_tmp);
        }
        else
            hnsw_rc = cuvs_hnsw_serialize(new_handle, hnsw_path, target_gpu);
        if (hnsw_rc == CUVS_HNSW_SERIALIZE_SKIPPED)
            /* #106: no file was written — say so, so the log does not claim a
             * sidecar that a later cpu_hnsw search will fail to open. */
            LOG_WARN("[handle_build] no HNSW fallback sidecar for %u/%u: "
                     "fewer than %d vectors; cpu_hnsw searches will use GPU CAGRA\n",
                     cmd->db_oid, cmd->index_oid, CUVS_HNSW_MIN_ELEMENTS);
        else if (hnsw_rc != CUVS_HNSW_SERIALIZE_OK)
            LOG_WARN("[handle_build] HNSW fallback sidecar not saved for %u/%u\n",
                     cmd->db_oid, cmd->index_oid);
        else
        {
            chmod_sidecar(hnsw_path);
            if (bind_hnsw_source(io_dir, hnsw_path, tids_final, NULL) != 0)
                LOG_WARN("[handle_build] cannot bind HNSW fallback %u/%u to its source\n",
                         cmd->db_oid, cmd->index_oid);
            LOG_INFO("pg_cuvs_server: saved HNSW fallback %u/%u\n",
                     cmd->db_oid, cmd->index_oid);
        }
    }

    LOG_DEBUG("[handle_build] disk commit OK\n");

    /* --- Swap into registry --- */
    if (existing) {
        /* take the old build off as one unit before anything changes, so it is released on the device it lives on (the
         * device id changes just below) and nothing it cached (sharded graphs, main BF, reverse map, CPU HNSW, IVF-PQ) stays. */
        IndexEntry old_build;
        entry_detach(existing, &old_build);
        existing->gpu_device_id = (uint32_t)target_gpu;
        existing->dim         = cmd->dim;
        existing->metric      = cmd->metric;
        existing->n_vecs      = cmd->n_vecs;
        existing->handle      = new_handle;
        existing->tids        = new_tids;
        existing->vram_bytes  = needed;
        existing->last_search = time(NULL);
        existing->index_rfn = cmd->index_relfilenode;
        existing->heap_rfn = cmd->heap_relfilenode;
        existing->identity_legacy = 0;
        existing->valid       = 1;
        existing->stale       = 0;     /* rebuilt -> fresh */
        existing->stale_since = 0;
        /* The rebuilt base obsoletes the old delta cache (the backend unlinks .delta on a successful build), the old CPU HNSW (a new
         * sidecar was just written) and any IVF-PQ handle on the same slot: all of them went with old_build. */
        existing->last_search_mode = 0;
        reset_entry_stats(existing);   /* fresh index instance */
        existing->legacy_vectors_stale = !vectors_in_daemon_dir;
        existing->graph_degree = (int)cmd->graph_degree;  /* for extend/compact VRAM est */
        existing->n_extended = 0;      /* REINDEX resets the extend counter */
        /* I-FC (i): build saved its files first, but eviction saves/reloads
         * through g_index_dir only, so a per-index index_dir is never current. */
        existing->file_current = same_dir(save_dir, g_index_dir);
        extra_search_attest_directory(existing, attested_root);
        /* EXTEND journals the rows only when the files are where load_index reads them */
        if (same_dir(save_dir, g_index_dir))
            xlog_reset(existing, cmd->n_vecs,
                       cuvs_crc32(new_tids, (size_t) cmd->n_vecs * sizeof(uint64_t)));
        existing->compact_count++;     /* every rebuild counts as a compaction */
        existing->last_compact_at = time(NULL);
        build_rev_tid_map(existing);   /* rebuild map for new tids/n_vecs */
        entry_release(&old_build);     /* where the old code freed: at the swap, under the lock */
    } else {
        if (registry_full) {
            /* Registry full and the LRU couldn't be evicted (e.g. all entries
             * inflight on other GPUs). The artifacts are already durable on
             * disk, so DON'T roll back — free GPU resources and reply OK; the
             * first query reloads from disk (load_index evicts for a slot).
             * Mirrors build_sharded's defer-to-reload. I3 (v6 1.4 (g)): the
             * requester gets a NOTICE through notice_out instead of silence. */
            LOG_WARN("[handle_build] registry full; %u/%u persisted, will reload on demand\n",
                     cmd->db_oid, cmd->index_oid);
            cuvs_cagra_free(new_handle, target_gpu);
            free(new_tids);
            pthread_mutex_unlock(&g_index_mutex);
            CuvsReplyHeader hdr_ok = {0};
            hdr_ok.status = CUVS_STATUS_OK;
            snprintf(hdr_ok.notice_out, sizeof(hdr_ok.notice_out),
                     "pg_cuvs: the GPU index registry is full (%d slots); the index "
                     "was saved to disk and loads into GPU memory on its first query",
                     g_max_indexes);
            attach_build_notices(&hdr_ok);
            send_foreground_reply(client_fd, &hdr_ok);
            discard_cagra_build_backup(&backup);
            return;
        }
        IndexEntry *e = registry_new_slot();
        e->db_oid      = cmd->db_oid;
        e->index_oid   = cmd->index_oid;
        e->dim         = cmd->dim;
        e->metric      = cmd->metric;
        e->n_vecs      = cmd->n_vecs;
        e->handle      = new_handle;
        e->tids        = new_tids;
        e->vram_bytes  = needed;
        e->last_search = time(NULL);
        e->index_rfn = cmd->index_relfilenode;
        e->heap_rfn = cmd->heap_relfilenode;
        e->identity_legacy = 0;
        e->valid       = 1;
        e->stale       = 0;
        e->stale_since = 0;
        e->delta_idx = NULL; e->delta_rows = NULL; e->n_delta = 0;
        e->delta_generation = 0; e->delta_file = (DeltaFileStamp) {0}; e->delta_vram_bytes = 0;
        e->delta_tids_file = (DeltaFileStamp) {0};
        e->delta_n_indexed = 0; e->delta_revision = 0;
        /* Phase 3L: main BF cache starts empty; lazily built on a BF search. */
        e->main_bf_idx = NULL; e->main_bf_n = 0; e->main_bf_vram_bytes = 0;
        e->main_bf_mtime = 0; e->main_bf_generation = 0; e->bf_precision = 0;
        e->warmup_state = WARMUP_HOT;
        e->gpu_device_id = (uint32_t)target_gpu;
        e->shard_count = 0;     /* unsharded; slot may be reused post-eviction */
        e->shards      = NULL;
        e->hnsw_idx     = NULL;  /* Phase 3I-1: loaded lazily on first cpu_hnsw request */
        e->ivfpq_handle = NULL;  /* 3P: CAGRA build never sets an IVF-PQ handle */
        e->ivfpq_n_vecs = 0;
        e->ivfpq_vram_bytes = 0;
        e->last_search_mode = 0;
        e->n_extended        = 0;   /* slot may be reused; must not carry stale counter */
        e->compact_count     = 0;
        e->last_compact_at   = 0;
        e->rev_tids = NULL;  /* evicted slot may have stale freed ptr; NULL it */
        e->rev_item_ids = NULL;
        /* 3O: build the heapTID->item_id reverse map at build time (not only on
         * load). Without this a freshly-built resident index has no map, so 3O
         * prefilter and ADR-064 streaming BF silently fall back until a restart
         * or in-place REINDEX. e->tids/e->n_vecs are set above. This covers both
         * handle_build and handle_build_multi (both finalize through here). */
        build_rev_tid_map(e);
        reset_entry_stats(e);
        e->legacy_vectors_stale = !vectors_in_daemon_dir;
        e->graph_degree = (int)cmd->graph_degree;  /* for extend/compact VRAM est */
        e->file_current = same_dir(save_dir, g_index_dir);   /* I-FC (i), as above */
        extra_search_attest_directory(e, attested_root);
        if (same_dir(save_dir, g_index_dir))   /* the journal, as above */
            xlog_reset(e, cmd->n_vecs, cuvs_crc32(new_tids, (size_t) cmd->n_vecs * sizeof(uint64_t)));
    }

    pthread_mutex_unlock(&g_index_mutex);
    LOG_DEBUG("[handle_build] sending OK reply\n");

    LOG_INFO("pg_cuvs_server: built index %u/%u (%lld vecs, %zu MB VRAM)\n",
            cmd->db_oid, cmd->index_oid, (long long)cmd->n_vecs, needed / (1024*1024));

    CuvsReplyHeader hdr_ok = {0};
    hdr_ok.status = CUVS_STATUS_OK;
    attach_build_notices(&hdr_ok);
    send_foreground_reply(client_fd, &hdr_ok);
    discard_cagra_build_backup(&backup);

    /* Phase 3C: upload to GCS in a detached thread after replying OK.
     * CREATE INDEX has already returned; upload failure is non-fatal. */
    if (g_snapshot_uri[0] != '\0' && cmd->relfilenode != 0)
    {
        UploadThreadArgs *ua = malloc(sizeof(*ua));
        if (ua)
        {
            const char *upload_dir = save_dir;
            char pinned_dir[32];
            ua->artifact_dir_fd = -1;
            if (root)
            {
                ua->artifact_dir_fd = fcntl(root->fd, F_DUPFD_CLOEXEC, 0);
                if (ua->artifact_dir_fd < 0)
                {
                    LOG_WARN("objstore: cannot pin artifact directory for %u/%u\n",
                             cmd->db_oid, cmd->index_oid);
                    free(ua);
                    return;
                }
                snprintf(pinned_dir, sizeof(pinned_dir), "/proc/self/fd/%d", ua->artifact_dir_fd);
                upload_dir = pinned_dir;
            }
            strncpy(ua->snapshot_uri, g_snapshot_uri, sizeof(ua->snapshot_uri) - 1);
            strncpy(ua->cluster_id,   g_cluster_id,   sizeof(ua->cluster_id)   - 1);
            strncpy(ua->gcs_key_file, g_gcs_key_file, sizeof(ua->gcs_key_file) - 1);
            index_file_path(ua->cagra_path, sizeof(ua->cagra_path), upload_dir, cmd->db_oid, cmd->index_oid);
            tids_file_path(ua->tids_path, sizeof(ua->tids_path), upload_dir, cmd->db_oid, cmd->index_oid);
            ua->db_oid      = cmd->db_oid;
            ua->table_oid   = cmd->table_oid;
            ua->index_oid   = cmd->index_oid;
            ua->relfilenode = cmd->relfilenode;
            ua->metric      = cmd->metric;
            ua->dim         = cmd->dim;
            ua->vector_count = cmd->n_vecs;
            ua->base_generation = base_generation;

            pthread_t upload_tid;
            pthread_attr_t upload_attr;
            pthread_attr_init(&upload_attr);
            pthread_attr_setdetachstate(&upload_attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&upload_tid, &upload_attr, objstore_upload_thread, ua) != 0)
            {
                LOG_WARN("objstore: failed to spawn upload thread for %u/%u\n",
                         cmd->db_oid, cmd->index_oid);
                if (ua->artifact_dir_fd >= 0)
                    close(ua->artifact_dir_fd);
                free(ua);
            }
            pthread_attr_destroy(&upload_attr);
        }
    }
    return;

root_changed:
    persist_error = "index directory changed during CAGRA build publication";
    LOG_WARN("[handle_build] %u/%u: %s (tids_published=%d graph_published=%d)\n",
             cmd->db_oid, cmd->index_oid, persist_error, tids_published, graph_published);
    if (previous)
        previous->file_current = 0;
persist_fail:
    if (hnsw_tmp[0])
        unlink(hnsw_tmp);
    if (vectors_retired || tids_published || graph_published)
    {
        bool restored = true;
        if (tids_published && !restore_cagra_file(tids_final, backup.tids, backup.had_tids))
            restored = false;
        if (graph_published && !restore_cagra_file(idx_final, backup.graph, backup.had_graph))
            restored = false;
        /* Expose the prior vectors only once their own base is durable. */
        if (fsync_path(io_dir) != 0)
            restored = false;
        if (restored && vectors_retired &&
            (!restore_cagra_file(vecs_final, backup.vectors, backup.had_vectors) ||
             fsync_path(io_dir) != 0))
            restored = false;
        if (restored)
        {
            if (previous && extra_search_build_root_matches(root, save_dir))
                previous->file_current = previous_file_current;
            discard_cagra_build_backup(&backup);
        }
        else
        {
            persist_error = "CAGRA publication failed and prior artifacts need recovery";
            LOG_ERROR("[handle_build] %u/%u: %s; retained backups in %s\n",
                      cmd->db_oid, cmd->index_oid, persist_error, backup.dir);
        }
    }
    else
        discard_cagra_build_backup(&backup);
    /* Keep the existing resident handles and release the failed build. */
    if (cagra_fd >= 0)
        close(cagra_fd);                    /* pre-written file never reached the prefix step */
    if (pre_cagra_tmp)
        unlink(pre_cagra_tmp);
    unlink(idx_tmp);
    unlink(tids_tmp);
    unlink(vecs_tmp);
    cuvs_cagra_free(new_handle, target_gpu);
    free(new_tids);
    pthread_mutex_unlock(&g_index_mutex);
    send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED, persist_error);
}

/* The .vectors sidecar of a multi-partial build is written by a
 * per-build helper thread while the GPU build runs, so its crc, write and
 * fsync no longer run under g_index_mutex after the build.
 * The same thread then writes the dataset body of the .cagra temp file.
 * The partials are PROT_READ mappings the GPU build only reads, and they stay
 * mapped until the helper is joined, which happens right after
 * cuvs_cagra_build_multi returns and before any munmap or commit step. The
 * helper writes a per-build temp name (build_token) because it now runs
 * outside g_index_mutex, so two builds of the same index (a backend that died
 * and a REINDEX retry) must not share one temp file. */
typedef struct VecsWriteJob {
    FILE               *vf;
    const int64_t      *n_each;
    int                 n_parts;
    uint32_t            dim, metric, tids_gen;
    const float *const *part_vecs;
    const uint64_t     *new_tids;
    size_t              tid_bytes;
    int                 ok;
    /* When cagra_fd >= 0 the helper also writes the dataset body of
     * the .cagra temp file (partials in order, packed n*dim*4 bytes from
     * cagra_body_off) and fdatasyncs it. cagra_ok is separate from ok: the
     * .vectors sidecar and the direct .cagra fail independently. */
    int                 cagra_fd;
    uint64_t            cagra_body_off;
    int                 cagra_ok;
} VecsWriteJob;

/* pwrite the whole buffer (short writes and EINTR retried). 0 / -1. */
static int
pwrite_all(int fd, const void *buf, size_t len, uint64_t off)
{
    const char *p = (const char *)buf;
    while (len > 0)
    {
        ssize_t w = pwrite(fd, p, len, (off_t)off);
        if (w < 0)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (w == 0)
        {
            errno = ENOSPC;
            return -1;
        }
        p += w;
        len -= (size_t)w;
        off += (uint64_t)w;
    }
    return 0;
}

static void *
vecs_write_thread(void *arg)
{
    VecsWriteJob *j = (VecsWriteJob *)arg;
    int ok = (j->vf != NULL);

    /* generation token: crc of the .tids body (also returned to the caller) */
    j->tids_gen = cuvs_crc32(j->new_tids, j->tid_bytes);
    if (ok && cuvs_vectors_write_multi(j->vf, j->n_each, j->n_parts, j->dim, j->metric,
                                       j->tids_gen, j->part_vecs) != 0)
        ok = 0;
    if (ok && fflush(j->vf) != 0) ok = 0;
    if (ok && fsync(fileno(j->vf)) != 0) ok = 0;
    if (j->vf && fclose(j->vf) != 0) ok = 0;
    j->vf = NULL;
    j->ok = ok;

    /* Dataset body of the direct .cagra, straight from the partials. */
    if (j->cagra_fd >= 0)
    {
        int  cok = 1;
        uint64_t off = j->cagra_body_off;
        for (int i = 0; cok && i < j->n_parts; i++)
        {
            size_t len = (size_t)j->n_each[i] * j->dim * sizeof(float);
            if (len == 0)
                continue;
            if (pwrite_all(j->cagra_fd, j->part_vecs[i], len, off) != 0)
                cok = 0;
            off += len;
        }
        if (cok && fdatasync(j->cagra_fd) != 0)
            cok = 0;
        j->cagra_ok = cok;
    }
    return NULL;
}

/* Build token for every temp file one build writes: <pid>.<epoch>.<seq>.
 * The epoch is the time (in seconds) the token source was first used in this
 * daemon, so a restarted daemon that reuses the pid and restarts seq at 1
 * does not collide with a previous daemon's leftover temp files unless it
 * started within the same second; it then truncates the dead daemon's file.
 * The token has no host part: two daemons sharing one index directory over a
 * network file system collide in the same case. */
static uint64_t       g_build_token_seq = 0;
static time_t         g_build_token_epoch;
static pthread_once_t g_build_token_once = PTHREAD_ONCE_INIT;

static void
build_token_init(void)
{
    g_build_token_epoch = time(NULL);
}

static void
build_token(char *out, size_t outlen)
{
    pthread_once(&g_build_token_once, build_token_init);
    snprintf(out, outlen, "%d.%lld.%llu", (int)getpid(), (long long)g_build_token_epoch,
             (unsigned long long)__atomic_add_fetch(&g_build_token_seq, 1, __ATOMIC_RELAXED));
}

/* ----------------------------------------------------------------
 * ADR-059: multi-partial CAGRA build.
 *
 * The parallel-build leader hands off N worker named-shm partials (each
 * [vectors][tids] for its scanned share) instead of one merged corpus. We mmap
 * each partial and, for the common single-shard case, build via
 * cuvs_cagra_build_multi — streaming each partial straight to the GPU with no
 * host-side corpus copy (eliminating the leader merge that capped ADR-058). The
 * global TID array (small) is assembled host-side for persistence; the .vectors
 * sidecar is streamed from the partials. Multi-shard falls back to a contiguous
 * host assembly + build_sharded. The leader owns the partials' lifetime and
 * unlinks them after we reply.
 * ---------------------------------------------------------------- */
static void
handle_build_multi(int client_fd, const CuvsCmdFrame *cmd, const char *index_dir)
{
    clear_build_notices();
    uint32_t       n_parts   = cmd->n_partials;
    CuvsPartialDesc *descs    = NULL;
    const float  **part_vecs  = NULL;
    int64_t       *n_each     = NULL;
    void         **maps       = NULL;
    size_t        *map_lens   = NULL;
    uint64_t      *new_tids   = NULL;
    int            nmapped    = 0;
    int64_t        total      = cmd->n_vecs;
    size_t         per_vec    = (size_t)cmd->dim * sizeof(float);
    size_t         vec_bytes  = (size_t)total * per_vec;
    size_t         tid_bytes  = (size_t)total * sizeof(uint64_t);
    const char    *err        = NULL;
    int            status     = CUVS_STATUS_ERROR;
    int            resolved_sc;
    const char    *save_dir;
    ExtraSearchRoot root = {.fd = -1};
    CuvsAdmissionFields rej;          /* I3: err_out of a rejection reply */
    int            rej_set    = 0;

    if (n_parts == 0 || n_parts > CUVS_BUILD_MAX_PARTIALS)
    {
        LOG_ERROR("[handle_build_multi] invalid n_partials=%u\n", n_parts);
        send_error(client_fd, "invalid n_partials");
        return;
    }
    if (total < 0 || rows_bytes_overflow((uint64_t) total, cmd->dim))
    {
        send_error(client_fd, "build_multi: the request's rows overflow a segment length");
        return;
    }

    descs     = malloc((size_t)n_parts * sizeof(*descs));
    part_vecs = malloc((size_t)n_parts * sizeof(*part_vecs));
    n_each    = malloc((size_t)n_parts * sizeof(*n_each));
    maps      = malloc((size_t)n_parts * sizeof(*maps));
    map_lens  = malloc((size_t)n_parts * sizeof(*map_lens));
    if (!descs || !part_vecs || !n_each || !maps || !map_lens)
    {
        err = "malloc (partial bookkeeping) failed";
        goto fail;
    }

    if (recv_all(client_fd, descs, (size_t)n_parts * sizeof(*descs)) < 0)
    {
        err = "recv partial descriptors failed";
        goto fail;
    }

    /* Validate the list before touching shm: name format + Σ n_vecs == corpus
     * size (so positional (vector,tid) pairing across partials is complete). */
    {
        int64_t sum = 0;
        for (uint32_t i = 0; i < n_parts; i++)
        {
            if (descs[i].n_vecs < 0)  { err = "negative partial n_vecs"; goto fail; }
            if (descs[i].n_vecs == 0) continue;
            if (strncmp(descs[i].shm_name, "/pg_cuvs_bld_", 13) != 0)
            {
                err = "partial shm name not /pg_cuvs_bld_*";
                goto fail;
            }
            sum += descs[i].n_vecs;
        }
        if (sum != total)
        {
            LOG_ERROR("[handle_build_multi] sum partial n_vecs %lld != total %lld\n",
                      (long long)sum, (long long)total);
            err = "partial n_vecs sum != corpus size";
            goto fail;
        }
    }

    /* mmap each non-empty partial (host) after verifying its exact size. */
    for (uint32_t i = 0; i < n_parts; i++)
    {
        size_t pvb, ptb, plen;
        int    pfd;
        struct stat st;
        void  *pm;

        if (descs[i].n_vecs == 0)
            continue;
        if (rows_bytes_overflow(descs[i].n_vecs, cmd->dim))
        {
            err = "build_multi: a partial's rows overflow a segment length";
            goto fail;
        }
        pvb  = (size_t)descs[i].n_vecs * per_vec;
        ptb  = (size_t)descs[i].n_vecs * sizeof(uint64_t);
        plen = pvb + ptb;

        pfd = shm_open(descs[i].shm_name, O_RDONLY, 0);
        if (pfd < 0)              { err = "shm_open partial failed"; goto fail; }
        if (!shm_check_peer_owner(pfd, g_peer_uid)) { close(pfd); err = "shm owner mismatch (partial)"; goto fail; }   /* #87 finding 1 */
        if (fstat(pfd, &st) != 0) { close(pfd); err = "fstat partial failed"; goto fail; }
        if ((size_t)st.st_size != plen)
        {
            LOG_ERROR("[handle_build_multi] partial %s size %lld != expected %zu\n",
                      descs[i].shm_name, (long long)st.st_size, plen);
            close(pfd);
            err = "partial size mismatch";
            goto fail;
        }
        pm = shm_map_read(pfd, plen);
        close(pfd);
        if (pm == MAP_FAILED)     { err = "mmap partial failed"; goto fail; }

        maps[nmapped]      = pm;
        map_lens[nmapped]  = plen;
        part_vecs[nmapped] = (const float *)pm;
        n_each[nmapped]    = descs[i].n_vecs;
        nmapped++;
    }
    if (nmapped == 0)             { err = "no non-empty partials"; goto fail; }

    LOG_INFO("[handle_build_multi] %d partial(s), total=%lld dim=%u (direct multi-H2D)\n",
             nmapped, (long long)total, cmd->dim);

    /* Assemble the global TID array (small: total*8 bytes). */
    new_tids = malloc(tid_bytes);
    if (!new_tids)                { err = "malloc tids failed"; goto fail; }
    {
        size_t toff = 0;
        for (int j = 0; j < nmapped; j++)
        {
            size_t pvb = (size_t)n_each[j] * per_vec;
            size_t ptb = (size_t)n_each[j] * sizeof(uint64_t);
            memcpy((char *)new_tids + toff, (const char *)maps[j] + pvb, ptb);
            toff += ptb;
        }
    }

    /* Resolve shard count — identical policy to the single-corpus path. */
    resolved_sc = (int)cmd->shard_count;
    if (cmd->shard_count == 0)
    {
        size_t budget = 0;
        int ng = n_usable_gpus();
        for (int i = 0; i < ng; i++)
        {
            size_t b = g_max_vram_per_gpu[usable_gpu(i)];
            if (b > 0 && (budget == 0 || b < budget))
                budget = b;
        }
        resolved_sc = cuvs_auto_shard_count(total, (int)cmd->dim, budget, ng, CUVS_SHARDS_MAX);
        if (resolved_sc == 0)
        {
            admission_auto_shard_rejection(cmd, "multi", &rej);
            rej_set = 1;
            status = CUVS_STATUS_OOM_FALLBACK;
            err = "index too large for GPU VRAM even when fully sharded";
            goto fail;
        }
    }

    save_dir = (index_dir[0] != '\0') ? index_dir : g_index_dir;
    mkdir(save_dir, 0700);

    /* Multi-shard fallback: partials cross shard boundaries, so assemble a
     * contiguous [vecs][tids] corpus (anonymous mmap, released by build_sharded's
     * munmap) and reuse the existing sharded build. Rare large-index path. */
    if (resolved_sc >= 2)
    {
        size_t corpus_bytes = vec_bytes + tid_bytes;
        void  *mem = mmap(NULL, corpus_bytes, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        size_t voff = 0;
        if (mem == MAP_FAILED)    { err = "mmap merged corpus failed"; goto fail; }
        for (int j = 0; j < nmapped; j++)
        {
            size_t pvb = (size_t)n_each[j] * per_vec;
            memcpy((char *)mem + voff, maps[j], pvb);
            voff += pvb;
        }
        memcpy((char *)mem + vec_bytes, new_tids, tid_bytes);

        for (int j = 0; j < nmapped; j++)
            munmap(maps[j], map_lens[j]);    /* copied out; release partials */
        free(new_tids); new_tids = NULL;
        free(descs); free(part_vecs); free(n_each); free(maps); free(map_lens);

        build_sharded(client_fd, cmd, index_dir,
                      (const float *)mem,
                      (const uint64_t *)((char *)mem + vec_bytes),
                      corpus_bytes, mem, resolved_sc);
        return;   /* build_sharded owns the reply + munmap(mem) */
    }

    /* Single shard: direct multi-H2D — the ADR-059 win (no host corpus copy). */
    pthread_mutex_lock(&g_index_mutex);
    {
        size_t final  = estimate_vram_bytes(total, (int)cmd->dim, (int)cmd->graph_degree);
        /* ADR-091: one kNN choice for admission, logs and the build call. */
        uint32_t knn_algo = cagra_resolve_auto_knn(cmd->build_algo, total, (int)cmd->dim,
                                                   (int)cmd->intermediate_graph_degree, final);
        size_t needed = admission_needed_bytes(final, total, (int)cmd->dim, knn_algo);
        if (!page_wait_before_build_locked(client_fd, cmd, "BUILD_MULTI"))
        {
            pthread_mutex_unlock(&g_index_mutex);
            status = CUVS_STATUS_CANCELED;
            err = "build owner disconnected";
            goto fail;
        }
        int    target_gpu = pick_gpu_for_build(needed, CUVS_RQ_BUILD_CAGRA);
        CuvsCagraIndex new_handle;
        CuvsAdmissionFields oom_rej;
        uint32_t tids_gen;
        char vecs_final[512], vecs_tmp[576];
        int  vectors_committed = 0;
        int  build_oom, build_att;
        AdmitLine al = {.op = "BUILD", .path = "multi",
                        .algo = admission_algo_name(knn_algo), .knn = knn_algo, .gpu = target_gpu,
                        .db = cmd->db_oid, .idx = cmd->index_oid, .dim = cmd->dim,
                        .gd = cmd->graph_degree ? cmd->graph_degree : 64,
                        .igd = cmd->intermediate_graph_degree ? cmd->intermediate_graph_degree : 128,
                        .n = total, .final = final, .needed = needed,
                        .shape = cuvs_build_shape_class(total, cmd->dim, cmd->metric,
                                                        cmd->graph_degree,
                                                        cmd->intermediate_graph_degree,
                                                        knn_algo)};

        if (target_gpu < 0)
        {
            admission_fill(&rej, CUVS_ADMISSION_AR0, needed, -1);
            rej_set = 1;
            log_admit(&al, CUVS_ADMISSION_AR0);
            pthread_mutex_unlock(&g_index_mutex);
            status = CUVS_STATUS_OOM_FALLBACK;
            err = "index too large for any GPU VRAM budget";
            goto fail;
        }
        if (physical_build_check(target_gpu, "BUILD_MULTI", cmd, &rej))
        {
            rej_set = 1;
            pthread_mutex_unlock(&g_index_mutex);
            status = CUVS_STATUS_OOM_FALLBACK;
            err = "GPU physical memory pressure; retry later";
            goto fail;
        }
        al.pending_before = g_pending_rmm_build_vram[target_gpu];
        al.evictions_before = g_cache_evictions[target_gpu];
        uint64_t self_unloaded = 0;
        int admit_rc = admit_build_cagra(needed, target_gpu, cmd->db_oid,
                                         cmd->index_oid, &self_unloaded, &al);
        note_build_admission(cmd->db_oid, cmd->index_oid, needed, target_gpu,
                             admit_rc == 0, self_unloaded);
        if (admit_rc < 0)
        {
            admission_fill(&rej, (CuvsAdmissionReason)g_last_admit_reason,
                           needed, target_gpu);
            if (al.workspace_valid)
                admission_workspace_fields(&rej, &al.workspace);
            admission_pool_fields(&rej, &al, target_gpu);
            if (rej.reason == CUVS_ADMISSION_AR5)
                rej.s = cuvs_admission_mib(admission_same_resident(cmd->db_oid, cmd->index_oid, target_gpu));
        }
        if (admit_rc < 0)
        {
            rej_set = 1;
            log_admit(&al, rej.reason);
            pthread_mutex_unlock(&g_index_mutex);
            status = CUVS_STATUS_OOM_FALLBACK;
            err = "VRAM exhausted after eviction";
            goto fail;
        }
        admission_fill(&oom_rej, CUVS_ADMISSION_OOM, needed, target_gpu);

        /* ADR-070 Bug #2: reserve VRAM, then release the lock for the multi-H2D
         * GPU build so concurrent searches/stats/drops aren't blocked. Partials
         * (part_vecs/maps) are per-request, so reading them unlocked is safe;
         * total_vram_used() counts g_pending_build_vram during the window. */
        log_build_begin(&al);
    reserve_build_vram(needed, target_gpu);
        /* I4: the active policy is passed only here and in handle_build. */
        uint32_t lw_policy = g_cagra_build_overflow;
        uint64_t lw_ub = al.workspace.lw_ub;
        CuvsLwBuildStats lw_stats;
        char lw_notice[CUVS_ADMISSION_ERR_OUT_BYTES];
        lw_pending_reserve(lw_ub, target_gpu);
        int build_slot = build_status_register(&al, lw_policy, lw_ub);   /* I3-E */
        lw_warn_shape(total, cmd->dim, (int)cmd->intermediate_graph_degree,
                      cmd->db_oid, cmd->index_oid);
        log_admit(&al, CUVS_ADMISSION_NONE);
        pthread_mutex_unlock(&g_index_mutex);

        /* Stage both temporaries under the directory used by the commit. */
        const char *io_dir = extra_search_build_dir(cmd, save_dir, &root);
        VecsWriteJob vjob;
        pthread_t    vth;
        int          vth_started = 0;
        memset(&vjob, 0, sizeof(vjob));
        vectors_file_path(vecs_final, sizeof(vecs_final), io_dir, cmd->db_oid, cmd->index_oid);
        char btok[64];
        build_token(btok, sizeof(btok));   /* one token for every temp file of this build */
        /* A truncated temp name could collide with another build's, so a
         * name that does not fit means no sidecar (as if fopen had failed),
         * and an empty name so the later unlink(vecs_tmp) touches nothing. */
        if ((size_t)snprintf(vecs_tmp, sizeof(vecs_tmp), "%s.%s.tmp", vecs_final, btok)
            >= sizeof(vecs_tmp))
        {
            LOG_WARN("[handle_build_multi] .vectors temp name too long for %u/%u\n",
                     cmd->db_oid, cmd->index_oid);
            vecs_tmp[0] = '\0';
            vjob.vf = NULL;
        }
        else
            vjob.vf = fopen(vecs_tmp, "wb");
        if (vjob.vf)
            fchmod_sidecar(vjob.vf, vecs_tmp);

        /* Stage the dataset body of the .cagra too (most of the file),
         * at its offset in a pre-sized temp file. The layout is a pure host
         * computation; any failure here only turns the direct write off and
         * finish_build_commit serializes with cuVS as before. */
        CuvsCagraFileLayout cagra_layout;
        char cagra_tmp[576];
        int  cagra_fd = -1;
        memset(&cagra_layout, 0, sizeof(cagra_layout));
        cagra_tmp[0] = '\0';
        {
            const char *dc = getenv("PG_CUVS_DIRECT_CAGRA");
            if (dc && strcmp(dc, "0") == 0)
                LOG_INFO("[build] direct_cagra=0 (PG_CUVS_DIRECT_CAGRA=0)\n");
            else if (cuvs_cagra_file_layout(total, (int)cmd->dim, (int)cmd->graph_degree,
                                            cmd->metric, &cagra_layout) != 0)
                LOG_INFO("[build] direct_cagra=0 (no .cagra layout for this build)\n");
            else
            {
                char cagra_final[512];
                index_file_path(cagra_final, sizeof(cagra_final), io_dir,
                                cmd->db_oid, cmd->index_oid);
                if ((size_t)snprintf(cagra_tmp, sizeof(cagra_tmp), "%s.%s.tmp", cagra_final, btok)
                    >= sizeof(cagra_tmp))
                {
                    LOG_INFO("[build] direct_cagra=0 (temp name too long)\n");
                    cagra_tmp[0] = '\0';
                }
                else
                    cagra_fd = open(cagra_tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                if (cagra_tmp[0] == '\0')
                    ;   /* direct write off, logged above */
                else if (cagra_fd < 0)
                    LOG_WARN("[build] direct_cagra=0 (open %s failed errno=%d)\n",
                             cagra_tmp, errno);
                else if (fchmod(cagra_fd, 0644) != 0)
                    LOG_WARN("[build] fchmod(%s, 0644) failed errno=%d\n", cagra_tmp, errno);
                if (cagra_fd >= 0 &&
                    ftruncate(cagra_fd, (off_t)cagra_layout.total_bytes) != 0)
                {
                    LOG_WARN("[build] direct_cagra=0 (ftruncate %s failed errno=%d)\n",
                             cagra_tmp, errno);
                    close(cagra_fd);
                    cagra_fd = -1;
                    unlink(cagra_tmp);
                }
            }
        }
        vjob.cagra_fd = cagra_fd;
        vjob.cagra_body_off = cagra_fd >= 0 ? cagra_layout.dataset_body_off : 0;
        vjob.n_each = n_each;
        vjob.n_parts = nmapped;
        vjob.dim = cmd->dim;
        vjob.metric = cmd->metric;
        vjob.new_tids = new_tids;
        vjob.tid_bytes = tid_bytes;
        vjob.part_vecs = part_vecs;
        if (pthread_create(&vth, NULL, vecs_write_thread, &vjob) == 0)
            vth_started = 1;
        else
            vecs_write_thread(&vjob);   /* no thread: write inline, before the GPU build */

        al.build_started_us = admission_mono_us();
        new_handle = cuvs_cagra_build_multi(part_vecs, n_each, nmapped, total,
                                            (int)cmd->dim, cmd->metric,
                                            (int)cmd->graph_degree,
                                            (int)cmd->intermediate_graph_degree,
                                            knn_algo, target_gpu, lw_policy, &lw_stats);
    al.build_finished_us = admission_mono_us();
        /* Join before relocking and before any path below can munmap the
         * partials the helper reads. The join also waits when the GPU build
         * failed: the helper first finishes writing and syncing its temp
         * files, so a failed build deletes them, releases its VRAM reservation
         * and replies only after that. */
        if (vth_started)
            pthread_join(vth, NULL);
        tids_gen = vjob.tids_gen;
        /* ADR-086 (I3): no evict-to-fit; an OOM after admission is a failure. */
        build_oom = !new_handle && cuvs_last_build_was_oom();
        build_att = !new_handle && !build_oom && cuvs_last_build_attach_failed();
        if (!new_handle)
            unlink(vecs_tmp);   /* the staged sidecar belongs to a build that failed */
        if (cagra_fd >= 0 && (!new_handle || !vjob.cagra_ok))
        {
            if (new_handle)
                LOG_WARN("[build] direct_cagra=0 (dataset body write failed); "
                         "serializing with cuVS instead\n");
            close(cagra_fd);        /* nothing usable: a failed build, or a failed helper write */
            cagra_fd = -1;
            unlink(cagra_tmp);
        }

        /* Reacquire for the durable-commit + registry tail (finish_build_commit
         * expects the lock held). Release the reservation: on success the registry
         * entry carries vram_bytes; on failure the VRAM is freed. */
        pthread_mutex_lock(&g_index_mutex);
        log_build_end(&al, &lw_stats, new_handle != NULL && !build_att,
                      new_handle ? "built" : build_oom ? "oom" : build_att ? "att" : "failed");
        if (!new_handle)
            note_self_replace_failure(cmd->index_oid, self_unloaded);
        release_build_vram(needed, target_gpu);
        lw_pending_release(lw_ub, target_gpu);
        build_status_unregister(build_slot);   /* I3-E */
        (void)lw_build_finish("build_multi", target_gpu, cmd->db_oid, cmd->index_oid, lw_policy,
                              lw_ub, &lw_stats, lw_notice, sizeof(lw_notice));
        log_release("BUILD", target_gpu, cmd->db_oid, cmd->index_oid, needed,
                    new_handle ? "built" : build_oom ? "oom" : build_att ? "att" : "failed");

        if (build_att)
        {
            cuvs_set_inject_build_oom(0);
            admission_fill(&rej, CUVS_ADMISSION_ATT, needed, target_gpu);   /* under the mutex */
            pthread_mutex_unlock(&g_index_mutex);
            rej_set = 1;
            status = CUVS_STATUS_OOM_FALLBACK;
            err = "dataset not attached to the CAGRA index";
            goto fail;
        }
        if (!new_handle && build_oom)
        {
            log_build_oom("BUILD", target_gpu, cmd->db_oid, cmd->index_oid, needed);
            cuvs_set_inject_build_oom(0);   /* #82: see handle_build */
            pthread_mutex_unlock(&g_index_mutex);
            rej = oom_rej;
            rej_set = 1;
            status = CUVS_STATUS_OOM_FALLBACK;
            err = "GPU memory exhausted during build; no index evicted";
            goto fail;
        }
        if (!new_handle)
        {
            note_self_replace_failure(cmd->index_oid, self_unloaded);
            cuvs_set_inject_build_oom(0);   /* #82: see handle_build */
            pthread_mutex_unlock(&g_index_mutex);
            status = CUVS_STATUS_BUILD_FAILED;
            err = "cuvs_cagra_build_multi failed";
            goto fail;
        }

        /* .vectors sidecar streamed from the partials by the helper (written,
         * flushed and fsynced during the GPU build; joined above). */
        {
            if (vjob.ok)
                vectors_committed = 1;
            else
            {
                unlink(vecs_tmp);
                LOG_WARN("[handle_build_multi] .vectors sidecar not written for %u/%u; "
                         "brute_force unavailable until REINDEX\n",
                         cmd->db_oid, cmd->index_oid);
            }
        }

        /* Done with the partials; the GPU build holds its own device copy. */
        for (int j = 0; j < nmapped; j++)
            munmap(maps[j], map_lens[j]);
        free(descs); free(part_vecs); free(n_each); free(maps); free(map_lens);

        finish_build_commit(client_fd, cmd, save_dir, root.fd >= 0 ? &root : NULL, new_handle, new_tids,
                            target_gpu, final, vectors_committed, vecs_tmp, vecs_final,
                            tids_gen, cagra_fd >= 0 ? cagra_tmp : NULL, cagra_fd,
                            cagra_fd >= 0 ? &cagra_layout : NULL);
        if (root.fd >= 0)
            close(root.fd);
        return;   /* new_tids ownership passed to the registry */
    }

fail:
    if (root.fd >= 0)
        close(root.fd);
    for (int j = 0; j < nmapped; j++)
        munmap(maps[j], map_lens[j]);
    free(new_tids);
    free(descs); free(part_vecs); free(n_each); free(maps); free(map_lens);
    if (rej_set)
        send_admission_reject(client_fd, status, err ? err : "multi-partial build failed",
                              &rej);
    else if (status == CUVS_STATUS_ERROR)
        send_error(client_fd, err ? err : "multi-partial build failed");
    else
        send_error_code(client_fd, status, err ? err : "multi-partial build failed");
}

static void
fill_search_stats(CuvsIndexStats *s, const SearchStats *st)
{
    s->last_status      = st->last_status;
    s->search_count     = st->search_count;
    s->error_count      = st->error_count;
    s->total_latency_us = st->total_latency_us;
    s->p50_us = cuvs_lat_percentile(st->lat_buckets, CUVS_LAT_BUCKETS, 0.50);
    s->p95_us = cuvs_lat_percentile(st->lat_buckets, CUVS_LAT_BUCKETS, 0.95);
    s->p99_us = cuvs_lat_percentile(st->lat_buckets, CUVS_LAT_BUCKETS, 0.99);
    strncpy(s->last_error, st->last_error, sizeof(s->last_error) - 1);
}

/* One row per page index: its registered graph used or registered most
 * recently. A rolled-back REINDEX leaves another incarnation registered
 * under the same OID until eviction. Caller holds g_index_mutex. */
static bool
page_graph_reported_locked(const PageCagraGraph *page)
{
    uint64_t age = page->last_use ? page->last_use : page->registered_order;

    for (const PageCagraGraph *p = g_page_graphs; p; p = p->next)
        if (p != page && p->db_oid == page->db_oid && p->index_oid == page->index_oid &&
            (p->last_use ? p->last_use : p->registered_order) > age)
            return false;
    return true;
}

/* ----------------------------------------------------------------
 * Handle STATS command (CUVS_OP_STATUS)
 *
 * Returns per-index search statistics for the requesting database. The
 * daemon is the source of truth: counters are cross-backend and survive
 * individual PG sessions (but reset on index rebuild/reload). With
 * cmd->index_oid == 0, every resident index in cmd->db_oid is returned;
 * otherwise just that one. Reply is the standard header (n_results = count)
 * followed by n_results × CuvsIndexStats: legacy rows, cold rows, then one
 * page_format row per page-format index.
 * ---------------------------------------------------------------- */
static void
handle_stats(int client_fd, const CuvsCmdFrame *cmd)
{
    pthread_mutex_lock(&g_index_mutex);

    /* Bounded by g_max_indexes plus the page graphs; gather under the lock,
     * send after unlocking. Heap-allocated — g_max_indexes can be large, so
     * never a stack VLA. */
    uint32_t capacity = (uint32_t)g_max_indexes + (uint32_t)g_n_page_graphs;
    CuvsIndexStats *stats = malloc((size_t)capacity * sizeof(CuvsIndexStats));
    uint32_t n = 0;

    if (!stats)
    {
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_OK;   /* empty stats, not an error */
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    for (int i = 0; i < g_n_indexes && n < (uint32_t)g_max_indexes; i++)
    {
        IndexEntry *e = &g_indexes[i];
        if (!e->valid)
            continue;
        if (e->db_oid != cmd->db_oid)
            continue;
        if (cmd->index_oid != 0 && e->index_oid != cmd->index_oid)
            continue;

        CuvsIndexStats *s = &stats[n++];
        memset(s, 0, sizeof(*s));
        s->db_oid           = e->db_oid;
        s->index_oid        = e->index_oid;
        s->dim              = e->dim;
        s->metric           = e->metric;
        s->n_vecs           = e->n_vecs;
        if (e->shard_count >= 2)
        {
            uint64_t vb = 0;
            for (int s2 = 0; s2 < e->shard_count; s2++)
                vb += e->shards[s2].vram_bytes;
            s->vram_bytes = vb;     /* logical index VRAM = sum of shards */
        }
        else
            s->vram_bytes = e->vram_bytes;
        s->resident         = 1;
        fill_search_stats(s, &e->stats);
        s->last_requested_k = e->last_requested_k;
        s->last_returned_k  = e->last_returned_k;
        s->last_search_at   = (int64_t)e->last_search;
        s->stale            = (uint32_t)e->stale;
        s->stale_since      = (int64_t)e->stale_since;
        s->delta_rows         = e->n_delta;
        s->delta_generation   = e->delta_generation;
        s->delta_vram_bytes   = e->delta_vram_bytes;
        s->delta_merged_count = e->delta_merged_count;
        s->delta_search_mode  = e->delta_cpu_last ? 1 : (e->delta_idx && e->n_delta > 0) ? 2 : 0;
        s->warmup_state       = (uint32_t)e->warmup_state;
        s->last_warmup_at     = (int64_t)e->last_warmup_at;       /* Phase 3D: retained post-hydration */
        s->warmup_duration_ms = e->warmup_duration_ms;
        s->download_count     = (uint32_t)e->download_count;
        s->cache_miss_count   = e->cache_miss_count;
        s->gpu_device_id      = e->gpu_device_id;   /* 0xFFFFFFFF when sharded */
        s->shard_count        = (uint32_t)e->shard_count;
        s->search_mode        = e->last_search_mode; /* Phase 3I-1 */
        s->bf_batch_count     = e->bf_batch_count;   /* Phase 3L-9 */
        s->cagra_batch_count  = e->cagra_batch_count; /* #160 */
        s->prefilter_fallback_count = e->prefilter_fallback_count; /* #133 */
        s->n_extended         = e->n_extended;
        s->compact_count      = e->compact_count;
        s->last_compact_at    = (int64_t)e->last_compact_at;
    }

    /* Phase 3D: also emit cold (not-yet-resident) entries so operators can
     * see warmup progress in pg_stat_gpu_search. */
    for (int i = 0; i < g_n_cold_indexes && n < (uint32_t)g_max_indexes; i++)
    {
        ColdIndexEntry *ce = &g_cold_indexes[i];
        if (!ce->valid)
            continue;
        if (ce->db_oid != cmd->db_oid)
            continue;
        if (cmd->index_oid != 0 && ce->index_oid != cmd->index_oid)
            continue;

        CuvsIndexStats *s = &stats[n++];
        memset(s, 0, sizeof(*s));
        s->db_oid             = ce->db_oid;
        s->index_oid          = ce->index_oid;
        s->resident           = 0;
        s->warmup_state       = (uint32_t)ce->warmup_state;
        s->last_warmup_at     = (int64_t)ce->last_warmup_at;
        s->warmup_duration_ms = ce->warmup_duration_ms;
        s->download_count     = (uint32_t)ce->download_count;
        s->cache_miss_count   = ce->cache_miss_count;
        s->gpu_device_id      = 0xFFFFFFFF;
        s->shard_count        = 0;   /* cold entries are reported unsharded */
    }

    /* Page-format graphs come after every legacy row. The extension shows
     * these rows for page indexes and ignores legacy rows under their OIDs. */
    for (const PageCagraGraph *page = g_page_graphs; page && n < capacity; page = page->next)
    {
        if (page->fold_retired || page->db_oid != cmd->db_oid)
            continue;
        if (cmd->index_oid != 0 && page->index_oid != cmd->index_oid)
            continue;
        if (!page_graph_reported_locked(page))
            continue;

        CuvsIndexStats *s = &stats[n++];
        memset(s, 0, sizeof(*s));
        s->db_oid           = page->db_oid;
        s->index_oid        = page->index_oid;
        s->dim              = page->dim;
        s->metric           = page->metric;
        s->n_vecs           = (int64_t)page->n_slots;   /* graph rows, dead slots included */
        s->vram_bytes       = page->bytes + page->bf_bytes[0] + page->bf_bytes[1];
        s->resident         = 1;
        fill_search_stats(s, &page->stats);
        s->last_requested_k = page->last_requested_k;
        s->last_returned_k  = page->last_returned_k;
        s->last_search_at   = (int64_t)page->last_search_at;
        s->warmup_state     = WARMUP_HOT;
        s->gpu_device_id    = (uint32_t)page->gpu;
        s->shard_count      = 1;
        s->search_mode      = page->last_search_mode;
        s->n_extended       = (int64_t)page->folded;   /* slots folded since the base graph */
        s->page_format      = 1;
    }

    pthread_mutex_unlock(&g_index_mutex);

    CuvsReplyHeader hdr = {0};
    hdr.status    = CUVS_STATUS_OK;
    hdr.n_results = n;
    send_all(client_fd, &hdr, sizeof(hdr));
    if (n > 0)
        send_all(client_fd, stats, (size_t)n * sizeof(CuvsIndexStats));
    free(stats);
}

/* ----------------------------------------------------------------
 * Handle MARK_STALE command (CUVS_OP_MARK_STALE)
 *
 * A backend write hook (aminsert/ambulkdelete) flags an index stale after a
 * heap write. We set the in-memory flag AND touch a .stale sidecar so the
 * staleness survives a daemon restart. Idempotent.
 * ---------------------------------------------------------------- */
static void
handle_mark_stale(int client_fd, const CuvsCmdFrame *cmd)
{
    char stale_path[512];
    time_t now = time(NULL);

    pthread_mutex_lock(&g_index_mutex);

    IndexEntry *e = find_index(cmd->db_oid, cmd->index_oid);
    if (e && !e->stale)
    {
        e->extra_search_generation = 0;
        e->stale = 1;
        e->stale_since = now;
    }

    /* Persist the marker even if the index is not currently resident, so a
     * later load_index picks it up. */
    stale_file_path(stale_path, sizeof(stale_path), g_index_dir,
                    cmd->db_oid, cmd->index_oid);
    int fd = open(stale_path, O_WRONLY | O_CREAT, 0600);
    if (fd >= 0)
        close(fd);

    pthread_mutex_unlock(&g_index_mutex);

    CuvsReplyHeader hdr = {0};
    hdr.status = CUVS_STATUS_OK;
    send_all(client_fd, &hdr, sizeof(hdr));
}

/* ----------------------------------------------------------------
 * Handle DROP_INDEX command (CUVS_OP_DROP_INDEX, Phase 3G.1)
 *
 * Fired by the backend's object_access_hook when a DROP INDEX commits. Free the
 * whole logical index from VRAM (sharded or not), remove it from the resident +
 * cold registries, and unlink ALL of its on-disk artifacts so a daemon restart
 * does not reload a dropped index as a zombie. DROP holds AccessExclusiveLock on
 * the index, so no search can be in-flight on it — safe to free under the mutex
 * (this is why sharded indexes need no inflight guard here; see ADR-022/023).
 * Idempotent: a missing index or missing files are not errors.
 * ---------------------------------------------------------------- */
/* DROP removes every file of the index in g_index_dir by its name prefix "<db>_<idx>." (.cagra, .tids, .shards, .sNNN.cagra,
 * .ivfpq, .vectors, .hnsw, .delta, .tombstone, .stale, .relfilenode and their .tmp files), instead of a list of extensions that had
 * to be kept in step with every new artifact. The trailing dot keeps "<db>_<idx>" from matching "<db>_<idx>0". Only regular files
 * and links are removed. Only DROP removes by prefix; a rebuild removes the artifacts of the other index kinds by name
 * (remove_other_kind_artifacts). A per-index index_dir (reloption) is not reached here. */
static void
drop_unlink_index_files(uint32_t db, uint32_t idx)
{
    char prefix[32];
    int  n = snprintf(prefix, sizeof(prefix), "%u_%u.", db, idx);
    DIR *dir = opendir(g_index_dir);
    if (!dir || n <= 0 || n >= (int)sizeof(prefix))
    {
        if (dir) closedir(dir);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL)
    {
        if (strncmp(ent->d_name, prefix, (size_t)n) != 0)
            continue;
        struct stat st;
        if (fstatat(dirfd(dir), ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            continue;
        if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode))
            (void) unlinkat(dirfd(dir), ent->d_name, 0);
    }
    closedir(dir);
}

static void
handle_reclaim_page_graphs(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageReclaimRequest request;
    CuvsReplyHeader reply = {.status = CUVS_STATUS_OK};

    if (recv_all(client_fd, &request, sizeof(request)) != 0)
        return;
    pthread_mutex_lock(&g_index_mutex);
    (void) reclaim_page_graphs_locked(request.system_identifier, cmd->db_oid, cmd->index_oid, request.index_nonce);
    pthread_mutex_unlock(&g_index_mutex);
    send_all(client_fd, &reply, sizeof(reply));
}

static void
handle_drop(int client_fd, const CuvsCmdFrame *cmd)
{
    uint32_t db  = cmd->db_oid;
    uint32_t idx = cmd->index_oid;
    char     root[CUVS_PAGE_INDEX_DIR_SIZE];
    const char *directory = g_index_dir;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    PageStorageScope *scope = NULL;
#endif

    if (cmd->op == CUVS_OP_DROP_PAGES_INDEX)
    {
        char requested[CUVS_PAGE_INDEX_DIR_SIZE];

        if (recv_all(client_fd, requested, sizeof(requested)) != 0)
            return;
        directory = resolve_page_root(requested, root) ? root : NULL;
    }

#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (cmd->op == CUVS_OP_DROP_PAGES_INDEX && directory)
    {
        scope = page_storage_get(db, idx);
        if (scope)
            pthread_mutex_lock(&scope->gate);
        else
            directory = NULL;
    }
#endif
    pthread_mutex_lock(&g_index_mutex);

#ifdef CUVS_CAGRA_FOLD_ENABLED
    page_storage_invalidate(db, idx);
#endif
    bool page_dropped = drop_page_graphs(db, idx);

    /* Free the resident entry (if any) and compact the registry. */
    IndexEntry *e = find_index(db, idx);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    /* A page DROP can inherit the legacy graph of the same OID. The
     * committed cleanup must outlive the socket, but that graph must stay
     * alive until its existing export releases the last in-flight reference. */
    if (cmd->op == CUVS_OP_DROP_PAGES_INDEX)
    {
        while (e && e->handle && e->inflight > 0 && !g_shutdown)
        {
            pthread_mutex_unlock(&g_index_mutex);
            (void) poll(NULL, 0, 10);
            pthread_mutex_lock(&g_index_mutex);
            e = find_index(db, idx);
        }
    }
#endif
    if (e && e->handle && e->inflight > 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (scope)
        {
            pthread_mutex_unlock(&scope->gate);
            page_storage_put(scope);
        }
#endif
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED,
                        "source graph is being exported; retry drop");
        return;
    }
    if (e)
    {
        entry_release(e);    /* everything the entry holds, as eviction releases it */
        registry_remove(e);
        g_cache_drops++;   /* EV-7: DROP cleanup is not a policy eviction */
    }
    else if (page_dropped)
        g_cache_drops++;   /* a page-format index counts once, like a legacy entry */
    evict_history_drop(db, idx);   /* C8: history goes with the index */
    cuvs_admit_log_forget(&g_admit_log, db, idx);  /* its rejects stop driving F */

    /* Drop a cold-registry entry too (Phase 3D), if present. */
    for (int i = 0; i < g_n_cold_indexes; i++)
        if (g_cold_indexes[i].valid &&
            g_cold_indexes[i].db_oid == db && g_cold_indexes[i].index_oid == idx)
        {
            for (int j = i; j < g_n_cold_indexes - 1; j++)
                g_cold_indexes[j] = g_cold_indexes[j + 1];
            g_n_cold_indexes--;
            break;
        }

    /* The committed DROP invalidates residency even without a usable root. */
    if (!directory)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_INVALID_PAGE_ROOT, "invalid page-format index_dir for DROP");
        return;
    }

    /* Unlink every per-index artifact so a restart won't reload a zombie. */
    if (cmd->op == CUVS_OP_DROP_PAGES_INDEX)
    {
        char p[512];

        index_file_path(p, sizeof(p), directory, db, idx);       unlink(p); /* .cagra */
        tids_file_path(p, sizeof(p), directory, db, idx);        unlink(p); /* .tids */
        shards_manifest_path(p, sizeof(p), directory, db, idx);  unlink(p); /* .shards */
        delta_file_path(p, sizeof(p), directory, db, idx);       unlink(p); /* .delta */
        vectors_file_path(p, sizeof(p), directory, db, idx);     unlink(p); /* .vectors */
        stale_file_path(p, sizeof(p), directory, db, idx);       unlink(p); /* .stale */
        relfilenode_file_path(p, sizeof(p), directory, db, idx); unlink(p); /* .relfilenode */
        ivfpq_file_path(p, sizeof(p), directory, db, idx);       unlink(p); /* .ivfpq */
        hnsw_file_path(p, sizeof(p), directory, db, idx);        unlink(p); /* .hnsw */
        snprintf(p, sizeof(p), "%s/%u_%u.tombstone", directory, db, idx); unlink(p);
        snprintf(p, sizeof(p), "%s/%u_%u.hnsw%s", directory, db, idx,
                 CUVS_HNSW_SOURCE_SUFFIX); unlink(p);
        /* Shard artifacts have contiguous ids; stop at the first missing one. */
        for (uint32_t s = 0; s < CUVS_SHARDS_MAX; s++)
        {
            shard_cagra_path(p, sizeof(p), directory, db, idx, s);
            if (unlink(p) != 0)
                break;
        }
    }
    else
    {
        drop_unlink_index_files(db, idx);
    }

    LOG_INFO("pg_cuvs_server: dropped index %u/%u (freed + artifacts unlinked)\n", db, idx);

    pthread_mutex_unlock(&g_index_mutex);

#ifdef CUVS_CAGRA_FOLD_ENABLED
    int rootfd = scope ? open(directory, O_RDONLY | O_DIRECTORY) : -1;
#else
    int rootfd = open(directory, O_RDONLY | O_DIRECTORY);
#endif
    if (rootfd >= 0)
    {
        char name[32];

        snprintf(name, sizeof(name), "%u_%u", db, idx);
        /* DROP was committed by PostgreSQL. The subtree is a cache. */
        struct stat st;
        if (fstatat(rootfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode))
        {
            remove_page_tree_at(rootfd, name);
            (void) fsync(rootfd);
        }
        close(rootfd);
    }

#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (scope)
    {
        pthread_mutex_unlock(&scope->gate);
        page_storage_put(scope);
    }
#endif
    CuvsReplyHeader hdr = {0};
    hdr.status = CUVS_STATUS_OK;
    send_all(client_fd, &hdr, sizeof(hdr));
}

/* ----------------------------------------------------------------
 * Handle EXPORT_ADJACENCY command (CUVS_OP_EXPORT_ADJACENCY, Phase 3J).
 *
 * Copies the CAGRA graph adjacency list + corpus vectors from GPU VRAM
 * to a shared memory segment, then replies with the key so the backend
 * can read the data and write pgvector HNSW pages directly (no .hnsw file).
 *
 * Reply header reuse:
 *   n_results  = n_vecs
 *   latency_us = graph_degree
 *   delta_merged = dim
 *   error[]    = shm_key (null-terminated)
 * ---------------------------------------------------------------- */
/* Pack an extracted graph, its vectors and its TIDs into a sealed segment and
 * reply. Takes ownership of adj, vecs and tids. */
static void
export_adjacency_send(int client_fd, uint32_t db, uint32_t idx, uint32_t *adj, float *vecs,
                      uint64_t *tids, size_t n_vecs, int graph_degree, uint32_t dim,
                      uint32_t metric, uint64_t lock_held_us)
{
    /* Pack into shared memory:
     *   [uint32_t n_vecs][uint32_t graph_degree][uint32_t dim][uint32_t pad]
     *   [uint32_t adj[n_vecs * graph_degree]]
     *   [float    vecs[n_vecs * dim]]
     *   [uint64_t tids[n_vecs]]
     */
    size_t adj_bytes  = (size_t)n_vecs * (size_t)graph_degree * sizeof(uint32_t);
    size_t vecs_bytes = (size_t)n_vecs * (size_t)dim           * sizeof(float);
    size_t tids_bytes = (size_t)n_vecs * sizeof(uint64_t);
    size_t hdr_bytes  = 4 * sizeof(uint32_t);
    size_t total      = hdr_bytes + adj_bytes + vecs_bytes + tids_bytes;

    /* Generate a unique, unguessable shm key for this reply (#87). */
    static int adj_seq = 0;
    char shm_key[64];
    {
        unsigned char rnd[8];
        char hex[17];
        if (shm_key_random(rnd, sizeof(rnd)) != 0)   /* #87 finding 2: fail closed */
        {
            free(adj); free(vecs); free(tids);
            send_error_code(client_fd, CUVS_STATUS_ERROR, "csprng failed");
            return;
        }
        for (size_t i = 0; i < sizeof(rnd); i++)
            snprintf(hex + i * 2, 3, "%02x", rnd[i]);
        snprintf(shm_key, sizeof(shm_key), "/pg_cuvs_adj_%d_%d_%s",
                 (int)getpid(), __atomic_fetch_add(&adj_seq, 1, __ATOMIC_RELAXED), hex);
    }

    /*
     * #165: the segment is handed over as an SCM_RIGHTS fd, and its name is
     * unlinked before the reply is sent — so no /dev/shm entry outlives this
     * call. The previous design left the name for the backend to shm_unlink(),
     * which cannot work: /dev/shm is sticky (drwxrwxrwt) and the daemon (its
     * owner) and the PG backend run as different uids, so that unlink failed
     * with EPERM and the segments accumulated until tmpfs was exhausted and
     * the next mmap write took down the cluster with SIGBUS.
     *
     * Two descriptors: RDWR to fill the segment here, RDONLY to hand out, so
     * the consumer keeps the read-only access it had under the named scheme.
     */
    int shm_fd = shm_open(shm_key, O_CREAT | O_EXCL | O_RDWR, 0644);
    if (shm_fd < 0)
    {
        free(adj); free(vecs); free(tids);
        send_error(client_fd, "shm_open failed for export");
        return;
    }
    int pass_fd = shm_open(shm_key, O_RDONLY, 0);
    if (pass_fd < 0)
    {
        close(shm_fd); shm_unlink(shm_key); free(adj); free(vecs); free(tids);
        send_error(client_fd, "shm_open(RDONLY) failed for export");
        return;
    }
    /* Name is no longer needed by anyone: both fds stay valid without it. It goes before the space is reserved, so a
     * daemon that dies while it reserves or copies leaves no named segment holding the pages.
     * #166 review 3: if the unlink fails the name survives as daemon-owned
     * residue that nothing else reclaims — exactly the condition #165 exists
     * to make observable, so it must not fail silently. */
    if (shm_unlink(shm_key) != 0)
        LOG_WARN("export_adjacency: shm_unlink(%s) failed errno=%d — "
                 "segment name leaked\n", shm_key, errno);
    char emsg[200];
    if (cuvs_shm_reserve(shm_fd, 0, total, emsg, sizeof(emsg)) != 0)   /* every page now: the copy below cannot fault */
    {
        close(shm_fd); close(pass_fd); free(adj); free(vecs); free(tids);
        LOG_ERROR("[handle_export_adjacency] %u/%u: %s\n", db, idx, emsg);
        send_error(client_fd, emsg);
        return;
    }
    void *mem = mmap(NULL, total, PROT_WRITE, MAP_SHARED, shm_fd, 0);
    close(shm_fd);
    if (mem == MAP_FAILED)
    {
        close(pass_fd); free(adj); free(vecs); free(tids);
        send_error(client_fd, "mmap failed for export");
        return;
    }

    /* Write header: [n_vecs][graph_degree][dim][metric] */
    uint32_t *hp = (uint32_t *)mem;
    hp[0] = (uint32_t)n_vecs;
    hp[1] = (uint32_t)graph_degree;
    hp[2] = (uint32_t)dim;
    hp[3] = metric;  /* CUVS_METRIC_* for source metric validation */

    char *dp = (char *)mem + hdr_bytes;
    memcpy(dp, adj,  adj_bytes);   dp += adj_bytes;
    memcpy(dp, vecs, vecs_bytes);  dp += vecs_bytes;
    memcpy(dp, tids, tids_bytes);

    munmap(mem, total);
    free(adj);
    free(vecs);
    free(tids);

    LOG_INFO("[handle_export_adjacency] %u/%u N=%zu D=%d dim=%u lock_held_us=%llu fd-passed (was %s)\n",
             db, idx, n_vecs, graph_degree, dim, (unsigned long long)lock_held_us, shm_key);

    /* Reply: n_vecs/graph_degree/dim in header fields; the segment itself rides
     * along as an SCM_RIGHTS fd (#165). error[] carries the former name for log
     * correlation only — the backend must not open by name (it is unlinked). */
    CuvsReplyHeader reply = {0};
    reply.status       = CUVS_STATUS_OK;
    reply.n_results    = (uint32_t)n_vecs;
    reply.latency_us   = (uint32_t)graph_degree;
    reply.delta_merged = (uint32_t)dim;
    strncpy(reply.error, shm_key, sizeof(reply.error) - 1);
    if (cuvs_fd_send(client_fd, pass_fd, &reply, sizeof(reply)) != 0)
        LOG_ERROR("[handle_export_adjacency] fd handoff failed for %u/%u\n", db, idx);
    close(pass_fd);
}

static void
handle_export_adjacency(int client_fd, const CuvsCmdFrame *cmd)
{
    uint32_t db  = cmd->db_oid;
    uint32_t idx = cmd->index_oid;

    pthread_mutex_lock(&g_index_mutex);
    uint64_t lock_t0 = cuvs_hnsw_monotonic_us();
    IndexEntry *e = find_index(db, idx);
    if (!e || !e->valid || !e->handle || e->shard_count >= 2)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_NOT_FOUND,
                        "index not loaded or sharded (call after CREATE INDEX USING cagra)");
        return;
    }
    if (!entry_current_as(e, cmd, 1))   /* never export a build of another index or heap state */
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_NOT_CURRENT, ENTRY_NOT_CURRENT_TEXT);
        return;
    }

    /* Hold the mutex while extracting from VRAM to prevent eviction. */
    uint32_t *adj  = NULL;
    float    *vecs = NULL;
    size_t    n_vecs;
    int       graph_degree;
    int       gpu  = (int)e->gpu_device_id;

    int       vec_dim = 0;
    if (cuvs_cagra_extract_adjacency(e->handle, &adj, &vecs, &n_vecs,
                                      &graph_degree, &vec_dim, gpu) != 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(adj); free(vecs);
        send_error(client_fd, "cuvs_cagra_extract_adjacency failed");
        return;
    }

    uint32_t dim     = e->dim;
    int64_t   n_vecs_i = e->n_vecs;
    /* I3-B: copy the TIDs under the lock; the registry's array can be freed
     * by an eviction (e.g. the reclaim thread) once the lock is released. */
    uint64_t *tids   = malloc((size_t)n_vecs_i * sizeof(uint64_t));
    if (!tids)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(adj); free(vecs);
        send_error(client_fd, "out of memory for export");
        return;
    }
    memcpy(tids, e->tids, (size_t)n_vecs_i * sizeof(uint64_t));
    uint32_t metric = e->metric;
    uint64_t lock_held_us = cuvs_hnsw_monotonic_us() - lock_t0;
    pthread_mutex_unlock(&g_index_mutex);
    export_adjacency_send(client_fd, db, idx, adj, vecs, tids, n_vecs, graph_degree, dim,
                          metric, lock_held_us);
}

/* ----------------------------------------------------------------
 * Handle EXPORT_HNSW_SHM command (CUVS_OP_EXPORT_HNSW_SHM, Phase 3J).
 *
 * Runs from_cagra() on the loaded CAGRA index and writes the resulting
 * multi-level HNSW to /dev/shm/ (RAM-backed, no disk I/O).  Returns the
 * /dev/shm path in reply.error[] so the backend can open and parse it,
 * then unlink after reading.
 * ---------------------------------------------------------------- */
static int
hnsw_export_tids_fd(int64_t n, uint32_t dim, uint32_t metric, const uint64_t *tids)
{
    int fd = memfd_create("pg_cuvs_hnsw_tids", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    int writer;
    FILE *file;
    bool ok;

    if (fd < 0)
        return -1;
    writer = dup(fd);
    file = writer >= 0 ? fdopen(writer, "wb") : NULL;
    if (file == NULL)
    {
        if (writer >= 0) close(writer);
        close(fd);
        return -1;
    }
    ok = cuvs_tids_write(file, n, dim, metric, tids) == 0;
    if (fclose(file) != 0)
        ok = false;
    if (!ok || fcntl(fd, F_ADD_SEALS,
                     F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) != 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

/* Reply to a serialization of one CAGRA graph into mfd, with its paired TID
 * file when requested. Takes ownership of mfd and tids_fd. */
static void
export_hnsw_shm_send(int client_fd, uint32_t db, uint32_t idx, int mfd, int hrc,
                     bool paired, int tids_fd)
{
    if (hrc != CUVS_HNSW_SERIALIZE_OK)
    {
        /*
         * A failed serialize may have written into the memfd — the CPU shim
         * opens before it can fail on write or close, and the GPU wrapper
         * catches serialization exceptions after the stream exists. There is
         * nothing to unlink: closing the descriptor frees the inode.
         */
        close(mfd);
        if (hrc == CUVS_HNSW_SERIALIZE_SKIPPED)
            send_error_code(client_fd, CUVS_STATUS_NOT_FOUND,
                            "index too small for an HNSW sidecar");
        else
            send_error(client_fd, "from_cagra/serialize failed");
        return;
    }
    if (paired && tids_fd < 0)
    {
        close(mfd);
        send_error(client_fd, "cannot export matching HNSW TIDs");
        return;
    }

    /*
     * Seal the sidecar read-only before it leaves this process.
     *
     * memfd_create returns an O_RDWR description, and SCM_RIGHTS hands the
     * receiver that same description — so without this the PG backend (a
     * different uid) would gain write access the previous scheme never gave
     * it: the old code passed a descriptor from open(path, O_RDONLY). Sealing
     * is stronger than restoring O_RDONLY, because it makes the bytes
     * immutable for *every* holder rather than for one descriptor, so neither
     * side can mutate the buffer between the importer's two read passes.
     *
     * F_SEAL_WRITE can only fail with EBUSY if a writable mapping exists; the
     * serializers write through stdio/ofstream, never mmap. Treat a failure as
     * fatal rather than shipping a writable descriptor.
     */
    if (fcntl(mfd, F_ADD_SEALS,
              F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) != 0)
    {
        LOG_ERROR("[handle_export_hnsw_shm] F_ADD_SEALS failed errno=%d\n", errno);
        close(mfd);
        if (tids_fd >= 0) close(tids_fd);
        send_error(client_fd, "cannot seal hnsw sidecar");
        return;
    }

    LOG_INFO("[handle_export_hnsw_shm] %u/%u → memfd (sealed, fd-passed)\n", db, idx);

    /*
     * #165: hand the serialized sidecar over as an SCM_RIGHTS fd. There is no
     * path to unlink and no reopen to fail — the memfd created above *is* what
     * gets passed. The serializers write through their own file description,
     * but the page hnswlib_file copy writes through this one and leaves its
     * offset at the end. The consumer dup()s it and rewind()s the dup
     * (hnsw_open_stream), and the preflight reads with pread.
     */
    CuvsReplyHeader reply = {0};
    reply.status = CUVS_STATUS_OK;
    reply.n_results = paired ? 2 : 0;
    /* error[] carries a label for log correlation only (#165); there is no
     * longer a filesystem path to report. */
    snprintf(reply.error, sizeof(reply.error), "memfd:pg_cuvs_hnsw %u/%u", db, idx);
    if (cuvs_fd_send(client_fd, mfd, &reply, sizeof(reply)) != 0)
        LOG_ERROR("[handle_export_hnsw_shm] fd handoff failed for %u/%u\n", db, idx);
    else if (paired && cuvs_fd_send(client_fd, tids_fd, "", 1) != 0)
        LOG_ERROR("[handle_export_hnsw_shm] TID handoff failed for %u/%u\n", db, idx);
    close(mfd);
    if (tids_fd >= 0) close(tids_fd);
}

static void
handle_export_hnsw_shm(int client_fd, const CuvsCmdFrame *cmd)
{
    uint32_t db  = cmd->db_oid;
    uint32_t idx = cmd->index_oid;
    bool paired = cmd->k == CUVS_HNSW_EXPORT_PAIRED;
    int tids_fd = -1;

    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = find_index(db, idx);
    if (!e || !e->valid || !e->handle || e->shard_count >= 2)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_NOT_FOUND,
                        "index not loaded or sharded");
        return;
    }
    if (!entry_current_as(e, cmd, 1))   /* never export a build of another index or heap state */
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_NOT_CURRENT, ENTRY_NOT_CURRENT_TEXT);
        return;
    }
    CuvsCagraIndex handle = e->handle;
    int            gpu    = (int)e->gpu_device_id;
    pthread_mutex_unlock(&g_index_mutex);

    /*
     * #166 review 3: the sidecar is an anonymous memfd, never a name in
     * /dev/shm.
     *
     * The previous scheme ("/dev/shm/pg_cuvs_hnsw_<pid>_<seq>") was fully
     * predictable, and /dev/shm is world-writable (sticky only stops *deletion*
     * of another uid's entry, not creation of a new name). The serializers open
     * that path themselves and follow symlinks with no O_EXCL — the CPU shim
     * through fopen(path, "wb") (cuvs_wrapper_shim_cpu.c), the GPU wrapper
     * through cuVS's own stream — so a local attacker could pre-create the name
     * and have the daemon write through it. Unlinking afterwards also could not
     * close the crash window: a daemon killed mid-serialize left the inode
     * behind, contradicting #165's "no residue" contract.
     *
     * memfd has no name to squat and no residue to reclaim — the inode dies
     * with the last descriptor, including on SIGKILL. The serializers still
     * take a path, so they get /proc/self/fd/N. That is safe *here* and unsafe
     * on the consumer side (which review 2 fixed) for the same reason: opening
     * the procfs link re-checks inode permissions, which succeeds only for the
     * process and uid that owns the file — which is exactly this one.
     *
     * No fallback to the old path scheme: it is the vulnerability. memfd_create
     * is Linux 3.17+ and already required by the ADR-057 build corpus.
     */
    int mfd = memfd_create("pg_cuvs_hnsw", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (mfd < 0)
    {
        LOG_ERROR("[handle_export_hnsw_shm] memfd_create failed errno=%d\n", errno);
        send_error(client_fd, "memfd_create failed for hnsw sidecar");
        return;
    }

    char shm_path[64];
    snprintf(shm_path, sizeof(shm_path), "/proc/self/fd/%d", mfd);

    /* Serialize HNSW into the memfd (reuses existing cuvs_hnsw_serialize).
     * I3-B EV-1 (b): the entry is in use while the handle is read without
     * the lock, so no eviction path (notably the reclaim thread) frees it;
     * re-check it is still the same resident handle first. */
    pthread_mutex_lock(&g_index_mutex);
    e = find_index(db, idx);
    if (!e || e->handle != handle)
    {
        pthread_mutex_unlock(&g_index_mutex);
        close(mfd);
        send_error_code(client_fd, CUVS_STATUS_NOT_FOUND, "index evicted during export");
        return;
    }
    /* SQL holds an AccessShareLock on the source index. The in-use guard
     * also keeps EXTEND, COMPACT and eviction from changing its graph/TIDs. */
    uint64_t *source_tids = NULL;
    int64_t source_n = e->n_vecs;
    uint32_t source_dim = e->dim;
    uint32_t source_metric = e->metric;
    if (paired)
    {
        source_tids = malloc((size_t) source_n * sizeof(*source_tids));
        if (source_tids == NULL)
        {
            pthread_mutex_unlock(&g_index_mutex);
            close(mfd);
            send_error(client_fd, "cannot snapshot matching HNSW TIDs");
            return;
        }
        memcpy(source_tids, e->tids, (size_t) source_n * sizeof(*source_tids));
    }
    e->inflight++;
    g_unlocked_gpu_jobs++;
    pthread_mutex_unlock(&g_index_mutex);
    int hrc = cuvs_hnsw_serialize(handle, shm_path, gpu);
    if (paired && hrc == CUVS_HNSW_SERIALIZE_OK)
        tids_fd = hnsw_export_tids_fd(source_n, source_dim, source_metric, source_tids);
    free(source_tids);
    pthread_mutex_lock(&g_index_mutex);
    g_unlocked_gpu_jobs--;
    e = find_index(db, idx);
    if (e && e->handle == handle && e->inflight > 0)
        e->inflight--;
    pthread_mutex_unlock(&g_index_mutex);
    export_hnsw_shm_send(client_fd, db, idx, mfd, hrc, paired, tids_fd);
}

static int
write_all_fd(int fd, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    while (len > 0)
    {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* one EXPORT_HNSW_UPPER builds at a time (each holds a copy of its
 * graph and vectors); a request that waits for it gives up when its client
 * has gone. Other operations never wait on this lock. */
static pthread_mutex_t g_upper_mutex = PTHREAD_MUTEX_INITIALIZER;

/* The client of a request has closed its end: the backend gave up (query
 * cancel, statement_timeout) or exited. It sends nothing after the frame, so
 * a readable socket here means end of file. */
static int
client_gone(void *arg)
{
    int fd = *(const int *)arg;
    struct pollfd p = { .fd = fd, .events = POLLIN | POLLRDHUP, .revents = 0 };
    char c;

    if (poll(&p, 1, 0) <= 0)
        return 0;
    if (p.revents & (POLLHUP | POLLERR | POLLRDHUP | POLLNVAL))
        return 1;
    return (p.revents & POLLIN) && recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT) == 0;
}

/* Opcode 58 alone has bounded inline I/O. The backend owns its own deadline
 * across both connections; this local bound starts after the v6 frame. */
static uint32_t
extra_search_io(int fd, void *buf, size_t len, bool sending, uint64_t deadline)
{
    char *p = buf;
    while (len > 0)
    {
        uint64_t now = admission_mono_us();
        if (now >= deadline)
            return CUVS_EXTRA_SEARCH_DEADLINE;

        ssize_t n = sending ? send(fd, p, len, MSG_DONTWAIT) : recv(fd, p, len, MSG_DONTWAIT);
        if (n > 0)
        {
            p += n;
            len -= (size_t) n;
        }
        else if (n == 0)
            return CUVS_STATUS_CANCELED;
        else if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            struct pollfd pollfd = {.fd = fd, .events = sending ? POLLOUT : POLLIN};
            if (poll(&pollfd, 1, (int) ((deadline - now + 999) / 1000)) < 0 && errno != EINTR)
                return CUVS_STATUS_ERROR;
        }
        else if (errno != EINTR)
            return CUVS_STATUS_ERROR;
    }
    return CUVS_STATUS_OK;
}

typedef struct ExtraSearchControl {
    int client_fd;
    uint64_t deadline_us;
    uint32_t stop_status;
} ExtraSearchControl;

typedef struct ExtraSearchWork {
    uint32_t ann_started, ann_completed;
    uint32_t chunks_started, chunks_completed;
    uint32_t rows_started, rows_completed;
} ExtraSearchWork;

/* The status is sticky for the wrapper's pre-submit callback. */
static int
extra_search_stop(void *arg)
{
    ExtraSearchControl *control = arg;

    if (control->stop_status == CUVS_STATUS_OK)
    {
        if (client_gone(&control->client_fd))
            control->stop_status = CUVS_STATUS_CANCELED;
        else if (admission_mono_us() >= control->deadline_us)
            control->stop_status = CUVS_EXTRA_SEARCH_DEADLINE;
    }
    return control->stop_status != CUVS_STATUS_OK;
}

static uint32_t
extra_search_wait_lock(ExtraSearchControl *control)
{
    for (;;)
    {
        if (extra_search_stop(control))
            return control->stop_status;
        int rc = pthread_mutex_trylock(&g_index_mutex);
        if (rc == 0)
            return CUVS_STATUS_OK;
        if (rc != EBUSY)
            return CUVS_STATUS_ERROR;
        uint64_t now = admission_mono_us();
        if (now >= control->deadline_us)
            continue;
        uint64_t left_us = control->deadline_us - now;
        struct pollfd pollfd = {.fd = control->client_fd, .events = POLLRDHUP};
        (void) poll(&pollfd, 1, left_us >= 5000 ? 5 : (int) ((left_us + 999) / 1000));
    }
}

/* The server and backend can discover state from sidecars. A dangling
 * symlink, inaccessible directory, or unexpected stat error is not absence. */
static bool
extra_search_clean(const IndexEntry *e)
{
    static const char *suffix[] = {"delta", "stale", "tombstone", "shards"};
    struct stat st;
    char name[64];
    bool clean = false;

    if (e->stale || e->delta_idx || e->n_delta != 0 || !e->extra_search_default_dir)
        return false;
    int fd = open(g_index_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return false;
    if (fstat(fd, &st) != 0 || st.st_dev != e->extra_search_dir_dev ||
        st.st_ino != e->extra_search_dir_ino)
        goto done;

    for (size_t i = 0; i < sizeof(suffix) / sizeof(suffix[0]); i++)
    {
        snprintf(name, sizeof(name), "%u_%u.%s", e->db_oid, e->index_oid, suffix[i]);
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT)
            goto done;
    }
    clean = true;
done:
    close(fd);
    return clean;
}

/* Caller holds g_index_mutex. Once work was submitted this request must
 * never be interpreted as eligible to fall back to the ordinary search. */
static uint32_t
extra_search_source(IndexEntry *e, const CuvsCmdFrame *cmd,
                    const CuvsExtraSearchRequest *request, bool dispatched,
                    const char **error)
{
    uint32_t unavailable = dispatched ? CUVS_STATUS_STALE : CUVS_EXTRA_SEARCH_UNSUPPORTED;

    if (request->generation && (!e || request->generation != e->extra_search_generation))
    {
        *error = "resident CAGRA generation changed";
        return CUVS_EXTRA_SEARCH_GENERATION;
    }
    /* the build answers only for the index relfilenode the request carries, as an ordinary SEARCH (entry_current). Checked
     * here, so the initial request (before and after its ANN) and every chunk of a supplemental one are checked. */
    if (e && !entry_current(e, cmd))
    {
        *error = ENTRY_NOT_CURRENT_TEXT;
        return CUVS_STATUS_NOT_CURRENT;
    }
    if (!e || !entry_is_cagra_single(e) || !e->tids ||
        e->metric != CUVS_METRIC_L2 || e->dim != cmd->dim ||
        !cuvs_cagra_extra_search_supported(e->handle, e->n_vecs, (int) cmd->dim))
    {
        *error = "no compatible resident legacy CAGRA L2 index";
        return unavailable;
    }
    if (!request->dir_ino || request->dir_dev != (uint64_t) e->extra_search_dir_dev ||
        request->dir_ino != (uint64_t) e->extra_search_dir_ino)
    {
        *error = "the backend and daemon use different sidecar directories";
        return unavailable;
    }
    if (!extra_search_clean(e))
    {
        e->extra_search_generation = 0;
        *error = dispatched ? "legacy CAGRA sidecars changed during search" :
                              "legacy CAGRA sidecars are not clean";
        return unavailable;
    }
    return CUVS_STATUS_OK;
}

static uint32_t
extra_search_initial(const CuvsCmdFrame *cmd, const CuvsExtraSearchRequest *request,
                     const float *query, ExtraSearchControl *control, uint64_t started,
                     ExtraSearchWork *work, CuvsExtraSearchReply *details,
                     CuvsReplyHeader *reply, CuvsResult *results, const char **error)
{
    CuvsSearchResult raw[CUVS_EXTRA_SEARCH_MAX_K];
    uint32_t status = extra_search_wait_lock(control);
    if (status != CUVS_STATUS_OK)
        return status;

    IndexEntry *e = find_index(cmd->db_oid, cmd->index_oid);
    status = extra_search_source(e, cmd, request, false, error);
    if (status != CUVS_STATUS_OK)
        goto unlock;
    if (request->max_components != 0)
    {
        status = CUVS_EXTRA_SEARCH_BUDGET;
        *error = "the initial search requires a zero component budget";
        goto unlock;
    }
    if (extra_search_stop(control))
    {
        status = control->stop_status;
        goto unlock;
    }

    work->ann_started = 1;
    int rc = cuvs_cagra_search(e->handle, query, (int) cmd->dim, (int) cmd->k, raw,
                               (int) e->gpu_device_id, cmd->itopk_size, cmd->search_width);
    work->ann_completed = rc == 0;
    if (extra_search_stop(control))
    {
        status = control->stop_status;
        goto unlock;
    }
    if (rc != 0)
    {
        /* Match ordinary SEARCH's dimension vs transient failure split. */
        status = rc == 2 ? CUVS_STATUS_DIM_MISMATCH : CUVS_EXTRA_SEARCH_ANN_FAILED;
        *error = rc == 2 ? "query dim != index dim" : "resident CAGRA search failed";
        goto unlock;
    }

    /* External writers can change sidecars while the registry is locked. */
    status = extra_search_source(e, cmd, request, true, error);
    if (status != CUVS_STATUS_OK)
        goto unlock;
    if (!e->extra_search_generation)
    {
        uint64_t generation = 0;
        if (shm_key_random((unsigned char *) &generation, sizeof(generation)) != 0 || !generation)
        {
            status = CUVS_STATUS_ERROR;
            *error = "could not create a resident CAGRA generation";
            goto unlock;
        }
        e->extra_search_generation = generation;
    }
    if (extra_search_stop(control))
    {
        status = control->stop_status;
        goto unlock;
    }
    details->generation = e->extra_search_generation;
    reply->n_results = (uint32_t) cagra_finish_one(e, raw, (int) cmd->k, results);

    /* One search/hit per successful initial ANN. A supplemental request can
     * refresh last use but must not add a second hit for the statement. */
    record_search_stat(e, CUVS_STATUS_OK, (uint32_t) (admission_mono_us() - started), NULL);
    e->last_requested_k = cmd->k;
    e->last_returned_k = reply->n_results;
    e->last_search_mode = 0;
    e->delta_cpu_last = 0;
unlock:
    pthread_mutex_unlock(&g_index_mutex);
    return status;
}

typedef struct ExtraSearchCandidate {
    double distance;
    uint32_t row;
} ExtraSearchCandidate;

static int
extra_search_candidate_cmp(const void *a, const void *b)
{
    const ExtraSearchCandidate *left = a, *right = b;
    if (left->distance < right->distance)
        return -1;
    if (left->distance > right->distance)
        return 1;
    return (left->row > right->row) - (left->row < right->row);
}

static uint32_t
extra_search_supplemental(const CuvsCmdFrame *cmd, const CuvsExtraSearchRequest *request,
                          const float *query, ExtraSearchControl *control,
                          ExtraSearchWork *work, CuvsExtraSearchReply *details,
                          CuvsReplyHeader *reply, CuvsResult *results, const char **error)
{
    ExtraSearchCandidate candidates[CUVS_EXTRA_SEARCH_MAX_K + CUVS_EXTRA_SEARCH_CHUNK_ROWS];
    double distances[CUVS_EXTRA_SEARCH_CHUNK_ROWS];
    uint32_t total_rows = 0;
    uint32_t kept = 0;
    uint32_t chunk_cap = CUVS_EXTRA_SEARCH_CHUNK_COMPONENTS / cmd->dim;

    if (chunk_cap > CUVS_EXTRA_SEARCH_CHUNK_ROWS)
        chunk_cap = CUVS_EXTRA_SEARCH_CHUNK_ROWS;

    for (;;)
    {
        uint32_t status = extra_search_wait_lock(control);
        if (status != CUVS_STATUS_OK)
            return status;

        IndexEntry *e = find_index(cmd->db_oid, cmd->index_oid);
        status = extra_search_source(e, cmd, request, work->chunks_started != 0, error);
        if (status != CUVS_STATUS_OK)
        {
            pthread_mutex_unlock(&g_index_mutex);
            return status;
        }
        if (total_rows == 0)
        {
            total_rows = request->max_components / cmd->dim;
            if (total_rows > CUVS_EXTRA_SEARCH_MAX_ROWS)
                total_rows = CUVS_EXTRA_SEARCH_MAX_ROWS;
            if (total_rows > e->n_vecs)
                total_rows = (uint32_t) e->n_vecs;
            if (total_rows == 0 || chunk_cap == 0 ||
                request->max_components > CUVS_EXTRA_SEARCH_MAX_COMPONENTS)
            {
                pthread_mutex_unlock(&g_index_mutex);
                *error = "invalid extra search component budget";
                return CUVS_EXTRA_SEARCH_BUDGET;
            }
        }
        if (extra_search_stop(control))
        {
            pthread_mutex_unlock(&g_index_mutex);
            return control->stop_status;
        }

        uint32_t offset = work->rows_completed;
        if (offset == total_rows)
        {
            /* Reached only after reacquiring the registry and checking the
             * generation and directory again. No TIDs were kept across locks. */
            for (uint32_t i = 0; i < kept; i++)
            {
                results[i].tid = e->tids[candidates[i].row];
                results[i].distance = (float) candidates[i].distance;
            }
            e->last_search = time(NULL);
            pthread_mutex_unlock(&g_index_mutex);
            reply->n_results = kept;
            details->generation = request->generation;
            details->scored_rows = offset;
            details->components = offset * cmd->dim;
            return CUVS_STATUS_OK;
        }

        uint32_t chunk_rows = total_rows - offset;
        if (chunk_rows > chunk_cap)
            chunk_rows = chunk_cap;
        CuvsExtraSearchProgress progress = {0};
        CuvsCagraScoreStatus rc = cuvs_cagra_score_range(e->handle, query, (int) cmd->dim,
            offset, chunk_rows, distances, (int) e->gpu_device_id,
            extra_search_stop, control, &progress);
        pthread_mutex_unlock(&g_index_mutex);

        if (progress.submitted)
        {
            work->chunks_started++;
            work->rows_started += chunk_rows;
        }
        if (progress.completed)
        {
            work->chunks_completed++;
            work->rows_completed += chunk_rows;
        }
        if (rc == CUVS_CAGRA_SCORE_STOPPED || extra_search_stop(control))
            return control->stop_status;
        if (rc != CUVS_CAGRA_SCORE_OK || !progress.completed)
        {
            *error = "resident CAGRA scoring failed";
            return CUVS_STATUS_ERROR;
        }

        for (uint32_t i = 0; i < chunk_rows; i++)
        {
            if (!isfinite(distances[i]))
            {
                *error = "nonfinite resident CAGRA distance";
                return CUVS_STATUS_ERROR;
            }
            candidates[kept + i] = (ExtraSearchCandidate) {distances[i], offset + i};
        }
        qsort(candidates, kept + chunk_rows, sizeof(*candidates), extra_search_candidate_cmp);
        kept += chunk_rows;
        if (kept > cmd->k)
            kept = cmd->k;
    }
}

static void
handle_search_extra(int client_fd, const CuvsCmdFrame *cmd)
{
    uint64_t started = admission_mono_us();
    const uint64_t receive_cap_us = CUVS_EXTRA_SEARCH_TIMEOUT_MS * UINT64_C(1000);
    uint64_t deadline = started > UINT64_MAX - receive_cap_us ?
                        UINT64_MAX : started + receive_cap_us;
    ExtraSearchControl control = {.client_fd = client_fd, .deadline_us = deadline};
    ExtraSearchWork work = {0};
    CuvsExtraSearchRequest request = {0};
    CuvsExtraSearchReply details = {0};
    CuvsReplyHeader reply = {0};
    float query[CUVS_EXTRA_SEARCH_MAX_DIM];
    CuvsResult results[CUVS_EXTRA_SEARCH_MAX_K] = {0};
    const char *error = NULL;

    if (cmd->dim == 0 || cmd->dim > CUVS_EXTRA_SEARCH_MAX_DIM ||
        cmd->k == 0 || cmd->k > CUVS_EXTRA_SEARCH_MAX_K ||
        cmd->metric != CUVS_METRIC_L2 || cmd->search_mode || cmd->use_cpu_hnsw ||
        cmd->n_filter_tids || cmd->use_prefilter)
    {
        reply.status = CUVS_EXTRA_SEARCH_UNSUPPORTED;
        error = "unsupported extra search command";
        goto done;
    }
    reply.status = extra_search_io(client_fd, &request, sizeof(request), false, deadline);
    if (reply.status != CUVS_STATUS_OK)
        goto done;
    if (request.version != CUVS_EXTRA_SEARCH_VERSION)
    {
        reply.status = CUVS_EXTRA_SEARCH_UNSUPPORTED;
        error = "unsupported extra search request version";
        goto done;
    }
    if (request.deadline_ms <= 0)
    {
        reply.status = CUVS_EXTRA_SEARCH_DEADLINE;
        error = "invalid extra search deadline";
        goto done;
    }
    /* Compare before multiplying so an outsize wire value cannot wrap. */
    if ((uint64_t) request.deadline_ms <= deadline / 1000)
        deadline = (uint64_t) request.deadline_ms * 1000;
    control.deadline_us = deadline;

    reply.status = extra_search_io(client_fd, query, cmd->dim * sizeof(*query), false, deadline);
    if (reply.status != CUVS_STATUS_OK)
        goto done;
    for (uint32_t d = 0; d < cmd->dim; d++)
    {
        if (!isfinite(query[d]))
        {
            reply.status = CUVS_STATUS_ERROR;
            error = "nonfinite extra search query";
            goto done;
        }
    }

    if (request.generation)
        reply.status = extra_search_supplemental(cmd, &request, query, &control,
                                                 &work, &details, &reply, results, &error);
    else
        reply.status = extra_search_initial(cmd, &request, query, &control, started,
                                            &work, &details, &reply, results, &error);

done:
    bool disconnected = client_gone(&client_fd);
    if (reply.status == CUVS_STATUS_OK && extra_search_stop(&control))
    {
        reply.status = control.stop_status;
        reply.n_results = 0;
    }
    if (error)
        snprintf(reply.error, sizeof(reply.error), "%s", error);
    reply.latency_us = (uint32_t) (admission_mono_us() - started);
    uint32_t send_status = CUVS_STATUS_CANCELED;
    if (!disconnected)
    {
        /* Try to get a deadline refusal out even when the request's time
         * expired. This write never waits for the reader. */
        if (admission_mono_us() >= deadline)
            send_status = send(client_fd, &reply, sizeof(reply), MSG_DONTWAIT) == (ssize_t) sizeof(reply)
                          ? CUVS_STATUS_OK : CUVS_EXTRA_SEARCH_DEADLINE;
        else
            send_status = extra_search_io(client_fd, &reply, sizeof(reply), true, deadline);
        if (send_status == CUVS_STATUS_OK && reply.status == CUVS_STATUS_OK)
        {
            send_status = extra_search_io(client_fd, &details, sizeof(details), true, deadline);
            if (send_status == CUVS_STATUS_OK)
                send_status = extra_search_io(client_fd, results,
                                               reply.n_results * sizeof(*results), true, deadline);
        }
    }
    LOG_INFO("[extra_search] db=%u idx=%u phase=%s status=%u send_status=%u k=%u "
             "dim=%u max_components=%u ann_started=%u ann_completed=%u "
             "chunks_started=%u chunks_completed=%u rows_started=%u rows_completed=%u "
             "scored_rows=%u components=%u n_results=%u latency_us=%u\n",
             cmd->db_oid, cmd->index_oid, request.generation ? "extra" : "first",
             reply.status, send_status, cmd->k, cmd->dim, request.max_components,
             work.ann_started, work.ann_completed, work.chunks_started, work.chunks_completed,
             work.rows_started, work.rows_completed, work.rows_completed,
             work.rows_completed * cmd->dim, reply.n_results, reply.latency_us);
}

/* ----------------------------------------------------------------
 * Handle EXPORT_HNSW_UPPER (CUVS_OP_EXPORT_HNSW_UPPER, cuvs_ipc.h).
 *
 * The registry lock covers what handle_export_adjacency does under it (find
 * the entry, copy graph and vectors out of VRAM, copy the TIDs) plus copying
 * the scalars used later, so it is held no longer than there. After the
 * unlock nothing reads the entry. The upper layers are built on the host
 * over those copies (cuvs_hnsw_upper.c: no GPU memory, several threads,
 * stopped when the client goes) and written as the hnswlib file.
 * ---------------------------------------------------------------- */
/* Build the upper layers over an extracted graph on the host, then reply with
 * the hnswlib file and its TID file. Takes ownership of adj, vecs and tids. */
static void
export_hnsw_upper_send(int client_fd, uint32_t db, uint32_t idx, uint32_t *adj, float *vecs,
                       uint64_t *tids, size_t n_vecs, int graph_degree, uint32_t dim,
                       uint32_t metric, uint64_t lock_held_us)
{
    int       hfd = -1, tfd = -1;
    char      err[160];
    CuvsHnswUpperStats st;

    /* Level 0 as the backend's own conversion takes it: the first
     * min(graph_degree, 64) CAGRA neighbors, rounded down to even. */
    int degree = graph_degree < 64 ? graph_degree : 64;
    if (degree % 2 != 0)
        degree--;
    if (degree < 4)     /* M = degree / 2 >= 2: the level draw and hnswlib's mult = 1 / ln M need it */
    {
        free(adj); free(vecs); free(tids);
        send_error_code(client_fd, CUVS_STATUS_HNSW_UPPER_SKIPPED,
                        "graph degree below 4: no upper layers");
        return;
    }
    /* Inner product over unit rows orders as cosine does, and pgvector stores
     * cosine rows normalized too. A zero row stays zero. */
    if (metric == CUVS_METRIC_COSINE)
        for (size_t i = 0; i < n_vecs; i++)
        {
            float *v = vecs + i * dim;
            double s = 0.0;
            for (uint32_t k = 0; k < dim; k++)
                s += (double)v[k] * v[k];
            if (s > 0.0)
            {
                float inv = (float)(1.0 / sqrt(s));
                for (uint32_t k = 0; k < dim; k++)
                    v[k] *= inv;
            }
        }
    int rc = CUVS_HNSW_UPPER_ERROR;
    hfd = memfd_create("pg_cuvs_hnsw_upper", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (hfd < 0)
        snprintf(err, sizeof(err), "memfd_create failed errno=%d", errno);
    else
        rc = cuvs_hnsw_upper_write(hfd, adj, graph_degree, degree, vecs, (uint64_t)n_vecs, (int)dim,
                                   metric != CUVS_METRIC_L2, 2 * degree, 0,
                                   client_gone, &client_fd, &st, err, sizeof(err));
    free(adj);
    free(vecs);
    if (rc == CUVS_HNSW_UPPER_CANCELED)
    {
        LOG_INFO("[handle_export_hnsw_upper] %u/%u N=%zu client gone after %llu us: stopped\n",
                 db, idx, n_vecs, (unsigned long long)st.build_us);
        free(tids);
        close(hfd);
        return;
    }
    if (rc != CUVS_HNSW_UPPER_OK)
    {
        LOG_ERROR("[handle_export_hnsw_upper] %u/%u: %s\n", db, idx, err);
        free(tids);
        if (hfd >= 0) close(hfd);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "upper-layer build failed");
        return;
    }

    CuvsTidsHeader th = {0};
    th.magic      = CUVS_TIDS_MAGIC;
    th.version    = CUVS_TIDS_VERSION;
    th.n_vecs     = (int64_t)n_vecs;
    th.dim        = dim;
    th.metric     = metric;
    th.body_crc32 = cuvs_crc32(tids, n_vecs * sizeof(uint64_t));
    tfd = memfd_create("pg_cuvs_hnsw_tids", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    int tids_ok = tfd >= 0 && write_all_fd(tfd, &th, sizeof(th)) == 0 &&
                  write_all_fd(tfd, tids, n_vecs * sizeof(uint64_t)) == 0;
    free(tids);
    /* Sealed as in handle_export_hnsw_shm: immutable for every holder. */
    const int seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if (!tids_ok || fcntl(hfd, F_ADD_SEALS, seals) != 0 || fcntl(tfd, F_ADD_SEALS, seals) != 0)
    {
        LOG_ERROR("[handle_export_hnsw_upper] tids write or seal failed errno=%d\n", errno);
        close(hfd);
        if (tfd >= 0) close(tfd);
        send_error(client_fd, "cannot write or seal the hnswlib files");
        return;
    }

    LOG_INFO("[handle_export_hnsw_upper] %u/%u N=%zu degree=%d dim=%u lock_held_us=%llu "
             "upper_nodes=%llu max_level=%d threads=%d upper_build_us=%llu write_us=%llu fd-passed\n",
             db, idx, n_vecs, degree, dim, (unsigned long long)lock_held_us,
             (unsigned long long)st.upper_nodes, st.max_level, st.threads,
             (unsigned long long)st.build_us, (unsigned long long)st.write_us);

    CuvsReplyHeader reply = {0};
    reply.status       = CUVS_STATUS_OK;
    reply.n_results    = (uint32_t)n_vecs;
    reply.latency_us   = (uint32_t)degree;
    reply.delta_merged = dim;
    snprintf(reply.error, sizeof(reply.error), "memfd:pg_cuvs_hnsw_upper %u/%u", db, idx);
    char token = 'T';
    if (cuvs_fd_send(client_fd, hfd, &reply, sizeof(reply)) != 0 ||
        cuvs_fd_send(client_fd, tfd, &token, 1) != 0)
        LOG_ERROR("[handle_export_hnsw_upper] fd handoff failed for %u/%u\n", db, idx);
    close(hfd);
    close(tfd);
}

static void
export_hnsw_upper_locked_out(int client_fd, const CuvsCmdFrame *cmd)
{
    uint32_t  db  = cmd->db_oid;
    uint32_t  idx = cmd->index_oid;
    uint32_t *adj  = NULL;
    float    *vecs = NULL;
    uint64_t *tids = NULL;
    size_t    n_vecs = 0;
    int       graph_degree = 0, vec_dim = 0;

    pthread_mutex_lock(&g_index_mutex);
    uint64_t lock_t0 = cuvs_hnsw_monotonic_us();
    IndexEntry *e = find_index(db, idx);
    if (!e || !e->valid || !e->handle || e->shard_count >= 2)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_NOT_FOUND,
                        "index not loaded or sharded (call after CREATE INDEX USING cagra)");
        return;
    }
    if (!entry_current_as(e, cmd, 1))   /* never export a build of another index or heap state */
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_NOT_CURRENT, ENTRY_NOT_CURRENT_TEXT);
        return;
    }
    int      gpu    = (int)e->gpu_device_id;
    uint32_t dim    = e->dim;
    uint32_t metric = e->metric;
    int64_t  n_reg  = e->n_vecs;
    if (cuvs_cagra_extract_adjacency(e->handle, &adj, &vecs, &n_vecs,
                                      &graph_degree, &vec_dim, gpu) != 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(adj); free(vecs);
        send_error(client_fd, "cuvs_cagra_extract_adjacency failed");
        return;
    }
    if ((int64_t)n_vecs != n_reg || n_vecs > UINT32_MAX || vec_dim != (int)dim)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(adj); free(vecs);
        send_error(client_fd, "graph rows or vector width do not match the registered index");
        return;
    }
    tids = malloc(n_vecs * sizeof(uint64_t));
    if (!tids)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(adj); free(vecs);
        send_error(client_fd, "out of memory for export");
        return;
    }
    memcpy(tids, e->tids, n_vecs * sizeof(uint64_t));
    uint64_t lock_held_us = cuvs_hnsw_monotonic_us() - lock_t0;
    pthread_mutex_unlock(&g_index_mutex);
    e = NULL;   /* not read again */
    (void)gpu;
    export_hnsw_upper_send(client_fd, db, idx, adj, vecs, tids, n_vecs, graph_degree, dim,
                           metric, lock_held_us);
}

/* Wait for the one running build, as long as the client still waits. False
 * when the client went away; true with g_upper_mutex held. */
static bool
export_hnsw_upper_enter(int client_fd, const CuvsCmdFrame *cmd)
{
    while (pthread_mutex_trylock(&g_upper_mutex) != 0)
    {
        if (client_gone(&client_fd))
        {
            LOG_INFO("[handle_export_hnsw_upper] %u/%u: client gone while queued\n",
                     cmd->db_oid, cmd->index_oid);
            return false;
        }
        (void)poll(NULL, 0, 50);
    }
    return true;
}

static void
handle_export_hnsw_upper(int client_fd, const CuvsCmdFrame *cmd)
{
    if (!export_hnsw_upper_enter(client_fd, cmd))
        return;
    export_hnsw_upper_locked_out(client_fd, cmd);
    pthread_mutex_unlock(&g_upper_mutex);
}

/* Add one page graph's brute-force copies on dev to a CACHE_STATS row. */
static void
page_cache_stats_bf(CuvsCacheStats *cs, const PageCagraGraph *page, int dev)
{
    if (page->gpu != dev)
        return;
    for (uint32_t precision = 0; precision < 2; ++precision)
        if (page->bf[precision])
        {
            cs->bf_vram_bytes += page->bf_bytes[precision];
            cs->bf_precision = precision;
        }
}

#ifdef CUVS_PAGE_FORMAT
/* ----------------------------------------------------------------
 * Page-format HNSW source exports (CUVS_OP_EXPORT_PAGE_*, cuvs_ipc.h).
 *
 * A page graph keeps no TID array, so the backend names the exact published
 * head and supplies the heap TIDs of its slots. It holds AccessShareLock on
 * the source index and has checked that the head has no pending position and
 * no dead slot. The export pins the registered graph of that head, reads it
 * without the registry lock and replies as the legacy opcode does.
 * ---------------------------------------------------------------- */
typedef struct PageExport
{
    CuvsPageSearchRequest request;
    uint64_t *tids;
    uint64_t rows;      /* graph rows exported: slots [0, rows) */
    PageGraphFoldRef ref;
    CuvsCagraIndex handle;
    int gpu;
    PageHnswFile hnsw_file;  /* EXPORT_PAGE_HNSW_FILE: copied under the registry lock */
    bool gpu_job;
} PageExport;

static const char *
page_export_name(uint32_t op)
{
    return op == CUVS_OP_EXPORT_PAGE_ADJACENCY ? "adjacency" :
        op == CUVS_OP_EXPORT_PAGE_HNSW_SHM ? "hnswlib" :
        op == CUVS_OP_EXPORT_PAGE_HNSW_FILE ? "hnswlib_file" : "upper";
}

/* Read the head and its slot TIDs. On failure the reply has been sent. */
static bool
page_export_read(int client_fd, const CuvsCmdFrame *cmd, PageExport *ex)
{
    CuvsTidsHeader header = {0};
    int tids_fd = -1, reader;
    FILE *file;
    bool valid;

    memset(ex, 0, sizeof(*ex));
    valid = cuvs_fd_recv(client_fd, &ex->request, sizeof(ex->request), &tids_fd) == 0 &&
        tids_fd >= 0 && ex->request.length == sizeof(ex->request) &&
        ex->request.resume_count == 0 && ex->request.resume_distance == 0 &&
        ex->request.reserved == 0 && ex->request.system_identifier &&
        ex->request.index_nonce && ex->request.base_nonce && ex->request.graph_nonce &&
        ex->request.n_slots > 0 && ex->request.n_slots <= INT32_MAX &&
        ex->request.tail == ex->request.folded && ex->request.dead_slots == 0 &&
        cmd->dim > 0 && cmd->dim <= 65535 && cmd->metric <= CUVS_METRIC_IP;
    /* Read the file only for a valid head. The duplicate shares the file
     * offset with the backend's descriptor, so read from the start. */
    reader = valid ? dup(tids_fd) : -1;
    if (tids_fd >= 0)
        close(tids_fd);
    file = reader >= 0 ? fdopen(reader, "rb") : NULL;
    if (file == NULL && reader >= 0)
        close(reader);
    valid = file != NULL && fseek(file, 0, SEEK_SET) == 0 &&
        cuvs_tids_read(file, &header, &ex->tids) == 0 &&
        (uint64_t) header.n_vecs == ex->request.n_slots &&
        header.dim == cmd->dim && header.metric == cmd->metric;
    if (file != NULL)
        fclose(file);
    if (!valid)
    {
        free(ex->tids);
        ex->tids = NULL;
        send_error(client_fd, "invalid page HNSW export request or TID file");
    }
    return valid;
}

/* Pin the registered graph of exactly that head and count the unlocked GPU
 * work that follows. On failure the TIDs are freed and the reply is sent. */
static bool
page_export_pin(int client_fd, const CuvsCmdFrame *cmd, PageExport *ex)
{
    uint32_t status = CUVS_STATUS_NOT_FOUND;
    const char *why = "the page graph of this head is not resident";
    uint64_t rows = 0;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    /* The backend inserts the slots past the graph rows from the heap. */
    const bool prefix_ok = cmd->n_vecs == CUVS_PAGE_EXPORT_PREFIX_OK;
#endif

    pthread_mutex_lock(&g_index_mutex);
    PageCagraGraph *graph = find_page_graph(cmd, &ex->request);
    if (graph && (graph->dim != cmd->dim || graph->metric != cmd->metric))
        graph = NULL;
    if (graph)
        rows = graph->n_slots;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (graph)
        rows = graph->boundary.graph_rows;
#endif
    if (!graph)
        status = CUVS_STATUS_NOT_FOUND;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    /* Recovery from an older checkpoint holds slots [graph_rows, n_slots) as
     * proxy vectors outside the graph. Export the graph rows only to a
     * backend that inserts the rest from the heap.
     *
     * Recovery gives a row it finds dead a copy of one live row's vector.
     * Exported, such a row keeps that vector if a later PostgreSQL boot finds
     * it live again, and the copies crowd the target's results around that
     * vector. Refuse a graph whose own rows carry placeholders; proxy rows,
     * which the backend reads from the heap instead, may. */
    else if (!prefix_ok && (graph->boundary.graph_rows != graph->n_slots || graph->proxy_rows ||
                            graph->placeholder_boot || graph->recovery_placeholders))
    {
        status = CUVS_STATUS_PAGE_GRAPH_PARTIAL;
        why = "the page graph of this head was restored without every slot as a graph row";
    }
    else if ((graph->placeholder_boot || graph->recovery_placeholders) &&
             !graph->proxy_placeholders_only)
    {
        status = CUVS_STATUS_PAGE_GRAPH_PLACEHOLDERS;
        why = "the page graph of this head was rebuilt with placeholder rows";
    }
    else if (rows == 0 || rows > graph->n_slots || (rows < graph->n_slots && !graph->proxy_rows))
    {
        status = CUVS_STATUS_ERROR;
        why = "the page graph of this head has an invalid graph row boundary";
    }
#endif
    else if (cmd->op == CUVS_OP_EXPORT_PAGE_HNSW_FILE &&
             (graph->folded != 0 || graph->graph_nonce != graph->base_nonce ||
              !graph->hnsw_file.path[0]))
    {
        status = CUVS_STATUS_PAGE_HNSW_FILE_ABSENT;
        why = "the page graph of this head has no hnswlib file from its build";
    }
    else if ((ex->handle = page_graph_fold_pin_locked(graph, &ex->ref)) != NULL)
    {
        ex->gpu = graph->gpu;
        ex->rows = rows;
        ex->hnsw_file = graph->hnsw_file;
        /* A file copy uses no GPU. Counting it would hold admission, folds
         * and BF allocation on every device for the duration of the copy. */
        ex->gpu_job = cmd->op != CUVS_OP_EXPORT_PAGE_HNSW_FILE;
        if (ex->gpu_job)
            ++g_unlocked_gpu_jobs;
        status = CUVS_STATUS_OK;
    }
    pthread_mutex_unlock(&g_index_mutex);
    if (status == CUVS_STATUS_OK)
    {
        LOG_INFO("[page_hnsw_export] op=%s db=%u index=%u graph_nonce=%016llx slots=%llu pinned graph_rows=%llu\n",
                 page_export_name(cmd->op), cmd->db_oid, cmd->index_oid,
                 (unsigned long long) ex->request.graph_nonce,
                 (unsigned long long) ex->request.n_slots, (unsigned long long) ex->rows);
        return true;
    }
    LOG_INFO("[page_hnsw_export] op=%s db=%u index=%u graph_nonce=%016llx status=%u: %s\n",
             page_export_name(cmd->op), cmd->db_oid, cmd->index_oid,
             (unsigned long long) ex->request.graph_nonce, status, why);
    free(ex->tids);
    ex->tids = NULL;
    send_error_code(client_fd, status, why);
    return false;
}

/* End the GPU work on the pinned graph. Unpin can dispose a retired graph. */
static void
page_export_unpin(PageExport *ex)
{
    if (ex->gpu_job)
    {
        pthread_mutex_lock(&g_index_mutex);
        --g_unlocked_gpu_jobs;
        pthread_mutex_unlock(&g_index_mutex);
        ex->gpu_job = false;
    }
    page_graph_fold_unpin(&ex->ref);
    ex->handle = NULL;
}

/* Copy the pinned graph and its vectors, which must hold ex->rows rows. */
static bool
page_export_extract(int client_fd, const CuvsCmdFrame *cmd, PageExport *ex, uint32_t **adj,
                    float **vecs, int *graph_degree)
{
    size_t n_vecs = 0;
    int vec_dim = 0;
    int rc;

    *adj = NULL;
    *vecs = NULL;
    rc = cuvs_cagra_extract_adjacency(ex->handle, adj, vecs, &n_vecs, graph_degree, &vec_dim,
                                      ex->gpu);
    page_export_unpin(ex);
    if (rc == 0 && n_vecs == ex->rows && vec_dim == (int) cmd->dim)
        return true;
    free(*adj);
    free(*vecs);
    free(ex->tids);
    *adj = NULL;
    *vecs = NULL;
    ex->tids = NULL;
    send_error(client_fd, rc != 0 ? "cuvs_cagra_extract_adjacency failed"
                                  : "page graph rows or vector width do not match its head");
    return false;
}

static void
handle_export_page_adjacency(int client_fd, const CuvsCmdFrame *cmd)
{
    PageExport ex;
    uint32_t *adj = NULL;
    float *vecs = NULL;
    int graph_degree = 0;

    if (!page_export_read(client_fd, cmd, &ex) || !page_export_pin(client_fd, cmd, &ex) ||
        !page_export_extract(client_fd, cmd, &ex, &adj, &vecs, &graph_degree))
        return;
    export_adjacency_send(client_fd, cmd->db_oid, cmd->index_oid, adj, vecs, ex.tids,
                          (size_t) ex.rows, graph_degree, cmd->dim, cmd->metric, 0);
}

static void
handle_export_page_hnsw_shm(int client_fd, const CuvsCmdFrame *cmd)
{
    PageExport ex;
    char path[64];
    int mfd, hrc, tids_fd = -1;

    if (cmd->k != CUVS_HNSW_EXPORT_PAIRED)
    {
        send_error(client_fd, "a page HNSW export always pairs its TID file");
        return;
    }
    if (!page_export_read(client_fd, cmd, &ex))
        return;
    /* An anonymous sealed memfd, as in handle_export_hnsw_shm. */
    mfd = memfd_create("pg_cuvs_hnsw", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (mfd < 0)
    {
        LOG_ERROR("[page_hnsw_export] memfd_create failed errno=%d\n", errno);
        free(ex.tids);
        send_error(client_fd, "memfd_create failed for hnsw sidecar");
        return;
    }
    if (!page_export_pin(client_fd, cmd, &ex))
    {
        close(mfd);
        return;
    }
    snprintf(path, sizeof(path), "/proc/self/fd/%d", mfd);
    hrc = cuvs_hnsw_serialize(ex.handle, path, ex.gpu);
    page_export_unpin(&ex);
    if (hrc == CUVS_HNSW_SERIALIZE_OK)
        tids_fd = hnsw_export_tids_fd((int64_t) ex.rows, cmd->dim, cmd->metric, ex.tids);
    free(ex.tids);
    export_hnsw_shm_send(client_fd, cmd->db_oid, cmd->index_oid, mfd, hrc, true, tids_fd);
}

/* Copy the recorded hnswlib file into a memfd that export_hnsw_shm_send
 * seals, and verify the copy against the build's CRC-32. Returns OK, FILE_ABSENT
 * when the file is gone or is not the recorded one, or FILE_IO with *error_number. */
static uint32_t
page_export_copy_hnsw_file(const PageHnswFile *file, int target, int *error_number)
{
    struct stat st;
    off_t offset = 0;
    void *map;
    uint32_t crc;
    int source;

    *error_number = 0;
    source = open(file->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (source < 0)
    {
        *error_number = errno;
        return errno == ENOENT ? CUVS_STATUS_PAGE_HNSW_FILE_ABSENT : CUVS_STATUS_PAGE_HNSW_FILE_IO;
    }
    if (fstat(source, &st) != 0)
    {
        *error_number = errno;
        close(source);
        return CUVS_STATUS_PAGE_HNSW_FILE_IO;
    }
    if (!S_ISREG(st.st_mode) || (uint64_t) st.st_dev != file->device ||
        (uint64_t) st.st_ino != file->inode || (uint64_t) st.st_size != file->bytes)
    {
        close(source);
        return CUVS_STATUS_PAGE_HNSW_FILE_ABSENT;
    }
    while ((uint64_t) offset < file->bytes)
    {
        ssize_t n = sendfile(target, source, &offset, (size_t) (file->bytes - (uint64_t) offset));

        if (n < 0 && errno == EINTR)
            continue;
        if (n > 0)
            continue;
        if (n < 0 && (errno == EINVAL || errno == ENOSYS))
        {
            /* No in-kernel copy for this pair: read and write. */
            char buffer[1 << 16];
            ssize_t got = pread(source, buffer, sizeof(buffer), offset);

            if (got < 0 && errno == EINTR)
                continue;
            if (got > 0)
            {
                if (write_all_fd(target, buffer, (size_t) got) == 0)
                {
                    offset += got;
                    continue;
                }
                n = -1;
            }
            else
                n = got;
        }
        /* A short source (n == 0) changed after its identity was checked. */
        *error_number = n < 0 ? errno : EIO;
        close(source);
        return CUVS_STATUS_PAGE_HNSW_FILE_IO;
    }
    close(source);
    map = mmap(NULL, (size_t) file->bytes, PROT_READ, MAP_SHARED, target, 0);
    if (map == MAP_FAILED)
    {
        *error_number = errno;
        return CUVS_STATUS_PAGE_HNSW_FILE_IO;
    }
    crc = cuvs_crc32(map, (size_t) file->bytes);
    munmap(map, (size_t) file->bytes);
    return crc == file->crc ? CUVS_STATUS_OK : CUVS_STATUS_PAGE_HNSW_FILE_ABSENT;
}

/* Mode hnswlib_file: the reply of handle_export_page_hnsw_shm, with the file
 * that this head's build serialized instead of a new serialization. */
static void
handle_export_page_hnsw_file(int client_fd, const CuvsCmdFrame *cmd)
{
    PageExport ex;
    int mfd, tids_fd = -1, error_number;
    uint32_t status;

    if (cmd->k != CUVS_HNSW_EXPORT_PAIRED)
    {
        send_error(client_fd, "a page HNSW export always pairs its TID file");
        return;
    }
    if (!page_export_read(client_fd, cmd, &ex))
        return;
    mfd = memfd_create("pg_cuvs_hnsw", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (mfd < 0)
    {
        LOG_ERROR("[page_hnsw_export] memfd_create failed errno=%d\n", errno);
        free(ex.tids);
        send_error(client_fd, "memfd_create failed for hnsw sidecar");
        return;
    }
    if (!page_export_pin(client_fd, cmd, &ex))
    {
        close(mfd);
        return;
    }
    status = page_export_copy_hnsw_file(&ex.hnsw_file, mfd, &error_number);
    page_export_unpin(&ex);
    if (status != CUVS_STATUS_OK)
    {
        LOG_ERROR("[page_hnsw_export] %u/%u hnswlib file %s: %s errno=%d\n",
                  cmd->db_oid, cmd->index_oid, ex.hnsw_file.path,
                  status == CUVS_STATUS_PAGE_HNSW_FILE_ABSENT ? "does not match its build record"
                                                               : "cannot be copied",
                  error_number);
        close(mfd);
        free(ex.tids);
        send_error_code(client_fd, (int) status,
                        status == CUVS_STATUS_PAGE_HNSW_FILE_ABSENT
                        ? "the build's hnswlib file does not match its record"
                        : "cannot copy the build's hnswlib file");
        return;
    }
    tids_fd = hnsw_export_tids_fd((int64_t) ex.rows, cmd->dim, cmd->metric, ex.tids);
    free(ex.tids);
    export_hnsw_shm_send(client_fd, cmd->db_oid, cmd->index_oid, mfd, CUVS_HNSW_SERIALIZE_OK,
                         true, tids_fd);
}

static void
handle_export_page_hnsw_upper(int client_fd, const CuvsCmdFrame *cmd)
{
    PageExport ex;
    uint32_t *adj = NULL;
    float *vecs = NULL;
    int graph_degree = 0;

    /* Queue without a pin: a waiting export must not hold a graph or count
     * as unlocked GPU work. */
    if (!page_export_read(client_fd, cmd, &ex))
        return;
    if (!export_hnsw_upper_enter(client_fd, cmd))
    {
        free(ex.tids);
        return;
    }
    if (page_export_pin(client_fd, cmd, &ex) &&
        page_export_extract(client_fd, cmd, &ex, &adj, &vecs, &graph_degree))
        export_hnsw_upper_send(client_fd, cmd->db_oid, cmd->index_oid, adj, vecs, ex.tids,
                               (size_t) ex.rows, graph_degree, cmd->dim,
                               cmd->metric, 0);
    pthread_mutex_unlock(&g_upper_mutex);
}
#endif

/* ----------------------------------------------------------------
 * Handle CACHE_STATS command (CUVS_OP_CACHE_STATS): per-GPU counters.
 * Phase 3E: one CuvsCacheStats row per usable GPU device.
 * ---------------------------------------------------------------- */
static void
handle_cache_stats(int client_fd)
{
    CuvsCacheStats rows[CUVS_MAX_GPUS];
    int n_rows = 0;

    pthread_mutex_lock(&g_index_mutex);
    int n = n_usable_gpus();
    for (int gi = 0; gi < n && n_rows < CUVS_MAX_GPUS; gi++)
    {
        int dev = usable_gpu(gi);
        CuvsCacheStats *cs = &rows[n_rows++];
        memset(cs, 0, sizeof(*cs));
        cs->gpu_device_id    = (uint32_t)dev;
        cs->hits             = g_cache_hits[dev];
        cs->misses           = g_cache_misses[dev];
        cs->evictions        = g_cache_evictions[dev];
        cs->reloads          = g_cache_reloads[dev];
        cs->persist_failures = g_cache_persist_fail[dev];
        cs->resident_count   = 0;
        for (int j = 0; j < g_n_indexes; j++)
        {
            IndexEntry *ej = &g_indexes[j];
            if (!ej->valid)
                continue;
            if (ej->shard_count >= 2)
            {
                /* Count each shard resident on this device. */
                for (int s = 0; s < ej->shard_count; s++)
                    if (ej->shards[s].valid &&
                        ej->shards[s].gpu_device_id == (uint32_t)dev)
                    {
                        cs->resident_count++;
                        /* Phase 3L: per-shard resident brute-force index VRAM. */
                        if (ej->shards[s].bf_idx)
                        {
                            cs->bf_vram_bytes += ej->shards[s].bf_vram_bytes;
                            cs->bf_precision = ej->bf_precision;
                        }
                    }
            }
            else if (ej->gpu_device_id == (uint32_t)dev)
            {
                cs->resident_count++;
                /* Phase 3L: unsharded resident brute-force index VRAM. */
                if (ej->main_bf_idx)
                {
                    cs->bf_vram_bytes += ej->main_bf_vram_bytes;
                    cs->bf_precision = ej->bf_precision;
                }
            }
        }
        /* #297: page-format brute-force copies, on registered graphs and on
         * fold ancestors that still serve older snapshots. A retired graph
         * awaiting its last unpin stays only in vram_used_bytes. */
        for (const PageCagraGraph *page = g_page_graphs; page; page = page->next)
            page_cache_stats_bf(cs, page, dev);
        for (const PageCagraGraph *page = g_page_ancestors; page; page = page->next)
            page_cache_stats_bf(cs, page, dev);
        cs->vram_used_bytes  = total_vram_used(dev);
        cs->vram_budget_bytes = g_max_vram_per_gpu[dev];
    }
    pthread_mutex_unlock(&g_index_mutex);

    CuvsReplyHeader hdr = {0};
    hdr.status    = CUVS_STATUS_OK;
    hdr.n_results = (uint32_t)n_rows;
    send_all(client_fd, &hdr, sizeof(hdr));
    if (n_rows > 0)
        send_all(client_fd, rows, (size_t)n_rows * sizeof(CuvsCacheStats));
}

/* ----------------------------------------------------------------
 * Handle SHARD_STATS command (CUVS_OP_SHARD_STATS): per-shard rows for every
 * resident sharded index in the requesting database (Phase 3F).
 * ---------------------------------------------------------------- */
static void
handle_shard_stats(int client_fd, const CuvsCmdFrame *cmd)
{
    pthread_mutex_lock(&g_index_mutex);

    /* Count shard rows first so we can size the reply buffer. */
    int total = 0;
    for (int i = 0; i < g_n_indexes; i++)
    {
        IndexEntry *e = &g_indexes[i];
        if (!e->valid || e->shard_count < 2)
            continue;
        if (e->db_oid != cmd->db_oid)
            continue;
        if (cmd->index_oid != 0 && e->index_oid != cmd->index_oid)
            continue;
        total += e->shard_count;
    }

    CuvsShardStats *rows = (total > 0) ? malloc((size_t)total * sizeof(CuvsShardStats))
                                       : NULL;
    int n = 0;
    if (rows)
    {
        for (int i = 0; i < g_n_indexes; i++)
        {
            IndexEntry *e = &g_indexes[i];
            if (!e->valid || e->shard_count < 2)
                continue;
            if (e->db_oid != cmd->db_oid)
                continue;
            if (cmd->index_oid != 0 && e->index_oid != cmd->index_oid)
                continue;
            for (int s = 0; s < e->shard_count; s++)
            {
                ShardEntry *se = &e->shards[s];
                CuvsShardStats *r = &rows[n++];
                r->db_oid        = e->db_oid;
                r->index_oid     = e->index_oid;
                r->shard_id      = se->shard_id;
                r->gpu_device_id = se->gpu_device_id;
                r->n_vecs        = se->n_vecs;
                r->tid_offset    = se->tid_offset;
                r->vram_bytes    = se->vram_bytes;
                r->search_count  = se->search_count;
                r->error_count   = se->error_count;
                r->resident      = (uint32_t)(se->valid ? 1 : 0);
                r->last_status   = se->last_status;
            }
        }
    }

    pthread_mutex_unlock(&g_index_mutex);

    CuvsReplyHeader hdr = {0};
    hdr.status    = CUVS_STATUS_OK;
    hdr.n_results = (uint32_t)n;
    send_all(client_fd, &hdr, sizeof(hdr));
    if (n > 0)
        send_all(client_fd, rows, (size_t)n * sizeof(CuvsShardStats));
    free(rows);
}

/* ----------------------------------------------------------------
 * ADR-073: handle_build_flat — build a standalone flat (vectors-only) index.
 *
 * Persists .tids + .vectors ONLY (no .cagra graph) and registers a brute-force-
 * only entry (handle == NULL, is_flat = 1). It does NOT call finish_build_commit
 * (which serializes a CAGRA handle). The corpus handoff mirrors handle_build
 * (memfd via SCM_RIGHTS, or named shm) because the backend builds the flat corpus
 * with the same cuvs_corpus tiers. The resident GPU BF over .vectors is built
 * lazily on the first search (refresh_main_bf_cache). n_vecs >= 1 is allowed
 * (brute-force needs no neighborhood graph), reconciled with the load validator
 * (cuvs_tids_read requires n > 0).
 * ---------------------------------------------------------------- */
static void
handle_build_flat(int client_fd, const CuvsCmdFrame *cmd)
{
    char index_dir[256] = {0};
    int  passed_fd = -1;
    if (cuvs_fd_recv(client_fd, index_dir, sizeof(index_dir), &passed_fd) < 0)
    {
        send_error(client_fd, "recv index_dir failed");
        return;
    }

    if (cmd->n_vecs < 1 || cmd->dim == 0)
    {
        if (passed_fd >= 0) close(passed_fd);
        send_error(client_fd, "flat build needs at least 1 vector");
        return;
    }
    {
        size_t per_vec = (size_t)cmd->dim * sizeof(float) + sizeof(uint64_t);
        if ((size_t)cmd->n_vecs > SIZE_MAX / per_vec)
        {
            if (passed_fd >= 0) close(passed_fd);
            send_error(client_fd, "build payload size overflow");
            return;
        }
    }

    size_t vec_bytes = (size_t)cmd->n_vecs * cmd->dim * sizeof(float);
    size_t tid_bytes = (size_t)cmd->n_vecs * sizeof(uint64_t);
    size_t total     = vec_bytes + tid_bytes;

    /* Corpus handoff (memfd tier via SCM_RIGHTS, else named shm) — same as
     * handle_build. */
    void *mem;
    if (passed_fd >= 0)
    {
        LOG_INFO("[handle_build_flat] corpus via memfd(SCM_RIGHTS) fd=%d total=%zu\n",
                 passed_fd, total);
        mem = shm_map_read_passed(passed_fd, total);
        close(passed_fd);
    }
    else
    {
        LOG_INFO("[handle_build_flat] corpus via shm_open(%s)\n", cmd->shm_key);
        int shm_fd = shm_open(cmd->shm_key, O_RDONLY, 0);
        if (shm_fd < 0)
        {
            send_error(client_fd, "shm_open failed");
            return;
        }
        if (!shm_check_peer_owner(shm_fd, g_peer_uid))   /* #87 finding 1 */
        {
            close(shm_fd);
            send_error(client_fd, "shm owner mismatch");
            return;
        }
        mem = shm_map_read(shm_fd, total);
        close(shm_fd);
    }
    if (mem == MAP_FAILED)
    {
        send_error(client_fd, "mmap failed");
        return;
    }

    const float    *vecs    = (const float *)mem;
    const uint64_t *tids_in = (const uint64_t *)((const char *)mem + vec_bytes);

    /* ADR-073 VRAM no-fit gate: the resident BF over .vectors needs N*dim*bytes of
     * VRAM at search time (non-evicting). If the corpus cannot fit ANY GPU's
     * configured budget even as float16, fail the build with a DISTINCT, actionable
     * message — far clearer than letting every later search fail with the generic
     * "sidecar missing or stale". A float32-only overflow is a non-fatal advisory.
     * Budget-only check (config, not live free VRAM); dynamic shortfalls still
     * surface at search time via refresh_main_bf_cache. */
    {
        size_t need_f32 = vec_bytes;
        size_t need_f16 = vec_bytes / 2;
        size_t max_budget = 0;
        int    unlimited = 0;
        int    ng = n_usable_gpus();
        for (int i = 0; i < ng; i++)
        {
            size_t b = g_max_vram_per_gpu[usable_gpu(i)];
            if (b == 0) { unlimited = 1; break; }   /* an unlimited GPU can hold it */
            if (b > max_budget) max_budget = b;
        }
        if (!unlimited && max_budget > 0 && need_f16 > max_budget)
        {
            munmap(mem, total);
            CuvsReplyHeader hdr = {0};
            hdr.status = CUVS_STATUS_OOM_FALLBACK;
            snprintf(hdr.error, sizeof(hdr.error),
                     "flat corpus %zu MB (float16 %zu MB) exceeds the GPU VRAM budget "
                     "(%zu MB); shard the table or use a cagra/ivfpq index",
                     need_f32 / (1024*1024), need_f16 / (1024*1024),
                     max_budget / (1024*1024));
            LOG_WARN("[handle_build_flat] %u/%u %s\n", cmd->db_oid, cmd->index_oid, hdr.error);
            send_all(client_fd, &hdr, sizeof(hdr));
            return;
        }
        if (!unlimited && max_budget > 0 && need_f32 > max_budget)
            LOG_WARN("[handle_build_flat] %u/%u corpus %zu MB exceeds VRAM budget as "
                     "float32; use WITH (precision='float16') for brute-force search\n",
                     cmd->db_oid, cmd->index_oid, need_f32 / (1024*1024));
    }

    /* --- Disk persistence: .tids + .vectors (tmp + rename). Our own commit,
     * NOT finish_build_commit (which serializes a .cagra graph). --- */
    const char *save_dir = (index_dir[0] != '\0') ? index_dir : g_index_dir;
    mkdir(save_dir, 0700);

    uint64_t *new_tids = malloc(tid_bytes);
    if (!new_tids)
    {
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "malloc tids failed");
        return;
    }
    memcpy(new_tids, tids_in, tid_bytes);

    /* Generation token: this build's .tids body CRC, embedded in .vectors so the
     * loader rejects a torn (stale) sidecar after a crash. */
    uint32_t tids_gen = cuvs_crc32(new_tids, (size_t)cmd->n_vecs * sizeof(uint64_t));

    char tids_final[512], vecs_final[512], stage_dir[576];
    char tids_tmp[sizeof(stage_dir) + sizeof("/tids")];
    char vecs_tmp[sizeof(stage_dir) + sizeof("/vectors")];
    tids_file_path(tids_final, sizeof(tids_final), save_dir, cmd->db_oid, cmd->index_oid);
    vectors_file_path(vecs_final, sizeof(vecs_final), save_dir, cmd->db_oid, cmd->index_oid);
    /* A canceled owner can release its PG lock while this daemon thread
     * still holds the old corpus. A retry must use its own staged pair. */
    int stage_len = snprintf(stage_dir, sizeof(stage_dir), "%s/.flat-build-XXXXXX", save_dir);
    if (stage_len < 0 || (size_t) stage_len >= sizeof(stage_dir) || !mkdtemp(stage_dir))
    {
        free(new_tids);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED, "flat staging directory failed");
        return;
    }
    snprintf(tids_tmp, sizeof(tids_tmp), "%s/tids", stage_dir);
    snprintf(vecs_tmp, sizeof(vecs_tmp), "%s/vectors", stage_dir);

    /* .vectors (float32 body + generation token) while the corpus is still mapped. */
    {
        FILE *vf = fopen(vecs_tmp, "wb");
        int vok = (vf != NULL);
        if (vok) fchmod_sidecar(vf, vecs_tmp);
        if (vok && cuvs_vectors_write(vf, cmd->n_vecs, cmd->dim, cmd->metric, tids_gen, vecs) != 0)
            vok = 0;
        if (vok && fflush(vf) != 0) vok = 0;
        if (vok && fsync(fileno(vf)) != 0) vok = 0;
        if (vf && fclose(vf) != 0) vok = 0;
        if (!vok)
        {
            unlink(vecs_tmp);
            rmdir(stage_dir);
            free(new_tids);
            munmap(mem, total);
            send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED, "flat .vectors persist failed");
            return;
        }
    }
    munmap(mem, total);

    if (write_tids_atomic(tids_tmp, cmd->n_vecs, cmd->dim, cmd->metric, new_tids) != 0)
    {
        unlink(vecs_tmp);
        rmdir(stage_dir);
        free(new_tids);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED, "flat .tids persist failed");
        return;
    }

    if (!build_publish_allowed(client_fd))
    {
        LOG_WARN("[handle_build_flat] %u/%u: BUILD publication was not approved\n",
                 cmd->db_oid, cmd->index_oid);
        unlink(vecs_tmp); unlink(tids_tmp);
        rmdir(stage_dir);
        free(new_tids);
        send_error_code(client_fd, CUVS_STATUS_ERROR, "BUILD publication was not approved");
        return;
    }

    pthread_mutex_lock(&g_index_mutex);
    /* Commit: rename .vectors then .tids. On a failure, unlink both so a partial
     * (e.g. .vectors but no .tids) never registers — load_index needs .tids. */
    if (rename(vecs_tmp, vecs_final) != 0)
    {
        unlink(vecs_tmp); unlink(tids_tmp);
        rmdir(stage_dir);
        free(new_tids);
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED, "flat .vectors rename failed");
        return;
    }
    if (rename(tids_tmp, tids_final) != 0)
    {
        unlink(tids_tmp); unlink(vecs_final);
        rmdir(stage_dir);
        free(new_tids);
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED, "flat .tids rename failed");
        return;
    }
    rmdir(stage_dir);
    {
        int dir_fd = open(save_dir, O_RDONLY);
        if (dir_fd >= 0) { fsync(dir_fd); close(dir_fd); }
    }

    /* Remove what a prior build of another kind left for this OID so load_index unambiguously takes the flat branch. */
    remove_other_kind_artifacts(save_dir, cmd->db_oid, cmd->index_oid, ART_REMOVED_BY_BUILD_FLAT, 0);

    /* Register (or replace) in the hot registry — handle == NULL, is_flat = 1. */
    {
        int fgpu = pick_gpu_for_index(0);
        if (fgpu < 0) fgpu = usable_gpu(0);
        IndexEntry *existing = find_index(cmd->db_oid, cmd->index_oid);
        if (existing)
        {
            IndexEntry old_build;
            entry_detach(existing, &old_build);   /* shards included (they were overwritten with NULL before) */
            existing->ivfpq_n_vecs   = 0;
            existing->ivfpq_vram_bytes = 0;
            existing->tids           = new_tids;
            existing->dim            = cmd->dim;
            existing->metric         = cmd->metric;
            existing->n_vecs         = cmd->n_vecs;
            existing->vram_bytes     = 0;
            existing->shard_count    = 0;
            existing->shards         = NULL;
            existing->inflight       = 0;
            existing->gpu_device_id  = (uint32_t) fgpu;
            existing->last_search    = time(NULL);
            existing->index_rfn = cmd->index_relfilenode;
            existing->heap_rfn = cmd->heap_relfilenode;
            existing->identity_legacy = 0;
            existing->valid          = 1;
            existing->stale          = 0;
            existing->stale_since    = 0;
            existing->n_extended     = 0;
            existing->compact_count  = 0;
            existing->last_compact_at = 0;
            existing->warmup_state   = WARMUP_HOT;
            existing->last_search_mode = 3; /* gpu_bf */
            build_rev_tid_map(existing);
            reset_entry_stats(existing);
            existing->is_flat        = 1;   /* MUST be after reset_entry_stats */
            entry_release(&old_build);
        }
        else
        {
            g_cur_requester_idx = cmd->index_oid;
            if (g_n_indexes >= g_max_indexes)
                (void) make_slot(fgpu, CUVS_RQ_BUILD_FLAT);
            if (g_n_indexes >= g_max_indexes)
            {
                /* Soft cap: artifacts durable on disk; reload on demand. */
                LOG_WARN("[handle_build_flat] registry full; %u/%u persisted, reload on demand\n",
                         cmd->db_oid, cmd->index_oid);
                free(new_tids);
                pthread_mutex_unlock(&g_index_mutex);
                CuvsReplyHeader hdr_ok = {0};
                hdr_ok.status = CUVS_STATUS_OK;
                send_all(client_fd, &hdr_ok, sizeof(hdr_ok));
                return;
            }
            IndexEntry *e = registry_new_slot();
            e->db_oid          = cmd->db_oid;
            e->index_oid       = cmd->index_oid;
            e->dim             = cmd->dim;
            e->metric          = cmd->metric;
            e->n_vecs          = cmd->n_vecs;
            e->handle          = NULL;
            e->ivfpq_handle    = NULL;
            e->ivfpq_n_vecs    = 0;
            e->ivfpq_vram_bytes = 0;
            e->tids            = new_tids;
            e->rev_tids        = NULL;
            e->rev_item_ids    = NULL;
            build_rev_tid_map(e);
            e->vram_bytes      = 0;
            e->last_search     = time(NULL);
            e->index_rfn = cmd->index_relfilenode;
            e->heap_rfn = cmd->heap_relfilenode;
            e->identity_legacy = 0;
            e->valid           = 1;
            e->stale           = 0;
            e->stale_since     = 0;
            e->shard_count     = 0;
            e->shards          = NULL;
            e->inflight        = 0;
            e->gpu_device_id   = (uint32_t) fgpu;
            e->delta_idx = NULL; e->delta_rows = NULL; e->n_delta = 0;
            e->delta_generation = 0; e->delta_file = (DeltaFileStamp) {0}; e->delta_vram_bytes = 0;
            e->delta_tids_file = (DeltaFileStamp) {0};
            e->delta_n_indexed = 0; e->delta_revision = 0;
            e->main_bf_idx = NULL; e->main_bf_n = 0; e->main_bf_vram_bytes = 0;
            e->main_bf_mtime = 0; e->main_bf_generation = 0; e->bf_precision = 0;
            e->hnsw_idx        = NULL;
            e->n_extended      = 0;
            e->compact_count   = 0;
            e->last_compact_at = 0;
            e->warmup_state    = WARMUP_HOT;
            e->last_search_mode = 3; /* gpu_bf */
            reset_entry_stats(e);
            e->is_flat         = 1;   /* MUST be after reset_entry_stats */
        }
    }
    pthread_mutex_unlock(&g_index_mutex);

    LOG_INFO("pg_cuvs_server: built flat index %u/%u (%lld vecs, %zu MB on disk)\n",
             cmd->db_oid, cmd->index_oid, (long long)cmd->n_vecs, vec_bytes / (1024*1024));

    CuvsReplyHeader ok = {0};
    ok.status = CUVS_STATUS_OK;
    send_all(client_fd, &ok, sizeof(ok));
}

/* ----------------------------------------------------------------
 * 3P: handle_build_ivfpq — build an IVF-PQ index from the corpus in shm.
 *
 * Follows the same mmap-corpus / write_tids_atomic / serialize / registry
 * pattern as handle_build's unsharded path, but produces .tids + .ivfpq
 * instead of .tids + .cagra. No shard/hnsw/delta support in initial release.
 * ---------------------------------------------------------------- */
static void
handle_build_ivfpq(int client_fd, const CuvsCmdFrame *cmd)
{
    clear_build_notices();
    char index_dir[256] = {0};
    int  passed_fd = -1;
    if (cuvs_fd_recv(client_fd, index_dir, sizeof(index_dir), &passed_fd) < 0)
    {
        send_error(client_fd, "recv index_dir failed");
        return;
    }
    if (passed_fd >= 0) close(passed_fd);   /* IVF-PQ always uses shm tier */

    if (cmd->n_vecs < 1 || cmd->dim == 0)
    {
        send_error(client_fd, "IVF-PQ build needs at least 1 vector");
        return;
    }
    if (rows_bytes_overflow(cmd->n_vecs, cmd->dim))
    {
        send_error(client_fd, "IVF-PQ build: the request's rows overflow a segment length");
        return;
    }

    size_t vec_bytes = (size_t)cmd->n_vecs * cmd->dim * sizeof(float);
    size_t tid_bytes = (size_t)cmd->n_vecs * sizeof(uint64_t);
    size_t total     = vec_bytes + tid_bytes;

    int shm_fd = shm_open(cmd->shm_key, O_RDONLY, 0);
    if (shm_fd < 0)
    {
        send_error(client_fd, "shm_open failed");
        return;
    }
    if (!shm_check_peer_owner(shm_fd, g_peer_uid))   /* #87 finding 1 */
    {
        close(shm_fd);
        send_error(client_fd, "shm owner mismatch");
        return;
    }
    void *mem = shm_map_read(shm_fd, total);
    close(shm_fd);
    if (mem == MAP_FAILED)
    {
        send_error(client_fd, "mmap failed");
        return;
    }

    const float    *vecs    = (const float *)mem;
    const uint64_t *tids_in = (const uint64_t *)((const char *)mem + vec_bytes);

    uint32_t pq_dim  = cmd->pq_dim  ? cmd->pq_dim  : (uint32_t)((cmd->dim + 1) / 2);
    uint32_t pq_bits = cmd->pq_bits ? cmd->pq_bits : 8;
    /* IVF-PQ VRAM ~ n_vecs * pq_dim * pq_bits/8 (PQ codes only, no raw vecs) */
    size_t needed = (size_t)cmd->n_vecs * pq_dim * (pq_bits / 8 + 1);

    pthread_mutex_lock(&g_index_mutex);
    if (!page_wait_before_build_locked(client_fd, cmd, "BUILD_IVFPQ"))
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        return;
    }
    /* I3 (C5, UC-2 (a)): IVF-PQ admission rejections carry err_out; its own
     * estimate is unchanged (C3's N applies to CAGRA). */
    CuvsAdmissionFields rej;
    AdmitLine al = {.op = "BUILD_IVFPQ", .path = "ivfpq", .algo = "ivf_pq", .gpu = -1,
                    .db = cmd->db_oid, .idx = cmd->index_oid, .dim = cmd->dim,
                    .n = cmd->n_vecs, .final = needed, .needed = needed};
    int target_gpu = pick_gpu_for_build(needed, CUVS_RQ_BUILD_IVFPQ);
    if (target_gpu < 0)
    {
        admission_fill(&rej, CUVS_ADMISSION_AR0, needed, -1);
        log_admit(&al, CUVS_ADMISSION_AR0);
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK,
                              "IVF-PQ index too large for any GPU VRAM budget", &rej);
        return;
    }
    g_cur_requester_idx = cmd->index_oid;
    al.gpu = target_gpu;
    al.pending_before = g_pending_rmm_build_vram[target_gpu];
    al.evictions_before = g_cache_evictions[target_gpu];
    if (physical_build_check(target_gpu, "BUILD_IVFPQ", cmd, &rej))
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK,
                              "GPU physical memory pressure; retry later", &rej);
        return;
    }
    int admit_rc = ensure_vram(needed, target_gpu, CUVS_RQ_BUILD_IVFPQ, &rej, &al);
    note_build_admission(cmd->db_oid, cmd->index_oid, needed, target_gpu,
                         admit_rc == 0, 0);
    if (admit_rc < 0)
    {
        char legacy[128];
        log_admit(&al, rej.reason);
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        snprintf(legacy, sizeof(legacy), "VRAM exhausted on GPU %d after eviction",
                 target_gpu);
        send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK, legacy, &rej);
        return;
    }
    log_admit(&al, CUVS_ADMISSION_NONE);

    LOG_DEBUG("[handle_build_ivfpq] building n_vecs=%lld dim=%u n_lists=%u pq_bits=%u pq_dim=%u gpu=%d\n",
              (long long)cmd->n_vecs, cmd->dim, cmd->n_lists, pq_bits, pq_dim, target_gpu);

    log_build_begin(&al);
    al.build_started_us = admission_mono_us();
    CuvsIvfPqIndex new_handle = NULL;
    int build_rc = cuvs_ivfpq_build(vecs, cmd->n_vecs, (int)cmd->dim, cmd->metric,
                                    cmd->n_lists, pq_bits, pq_dim,
                                    target_gpu, &new_handle);
    al.build_finished_us = admission_mono_us();
    log_build_end(&al, NULL, build_rc == 0 && new_handle != NULL,
                  build_rc == 0 && new_handle ? "built" : "failed");
    if (build_rc != 0 || !new_handle)
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "cuvs_ivfpq_build failed");
        return;
    }

    uint64_t *new_tids = malloc(tid_bytes);
    if (!new_tids)
    {
        cuvs_ivfpq_free(new_handle, target_gpu);
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "malloc tids failed");
        return;
    }
    memcpy(new_tids, tids_in, tid_bytes);
    munmap(mem, total);

    const char *save_dir = (index_dir[0] != '\0') ? index_dir : g_index_dir;
    mkdir(save_dir, 0700);

    char tids_final[512], tids_tmp[576];
    char ivfpq_final[512], ivfpq_tmp[576];
    tids_file_path(tids_final, sizeof(tids_final), save_dir, cmd->db_oid, cmd->index_oid);
    ivfpq_file_path(ivfpq_final, sizeof(ivfpq_final), save_dir, cmd->db_oid, cmd->index_oid);
    snprintf(tids_tmp,  sizeof(tids_tmp),  "%s.tmp", tids_final);
    snprintf(ivfpq_tmp, sizeof(ivfpq_tmp), "%s.tmp", ivfpq_final);

    if (write_tids_atomic(tids_tmp, cmd->n_vecs, cmd->dim, cmd->metric, new_tids) != 0)
        goto persist_fail;

    if (cuvs_ivfpq_serialize(new_handle, ivfpq_tmp, target_gpu) != 0)
    {
        LOG_ERROR("[handle_build_ivfpq] cuvs_ivfpq_serialize FAILED\n");
        goto persist_fail;
    }

    if (!build_publish_allowed(client_fd))
    {
        LOG_WARN("[handle_build_ivfpq] %u/%u: BUILD publication was not approved\n",
                 cmd->db_oid, cmd->index_oid);
        goto persist_fail;
    }

    if (rename(tids_tmp, tids_final) != 0)
        goto persist_fail;
    if (rename(ivfpq_tmp, ivfpq_final) != 0)
    {
        unlink(tids_final);
        goto persist_fail;
    }

    {
        int dir_fd = open(save_dir, O_RDONLY);
        if (dir_fd >= 0) { fsync(dir_fd); close(dir_fd); }
    }

    /* Remove what a prior build of another kind left for this OID so load_index takes the IVF-PQ path. */
    remove_other_kind_artifacts(save_dir, cmd->db_oid, cmd->index_oid, ART_REMOVED_BY_BUILD_IVFPQ, 0);

    /* Register (or replace) in the hot index registry. */
    {
        IndexEntry *existing = find_index(cmd->db_oid, cmd->index_oid);
        if (existing)
        {
            IndexEntry old_build;
            entry_detach(existing, &old_build);   /* shards included (they were left on the entry before) */
            existing->ivfpq_handle   = new_handle;
            existing->ivfpq_n_vecs   = cmd->n_vecs;
            existing->ivfpq_vram_bytes = needed;
            existing->tids           = new_tids;
            existing->dim            = cmd->dim;
            existing->metric         = cmd->metric;
            existing->n_vecs         = cmd->n_vecs;
            existing->vram_bytes     = needed;
            existing->gpu_device_id  = (uint32_t)target_gpu;
            existing->last_search    = time(NULL);
            existing->index_rfn = cmd->index_relfilenode;
            existing->heap_rfn = cmd->heap_relfilenode;
            existing->identity_legacy = 0;
            existing->valid          = 1;
            existing->stale          = 0;
            existing->stale_since    = 0;
            existing->last_search_mode = 5; /* ivfpq */
            reset_entry_stats(existing);
            existing->n_extended = 0;
            build_rev_tid_map(existing);
            entry_release(&old_build);
        }
        else
        {
            g_cur_requester_idx = cmd->index_oid;
            if (g_n_indexes >= g_max_indexes)
                (void) make_slot(target_gpu, CUVS_RQ_BUILD_IVFPQ);
            if (g_n_indexes >= g_max_indexes)
            {
                /* Soft cap: artifacts durable on disk, defer to reload-on-demand
                 * (load_index reloads IVF-PQ). Don't roll back; reply OK. */
                LOG_WARN("[handle_build_ivfpq] registry full; %u/%u persisted, will reload on demand\n",
                         cmd->db_oid, cmd->index_oid);
                cuvs_ivfpq_free(new_handle, target_gpu);
                free(new_tids);
                pthread_mutex_unlock(&g_index_mutex);
                {
                    CuvsReplyHeader hdr_ok = {0};
                    hdr_ok.status = CUVS_STATUS_OK;
                    send_foreground_reply(client_fd, &hdr_ok);
                }
                return;
            }
            IndexEntry *e = registry_new_slot();
            e->db_oid          = cmd->db_oid;
            e->index_oid       = cmd->index_oid;
            e->dim             = cmd->dim;
            e->metric          = cmd->metric;
            e->n_vecs          = cmd->n_vecs;
            e->handle          = NULL;
            e->ivfpq_handle    = new_handle;
            e->ivfpq_n_vecs    = cmd->n_vecs;
            e->ivfpq_vram_bytes = needed;
            e->tids            = new_tids;
            e->vram_bytes      = needed;
            e->last_search     = time(NULL);
            e->index_rfn = cmd->index_relfilenode;
            e->heap_rfn = cmd->heap_relfilenode;
            e->identity_legacy = 0;
            e->valid           = 1;
            e->stale           = 0;
            e->stale_since     = 0;
            e->shard_count     = 0;
            e->shards          = NULL;
            e->gpu_device_id   = (uint32_t)target_gpu;
            e->delta_idx = NULL; e->delta_rows = NULL; e->n_delta = 0;
            e->delta_generation = 0; e->delta_file = (DeltaFileStamp) {0}; e->delta_vram_bytes = 0;
            e->delta_tids_file = (DeltaFileStamp) {0};
            e->delta_n_indexed = 0; e->delta_revision = 0;
            e->main_bf_idx = NULL; e->main_bf_n = 0; e->main_bf_vram_bytes = 0;
            e->main_bf_mtime = 0; e->main_bf_generation = 0; e->bf_precision = 0;
            e->hnsw_idx        = NULL;
            e->warmup_state    = WARMUP_HOT;
            e->last_search_mode = 5; /* ivfpq */
            reset_entry_stats(e);
            e->n_extended      = 0;   /* I3-B defect 3: reused slot */
            e->compact_count   = 0;
            e->last_compact_at = 0;
            build_rev_tid_map(e);
        }
    }

    pthread_mutex_unlock(&g_index_mutex);

    LOG_INFO("pg_cuvs_server: built IVF-PQ index %u/%u (%lld vecs, %zu MB VRAM)\n",
             cmd->db_oid, cmd->index_oid, (long long)cmd->n_vecs, needed / (1024*1024));

    CuvsReplyHeader ok = {0};
    ok.status = CUVS_STATUS_OK;
    send_foreground_reply(client_fd, &ok);
    return;

persist_fail:
    cuvs_ivfpq_free(new_handle, target_gpu);
    free(new_tids);
    unlink(tids_tmp);
    unlink(ivfpq_tmp);
    pthread_mutex_unlock(&g_index_mutex);
    send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED, "IVF-PQ disk persist failed");
}

/* ----------------------------------------------------------------
 * 3P: handle_search_ivfpq — search an IVF-PQ index.
 * ---------------------------------------------------------------- */
static void
handle_search_ivfpq(int client_fd, const CuvsCmdFrame *cmd)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pthread_mutex_lock(&g_index_mutex);

    IndexEntry *e = find_index(cmd->db_oid, cmd->index_oid);
    if (!e)
    {
        int load_rc = load_index(cmd->db_oid, cmd->index_oid, CUVS_RQ_LOAD);
        if (load_rc == 0)
            e = find_index(cmd->db_oid, cmd->index_oid);
    }

    if (!e || !e->ivfpq_handle)
    {
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = e ? CUVS_STATUS_NOT_FOUND : CUVS_STATUS_NOT_FOUND;
        snprintf(hdr.error, sizeof(hdr.error), "IVF-PQ index %u/%u not found",
                 cmd->db_oid, cmd->index_oid);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }
    if (!entry_current(e, cmd))
    {
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_NOT_CURRENT;
        strncpy(hdr.error, ENTRY_NOT_CURRENT_TEXT, sizeof(hdr.error) - 1);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    if (cmd->metric != e->metric)
    {
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_METRIC_MISMATCH;
        snprintf(hdr.error, sizeof(hdr.error),
                 "index built with metric %u but queried with metric %u; REINDEX required",
                 e->metric, cmd->metric);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    size_t vec_bytes = (size_t)cmd->dim * sizeof(float);
    int shm_fd = shm_open(cmd->shm_key, O_RDONLY, 0);
    if (shm_fd < 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "shm_open failed");
        return;
    }
    if (!shm_check_peer_owner(shm_fd, g_peer_uid))   /* #87 finding 1 */
    {
        close(shm_fd);
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "shm owner mismatch");
        return;
    }
    float *query = shm_copy_read(shm_fd, vec_bytes);
    close(shm_fd);
    if (query == MAP_FAILED)
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "mmap failed");
        return;
    }

    if (cmd->dim != e->dim)
    {
        munmap(query, vec_bytes);
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_DIM_MISMATCH;
        snprintf(hdr.error, sizeof(hdr.error),
                 "query dim %u does not match index dim %u", cmd->dim, e->dim);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    int k = (int)cmd->k;
    if (k <= 0) k = 1;

    CuvsSearchResult *raw = malloc((size_t)(k > 0 ? k : 1) * sizeof(CuvsSearchResult));
    CuvsResult       *results = malloc((size_t)(k > 0 ? k : 1) * sizeof(CuvsResult));
    if (raw)
    {
        /* cuvs_ivfpq_search now pads slots the corpus cannot fill (TAIL
         * CONTRACT in cuvs_wrapper.h, #103). The loop below uses `continue`,
         * not `break`, so seed the same sentinel it rejects: that keeps it safe
         * against a wrapper that returns non-zero after a partial write. */
        for (int i = 0; i < k; i++)
            raw[i].item_id = -1;
    }
    if (!raw || !results)
    {
        free(raw); free(results);
        munmap(query, vec_bytes);
        pthread_mutex_unlock(&g_index_mutex);
        send_error(client_fd, "malloc failed");
        return;
    }

    uint32_t n_probes = cmd->n_probes ? cmd->n_probes : 64;
    int sret = cuvs_ivfpq_search(e->ivfpq_handle, query, (int)cmd->dim, k,
                                  n_probes, raw, (int)e->gpu_device_id);
    munmap(query, vec_bytes);

    int n_valid = 0;
    if (sret == 0)
    {
        for (int i = 0; i < k; i++)
        {
            int64_t item_id = raw[i].item_id;
            if (item_id < 0 || item_id >= e->n_vecs)
                continue;
            results[n_valid].tid      = e->tids[item_id];
            results[n_valid].distance = raw[i].distance;
            n_valid++;
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint32_t latency_us = (uint32_t)(
        (t1.tv_sec - t0.tv_sec) * 1000000 +
        (t1.tv_nsec - t0.tv_nsec) / 1000);

    e->last_search      = time(NULL);
    e->last_search_mode = 5; /* ivfpq */
    record_search_stat(e, sret == 0 ? CUVS_STATUS_OK : CUVS_STATUS_ERROR, latency_us, NULL);
    e->last_requested_k = cmd->k;
    e->last_returned_k  = (uint32_t)n_valid;

    pthread_mutex_unlock(&g_index_mutex);

    free(raw);

    if (sret != 0)
    {
        free(results);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_ERROR;
        strncpy(hdr.error, "IVF-PQ search failed", sizeof(hdr.error) - 1);
        send_all(client_fd, &hdr, sizeof(hdr));
        return;
    }

    CuvsReplyHeader hdr = {0};
    hdr.status     = CUVS_STATUS_OK;
    hdr.n_results  = (uint32_t)n_valid;
    hdr.latency_us = latency_us;
    send_all(client_fd, &hdr, sizeof(hdr));
    if (n_valid > 0)
        send_all(client_fd, results, (size_t)n_valid * sizeof(CuvsResult));
    free(results);
}

/* ----------------------------------------------------------------
 * 3Q: handle_extend — extend a loaded CAGRA index in-place with new vectors.
 *
 * shm layout: same as BUILD — [float32 vecs: n_vecs×dim][uint64_t tids: n_vecs].
 * After cuvs_cagra_extend, VRAM graph includes the new vectors; the graph files
 * are not rewritten, the rows are appended to the extend journal and flushed
 * before the OK reply. Rev_tids rebuilt so 3O prefilter stays correct.
 * ---------------------------------------------------------------- */
static void
handle_extend(int client_fd, const CuvsCmdFrame *cmd)
{
    char index_dir[256] = {0};
    int  passed_fd = -1;

    if (cuvs_fd_recv(client_fd, index_dir, sizeof(index_dir), &passed_fd) < 0)
    {
        send_error(client_fd, "recv index_dir failed");
        return;
    }
    if (passed_fd >= 0) close(passed_fd);

    if (cmd->n_vecs < 1 || cmd->dim == 0)
    {
        send_error(client_fd, "EXTEND needs at least 1 vector");
        return;
    }
    if (rows_bytes_overflow(cmd->n_vecs, cmd->dim))
    {
        send_error(client_fd, "EXTEND: the request's rows overflow a segment length");
        return;
    }

    size_t vec_bytes = (size_t)cmd->n_vecs * cmd->dim * sizeof(float);
    size_t tid_bytes = (size_t)cmd->n_vecs * sizeof(uint64_t);
    size_t total     = vec_bytes + tid_bytes;

    int shm_fd = shm_open(cmd->shm_key, O_RDONLY, 0);
    if (shm_fd < 0)
    {
        send_error(client_fd, "shm_open failed");
        return;
    }
    if (!shm_check_peer_owner(shm_fd, g_peer_uid))   /* #87 finding 1 */
    {
        close(shm_fd);
        send_error(client_fd, "shm owner mismatch");
        return;
    }
    void *mem = shm_map_read(shm_fd, total);
    close(shm_fd);
    if (mem == MAP_FAILED)
    {
        send_error(client_fd, "mmap failed");
        return;
    }

    const float    *new_vecs = (const float *)mem;
    const uint64_t *new_tids_src = (const uint64_t *)((const char *)mem + vec_bytes);

    pthread_mutex_lock(&g_index_mutex);

    IndexEntry *e;
    int waited_device = -1;

    if (!page_wait_before_legacy_mutation_locked(client_fd, cmd, "EXTEND", &e, &waited_device))
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        return;
    }
    if (!e || !e->handle)
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        CuvsReplyHeader hdr = {0};
        hdr.status = CUVS_STATUS_NOT_FOUND;
        /* EXTEND is cagra-only (needs the graph handle). flat/ivfpq have
         * handle==NULL; the backend skips extend for them (pg_cuvs.c aminsert),
         * so reaching here means a not-loaded or non-extendable index. */
        snprintf(hdr.error, sizeof(hdr.error),
                 "index %u/%u not loaded or not extendable (extend is cagra-only)",
                 cmd->db_oid, cmd->index_oid);
        send_foreground_reply(client_fd, &hdr);
        return;
    }
    if (!entry_current(e, cmd))   /* never extend a build of another index state */
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_NOT_CURRENT, ENTRY_NOT_CURRENT_TEXT);
        return;
    }

    /* A retained tombstone can refer to a slot this INSERT is reusing. */
    if (e->stale || e->compact_save_pending)
    {
        const char *error = e->stale ? "index is stale; REINDEX required" :
                                      "previous compaction has not finished";
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_STALE, error);
        return;
    }

    /* Even a failed EXTEND can have changed storage in place. */
    e->extra_search_generation = 0;
    if (index_dir[0] && (strnlen(index_dir, sizeof(index_dir)) == sizeof(index_dir) ||
                        strcmp(index_dir, g_index_dir) != 0))
        e->extra_search_default_dir = 0;
    int64_t  old_n = e->n_vecs;
    int64_t  n_new = cmd->n_vecs;

    if (e->inflight > 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED,
                        "source graph is being exported; buffer the insert in delta");
        return;
    }

    /* A row the journal cannot take would live in memory only: refuse it, so it goes to .delta. */
    if (e->xlog_base_n > 0
        && (e->xlog_broken || (e->xlog && __atomic_load_n(&e->xlog->sync_failed, __ATOMIC_ACQUIRE))
            || cmd->dim != e->dim || old_n != e->xlog_base_n + e->xlog_rows))
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED,
                        "extend journal unavailable until the next save");
        return;
    }

    /* Pre-flight VRAM budget check.
     * Cannot call ensure_vram here: evict_lru shifts g_indexes[], invalidating
     * this IndexEntry *e pointer.  A budget-only check is sufficient — the
     * backend falls through to delta on BUILD_FAILED (pg_cuvs.c:3029). */
    size_t new_vram   = estimate_vram_bytes(old_n + n_new, (int)e->dim, e->graph_degree);
    size_t delta_vram = (new_vram > e->vram_bytes) ? new_vram - e->vram_bytes : 0;
    int    dev        = (int)e->gpu_device_id;
    if (delta_vram > 0 && g_max_vram_per_gpu[dev] > 0)
    {
        size_t budget = g_max_vram_per_gpu[dev];
        size_t used = total_vram_used(dev);
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (waited_device == dev)
        {
            uint64_t projected = cuvs_admission_sat_add(used, delta_vram);

            /* The wait already re-resolved the legacy entry. Under this lock
             * reclaim only children that PostgreSQL has never been offered;
             * their teardown cannot shift the legacy registry. */
            while (projected > budget && projected - budget <= page_fold_unoffered_bytes_locked(dev) &&
                   page_fold_reclaim_unoffered_locked(dev))
            {
                used = total_vram_used(dev);
                projected = cuvs_admission_sat_add(used, delta_vram);
            }
        }
#endif
        if (used + delta_vram > budget)
        {
            pthread_mutex_unlock(&g_index_mutex);
            munmap(mem, total);
            send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "not enough VRAM for extend");
            return;
        }
    }

    if (e->n_extended == 0 &&
        invalidate_hnsw_source(index_dir[0] != '\0' ? index_dir : g_index_dir,
                               cmd->db_oid, cmd->index_oid) != 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED,
                        "cannot invalidate the on-disk HNSW source binding");
        return;
    }

    /* Journal the rows before the graph takes them (journal order = graph order, under the mutex):
     * a row the journal refused is never in the graph, and VACUUM sees every row the graph has
     * (the file, flushed or not). A graph that then refuses the rows takes them out again. */
    int xfd = -1;
    if (e->xlog_base_n > 0)
    {
        xfd = xlog_append(e, (uint64_t) old_n, n_new, new_tids_src, new_vecs);
        if (xfd < 0)
        {
            e->xlog_broken = true;
            LOG_ERROR("[handle_extend] %u/%u: extend journal append failed errno=%d (%s); EXTEND is "
                      "refused until the next save\n", cmd->db_oid, cmd->index_oid, errno, strerror(errno));
            pthread_mutex_unlock(&g_index_mutex);
            munmap(mem, total);
            send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "extend journal write failed");
            return;
        }
    }

    /* Grow TIDs array before the GPU call; failure here is cheap to handle. */
    uint64_t *grown = realloc(e->tids, (size_t)(old_n + n_new) * sizeof(uint64_t));
    if (!grown)
    {
        xlog_unappend(e, xfd);
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_ERROR, "realloc tids failed");
        return;
    }
    e->tids = grown;
    memcpy(e->tids + old_n, new_tids_src, (size_t)n_new * sizeof(uint64_t));

    int rc = cuvs_cagra_extend(e->handle, new_vecs, n_new, (int)cmd->dim,
                               cmd->max_chunk_size, (int)e->gpu_device_id);
    if (rc != 0)
    {
        /* Rollback TIDs to old_n: shrink the buffer so the invariant
         * e->tids[0..n_vecs-1] == valid holds again. realloc to a smaller
         * size is guaranteed to succeed on all POSIX malloc implementations;
         * on failure (defensive) the oversized buffer is still safe because
         * n_vecs was not updated. */
        if (old_n > 0)
        {
            uint64_t *shrunk = realloc(e->tids, (size_t)old_n * sizeof(uint64_t));
            if (shrunk)
                e->tids = shrunk;
        }
        xlog_unappend(e, xfd);
        pthread_mutex_unlock(&g_index_mutex);
        munmap(mem, total);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "cuvs_cagra_extend failed");
        return;
    }

    e->n_vecs     += n_new;
    e->n_extended += n_new;
    e->file_current = 0;   /* I-FC (1): graph now differs from the files */
    e->legacy_vectors_stale = true;
    free_main_bf_cache(e); /* `.vectors` does not contain the extended rows. */
    e->vram_bytes  = estimate_vram_bytes(e->n_vecs, (int)e->dim, e->graph_degree);

    /* Rebuild rev_tids to include new item_ids (needed for 3O prefilter). */
    free(e->rev_tids);     e->rev_tids     = NULL;
    free(e->rev_item_ids); e->rev_item_ids = NULL;
    build_rev_tid_map(e);

    /* The rows are in the graph and the journal; they are acknowledged only once the journal is on
     * disk: fdatasync after releasing the mutex (it is global). A row that is not acknowledged goes
     * to .delta too; the merges drop the copy. */
    int64_t      end_rows = 0;
    XlogPublish *xlog = NULL;
    long long tot_now = (long long) e->n_vecs, ext_now = (long long) e->n_extended;
    if (xfd >= 0)
    {
        e->xlog_rows += n_new;
        end_rows = e->xlog_rows;
        xlog     = e->xlog;
        __atomic_add_fetch(&xlog->refs, 1, __ATOMIC_RELAXED);
    }

    pthread_mutex_unlock(&g_index_mutex);
    munmap(mem, total);

    if (xfd >= 0)
    {
        int srx = xlog_sync(xfd);
        int sync_errno = errno;
        const char *sync_op = "fdatasync";

        pthread_mutex_lock(&xlog->mutex);
        if (!xlog->retired)
        {
            /* Serialize the comparison and the on-disk write, not the data
             * sync. A later request may already have published a larger count. */
            if (srx == 0 && __atomic_load_n(&xlog->synced_rows, __ATOMIC_RELAXED) < end_rows)
            {
                if (xlog_write_count(xfd, (uint32_t) end_rows) == 0)
                    __atomic_store_n(&xlog->synced_rows, end_rows, __ATOMIC_RELEASE);
                else
                {
                    sync_errno = errno;
                    sync_op = "durable count write";
                    srx = -1;
                }
            }
            if (srx != 0)
                __atomic_store_n(&xlog->sync_failed, true, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&xlog->mutex);
        xlog_unref(xlog);
        close(xfd);
        if (srx != 0)
        {
            LOG_ERROR("[handle_extend] %u/%u: extend journal %s failed errno=%d (%s); EXTEND is "
                      "refused until the next save\n",
                      cmd->db_oid, cmd->index_oid, sync_op, sync_errno, strerror(sync_errno));
            send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED, "cannot confirm extend journal durability");
            return;
        }
    }

    LOG_INFO("[handle_extend] %u/%u: added %lld vecs (total %lld, n_extended %lld)\n",
             cmd->db_oid, cmd->index_oid, (long long)n_new, tot_now, ext_now);

    CuvsReplyHeader ok = {0};
    ok.status = CUVS_STATUS_OK;
    send_foreground_reply(client_fd, &ok);
}

/* A dead TID and the position below which its items are dead. */
typedef struct CompactDead
{
    uint64_t tid;
    int64_t  bound;
} CompactDead;

/* By TID, then by bound. */
static int
compact_dead_cmp(const void *a, const void *b)
{
    const CompactDead *x = (const CompactDead *) a, *y = (const CompactDead *) b;

    if (x->tid != y->tid)
        return (x->tid > y->tid) - (x->tid < y->tid);
    return (x->bound > y->bound) - (x->bound < y->bound);
}

static int
compact_dead_tid_cmp(const void *key, const void *elem)
{
    uint64_t k = *(const uint64_t *) key, t = ((const CompactDead *) elem)->tid;

    return (k > t) - (k < t);
}

/* Caller holds g_index_mutex. Record the directory that owns the guard. */
static void
mark_compact_pending(IndexEntry *e, const char *dir, bool unapplied)
{
    e->compact_tombstones_unapplied = unapplied;
    if (e->compact_save_pending)
        return;
    struct stat st;
    e->compact_tombstone_ino = 0;
    if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode))
    {
        e->compact_tombstone_dev = st.st_dev;
        e->compact_tombstone_ino = st.st_ino;
    }
    e->compact_save_pending = true;
}

/* A retained tombstone must not outlive the guard against TID reuse. */
static bool
finish_compact_tombstones(IndexEntry *e, const char *dir, const char *path)
{
    if (unlink(path) != 0 && errno != ENOENT)
    {
        mark_compact_pending(e, dir, false);
        return false;
    }
    e->compact_save_pending = false;
    e->compact_tombstones_unapplied = false;
    if (same_dir(dir, g_index_dir))
        absorbed_unlink(e->db_oid, e->index_oid);
    return true;
}

static bool
compact_tombstones_absent(const IndexEntry *e, const char *dir, const char *path)
{
    struct stat st;
    return e->compact_tombstone_ino != 0 && stat(dir, &st) == 0 &&
           st.st_dev == e->compact_tombstone_dev && st.st_ino == e->compact_tombstone_ino &&
           lstat(path, &st) != 0 && errno == ENOENT;
}

/* ----------------------------------------------------------------
 * 3Q: handle_compact — remove tombstoned vectors via cagra::merge.
 *
 * No extra shm payload; daemon reads .tombstone sidecar from save_dir.
 * Stage the compacted graph and TIDs before publication. Keep the old
 * graph if staging fails, or the compacted graph after publishing TIDs.
 * ---------------------------------------------------------------- */
static void
handle_compact(int client_fd, const CuvsCmdFrame *cmd)
{
    clear_build_notices();
    char index_dir[256] = {0};
    int  passed_fd = -1;

    if (cuvs_fd_recv(client_fd, index_dir, sizeof(index_dir), &passed_fd) < 0)
    {
        send_error(client_fd, "recv index_dir failed");
        return;
    }
    if (passed_fd >= 0) close(passed_fd);

    const char *save_dir = (index_dir[0] != '\0') ? index_dir : g_index_dir;

    /* Read tombstone file before taking the mutex (disk I/O only). */
    char tombstone_path[512];
    snprintf(tombstone_path, sizeof(tombstone_path), "%s/%u_%u.tombstone",
             save_dir, cmd->db_oid, cmd->index_oid);

    FILE *tf = fopen(tombstone_path, "rb");
    if (!tf)
    {
        int open_error = errno;
        pthread_mutex_lock(&g_index_mutex);
        IndexEntry *e = find_index(cmd->db_oid, cmd->index_oid);
        /* An absent tombstone only permits resuming if its dead rows were
         * already removed. Otherwise the existing TIDs must not be reused. */
        if (e && e->compact_save_pending && open_error == ENOENT &&
            compact_tombstones_absent(e, save_dir, tombstone_path))
        {
            if (e->compact_tombstones_unapplied)
            {
                if (mark_unapplied_compact_stale(e) != 0)
                    LOG_ERROR("compact: could not persist stale marker for %u/%u\n",
                              e->db_oid, e->index_oid);
            }
            else if (save_pending_compact(e) == 0 &&
                     compact_tombstones_absent(e, save_dir, tombstone_path))
                e->compact_save_pending = false;
        }
        bool pending = e && e->compact_save_pending;
        bool needs_reindex = pending && e->compact_tombstones_unapplied && e->stale;
        pthread_mutex_unlock(&g_index_mutex);
        if (pending)
        {
            send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED,
                            needs_reindex ? "unapplied tombstones are missing; REINDEX required" :
                                            "cannot finish pending compaction");
            return;
        }
        /* No tombstone: nothing to compact. Reply OK. */
        CuvsReplyHeader ok = {0};
        ok.status = CUVS_STATUS_OK;
        send_foreground_reply(client_fd, &ok);
        return;
    }

    CuvsTombstoneHeader thdr;
    if (fread(&thdr, sizeof(thdr), 1, tf) != 1 ||
        thdr.magic != CUVS_TOMBSTONE_MAGIC || thdr.n_entries <= 0 ||
        thdr.n_entries > CUVS_TIDS_MAX_VECS)
    {
        fclose(tf);
        send_error_code(client_fd, CUVS_STATUS_ERROR, "invalid tombstone file");
        return;
    }

    int64_t  n_dead   = thdr.n_entries;
    CompactDead *dead_tids = malloc((size_t)n_dead * sizeof(CompactDead));
    if (!dead_tids)
    {
        fclose(tf);
        send_error_code(client_fd, CUVS_STATUS_ERROR, "malloc dead_tids failed");
        return;
    }

    for (int64_t i = 0; i < n_dead; i++)
    {
        CuvsTombstoneRecord rec;
        if (fread(&rec, sizeof(rec), 1, tf) != 1)
        {
            fclose(tf);
            free(dead_tids);
            send_error_code(client_fd, CUVS_STATUS_ERROR, "tombstone read failed");
            return;
        }
        dead_tids[i].tid   = rec.tid;
        dead_tids[i].bound = cuvs_tombstone_bound(&rec);
    }
    fclose(tf);

    pthread_mutex_lock(&g_index_mutex);

    IndexEntry *e;

    if (!page_wait_before_legacy_mutation_locked(client_fd, cmd, "COMPACT", &e, NULL))
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(dead_tids);
        return;
    }
    if (!e || !e->handle)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(dead_tids);
        send_error_code(client_fd, CUVS_STATUS_NOT_FOUND,
                        "CAGRA index not loaded for compact");
        return;
    }
    if (!entry_current(e, cmd))
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(dead_tids);
        send_error_code(client_fd, CUVS_STATUS_NOT_CURRENT, ENTRY_NOT_CURRENT_TEXT);
        return;
    }

    if (e->inflight > 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(dead_tids);
        send_error_code(client_fd, CUVS_STATUS_BUILD_FAILED,
                        "source graph is being exported; retry compaction");
        return;
    }

    /* The bounds are positions of the numbering of g_index_dir, where save_index and load_index keep
     * the files and the journal. An index with its own directory is compacted by TID, as before. */
    int by_tid = !same_dir(save_dir, g_index_dir);
    /* Finish publishing a previously compacted graph. Another VACUUM may
     * already have written tombstones for that graph, so validate the file
     * from this request before deciding whether to rebuild again. */
    bool pending_applied = e->compact_save_pending && !e->compact_tombstones_unapplied;
    if (pending_applied && !e->file_current && save_pending_compact(e) != 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(dead_tids);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED,
                        "save_index failed after compact");
        return;
    }

    bool positions_match = by_tid || cuvs_tombstone_positions_hold(&thdr, e->tids, e->n_vecs);
    bool absorbed = !by_tid && cuvs_tombstone_absorbed(
        absorbed_read(cmd->db_oid, cmd->index_oid), e->xlog_base_crc, e->xlog_rows);
    if (absorbed || (pending_applied && !positions_match))
    {
        bool removed = true;
        if (pending_applied)
            removed = finish_compact_tombstones(e, save_dir, tombstone_path);
        else
            tombstone_drop_absorbed(cmd->db_oid, cmd->index_oid, e->xlog_base_crc, e->xlog_rows);
        pthread_mutex_unlock(&g_index_mutex);
        free(dead_tids);
        if (!removed)
        {
            send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED,
                            "cannot remove compacted tombstones");
            return;
        }
        CuvsReplyHeader ok = {.status = CUVS_STATUS_OK};
        send_foreground_reply(client_fd, &ok);
        return;
    }
    if (!positions_match)
    {
        /* renumbered since the records were written: their bounds name other items */
        pthread_mutex_unlock(&g_index_mutex);
        free(dead_tids);
        LOG_WARN("[handle_compact] %u/%u: the tombstone was written for another numbering of the index; "
                 "nothing removed\n", cmd->db_oid, cmd->index_oid);
        send_error_code(client_fd, CUVS_STATUS_ERROR,
                        "tombstone does not match the index positions; not compacted");
        return;
    }
    for (int64_t i = 0; by_tid && i < n_dead; i++)
        dead_tids[i].bound = INT64_MAX;
    qsort(dead_tids, (size_t)n_dead, sizeof(CompactDead), compact_dead_cmp);
    {
        int64_t m = 0;                  /* one entry per TID: its largest bound */

        for (int64_t i = 0; i < n_dead; i++)
            if (i + 1 == n_dead || dead_tids[i + 1].tid != dead_tids[i].tid)
                dead_tids[m++] = dead_tids[i];
        n_dead = m;
    }

    /* Build keep_bits: bit[i]=1 → keep vector i (not tombstoned at that position). */
    int64_t   n_vecs   = e->n_vecs;
    int64_t   n_words  = (n_vecs + 31) / 32;
    uint32_t *keep_bits = calloc((size_t)n_words, sizeof(uint32_t));
    if (!keep_bits)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(dead_tids);
        send_error_code(client_fd, CUVS_STATUS_ERROR, "calloc keep_bits failed");
        return;
    }

    int64_t dead_count = 0;
    for (int64_t i = 0; i < n_vecs; i++)
    {
        const CompactDead *dd = bsearch(&e->tids[i], dead_tids, (size_t)n_dead,
                                        sizeof(CompactDead), compact_dead_tid_cmp);
        if (!dd || i >= dd->bound)
        {
            keep_bits[i / 32] |= (1u << (i % 32));
        }
        else
        {
            dead_count++;
        }
    }
    free(dead_tids);

    if (dead_count == 0)
    {
        free(keep_bits);
        if (e->compact_save_pending && e->compact_tombstones_unapplied)
        {
            if (mark_unapplied_compact_stale(e) != 0)
                LOG_ERROR("compact: could not persist stale marker for %u/%u\n",
                          e->db_oid, e->index_oid);
            pthread_mutex_unlock(&g_index_mutex);
            send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED,
                            "no matching unapplied tombstones; REINDEX required");
            return;
        }
        if (!finish_compact_tombstones(e, save_dir, tombstone_path))
        {
            pthread_mutex_unlock(&g_index_mutex);
            send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED,
                            "cannot remove compacted tombstones");
            return;
        }
        pthread_mutex_unlock(&g_index_mutex);
        CuvsReplyHeader ok = {0};
        ok.status = CUVS_STATUS_OK;
        send_foreground_reply(client_fd, &ok);
        return;
    }

    LOG_INFO("[handle_compact] %u/%u: removing %lld of %lld vectors\n",
             cmd->db_oid, cmd->index_oid, (long long)dead_count, (long long)n_vecs);

    int64_t   new_n    = n_vecs - dead_count;

    /* Build compacted TIDs BEFORE the GPU call — both operations need keep_bits.
     * Free keep_bits only after both consumers are done. */
    uint64_t *new_tids = malloc((size_t)new_n * sizeof(uint64_t));
    if (!new_tids)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(keep_bits);
        send_error_code(client_fd, CUVS_STATUS_ERROR, "malloc new_tids failed");
        return;
    }
    {
        int64_t j = 0;
        for (int64_t i = 0; i < n_vecs; i++)
            if (keep_bits[i / 32] & (1u << (i % 32)))
                new_tids[j++] = e->tids[i];
    }

    CuvsAdmissionFields physical_rej;
    if (physical_build_check((int)e->gpu_device_id, "COMPACT", cmd, &physical_rej))
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(keep_bits);
        free(new_tids);
        send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK,
                              "GPU physical memory pressure; retry later", &physical_rej);
        return;
    }
    if (invalidate_hnsw_source(save_dir, cmd->db_oid, cmd->index_oid) != 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(keep_bits);
        free(new_tids);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED,
                        "cannot invalidate the on-disk HNSW source binding");
        return;
    }
    e->extra_search_generation = 0;
    if (strcmp(save_dir, g_index_dir) != 0)
        e->extra_search_default_dir = 0;
    int ivfpq_retry = 0;
    const int width_before = cuvs_cagra_graph_degree(e->handle);
    /* #261: rebuild with the index's own graph degrees. The backend sends its
     * reloptions in the BUILD fields; a frame without them (0) keeps the
     * resident graph's width (cuvs_cagra_compact). */
    CuvsCagraIndex new_handle = cuvs_cagra_compact(
        e->handle, keep_bits, n_vecs, e->metric, (int)cmd->graph_degree,
        (int)cmd->intermediate_graph_degree, (int)e->gpu_device_id, &ivfpq_retry);
    free(keep_bits);

    char compact_notice[256] = {0};
    if (ivfpq_retry)
        snprintf(compact_notice, sizeof(compact_notice),
                 "index %u compaction %s after one IVF-PQ %s retry for memory exhaustion",
                 cmd->index_oid, new_handle ? "succeeded" : "failed",
                 ivfpq_retry == 2 ? "fp32" : "fp16");
    if (!new_handle)
    {
        pthread_mutex_unlock(&g_index_mutex);
        free(new_tids);
        CuvsReplyHeader failed = {0};
        failed.status = CUVS_STATUS_BUILD_FAILED;
        snprintf(failed.error, sizeof(failed.error), "cuvs_cagra_compact failed");
        if (compact_notice[0])
            cuvs_notice_append(failed.notice_out, sizeof(failed.notice_out), compact_notice, "The original index and tombstones are retained.");
        send_foreground_reply(client_fd, &failed);
        return;
    }

    /* Write the .absorbed naming the .tids the save will write, so a tombstone left behind by an end
     * of the daemon after the save and before the unlinks below is known as absorbed. An index with
     * its own directory is compacted by TID and is not marked. */
    if (!by_tid
        && absorbed_write(cmd->db_oid, cmd->index_oid,
                          cuvs_crc32(new_tids, (size_t) new_n * sizeof(uint64_t))) != 0)
    {
        LOG_WARN("[handle_compact] %u/%u: writing the .absorbed failed errno=%d (%s)\n",
                 cmd->db_oid, cmd->index_oid, errno, strerror(errno));
        cuvs_cagra_free(new_handle, (int)e->gpu_device_id);
        free(new_tids);
        mark_compact_pending(e, save_dir, true);
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED,
                        "cannot write the absorbed mark before the save");
        return;
    }

    /* Stage the candidate without replacing the resident graph. Once its
     * TIDs have been published, keep that candidate for a save retry. */
    IndexEntry compacted = *e;
    compacted.handle = new_handle;
    compacted.tids = new_tids;
    compacted.n_vecs = new_n;
    compacted.file_current = 0;
    compacted.compact_save_pending = false;
    compacted.legacy_vectors_stale = true;
    int save_status = save_index_files(&compacted);
    if (save_status != 0 && save_status != SAVE_INDEX_PUBLISH_FAILED)
    {
        mark_compact_pending(e, save_dir, true);
        cuvs_cagra_free(new_handle, (int)e->gpu_device_id);
        free(new_tids);
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED,
                        "save_index failed after compact");
        return;
    }

    /* Swap handle + tids. */
    free_delta_cache(e);
    e->delta_residency = 0;
    CuvsCagraIndex old_handle = e->handle;
    uint64_t *old_tids         = e->tids;
    e->handle = new_handle;
    e->tids = new_tids;
    e->n_vecs      = new_n;
    e->file_current = save_status == 0;
    e->legacy_vectors_stale = true;
    free_main_bf_cache(e); /* Compact changed the item-id to TID mapping. */
    e->n_extended       = 0;
    e->compact_count++;
    e->last_compact_at  = time(NULL);
    const int width_after = cuvs_cagra_graph_degree(new_handle);
    if (width_after > 0)
        e->graph_degree = width_after;
    else if (cmd->graph_degree > 0)
        e->graph_degree = (int)cmd->graph_degree;
    e->vram_bytes  = estimate_vram_bytes(new_n, (int)e->dim, e->graph_degree);

    if (save_status == 0)
        finish_saved_index(e);
    else
        xlog_retire(e);

    cuvs_cagra_free(old_handle, (int)e->gpu_device_id);
    free(old_tids);

    /* Rebuild rev_tids from scratch. */
    free(e->rev_tids);     e->rev_tids     = NULL;
    free(e->rev_item_ids); e->rev_item_ids = NULL;
    build_rev_tid_map(e);

    if (save_status != 0)
    {
        mark_compact_pending(e, save_dir, false);
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED,
                        "save_index failed after compact");
        return;
    }
    if (!finish_compact_tombstones(e, save_dir, tombstone_path))
    {
        pthread_mutex_unlock(&g_index_mutex);
        send_error_code(client_fd, CUVS_STATUS_PERSIST_FAILED,
                        "cannot remove compacted tombstones");
        return;
    }

    pthread_mutex_unlock(&g_index_mutex);

    LOG_INFO("[handle_compact] %u/%u: compact OK, %lld vecs remaining, graph width %d -> %d\n",
             cmd->db_oid, cmd->index_oid, (long long)new_n, width_before, width_after);

    CuvsReplyHeader ok = {0};
    ok.status = CUVS_STATUS_OK;
    /* The graph width before and after this compaction (0 = unknown); the
     * backend reports a change or a kept width (cuvs_ipc_compact). */
    ok.latency_us = width_before > 0 ? (uint32_t)width_before : 0;
    ok.n_results  = width_after > 0 ? (uint32_t)width_after : 0;
    if (compact_notice[0])
        cuvs_notice_append(ok.notice_out, sizeof(ok.notice_out), compact_notice, "");
    send_foreground_reply(client_fd, &ok);
}

/* ----------------------------------------------------------------
 * handle_set_vram_budget — runtime VRAM budget override (test/admin).
 *
 * cmd->n_vecs = new budget in bytes; 0 = unlimited.
 * No extra payload — just update g_max_vram_per_gpu for all GPUs.
 * ---------------------------------------------------------------- */
static void
handle_set_vram_budget(int client_fd, const CuvsCmdFrame *cmd)
{
    size_t new_budget = (size_t)(uint64_t)cmd->n_vecs;  /* 0 = unlimited */

    pthread_mutex_lock(&g_index_mutex);
    g_max_vram_bytes = new_budget;
    for (int d = 0; d < CUVS_MAX_GPUS; d++)
        g_max_vram_per_gpu[d] = new_budget;
    pthread_mutex_unlock(&g_index_mutex);

    LOG_INFO("[set_vram_budget] budget set to %zu bytes\n", new_budget);

    CuvsReplyHeader ok = {0};
    ok.status = CUVS_STATUS_OK;
    send_all(client_fd, &ok, sizeof(ok));
}

/* ----------------------------------------------------------------
 * handle_eat_vram / handle_free_vram — test helpers.
 *
 * EAT:  cmd->n_vecs = leave_bytes, cmd->dim = device_id
 * FREE: cmd->dim = device_id
 * ---------------------------------------------------------------- */
static void
handle_eat_vram(int client_fd, const CuvsCmdFrame *cmd)
{
    int64_t leave_bytes = cmd->n_vecs;
    int     dev         = ((int)cmd->dim >= 0 && (int)cmd->dim < CUVS_MAX_GPUS)
                          ? (int)cmd->dim : 0;

    pthread_mutex_lock(&g_index_mutex);
    int rc = cuvs_eat_vram(leave_bytes, dev);
    pthread_mutex_unlock(&g_index_mutex);

    CuvsReplyHeader ok = {0};
    ok.status = (rc == 0) ? CUVS_STATUS_OK : CUVS_STATUS_ERROR;
    send_all(client_fd, &ok, sizeof(ok));
}

static void
handle_free_vram(int client_fd, const CuvsCmdFrame *cmd)
{
    int dev = ((int)cmd->dim >= 0 && (int)cmd->dim < CUVS_MAX_GPUS)
              ? (int)cmd->dim : 0;

    pthread_mutex_lock(&g_index_mutex);
    cuvs_free_vram(dev);
    pthread_mutex_unlock(&g_index_mutex);

    CuvsReplyHeader ok = {0};
    ok.status = CUVS_STATUS_OK;
    send_all(client_fd, &ok, sizeof(ok));
}

/* #124: handle_inject_extend_oom/handle_inject_build_oom (and their dispatch
 * cases below) are test-only fault-injection hooks — a client that can reach
 * the daemon's socket could otherwise arm a synthetic OOM against ANY
 * resident index in a production deployment. Unlike the CUVS_FAULT_* hooks
 * elsewhere in this file (gated by CUVS_TEST_HOOKS at each call site, e.g.
 * around line 5089), these two were dispatched unconditionally. Guarding the
 * handler bodies too (not just the dispatch, below) avoids an unused-function
 * warning in a production (non-CUVS_TEST_HOOKS) build. */
#ifdef CUVS_TEST_HOOKS
/* handle_inject_extend_oom — test helper: arm/disarm synthetic OOM in cuvs_cagra_extend.
 * cmd->dim == 1 arms; == 0 disarms. */
static void
handle_inject_extend_oom(int client_fd, const CuvsCmdFrame *cmd)
{
    cuvs_set_inject_extend_oom((int)cmd->dim);

    CuvsReplyHeader ok = {0};
    ok.status = CUVS_STATUS_OK;
    send_all(client_fd, &ok, sizeof(ok));
}

/* handle_inject_build_oom — test helper (ADR-070 Bug #3): arm synthetic OOM for
 * the next cmd->dim cuvs_cagra_build calls, so a test can exercise the daemon's
 * evict-and-retry path deterministically. cmd->dim == 0 disarms. */
static void
handle_inject_build_oom(int client_fd, const CuvsCmdFrame *cmd)
{
    cuvs_set_inject_build_oom((int)cmd->dim);

    CuvsReplyHeader ok = {0};
    ok.status = CUVS_STATUS_OK;
    send_all(client_fd, &ok, sizeof(ok));
}
#endif /* CUVS_TEST_HOOKS */

/* Temporary HNSW builds are serialized and accounted independently of the
 * permanent registry. Holding g_index_mutex during the cuVS call also excludes
 * legacy GPU builders/search work, whose memory is otherwise not a reservation
 * in this admission estimate. Cancel/owner EOF remains observable on its FD. */
/* Host RAM headroom with injectable roots (tests use a fake tree): half of what cuvs_host_memory_remaining_at reads,
 * at most `requested`; 0 on any failure. hnsw_host_headroom() below is the production entry with the real paths. */
typedef CuvsHostMemPaths HostHeadroomPaths;

static uint64_t
host_headroom_at(const HostHeadroomPaths *paths, uint64_t requested,
                 char *error, size_t error_len)
{
    uint64_t remaining;
    if (cuvs_host_memory_remaining_at(paths, &remaining, error, error_len) != 0)
        return 0;
    return requested < remaining / 2 ? requested : remaining / 2;
}

static uint64_t
hnsw_host_headroom(uint64_t requested, char *error, size_t error_len)
{
    static const HostHeadroomPaths system_paths = {
        "/proc/meminfo", "/proc/self/cgroup", "/sys/fs/cgroup"};
    return host_headroom_at(&system_paths, requested, error, error_len);
}

#ifdef CUVS_TEST_HOOKS
typedef struct HnswTestPhase {
    int owner_fd;
    const char *workdir;
} HnswTestPhase;

/* Test daemon only. The production daemon never installs this callback, and
 * no wire field can supply an executable address or a pause configuration. */
static int
hnsw_test_phase(void *arg, const char *phase)
{
    HnswTestPhase *test = arg;
    const char *pause = !strcmp(phase, "after-graph")
        ? getenv("CUVS_TEST_HNSW_POST_GRAPH_PAUSE_MS") : NULL;
    long ms = pause ? strtol(pause, NULL, 10) : 0;
    if (ms > 0 && ms <= 10000)
    {
        uint64_t until = cuvs_hnsw_monotonic_us() + (uint64_t)ms * 1000;
        LOG_INFO("[hnsw_diskfull_test] job=%s phase=after-graph mono_us=%llu pause_ms=%ld\n",
            test->workdir, (unsigned long long)cuvs_hnsw_monotonic_us(), ms);
        while (cuvs_hnsw_monotonic_us() < until)
        {
            struct pollfd owner = {.fd = test->owner_fd, .events = POLLIN};
            if (cuvs_hnsw_owner_cancelled(test->owner_fd)) return 1;
            (void)poll(&owner, 1, 100);
        }
    }
    return cuvs_hnsw_owner_cancelled(test->owner_fd);
}
#endif

/* Called under g_index_mutex; never wait here while holding that lock. */
static int
hnsw_gpu_work_pending(void *unused)
{
    int busy = g_unlocked_gpu_jobs != 0;
    (void)unused;
    for (int gpu = 0; gpu < CUVS_MAX_GPUS; gpu++)
    {
        if (g_pending_build_vram[gpu]) busy = 1;
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (g_fold_active[gpu]) busy = 1;
#endif
    }
    for (int i = 0; i < g_n_indexes; i++)
        if (g_indexes[i].inflight > 0) busy = 1;
#ifdef CUVS_TEST_HOOKS
    if (busy)
        LOG_INFO("[hnsw_admission_test] phase=wait mono_us=%llu unlocked_gpu_jobs=%u\n",
            (unsigned long long)cuvs_hnsw_monotonic_us(), g_unlocked_gpu_jobs);
#endif
    return busy;
}

/* One GPU budget formula for the build decision and the preflight. With the
 * registry lock held (build) residents are subtracted from the logical
 * budget; the preflight passes locked=0 when the lock is busy and then uses
 * the static logical budget (ADR-087 decision 4: GPU budget static at the
 * pre-spool notice; the build re-reads it after wait_for_idle).
 * *logical_used gets the logical use subtracted (total_vram_used; 0 when
 * not locked): the status-13 DETAIL rl (v5 C5). */
static uint64_t
hnsw_gpu_budget(int device, int locked, uint64_t *logical_used)
{
    uint64_t budget = cuvs_vram_free_bytes_on(device);
    uint64_t used = locked ? total_vram_used(device) : 0;
    *logical_used = used;
    if (g_max_vram_per_gpu[device])
    {
        uint64_t remaining = used < g_max_vram_per_gpu[device]
            ? g_max_vram_per_gpu[device] - used : 0;
        if (remaining < budget) budget = remaining;
    }
    return budget;
}

/* RMM pool used_bytes at an hnsw decision, the status-13 DETAIL rp (v5 C5;
 * 0 without a pool). The pool counters are read lock-free. */
static uint64_t
hnsw_pool_used(int device)
{
    CuvsRmmPoolStats st;
    return cuvs_rmm_pool_stats(device, &st) == 0 ? st.used_bytes : 0;
}

#ifdef CUVS_CAGRA_FOLD_ENABLED
/* Check the same resolver's partition budget with a projected upper bound.
 * Actual capacity is always re-read after freeing each child. */
static bool
hnsw_fold_reclaim_can_admit(const CuvsHnswFileBuild *params, int device)
{
    CuvsHnswForecast projected;
    char error[128];
    uint64_t reclaimable = page_fold_unoffered_bytes_locked(device);
    uint64_t limit = admission_limit(device);
    uint64_t gpu = cuvs_admission_sat_add(params->gpu_budget, reclaimable);

    if (limit && gpu > limit)
        gpu = limit;
    return reclaimable && gpu > params->gpu_budget &&
        cuvs_hnsw_forecast_route(params->n_vecs, params->dim, params->graph_degree,
            params->intermediate_degree, params->hierarchy, params->build_algo,
            params->ef_construction, params->auto_overflow, params->host_budget, gpu,
            &projected, error, sizeof(error)) == CUVS_STATUS_OK;
}
#endif

/* [hnsw_route]: one line per decision, pre-spool forecast or build. Q4-5/Q4-6
 * read est_host and route from it; route must equal the receipt's route.
 * route is the decided route even when the disk precheck refused it (status
 * 5, Q4-4 route=ace_disk); none only when no route was decided. */
static void
hnsw_route_log(const char *phase, uint32_t algo, const CuvsHnswForecast *f,
               const char *error)
{
    LOG_INFO("[hnsw_route] phase=%s requested_algo=%s route=%s overflow=%s overflowed=%u status=%u rows=%llu est_host=%llu est_gpu=%llu host_budget=%llu gpu_budget=%llu partitions=%u disk_need=%llu%s%s\n",
        phase, cuvs_hnsw_algo_name(algo),
        cuvs_hnsw_forecast_route_name(f),
        cuvs_hnsw_overflow_name(g_hnsw_auto_overflow), f->decision.overflowed, f->status,
        (unsigned long long)f->n, (unsigned long long)f->host_estimate,
        (unsigned long long)f->gpu_estimate, (unsigned long long)f->host_budget,
        (unsigned long long)f->gpu_budget, f->decision.partitions,
        (unsigned long long)f->disk_need,
        error && error[0] ? " error=" : "", error && error[0] ? error : "");
}

/* Regular-disk probe of an existing directory (index dir or private
 * workdir). tmpfs/ramfs are rejected like the input spool. */
static int
hnsw_dir_disk(const char *dir, uint64_t *avail)
{
    struct statvfs disk;
    int regular = 0;
    int probe = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#ifdef __linux__
    struct statfs fs;
    regular = probe >= 0 && fstatfs(probe, &fs) == 0
        && fs.f_type != 0x01021994 && fs.f_type != 0x858458f6;
#else
    regular = probe >= 0;
#endif
    if (probe >= 0) close(probe);
    *avail = 0;
    if (statvfs(dir, &disk) == 0)
    {
        long double bytes = (long double)disk.f_bavail * disk.f_frsize;
        *avail = bytes > (long double)UINT64_MAX ? UINT64_MAX : (uint64_t)bytes;
    }
    return regular;
}

/* Op 40: read-only forecast from table statistics. No wait_for_idle, no
 * workdir, no reservation; the backend uses it only to announce the route
 * (PN-1) or to fail before its heap scan. */
static void
handle_hnsw_route_preflight(int client_fd)
{
    CuvsHnswPreflightRequest request;
    CuvsHnswPreflightReply reply;
    CuvsHnswForecast f;
    int locked = 0;
    memset(&reply, 0, sizeof(reply));
    memset(&f, 0, sizeof(f));
    reply.version = CUVS_HNSW_PREFLIGHT_VERSION;
    reply.auto_overflow = g_hnsw_auto_overflow;
    reply.header.status = CUVS_STATUS_BUILD_FAILED;
    if (recv_all(client_fd, &request, sizeof(request)) < 0) return;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (request.after_scan == 1 && t_fold_request)
        t_fold_request_op = "HNSW_POSTSCAN";
#endif
    reply.n_estimate = request.n_estimate;
    snprintf(reply.index_dir, sizeof(reply.index_dir), "%s", g_index_dir);
    if (request.version != CUVS_HNSW_PREFLIGHT_VERSION || request.hierarchy > 1
        || request.after_scan > 1 || !request.host_budget || !request.n_estimate
        || request.n_estimate > CUVS_TIDS_MAX_VECS || !request.dim
        || request.dim > CUVS_VECTORS_MAX_DIM)
    {
        snprintf(reply.header.error, sizeof(reply.header.error), "invalid HNSW preflight request");
        goto send;
    }
    for (int tries = 0; tries < 10 && !locked; tries++)
    {
        if (pthread_mutex_trylock(&g_index_mutex) == 0) locked = 1;
        else (void)poll(NULL, 0, 100);
    }
#ifdef CUVS_CAGRA_FOLD_ENABLED
    /* The file build drains fold work before checking capacity. The forecast
     * has no owner lease and cannot reject using a transient fold snapshot. */
    if (!locked || page_fold_active_devices_locked() || page_fold_unoffered_parent_locked(usable_gpu(0)))
    {
        if (locked)
            pthread_mutex_unlock(&g_index_mutex);
        reply.header.status = CUVS_STATUS_UNAVAILABLE;
        goto send;
    }
#endif
    int device = usable_gpu(0);
    reply.header.error[0] = '\0';
    uint64_t host = hnsw_host_headroom(request.host_budget, reply.header.error, sizeof(reply.header.error));
    uint64_t gpu = hnsw_gpu_budget(device, locked, &reply.logical_used);
    reply.pool_used = hnsw_pool_used(device);
    if (locked) pthread_mutex_unlock(&g_index_mutex);
    reply.gpu_static = !locked;
    if (!host || !gpu)
    {
        if (!reply.header.error[0])
            snprintf(reply.header.error, sizeof(reply.header.error), "HNSW host/GPU/cgroup headroom unavailable");
        f.n = request.n_estimate; f.host_budget = host; f.gpu_budget = gpu;
        f.status = CUVS_STATUS_BUILD_FAILED;
    }
    else if (cuvs_hnsw_forecast_route(request.n_estimate, request.dim, request.graph_degree,
                 request.intermediate_degree, request.hierarchy, request.build_algo,
                 request.ef_construction, g_hnsw_auto_overflow, host, gpu, &f,
                 reply.header.error, sizeof(reply.header.error)) == CUVS_STATUS_OK)
    {
        uint64_t avail;
        reply.disk_regular = (uint32_t)hnsw_dir_disk(g_index_dir, &avail);
        (void)cuvs_hnsw_forecast_disk(&f, reply.disk_regular, avail,
            reply.header.error, sizeof(reply.header.error));
    }
    hnsw_route_log(request.after_scan ? "postscan" : "prespool", request.build_algo, &f, reply.header.error);
    reply.header.status = f.status;
    reply.route = f.status == CUVS_STATUS_OK ? f.decision.route : 0;
    reply.partitions = f.decision.partitions;
    reply.overflowed = f.decision.overflowed;
    reply.disk_ok = f.disk_ok;
    reply.host_estimate = f.host_estimate; reply.gpu_estimate = f.gpu_estimate;
    reply.host_budget = f.host_budget; reply.gpu_budget = f.gpu_budget;
    reply.disk_need = f.disk_need; reply.disk_avail = f.disk_avail;
 send:
#ifdef CUVS_CAGRA_FOLD_ENABLED
    {
        uint64_t when = admission_mono_us();
        bool sent = send_all(client_fd, &reply, sizeof(reply)) == 0;

        page_fold_log_reply(&reply.header, sent, when);
    }
#else
    send_all(client_fd, &reply, sizeof(reply));
#endif
}

static void
handle_build_hnsw_file(int client_fd, const CuvsCmdFrame *cmd)
{
    clear_build_notices();
    CuvsHnswFileRequest request = {0};
    CuvsHnswFileBuild params = {0};
    CuvsHnswFileReply wire = {0};
    CuvsReplyHeader reply = {0};
    struct stat st;
    int vectors_fd = -1, owner_fd = -1, result_fd = -1;
    int locked = 0, lease_fd = -1;
    char token;
    char workdir[4096] = {0};
    reply.status = CUVS_STATUS_BUILD_FAILED;
    snprintf(reply.error, sizeof(reply.error), "invalid HNSW file request");
    int request_status = cuvs_hnsw_receive_file_request(client_fd, &request,
        &vectors_fd, &owner_fd, reply.error, sizeof(reply.error));
    if (request_status != CUVS_STATUS_OK)
    {
        reply.status = request_status;
        goto done;
    }
    if (cmd->n_vecs <= 0 || cmd->n_vecs > CUVS_TIDS_MAX_VECS
        || cmd->dim == 0 || cmd->dim > CUVS_VECTORS_MAX_DIM
        || cmd->metric > CUVS_METRIC_IP || !cuvs_hnsw_regular_disk(vectors_fd)
        || !shm_check_peer_owner(vectors_fd, g_peer_uid)
        || (g_peer_fd = -1, g_peer_size = -1, 0)      /* a disk file, length checked here: no record left behind */
        || fstat(vectors_fd, &st) || st.st_size < 0
        || (uint64_t)st.st_size != (uint64_t)cmd->n_vecs * cmd->dim * sizeof(float)) goto done;
    CuvsHnswCapacity checked;
    if (cuvs_hnsw_capacity((uint64_t)cmd->n_vecs, cmd->dim,
        cmd->graph_degree, cmd->intermediate_graph_degree, request.hierarchy, &checked)) goto done;
    if (owner_fd < 0 || fstat(owner_fd, &st) || !S_ISSOCK(st.st_mode)) goto done;
    fcntl(owner_fd, F_SETFD, FD_CLOEXEC);
    fcntl(vectors_fd, F_SETFD, FD_CLOEXEC);
    params.n_vecs = (uint64_t)cmd->n_vecs;
    params.dim = cmd->dim;
    params.metric = cmd->metric;
    params.graph_degree = cmd->graph_degree;
    params.intermediate_degree = cmd->intermediate_graph_degree;
    params.hierarchy = request.hierarchy;
    params.build_algo = request.build_algo;
    params.ef_construction = request.ef_construction;
    params.auto_overflow = g_hnsw_auto_overflow;
    params.ace_quality = g_hnsw_ace_quality;
    params.policy = &wire.policy;
    params.nn_readback = &wire.nn;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    uint64_t fold_wait_started = admission_mono_us();
    bool fold_waited = false;

    for (int i = 0; i < n_usable_gpus(); ++i)
        __atomic_fetch_add(&g_fold_waiters[usable_gpu(i)], 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < n_usable_gpus(); ++i)
        fold_waited |= __atomic_load_n(&g_fold_active[usable_gpu(i)], __ATOMIC_SEQ_CST);
#endif
    int wait_rc = cuvs_hnsw_wait_for_idle(&g_index_mutex, owner_fd, hnsw_gpu_work_pending, NULL);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    for (int i = 0; i < n_usable_gpus(); ++i)
        __atomic_fetch_sub(&g_fold_waiters[usable_gpu(i)], 1, __ATOMIC_SEQ_CST);
    if (fold_waited)
    {
        uint64_t finished = admission_mono_us();
        LOG_INFO("[page_fold_admission] op=HNSW db=%u index=%u wait_us=%llu withdrawn=%d"
                 " daemon_id=%llu request_id=%llu wait_started_us=%llu mono_us=%llu\n",
                 cmd->db_oid, cmd->index_oid, (unsigned long long) (finished - fold_wait_started),
                 wait_rc != 0, (unsigned long long) g_page_daemon_id,
                 (unsigned long long) t_fold_request_id, (unsigned long long) fold_wait_started,
                 (unsigned long long) finished);
    }
#endif
    if (wait_rc)
        goto cancelled;
    locked = 1;
    reply.error[0] = '\0';
    params.host_budget = hnsw_host_headroom(request.host_budget, reply.error, sizeof(reply.error));
    int device = usable_gpu(0);
    CuvsAdmissionFields physical_rej;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    while (params.host_budget && page_fold_unoffered_parent_locked(device) &&
           cuvs_build_physical_refuse(cuvs_vram_raw_free_bytes_on(device)))
    {
        if (cuvs_hnsw_owner_cancelled(owner_fd)) goto cancelled;
        (void) page_fold_reclaim_unoffered_locked(device);
    }
#endif
    if (physical_build_check(device, "BUILD_HNSW_FILE", cmd, &physical_rej))
    {
        reply.status = CUVS_STATUS_OOM_FALLBACK;
        snprintf(reply.error, sizeof(reply.error), "GPU physical memory pressure; retry later");
        (void)cuvs_admission_encode(&physical_rej, reply.err_out, sizeof(reply.err_out));
        attach_build_notices(&reply);
        goto done;
    }
#ifdef CUVS_CAGRA_FOLD_ENABLED
retry_hnsw_gpu_budget:
    reply.status = CUVS_STATUS_BUILD_FAILED;
    if (params.host_budget)
        reply.error[0] = '\0';
#endif
    params.gpu_budget = hnsw_gpu_budget(device, 1, &wire.budget.logical_used);
    wire.budget.pool_used = hnsw_pool_used(device);
    if (!params.host_budget || !params.gpu_budget)
    {
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (params.host_budget && hnsw_fold_reclaim_can_admit(&params, device))
        {
            if (cuvs_hnsw_owner_cancelled(owner_fd)) goto cancelled;
            (void) page_fold_reclaim_unoffered_locked(device);
            goto retry_hnsw_gpu_budget;
        }
#endif
        if (!reply.error[0])
            snprintf(reply.error, sizeof(reply.error), "HNSW host/GPU/cgroup headroom unavailable");
        goto done;
    }
    /* ADR-087 decision 4: route decided right after the lock and budgets,
     * before mkdtemp and the disk check, by the same pure resolver the
     * wrapper re-runs with these exact inputs. */
    CuvsHnswForecast route;
    reply.status = cuvs_hnsw_forecast_route(params.n_vecs, params.dim,
        params.graph_degree, params.intermediate_degree, params.hierarchy,
        params.build_algo, params.ef_construction, params.auto_overflow,
        params.host_budget, params.gpu_budget, &route, reply.error, sizeof(reply.error));
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (reply.status != CUVS_STATUS_OK && hnsw_fold_reclaim_can_admit(&params, device))
    {
        if (cuvs_hnsw_owner_cancelled(owner_fd)) goto cancelled;
        (void) page_fold_reclaim_unoffered_locked(device);
        goto retry_hnsw_gpu_budget;
    }
#endif
    wire.budget.host_estimate = route.host_estimate;
    wire.budget.host_budget = route.host_budget;
    wire.budget.gpu_estimate = route.gpu_estimate;
    wire.budget.gpu_budget = route.gpu_budget;
    hnsw_route_log("build", params.build_algo, &route, reply.error);
    if (reply.status != CUVS_STATUS_OK) goto done;
    reply.status = CUVS_STATUS_BUILD_FAILED;
    (void)cuvs_hnsw_reap_workdirs(g_index_dir);
    if (snprintf(workdir, sizeof(workdir), "%s/.hnsw-job-XXXXXX", g_index_dir)
            >= (int)sizeof(workdir) || !mkdtemp(workdir))
    {
        workdir[0] = '\0';
        snprintf(reply.error, sizeof(reply.error), "cannot create private HNSW disk directory");
        goto done;
    }
    char lease_path[8192];
    snprintf(lease_path, sizeof(lease_path), "%s/.lease", workdir);
    lease_fd = open(lease_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (lease_fd < 0 || flock(lease_fd, LOCK_EX | LOCK_NB))
    {
        snprintf(reply.error, sizeof(reply.error), "cannot acquire HNSW temporary directory lease");
        goto done;
    }
    /* Reject tmpfs even if configured as the daemon's index directory.
     * Same formula as the pre-spool check (UC-5 sub-decision 1(a)). */
    {
        uint64_t avail;
        int regular = hnsw_dir_disk(workdir, &avail);
        if (cuvs_hnsw_forecast_disk(&route, regular, avail, reply.error,
                                    sizeof(reply.error)) != CUVS_STATUS_OK)
            goto done;
    }
    (void)fstat(vectors_fd, &st);
    LOG_INFO("[hnsw_job] job=%s phase=start mono_us=%llu rows=%llu dim=%u input_dev=%llu input_ino=%llu\n",
        workdir, (unsigned long long)cuvs_hnsw_monotonic_us(),
        (unsigned long long)params.n_vecs, params.dim,
        (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
#ifdef CUVS_TEST_HOOKS
    {
        const char *pause = getenv("CUVS_TEST_HNSW_PRE_GPU_PAUSE_MS");
        if (pause)
        {
            long ms = strtol(pause, NULL, 10);
            if (ms > 0 && ms <= 10000)
            {
                uint64_t until = cuvs_hnsw_monotonic_us() + (uint64_t)ms * 1000;
                LOG_INFO("[hnsw_oom_test] job=%s phase=admitted-before-cuvs mono_us=%llu pause_ms=%ld\n",
                    workdir, (unsigned long long)cuvs_hnsw_monotonic_us(), ms);
                while (cuvs_hnsw_monotonic_us() < until)
                {
                    struct pollfd owner = {.fd = owner_fd, .events = POLLIN};
                    if (cuvs_hnsw_owner_cancelled(owner_fd)) goto cancelled;
                    (void)poll(&owner, 1, 100);
                }
            }
        }
    }
#endif
#ifdef CUVS_TEST_HOOKS
    HnswTestPhase phase = {.owner_fd = owner_fd, .workdir = workdir};
    params.phase_hook = hnsw_test_phase;
    params.phase_arg = &phase;
#endif
    reply.status = cuvs_hnsw_build_file(vectors_fd, owner_fd, &params, workdir,
        device, &result_fd, reply.error, sizeof(reply.error));
    /* [hnsw_route] and the receipt must name the same route (Q4-6 (iii)),
     * except a recorded kNN-graph fallback: auto decided resident IVF-PQ,
     * cuVS rejected its kNN graph, the wrapper built ACE-disk. */
    int graph_fallback = (wire.policy.route_flags & CUVS_HNSW_ROUTE_FLAG_GRAPH_FALLBACK)
        && route.decision.route == CUVS_HNSW_ROUTE_IVF_PQ && !route.decision.overflowed
        && wire.policy.route == CUVS_HNSW_ROUTE_ACE;
    if (reply.status == CUVS_STATUS_OK && !graph_fallback
        && (wire.policy.route != route.decision.route
            || !!(wire.policy.route_flags & CUVS_HNSW_ROUTE_FLAG_AUTO_OVERFLOW)
               != !!route.decision.overflowed))
    {
        reply.status = CUVS_STATUS_BUILD_FAILED;
        snprintf(reply.error, sizeof(reply.error), "HNSW receipt route %s differs from decided route %s",
                 cuvs_hnsw_route_name(wire.policy.route), cuvs_hnsw_route_name(route.decision.route));
    }
    /* ACE partition-builder readback from the returned receipt (cuvs_hnsw_policy.h). */
    if (reply.status == CUVS_STATUS_OK && wire.policy.route == CUVS_HNSW_ROUTE_ACE)
    {
        cuvs_hnsw_ace_readback_fill(&wire.ace, params.ace_quality, wire.policy.ace_ef,
            wire.policy.degree, wire.policy.n_rows, wire.policy.partitions,
            cuvs_hnsw_sdk_nn_default_iterations());
        LOG_INFO("[hnsw_job] job=%s phase=ace-readback quality=%u source=%s ace_ef=%u "
                 "local_intermediate=%u local_iterations=%u partitions=%u partitions_origin=%s\n", workdir,
                 wire.ace.quality, wire.ace.quality_source ? "manual" : "auto", wire.policy.ace_ef,
                 wire.ace.local_intermediate, wire.ace.local_iterations, wire.policy.partitions,
                 cuvs_hnsw_ace_partitions_origin(&wire.policy));
    }
    LOG_INFO("[hnsw_job] job=%s phase=wrapper-return mono_us=%llu status=%u owner_cancelled=%d gpu_free_now=%zu resident_now=%zu\n",
        workdir, (unsigned long long)cuvs_hnsw_monotonic_us(), reply.status,
        cuvs_hnsw_owner_cancelled(owner_fd), cuvs_vram_free_bytes_on(device), total_vram_used(device));
    goto done;
 cancelled:
    reply.status = CUVS_STATUS_CANCELED;
    snprintf(reply.error, sizeof(reply.error), "HNSW owner cancelled or disconnected");
 done:
    if (locked) pthread_mutex_unlock(&g_index_mutex);
    if (vectors_fd >= 0) close(vectors_fd);
    if (workdir[0])
    {
        char lease_path[8192];
        snprintf(lease_path, sizeof(lease_path), "%s/.lease", workdir);
        unlink(lease_path);
        if (rmdir(workdir) != 0 && errno != ENOENT)
        {
            // Keep an unlocked lease marker if cleanup was incomplete, so a
            // later startup/build can reap the private directory safely.
            int marker = open(lease_path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
            if (marker >= 0) close(marker);
            LOG_WARN("[hnsw_build] deferred temporary cleanup: %s\n", workdir);
        }
    }
    if (lease_fd >= 0) close(lease_fd);
    if (owner_fd >= 0 && cuvs_hnsw_owner_cancelled(owner_fd))
        reply.status = CUVS_STATUS_CANCELED;
    if (reply.status != CUVS_STATUS_OK && result_fd >= 0)
    { close(result_fd); result_fd = -1; }
    wire.header = reply;
    token = 'R';
#ifdef CUVS_CAGRA_FOLD_ENABLED
    uint64_t when = admission_mono_us();
#endif
    bool sent = send_all(client_fd, &token, 1) == 0 &&
        cuvs_fd_send(client_fd, result_fd, &wire, sizeof(wire)) == 0;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    page_fold_log_reply(&reply, sent, when);
#endif
    if (sent && reply.status == CUVS_STATUS_OK)
    {
        /* The backend ACKs receipt of its own kernel reference; it then owns
         * the temporary file through PG conversion and closes it on ERROR. */
        struct pollfd pfd = {.fd = owner_fd, .events = POLLIN};
        if (poll(&pfd, 1, 30000) > 0) (void)recv(owner_fd, &token, 1, 0);
    }
    if (result_fd >= 0) close(result_fd);
    if (owner_fd >= 0) close(owner_fd);
}

/* ----------------------------------------------------------------
 * Per-connection thread
 * ---------------------------------------------------------------- */
/* ----------------------------------------------------------------
 * I3-B: manual cache ops, status text, reclaim thread (v6 C7, C8, EV-5)
 * ---------------------------------------------------------------- */

/* A text buffer for the status ops. */
typedef struct TextBuf { char *p; size_t len, cap; int oom; } TextBuf;

static void
tb_printf(TextBuf *b, const char *fmt, ...)
{
    va_list ap;
    if (b->oom)
        return;
    for (;;)
    {
        size_t room = b->cap - b->len;
        va_start(ap, fmt);
        int w = vsnprintf(b->p ? b->p + b->len : NULL, b->p ? room : 0, fmt, ap);
        va_end(ap);
        if (w < 0) { b->oom = 1; return; }
        if (b->p && (size_t)w < room) { b->len += (size_t)w; return; }
        size_t ncap = b->cap ? b->cap * 2 : 4096;
        while (ncap - b->len <= (size_t)w)
            ncap *= 2;
        if (ncap > CUVS_IPC_TEXT_MAX + 1) { b->oom = 1; return; }
        char *np = realloc(b->p, ncap);
        if (!np) { b->oom = 1; return; }
        b->p = np;
        b->cap = ncap;
    }
}

static void
send_text(int client_fd, TextBuf *b)
{
    CuvsReplyHeader hdr = {0};
    if (b->oom)
    {
        hdr.status = CUVS_STATUS_ERROR;
        snprintf(hdr.error, sizeof(hdr.error), "status text too large");
        send_all(client_fd, &hdr, sizeof(hdr));
    }
    else
    {
        hdr.status = CUVS_STATUS_OK;
        hdr.n_results = (uint32_t)b->len;
        send_all(client_fd, &hdr, sizeof(hdr));
        if (b->len)
            send_all(client_fd, b->p, b->len);
    }
    free(b->p);
}

static void
reply_msg(int client_fd, int status, const char *fmt, ...)
{
    CuvsReplyHeader hdr = {0};
    va_list ap;
    hdr.status = (uint32_t)status;
    va_start(ap, fmt);
    vsnprintf(hdr.error, sizeof(hdr.error), fmt, ap);
    va_end(ap);
    attach_build_notices(&hdr);
    send_all(client_fd, &hdr, sizeof(hdr));
}

/* GPU an entry is accounted on for single-GPU purposes (sharded: shard 0). */
static int
entry_home_gpu(const IndexEntry *e)
{
    if (e->shard_count >= 2 && e->shards)
        return (int)e->shards[0].gpu_device_id;
    return (int)e->gpu_device_id;
}

static size_t
entry_total_bytes(const IndexEntry *e)
{
    size_t t = 0;
    for (int i = 0; i < n_usable_gpus(); i++)
        t += entry_bytes_on(e, usable_gpu(i));
    return t;
}

static const char *k_unload_warning =
    "unloaded; warning: delta or tombstone file present, GPU path switches to "
    "CPU replan until REINDEX";

static void
handle_manual(int client_fd, const CuvsCmdFrame *cmd)
{
    uint32_t db = cmd->db_oid, idx = cmd->index_oid;
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = find_index(db, idx);

    switch (cmd->op)
    {
        case CUVS_OP_UNLOAD:
        case CUVS_OP_UNLOAD_PAGE_LEGACY:
        {
            bool page_busy = false;
            int page_released = cmd->op == CUVS_OP_UNLOAD_PAGE_LEGACY ?
                unload_page_graphs_locked(db, idx, &page_busy) : 0;

            if (!e)
            {
                pthread_mutex_unlock(&g_index_mutex);
                if (page_busy)
                    reply_msg(client_fd, CUVS_STATUS_ERROR,
                              "in use: retry after current queries finish");
                else
                    reply_msg(client_fd, CUVS_STATUS_OK, "%s",
                              page_released ? "unloaded" : "not resident");
                return;
            }
            if (e->pinned)
            {
                pthread_mutex_unlock(&g_index_mutex);
                reply_msg(client_fd, CUVS_STATUS_ERROR,
                          "pinned: run pg_cuvs_unpin first");
                return;
            }
            if (e->inflight > 0)
            {
                pthread_mutex_unlock(&g_index_mutex);
                reply_msg(client_fd, CUVS_STATUS_ERROR,
                          "in use: retry after current queries finish");
                return;
            }
            /* Warn when this save rewrites .tids under a delta/tombstone
             * sidecar of a CAGRA index that changed since it was saved. */
            bool save_legacy = cmd->op == CUVS_OP_UNLOAD;
            int warn = save_legacy && entry_is_cagra_single(e) && !e->file_current &&
                       cuvs_entry_sidecar_kind(g_index_dir, db, idx) != CUVS_SIDECAR_NONE;
            int pf = 0;
            (void) evict_entry(e, entry_home_gpu(e), CUVS_EVICT_MANUAL_UNLOAD, 0,
                               CUVS_RQ_MANUAL, &pf, save_legacy);
            pthread_mutex_unlock(&g_index_mutex);
            if (pf)
                reply_msg(client_fd, CUVS_STATUS_ERROR,
                          "save failed: index stays resident (see daemon log)");
            else
                reply_msg(client_fd, CUVS_STATUS_OK, "%s",
                          warn ? k_unload_warning : "unloaded");
            return;
        }
        case CUVS_OP_LOAD:
        case CUVS_OP_PIN:
        {
            int loaded_now = 0;
            if (!e)
            {
                t_manual_loading = 1;
                int load_rc = load_index(db, idx, CUVS_RQ_LOAD);
                t_manual_loading = 0;
                if (load_rc != 0)
                {
                    int r = g_last_admit_reason;
                    pthread_mutex_unlock(&g_index_mutex);
                    if (t_reload_rej.reason != CUVS_ADMISSION_NONE)
                    {
                        send_admission_reject(client_fd, CUVS_STATUS_OOM_FALLBACK,
                            "not loaded: GPU memory admission refused", &t_reload_rej);
                        return;
                    }
                    if (r == CUVS_ADMISSION_AR5)
                        reply_msg(client_fd, CUVS_STATUS_ERROR,
                                  "not loaded: the indexes that could make room are pinned, in use, or still protected");
                    else if (r == CUVS_ADMISSION_NONE)
                        reply_msg(client_fd, CUVS_STATUS_ERROR,
                                  "not loaded: no usable index files for %u/%u", db, idx);
                    else
                        reply_msg(client_fd, CUVS_STATUS_ERROR,
                                  "not loaded: GPU memory is insufficient even after "
                                  "unloading every unpinned index");
                    return;
                }
                loaded_now = 1;
                e = find_index(db, idx);
            }
            if (cmd->op == CUVS_OP_LOAD)
            {
                pthread_mutex_unlock(&g_index_mutex);
                reply_msg(client_fd, CUVS_STATUS_OK, loaded_now ? "loaded" : "already resident");
                return;
            }
            if (e->pinned)
            {
                pthread_mutex_unlock(&g_index_mutex);
                reply_msg(client_fd, CUVS_STATUS_OK, "already pinned");
                return;
            }
            /* EV-6: per-GPU pinned total <= pin-max-pct of budget_eff. */
            for (int i = 0; i < n_usable_gpus(); i++)
            {
                int dev = usable_gpu(i);
                size_t mine = entry_bytes_on(e, dev);
                size_t beff = budget_eff_bytes(dev), pinned = 0;
                if (mine == 0 || beff == 0)
                    continue;
                for (int j = 0; j < g_n_indexes; j++)
                    if (g_indexes[j].valid && g_indexes[j].pinned)
                        pinned += entry_bytes_on(&g_indexes[j], dev);
                if (pinned + mine > beff / 100 * g_reclaim.pin_max_pct)
                {
                    pthread_mutex_unlock(&g_index_mutex);
                    reply_msg(client_fd, CUVS_STATUS_ERROR,
                              "pin limit: pinned bytes on GPU %d would exceed --pin-max-pct %u%%",
                              dev, g_reclaim.pin_max_pct);
                    return;
                }
            }
            e->pinned = 1;
            pthread_mutex_unlock(&g_index_mutex);
            reply_msg(client_fd, CUVS_STATUS_OK, loaded_now ? "loaded and pinned" : "pinned");
            return;
        }
        case CUVS_OP_UNPIN:
        default:
        {
            const char *m = !e ? "not resident" : (!e->pinned ? "not pinned" : "unpinned");
            if (e)
                e->pinned = 0;
            pthread_mutex_unlock(&g_index_mutex);
            reply_msg(client_fd, CUVS_STATUS_OK, "%s", m);
            return;
        }
    }
}

/* Runtime-settable knob table (index into g_reclaim_src/changed_at). */
static const char *k_rt_names[] = {
    "reclaim-mode", "reclaim-free-bytes", "evict-min-idle-s", "evict-hit-bonus-s",
    "evict-hit-cap", "reclaim-high-pct", "reclaim-low-pct", "reclaim-tick-s",
};
#define K_RT_N ((int)(sizeof(k_rt_names) / sizeof(k_rt_names[0])))

static int
rt_index(const char *name)
{
    for (int i = 0; i < K_RT_N; i++)
        if (strcmp(k_rt_names[i], name) == 0)
            return i;
    return -1;
}

static void
handle_reclaim_set(int client_fd, const CuvsCmdFrame *cmd)
{
    char name[sizeof(cmd->shm_key)], value[sizeof(cmd->filter_shm_key)], err[160];
    memcpy(name, cmd->shm_key, sizeof(name));
    name[sizeof(name) - 1] = '\0';
    memcpy(value, cmd->filter_shm_key, sizeof(value));
    value[sizeof(value) - 1] = '\0';
    pthread_mutex_lock(&g_index_mutex);
    if (cuvs_reclaim_runtime_set(&g_reclaim, name, value, err, sizeof(err)) != 0)
    {
        pthread_mutex_unlock(&g_index_mutex);
        reply_msg(client_fd, CUVS_STATUS_ERROR, "%s", err);
        return;
    }
    int k = rt_index(name);
    if (k >= 0)
    {
        snprintf(g_reclaim_src[k], sizeof(g_reclaim_src[k]), "function");
        g_reclaim_changed_at[k] = time(NULL);
    }
    pthread_mutex_unlock(&g_index_mutex);
    LOG_INFO("[reclaim_set] %s = %s (takes effect at the next reclaim tick)\n", name, value);
    reply_msg(client_fd, CUVS_STATUS_OK, "%s = %s", name, value);
}

/* Current value of a runtime knob as JSON. Caller holds the mutex. */
static void
rt_value_json(TextBuf *b, int k)
{
    const CuvsReclaimParams *p = &g_reclaim;
    switch (k)
    {
        case 0: tb_printf(b, "\"%s\"", cuvs_reclaim_mode_name(p->mode)); break;
        case 1: tb_printf(b, "%llu", (unsigned long long)p->f_fixed); break;
        case 2: tb_printf(b, "%lld", (long long)p->t_min_s); break;
        case 3: tb_printf(b, "%lld", (long long)p->bonus_s); break;
        case 4: tb_printf(b, "%u", p->hits_cap); break;
        case 5: tb_printf(b, "%u", p->hi_pct); break;
        case 6: tb_printf(b, "%u", p->lo_pct); break;
        default: tb_printf(b, "%lld", (long long)p->tick_s); break;
    }
}

static void
handle_reclaim_status(int client_fd)
{
    TextBuf b = {0};
    char scope[32];
    pthread_mutex_lock(&g_index_mutex);
    cuvs_format_evict_scope(&g_reclaim.scope, scope, sizeof(scope));
    tb_printf(&b, "{\"build_evict_scope\":\"%s\",\"pin_max_pct\":%u,"
                  "\"reclaim_free_max_pct\":%u,\"reclaim_free_window_min\":%u,"
                  "\"reclaim_floor_pct\":%u,\"load_soft_evict\":\"%s\","
                  "\"reindex_self_replace\":\"%s\",\"usage_stats_file\":\"%s\","
                  "\"rmm_peak_meter\":\"%s\",\"reclaim_params\":{",
              scope, g_reclaim.pin_max_pct, g_reclaim.f_cap_pct, g_reclaim.window_min,
              g_reclaim.floor_pct, g_reclaim.soft_evict ? "on" : "off",
              g_reclaim.self_replace ? "on" : "off", g_reclaim.usage_file ? "on" : "off",
              g_reclaim.peak_meter ? "on" : "off");
    for (int k = 0; k < K_RT_N; k++)
    {
        tb_printf(&b, "%s\"%s\":{\"value\":", k ? "," : "", k_rt_names[k]);
        rt_value_json(&b, k);
        tb_printf(&b, ",\"source\":\"%s\",\"changed_at\":",
                  g_reclaim_src[k][0] ? g_reclaim_src[k] : "default");
        if (g_reclaim_changed_at[k])
            tb_printf(&b, "%lld}", (long long)g_reclaim_changed_at[k]);
        else
            tb_printf(&b, "null}");
    }
    tb_printf(&b, "},\"build_physical_floor_bytes\":%llu,\"physical_build_guard\":[",
              (unsigned long long)CUVS_BUILD_PHYSICAL_FLOOR_BYTES);
    for (int i = 0; i < n_usable_gpus(); i++)
    {
        int dev = usable_gpu(i);
        tb_printf(&b, "%s{\"device_id\":%d,\"rejects\":%llu,\"last_reject_free_bytes\":%llu}",
                  i ? "," : "", dev,
                  (unsigned long long)g_physical_build_rejects[dev],
                  (unsigned long long)g_physical_build_last_free[dev]);
    }
    tb_printf(&b, "]}");
    pthread_mutex_unlock(&g_index_mutex);
    send_text(client_fd, &b);
}

static const char *
warmup_state_name(WarmupState w)
{
    switch (w)
    {
        case WARMUP_HOT:         return "hot";
        case WARMUP_COLD:        return "cold";
        case WARMUP_QUEUED:      return "queued";
        case WARMUP_DOWNLOADING: return "downloading";
        case WARMUP_LOADING:     return "loading";
        case WARMUP_FAILED:      return "failed";
    }
    return "?";
}

static void
index_status_row(TextBuf *b, uint32_t db, uint32_t idx, const char *state,
                 const char *kind, const IndexEntry *e, const char *warm)
{
    const EvictHistory *h = evict_history(db, idx, 0);
    CuvsEvictParams pp = evict_params_now();
    time_t now = time(NULL);
    long long protect_until = 0;
    int eligible = 0;
    if (e)
    {
        CuvsEvictCand c = entry_cand(e, entry_home_gpu(e));
        eligible = cuvs_evict_eligible(&c, (int64_t)now, &pp);
        if (e->last_search)
            protect_until = (long long)e->last_search +
                cuvs_evict_protect_s(e->hits, pp.t_min_s, pp.bonus_s, pp.hits_cap);
    }
    tb_printf(b, "%u\t%u\t%s\t%s\t%d\t%zu\t%lld\t%lld\t%u\t%d\t%d\t%lld\t%d\t%s\t%d\t%lld\t%s\t"
                 "%llu\t%lld\t%s\t%d\t%llu"
                 /* I3-E: dataset_attached = -1 (NULL). No wrapper API reads a
                  * loaded CAGRA handle's attach state yet (later stage). */
                 "\t-1\n",
              db, idx, state, kind,
              e ? entry_home_gpu(e) : -1,
              e ? entry_total_bytes(e) : (size_t)0,
              e ? (long long)e->last_search : 0LL,
              e ? (long long)e->loaded_at : 0LL,
              e ? e->hits : 0u,
              e ? e->pinned : 0,
              e ? e->inflight : 0,
              protect_until, eligible,
              cuvs_sidecar_kind_name(cuvs_entry_sidecar_kind(g_index_dir, db, idx)),
              e ? e->file_current : 0,
              e ? (long long)e->n_extended : 0LL,
              warm ? warm : "",
              h ? (unsigned long long)h->evict_count : 0ULL,
              h ? (long long)h->last_evict_at : 0LL,
              h && h->last_evict_reason >= 0
                  ? cuvs_evict_reason_name((CuvsEvictReason)h->last_evict_reason) : "",
              h ? h->last_build_self_replace : -1,
              h ? (unsigned long long)h->last_build_unloaded : 0ULL);
}

static const char *
entry_kind(const IndexEntry *e)
{
    if (e->shard_count >= 2) return "sharded";
    if (e->ivfpq_handle)     return "ivfpq";
    if (e->is_flat)          return "flat";
    return "cagra";
}

static void
page_status_row(TextBuf *b, const PageCagraGraph *page)
{
    const CuvsEvictParams params = evict_params_now();
    CuvsEvictCand candidate = {.last_use = page->last_search, .hits = page->hits};
    int64_t protect_until = page->last_search ? page->last_search +
        cuvs_evict_protect_s(page->hits, params.t_min_s, params.bonus_s, params.hits_cap) : 0;
    int eligible = cuvs_evict_eligible(&candidate, time(NULL), &params);

    /* Keep the v6 columns. A page graph has no legacy warmup state; report
     * the incarnation there so the resident generations can be distinguished. */
    tb_printf(b, "%u\t%u\tresident\tpage_cagra\t%d\t%zu\t%lld\t%lld\t%u\t0\t0\t%lld\t%d"
                 "\tnone\t1\t0\tincarnation:%016llx\t0\t0\t\t-1\t0\t1\n",
              page->db_oid, page->index_oid, page->gpu,
              page->bytes + page->bf_bytes[0] + page->bf_bytes[1],
              (long long) page->last_search, (long long) page->loaded_at, page->hits,
              (long long) protect_until, eligible, (unsigned long long) page->index_nonce);
}

static int
key_known(uint32_t db, uint32_t idx)
{
    if (find_index(db, idx))
        return 1;
    for (int i = 0; i < g_n_cold_indexes; i++)
        if (g_cold_indexes[i].valid && g_cold_indexes[i].db_oid == db &&
            g_cold_indexes[i].index_oid == idx)
            return 1;
    return 0;
}

static void
handle_index_status(int client_fd)
{
    TextBuf b = {0};
    tb_printf(&b, "%s%s\n", CUVS_INDEX_STATUS_COLS, CUVS_INDEX_STATUS_COLS_I3E);
    pthread_mutex_lock(&g_index_mutex);
    for (int i = 0; i < g_n_indexes; i++)
    {
        const IndexEntry *e = &g_indexes[i];
        if (e->valid)
            index_status_row(&b, e->db_oid, e->index_oid, "resident", entry_kind(e), e,
                             warmup_state_name(e->warmup_state));
    }
    for (const PageCagraGraph *page = g_page_graphs; page; page = page->next)
        page_status_row(&b, page);
    for (int i = 0; i < g_n_cold_indexes; i++)
    {
        const ColdIndexEntry *ce = &g_cold_indexes[i];
        if (ce->valid)
            index_status_row(&b, ce->db_oid, ce->index_oid, "cold", "cagra", NULL,
                             warmup_state_name(ce->warmup_state));
    }
    /* not_resident rows come from the index files (C8): .cagra, .shards,
     * .vectors, .ivfpq keys that are neither resident nor cold. The usage
     * stats file has a dot-name and never parses as a key. */
    DIR *dir = opendir(g_index_dir);
    if (dir)
    {
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL)
        {
            uint32_t db, idx;
            char tail[16] = {0};
            if (sscanf(ent->d_name, "%u_%u.%15s", &db, &idx, tail) != 3)
                continue;
            const char *kind = strcmp(tail, "cagra") == 0 ? "cagra"
                             : strcmp(tail, "shards") == 0 ? "sharded"
                             : strcmp(tail, "ivfpq") == 0 ? "ivfpq"
                             : strcmp(tail, "vectors") == 0 ? "flat" : NULL;
            if (!kind || key_known(db, idx))
                continue;
            /* a cagra index also writes .vectors: report it once, as cagra */
            if (strcmp(kind, "flat") == 0)
            {
                char p[512];
                struct stat st;
                index_file_path(p, sizeof(p), g_index_dir, db, idx);
                if (stat(p, &st) == 0)
                    continue;
                shards_manifest_path(p, sizeof(p), g_index_dir, db, idx);
                if (stat(p, &st) == 0)
                    continue;
            }
            index_status_row(&b, db, idx, "not_resident", kind, NULL, "");
        }
        closedir(dir);
    }
    pthread_mutex_unlock(&g_index_mutex);
    send_text(client_fd, &b);
}

/* I3-E tail of one memory_status row (CUVS_MEMORY_STATUS_COLS_I3E order).
 * pool_used / pool_reserved are -1 (NULL) when the GPU has no RMM pool quota
 * or the pool cannot be read. Caller holds g_index_mutex. */
/* Byte counts go out as signed int64 ('l'/'n' kinds): a saturated
 * uint64 counter (cuvs_lw_sat_add) is clamped, not sent as a value the
 * backend refuses to parse. */
static long long
i3e_i64(uint64_t v)
{
    return v > (uint64_t)INT64_MAX ? (long long)INT64_MAX : (long long)v;
}

static void
memory_status_row_i3e(TextBuf *b, int dev)
{
    CuvsRmmPoolStats ps;
    int pool_ok = g_rmm_pool_limits[dev] > 0 && cuvs_rmm_pool_stats(dev, &ps) == 0;
    int last = g_last_reject_reason1[dev] - 1;
    tb_printf(b, "\t%zu\t%zu\t%lld\t%lld\t%zu\t%lld\t%d",
              g_max_vram_per_gpu[dev], g_rmm_pool_limits[dev],
              pool_ok ? (long long)ps.used_bytes : -1LL,
              pool_ok ? (long long)ps.reserved_bytes : -1LL,
              g_pending_rmm_build_vram[dev],
              i3e_i64(g_lw_pending[dev]),
              g_pending_build_count[dev]);
    for (int r = 0; r < CUVS_I3E_N_REJECT_REASONS; r++)
        tb_printf(b, "\t%lld", i3e_i64(g_rejects[dev][r]));
    tb_printf(b, "\t%s\t%lld\t%lld\t%lld\n",
              last >= 0 ? cuvs_admission_reason_name((CuvsAdmissionReason)last) : "",
              (long long)g_last_reject_at[dev],
              i3e_i64(g_managed_spill_builds[dev]),
              i3e_i64(g_managed_spill_bytes_max[dev]));
}

static void
handle_memory_status(int client_fd)
{
    TextBuf b = {0};
    tb_printf(&b, "%s%s\n", CUVS_MEMORY_STATUS_COLS, CUVS_MEMORY_STATUS_COLS_I3E);
    pthread_mutex_lock(&g_index_mutex);
    for (int i = 0; i < n_usable_gpus(); i++)
    {
        int dev = usable_gpu(i);
        size_t pinned = 0;
        int n_res = 0, n_pin = 0;
        uint64_t total_ev = 0;
        char fsrc[48];
        for (int j = 0; j < g_n_indexes; j++)
        {
            const IndexEntry *e = &g_indexes[j];
            size_t on = e->valid ? entry_bytes_on(e, dev) : 0;
            if (!e->valid || !entry_on_device(e, dev))
                continue;
            n_res++;
            if (e->pinned) { pinned += on; n_pin++; }
        }
        for (int r = 0; r < CUVS_EVICT__COUNT; r++)
            total_ev += g_evict_by_reason[dev][r];
        cuvs_format_free_src(&g_reclaim_f[dev], fsrc, sizeof(fsrc));
        CuvsRmmPoolStats ps;
        memset(&ps, 0, sizeof(ps));
        tb_printf(&b, "%d\t%zu\t%zu\t%zu\t%zu\t%d\t%d\t%s\t%llu\t%s\t%lld\t%s\t%llu\t%llu\t%llu\t"
                      "%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu",
                  dev, budget_eff_bytes(dev), resident_bytes(dev),
                  g_pending_build_vram[dev], pinned, n_res, n_pin,
                  cuvs_reclaim_mode_name(g_reclaim.mode),
                  g_reclaim.mode == CUVS_RECLAIM_HEADROOM
                      ? (unsigned long long)g_reclaim_f[dev].f_bytes : 0ULL,
                  g_reclaim.mode == CUVS_RECLAIM_HEADROOM ? fsrc : "none",
                  (long long)g_last_reclaim_at[dev],
                  cuvs_reclaim_trigger_name(g_last_reclaim_trigger[dev]),
                  (unsigned long long)g_reclaim_runs[dev],
                  (unsigned long long)g_reclaim_skip_sidecar[dev],
                  (unsigned long long)g_cache_persist_fail[dev],
                  (unsigned long long)g_evict_by_reason[dev][CUVS_EVICT_ADMIT_BUILD],
                  (unsigned long long)g_evict_by_reason[dev][CUVS_EVICT_RELOAD],
                  (unsigned long long)g_evict_by_reason[dev][CUVS_EVICT_SOFT],
                  (unsigned long long)g_evict_by_reason[dev][CUVS_EVICT_RECLAIM],
                  (unsigned long long)g_evict_by_reason[dev][CUVS_EVICT_MANUAL_UNLOAD],
                  (unsigned long long)g_evict_by_reason[dev][CUVS_EVICT_SLOT],
                  (unsigned long long)total_ev,
                  (unsigned long long)g_cache_drops,
                  (unsigned long long)g_history_dropped,
                  (unsigned long long)cuvs_rmm_pool_peak_bytes(dev));
        memory_status_row_i3e(&b, dev);   /* I3-E columns, then '\n' */
    }
    pthread_mutex_unlock(&g_index_mutex);
    send_text(client_fd, &b);
}

/* ---- reclaim thread (EV-5) ---- */

static uint64_t g_reclaim_ticks;
static pthread_t g_reclaim_tid;
static int      g_reclaim_started;
static int      g_reclaim_last_quiet_skips[CUVS_MAX_GPUS];

/* One reclaim pass on device_id. Caller holds g_index_mutex. */
static void
reclaim_gpu(int dev, time_t now)
{
    size_t beff = budget_eff_bytes(dev);
    int64_t window_s = (int64_t)g_reclaim.window_min * 60;
    cuvs_reclaim_free_target(&g_admit_log, dev, (int64_t)now, window_s, beff,
                             g_reclaim.f_cap_pct, g_reclaim.f_fixed, &g_reclaim_f[dev]);
    CuvsReclaimGoal g = { g_reclaim.mode, beff, g_reclaim.hi_pct, g_reclaim.lo_pct,
                          g_reclaim.floor_pct,
                          g_reclaim.mode == CUVS_RECLAIM_HEADROOM ? g_reclaim_f[dev].f_bytes : 0 };
    size_t resident = resident_bytes(dev), before = resident;
    CuvsReclaimTrigger trig = cuvs_reclaim_trigger(&g, resident);
    if (trig == CUVS_TRIG_NONE || beff == 0)
        return;   /* below the lines: not a run (r13 13.2-N7) */

    g_reclaim_runs[dev]++;
    g_last_reclaim_at[dev] = now;
    g_last_reclaim_trigger[dev] = trig;

    int n = 0, evicted = 0, skipped = 0;
    CuvsEvictCand *c = calloc((size_t)(g_n_indexes > 0 ? g_n_indexes : 1), sizeof(*c));
    int *order = calloc((size_t)(g_n_indexes > 0 ? g_n_indexes : 1), sizeof(int));
    EvictSkip *keys = calloc((size_t)(g_n_indexes > 0 ? g_n_indexes : 1), sizeof(EvictSkip));
    if (!c || !order || !keys)
    {
        free(c); free(order); free(keys);
        return;
    }
    for (int i = 0; i < g_n_indexes; i++)
    {
        IndexEntry *e = &g_indexes[i];
        if (!e->valid || !entry_on_device(e, dev))
            continue;
        c[n] = entry_cand(e, dev);
        keys[n].db_oid = e->db_oid;
        keys[n].index_oid = e->index_oid;
        n++;
    }
    CuvsEvictParams pp = evict_params_now();
    int k = cuvs_reclaim_plan(c, n, &pp, (int64_t)now, order);
    for (int j = 0; j < k && cuvs_reclaim_need_more(&g, trig, resident); j++)
    {
        const CuvsEvictCand *v = &c[order[j]];
        if (!cuvs_reclaim_take(&g, trig, resident, v->bytes))
            continue;
        IndexEntry *e = find_index(keys[order[j]].db_oid, keys[order[j]].index_oid);
        if (!e)
            continue;
        /* Sidecar exclusion (track-split decision 4, UC-1 7b), decided under
         * the lock right before the save from the files themselves. */
        if (cuvs_reclaim_skip_sidecar(cuvs_entry_sidecar_kind(g_index_dir, e->db_oid,
                                                              e->index_oid),
                                      entry_is_cagra_single(e), e->file_current))
        {
            skipped++;
            continue;
        }
        int pf = 0;
        size_t freed = evict_entry(e, dev, CUVS_EVICT_RECLAIM, 0, CUVS_RQ_RECLAIM, &pf, true);
        if (pf)
            continue;   /* persist failure: skip this victim (persist_failures) */
        resident = freed > resident ? 0 : resident - freed;
        evicted++;
    }
    free(c); free(order); free(keys);

    g_reclaim_skip_sidecar[dev] += (uint64_t)skipped;
    /* Repeat suppression: an all-sidecar tick that changes nothing logs on
     * the first tick, every 12th tick, and whenever the skipped set size
     * changes; the counter above still counts every tick. */
    int quiet = evicted == 0 && skipped > 0 && skipped == g_reclaim_last_quiet_skips[dev];
    g_reclaim_last_quiet_skips[dev] = evicted == 0 ? skipped : 0;
    if (!quiet || g_reclaim_ticks % 12 == 0)
    {
        char fsrc[48];
        cuvs_format_free_src(&g_reclaim_f[dev], fsrc, sizeof(fsrc));
        /* ADR-086 [reclaim] schema (13): op gpu tick resident_before
         * resident_after hi_bytes lo_bytes evicted skip_sidecar trigger
         * f_bytes f_src mono_us. */
        LOG_INFO("[reclaim] op=%s gpu=%d tick=%llu resident_before=%zu resident_after=%zu "
                 "hi_bytes=%zu lo_bytes=%zu evicted=%d skip_sidecar=%d trigger=%s "
                 "f_bytes=%llu f_src=%s mono_us=%llu\n",
                 cuvs_reclaim_mode_name(g.mode), dev, (unsigned long long)g_reclaim_ticks,
                 before, resident, beff / 100 * g.hi_pct, beff / 100 * g.lo_pct,
                 evicted, skipped, cuvs_reclaim_trigger_name(trig),
                 (unsigned long long)g.f_bytes, g.f_bytes ? fsrc : "none",
                 (unsigned long long)mono_us());
    }
}

/* Snapshot of the registry for the usage stats file (no lock while writing). */
static void
usage_stats_write(void)
{
    CuvsUsageStat *s;
    int n = 0;
    pthread_mutex_lock(&g_index_mutex);
    s = calloc((size_t)(g_n_indexes > 0 ? g_n_indexes : 1), sizeof(*s));
    if (s)
        for (int i = 0; i < g_n_indexes && n < CUVS_USAGE_STATS_MAX; i++)
            if (g_indexes[i].valid)
            {
                s[n].db_oid = g_indexes[i].db_oid;
                s[n].index_oid = g_indexes[i].index_oid;
                s[n].last_use = (int64_t)g_indexes[i].last_search;
                s[n].hits = g_indexes[i].hits;
                s[n].pinned = g_indexes[i].pinned;
                n++;
            }
    pthread_mutex_unlock(&g_index_mutex);
    if (!s)
        return;
    size_t cap = (size_t)n * 64 + 128;
    char *buf = malloc(cap);
    long len = buf ? cuvs_usage_stats_format(s, n, buf, cap) : -1;
    free(s);
    if (len < 0)
    {
        free(buf);
        return;
    }
    char tmp[512], fin[512];
    usage_stats_path(tmp, sizeof(tmp), 1);
    usage_stats_path(fin, sizeof(fin), 0);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
    {
        free(buf);
        return;
    }
    ssize_t w = write(fd, buf, (size_t)len);
    int ok = w == len && fsync(fd) == 0;
    close(fd);
    free(buf);
    /* rename is atomic: readers see the old complete file or the new one. */
    if (!ok || rename(tmp, fin) != 0)
        unlink(tmp);
}

static void *
reclaim_thread(void *arg)
{
    (void) arg;
    while (!g_shutdown)
    {
        int64_t tick;
        pthread_mutex_lock(&g_index_mutex);
        tick = g_reclaim.tick_s;
        pthread_mutex_unlock(&g_index_mutex);
        for (int64_t t = 0; t < tick && !g_shutdown; t++)
            sleep(1);
        if (g_shutdown)
            break;
        time_t now = time(NULL);
        pthread_mutex_lock(&g_index_mutex);
        g_reclaim_ticks++;
        cuvs_admit_log_expire(&g_admit_log, (int64_t)now,
                              (int64_t)g_reclaim.window_min * 60);
        if (g_reclaim.mode != CUVS_RECLAIM_OFF)
            for (int i = 0; i < n_usable_gpus(); i++)
                reclaim_gpu(usable_gpu(i), now);
        pthread_mutex_unlock(&g_index_mutex);
        release_retired_page_overlays();
        /* UC-1 4c: written every tick whatever the mode (CK-24). */
        if (g_reclaim.usage_file)
            usage_stats_write();
    }
    return NULL;
}


static int
open_page_shm(const char *key, size_t key_size, size_t bytes)
{
    int fd;

    if (!memchr(key, '\0', key_size))
        return -1;
    fd = shm_open(key, O_RDONLY, 0);
    if (fd >= 0 && (!shm_check_peer_owner(fd, g_peer_uid) || !page_corpus_fits(fd, bytes)))
    {
        close(fd);
        return -1;
    }
    return fd;
}

static void *
map_page_shm(const char *key, size_t key_size, size_t bytes)
{
    int fd = open_page_shm(key, key_size, bytes);
    void *mem;

    if (fd < 0)
        return MAP_FAILED;
    mem = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    return mem;
}

typedef struct PageBfBuild
{
    PageGraphFoldRef graph_ref;
    CuvsCagraIndex source;
    size_t resident_bytes;
    size_t reservation;
    uint32_t precision;
} PageBfBuild;

/* Before replying to a BF miss, reserve capacity and pin the exact graph.
 * Optional BF copies do not evict another graph to obtain capacity. */
static void
page_bf_claim_locked(PageCagraGraph *graph, uint32_t precision, PageBfBuild *build)
{
    const int gpu = graph->gpu;
    const size_t vector_width = (size_t) graph->dim * (precision == 1 ? 2 : 4);
    const size_t row_bytes = vector_width + sizeof(float); /* includes cuVS norms */
    uint64_t now = cuvs_hnsw_monotonic_us();
    size_t limit, used, resident, peak;

    if (g_shutdown || g_unlocked_gpu_jobs || g_pending_build_vram[gpu] || g_page_bf_waiters[gpu] ||
        now < graph->bf_retry_after[precision] || graph->n_slots > SIZE_MAX / row_bytes)
        return;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (__atomic_load_n(&g_fold_waiters[gpu], __ATOMIC_SEQ_CST))
        return;
#endif
    graph->bf_retry_after[precision] = now + UINT64_C(1000000);
    resident = (size_t) graph->n_slots * row_bytes;
    /* A brute-force claim, not a CAGRA build: ADR-091's cap was measured on
     * CAGRA builds only, so this claim keeps the C3 proportional term. */
    peak = (size_t) cuvs_admission_needed_bytes(resident, 0, g_scratch_permille, 0);
    limit = budget_eff_bytes(gpu);
    used = total_vram_used(gpu);
    if (peak >= CUVS_ADMISSION_BYTES_SATURATED ||
        resident > SIZE_MAX - g_page_graph_bytes[gpu] ||
        (limit && (used >= limit || peak > limit - used)) || peak > gpu_free_vram_bytes(gpu))
        return;

    build->source = page_graph_fold_pin_locked(graph, &build->graph_ref);
    if (!build->source)
        return;
    build->resident_bytes = resident;
    build->reservation = peak;
    build->precision = precision;
    reserve_build_vram(peak, gpu);
    g_page_bf_claim[gpu] = peak;
    ++g_page_bf_owners;
    ++g_unlocked_gpu_jobs;
}

/* Caller holds the registry lock and found no copy at this precision. Returns
 * true for the first miss, which the caller logs after unlocking. */
static bool
page_bf_miss_locked(PageCagraGraph *graph, uint32_t precision, PageBfBuild *build)
{
    uint32_t bit = 1u << precision;
    bool first = (graph->bf_miss_reported & bit) == 0;

    graph->bf_miss_reported |= bit;
    page_bf_claim_locked(graph, precision, build);
    return first;
}

static void
page_bf_log_miss(const CuvsCmdFrame *cmd)
{
    LOG_INFO("[page-bf] %u/%u precision=%u missing; use exact heap search\n",
             cmd->db_oid, cmd->index_oid, cmd->bf_precision);
}

/* The connection thread can materialize the copy after delivering the
 * fallback reply. GPU allocation and copying happen outside g_index_mutex. */
static void
page_bf_complete(PageBfBuild *build, bool replied)
{
    PageCagraGraph *graph = build->graph_ref.entry;
    CuvsBfIndex bf = NULL;
    CuvsBfBuildStatus status = CUVS_BF_BUILD_FAILED;
    uint32_t precision = build->precision;

    if (!graph)
        return;
    if (replied && !g_shutdown)
    {
#ifdef CUVS_TEST_HOOKS
        page_overlay_test_gate("CUVS_TEST_PAGE_BF_ALLOC_FIFO");
#endif
        status = cuvs_bf_build_from_cagra(build->source, graph->n_slots, graph->dim,
                                         graph->metric, precision, graph->gpu, &bf);
    }
    if (status == CUVS_BF_BUILD_CUDA_UNCONFIRMED)
    {
        /* Preserve the borrowed graph and its charge until context teardown. */
        LOG_ERROR("[page-bf] CUDA completion unconfirmed gpu=%d db=%u index=%u precision=%u\n",
                  graph->gpu, graph->db_oid, graph->index_oid, precision);
        _Exit(EXIT_FAILURE);
    }

    pthread_mutex_lock(&g_index_mutex);
    if (bf && !graph->fold_retired && !g_shutdown)
    {
        graph->bf[precision] = bf;
        graph->bf_bytes[precision] = build->resident_bytes;
        g_page_graph_bytes[graph->gpu] += build->resident_bytes;
        bf = NULL;
    }
    if (bf)
    {
        pthread_mutex_unlock(&g_index_mutex);
        cuvs_bf_free(bf, graph->gpu);
        pthread_mutex_lock(&g_index_mutex);
    }
    graph->bf_retry_after[precision] = cuvs_hnsw_monotonic_us() + UINT64_C(1000000);
    release_build_vram(build->reservation, graph->gpu);
    g_page_bf_claim[graph->gpu] = 0;
    --g_unlocked_gpu_jobs;
    pthread_cond_broadcast(&g_page_bf_finished);
    pthread_mutex_unlock(&g_index_mutex);

#ifdef CUVS_TEST_HOOKS
    if (status == CUVS_BF_BUILD_OK)
        page_overlay_test_gate("CUVS_TEST_PAGE_BF_UNPIN_FIFO");
#endif
    /* Unpin can destroy a retired graph. Keep ownership through that free. */
    page_graph_fold_unpin(&build->graph_ref);
    pthread_mutex_lock(&g_index_mutex);
    --g_page_bf_owners;
    pthread_mutex_unlock(&g_index_mutex);
}

static int
page_graph_search(PageCagraGraph *graph, const CuvsCmdFrame *cmd, const float *queries,
                  int nq, int k, const uint32_t *excluded, CuvsSearchResult *raw)
{
    if (excluded || cmd->search_mode == 1)
    {
        CuvsBfIndex bf = graph->bf[cmd->bf_precision];

        if (excluded)
            return cuvs_bf_search_filtered(bf, queries, graph->dim, k,
                                           excluded, graph->n_slots, raw, graph->gpu);
        if (nq == 1)
            return cuvs_bf_search(bf, queries, graph->dim, k, raw, graph->gpu);
        return cuvs_bf_search_batch(bf, queries, nq, graph->dim, k, raw, graph->gpu);
    }
    if (cmd->use_cpu_hnsw && graph->cpu_hnsw)
    {
        for (int q = 0; q < nq; ++q)
            if (cuvs_hnsw_search(graph->cpu_hnsw, queries + (size_t) q * graph->dim,
                                 graph->dim, k, 0, raw + (size_t) q * k) != 0)
                return 1;
        return 0;
    }
    if (nq == 1)
        return cuvs_cagra_search(graph->handle, queries, graph->dim, k, raw,
                                 graph->gpu, cmd->itopk_size, cmd->search_width);
    return cuvs_cagra_search_batch(graph->handle, queries, nq, graph->dim, k, raw,
                                   graph->gpu, cmd->itopk_size, cmd->search_width);
}

/* Base-only serving. Slot ranges are independent from the legacy registry. */
static void
handle_page_search(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageSearchRequest request;
    CuvsReplyHeader reply = {0};
    PageBfBuild bf_build = {0};
    void *query = MAP_FAILED, *filter = MAP_FAILED;
    const float *vectors;
    CuvsSearchResult *raw = NULL;
    CuvsResult *results = NULL;
    size_t bytes = 0, filter_bytes = 0;
    int nq = 1;
    bool report_missing_bf = false;
    bool replied;
    bool batch = cmd->op == CUVS_OP_SEARCH_PAGES_BATCH;
    bool filtered = cmd->op == CUVS_OP_SEARCH_PAGES_FILTERED;
    uint32_t prefix = batch ? 2 * sizeof(uint32_t) : 0;
    struct timespec start, finish;

    reply.status = CUVS_STATUS_ERROR;
    if (recv_all(client_fd, &request.length, sizeof(request.length)) < 0 ||
        request.length != sizeof(request) ||
        recv_all(client_fd, (char *) &request + sizeof(request.length),
                 sizeof(request) - sizeof(request.length)) < 0 ||
        request.resume_count != 0 || request.resume_distance != 0 ||
        request.reserved != 0 || cmd->dim == 0 || cmd->dim > 65535 ||
        cmd->k == 0 || cmd->k > CUVS_PAGE_SEARCH_MAX_K || cmd->search_mode > 1 || cmd->bf_precision > 1 ||
        cmd->n_vecs < 1 || cmd->n_vecs > 1024 || batch != (cmd->n_vecs > 1) ||
        request.n_slots == 0 || request.n_slots > INT32_MAX ||
        (filtered ? cmd->n_filter_tids != (request.n_slots + 31) / 32 :
                    cmd->n_filter_tids != 0))
        goto done;
    if (request.tail != request.folded)
    {
        reply.status = CUVS_STATUS_NOT_FOUND;
        goto done;
    }

    nq = (int) cmd->n_vecs;
    bytes = prefix + (size_t) nq * cmd->dim * sizeof(float);
    query = map_page_shm(cmd->shm_key, sizeof(cmd->shm_key), bytes);
    if (query == MAP_FAILED)
        goto done;
    if (batch && (((const uint32_t *) query)[0] != (uint32_t) nq ||
                  ((const uint32_t *) query)[1] != cmd->dim))
        goto done;
    if (filtered)
    {
        filter_bytes = (size_t) cmd->n_filter_tids * sizeof(uint32_t);
        filter = map_page_shm(cmd->filter_shm_key, sizeof(cmd->filter_shm_key), filter_bytes);
        if (filter == MAP_FAILED)
            goto done;
    }
    vectors = (const float *) ((const char *) query + prefix);
    raw = malloc((size_t) nq * cmd->k * sizeof(*raw));
    results = calloc((size_t) nq * cmd->k, sizeof(*results));
    if (raw == NULL || results == NULL)
        goto done;

    clock_gettime(CLOCK_MONOTONIC, &start);
    pthread_mutex_lock(&g_index_mutex);
    PageCagraGraph *graph = find_page_graph(cmd, &request);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (!graph)
        page_sweep_absent_locked(cmd->db_oid, cmd->index_oid, &request);
#endif
    if (!graph || graph->dim != cmd->dim || graph->metric != cmd->metric)
        reply.status = CUVS_STATUS_NOT_FOUND;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    else if (graph->placeholder_boot)
        reply.status = filtered || batch ? CUVS_STATUS_NOT_FOUND :
            CUVS_STATUS_PAGE_NEED; /* An ordinary scan retries with its PG boot ID. */
    else if (graph->proxy_rows)
        reply.status = CUVS_STATUS_NOT_FOUND; /* This opcode has no slot-overlay merge. */
#endif
    else if ((filtered || cmd->search_mode == 1) && !graph->bf[cmd->bf_precision])
    {
        report_missing_bf = page_bf_miss_locked(graph, cmd->bf_precision, &bf_build);
        reply.status = CUVS_STATUS_NO_VECTORS;
        record_page_search_stat(graph, cmd, reply.status, 0, 0,
                                "page brute-force vectors are not resident");
    }
    else
    {
        int k = (int) (graph->n_slots < cmd->k ? graph->n_slots : cmd->k);
        int rc = page_graph_search(graph, cmd, vectors, nq, k, filtered ? filter : NULL, raw);

        reply.status = rc == 0 ? CUVS_STATUS_OK : CUVS_STATUS_OOM_FALLBACK;
        if (rc == 0)
        {
            graph->last_use = ++g_page_access;
            graph->last_search = time(NULL);
            if (graph->hits < UINT32_MAX)
                ++graph->hits;
            for (int q = 0; q < nq; ++q)
            {
                int written = 0;
                CuvsResult *row = results + (size_t) q * cmd->k;

                for (int i = 0; i < k; ++i)
                {
                    CuvsSearchResult *candidate = &raw[(size_t) q * k + i];
                    if (candidate->item_id >= 0 && (uint64_t) candidate->item_id < graph->n_slots)
                    {
                        row[written].tid = (uint64_t) candidate->item_id;
                        row[written++].distance = candidate->distance;
                    }
                }
                if (batch)
                    while ((uint32_t) written < cmd->k)
                        row[written++].tid = CUVS_PAGE_SLOT_INVALID;
                reply.n_results += written;
            }
            clock_gettime(CLOCK_MONOTONIC, &finish);
            record_page_search_stat(graph, cmd, CUVS_STATUS_OK,
                                    (uint32_t) ((finish.tv_sec - start.tv_sec) * 1000000 +
                                                (finish.tv_nsec - start.tv_nsec) / 1000),
                                    reply.n_results / (uint32_t) nq, NULL);
        }
        else
            record_page_search_stat(graph, cmd, reply.status, 0, 0,
                                    "page search failed on the GPU");
    }
    pthread_mutex_unlock(&g_index_mutex);
    if (report_missing_bf)
        page_bf_log_miss(cmd);
    clock_gettime(CLOCK_MONOTONIC, &finish);
    reply.latency_us = (uint32_t) ((finish.tv_sec - start.tv_sec) * 1000000 +
                                  (finish.tv_nsec - start.tv_nsec) / 1000);

done:
    if (query != MAP_FAILED) munmap(query, bytes);
    if (filter != MAP_FAILED) munmap(filter, filter_bytes);
    free(raw);
    replied = send_all(client_fd, &reply, sizeof(reply)) == 0;
    if (replied && reply.n_results)
        send_all(client_fd, results, reply.n_results * sizeof(*results));
    free(results);
    page_bf_complete(&bf_build, replied);
}

static void
initialize_page_daemon_id(void)
{
    uint64_t id;

    if (shm_key_random((unsigned char *) &id, sizeof(id)) == 0)
        g_page_daemon_id = id ? id : 1;
}

#ifdef CUVS_CAGRA_FOLD_ENABLED
#define PAGE_FOLD_MIN_POSITIONS 100U
#define PAGE_FOLD_MAX_POSITIONS (4U * CUVS_PAGE_BATCH_MAX)
#define PAGE_FOLD_IDLE_US (300 * UINT64_C(1000000))
#define PAGE_FOLD_CACHE_IDLE_US (30 * UINT64_C(1000000))

static uint32_t g_page_fold_batch_rows;
static bool g_page_fold_profile;

typedef struct PageFoldHostGraphBinding
{
    const void *device_graph;
    uint64_t daemon_id;
    uint64_t boot_id;
    uint64_t graph_nonce;
    uint64_t registered_order;
    uint64_t rows;
    uint64_t degree;
} PageFoldHostGraphBinding;

typedef struct PageFoldHostGraphCache
{
    uint32_t *graph;
    size_t bytes;
    uint64_t expires_us;
    PageFoldHostGraphBinding binding;
} PageFoldHostGraphCache;

static pthread_mutex_t g_page_fold_cache_mutex = PTHREAD_MUTEX_INITIALIZER;
static PageFoldHostGraphCache g_page_fold_idle_cache[CUVS_MAX_GPUS];
static uint64_t g_page_fold_cache_epoch;

static void
page_fold_configure(void)
{
    const char *batch = getenv("CUVS_PAGE_FOLD_BATCH_ROWS");
    const char *profile = getenv("CUVS_PAGE_FOLD_PROFILE");

    if (batch)
    {
        char *end;
        unsigned long rows;

        errno = 0;
        rows = strtoul(batch, &end, 10);
        if (*batch < '0' || *batch > '9' || *end || errno || rows > PAGE_FOLD_MAX_POSITIONS)
            LOG_WARN("[page_fold] CUVS_PAGE_FOLD_BATCH_ROWS must be 0..%u; using the default fold policy\n",
                     PAGE_FOLD_MAX_POSITIONS);
        else
            g_page_fold_batch_rows = (uint32_t) rows;
    }
    if (profile)
    {
        g_page_fold_profile = strcmp(profile, "1") == 0;
        if (!g_page_fold_profile && strcmp(profile, "0") != 0)
            LOG_WARN("[page_fold] CUVS_PAGE_FOLD_PROFILE must be 0 or 1; profiling is off\n");
    }
    if (batch || profile)
        LOG_INFO("[page_fold] optimized=%d min_positions=%u max_positions=%u profile=%d\n",
                 g_page_fold_batch_rows != 0, g_page_fold_batch_rows ? 1U : PAGE_FOLD_MIN_POSITIONS,
                 g_page_fold_batch_rows ? g_page_fold_batch_rows : PAGE_FOLD_MAX_POSITIONS,
                 g_page_fold_profile);
}

static void
page_fold_host_graph_release(PageFoldHostGraphCache *cache)
{
    if (cache->graph)
    {
        free(cache->graph);
        cuvs_page_overlay_unreserve(&g_page_overlay_budget, cache->bytes);
        *cache = (PageFoldHostGraphCache) {0};
    }
}

static void
page_fold_host_graph_return(int device, PageFoldHostGraphCache *cache, uint64_t epoch)
{
    if (!cache->graph)
        return;
    pthread_mutex_lock(&g_page_fold_cache_mutex);
    if (epoch == g_page_fold_cache_epoch)
    {
        g_page_fold_idle_cache[device] = *cache;
        *cache = (PageFoldHostGraphCache) {0};
    }
    pthread_mutex_unlock(&g_page_fold_cache_mutex);
    page_fold_host_graph_release(cache);
}

static uint64_t
page_fold_host_graph_take(int device, PageFoldHostGraphCache *cache)
{
    uint64_t epoch;

    pthread_mutex_lock(&g_page_fold_cache_mutex);
    epoch = g_page_fold_cache_epoch;
    *cache = g_page_fold_idle_cache[device];
    g_page_fold_idle_cache[device] = (PageFoldHostGraphCache) {0};
    pthread_mutex_unlock(&g_page_fold_cache_mutex);
    return epoch;
}

static void
page_fold_host_graph_expire(int device, uint64_t now)
{
    pthread_mutex_lock(&g_page_fold_cache_mutex);
    if (g_page_fold_idle_cache[device].graph && now >= g_page_fold_idle_cache[device].expires_us)
        page_fold_host_graph_release(&g_page_fold_idle_cache[device]);
    pthread_mutex_unlock(&g_page_fold_cache_mutex);
}

/* Caller holds the cache mutex across reclaim and retry. Borrowed mirrors
 * stay with their producers until CUDA completes and cannot return idle
 * after any request registers pressure. */
static void
page_fold_reclaim_idle_caches_locked(void)
{
    ++g_page_fold_cache_epoch;
    for (int gpu = 0; gpu < CUVS_MAX_GPUS; ++gpu)
        page_fold_host_graph_release(&g_page_fold_idle_cache[gpu]);
}

static uint32_t
page_fold_retry_host_alloc(const CuvsPageOverlayRequest *request, size_t bytes,
                           CuvsPageOverlayChunk **result)
{
    uint32_t status;

    pthread_mutex_lock(&g_page_fold_cache_mutex);
    page_fold_reclaim_idle_caches_locked();
    status = cuvs_page_overlay_alloc(&g_page_overlay_budget, request, bytes, result);
    pthread_mutex_unlock(&g_page_fold_cache_mutex);
    return status;
}

static bool
page_fold_host_graph_grow(PageFoldHostGraphCache *cache, size_t bytes)
{
    if (bytes <= cache->bytes)
        return true;

    /* A little spare capacity lets successive folds reuse the allocation.
     * Charge both buffers while realloc can still need the old storage. */
    size_t capacity = bytes + bytes / 8;
    if (capacity < bytes || !cuvs_page_overlay_reserve(&g_page_overlay_budget, capacity))
    {
        capacity = bytes;
        if (!cuvs_page_overlay_reserve(&g_page_overlay_budget, capacity))
            return false;
    }
    uint32_t *graph = realloc(cache->graph, capacity);
    if (!graph)
    {
        cuvs_page_overlay_unreserve(&g_page_overlay_budget, capacity);
        return false;
    }
    if (cache->bytes)
        cuvs_page_overlay_unreserve(&g_page_overlay_budget, cache->bytes);
    cache->graph = graph;
    cache->bytes = capacity;
    return true;
}

/* The SDK can own the graph mirror when the retained allocation cannot fit.
 * Reserve any dataset mirror before growing the cache so that its spare
 * capacity cannot consume the active fold's dataset budget. */
static bool
page_fold_reserve_mirrors(size_t mirrors, size_t graph_bytes,
                          PageFoldHostGraphCache *cache, CuvsCagraFoldControl *control,
                          const void **result_device_graph, size_t *charge)
{
    if (control->optimized)
    {
        size_t dataset_bytes = mirrors - graph_bytes;
        const void *cached_device_graph = cache->binding.device_graph;

        /* The SDK may overwrite the host graph even on failure. */
        cache->binding = (PageFoldHostGraphBinding) {0};
        if (!dataset_bytes || cuvs_page_overlay_reserve(&g_page_overlay_budget, dataset_bytes))
        {
            if (page_fold_host_graph_grow(cache, graph_bytes))
            {
                control->host_graph = cache->graph;
                control->cached_device_graph = cached_device_graph;
                control->result_device_graph = result_device_graph;
                *charge = dataset_bytes;
                return true;
            }
            if (dataset_bytes)
                cuvs_page_overlay_unreserve(&g_page_overlay_budget, dataset_bytes);
        }
        page_fold_host_graph_release(cache);
    }

    bool reserved = cuvs_page_overlay_reserve(&g_page_overlay_budget, mirrors);
    if (!reserved && control->optimized)
    {
        pthread_mutex_lock(&g_page_fold_cache_mutex);
        page_fold_reclaim_idle_caches_locked();
        reserved = cuvs_page_overlay_reserve(&g_page_overlay_budget, mirrors);
        pthread_mutex_unlock(&g_page_fold_cache_mutex);
    }
    if (reserved)
        *charge = mirrors;
    return reserved;
}

static PageCagraGraph *
page_fold_pick_locked(int device, uint64_t now, bool ignore_retry, uint64_t registered_order)
{
    PageCagraGraph *best = NULL;
    uint64_t best_priority = 0;
    time_t recent = time(NULL) - 60;

    for (PageCagraGraph *entry = g_page_graphs; entry; entry = entry->next)
    {
        uint64_t pending, priority;

        if (registered_order && entry->registered_order != registered_order)
            continue;
        if (entry->gpu != device || !entry->handle || !entry->n_slots ||
            !entry->overlay.boot_id || entry->overlay.covered_upto <= entry->folded)
        {
            if (entry->gpu == device)
                entry->fold_pending_since = 0;
            continue;
        }
        if (!entry->fold_pending_since)
            entry->fold_pending_since = now;
        pending = entry->overlay.covered_upto - entry->folded;
        /* A manual fold lifts only the default policy's size and idle wait. */
        if (entry->fold_candidate || (!ignore_retry && entry->fold_retry_after > now) ||
            (!g_page_fold_batch_rows && pending < PAGE_FOLD_MIN_POSITIONS &&
             entry->fold_urgent_upto <= entry->folded &&
             now - entry->fold_pending_since < PAGE_FOLD_IDLE_US))
            continue;
        priority = pending * (1 + (entry->last_search >= recent ? (uint64_t) entry->hits : 0));
        if (priority > best_priority)
        {
            best = entry;
            best_priority = priority;
        }
    }
    return best;
}

#ifdef CUVS_PAGE_OVERLAY_GPU
static void
page_gpu_clear_host_hold_locked(void)
{
    g_page_gpu_host_fold_order = 0;
    __atomic_store_n(&g_page_gpu_host_fold_device, -1, __ATOMIC_RELEASE);
}

static uint32_t
page_gpu_allocated_devices_locked(bool include_pending)
{
    uint32_t mask = 0;

    for (int device = 0; device < CUVS_MAX_GPUS; ++device)
        if (g_page_gpu_live[device] || (include_pending && g_page_gpu_reserved[device]))
            mask |= UINT32_C(1) << device;
    return mask;
}
#endif

/* Copy the pinned overlay into slot order. A live row in the chunk is the
 * first choice for filling dead positions. An optimized fold without a live
 * base slot may use another supplied vector when its batch is all dead. */
static uint32_t
page_fold_copy_rows(const CuvsPageOverlayChunk *chunk, uint64_t from, uint64_t upto,
                     uint32_t dim, float *vectors, unsigned char *live, bool base_sample,
                     bool allow_overlay_sample)
{
    size_t row_bytes = (size_t) dim * sizeof(float);
    uint32_t count = (uint32_t) (upto - from);
    uint64_t cursor = chunk ? chunk->from + chunk->positions : 0;
    const float *overlay_sample = NULL;
    uint64_t sample_position = UINT64_MAX;

    while (chunk && cursor > from)
    {
        const float *packed = (const float *) (chunk->marks + chunk->positions);

        if (chunk->from + chunk->positions != cursor)
            return 0;
        for (uint32_t i = 0; i < chunk->positions; ++i)
        {
            uint64_t position = chunk->from + i;

            if (position >= upto && (!allow_overlay_sample || position >= sample_position))
                break;
            if (chunk->marks[i].state != CUVS_PAGE_POSITION_VECTOR)
                continue;
            if (position >= from)
            {
                if (allow_overlay_sample && position < sample_position)
                {
                    overlay_sample = packed;
                    sample_position = position;
                }
                if (position >= upto)
                    break;
                uint32_t slot = (uint32_t) (position - from);

                memcpy(vectors + (size_t) slot * dim, packed, row_bytes);
                live[slot] = 1;
            }
            packed += dim;
        }
        cursor = chunk->from;
        chunk = chunk->next;
    }
    if (cursor > from)
        return 0;

    for (uint32_t first = 0; first < count; first += CUVS_CAGRA_FOLD_BATCH_ROWS)
    {
        uint32_t end = count - first < CUVS_CAGRA_FOLD_BATCH_ROWS ? count : first + CUVS_CAGRA_FOLD_BATCH_ROWS;
        uint32_t sample = first;

        while (sample < end && !live[sample])
            ++sample;
        if (sample == end)
        {
            if (!base_sample)
            {
                if (!overlay_sample)
                    return first;
                for (uint32_t row = first; row < end; ++row)
                    memcpy(vectors + (size_t) row * dim, overlay_sample, row_bytes);
                memset(live + first, 1, end - first);
            }
            else
                memset(vectors + (size_t) first * dim, 0, (end - first) * row_bytes);
            continue;
        }
        for (uint32_t i = first; i < end; ++i)
            if (!live[i])
            {
                memcpy(vectors + (size_t) i * dim, vectors + (size_t) sample * dim, row_bytes);
                live[i] = 1;
            }
    }
    return count;
}

static void
page_fold_run(int device)
{
    PageGraphFoldRef source = {0};
    PageCagraGraph *parent;
    CuvsPageOverlayChunk *snapshot, *staging = NULL;
    CuvsPageFoldEvent event;
    CuvsCagraIndex old_handle, new_handle = NULL;
    CuvsCagraFoldShape shape;
    CuvsCagraFoldPhases phases;
    CuvsCagraFoldControl control = {
        .should_yield = page_fold_should_yield, .context = &device,
        .optimized = g_page_fold_batch_rows != 0,
    };
    CuvsCagraFoldStatus status = CUVS_CAGRA_FOLD_INVALID;
    uint64_t now = admission_mono_us();
    uint64_t staging_us = 0;
    PageFoldHostGraphCache cache = {0};
    uint64_t cache_epoch = 0;
    const void *result_device_graph = NULL;
    float *rows = NULL;
    size_t peak, limit, used, host_bytes, host_mirror_charge = 0;
    uint64_t pending, retained, claim;
    uint32_t max_positions = control.optimized ? g_page_fold_batch_rows : PAGE_FOLD_MAX_POSITIONS;
    uint32_t wanted, dim, base_sample, proxy_count;
    uint32_t staging_status;
    bool offered = false, mirrors_reserved = false;
#ifdef CUVS_PAGE_OVERLAY_GPU
    bool retried_after_reclaim = false;
    uint64_t selected_order = 0;
    bool host_fold_can_fit;
    uint64_t fold_retry_after;
    uint32_t reclaim_devices = 0;
#endif

    (void) pthread_once(&g_page_daemon_once, initialize_page_daemon_id);
    if (!g_page_daemon_id)
        return;

#ifdef CUVS_PAGE_OVERLAY_GPU
retry_admission:
#endif
    pthread_mutex_lock(&g_index_mutex);
    if (g_pending_build_vram[device] || g_unlocked_gpu_jobs || page_fold_should_yield(&device))
        goto defer;
#ifdef CUVS_PAGE_OVERLAY_GPU
    if (g_page_gpu_fold_waiting[device] &&
        !page_fold_pick_locked(device, now, true, g_page_gpu_fold_waiting[device]))
        __atomic_store_n(&g_page_gpu_fold_waiting[device], 0, __ATOMIC_RELEASE);
    if (g_page_gpu_host_fold_device == device &&
        !page_fold_pick_locked(device, now, true, g_page_gpu_host_fold_order))
        page_gpu_clear_host_hold_locked();
    if (!retried_after_reclaim)
    {
        /* Host staging shares its budget across devices. Give its blocked
         * fold the pinned workspaces from all devices before the retry. */
        if (g_page_gpu_host_fold_device == device)
            reclaim_devices = page_gpu_allocated_devices_locked(false);
        if (g_page_gpu_fold_waiting[device] && g_page_gpu_live[device])
            reclaim_devices |= UINT32_C(1) << device;
        if (reclaim_devices)
            goto reclaim_cache;
    }
#endif
    parent = NULL;
#ifdef CUVS_PAGE_OVERLAY_GPU
    /* Give a ready hold owner the reclaimed capacity before ordinary
     * priority can pick another graph. Backoff still applies. */
    if (g_page_gpu_host_fold_device == device)
        parent = page_fold_pick_locked(device, now, false, g_page_gpu_host_fold_order);
    if (!parent && g_page_gpu_fold_waiting[device])
        parent = page_fold_pick_locked(device, now, false, g_page_gpu_fold_waiting[device]);
#endif
    if (!parent)
        parent = page_fold_pick_locked(device, now, false, 0);
    if (!parent)
        goto defer;
#ifdef CUVS_PAGE_OVERLAY_GPU
    selected_order = parent->registered_order;
    fold_retry_after = parent->fold_retry_after;
#endif
    parent->fold_retry_after = now + UINT64_C(1000000);
    pending = parent->overlay.covered_upto - parent->folded;
    wanted = pending < max_positions ? (uint32_t) pending : max_positions;
    dim = parent->dim;
    base_sample = parent->fold_live_base_slot;
    proxy_count = (uint32_t) (parent->n_slots - parent->boundary.graph_rows);
    if (!dim || wanted + proxy_count > (SIZE_MAX - wanted - proxy_count) / sizeof(float) / dim ||
        cuvs_cagra_fold_shape(parent->handle, &shape) != 0 ||
        shape.rows != parent->boundary.graph_rows || shape.dim != dim ||
        (proxy_count && !parent->proxy_rows))
        goto defer;
    claim = cuvs_cagra_fold_peak_bytes(shape.rows, wanted + proxy_count, dim, shape.stride,
                                       shape.degree, &retained);
    if (claim >= CUVS_ADMISSION_BYTES_SATURATED || claim > SIZE_MAX)
        goto defer;
    peak = (size_t) claim;
    limit = budget_eff_bytes(device);
    used = total_vram_used(device);
    if ((limit && (used >= limit || peak > limit - used)) || peak > gpu_free_vram_bytes(device))
    {
#ifdef CUVS_PAGE_OVERLAY_GPU
        if (!retried_after_reclaim && g_page_gpu_live[device])
        {
            /* Stop new scoring and allocations before trying to surrender
             * optional backing. The active search owns the workspace until
             * its result has been assembled. Retry without a stale graph pin. */
            if (!g_page_gpu_fold_waiting[device])
                __atomic_store_n(&g_page_gpu_fold_waiting[device], selected_order, __ATOMIC_RELEASE);
            parent->fold_retry_after = fold_retry_after;
            reclaim_devices = UINT32_C(1) << device;
            goto reclaim_cache;
        }
#endif
        goto defer;
    }

    event = (CuvsPageFoldEvent) {
        .length = sizeof(event), .db_oid = parent->db_oid, .index_oid = parent->index_oid,
        .system_identifier = parent->system_identifier, .boot_id = parent->overlay.boot_id,
        .daemon_id = g_page_daemon_id, .index_nonce = parent->index_nonce, .base_nonce = parent->base_nonce,
        .parent_graph_nonce = parent->graph_nonce, .parent_n_slots = parent->n_slots,
        .parent_folded = parent->folded,
    };
    if (page_fold_should_yield(&device))
        goto defer;
    old_handle = page_graph_fold_pin_locked(parent, &source);
    if (!old_handle)
        goto defer;
    snapshot = parent->overlay.head;
    cuvs_page_overlay_retain(snapshot);
    reserve_build_vram(peak, device);
    g_fold_claim[device] = peak;
    __atomic_store_n(&g_fold_active[device], true, __ATOMIC_SEQ_CST);
#ifdef CUVS_PAGE_OVERLAY_GPU
    if (g_page_gpu_fold_waiting[device] == selected_order)
        __atomic_store_n(&g_page_gpu_fold_waiting[device], 0, __ATOMIC_RELEASE);
#endif
    uint64_t started = admission_mono_us();
    pthread_mutex_unlock(&g_index_mutex);
    LOG_INFO("[page_fold_begin] gpu=%d db=%u index=%u positions=%u reserve=%zu mono_us=%llu daemon_id=%llu\n",
             device, event.db_oid, event.index_oid, wanted, peak,
             (unsigned long long) started, (unsigned long long) event.daemon_id);

    uint64_t staging_started = 0;
    if (g_page_fold_profile)
    {
        phases = (CuvsCagraFoldPhases) {0};
        control.phases = &phases;
        staging_started = admission_mono_us();
    }
    if (control.optimized)
    {
        /* Select and pin the source before borrowing its cache so no-work
         * polls leave the cache available to concurrent supply. */
        cache_epoch = page_fold_host_graph_take(device, &cache);
        const PageFoldHostGraphBinding *binding = &cache.binding;
        if (cache.graph &&
            (started >= cache.expires_us ||
             binding->daemon_id != event.daemon_id || binding->boot_id != event.boot_id ||
             binding->graph_nonce != event.parent_graph_nonce || binding->registered_order != parent->registered_order ||
             binding->rows != shape.rows || binding->degree != shape.degree))
            page_fold_host_graph_release(&cache);
    }

    host_bytes = (size_t) (wanted + proxy_count) * dim * sizeof(float);
    size_t staging_bytes = host_bytes + wanted + proxy_count;
    const CuvsPageOverlayRequest staging_request = {0};
#ifdef CUVS_PAGE_OVERLAY_GPU
    size_t staging_charge;
    uint64_t minimum_mirror = (retained / (shape.rows + proxy_count + wanted)) *
        (shape.rows + proxy_count + 1);

    host_fold_can_fit = cuvs_page_overlay_allocation_bytes(staging_bytes, &staging_charge) &&
        staging_charge <= g_page_overlay_budget.limit &&
        minimum_mirror <= g_page_overlay_budget.limit - staging_charge;
#endif
    staging_status = cuvs_page_overlay_alloc(&g_page_overlay_budget, &staging_request,
                                             staging_bytes, &staging);
    if (staging_status == CUVS_STATUS_PAGE_OVERLAY_HOST_FULL && cache.graph)
    {
        page_fold_host_graph_release(&cache);
        staging_status = cuvs_page_overlay_alloc(&g_page_overlay_budget, &staging_request,
                                                 staging_bytes, &staging);
    }
    if (staging_status == CUVS_STATUS_PAGE_OVERLAY_HOST_FULL && control.optimized)
        staging_status = page_fold_retry_host_alloc(&staging_request, staging_bytes, &staging);
    if (staging_status == CUVS_STATUS_OK)
    {
        rows = (float *) staging->marks;
        unsigned char *live = (unsigned char *) rows + host_bytes;
        size_t proxy_bytes = (size_t) proxy_count * dim * sizeof(float);
        bool base_placeholder = base_sample && base_sample <= shape.rows;

        if (proxy_count)
            memcpy(rows, parent->proxy_rows->marks, proxy_bytes);
        memset(live, 1, proxy_count);
        memset(live + proxy_count, 0, wanted);
        event.positions = page_fold_copy_rows(snapshot, event.parent_folded,
                                             event.parent_folded + wanted, dim,
                                             rows + (size_t) proxy_count * dim,
                                             live + proxy_count, base_sample != 0,
                                             control.optimized && !base_sample);
        if (memchr(live + proxy_count, 0, event.positions))
        {
            if (base_placeholder)
            {
                control.filled_rows = live;
                control.placeholder_slot = base_sample - 1;
            }
            else if (base_sample)
            {
                const float *sample = rows + (size_t) (base_sample - 1 - shape.rows) * dim;

                for (uint32_t i = proxy_count; i < proxy_count + event.positions; ++i)
                    if (!live[i])
                        memcpy(rows + (size_t) i * dim, sample, (size_t) dim * sizeof(float));
            }
        }
        if (event.positions && shm_key_random((unsigned char *) &event.graph_nonce, sizeof(event.graph_nonce)) == 0 &&
            event.graph_nonce && event.graph_nonce != event.parent_graph_nonce && event.graph_nonce != event.base_nonce)
        {
            uint64_t output_rows = shape.rows + proxy_count + event.positions;
            /* The peak check bounded the graph, proxy rows and pending batch. */
            retained = retained / (shape.rows + proxy_count + wanted) * output_rows;
            size_t graph_bytes = control.optimized ? (size_t) (output_rows * shape.degree * sizeof(uint32_t)) : 0;
            size_t mirrors = control.optimized && shape.stride == dim ? graph_bytes : (size_t) retained;

#ifdef CUVS_PAGE_OVERLAY_GPU
            host_fold_can_fit = staging->charged_bytes <= g_page_overlay_budget.limit &&
                mirrors <= g_page_overlay_budget.limit - staging->charged_bytes;
#endif
            mirrors_reserved = page_fold_reserve_mirrors(mirrors, graph_bytes, &cache, &control,
                                                         &result_device_graph, &host_mirror_charge);
            if (!mirrors_reserved)
                staging_status = CUVS_STATUS_PAGE_OVERLAY_HOST_FULL;
        }
    }
    if (control.phases)
        staging_us = admission_mono_us() - staging_started;
    if (mirrors_reserved)
        status = cuvs_cagra_fold_reuse_with_yield(old_handle, rows, proxy_count + event.positions,
                                                 (int) dim, device, &new_handle, &control);

    if (status == CUVS_CAGRA_FOLD_CUDA_UNCONFIRMED)
    {
        /* Completion of accesses to the borrowed graph and host vectors is
         * unknown. Preserve their lifetime until the CUDA context exits. */
        LOG_ERROR("[page_fold] CUDA completion unconfirmed gpu=%d db=%u index=%u\n",
                  device, event.db_oid, event.index_oid);
        _Exit(EXIT_FAILURE);
    }
    if (host_mirror_charge)
        cuvs_page_overlay_unreserve(&g_page_overlay_budget, host_mirror_charge);
    if (status == CUVS_CAGRA_FOLD_OK)
    {
        pthread_mutex_lock(&g_index_mutex);
        if (!page_fold_should_yield(&device))
            offered = page_graph_register_fold_locked(&source, &event, new_handle, (size_t) retained);
        if (offered)
        {
            if (control.host_graph && result_device_graph)
            {
                const PageCagraGraph *candidate = parent->fold_candidate;

                /* ACK installs this same candidate object as the next source. */
                cache.binding = (PageFoldHostGraphBinding) {
                    .device_graph = result_device_graph, .daemon_id = event.daemon_id,
                    .boot_id = event.boot_id, .graph_nonce = candidate->graph_nonce,
                    .registered_order = candidate->registered_order,
                    .rows = candidate->n_slots, .degree = shape.degree,
                };
            }
            release_build_vram(peak, device);
            g_fold_claim[device] = 0;
        }
        pthread_mutex_unlock(&g_index_mutex);
    }
    if (control.host_graph && !cache.binding.device_graph)
        page_fold_host_graph_release(&cache);
    if (new_handle && !offered)
        cuvs_cagra_free(new_handle, device);
    cuvs_page_overlay_release(staging);
    cuvs_page_overlay_release(snapshot);
    page_graph_fold_unpin(&source);

    pthread_mutex_lock(&g_index_mutex);
    if (!offered)
    {
        release_build_vram(peak, device);
        g_fold_claim[device] = 0;
    }
#ifdef CUVS_PAGE_OVERLAY_GPU
    /* The pool may have enough aggregate bytes and still refuse a backing
     * allocation. Let the next fold attempt reclaim before it tries again. */
    if (g_page_gpu_live[device] && status == CUVS_CAGRA_FOLD_OOM && !g_page_gpu_fold_waiting[device])
        __atomic_store_n(&g_page_gpu_fold_waiting[device], selected_order, __ATOMIC_RELEASE);
    if (g_page_gpu_min_rows && staging_status == CUVS_STATUS_PAGE_OVERLAY_HOST_FULL && host_fold_can_fit &&
        page_gpu_allocated_devices_locked(true))
    {
        if (g_page_gpu_host_fold_device < 0)
        {
            g_page_gpu_host_fold_order = selected_order;
            __atomic_store_n(&g_page_gpu_host_fold_device, device, __ATOMIC_RELEASE);
        }
    }
    else if (g_page_gpu_host_fold_device == device && g_page_gpu_host_fold_order == selected_order)
        /* This fold reached an actual retry. With no optional claims left,
         * further suspension would not make its host budget larger. */
        page_gpu_clear_host_hold_locked();
#endif
    __atomic_store_n(&g_fold_active[device], false, __ATOMIC_SEQ_CST);
    uint64_t finished = admission_mono_us();
    pthread_cond_broadcast(&g_fold_finished);
    pthread_mutex_unlock(&g_index_mutex);
    if (offered && cache.binding.device_graph)
        cache.expires_us = finished + PAGE_FOLD_CACHE_IDLE_US;
    page_fold_host_graph_return(device, &cache, cache_epoch);
    LOG_INFO("[page_fold] gpu=%d db=%u index=%u positions=%u status=%d offered=%d elapsed_us=%llu staging_status=%u"
             " daemon_id=%llu started_us=%llu mono_us=%llu\n",
             device, event.db_oid, event.index_oid, event.positions, status, offered,
             (unsigned long long) (finished - now), staging_status, (unsigned long long) event.daemon_id,
             (unsigned long long) started, (unsigned long long) finished);
    if (control.phases)
        LOG_INFO("[page_fold_phases] gpu=%d db=%u index=%u positions=%u status=%d offered=%d"
                 " daemon_id=%llu started_us=%llu staging_us=%llu input_us=%llu dataset_us=%llu"
                 " graph_setup_us=%llu incoming_us=%llu search_us=%llu rank_us=%llu reverse_us=%llu"
                 " scatter_us=%llu final_graph_us=%llu host_graph_cache_hit=%d\n",
                 device, event.db_oid, event.index_oid, event.positions, status, offered,
                 (unsigned long long) event.daemon_id, (unsigned long long) started, (unsigned long long) staging_us,
                 (unsigned long long) phases.input_us, (unsigned long long) phases.dataset_us,
                 (unsigned long long) phases.graph_setup_us, (unsigned long long) phases.incoming_us,
                 (unsigned long long) phases.search_us, (unsigned long long) phases.rank_us,
                 (unsigned long long) phases.reverse_us, (unsigned long long) phases.scatter_us,
                 (unsigned long long) phases.final_graph_us, phases.host_graph_cache_hit);
    return;

defer:
#ifdef CUVS_PAGE_OVERLAY_GPU
    if (selected_order)
    {
        /* A retry reached selection and failed before staging. Keep a hold
         * only while there are still optional allocations to surrender. */
        if (g_page_gpu_host_fold_device == device && g_page_gpu_host_fold_order == selected_order &&
            !page_gpu_allocated_devices_locked(true))
            page_gpu_clear_host_hold_locked();
        if (g_page_gpu_fold_waiting[device] == selected_order &&
            !g_page_gpu_live[device] && !g_page_gpu_reserved[device])
            __atomic_store_n(&g_page_gpu_fold_waiting[device], 0, __ATOMIC_RELEASE);
    }
#endif
    pthread_mutex_unlock(&g_index_mutex);
    return;
#ifdef CUVS_PAGE_OVERLAY_GPU
reclaim_cache:
    pthread_mutex_unlock(&g_index_mutex);
    bool reclaimed = true;

    for (int cached = 0; cached < CUVS_MAX_GPUS; ++cached)
    {
        if (!(reclaim_devices & (UINT32_C(1) << cached)))
            continue;
        if (!cuvs_page_overlay_gpu_reclaim(cached))
            reclaimed = false;
        else
            LOG_INFO("[page_overlay_gpu_reclaim] gpu=%d fold_gpu=%d released cache\n", cached, device);
    }
    if (!reclaimed)
        return;
    retried_after_reclaim = true;
    selected_order = 0;
    goto retry_admission;
#endif
}

#define PAGE_CHECKPOINT_INTERVAL_US (UINT64_C(60) * 1000000)
#define PAGE_CHECKPOINT_ROWS UINT64_C(100000)

static void
page_checkpoint_run(int device)
{
    PageGraphFoldRef ref = {0};
    CuvsPageManifest manifest;
    CuvsPageRecoveryHead previous;
    uint64_t now = admission_mono_us();
    int saved = -1;
    char requested[CUVS_PAGE_INDEX_DIR_SIZE], root[CUVS_PAGE_INDEX_DIR_SIZE];

    pthread_mutex_lock(&g_index_mutex);
    for (PageCagraGraph *entry = g_page_graphs; entry; entry = entry->next)
    {
        if (entry->gpu != device || !entry->storage_root[0] || entry->proxy_rows ||
            entry->graph_nonce == entry->saved_head.graph_nonce ||
            now < entry->save_retry_us ||
            (entry->saved_head.graph_nonce && now - entry->saved_at_us < PAGE_CHECKPOINT_INTERVAL_US &&
             entry->n_slots - entry->saved_head.n_slots < PAGE_CHECKPOINT_ROWS))
            continue;
        if (!page_graph_fold_pin_locked(entry, &ref))
            continue;
        entry->save_retry_us = now + UINT64_C(5000000);
        previous = entry->saved_head;
        memcpy(requested, entry->storage_root, sizeof(requested));
        manifest = (CuvsPageManifest) {
            .system_identifier = entry->system_identifier, .index_nonce = entry->index_nonce,
            .base_nonce = entry->base_nonce, .build_xid = entry->build_xid,
            .head = {.graph_nonce = entry->graph_nonce, .n_slots = entry->n_slots,
                     .folded = entry->folded},
            .db_oid = entry->db_oid, .index_oid = entry->index_oid,
            .dim = entry->dim, .metric = entry->metric,
            .flags = entry->recovery_placeholders ? CUVS_PAGE_MANIFEST_RECOVERY_PLACEHOLDERS : 0,
            .placeholder_boot = entry->placeholder_boot, .physical_dead_slots = entry->recovery_physical_dead,
        };
        break;
    }
    pthread_mutex_unlock(&g_index_mutex);
    if (!ref.entry)
        return;

    PageCagraGraph *source = ref.entry;
    CuvsCmdFrame cmd = {.db_oid = manifest.db_oid, .index_oid = manifest.index_oid};

#ifdef CUVS_TEST_HOOKS
    page_overlay_test_gate("CUVS_TEST_PAGE_CHECKPOINT_PIN_FIFO");
#endif
    PageStorageScope *scope = page_storage_get(cmd.db_oid, cmd.index_oid);

    if (!scope)
    {
        page_graph_fold_unpin(&ref);
        return;
    }
    pthread_mutex_lock(&scope->gate);
    pthread_mutex_lock(&g_index_mutex);
    bool retired = source->fold_retired;
    pthread_mutex_unlock(&g_index_mutex);
    if (!retired && resolve_page_root(requested, root))
        saved = persist_page_checkpoint(&cmd, root, source->handle, device, &manifest, true);
    if (saved == 0)
    {
        pthread_mutex_lock(&g_index_mutex);
        /* ACK may have advanced the same lineage during the save. */
        for (PageCagraGraph *entry = g_page_graphs; entry; entry = entry->next)
            if (entry->db_oid == manifest.db_oid && entry->index_oid == manifest.index_oid &&
                entry->system_identifier == manifest.system_identifier &&
                entry->index_nonce == manifest.index_nonce && entry->base_nonce == manifest.base_nonce &&
                entry->n_slots >= manifest.head.n_slots &&
                entry->saved_head.graph_nonce == previous.graph_nonce)
            {
                entry->saved_head = manifest.head;
                strcpy(entry->storage_root, root);
                entry->saved_at_us = now;
                entry->reconcile_after_us = 0;
            }
        pthread_mutex_unlock(&g_index_mutex);
        LOG_INFO("[page_checkpoint] db=%u index=%u nonce=%016llx slots=%llu\n",
                 manifest.db_oid, manifest.index_oid, (unsigned long long) manifest.head.graph_nonce,
                 (unsigned long long) manifest.head.n_slots);
    }
    page_graph_fold_unpin(&ref);
    pthread_mutex_unlock(&scope->gate);
    page_storage_put(scope);
}

static void *
page_fold_thread(void *arg)
{
    int device = (int) (intptr_t) arg;

    while (!g_shutdown)
    {
        const struct timespec delay = {.tv_nsec = 100000000};
        page_checkpoint_run(device);

        page_fold_run(device);
        if (g_page_fold_batch_rows)
            page_fold_host_graph_expire(device, admission_mono_us());
        nanosleep(&delay, NULL);
    }
    pthread_mutex_lock(&g_page_fold_cache_mutex);
    page_fold_host_graph_release(&g_page_fold_idle_cache[device]);
    pthread_mutex_unlock(&g_page_fold_cache_mutex);
    return NULL;
}
#endif

static bool
page_fold_ready_for_boot_locked(uint32_t db_oid, uint32_t index_oid, uint64_t index_nonce,
                        const CuvsPageFoldQuery *query, uint64_t boot_started_us,
                        CuvsPageFoldEvent *event, int *device, uint64_t *protected_us)
{
    PageCagraGraph *selected = NULL;
    PageCagraGraph *selected_parent = NULL;

    for (PageCagraGraph *parent = g_page_graphs; parent; parent = parent->next)
    {
        PageCagraGraph *candidate = parent->fold_candidate;

#ifdef CUVS_CAGRA_FOLD_ENABLED
        /* A new handoff may not turn a reclaimable candidate into a protected
         * one while an active fold's foreground waiters are resuming. A
         * waiter keeps its claim until it reacquires this same mutex. */
        if (candidate && !candidate->fold_protected_us &&
            (g_fold_active[parent->gpu] || __atomic_load_n(&g_fold_waiters[parent->gpu], __ATOMIC_SEQ_CST)))
            continue;
#endif
        if (candidate && parent->db_oid == db_oid &&
            (!index_oid || (parent->index_oid == index_oid && parent->index_nonce == index_nonce)) &&
            parent->system_identifier == query->system_identifier &&
            parent->overlay.boot_id == query->boot_id &&
            (!boot_started_us || !parent->pg_boot_started_us ||
             parent->pg_boot_started_us == boot_started_us) &&
            candidate->fold_event.boot_id == query->boot_id &&
            (!selected || candidate->fold_offer_order < selected->fold_offer_order))
        {
            selected = candidate;
            selected_parent = parent;
        }
    }
    if (!selected)
        return false;
    if (boot_started_us)
        selected_parent->pg_boot_started_us = boot_started_us;

    /* Leave the event outstanding while allowing another index to be
     * offered if this one is waiting on DDL or VACUUM. */
#ifdef CUVS_CAGRA_FOLD_ENABLED
    /* Once the handler can send any READY bytes, delivery is uncertain.
     * Keep the event and graph until the existing PG lifetime resolves it. */
    if (!selected->fold_protected_us)
    {
        selected->fold_protected_us = admission_mono_us();
        LOG_INFO("[page_fold_protected] db=%u index=%u gpu=%d mono_us=%llu" FOLD_EVENT_LOG "\n",
                 selected->db_oid, selected->index_oid, selected->gpu,
                 (unsigned long long) selected->fold_protected_us, FOLD_EVENT_FIELDS(selected->fold_event));
    }
    if (protected_us)
        *protected_us = selected->fold_protected_us;
#else
    (void) protected_us;
#endif
    selected->fold_offer_order = ++g_page_fold_offer_order;
    *event = selected->fold_event;
    if (device)
        *device = selected->gpu;
    return true;
}

static bool
page_fold_ready_locked(uint32_t db_oid, uint32_t index_oid, uint64_t index_nonce,
                       const CuvsPageFoldQuery *query, CuvsPageFoldEvent *event,
                       int *device, uint64_t *protected_us)
{
    return page_fold_ready_for_boot_locked(db_oid, index_oid, index_nonce, query, 0,
                                           event, device, protected_us);
}

/* The wire event is a fixed, padding-free sequence of integer fields. */
static uint32_t
page_fold_result_with_history_locked(const CuvsPageFoldResult *result, uint64_t received_us,
                                     uint32_t transition_xid)
{
#ifndef CUVS_CAGRA_FOLD_ENABLED
    (void) received_us;
#endif
    for (PageCagraGraph **link = &g_page_graphs; *link; link = &(*link)->next)
    {
        PageCagraGraph *parent = *link;
        PageCagraGraph *candidate = parent->fold_candidate;
        bool keep_history = transition_xid && parent->pg_boot_started_us;

        if (parent->overlay.boot_id != result->event.boot_id)
            continue;
        if (parent->fold_lsn && parent->fold_lsn == result->transition_lsn &&
            memcmp(&parent->fold_event, &result->event, sizeof(result->event)) == 0)
            return CUVS_STATUS_OK;
        if (!candidate ||
            memcmp(&candidate->fold_event, &result->event, sizeof(result->event)) != 0)
            continue;
        if (!result->transition_lsn)
        {
            if (candidate->fold_seen_by_pg)
                return CUVS_STATUS_NOT_FOUND;
            discard_page_fold_locked(parent, "discard");
            return CUVS_STATUS_OK;
        }

        /* Move the unpublished suffix, including supply since READY. */
        parent->fold_candidate = NULL;
        candidate->overlay = parent->overlay;
        candidate->pg_boot_started_us = parent->pg_boot_started_us;
        if (keep_history)
        {
            cuvs_page_overlay_retain(candidate->overlay.head);
            defer_page_overlay_release(
                cuvs_page_overlay_prune_folded(&candidate->overlay, candidate->folded));
        }
        else
        {
            parent->overlay = (CuvsPageOverlay) {0};
            defer_page_overlay_release(
                cuvs_page_overlay_advance_fold(&candidate->overlay, candidate->folded));
        }
        candidate->retired_boots = parent->retired_boots;
        parent->retired_boots = NULL;
        candidate->fold_lsn = result->transition_lsn;
        candidate->loaded_at = time(NULL);
        /* Search stats belong to the logical index. Searches the candidate
         * served before this ACK were already counted on the parent. */
        candidate->stats = parent->stats;
        candidate->last_search_at = parent->last_search_at;
        candidate->last_requested_k = parent->last_requested_k;
        candidate->last_returned_k = parent->last_returned_k;
        candidate->last_search_mode = parent->last_search_mode;
#ifdef CUVS_CAGRA_FOLD_ENABLED
        candidate->fold_pending_since = parent->fold_pending_since;
        candidate->fold_urgent_upto = parent->fold_urgent_upto;
        candidate->saved_head = parent->saved_head;
        candidate->saved_at_us = parent->saved_at_us;
        candidate->reconcile_after_us = parent->reconcile_after_us;
#endif
        candidate->next = parent->next;
        *link = candidate;
        if (keep_history)
        {
            parent->ancestor_until_xid = transition_xid;
            parent->next = g_page_ancestors;
            g_page_ancestors = parent;
        }
        else
            retire_page_graph_locked(parent, true);
#ifdef CUVS_CAGRA_FOLD_ENABLED
        LOG_INFO("[page_fold_commit] db=%u index=%u positions=%u folded=%llu lsn=%llX mono_us=%llu gpu=%d accepted_us=%llu"
                 FOLD_EVENT_LOG "\n",
                 candidate->db_oid, candidate->index_oid, candidate->fold_event.positions,
                 (unsigned long long) candidate->folded, (unsigned long long) candidate->fold_lsn,
                 (unsigned long long) received_us, candidate->gpu,
                 (unsigned long long) admission_mono_us(), FOLD_EVENT_FIELDS(candidate->fold_event));
#endif
        return CUVS_STATUS_OK;
    }
    return CUVS_STATUS_NOT_FOUND;
}

static uint32_t
page_fold_result_locked(const CuvsPageFoldResult *result, uint64_t received_us)
{
    return page_fold_result_with_history_locked(result, received_us, 0);
}

static void
handle_page_fold_ready(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageFoldQuery query;
    CuvsPageFoldEvent event;
    CuvsReplyHeader reply = {.status = CUVS_STATUS_ERROR};
    uint64_t index_nonce = 0;
    uint64_t boot_started_us = 0;
    uint64_t protected_us = 0;
    int device = -1;

    if (recv_all(client_fd, &query, sizeof(query)) == 0 &&
        cmd->db_oid && !query.reserved && query.system_identifier && query.boot_id &&
        (cmd->op == CUVS_OP_FOLD_RESIDENT_READY ?
         (query.length == sizeof(CuvsPageResidentFoldQuery) &&
          recv_all(client_fd, &index_nonce, sizeof(index_nonce)) == 0 &&
          recv_all(client_fd, &boot_started_us, sizeof(boot_started_us)) == 0 &&
          (!!cmd->index_oid == !!index_nonce) && boot_started_us) :
         ((!cmd->index_oid && query.length == sizeof(query)) ||
          (cmd->index_oid && query.length == sizeof(query) + sizeof(index_nonce) &&
           recv_all(client_fd, &index_nonce, sizeof(index_nonce)) == 0 && index_nonce))))
    {
        pthread_mutex_lock(&g_index_mutex);
        bool ready = boot_started_us ?
            page_fold_ready_for_boot_locked(cmd->db_oid, cmd->index_oid, index_nonce, &query,
                                             boot_started_us, &event, &device, &protected_us) :
            page_fold_ready_locked(cmd->db_oid, cmd->index_oid, index_nonce, &query,
                                    &event, &device, &protected_us);
        reply.status = ready ? CUVS_STATUS_OK : CUVS_STATUS_NOT_FOUND;
        pthread_mutex_unlock(&g_index_mutex);
    }
    if (reply.status == CUVS_STATUS_OK)
    {
#ifdef CUVS_CAGRA_FOLD_ENABLED
        uint64_t start = admission_mono_us();
#endif
        bool sent = send_all(client_fd, &reply, sizeof(reply)) == 0 &&
            send_all(client_fd, &event, sizeof(event)) == 0;
#ifdef CUVS_CAGRA_FOLD_ENABLED
        LOG_INFO("[page_fold_ready] db=%u index=%u gpu=%d protected_us=%llu send_started_us=%llu mono_us=%llu sent=%d"
                 FOLD_EVENT_LOG "\n", event.db_oid, event.index_oid, device,
                 (unsigned long long) protected_us, (unsigned long long) start,
                 (unsigned long long) admission_mono_us(), sent,
                 FOLD_EVENT_FIELDS(event));
#else
        (void) sent;
#endif
    }
    else
        (void) send_all(client_fd, &reply, sizeof(reply));
}

static void
handle_page_fold_result(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageFoldResult result;
    uint32_t history[2] = {0};
    CuvsReplyHeader reply = {.status = CUVS_STATUS_ERROR};
    bool resident = cmd->op == CUVS_OP_FOLD_RESIDENT_COMMITTED;
    bool committed = resident || cmd->op == CUVS_OP_FOLD_COMMITTED;

    if (recv_all(client_fd, &result, sizeof(result)) == 0 &&
        (!resident || (recv_all(client_fd, history, sizeof(history)) == 0 &&
                       history[0] >= 3 && !history[1])) &&
        cuvs_page_fold_event_valid(&result.event) &&
        cmd->db_oid == result.event.db_oid && cmd->index_oid == result.event.index_oid &&
        committed == (result.transition_lsn != 0))
    {
#ifdef CUVS_CAGRA_FOLD_ENABLED
        uint64_t received_us = admission_mono_us();
#else
        uint64_t received_us = 0;
#endif
        (void) pthread_once(&g_page_daemon_once, initialize_page_daemon_id);
#if defined(CUVS_TEST_HOOKS) && defined(CUVS_CAGRA_FOLD_ENABLED)
        static bool lost_ack;

        if (result.transition_lsn && result.event.daemon_id == g_page_daemon_id &&
            cuvs_fault("CUVS_FAULT_PAGE_FOLD_ACK_ONCE") &&
            !__atomic_exchange_n(&lost_ack, true, __ATOMIC_RELAXED))
        {
            LOG_INFO("[page_fold_ack_drop] db=%u index=%u lsn=%llX mono_us=%llu" FOLD_EVENT_LOG "\n",
                     result.event.db_oid, result.event.index_oid,
                     (unsigned long long) result.transition_lsn, (unsigned long long) received_us,
                     FOLD_EVENT_FIELDS(result.event));
            return;
        }
#endif
        pthread_mutex_lock(&g_index_mutex);
        if (result.event.daemon_id == g_page_daemon_id)
            reply.status = resident ?
                page_fold_result_with_history_locked(&result, received_us, history[0]) :
                page_fold_result_locked(&result, received_us);
        else
            reply.status = CUVS_STATUS_NOT_FOUND;
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (result.transition_lsn && reply.status != CUVS_STATUS_OK)
            page_sweep_lost_locked(result.event.system_identifier, result.event.db_oid,
                                   result.event.index_oid, result.event.index_nonce);
#endif
        pthread_mutex_unlock(&g_index_mutex);
    }
    (void) send_all(client_fd, &reply, sizeof(reply));
}

static uint32_t
receive_page_overlay(int client_fd, const CuvsCmdFrame *cmd, CuvsPageOverlayRequest *request)
{
    if (recv_all(client_fd, &request->base.length, sizeof(request->base.length)) < 0 ||
        request->base.length != sizeof(*request) ||
        recv_all(client_fd, (char *) request + sizeof(request->base.length),
                 sizeof(*request) - sizeof(request->base.length)) < 0)
        return CUVS_STATUS_ERROR;
    if (cmd->dim == 0 || cmd->dim > 65535 || cmd->n_filter_tids ||
        request->base.resume_count || request->base.resume_distance ||
        (cmd->op == CUVS_OP_SEARCH_PAGE_RESIDENT && request->base.reserved > 0 &&
         request->base.reserved < 3) ||
#ifdef CUVS_CAGRA_FOLD_ENABLED
        (request->base.reserved &&
         cmd->op != CUVS_OP_SEARCH_PAGE_RESIDENT &&
         (cmd->op != CUVS_OP_SUPPLY_PAGES || request->base.reserved > request->base.n_slots)) ||
#else
        (request->base.reserved && cmd->op != CUVS_OP_SEARCH_PAGE_RESIDENT) ||
#endif
        !request->boot_id || request->from < request->base.folded ||
        request->from > request->base.tail ||
        request->base.tail - request->from != request->positions ||
        request->positions > CUVS_PAGE_BATCH_MAX || request->vector_rows > request->positions)
        return CUVS_STATUS_ERROR;
    (void) pthread_once(&g_page_daemon_once, initialize_page_daemon_id);
    return g_page_daemon_id ? CUVS_STATUS_OK : CUVS_STATUS_ERROR;
}

static PageCagraGraph *
find_page_overlay_graph(const CuvsCmdFrame *cmd, const CuvsPageOverlayRequest *request,
                        PageCagraGraph **overlay_owner, bool observe)
{
    PageCagraGraph *graph = find_page_graph(cmd, &request->base);

    if (graph)
    {
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (graph->placeholder_boot && graph->placeholder_boot != request->boot_id)
            return NULL;
#endif
        *overlay_owner = graph;
        return graph->dim == cmd->dim && graph->metric == cmd->metric ? graph : NULL;
    }

    for (PageCagraGraph *parent = g_page_graphs; parent; parent = parent->next)
    {
        PageCagraGraph *candidate = parent->fold_candidate;

        if (!candidate || !page_graph_matches(candidate, cmd, &request->base) ||
            candidate->dim != cmd->dim || candidate->metric != cmd->metric)
            continue;
        if (candidate->fold_event.boot_id != request->boot_id ||
            parent->overlay.boot_id != request->boot_id)
        {
            /* A new PG lifetime may have replayed the child nonce. The
             * volatile candidate cannot serve it or keep the parent pinned. */
            if (observe)
            {
                CuvsPageOverlayChunk *obsolete;

                if (page_graph_use_boot_locked(parent, request->boot_id, &obsolete))
                    defer_page_overlay_release(obsolete);
            }
            return NULL;
        }
        if (observe)
            candidate->fold_seen_by_pg = true;
        *overlay_owner = parent;
        return candidate;
    }
    if (cmd->op == CUVS_OP_SEARCH_PAGE_RESIDENT)
        for (graph = g_page_ancestors; graph; graph = graph->next)
            if (page_graph_matches(graph, cmd, &request->base) &&
                graph->dim == cmd->dim && graph->metric == cmd->metric &&
                graph->overlay.boot_id == request->boot_id)
            {
                *overlay_owner = graph;
                return graph;
            }
    return NULL;
}

#ifdef CUVS_TEST_HOOKS
/* Suspend a receive or search after it has obtained its budgeted reference. */
static void
page_overlay_test_gate(const char *name)
{
    const char *path = getenv(name);

    if (path)
    {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        char release;

        if (fd >= 0)
        {
            (void) read(fd, &release, 1);
            close(fd);
        }
    }
}
#endif

static uint32_t
read_page_overlay_chunk(const CuvsPageOverlayRequest *request, uint32_t dim, bool shared,
                        CuvsPageOverlayChunk **result)
{
    size_t bytes = (size_t) request->positions * sizeof(CuvsPagePosition) +
                   (size_t) request->vector_rows * dim * sizeof(float);
    int fd = open_page_shm(request->supplement_shm, sizeof(request->supplement_shm), bytes);
    uint32_t status;
    size_t offset = 0;

    if (fd < 0)
        return CUVS_STATUS_ERROR;
    status = cuvs_page_overlay_alloc(&g_page_overlay_budget, request, bytes, result);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (shared && g_page_fold_batch_rows && status == CUVS_STATUS_PAGE_OVERLAY_HOST_FULL)
        status = page_fold_retry_host_alloc(request, bytes, result);
#endif
    if (status == CUVS_STATUS_OK)
    {
#ifdef CUVS_TEST_HOOKS
        page_overlay_test_gate("CUVS_TEST_PAGE_OVERLAY_RECEIVE_FIFO");
#endif
        /* Read into the reserved chunk directly. There is no daemon-side
         * staging mapping or second buffer to overlap this allocation. */
        while (offset < bytes)
        {
            ssize_t n = pread(fd, (char *) (*result)->marks + offset, bytes - offset, (off_t) offset);

            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            offset += (size_t) n;
        }
        if (offset != bytes || !cuvs_page_overlay_valid(*result, request->vector_rows, shared))
            status = CUVS_STATUS_ERROR;
    }
    close(fd);
    return status;
}

static bool
send_page_overlay_reply(int client_fd, const CuvsReplyHeader *reply, const CuvsPageProgress *progress)
{
    return send_all(client_fd, reply, sizeof(*reply)) == 0 &&
        (reply->status == CUVS_STATUS_OK || reply->status == CUVS_STATUS_PAGE_NEED ||
         reply->status == CUVS_STATUS_PAGE_OVERLAY_FULL ||
         reply->status == CUVS_STATUS_PAGE_OVERLAY_HOST_FULL) &&
        send_all(client_fd, progress, sizeof(*progress)) == 0;
}

#ifdef CUVS_PAGE_FORMAT
static bool
page_history_prune_matches(const PageCagraGraph *old, const CuvsCmdFrame *cmd,
                            const CuvsPageHistoryPrune *request)
{
    return old->db_oid == cmd->db_oid && old->index_oid == cmd->index_oid &&
        old->system_identifier == request->base.system_identifier &&
        old->index_nonce == request->base.index_nonce && old->base_nonce == request->base.base_nonce &&
        old->folded < request->base.folded;
}

/* The PostgreSQL boot stamp comes from the same host's monotonic clock.
 * Once it advances, no PostgreSQL snapshot from the earlier boot survives. */
static void
prune_previous_page_boots_locked(const CuvsCmdFrame *cmd, const CuvsPageHistoryPrune *request)
{
    PageCagraGraph **link = &g_page_ancestors;

    while (*link)
    {
        PageCagraGraph *old = *link;

        if (page_history_prune_matches(old, cmd, request) && old->pg_boot_started_us &&
            old->pg_boot_started_us < request->boot_started_us)
        {
            *link = old->next;
            retire_page_graph_locked(old, true);
            old->search_invalidated = true;
        }
        else
            link = &old->next;
    }
}

static void
handle_page_history_prune(int fd, const CuvsCmdFrame *cmd)
{
    CuvsPageHistoryPrune request;
    CuvsReplyHeader reply = {.status = CUVS_STATUS_ERROR};

    if (recv_all(fd, &request, sizeof(request)) == 0 &&
        request.base.length == sizeof(request) && request.boot_id && request.boot_started_us &&
        request.base.reserved >= 3 &&
        request.base.system_identifier && request.base.index_nonce && request.base.base_nonce &&
        request.base.graph_nonce)
    {
        PageCagraGraph *graph;
        CuvsPageOverlayChunk *obsolete = NULL;
        bool matching;

        pthread_mutex_lock(&g_index_mutex);
        graph = find_page_graph(cmd, &request.base);
        matching = false;
        if (graph)
        {
            if (graph->overlay.boot_id == request.boot_id)
                matching = !graph->pg_boot_started_us ||
                    graph->pg_boot_started_us == request.boot_started_us;
            else if (!graph->overlay.boot_id || (graph->pg_boot_started_us &&
                     graph->pg_boot_started_us < request.boot_started_us))
                matching = page_graph_use_boot_locked(graph, request.boot_id, &obsolete);
            if (matching)
                graph->pg_boot_started_us = request.boot_started_us;
        }
        else
            for (const PageCagraGraph *old = g_page_ancestors; old && !matching; old = old->next)
                matching = page_history_prune_matches(old, cmd, &request) &&
                    ((old->overlay.boot_id == request.boot_id &&
                      old->pg_boot_started_us == request.boot_started_us) ||
                     (old->pg_boot_started_us && old->pg_boot_started_us < request.boot_started_us));
        reply.status = CUVS_STATUS_NOT_FOUND;
        if (matching)
        {
            prune_previous_page_boots_locked(cmd, &request);
            prune_page_ancestors_locked(cmd->db_oid, cmd->index_oid, request.base.system_identifier,
                                        request.base.index_nonce, request.base.base_nonce,
                                        request.boot_id, request.base.reserved);
            if (graph)
                defer_page_overlay_release(cuvs_page_overlay_prune_folded(&graph->overlay, graph->folded));
            reply.status = CUVS_STATUS_OK;
        }
        pthread_mutex_unlock(&g_index_mutex);
        cuvs_page_overlay_release(obsolete);
    }
    (void) send_all(fd, &reply, sizeof(reply));
}
#endif

#ifdef CUVS_CAGRA_FOLD_ENABLED
/* Caller holds the registry lock. Rows supplied later are not urgent. */
static void
page_fold_mark_urgent_locked(PageCagraGraph *owner, const CuvsCmdFrame *cmd)
{
    if ((cmd->shard_overfetch & CUVS_PAGE_SUPPLY_FOLD_NOW) &&
        owner->overlay.covered_upto > owner->fold_urgent_upto)
        owner->fold_urgent_upto = owner->overlay.covered_upto;
}
#endif

static void
handle_page_supply(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageOverlayRequest request;
    CuvsReplyHeader reply = {0};
    CuvsPageProgress progress = {0};
    CuvsPageOverlayChunk *chunk = NULL, *obsolete = NULL, *previous;
    PageCagraGraph *graph, *owner;
    uint64_t registered_order, generation;

    reply.status = receive_page_overlay(client_fd, cmd, &request);
    if (reply.status != CUVS_STATUS_OK)
        goto done;
    reply.status = CUVS_STATUS_ERROR;
    if (cmd->n_vecs || cmd->k)
        goto done;
#ifndef CUVS_CAGRA_FOLD_ENABLED
    if (!request.positions)
        goto done;
#endif
    progress.daemon_id = g_page_daemon_id;

    pthread_mutex_lock(&g_index_mutex);
    graph = find_page_overlay_graph(cmd, &request, &owner, true);
    if (!graph || !page_graph_use_boot_locked(owner, request.boot_id, &previous))
    {
        pthread_mutex_unlock(&g_index_mutex);
        reply.status = CUVS_STATUS_NOT_FOUND;
        goto done;
    }
    reply.status = cuvs_page_overlay_supply(&owner->overlay, &request, &chunk, &obsolete);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (reply.status == CUVS_STATUS_OK)
    {
        graph->fold_live_base_slot = request.base.reserved;
        page_fold_mark_urgent_locked(owner, cmd);
    }
#endif
    progress.covered_upto = owner->overlay.covered_upto;
    registered_order = graph->registered_order;
    generation = owner->overlay.generation;
    pthread_mutex_unlock(&g_index_mutex);
    cuvs_page_overlay_release(previous);
    cuvs_page_overlay_release(obsolete);
    obsolete = NULL;
    if (reply.status != CUVS_STATUS_OK || request.base.tail <= progress.covered_upto)
        goto done;

    reply.status = read_page_overlay_chunk(&request, cmd->dim, true, &chunk);
    if (reply.status != CUVS_STATUS_OK)
        goto done;

    pthread_mutex_lock(&g_index_mutex);
    graph = find_page_overlay_graph(cmd, &request, &owner, false);
    if (graph && graph->registered_order == registered_order && owner->overlay.generation == generation)
    {
        reply.status = cuvs_page_overlay_supply(&owner->overlay, &request, &chunk, &obsolete);
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (reply.status == CUVS_STATUS_OK)
            page_fold_mark_urgent_locked(owner, cmd);
#endif
        progress.covered_upto = owner->overlay.covered_upto;
    }
    else
        reply.status = CUVS_STATUS_NOT_FOUND;
    pthread_mutex_unlock(&g_index_mutex);

done:
    cuvs_page_overlay_release(chunk);
    cuvs_page_overlay_release(obsolete);
    (void) send_page_overlay_reply(client_fd, &reply, &progress);
}

/* Caller holds the registry lock and has validated the graph incarnation. */
static uint32_t
page_overlay_search_status(const CuvsCmdFrame *cmd, const CuvsPageOverlayRequest *request,
                           const PageCagraGraph *graph, const CuvsPageOverlay *overlay)
{
    if (request->base.tail - request->base.folded > CUVS_PAGE_OVERLAY_MAX)
        return CUVS_STATUS_PAGE_OVERLAY_FULL;
    if (request->from > overlay->covered_upto)
        return CUVS_STATUS_PAGE_NEED;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    /* The resident window cannot carry a recovery slot suffix or its
     * placeholder guard. Let its caller fall back through the exact path. */
    if (cmd->op == CUVS_OP_SEARCH_PAGE_RESIDENT &&
        (graph->proxy_rows || graph->recovery_placeholders))
        return CUVS_STATUS_NOT_FOUND;
    if (graph->recovery_physical_dead > request->base.dead_slots)
        return CUVS_STATUS_NOT_FOUND;
    if (graph->proxy_rows && cmd->search_mode == 1)
        return CUVS_STATUS_NO_VECTORS;
#endif
    if (cmd->search_mode == 1 && !graph->bf[cmd->bf_precision])
        return CUVS_STATUS_NO_VECTORS;
    return CUVS_STATUS_OK;
}

/* Caller holds the registry lock. A NO_VECTORS status for a missing copy
 * claims it as SEARCH_PAGES does, but only for the selected registry graph.
 * A FOLD_READY candidate (owned by its parent) and an ancestor kept for old
 * snapshots do not start a copy. Neither does a graph SEARCH_PAGES would not
 * serve: one with a recovery slot suffix or a placeholder guard. */
static bool
page_overlay_bf_missing_locked(const CuvsCmdFrame *cmd, const PageCagraGraph *graph,
                               const PageCagraGraph *owner, uint32_t status)
{
    if (status != CUVS_STATUS_NO_VECTORS || cmd->search_mode != 1 ||
        graph->bf[cmd->bf_precision] || graph != owner || graph->ancestor_until_xid)
        return false;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (graph->placeholder_boot || graph->proxy_rows)
        return false;
#endif
    return true;
}

/* A valid PostgreSQL horizon can release ancestors but cannot invalidate an
 * already approved query. Revisit the active prefix after readers unpin. */
static PageCagraGraph *
find_resident_search_graph_locked(const CuvsCmdFrame *cmd, const CuvsPageOverlayRequest *request,
                                  PageCagraGraph **owner, bool observe)
{
    PageCagraGraph *graph;

    if (cmd->op == CUVS_OP_SEARCH_PAGE_RESIDENT && request->base.reserved)
        prune_page_ancestors_locked(cmd->db_oid, cmd->index_oid, request->base.system_identifier,
                                    request->base.index_nonce, request->base.base_nonce, request->boot_id,
                                    request->base.reserved);
    graph = find_page_overlay_graph(cmd, request, owner, observe);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (!graph)
        page_sweep_absent_locked(cmd->db_oid, cmd->index_oid, &request->base);
#endif
    if (cmd->op == CUVS_OP_SEARCH_PAGE_RESIDENT && graph &&
        !(*owner)->ancestor_until_xid && (*owner)->overlay.boot_id == request->boot_id)
        defer_page_overlay_release(
            cuvs_page_overlay_prune_folded(&(*owner)->overlay, (*owner)->folded));
    return graph;
}

/* At most one shared chunk straddles the fold boundary. Clip it once per
 * search under the host budget, preserving the packed vector order. Older
 * chunks remain intact for a parent that is still serving before ACK. */
static uint32_t
clip_page_overlay_chunk(const CuvsPageOverlayChunk *chunk, uint64_t folded,
                        uint64_t upto, uint32_t dim, CuvsPageOverlayChunk **clipped)
{
    CuvsPageOverlayRequest slice = {.from = folded};
    uint32_t first, end, skip = 0, rows = 0;
    size_t marks, vectors;
    uint32_t status;

    if (!chunk || folded - chunk->from >= chunk->positions)
        return CUVS_STATUS_OK;
    first = (uint32_t) (folded - chunk->from);
    end = upto - chunk->from < chunk->positions ?
        (uint32_t) (upto - chunk->from) : chunk->positions;
    if (first >= end)
        return CUVS_STATUS_OK;
    for (uint32_t i = 0; i < first; ++i)
        skip += chunk->marks[i].state == CUVS_PAGE_POSITION_VECTOR;
    for (uint32_t i = first; i < end; ++i)
        rows += chunk->marks[i].state == CUVS_PAGE_POSITION_VECTOR;
    slice.positions = end - first;
    marks = (size_t) slice.positions * sizeof(CuvsPagePosition);
    vectors = (size_t) rows * dim * sizeof(float);
    status = cuvs_page_overlay_alloc(&g_page_overlay_budget, &slice, marks + vectors, clipped);
    if (status == CUVS_STATUS_OK)
    {
        const float *data = (const float *) (chunk->marks + chunk->positions);

        memcpy((*clipped)->marks, chunk->marks + first, marks);
        memcpy((*clipped)->marks + slice.positions, data + (size_t) skip * dim, vectors);
    }
    return status;
}

static int
page_resident_compare(const CuvsPageOverlayResult *a, const CuvsPageOverlayResult *b,
                       bool descending)
{
    if (a->distance != b->distance)
        return (a->distance < b->distance) != descending ? -1 : 1;
    return (a->slot > b->slot) - (a->slot < b->slot);
}

static int
page_resident_ascending(const void *a, const void *b)
{
    return page_resident_compare(a, b, false);
}

static int
page_resident_descending(const void *a, const void *b)
{
    return page_resident_compare(a, b, true);
}

/* The pointer stays pinned by every producer. It denotes one immutable
 * database/index incarnation, graph generation, device and metric. READY
 * can borrow its parent's overlay, so also bind the actual overlay owner. */
typedef struct PageResidentBatchKey
{
    PageCagraGraph *graph;
    uint64_t boot;
    uint64_t owner_order;
    uint64_t overlay_generation;
    uint32_t k;
    uint32_t itopk_size;
    uint32_t search_width;
    uint32_t wait_us;
} PageResidentBatchKey;

typedef struct PageResidentBatchRequest
{
    const float *query;
    CuvsSearchResult *out;
    int status;
    bool done;
} PageResidentBatchRequest;

typedef struct PageResidentBatch
{
    struct PageResidentBatch *next;
    PageResidentBatchKey key;
    uint64_t deadline;
    unsigned count;
    PageResidentBatchRequest *members[CUVS_RESIDENT_CAGRA_BATCH_MAX];
} PageResidentBatch;

/* The first connection owns each group on its stack. Joining readers remain
 * parked until their result is stable, even after the group is unlinked. */
static pthread_mutex_t g_page_resident_batch_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_page_resident_batch_done = PTHREAD_COND_INITIALIZER;
static PageResidentBatch *g_page_resident_batches;
static unsigned g_page_resident_batch_groups;

enum { PAGE_RESIDENT_BATCH_DECLINED = -1 };

static bool
page_resident_batch_same_key(const PageResidentBatchKey *a, const PageResidentBatchKey *b)
{
    return a->graph == b->graph && a->boot == b->boot && a->owner_order == b->owner_order &&
        a->overlay_generation == b->overlay_generation && a->k == b->k &&
        a->itopk_size == b->itopk_size && a->search_width == b->search_width && a->wait_us == b->wait_us;
}

/* Under the batch mutex, only the first reader still within its deadline
 * can accept another member. No CUDA or registry work runs under this lock. */
static bool
page_resident_batch_accepts(const PageResidentBatch *batch, const PageResidentBatchKey *key, uint64_t now)
{
    return now < batch->deadline && batch->count < CUVS_RESIDENT_CAGRA_BATCH_MAX &&
        page_resident_batch_same_key(&batch->key, key);
}

static void
page_resident_batch_deliver(PageResidentBatch *batch, int status, const CuvsSearchResult *out)
{
    size_t stride = batch->key.k;

    for (unsigned i = 0; i < batch->count; i++)
    {
        PageResidentBatchRequest *member = batch->members[i];

        if (status == 0)
            memcpy(member->out, out + i * stride, stride * sizeof(*out));
        member->status = status;
        member->done = true;
    }
}

/* Released queue lock and live producer pins. Returning DECLINED hands each
 * producer back to its existing individual cursor path. */
static int
page_resident_batch_dispatch(const PageResidentBatch *batch, const CuvsCmdFrame *cmd,
                             const CuvsPageOverlayRequest *request, CuvsSearchResult *out)
{
    const PageResidentBatchKey *key = &batch->key;
    PageCagraGraph *graph = key->graph, *owner = NULL;
    size_t dim = graph->dim;
    float *queries;
    bool valid;

    if (g_shutdown)
        return 1;
    if (dim > SIZE_MAX / sizeof(*queries) / batch->count)
        return PAGE_RESIDENT_BATCH_DECLINED;
    queries = malloc(batch->count * dim * sizeof(*queries));
    if (!queries)
        return PAGE_RESIDENT_BATCH_DECLINED;
    for (unsigned i = 0; i < batch->count; i++)
        memcpy(queries + i * dim, batch->members[i]->query, dim * sizeof(*queries));

    pthread_mutex_lock(&g_index_mutex);
    valid = !g_shutdown && !graph->search_invalidated && graph->fold_pins >= batch->count &&
        find_page_overlay_graph(cmd, request, &owner, false) == graph && owner &&
        owner->registered_order == key->owner_order &&
        owner->overlay.generation == key->overlay_generation && owner->overlay.boot_id == key->boot;
    if (valid)
        ++g_unlocked_gpu_jobs;
    pthread_mutex_unlock(&g_index_mutex);
    if (!valid)
    {
        free(queries);
        return g_shutdown ? 1 : PAGE_RESIDENT_BATCH_DECLINED;
    }

    CuvsCagraResidentSearchStatus status =
        cuvs_cagra_search_resident_batch(graph->handle, queries, (int)batch->count, graph->dim,
                                        key->k, out, graph->gpu, key->itopk_size, key->search_width);
    if (status == CUVS_CAGRA_RESIDENT_SEARCH_CUDA_UNCONFIRMED)
    {
        LOG_ERROR("[page_resident_batch] CUDA completion unconfirmed gpu=%d db=%u index=%u"
                  " graph_nonce=%llu size=%u\n", graph->gpu, graph->db_oid, graph->index_oid,
                  (unsigned long long)graph->graph_nonce, batch->count);
        _Exit(EXIT_FAILURE); /* Keep pins, inputs, staging and the GPU job live. */
    }
    pthread_mutex_lock(&g_index_mutex);
    --g_unlocked_gpu_jobs;
    pthread_mutex_unlock(&g_index_mutex);
    LOG_INFO("[page_resident_batch] gpu=%d db=%u index=%u index_nonce=%llu graph_nonce=%llu"
             " overlay_generation=%llu size=%u k=%u itopk=%u width=%u wait_us=%u status=%d mono_us=%llu\n",
             graph->gpu, graph->db_oid, graph->index_oid, (unsigned long long)graph->index_nonce,
             (unsigned long long)graph->graph_nonce, (unsigned long long)key->overlay_generation,
             batch->count, key->k, key->itopk_size, key->search_width, key->wait_us, status,
             (unsigned long long)admission_mono_us());
    free(queries);
    return status == CUVS_CAGRA_RESIDENT_SEARCH_OK ? 0 : 1;
}

static int
page_resident_batch_search(const PageResidentBatchKey *key, const CuvsCmdFrame *cmd,
                           const CuvsPageOverlayRequest *request, const float *query, CuvsSearchResult *raw)
{
    PageResidentBatchRequest member = {.query = query, .out = raw};
    PageResidentBatch leader;
    CuvsSearchResult *out = NULL;
    int status = PAGE_RESIDENT_BATCH_DECLINED;
    uint64_t now;

    pthread_mutex_lock(&g_page_resident_batch_mutex);
    now = admission_mono_us();
    for (PageResidentBatch *batch = g_page_resident_batches; batch; batch = batch->next)
        if (page_resident_batch_accepts(batch, key, now))
        {
            batch->members[batch->count++] = &member;
            while (!member.done)
                pthread_cond_wait(&g_page_resident_batch_done, &g_page_resident_batch_mutex);
            pthread_mutex_unlock(&g_page_resident_batch_mutex);
            return member.status;
        }
    if (g_page_resident_batch_groups >= CUVS_BATCH_MAX || g_shutdown)
    {
        pthread_mutex_unlock(&g_page_resident_batch_mutex);
        return g_shutdown ? 1 : PAGE_RESIDENT_BATCH_DECLINED;
    }
    leader = (PageResidentBatch) {.next = g_page_resident_batches, .key = *key,
        .deadline = now + key->wait_us, .count = 1, .members = {&member}};
    g_page_resident_batches = &leader;
    ++g_page_resident_batch_groups;
    pthread_mutex_unlock(&g_page_resident_batch_mutex);

    while (!g_shutdown && (now = admission_mono_us()) < leader.deadline)
    {
        const struct timespec delay = {.tv_nsec = (long)(leader.deadline - now) * 1000};

        nanosleep(&delay, NULL);
    }
    pthread_mutex_lock(&g_page_resident_batch_mutex);
    PageResidentBatch **link = &g_page_resident_batches;
    while (*link != &leader)
        link = &(*link)->next;
    *link = leader.next;
    pthread_mutex_unlock(&g_page_resident_batch_mutex);

    if (g_shutdown)
        status = 1;
    else if (leader.count > 1 &&
             (out = malloc((size_t)leader.count * key->k * sizeof(*out))) != NULL)
        status = page_resident_batch_dispatch(&leader, cmd, request, out);
    pthread_mutex_lock(&g_page_resident_batch_mutex);
    page_resident_batch_deliver(&leader, status, out);
    --g_page_resident_batch_groups;
    if (leader.count > 1)
        pthread_cond_broadcast(&g_page_resident_batch_done);
    pthread_mutex_unlock(&g_page_resident_batch_mutex);
    free(out);
    return status;
}

/* The graph pin protects its storage. The admission counter protects the
 * separate lifetime of temporary GPU allocations made by this call. */
static int
page_resident_graph_search(PageCagraGraph *graph, const CuvsCmdFrame *cmd,
                            const float *query, int k, const uint32_t *excluded,
                            CuvsSearchResult *raw)
{
    int rc;

    pthread_mutex_lock(&g_index_mutex);
    ++g_unlocked_gpu_jobs;
    pthread_mutex_unlock(&g_index_mutex);
    if (!excluded)
        rc = page_graph_search(graph, cmd, query, 1, k, NULL, raw);
    else if (cmd->search_mode == 1)
        rc = cuvs_bf_search_filtered(graph->bf[cmd->bf_precision], query, graph->dim, k,
                                      excluded, graph->n_slots, raw, graph->gpu);
    else
        rc = cuvs_cagra_search_filtered(graph->handle, query, graph->dim, k,
                                         excluded, graph->n_slots, raw, graph->gpu,
                                         cmd->itopk_size, cmd->search_width);
    pthread_mutex_lock(&g_index_mutex);
    --g_unlocked_gpu_jobs;
    pthread_mutex_unlock(&g_index_mutex);
    return rc;
}

static uint32_t
page_resident_base_results(const PageCagraGraph *graph, const CuvsSearchResult *raw,
                           uint32_t k, bool normalize_ip, CuvsPageOverlayResult *out)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < k && i < graph->n_slots; ++i)
    {
        float distance = normalize_ip ? 1.0f - raw[i].distance : raw[i].distance;

        if (raw[i].item_id >= 0 && (uint64_t) raw[i].item_id < graph->n_slots &&
            isfinite(distance))
            out[count++] = (CuvsPageOverlayResult) {.slot = (uint64_t) raw[i].item_id,
                                                   .distance = distance};
    }
    return count;
}

/* An idle resident cursor must yield its graph when shutdown begins, even
 * if its client still holds the socket after a keepalive. */
static bool
page_resident_recv(int fd, void *data, size_t bytes, unsigned timeout_seconds)
{
    const uint64_t deadline = admission_mono_us() + timeout_seconds * UINT64_C(1000000);
    char *next = data;

    while (bytes && !g_shutdown && admission_mono_us() < deadline)
    {
        ssize_t got = recv(fd, next, bytes, MSG_DONTWAIT);

        if (got > 0)
        {
            next += got;
            bytes -= (size_t) got;
        }
        else if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            struct pollfd ready = {.fd = fd, .events = POLLIN};

            if (poll(&ready, 1, 100) < 0 && errno != EINTR)
                return false;
        }
        else if (!got || errno != EINTR)
            return false;
    }
    return bytes == 0 && !g_shutdown;
}

static bool
page_resident_recv_advance(int fd, CuvsPageResidentAdvance *advance, unsigned *timeout_seconds)
{
    while (page_resident_recv(fd, advance, sizeof(*advance), *timeout_seconds))
    {
        if (advance->reserved != CUVS_PAGE_RESIDENT_KEEPALIVE)
            return true;
        if (advance->base_k || advance->pending_limit || advance->filter_words)
            return false;
        *timeout_seconds = 30;
    }
    return false;
}

#ifdef CUVS_PAGE_OVERLAY_GPU
static bool
page_gpu_reserve(int device, size_t bytes)
{
    CuvsRmmPoolStats stats;
    size_t cap = (size_t) g_page_gpu_cache_mib * 1024 * 1024;
    bool reserved = false;

    pthread_mutex_lock(&g_index_mutex);
    size_t claimed = g_page_gpu_live[device] + g_page_gpu_reserved[device];
    size_t limit = budget_eff_bytes(device);
    size_t used = total_vram_used(device);

    /* Cache hits allocate nothing during a fold. Defer new RMM allocations
     * while a fold is live, and leave the rest of the backing to claims
     * already made by the existing admission controller. */
    if (!g_fold_active[device] && !g_page_gpu_fold_waiting[device] && g_page_gpu_host_fold_device < 0 &&
        claimed <= cap && bytes <= cap - claimed &&
        (!limit || (used <= limit && bytes <= limit - used)) &&
        cuvs_rmm_pool_stats(device, &stats) == 0 && stats.used_bytes <= stats.reserved_bytes)
    {
        uint64_t available = stats.reserved_bytes - stats.used_bytes;
        size_t pending = g_pending_rmm_build_vram[device];

        if (pending <= available && bytes <= available - pending)
        {
            g_page_gpu_reserved[device] += bytes;
            reserve_build_vram(bytes, device);
            reserved = true;
        }
    }
    pthread_mutex_unlock(&g_index_mutex);
    return reserved;
}

static void
page_gpu_finish(int device, size_t bytes, bool resident)
{
    pthread_mutex_lock(&g_index_mutex);
    g_page_gpu_reserved[device] -= bytes;
    release_build_vram(bytes, device);
    if (resident)
        g_page_gpu_live[device] += bytes;
    pthread_mutex_unlock(&g_index_mutex);
}

static void
page_gpu_release(int device, size_t bytes)
{
    pthread_mutex_lock(&g_index_mutex);
    g_page_gpu_live[device] -= bytes;
    pthread_mutex_unlock(&g_index_mutex);
}

static const CuvsPageOverlayGpuAdmission page_gpu_admission = {
    .reserve = page_gpu_reserve,
    .finish = page_gpu_finish,
    .release = page_gpu_release,
};
#endif

/* The connection is the cursor. It owns the query, fixed range and graph
 * pin for every reply. Pending distances are computed once. A larger ANN
 * request replaces the prior base stream because ANN prefixes can change. */
static void
serve_page_resident_search(int fd, const CuvsCmdFrame *cmd, const CuvsPageOverlayRequest *request,
                            PageCagraGraph *graph, const CuvsPageOverlayChunk *snapshot,
                            const CuvsPageOverlayChunk *supplement, const float *query,
                            CuvsSearchResult *raw, CuvsPageOverlayResult *base,
                            const CuvsPageProgress *progress, bool normalize_ip, uint64_t started)
{
    CuvsReplyHeader reply = {.status = CUVS_STATUS_PAGE_OVERLAY_HOST_FULL};
    CuvsPageOverlayResult *pending = NULL;
    size_t charge = (size_t) (request->base.tail - request->base.folded) * sizeof(*pending);
    int npending = 0;
    uint32_t pending_read = 0;
    CuvsPageResidentAdvance advance = {.base_k = cmd->k, .pending_limit = cmd->k};
    uint32_t base_k = cmd->k;
    bool filtered = false;
    unsigned read_timeout_seconds = 5;
    const struct timeval timeout = {.tv_sec = 5};

    if (!cuvs_page_overlay_reserve(&g_page_overlay_budget, charge))
    {
        (void) send_page_overlay_reply(fd, &reply, progress);
        return;
    }
    if (charge && !(pending = malloc(charge)))
        goto fail;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0)
    {
        reply.status = CUVS_STATUS_ERROR;
        goto fail;
    }

#ifdef CUVS_PAGE_OVERLAY_GPU
    uint64_t score_start = g_page_gpu_trace ? admission_mono_us() : 0;
    uint32_t gpu_rows = 0;

    if (g_page_gpu_min_rows && !g_shutdown &&
        __atomic_load_n(&g_page_gpu_host_fold_device, __ATOMIC_ACQUIRE) < 0 &&
        !__atomic_load_n(&g_page_gpu_fold_waiting[graph->gpu], __ATOMIC_ACQUIRE))
        gpu_rows = cuvs_page_overlay_gpu_collect(graph->gpu, g_page_gpu_min_rows,
            &page_gpu_admission, &g_page_overlay_budget, snapshot, request->from,
            &request->base, query, cmd, pending, &npending);

    if (!gpu_rows)
#endif
    {
        for (const CuvsPageOverlayChunk *chunk = snapshot; chunk; chunk = chunk->next)
        {
            if (chunk->from < request->base.folded &&
                request->base.folded - chunk->from >= chunk->positions)
                break;
            cuvs_page_overlay_collect_range(chunk, request->base.folded, request->from,
                                             &request->base, query, cmd, pending, &npending);
        }
    }
    cuvs_page_overlay_collect_range(supplement, request->from, request->base.tail,
                                     &request->base, query, cmd, pending, &npending);
#ifdef CUVS_PAGE_OVERLAY_GPU
    if (g_page_gpu_trace)
        LOG_INFO("[page_overlay_gpu_score] gpu=%d index=%u resident_positions=%llu pending_rows=%d cuda_rows=%u score_us=%llu\n",
                 graph->gpu, graph->index_oid,
                 (unsigned long long) (request->from - request->base.folded), npending, gpu_rows,
                 (unsigned long long) (admission_mono_us() - score_start));
#endif
    if (npending > 1)
        qsort(pending, (size_t) npending, sizeof(*pending),
              cmd->metric == CUVS_METRIC_IP ? page_resident_descending : page_resident_ascending);

    for (;;)
    {
        CuvsPageResidentWindow window = {.base_k = base_k};
        bool valid;

        pthread_mutex_lock(&g_index_mutex);
        valid = !g_shutdown && !graph->search_invalidated &&
            (graph->fold_retired || !graph->overlay.boot_id ||
             graph->overlay.boot_id == request->boot_id);
        pthread_mutex_unlock(&g_index_mutex);
        if (!valid)
        {
            reply.status = CUVS_STATUS_NOT_FOUND;
            goto fail;
        }
        if (advance.base_k)
        {
            window.base_count = page_resident_base_results(graph, raw, base_k,
                                                           normalize_ip && !filtered, base);
            qsort(base, window.base_count, sizeof(*base),
                  cmd->metric == CUVS_METRIC_IP ? page_resident_descending : page_resident_ascending);
        }
        window.pending_count = advance.pending_limit < (uint32_t) npending - pending_read ?
            advance.pending_limit : (uint32_t) npending - pending_read;
        window.pending_left = (uint32_t) npending - pending_read - window.pending_count;
        reply.status = CUVS_STATUS_OK;
        reply.n_results = window.base_count + window.pending_count;
        reply.latency_us = (uint32_t) (admission_mono_us() - started);
        if (!send_page_overlay_reply(fd, &reply, progress) ||
            send_all(fd, &window, sizeof(window)) < 0 ||
            (window.base_count && send_all(fd, base, window.base_count * sizeof(*base)) < 0) ||
            (window.pending_count &&
             send_all(fd, pending + pending_read, window.pending_count * sizeof(*pending)) < 0))
            break;
        pending_read += window.pending_count;
        if ((!window.pending_left && !filtered && base_k >= graph->n_slots) ||
            !page_resident_recv_advance(fd, &advance, &read_timeout_seconds))
            break;
        if (advance.reserved || advance.base_k > CUVS_PAGE_RESIDENT_BASE_MAX_K ||
            (advance.filter_words && ((!filtered && base_k != CUVS_PAGE_RESIDENT_BASE_MAX_K) ||
             !advance.base_k || advance.filter_words != (graph->n_slots + 31) / 32)) ||
            (!advance.filter_words && advance.base_k && (filtered || advance.base_k <= base_k)) ||
            advance.pending_limit > CUVS_PAGE_SEARCH_MAX_K ||
            (!advance.base_k && (!advance.pending_limit || !window.pending_left)))
        {
            reply.status = CUVS_STATUS_ERROR;
            goto fail;
        }
#ifdef CUVS_TEST_HOOKS
        page_overlay_test_gate("CUVS_TEST_PAGE_OVERLAY_NEXT_FIFO");
#endif
        if (g_shutdown)
            break;
        if (advance.base_k)
        {
            uint32_t search_k = graph->n_slots < advance.base_k ? (uint32_t) graph->n_slots : advance.base_k;
            size_t filter_bytes = (size_t) advance.filter_words * sizeof(uint32_t);
            uint32_t *excluded = NULL;
            int rc;

            if (filter_bytes)
            {
                if (!cuvs_page_overlay_reserve(&g_page_overlay_budget, filter_bytes))
                {
                    reply.status = CUVS_STATUS_PAGE_OVERLAY_HOST_FULL;
                    goto fail;
                }
                excluded = malloc(filter_bytes);
                if (!excluded || !page_resident_recv(fd, excluded, filter_bytes, read_timeout_seconds))
                {
                    free(excluded);
                    cuvs_page_overlay_unreserve(&g_page_overlay_budget, filter_bytes);
                    reply.status = CUVS_STATUS_ERROR;
                    goto fail;
                }
                filtered = true;
            }
            rc = page_resident_graph_search(graph, cmd, query, (int) search_k, excluded, raw);
            if (excluded)
            {
                free(excluded);
                cuvs_page_overlay_unreserve(&g_page_overlay_budget, filter_bytes);
            }
            if (rc != 0)
            {
                reply.status = CUVS_STATUS_OOM_FALLBACK;
                goto fail;
            }
            base_k = advance.base_k;
        }
    }
    goto done;

fail:
    reply.n_results = 0;
    (void) send_page_overlay_reply(fd, &reply, progress);
done:
    free(pending);
    cuvs_page_overlay_unreserve(&g_page_overlay_budget, charge);
}

static void
handle_page_overlay_search(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageOverlayRequest request;
    CuvsReplyHeader reply = {0};
    CuvsPageProgress progress = {0};
    CuvsPageOverlayChunk *supplement = NULL, *obsolete = NULL;
    CuvsPageOverlayChunk *snapshot = NULL, *clipped = NULL;
    PageGraphFoldRef search_ref = {0};
    PageBfBuild bf_build = {0};
    CuvsSearchResult *raw = NULL;
    CuvsPageOverlayResult *results = NULL;
    void *query = MAP_FAILED;
    size_t bytes = 0;
    bool batch = cmd->op == CUVS_OP_SEARCH_PAGE_OVERLAY_BATCH;
    bool resident = cmd->op == CUVS_OP_SEARCH_PAGE_RESIDENT;
    bool resident_sent = false;
    bool report_missing_bf = false;
    bool replied = false;
    bool normalize_hnsw_ip = false;
    uint32_t prefix = batch ? 2 * sizeof(uint32_t) : 0;
    uint64_t graph_rows;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    CuvsPageOverlayChunk *proxy = NULL;
#endif
    uint64_t started;
    uint64_t registered_order = 0, generation = 0;
    uint64_t resident_owner_order = 0;
    int k = 0;
    const float *vectors;
    PageCagraGraph *graph, *owner;

    reply.status = receive_page_overlay(client_fd, cmd, &request);
    if (reply.status != CUVS_STATUS_OK)
        goto done;
    reply.status = CUVS_STATUS_ERROR;
    if (cmd->k == 0 || cmd->k > CUVS_PAGE_SEARCH_MAX_K ||
        (resident && cmd->k > CUVS_PAGE_RESIDENT_BASE_MAX_K) || cmd->n_vecs < 1 || cmd->n_vecs > 1024 ||
        batch != (cmd->n_vecs > 1) || cmd->search_mode > 1 || cmd->bf_precision > 1)
        goto done;
    progress.daemon_id = g_page_daemon_id;
    if (request.positions)
    {
        pthread_mutex_lock(&g_index_mutex);
        graph = find_resident_search_graph_locked(cmd, &request, &owner, true);
        reply.status = CUVS_STATUS_NOT_FOUND;
        if (graph && page_graph_use_boot_locked(owner, request.boot_id, &obsolete))
        {
            registered_order = graph->registered_order;
            generation = owner->overlay.generation;
            progress.covered_upto = owner->overlay.covered_upto;
            reply.status = page_overlay_search_status(cmd, &request, graph, &owner->overlay);
            if (reply.status == CUVS_STATUS_NO_VECTORS)
                record_page_search_stat(graph, cmd, reply.status, 0, 0,
                                        "page brute-force vectors are not resident");
            if (page_overlay_bf_missing_locked(cmd, graph, owner, reply.status))
                report_missing_bf = page_bf_miss_locked(graph, cmd->bf_precision, &bf_build);
            if (resident && reply.status == CUVS_STATUS_OK)
            {
                if (cmd->cagra_batch_wait_us)
                    resident_owner_order = owner->registered_order;
                if (!page_graph_fold_pin_locked(graph, &search_ref))
                    reply.status = CUVS_STATUS_NOT_FOUND;
                else if (request.from > request.base.folded)
                {
                    snapshot = owner->overlay.head;
                    cuvs_page_overlay_retain(snapshot);
                }
            }
        }
        pthread_mutex_unlock(&g_index_mutex);
        cuvs_page_overlay_release(obsolete);
        obsolete = NULL;
        if (reply.status != CUVS_STATUS_OK)
            goto done;
        reply.status = read_page_overlay_chunk(&request, cmd->dim, false, &supplement);
        if (reply.status != CUVS_STATUS_OK)
            goto done;
    }
    reply.status = CUVS_STATUS_ERROR;
    bytes = prefix + (size_t) cmd->n_vecs * cmd->dim * sizeof(float);
    query = map_page_shm(cmd->shm_key, sizeof(cmd->shm_key), bytes);
    if (query == MAP_FAILED ||
        (batch && (((const uint32_t *) query)[0] != (uint32_t) cmd->n_vecs ||
                   ((const uint32_t *) query)[1] != cmd->dim)))
        goto done;
    vectors = (const float *) ((const char *) query + prefix);
    raw = malloc((resident ? CUVS_PAGE_SEARCH_MAX_K : (size_t) cmd->n_vecs * cmd->k) * sizeof(*raw));
    results = calloc(resident ? CUVS_PAGE_SEARCH_MAX_K : (size_t) cmd->n_vecs * cmd->k, sizeof(*results));
    if (!raw || !results)
        goto done;

    started = admission_mono_us();
    pthread_mutex_lock(&g_index_mutex);
    if (search_ref.entry)
    {
        graph = search_ref.entry;
        if (graph->search_invalidated)
        {
            reply.status = CUVS_STATUS_NOT_FOUND;
            goto unlock;
        }
    }
    else
    {
        graph = find_resident_search_graph_locked(cmd, &request, &owner, !request.positions);
        if (!graph || (supplement && (graph->registered_order != registered_order ||
                                     owner->overlay.generation != generation)) ||
            !page_graph_use_boot_locked(owner, request.boot_id, &obsolete))
        {
            reply.status = CUVS_STATUS_NOT_FOUND;
            goto unlock;
        }
        progress.covered_upto = owner->overlay.covered_upto;
        reply.status = page_overlay_search_status(cmd, &request, graph, &owner->overlay);
        if (reply.status == CUVS_STATUS_NO_VECTORS)
            record_page_search_stat(graph, cmd, reply.status, 0, 0,
                                    "page brute-force vectors are not resident");
        if (page_overlay_bf_missing_locked(cmd, graph, owner, reply.status))
            report_missing_bf = page_bf_miss_locked(graph, cmd->bf_precision, &bf_build);
        if (reply.status != CUVS_STATUS_OK)
            goto unlock;
        if (resident)
        {
            if (!page_graph_fold_pin_locked(graph, &search_ref))
            {
                reply.status = CUVS_STATUS_NOT_FOUND;
                goto unlock;
            }
            if (cmd->cagra_batch_wait_us)
            {
                resident_owner_order = owner->registered_order;
                generation = owner->overlay.generation;
            }
            if (request.from > request.base.folded)
            {
                snapshot = owner->overlay.head;
                cuvs_page_overlay_retain(snapshot);
            }
        }
    }

    graph_rows = graph->n_slots;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    graph_rows = graph->boundary.graph_rows;
#endif
    k = (int) (graph_rows < cmd->k ? graph_rows : cmd->k);
    if (resident)
    {
        int rc;

        pthread_mutex_unlock(&g_index_mutex);
        if (resident_owner_order && k > 0 && cmd->search_mode == 0 &&
            (!cmd->use_cpu_hnsw || !graph->cpu_hnsw))
        {
            const PageResidentBatchKey key = {.graph = graph, .boot = request.boot_id,
                .owner_order = resident_owner_order, .overlay_generation = generation, .k = (uint32_t)k,
                .itopk_size = cmd->itopk_size, .search_width = cmd->search_width,
                .wait_us = cmd->cagra_batch_wait_us > 10000 ? 10000 : cmd->cagra_batch_wait_us};

            rc = page_resident_batch_search(&key, cmd, &request, vectors, raw);
            if (rc == PAGE_RESIDENT_BATCH_DECLINED)
                rc = page_resident_graph_search(graph, cmd, vectors, k, NULL, raw);
        }
        else
            rc = page_resident_graph_search(graph, cmd, vectors, k, NULL, raw);
        pthread_mutex_lock(&g_index_mutex);
        if (rc != 0)
        {
            reply.status = CUVS_STATUS_OOM_FALLBACK;
            record_page_search_stat(graph, cmd, reply.status, 0, 0, "page search failed on the GPU");
            goto unlock;
        }
    }
    else if (page_graph_search(graph, cmd, vectors, (int) cmd->n_vecs, k, NULL, raw) != 0)
    {
        reply.status = CUVS_STATUS_OOM_FALLBACK;
        record_page_search_stat(graph, cmd, reply.status, 0, 0, "page search failed on the GPU");
        goto unlock;
    }

    graph->last_use = ++g_page_access;
    graph->last_search = time(NULL);
    if (graph->hits < UINT32_MAX)
        ++graph->hits;
    /* The base graph search is complete; overlay rows are merged below. */
    record_page_search_stat(graph, cmd, CUVS_STATUS_OK, (uint32_t) (admission_mono_us() - started),
                            (uint32_t) k, NULL);

#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (graph->recovery_placeholders)
        reply.delta_merged = CUVS_PAGE_OVERLAY_RECOVERY_PLACEHOLDERS;
    proxy = graph->proxy_rows;
    cuvs_page_overlay_retain(proxy);
#endif
    normalize_hnsw_ip = cmd->metric == CUVS_METRIC_IP && cmd->search_mode == 0 &&
                       cmd->use_cpu_hnsw && graph->cpu_hnsw;
    if (!resident)
    {
        registered_order = graph->registered_order;
        generation = owner->overlay.generation;
        if (request.from > request.base.folded)
        {
            snapshot = owner->overlay.head;
            cuvs_page_overlay_retain(snapshot);
        }
    }
    reply.status = CUVS_STATUS_OK;
unlock:
    pthread_mutex_unlock(&g_index_mutex);
    cuvs_page_overlay_release(obsolete);
    if (reply.status != CUVS_STATUS_OK)
        goto timed;

#ifdef CUVS_TEST_HOOKS
    if (snapshot)
        page_overlay_test_gate("CUVS_TEST_PAGE_OVERLAY_SCORE_FIFO");
#endif
    if (resident)
    {
        serve_page_resident_search(client_fd, cmd, &request, graph, snapshot, supplement,
                                    vectors, raw, results, &progress, normalize_hnsw_ip, started);
        resident_sent = true;
        goto done;
    }
    /* Only the copied base results and an immutable overlay prefix are used
     * below. Concurrent appends leave this search's covered range intact. */
    const CuvsPageOverlayChunk *first = snapshot;
    while (first && first->from >= request.from)
        first = first->next;
    if (request.base.folded && first)
    {
        const CuvsPageOverlayChunk *boundary = first;

        while (boundary && boundary->from >= request.base.folded)
            boundary = boundary->next;
        reply.status = clip_page_overlay_chunk(boundary, request.base.folded, request.from,
                                               cmd->dim, &clipped);
        if (reply.status != CUVS_STATUS_OK)
            goto timed;
    }
    for (int q = 0; q < (int) cmd->n_vecs; ++q)
    {
        int written = 0;
        CuvsPageOverlayResult *row = results + (size_t) q * cmd->k;
        const float *vector = vectors + (size_t) q * cmd->dim;

        for (int i = 0; i < k; ++i)
        {
            const CuvsSearchResult *candidate = &raw[(size_t) q * k + i];
            if (candidate->item_id >= 0 && (uint64_t) candidate->item_id < graph_rows)
            {
                float distance = candidate->distance;

                /* HNSW IP returns 1-dot; overlay and CAGRA IP use raw dot.
                 * This conversion belongs to the new merge path only: the
                 * base-only page reply keeps its existing HNSW distance. */
                if (normalize_hnsw_ip)
                    distance = 1.0f - distance;
                if (!isfinite(distance))
                    continue;
                row[written].slot = (uint64_t) candidate->item_id;
                row[written++].distance = distance;
            }
        }
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (proxy)
            cuvs_page_proxy_score(proxy, graph_rows, request.base.n_slots, vector, cmd, row, &written);
#endif
        for (const CuvsPageOverlayChunk *chunk = first;
             chunk && chunk->from >= request.base.folded; chunk = chunk->next)
            cuvs_page_overlay_score(chunk, request.from, &request.base, vector, cmd, row, &written);
        cuvs_page_overlay_score(clipped, request.from, &request.base, vector, cmd, row, &written);
        cuvs_page_overlay_score(supplement, request.base.tail, &request.base, vector, cmd, row, &written);
        if (batch)
            while ((uint32_t) written < cmd->k)
                row[written++].slot = CUVS_PAGE_SLOT_INVALID;
        reply.n_results += written;
    }
    pthread_mutex_lock(&g_index_mutex);
    graph = find_page_overlay_graph(cmd, &request, &owner, false);
    if (!graph || graph->registered_order != registered_order ||
        owner->overlay.generation != generation)
    {
        reply.status = CUVS_STATUS_NOT_FOUND;
        reply.n_results = 0;
    }
    pthread_mutex_unlock(&g_index_mutex);

timed:
    reply.latency_us = (uint32_t) (admission_mono_us() - started);
done:
    if (query != MAP_FAILED)
        munmap(query, bytes);
    free(raw);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    cuvs_page_overlay_release(proxy);
#endif
    cuvs_page_overlay_release(supplement);
    cuvs_page_overlay_release(clipped);
    cuvs_page_overlay_release(snapshot);
    if (report_missing_bf)
        page_bf_log_miss(cmd);
    if (!resident_sent)
    {
        if (reply.status == CUVS_STATUS_NO_VECTORS)
            replied = send_all(client_fd, &reply, sizeof(reply)) == 0; /* no progress or rows */
        else if (send_page_overlay_reply(client_fd, &reply, &progress) && reply.n_results)
            (void) send_all(client_fd, results, reply.n_results * sizeof(*results));
    }
    page_graph_fold_unpin(&search_ref);
    free(results);
    /* As in SEARCH_PAGES, build a claimed copy after the client has its reply. */
    page_bf_complete(&bf_build, replied);
}

#ifdef CUVS_CAGRA_FOLD_ENABLED
/* Exact resident identity used to tie a reconciliation to the PG life
 * that requested it. An unresolved FOLD_READY candidate grants no authority. */
static PageCagraGraph *
page_reconcile_current_locked(const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request)
{
    CuvsPageSearchRequest head = {
        .system_identifier = request->system_identifier, .index_nonce = request->index_nonce,
        .base_nonce = request->base_nonce, .graph_nonce = request->target.graph_nonce,
        .n_slots = request->target.n_slots, .folded = request->target.folded,
    };
    PageCagraGraph *entry = find_page_graph(cmd, &head);

    return entry && entry->overlay.boot_id == request->boot_id &&
        entry->dim == cmd->dim && entry->metric == cmd->metric ? entry : NULL;
}

static bool
read_page_checkpoint_ref(int dir, const CuvsCmdFrame *cmd,
                         const CuvsPageRecoveryRequest *request, uint64_t nonce,
                         CuvsPageCheckpointRef *ref)
{
    CuvsPageManifest manifest;
    struct stat dir_stat, marker_stat;
    char expected[32], marker[32];
    int length, fd;
    bool valid;

    /* A checkpoint of a base that a rebuild replaced, or of a rebuild PG
     * never published, is listed so that PG can classify it as foreign. */
    if (fstat(dir, &dir_stat) != 0 || !S_ISDIR(dir_stat.st_mode) ||
        dir_stat.st_uid != geteuid() || !read_page_manifest_at(dir, cmd, request, nonce, &manifest, true) ||
        (manifest.base_nonce == request->base_nonce &&
         manifest.head.n_slots - manifest.head.folded != request->target.n_slots - request->target.folded))
        return false;
    length = snprintf(expected, sizeof(expected), "%llu\n", (unsigned long long) manifest.build_xid);
    fd = openat(dir, "build.xid", O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    valid = fstat(fd, &marker_stat) == 0 && S_ISREG(marker_stat.st_mode) &&
        marker_stat.st_uid == geteuid() && marker_stat.st_size == length &&
        read(fd, marker, sizeof(marker)) == length && memcmp(marker, expected, length) == 0;
    close(fd);
    if (!valid)
        return false;
    *ref = (CuvsPageCheckpointRef) {
        .head = manifest.head, .build_xid = manifest.build_xid,
        .device = dir_stat.st_dev, .inode = dir_stat.st_ino,
        .change_sec = dir_stat.st_ctim.tv_sec, .change_nsec = dir_stat.st_ctim.tv_nsec,
        .manifest_crc = manifest.manifest_crc,
    };
    return true;
}

static int
page_checkpoint_ref_cmp(const void *a, const void *b)
{
    const CuvsPageCheckpointRef *left = a, *right = b;

    return (left->head.graph_nonce > right->head.graph_nonce) -
           (left->head.graph_nonce < right->head.graph_nonce);
}

/* readdir order is filesystem-dependent. Keep the next lowest nonces
 * above the cursor so a removed entry cannot shift later pages. */
static bool reap_page_checkpoint_staging(int incarnation, const char *name);

static uint32_t
list_page_checkpoints(int incarnation, const CuvsCmdFrame *cmd,
                      const CuvsPageRecoveryRequest *request, CuvsPageCheckpointRef *refs,
                      uint32_t *count)
{
    int scanfd = dup(incarnation);
    DIR *scan = scanfd < 0 ? NULL : fdopendir(scanfd);
    uint32_t used = 0;
    uint32_t status = CUVS_STATUS_OK;

    if (!scan)
    {
        if (scanfd >= 0)
            close(scanfd);
        return CUVS_STATUS_ERROR;
    }
    for (;;)
    {
        struct dirent *entry;
        uint64_t nonce;
        int dir;
        CuvsPageCheckpointRef ref;

        errno = 0;
        entry = readdir(scan);
        if (!entry)
        {
            if (errno)
                status = CUVS_STATUS_ERROR;
            break;
        }
        if (!strncmp(entry->d_name, ".save-", 6))
        {
#ifdef CUVS_TEST_HOOKS
            if (cuvs_fault("CUVS_TEST_PAGE_RECONCILE_DRY_RUN"))
                continue;
#endif
            if (reap_page_checkpoint_staging(incarnation, entry->d_name))
                LOG_INFO("[page_checkpoint_reconcile] db=%u index=%u reclaimed staging %s\n",
                         cmd->db_oid, cmd->index_oid, entry->d_name);
            continue;
        }
        nonce = cuvs_page_checkpoint_name_nonce(entry->d_name);
        if (!nonce || nonce <= request->source.graph_nonce ||
            (used == CUVS_PAGE_RECOVERY_BATCH && nonce >= refs[used - 1].head.graph_nonce))
            continue;
        dir = openat(incarnation, entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (dir < 0)
            continue;
        bool matched = read_page_checkpoint_ref(dir, cmd, request, nonce, &ref);
        close(dir);
        if (!matched)
            continue;
        if (used < CUVS_PAGE_RECOVERY_BATCH)
            ++used;
        refs[used - 1] = ref;
        qsort(refs, used, sizeof(*refs), page_checkpoint_ref_cmp);
    }
    closedir(scan);
    if (status == CUVS_STATUS_OK)
        *count = used;
    return status;
}

static bool
page_checkpoint_in_use_locked(const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request,
                              uint64_t nonce)
{
    for (const PageCagraGraph *entry = g_page_graphs; entry; entry = entry->next)
        if (entry->system_identifier == request->system_identifier && entry->db_oid == cmd->db_oid &&
            entry->index_oid == cmd->index_oid && entry->index_nonce == request->index_nonce &&
            (entry->graph_nonce == nonce || entry->saved_head.graph_nonce == nonce ||
             (entry->fold_candidate && entry->fold_candidate->graph_nonce == nonce)))
            return true;
    return false;
}

/* index.hnsw.crc.tmp: a build that stopped while recording index.hnsw. */
static const char *const page_checkpoint_files[] = {"index.cagra", "index.hnsw", "index.hnsw.crc",
                                                    "index.hnsw.crc.tmp", "build.xid", "manifest"};

static bool
page_checkpoint_has_only_owned_files(int dir)
{
    int scanfd = dup(dir);
    DIR *scan = scanfd < 0 ? NULL : fdopendir(scanfd);
    bool valid = false;

    if (!scan)
    {
        if (scanfd >= 0)
            close(scanfd);
        return false;
    }
    for (;;)
    {
        struct dirent *entry;
        struct stat st;
        size_t file;

        errno = 0;
        entry = readdir(scan);
        if (!entry)
        {
            valid = errno == 0;
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        for (file = 0; file < sizeof(page_checkpoint_files) / sizeof(page_checkpoint_files[0]); ++file)
            if (!strcmp(entry->d_name, page_checkpoint_files[file]))
                break;
        if (file == sizeof(page_checkpoint_files) / sizeof(page_checkpoint_files[0]) ||
            fstatat(dir, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1)
            break;
    }
    closedir(scan);
    return valid;
}

/* LIST holds the same per-index storage gate as every checkpoint writer.
 * Within the authorized incarnation, only remove private mkdtemp directories
 * containing names and inode types the writer itself could have produced. */
static bool
reap_page_checkpoint_staging(int incarnation, const char *name)
{
    const char *suffix = name + 6;
    const char *alphabet = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    struct stat opened, named;
    bool removed = false;
    int dir;

    if (strlen(suffix) != 6 || strspn(suffix, alphabet) != 6)
        return false;
    dir = openat(incarnation, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dir < 0)
        return false;
    if (fstat(dir, &opened) != 0 || opened.st_uid != geteuid() || (opened.st_mode & 0777) != 0700 ||
        !page_checkpoint_has_only_owned_files(dir) ||
        fstatat(incarnation, name, &named, AT_SYMLINK_NOFOLLOW) != 0 ||
        opened.st_dev != named.st_dev || opened.st_ino != named.st_ino ||
        opened.st_ctim.tv_sec != named.st_ctim.tv_sec || opened.st_ctim.tv_nsec != named.st_ctim.tv_nsec)
        goto done;
    for (size_t i = 0; i < sizeof(page_checkpoint_files) / sizeof(page_checkpoint_files[0]); ++i)
        if (unlinkat(dir, page_checkpoint_files[i], 0) != 0 && errno != ENOENT)
            goto done;
    removed = fstatat(incarnation, name, &named, AT_SYMLINK_NOFOLLOW) == 0 &&
        opened.st_dev == named.st_dev && opened.st_ino == named.st_ino &&
        unlinkat(incarnation, name, AT_REMOVEDIR) == 0 && fsync(incarnation) == 0;
done:
    close(dir);
    return removed;
}

/* L1 (the storage mutex) spans candidate revalidation and unlink. The
 * relation identity and WAL decision are supplied by the connected PG worker. */
static bool
prune_page_checkpoint(int client_fd, int incarnation, const char *root, const CuvsCmdFrame *cmd,
                      const CuvsPageRecoveryRequest *request, const CuvsPageCheckpointRef *ref)
{
    char name[17];
    uint64_t nonce = ref->head.graph_nonce;
    CuvsPageCheckpointRef actual;
    struct stat named;
    bool usable, replaceable;
    int dir;

    if (!nonce || nonce == request->target.graph_nonce || ref->reserved ||
        (ref->action != CUVS_PAGE_CHECKPOINT_PRUNE_FOREIGN &&
         ref->action != CUVS_PAGE_CHECKPOINT_PRUNE_ANCESTOR))
        return false;
    snprintf(name, sizeof(name), "%016llx", (unsigned long long) nonce);
#ifdef CUVS_TEST_HOOKS
    page_overlay_test_gate("CUVS_TEST_PAGE_RECONCILE_PRUNE_FIFO");
#endif
    dir = openat(incarnation, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dir < 0)
        return false;
    bool same_ref = read_page_checkpoint_ref(dir, cmd, request, nonce, &actual) &&
        cuvs_page_checkpoint_ref_matches(ref, &actual);
#ifdef CUVS_TEST_HOOKS
    if (!same_ref && cuvs_fault("CUVS_TEST_PAGE_RECONCILE_DRY_RUN"))
        LOG_INFO("[page_checkpoint_reconcile] nonce=%016llx stale_ref=1\n", (unsigned long long) nonce);
#endif
    usable = same_ref && page_checkpoint_has_only_owned_files(dir) &&
        fstatat(incarnation, name, &named, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISDIR(named.st_mode) && (uint64_t) named.st_dev == actual.device &&
        (uint64_t) named.st_ino == actual.inode &&
        named.st_ctim.tv_sec == actual.change_sec && named.st_ctim.tv_nsec == actual.change_nsec;
    pthread_mutex_lock(&g_index_mutex);
    PageCagraGraph *current = page_reconcile_current_locked(cmd, request);
    replaceable = current && !strcmp(current->storage_root, root) &&
        !page_checkpoint_in_use_locked(cmd, request, nonce) &&
        (ref->action != CUVS_PAGE_CHECKPOINT_PRUNE_ANCESTOR ||
         cuvs_page_recovery_head_matches(&current->saved_head, &request->target));
    pthread_mutex_unlock(&g_index_mutex);
    if (!usable || !replaceable || client_gone(&client_fd))
    {
        close(dir);
        return false;
    }
#ifdef CUVS_TEST_HOOKS
    if (cuvs_fault("CUVS_TEST_PAGE_RECONCILE_DRY_RUN"))
    {
        LOG_INFO("[page_checkpoint_reconcile] db=%u index=%u nonce=%016llx action=%u dry_run=1\n",
                 cmd->db_oid, cmd->index_oid, (unsigned long long) nonce, ref->action);
        close(dir);
        return true;
    }
#endif
    for (size_t file = 0; file < sizeof(page_checkpoint_files) / sizeof(page_checkpoint_files[0]); ++file)
        if (unlinkat(dir, page_checkpoint_files[file], 0) != 0 && errno != ENOENT)
        {
            close(dir);
            return false;
        }
    usable = fstatat(incarnation, name, &named, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISDIR(named.st_mode) && (uint64_t) named.st_dev == actual.device &&
        (uint64_t) named.st_ino == actual.inode;
    close(dir);
    return usable && unlinkat(incarnation, name, AT_REMOVEDIR) == 0 && fsync(incarnation) == 0;
}

/* A validated copy may have been placed in the cache root since startup.
 * Make the replacement durable locally before reclaiming a WAL ancestor. */
static bool
sync_page_reconcile_anchor(int incarnation, const char *root, const CuvsCmdFrame *cmd,
                           const CuvsPageRecoveryRequest *request)
{
    char graph[512], artifact[512], manifest_path[512], marker[512], index_path[512];
    CuvsPageManifest manifest;
    CuvsPageCheckpointRef ref;
    char pinned[64], name[17];
    int fd = -1, dir;
    bool durable;

    if (!page_checkpoint_paths(root, cmd->db_oid, cmd->index_oid, request->index_nonce,
                               request->target.graph_nonce, graph, artifact, manifest_path) ||
        snprintf(marker, sizeof(marker), "%s/build.xid", graph) >= (int) sizeof(marker) ||
        snprintf(index_path, sizeof(index_path), "%s/%u_%u", root,
                 cmd->db_oid, cmd->index_oid) >= (int) sizeof(index_path))
        return false;
    snprintf(name, sizeof(name), "%016llx", (unsigned long long) request->target.graph_nonce);
    dir = openat(incarnation, name, O_RDONLY | O_NOFOLLOW | O_DIRECTORY);
    if (dir < 0)
        return false;
    durable = read_page_checkpoint_ref(dir, cmd, request, request->target.graph_nonce, &ref) &&
        read_page_manifest(root, cmd, request, &request->target, &manifest, &fd) &&
        !manifest.placeholder_boot && validate_page_checkpoint(fd, &manifest, pinned) && fsync(fd) == 0 &&
        sync_build_path(manifest_path, O_NOFOLLOW) == 0 && sync_build_path(marker, O_NOFOLLOW) == 0 &&
        fsync(dir) == 0 && fsync(incarnation) == 0 &&
        sync_build_path(index_path, O_DIRECTORY | O_NOFOLLOW) == 0 &&
        sync_build_path(root, O_DIRECTORY) == 0;
    if (fd >= 0)
        close(fd);
    close(dir);
    return durable;
}

static uint32_t
reconcile_page_checkpoints(int client_fd, const char *root, const CuvsCmdFrame *cmd,
                           const CuvsPageRecoveryRequest *request, CuvsPageCheckpointRef *refs,
                           uint32_t *count)
{
    uint32_t status = CUVS_STATUS_NOT_FOUND;
    int incarnation = -1;

    PageStorageScope *scope = page_storage_get(cmd->db_oid, cmd->index_oid);

    if (!scope)
        return CUVS_STATUS_ERROR;
    pthread_mutex_lock(&scope->gate);
    pthread_mutex_lock(&g_index_mutex);
    PageCagraGraph *current = page_reconcile_current_locked(cmd, request);
    bool authorized = current && !strcmp(current->storage_root, root);
    bool exact_checkpoint = authorized &&
        cuvs_page_recovery_head_matches(&current->saved_head, &request->target);
    pthread_mutex_unlock(&g_index_mutex);
    if (!authorized)
        goto done;
    if (request->operation == CUVS_PAGE_RECOVERY_LIST && exact_checkpoint)
    {
        CuvsPageManifest manifest;

        if (!read_page_manifest(root, cmd, request, &request->target, &manifest, NULL))
        {
            pthread_mutex_lock(&g_index_mutex);
            current = page_reconcile_current_locked(cmd, request);
            if (current && cuvs_page_recovery_head_matches(&current->saved_head, &request->target))
            {
                current->saved_head = (CuvsPageRecoveryHead) {0};
                current->save_retry_us = 0;
            }
            pthread_mutex_unlock(&g_index_mutex);
        }
    }
    incarnation = open_page_incarnation(root, cmd, request->index_nonce);
    if (incarnation < 0)
        goto done;
    if (request->operation == CUVS_PAGE_RECOVERY_LIST)
        status = list_page_checkpoints(incarnation, cmd, request, refs, count);
    else
    {
        bool anchor_checked = false, anchor_valid = false;

        for (uint32_t i = 0; i < request->count; ++i)
        {
            if (refs[i].action == CUVS_PAGE_CHECKPOINT_PRUNE_ANCESTOR)
            {
                if (!anchor_checked && exact_checkpoint)
                {
                    anchor_valid = sync_page_reconcile_anchor(incarnation, root, cmd, request);
                    anchor_checked = true;
                }
            }
            if (!cuvs_page_checkpoint_can_prune(refs[i].action, anchor_valid))
                continue;
            if (prune_page_checkpoint(client_fd, incarnation, root, cmd, request, &refs[i]))
                ++*count;
        }
        status = CUVS_STATUS_OK;
    }
done:
    if (incarnation >= 0)
        close(incarnation);
    pthread_mutex_unlock(&scope->gate);
    page_storage_put(scope);
    return status;
}

static PageCagraGraph *
page_recovery_lookup_locked(const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request,
                           PageCagraGraph **owner)
{
    CuvsPageOverlayRequest query = {
        .base = {.system_identifier = request->system_identifier, .index_nonce = request->index_nonce,
                 .base_nonce = request->base_nonce, .graph_nonce = request->target.graph_nonce,
                 .n_slots = request->target.n_slots, .folded = request->target.folded},
        .boot_id = request->boot_id,
    };

    return find_page_overlay_graph(cmd, &query, owner, false);
}

static bool
page_recovery_serving_locked(const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request)
{
    PageCagraGraph *owner;

    return page_recovery_lookup_locked(cmd, request, &owner) && owner->overlay.boot_id == request->boot_id;
}

static bool
page_recovery_resident_locked(const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request)
{
    PageCagraGraph *owner;
    PageCagraGraph *graph = page_recovery_lookup_locked(cmd, request, &owner);
    CuvsPageOverlayChunk *obsolete;

    if (!graph || !page_graph_use_boot_locked(owner, request->boot_id, &obsolete))
        return false;
    if (graph != owner)
        graph->fold_seen_by_pg = true;
    defer_page_overlay_release(obsolete);
    return true;
}

static int
page_recovery_device_locked(size_t needed)
{
    for (int i = 0; i < n_usable_gpus(); ++i)
    {
        int dev = usable_gpu(i);
        size_t limit = budget_eff_bytes(dev);
        size_t used = total_vram_used(dev);

        if (!g_page_recovery_active[dev] && !g_pending_build_vram[dev] &&
            needed < CUVS_ADMISSION_BYTES_SATURATED &&
            (!limit || (used < limit && needed <= limit - used)) &&
            needed <= gpu_free_vram_bytes(dev))
            return dev;
    }
    return -1;
}

/* Recovery uses the usual build reservation. Promotion and refund each
 * update the reservation, the graph charge and the active flag under L0. */
static void
page_recovery_reserve_locked(int device, size_t needed)
{
    g_page_recovery_active[device] = true;
    reserve_build_vram(needed, device);
}

static void
page_recovery_finish_claim_locked(int device, size_t needed, size_t retained)
{
    g_page_graph_bytes[device] += retained;
    release_build_vram(needed, device);
    g_page_recovery_active[device] = false;
}

/* A compaction rebuild replaces the base within an incarnation. A graph of
 * another base is an older or unpublished base of the same index. */
static bool
page_recovery_same_incarnation(const PageCagraGraph *entry, const CuvsCmdFrame *cmd,
                               const CuvsPageRecoveryRequest *request)
{
    return entry->system_identifier == request->system_identifier && entry->db_oid == cmd->db_oid &&
        entry->index_oid == cmd->index_oid && entry->index_nonce == request->index_nonce;
}

static const PageCagraGraph *
page_recovery_previous_ancestor_locked(const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request)
{
    for (const PageCagraGraph *old = g_page_ancestors; old; old = old->next)
        if (page_recovery_same_incarnation(old, cmd, request) &&
            old->overlay.boot_id && old->overlay.boot_id != request->boot_id)
            return old;
    return NULL;
}

/* A later release may run on the last pin's thread, rather than the
 * recovery connection. Keep ownership on the exact retired graph. */
static void
retire_recovery_graph_locked(PageCagraGraph *entry)
{
    entry->recovery_retire_owner = true;
    ++g_page_recovery_owners;
    if (entry->fold_candidate)
    {
        entry->fold_candidate->recovery_retire_owner = true;
        ++g_page_recovery_owners;
    }
    retire_page_graph_locked(entry, true);
    entry->search_invalidated = true;
}

/* A confirmed recovery grant belongs to the live PG boot. */
static void
retire_recovery_ancestors_locked(const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request)
{
    PageCagraGraph **link = &g_page_ancestors;

    while (*link)
    {
        PageCagraGraph *old = *link;

        if (page_recovery_same_incarnation(old, cmd, request) &&
            old->overlay.boot_id && old->overlay.boot_id != request->boot_id)
        {
            *link = old->next;
            retire_recovery_graph_locked(old);
        }
        else
            link = &old->next;
    }
}

/* A boot change alone leaves a clean exact checkpoint usable. A candidate
 * from the current PG life retains its parent until normal fold publication. */
static bool
page_recovery_supersedes(const PageCagraGraph *entry, const CuvsCmdFrame *cmd,
                         const CuvsPageRecoveryRequest *request, bool previous_boot_only)
{
    if (!page_recovery_same_incarnation(entry, cmd, request) ||
        (entry->fold_candidate && entry->fold_candidate->fold_event.boot_id == request->boot_id))
        return false;
    if (entry->placeholder_boot && entry->placeholder_boot != request->boot_id)
        return true;
    if (entry->producer_boot && entry->producer_boot != request->boot_id &&
        (entry->graph_nonce != request->target.graph_nonce ||
         entry->n_slots != request->target.n_slots || entry->folded != request->target.folded))
        return true;
    return !previous_boot_only && entry->n_slots < request->target.n_slots;
}

static bool
page_recovery_has_victim_locked(const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request,
                                bool previous_boot_only)
{
    for (const PageCagraGraph *entry = g_page_graphs; entry; entry = entry->next)
        if (page_recovery_supersedes(entry, cmd, request, previous_boot_only))
            return true;
    return false;
}

static bool
page_recovery_has_slot_locked(const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request)
{
    return g_n_indexes + g_n_page_graphs < g_max_indexes ||
        page_recovery_has_victim_locked(cmd, request, false);
}

static uint32_t
retire_page_recovery_locked(const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request,
                            bool previous_boot_only)
{
    PageCagraGraph **link = &g_page_graphs;
    uint32_t retired = 0;

    while (*link)
    {
        PageCagraGraph *entry = *link;

        if (page_recovery_supersedes(entry, cmd, request, previous_boot_only))
        {
            *link = entry->next;
            --g_n_page_graphs;
            retire_recovery_graph_locked(entry);
            ++retired;
        }
        else
            link = &entry->next;
    }
    return retired;
}

/* A trusted worker's CHECK can invalidate work still staged for an
 * earlier PG life or head. Scope fields are protected by L0. */
static void
page_storage_observe_locked(PageStorageScope *scope, const CuvsPageRecoveryRequest *request)
{
    if (scope->authority_sysid != request->system_identifier ||
        scope->authority_index_nonce != request->index_nonce ||
        scope->authority_base_nonce != request->base_nonce ||
        scope->authority_boot_id != request->boot_id ||
        !cuvs_page_recovery_head_matches(&scope->authority_target, &request->target))
    {
        scope->authority_sysid = request->system_identifier;
        scope->authority_index_nonce = request->index_nonce;
        scope->authority_base_nonce = request->base_nonce;
        scope->authority_boot_id = request->boot_id;
        scope->authority_target = request->target;
        ++scope->authority_epoch;
    }
}

static bool
page_storage_recovery_epoch_locked(PageStorageScope *scope, const CuvsPageRecoveryRequest *request,
                                   uint64_t *epoch)
{
    if (!scope->authority_boot_id)
        page_storage_observe_locked(scope, request);
    *epoch = scope->authority_epoch;
    return scope->authority_sysid == request->system_identifier &&
        scope->authority_index_nonce == request->index_nonce &&
        scope->authority_base_nonce == request->base_nonce &&
        scope->authority_boot_id == request->boot_id &&
        cuvs_page_recovery_head_matches(&scope->authority_target, &request->target);
}

static bool
page_recovery_grant(int client_fd, const CuvsCmdFrame *cmd, const CuvsPageRecoveryRequest *request,
                    const CuvsPageRecoveryAuthority *authority)
{
    CuvsPageRecoveryOffer offer = {
        .db_oid = cmd->db_oid, .index_oid = cmd->index_oid,
        .system_identifier = request->system_identifier, .boot_id = request->boot_id,
        .index_nonce = request->index_nonce, .base_nonce = request->base_nonce,
        .target = request->target, .source = request->source, .authority = *authority,
    };
    CuvsPageRecoveryOffer reply;
    CuvsReplyHeader ready = {.status = CUVS_STATUS_OK, .n_results = 1};
    uint64_t deadline = admission_mono_us() + UINT64_C(5000000);

    (void) pthread_once(&g_page_daemon_once, initialize_page_daemon_id);
    offer.daemon_id = g_page_daemon_id;
    if (!offer.daemon_id ||
        shm_key_random((unsigned char *) &offer.challenge, sizeof(offer.challenge)) != 0 ||
        !offer.challenge)
        return false;
    return extra_search_io(client_fd, &ready, sizeof(ready), true, deadline) == CUVS_STATUS_OK &&
        extra_search_io(client_fd, &offer, sizeof(offer), true, deadline) == CUVS_STATUS_OK &&
        extra_search_io(client_fd, &reply, sizeof(reply), false, deadline) == CUVS_STATUS_OK &&
        memcmp(&offer, &reply, sizeof(offer)) == 0;
}

static void
handle_page_recovery_retire(int client_fd, const CuvsCmdFrame *cmd,
                            const CuvsPageRecoveryRequest *request,
                            const CuvsPageRecoveryAuthority *authority)
{
    PageStorageScope *scope = page_storage_get(cmd->db_oid, cmd->index_oid);
    CuvsReplyHeader reply = {.status = CUVS_STATUS_NOT_FOUND};
    uint64_t epoch, deadline;
    uint32_t retired = 0;

    if (!scope)
    {
        send_all(client_fd, &reply, sizeof(reply));
        return;
    }
    pthread_mutex_lock(&scope->gate);
    pthread_mutex_lock(&g_index_mutex);
    bool current = !g_shutdown && !client_gone(&client_fd) &&
        page_storage_recovery_epoch_locked(scope, request, &epoch);
    bool needs_grant = current && !page_recovery_serving_locked(cmd, request) &&
        (page_recovery_has_victim_locked(cmd, request, true) ||
         page_recovery_previous_ancestor_locked(cmd, request));
    pthread_mutex_unlock(&g_index_mutex);

    if (current && !needs_grant)
        reply.status = CUVS_STATUS_OK;
    if (needs_grant)
    {
        deadline = admission_mono_us() + UINT64_C(5000000);
        if (page_recovery_grant(client_fd, cmd, request, authority))
        {
            pthread_mutex_lock(&g_index_mutex);
            if (!g_shutdown && admission_mono_us() < deadline && !client_gone(&client_fd) &&
                scope->authority_epoch == epoch)
            {
                if (!page_recovery_serving_locked(cmd, request))
                {
                    retired = retire_page_recovery_locked(cmd, request, true);
                    retire_recovery_ancestors_locked(cmd, request);
                }
                reply.status = CUVS_STATUS_OK;
            }
            pthread_mutex_unlock(&g_index_mutex);
        }
    }
    /* Release PG's FCL before destructors. A later INSTALL takes this same
     * gate, so admission sees the true charge after any unpinned frees. */
    (void) send_all(client_fd, &reply, sizeof(reply));
    release_retired_fold_graphs();
    release_retired_page_overlays();
    pthread_mutex_unlock(&scope->gate);
    page_storage_put(scope);
    if (retired)
        LOG_INFO("[page_recovery_retire] db=%u index=%u retired=%u\n", cmd->db_oid, cmd->index_oid, retired);
}

static uint32_t
install_page_recovery(int client_fd, const CuvsCmdFrame *cmd, const char *root,
                      const CuvsPageRecoveryRequest *request, const CuvsPageRecoveryAuthority *authority, int fd)
{
    const bool restore = request->source.graph_nonce != 0;
    const uint64_t graph_rows = restore ? request->source.n_slots : request->target.n_slots;
    const uint64_t input_rows = restore ? request->target.n_slots - graph_rows : graph_rows;
    const size_t row_bytes = (size_t) cmd->dim * sizeof(float);
    size_t final = estimate_vram_bytes(graph_rows, cmd->dim, cmd->graph_degree);
    /* ADR-091: one kNN choice for admission and the build call. */
    const uint32_t knn_algo = cagra_resolve_auto_knn(cmd->build_algo, (int64_t) graph_rows,
                                                     (int) cmd->dim,
                                                     (int) cmd->intermediate_graph_degree, final);
    size_t needed = restore ? final
                            : admission_needed_bytes(final, (int64_t) graph_rows, (int) cmd->dim,
                                                     knn_algo);
    CuvsPageManifest manifest;
    char artifact[64];
    CuvsPageOverlayChunk *proxy = NULL;
    CuvsCagraIndex handle = NULL;
    PageCagraGraph *entry = NULL;
    void *rows = MAP_FAILED;
    int device, artifact_fd = -1;
    PageHnswFile hnsw_file = {{0}};
    uint64_t authority_epoch;
    uint32_t status = CUVS_STATUS_ERROR;
    bool registered = false, owns_gpu = false;
    PageStorageScope *scope = NULL;

    if ((restore && !cuvs_page_recovery_lineage(&request->source, &request->target)) ||
        (!restore && !request->build_xid) ||
        (restore && input_rows > CUVS_PAGE_OVERLAY_MAX) ||
        request->placeholder_rows > input_rows ||
        (!!input_rows != (fd >= 0)) || input_rows > SIZE_MAX / row_bytes)
        return status;
    size_t bytes = (size_t) input_rows * row_bytes;
    if (fd >= 0)
    {
        struct stat st;

        if (!shm_check_peer_owner(fd, g_peer_uid) || fstat(fd, &st) != 0 ||
            !S_ISREG(st.st_mode) || (uint64_t) st.st_size != bytes)
            return status;
        rows = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);
        if (rows == MAP_FAILED)
            return status;
    }
    scope = page_storage_get(cmd->db_oid, cmd->index_oid);
    if (!scope)
        goto done;
    pthread_mutex_lock(&scope->gate);
    pthread_mutex_lock(&g_index_mutex);
    bool same_authority = page_storage_recovery_epoch_locked(scope, request, &authority_epoch);
    pthread_mutex_unlock(&g_index_mutex);
    if (!same_authority)
        goto done;
    if (restore)
    {
        if (!read_page_manifest(root, cmd, request, &request->source, &manifest, &artifact_fd) ||
            !validate_page_checkpoint(artifact_fd, &manifest, artifact))
        {
            status = CUVS_STATUS_NOT_FOUND;
            goto done;
        }
        final = estimate_vram_bytes(graph_rows, cmd->dim, manifest.graph_degree);
        needed = final;
        /* A restored base head keeps the hnswlib file its build wrote. */
        if (!input_rows && request->source.folded == 0 &&
            request->source.graph_nonce == request->base_nonce)
        {
            char graph[512], unused_artifact[512], unused_manifest[512];

            if (page_checkpoint_paths(root, cmd->db_oid, cmd->index_oid, request->index_nonce,
                                      request->source.graph_nonce, graph, unused_artifact,
                                      unused_manifest))
                (void) page_hnsw_file_load(graph, &hnsw_file);
        }
        if (input_rows)
        {
            status = cuvs_page_overlay_alloc(&g_page_overlay_budget, &(CuvsPageOverlayRequest) {0},
                                             bytes, &proxy);
            if (status != CUVS_STATUS_OK)
                goto done;
            memcpy(proxy->marks, rows, bytes);
        }
    }
    entry = calloc(1, sizeof(*entry));
    if (!entry)
    {
        status = CUVS_STATUS_ERROR;
        goto done;
    }

    pthread_mutex_lock(&g_index_mutex);
    if (g_shutdown || scope->authority_epoch != authority_epoch || client_gone(&client_fd))
    {
        pthread_mutex_unlock(&g_index_mutex);
        status = CUVS_STATUS_ERROR;
        goto done;
    }
    if (page_recovery_serving_locked(cmd, request))
    {
        pthread_mutex_unlock(&g_index_mutex);
        status = CUVS_STATUS_OK;
        goto done;
    }
    device = page_recovery_device_locked(needed);
    if (device < 0 || !page_recovery_has_slot_locked(cmd, request))
    {
        {
            /* Searches answer from the heap meanwhile; say why, once a
             * minute per index rather than on every recovery sweep.
             * g_index_mutex guards the remembered index. */
            static uint32_t last_db, last_index;
            static time_t last_at;
            time_t now = time(NULL);

            if (last_db != cmd->db_oid || last_index != cmd->index_oid || now - last_at >= 60)
            {
                LOG_INFO("[page_recovery_defer] db=%u index=%u no_capacity=1 needed=%zu\n",
                         cmd->db_oid, cmd->index_oid, needed);
                last_db = cmd->db_oid;
                last_index = cmd->index_oid;
                last_at = now;
            }
        }
        pthread_mutex_unlock(&g_index_mutex);
        status = CUVS_STATUS_OOM_FALLBACK;
        goto done;
    }
    page_recovery_reserve_locked(device, needed);
    ++g_page_recovery_owners;
    owns_gpu = true;
    pthread_mutex_unlock(&g_index_mutex);

    if (restore)
        handle = cuvs_cagra_deserialize(artifact, cmd->dim, device);
    else
        handle = cuvs_cagra_build(rows, graph_rows, cmd->dim, cmd->metric,
                                  cmd->graph_degree, cmd->intermediate_graph_degree,
                                  knn_algo, device, CUVS_LW_OVERFLOW_ERROR, NULL);

    CuvsCagraFoldShape shape;
    bool usable = handle && cuvs_cagra_fold_shape(handle, &shape) == 0 &&
        shape.rows == graph_rows && shape.dim == cmd->dim &&
        (!restore || shape.degree == manifest.graph_degree);
#ifdef CUVS_TEST_HOOKS
    if (usable && proxy)
        page_overlay_test_gate("CUVS_TEST_PAGE_RECOVERY_INSTALL_FIFO");
#endif
    uint64_t grant_deadline = admission_mono_us() + UINT64_C(5000000);
    bool granted = usable && !g_shutdown && page_recovery_grant(client_fd, cmd, request, authority);
    status = !usable && restore ? CUVS_STATUS_NOT_FOUND : CUVS_STATUS_ERROR;
    pthread_mutex_lock(&g_index_mutex);
    if (granted && !g_shutdown && admission_mono_us() < grant_deadline && !client_gone(&client_fd) &&
        authority_epoch == scope->authority_epoch)
    {
        if (page_recovery_serving_locked(cmd, request))
            status = CUVS_STATUS_OK;
        else if (page_recovery_has_slot_locked(cmd, request))
        {
            retire_page_recovery_locked(cmd, request, false);
            *entry = (PageCagraGraph) {
                .system_identifier = request->system_identifier,
                .db_oid = cmd->db_oid, .index_oid = cmd->index_oid,
                .index_nonce = request->index_nonce, .base_nonce = request->base_nonce,
                .graph_nonce = request->target.graph_nonce, .n_slots = request->target.n_slots,
                .folded = request->target.folded,
                .build_xid = restore ? manifest.build_xid : request->build_xid,
                .dim = cmd->dim, .metric = cmd->metric, .gpu = device,
                .handle = handle, .bytes = final,
                .boundary = {.graph_rows = graph_rows}, .proxy_rows = proxy,
                .producer_boot = request->boot_id,
                .placeholder_boot = request->placeholder_rows ? request->boot_id :
                    restore ? manifest.placeholder_boot : 0,
                .recovery_placeholders = request->placeholder_rows > 0 ||
                    (restore && (manifest.flags & CUVS_PAGE_MANIFEST_RECOVERY_PLACEHOLDERS)),
                .proxy_placeholders_only = proxy && request->placeholder_rows > 0 &&
                    !(manifest.flags & CUVS_PAGE_MANIFEST_RECOVERY_PLACEHOLDERS),
                .recovery_physical_dead = authority->physical_dead_slots +
                    (restore ? manifest.physical_dead_slots : 0),
                .saved_head = request->source, .saved_at_us = admission_mono_us(),
                .loaded_at = time(NULL), .registered_order = ++g_page_access,
                .next = g_page_graphs,
            };
            strcpy(entry->storage_root, root);
            entry->hnsw_file = hnsw_file;
            (void) cuvs_page_overlay_start_boot(&entry->overlay, request->boot_id, entry->folded);
            g_page_graphs = entry;
            ++g_n_page_graphs;
            entry = NULL;
            proxy = NULL;
            handle = NULL;
            registered = true;
            status = CUVS_STATUS_OK;
            /* Reserve-to-resident is one L0 transition. An abandoned
             * handle keeps its reservation until destruction instead. */
            page_recovery_finish_claim_locked(device, needed, final);
        }
    }
    pthread_mutex_unlock(&g_index_mutex);
    if (handle)
        cuvs_cagra_free(handle, device);
    if (!registered)
    {
        pthread_mutex_lock(&g_index_mutex);
        page_recovery_finish_claim_locked(device, needed, 0);
        pthread_mutex_unlock(&g_index_mutex);
    }
done:
    if (registered)
        LOG_INFO("[page_recovery] db=%u index=%u nonce=%016llx mode=%s graph_rows=%llu slots=%llu placeholders=%u\n",
                 cmd->db_oid, cmd->index_oid, (unsigned long long) request->target.graph_nonce,
                 !restore ? "hydrate" : input_rows ? "proxy" : "checkpoint",
                 (unsigned long long) graph_rows, (unsigned long long) request->target.n_slots,
                 request->placeholder_rows > 0 ||
                 (restore && (manifest.flags & CUVS_PAGE_MANIFEST_RECOVERY_PLACEHOLDERS)) ? 1U : 0U);
    if (artifact_fd >= 0)
        close(artifact_fd);
    if (scope)
    {
        pthread_mutex_unlock(&scope->gate);
        page_storage_put(scope);
    }
    if (rows != MAP_FAILED)
        munmap(rows, bytes);
    free(entry);
    cuvs_page_overlay_release(proxy);
    release_retired_page_overlays();
    if (owns_gpu)
    {
        pthread_mutex_lock(&g_index_mutex);
        --g_page_recovery_owners;
        pthread_mutex_unlock(&g_index_mutex);
    }
    return status;
}

static void
handle_page_sweep(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageSweepRequest request;
    CuvsReplyHeader reply = {.status = CUVS_STATUS_ERROR};
    PageSweepState *state = NULL;
    uint64_t now = admission_mono_us();

    if (recv_all(client_fd, &request, sizeof(request)) != 0 || request.length != sizeof(request) ||
        !cmd->db_oid || !request.system_identifier || !request.boot_id ||
        (request.operation != CUVS_PAGE_SWEEP_QUERY && request.operation != CUVS_PAGE_SWEEP_DONE))
    {
        (void) send_all(client_fd, &reply, sizeof(reply));
        return;
    }
    pthread_mutex_lock(&g_index_mutex);
    for (state = g_page_sweeps; state; state = state->next)
        if (state->system_identifier == request.system_identifier && state->db_oid == cmd->db_oid)
            break;
    if (request.operation == CUVS_PAGE_SWEEP_QUERY)
    {
        bool work;

        if (!state && (state = calloc(1, sizeof(*state))) != NULL)
        {
            /* Start from this daemon's random ID, so a worker granted a
             * generation by an earlier daemon cannot report this one quiet. */
            (void) pthread_once(&g_page_daemon_once, initialize_page_daemon_id);
            state->generation = g_page_daemon_id;
            state->system_identifier = request.system_identifier;
            state->db_oid = cmd->db_oid;
            state->next = g_page_sweeps;
            g_page_sweeps = state;
        }
        if (state && state->boot_id != request.boot_id)
        {
            state->boot_id = request.boot_id;
            ++state->generation;
            state->quiet = false;
        }
        /* Routine work on resident graphs (a due reconciliation, a fold
         * PostgreSQL may have committed, a build no check adopted yet) waits
         * for the periodic sweep, so graphs whose timers fall apart do not
         * add sweeps. */
        work = !state || !state->quiet || now >= state->quiet_until_us || g_page_sweep_untracked;
        for (const PageSweepMissing *missing = g_page_sweep_missing; missing && !work; missing = missing->next)
            work = missing->system_identifier == request.system_identifier &&
                missing->db_oid == cmd->db_oid && now >= missing->quiet_until_us;
        request.generation = state ? state->generation : 0;
        reply.status = CUVS_STATUS_OK;
        reply.n_results = work ? 1 : 0;
    }
    else if (state && state->boot_id == request.boot_id && state->generation == request.generation)
    {
        /* The sweep checked every index PostgreSQL could see. What it could
         * not settle (an old incarnation, an index not committed yet, already
         * dropped or unlogged) waits before it asks for another sweep. */
        for (PageSweepMissing *missing = g_page_sweep_missing; missing; missing = missing->next)
            if (missing->system_identifier == request.system_identifier &&
                missing->db_oid == cmd->db_oid && now >= missing->quiet_until_us)
                missing->quiet_until_us = now + PAGE_SWEEP_QUIET_US;
        if (!state->quiet)
            LOG_INFO("[page_sweep] db=%u quiet generation=%llu mono_us=%llu\n", cmd->db_oid,
                     (unsigned long long) state->generation, (unsigned long long) now);
        state->quiet = true;
        state->quiet_until_us = now + PAGE_SWEEP_QUIET_US;
        reply.status = CUVS_STATUS_OK;
    }
    else
        reply.status = CUVS_STATUS_NOT_FOUND;
    pthread_mutex_unlock(&g_index_mutex);
    if (send_all(client_fd, &reply, sizeof(reply)) == 0 && reply.status == CUVS_STATUS_OK &&
        request.operation == CUVS_PAGE_SWEEP_QUERY)
        (void) send_all(client_fd, &request.generation, sizeof(request.generation));
}

static void
handle_page_recovery(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageRecoveryRequest request;
    CuvsPageRecoveryHead found = {0};
    CuvsPageRecoveryAuthority authority;
    CuvsPageCheckpointRef refs[CUVS_PAGE_RECOVERY_BATCH];
    CuvsReplyHeader reply = {.status = CUVS_STATUS_ERROR};
    char requested[CUVS_PAGE_INDEX_DIR_SIZE], root[CUVS_PAGE_INDEX_DIR_SIZE];
    int rows_fd = -1;

    if (recv_all(client_fd, &request, sizeof(request)) != 0 ||
        cuvs_fd_recv(client_fd, requested, sizeof(requested), &rows_fd) != 0)
        goto done;
    if (request.length != sizeof(request) ||
        !cmd->db_oid || !cmd->index_oid || !cmd->dim || cmd->dim > INT16_MAX ||
        cmd->metric > CUVS_METRIC_IP || cmd->graph_degree < 8 || cmd->graph_degree > 512 ||
        cmd->intermediate_graph_degree < cmd->graph_degree || cmd->intermediate_graph_degree > 1024 ||
        cmd->build_algo > CUVS_CAGRA_BUILD_NN_DESCENT || !request.system_identifier || !request.index_nonce ||
        !request.base_nonce || !request.boot_id || request.target.n_slots > INT32_MAX ||
        !cuvs_page_recovery_lineage(&request.target, &request.target) ||
        request.count > CUVS_PAGE_RECOVERY_BATCH ||
        (request.count && request.operation != CUVS_PAGE_RECOVERY_FIND &&
         request.operation != CUVS_PAGE_RECOVERY_PRUNE) ||
        request.operation == CUVS_PAGE_RECOVERY_INSTALL ||
        (request.operation != CUVS_PAGE_RECOVERY_INSTALL_AUTHORIZED && (rows_fd >= 0 || request.placeholder_rows)))
        goto done;

    if (request.operation == CUVS_PAGE_RECOVERY_CHECK)
    {
        PageStorageScope *scope = page_storage_get(cmd->db_oid, cmd->index_oid);

        pthread_mutex_lock(&g_index_mutex);
        if (scope)
            page_storage_observe_locked(scope, &request);
        reply.status = page_recovery_resident_locked(cmd, &request) ?
            CUVS_STATUS_OK : CUVS_STATUS_NOT_FOUND;
        /* This incarnation is committed and the sweep sees it, so its result
         * decides. A missing graph counts as lost until a later check finds
         * it resident: the database may already be quiet, and the recovery
         * after this check can still fail. */
        if (reply.status == CUVS_STATUS_OK)
            page_sweep_found_locked(request.system_identifier, cmd->db_oid, cmd->index_oid,
                                    request.index_nonce);
        else
            page_sweep_lost_locked(request.system_identifier, cmd->db_oid, cmd->index_oid,
                                   request.index_nonce);
        if (reply.status == CUVS_STATUS_OK)
        {
            PageCagraGraph *entry = page_reconcile_current_locked(cmd, &request);
            uint64_t now = admission_mono_us();

            if (entry && now >= entry->reconcile_after_us)
            {
                entry->reconcile_after_us = now + PAGE_CHECKPOINT_INTERVAL_US;
                reply.n_results = 1;
            }
        }
        pthread_mutex_unlock(&g_index_mutex);
        page_storage_put(scope);
        release_retired_page_overlays();
        goto done;
    }
    if (request.operation == CUVS_PAGE_RECOVERY_INSTALL_AUTHORIZED ||
        request.operation == CUVS_PAGE_RECOVERY_RETIRE_AUTHORIZED)
    {
        if (recv_all(client_fd, &authority, sizeof(authority)) != 0 ||
            !authority.wal_lsn || !authority.tablespace_oid || authority.database_oid != cmd->db_oid ||
            !authority.rel_number || authority.physical_dead_slots > request.placeholder_rows)
            goto done;
        if (request.operation == CUVS_PAGE_RECOVERY_RETIRE_AUTHORIZED)
        {
            if (request.source.graph_nonce || request.source.n_slots || request.source.folded)
                goto done;
            handle_page_recovery_retire(client_fd, cmd, &request, &authority);
            return;
        }
    }
    if (!resolve_page_root(requested, root))
    {
        /* A missing cache root need not prevent recovery in memory. */
        if (request.operation != CUVS_PAGE_RECOVERY_INSTALL_AUTHORIZED || request.source.graph_nonce)
        {
            reply.status = CUVS_STATUS_NOT_FOUND;
            goto done;
        }
        if (!memchr(requested, '\0', sizeof(requested)))
            goto done;
        strcpy(root, requested);
    }
    if (request.operation == CUVS_PAGE_RECOVERY_LIST ||
        request.operation == CUVS_PAGE_RECOVERY_PRUNE)
    {
        if (request.operation == CUVS_PAGE_RECOVERY_PRUNE &&
            (!request.count || recv_all(client_fd, refs, request.count * sizeof(*refs)) != 0))
            goto done;
        reply.status = reconcile_page_checkpoints(client_fd, root, cmd, &request, refs, &reply.n_results);
        goto done;
    }
    if (request.operation == CUVS_PAGE_RECOVERY_FIND)
    {
        CuvsPageRecoveryHead lineage[CUVS_PAGE_RECOVERY_BATCH];

        if (!request.count || recv_all(client_fd, lineage, request.count * sizeof(*lineage)) != 0)
            goto done;
        reply.status = CUVS_STATUS_NOT_FOUND;
        PageStorageScope *scope = page_storage_get(cmd->db_oid, cmd->index_oid);

        if (!scope)
            goto done;
        pthread_mutex_lock(&scope->gate);
        for (uint32_t i = request.count; i > 0; --i)
        {
            CuvsPageManifest manifest;
            const CuvsPageRecoveryHead *candidate = &lineage[i - 1];

            if (cuvs_page_recovery_lineage(candidate, &request.target) &&
                request.target.n_slots - candidate->n_slots <= CUVS_PAGE_OVERLAY_MAX &&
                read_page_manifest(root, cmd, &request, candidate, &manifest, NULL))
            {
                found = *candidate;
                reply.n_results = 1;
                reply.status = CUVS_STATUS_OK;
                break;
            }
        }
        pthread_mutex_unlock(&scope->gate);
        page_storage_put(scope);
    }
    else if (request.operation == CUVS_PAGE_RECOVERY_INSTALL_AUTHORIZED)
        reply.status = install_page_recovery(client_fd, cmd, root, &request, &authority, rows_fd);

done:
    if (rows_fd >= 0)
        close(rows_fd);
    if (send_all(client_fd, &reply, sizeof(reply)) == 0 && reply.status == CUVS_STATUS_OK)
    {
        if (found.graph_nonce)
            (void) send_all(client_fd, &found, sizeof(found));
        else if (request.operation == CUVS_PAGE_RECOVERY_LIST && reply.n_results)
            (void) send_all(client_fd, refs, reply.n_results * sizeof(*refs));
    }
}

/* Under L0. The graph a rebuild reads must be the exact head PG named,
 * with every slot a graph row. Recovery placeholders and proxy rows have
 * no trustworthy vector to keep. */
static PageCagraGraph *
page_rebuild_source_locked(const CuvsCmdFrame *cmd, const CuvsPageRebuildRequest *request)
{
    CuvsPageSearchRequest head = {
        .system_identifier = request->system_identifier, .index_nonce = request->index_nonce,
        .base_nonce = request->base_nonce, .graph_nonce = request->graph_nonce,
        .n_slots = request->n_slots, .folded = request->folded,
    };
    PageCagraGraph *entry = find_page_graph(cmd, &head);

    if (!entry || !entry->handle || entry->fold_retired || entry->dim != cmd->dim ||
        entry->metric != cmd->metric || entry->proxy_rows || entry->recovery_placeholders ||
        entry->boundary.graph_rows != entry->n_slots ||
        (entry->placeholder_boot && entry->placeholder_boot != request->boot_id))
        return NULL;
    return entry;
}

/*
 * Compaction rebuild of a page-format graph (pg_cuvs_compact, VACUUM). The
 * kept rows of the resident graph are rebuilt at the requested width, in
 * slot order, as legacy COMPACT does with cuvs_cagra_compact. Admission is
 * the fold rule: no eviction, the build reservation covers the new graph
 * while the source stays resident. The new graph is registered and
 * checkpointed under its own base nonce before the reply. PG names it only
 * after publishing the new base, and REBUILD_RESULT retires the old graphs.
 */
static void
handle_page_rebuild(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageRebuildRequest request;
    CuvsPageRebuildReply out = {0};
    CuvsReplyHeader reply = {.status = CUVS_STATUS_ERROR};
    CuvsAdmissionFields rejected;
    PageGraphFoldRef source = {0};
    PageCagraGraph *entry, *rebuilt = NULL;
    CuvsCagraIndex handle = NULL;
    uint32_t *keep = NULL;
    size_t words, final = 0, needed = 0;
    uint64_t kept = 0, nonce = 0;
    uint32_t width = 0, degree;
    char requested[CUVS_PAGE_INDEX_DIR_SIZE], root[CUVS_PAGE_INDEX_DIR_SIZE];
    int device = -1, retry = 0;
    bool reserved = false, persisted = false;

    if (recv_all(client_fd, &request, sizeof(request)) != 0 || request.length != sizeof(request) ||
        request.flags || !cmd->db_oid || !cmd->index_oid || !cmd->dim || cmd->dim > INT16_MAX ||
        cmd->metric > CUVS_METRIC_IP || cmd->graph_degree > 512 ||
        cmd->intermediate_graph_degree > 1024 || !request.system_identifier ||
        !request.boot_id || !request.index_nonce || !request.base_nonce || !request.graph_nonce ||
        !request.build_xid || request.n_slots < 2 || request.n_slots > INT32_MAX ||
        request.live_slots > request.n_slots || request.folded > request.n_slots)
    {
        (void) send_all(client_fd, &reply, sizeof(reply));
        return;
    }
    words = (size_t) ((request.n_slots + 31) / 32);
    keep = malloc(words * sizeof(*keep));
    if (!keep || recv_all(client_fd, keep, words * sizeof(*keep)) != 0)
        goto done;
    if (request.n_slots % 32 && (keep[words - 1] >> (request.n_slots % 32)))
        goto done;
    for (size_t i = 0; i < words; ++i)
        kept += (uint64_t) __builtin_popcount(keep[i]);
    if (kept != request.live_slots)
        goto done;
    (void) pthread_once(&g_page_daemon_once, initialize_page_daemon_id);

    pthread_mutex_lock(&g_index_mutex);
    entry = page_rebuild_source_locked(cmd, &request);
    while (entry && g_fold_active[entry->gpu])
    {
        if (!page_fold_wait_locked(entry->gpu, client_fd, cmd, "REBUILD"))
        {
            pthread_mutex_unlock(&g_index_mutex);
            goto done;
        }
        entry = page_rebuild_source_locked(cmd, &request);
    }
    reply.status = CUVS_STATUS_NOT_FOUND;
    if (!entry)
    {
        pthread_mutex_unlock(&g_index_mutex);
        goto done;
    }
    device = entry->gpu;
    width = (uint32_t) cuvs_cagra_graph_degree(entry->handle);
    degree = cmd->graph_degree ? cmd->graph_degree : width;
    /* cuVS builds a graph narrower than the row count. Such a graph already
     * has the widest width this row count allows. */
    if (kept == request.n_slots &&
        (degree == width || (width < degree && (uint64_t) width + 1 >= kept)))
    {
        pthread_mutex_unlock(&g_index_mutex);
        out.width_before = out.width_after = width;
        reply.status = CUVS_STATUS_OK;
        goto done;
    }
    reply.status = CUVS_STATUS_OOM_FALLBACK;
    if (kept < 2)
    {
        pthread_mutex_unlock(&g_index_mutex);
        reply.status = CUVS_STATUS_NOT_FOUND;
        goto done;
    }
    final = estimate_vram_bytes((int64_t) kept, (int) cmd->dim, (int) degree);
    /* cuvs_cagra_compact leaves the kNN choice to cuVS: admit as auto. */
    needed = admission_needed_bytes(final, (int64_t) kept, (int) cmd->dim, CUVS_CAGRA_BUILD_AUTO);
    size_t limit = budget_eff_bytes(device);
    size_t used = total_vram_used(device);

    if ((limit && (used >= limit || needed > limit - used)) || needed > gpu_free_vram_bytes(device) ||
        g_n_indexes + g_n_page_graphs >= g_max_indexes ||
        physical_build_check(device, "COMPACT", cmd, &rejected) ||
        !page_graph_fold_pin_locked(entry, &source))
    {
        pthread_mutex_unlock(&g_index_mutex);
        LOG_INFO("[page_rebuild] db=%u index=%u gpu=%d deferred needed=%zu used=%zu limit=%zu\n",
                 cmd->db_oid, cmd->index_oid, device, needed, used, limit);
        goto done;
    }
    reserve_build_vram(needed, device);
    reserved = true;
    memcpy(requested, entry->storage_root, sizeof(requested));
    pthread_mutex_unlock(&g_index_mutex);

    LOG_INFO("[page_rebuild_begin] db=%u index=%u gpu=%d slots=%llu kept=%llu width=%u degree=%u\n",
             cmd->db_oid, cmd->index_oid, device, (unsigned long long) request.n_slots,
             (unsigned long long) kept, width, degree);
    handle = cuvs_cagra_compact(source.entry->handle, keep, (int64_t) request.n_slots, cmd->metric,
                                (int) cmd->graph_degree, (int) cmd->intermediate_graph_degree,
                                device, &retry);
    reply.status = CUVS_STATUS_BUILD_FAILED;
    CuvsCagraFoldShape shape = {0};

    if (!handle || cuvs_cagra_fold_shape(handle, &shape) != 0 || shape.rows != kept ||
        shape.dim != cmd->dim)
        goto done;
    do {
        if (shm_key_random((unsigned char *) &nonce, sizeof(nonce)) != 0)
            goto done;
    } while (!nonce || nonce == request.graph_nonce || nonce == request.base_nonce);

    /* Like CREATE INDEX, make the new base recoverable before PG can
     * publish it. A failed save only leaves a later restart to rehydrate. */
    if (requested[0] && resolve_page_root(requested, root))
    {
        PageStorageScope *scope = page_storage_get(cmd->db_oid, cmd->index_oid);
        CuvsPageManifest manifest = {
            .system_identifier = request.system_identifier, .index_nonce = request.index_nonce,
            .base_nonce = nonce, .build_xid = request.build_xid,
            .head = {.graph_nonce = nonce, .n_slots = kept},
            .db_oid = cmd->db_oid, .index_oid = cmd->index_oid, .dim = cmd->dim, .metric = cmd->metric,
        };

        if (scope)
        {
            pthread_mutex_lock(&scope->gate);
            persisted = persist_page_checkpoint(cmd, root, handle, device, &manifest, false) == 0;
            pthread_mutex_unlock(&scope->gate);
            page_storage_put(scope);
        }
        if (!persisted)
            LOG_WARN("[page_rebuild] db=%u index=%u could not checkpoint graph %016llx\n",
                     cmd->db_oid, cmd->index_oid, (unsigned long long) nonce);
    }

    rebuilt = calloc(1, sizeof(*rebuilt));
    pthread_mutex_lock(&g_index_mutex);
    release_build_vram(needed, device);
    reserved = false;
    if (!rebuilt || source.entry->fold_retired || g_n_indexes + g_n_page_graphs >= g_max_indexes)
    {
        pthread_mutex_unlock(&g_index_mutex);
        reply.status = CUVS_STATUS_NOT_FOUND;
        goto done;
    }
    *rebuilt = (PageCagraGraph) {
        .system_identifier = request.system_identifier,
        .db_oid = cmd->db_oid, .index_oid = cmd->index_oid,
        .index_nonce = request.index_nonce, .base_nonce = nonce, .graph_nonce = nonce,
        .n_slots = kept, .build_xid = request.build_xid,
        .dim = cmd->dim, .metric = cmd->metric, .gpu = device, .handle = handle,
        .bytes = estimate_vram_bytes((int64_t) kept, (int) cmd->dim, (int) shape.degree),
        .boundary = {.graph_rows = kept}, .producer_boot = request.boot_id,
        .saved_head = {.graph_nonce = persisted ? nonce : 0, .n_slots = persisted ? kept : 0},
        .saved_at_us = admission_mono_us(), .loaded_at = time(NULL),
        .registered_order = ++g_page_access, .next = g_page_graphs,
    };
    memcpy(rebuilt->storage_root, source.entry->storage_root, sizeof(rebuilt->storage_root));
    (void) cuvs_page_overlay_start_boot(&rebuilt->overlay, request.boot_id, 0);
    g_page_graphs = rebuilt;
    ++g_n_page_graphs;
    g_page_graph_bytes[device] += rebuilt->bytes;
    pthread_mutex_unlock(&g_index_mutex);
    rebuilt = NULL;
    handle = NULL;
    out = (CuvsPageRebuildReply) {
        .graph_nonce = nonce, .n_slots = kept, .width_before = width,
        .width_after = (uint32_t) shape.degree,
    };
    reply.status = CUVS_STATUS_OK;
    LOG_INFO("[page_rebuild] db=%u index=%u gpu=%d nonce=%016llx parent=%016llx slots=%llu kept=%llu"
             " width=%u->%llu checkpoint=%d ivfpq_retry=%d\n",
             cmd->db_oid, cmd->index_oid, device, (unsigned long long) nonce,
             (unsigned long long) request.graph_nonce, (unsigned long long) request.n_slots,
             (unsigned long long) kept, width, (unsigned long long) shape.degree, persisted, retry);

done:
    if (reserved)
    {
        pthread_mutex_lock(&g_index_mutex);
        release_build_vram(needed, device);
        pthread_mutex_unlock(&g_index_mutex);
    }
    if (handle)
        cuvs_cagra_free(handle, device);
    free(rebuilt);
    page_graph_fold_unpin(&source);
    free(keep);
    if (send_all(client_fd, &reply, sizeof(reply)) == 0 && reply.status == CUVS_STATUS_OK)
        (void) send_all(client_fd, &out, sizeof(out));
    release_retired_page_overlays();
}

/* PG published the rebuilt base, or discarded it. Old graphs leave through
 * the retirement path, which releases their BF copies and overlays after
 * the last pinned search. */
static void
handle_page_rebuild_result(int client_fd, const CuvsCmdFrame *cmd)
{
    CuvsPageRebuildResult result = {0};
    CuvsReplyHeader reply = {.status = CUVS_STATUS_ERROR};
    uint32_t retired = 0;

    if (recv_all(client_fd, &result, sizeof(result)) == 0 && result.length == sizeof(result) &&
        !result.reserved && cmd->db_oid && cmd->index_oid && result.system_identifier &&
        result.index_nonce && result.graph_nonce && result.parent_base_nonce &&
        result.parent_base_nonce != result.graph_nonce)
    {
        pthread_mutex_lock(&g_index_mutex);
        /* After publication no PG request can name the replaced base, even
         * if the new graph was evicted meanwhile. A delayed result for an
         * earlier rebuild names only its own parent base. */
        reply.status = result.transition_lsn ? CUVS_STATUS_OK : CUVS_STATUS_NOT_FOUND;
        for (PageCagraGraph **link = &g_page_graphs; *link;)
        {
            PageCagraGraph *entry = *link;
            bool lineage = entry->system_identifier == result.system_identifier &&
                entry->db_oid == cmd->db_oid && entry->index_oid == cmd->index_oid &&
                entry->index_nonce == result.index_nonce;
            bool retire = lineage && (result.transition_lsn ?
                entry->base_nonce == result.parent_base_nonce :
                entry->base_nonce == result.graph_nonce && entry->graph_nonce == result.graph_nonce);

            if (retire)
            {
                *link = entry->next;
                --g_n_page_graphs;
                retire_page_graph_locked(entry, true);
                ++retired;
                reply.status = CUVS_STATUS_OK;
            }
            else
                link = &entry->next;
        }
        if (result.transition_lsn)
            prune_page_ancestors_locked(cmd->db_oid, cmd->index_oid, result.system_identifier,
                                        result.index_nonce, result.parent_base_nonce, 0, 0);
        pthread_mutex_unlock(&g_index_mutex);
    }
    (void) send_all(client_fd, &reply, sizeof(reply));
    release_retired_fold_graphs();
    release_retired_page_overlays();
    LOG_INFO("[page_rebuild_%s] db=%u index=%u nonce=%016llx lsn=%llX retired=%u status=%u\n",
             result.transition_lsn ? "commit" : "discard", cmd->db_oid, cmd->index_oid,
             (unsigned long long) result.graph_nonce, (unsigned long long) result.transition_lsn,
             retired, reply.status);
}
#endif

static void *
connection_thread(void *arg)
{
    int client_fd = *(int *)arg;
    free(arg);
    clear_build_notices();

#ifdef __linux__
    /* #87 finding 1: latch the kernel-verified peer uid for this connection's
     * lifetime before touching any shm the peer named. Fail closed — a
     * connection whose credentials we can't read gets no service. */
    {
        struct ucred cred;
        socklen_t    cred_len = sizeof(cred);
        if (getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0)
        {
            LOG_ERROR("pg_cuvs_server: SO_PEERCRED failed (errno=%d); refusing connection (#87)\n", errno);
            close(client_fd);
            return NULL;
        }
        g_peer_uid = cred.uid;
    }
#endif

    LOG_DEBUG("pg_cuvs_server: client connected (fd=%d)\n", client_fd);
    fflush(stderr);

    CuvsCmdFrame cmd;

    /* #77: read the protocol prologue (magic + version) first, then the rest.
     * An extension built from an older header sends a SHORTER frame, so reading
     * sizeof(cmd) in one call would block forever on bytes that never arrive.
     * Validating the prologue turns a wire-protocol skew into an immediate,
     * named error instead of a silent struct misinterpretation. */
    const size_t prologue = offsetof(CuvsCmdFrame, op);

    if (recv_all(client_fd, &cmd, prologue) < 0)
    {
        LOG_ERROR("pg_cuvs_server: recv_all CMD prologue failed (errno=%d)\n", errno);
        fflush(stderr);
        close(client_fd);
        return NULL;
    }

    if (cmd.proto_magic != CUVS_PROTO_MAGIC
        || cmd.proto_version != CUVS_PROTO_VERSION)
    {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "IPC protocol mismatch: daemon speaks magic 0x%08x v%u, "
                 "client sent 0x%08x v%u; co-deploy extension and daemon",
                 CUVS_PROTO_MAGIC, CUVS_PROTO_VERSION,
                 cmd.proto_magic, cmd.proto_version);
        LOG_ERROR("pg_cuvs_server: %s\n", msg);
        fflush(stderr);
        send_error_code(client_fd, CUVS_STATUS_PROTO_MISMATCH, msg);
        close(client_fd);
        return NULL;
    }

    if (recv_all(client_fd, (char *)&cmd + prologue,
                 sizeof(cmd) - prologue) < 0)
    {
        LOG_ERROR("pg_cuvs_server: recv_all CMD body failed (errno=%d)\n", errno);
        fflush(stderr);
        close(client_fd);
        return NULL;
    }

    t_build_publish_approval = true;
    switch (cmd.op)
    {
        case CUVS_OP_BUILD_APPROVAL:       cmd.op = CUVS_OP_BUILD; break;
        case CUVS_OP_BUILD_PAGES_APPROVAL: cmd.op = CUVS_OP_BUILD_PAGES; break;
        case CUVS_OP_BUILD_FLAT_APPROVAL:  cmd.op = CUVS_OP_BUILD_FLAT; break;
        case CUVS_OP_BUILD_IVFPQ_APPROVAL: cmd.op = CUVS_OP_BUILD_IVFPQ; break;
        default: t_build_publish_approval = false; break;
    }
    if (t_build_publish_approval)
    {
        const CuvsReplyHeader accepted = {.status = CUVS_STATUS_BUILD_ACCEPTED};

        if (send_all(client_fd, &accepted, sizeof(accepted)) != 0)
        {
            close(client_fd);
            return NULL;
        }
    }

#ifdef CUVS_PAGE_FORMAT
    pthread_mutex_lock(&g_index_mutex);
    if (g_shutdown)
    {
        pthread_mutex_unlock(&g_index_mutex);
        close(client_fd);
        return NULL;
    }
    ++g_shutdown_commands;
    pthread_mutex_unlock(&g_index_mutex);
#endif

    LOG_DEBUG("pg_cuvs_server: received cmd op=%u db=%u idx=%u dim=%u n_vecs=%lld shm=%s\n",
            cmd.op, cmd.db_oid, cmd.index_oid, cmd.dim, (long long)cmd.n_vecs, cmd.shm_key);
    fflush(stderr);

#ifdef CUVS_CAGRA_FOLD_ENABLED
    t_fold_request_op = page_fold_request_operation(&cmd);
    if (t_fold_request_op)
    {
        (void) pthread_once(&g_page_daemon_once, initialize_page_daemon_id);
        t_fold_request = &cmd;
        t_fold_request_id = __atomic_add_fetch(&g_fold_request_sequence, 1, __ATOMIC_RELAXED);
        t_fold_request_started = admission_mono_us();
        LOG_INFO("[page_fold_request] op=%s db=%u index=%u daemon_id=%llu request_id=%llu mono_us=%llu\n",
                 t_fold_request_op, cmd.db_oid, cmd.index_oid,
                 (unsigned long long) g_page_daemon_id, (unsigned long long) t_fold_request_id,
                 (unsigned long long) t_fold_request_started);
    }
#endif

    switch (cmd.op)
    {
        case CUVS_OP_SEARCH:
            handle_search(client_fd, &cmd);
            break;
        case CUVS_OP_SEARCH_EXTRA:
            handle_search_extra(client_fd, &cmd);
            break;
        case CUVS_OP_SEARCH_BATCH:
            handle_search_batch(client_fd, &cmd);
            break;
        case CUVS_OP_BUILD_HNSW_FILE:
            handle_build_hnsw_file(client_fd, &cmd);
            break;
        case CUVS_OP_HNSW_ROUTE_PREFLIGHT:
            handle_hnsw_route_preflight(client_fd);
            break;
        case CUVS_OP_CAGRA_AR0_PREFLIGHT:
        {
            /* Static startup values; same pair as pick_gpu_for_index. */
            CuvsReplyHeader hdr = {.status = CUVS_STATUS_OK, .n_results = 1};
            CuvsCagraPreflightReply ar0 = {.version = CUVS_CAGRA_PREFLIGHT_VERSION};
            int unlimited = 0;
            for (int i = 0; i < n_usable_gpus(); i++)
            {
                int dev = usable_gpu(i);
                uint64_t limit = g_max_vram_per_gpu[dev];
                if (g_rmm_pool_limits[dev] > 0 && (limit == 0 || g_rmm_pool_limits[dev] < limit))
                    limit = g_rmm_pool_limits[dev];
                if (limit == 0) unlimited = 1;
                if (limit > ar0.max_limit) ar0.max_limit = limit;
                ar0.n_devices++;
            }
            if (unlimited || ar0.n_devices == 0) ar0.max_limit = 0;
            send_all(client_fd, &hdr, sizeof(hdr));
            send_all(client_fd, &ar0, sizeof(ar0));
            break;
        }
        case CUVS_OP_BUILD:
        case CUVS_OP_BUILD_PAGES:
            handle_build(client_fd, &cmd);
            break;
        case CUVS_OP_MARK_PAGES_EMPTY:
            handle_mark_pages_empty(client_fd, &cmd);
            break;
        case CUVS_OP_SEARCH_PAGE_OVERLAY:
        case CUVS_OP_SEARCH_PAGE_OVERLAY_BATCH:
#ifdef CUVS_PAGE_FORMAT
        case CUVS_OP_SEARCH_PAGE_RESIDENT:
#endif
            handle_page_overlay_search(client_fd, &cmd);
            break;
        case CUVS_OP_SUPPLY_PAGES:
            handle_page_supply(client_fd, &cmd);
            break;
#ifdef CUVS_PAGE_FORMAT
        case CUVS_OP_PAGE_HISTORY_PRUNE:
            handle_page_history_prune(client_fd, &cmd);
            break;
#endif
#ifdef CUVS_CAGRA_FOLD_ENABLED
        case CUVS_OP_PAGE_RECOVERY:
            handle_page_recovery(client_fd, &cmd);
            break;
        case CUVS_OP_PAGE_REBUILD:
            handle_page_rebuild(client_fd, &cmd);
            break;
        case CUVS_OP_PAGE_REBUILD_RESULT:
            handle_page_rebuild_result(client_fd, &cmd);
            break;
        case CUVS_OP_PAGE_SWEEP:
            handle_page_sweep(client_fd, &cmd);
            break;
#endif
        case CUVS_OP_FOLD_READY:
#ifdef CUVS_PAGE_FORMAT
        case CUVS_OP_FOLD_RESIDENT_READY:
#endif
            handle_page_fold_ready(client_fd, &cmd);
            break;
        case CUVS_OP_FOLD_COMMITTED:
        case CUVS_OP_FOLD_DISCARD:
#ifdef CUVS_PAGE_FORMAT
        case CUVS_OP_FOLD_RESIDENT_COMMITTED:
#endif
            handle_page_fold_result(client_fd, &cmd);
            break;
        case CUVS_OP_SEARCH_PAGES:
        case CUVS_OP_SEARCH_PAGES_BATCH:
        case CUVS_OP_SEARCH_PAGES_FILTERED:
            handle_page_search(client_fd, &cmd);
            break;
        case CUVS_OP_STATUS:
            handle_stats(client_fd, &cmd);
            break;
        case CUVS_OP_MARK_STALE:
            handle_mark_stale(client_fd, &cmd);
            break;
        case CUVS_OP_CACHE_STATS:
            handle_cache_stats(client_fd);
            break;
        case CUVS_OP_SERVER_SETTINGS:
        {
            CuvsReplyHeader hdr = {.status = CUVS_STATUS_OK, .n_results = 1};
            CuvsServerSettings settings = {.rmm_pool_mb = g_rmm_pool_mb};
            send_all(client_fd, &hdr, sizeof(hdr));
            send_all(client_fd, &settings, sizeof(settings));
            break;
        }
        case CUVS_OP_RMM_POOL_STATUS:
        {
            CuvsReplyHeader hdr = {.status = CUVS_STATUS_OK, .n_results = 1};
            CuvsRmmPoolStatus status = {
                .version = CUVS_RMM_POOL_STATUS_VERSION,
                .initial_mb = g_rmm_pool_mb,
                .maximum_percent = g_rmm_pool_mb > 0 ? g_rmm_pool_max_percent : 0,
                .scratch_permille = g_scratch_permille,
                .hnsw_auto_overflow = g_hnsw_auto_overflow,
                .scratch_cap_permille = g_scratch_cap_permille,
                .scratch_cap_mb = g_scratch_cap_mb
            };
            if (g_rmm_pool_mb > 0)
                for (int i = 0; i < n_usable_gpus(); i++)
                {
                    if (cuvs_rmm_pool_stats(usable_gpu(i), &status.devices[i]) == 0)
                    {
                        pthread_mutex_lock(&g_index_mutex);
                        status.devices[i].solo = g_pending_build_count[usable_gpu(i)] <= 1;
                        pthread_mutex_unlock(&g_index_mutex);
                    }
                    else
                    {
                        hdr.status = CUVS_STATUS_UNAVAILABLE;
                        hdr.n_results = 0;
                        break;
                    }
                    status.n_devices++;
                }
            if (hdr.status == CUVS_STATUS_OK)
                lw_fill_pool_status(&status);
            if (hdr.status == CUVS_STATUS_OK)
                i3e_fill_pool_status(&status);   /* I3-E append */
            send_all(client_fd, &hdr, sizeof(hdr));
            if (hdr.status == CUVS_STATUS_OK)
                send_all(client_fd, &status, sizeof(status));
            break;
        }
        case CUVS_OP_SHARD_STATS:
            handle_shard_stats(client_fd, &cmd);
            break;
        case CUVS_OP_DROP_INDEX:
        case CUVS_OP_DROP_PAGES_INDEX:
            handle_drop(client_fd, &cmd);
            break;
        case CUVS_OP_RECLAIM_PAGE_GRAPHS:
            handle_reclaim_page_graphs(client_fd, &cmd);
            break;
        case CUVS_OP_EXPORT_ADJACENCY:
            handle_export_adjacency(client_fd, &cmd);
            break;
        case CUVS_OP_EXPORT_HNSW_SHM:
            handle_export_hnsw_shm(client_fd, &cmd);
            break;
        case CUVS_OP_EXPORT_HNSW_UPPER:
            handle_export_hnsw_upper(client_fd, &cmd);
            break;
#ifdef CUVS_PAGE_FORMAT
        case CUVS_OP_EXPORT_PAGE_ADJACENCY:
            handle_export_page_adjacency(client_fd, &cmd);
            break;
        case CUVS_OP_EXPORT_PAGE_HNSW_SHM:
            handle_export_page_hnsw_shm(client_fd, &cmd);
            break;
        case CUVS_OP_EXPORT_PAGE_HNSW_UPPER:
            handle_export_page_hnsw_upper(client_fd, &cmd);
            break;
        case CUVS_OP_EXPORT_PAGE_HNSW_FILE:
            handle_export_page_hnsw_file(client_fd, &cmd);
            break;
#endif
        case CUVS_OP_BUILD_IVFPQ:
            handle_build_ivfpq(client_fd, &cmd);
            break;
        case CUVS_OP_BUILD_FLAT:
            handle_build_flat(client_fd, &cmd);   /* ADR-073 */
            break;
        case CUVS_OP_SEARCH_IVFPQ:
            handle_search_ivfpq(client_fd, &cmd);
            break;
        case CUVS_OP_EXTEND:
            handle_extend(client_fd, &cmd);
            break;
        case CUVS_OP_COMPACT:
            handle_compact(client_fd, &cmd);
            break;
        case CUVS_OP_SET_VRAM_BUDGET:
            handle_set_vram_budget(client_fd, &cmd);
            break;
        case CUVS_OP_EAT_VRAM:
            handle_eat_vram(client_fd, &cmd);
            break;
        case CUVS_OP_FREE_VRAM:
            handle_free_vram(client_fd, &cmd);
            break;
#ifdef CUVS_TEST_HOOKS
        case CUVS_OP_INJECT_EXTEND_OOM:
            handle_inject_extend_oom(client_fd, &cmd);
            break;
        case CUVS_OP_INJECT_BUILD_OOM:
            handle_inject_build_oom(client_fd, &cmd);
            break;
#endif /* CUVS_TEST_HOOKS */
        case CUVS_OP_SEARCH_STREAM_BF:
            handle_search_stream_bf(client_fd, &cmd);
            break;
        case CUVS_OP_SEARCH_BF_TRANSIENT:
            handle_search_bf_transient(client_fd, &cmd);
            break;
        case CUVS_OP_UNLOAD:
        case CUVS_OP_UNLOAD_PAGE_LEGACY:
        case CUVS_OP_LOAD:
        case CUVS_OP_PIN:
        case CUVS_OP_UNPIN:
            handle_manual(client_fd, &cmd);
            break;
        case CUVS_OP_RECLAIM_SET:
            handle_reclaim_set(client_fd, &cmd);
            break;
        case CUVS_OP_INDEX_STATUS:
            handle_index_status(client_fd);
            break;
        case CUVS_OP_MEMORY_STATUS:
            handle_memory_status(client_fd);
            break;
        case CUVS_OP_RECLAIM_STATUS:
            handle_reclaim_status(client_fd);
            break;
        default:
            send_error(client_fd, "unknown op");
            break;
    }

#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (t_fold_request)
        page_fold_log_reply(NULL, false, admission_mono_us());
#ifdef CUVS_TEST_HOOKS
    if (cmd.op == CUVS_OP_DROP_PAGES_INDEX && g_retired_fold_graphs)
        page_overlay_test_gate("CUVS_TEST_PAGE_DROP_FREE_FIFO");
#endif
#endif
    release_retired_fold_graphs();
    release_retired_page_overlays();
#ifdef CUVS_PAGE_FORMAT
    pthread_mutex_lock(&g_index_mutex);
    --g_shutdown_commands;
    pthread_mutex_unlock(&g_index_mutex);
#endif
    close(client_fd);
    return NULL;
}

/* ----------------------------------------------------------------
 * Signal handling — async-signal-safe flag + deferred graceful shutdown
 *
 * sigterm_handler does the minimum legal in a signal handler: set the
 * volatile flag. All heavy work (mutex, CUDA serialize, file I/O) is
 * deferred to graceful_shutdown(), run from the main thread after the
 * accept loop is interrupted. This avoids deadlock (the handler could
 * fire while a connection thread holds g_index_mutex) and undefined
 * behavior from non-async-signal-safe calls.
 * ---------------------------------------------------------------- */
/* Phase 3L-9: mark every queued request done with `status` and wake its
 * producer. Caller holds g_batch_mtx. */
static void
batch_fail_all_locked(int status)
{
    for (int i = 0; i < g_batch_queue_n; i++)
    {
        g_batch_queue[i]->status = status;
        g_batch_queue[i]->done   = 1;
    }
    g_batch_queue_n = 0;
    pthread_cond_broadcast(&g_batch_done_cond);
}

/* Phase 3L-9: run one coalesced group (requests in `batch` with gid[i]==g, all
 * sharing a (db,index,precision,dim) key) as a single cuvs_bf_search_batch
 * dispatch. Acquires g_index_mutex for the GPU work (eviction-safe, mirrors the
 * immediate path); the caller must NOT hold g_batch_mtx here. Writes each member's
 * out/n_out/status (but not `done` — the caller sets that after all groups). */
static void
bf_batch_run_group(CuvsBatchRequest **batch, const int *gid, int n, int g)
{
    int idx[CUVS_BATCH_MAX], Q = 0;
    for (int i = 0; i < n; i++)
        if (gid[i] == g)
            idx[Q++] = i;
    if (Q == 0)
        return;

    CuvsBatchRequest *r0   = batch[idx[0]];
    int            dim  = (int) r0->key.dim;
    int            maxk = 0;
    for (int i = 0; i < Q; i++)
        if (batch[idx[i]]->k > maxk)
            maxk = batch[idx[i]]->k;

    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = find_index(r0->key.db_oid, r0->key.index_oid);
    if (!e && load_index(r0->key.db_oid, r0->key.index_oid, CUVS_RQ_LOAD) == 0)
        e = find_index(r0->key.db_oid, r0->key.index_oid);

    int status = CUVS_STATUS_OK;
    if (!e)
        status = CUVS_STATUS_NOT_FOUND;
    else if (e->stale)
        status = CUVS_STATUS_STALE;
    else
    {
        refresh_main_bf_cache(e, r0->key.precision);
        if (!e->main_bf_idx)
            status = CUVS_STATUS_NO_VECTORS;
    }
    if (status != CUVS_STATUS_OK)
    {
        if (e)
            record_search_stat(e, status, 0, NULL);
        pthread_mutex_unlock(&g_index_mutex);
        for (int i = 0; i < Q; i++) { batch[idx[i]]->status = status; batch[idx[i]]->n_out = 0; }
        return;
    }

    int K = (int) ((int64_t) maxk < e->n_vecs ? (int64_t) maxk : e->n_vecs);
    float            *queries = malloc((size_t) Q * (size_t) dim * sizeof(float));
    CuvsSearchResult *raw     = malloc((size_t) Q * (size_t) K * sizeof(CuvsSearchResult));
    if (!queries || !raw)
    {
        free(queries); free(raw);
        pthread_mutex_unlock(&g_index_mutex);
        for (int i = 0; i < Q; i++) { batch[idx[i]]->status = CUVS_STATUS_OOM_FALLBACK; batch[idx[i]]->n_out = 0; }
        return;
    }
    for (int i = 0; i < Q; i++)
        memcpy(queries + (size_t) i * dim, batch[idx[i]]->query, (size_t) dim * sizeof(float));

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int ret = cuvs_bf_search_batch(e->main_bf_idx, queries, Q, dim, K, raw, delta_gpu_of(e));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint32_t latency_us = (uint32_t) ((t1.tv_sec - t0.tv_sec) * 1000000 +
                                      (t1.tv_nsec - t0.tv_nsec) / 1000);

    if (ret != 0)
    {
        record_search_stat(e, CUVS_STATUS_OOM_FALLBACK, 0, NULL);
        pthread_mutex_unlock(&g_index_mutex);
        free(queries); free(raw);
        for (int i = 0; i < Q; i++) { batch[idx[i]]->status = CUVS_STATUS_OOM_FALLBACK; batch[idx[i]]->n_out = 0; }
        return;
    }

    for (int i = 0; i < Q; i++)
    {
        CuvsBatchRequest *r  = batch[idx[i]];
        int            ki = (r->k < K) ? r->k : K;
        int            nv = 0;
        for (int j = 0; j < ki; j++)
        {
            int64_t id = raw[(size_t) i * K + j].item_id;
            if (id < 0 || id >= e->n_vecs) continue;
            r->out[nv].tid      = e->tids[id];
            r->out[nv].distance = raw[(size_t) i * K + j].distance;
            nv++;
        }
        r->n_out  = nv;
        r->status = CUVS_STATUS_OK;
        record_search_stat(e, CUVS_STATUS_OK, latency_us, NULL);   /* per request */
    }
    e->bf_batch_count++;            /* one coalesced GPU dispatch served Q requests */
    e->last_search_mode = 3;        /* gpu_bf */
    e->last_requested_k = (uint32_t) r0->k;
    e->last_returned_k  = (uint32_t) batch[idx[0]]->n_out;
    pthread_mutex_unlock(&g_index_mutex);
    free(queries);
    free(raw);
}

/* #160: run one coalesced CAGRA group (requests in `batch` with gid[i]==g, all
 * sharing a (db,index,dim,mode=cagra) key) as a single cuvs_cagra_search_batch
 * dispatch. Mirrors bf_batch_run_group: acquires g_index_mutex for the GPU work
 * (the caller must NOT hold g_batch_mtx), writes each member's
 * out/n_out/status/delta_merged/latency_us but not `done`.
 *
 * Requests may ask for different k, so the dispatch uses max(k) and each
 * request reads back only its own prefix — the batch kernel writes results
 * row-major [q*maxk + j] with TAIL CONTRACT padding beyond what the corpus
 * could fill, and cagra_collect_candidates drops the padding by id range.
 *
 * The .delta is folded in exactly as the immediate path does, via one extra
 * batched brute-force dispatch over the resident delta cache shared by the
 * whole group. The worker pins one tail for the group and scores it after
 * materializing each request's base and GPU delta TIDs. */
static void
cagra_batch_run_group(CuvsBatchRequest **batch, const int *gid, int n, int g)
{
    int idx[CUVS_BATCH_MAX], Q = 0;
    for (int i = 0; i < n; i++)
        if (gid[i] == g)
            idx[Q++] = i;
    if (Q == 0)
        return;

    CuvsBatchRequest *r0   = batch[idx[0]];
    int               dim  = (int) r0->key.dim;
    int               maxk = 0;
    for (int i = 0; i < Q; i++)
        if (batch[idx[i]]->k > maxk)
            maxk = batch[idx[i]]->k;

    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = find_index(r0->key.db_oid, r0->key.index_oid);
    if (!e && load_index(r0->key.db_oid, r0->key.index_oid, CUVS_RQ_LOAD) == 0)
        e = find_index(r0->key.db_oid, r0->key.index_oid);

    int status = CUVS_STATUS_OK;
    if (!e)
        status = CUVS_STATUS_NOT_FOUND;
    else if (e->stale)
        status = CUVS_STATUS_STALE;
    else if (e->handle == NULL)
        status = CUVS_STATUS_NO_VECTORS;   /* ADR-073: flat/BF-only index */
    int delta_ready = 0;
    if (status == CUVS_STATUS_OK)
        status = prepare_delta_cache(&e, r0->key.delta_search_mode, &delta_ready);
    if (status != CUVS_STATUS_OK)
    {
        if (e)
            record_search_stat(e, status, 0, NULL);
        pthread_mutex_unlock(&g_index_mutex);
        for (int i = 0; i < Q; i++) { batch[idx[i]]->status = status; batch[idx[i]]->n_out = 0; }
        return;
    }

    float            *queries = malloc((size_t) Q * (size_t) dim * sizeof(float));
    CuvsSearchResult *raw     = malloc((size_t) Q * (size_t) maxk * sizeof(CuvsSearchResult));
    if (!queries || !raw)
    {
        free(queries); free(raw);
        pthread_mutex_unlock(&g_index_mutex);
        for (int i = 0; i < Q; i++) { batch[idx[i]]->status = CUVS_STATUS_OOM_FALLBACK; batch[idx[i]]->n_out = 0; }
        return;
    }
    for (int i = 0; i < Q; i++)
        memcpy(queries + (size_t) i * dim, batch[idx[i]]->query, (size_t) dim * sizeof(float));

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int ret = cuvs_cagra_search_batch(e->handle, queries, Q, dim, maxk, raw,
                                      e->gpu_device_id, r0->key.itopk_size,
                                      r0->key.search_width);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint32_t latency_us = (uint32_t) ((t1.tv_sec - t0.tv_sec) * 1000000 +
                                      (t1.tv_nsec - t0.tv_nsec) / 1000);

    if (ret != 0)
    {
        record_search_stat(e, CUVS_STATUS_OOM_FALLBACK, 0, NULL);
        pthread_mutex_unlock(&g_index_mutex);
        free(queries); free(raw);
        for (int i = 0; i < Q; i++) { batch[idx[i]]->status = CUVS_STATUS_OOM_FALLBACK; batch[idx[i]]->n_out = 0; }
        return;
    }

    /* Phase 3B delta, batched: one dispatch for the group instead of one per
     * request. A failure here is not fatal — the group falls back to base-only
     * results with delta_merged=0, the same fail-open the immediate path has. */
    CuvsSearchResult *draw = NULL;
    int               n_dc = 0;
    /* Bound the tail work of a coalesced group. Optional: a failed rebuild keeps the current index. */
    if (delta_ready && e->delta_idx && (e->n_delta - e->delta_n_indexed) * Q * dim > DELTA_TAIL_BATCH_OPS
        && !delta_build_backoff(e) && !delta_rebuild_recent(e)
        && delta_vram_fits(e, delta_gpu_of(e), e->n_delta, true))
        (void) delta_reindex(e, delta_gpu_of(e), true);
    if (delta_ready && e->delta_idx)
    {
        n_dc = (int) ((int64_t) maxk < e->delta_n_indexed ? (int64_t) maxk : e->delta_n_indexed);
        draw = malloc((size_t) Q * (size_t) n_dc * sizeof(CuvsSearchResult));
        if (!draw
            || cuvs_bf_search_batch(e->delta_idx, queries, Q, dim, n_dc, draw,
                                    e->gpu_device_id) != 0)
        {
            free(draw);
            draw = NULL;
            n_dc = 0;
        }
    }

    CuvsResult *merge[CUVS_BATCH_MAX];
    for (int i = 0; i < Q; i++)
    {
        CuvsBatchRequest *r = batch[idx[i]];
        int di = (n_dc < r->k) ? n_dc : r->k;

        r->n_out = cagra_collect_candidates(e, raw + (size_t) i * maxk, r->k,
                                            draw ? draw + (size_t) i * n_dc : NULL, di,
                                            r->out, &merge[i]);
    }

    /* The statistics go in before the merges, which run without the lock. */
    DeltaTail tail = draw ? delta_tail_pin(e) : (DeltaTail) {0};
    int merged = 0;
    for (int i = 0; i < Q; i++)
        merged += merge[i] != NULL;
    e->delta_cpu_last = r0->key.delta_search_mode == CUVS_DELTA_SEARCH_CPU;
    for (int i = 0; i < Q; i++)
        record_search_stat(e, CUVS_STATUS_OK, latency_us, NULL);
    e->delta_merged_count += merged;
    e->cagra_batch_count++;
    e->last_search_mode = 0;
    e->last_requested_k = (uint32_t) r0->k;
    e->last_returned_k  = (uint32_t) (merge[0] ? delta_finish_count(&tail, r0->n_out, r0->k)
                                               : r0->n_out);
    pthread_mutex_unlock(&g_index_mutex);

#ifdef CUVS_TEST_HOOKS
    if (tail.rows)
        delta_test_pause("score");
#endif
    for (int i = 0; i < Q; i++)
    {
        CuvsBatchRequest *r = batch[idx[i]];
        r->delta_merged = merge[i] != NULL;
        if (merge[i])
        {
            r->n_out = delta_finish_candidates(&tail, queries + (size_t) i * dim,
                                               merge[i], r->n_out, r->k, r->out);
            free(merge[i]);
        }
        r->latency_us   = latency_us;
        r->status       = CUVS_STATUS_OK;
    }
    delta_rows_release(tail.rows);
    free(queries);
    free(raw);
    free(draw);
}

/* Phase 3L-9 / #160: process the currently queued requests. Caller holds
 * g_batch_mtx; returns holding it. Snapshots + clears the queue (so producers
 * can fill the next batch), releases g_batch_mtx, groups by key, runs one
 * batched dispatch per group — cuvs_bf_search_batch or cuvs_cagra_search_batch
 * depending on the group's mode, which the key already separated — then
 * re-locks and wakes every producer in this batch. */
static void
batch_process_locked(void)
{
    int n = g_batch_queue_n;
    if (n == 0)
        return;

    CuvsBatchRequest *batch[CUVS_BATCH_MAX];
    for (int i = 0; i < n; i++)
        batch[i] = g_batch_queue[i];
    g_batch_queue_n = 0;
    pthread_mutex_unlock(&g_batch_mtx);

    CuvsBatchKey keys[CUVS_BATCH_MAX];
    int       gid[CUVS_BATCH_MAX];
    int       ng = 0;
    for (int i = 0; i < n; i++)
        keys[i] = batch[i]->key;
    cuvs_batch_group(keys, n, gid, &ng);

    for (int g = 0; g < ng; g++)
    {
        /* Every member of a group shares the key, so the first member's mode
         * decides the kernel for the whole group. */
        int gm = 1;
        for (int i = 0; i < n; i++)
            if (gid[i] == g) { gm = (int) batch[i]->key.mode; break; }
        if (gm == 0)
            cagra_batch_run_group(batch, gid, n, g);
        else
            bf_batch_run_group(batch, gid, n, g);
        release_retired_page_overlays();
    }

    pthread_mutex_lock(&g_batch_mtx);
    for (int i = 0; i < n; i++)
        batch[i]->done = 1;
    pthread_cond_broadcast(&g_batch_done_cond);
}

/* Phase 3L-9 / #160: the single micro-batch consumer thread, shared by both
 * algorithms. Idle (1s poll) until a request is enqueued or shutdown. On the
 * first queued request it waits that request's window (lock released, so more
 * accumulate) then coalesces everything queued into one batch. */
static void *
batch_worker_thread(void *arg)
{
    (void) arg;
    pthread_mutex_lock(&g_batch_mtx);
    while (!g_shutdown)
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;                 /* 1s poll so shutdown stays responsive */
        while (g_batch_queue_n == 0 && !g_shutdown)
            if (pthread_cond_timedwait(&g_batch_cond, &g_batch_mtx, &ts) == ETIMEDOUT)
                break;
        if (g_shutdown)
            break;
        if (g_batch_queue_n == 0)
            continue;

        /* Accumulation window: let concurrent requests pile up before the GPU
         * dispatch. Released lock during the sleep so producers can enqueue. */
        uint32_t window = g_batch_queue[0]->wait_us;
        if (window > 10000) window = 10000;   /* GUC max; defensive */
        if (window > 0)
        {
            /* window us -> ns; window<=10000 keeps tv_nsec well under 1e9. */
            struct timespec ws = { 0, (long) window * 1000 };
            pthread_mutex_unlock(&g_batch_mtx);
            nanosleep(&ws, NULL);
            pthread_mutex_lock(&g_batch_mtx);
        }
        batch_process_locked();
    }
    /* Shutdown: fail any still-queued requests so producers never hang. */
    batch_fail_all_locked(CUVS_STATUS_UNAVAILABLE);
    pthread_mutex_unlock(&g_batch_mtx);
    return NULL;
}

static void
socket_unlink_if_ours(void)
{
    struct stat current;

    if (g_bound_socket_known && lstat(g_socket_path, &current) == 0 &&
        S_ISSOCK(current.st_mode) && current.st_dev == g_bound_socket.st_dev &&
        current.st_ino == g_bound_socket.st_ino)
        unlink(g_socket_path);
}

static void
sigterm_handler(int sig)
{
    int fd = g_server_fd;

    (void)sig;
    g_shutdown = 1;
    /* The kernel may run this handler on any thread, and a signal can land
     * between the loop test and accept(). Shutting the listening socket down
     * makes the accept() in the main thread return either way. shutdown() is
     * async-signal-safe and leaves the socket path alone. */
    if (fd >= 0)
        (void) shutdown(fd, SHUT_RDWR);
}

static void
shutdown_wait(uint64_t deadline, const char *label, unsigned owners)
{
    if (cuvs_hnsw_monotonic_us() >= deadline)
    {
        if (owners)
            LOG_ERROR("[%s] shutdown timed out with %u active owners\n", label, owners);
        else
            LOG_ERROR("pg_cuvs_server: shutdown timed out waiting for %s\n", label);
        /* A live owner can still use CUDA resources. Skip their destructors. */
        _Exit(EXIT_FAILURE);
    }
    (void) poll(NULL, 0, 10);
}

static void
shutdown_lock(pthread_mutex_t *mutex, uint64_t deadline, const char *label)
{
    if (!deadline)
    {
        pthread_mutex_lock(mutex);
        return;
    }

    int status;
    while ((status = pthread_mutex_trylock(mutex)) == EBUSY)
        shutdown_wait(deadline, label, 0);
    if (status != 0)
    {
        LOG_ERROR("pg_cuvs_server: shutdown could not lock %s: %s\n", label, strerror(status));
        _Exit(EXIT_FAILURE);
    }
}

static void
shutdown_join(pthread_t thread, uint64_t deadline, const char *label)
{
#ifdef __linux__
    if (deadline)
    {
        int status;
        while ((status = pthread_tryjoin_np(thread, NULL)) == EBUSY)
            shutdown_wait(deadline, label, 0);
        if (status != 0)
        {
            LOG_ERROR("pg_cuvs_server: shutdown could not join %s: %s\n", label, strerror(status));
            _Exit(EXIT_FAILURE);
        }
        return;
    }
#else
    (void) deadline;
    (void) label;
#endif
    pthread_join(thread, NULL);
}

static void save_shutdown_indexes_locked(bool dirty_only);

/* Enter and return with g_index_mutex held. Each owner releases its count
 * under the same lock, after returning its last GPU reference. */
static void
drain_shutdown_gpu_owners_locked(const unsigned *owners, const char *label, uint64_t deadline)
{
    if (*owners)
        LOG_INFO("[%s] shutdown waiting for %u active owners\n", label, *owners);
    while (*owners)
    {
        unsigned active = *owners;

        if (cuvs_hnsw_monotonic_us() >= deadline)
        {
            /* A command that finished during the drain can leave a legacy
             * entry dirty again. Save it before the fail-stop skips the
             * final pass. */
            save_shutdown_indexes_locked(true);
            shutdown_wait(deadline, label, active);
        }
        pthread_mutex_unlock(&g_index_mutex);
        (void) poll(NULL, 0, 10);
        shutdown_lock(&g_index_mutex, deadline, "index registry lock");
    }
}

static uint64_t
shutdown_deadline(uint64_t seconds)
{
#if defined(CUVS_PAGE_FORMAT) || defined(CUVS_CAGRA_FOLD_ENABLED)
    return cuvs_hnsw_monotonic_us() + seconds * UINT64_C(1000000);
#else
    (void) seconds;
    return 0;
#endif
}

/* GPU owners and worker joins fail-stop after this limit. */
#define SHUTDOWN_OWNER_SECONDS 10
/* Legacy EXTEND, COMPACT and sharded builds hold the registry lock for their
 * whole GPU call. Wait for them before the first save, but stay below the
 * Brev unit's TimeoutStopSec=300 so the reason reaches the log. */
#define SHUTDOWN_SAVE_LOCK_SECONDS 240

static void
save_shutdown_indexes_locked(bool dirty_only)
{
    int saved = 0, failed = 0;
    for (int i = 0; i < g_n_indexes; i++)
    {
        IndexEntry *e = &g_indexes[i];
        if (!e->valid || (dirty_only && e->file_current && !e->compact_save_pending))
            continue;
        int rc = 0;
        if (e->compact_save_pending && e->compact_tombstones_unapplied &&
            mark_unapplied_compact_stale(e) != 0)
        {
            LOG_ERROR("sigterm: could not persist stale marker for %u/%u\n",
                      e->db_oid, e->index_oid);
            rc = -1;
        }
        /* The registry lock excludes legacy writers. Unlocked readers only
         * read the graph, as during the final pass. */
        if (rc == 0)
            rc = e->compact_save_pending ? save_pending_compact(e) : save_index(e);
        if (rc == 0) {
            saved++;
        } else {
            failed++;
            LOG_ERROR("sigterm: save_index FAILED for %u/%u "
                      "(operator must REINDEX after restart)\n",
                      e->db_oid, e->index_oid);
        }
    }
    LOG_INFO("sigterm%s: %d indexes saved, %d failed\n",
             dirty_only ? " before drain" : "", saved, failed);
}

static void
graceful_shutdown(void)
{
    uint64_t deadline = shutdown_deadline(SHUTDOWN_SAVE_LOCK_SECONDS);

    LOG_INFO("pg_cuvs_server: SIGTERM received, serializing indexes...\n");
    /* Persist dirty legacy indexes before a blocked GPU owner can force
     * process exit. The normal pass below also covers work that finishes
     * during the drain. */
    if (deadline)
    {
        shutdown_lock(&g_index_mutex, deadline, "index registry before save");
        save_shutdown_indexes_locked(true);
        pthread_mutex_unlock(&g_index_mutex);
        deadline = shutdown_deadline(SHUTDOWN_OWNER_SECONDS);
    }

#ifdef CUVS_CAGRA_FOLD_ENABLED
    for (int device = 0; device < CUVS_MAX_GPUS; ++device)
        if (g_fold_thread_started[device])
            shutdown_join(g_fold_threads[device], deadline, "page fold worker");
#endif
    /* I3-B: stop the reclaim thread before the final saves so no tick
     * evicts concurrently with them (it checks g_shutdown every second). */
    if (g_reclaim_started)
    {
        shutdown_join(g_reclaim_tid, deadline, "reclaim worker");
        g_reclaim_started = 0;
    }

    /* Phase 3L-9: wake the batch worker (g_shutdown is already set) so it
     * fails any queued requests and exits, then join it. Always spawned. */
    if (g_batch_worker_started)
    {
        shutdown_lock(&g_batch_mtx, deadline, "batch queue lock");
        pthread_cond_broadcast(&g_batch_cond);
        pthread_mutex_unlock(&g_batch_mtx);
        shutdown_join(g_batch_worker_tid, deadline, "batch worker");
        LOG_INFO("batch: worker thread joined\n");
    }

    /* Phase 3D: signal warmup workers to exit and wait for them. */
    if (g_snapshot_uri[0] != '\0')
    {
        shutdown_lock(&g_warmup_mutex, deadline, "warmup queue lock");
        pthread_cond_broadcast(&g_warmup_cond);
        pthread_mutex_unlock(&g_warmup_mutex);

        for (int i = 0; i < g_warmup_started; i++)
            shutdown_join(g_warmup_tids[i], deadline, "warmup worker");
        LOG_INFO("warmup: all worker threads joined\n");
    }

    /* A slow join does not consume the GPU owners' drain window. */
    deadline = shutdown_deadline(SHUTDOWN_OWNER_SECONDS);
    shutdown_lock(&g_index_mutex, deadline, "index registry lock");
    if (deadline)
    {
        drain_shutdown_gpu_owners_locked(&g_page_recovery_owners, "page_recovery", deadline);
        drain_shutdown_gpu_owners_locked(&g_page_bf_owners, "page-bf", deadline);
        drain_shutdown_gpu_owners_locked(&g_shutdown_commands, "commands", deadline);
    }
    save_shutdown_indexes_locked(false);
    pthread_mutex_unlock(&g_index_mutex);

    if (g_server_fd >= 0)
    {
        socket_unlink_if_ours();
        close(g_server_fd);
    }

    LOG_INFO("pg_cuvs_server: shutdown complete\n");
}

/* ----------------------------------------------------------------
 * ADR-075 Phase 1: probe hardware constants once at boot and write the GLOBAL
 * cuvs_hw_profile (CRC) + cuvs_daemon_identity (text) sidecars atomically. The
 * planner reads these cheaply; failure is non-fatal (planner falls back to
 * compiled DEFAULTs). NOT consumed by any cost decision yet (Phase 2).
 * ---------------------------------------------------------------- */
/* ADR-075 Phase 2: host-side coefficient probes (no CUDA). Both best-effort and
 * return -1 on failure so the caller leaves the field at DEFAULT with its bit
 * clear (→ planner falls back to the legacy cost path for that coefficient). */

/* Local AF_UNIX round-trip latency floor (microseconds) — the IPC cost a
 * backend<->daemon request pays before any work. */
static double
probe_ipc_rtt_us(void)
{
    int    sv[2];
    char   b = 0;
    double best = 1e30;
    int    i;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
        return -1.0;
    /* warm */
    if (write(sv[0], &b, 1) == 1 && read(sv[1], &b, 1) == 1 &&
        write(sv[1], &b, 1) == 1 && read(sv[0], &b, 1) == 1) { /* ok */ }
    for (i = 0; i < 50; i++)
    {
        struct timespec t0, t1;
        double us;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        if (write(sv[0], &b, 1) != 1 || read(sv[1], &b, 1) != 1 ||
            write(sv[1], &b, 1) != 1 || read(sv[0], &b, 1) != 1) { best = 1e30; break; }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        us = (t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_nsec - t0.tv_nsec) / 1e3;
        if (us > 0.0 && us < best) best = us;
    }
    close(sv[0]); close(sv[1]);
    return (best < 1e29) ? best : -1.0;
}

/* CPU L2-distance throughput, (vectors*dim) per microsecond — the anchor that
 * converts GPU microseconds into PG cost units. Clamped to a plausible band;
 * outside it returns -1 (probe distrusted → DEFAULT/legacy). */
static double
probe_cpu_dist_tput(void)
{
    const int64_t   n = 100000; const int dim = 128;
    float          *corpus = (float *) malloc((size_t) n * dim * sizeof(float));
    float           q[128];
    struct timespec t0, t1;
    volatile double sink = 0.0;
    double          us, tput;
    int64_t         i; int j;

    if (!corpus)
        return -1.0;
    for (i = 0; i < n * dim; i++)
        corpus[i] = (float) ((uint64_t) i * 2654435761u % 1000) / 1000.0f;
    for (j = 0; j < dim; j++) q[j] = 0.1f;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (i = 0; i < n; i++)
    {
        const float *v = corpus + i * dim;
        double s = 0.0;
        for (j = 0; j < dim; j++) { double d = (double) v[j] - q[j]; s += d * d; }
        sink += s;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    (void) sink;
    free(corpus);

    us = (t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_nsec - t0.tv_nsec) / 1e3;
    if (us <= 0.0)
        return -1.0;
    tput = (double) n * dim / us;            /* (vec*dim)/us */
    if (tput < 1.0 || tput > 1.0e6)          /* implausible → distrust */
        return -1.0;
    return tput;
}

static void
write_hw_profile(void)
{
    int           dev = (g_n_allowed_gpus > 0) ? g_allowed_gpus[0] : 0;
    CuvsHwProfile p;
    char          final[512], tmp[576];
    FILE         *f;

    mkdir(g_index_dir, 0700);   /* may not exist yet if no index built */

    memset(&p, 0, sizeof(p));
    if (dev >= 0 && dev < g_n_gpus)
    {
        strncpy(p.gpu_name, g_gpus[dev].name, sizeof(p.gpu_name) - 1);
        p.total_vram_bytes = (int64_t) g_gpus[dev].total_vram_bytes;
    }
    p.n_gpus      = (uint32_t) g_n_gpus;
    p.measured_at = (int64_t) time(NULL);
    /* Conservative DEFAULTs (shared with the planner fallback); probes overwrite. */
    p.link_bw_bpus    = CUVS_HWP_DEFAULT_LINK_BW;
    p.hbm_bw_bpus     = CUVS_HWP_DEFAULT_HBM_BW;
    p.gpu_bf_tput     = CUVS_HWP_DEFAULT_BF_TPUT;
    p.ipc_rtt_us      = CUVS_HWP_DEFAULT_IPC_RTT;
    p.cpu_dist_tput   = CUVS_HWP_DEFAULT_CPU_DIST;   /* v2; probed in Stage 3 */
    p.gpu_cagra_lat_us = CUVS_HWP_DEFAULT_CAGRA_LAT; /* v2; probed in Stage 3 */
    p.probe_status    = 0;

    cuvs_probe_hw(dev, &p.link_bw_bpus, &p.hbm_bw_bpus, &p.gpu_bf_tput,
                  &p.gpu_cagra_lat_us, &p.probe_status);

    /* Host-side coefficients (no CUDA): IPC RTT floor + CPU distance throughput. */
    {
        double rtt  = probe_ipc_rtt_us();
        double cput = probe_cpu_dist_tput();
        if (rtt  > 0.0) { p.ipc_rtt_us    = rtt;  p.probe_status |= CUVS_HWPROBE_IPC_RTT; }
        if (cput > 0.0) { p.cpu_dist_tput = cput; p.probe_status |= CUVS_HWPROBE_CPU_DIST; }
    }

    /* atomic profile write */
    snprintf(final, sizeof(final), "%s/cuvs_hw_profile", g_index_dir);
    snprintf(tmp,   sizeof(tmp),   "%s.tmp", final);
    f = fopen(tmp, "wb");
    if (f)
    {
        int ok = (cuvs_hw_profile_write(f, &p) == 0);
        if (ok && fflush(f) != 0) ok = 0;
        if (ok && fsync(fileno(f)) != 0) ok = 0;
        if (fclose(f) != 0) ok = 0;
        if (ok && rename(tmp, final) != 0) ok = 0;
        if (!ok) { unlink(tmp); LOG_WARN("pg_cuvs_server: hw_profile write failed errno=%d\n", errno); }
    }
    else
        LOG_WARN("pg_cuvs_server: hw_profile fopen(%s) failed errno=%d\n", tmp, errno);

    /* atomic daemon-identity write (text: gpu_name / pid / boot epoch) */
    snprintf(final, sizeof(final), "%s/cuvs_daemon_identity", g_index_dir);
    snprintf(tmp,   sizeof(tmp),   "%s.tmp", final);
    f = fopen(tmp, "w");
    if (f)
    {
        int ok = (fprintf(f, "%s\n%d\n%lld\n", p.gpu_name, (int) getpid(),
                          (long long) p.measured_at) > 0);
        if (ok && fflush(f) != 0) ok = 0;
        if (ok && fsync(fileno(f)) != 0) ok = 0;
        if (fclose(f) != 0) ok = 0;
        if (ok && rename(tmp, final) != 0) ok = 0;
        if (!ok) unlink(tmp);
    }

    {
        int dir_fd = open(g_index_dir, O_RDONLY);
        if (dir_fd >= 0) { fsync(dir_fd); close(dir_fd); }
    }

    LOG_INFO("pg_cuvs_server: hw_profile gpu='%s' link_bw=%.0f hbm_bw=%.0f bf_tput=%.0f "
             "cpu_dist=%.0f cagra_lat=%.1f ipc_rtt=%.1f probe_status=0x%x\n",
             p.gpu_name, p.link_bw_bpus, p.hbm_bw_bpus, p.gpu_bf_tput,
             p.cpu_dist_tput, p.gpu_cagra_lat_us, p.ipc_rtt_us, p.probe_status);
}

/* ----------------------------------------------------------------
 * main
 * ---------------------------------------------------------------- */
/* ADR-089: the startup line states the implemented AR8 rule (index 249395c3). */
static const char cuvs_ar8_startup_rule[] =
    "AR8 refuses pending + pool_used + N + headroom > pool quota; pending = in-flight "
    "build reservations + in-flight lw_ub; headroom = max(256 MiB, ceil(N x permille / 1000)), "
    "0 when permille is 0; this build's lw_ub is not a term (AR6/AR7 only)";

int
main(int argc, char **argv)
{
    cuvs_reclaim_params_default(&g_reclaim);
    /* Parse arguments */
    int lw_flag;
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--socket") == 0 && i+1 < argc)
            strncpy(g_socket_path, argv[++i], sizeof(g_socket_path) - 1);
        else if (strcmp(argv[i], "--index-dir") == 0 && i+1 < argc)
            strncpy(g_index_dir, argv[++i], sizeof(g_index_dir) - 1);
        else if (strcmp(argv[i], "--max-vram-mb") == 0 && i+1 < argc)
            g_max_vram_bytes = (size_t)atol(argv[++i]) * 1024 * 1024;
        else if (strcmp(argv[i], "--page-overlay-host-bytes") == 0)
        {
            const char *value = i + 1 < argc ? argv[++i] : "";
            char *end;
            unsigned long long bytes;

            errno = 0;
            bytes = strtoull(value, &end, 10);
            if (*value < '0' || *value > '9' || *end || errno || bytes != (size_t) bytes)
            {
                LOG_ERROR("--page-overlay-host-bytes requires a nonnegative byte count\n");
                return 1;
            }
            g_page_overlay_budget.limit = (size_t) bytes;
        }
        else if (strcmp(argv[i], "--rmm-pool-mb") == 0)
        {
            if (i + 1 >= argc || cuvs_parse_rmm_pool_mb(argv[++i], &g_rmm_pool_mb) != 0)
            {
                LOG_ERROR("--rmm-pool-mb requires a nonnegative integer MiB value\n");
                return 1;
            }
        }
#ifdef CUVS_PAGE_OVERLAY_GPU
        else if (strcmp(argv[i], "--page-overlay-gpu-min-rows") == 0)
        {
            if (i + 1 >= argc || cuvs_parse_rmm_pool_mb(argv[++i], &g_page_gpu_min_rows) != 0 ||
                g_page_gpu_min_rows > CUVS_PAGE_OVERLAY_MAX)
            {
                LOG_ERROR("--page-overlay-gpu-min-rows requires an integer from 0 to %u\n",
                          CUVS_PAGE_OVERLAY_MAX);
                return 1;
            }
        }
        else if (strcmp(argv[i], "--page-overlay-gpu-cache-mb") == 0)
        {
            if (i + 1 >= argc || cuvs_parse_rmm_pool_mb(argv[++i], &g_page_gpu_cache_mib) != 0 ||
                (uint64_t) g_page_gpu_cache_mib * 1024 * 1024 > SIZE_MAX)
            {
                LOG_ERROR("--page-overlay-gpu-cache-mb requires a nonnegative integer MiB value\n");
                return 1;
            }
        }
#endif
        else if (strcmp(argv[i], "--rmm-scratch-permille") == 0)
        {
            if (i + 1 >= argc ||
                cuvs_parse_scratch_permille(argv[++i], &g_scratch_permille) != 0)
            {
                LOG_ERROR("--rmm-scratch-permille requires an integer from 0 to %u\n",
                          CUVS_ADMISSION_RHO_PERMILLE_MAX);
                return 1;
            }
        }
        else if (strcmp(argv[i], "--rmm-scratch-cap-permille") == 0)
        {
            if (i + 1 >= argc ||
                cuvs_parse_scratch_permille(argv[++i], &g_scratch_cap_permille) != 0)
            {
                LOG_ERROR("--rmm-scratch-cap-permille requires an integer from 0 to %u\n",
                          CUVS_ADMISSION_RHO_PERMILLE_MAX);
                return 1;
            }
        }
        else if (strcmp(argv[i], "--rmm-scratch-cap-mb") == 0)
        {
            if (i + 1 >= argc ||
                cuvs_parse_scratch_cap_mb(argv[++i], &g_scratch_cap_mb) != 0)
            {
                LOG_ERROR("--rmm-scratch-cap-mb requires an integer from 0 to %u\n",
                          CUVS_ADMISSION_SCRATCH_CAP_MB_MAX);
                return 1;
            }
        }
        else if (strcmp(argv[i], "--rmm-build-headroom-permille") == 0)
        {
            if (i + 1 >= argc ||
                cuvs_lw_parse_build_headroom(argv[++i], &g_rmm_build_headroom_permille) != 0)
            {
                LOG_ERROR("--rmm-build-headroom-permille requires an integer from 0 to %u\n",
                          CUVS_RMM_BUILD_HEADROOM_PERMILLE_MAX);
                return 1;
            }
        }
        else if (strcmp(argv[i], "--rmm-pool-max-percent") == 0)
        {
            if (i + 1 >= argc ||
                cuvs_parse_rmm_pool_percent(argv[++i], &g_rmm_pool_max_percent) != 0)
            {
                LOG_ERROR("--rmm-pool-max-percent requires an integer from 1 to 100\n");
                return 1;
            }
        }
        else if (strcmp(argv[i], "--rmm-dedicated-stream") == 0)
        {
            const char *v = i + 1 < argc ? argv[++i] : "";
            if (!strcmp(v, "on")) g_rmm_dedicated_stream = 1;
            else if (!strcmp(v, "off")) g_rmm_dedicated_stream = 0;
            else
            {
                LOG_ERROR("--rmm-dedicated-stream requires on or off\n");
                return 1;
            }
        }
        else if (strcmp(argv[i], "--hnsw-auto-overflow") == 0)
        {
            if (i + 1 >= argc
                || (g_hnsw_auto_overflow = cuvs_hnsw_overflow_from_name(argv[++i])) == UINT32_MAX)
            {
                LOG_ERROR("--hnsw-auto-overflow requires ace or error\n");
                return 1;
            }
        }
        else if (strcmp(argv[i], "--hnsw-ace-build-quality") == 0)
        {
            if (i + 1 >= argc || cuvs_hnsw_ace_quality_parse(argv[++i], &g_hnsw_ace_quality))
            {
                LOG_ERROR("--hnsw-ace-build-quality requires auto or an SDK quality 0..%u\n",
                          CUVS_HNSW_ACE_QUALITY_MAX);
                return 1;
            }
        }
        else if (strcmp(argv[i], "--max-indexes") == 0 && i+1 < argc)
        {
            int n = atoi(argv[++i]);
            if (n >= 1)
                g_max_indexes = n;   /* registry working-set capacity */
        }
        else if (strncmp(argv[i], "--", 2) == 0 && cuvs_reclaim_flag_known(argv[i] + 2))
        {
            /* I3-B knobs KB-7..KB-27 (C6): strict values, startup refusal. */
            char err[256];
            const char *name = argv[i] + 2;
            if (i + 1 >= argc)
            {
                LOG_ERROR("--%s requires a value\n", name);
                return 1;
            }
            if (cuvs_reclaim_flag_set(&g_reclaim, name, argv[++i], err, sizeof(err)) != 0)
            {
                LOG_ERROR("%s\n", err);
                return 1;
            }
            int k = rt_index(name);
            if (k >= 0)
                snprintf(g_reclaim_src[k], sizeof(g_reclaim_src[k]), "flag");
        }
        else if (strcmp(argv[i], "--snapshot-uri") == 0 && i+1 < argc)
            strncpy(g_snapshot_uri, argv[++i], sizeof(g_snapshot_uri) - 1);
        else if (strcmp(argv[i], "--cluster-id") == 0 && i+1 < argc)
            strncpy(g_cluster_id, argv[++i], sizeof(g_cluster_id) - 1);
        else if (strcmp(argv[i], "--gcs-key-file") == 0 && i+1 < argc)
            strncpy(g_gcs_key_file, argv[++i], sizeof(g_gcs_key_file) - 1);
        else if (strcmp(argv[i], "--warmup-threads") == 0 && i+1 < argc)
        {
            int n = atoi(argv[++i]);
            if (n >= 1 && n <= 8)
                g_warmup_nthreads = n;
        }
        else if ((lw_flag = parse_lw_flag(argc, argv, &i)) != 0)
        {
            if (lw_flag < 0)
                return 1;   /* I4 knobs: out-of-range value refuses startup */
        }
        else if (strcmp(argv[i], "--gpu-devices") == 0 && i+1 < argc)
        {
            char buf[256];
            strncpy(buf, argv[++i], sizeof(buf) - 1);
            buf[sizeof(buf) - 1] = '\0';
            char *tok = strtok(buf, ",");
            while (tok && g_n_allowed_gpus < CUVS_MAX_GPUS)
            {
                g_allowed_gpus[g_n_allowed_gpus++] = atoi(tok);
                tok = strtok(NULL, ",");
            }
        }
    }

#ifdef CUVS_CAGRA_FOLD_ENABLED
    page_fold_configure();
#endif
    {
        char err[256], scope[32];
        if (cuvs_reclaim_params_check(&g_reclaim, err, sizeof(err)) != 0)
        {
            LOG_ERROR("%s\n", err);
            return 1;
        }
        cuvs_format_evict_scope(&g_reclaim.scope, scope, sizeof(scope));
        cuvs_peak_meter_set_enabled(g_reclaim.peak_meter);   /* KB-17, before the pool */
        LOG_INFO("pg_cuvs_server: rmm_peak_meter=%s\n", g_reclaim.peak_meter ? "on" : "off");
        LOG_INFO("pg_cuvs_server: cache policy build_evict_scope=%s reclaim_mode=%s "
                 "evict_min_idle_s=%lld evict_hit_bonus_s=%lld evict_hit_cap=%u "
                 "reclaim_high_pct=%u reclaim_low_pct=%u reclaim_tick_s=%lld pin_max_pct=%u "
                 "reclaim_free_bytes=%llu reclaim_free_max_pct=%u reclaim_free_window_min=%u "
                 "reclaim_floor_pct=%u load_soft_evict=%s reindex_self_replace=%s "
                 "usage_stats_file=%s\n",
                 scope, cuvs_reclaim_mode_name(g_reclaim.mode),
                 (long long)g_reclaim.t_min_s, (long long)g_reclaim.bonus_s,
                 g_reclaim.hits_cap, g_reclaim.hi_pct, g_reclaim.lo_pct,
                 (long long)g_reclaim.tick_s, g_reclaim.pin_max_pct,
                 (unsigned long long)g_reclaim.f_fixed, g_reclaim.f_cap_pct,
                 g_reclaim.window_min, g_reclaim.floor_pct,
                 g_reclaim.soft_evict ? "on" : "off", g_reclaim.self_replace ? "on" : "off",
                 g_reclaim.usage_file ? "on" : "off");
    }

    LOG_INFO("pg_cuvs_server: starting (socket=%s index-dir=%s snapshot=%s)\n",
            g_socket_path, g_index_dir,
            g_snapshot_uri[0] ? g_snapshot_uri : "disabled");

#ifdef __linux__
    /* #87 (DiD): SO_PEERCRED owner verification (finding 1) closes the
     * unlink-and-resquat attack, but only because every real segment's name
     * is CSPRNG-random and every fake one has the wrong uid. Neither defense
     * needs /dev/shm to be sticky (mode 1777) — but sticky is the standard
     * hardening for a shared tmpfs and worth a loud warning if it's missing,
     * since it also stops other unrelated tenants from touching each
     * other's files by name. */
    {
        struct stat st;
        if (stat("/dev/shm", &st) == 0 && !(st.st_mode & S_ISVTX))
            LOG_WARN("pg_cuvs_server: /dev/shm is not sticky (mode %o) — "
                      "any local user can unlink/replace another user's shm "
                      "segments; SO_PEERCRED owner checks (#87) still block "
                      "the daemon from trusting a resquatted segment, but "
                      "sticky /dev/shm (chmod +t) is recommended defense in depth\n",
                      (unsigned)(st.st_mode & 07777));
    }
#endif

    /* Install SIGTERM/SIGINT via sigaction WITHOUT SA_RESTART so a signal
     * interrupts a blocked accept() (returns -1/EINTR) and we can break out
     * of the loop to run graceful_shutdown() in the main thread. */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigterm_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  /* no SA_RESTART */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT,  &sa, NULL);

    /* 3S: ignore SIGPIPE so a client that disconnects mid-request (e.g. a backend
     * aborting a search on statement_timeout / query cancel) makes the reply
     * write() fail with EPIPE — the per-connection thread cleans up — instead of
     * killing the whole daemon (and every backend's GPU index). */
    signal(SIGPIPE, SIG_IGN);

    /* Phase 3C: initialize libcurl once for the process lifetime. Must be called
     * before any curl_easy_* or download/upload operations. */
    if (g_snapshot_uri[0] != '\0')
        curl_global_init(CURL_GLOBAL_DEFAULT);

    /* Phase 3E: GPU detection */
    g_n_gpus = cuvs_detect_gpus(g_gpus, CUVS_MAX_GPUS);
    if (g_n_gpus == 0)
    {
        LOG_ERROR("pg_cuvs_server: no CUDA GPUs detected\n");
        return 1;
    }
    /* Validate and deduplicate --gpu-devices against detected GPUs */
    for (int i = 0; i < g_n_allowed_gpus; i++)
    {
        if (g_allowed_gpus[i] >= g_n_gpus)
        {
            LOG_ERROR("pg_cuvs_server: --gpu-devices references GPU %d but only %d detected\n",
                      g_allowed_gpus[i], g_n_gpus);
            return 1;
        }
        for (int j = i + 1; j < g_n_allowed_gpus; j++)
        {
            if (g_allowed_gpus[i] == g_allowed_gpus[j])
            {
                for (int k = j; k < g_n_allowed_gpus - 1; k++)
                    g_allowed_gpus[k] = g_allowed_gpus[k + 1];
                g_n_allowed_gpus--;
                j--;
            }
        }
    }

    /* Allocate the index registry now that --max-indexes is known (calloc =
     * zero-initialized, matching the old static arrays). Done before
     * startup_load_indexes() and any registry use; never realloc'd afterward. */
    g_indexes      = calloc((size_t)g_max_indexes, sizeof(IndexEntry));
    g_cold_indexes = calloc((size_t)g_max_indexes, sizeof(ColdIndexEntry));
    if (!g_indexes || !g_cold_indexes)
    {
        LOG_ERROR("pg_cuvs_server: failed to allocate index registry (--max-indexes %d)\n",
                  g_max_indexes);
        return 1;
    }
    LOG_INFO("index registry capacity: %d (--max-indexes)\n", g_max_indexes);

    /* Install the per-device allocator before probes, persisted-index reloads,
     * warmup or worker threads can make the first RMM allocation. An explicit
     * zero keeps the old allocation path. Any failed init aborts startup. */
    /* Before the pool, probes, loads and warmup acquire any RAFT resource. */
    if (cuvs_rmm_set_dedicated_stream(g_rmm_dedicated_stream) != 0)
    {
        LOG_ERROR("RMM dedicated stream mode could not be applied before first GPU use\n");
        return 1;
    }
    LOG_INFO("RMM dedicated stream: %s (--rmm-dedicated-stream; default %s)\n",
             g_rmm_dedicated_stream ? "on" : "off",
             CUVS_RMM_DEDICATED_STREAM_DEFAULT ? "on" : "off");
    if (g_rmm_pool_mb > 0)
    {
        for (int i = 0; i < n_usable_gpus(); i++)
        {
            int dev = usable_gpu(i);
            CuvsRmmPoolStats stats;
            if (cuvs_rmm_pool_init(dev, (size_t)g_rmm_pool_mb * 1024 * 1024,
                                  g_rmm_pool_max_percent) != 0 ||
                cuvs_rmm_pool_stats(dev, &stats) != 0)
            {
                LOG_ERROR("GPU %d: RMM pool initialization failed (%u MiB)\n",
                          dev, g_rmm_pool_mb);
                return 1;
            }
            g_rmm_pool_limits[dev] = (size_t)stats.maximum_bytes;
        }
    }
    LOG_INFO("RMM initial pool reservation: %u MiB per GPU (0=disabled)\n", g_rmm_pool_mb);
#ifdef CUVS_PAGE_OVERLAY_GPU
    if (g_page_gpu_min_rows)
    {
        if (!g_rmm_pool_mb || !g_page_gpu_cache_mib)
        {
            LOG_ERROR("GPU page overlay scoring requires an RMM pool and a positive cache budget\n");
            return 1;
        }
        cuvs_page_overlay_gpu_init();
        LOG_INFO("GPU page overlay scoring: min_rows=%u cache_mib_per_gpu=%u\n",
                  g_page_gpu_min_rows, g_page_gpu_cache_mib);
    }
    const char *page_gpu_trace = getenv("CUVS_PAGE_OVERLAY_GPU_TRACE");

    g_page_gpu_trace = page_gpu_trace && strcmp(page_gpu_trace, "1") == 0;
#endif
    LOG_INFO("RMM maximum pool quota: %u%% of total device memory\n",
             g_rmm_pool_mb > 0 ? g_rmm_pool_max_percent : 0);
    LOG_INFO("CAGRA build scratch: rmm_scratch_permille=%u rmm_scratch_cap_permille=%u "
             "rmm_scratch_cap_mb=%u (ADR-091: IVF-PQ cap ceil(final x %u / 1000) + %u MiB; "
             "see cuvs_admission_contract.h for the per-algorithm model)\n", g_scratch_permille,
             g_scratch_cap_permille, g_scratch_cap_mb, g_scratch_cap_permille, g_scratch_cap_mb);
    LOG_INFO("CAGRA build pool headroom: rmm_build_headroom_permille=%u (%s)\n",
             g_rmm_build_headroom_permille, cuvs_ar8_startup_rule);
    LOG_INFO("HNSW auto overflow: %s (--hnsw-auto-overflow; default %s)\n",
             cuvs_hnsw_overflow_name(g_hnsw_auto_overflow),
             cuvs_hnsw_overflow_name(CUVS_HNSW_AUTO_OVERFLOW_DEFAULT));
    if (g_hnsw_ace_quality == CUVS_HNSW_ACE_QUALITY_AUTO)
        LOG_INFO("HNSW ACE build quality: auto (--hnsw-ace-build-quality; 16 x (SDK default "
                 "NN-descent iterations - 5) scaled with ef_construction)\n");
    else
        LOG_INFO("HNSW ACE build quality: %u (--hnsw-ace-build-quality; SDK ace "
                 "ef_construction %u for every ACE build)\n", g_hnsw_ace_quality,
                 g_hnsw_ace_quality * CUVS_HNSW_SDK_ACE_QUALITY_DIVISOR);
    /* I4: effective large_workspace knobs, then the host protection line. */
    LOG_INFO("managed large_workspace: cagra_build_overflow=%s managed_overcommit=%s "
             "lw_margin_permille=%u\n", cuvs_lw_overflow_name(g_cagra_build_overflow),
             g_managed_overcommit ? "on" : "off", g_managed_lw_margin_permille);
    apply_oom_score_adj("/proc/self/oom_score_adj");

    /* ADR-075 Phase 1: probe hardware + write the global cost-model profile. */
    write_hw_profile();

    /* Initialize per-device VRAM budgets.
     *
     * ADR-065: when --max-vram-mb is omitted, default to a conservative fraction
     * of each device's total VRAM rather than "unlimited" — an external operator
     * who doesn't set a budget should NOT be able to OOM the device. The budget
     * is enforced against the daemon's own per-index accounting (total_vram_used),
     * which is reliable (it knows what it allocated); the headroom fraction
     * reserves room for the untracked cuVS workspace + CUDA context. (We do NOT
     * trust raw cudaMemGetInfo for the budget — cuVS's async mempool caches freed
     * memory so the "free" figure understates real availability.) Explicit
     * runtime-unlimited is still available via pg_cuvs_set_vram_budget(0). */
    {
        int n = n_usable_gpus();
        for (int i = 0; i < n; i++)
        {
            int dev = usable_gpu(i);
            if (g_max_vram_bytes > 0)
                g_max_vram_per_gpu[dev] = g_max_vram_bytes;          /* explicit --max-vram-mb */
            else
                g_max_vram_per_gpu[dev] =
                    (size_t)(g_gpus[dev].total_vram_bytes * CUVS_DEFAULT_VRAM_FRACTION);
            LOG_INFO("GPU %d (%s): %.0f MB total, budget %.0f MB (%s)\n",
                     dev, g_gpus[dev].name,
                     g_gpus[dev].total_vram_bytes / (1024.0 * 1024),
                     g_max_vram_per_gpu[dev] / (1024.0 * 1024),
                     g_max_vram_bytes ? "explicit --max-vram-mb"
                                      : "default fraction of total");
        }
    }

    /* C6/CK-27: one effective model line after every flag and GPU budget
     * has been resolved. This reports provenance; it never changes policy. */
    {
        char scope[32], budgets[CUVS_MAX_GPUS * 24];
        size_t at = 0;
        cuvs_format_evict_scope(&g_reclaim.scope, scope, sizeof(scope));
        budgets[0] = '\0';
        for (int i = 0; i < n_usable_gpus(); i++)
            at += (size_t)snprintf(budgets + at, sizeof(budgets) - at, "%s%zu",
                i ? "," : "", g_max_vram_per_gpu[usable_gpu(i)] / (1024u * 1024u));
        LOG_INFO("build admission model: scratch_permille=%u validated_overflow_policy=%s "
                 "validated_rows=999000 validated_dim=768 validated_gpu=\"NVIDIA A100-SXM4-80GB\" "
                 "validated_quota_percent=50 scratch_cap_permille=%u scratch_cap_mb=%u "
                 "cap_validated_gpu=\"NVIDIA A100 80GB PCIe\" cap_validated_rows=10000-15000000 "
                 "cap_validated_dim=128-1536 cap_validated_igd=32-1024 "
                 "overflow=%s overcommit=%s lw_margin_permille=%u "
                 "evict_scope=%s hnsw_auto_overflow=%s dedicated_stream=%s peak_meter=%s "
                 "rmm_pool_mb=%u rmm_pool_max_percent=%u evict_min_idle_s=%lld "
                 "evict_hit_bonus_s=%lld evict_hit_cap=%u reclaim_high_pct=%u "
                 "reclaim_low_pct=%u reclaim_tick_s=%lld reclaim_mode=%s reclaim_free_bytes=%llu "
                 "reclaim_free_max_pct=%u reclaim_free_window_min=%u reclaim_floor_pct=%u "
                 "load_soft_evict=%s reindex_self_replace=%s usage_stats_file=%s pin_max_pct=%u "
                 "max_vram_mb=%s max_indexes=%d\n",
                 g_scratch_permille, cuvs_lw_overflow_name(CUVS_RMM_SCRATCH_VALIDATED_OVERFLOW_POLICY),
                 g_scratch_cap_permille, g_scratch_cap_mb,
                 cuvs_lw_overflow_name(g_cagra_build_overflow), g_managed_overcommit ? "on" : "off",
                 g_managed_lw_margin_permille, scope, cuvs_hnsw_overflow_name(g_hnsw_auto_overflow),
                 g_rmm_dedicated_stream ? "on" : "off", g_reclaim.peak_meter ? "on" : "off",
                 g_rmm_pool_mb, g_rmm_pool_max_percent, (long long)g_reclaim.t_min_s,
                 (long long)g_reclaim.bonus_s, g_reclaim.hits_cap, g_reclaim.hi_pct,
                 g_reclaim.lo_pct, (long long)g_reclaim.tick_s, cuvs_reclaim_mode_name(g_reclaim.mode),
                 (unsigned long long)g_reclaim.f_fixed, g_reclaim.f_cap_pct,
                 g_reclaim.window_min, g_reclaim.floor_pct, g_reclaim.soft_evict ? "on" : "off",
                 g_reclaim.self_replace ? "on" : "off", g_reclaim.usage_file ? "on" : "off",
                 g_reclaim.pin_max_pct, budgets, g_max_indexes);
        if (g_cagra_build_overflow != CUVS_RMM_SCRATCH_VALIDATED_OVERFLOW_POLICY)
            LOG_WARN("scratch model unvalidated: overflow=%s validated_overflow_policy=%s; "
                     "recalibrate scratch_permille for the active policy\n",
                     cuvs_lw_overflow_name(g_cagra_build_overflow),
                     cuvs_lw_overflow_name(CUVS_RMM_SCRATCH_VALIDATED_OVERFLOW_POLICY));
    }

    /* Load persisted indexes */
    (void)cuvs_hnsw_reap_workdirs(g_index_dir);
    startup_load_indexes();

    /* Per-device GPU warm-up so the first client query doesn't pay the
     * one-time CUDA context / RMM / cuBLAS / kernel init (hundreds of ms). */
    {
        int n = n_usable_gpus();
        for (int gi = 0; gi < n; gi++)
        {
            int dev = usable_gpu(gi);
            struct timespec w0, w1;
            clock_gettime(CLOCK_MONOTONIC, &w0);
            cuvs_warmup_device(dev);
            clock_gettime(CLOCK_MONOTONIC, &w1);
            double ms = (w1.tv_sec - w0.tv_sec) * 1000.0 +
                        (w1.tv_nsec - w0.tv_nsec) / 1e6;
            LOG_INFO("GPU %d warm-up done in %.0f ms\n", dev, ms);
        }
    }

    /* Create UDS socket */
    g_server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (g_server_fd < 0)
    {
        perror("socket");
        return 1;
    }

    unlink(g_socket_path);  /* remove stale socket if present */

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, g_socket_path, sizeof(addr.sun_path) - 1);

    if (bind(g_server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        perror("bind");
        return 1;
    }

    g_bound_socket_known = lstat(g_socket_path, &g_bound_socket) == 0 &&
                           S_ISSOCK(g_bound_socket.st_mode);
    chmod(g_socket_path, 0660);

    /* #224: every backend request opens its own connection, and a micro-batch
     * (cuvs.cagra_batch_wait_us / cuvs.bf_batch_wait_us) releases all of its
     * waiters with one broadcast, so up to a batch's worth of backends
     * (CUVS_BATCH_MAX) reconnect at the same instant. With the old backlog
     * of 32, 64 pgbench clients filled it and their connect() calls waited in
     * the kernel. This value only shortens that wait: the correctness fix is
     * the retrying connect wait in uds_connect_wait() (cuvs_ipc.c), since a
     * waiting connect() is still possible with any backlog. Linux silently caps the
     * value at net.core.somaxconn (4096 by default since Linux 5.4, 128
     * before); macOS caps it at kern.ipc.somaxconn. */
    if (listen(g_server_fd, PG_CUVS_LISTEN_BACKLOG) < 0)
    {
        perror("listen");
        return 1;
    }

    LOG_INFO("pg_cuvs_server: listening on %s\n", g_socket_path);

    /* #224: the kernel caps the backlog at net.core.somaxconn without an
     * error, so say so when the effective value cannot hold one batch of
     * reconnects. No /proc (macOS) or an unreadable value: say nothing. */
    {
        FILE *f = fopen("/proc/sys/net/core/somaxconn", "r");
        long  somaxconn;

        if (f)
        {
            if (fscanf(f, "%ld", &somaxconn) == 1)
            {
                long effective = somaxconn < PG_CUVS_LISTEN_BACKLOG
                               ? somaxconn : PG_CUVS_LISTEN_BACKLOG;
                if (effective < CUVS_BATCH_MAX)
                    LOG_WARN("pg_cuvs_server: listen backlog is %ld "
                             "(net.core.somaxconn=%ld), below one batch of %d "
                             "reconnects; raise net.core.somaxconn\n",
                             effective, somaxconn, CUVS_BATCH_MAX);
            }
            fclose(f);
        }
    }

    /* Phase 3D: spawn warmup worker threads. They process the queue populated
     * by startup_load_indexes() Pass 2 and by on-demand cache miss triggers.
     * Workers download from GCS and load into VRAM in background while the
     * daemon is already accepting queries. */
    if (g_snapshot_uri[0] != '\0')
    {
        for (int i = 0; i < g_warmup_nthreads; i++)
            if (pthread_create(&g_warmup_tids[g_warmup_started], NULL,
                               warmup_worker_thread, NULL) == 0)
                ++g_warmup_started;
        LOG_INFO("warmup: spawned %d worker threads\n", g_warmup_started);
    }

    /* Phase 3L-9: spawn the single BF micro-batch consumer. Always running but
     * inert until a request with a non-zero batch window is enqueued. */
    if (pthread_create(&g_reclaim_tid, NULL, reclaim_thread, NULL) == 0)
        g_reclaim_started = 1;
    else
        LOG_WARN("pg_cuvs_server: reclaim thread failed to start; no background reclaim\n");
    if (pthread_create(&g_batch_worker_tid, NULL, batch_worker_thread, NULL) == 0)
        g_batch_worker_started = 1;
    else
        LOG_ERROR("pg_cuvs_server: failed to spawn BF batch worker; "
                  "brute_force micro-batching disabled (immediate dispatch only)\n");

#ifdef CUVS_CAGRA_FOLD_ENABLED
    for (int i = 0; i < n_usable_gpus(); ++i)
    {
        int device = usable_gpu(i);

        if (pthread_create(&g_fold_threads[device], NULL, page_fold_thread, (void *) (intptr_t) device) == 0)
            g_fold_thread_started[device] = true;
        else
            LOG_WARN("[page_fold] could not start the producer for gpu=%d\n", device);
    }
#endif

    /* Accept loop */
    while (!g_shutdown)
    {
        int client_fd = accept(g_server_fd, NULL, NULL);
        if (client_fd < 0)
        {
            /* sigaction installed handlers WITHOUT SA_RESTART, so a SIGTERM/
             * SIGINT during accept() returns EINTR. We were signalled (or
             * g_shutdown was set between iterations) -> stop accepting. */
            if (errno == EINTR)
                break;
            if (!g_shutdown)
                perror("accept");
            break;
        }

        int *fd_ptr = malloc(sizeof(int));
        *fd_ptr = client_fd;

        pthread_t tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_create(&tid, &attr, connection_thread, fd_ptr);
        pthread_attr_destroy(&attr);
    }

    /* Run shutdown in the main thread, where locking, CUDA and I/O are safe. */
    graceful_shutdown();

#ifdef CUVS_PAGE_OVERLAY_GPU
    /* Detached connections can still hold GPU scoring or mirror references.
     * Let process exit retire them and the CUDA context together, after the
     * existing index saves and socket cleanup. */
    if (g_page_gpu_min_rows)
        _Exit(EXIT_SUCCESS);
#endif

    return 0;
}
