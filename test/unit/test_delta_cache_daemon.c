/* The daemon's .delta cache through the actual source with the CPU wrapper and
 * real sidecars. A rebuild of the GPU delta index that is only an optimization
 * keeps a working cache when it fails; a failed rebuild of a changed file does
 * not leave the file remembered without an index, which would make every later
 * search skip its rows. cuvs_bf_build is a fixture that can fail.
 *
 * The daemon takes g_index_mutex back after reading .delta with no lock on the
 * file. pthread_mutex_lock is a fixture that, on g_index_mutex, tries LOCK_EX
 * on .delta as an appender would, and can append or truncate the file there. */
#define _GNU_SOURCE
#include <pthread.h>
#include "cuvs_wrapper.h"

static CuvsBfIndex fixture_bf_build(const float *vecs, int64_t n, int d, uint32_t metric,
                                    uint32_t precision, int device_id);
static int fixture_mutex_lock(pthread_mutex_t *mutex);
#define cuvs_bf_build fixture_bf_build
#define pthread_mutex_lock fixture_mutex_lock
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main
#undef pthread_mutex_lock
#undef cuvs_bf_build
#include <assert.h>

static const uint32_t db = 1, idx = 2;
static const uint64_t base_tids[] = {101, 102, 103, 104};
static uint32_t dim = 2;
static int fail_builds, build_calls;

static CuvsBfIndex
fixture_bf_build(const float *vecs, int64_t n, int d, uint32_t metric,
                 uint32_t precision, int device_id)
{
    build_calls++;
    if (fail_builds > 0)
    {
        fail_builds--;
        return NULL;
    }
    return cuvs_bf_build(vecs, n, d, metric, precision, device_id);
}

static size_t
row_bytes(void)
{
    return (size_t) dim * sizeof(float) + sizeof(uint64_t);
}

/* Row i has TID 900 + i and the vector (1000 + i, 0, ...). */
static void
write_record(int fd, int64_t row)
{
    size_t bytes = cuvs_delta_record_bytes(dim);
    char *rec = calloc(1, bytes);
    uint64_t tid = 900 + (uint64_t) row;
    float first = 1000.0f + (float) row;
    assert(rec);
    memcpy(rec, &tid, sizeof(tid));
    memcpy(rec + sizeof(tid), &first, sizeof(first));
    off_t at = (off_t) sizeof(CuvsDeltaHeader) + (off_t) row * (off_t) bytes;
    assert(pwrite(fd, rec, bytes, at) == (ssize_t) bytes);
    free(rec);
}

static void
write_header(int fd, int64_t n)
{
    CuvsDeltaHeader h;
    cuvs_delta_header_init(&h, dim, CUVS_METRIC_L2, cuvs_crc32(base_tids, sizeof(base_tids)));
    h.n_rows = n;
    assert(pwrite(fd, &h, sizeof(h), 0) == (ssize_t) sizeof(h));
}

/* The .tids of the base and a new .delta (a new inode) of n rows. */
static void
write_files(int64_t n)
{
    char path[512], tmp[600];
    tids_file_path(path, sizeof(path), g_index_dir, db, idx);
    FILE *f = fopen(path, "wb");
    assert(f && cuvs_tids_write(f, 4, dim, CUVS_METRIC_L2, base_tids) == 0 && fclose(f) == 0);
    delta_file_path(path, sizeof(path), g_index_dir, db, idx);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    write_header(fd, n);
    for (int64_t i = 0; i < n; i++)
        write_record(fd, i);
    assert(close(fd) == 0 && rename(tmp, path) == 0);
}

/* As cuvs_delta_append: the records, then the header. fd holds LOCK_EX. */
static void
append_locked(int fd, int64_t count)
{
    CuvsDeltaHeader h;
    assert(pread(fd, &h, sizeof(h), 0) == (ssize_t) sizeof(h));
    for (int64_t i = 0; i < count; i++)
        write_record(fd, h.n_rows + i);
    write_header(fd, h.n_rows + count);
}

static void
append_rows(int64_t count)
{
    char path[512];
    delta_file_path(path, sizeof(path), g_index_dir, db, idx);
    int fd = open(path, O_RDWR);
    assert(fd >= 0 && flock(fd, LOCK_EX) == 0);
    append_locked(fd, count);
    assert(close(fd) == 0);
}

