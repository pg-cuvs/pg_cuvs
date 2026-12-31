#pragma once

/*
 * cuvs_util.h — shared, dependency-free helpers for pg_cuvs.
 *
 * This header is included by the PostgreSQL extension (pg_cuvs.c), the
 * standalone GPU daemon (pg_cuvs_server.c), the IPC client (cuvs_ipc.c),
 * and a standalone unit-test binary. It MUST NOT pull in PostgreSQL,
 * CUDA, or cuVS headers — only the C standard headers below.
 */

#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <stdbool.h>

#include "cuvs_admission_contract.h"

/* Strict daemon CLI parser: MiB, 0=disabled, bounded for size_t and the
 * read-only integer GUC reporting the applied setting. Returns 0 on success. */
#ifdef __cplusplus
extern "C" {
#endif
int cuvs_parse_rmm_pool_mb(const char *value, uint32_t *mb_out);
int cuvs_parse_rmm_pool_percent(const char *value, uint32_t *percent_out);
/* Shorten a RAFT CUDA error ("CUDA error encountered at: file=<path> line=N: call=..., Reason=<code>:<text>\n...")
 * to "<code>:<text> at <file basename>:N", so the reason of a failed GPU search fits the daemon's 128-byte
 * reply field; any other text is copied as is (truncated to outlen). */
void cuvs_condense_search_error(const char *what, char *out, size_t outlen);
/* --rmm-scratch-permille: decimal 0..CUVS_ADMISSION_RHO_PERMILLE_MAX (C3 rho).
 * Returns 0, or -1 leaving *permille_out untouched. */
int cuvs_parse_scratch_permille(const char *value, uint32_t *permille_out);
/* --rmm-scratch-cap-mb: decimal 0..CUVS_ADMISSION_SCRATCH_CAP_MB_MAX (ADR-091).
 * Returns 0, or -1 leaving *mb_out untouched. */
int cuvs_parse_scratch_cap_mb(const char *value, uint32_t *mb_out);
/* --gpu-devices: comma-separated decimal CUDA device ids, each below CUVS_MAX_GPUS
 * and listed once, at most max_ids of them. Returns the number of ids written to
 * ids[], or -1 with the reason in err (ids[] then undefined). Whether each id exists
 * on this host is checked later, after GPU detection. */
int cuvs_parse_gpu_devices(const char *value, int *ids, int max_ids, char *err, size_t errlen);

/* Pool quota is aligned to RMM's 256-byte allocation boundary. A zero quota
 * in the headroom helper means the legacy, unpooled path. */
size_t cuvs_rmm_pool_max_bytes(size_t total_bytes, uint32_t percent);
size_t cuvs_rmm_pool_headroom(size_t physical_free, size_t async_reclaimable,
                              size_t quota, size_t reserved, size_t used);
#ifdef __cplusplus
}
#endif

/* ----------------------------------------------------------------
 * Leveled logging macros (PG-free; stderr only).
 *
 * ERROR/WARN/INFO are UNCONDITIONAL — they always print. Only DEBUG is
 * gated behind PG_CUVS_DEBUG (hot-path trace only). Each macro prepends a
 * level tag to the caller's printf format string. Callers must pass a
 * string literal as the first argument (the format), e.g.
 *     LOG_ERROR("save_index FAILED for %u/%u\n", db, idx);
 *
 * The "[TAG] " fmt concatenation requires a string-literal format and the
 * ##__VA_ARGS__ GNU extension (available under both -std=gnu11 for the
 * daemon and gcc for the PGXS .so build).
 * ---------------------------------------------------------------- */
#ifndef PG_CUVS_DEBUG
#define PG_CUVS_DEBUG 0
#endif

