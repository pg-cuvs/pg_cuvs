/*
 * cuvs_util.c — shared, dependency-free helpers for pg_cuvs.
 *
 * Compiled into both the PostgreSQL extension (.so) and the standalone
 * daemon, and linked directly by the unit-test binary. Contains no
 * PostgreSQL, CUDA, or cuVS dependencies.
 */

/* posix_fallocate, ftruncate, sigset_t and pthread_sigmask (cuvs_shm_reserve) are POSIX: some unit-test targets compile
 * this file with -std=c11, which hides them unless asked for. Before any include. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

/* strtok_r (cuvs_host_memory_remaining_at) is POSIX: some unit-test targets compile this file with -std=c11, which
 * hides it unless asked for. Before any include. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "cuvs_util.h"
#include "cuvs_shard_generation.h"
#include "cuvs_ipc.h"   /* CUVS_STATUS_* defines (PG-free, CUDA-free) */
#include "cuvs_admission_contract.h"   /* CuvsAdmissionReason (breaker classification) */
#include "cuvs_lw_policy.h"   /* I4 workspace rule */

#include <dirent.h>
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>   /* offsetof (cuvs_hw_profile crc range) */
#include <time.h>     /* time(): legacy breaker wrappers */
#include <sys/stat.h>      /* fstat: cuvs_shm_check_size */
#include <sys/statvfs.h>   /* fstatvfs: free space of the segment's file system */
#include <fcntl.h>         /* posix_fallocate */
#include <unistd.h>        /* ftruncate, sysconf */
#include <signal.h>        /* pthread_sigmask: no signal during an allocation */
#include <pthread.h>       /* crc32 table once-init, parallel crc verifier */

int
cuvs_notice_decode(const char *wire, size_t len, CuvsNoticeBatch *out)
{
    const char *end, *p;
    size_t bound = len < CUVS_NOTICE_OUT_BYTES ? len : CUVS_NOTICE_OUT_BYTES;
    if (!out)
        return -1;
    memset(out, 0, sizeof(*out));
    if (!wire || !bound || !(end = memchr(wire, '\0', bound)))
        return -1;
    if (end == wire)
        return 0;
    if ((size_t)(end - wire) < 3 || memcmp(wire, "N1:", 3) != 0)
    {
        memcpy(out->pairs[0].message, wire, (size_t)(end - wire));
        out->count = 1;
        return 0;
    }
    p = wire + 3;
    if (p == end)
        return -1;
    while (p < end)
    {
        const char *record_end = memchr(p, '\036', (size_t)(end - p));
        const char *sep;
        size_t mlen, dlen;
        if (!record_end)
            record_end = end;
        sep = memchr(p, '\037', (size_t)(record_end - p));
        if (!sep || sep == p || out->count >= CUVS_NOTICE_MAX_PAIRS ||
            memchr(sep + 1, '\037', (size_t)(record_end - sep - 1)))
            return -1;
        mlen = (size_t)(sep - p);
        dlen = (size_t)(record_end - sep - 1);
        memcpy(out->pairs[out->count].message, p, mlen);
        memcpy(out->pairs[out->count].detail, sep + 1, dlen);
        out->count++;
        if (record_end == end)
            break;
        p = record_end + 1;
        if (p == end)
            return -1;
    }
    return 0;
}

static int
notice_more(char *wire, size_t cap, uint32_t count)
{
    int n = snprintf(wire, cap, "(+%u more)", count);
    if (n < 0 || (size_t)n >= cap)
    {
        if (cap)
            wire[0] = '\0';
        return -1;
    }
    return 1;
}

int
cuvs_notice_append(char *wire, size_t cap, const char *message, const char *detail)
{
    CuvsNoticeBatch batch;
    size_t used, required = 4;
    const char *m = message ? message : "";
    const char *d = detail ? detail : "";
    if (!wire || !cap || !*m || strchr(m, '\036') || strchr(m, '\037') ||
        strchr(d, '\036') || strchr(d, '\037'))
        return -1;
    if (cap > CUVS_NOTICE_OUT_BYTES)
        cap = CUVS_NOTICE_OUT_BYTES;
    if (cuvs_notice_decode(wire, cap, &batch) != 0)
        return -1;
    if (strncmp(wire, "(+", 2) == 0)
    {
        char *tail;
        unsigned long count;
        errno = 0;
        count = strtoul(wire + 2, &tail, 10);
        if (!errno && strcmp(tail, " more)") == 0)
            return notice_more(wire, cap, count >= UINT32_MAX ? UINT32_MAX : (uint32_t)count + 1);
    }
    if (batch.count == CUVS_NOTICE_MAX_PAIRS ||
        strlen(m) >= CUVS_NOTICE_OUT_BYTES || strlen(d) >= CUVS_NOTICE_OUT_BYTES)
        return notice_more(wire, cap, batch.count + 1);
    strcpy(batch.pairs[batch.count].message, m);
    strcpy(batch.pairs[batch.count].detail, d);
    batch.count++;
    for (uint32_t i = 0; i < batch.count; i++)
        required += strlen(batch.pairs[i].message) + 1 + strlen(batch.pairs[i].detail) + (i != 0);
    if (required > cap)
        return notice_more(wire, cap, batch.count);
    memcpy(wire, "N1:", 3);
    used = 3;
    for (uint32_t i = 0; i < batch.count; i++)
    {
        size_t mlen = strlen(batch.pairs[i].message);
        size_t dlen = strlen(batch.pairs[i].detail);
        if (i)
            wire[used++] = '\036';
        memcpy(wire + used, batch.pairs[i].message, mlen);
        used += mlen;
        wire[used++] = '\037';
        memcpy(wire + used, batch.pairs[i].detail, dlen);
        used += dlen;
    }
    wire[used] = '\0';
    return 0;
}

int
cuvs_parse_rmm_pool_mb(const char *value, uint32_t *mb_out)
{
    char *end;
    unsigned long long mb;
    if (!value || !value[0] || strspn(value, "0123456789") != strlen(value))
        return -1;
    errno = 0;
    mb = strtoull(value, &end, 10);
    if (errno || *end || mb > INT_MAX || mb > SIZE_MAX / (1024u * 1024u))
        return -1;
    *mb_out = (uint32_t) mb;
    return 0;
}

void
cuvs_condense_search_error(const char *what, char *out, size_t outlen)
{
    const char *reason = what ? strstr(what, "Reason=") : NULL;
    const char *file   = what ? strstr(what, "file=") : NULL;
    const char *line   = what ? strstr(what, "line=") : NULL;
    const char *fend   = file ? strchr(file, ' ') : NULL;

    if (!outlen)
        return;
    if (reason && file && line && fend)
    {
        const char *base = file + 5;
        for (const char *q = base; q < fend; q++)
            if (*q == '/')
                base = q + 1;
        snprintf(out, outlen, "%.*s at %.*s:%.*s",
                 (int) strcspn(reason + 7, "\n"), reason + 7,
                 (int) (fend - base), base,
                 (int) strcspn(line + 5, ": \n"), line + 5);
    }
    else
        snprintf(out, outlen, "%s", what ? what : "");
}

int
cuvs_parse_rmm_pool_percent(const char *value, uint32_t *percent_out)
{
    uint32_t percent;
    if (cuvs_parse_rmm_pool_mb(value, &percent) != 0 || percent < 1 || percent > 100)
        return -1;
    *percent_out = percent;
    return 0;
}

int
cuvs_parse_scratch_permille(const char *value, uint32_t *permille_out)
{
    uint32_t permille;
    if (cuvs_parse_rmm_pool_mb(value, &permille) != 0 ||
        permille > CUVS_ADMISSION_RHO_PERMILLE_MAX)
        return -1;
    *permille_out = permille;
    return 0;
}

int
cuvs_parse_scratch_cap_mb(const char *value, uint32_t *mb_out)
{
    uint32_t mb;
    if (cuvs_parse_rmm_pool_mb(value, &mb) != 0 || mb > CUVS_ADMISSION_SCRATCH_CAP_MB_MAX)
        return -1;
    *mb_out = mb;
    return 0;
}

int
cuvs_parse_gpu_devices(const char *value, int *ids, int max_ids, char *err, size_t errlen)
{
    const char *p = value;
    int         n = 0;

    if (!value || !value[0])
    {
        snprintf(err, errlen, "the device list is empty");
        return -1;
    }
    for (;;)
    {
        size_t        len = strcspn(p, ",");
        char          tok[8];
        unsigned long id;

        if (len == 0 || len >= sizeof(tok) || strspn(p, "0123456789") < len)
        {
            snprintf(err, errlen, "\"%.*s\" is not a device id; give decimal ids separated by commas, e.g. 0,1,2,3",
                     (int) (len < 32 ? len : 32), p);
            return -1;
        }
        memcpy(tok, p, len);
        tok[len] = '\0';
        id = strtoul(tok, NULL, 10);
        if (id >= CUVS_MAX_GPUS)
        {
            snprintf(err, errlen, "device id %lu is above the largest supported id %d", id, CUVS_MAX_GPUS - 1);
            return -1;
        }
        for (int i = 0; i < n; i++)
            if (ids[i] == (int) id)
            {
                snprintf(err, errlen, "device %lu is listed more than once", id);
                return -1;
            }
        if (n >= max_ids)
        {
            snprintf(err, errlen, "more than %d devices are listed", max_ids);
            return -1;
        }
        ids[n++] = (int) id;
        p += len;
        if (*p == '\0')
            return n;
        if (*++p == '\0')
        {
            snprintf(err, errlen, "the device list ends with a comma");
            return -1;
        }
    }
}

size_t
cuvs_rmm_pool_max_bytes(size_t total_bytes, uint32_t percent)
{
    size_t bytes;
    if (percent < 1 || percent > 100)
        return 0;
    /* Divide first so even SIZE_MAX * 100 cannot overflow. */
    bytes = (total_bytes / 100) * percent + ((total_bytes % 100) * percent) / 100;
    return bytes & ~(size_t)255;
}

size_t
cuvs_rmm_pool_headroom(size_t physical_free, size_t async_reclaimable,
                       size_t quota, size_t reserved, size_t used)
{
    size_t physical = async_reclaimable > SIZE_MAX - physical_free
                    ? SIZE_MAX : physical_free + async_reclaimable;
    size_t growable;
    if (quota == 0)
        return physical;
    if (reserved > quota || used > reserved)
        return 0;
    growable = quota - reserved;
    if (growable > physical)
        growable = physical;
    return reserved - used + growable;
}

/* ----------------------------------------------------------------
 * Fail-closed filter-frame gate (ADR-063 tenant isolation).
 * ---------------------------------------------------------------- */
bool
cuvs_filter_frame_refuses(uint32_t n_filter_tids, bool filter_available)
{
    return n_filter_tids > 0 && !filter_available;
}

/* ----------------------------------------------------------------
 * Index filename parsing: "<db_oid>_<index_oid>.cagra"
 * ---------------------------------------------------------------- */
int
cuvs_parse_index_filename(const char *name, uint32_t *db_oid, uint32_t *index_oid)
{
    int consumed = 0;

    if (!name)
        return -1;

    /* Require the ENTIRE name to match "<db>_<index>.cagra". The %n captures
     * how many chars were consumed once the ".cagra" literal matches; requiring
     * consumed == strlen(name) rejects trailing extensions (".cagra.bak") and,
     * importantly, Phase 3F shard artifacts ("<db>_<idx>.s000.cagra") whose
     * ".cagra" suffix would otherwise fool a plain suffix check. */
    if (sscanf(name, "%u_%u.cagra%n", db_oid, index_oid, &consumed) == 2
        && consumed == (int)strlen(name))
        return 0;
    return -1;
}

/* ----------------------------------------------------------------
 * IPC status code -> human-readable string
 * ---------------------------------------------------------------- */
const char *
cuvs_status_str(int status)
{
    switch (status)
    {
        case CUVS_STATUS_OK:           return "ok";
        case CUVS_STATUS_ERROR:        return "error";
        case CUVS_STATUS_OOM_FALLBACK: return "oom_fallback";
        case CUVS_STATUS_GPU_SEARCH_FAILED: return "gpu_search_failed";
        case CUVS_STATUS_NOT_FOUND:    return "not_found";
        case CUVS_STATUS_UNAVAILABLE:  return "unavailable";
        case CUVS_STATUS_BUILD_FAILED:   return "build_failed";
        case CUVS_STATUS_PERSIST_FAILED: return "persist_failed";
        case CUVS_STATUS_DIM_MISMATCH:   return "dim_mismatch";
        case CUVS_STATUS_METRIC_MISMATCH: return "metric_mismatch";
        case CUVS_STATUS_STALE:          return "stale";
        case CUVS_STATUS_NOT_CURRENT:    return "not_current";
        case CUVS_STATUS_SEARCH_RETRY:   return "search_retry";
        case CUVS_STATUS_PROTO_MISMATCH: return "proto_mismatch";
        case CUVS_STATUS_GRAPH_DEGREE:   return "graph_degree";
        default:                       return "unknown";
    }
}

/* ----------------------------------------------------------------
 * Opclass name -> CUVS_METRIC_*. Returns -1 for an unrecognized name.
 * Pure (no PG/CUDA); the PG glue resolves the index's opclass name and
 * calls this so build and search agree on the metric.
 * ---------------------------------------------------------------- */
int
cuvs_metric_from_opclass_name(const char *name)
{
    if (!name)
        return -1;
    if (strcmp(name, "vector_l2_ops") == 0)
        return CUVS_METRIC_L2;
    if (strcmp(name, "vector_cosine_ops") == 0)
        return CUVS_METRIC_COSINE;
    if (strcmp(name, "vector_ip_ops") == 0)
        return CUVS_METRIC_IP;
    return -1;
}

static int
compare_u64(const void *left, const void *right)
{
    uint64_t a = *(const uint64_t *) left;
    uint64_t b = *(const uint64_t *) right;

    return (a > b) - (a < b);
}

void
cuvs_u64_sort(uint64_t *values, size_t n)
{
    if (values && n > 1)
        qsort(values, n, sizeof(*values), compare_u64);
}