/* What happens to .delta each time the daemon takes g_index_mutex. */
static enum { PROBE_OFF, PROBE_LOCK, PROBE_APPEND, PROBE_TRUNCATE } probe;
static int probe_locks, probe_conflicts;

static int
fixture_mutex_lock(pthread_mutex_t *mutex)
{
    if (mutex == &g_index_mutex && probe != PROBE_OFF)
    {
        char path[512];
        delta_file_path(path, sizeof(path), g_index_dir, db, idx);
        int fd = open(path, O_RDWR);
        assert(fd >= 0);
        probe_locks++;
        if (flock(fd, LOCK_EX | LOCK_NB) != 0)
        {
            assert(errno == EWOULDBLOCK);
            probe_conflicts++;   /* a reader still holds LOCK_SH */
        }
        else if (probe == PROBE_APPEND)
            append_locked(fd, 1);
        else if (probe == PROBE_TRUNCATE)
        {
            /* The same inode, one row shorter than any snapshot the reader took. */
            assert(ftruncate(fd, (off_t) (sizeof(CuvsDeltaHeader) + row_bytes())) == 0);
            write_header(fd, 1);
            probe = PROBE_LOCK;
        }
        assert(close(fd) == 0);
    }
    return pthread_mutex_lock(mutex);
}

/* A resident unsharded entry over four base vectors. Caller holds g_index_mutex. */
static IndexEntry *
register_entry(void)
{
    float *vecs = calloc((size_t) 4 * dim, sizeof(float));
    assert(vecs);
    for (int i = 0; i < 4; i++)
        vecs[(size_t) i * dim] = (float) (i + 1);
    IndexEntry *e = &g_indexes[0];
    memset(e, 0, sizeof(*e));
    e->valid = 1;
    e->db_oid = db;
    e->index_oid = idx;
    e->dim = dim;
    e->metric = CUVS_METRIC_L2;
    e->n_vecs = 4;
    e->tids = malloc(sizeof(base_tids));
    assert(e->tids);
    memcpy(e->tids, base_tids, sizeof(base_tids));
    e->handle = cuvs_cagra_build(vecs, 4, (int) dim, CUVS_METRIC_L2, 2, 3,
                                 CUVS_CAGRA_BUILD_AUTO, 0, 0, NULL);
    assert(e->handle);
    free(vecs);
    g_n_indexes = 1;
    return e;
}

/* Caller holds g_index_mutex; returns without it. */
static void
release_entry(IndexEntry *e)
{
    entry_release(e);
    e->valid = 0;
    g_n_indexes = 0;
    pthread_mutex_unlock(&g_index_mutex);
}

/* The quiet rebuild of a cache whose tail is on the CPU. */
static void
quiet_rebuild_failure(void)
{
    write_files(2);
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = register_entry();
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(e->n_delta == 2 && e->delta_n_indexed == 2 && e->delta_vram_bytes == 2 * row_bytes());
    CuvsBfIndex kept = e->delta_idx;
    size_t held = e->delta_vram_bytes, used = total_vram_used(0);
    pthread_mutex_unlock(&g_index_mutex);

    append_rows(1);
    pthread_mutex_lock(&g_index_mutex);
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(e->n_delta == 3 && e->delta_n_indexed == 2 && e->delta_idx == kept);

    /* No room for a second index beside the first: the rebuild is not tried. */
    g_max_vram_per_gpu[0] = used + 3 * row_bytes() - 1;
    e->delta_tail_since = admission_mono_us() - DELTA_TAIL_QUIET_US;
    build_calls = 0;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(build_calls == 0 && e->delta_idx == kept && e->delta_n_indexed == 2);
    g_max_vram_per_gpu[0] = 0;

    /* The build fails: the index and its VRAM stay, and so does the cache. */
    e->delta_tail_since = admission_mono_us() - DELTA_TAIL_QUIET_US;
    fail_builds = 1;
    build_calls = 0;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(build_calls == 1 && e->delta_idx == kept);
    assert(e->n_delta == 3 && e->delta_n_indexed == 2);
    assert(e->delta_vram_bytes == held && total_vram_used(0) == used);
    e->delta_tail_since = admission_mono_us();
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && e->delta_idx == kept);

    /* A build that succeeds replaces the index and its VRAM. */
    e->delta_tail_since = admission_mono_us() - DELTA_TAIL_QUIET_US;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(e->delta_n_indexed == 3 && e->delta_vram_bytes == 3 * row_bytes());
    assert(total_vram_used(0) == used - held + e->delta_vram_bytes);
    release_entry(e);
}