#define LOG_ERROR(fmt, ...) \
    do { fprintf(stderr, "[ERROR] " fmt, ##__VA_ARGS__); } while (0)
#define LOG_WARN(fmt, ...) \
    do { fprintf(stderr, "[WARN] " fmt, ##__VA_ARGS__); } while (0)
#define LOG_INFO(fmt, ...) \
    do { fprintf(stderr, "[INFO] " fmt, ##__VA_ARGS__); } while (0)
#define LOG_DEBUG(fmt, ...) \
    do { if (PG_CUVS_DEBUG) fprintf(stderr, "[DEBUG] " fmt, ##__VA_ARGS__); } while (0)

/* ----------------------------------------------------------------
 * TID encode/decode (heap TID <-> uint64 block<<16|offset)
 * ---------------------------------------------------------------- */
static inline uint64_t
cuvs_tid_encode(uint32_t block, uint16_t offset)
{
    return ((uint64_t)block << 16) | (uint64_t)offset;
}

static inline void
cuvs_tid_decode(uint64_t tid, uint32_t *block, uint16_t *offset)
{
    *block  = (uint32_t)(tid >> 16);
    *offset = (uint16_t)(tid & 0xFFFF);
}

/* ----------------------------------------------------------------
 * Fail-closed filter-frame gate (ADR-063 tenant isolation): a search
 * request that names a TID whitelist (n_filter_tids > 0) but for which the
 * whitelist itself is unavailable (bad/empty shm key, failed mmap, ...)
 * must be refused rather than silently answered with unfiltered rows.
 * Pure decision, no I/O -- callers keep their own status code for the
 * refusal.
 * ---------------------------------------------------------------- */
bool cuvs_filter_frame_refuses(uint32_t n_filter_tids, bool filter_available);

/* ----------------------------------------------------------------
 * Index filename parsing: "<db_oid>_<index_oid>.cagra"
 * Returns 0 on success, -1 otherwise.
 * ---------------------------------------------------------------- */
int cuvs_parse_index_filename(const char *name, uint32_t *db_oid, uint32_t *index_oid);

/* ----------------------------------------------------------------
 * IPC status code -> human-readable string (see cuvs_ipc.h CUVS_STATUS_*)
 * ---------------------------------------------------------------- */
const char *cuvs_status_str(int status);

/* Opclass name -> CUVS_METRIC_* (cuvs_ipc.h); -1 if unrecognized. */
int cuvs_metric_from_opclass_name(const char *name);
void cuvs_u64_sort(uint64_t *values, size_t n);
int  cuvs_u64_contains(const uint64_t *sorted_values, size_t n, uint64_t target);

/* ----------------------------------------------------------------
 * Latency histogram (per-index, daemon-side). Log2-spaced fixed buckets:
 * bucket 0 = {0 us}; bucket k (k>=1) covers [2^(k-1), 2^k) us. 32 buckets
 * span up to ~2^31 us (~35 min), which comfortably bounds any GPU search.
 * Percentiles are approximate (bucket upper edge) — adequate for
 * monitoring, not for precise SLA accounting. Pure, PG/GPU-free.
 * ---------------------------------------------------------------- */
#define CUVS_LAT_BUCKETS 32

/* Bucket index for a latency in microseconds (clamped to [0, CUVS_LAT_BUCKETS-1]). */
uint32_t cuvs_lat_bucket_index(uint32_t us);

/* q-quantile (q in [0,1]) over a CUVS_LAT_BUCKETS-wide histogram, returned as
 * the containing bucket's upper-edge latency in us. Returns 0 for an empty
 * histogram. nbuckets lets the unit test pass smaller arrays. */
uint32_t cuvs_lat_percentile(const uint32_t *buckets, int nbuckets, double q);

/* ----------------------------------------------------------------
 * Versioned, checksummed .tids on-disk sidecar format.
 *
 * Layout: [CuvsTidsHeader (32 bytes)] [n_vecs * uint64_t TID body].
 * LITTLE-ENDIAN ONLY: the daemon is x86-64 and the Makefile sets
 * RAFT_SYSTEM_LITTLE_ENDIAN=1; no byte-swap is performed. Legacy
 * headerless .tids files are intentionally rejected by the magic check
 * (pre-1.0, no shipped users -> reREINDEX such indexes).
 * ---------------------------------------------------------------- */
#define CUVS_TIDS_MAGIC    0x53444954u   /* 'TIDS' little-endian */
#define CUVS_TIDS_VERSION  1u
#define CUVS_TIDS_MAX_VECS 1000000000LL  /* sanity cap on n_vecs */

typedef struct CuvsTidsHeader {
    uint32_t magic;
    uint32_t version;
    int64_t  n_vecs;
    uint32_t dim;
    uint32_t metric;
    uint32_t body_crc32;   /* crc32 over n_vecs*8 bytes of TID body */
    uint32_t reserved;     /* must be 0 */
} CuvsTidsHeader;          /* 32 bytes, LE-only, x86-64 daemon */

/* Standard table-based CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320). */
/* C linkage, so a C++ translation unit that includes this header and calls
 * these functions links against the C symbols. (cuvs_wrapper.cu includes it
 * for the CUVS_HWPROBE_* bits and does not call them.) */
#ifdef __cplusplus
extern "C" {
#endif
#define CUVS_MANIFEST_MAGIC 0x54464e4du   /* 'MNFT' little-endian */
#define CUVS_MANIFEST_FMT   1u
#define CUVS_MANIFEST_BYTES 76
#define CUVS_MANIFEST_BODY  56

#define CUVS_KIND_CAGRA 1u
#define CUVS_KIND_FLAT  2u
#define CUVS_KIND_SHARD 3u
#define CUVS_KIND_IVFPQ 4u
#define CUVS_MANIFEST_F_VECTORS 1u   /* g<G>.vectors belongs to the generation */
#define CUVS_MANIFEST_F_HNSW    2u   /* g<G>.hnsw belongs to the generation */

typedef struct CuvsGenManifest {
    uint64_t mv;
    uint64_t g;
    uint64_t dl;
    uint32_t kind;
    uint32_t shard_count;
    int64_t  n_vecs;
    uint32_t tids_crc;
    uint32_t cagra_ident;
    uint32_t flags;
} CuvsGenManifest;

/* Why a manifest was refused (cuvs_manifest_decode). */
#define CUVS_MANIFEST_E_LEN    (-1)   /* shorter or longer than 76 bytes */
#define CUVS_MANIFEST_E_MAGIC  (-2)
#define CUVS_MANIFEST_E_FMT    (-3)   /* unknown format version: fail closed */
#define CUVS_MANIFEST_E_SIZE   (-4)   /* size field != 56 or a pad field != 0 */
#define CUVS_MANIFEST_E_CRC    (-5)
#define CUVS_MANIFEST_E_FIELDS (-6)   /* kind, shard_count, g, dl or n_vecs out of range */

int cuvs_manifest_encode(const CuvsGenManifest *m, unsigned char out[CUVS_MANIFEST_BYTES]);
int cuvs_manifest_decode(const unsigned char *buf, size_t len, CuvsGenManifest *m);
int cuvs_gen_path(char *out, size_t n, const char *dir, uint32_t db_oid,
                  uint32_t index_oid, uint64_t g, const char *ext);
uint64_t cuvs_random_u64(void);
int shard_generation_record(const char *dir, uint32_t db, uint32_t idx,
                            uint32_t rfn, CuvsGenManifest *m, int create);
int cuvs_gc_shard_generations_at(const char *root_dir, uint32_t db_oid, uint32_t index_oid,
                                 uint32_t keep_rfn, uint32_t resident_rfn,
                                 int active_inflight, int pinned, int *pruned_out);
uint32_t cuvs_crc32(const void *data, size_t len);

/* Streaming CRC-32 for data that does not fit in one buffer (e.g. a large
 * .cagra artifact read in chunks). Usage:
 *     uint32_t s = cuvs_crc32_stream_begin();
 *     s = cuvs_crc32_stream_update(s, buf, n);   // repeat per chunk
 *     uint32_t crc = cuvs_crc32_stream_end(s);
 * cuvs_crc32(d,n) == end(update(begin(), d, n)). */
uint32_t cuvs_crc32_stream_begin(void);
uint32_t cuvs_crc32_stream_update(uint32_t state, const void *data, size_t len);
uint32_t cuvs_crc32_stream_end(uint32_t state);

/* crc of A||B from crc(A), crc(B) and |B| (final crc values, zlib's
 * crc32_combine). |B| == 0 returns crc1. */
uint32_t cuvs_crc32_combine(uint32_t crc1, uint32_t crc2, size_t len2);

/* Chunked parallel crc: equals cuvs_crc32(data, len). The calling thread
 * works too and at most nthreads - 1 helpers are started (nthreads <= 1 or
 * a single chunk runs inline). Daemon-only: do not call from a PostgreSQL
 * backend. chunk == 0 means CUVS_CRC_CHUNK_BYTES. */
#define CUVS_CRC_CHUNK_BYTES ((size_t)8 << 20)
#define CUVS_CRC_MAX_THREADS 64
uint32_t cuvs_crc32_parallel(const void *data, size_t len, int nthreads);
uint32_t cuvs_crc32_parallel_ex(const void *data, size_t len, int nthreads, size_t chunk);

/* Threads for latency-critical crc verification: clamp(ncpu / 3, 2, 8).
 * On six or more cores a verifier leaves at least two thirds of them to the
 * rest of the daemon, including a GPU build that runs at the same time; below
 * that the floor of two threads takes a larger share (all of a two-core host). */
int cuvs_crc_threads(int ncpu);
#ifdef __cplusplus
}
#endif

/* Write header + TID body to an open FILE*. Returns 0 on success, -1 on a
 * short/failed fwrite. Caller is responsible for fflush/fsync/rename. */
int cuvs_tids_write(FILE *f, int64_t n_vecs, uint32_t dim, uint32_t metric,
                    const uint64_t *tids);

/* Read + validate a .tids file from an open FILE*. On success returns 0,
 * fills *hdr_out, and allocates *tids_out via malloc (caller frees).
 * Validates magic, version, n_vecs range (0 < n_vecs <= CUVS_TIDS_MAX_VECS),
 * full body read, and body crc32. On any failure returns -1 and frees only
 * what it allocated (leaving *tids_out NULL). */
int cuvs_tids_read(FILE *f, CuvsTidsHeader *hdr_out, uint64_t **tids_out);

/* ----------------------------------------------------------------
 * Versioned, checksummed .vectors sidecar (Phase 3L brute-force mode).
 *
 * Holds the raw row-major vector matrix so the daemon can build a resident
 * GPU brute-force index (CuvsBfIndex) for exact search, independent of the
 * CAGRA graph. Mirrors the .tids format: same header shape plus a crc32 over
 * the body, little-endian only. base_tids_crc32 ties this sidecar to its
 * build's .tids body_crc32 (generation token, like .delta/.shards): a REINDEX
 * rewrites the .tids and changes that crc, so a torn build (new .tids, stale
 * .vectors) is detected at load and brute_force fails closed until REINDEX.
 *
 * Layout: [CuvsVectorsHeader (36 bytes)] [n_vecs * dim * float32 body].
 * LITTLE-ENDIAN ONLY, x86-64 daemon.
 * ---------------------------------------------------------------- */
#define CUVS_VECTORS_MAGIC   0x53434556u   /* 'VECS' little-endian */
#define CUVS_VECTORS_VERSION 1u
#define CUVS_VECTORS_MAX_DIM 65535u        /* sanity cap on dim (corrupt header) */

typedef struct CuvsVectorsHeader {
    uint32_t magic;
    uint32_t version;
    int64_t  n_vecs;
    uint32_t dim;
    uint32_t metric;
    uint32_t body_crc32;      /* crc32 over n_vecs*dim*4 bytes of float body */
    uint32_t base_tids_crc32; /* sibling .tids body_crc32 @ build (generation token) */
    uint32_t reserved;        /* must be 0 */
} CuvsVectorsHeader;          /* 36 bytes, LE-only, x86-64 daemon */

/* Write header + float body to an open FILE*. base_tids_crc32 is the build's
 * .tids body_crc32 (generation token). Returns 0 on success, -1 on a
 * short/failed fwrite. Caller is responsible for fflush/fsync/rename. */
int cuvs_vectors_write(FILE *f, int64_t n_vecs, uint32_t dim, uint32_t metric,
                       uint32_t base_tids_crc32, const float *vecs);

/* ADR-059: write the .vectors sidecar from N partitions (part_vecs[i] is
 * [n_each[i]][dim], concatenated in order) without a contiguous host copy.
 * Body crc32 is streamed over the partitions. Output is byte-identical to
 * cuvs_vectors_write over the concatenated corpus. Returns 0 / -1. */
int cuvs_vectors_write_multi(FILE *f, const int64_t *n_each, int n_parts,
                             uint32_t dim, uint32_t metric,
                             uint32_t base_tids_crc32, const float *const *part_vecs);

/* Read + validate a .vectors file from an open FILE*. On success returns 0,
 * fills *hdr_out, and allocates *vecs_out via malloc (caller frees). Validates
 * magic, version, n_vecs range (0 < n_vecs <= CUVS_TIDS_MAX_VECS), dim range
 * (0 < dim <= CUVS_VECTORS_MAX_DIM), reserved==0, a file long enough for
 * the body, full body read, and body crc32. On failure leaves *vecs_out NULL
 * and returns
 *   CUVS_VECTORS_READ_BAD (-1): the content is defective (magic, version,
 *     n_vecs or dim range, reserved, body crc, or a file shorter than the
 *     header's n_vecs * dim floats); the same file fails again;
 *   CUVS_VECTORS_READ_IO  (-2): a resource or I/O failure (malloc, a short
 *     header, a short body read on a stream whose size cannot be found by
 *     seeking, read error); a retry can succeed.
 * hdr_out is filled only on success. */
#define CUVS_VECTORS_READ_BAD (-1)
#define CUVS_VECTORS_READ_IO  (-2)
int cuvs_vectors_read(FILE *f, CuvsVectorsHeader *hdr_out, float **vecs_out);

/* ----------------------------------------------------------------
 * Versioned, checksummed hardware profile (ADR-075 cost-model v2, Phase 1).
 *
 * GLOBAL (one per deployment, not per-index) sidecar `<index_dir>/cuvs_hw_profile`
 * written once by the daemon at boot after GPU detection. Holds measured PHYSICAL
 * constants (bandwidths/latencies) that the cost model will consume per deployment
 * so coefficients are not baked to one machine. Self-contained: all data is in the
 * struct (no separate body), so body_crc32 covers all bytes AFTER it (probe_status
 * onward). LITTLE-ENDIAN ONLY, x86-64 daemon. The planner reads + validates this
 * cheaply at plan time (no CUDA/IPC); any mismatch -> caller uses compiled DEFAULTs.
 * ---------------------------------------------------------------- */
#define CUVS_HWPROFILE_MAGIC   0x46505748u   /* 'HWPF' little-endian */
/* v1: link_bw/hbm_bw/gpu_bf_tput/ipc_rtt (136 bytes).
 * v2: + cpu_dist_tput + gpu_cagra_lat_us (152 bytes) for the physical cost model
 *     (ADR-075 Phase 2). The reader accepts v1 (older daemon) and zero-fills the
 *     v2 tail with DEFAULTs + clear bits, so the planner falls back to legacy. */
#define CUVS_HWPROFILE_VERSION 2u

/* probe_status bits: set = field measured on this hardware; clear = compiled DEFAULT. */
#define CUVS_HWPROBE_LINK_BW   0x1u
#define CUVS_HWPROBE_HBM_BW    0x2u
#define CUVS_HWPROBE_BF_TPUT   0x4u
#define CUVS_HWPROBE_IPC_RTT   0x8u
#define CUVS_HWPROBE_CPU_DIST  0x10u  /* v2: CPU L2-distance throughput measured */
#define CUVS_HWPROBE_CAGRA_LAT 0x20u  /* v2: CAGRA per-query graph-search latency measured */

typedef struct CuvsHwProfile {
    uint32_t magic;
    uint32_t version;
    uint32_t body_crc32;       /* crc32 over all bytes AFTER this field (probe_status..end) */
    /* --- crc-covered body starts here --- */
    uint32_t probe_status;     /* CUVS_HWPROBE_* bits */
    char     gpu_name[64];     /* primary GPU name (CuvsGpuDeviceInfo.name); env/identity tag */
    uint32_t n_gpus;
    uint32_t reserved;         /* must be 0 */
    int64_t  total_vram_bytes; /* primary GPU total VRAM */
    int64_t  measured_at;      /* epoch seconds at probe time */
    double   link_bw_bpus;     /* CPU<->GPU H2D bandwidth, bytes per microsecond */
    double   hbm_bw_bpus;      /* GPU device memory bandwidth, bytes per microsecond */
    double   gpu_bf_tput;      /* brute-force throughput, (vectors*dim) per microsecond */
    double   ipc_rtt_us;       /* loopback IPC round-trip, microseconds */
    /* --- v2 tail (ADR-075 Phase 2); v1 readers/files treat these as DEFAULT --- */
    double   cpu_dist_tput;    /* CPU L2-distance throughput, (vectors*dim) per microsecond */
    double   gpu_cagra_lat_us; /* CAGRA per-query graph-search latency floor, microseconds */
} CuvsHwProfile;               /* fixed-size POD, naturally aligned, LE-only */

/* Byte sizes of each on-disk version (for the version-conditional read). */
#define CUVS_HWPROFILE_SZ_V1   (offsetof(CuvsHwProfile, cpu_dist_tput))
#define CUVS_HWPROFILE_SZ_V2   (sizeof(CuvsHwProfile))

/* Stamp magic/version + body_crc32 on *p (body fields already filled) and fwrite
 * it. Returns 0 / -1. Caller does fflush/fsync/rename. */
int cuvs_hw_profile_write(FILE *f, CuvsHwProfile *p);

/* Read + validate a cuvs_hw_profile from an open FILE*. Validates magic, version,
 * reserved==0, and body crc32. On success returns 0 and fills *out; on any
 * failure returns -1 (caller falls back to compiled DEFAULT coefficients). */
int cuvs_hw_profile_read(FILE *f, CuvsHwProfile *out);

/* Conservative DEFAULT coefficients used when no measured profile is present.
 * Shared by the daemon (pre-probe seed) and the planner (fallback) so 'default'
 * behavior is consistent. bytes-per-microsecond unless noted. */
#define CUVS_HWP_DEFAULT_LINK_BW   12000.0      /* ~12 GB/s (PCIe floor) */
#define CUVS_HWP_DEFAULT_HBM_BW    1000000.0    /* ~1 TB/s floor */
#define CUVS_HWP_DEFAULT_BF_TPUT   1000.0       /* (vectors*dim) per microsecond */
#define CUVS_HWP_DEFAULT_IPC_RTT   500.0        /* microseconds */
#define CUVS_HWP_DEFAULT_CPU_DIST  200.0        /* CPU (vectors*dim) per microsecond */
#define CUVS_HWP_DEFAULT_CAGRA_LAT 1000.0       /* CAGRA graph-search latency, microseconds */

/* ----------------------------------------------------------------
 * Versioned, checksummed .shards manifest (Phase 3F multi-GPU sharding).
 *
 * Marks a logical CAGRA index as split into N standalone CAGRA shard
 * artifacts (`<db>_<idx>.s%03u.cagra`), each a contiguous build-order range
 * of the global `.tids`. The manifest is the commit marker: a build renames
 * all shard `.cagra` + global `.tids` first, then renames `.shards` last.
 * Reload refuses a logical sharded index unless the manifest validates AND
 * its base_tids_crc32 matches the current `.tids` body_crc32 (generation).
 *
 * Layout: [CuvsShardsHeader (40 bytes)] [shard_count * CuvsShardRecord (40)].
 * LITTLE-ENDIAN ONLY, like .tids. The record body has its own crc32 in the
 * header. cuvs_shards_read also enforces two semantic invariants so a
 * structurally-valid-but-incoherent manifest fails closed: shard offsets are
 * contiguous from 0 and the per-shard n_vecs sum to the header n_vecs.
 * ---------------------------------------------------------------- */
#define CUVS_SHARDS_MAGIC   0x53524853u   /* 'SHRS' little-endian */
#define CUVS_SHARDS_VERSION 1u
#define CUVS_SHARDS_MAX     256           /* sanity cap on shard_count */

typedef struct CuvsShardsHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t shard_count;
    uint32_t base_tids_crc32;  /* global .tids body_crc32 — generation token */
    int64_t  n_vecs;           /* total vectors across all shards (== .tids n_vecs) */
    uint32_t dim;
    uint32_t metric;
    uint32_t body_crc32;       /* crc32 over shard_count * CuvsShardRecord */
    uint32_t reserved;         /* must be 0 */
} CuvsShardsHeader;            /* 40 bytes, LE-only */

typedef struct CuvsShardRecord {
    uint32_t shard_id;
    uint32_t gpu_device_id;    /* GPU assigned at build (advisory; reload re-places) */
    int64_t  tid_offset;       /* global TID start offset of this shard's [start,end) */
    int64_t  n_vecs;           /* vectors in this shard */
    uint32_t dim;
    uint32_t metric;
    uint32_t artifact_crc32;   /* crc32 of the shard's .cagra file bytes */
    uint32_t reserved;         /* must be 0 */
} CuvsShardRecord;             /* 40 bytes, LE-only */

/* Write manifest header + record body to an open FILE*. Sets magic/version/
 * body_crc32/reserved internally from (shard_count, n_vecs, dim, metric,
 * base_tids_crc32, recs). Returns 0 on success, -1 on a short/failed fwrite.
 * Caller fflush/fsync/renames. */
int cuvs_shards_write(FILE *f, uint32_t shard_count, int64_t n_vecs,
                      uint32_t dim, uint32_t metric, uint32_t base_tids_crc32,
                      const CuvsShardRecord *recs);

/* Read + validate a .shards manifest. On success returns 0, fills *hdr_out,
 * and allocates *recs_out via malloc (caller frees). Validates magic, version,
 * reserved==0, shard_count in [1,CUVS_SHARDS_MAX], n_vecs/dim ranges, full
 * body read, body crc32, AND the semantic invariants (contiguous offsets from
 * 0, per-shard n_vecs sum == header n_vecs, each record reserved==0). On any
 * failure returns -1 and leaves *recs_out NULL. */
int cuvs_shards_read(FILE *f, CuvsShardsHeader *hdr_out, CuvsShardRecord **recs_out);

/* Decide how many shards a logical CAGRA index needs (Phase 3G auto count).
 * Pure arithmetic over the daemon's runtime inputs; no CUDA. Returns 1 for
 * unsharded (fits one GPU / unknown budget / too small), 2..max_shards for a
 * split, or 0 when it cannot fit even maximally sharded (caller fails closed).
 * `needed` bytes mirror estimate_vram_bytes(): n_vecs*(dim*4 + 64). */
int cuvs_auto_shard_count(int64_t n_vecs, int dim, size_t per_gpu_budget_bytes,
                          int n_gpus, int max_shards);

/* ----------------------------------------------------------------
 * Versioned .delta pending-insert sidecar (Phase 3A).
 *
 * Layout: [CuvsDeltaHeader (32 bytes)] [n_rows * record], each record being
 * { uint64_t tid; float vec[dim]; } (fixed width = 8 + dim*4 bytes). Holds
 * vectors inserted/updated since the base CAGRA build so a query can merge GPU
 * base candidates with CPU-exact delta candidates without a rebuild.
 *
 * LITTLE-ENDIAN ONLY, like .tids. Corruption (e.g. a truncated file) is caught
 * by a file-size check: the body must be exactly n_rows*record_bytes. There is
 * deliberately no whole-body CRC — appends must stay O(1), and a CRC recomputed
 * over the growing body on every insert would be O(n^2). base_tids_crc32 ties a
 * delta to its base build's .tids body_crc32; a REINDEX rewrites the base and
 * changes that CRC, so a leftover delta is detected as a generation mismatch.
 * ---------------------------------------------------------------- */
#define CUVS_DELTA_MAGIC   0x544c4544u   /* 'DELT' little-endian */
#define CUVS_DELTA_VERSION 1u

typedef struct CuvsDeltaHeader {
    uint32_t magic;
    uint32_t version;
    int64_t  n_rows;
    uint32_t dim;
    uint32_t metric;
    uint32_t base_tids_crc32;  /* .tids body_crc32 at delta creation (generation) */
    uint32_t reserved;         /* must be 0 */
} CuvsDeltaHeader;             /* 32 bytes, LE-only, x86-64 daemon */

/* Bytes per delta record for a given dim: TID (uint64) + dim float32s. */
static inline size_t
cuvs_delta_record_bytes(uint32_t dim)
{
    return sizeof(uint64_t) + (size_t) dim * sizeof(float);
}

/* Initialize a fresh (empty) delta header. */
void cuvs_delta_header_init(CuvsDeltaHeader *h, uint32_t dim, uint32_t metric,
                            uint32_t base_tids_crc32);

/* Validate a delta header against the actual body byte count (file size minus
 * sizeof(CuvsDeltaHeader)). Checks magic/version/reserved/dim, n_rows range,
 * and that body_bytes == n_rows * record_bytes exactly. Returns 0 if valid,
 * -1 otherwise. Pure (no I/O). */
int cuvs_delta_validate(const CuvsDeltaHeader *h, int64_t body_bytes);

/* Read + validate just the delta header from an open FILE* (does not read the
 * body). Returns 0 and fills *out on magic/version/reserved success; -1 on a
 * short read or bad fields. The body-size check is the caller's job (it has
 * the file size) via cuvs_delta_validate. */
int cuvs_delta_read_header(FILE *f, CuvsDeltaHeader *out);

/* ----------------------------------------------------------------
 * Versioned .tombstone sidecar (Phase 3A-4).
 *
 * Layout: [CuvsTombstoneHeader (32 bytes)] [n_entries * CuvsTombstoneRecord].
 * Records dead TIDs from DELETE/UPDATE-old so base CAGRA results can be
 * filtered before merge. The backend does snapshot-aware filtering using
 * delete_xid (the daemon has no MVCC knowledge). Tied to a base build via
 * base_tids_crc32, like .delta.
 *
 * A heap slot is reused after VACUUM, so a TID alone does not name a graph
 * item. A record also carries a bound h: the rows of the index on disk (the
 * .tids plus the extend journal) when VACUUM read them. The dead items of that
 * TID are at positions below h; a row EXTEND adds later is at h or above. EXTEND
 * and a save only append to the positions; a compaction renumbers them, and so
 * does a build. The header records the .tids the file was started on
 * (base_tids_crc32, base_n_vecs): while the first base_n_vecs positions still
 * have that crc32, the bounds are positions of the current numbering. Files
 * written by older versions have zeros there; their records are applied by TID.
 *
 * A compaction absorbs the records into the files it saves, then removes the
 * file. The backend writes this file and the daemon may run as another user, so
 * the compaction does not write into it: before its save it writes
 * "<db>_<idx>.absorbed" (see below), and a file left behind by an end of the
 * daemon between the save and the unlink can be told from one whose save never
 * happened.
 * ---------------------------------------------------------------- */
#define CUVS_TOMBSTONE_MAGIC   0x424D4F54u  /* 'TOMB' little-endian */
#define CUVS_TOMBSTONE_VERSION 1u

typedef struct CuvsTombstoneHeader {
    uint32_t magic;
    uint32_t version;
    int64_t  n_entries;
    uint32_t base_tids_crc32;
    uint32_t reserved;          /* must be 0 */
    uint64_t base_n_vecs;       /* rows of the .tids under base_tids_crc32; 0 = not recorded */
} CuvsTombstoneHeader;          /* 32 bytes */

typedef struct CuvsTombstoneRecord {
    uint64_t tid;               /* heap TID of the dead tuple */
    uint64_t delete_xid;        /* low 32 bits: xact ID that deleted/updated this tuple;
                                 * high 32 bits: the bound h (0 = none, remove by TID) */
} CuvsTombstoneRecord;          /* 16 bytes */

void cuvs_tombstone_header_init(CuvsTombstoneHeader *h, uint32_t base_tids_crc32);
int  cuvs_tombstone_validate(const CuvsTombstoneHeader *h, int64_t body_bytes);
int  cuvs_tombstone_read_header(FILE *f, CuvsTombstoneHeader *out);

/* A record's delete_xid word: the xid and the bound h (h <= CUVS_TIDS_MAX_VECS fits in 32 bits). */
static inline uint64_t
cuvs_tombstone_xid_word(uint32_t xid, int64_t bound)
{
    return ((uint64_t) bound << 32) | xid;
}

/* The position below which a record's TID is dead; INT64_MAX (every position) for a record without one. */
static inline int64_t
cuvs_tombstone_bound(const CuvsTombstoneRecord *r)
{
    uint32_t h = (uint32_t) (r->delete_xid >> 32);

    return h ? (int64_t) h : INT64_MAX;
}

/* Are the records' bounds positions of tids[0..n_vecs)? 1 when the header records no base (an older
 * file: its records carry no bounds either) or when the first base_n_vecs entries still have
 * base_tids_crc32; 0 when the numbering was renumbered since (a compaction or a build). Pure. */
int  cuvs_tombstone_positions_hold(const CuvsTombstoneHeader *h, const uint64_t *tids, int64_t n_vecs);

/* ----------------------------------------------------------------
 * Absorbed mark "<db>_<idx>.absorbed" (daemon-written, read by the backend too).
 *
 * Before a compaction's save the daemon writes this file (tmp + fsync + rename +
 * directory fsync) with the body_crc32 of the .tids it is about to save; after
 * the save it removes the tombstone and then this file. A tombstone is absorbed
 * (its records are in no file any more and it is dropped) when this file names
 * the .tids on disk and no journal row continues that .tids. While the journal
 * still holds rows for that .tids the save did not happen (a compaction that
 * removed only rows no save had written leaves the .tids as it was) and the
 * records stand. Whoever drops a tombstone as absorbed removes this file after
 * it; VACUUM removes one it finds with no tombstone before it starts a new
 * tombstone. A file that cannot be read is no mark. Older versions ignore it.
 * Only indexes in the daemon's index_dir are marked. LITTLE-ENDIAN ONLY.
 * ---------------------------------------------------------------- */
#define CUVS_ABSORBED_MAGIC   0x42534241u   /* 'ABSB' little-endian */
#define CUVS_ABSORBED_VERSION 1u

typedef struct CuvsAbsorbed {
    uint32_t magic;
    uint32_t version;
    uint32_t tids_body_crc32;   /* body_crc32 of the .tids the compaction saves */
    uint32_t crc;               /* crc32 of the bytes above */
} CuvsAbsorbed;                 /* 16 bytes */

void     cuvs_absorbed_init(CuvsAbsorbed *a, uint32_t tids_body_crc32);
/* The tids_body_crc32 of an intact .absorbed in buf[0..len) (magic, version, crc), or 0 (no mark). Pure. */
uint32_t cuvs_absorbed_tids_crc(const void *buf, size_t len);

/* Did a compaction save its files and leave the tombstone behind? 1 when absorbed_crc32 (from the
 * .absorbed; 0 = none) equals tids_crc32 (the .tids on disk) and journal_rows (records of the journal
 * that continue that .tids) is 0. A crc32 of 0 cannot be told from "none" and is never absorbed. Pure. */
int      cuvs_tombstone_absorbed(uint32_t absorbed_crc32, uint32_t tids_crc32, int64_t journal_rows);

/* ----------------------------------------------------------------
 * Pair file "<db>_<idx>.pair" (daemon-written).
 *
 * A save and a build rename the .tids and then the .cagra; an end of the daemon
 * between the two, or a .cagra put back from another copy, leaves files that do
 * not belong together, and the graph's item ids then name other TIDs. After
 * both renames and the directory fsync the daemon writes this file (tmp + fsync
 * + rename) naming the pair: the .tids n_vecs and body_crc32, and the size,
 * nanosecond mtime and inode of the .cagra. load_index refuses a single CAGRA
 * index whose .pair does not match the files (it is marked stale; REINDEX
 * rebuilds it) and loads one without a .pair as before (files written by older
 * versions). An end of the daemon after the renames and before the new .pair
 * also leaves a mismatch, so a good pair can be marked stale too. Sharded,
 * IVF-PQ and flat indexes have no .pair. LITTLE-ENDIAN ONLY, like .tids.
 * ---------------------------------------------------------------- */
#define CUVS_PAIR_MAGIC   0x52494150u   /* 'PAIR' little-endian */
#define CUVS_PAIR_VERSION 1u

typedef struct CuvsPair {
    uint32_t magic;
    uint32_t version;
    int64_t  tids_n_vecs;
    uint32_t tids_body_crc32;
    uint32_t reserved;          /* 0 */
    uint64_t cagra_size;
    int64_t  cagra_mtime_sec;
    int64_t  cagra_mtime_nsec;
    uint64_t cagra_ino;
    uint32_t crc;               /* crc32 of the bytes above */
    uint32_t pad;               /* 0 */
} CuvsPair;                     /* 64 bytes */

void cuvs_pair_init(CuvsPair *p, int64_t tids_n_vecs, uint32_t tids_body_crc32, uint64_t cagra_size,
                    int64_t cagra_mtime_sec, int64_t cagra_mtime_nsec, uint64_t cagra_ino);
/* 1 when buf[0..len) is an intact .pair (magic, version, crc) naming exactly the files described by
 * *now (built with cuvs_pair_init); 0 otherwise. Pure. */
int  cuvs_pair_matches(const void *buf, size_t len, const CuvsPair *now);

/* ----------------------------------------------------------------
 * Extend journal "<db>_<idx>.xlog" (daemon-written, read by VACUUM too).
 *
 * handle_extend adds rows to the resident graph only; the journal makes an
 * acknowledged EXTEND survive any end of the daemon: one record per row is
 * appended and fdatasynced before the OK reply, and the next load replays the
 * records onto the graph read from disk. A save writes every row to the
 * .cagra/.tids and then removes the journal.
 *
 * Layout: [CuvsXlogHeader, 48 bytes] [record]*, record = { u64 item_id; u64 tid;
 * u64 durable; float vec[dim]; u32 crc32 } (crc over the preceding bytes of the
 * record). The header names the .tids the journal continues (its n_vecs and
 * body_crc32) and its saved .cagra inode. Builds replace the inode even
 * when the new .tids is byte-for-byte identical. Replay requires both. The
 * first record's item_id is base_n_vecs and the ids are contiguous. `durable` =
 * records of the journal already fsynced when this one was written: it tells a
 * torn tail (rows never acknowledged) from damage in the middle (a later intact
 * record declares the damaged one durable). The header's checksummed count is
 * updated after syncing the records; VACUUM uses the proven durable prefix
 * so it cannot tombstone a position that may still disappear. A missing file
 * is an empty journal.
 * LITTLE-ENDIAN ONLY, like .tids.
 * ---------------------------------------------------------------- */
#define CUVS_XLOG_MAGIC   0x4E524A58u   /* 'XJRN' little-endian */
#define CUVS_XLOG_VERSION 2u

typedef struct CuvsXlogHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t dim;
    uint32_t metric;
    int64_t  base_n_vecs;       /* n_vecs of the .tids this journal continues */
    uint64_t base_graph_inode; /* saved .cagra generation */
    uint32_t base_tids_crc32;   /* body_crc32 of that .tids */
    uint32_t hdr_crc;           /* crc32 of the immutable fields above */
    uint32_t synced_rows;
    uint32_t synced_rows_crc;
} CuvsXlogHeader;               /* 48 bytes */

#define CUVS_XLOG_NONE     0    /* empty file: nothing to replay */
#define CUVS_XLOG_REPLAY   1    /* n_rows valid records (a torn tail is dropped) */
#define CUVS_XLOG_OTHER    2    /* an intact header for another .tids: absorbed by a save, or another build's */
#define CUVS_XLOG_CORRUPT  3    /* unreadable header, another dim/metric, a first row that is not base_n_vecs,
                                 * or damage in the middle: acknowledged rows cannot be restored */

typedef struct CuvsXlogScan {
    int      cls;               /* CUVS_XLOG_* */
    int64_t  n_rows;            /* REPLAY: records at sizeof(CuvsXlogHeader) + i * record bytes, i < n_rows */
    int64_t  n_dropped;         /* bytes after the last valid record */
    int64_t  n_durable;         /* valid prefix independently confirmed synced */
    uint64_t base_graph_inode; /* REPLAY: match against the saved .cagra */
} CuvsXlogScan;

size_t cuvs_xlog_record_bytes(uint32_t dim);
void   cuvs_xlog_header_init(CuvsXlogHeader *h, uint32_t dim, uint32_t metric,
                             int64_t base_n_vecs, uint32_t base_tids_crc32,
                             uint64_t base_graph_inode);
int    cuvs_xlog_header_ok(const CuvsXlogHeader *h);   /* magic, version and hdr_crc */
void   cuvs_xlog_record_encode(unsigned char *buf, uint32_t dim, uint64_t item, uint64_t tid,
                               uint64_t durable, const float *vec);
/* 0 when the record's crc fits (vec may be NULL). */
int    cuvs_xlog_record_decode(const unsigned char *buf, uint32_t dim, uint64_t *item, uint64_t *tid,
                               uint64_t *durable, float *vec);
/* Classify a whole journal file held in buf[0..len) against the .tids on disk (n_vecs, body_crc32,
 * dim, metric). Pure. */
void   cuvs_xlog_scan(const unsigned char *buf, size_t len, uint32_t dim, uint32_t metric,
                      int64_t tids_n_vecs, uint32_t tids_crc32, CuvsXlogScan *out);

/* Test sidecar; existing legacy journal and delta formats are unchanged. */
#define CUVS_TEST_REPLAY_SOURCES 9
#define CUVS_TEST_REPLAY_CANONICAL 5
/* PostgreSQL's selected journal is assembled within MaxAllocSize. */
#define CUVS_REPLAY_MAX_JOURNAL_BYTES ((size_t)1 << 30)
#define CUVS_TEST_REPLAY_COMPLETE_MAGIC UINT64_C(0x4c52434f4d500001)

typedef struct CuvsReplayStamp {
    uint64_t dev, ino, size, msec, mnsec, csec, cnsec;
} CuvsReplayStamp;
typedef struct CuvsReplaySelection {
    uint64_t sysid, xid, db, index, old_rfn, new_rfn, heap_rfn;
    CuvsReplayStamp sources[CUVS_TEST_REPLAY_SOURCES], journal;
    unsigned char canonical_hash[CUVS_TEST_REPLAY_CANONICAL][32];
} CuvsReplaySelection;
typedef struct CuvsReplayComplete {
    uint64_t magic, sysid, xid, db, index, old_rfn, new_rfn, heap_rfn;
    CuvsReplayStamp canonical[CUVS_TEST_REPLAY_CANONICAL];
    unsigned char hash[CUVS_TEST_REPLAY_CANONICAL][32];
} CuvsReplayComplete;
extern const char *const cuvs_replay_canonical[CUVS_TEST_REPLAY_CANONICAL];
bool cuvs_test_replay_published_matches(const CuvsReplayStamp *now, const CuvsReplayStamp *bound);
extern const char *const cuvs_replay_sources[CUVS_TEST_REPLAY_SOURCES];
int cuvs_test_replay_stamp(const char *dir, const char *name, CuvsReplayStamp *stamp);
int cuvs_test_replay_fd_stamp(int fd, CuvsReplayStamp *stamp);
/* Hash a pinned regular file and check that its stamp stays stable. When
 * tids_crc is supplied, also verify the TID body in the same read pass. */
bool cuvs_replay_digest_fd(int fd, const CuvsReplayStamp *bound,
                           unsigned char hash[32], uint32_t *tids_crc);


/* The first k distinct TIDs of a candidate list sorted best-first: idx_out gets the indices (into the
 * list, ascending) of the first occurrence of each tid, at most k. `base` + i*stride + tid_off points at
 * a uint64_t tid. Returns the count. A row can be both in the graph and in .delta (its EXTEND was applied
 * but not acknowledged, so the backend also wrote it to .delta) and would otherwise be returned twice. */
int    cuvs_first_unique_tids(const void *base, size_t stride, size_t tid_off, int n, int k, int *idx_out);

/* ----------------------------------------------------------------
 * I3 admission rejection payload codec (v6 r18 C5, UC-2; CK-29).
 *
 * Text grammar and key meanings live in cuvs_admission_contract.h. The codec
 * is format-only: which keys a reason carries is the caller's choice (C5
 * subsets). Keys are emitted in the fixed order n f q p h e k l y u g s r t*
 * w i d o. Scalars (MiB, counts) saturate at CUVS_ADMISSION_SCALAR_MAX on encode
 * and are rejected above it on decode; shard i saturates at 999.
 * ---------------------------------------------------------------- */
enum {
    CUVS_ADM_F_N = 1u << 0,  CUVS_ADM_F_F = 1u << 1,  CUVS_ADM_F_Q = 1u << 2,
    CUVS_ADM_F_P = 1u << 3,  CUVS_ADM_F_H = 1u << 4,  CUVS_ADM_F_E = 1u << 5,
    CUVS_ADM_F_K = 1u << 6,  CUVS_ADM_F_L = 1u << 7,  CUVS_ADM_F_Y = 1u << 8,
    CUVS_ADM_F_U = 1u << 9,  CUVS_ADM_F_G = 1u << 10, CUVS_ADM_F_S = 1u << 11,
    CUVS_ADM_F_R = 1u << 12, CUVS_ADM_F_W = 1u << 13, CUVS_ADM_F_I = 1u << 14,
    CUVS_ADM_F_D = 1u << 15, CUVS_ADM_F_O = 1u << 16,
    CUVS_ADM_F_ALL = (1u << 17) - 1u
};

typedef struct CuvsAdmissionFields {
    CuvsAdmissionReason reason;
    uint32_t present;            /* CUVS_ADM_F_* of the scalar keys sent */
    uint32_t n, f, q, p;         /* MiB */
    uint32_t h_mib, h_cnt, e_mib, e_cnt, k_mib, k_cnt;
    uint32_t l, y, u, g, s;      /* MiB */
    uint32_t r;                  /* 0 or 1, daemon-computed */
    int32_t  w;                  /* CUVS_ADMISSION_WAIT_QUERIES or _UNPIN */
    uint32_t i;                  /* shard number */
    uint32_t n_cand;             /* 0..CUVS_ADMISSION_MAX_CANDIDATES */
    CuvsAdmissionCandidate cand[CUVS_ADMISSION_MAX_CANDIDATES];
    uint32_t d;                  /* MiB, AR8 build headroom */
    uint32_t o;                  /* MiB, AR8 pool used */
} CuvsAdmissionFields;

/* NOTICE transport: N1:msg<US>detail<RS>..., at most three pairs.
 * Plain legacy messages decode as one pair. len is the accessible byte count.
 * append returns0,1 for (+N more), or-1 for malformed arguments.
 * The daemon logs every full pair before append, including overflowed ones. */
typedef struct CuvsNoticePair {
    char message[CUVS_NOTICE_OUT_BYTES];
    char detail[CUVS_NOTICE_OUT_BYTES];
} CuvsNoticePair;
typedef struct CuvsNoticeBatch {
    uint32_t count;
    CuvsNoticePair pairs[CUVS_NOTICE_MAX_PAIRS];
} CuvsNoticeBatch;
int cuvs_notice_decode(const char *wire, size_t len, CuvsNoticeBatch *out);
int cuvs_notice_append(char *wire, size_t cap, const char *message, const char *detail);

/* [admit] shape_class: "checked", "bracketed" or "extrapolated" (v5 C3;
 * gd/igd 0 mean the defaults 64/128; float32 is implied by the cagra AM). */
const char *cuvs_build_shape_class(int64_t n, uint32_t dim, uint32_t metric,
                                   uint32_t gd, uint32_t igd, uint32_t build_algo);
/* bytes -> MiB, floored, saturated. */
uint32_t cuvs_admission_mib(uint64_t bytes);
/* count, saturated. */
uint32_t cuvs_admission_count(uint64_t count);
/* "AR0".."AR8", "OOM", "ATT"; NULL for NONE or out of range. */
const char *cuvs_admission_reason_name(CuvsAdmissionReason reason);
/* 54000 / 53200 / 53400 (C5); NULL for NONE or out of range. */
const char *cuvs_admission_sqlstate(CuvsAdmissionReason reason);
/* 1 for reasons a later retry may clear without a config change and that
 * count as transient for the circuit breaker (UC-2 3): AR1..AR5, AR7, AR8, OOM,
 * ATT. 0 for AR0 (permanent), AR6 (configuration) and NONE. */
int cuvs_admission_reason_transient(CuvsAdmissionReason reason);
/* Write the payload into buf (NUL-terminated). Returns its length, or -1
 * (buf[0] = '\0' when cap > 0) for NONE, more than three candidates,
 * w not in {0,-1}, r not in {0,1}, idle_s < -1, or a too-small buffer. */
int cuvs_admission_encode(const CuvsAdmissionFields *in, char *buf, size_t cap);
/* Parse a payload read from a buffer of len bytes. The NUL must lie within
 * the first min(len, CUVS_ADMISSION_ERR_OUT_BYTES) bytes; the parser never
 * reads past it. Returns 0, or -1 for any malformed, unknown, duplicate or
 * out-of-range token (out is then zeroed). */
int cuvs_admission_decode(const char *buf, size_t len, CuvsAdmissionFields *out);

/* User-visible rejection text (C5 errmsg, DETAIL templates, HINT rules).
 * PG-free: the backend supplies name lookup and the unload privilege test.
 * index_name writes the quote_qualified_identifier() form of a same-DB index
 * and returns 0, or -1 when the OID does not resolve. can_unload returns 1
 * when the caller owns the index or is superuser (C7). Each output buffer
 * gets a NUL-terminated (possibly truncated) string. Returns the SQLSTATE,
 * or NULL (outputs empty) when the reason does not belong to obj or the
 * fields are invalid; the caller then keeps its legacy message. */
#define CUVS_ADMISSION_MSG_BYTES 2048

typedef enum CuvsAdmissionObject {
    CUVS_ADMISSION_OBJ_CAGRA,   /* cagra AM build: AR0..AR8, OOM, ATT */
    CUVS_ADMISSION_OBJ_IVFPQ,   /* IVF-PQ AM build: AR0..AR5 */
    CUVS_ADMISSION_OBJ_SHARD,   /* sharded CAGRA build: AR0..AR5 */
    CUVS_ADMISSION_OBJ_LOAD     /* search-path reload: AR0..AR5 */
} CuvsAdmissionObject;

typedef struct CuvsAdmissionCatalog {
    uint32_t my_db_oid;
    int      superuser;
    int    (*index_name)(void *ctx, uint32_t index_oid, char *buf, size_t cap);
    int    (*can_unload)(void *ctx, uint32_t db_oid, uint32_t index_oid);
    void    *ctx;
} CuvsAdmissionCatalog;

const char *cuvs_admission_format(const CuvsAdmissionFields *f,
                                  CuvsAdmissionObject obj,
                                  const char *load_index_name,
                                  const CuvsAdmissionCatalog *cat,
                                  char *msg, size_t msg_cap,
                                  char *detail, size_t detail_cap,
                                  char *hint, size_t hint_cap);

#ifdef CUVS_TEST_HOOKS
/* Test-only fault injection: returns 1 if env var `name` is set, else 0.
 * Compiled in ONLY under CUVS_TEST_HOOKS; absent from production builds. */
int cuvs_fault(const char *name);
#endif

/* ----------------------------------------------------------------
 * Circuit breaker state (per index, process-local). Moved here from
 * cuvs_ipc.h so it can be linked by daemon + extension + tests.
 * ---------------------------------------------------------------- */
#define CUVS_MAX_TRACKED_INDEXES 64

typedef struct CuvsCircuitBreaker {
    uint32_t index_oid;
    int      consecutive_errors;
    int      open;              /* 1 = tripped, routing to CPU */
    int      transient;         /* 1 = last opened by a transient reason (TTL-eligible) */
    int      half_open;         /* 1 = TTL elapsed; the next GPU attempt decides */
    int64_t  opened_at;         /* seconds of the last open; 0 = never opened */
    int64_t  half_open_count;   /* OPEN -> HALF_OPEN transitions */
} CuvsCircuitBreaker;

/* UC-2: a breaker opened by a transient reason (VRAM pressure, reload, ATT)
 * half-opens once cuvs.circuit_breaker_transient_ttl_s has elapsed; one opened
 * by a permanent reason stays open until pg_cuvs_reset_circuit(). */
typedef enum CuvsCircuitState {
    CUVS_CIRCUIT_CLOSED = 0,
    CUVS_CIRCUIT_OPEN,
    CUVS_CIRCUIT_HALF_OPEN
} CuvsCircuitState;

/* What a scan does with the breaker state it observes at execution time. */
typedef enum CuvsCircuitExecAction {
    CUVS_CIRCUIT_EXEC_TRY_GPU = 0,  /* closed or half-open: run the GPU search */
    CUVS_CIRCUIT_EXEC_ERROR         /* open: raise 53200 instead of 0 rows */
} CuvsCircuitExecAction;

/* Defined in cuvs_util.c */
extern CuvsCircuitBreaker cuvs_circuit_breakers[CUVS_MAX_TRACKED_INDEXES];
extern int                cuvs_n_circuit_breakers;

/* Pure, clock-injected core. `now` is seconds; `reason` is a
 * CuvsAdmissionReason (cuvs_admission_contract.h), CUVS_ADMISSION_NONE when
 * the reply carried no reason code. */
int  cuvs_circuit_reason_is_transient(int status, int reason);
void cuvs_circuit_record_failure(uint32_t index_oid, int threshold,
                                 int transient, int64_t now);
void cuvs_circuit_record_status_reason(uint32_t index_oid, int threshold,
                                       int status, int reason, int64_t now);
CuvsCircuitState cuvs_circuit_state(uint32_t index_oid, int64_t now, int ttl_s);
CuvsCircuitExecAction cuvs_circuit_exec_action(CuvsCircuitState state);
const char *cuvs_circuit_state_name(CuvsCircuitState state);

/* Legacy entry points (thin wrappers: wall clock, no reason code). */
void cuvs_circuit_record_error(uint32_t index_oid, int threshold); /* permanent */
void cuvs_circuit_record_status(uint32_t index_oid, int threshold, int status);
void cuvs_circuit_record_success(uint32_t index_oid); /* reset errors; closes a half-open breaker */
void cuvs_circuit_reset(uint32_t index_oid);          /* also clears open flag */
int  cuvs_circuit_is_open(uint32_t index_oid);        /* stored state; no TTL check */
void cuvs_circuit_reset_all(void);                    /* zeroes all breaker state */

/* CAGRA's intermediate buffer must cover the actual dispatch k (including
 * shard/tombstone overfetch). Zero preserves the legacy minimum of 64; an
 * explicit setting is a floor, rounded to the kernel's 32-entry granularity.
 * Inputs come from bounded GUCs: configured <= INT_MAX-31, k <= INT_MAX-31. */
static inline uint32_t
cuvs_cagra_itopk_size(uint32_t configured, uint32_t k)
{
    uint32_t n = configured ? configured : 64;
    if (n < k) n = k;
    return ((n + 31) / 32) * 32;
}

/* A CAGRA search runs the multi-CTA kernel unless itopk_size <= 512 and it has at least twice as many queries as the
 * GPU has SMs (cuVS search_plan.cuh, search_algo::AUTO); an index scan is one query. That kernel keeps 32 + graph_degree
 * candidates, rounded up to a multiple of 32, in a buffer of 256 (search_multi_cta.cuh: "Result buffer size cannot
 * exceed 256"), so it cannot search a graph wider than 224. Checked on the pinned SDK: a degree of 224 searches one
 * query, and 225 and 256 do not but search a batch of 216 queries on an A100 (108 SMs); wider degrees are judged by the
 * same rule, not measured. sm_count <= 0 (not known): a single query is multi-CTA on any GPU, a batch is left to cuVS
 * rather than refused by a guess (review R1 L6, L8). */
#define CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE 224
static inline int
cuvs_cagra_degree_searchable(int64_t graph_degree, uint32_t itopk_size, uint32_t n_queries, int sm_count)
{
    if (graph_degree <= CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE)
        return 1;
    if (itopk_size > 512 || n_queries < 2)
        return 0;
    return sm_count <= 0 || (uint64_t) n_queries >= 2u * (uint64_t) sm_count;
}

/* Split nq queries into the fewest balanced chunks of at most max_chunk
 * queries each. Balancing avoids a tiny tail chunk (e.g. 1025 -> 513 + 512
 * instead of 1024 + 1) so wide CAGRA graphs (graph_degree > 224) stay above
 * 2 * sm_count on every chunk and GPU occupancy stays even. */
static inline int
cuvs_batch_chunk_count(int nq, int max_chunk)
{
    if (nq <= 0 || max_chunk <= 0)
        return 0;
    return (nq + max_chunk - 1) / max_chunk;
}

static inline int
cuvs_batch_chunk_size(int nq, int nchunks, int chunk_idx)
{
    if (nq <= 0 || nchunks <= 0 || chunk_idx < 0 || chunk_idx >= nchunks)
        return 0;
    return nq / nchunks + (chunk_idx < (nq % nchunks) ? 1 : 0);
}

/* ----------------------------------------------------------------
 * Phase 3L-9 / #160: micro-batch grouping (pure, daemon + test).
 *
 * The daemon's batch worker collects concurrent single-query searches and
 * coalesces those targeting the SAME (db_oid, index_oid, precision, dim, mode)
 * into a single batched dispatch — cuvs_bf_search_batch for mode=1
 * (brute_force, Phase 3L-9), cuvs_cagra_search_batch for mode=0 (cagra, #160).
 * cuvs_batch_group is the pure indexing core (no threads, no CUDA): it assigns
 * each request a group id so requests with an identical key share a group.
 * Group ids are dense and assigned in first-seen order. O(n^2) but n is bounded
 * by the batch cap.
 * ---------------------------------------------------------------- */
typedef struct CuvsBatchKey {
    uint32_t db_oid;
    uint32_t index_oid;
    uint32_t precision;   /* 0=float32, 1=float16 (brute_force only) */
    uint32_t dim;
    /* #160: same values as CuvsCmdFrame.search_mode, so cagra and brute_force
     * requests for one index never land in the same dispatch. Appended last so
     * a 4-field positional initializer still means mode=0 (cagra). */
    uint32_t mode;        /* 0=cagra, 1=brute_force */
    uint32_t itopk_size;  /* CAGRA only; 0 = derive from dispatch k */
    uint32_t search_width;/* CAGRA only; 0 = SDK default */
    uint32_t delta_search_mode;  /* CAGRA only; CUVS_DELTA_SEARCH_* */
} CuvsBatchKey;

/* group_id_out[i] = group of request i (requests with equal keys share it);
 * *n_groups_out = number of distinct keys. group_id_out must hold n ints. */
void cuvs_batch_group(const CuvsBatchKey *keys, int n,
                         int *group_id_out, int *n_groups_out);

/* Memory this process may still use, in bytes, into *out: MemAvailable from `meminfo`, bounded by memory.max minus
 * memory.current of the process's cgroup v2 group and every ancestor (a parent's limit binds even when the leaf says
 * max). What memory.current holds that the kernel reclaims before it enforces the limit counts as room
 * (cuvs_cgroup_reclaimable_at). A group whose memory.max is absent, unreadable or "max" has no limit of its own; a
 * missing memory.stat counts as nothing reclaimable. Returns 0, or -1 when `meminfo` or `self_cgroup` cannot be read,
 * when the memory.current of a group with a numeric limit cannot, when a path holds "..", or when a cgroup v1 memory
 * controller is in use (error says so): an unreadable limit is not taken as no limit. The paths are injectable. */
typedef struct CuvsHostMemPaths {
    const char *meminfo;      /* /proc/meminfo */
    const char *self_cgroup;  /* /proc/self/cgroup */
    const char *cgroup_root;  /* /sys/fs/cgroup */
} CuvsHostMemPaths;
int cuvs_host_memory_remaining_at(const CuvsHostMemPaths *paths, uint64_t *out, char *error, size_t error_len);
/* Bytes of memory.current of cgroup `group` (under `cgroup_root`) the kernel can reclaim before it enforces memory.max:
 * active_file + inactive_file + slab_reclaimable - file_dirty - file_writeback from memory.stat (0 without the file).
 * shmem and tmpfs pages sit on the anon LRU and are not counted. */
uint64_t cuvs_cgroup_reclaimable_at(const char *cgroup_root, const char *group);
/* The automatic build-corpus cap: `ratio` of what cuvs_host_memory_remaining_at reads when bound_by_cgroup (at least
 * 1 byte, so a cgroup at its limit refuses every build); `ratio` of MemAvailable alone when not, or when the cgroup
 * limit cannot be read (*fell_back = 1 then); 0 (no cap) when neither can. `basis` (may be NULL) says in a sentence
 * what the cap was computed from, for an error's detail. */
size_t cuvs_build_cap_auto_at(const CuvsHostMemPaths *paths, double ratio, int bound_by_cgroup,
                              char *basis, size_t basis_len, int *fell_back);
/* Shared memory segments (shm_open, memfd) live in tmpfs. ftruncate alone leaves the segment sparse: a later write into
 * a page tmpfs cannot supply ends the writing process with SIGBUS instead of failing a call. cuvs_shm_reserve allocates
 * the bytes [from, to) of a segment this process is about to write (posix_fallocate; the size becomes `to` if it was
 * smaller), so a full file system is an error here. to < from shrinks the segment to `to` (posix_fallocate never makes a
 * file shorter). Signals are blocked while it allocates, as PostgreSQL's dsm_impl_posix_resize does, so a signal neither
 * restarts a large allocation (CUVS_SHM_RESERVE_QUIET_BYTES or more) forever nor interrupts it half done; a large one goes
 * in steps of CUVS_SHM_RESERVE_STEP and lets signals through between them; a small one
 * runs unblocked, so the normal search path makes no further system call. No fstat: the caller says where the written part
 * ends. Returns 0 or an errno (ENOSPC when the space is missing); msg, when given, says how many bytes were needed and
 * how many the file system that holds the segment had free. */
#define CUVS_SHM_RESERVE_QUIET_BYTES ((size_t) 4 << 20)   /* signals are blocked for allocations this large or larger */
#define CUVS_SHM_RESERVE_STEP ((size_t) 64 << 20)         /* a large allocation goes in steps of this many bytes */
int cuvs_shm_reserve(int fd, size_t from, size_t to, char *msg, size_t msglen);
/* A large reservation (CUVS_SHM_RESERVE_QUIET_BYTES or more) asks `interrupted` after each step but the last; a nonzero
 * answer ends it with ECANCELED (what it allocated stays in the segment, which the caller unlinks on any error). The
 * extension sets a check that reads PostgreSQL's pending cancel and termination flags without acting on them, so
 * nothing jumps out of the middle of a caller; NULL (the default, and in the daemon) never stops. */
void cuvs_shm_set_reserve_interrupt(int (*interrupted)(void));

/* Before mapping and reading a segment that another process created and sized: 0 when it is at least `bytes` long,
 * else EINVAL (or fstat's errno) with msg. A read past the end of the file ends the reader with SIGBUS. */
int cuvs_shm_check_size(int fd, size_t bytes, char *msg, size_t msglen);