int
cuvs_u64_contains(const uint64_t *sorted_values, size_t n, uint64_t target)
{
    size_t lo = 0;
    size_t hi = n;

    while (lo < hi)
    {
        size_t mid = lo + (hi - lo) / 2;
        uint64_t value = sorted_values[mid];

        if (value == target)
            return 1;
        if (value < target)
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}

/* ----------------------------------------------------------------
 * Latency histogram: log2-spaced buckets + approximate percentiles.
 * ---------------------------------------------------------------- */
uint32_t
cuvs_lat_bucket_index(uint32_t us)
{
    uint32_t idx = 0;
    /* bucket 0 = {0}; bucket k>=1 covers [2^(k-1), 2^k). */
    while (us > 0 && idx < CUVS_LAT_BUCKETS - 1)
    {
        us >>= 1;
        idx++;
    }
    return idx;
}

/* Upper-edge latency (us) represented by a bucket: bucket 0 -> 0,
 * bucket k>=1 -> 2^k. Clamped index never exceeds CUVS_LAT_BUCKETS-1. */
static uint32_t
lat_bucket_upper_us(int idx)
{
    if (idx <= 0)
        return 0;
    if (idx >= 31)              /* avoid UB: 1u<<31 fits, beyond would overflow */
        return 0x80000000u;
    return 1u << idx;
}

uint32_t
cuvs_lat_percentile(const uint32_t *buckets, int nbuckets, double q)
{
    uint64_t total = 0;
    uint64_t target;
    uint64_t cum = 0;

    for (int i = 0; i < nbuckets; i++)
        total += buckets[i];
    if (total == 0)
        return 0;

    if (q < 0.0) q = 0.0;
    if (q > 1.0) q = 1.0;

    /* Rank of the target sample (1-based): the smallest count whose
     * cumulative coverage reaches the q-quantile. */
    target = (uint64_t)(q * (double)total);
    if (target == 0)
        target = 1;

    for (int i = 0; i < nbuckets; i++)
    {
        cum += buckets[i];
        if (cum >= target)
            return lat_bucket_upper_us(i);
    }
    return lat_bucket_upper_us(nbuckets - 1);
}

/* ----------------------------------------------------------------
 * CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320) and versioned .tids I/O.
 * LE-only: see cuvs_util.h header comment.
 * ---------------------------------------------------------------- */
/* Slicing-by-8 tables: crc32_tab[0] is the classic byte table; crc32_tab[k]
 * advances a byte that sits k positions earlier in an 8-byte word. Same
 * polynomial and same values as the byte-at-a-time loop, eight bytes per
 * step. pthread_once: the parallel verifier (cuvs_crc32_parallel) can make
 * the first call from several threads at once.
 * The guard needs __BYTE_ORDER__ (GCC, Clang and the nvcc host compilers
 * define it); a compiler without it compiles this file unchecked. */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "cuvs_util.c: slicing-by-8 crc32 assumes a little-endian host (see cuvs_util.h)"
#endif
static uint32_t       crc32_tab[8][256];
static pthread_once_t crc32_once = PTHREAD_ONCE_INIT;

static void
crc32_init_tables(void)
{
    for (uint32_t i = 0; i < 256; i++)
    {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc32_tab[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++)
    {
        uint32_t c = crc32_tab[0][i];
        for (int k = 1; k < 8; k++)
        {
            c = crc32_tab[0][c & 0xFFu] ^ (c >> 8);
            crc32_tab[k][i] = c;
        }
    }
}

static void
crc32_ensure_table(void)
{
    pthread_once(&crc32_once, crc32_init_tables);
}

uint32_t
cuvs_crc32_stream_begin(void)
{
    crc32_ensure_table();
    return 0xFFFFFFFFu;
}

uint32_t
cuvs_crc32_stream_update(uint32_t crc, const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    crc32_ensure_table();
    /* LE-only (see cuvs_util.h): the low word of an 8-byte load holds the
     * first four bytes. memcpy keeps unaligned loads defined. */
    while (len >= 8)
    {
        uint64_t w;
        uint32_t lo, hi;
        memcpy(&w, p, 8);
        lo = (uint32_t)w ^ crc;
        hi = (uint32_t)(w >> 32);
        crc = crc32_tab[7][lo & 0xFFu] ^ crc32_tab[6][(lo >> 8) & 0xFFu]
            ^ crc32_tab[5][(lo >> 16) & 0xFFu] ^ crc32_tab[4][lo >> 24]
            ^ crc32_tab[3][hi & 0xFFu] ^ crc32_tab[2][(hi >> 8) & 0xFFu]
            ^ crc32_tab[1][(hi >> 16) & 0xFFu] ^ crc32_tab[0][hi >> 24];
        p += 8;
        len -= 8;
    }
    while (len--)
        crc = crc32_tab[0][(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    return crc;
}

/* GF(2) 32x32 matrix helpers for crc32_combine (zlib's method). A matrix is
 * 32 columns; mat[i] is the image of bit i. */
static uint32_t
gf2_times(const uint32_t *mat, uint32_t vec)
{
    uint32_t sum = 0;
    while (vec)
    {
        if (vec & 1u)
            sum ^= *mat;
        vec >>= 1;
        mat++;
    }
    return sum;
}

static void
gf2_square(uint32_t *square, const uint32_t *mat)
{
    for (int n = 0; n < 32; n++)
        square[n] = gf2_times(mat, mat[n]);
}

uint32_t
cuvs_crc32_combine(uint32_t crc1, uint32_t crc2, size_t len2)
{
    uint32_t even[32], odd[32], row = 1;

    if (len2 == 0)
        return crc1;
    /* odd = operator for one zero bit */
    odd[0] = 0xEDB88320u;
    for (int n = 1; n < 32; n++)
    {
        odd[n] = row;
        row <<= 1;
    }
    gf2_square(even, odd);   /* two zero bits */
    gf2_square(odd, even);   /* four zero bits */
    /* apply len2 zero bytes to crc1: square up to 8, 16, ... bits per step */
    for (;;)
    {
        gf2_square(even, odd);
        if (len2 & 1u)
            crc1 = gf2_times(even, crc1);
        len2 >>= 1;
        if (len2 == 0)
            break;
        gf2_square(odd, even);
        if (len2 & 1u)
            crc1 = gf2_times(odd, crc1);
        len2 >>= 1;
        if (len2 == 0)
            break;
    }
    return crc1 ^ crc2;
}

int
cuvs_crc_threads(int ncpu)
{
    int n = ncpu / 3;
    if (n < 2)
        n = 2;
    if (n > 8)
        n = 8;
    return n;
}

/* Parallel CRC over fixed-size chunks: workers take chunk indices from a
 * shared counter, then the per-chunk crcs are folded in order. Every chunk
 * but the last has the same length, so the "append chunk bytes" operator is
 * built once (32 combines) and each fold costs one matrix-vector product. */
typedef struct CrcChunkJob {
    const unsigned char *p;
    size_t   len, chunk, nchunks;
    uint32_t *crcs;
    size_t   next;   /* taken with __atomic_fetch_add */
} CrcChunkJob;

static void *
crc_chunk_worker(void *arg)
{
    CrcChunkJob *j = (CrcChunkJob *)arg;
    for (;;)
    {
        size_t k = __atomic_fetch_add(&j->next, 1, __ATOMIC_RELAXED);
        size_t off, n;
        if (k >= j->nchunks)
            break;
        off = k * j->chunk;
        n = j->len - off < j->chunk ? j->len - off : j->chunk;
        j->crcs[k] = cuvs_crc32(j->p + off, n);
    }
    return NULL;
}

uint32_t
cuvs_crc32_parallel_ex(const void *data, size_t len, int nthreads, size_t chunk)
{
    CrcChunkJob j;
    pthread_t   th[CUVS_CRC_MAX_THREADS];
    uint32_t    op[32], crc;
    int         started = 0, extra;
    size_t      last_len;

    if (chunk == 0)
        chunk = CUVS_CRC_CHUNK_BYTES;
    if (nthreads > CUVS_CRC_MAX_THREADS)
        nthreads = CUVS_CRC_MAX_THREADS;
    memset(&j, 0, sizeof(j));
    j.p = (const unsigned char *)data;
    j.len = len;
    j.chunk = chunk;
    j.nchunks = len ? (len - 1) / chunk + 1 : 0;
    if (nthreads <= 1 || j.nchunks <= 1)
        return cuvs_crc32(data, len);
    j.crcs = malloc(j.nchunks * sizeof(uint32_t));
    if (!j.crcs)
        return cuvs_crc32(data, len);
    crc32_ensure_table();

    /* The caller works too; start at most one helper per remaining chunk.
     * A failed pthread_create only means fewer workers. */
    extra = nthreads - 1;
    if ((size_t)extra > j.nchunks - 1)
        extra = (int)(j.nchunks - 1);
    for (int i = 0; i < extra; i++)
        if (pthread_create(&th[started], NULL, crc_chunk_worker, &j) == 0)
            started++;
    crc_chunk_worker(&j);
    for (int i = 0; i < started; i++)
        pthread_join(th[i], NULL);

    for (int b = 0; b < 32; b++)
        op[b] = cuvs_crc32_combine(1u << b, 0, chunk);
    crc = j.crcs[0];
    for (size_t k = 1; k + 1 < j.nchunks; k++)
        crc = gf2_times(op, crc) ^ j.crcs[k];
    last_len = len - (j.nchunks - 1) * chunk;
    crc = cuvs_crc32_combine(crc, j.crcs[j.nchunks - 1], last_len);
    free(j.crcs);
    return crc;
}

uint32_t
cuvs_crc32_parallel(const void *data, size_t len, int nthreads)
{
    return cuvs_crc32_parallel_ex(data, len, nthreads, CUVS_CRC_CHUNK_BYTES);
}

uint32_t
cuvs_crc32_stream_end(uint32_t crc)
{
    return crc ^ 0xFFFFFFFFu;
}

uint32_t
cuvs_crc32(const void *data, size_t len)
{
    return cuvs_crc32_stream_end(
        cuvs_crc32_stream_update(cuvs_crc32_stream_begin(), data, len));
}

int
cuvs_tids_write(FILE *f, int64_t n_vecs, uint32_t dim, uint32_t metric,
                const uint64_t *tids)
{
    CuvsTidsHeader hdr;
    hdr.magic      = CUVS_TIDS_MAGIC;
    hdr.version    = CUVS_TIDS_VERSION;
    hdr.n_vecs     = n_vecs;
    hdr.dim        = dim;
    hdr.metric     = metric;
    hdr.body_crc32 = cuvs_crc32(tids, (size_t)n_vecs * sizeof(uint64_t));
    hdr.reserved   = 0;

    if (fwrite(&hdr, sizeof(hdr), 1, f) != 1)
        return -1;
    if (fwrite(tids, sizeof(uint64_t), (size_t)n_vecs, f) != (size_t)n_vecs)
        return -1;
    return 0;
}

int
cuvs_tids_read(FILE *f, CuvsTidsHeader *hdr_out, uint64_t **tids_out)
{
    CuvsTidsHeader hdr;
    size_t body_bytes;
    uint64_t *tids;

    *tids_out = NULL;

    if (fread(&hdr, sizeof(hdr), 1, f) != 1)
        return -1;
    if (hdr.magic != CUVS_TIDS_MAGIC)
        return -1;
    if (hdr.version != CUVS_TIDS_VERSION)
        return -1;
    if (hdr.n_vecs <= 0 || hdr.n_vecs > CUVS_TIDS_MAX_VECS)
        return -1;
    /* reserved must be 0 (forward-compat: a future format may use it, so a
     * v1 reader must reject files that set it rather than silently accept). */
    if (hdr.reserved != 0)
        return -1;

    body_bytes = (size_t)hdr.n_vecs * sizeof(uint64_t);
    tids = malloc(body_bytes);
    if (!tids)
        return -1;

    if (fread(tids, sizeof(uint64_t), (size_t)hdr.n_vecs, f) != (size_t)hdr.n_vecs)
    {
        free(tids);
        return -1;
    }
    if (cuvs_crc32(tids, body_bytes) != hdr.body_crc32)
    {
        free(tids);
        return -1;
    }

    if (hdr_out)
        *hdr_out = hdr;
    *tids_out = tids;
    return 0;
}

/* ----------------------------------------------------------------
 * Versioned .vectors sidecar I/O (Phase 3L brute-force mode).
 * Mirrors cuvs_tids_write/read; body is the row-major float matrix.
 * ---------------------------------------------------------------- */
int
cuvs_vectors_write(FILE *f, int64_t n_vecs, uint32_t dim, uint32_t metric,
                   uint32_t base_tids_crc32, const float *vecs)
{
    CuvsVectorsHeader hdr;
    size_t body_n = (size_t)n_vecs * (size_t)dim;

    memset(&hdr, 0, sizeof(hdr));   /* zero struct padding -> deterministic header */
    hdr.magic           = CUVS_VECTORS_MAGIC;
    hdr.version         = CUVS_VECTORS_VERSION;
    hdr.n_vecs          = n_vecs;
    hdr.dim             = dim;
    hdr.metric          = metric;
    hdr.body_crc32      = cuvs_crc32(vecs, body_n * sizeof(float));
    hdr.base_tids_crc32 = base_tids_crc32;
    hdr.reserved        = 0;

    if (fwrite(&hdr, sizeof(hdr), 1, f) != 1)
        return -1;
    if (fwrite(vecs, sizeof(float), body_n, f) != body_n)
        return -1;
    return 0;
}

/* ADR-059: write the .vectors sidecar from N partitions without a contiguous
 * host copy. The body crc32 is accumulated incrementally over the partitions in
 * concatenation order, then the body is written partition-by-partition. Output
 * is byte-identical to cuvs_vectors_write over the logically concatenated
 * corpus (Σ n_each rows). Empty partitions (n_each[i] <= 0) are skipped. */
int
cuvs_vectors_write_multi(FILE *f, const int64_t *n_each, int n_parts, uint32_t dim,
                         uint32_t metric, uint32_t base_tids_crc32,
                         const float *const *part_vecs)
{
    CuvsVectorsHeader hdr;
    int64_t  total = 0;
    uint32_t crc = cuvs_crc32_stream_begin();
    int      i;

    memset(&hdr, 0, sizeof(hdr));   /* zero struct padding -> deterministic header */

    for (i = 0; i < n_parts; i++)
    {
        size_t body_n;
        if (n_each[i] <= 0)
            continue;
        body_n = (size_t)n_each[i] * (size_t)dim;
        crc = cuvs_crc32_stream_update(crc, part_vecs[i], body_n * sizeof(float));
        total += n_each[i];
    }

    hdr.magic           = CUVS_VECTORS_MAGIC;
    hdr.version         = CUVS_VECTORS_VERSION;
    hdr.n_vecs          = total;
    hdr.dim             = dim;
    hdr.metric          = metric;
    hdr.body_crc32      = cuvs_crc32_stream_end(crc);
    hdr.base_tids_crc32 = base_tids_crc32;
    hdr.reserved        = 0;

    if (fwrite(&hdr, sizeof(hdr), 1, f) != 1)
        return -1;
    for (i = 0; i < n_parts; i++)
    {
        size_t body_n;
        if (n_each[i] <= 0)
            continue;
        body_n = (size_t)n_each[i] * (size_t)dim;
        if (fwrite(part_vecs[i], sizeof(float), body_n, f) != body_n)
            return -1;
    }
    return 0;
}

int
cuvs_vectors_read(FILE *f, CuvsVectorsHeader *hdr_out, float **vecs_out)
{
    CuvsVectorsHeader hdr;
    size_t body_n;
    float *vecs;

    *vecs_out = NULL;

    if (fread(&hdr, sizeof(hdr), 1, f) != 1)
        return CUVS_VECTORS_READ_IO;
    if (hdr.magic != CUVS_VECTORS_MAGIC)
        return CUVS_VECTORS_READ_BAD;
    if (hdr.version != CUVS_VECTORS_VERSION)
        return CUVS_VECTORS_READ_BAD;
    if (hdr.n_vecs <= 0 || hdr.n_vecs > CUVS_TIDS_MAX_VECS)
        return CUVS_VECTORS_READ_BAD;
    if (hdr.dim == 0 || hdr.dim > CUVS_VECTORS_MAX_DIM)
        return CUVS_VECTORS_READ_BAD;
    /* reserved must be 0 (forward-compat, like .tids). */
    if (hdr.reserved != 0)
        return CUVS_VECTORS_READ_BAD;

    body_n = (size_t)hdr.n_vecs * (size_t)hdr.dim;

    /* A file shorter than its header says (header + n_vecs * dim floats) is
     * truncated: that is content, so the same file fails the same way again
     * (READ_BAD), not a short read. The size comes from seeking to the end
     * (ISO C: this file is also built with -std=c11, so no fstat/fileno) and
     * is compared by division so the size product cannot overflow. A stream
     * that cannot seek falls through to the read below. */
    {
        long pos = ftell(f);

        if (pos >= 0 && fseek(f, 0, SEEK_END) == 0)
        {
            long end = ftell(f);

            if (fseek(f, pos, SEEK_SET) != 0)
                return CUVS_VECTORS_READ_IO;
            if (end >= 0)
            {
                uint64_t avail = end > pos ? (uint64_t)(end - pos) : 0;
                if (avail / sizeof(float) < (uint64_t) body_n)
                    return CUVS_VECTORS_READ_BAD;
            }
        }
    }

    vecs = malloc(body_n * sizeof(float));
    if (!vecs)
        return CUVS_VECTORS_READ_IO;

    if (fread(vecs, sizeof(float), body_n, f) != body_n)
    {
        free(vecs);
        return CUVS_VECTORS_READ_IO;
    }
    /* Whole-body verification runs while the daemon holds g_index_mutex
     * (brute_force cache build), so it is split over clamp(ncpu / 3, 2, 8)
     * threads (ncpu = online cpus; a cgroup quota is not seen) to shorten that
     * stall. Same crc value. */
    if (cuvs_crc32_parallel(vecs, body_n * sizeof(float),
                            cuvs_crc_threads((int)sysconf(_SC_NPROCESSORS_ONLN)))
        != hdr.body_crc32)
    {
        free(vecs);
        return CUVS_VECTORS_READ_BAD;
    }

    if (hdr_out)
        *hdr_out = hdr;
    *vecs_out = vecs;
    return 0;
}

/* ----------------------------------------------------------------
 * Hardware profile (ADR-075) write/read. Self-contained struct; body_crc32
 * covers all bytes after it (offsetof(probe_status)..end).
 * ---------------------------------------------------------------- */
/* On-disk wire format is fixed; a field reorder that changes these sizes would
 * silently break cross-daemon reads. Fail the build instead. */
_Static_assert(CUVS_HWPROFILE_SZ_V1 == 136, "cuvs_hw_profile v1 wire size drifted");
_Static_assert(CUVS_HWPROFILE_SZ_V2 == 152, "cuvs_hw_profile v2 wire size drifted");

int
cuvs_hw_profile_write(FILE *f, CuvsHwProfile *p)
{
    size_t off = offsetof(CuvsHwProfile, probe_status);

    p->magic      = CUVS_HWPROFILE_MAGIC;
    p->version    = CUVS_HWPROFILE_VERSION;
    p->reserved   = 0;
    p->body_crc32 = cuvs_crc32((const char *)p + off, sizeof(*p) - off);

    if (fwrite(p, sizeof(*p), 1, f) != 1)
        return -1;
    return 0;
}

int
cuvs_hw_profile_read(FILE *f, CuvsHwProfile *out)
{
    CuvsHwProfile p;
    size_t        off = offsetof(CuvsHwProfile, probe_status);
    size_t        total_sz, body_sz;
    uint32_t      hdr[3];   /* magic, version, body_crc32 — the pre-CRC header */

    /* Seed DEFAULTs so reading a v1 file leaves the v2 tail (cpu_dist_tput,
     * gpu_cagra_lat_us) at compiled DEFAULT with their probe bits clear → the
     * planner falls back to the legacy cost path for those coefficients. */
    memset(&p, 0, sizeof(p));
    p.cpu_dist_tput    = CUVS_HWP_DEFAULT_CPU_DIST;
    p.gpu_cagra_lat_us = CUVS_HWP_DEFAULT_CAGRA_LAT;

    if (fread(hdr, sizeof(hdr), 1, f) != 1)   /* off == sizeof(hdr) == 12 */
        return -1;
    if (hdr[0] != CUVS_HWPROFILE_MAGIC)
        return -1;
    if (hdr[1] == 1u)
        total_sz = CUVS_HWPROFILE_SZ_V1;
    else if (hdr[1] == 2u)
        total_sz = CUVS_HWPROFILE_SZ_V2;
    else
        return -1;                            /* unknown version */
    p.magic = hdr[0]; p.version = hdr[1]; p.body_crc32 = hdr[2];

    body_sz = total_sz - off;                 /* probe_status..end for this version */
    if (fread((char *) &p + off, body_sz, 1, f) != 1)
        return -1;
    if (p.reserved != 0)
        return -1;
    if (cuvs_crc32((const char *) &p + off, body_sz) != p.body_crc32)
        return -1;

    if (out)
        *out = p;
    return 0;
}

/* ----------------------------------------------------------------
 * Versioned .shards manifest I/O (Phase 3F multi-GPU sharding).
 * ---------------------------------------------------------------- */
int
cuvs_shards_write(FILE *f, uint32_t shard_count, int64_t n_vecs,
                  uint32_t dim, uint32_t metric, uint32_t base_tids_crc32,
                  const CuvsShardRecord *recs)
{
    CuvsShardsHeader hdr;
    size_t body_bytes = (size_t)shard_count * sizeof(CuvsShardRecord);

    hdr.magic           = CUVS_SHARDS_MAGIC;
    hdr.version         = CUVS_SHARDS_VERSION;
    hdr.shard_count     = shard_count;
    hdr.base_tids_crc32 = base_tids_crc32;
    hdr.n_vecs          = n_vecs;
    hdr.dim             = dim;
    hdr.metric          = metric;
    hdr.body_crc32      = cuvs_crc32(recs, body_bytes);
    hdr.reserved        = 0;

    if (fwrite(&hdr, sizeof(hdr), 1, f) != 1)
        return -1;
    if (fwrite(recs, sizeof(CuvsShardRecord), shard_count, f) != shard_count)
        return -1;
    return 0;
}

int
cuvs_shards_read(FILE *f, CuvsShardsHeader *hdr_out, CuvsShardRecord **recs_out)
{
    CuvsShardsHeader hdr;
    CuvsShardRecord *recs;
    size_t body_bytes;
    int64_t sum_n;

    *recs_out = NULL;

    if (fread(&hdr, sizeof(hdr), 1, f) != 1)
        return -1;
    if (hdr.magic != CUVS_SHARDS_MAGIC)
        return -1;
    if (hdr.version != CUVS_SHARDS_VERSION)
        return -1;
    if (hdr.reserved != 0)
        return -1;
    if (hdr.shard_count == 0 || hdr.shard_count > CUVS_SHARDS_MAX)
        return -1;
    if (hdr.n_vecs <= 0 || hdr.n_vecs > CUVS_TIDS_MAX_VECS)
        return -1;
    if (hdr.dim == 0)
        return -1;

    body_bytes = (size_t)hdr.shard_count * sizeof(CuvsShardRecord);
    recs = malloc(body_bytes);
    if (!recs)
        return -1;

    if (fread(recs, sizeof(CuvsShardRecord), hdr.shard_count, f) != hdr.shard_count)
    {
        free(recs);
        return -1;
    }
    if (cuvs_crc32(recs, body_bytes) != hdr.body_crc32)
    {
        free(recs);
        return -1;
    }

    /* Semantic invariants: a structurally valid manifest must describe a
     * complete, gap-free covering of [0, n_vecs). Reject otherwise (fail
     * closed) so a corrupt/incoherent manifest never yields a partial index. */
    sum_n = 0;
    for (uint32_t i = 0; i < hdr.shard_count; i++)
    {
        if (recs[i].reserved != 0)
            goto reject;
        if (recs[i].shard_id != i)              /* records ordered by shard id */
            goto reject;
        if (recs[i].tid_offset != sum_n)        /* contiguous from 0 */
            goto reject;
        if (recs[i].n_vecs <= 0 || recs[i].n_vecs > CUVS_TIDS_MAX_VECS)
            goto reject;
        if (recs[i].dim != hdr.dim || recs[i].metric != hdr.metric)
            goto reject;
        sum_n += recs[i].n_vecs;
    }
    if (sum_n != hdr.n_vecs)                     /* full coverage */
        goto reject;

    if (hdr_out)
        *hdr_out = hdr;
    *recs_out = recs;
    return 0;

reject:
    free(recs);
    return -1;
}

/* ----------------------------------------------------------------
 * Auto VRAM-based shard count (Phase 3G). Pure arithmetic, no CUDA — the
 * daemon supplies the runtime inputs (per-GPU VRAM budget, usable GPU count)
 * and this decides how many shards a logical index needs.
 *
 * Returns:
 *   1            -> unsharded (fits one GPU, or budget unknown/unlimited, or
 *                   corpus too small to shard). Preserves legacy behavior.
 *   2..max       -> split into this many contiguous shards.
 *   0            -> does not fit even when maximally sharded -> caller fails
 *                   closed (build error), never a partial/over-budget index.
 *
 * `needed` mirrors estimate_vram_bytes() in pg_cuvs_server.c exactly:
 * n_vecs * (dim*sizeof(float) + 16*4). Keep the two in sync.
 * ---------------------------------------------------------------- */
int
cuvs_auto_shard_count(int64_t n_vecs, int dim, size_t per_gpu_budget_bytes,
                      int n_gpus, int max_shards)
{
    size_t needed;
    int    cap;
    int    want;

    if (n_vecs <= 0 || dim <= 0 || n_gpus <= 0)
        return 1;
    if (per_gpu_budget_bytes == 0)
        return 1;                       /* unlimited/unknown budget: don't auto-shard */

    needed = (size_t) n_vecs * ((size_t) dim * sizeof(float) + 16 * 4);
    if (needed <= per_gpu_budget_bytes)
        return 1;                       /* fits a single GPU */

    /* Cap shard count by usable GPUs, the sanity max, and the >=2-vectors-per-
     * shard floor (CAGRA aborts on a 1-vector shard). */
    cap = n_gpus;
    if (max_shards > 0 && cap > max_shards)
        cap = max_shards;
    if ((int64_t) cap > n_vecs / 2)
        cap = (int) (n_vecs / 2);
    if (cap < 2)
        return 0;                       /* can't split enough to fit */

    /* ceil(needed / per_gpu_budget_bytes) shards of ~equal size. */
    want = (int) ((needed + per_gpu_budget_bytes - 1) / per_gpu_budget_bytes);
    if (want < 2)
        want = 2;
    if (want > cap)
        return 0;                       /* even cap shards each exceed budget */
    return want;
}

/* ----------------------------------------------------------------
 * Versioned .delta pending-insert sidecar I/O (Phase 3A).
 * ---------------------------------------------------------------- */
void
cuvs_delta_header_init(CuvsDeltaHeader *h, uint32_t dim, uint32_t metric,
                       uint32_t base_tids_crc32)
{
    h->magic           = CUVS_DELTA_MAGIC;
    h->version         = CUVS_DELTA_VERSION;
    h->n_rows          = 0;
    h->dim             = dim;
    h->metric          = metric;
    h->base_tids_crc32 = base_tids_crc32;
    h->reserved        = 0;
}

int
cuvs_delta_validate(const CuvsDeltaHeader *h, int64_t body_bytes)
{
    if (h->magic != CUVS_DELTA_MAGIC)
        return -1;
    if (h->version != CUVS_DELTA_VERSION)
        return -1;
    if (h->reserved != 0)
        return -1;
    if (h->dim == 0)
        return -1;
    if (h->n_rows < 0 || h->n_rows > CUVS_TIDS_MAX_VECS)
        return -1;
    if (body_bytes < 0)
        return -1;
    /* Body must be exactly n_rows fixed-width records — catches truncation. */
    if ((uint64_t) body_bytes
        != (uint64_t) h->n_rows * cuvs_delta_record_bytes(h->dim))
        return -1;
    return 0;
}

int
cuvs_delta_read_header(FILE *f, CuvsDeltaHeader *out)
{
    CuvsDeltaHeader h;

    if (fread(&h, sizeof(h), 1, f) != 1)
        return -1;
    if (h.magic != CUVS_DELTA_MAGIC)
        return -1;
    if (h.version != CUVS_DELTA_VERSION)
        return -1;
    if (h.reserved != 0)
        return -1;
    if (out)
        *out = h;
    return 0;
}

/* ----------------------------------------------------------------
 * Tombstone sidecar helpers (Phase 3A-4)
 * ---------------------------------------------------------------- */
void
cuvs_tombstone_header_init(CuvsTombstoneHeader *h, uint32_t base_tids_crc32)
{
    h->magic           = CUVS_TOMBSTONE_MAGIC;
    h->version         = CUVS_TOMBSTONE_VERSION;
    h->n_entries       = 0;
    h->base_tids_crc32 = base_tids_crc32;
    h->reserved        = 0;
    h->base_n_vecs     = 0;
}

int
cuvs_tombstone_positions_hold(const CuvsTombstoneHeader *h, const uint64_t *tids, int64_t n_vecs)
{
    if (h->base_n_vecs == 0)
        return 1;
    if (n_vecs < 0 || h->base_n_vecs > (uint64_t) n_vecs)
        return 0;
    return cuvs_crc32(tids, (size_t) h->base_n_vecs * sizeof(uint64_t)) == h->base_tids_crc32;
}

int
cuvs_tombstone_absorbed(uint32_t absorbed_crc32, uint32_t tids_crc32, int64_t journal_rows)
{
    return absorbed_crc32 != 0 && absorbed_crc32 == tids_crc32 && journal_rows == 0;
}

/* ----------------------------------------------------------------
 * Absorbed mark (see cuvs_util.h)
 * ---------------------------------------------------------------- */
void
cuvs_absorbed_init(CuvsAbsorbed *a, uint32_t tids_body_crc32)
{
    a->magic           = CUVS_ABSORBED_MAGIC;
    a->version         = CUVS_ABSORBED_VERSION;
    a->tids_body_crc32 = tids_body_crc32;
    a->crc             = cuvs_crc32(a, offsetof(CuvsAbsorbed, crc));
}

uint32_t
cuvs_absorbed_tids_crc(const void *buf, size_t len)
{
    CuvsAbsorbed a;

    if (len != sizeof(a))
        return 0;
    memcpy(&a, buf, sizeof(a));
    if (a.magic != CUVS_ABSORBED_MAGIC || a.version != CUVS_ABSORBED_VERSION
        || a.crc != cuvs_crc32(&a, offsetof(CuvsAbsorbed, crc)))
        return 0;
    return a.tids_body_crc32;
}

/* ----------------------------------------------------------------
 * Pair file (see cuvs_util.h)
 * ---------------------------------------------------------------- */
void
cuvs_pair_init(CuvsPair *p, int64_t tids_n_vecs, uint32_t tids_body_crc32, uint64_t cagra_size,
               int64_t cagra_mtime_sec, int64_t cagra_mtime_nsec, uint64_t cagra_ino)
{
    memset(p, 0, sizeof(*p));
    p->magic            = CUVS_PAIR_MAGIC;
    p->version          = CUVS_PAIR_VERSION;
    p->tids_n_vecs      = tids_n_vecs;
    p->tids_body_crc32  = tids_body_crc32;
    p->cagra_size       = cagra_size;
    p->cagra_mtime_sec  = cagra_mtime_sec;
    p->cagra_mtime_nsec = cagra_mtime_nsec;
    p->cagra_ino        = cagra_ino;
    p->crc              = cuvs_crc32(p, offsetof(CuvsPair, crc));
}

int
cuvs_pair_matches(const void *buf, size_t len, const CuvsPair *now)
{
    CuvsPair p;

    if (len != sizeof(p))
        return 0;
    memcpy(&p, buf, sizeof(p));
    if (p.magic != CUVS_PAIR_MAGIC || p.version != CUVS_PAIR_VERSION
        || p.crc != cuvs_crc32(&p, offsetof(CuvsPair, crc)))
        return 0;
    return memcmp(&p, now, sizeof(p)) == 0;
}

/* ----------------------------------------------------------------
 * Extend journal (see cuvs_util.h)
 * ---------------------------------------------------------------- */
size_t
cuvs_xlog_record_bytes(uint32_t dim)
{
    return 24 + (size_t) dim * sizeof(float) + 4;
}

void
cuvs_xlog_header_init(CuvsXlogHeader *h, uint32_t dim, uint32_t metric,
                      int64_t base_n_vecs, uint32_t base_tids_crc32, uint64_t base_graph_inode)
{
    memset(h, 0, sizeof(*h));
    h->magic           = CUVS_XLOG_MAGIC;
    h->version         = CUVS_XLOG_VERSION;
    h->dim             = dim;
    h->metric          = metric;
    h->base_n_vecs     = base_n_vecs;
    h->base_graph_inode = base_graph_inode;
    h->base_tids_crc32 = base_tids_crc32;
    h->hdr_crc         = cuvs_crc32(h, offsetof(CuvsXlogHeader, hdr_crc));
    h->synced_rows_crc = cuvs_crc32(&h->synced_rows, sizeof(h->synced_rows));
}

int
cuvs_xlog_header_ok(const CuvsXlogHeader *h)
{
    return h->magic == CUVS_XLOG_MAGIC && h->version == CUVS_XLOG_VERSION
           && h->hdr_crc == cuvs_crc32(h, offsetof(CuvsXlogHeader, hdr_crc));
}

void
cuvs_xlog_record_encode(unsigned char *buf, uint32_t dim, uint64_t item, uint64_t tid,
                        uint64_t durable, const float *vec)
{
    size_t   body = 24 + (size_t) dim * sizeof(float);
    uint32_t crc;

    memcpy(buf, &item, 8);
    memcpy(buf + 8, &tid, 8);
    memcpy(buf + 16, &durable, 8);
    memcpy(buf + 24, vec, (size_t) dim * sizeof(float));
    crc = cuvs_crc32(buf, body);
    memcpy(buf + body, &crc, 4);
}

int
cuvs_xlog_record_decode(const unsigned char *buf, uint32_t dim, uint64_t *item, uint64_t *tid,
                        uint64_t *durable, float *vec)
{
    size_t   body = 24 + (size_t) dim * sizeof(float);
    uint32_t crc;

    memcpy(&crc, buf + body, 4);
    if (crc != cuvs_crc32(buf, body))
        return -1;
    memcpy(item, buf, 8);
    memcpy(tid, buf + 8, 8);
    memcpy(durable, buf + 16, 8);
    if (vec)
        memcpy(vec, buf + 24, (size_t) dim * sizeof(float));
    return 0;
}

void
cuvs_xlog_scan(const unsigned char *buf, size_t len, uint32_t dim, uint32_t metric,
               int64_t tids_n_vecs, uint32_t tids_crc32, CuvsXlogScan *out)
{
    CuvsXlogHeader h;
    size_t         rb, off;
    int64_t        n = 0;
    uint64_t       first = 0, prev = 0, synced = 0;

    memset(out, 0, sizeof(*out));
    if (len == 0)
    {
        out->cls = CUVS_XLOG_NONE;
        return;
    }
    if (len < sizeof(h) || dim == 0)
    {
        out->cls = CUVS_XLOG_CORRUPT;
        return;
    }
    memcpy(&h, buf, sizeof(h));
    if (!cuvs_xlog_header_ok(&h))
    {
        out->cls = CUVS_XLOG_CORRUPT;
        return;
    }
    if (h.base_n_vecs != tids_n_vecs || h.base_tids_crc32 != tids_crc32)
    {
        out->cls = CUVS_XLOG_OTHER;
        return;
    }
    if (h.dim != dim || h.metric != metric)
    {
        out->cls = CUVS_XLOG_CORRUPT;
        return;
    }
    if (h.synced_rows_crc == cuvs_crc32(&h.synced_rows, sizeof(h.synced_rows)))
        synced = h.synced_rows;
    rb  = cuvs_xlog_record_bytes(dim);
    off = sizeof(h);
    while (off + rb <= len)
    {
        uint64_t item, tid, durable;

        if (cuvs_xlog_record_decode(buf + off, dim, &item, &tid, &durable, NULL) != 0)
            break;                              /* torn or damaged: nothing after it counts */
        if (n == 0)
            first = item;
        else if (item != prev + 1)
            break;                              /* not contiguous */
        if (durable <= (uint64_t) n && durable > synced)
            synced = durable;
        prev = item;
        n++;
        off += rb;
    }
    out->n_rows    = n;
    out->n_dropped = (int64_t) (len - off);
    out->cls       = CUVS_XLOG_REPLAY;
    if ((n > 0 && first != (uint64_t) tids_n_vecs) || synced > (uint64_t) n)
    {
        out->cls    = CUVS_XLOG_CORRUPT;
        out->n_rows = 0;
        return;
    }
    out->n_durable = (int64_t) synced;
    out->base_graph_inode = h.base_graph_inode;
    /* What follows the valid prefix is a torn tail unless a later intact record says record n was
     * already fsynced when it was written: then record n was acknowledged and is lost. */
    for (size_t o2 = off + rb; o2 + rb <= len; o2 += rb)
    {
        uint64_t item, tid, durable;

        if (cuvs_xlog_record_decode(buf + o2, dim, &item, &tid, &durable, NULL) == 0
            && durable > (uint64_t) n)
        {
            out->cls    = CUVS_XLOG_CORRUPT;
            out->n_rows = 0;
            return;
        }
    }
}

int
cuvs_first_unique_tids(const void *base, size_t stride, size_t tid_off, int n, int k, int *idx_out)
{
    int out = 0;

    for (int i = 0; i < n && out < k; i++)
    {
        uint64_t t;
        int      dup = 0;

        memcpy(&t, (const char *) base + (size_t) i * stride + tid_off, sizeof(t));
        for (int j = 0; j < out && !dup; j++)
        {
            uint64_t u;

            memcpy(&u, (const char *) base + (size_t) idx_out[j] * stride + tid_off, sizeof(u));
            dup = t == u;
        }
        if (!dup)
            idx_out[out++] = i;
    }
    return out;
}

int
cuvs_tombstone_validate(const CuvsTombstoneHeader *h, int64_t body_bytes)
{
    if (h->magic != CUVS_TOMBSTONE_MAGIC)   return -1;
    if (h->version != CUVS_TOMBSTONE_VERSION) return -1;
    if (h->reserved != 0)                    return -1;
    if (h->n_entries < 0 || h->n_entries > CUVS_TIDS_MAX_VECS) return -1;
    if (body_bytes < 0)                      return -1;
    if ((uint64_t)body_bytes != (uint64_t)h->n_entries * sizeof(CuvsTombstoneRecord))
        return -1;
    return 0;
}

int
cuvs_tombstone_read_header(FILE *f, CuvsTombstoneHeader *out)
{
    CuvsTombstoneHeader h;
    if (fread(&h, sizeof(h), 1, f) != 1)
        return -1;
    if (h.magic != CUVS_TOMBSTONE_MAGIC)
        return -1;
    if (h.version != CUVS_TOMBSTONE_VERSION)
        return -1;
    if (h.reserved != 0)
        return -1;
    if (out)
        *out = h;
    return 0;
}

#ifdef CUVS_TEST_HOOKS
int
cuvs_fault(const char *name)
{
    return getenv(name) != NULL;
}
#endif

/* ----------------------------------------------------------------
 * Circuit breaker state (process-local)
 * ---------------------------------------------------------------- */
CuvsCircuitBreaker cuvs_circuit_breakers[CUVS_MAX_TRACKED_INDEXES];
int                cuvs_n_circuit_breakers = 0;

static CuvsCircuitBreaker *
find_breaker(uint32_t index_oid)
{
    for (int i = 0; i < cuvs_n_circuit_breakers; i++)
        if (cuvs_circuit_breakers[i].index_oid == index_oid)
            return &cuvs_circuit_breakers[i];
    return NULL;
}

static CuvsCircuitBreaker *
find_or_create_breaker(uint32_t index_oid)
{
    CuvsCircuitBreaker *b = find_breaker(index_oid);
    if (b)
        return b;

    if (cuvs_n_circuit_breakers < CUVS_MAX_TRACKED_INDEXES)
    {
        b = &cuvs_circuit_breakers[cuvs_n_circuit_breakers++];
        memset(b, 0, sizeof(*b));
        b->index_oid = index_oid;
        return b;
    }
    return NULL;
}

/* Statuses that never touch the breaker: success, the caller's own cancel,
 * user/config errors (DIM/METRIC), and states already gated at plan time
 * (STALE, NO_VECTORS), or a concurrent change that can be retried. GRAPH_DEGREE counts
 * (permanent: the graph does not narrow by waiting), so new plans of that index go to the CPU. */
static int
circuit_status_is_counted(int status)
{
    return !(status == CUVS_STATUS_OK
             || status == CUVS_STATUS_CANCELED
             || status == CUVS_STATUS_DIM_MISMATCH
             || status == CUVS_STATUS_METRIC_MISMATCH
             || status == CUVS_STATUS_STALE
             || status == CUVS_STATUS_NOT_CURRENT
             || status == CUVS_STATUS_SEARCH_RETRY
             || status == CUVS_STATUS_NO_VECTORS);
}

/* UC-2: transient = the condition clears without operator action (VRAM
 * pressure, a reload in flight, an attempt timeout), so a TTL probe is safe.
 * A protocol skew or AR0 (configured limit) does not clear by waiting, so
 * those, and every unexplained counted status, stay permanent as before. */
int
cuvs_circuit_reason_is_transient(int status, int reason)
{
    if (status == CUVS_STATUS_PROTO_MISMATCH)
        return 0;

    switch (reason)
    {
        case CUVS_ADMISSION_AR1:
        case CUVS_ADMISSION_AR2:
        case CUVS_ADMISSION_AR3:
        case CUVS_ADMISSION_AR4:    /* search path: reload (r18 A-8) */
        case CUVS_ADMISSION_AR5:
        case CUVS_ADMISSION_OOM:    /* post-admission OOM */
        case CUVS_ADMISSION_ATT:
        case CUVS_ADMISSION_PHYS:
            return 1;
        case CUVS_ADMISSION_NONE:
            /* No reason code: the VRAM-shortage status, and a GPU search failure
             * that the daemon reported as that status before it had its own. */
            return status == CUVS_STATUS_OOM_FALLBACK || status == CUVS_STATUS_GPU_SEARCH_FAILED;
        default:
            return 0;               /* AR0 and unlisted reasons */
    }
}

void
cuvs_circuit_record_failure(uint32_t index_oid, int threshold,
                            int transient, int64_t now)
{
    CuvsCircuitBreaker *b = find_or_create_breaker(index_oid);
    if (!b)
        return;
    b->consecutive_errors++;

    if (b->half_open)
    {
        /* The single half-open probe failed: re-open regardless of the
         * threshold, and let the new reason decide whether the TTL restarts
         * (transient) or the breaker now needs a manual reset (permanent). */
        b->half_open = 0;
        b->open      = 1;
        b->transient = transient ? 1 : 0;
        b->opened_at = now;
        return;
    }

    if (b->open)
    {
        /* Already open: a permanent reason is sticky; a transient one only
         * pushes the TTL forward. */
        b->transient = (b->transient && transient) ? 1 : 0;
        if (b->transient)
            b->opened_at = now;
        return;
    }

    if (b->consecutive_errors >= threshold)
    {
        b->open      = 1;
        b->transient = transient ? 1 : 0;
        b->opened_at = now;
    }
}

void
cuvs_circuit_record_status_reason(uint32_t index_oid, int threshold,
                                  int status, int reason, int64_t now)
{
    if (!circuit_status_is_counted(status))
        return;

    cuvs_circuit_record_failure(index_oid, threshold,
                                cuvs_circuit_reason_is_transient(status, reason),
                                now);
}

CuvsCircuitState
cuvs_circuit_state(uint32_t index_oid, int64_t now, int ttl_s)
{
    CuvsCircuitBreaker *b = find_breaker(index_oid);

    if (!b || !b->open)
        return CUVS_CIRCUIT_CLOSED;
    if (b->half_open)
        return CUVS_CIRCUIT_HALF_OPEN;
    if (b->transient && now - b->opened_at >= (int64_t) (ttl_s < 0 ? 0 : ttl_s))
    {
        /* Counted here, once: the flag routes later calls to the branch
         * above until the probe resolves. */
        b->half_open = 1;
        b->half_open_count++;
        return CUVS_CIRCUIT_HALF_OPEN;
    }
    return CUVS_CIRCUIT_OPEN;
}

CuvsCircuitExecAction
cuvs_circuit_exec_action(CuvsCircuitState state)
{
    return state == CUVS_CIRCUIT_OPEN ? CUVS_CIRCUIT_EXEC_ERROR
                                      : CUVS_CIRCUIT_EXEC_TRY_GPU;
}

const char *
cuvs_circuit_state_name(CuvsCircuitState state)
{
    switch (state)
    {
        case CUVS_CIRCUIT_OPEN:      return "open";
        case CUVS_CIRCUIT_HALF_OPEN: return "half_open";
        default:                     return "closed";
    }
}

void
cuvs_circuit_record_error(uint32_t index_oid, int threshold)
{
    cuvs_circuit_record_failure(index_oid, threshold, 0, (int64_t) time(NULL));
}

void
cuvs_circuit_record_status(uint32_t index_oid, int threshold, int status)
{
    cuvs_circuit_record_status_reason(index_oid, threshold, status,
                                      CUVS_ADMISSION_NONE, (int64_t) time(NULL));
}

void
cuvs_circuit_record_success(uint32_t index_oid)
{
    CuvsCircuitBreaker *b = find_breaker(index_oid);
    if (!b)
        return;
    b->consecutive_errors = 0;
    /* Only the half-open probe closes the breaker. A fully open breaker is
     * never attempted, so a success seen there is not its probe. */
    if (b->half_open)
    {
        b->half_open = 0;
        b->open      = 0;
    }
}

void
cuvs_circuit_reset(uint32_t index_oid)
{
    CuvsCircuitBreaker *b = find_breaker(index_oid);
    if (!b)
        return;
    b->consecutive_errors = 0;
    b->open      = 0;
    b->half_open = 0;
}

int
cuvs_circuit_is_open(uint32_t index_oid)
{
    CuvsCircuitBreaker *b = find_breaker(index_oid);
    return b ? (b->open && !b->half_open) : 0;
}

void
cuvs_circuit_reset_all(void)
{
    memset(cuvs_circuit_breakers, 0, sizeof(cuvs_circuit_breakers));
    cuvs_n_circuit_breakers = 0;
}

/* ----------------------------------------------------------------
 * Phase 3L-9 / #160: micro-batch grouping (pure).
 * ---------------------------------------------------------------- */
void
cuvs_batch_group(const CuvsBatchKey *keys, int n,
                    int *group_id_out, int *n_groups_out)
{
    int ng = 0;
    for (int i = 0; i < n; i++)
    {
        int g = -1;
        /* Reuse the group of the first earlier request with an identical key. */
        for (int j = 0; j < i; j++)
        {
            if (keys[j].db_oid    == keys[i].db_oid &&
                keys[j].index_oid == keys[i].index_oid &&
                keys[j].precision == keys[i].precision &&
                keys[j].dim       == keys[i].dim &&
                keys[j].mode      == keys[i].mode &&
                (keys[i].mode != 0 ||
                 (keys[j].itopk_size == keys[i].itopk_size &&
                  keys[j].search_width == keys[i].search_width &&
                  keys[j].delta_search_mode == keys[i].delta_search_mode)))
            {
                g = group_id_out[j];
                break;
            }
        }
        if (g < 0)
            g = ng++;               /* new key -> next dense, first-seen group id */
        group_id_out[i] = g;
    }
    if (n_groups_out)
        *n_groups_out = ng;
}

/* ----------------------------------------------------------------
 * Build shape class for [admit] (v5 C3 definition, carried by v6 C3).
 * ---------------------------------------------------------------- */
const char *
cuvs_build_shape_class(int64_t n, uint32_t dim, uint32_t metric, uint32_t gd,
                       uint32_t igd, uint32_t build_algo)
{
    int ivf  = build_algo == CUVS_CAGRA_BUILD_IVF_PQ;
    int autoa = build_algo == CUVS_CAGRA_BUILD_AUTO;

    if (gd == 0)
        gd = 64;
    if (igd == 0)
        igd = 128;
    if (dim != 768 || metric != CUVS_METRIC_L2)
        return "extrapolated";
    if ((n == 999000 &&
         ((ivf && ((gd == 32 && igd == 128) || (gd == 64 && igd == 256) ||
                   (gd == 32 && igd == 64))) ||
          (autoa && gd == 64 && igd == 128))) ||
        ((n == 250000 || n == 500000) && ivf && gd == 32 && igd == 128))
        return "checked";
    if ((ivf || autoa) && gd >= 32 && gd <= 64 && igd >= 64 && igd <= 256 && igd >= gd &&
        n >= 250000 && n <= 999000)
        return "bracketed";
    return "extrapolated";
}

/* ----------------------------------------------------------------
 * I3 admission rejection payload codec (cuvs_util.h).
 * ---------------------------------------------------------------- */
static const char *const cuvs_admission_reason_names[] = {
    "AR0", "AR1", "AR2", "AR3", "AR4", "AR5", "AR6", "AR7", "AR8", "OOM", "ATT", "PHYS"
};
#define CUVS_ADMISSION_N_REASONS \
    ((int) (sizeof(cuvs_admission_reason_names) / sizeof(cuvs_admission_reason_names[0])))

uint32_t
cuvs_admission_mib(uint64_t bytes)
{
    uint64_t mib = bytes >> 20;
    return mib > CUVS_ADMISSION_SCALAR_MAX ? CUVS_ADMISSION_SCALAR_MAX : (uint32_t) mib;
}

uint32_t
cuvs_admission_count(uint64_t count)
{
    return count > CUVS_ADMISSION_SCALAR_MAX ? CUVS_ADMISSION_SCALAR_MAX : (uint32_t) count;
}

const char *
cuvs_admission_reason_name(CuvsAdmissionReason reason)
{
    if ((int) reason < 0 || (int) reason >= CUVS_ADMISSION_N_REASONS)
        return NULL;
    return cuvs_admission_reason_names[reason];
}

const char *
cuvs_admission_sqlstate(CuvsAdmissionReason reason)
{
    if (cuvs_admission_reason_name(reason) == NULL)
        return NULL;
    if (reason == CUVS_ADMISSION_AR0)
        return CUVS_ADMISSION_SQLSTATE_LIMIT;
    if (reason == CUVS_ADMISSION_AR6)
        return CUVS_ADMISSION_SQLSTATE_WORKSPACE;
    return CUVS_ADMISSION_SQLSTATE_MEMORY;
}

int
cuvs_admission_reason_transient(CuvsAdmissionReason reason)
{
    const char *state = cuvs_admission_sqlstate(reason);
    return state != NULL && strcmp(state, CUVS_ADMISSION_SQLSTATE_MEMORY) == 0;
}

static uint32_t
cuvs_admission_sat(uint32_t v)
{
    return v > CUVS_ADMISSION_SCALAR_MAX ? CUVS_ADMISSION_SCALAR_MAX : v;
}

/* Append to buf at *pos; -1 when it does not fit. */
static int
cuvs_admission_put(char *buf, size_t cap, size_t *pos, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static int
cuvs_admission_put(char *buf, size_t cap, size_t *pos, const char *fmt, ...)
{
    va_list ap;
    int     w;

    va_start(ap, fmt);
    w = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (w < 0 || (size_t) w >= cap - *pos)
        return -1;
    *pos += (size_t) w;
    return 0;
}

int
cuvs_admission_encode(const CuvsAdmissionFields *in, char *buf, size_t cap)
{
    const char *name;
    size_t      pos = 0;
    uint32_t    pm;
    int         ok = 0;

    if (buf == NULL || cap == 0)
        return -1;
    buf[0] = '\0';
    if (in == NULL || (name = cuvs_admission_reason_name(in->reason)) == NULL)
        return -1;
    pm = in->present;
    if (in->n_cand > CUVS_ADMISSION_MAX_CANDIDATES)
        return -1;
    if ((pm & CUVS_ADM_F_W) && in->w != CUVS_ADMISSION_WAIT_QUERIES &&
        in->w != CUVS_ADMISSION_WAIT_UNPIN)
        return -1;
    if ((pm & CUVS_ADM_F_R) && in->r > 1)
        return -1;
    for (uint32_t c = 0; c < in->n_cand; c++)
        if (in->cand[c].idle_s < CUVS_ADMISSION_IDLE_NEVER)
            return -1;

#define PUT1(bit, key, v) \
    if (ok == 0 && (pm & (bit))) \
        ok = cuvs_admission_put(buf, cap, &pos, " " key "=%u", cuvs_admission_sat(v))
#define PUT2(bit, key, a, b) \
    if (ok == 0 && (pm & (bit))) \
        ok = cuvs_admission_put(buf, cap, &pos, " " key "=%u/%u", \
                                cuvs_admission_sat(a), cuvs_admission_sat(b))
    ok = cuvs_admission_put(buf, cap, &pos, "%s", name);
    PUT1(CUVS_ADM_F_N, "n", in->n);
    PUT1(CUVS_ADM_F_F, "f", in->f);
    PUT1(CUVS_ADM_F_Q, "q", in->q);
    PUT1(CUVS_ADM_F_P, "p", in->p);
    PUT2(CUVS_ADM_F_H, "h", in->h_mib, in->h_cnt);
    PUT2(CUVS_ADM_F_E, "e", in->e_mib, in->e_cnt);
    PUT2(CUVS_ADM_F_K, "k", in->k_mib, in->k_cnt);
    PUT1(CUVS_ADM_F_L, "l", in->l);
    PUT1(CUVS_ADM_F_Y, "y", in->y);
    PUT1(CUVS_ADM_F_U, "u", in->u);
    PUT1(CUVS_ADM_F_G, "g", in->g);
    PUT1(CUVS_ADM_F_S, "s", in->s);
    PUT1(CUVS_ADM_F_R, "r", in->r);
#undef PUT1
#undef PUT2
    for (uint32_t c = 0; ok == 0 && c < in->n_cand; c++)
    {
        const CuvsAdmissionCandidate *t = &in->cand[c];
        int32_t idle = t->idle_s > (int32_t) CUVS_ADMISSION_SCALAR_MAX
            ? (int32_t) CUVS_ADMISSION_SCALAR_MAX : t->idle_s;
        ok = cuvs_admission_put(buf, cap, &pos, " t=%u:%u:%u:%d", t->db_oid,
                                t->index_oid, cuvs_admission_sat(t->mib), idle);
    }
    if (ok == 0 && (pm & CUVS_ADM_F_W))
        ok = cuvs_admission_put(buf, cap, &pos, " w=%d", in->w);
    if (ok == 0 && (pm & CUVS_ADM_F_I))
        ok = cuvs_admission_put(buf, cap, &pos, " i=%u",
                                in->i > CUVS_ADMISSION_SHARD_MAX ? CUVS_ADMISSION_SHARD_MAX : in->i);
    if (ok == 0 && (pm & CUVS_ADM_F_D))
        ok = cuvs_admission_put(buf, cap, &pos, " d=%u", cuvs_admission_sat(in->d));
    if (ok == 0 && (pm & CUVS_ADM_F_O))
        ok = cuvs_admission_put(buf, cap, &pos, " o=%u", cuvs_admission_sat(in->o));
    if (ok != 0)
    {
        buf[0] = '\0';
        return -1;
    }
    return (int) pos;
}

/* Parse decimal digits in [p, end) as an unsigned value <= max. */
static int
cuvs_admission_uint(const char *p, const char *end, uint64_t max, uint64_t *out)
{
    uint64_t v = 0;

    if (p >= end)
        return -1;
    for (; p < end; p++)
    {
        if (*p < '0' || *p > '9')
            return -1;
        v = v * 10u + (uint64_t) (*p - '0');
        if (v > max)
            return -1;
    }
    *out = v;
    return 0;
}

static int
cuvs_admission_int(const char *p, const char *end, int64_t min, uint64_t max,
                   int64_t *out)
{
    uint64_t v;

    if (p < end && *p == '-')
    {
        if (cuvs_admission_uint(p + 1, end, (uint64_t) (-min), &v) != 0)
            return -1;
        *out = -(int64_t) v;
        return 0;
    }
    if (cuvs_admission_uint(p, end, max, &v) != 0)
        return -1;
    *out = (int64_t) v;
    return 0;
}

/* "a/b" or "a:b:c:d" style: split [p, end) at sep into exactly n parts. */
static int
cuvs_admission_split(const char *p, const char *end, char sep, int n,
                     const char **starts, const char **ends)
{
    int k = 0;

    starts[0] = p;
    for (; p < end; p++)
        if (*p == sep)
        {
            if (k + 1 >= n)
                return -1;
            ends[k++] = p;
            starts[k] = p + 1;
        }
    ends[k] = end;
    return k + 1 == n ? 0 : -1;
}

int
cuvs_admission_decode(const char *buf, size_t len, CuvsAdmissionFields *out)
{
    const char *nul, *p, *tok_end;
    size_t      lim;
    int         reason = -1;

    if (out == NULL)
        return -1;
    memset(out, 0, sizeof(*out));
    out->reason = CUVS_ADMISSION_NONE;
    if (buf == NULL)
        return -1;
    lim = len < CUVS_ADMISSION_ERR_OUT_BYTES ? len : CUVS_ADMISSION_ERR_OUT_BYTES;
    nul = memchr(buf, '\0', lim);
    if (nul == NULL)
        return -1;

    tok_end = memchr(buf, ' ', (size_t) (nul - buf));
    if (tok_end == NULL)
        tok_end = nul;
    for (int r = 0; r < CUVS_ADMISSION_N_REASONS; r++)
        if ((size_t) (tok_end - buf) == strlen(cuvs_admission_reason_names[r]) &&
            memcmp(buf, cuvs_admission_reason_names[r], (size_t) (tok_end - buf)) == 0)
            reason = r;
    if (reason < 0)
        goto bad;
    out->reason = (CuvsAdmissionReason) reason;

    for (p = tok_end; p < nul; p = tok_end)
    {
        const char *key, *val, *s[4], *e[4];
        uint64_t    a, b;
        int64_t     si;
        uint32_t    bit = 0;

        if (*p != ' ' || p + 1 >= nul)
            goto bad;
        key = p + 1;
        tok_end = memchr(key, ' ', (size_t) (nul - key));
        if (tok_end == NULL)
            tok_end = nul;
        if (tok_end - key < 3 || key[1] != '=')
            goto bad;
        val = key + 2;
        switch (key[0])
        {
            case 'n': bit = CUVS_ADM_F_N; break;
            case 'f': bit = CUVS_ADM_F_F; break;
            case 'q': bit = CUVS_ADM_F_Q; break;
            case 'p': bit = CUVS_ADM_F_P; break;
            case 'h': bit = CUVS_ADM_F_H; break;
            case 'e': bit = CUVS_ADM_F_E; break;
            case 'k': bit = CUVS_ADM_F_K; break;
            case 'l': bit = CUVS_ADM_F_L; break;
            case 'y': bit = CUVS_ADM_F_Y; break;
            case 'u': bit = CUVS_ADM_F_U; break;
            case 'g': bit = CUVS_ADM_F_G; break;
            case 's': bit = CUVS_ADM_F_S; break;
            case 'r': bit = CUVS_ADM_F_R; break;
            case 'w': bit = CUVS_ADM_F_W; break;
            case 'i': bit = CUVS_ADM_F_I; break;
            case 'd': bit = CUVS_ADM_F_D; break;
            case 'o': bit = CUVS_ADM_F_O; break;
            case 't': bit = 0; break;
            default: goto bad;
        }
        if (bit != 0 && (out->present & bit))
            goto bad;
        out->present |= bit;
        switch (key[0])
        {
            case 'h': case 'e': case 'k':
            {
                uint32_t *pair = key[0] == 'h' ? &out->h_mib
                               : key[0] == 'e' ? &out->e_mib : &out->k_mib;
                if (cuvs_admission_split(val, tok_end, '/', 2, s, e) != 0 ||
                    cuvs_admission_uint(s[0], e[0], CUVS_ADMISSION_SCALAR_MAX, &a) != 0 ||
                    cuvs_admission_uint(s[1], e[1], CUVS_ADMISSION_SCALAR_MAX, &b) != 0)
                    goto bad;
                pair[0] = (uint32_t) a;
                pair[1] = (uint32_t) b;
                break;
            }
            case 't':
            {
                CuvsAdmissionCandidate *t;
                uint64_t oid_db, oid_ix;
                if (out->n_cand >= CUVS_ADMISSION_MAX_CANDIDATES ||
                    cuvs_admission_split(val, tok_end, ':', 4, s, e) != 0 ||
                    cuvs_admission_uint(s[0], e[0], UINT32_MAX, &oid_db) != 0 ||
                    cuvs_admission_uint(s[1], e[1], UINT32_MAX, &oid_ix) != 0 ||
                    cuvs_admission_uint(s[2], e[2], CUVS_ADMISSION_SCALAR_MAX, &a) != 0 ||
                    cuvs_admission_int(s[3], e[3], CUVS_ADMISSION_IDLE_NEVER,
                                       CUVS_ADMISSION_SCALAR_MAX, &si) != 0)
                    goto bad;
                t = &out->cand[out->n_cand++];
                t->db_oid = (uint32_t) oid_db;
                t->index_oid = (uint32_t) oid_ix;
                t->mib = (uint32_t) a;
                t->idle_s = (int32_t) si;
                break;
            }
            case 'w':
                if (cuvs_admission_int(val, tok_end, CUVS_ADMISSION_WAIT_UNPIN, 0, &si) != 0)
                    goto bad;
                out->w = (int32_t) si;
                break;
            case 'r':
                if (cuvs_admission_uint(val, tok_end, 1, &a) != 0)
                    goto bad;
                out->r = (uint32_t) a;
                break;
            case 'i':
                if (cuvs_admission_uint(val, tok_end, CUVS_ADMISSION_SHARD_MAX, &a) != 0)
                    goto bad;
                out->i = (uint32_t) a;
                break;
            default:
            {
                uint32_t *slot = key[0] == 'n' ? &out->n : key[0] == 'f' ? &out->f
                               : key[0] == 'q' ? &out->q : key[0] == 'p' ? &out->p
                               : key[0] == 'l' ? &out->l : key[0] == 'y' ? &out->y
                               : key[0] == 'u' ? &out->u : key[0] == 'g' ? &out->g
                               : key[0] == 'd' ? &out->d : key[0] == 'o' ? &out->o : &out->s;
                if (cuvs_admission_uint(val, tok_end, CUVS_ADMISSION_SCALAR_MAX, &a) != 0)
                    goto bad;
                *slot = (uint32_t) a;
                break;
            }
        }
    }
    return 0;

bad:
    memset(out, 0, sizeof(*out));
    out->reason = CUVS_ADMISSION_NONE;
    return -1;
}

/* ----------------------------------------------------------------
 * User-visible rejection text (cuvs_util.h, v6 r18 C5).
 * ---------------------------------------------------------------- */
typedef struct CuvsStrBuf { char *p; size_t cap, len; } CuvsStrBuf;

static void cuvs_sb_add(CuvsStrBuf *b, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void
cuvs_sb_add(CuvsStrBuf *b, const char *fmt, ...)
{
    va_list ap;
    int     w;

    if (b->cap == 0 || b->len + 1 >= b->cap)
        return;
    va_start(ap, fmt);
    w = vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (w < 0)
        return;
    b->len += (size_t) w;
    if (b->len >= b->cap)
        b->len = b->cap - 1;           /* truncated, still NUL-terminated */
}

/* "{v}" with the saturation marker. */
static void
cuvs_sb_mib(CuvsStrBuf *b, uint32_t v)
{
    if (v >= CUVS_ADMISSION_SCALAR_MAX)
        cuvs_sb_add(b, "%u+", CUVS_ADMISSION_SCALAR_MAX);
    else
        cuvs_sb_add(b, "%u", v);
}

/* Append s as the body of a SQL string literal (single quotes doubled). */
static void
cuvs_sb_literal(CuvsStrBuf *b, const char *s)
{
    for (; *s; s++)
        cuvs_sb_add(b, *s == '\'' ? "''" : "%c", *s);
}

static void
cuvs_admission_cand_name(const CuvsAdmissionCatalog *cat,
                         const CuvsAdmissionCandidate *t, char *buf, size_t cap,
                         int *resolved)
{
    *resolved = 0;
    if (t->db_oid != cat->my_db_oid)
    {
        snprintf(buf, cap, "(db %u) oid %u", t->db_oid, t->index_oid);
        return;
    }
    if (cat->index_name != NULL && cat->index_name(cat->ctx, t->index_oid, buf, cap) == 0)
    {
        *resolved = 1;
        return;
    }
    snprintf(buf, cap, "oid %u", t->index_oid);
}

/* "need ... (pinned P in M)" core of the candidate-bearing DETAIL. */
static void
cuvs_admission_core(CuvsStrBuf *b, const CuvsAdmissionFields *f)
{
    cuvs_sb_add(b, "need "); cuvs_sb_mib(b, f->n);
    cuvs_sb_add(b, " MiB, free "); cuvs_sb_mib(b, f->f);
    cuvs_sb_add(b, " MiB");
    /* Absent keys are not a measured zero: omit their clause. */
    if (f->present & CUVS_ADM_F_H)
    {
        cuvs_sb_add(b, ", resident "); cuvs_sb_mib(b, f->h_mib);
        cuvs_sb_add(b, " MiB in "); cuvs_sb_mib(b, f->h_cnt);
        cuvs_sb_add(b, " indexes");
    }
    if (f->present & CUVS_ADM_F_K)
    {
        cuvs_sb_add(b, " (pinned "); cuvs_sb_mib(b, f->k_mib);
        cuvs_sb_add(b, " MiB in "); cuvs_sb_mib(b, f->k_cnt);
        cuvs_sb_add(b, ")");
    }
}

static void
cuvs_admission_cands(CuvsStrBuf *b, const CuvsAdmissionFields *f,
                     const CuvsAdmissionCatalog *cat)
{
    cuvs_sb_add(b, ". Idle candidates: ");
    if (f->n_cand == 0)
    {
        cuvs_sb_add(b, "none (every other resident index is pinned or in use)");
        return;
    }
    for (uint32_t c = 0; c < f->n_cand; c++)
    {
        char name[256];
        int  resolved;

        cuvs_admission_cand_name(cat, &f->cand[c], name, sizeof(name), &resolved);
        cuvs_sb_add(b, "%s%s ", c ? "; " : "", name);
        cuvs_sb_mib(b, f->cand[c].mib);
        if (f->cand[c].idle_s == CUVS_ADMISSION_IDLE_NEVER)
            cuvs_sb_add(b, " MiB idle never");
        else
            cuvs_sb_add(b, " MiB idle %d min", f->cand[c].idle_s / 60);
    }
}

#define CUVS_ADM_UNLOAD_NOTES \
    " (the unloaded index reloads on its next query)" \
    " (prefer an index whose pg_cuvs_index_status().reclaim_exempt is none;" \
    " unloading an index that has delta or tombstone sidecar files and" \
    " pg_cuvs_gpu_search_stats().extend_count > 0 switches its GPU path to" \
    " CPU replan until REINDEX)"
#define CUVS_ADM_SHARD_HINT \
    " Or make room for one shard, or raise cuvs.shard_count to make the shards smaller."
/* A sharded index is placed again on every load, over the daemon's allowed GPUs. */
#define CUVS_ADM_SHARD_LOAD_HINT \
    " The shards of a sharded index are placed on the GPUs in the daemon's --gpu-devices when it is " \
    "loaded: start the daemon with more GPUs, or REINDEX with a larger cuvs.shard_count to make each " \
    "shard smaller."
#define CUVS_ADM_UNPIN_CLAUSE \
    " (if the index itself is pinned, release it first with pg_cuvs_unpin(index))"

/* HINT 2 kinds (1)/(2) or the zero-candidate variants (2b). */
static void
cuvs_admission_unload_hint(CuvsStrBuf *b, const CuvsAdmissionFields *f,
                           const CuvsAdmissionCatalog *cat, int load,
                           int *recommends_unload)
{
    const char *retry = load ? "then retry the query." : "then retry CREATE INDEX.";

    *recommends_unload = 0;
    if (f->n_cand == 0)
    {
        if (f->k_cnt > 0)
        {
            cuvs_sb_add(b, "Pinned indexes hold ");
            cuvs_sb_mib(b, f->k_mib);
            cuvs_sb_add(b, " MiB; release one with pg_cuvs_unpin(index) (owner or "
                           "superuser), or retry after current queries finish");
        }
        else
            cuvs_sb_add(b, "All resident indexes are in use; retry after current "
                           "queries finish");
        return;
    }
    *recommends_unload = 1;
    for (uint32_t c = 0; c < f->n_cand; c++)
    {
        const CuvsAdmissionCandidate *t = &f->cand[c];
        char name[256];
        int  resolved;

        if (cat->can_unload == NULL || !cat->can_unload(cat->ctx, t->db_oid, t->index_oid))
            continue;
        cuvs_admission_cand_name(cat, t, name, sizeof(name), &resolved);
        if (resolved)
        {
            cuvs_sb_add(b, "SELECT pg_cuvs_unload('");
            cuvs_sb_literal(b, name);
            cuvs_sb_add(b, "'); %s", retry);
        }
        else if (t->db_oid != cat->my_db_oid && cat->superuser)
            cuvs_sb_add(b, "SELECT pg_cuvs_unload(%u, %u); %s",
                        t->db_oid, t->index_oid, retry);
        else
            continue;                  /* unresolvable here: try the next one */
        cuvs_sb_add(b, CUVS_ADM_UNLOAD_NOTES);
        return;
    }
    cuvs_sb_add(b, "Ask a superuser to unload an idle index (see pg_cuvs_index_status())."
                   CUVS_ADM_UNLOAD_NOTES);
}

static int
cuvs_admission_reason_fits(CuvsAdmissionReason r, CuvsAdmissionObject obj)
{
    if (r == CUVS_ADMISSION_PHYS)
        return obj != CUVS_ADMISSION_OBJ_LOAD;
    switch (obj)
    {
        case CUVS_ADMISSION_OBJ_CAGRA:
            return r >= CUVS_ADMISSION_AR0 && r <= CUVS_ADMISSION_ATT;
        case CUVS_ADMISSION_OBJ_IVFPQ:
        case CUVS_ADMISSION_OBJ_LOAD:
            return r >= CUVS_ADMISSION_AR0 && r <= CUVS_ADMISSION_AR5;
        case CUVS_ADMISSION_OBJ_SHARD:
            /* C5 lists AR0 and AR3..AR5; AR1/AR2 still arise when another
             * build holds a reservation, and get the same text. */
            return r >= CUVS_ADMISSION_AR0 && r <= CUVS_ADMISSION_AR5;
    }
    return 0;
}

const char *
cuvs_admission_format(const CuvsAdmissionFields *f, CuvsAdmissionObject obj,
                      const char *load_index_name, const CuvsAdmissionCatalog *cat,
                      char *msg, size_t msg_cap, char *detail, size_t detail_cap,
                      char *hint, size_t hint_cap)
{
    CuvsStrBuf  m = {msg, msg_cap, 0}, d = {detail, detail_cap, 0}, h = {hint, hint_cap, 0};
    const char *what, *state;
    int         load = obj == CUVS_ADMISSION_OBJ_LOAD;
    int         unload = 0;

    if (msg_cap) msg[0] = '\0';
    if (detail_cap) detail[0] = '\0';
    if (hint_cap) hint[0] = '\0';
    if (f == NULL || cat == NULL || f->n_cand > CUVS_ADMISSION_MAX_CANDIDATES ||
        !cuvs_admission_reason_fits(f->reason, obj) ||
        (state = cuvs_admission_sqlstate(f->reason)) == NULL)
        return NULL;

    what = obj == CUVS_ADMISSION_OBJ_IVFPQ ? "this IVF-PQ build"
         : obj == CUVS_ADMISSION_OBJ_SHARD ? "this shard of the CAGRA build"
         : "this CAGRA build";

    /* errmsg */
    if (load && (f->present & CUVS_ADM_F_I))
        cuvs_sb_add(&m, "pg_cuvs: GPU memory is unavailable to load shard %u of index \"%s\"",
                    f->i, load_index_name ? load_index_name : "?");
    else if (load)
        cuvs_sb_add(&m, "pg_cuvs: GPU memory is unavailable to load index \"%s\"",
                    load_index_name ? load_index_name : "?");
    else switch (f->reason)
    {
        case CUVS_ADMISSION_PHYS:
            cuvs_sb_add(&m, "pg_cuvs: GPU physical memory is temporarily exhausted; "
                            "build or compaction deferred before cuVS");
            break;
        case CUVS_ADMISSION_AR0:
            cuvs_sb_add(&m, "pg_cuvs: GPU memory is insufficient for %s (needs more than "
                            "the configured limit); CREATE INDEX aborted",
                        obj == CUVS_ADMISSION_OBJ_SHARD ? "this CAGRA build" : what);
            break;
        case CUVS_ADMISSION_AR1:
        case CUVS_ADMISSION_AR2:
            cuvs_sb_add(&m, "pg_cuvs: GPU memory is insufficient while another CREATE "
                            "INDEX holds GPU memory; CREATE INDEX aborted");
            break;
        case CUVS_ADMISSION_AR3:
        case CUVS_ADMISSION_AR4:
            cuvs_sb_add(&m, "pg_cuvs: GPU memory is insufficient for %s; CREATE INDEX "
                            "aborted", what);
            break;
        case CUVS_ADMISSION_AR5:
            cuvs_sb_add(&m, "pg_cuvs: %s would require evicting resident indexes, which "
                            "the build eviction scope does not allow; CREATE INDEX aborted",
                        what);
            break;
        case CUVS_ADMISSION_AR6:
            cuvs_sb_add(&m, "pg_cuvs: large_workspace would not fit in GPU memory and "
                            "managed overcommit is disabled; CREATE INDEX aborted");
            break;
        case CUVS_ADMISSION_AR7:
            cuvs_sb_add(&m, "pg_cuvs: large_workspace would spill beyond the host memory "
                            "guard; CREATE INDEX aborted");
            break;
        case CUVS_ADMISSION_AR8:
            cuvs_sb_add(&m, "pg_cuvs: this CAGRA build does not fit the GPU memory pool "
                            "with headroom; CREATE INDEX aborted");
            break;
        case CUVS_ADMISSION_OOM:
            cuvs_sb_add(&m, "pg_cuvs: GPU memory exhausted during CAGRA build; CREATE "
                            "INDEX aborted. No resident index was evicted");
            break;
        case CUVS_ADMISSION_ATT:
            cuvs_sb_add(&m, "pg_cuvs: could not attach the dataset to the CAGRA index in "
                            "GPU memory; CREATE INDEX aborted. No resident index was "
                            "evicted");
            break;
        default:
            return NULL;
    }

    /* DETAIL */
    if (obj == CUVS_ADMISSION_OBJ_SHARD && (f->present & CUVS_ADM_F_I))
        cuvs_sb_add(&d, "shard %u: ", f->i);
    switch (f->reason)
    {
        case CUVS_ADMISSION_PHYS:
            cuvs_sb_add(&d, "physical free "); cuvs_sb_mib(&d, f->u);
            cuvs_sb_add(&d, " MiB; minimum backing headroom "); cuvs_sb_mib(&d, f->n);
            cuvs_sb_add(&d, " MiB (idle pool bytes do not back HMM page faults)");
            break;
        case CUVS_ADMISSION_AR0:
            cuvs_sb_add(&d, "needs "); cuvs_sb_mib(&d, f->n);
            cuvs_sb_add(&d, load ? " MiB; the limit for one index is "
                                 : " MiB; the limit for one build is ");
            cuvs_sb_mib(&d, f->q);
            cuvs_sb_add(&d, " MiB (pool quota, or the logical VRAM budget when the pool "
                            "is disabled)");
            break;
        case CUVS_ADMISSION_AR1:
        case CUVS_ADMISSION_AR2:
            cuvs_sb_add(&d, "needs "); cuvs_sb_mib(&d, f->n);
            cuvs_sb_add(&d, " MiB; "); cuvs_sb_mib(&d, f->f);
            cuvs_sb_add(&d, " MiB free (quota "); cuvs_sb_mib(&d, f->q);
            cuvs_sb_add(&d, " MiB); other CREATE INDEX builds hold "); cuvs_sb_mib(&d, f->p);
            cuvs_sb_add(&d, " MiB");
            break;
        case CUVS_ADMISSION_AR3:
        case CUVS_ADMISSION_AR4:
            cuvs_admission_core(&d, f);
            cuvs_sb_add(&d, "; "); cuvs_sb_mib(&d, f->e_mib);
            cuvs_sb_add(&d, " MiB in "); cuvs_sb_mib(&d, f->e_cnt);
            cuvs_sb_add(&d, load ? " indexes would be evictable even with protection time "
                                   "ignored (soft eviction), which is not enough"
                                 : " indexes would be evictable under scope lru");
            cuvs_admission_cands(&d, f, cat);
            break;
        case CUVS_ADMISSION_AR5:
            cuvs_admission_core(&d, f);
            if (load)
            {
                cuvs_sb_add(&d, "; nothing was evicted because evicting every unpinned "
                                "idle index would still not make room; ");
                cuvs_sb_mib(&d, f->e_mib);
                cuvs_sb_add(&d, " MiB in "); cuvs_sb_mib(&d, f->e_cnt);
                cuvs_sb_add(&d, " indexes are pinned or in use and would make room once "
                                "released");
                if (f->present & CUVS_ADM_F_W)
                    cuvs_sb_add(&d, f->w == CUVS_ADMISSION_WAIT_UNPIN
                                ? " (a pinned index is released only by pg_cuvs_unpin)"
                                : " (running searches release them when they finish)");
            }
            else
            {
                cuvs_sb_add(&d, "; nothing was evicted because the build eviction scope "
                                "does not allow it; ");
                cuvs_sb_mib(&d, f->e_mib);
                cuvs_sb_add(&d, " MiB in "); cuvs_sb_mib(&d, f->e_cnt);
                cuvs_sb_add(&d, " indexes would be evictable under scope lru");
                if ((f->present & CUVS_ADM_F_S) && f->s > 0)
                {
                    cuvs_sb_add(&d, "; this index is already resident with ");
                    cuvs_sb_mib(&d, f->s);
                    cuvs_sb_add(&d, " MiB");
                }
            }
            cuvs_admission_cands(&d, f, cat);
            break;
        case CUVS_ADMISSION_AR6:
        case CUVS_ADMISSION_AR7:
            cuvs_sb_add(&d, "large_workspace estimate "); cuvs_sb_mib(&d, f->l);
            cuvs_sb_add(&d, " MiB plus "); cuvs_sb_mib(&d, f->y);
            if (f->reason == CUVS_ADMISSION_AR6)
            {
                cuvs_sb_add(&d, " MiB held by other managed builds exceeds physical free "
                                "memory "); cuvs_sb_mib(&d, f->u);
                cuvs_sb_add(&d, " MiB; the pool part of the build needs "); cuvs_sb_mib(&d, f->n);
                cuvs_sb_add(&d, " MiB");
            }
            else
            {
                cuvs_sb_add(&d, " MiB held by other managed builds would spill beyond the "
                                "host memory guard "); cuvs_sb_mib(&d, f->g);
                cuvs_sb_add(&d, " MiB");
            }
            break;
        case CUVS_ADMISSION_AR8:
            cuvs_sb_add(&d, "need "); cuvs_sb_mib(&d, f->n);
            cuvs_sb_add(&d, " MiB + headroom "); cuvs_sb_mib(&d, f->d);
            cuvs_sb_add(&d, " MiB > pool quota "); cuvs_sb_mib(&d, f->q);
            cuvs_sb_add(&d, " MiB (pending "); cuvs_sb_mib(&d, f->p);
            cuvs_sb_add(&d, " MiB, pool used "); cuvs_sb_mib(&d, f->o);
            cuvs_sb_add(&d, " MiB)");
            break;
        case CUVS_ADMISSION_OOM:
            cuvs_sb_add(&d, "needs "); cuvs_sb_mib(&d, f->n);
            cuvs_sb_add(&d, " MiB; "); cuvs_sb_mib(&d, f->f);
            cuvs_sb_add(&d, " MiB was free at admission; "); cuvs_sb_mib(&d, f->h_mib);
            cuvs_sb_add(&d, " MiB held by "); cuvs_sb_mib(&d, f->h_cnt);
            cuvs_sb_add(&d, " resident indexes; no resident index was evicted");
            break;
        case CUVS_ADMISSION_ATT:
            cuvs_sb_add(&d, "needs "); cuvs_sb_mib(&d, f->n);
            cuvs_sb_add(&d, " MiB");
            break;
        default:
            return NULL;
    }

    /* HINT */
    switch (f->reason)
    {
        case CUVS_ADMISSION_PHYS:
            cuvs_sb_add(&h, "Retry after other GPU users release physical memory. "
                            "Changing the managed overflow policy is not required.");
            break;
        case CUVS_ADMISSION_AR0:
            if (load)
            {
                cuvs_sb_add(&h, "The %s is larger than the GPU memory limit of every "
                                "GPU, so it cannot be loaded. An operator can raise "
                                "--max-vram-mb or --rmm-pool-max-percent.",
                            (f->present & CUVS_ADM_F_I) ? "shard" : "index");
                if (f->present & CUVS_ADM_F_I)
                    cuvs_sb_add(&h, CUVS_ADM_SHARD_LOAD_HINT);
                break;
            }
            cuvs_sb_add(&h, "For a large table use pg_cuvs_hnsw with build_algo='auto' "
                            "(it spills to ACE on disk when over budget) or "
                            "build_algo='ace'.");
            if (obj != CUVS_ADMISSION_OBJ_IVFPQ)
                cuvs_sb_add(&h, " A lower graph_degree slightly lowers the admission "
                                "estimate.");
            cuvs_sb_add(&h, " Operators can review --rmm-pool-max-percent, --max-vram-mb "
                            "and --rmm-scratch-permille.");
            if (obj == CUVS_ADMISSION_OBJ_SHARD)
                cuvs_sb_add(&h, CUVS_ADM_SHARD_HINT);
            break;
        case CUVS_ADMISSION_AR1:
        case CUVS_ADMISSION_AR2:
            if (load)
            {
                cuvs_sb_add(&h, "A CREATE INDEX holds GPU memory (a CREATE INDEX may be "
                                "running); retry after it finishes. If the circuit breaker "
                                "opened, run SELECT pg_cuvs_reset_circuit('");
                cuvs_sb_literal(&h, load_index_name ? load_index_name : "");
                cuvs_sb_add(&h, "');");
            }
            else
                cuvs_sb_add(&h, "Retry after the other CREATE INDEX finishes.");
            break;
        case CUVS_ADMISSION_AR3:
        case CUVS_ADMISSION_AR4:
        case CUVS_ADMISSION_AR5:
        {
            int unpin = 0;
            if (load && f->reason == CUVS_ADMISSION_AR5 && (f->present & CUVS_ADM_F_W))
            {
                if (f->w == CUVS_ADMISSION_WAIT_QUERIES)
                    cuvs_sb_add(&h, "Retry once running searches finish, or free space: ");
                else
                    unpin = 1;
            }
            if (!load && f->reason == CUVS_ADMISSION_AR5 && (f->present & CUVS_ADM_F_S) &&
                f->s > 0 && f->k_cnt > 0)
                unpin = 1;
            cuvs_admission_unload_hint(&h, f, cat, load, &unload);
            if (unpin)
                cuvs_sb_add(&h, CUVS_ADM_UNPIN_CLAUSE);
            if (!load && f->reason == CUVS_ADMISSION_AR5)
                cuvs_sb_add(&h, " Operators can allow build eviction with "
                                "--build-evict-scope idle:<minutes> or lru.");
            if (obj == CUVS_ADMISSION_OBJ_SHARD)
                cuvs_sb_add(&h, CUVS_ADM_SHARD_HINT);
            else if (load && (f->present & CUVS_ADM_F_I))
                cuvs_sb_add(&h, CUVS_ADM_SHARD_LOAD_HINT);
            /* (3): only on the daemon's r=1 and never with zero candidates. */
            if (!load && unload && (f->present & CUVS_ADM_F_R) && f->r == 1)
                cuvs_sb_add(&h, "\nOr wait: background reclaim will free space for a build "
                                "of this size within the next reclaim tick.");
            break;
        }
        case CUVS_ADMISSION_AR6:
            if (f->y > 0)
                cuvs_sb_add(&h, "Retry after the other managed builds finish. ");
            cuvs_sb_add(&h, "If slower builds are acceptable, an operator can enable "
                            "--managed-overcommit on; or build smaller tables. "
                            "(--cagra-build-overflow error keeps large_workspace in the pool "
                            "and does not fix a physical memory shortage.)");
            break;
        case CUVS_ADMISSION_AR7:
            cuvs_sb_add(&h, "Free host memory, retry after the other managed builds finish, "
                            "or review --managed-lw-margin-permille.");
            break;
        case CUVS_ADMISSION_AR8:
            cuvs_sb_add(&h, "Lower the index size or graph_degree (for example ALTER INDEX "
                            "... SET (graph_degree = 32) and REINDEX), or an operator can "
                            "raise --rmm-pool-max-percent. Pool used includes resident "
                            "indexes (for REINDEX, the index's own current copy); unloading "
                            "other indexes frees it; an operator can also lower "
                            "--rmm-build-headroom-permille.");
            break;
        case CUVS_ADMISSION_OOM:
            cuvs_sb_add(&h, "Raising --rmm-scratch-permille reserves more at admission and "
                            "avoids this (lowering it admits more builds that may run out of "
                            "memory). The pool part ran short; managed overflow covers only "
                            "large_workspace.");
            break;
        case CUVS_ADMISSION_ATT:
            cuvs_sb_add(&h, "Check the pool free memory and retry after other builds "
                            "finish. cuVS reports a failed dataset attach only as a "
                            "warning, so this build raised it as an error.");
            break;
        default:
            return NULL;
    }
    /* CK-8: a search-path reload rejection keeps SQLSTATE 53200 (C5 reload
     * row), AR0 included. */
    return load ? CUVS_ADMISSION_SQLSTATE_MEMORY : state;
}

/* ----------------------------------------------------------------
 * I4 admission hook (cuvs_admission_contract.h): AR6/AR7 for the managed
 * large_workspace (ADR-088). The rule itself is cuvs_lw_admit() in
 * cuvs_lw_policy.h; policy error (managed = 0) and NULL never refuse.
 * ---------------------------------------------------------------- */
CuvsAdmissionReason
cuvs_admission_workspace_check(const CuvsAdmissionWorkspaceInput *in)
{
    CuvsLwAdmitInput lw;
    if (!in)
        return CUVS_ADMISSION_NONE;
    memset(&lw, 0, sizeof(lw));
    lw.policy = in->managed ? CUVS_LW_OVERFLOW_MANAGED : CUVS_LW_OVERFLOW_ERROR;
    lw.overcommit = in->overcommit != 0;
    lw.n_m = in->needed;
    lw.reserved = in->reserved;
    lw.pool_used = in->pool_used;
    lw.phys_free = in->phys_free;
    lw.lw_ub = in->lw_ub;
    lw.lw_pending = in->lw_pending;
    lw.host_guard = in->host_guard;
    return cuvs_lw_admit(&lw).reason;
}

/* Host memory a process may still use: MemAvailable, bounded by every cgroup v2 ancestor's memory.max minus
 * memory.current (moved here from the daemon so the backend's build cap reads the same). */
/* What the kernel can reclaim from cgroup `group` before it enforces memory.max (see cuvs_host_memory_remaining_at). */
uint64_t
cuvs_cgroup_reclaimable_at(const char *cgroup_root, const char *group)
{
    char path[8192 + 512], sl[256];
    unsigned long long active = 0, inactive = 0, slab = 0, dirty = 0, writeback = 0, v;
    FILE *m;

    snprintf(path, sizeof(path), "%s%s/memory.stat", cgroup_root, group);
    m = fopen(path, "r");
    if (m == NULL)
        return 0;
    while (fgets(sl, sizeof(sl), m))
    {
        if (sscanf(sl, "active_file %llu", &v) == 1) active = v;
        else if (sscanf(sl, "inactive_file %llu", &v) == 1) inactive = v;
        else if (sscanf(sl, "slab_reclaimable %llu", &v) == 1) slab = v;
        else if (sscanf(sl, "file_dirty %llu", &v) == 1) dirty = v;
        else if (sscanf(sl, "file_writeback %llu", &v) == 1) writeback = v;
    }
    fclose(m);
    if (active > UINT64_MAX / 4 || inactive > UINT64_MAX / 4 || slab > UINT64_MAX / 4)
        return 0;
    v = active + inactive + slab;
    return (dirty + writeback < v) ? v - dirty - writeback : 0;
}

int
cuvs_host_memory_remaining_at(const CuvsHostMemPaths *paths, uint64_t *out, char *error, size_t error_len)
{
    FILE *f = fopen(paths->meminfo, "r");
    char line[4096];
    unsigned long long available = 0;
    *out = 0;
    if (!f) return -1;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "MemAvailable: %llu kB", &available) == 1) break;
    fclose(f);
    if (!available || available > UINT64_MAX / 1024) return -1;
    uint64_t budget = available * 1024;
    /* Unified cgroup: include every ancestor, since a parent's remaining
     * memory limit constrains us even when the leaf says max. */
    f = fopen(paths->self_cgroup, "r");
    if (!f) return -1; // an unreadable cgroup limit is not unlimited
    if (f)
    {
        while (fgets(line, sizeof(line), f))
        {
            if (strncmp(line, "0::", 3))
            {
                // Do not silently ignore a legacy memory-controller limit.
                // The bounded path currently resolves unified cgroup v2 only.
                char *first = strchr(line, ':'), *last;
                if (first && (last = strchr(first + 1, ':')) != NULL)
                {
                    *last = '\0';
                    char *save = NULL;
                    char *controller = strtok_r(first + 1, ",", &save);
                    while (controller)
                    {
                        if (strcmp(controller, "memory") == 0)
                        {
                            snprintf(error, error_len, "HNSW capacity: cgroup v1 memory controller is unsupported; use verified cgroup v2");
                            fclose(f); return -1;
                        }
                        controller = strtok_r(NULL, ",", &save);
                    }
                }
                continue;
            }
            char group[4096], path[8192 + 512];
            snprintf(group, sizeof(group), "%s", line + 3);
            group[strcspn(group, "\n")] = '\0';
            if (strstr(group, "..")) { fclose(f); return -1; }
            for (;;)
            {
                unsigned long long limit, current;
                FILE *m;
                snprintf(path, sizeof(path), "%s%s/memory.max", paths->cgroup_root, group);
                m = fopen(path, "r");
                if (m)
                {
                    int numeric = fscanf(m, "%llu", &limit) == 1;
                    fclose(m);
                    if (numeric)
                    {
                        snprintf(path, sizeof(path), "%s%s/memory.current", paths->cgroup_root, group);
                        m = fopen(path, "r");
                        if (!m) { fclose(f); return -1; }
                        int ok = fscanf(m, "%llu", &current) == 1;
                        fclose(m);
                        if (!ok) { fclose(f); return -1; }
                        /* memory.current counts the page cache and the reclaimable slab, which the kernel
                         * reclaims before it enforces the limit, so they are room: the file LRU (active_file +
                         * inactive_file; shmem and tmpfs sit on the anon LRU and are not in it) and
                         * slab_reclaimable, less the dirty and writeback pages, which must be written first
                         * (memory.stat; an absent file or key counts as none). */
                        unsigned long long reclaimable = cuvs_cgroup_reclaimable_at(paths->cgroup_root, group);
                        if (reclaimable > current) reclaimable = current;
                        current -= reclaimable;
                        uint64_t remaining = current < limit ? limit - current : 0;
                        if (remaining < budget) budget = remaining;
                    }
                }
                char *slash = strrchr(group, '/');
                if (!slash) break;
                *slash = '\0';
            }
        }
        fclose(f);
    }
    *out = budget;
    return 0;
}

size_t
cuvs_build_cap_auto_at(const CuvsHostMemPaths *paths, double ratio, int bound_by_cgroup,
                       char *basis, size_t basis_len, int *fell_back)
{
    uint64_t remaining = 0;
    char     error[160] = "";
    FILE    *f;
    char     line[256];
    unsigned long long kb = 0;

    if (fell_back) *fell_back = 0;
    if (bound_by_cgroup && cuvs_host_memory_remaining_at(paths, &remaining, error, sizeof(error)) == 0)
    {
        double cap = (double) remaining * ratio;
        if (basis)
            snprintf(basis, basis_len, "%llu MB left: MemAvailable, bounded for this process's cgroup v2 group and each "
                     "ancestor by memory.max less what memory.current holds beyond reclaimable page cache and slab",
                     (unsigned long long) (remaining / (1024 * 1024)));
        if (cap < 1.0)
            return 1;               /* nothing left: a cap no build fits (0 would mean no cap) */
        return cap >= (double) SIZE_MAX ? SIZE_MAX : (size_t) cap;
    }
    /* MemAvailable alone: not bounded by a cgroup on purpose (the memory is the daemon's, which applies its own
     * limit), or the cgroup limit cannot be read (cgroup v1, an unreadable file) and it is the old behavior. */
    if (bound_by_cgroup && fell_back) *fell_back = 1;
    f = fopen(paths->meminfo, "r");
    if (f == NULL)
    {
        if (basis) snprintf(basis, basis_len, "no limit: neither the cgroup limit nor MemAvailable could be read");
        return 0;
    }
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1)
            break;
    fclose(f);
    if (kb == 0 || kb > UINT64_MAX / 1024)
    {
        if (basis) snprintf(basis, basis_len, "no limit: MemAvailable could not be read");
        return 0;
    }
    if (basis)
    {
        if (!bound_by_cgroup)
            snprintf(basis, basis_len, "MemAvailable, %llu MB (the daemon bounds its own memory by its cgroup)", kb / 1024);
        else
            snprintf(basis, basis_len, "MemAvailable, %llu MB, because the cgroup v2 limit could not be read (%s)",
                     kb / 1024, error[0] ? error : "a cgroup file could not be read");
    }
    return (size_t) ((double) kb * 1024.0 * ratio);
}

/* ----------------------------------------------------------------
 * Shared memory segments: reserve before writing, check before reading.
 * ---------------------------------------------------------------- */
static void
shm_space_msg(int fd, size_t bytes, int err, char *msg, size_t msglen)
{
    struct statvfs vs;
    if (!msg || msglen == 0)
        return;
    /* Short enough for a reply's 128-byte error field. Only "no space" says "needed": a caller that classifies the
     * error as a full /dev/shm (DISK_FULL) looks for that word, and ENOMEM or EIO are something else. */
    if (err != ENOSPC)
        snprintf(msg, msglen, "shared memory segment of %zu MiB: %s", (bytes + (1u << 20) - 1) >> 20, strerror(err));
    else if (fstatvfs(fd, &vs) == 0)
        snprintf(msg, msglen, "shared memory segment needed %zu MiB more: %llu of %llu MiB free", (bytes + (1u << 20) - 1) >> 20,
                 (unsigned long long) vs.f_bavail * vs.f_frsize >> 20,
                 (unsigned long long) vs.f_blocks * vs.f_frsize >> 20);
    else
        snprintf(msg, msglen, "shared memory segment needed %zu MiB more", (bytes + (1u << 20) - 1) >> 20);
}

static int (*g_reserve_interrupted)(void);

void
cuvs_shm_set_reserve_interrupt(int (*interrupted)(void))
{
    g_reserve_interrupted = interrupted;
}

int
cuvs_shm_reserve(int fd, size_t from, size_t to, char *msg, size_t msglen)
{
    int rc;
    if (msg && msglen) msg[0] = '\0';
    if (to < from)                       /* shrink: a plain ftruncate; the pages it keeps are already allocated */
        return ftruncate(fd, (off_t) to) == 0 ? 0 : errno;
    if (to == from)
        return 0;
#ifdef __linux__
    if (to - from >= CUVS_SHM_RESERVE_QUIET_BYTES)
    {
        /* A large allocation takes long enough for signals to keep interrupting and restarting it: block them while each
         * step runs. Between steps the signals that arrived are delivered (a cancel sets its flag), and the interrupt
         * check, when one is set, ends the reservation. A small one (a query segment) finishes at once, so the normal
         * path makes no further system call. */
        sigset_t all, saved;
        size_t   off = from;
        sigfillset(&all);
        rc = 0;
        while (off < to)
        {
            size_t n = to - off < CUVS_SHM_RESERVE_STEP ? to - off : CUVS_SHM_RESERVE_STEP;
            pthread_sigmask(SIG_SETMASK, &all, &saved);
            do { rc = posix_fallocate(fd, (off_t) off, (off_t) n); } while (rc == EINTR);
            pthread_sigmask(SIG_SETMASK, &saved, NULL);
            if (rc != 0)
                break;
            off += n;
            if (off < to && g_reserve_interrupted != NULL && g_reserve_interrupted())
            {
                if (msg && msglen)
                    snprintf(msg, msglen, "reserving %zu MiB of a shared memory segment was interrupted after %zu MiB "
                             "(a cancel or a shutdown is pending)", (to - from) >> 20, (off - from) >> 20);
                return ECANCELED;
            }
        }
    }
    else
        do { rc = posix_fallocate(fd, (off_t) from, (off_t) (to - from)); } while (rc == EINTR);
    /* EOPNOTSUPP or ENOSYS (a file system without fallocate, under a libc that does not emulate it) is an error too: a
     * sparse ftruncate would bring back the SIGBUS on the first write the space cannot hold. */
#else
    rc = ftruncate(fd, (off_t) to) == 0 ? 0 : errno;   /* macOS: no posix_fallocate on shm; development only */
#endif
    if (rc != 0)
        shm_space_msg(fd, to - from, rc, msg, msglen);
    return rc;
}

int
cuvs_shm_check_size(int fd, size_t bytes, char *msg, size_t msglen)
{
    struct stat st;
    if (msg && msglen) msg[0] = '\0';
    if (fstat(fd, &st) != 0)
    {
        int err = errno;
        if (msg && msglen) snprintf(msg, msglen, "fstat of a shared memory segment failed (%s)", strerror(err));
        return err;
    }
    if (st.st_size < 0 || (uint64_t) st.st_size < (uint64_t) bytes)
    {
        if (msg && msglen)
            snprintf(msg, msglen, "a shared memory segment holds %lld bytes, %zu were expected",
                     (long long) st.st_size, bytes);
        return EINVAL;
    }
    return 0;
}

#include <openssl/evp.h>
#include <openssl/sha.h>
#include <sys/file.h>

const char *const cuvs_replay_sources[CUVS_TEST_REPLAY_SOURCES] = {
    "cagra", "tids", "pair", "relfilenode", "xlog", "delta", "txnproof", "intent", "deltaproof"
};

const char *const cuvs_replay_canonical[CUVS_TEST_REPLAY_CANONICAL] = {
    "cagra", "tids", "pair", "relfilenode", "xlog"
};

bool
cuvs_test_replay_published_matches(const CuvsReplayStamp *now, const CuvsReplayStamp *bound)
{
    /* Dropping a hard link updates ctime on the published inode. */
    return now->ino && now->dev == bound->dev && now->ino == bound->ino &&
        now->size == bound->size && now->msec == bound->msec && now->mnsec == bound->mnsec;
}

int
cuvs_test_replay_fd_stamp(int fd, CuvsReplayStamp *stamp)
{
    struct stat st;

    memset(stamp, 0, sizeof(*stamp));
    if (fd < 0)
        return 0;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
        return -1;
    *stamp = (CuvsReplayStamp) {st.st_dev, st.st_ino, st.st_size, st.st_mtim.tv_sec,
        st.st_mtim.tv_nsec, st.st_ctim.tv_sec, st.st_ctim.tv_nsec};
    return 0;
}

bool
cuvs_replay_digest_fd(int fd, const CuvsReplayStamp *bound, unsigned char hash[32],
                     uint32_t *tids_crc)
{
    CuvsReplayStamp before, after;
    const size_t chunk = 128 * 1024;
    unsigned int digest_size;
    uint32_t crc = cuvs_crc32_stream_begin();
    uint64_t offset = 0;

    if (fd < 0 || cuvs_test_replay_fd_stamp(fd, &before) != 0 ||
        !cuvs_test_replay_published_matches(&before, bound) ||
        (tids_crc && before.size < sizeof(CuvsTidsHeader)))
        return false;

    unsigned char *buffer = malloc(chunk);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    bool ok = buffer && ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1;
    while (ok && offset < before.size)
    {
        size_t want = before.size - offset > chunk ? chunk : before.size - offset;
        ssize_t n = pread(fd, buffer, want, (off_t)offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
        {
            ok = false;
            break;
        }
        ok = EVP_DigestUpdate(ctx, buffer, n) == 1;
        if (tids_crc && offset + n > sizeof(CuvsTidsHeader))
        {
            size_t skip = offset < sizeof(CuvsTidsHeader) ? sizeof(CuvsTidsHeader) - offset : 0;
            crc = cuvs_crc32_stream_update(crc, buffer + skip, n - skip);
        }
        offset += n;
    }
    ok = ok && EVP_DigestFinal_ex(ctx, hash, &digest_size) == 1 && digest_size == 32 &&
        cuvs_test_replay_fd_stamp(fd, &after) == 0 && memcmp(&before, &after, sizeof(before)) == 0;
    EVP_MD_CTX_free(ctx);
    free(buffer);
    if (ok && tids_crc)
        *tids_crc = cuvs_crc32_stream_end(crc);
    return ok;
}

int
cuvs_test_replay_stamp(const char *dir, const char *name, CuvsReplayStamp *stamp)
{
    char path[4096];
    struct stat st;
    int len = snprintf(path, sizeof(path), "%s/%s", dir, name);

    memset(stamp, 0, sizeof(*stamp));
    if (len < 0 || (size_t) len >= sizeof(path))
        return -1;
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(st.st_mode))
        return -1;
    *stamp = (CuvsReplayStamp) {st.st_dev, st.st_ino, st.st_size, st.st_mtim.tv_sec,
        st.st_mtim.tv_nsec, st.st_ctim.tv_sec, st.st_ctim.tv_nsec};
    return 0;
}


/* Isolated generation descriptor format (WBS 1.3.19 / E2-07). */
static void
put_le32(unsigned char *p, uint32_t v)
{
    int i;
    for (i = 0; i < 4; i++)
        p[i] = (unsigned char) (v >> (8 * i));
}

static void
put_le64(unsigned char *p, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++)
        p[i] = (unsigned char) (v >> (8 * i));
}

static uint32_t
get_le32(const unsigned char *p)
{
    uint32_t v = 0;
    int i;
    for (i = 0; i < 4; i++)
        v |= (uint32_t) p[i] << (8 * i);
    return v;
}

static uint64_t
get_le64(const unsigned char *p)
{
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++)
        v |= (uint64_t) p[i] << (8 * i);
    return v;
}

int
cuvs_manifest_encode(const CuvsGenManifest *m, unsigned char out[CUVS_MANIFEST_BYTES])
{
    memset(out, 0, CUVS_MANIFEST_BYTES);
    put_le32(out + 0, CUVS_MANIFEST_MAGIC);
    put_le32(out + 4, CUVS_MANIFEST_FMT);
    put_le32(out + 8, CUVS_MANIFEST_BODY);
    put_le64(out + 16, m->mv);
    put_le64(out + 24, m->g);
    put_le64(out + 32, m->dl);
    put_le32(out + 40, m->kind);
    put_le32(out + 44, m->shard_count);
    put_le64(out + 48, (uint64_t) m->n_vecs);
    put_le32(out + 56, m->tids_crc);
    put_le32(out + 60, m->cagra_ident);
    put_le32(out + 64, m->flags);
    put_le32(out + 72, cuvs_crc32(out, 72));
    return 0;
}

int
cuvs_manifest_decode(const unsigned char *buf, size_t len, CuvsGenManifest *m)
{
    CuvsGenManifest t;

    if (len != CUVS_MANIFEST_BYTES)
        return CUVS_MANIFEST_E_LEN;
    if (get_le32(buf) != CUVS_MANIFEST_MAGIC)
        return CUVS_MANIFEST_E_MAGIC;
    if (get_le32(buf + 4) != CUVS_MANIFEST_FMT)
        return CUVS_MANIFEST_E_FMT;
    if (get_le32(buf + 8) != CUVS_MANIFEST_BODY ||
        get_le32(buf + 12) != 0 ||
        get_le32(buf + 68) != 0)
        return CUVS_MANIFEST_E_SIZE;
    if (get_le32(buf + 72) != cuvs_crc32(buf, 72))
        return CUVS_MANIFEST_E_CRC;

    t.mv          = get_le64(buf + 16);
    t.g           = get_le64(buf + 24);
    t.dl          = get_le64(buf + 32);
    t.kind        = get_le32(buf + 40);
    t.shard_count = get_le32(buf + 44);
    t.n_vecs      = (int64_t) get_le64(buf + 48);
    t.tids_crc    = get_le32(buf + 56);
    t.cagra_ident = get_le32(buf + 60);
    t.flags       = get_le32(buf + 64);

    if (t.g == 0 || t.dl == 0 || t.n_vecs <= 0 || t.n_vecs > CUVS_TIDS_MAX_VECS ||
        t.kind < CUVS_KIND_CAGRA || t.kind > CUVS_KIND_IVFPQ ||
        (t.kind == CUVS_KIND_SHARD ? (t.shard_count < 2 || t.shard_count > 256) : t.shard_count != 0) ||
        (t.flags & ~(CUVS_MANIFEST_F_VECTORS | CUVS_MANIFEST_F_HNSW)) != 0)
        return CUVS_MANIFEST_E_FIELDS;

    *m = t;
    return 0;
}

static int
name_fits(char *out, size_t n, int w)
{
    if (w < 0 || (size_t) w >= n)
    {
        if (n > 0)
            out[0] = '\0';
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int
cuvs_gen_path(char *out, size_t n, const char *dir, uint32_t db_oid, uint32_t index_oid,
              uint64_t g, const char *ext)
{
    return name_fits(out, n, snprintf(out, n, "%s/%u_%u.g%llu.%s", dir, db_oid, index_oid,
                                      (unsigned long long) g, ext));
}

uint64_t
cuvs_random_u64(void)
{
    uint64_t v = 0;
    int fd = open("/dev/urandom", O_RDONLY);

    if (fd >= 0)
    {
        ssize_t r = read(fd, &v, sizeof(v));
        close(fd);
        if (r != (ssize_t) sizeof(v))
            v = 0;
    }
    return v;
}

/* A descriptor is created exactly once inside the private generation. Existing
 * and damaged descriptors are never interpreted as an older fixed-name index. */
int
shard_generation_record(const char *dir, uint32_t db, uint32_t idx, uint32_t rfn,
                        CuvsGenManifest *m, int create)
{
    char path[600];
    unsigned char bytes[CUVS_MANIFEST_BYTES + 1];
    FILE *f;
    int rc = -1;

    if (cuvs_gen_path(path, sizeof(path), dir, db, idx, rfn, "manifest"))
        return -1;
    f = fopen(path, create ? "wbx" : "rb");
    if (!f)
        return -1;
    if (create)
    {
        if (!cuvs_manifest_encode(m, bytes) &&
            fwrite(bytes, 1, CUVS_MANIFEST_BYTES, f) == CUVS_MANIFEST_BYTES &&
            !fflush(f) && !fsync(fileno(f)))
            rc = 0;
    }
    else
    {
        size_t n = fread(bytes, 1, sizeof(bytes), f);
        if (!ferror(f) && !cuvs_manifest_decode(bytes, n, m) &&
            m->g == rfn && m->kind == CUVS_KIND_SHARD)
            rc = 0;
    }
    return fclose(f) == 0 ? rc : -1;
}

/* Conservative shard generation GC (WBS 1.3.19).
 * Preserves keep_rfn (committed catalog relfilenode) and resident_rfn (if any),
 * refuses if active_inflight > 0 or pinned != 0 or keep_rfn == 0, and prunes
 * only confirmed obsolete/quarantined g<rfn> subdirectories using openat/O_NOFOLLOW
 * and unlinkat to avoid symlink-following TOCTOU. */
static int
remove_flat_gen_dir_at(int parent_fd, const char *name)
{
    int cfd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    DIR *d;
    struct dirent *de;

    if (cfd < 0)
        return errno == ENOENT ? 0 : -1;
    d = fdopendir(cfd);
    if (!d)
    {
        close(cfd);
        return -1;
    }
    while ((de = readdir(d)) != NULL)
    {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        if (unlinkat(cfd, de->d_name, 0) != 0 && errno != ENOENT)
        {
            closedir(d);
            return -1;
        }
    }
    closedir(d);
    return (unlinkat(parent_fd, name, AT_REMOVEDIR) == 0 || errno == ENOENT) ? 0 : -1;
}

int
cuvs_gc_shard_generations_at(const char *root_dir, uint32_t db_oid, uint32_t index_oid,
                             uint32_t keep_rfn, uint32_t resident_rfn,
                             int active_inflight, int pinned, int *pruned_out)
{
    char parent[512];
    int pfd;
    DIR *d;
    struct dirent *de;
    int pruned = 0;
    int rc = 0;

    if (pruned_out)
        *pruned_out = 0;
    if (!root_dir || !keep_rfn || active_inflight > 0 || pinned != 0)
        return -1;
    if (!shard_gen_parent_path(root_dir, db_oid, index_oid, parent))
        return -1;

    pfd = open(parent, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (pfd < 0)
        return errno == ENOENT ? 0 : -1;
    d = fdopendir(pfd);
    if (!d)
    {
        close(pfd);
        return -1;
    }

    while ((de = readdir(d)) != NULL)
    {
        char *end = NULL;
        unsigned long val;
        uint32_t rfn;
        struct stat st;

        if (de->d_name[0] != 'g' || de->d_name[1] < '1' || de->d_name[1] > '9')
            continue;
        errno = 0;
        val = strtoul(de->d_name + 1, &end, 10);
        if (errno != 0 || !end || *end != '\0' || val == 0 || val > UINT32_MAX)
            continue;
        rfn = (uint32_t) val;
        if (rfn == keep_rfn || (resident_rfn != 0 && rfn == resident_rfn))
            continue;
        if (fstatat(pfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode))
            continue;
        if (remove_flat_gen_dir_at(pfd, de->d_name) != 0)
        {
            rc = -1;
            break;
        }
        pruned++;
    }
    if (rc == 0 && pruned > 0 && fsync(pfd) != 0)
        rc = -1;
    closedir(d);
    if (pruned_out)
        *pruned_out = pruned;
    return rc;
}