/* The rebuild of an append past the threshold. */
static void
append_rebuild_failure(void)
{
    write_files(2);
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = register_entry();
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && e->delta_n_indexed == 2);
    CuvsBfIndex kept = e->delta_idx;
    size_t held = e->delta_vram_bytes;
    pthread_mutex_unlock(&g_index_mutex);

    /* Within twice the threshold, a failed build keeps the index; the rows past it go to the CPU. */
    int64_t tail = delta_tail_max(2) + 1;
    append_rows(tail);
    pthread_mutex_lock(&g_index_mutex);
    e->delta_build_tried -= DELTA_TAIL_QUIET_US;    /* a second after the first build */
    fail_builds = 1;
    build_calls = 0;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(build_calls == 1 && e->delta_idx == kept && e->delta_vram_bytes == held);
    assert(e->n_delta == 2 + tail && e->delta_n_indexed == 2);
    e->delta_build_failed -= DELTA_TAIL_QUIET_US;   /* the backoff has passed */
    e->delta_build_tried -= DELTA_TAIL_QUIET_US;
    pthread_mutex_unlock(&g_index_mutex);

    /* Past twice the threshold with room for the new index but not for both, a failed build drops the cache and
     * forgets the file. */
    append_rows(delta_tail_max(2));
    pthread_mutex_lock(&g_index_mutex);
    g_max_vram_per_gpu[0] = total_vram_used(0) + (size_t) (2 + tail + delta_tail_max(2)) * row_bytes() - held;
    fail_builds = 1;
    build_calls = 0;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_MISS);
    g_max_vram_per_gpu[0] = 0;
    assert(build_calls == 1 && !e->delta_idx && e->delta_vram_bytes == 0);
    assert(e->delta_file.size == 0);
    /* Within the backoff the file is read again but no build is tried. */
    assert(refresh_delta_cache(&e) == DELTA_CACHE_MISS && build_calls == 1);
    assert(!e->delta_idx && e->delta_file.size == 0);
    e->delta_build_failed -= DELTA_TAIL_QUIET_US;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && build_calls == 2);
    assert(e->n_delta == 2 + tail + delta_tail_max(2) && e->delta_n_indexed == e->n_delta);
    release_entry(e);
}

/* The first build over a file fails: the next search reads the file again. */
static void
mandatory_rebuild_failure(void)
{
    write_files(2);
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = register_entry();
    fail_builds = 1;
    build_calls = 0;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_MISS);
    assert(!e->delta_idx && e->delta_vram_bytes == 0 && e->delta_file.size == 0);
    /* Within the backoff the file is read again but no build is tried; after it, a build is. */
    assert(refresh_delta_cache(&e) == DELTA_CACHE_MISS && build_calls == 1);
    assert(e->delta_file.size == 0);
    e->delta_build_failed -= DELTA_TAIL_QUIET_US;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && build_calls == 2);
    assert(e->n_delta == 2 && e->delta_n_indexed == 2 && e->delta_build_failed == 0);
    release_entry(e);
}

/* The micro-batch rebuild of a tail a full group would spend too much on. */
static void
batch_rebuild_failure(void)
{
    dim = 128;
    write_files(128);
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = register_entry();
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && e->delta_n_indexed == 128);
    CuvsBfIndex kept = e->delta_idx;
    pthread_mutex_unlock(&g_index_mutex);

    /* A tail at the threshold stays on the CPU until a group of CUVS_BATCH_MAX queries asks for it. */
    int64_t tail = delta_tail_max(128);
    assert(tail * CUVS_BATCH_MAX * (int64_t) dim > DELTA_TAIL_BATCH_OPS);
    append_rows(tail);
    pthread_mutex_lock(&g_index_mutex);
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(e->n_delta == 128 + tail && e->delta_n_indexed == 128);
    e->delta_tail_since = admission_mono_us();   /* no quiet rebuild in the group */
    pthread_mutex_unlock(&g_index_mutex);

    float *query = calloc(dim, sizeof(float));
    static CuvsBatchRequest requests[CUVS_BATCH_MAX];
    static CuvsResult out[CUVS_BATCH_MAX];
    CuvsBatchRequest *batch[CUVS_BATCH_MAX];
    int gid[CUVS_BATCH_MAX];
    assert(query);
    query[0] = 1000.0f + 150.0f;   /* appended row 150, in the tail */
    for (int i = 0; i < CUVS_BATCH_MAX; i++)
    {
        requests[i] = (CuvsBatchRequest) {
            .key = {.db_oid = db, .index_oid = idx, .dim = dim,
                    .delta_search_mode = CUVS_DELTA_SEARCH_GPU},
            .query = query, .k = 1, .out = &out[i]};
        batch[i] = &requests[i];
        gid[i] = 0;
    }
    /* Within a second of the first build the group scores the tail on the CPU. */
    build_calls = 0;
    cagra_batch_run_group(batch, gid, CUVS_BATCH_MAX, 0);
    assert(build_calls == 0);
    for (int i = 0; i < CUVS_BATCH_MAX; i++)
        assert(requests[i].status == CUVS_STATUS_OK && requests[i].delta_merged &&
               requests[i].n_out == 1 && out[i].tid == 900 + 150 && out[i].distance == 0);

    pthread_mutex_lock(&g_index_mutex);
    find_index(db, idx)->delta_build_tried -= DELTA_TAIL_QUIET_US;   /* a second after the first build */
    find_index(db, idx)->delta_tail_since = admission_mono_us();     /* no quiet rebuild in the group */
    pthread_mutex_unlock(&g_index_mutex);
    fail_builds = 1;
    build_calls = 0;
    cagra_batch_run_group(batch, gid, CUVS_BATCH_MAX, 0);
    assert(build_calls == 1);
    for (int i = 0; i < CUVS_BATCH_MAX; i++)
        assert(requests[i].status == CUVS_STATUS_OK && requests[i].delta_merged &&
               requests[i].n_out == 1 && out[i].tid == 900 + 150 && out[i].distance == 0);

    /* The next group, within the backoff, does not try the build again. */
    pthread_mutex_lock(&g_index_mutex);
    find_index(db, idx)->delta_tail_since = admission_mono_us();
    pthread_mutex_unlock(&g_index_mutex);
    cagra_batch_run_group(batch, gid, CUVS_BATCH_MAX, 0);
    assert(build_calls == 1);
    for (int i = 0; i < CUVS_BATCH_MAX; i++)
        assert(requests[i].status == CUVS_STATUS_OK && requests[i].delta_merged &&
               out[i].tid == 900 + 150);

    pthread_mutex_lock(&g_index_mutex);
    e = find_index(db, idx);
    assert(e && e->delta_idx == kept && e->delta_n_indexed == 128 && e->n_delta == 128 + tail);
    e->delta_tail_since = admission_mono_us();
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && e->delta_idx == kept);
    free(query);
    release_entry(e);
}

/* A rebuild past the threshold runs at most once a second for an index; the rows read meanwhile are on the CPU.
 * A cache with no index is built at once. */
static void
rebuild_once_a_second(void)
{
    write_files(2);
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = register_entry();
    build_calls = 0;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && build_calls == 1 && e->delta_n_indexed == 2);
    e->delta_build_tried -= DELTA_TAIL_QUIET_US;
    pthread_mutex_unlock(&g_index_mutex);

    /* A second after the last build, a tail past the threshold is moved into the index. */
    int64_t n = 2 + delta_tail_max(2) + 1;
    append_rows(n - 2);
    pthread_mutex_lock(&g_index_mutex);
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && build_calls == 2);
    assert(e->n_delta == n && e->delta_n_indexed == n);
    CuvsBfIndex kept = e->delta_idx;
    pthread_mutex_unlock(&g_index_mutex);

    /* Within the second, the rows are read but stay on the CPU, even past twice the threshold. */
    int64_t more = 2 * delta_tail_max(n) + 1;
    append_rows(more);
    pthread_mutex_lock(&g_index_mutex);
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && build_calls == 2);
    assert(e->delta_idx == kept && e->delta_n_indexed == n && e->n_delta == n + more);
    assert(e->delta_rows->tids[n + more - 1] == 900 + (uint64_t) (n + more - 1));
    pthread_mutex_unlock(&g_index_mutex);

    /* A second after the last build, the next search builds the new index beside the old one, past twice the
     * threshold too: a failed build keeps the old index and the rows on the CPU. */
    append_rows(1);
    pthread_mutex_lock(&g_index_mutex);
    e->delta_build_tried -= DELTA_TAIL_QUIET_US;
    fail_builds = 1;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && build_calls == 3);
    assert(e->delta_idx == kept && e->delta_n_indexed == n && e->n_delta == n + more + 1);
    pthread_mutex_unlock(&g_index_mutex);

    /* After the backoff, the next search moves them into the index. */
    append_rows(1);
    pthread_mutex_lock(&g_index_mutex);
    e->delta_build_tried -= DELTA_TAIL_QUIET_US;
    e->delta_build_failed -= DELTA_TAIL_QUIET_US;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && build_calls == 4);
    assert(e->n_delta == n + more + 2 && e->delta_n_indexed == e->n_delta);
    pthread_mutex_unlock(&g_index_mutex);

    /* A new file has no index over any of its rows: it is built at once. */
    write_files(3);
    pthread_mutex_lock(&g_index_mutex);
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && build_calls == 5);
    assert(e->n_delta == 3 && e->delta_n_indexed == 3);
    release_entry(e);
}

/* A backend holds LOCK_EX through an append: the search does not wait, reads the rows the header counts, and
 * publishes the size they take, so the append's header makes the next search read the file again. */
static void
lock_free_read(void)
{
    char path[512];
    write_files(2);
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = register_entry();
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY && e->n_delta == 2);
    pthread_mutex_unlock(&g_index_mutex);

    delta_file_path(path, sizeof(path), g_index_dir, db, idx);
    int writer = open(path, O_RDWR);
    assert(writer >= 0 && flock(writer, LOCK_EX) == 0);
    write_record(writer, 2);             /* the record, not yet the header that counts it */
    struct stat st;
    assert(fstat(writer, &st) == 0 && st.st_size == (off_t) (sizeof(CuvsDeltaHeader) + 3 * row_bytes()));

    alarm(5);                            /* waiting for LOCK_EX would hang here */
    pthread_mutex_lock(&g_index_mutex);
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(e->n_delta == 2 && e->delta_file.size == (off_t) (sizeof(CuvsDeltaHeader) + 2 * row_bytes()));
    pthread_mutex_unlock(&g_index_mutex);

    write_header(writer, 3);             /* the size stays; the published stamp does not match it */
    pthread_mutex_lock(&g_index_mutex);
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(e->n_delta == 3 && e->delta_rows->tids[2] == 902);
    alarm(0);
    assert(flock(writer, LOCK_UN) == 0 && close(writer) == 0);
    release_entry(e);
}

/* The registry lock is taken back with no lock on .delta. */
static void
file_lock_released(void)
{
    write_files(2);
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = register_entry();
    probe = PROBE_LOCK;
    probe_locks = probe_conflicts = 0;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(probe_locks == 1 && probe_conflicts == 0 && e->n_delta == 2);
    pthread_mutex_unlock(&g_index_mutex);

    append_rows(1);
    pthread_mutex_lock(&g_index_mutex);
    probe_locks = 0;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(probe_locks == 1 && probe_conflicts == 0);
    assert(e->n_delta == 3 && e->delta_n_indexed == 2);
    probe = PROBE_OFF;
    release_entry(e);
}

/* Rows appended after the read are left to the next search, not retried. */
static void
append_after_read(void)
{
    write_files(2);
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = register_entry();
    probe = PROBE_APPEND;
    probe_locks = probe_conflicts = 0;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(probe_locks == 1 && probe_conflicts == 0);
    assert(e->n_delta == 2 && e->delta_file.size == (off_t) (sizeof(CuvsDeltaHeader) + 2 * row_bytes()));
    probe = PROBE_OFF;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(e->n_delta == 3 && e->delta_n_indexed == 2 && e->delta_rows->tids[2] == 902);
    release_entry(e);
}

/* A file that shrank after the read is read again. */
static void
truncate_after_read(void)
{
    write_files(3);
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = register_entry();
    probe = PROBE_TRUNCATE;
    probe_locks = probe_conflicts = 0;
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(probe_locks == 2 && probe_conflicts == 0);
    assert(e->n_delta == 1 && e->delta_n_indexed == 1 && e->delta_rows->tids[0] == 900);
    probe = PROBE_OFF;
    release_entry(e);
}

/* A micro-batch with a CPU tail takes g_index_mutex once: its statistics go in
 * before the tail is scored without the lock. */
static void
batch_one_registry_lock(void)
{
    write_files(2);
    pthread_mutex_lock(&g_index_mutex);
    IndexEntry *e = register_entry();
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    pthread_mutex_unlock(&g_index_mutex);
    append_rows(1);
    pthread_mutex_lock(&g_index_mutex);
    assert(refresh_delta_cache(&e) == DELTA_CACHE_READY);
    assert(e->n_delta == 3 && e->delta_n_indexed == 2);
    e->delta_tail_since = admission_mono_us();   /* no quiet rebuild in the group */
    pthread_mutex_unlock(&g_index_mutex);

    float query[] = {1002.0f, 0.0f};   /* appended row 2, in the tail */
    CuvsResult out[2];
    CuvsBatchRequest requests[2], *batch[2];
    int gid[2] = {0, 0};
    for (int i = 0; i < 2; i++)
    {
        requests[i] = (CuvsBatchRequest) {
            .key = {.db_oid = db, .index_oid = idx, .dim = dim,
                    .delta_search_mode = CUVS_DELTA_SEARCH_GPU},
            .query = query, .k = 1, .out = &out[i]};
        batch[i] = &requests[i];
    }
    probe = PROBE_LOCK;
    probe_locks = probe_conflicts = 0;
    cagra_batch_run_group(batch, gid, 2, 0);
    probe = PROBE_OFF;
    assert(probe_locks == 1);
    for (int i = 0; i < 2; i++)
        assert(requests[i].status == CUVS_STATUS_OK && requests[i].delta_merged &&
               requests[i].n_out == 1 && out[i].tid == 902 && out[i].distance == 0);

    pthread_mutex_lock(&g_index_mutex);
    e = find_index(db, idx);
    assert(e && e->stats.search_count == 2 && e->delta_merged_count == 2);
    assert(e->cagra_batch_count == 1 && e->last_returned_k == 1);
    release_entry(e);
}

int
main(int argc, char **argv)
{
    assert(argc == 2);
    char dir[] = "/tmp/delta-cache-XXXXXX";
    assert(mkdtemp(dir));
    snprintf(g_index_dir, sizeof(g_index_dir), "%s", dir);
    g_max_indexes = 1;
    g_indexes = calloc(1, sizeof(*g_indexes));
    assert(g_indexes);
    g_n_gpus = 1;

    if (strcmp(argv[1], "quiet-rebuild-failure") == 0)
        quiet_rebuild_failure();
    else if (strcmp(argv[1], "append-rebuild-failure") == 0)
        append_rebuild_failure();
    else if (strcmp(argv[1], "mandatory-rebuild-failure") == 0)
        mandatory_rebuild_failure();
    else if (strcmp(argv[1], "batch-rebuild-failure") == 0)
        batch_rebuild_failure();
    else if (strcmp(argv[1], "file-lock-released") == 0)
        file_lock_released();
    else if (strcmp(argv[1], "append-after-read") == 0)
        append_after_read();
    else if (strcmp(argv[1], "truncate-after-read") == 0)
        truncate_after_read();
    else if (strcmp(argv[1], "batch-one-registry-lock") == 0)
        batch_one_registry_lock();
    else if (strcmp(argv[1], "rebuild-once-a-second") == 0)
        rebuild_once_a_second();
    else if (strcmp(argv[1], "lock-free-read") == 0)
        lock_free_read();
    else
        return 2;

    char path[512];
    delta_file_path(path, sizeof(path), dir, db, idx);
    assert(unlink(path) == 0);
    tids_file_path(path, sizeof(path), dir, db, idx);
    assert(unlink(path) == 0);
    assert(rmdir(dir) == 0);
    free(g_indexes);
    printf("PASS delta cache daemon: %s\n", argv[1]);
    return 0;
}
