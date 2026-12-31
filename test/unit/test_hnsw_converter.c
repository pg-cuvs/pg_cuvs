#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "postgres.h"
#include "miscadmin.h"
#include "storage/bufmgr.h"
#include "utils/palloc.h"

/* The local development machine has PostgreSQL 14 headers. Keep unrelated
 * PG16-only branches in hnsw_export.c parseable while this test exercises
 * only the PostgreSQL-free preflight routines. */
#if PG_VERSION_NUM < 150000
#define object_ownercheck(objtype, objid, roleid) true
#define InvalidRelFileNumber InvalidOid
#endif

static Page test_buffer_get_page(Buffer buffer);
#undef BufferGetPage
#define BufferGetPage(buffer) test_buffer_get_page(buffer)
static void *test_palloc(Size size);
static void test_pfree(void *pointer);
#undef palloc
#define palloc(size) test_palloc(size)
#undef pfree
#define pfree(pointer) test_pfree(pointer)
/* Simulate a cancel arriving after the first location-table read. */
static jmp_buf test_interrupt_jump;
static bool test_readback_cancel_enabled;
static unsigned test_readback_reads;
static void test_check_for_interrupts(void)
{
    if (test_readback_cancel_enabled && test_readback_reads > 0)
        longjmp(test_interrupt_jump, 1);
}
#undef CHECK_FOR_INTERRUPTS
#define CHECK_FOR_INTERRUPTS() test_check_for_interrupts()

/* Include the implementation so this bounded test can exercise its private
 * file preflight and label lookup without a running PostgreSQL backend. */
/* Fault-injecting pread for the read-window differential test.  It passes
 * through unless a test arms it for one descriptor: EIO for any call that
 * starts inside [eio_lo, eio_hi) and a short prefix for calls crossing
 * eio_lo, EINTR every Nth call, and short positive reads every Mth call. */
static int test_fault_fd = -1;
static uint64_t test_fault_eio_lo = UINT64_MAX;
static uint64_t test_fault_eio_hi = UINT64_MAX;
static unsigned test_fault_eintr_every;
static unsigned test_fault_short_every;
static unsigned long test_fault_calls;
static unsigned long test_fault_eio_hits;
static uint64_t test_fault_count_below;      /* count calls starting below */
static unsigned long test_fault_calls_below;

static ssize_t
test_fault_pread(int fd, void *buffer, size_t length, off_t offset)
{
    if (fd == test_fault_fd)
    {
        test_fault_calls++;
        if ((uint64_t)offset < test_fault_count_below)
            test_fault_calls_below++;
        if (test_fault_eintr_every &&
            test_fault_calls % test_fault_eintr_every == 0)
        {
            errno = EINTR;
            return -1;
        }
        if ((uint64_t)offset >= test_fault_eio_lo &&
            (uint64_t)offset < test_fault_eio_hi)
        {
            test_fault_eio_hits++;
            errno = EIO;
            return -1;
        }
        if ((uint64_t)offset < test_fault_eio_lo &&
            (uint64_t)offset + length > test_fault_eio_lo)
            length = (size_t)(test_fault_eio_lo - (uint64_t)offset);
        if (test_fault_short_every && length > 1 &&
            test_fault_calls % test_fault_short_every == 0)
            length = 1 + test_fault_calls % length;
    }
    return pread(fd, buffer, length, offset);
}
#define pread test_fault_pread

/* Fault-injecting malloc for OOM fallback tests (e.g. HnswLocationTable). */
static bool test_fail_next_malloc;
static void *
test_fault_malloc(size_t size)
{
    if (test_fail_next_malloc)
    {
        test_fail_next_malloc = false;
        errno = ENOMEM;
        return NULL;
    }
    return malloc(size);
}
#define malloc test_fault_malloc

#include "../../src/hnsw_export.c"
/* Records what the source-less writer reports to pg_stat_progress_create_index. */
#define TEST_PROGRESS_PARAMS 32
static int64 test_progress_last[TEST_PROGRESS_PARAMS];
static unsigned test_progress_updates[TEST_PROGRESS_PARAMS];
static int64 test_progress_done[256];
static bool test_progress_record;

void
pgstat_progress_update_param(int index, int64 val)
{
    assert(index >= 0 && index < TEST_PROGRESS_PARAMS);
    if (index == PROGRESS_CREATEIDX_TUPLES_DONE && test_progress_record)
    {
        assert(test_progress_updates[index] < lengthof(test_progress_done));
        test_progress_done[test_progress_updates[index]] = val;
    }
    test_progress_last[index] = val;
    test_progress_updates[index]++;
}

static void
test_progress_reset(void)
{
    memset(test_progress_last, 0, sizeof(test_progress_last));
    memset(test_progress_updates, 0, sizeof(test_progress_updates));
}

/* Normal-path PG_TRY scaffolding for this standalone fixture. Real PG error
 * propagation and cleanup are tested by test-connectivity-pg-interrupts. */
sigjmp_buf *PG_exception_stack = NULL;
ErrorContextCallback *error_context_stack = NULL;
bool IsUnderPostmaster = false;

/* The index the fixture writes for: no access method routine (rd_indam NULL), so hnsw_cover_enabled() is false and
 * the writer builds it as an old-symbol index, without a cover descriptor. */
static RelationData test_old_rel;
#define TEST_OLD_REL (&test_old_rel)
sigset_t BlockSig;
void pg_re_throw(void)
{
    abort(); /* an unexpected backend exception must fail this fixture */
}

/* The fixture has PG page headers but no running backend. These small stubs
 * provide the backend primitives used by the production page writer. */
/* Unexpected backend ERRORs must fail the standalone fixture, rather than
 * relying on unresolved symbols that a platform linker might tolerate. */
static int test_last_elevel;
bool
errstart(int elevel, const char *domain)
{
    test_last_elevel = elevel;
    (void)domain;
    return true;
}

bool
errstart_cold(int elevel, const char *domain)
{
    return errstart(elevel, domain);
}

static unsigned test_errmsg_calls;
int
errmsg(const char *format, ...)
{
    va_list args;
    test_errmsg_calls++;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    return 0;
}

int
errcode(int sqlerrcode)
{
    (void)sqlerrcode; /* the ERROR itself fails the fixture in errfinish() */
    return 0;
}

int
errdetail(const char *format, ...)
{
    (void)format; /* only hnsw_notice_connectivity() reaches this stub */
    return 0;
}

void
errfinish(const char *filename, int lineno, const char *funcname)
{
    if (test_last_elevel < ERROR)
        return; /* NOTICE/WARNING/LOG reports (e.g. the connectivity NOTICE) are not failures */
    fprintf(stderr, "\nunexpected backend ERROR at %s:%d (%s)\n",
            filename, lineno, funcname);
    abort();
}

Size
#if PG_VERSION_NUM >= 180000
PageGetFreeSpace(const PageData *page)
#else
PageGetFreeSpace(Page page)
#endif
{
    const PageHeaderData *header = (const PageHeaderData *)page;
    int space = (int)header->pd_upper - (int)header->pd_lower - (int)sizeof(ItemIdData);
    return space > 0 ? (Size)space : 0;
}

void
PageInit(Page page, Size page_size, Size special_size)
{
    PageHeader header = (PageHeader)page;

    assert(page != NULL && page_size <= BLCKSZ && special_size <= page_size);
    memset(page, 0, page_size);
    header->pd_lower = SizeOfPageHeaderData;
    header->pd_upper = page_size - special_size;
    header->pd_special = page_size - special_size;
    PageSetPageSizeAndVersion(page, page_size, PG_PAGE_LAYOUT_VERSION);
}

OffsetNumber
#if PG_VERSION_NUM >= 190000
PageAddItemExtended(Page page, const void *item, Size size,
                    OffsetNumber offset_number, int flags)
#else
PageAddItemExtended(Page page, Item item, Size size,
                    OffsetNumber offset_number, int flags)
#endif
{
    PageHeader header = (PageHeader)page;
    OffsetNumber offno;
    Size aligned_size = MAXALIGN(size);

    if (item == NULL || flags != 0 || offset_number != InvalidOffsetNumber ||
        header->pd_upper < header->pd_lower ||
        aligned_size + sizeof(ItemIdData) > (size_t)(header->pd_upper - header->pd_lower))
        return InvalidOffsetNumber;
    offno = (OffsetNumber)(PageGetMaxOffsetNumber(page) + 1);
    if (offno > MaxOffsetNumber)
        return InvalidOffsetNumber;
    header->pd_lower += sizeof(ItemIdData);
    header->pd_upper -= aligned_size;
    ItemIdSetNormal(PageGetItemId(page, offno), header->pd_upper, size);
    memcpy((char *)page + header->pd_upper, item, size);
    return offno;
}

#ifndef __linux__
/* Linux links the equivalent frontend allocators from libpgcommon. */
void *
palloc0(Size size)
{
    return calloc(1, size);
}

#endif

/* A regular-file stand-in for BufFile lets this standalone test exercise the
 * production location-table callbacks without initializing a PG backend. */
static int make_temp_fd(void);
static unsigned test_buffile_create_calls;

struct BufFile
{
    int fd;
    off_t offset;
    uint8_t *logical_bytes;
    size_t logical_size;
    size_t logical_capacity;
    bool heap_owned;
};

BufFile *
BufFileCreateTemp(bool interXact)
{
    BufFile *file = (BufFile *)calloc(1, sizeof(*file));

    (void)interXact;
    assert(file != NULL);
    file->fd = make_temp_fd();
    file->heap_owned = true;
    test_buffile_create_calls++;
    return file;
}

size_t
BufFileRead(BufFile *file, void *buffer, size_t size)
{
    size_t available;

    if (file->offset < 0 || (uint64_t)file->offset >= file->logical_size)
        return 0;
    available = file->logical_size - (size_t)file->offset;
    if (size > available)
        size = available;
    memcpy(buffer, file->logical_bytes + file->offset, size);
    file->offset += (off_t)size;
    if (test_readback_cancel_enabled)
        test_readback_reads++;
    return size;
}

#if PG_VERSION_NUM >= 160000
void
BufFileWrite(BufFile *file, const void *buffer, size_t size)
#else
void
BufFileWrite(BufFile *file, void *buffer, size_t size)
#endif
{
    size_t start;
    size_t end;

    assert(file->offset >= 0 && (uint64_t)file->offset <= SIZE_MAX);
    start = (size_t)file->offset;
    assert(size <= SIZE_MAX - start);
    end = start + size;
    if (end > file->logical_capacity)
    {
        size_t capacity = file->logical_capacity ? file->logical_capacity : BLCKSZ;
        uint8_t *grown;

        while (capacity < end)
        {
            assert(capacity <= SIZE_MAX / 2);
            capacity *= 2;
        }
        grown = (uint8_t *)realloc(file->logical_bytes, capacity);
        assert(grown != NULL);
        file->logical_bytes = grown;
        file->logical_capacity = capacity;
    }
    if (start > file->logical_size)
        memset(file->logical_bytes + file->logical_size, 0,
               start - file->logical_size);
    memcpy(file->logical_bytes + start, buffer, size);
    if (end > file->logical_size)
        file->logical_size = end;
    file->offset = (off_t)end;
}

int
BufFileSeekBlock(BufFile *file, long block)
{
    if (block < 0)
        return -1;
    file->offset = (off_t)block * BLCKSZ;
    return 0;
}

int64
BufFileSize(BufFile *file)
{
    (void)file;
    abort(); /* PostgreSQL documents this API for shared filesets only. */
}

void
BufFileClose(BufFile *file)
{
    bool owned = file->heap_owned;

    free(file->logical_bytes);
    file->logical_bytes = NULL;
    file->logical_size = 0;
    file->logical_capacity = 0;
    if (file->fd >= 0)
        close(file->fd);
    file->fd = -1;
    if (owned)
        free(file);
}

/* A tiny block store lets the standalone fixture call the production page
 * writers and follow their on-page nextblkno fields like pgvector vacuum. */
#define CHAIN_TEST_MAX_BLOCKS 160
static char chain_test_pages[CHAIN_TEST_MAX_BLOCKS][BLCKSZ];
static size_t chain_test_nblocks;
volatile uint32 CritSectionCount;
static unsigned chain_test_wal_images;
#if PG_VERSION_NUM >= 160000
static uint32 chain_test_extend_limit = 32;
static unsigned chain_test_extend_calls;
#endif
/* The source-less row reader holds three fixed read-ahead windows. */
static char chain_test_palloc_arena[3 * HNSW_READ_WINDOW_BYTES + 256 * 1024];
static size_t chain_test_palloc_used;

static void *
test_palloc(Size size)
{
    size_t aligned_size = MAXALIGN(size);
    void *result;

    assert(aligned_size <= sizeof(chain_test_palloc_arena) -
                           chain_test_palloc_used);
    result = &chain_test_palloc_arena[chain_test_palloc_used];
    chain_test_palloc_used += aligned_size;
    return result;
}

static void
test_pfree(void *pointer)
{
    uintptr_t address = (uintptr_t)pointer;
    uintptr_t start = (uintptr_t)chain_test_palloc_arena;

    /* palloc scratch is reset with the fixture context; palloc0 uses malloc. */
    if (address < start || address >= start + sizeof(chain_test_palloc_arena))
        free(pointer);
}

Buffer
ReadBuffer(Relation rel, BlockNumber block_num)
{
    (void)rel;
    assert(block_num == P_NEW);
    assert(chain_test_nblocks < CHAIN_TEST_MAX_BLOCKS);
    memset(chain_test_pages[chain_test_nblocks], 0, BLCKSZ);
    return (Buffer)(++chain_test_nblocks);
}

/* hnsw_export.c compares an index's ambuildempty with cuvs_cover_buildempty, so that wrapper and the metapage
 * check it shares are linked; the fixture never reads a page through them. */
Buffer
ReadBufferExtended(Relation rel, ForkNumber fork, BlockNumber block_num,
                   ReadBufferMode mode, BufferAccessStrategy strategy)
{
    (void)rel;
    (void)fork;
    (void)block_num;
    (void)mode;
    (void)strategy;
    abort();
}

#if PG_VERSION_NUM >= 160000
BlockNumber
ExtendBufferedRelBy(BufferManagerRelation bmr, ForkNumber fork,
                     BufferAccessStrategy strategy, uint32 flags,
                     uint32 extend_by, Buffer *buffers, uint32 *extended_by)
{
    BlockNumber first = (BlockNumber)chain_test_nblocks;

    (void)bmr;
    (void)fork;
    (void)strategy;
    assert(flags == 0 && extend_by > 0 && extend_by <= 32);
    *extended_by = Min(extend_by, chain_test_extend_limit);
    chain_test_extend_calls++;
    for (uint32 i = 0; i < *extended_by; i++)
        buffers[i] = ReadBuffer(NULL, P_NEW);
    return first;
}

BlockNumber
BufferGetBlockNumber(Buffer buffer)
{
    assert(buffer > 0 && (size_t)buffer <= chain_test_nblocks);
    return (BlockNumber)(buffer - 1);
}
#endif

static Page
test_buffer_get_page(Buffer buffer)
{
    assert(buffer > 0 && (size_t)buffer <= chain_test_nblocks);
    return (Page)chain_test_pages[buffer - 1];
}

#if PG_VERSION_NUM >= 190000
void
LockBufferInternal(Buffer buffer, BufferLockMode mode)
{
    (void)buffer;
    (void)mode;
}

void
UnlockBuffer(Buffer buffer)
{
    (void)buffer;
}
#else
void
LockBuffer(Buffer buffer, int mode)
{
    (void)buffer;
    (void)mode;
}
#endif

void
UnlockReleaseBuffer(Buffer buffer)
{
    (void)buffer;
}

void
MarkBufferDirty(Buffer buffer)
{
    (void)buffer;
    assert(CritSectionCount > 0);
}

XLogRecPtr
log_newpage_buffer(Buffer buffer, bool page_std)
{
    (void)buffer;
    (void)page_std;
    assert(CritSectionCount > 0);
    chain_test_wal_images++;
    return InvalidXLogRecPtr;
}

static void
chain_test_reset(void)
{
    assert(CritSectionCount == 0);
    chain_test_nblocks = 1;
    chain_test_wal_images = 0;
#if PG_VERSION_NUM >= 160000
    chain_test_extend_calls = 0;
    chain_test_extend_limit = 32;
#endif
    chain_test_palloc_used = 0;
    memset(chain_test_pages, 0, sizeof(chain_test_pages));
    hnsw_init_disk_page((Page)chain_test_pages[0]);
}

static void
test_batched_data_page_publication(void)
{
#if PG_VERSION_NUM >= 160000
    const uint32 counts[] = {0, 1, 31, 32, 33, 65, 129};
    const uint32 limits[] = {1, 7, 32};
    char staged[BLCKSZ];

    for (size_t c = 0; c < sizeof(counts) / sizeof(counts[0]); c++)
        for (size_t l = 0; l < sizeof(limits) / sizeof(limits[0]); l++)
            for (unsigned skip = 0; skip <= 1; skip++)
            {
                HnswDiskPageBatch batch = {0};
                uint32 count = counts[c];
                uint32 limit = limits[l];

                chain_test_reset();
                chain_test_extend_limit = limit;
                for (uint32 block = 1; block <= count; block++)
                {
                    memset(staged, (int)(block % 251), sizeof(staged));
                    hnsw_publish_staged_data_page(TEST_OLD_REL, staged, skip != 0,
                                                  block, count, &batch);
                    assert(memcmp(chain_test_pages[block], staged, BLCKSZ) == 0);
                    assert(CritSectionCount == 0);
                }
                assert(batch.next == batch.count);
                assert(chain_test_nblocks == (size_t)count + 1);
                assert(chain_test_wal_images == (skip ? 0 : count));
                assert(chain_test_extend_calls == (count + limit - 1) / limit);
            }
#endif
}

static void
assert_source_data_page_chain(uint32_t expected_pages)
{
    BlockNumber block_num = 1; /* pgvector HNSW_HEAD_BLKNO */
    uint32_t visited = 0;

    while (BlockNumberIsValid(block_num))
    {
        PgvHnswPageOpaque *opaque;

        assert(block_num > 0 && (size_t)block_num < chain_test_nblocks);
        assert(visited < expected_pages);
        opaque = (PgvHnswPageOpaque *)PageGetSpecialPointer(
            (Page)chain_test_pages[block_num]);
        assert(opaque->page_id == PGV_HNSW_PAGE_ID);
        visited++;
        block_num = opaque->nextblkno;
    }

    assert(visited == expected_pages);
}

typedef struct Fixture
{
    int hnsw_fd;
    int tids_fd;
} Fixture;

static void
write_at(int fd, const void *data, size_t n, off_t offset)
{
    const char *p = data;
    size_t done = 0;

    while (done < n)
    {
        ssize_t written = pwrite(fd, p + done, n - done, offset + (off_t)done);
        assert(written > 0);
        done += (size_t)written;
    }
}

static void
fixture_close(Fixture *f)
{
    if (f->hnsw_fd >= 0)
        close(f->hnsw_fd);
    if (f->tids_fd >= 0)
        close(f->tids_fd);
    f->hnsw_fd = -1;
    f->tids_fd = -1;
}

static int
make_temp_fd(void)
{
    char path[] = "/tmp/pg-cuvs-hnsw-fixture-XXXXXX";
    int fd = mkstemp(path);

    assert(fd >= 0);
    assert(unlink(path) == 0);
    return fd;
}

static Fixture
fixture_create(bool hierarchical)
{
    Fixture f = {make_temp_fd(), make_temp_fd()};
    HnswlibHeader h;
    CuvsTidsHeader tids_hdr;
    uint8_t rows[2][28];
    uint64_t tids[2] = {
        cuvs_tid_encode(4, 1),
        cuvs_tid_encode(8, 3)
    };
    uint32_t no_upper = 0;
    uint32_t upper_size = 2 * sizeof(int);
    int upper_count = 1;
    int upper_link = 1;
    uint32_t upper_zero = 0;
    uint32_t crc;

    memset(&h, 0, sizeof(h));
    h.offsetLevel0 = 0;
    h.maxElements = 2;
    h.curElementCount = 2;
    h.sizeDataPerElement = sizeof(rows[0]);
    h.labelOffset = 20;
    h.offsetData = 12;
    /* The patched NONE serializer may retain maxlevel=1 while every stored
     * node and the entrypoint are actually at level zero. */
    h.maxlevel = 1;
    h.enterpointNode = 0;
    h.maxM = 1;
    h.maxM0 = 2;
    h.M = 1;
    h.mult = 1.0;
    h.efConstruction = 100;

    memset(rows, 0, sizeof(rows));
    for (int i = 0; i < 2; i++)
    {
        int link_count = 1;
        int links[2] = {1 - i, -1};
        float vec[2] = {(float)i + 0.25f, -(float)i - 0.5f};
        size_t label = (size_t)i;

        memcpy(rows[i] + h.offsetLevel0, &link_count, sizeof(link_count));
        memcpy(rows[i] + h.offsetLevel0 + sizeof(link_count), links, sizeof(links));
        memcpy(rows[i] + h.offsetData, vec, sizeof(vec));
        memcpy(rows[i] + h.labelOffset, &label, sizeof(label));
    }

    assert(write(f.hnsw_fd, &h, sizeof(h)) == (ssize_t)sizeof(h));
    assert(write(f.hnsw_fd, rows, sizeof(rows)) == (ssize_t)sizeof(rows));
    if (hierarchical)
    {
        assert(write(f.hnsw_fd, &upper_size, sizeof(upper_size)) ==
               (ssize_t)sizeof(upper_size));
        assert(write(f.hnsw_fd, &upper_count, sizeof(upper_count)) ==
               (ssize_t)sizeof(upper_count));
        assert(write(f.hnsw_fd, &upper_link, sizeof(upper_link)) ==
               (ssize_t)sizeof(upper_link));
        assert(write(f.hnsw_fd, &upper_zero, sizeof(upper_zero)) ==
               (ssize_t)sizeof(upper_zero));
    }
    else
    {
        assert(write(f.hnsw_fd, &no_upper, sizeof(no_upper)) ==
               (ssize_t)sizeof(no_upper));
        assert(write(f.hnsw_fd, &no_upper, sizeof(no_upper)) ==
               (ssize_t)sizeof(no_upper));
    }

    memset(&tids_hdr, 0, sizeof(tids_hdr));
    tids_hdr.magic = CUVS_TIDS_MAGIC;
    tids_hdr.version = CUVS_TIDS_VERSION;
    tids_hdr.n_vecs = 2;
    tids_hdr.dim = 2;
    tids_hdr.metric = CUVS_METRIC_COSINE;
    crc = cuvs_crc32(tids, sizeof(tids));
    tids_hdr.body_crc32 = crc;
    assert(write(f.tids_fd, &tids_hdr, sizeof(tids_hdr)) ==
           (ssize_t)sizeof(tids_hdr));
    assert(write(f.tids_fd, tids, sizeof(tids)) == (ssize_t)sizeof(tids));
    return f;
}

static bool
preflight(Fixture *f, uint64_t n, uint32_t dim, uint32_t metric,
          bool packed_nsw, HnswlibHeader *out)
{
    CuvsTidsHeader tids_hdr;
    char error[256] = {0};
    bool ok;

    ok = hnsw_file_preflight(f->hnsw_fd, f->tids_fd, n, dim, metric,
                             4, packed_nsw, 0, out, &tids_hdr,
                             NULL, NULL, NULL, error, sizeof(error));
    if (!ok)
        fprintf(stderr, "preflight rejected fixture: %s\n", error);
    return ok;
}

static void
test_valid_flat_and_original_labels(void)
{
    Fixture f = fixture_create(false);
    HnswlibHeader h;
    uint64_t tid = 0;
    char error[256] = {0};

    assert(preflight(&f, 2, 2, CUVS_METRIC_COSINE, true, &h));
    assert(h.curElementCount == 2);
    assert(h.maxlevel == 1);
    assert(hnsw_read_tid_for_label(f.tids_fd, 2, 1, &tid,
                                   error, sizeof(error)));
    assert(tid == cuvs_tid_encode(8, 3));
    fixture_close(&f);
}

/* 88M ACE import (87,555,327 x 768 fp32, M 32): the location spill's last
 * elem_blkno was 43,777,664, i.e. two pairs per page, plus the metapage. */
static void
test_index_estimate_matches_the_88m_layout(void)
{
    assert(cuvs_hnsw_estimate_index_bytes(87555327, 768, 4, 32) ==
           (UINT64_C(43777664) + 1) * BLCKSZ);
    assert(cuvs_hnsw_estimate_index_bytes(1, 768, 4, 32) == 2 * BLCKSZ);
    assert(cuvs_hnsw_estimate_index_bytes(0, 768, 4, 32) == 0);
    assert(cuvs_hnsw_estimate_index_bytes(10, 2000, 4, 32) == 21 * BLCKSZ);
    assert(cuvs_hnsw_estimate_index_bytes(10, 4000, 4, 32) == 0); /* element alone exceeds a page */
    printf("PASS index estimate matches the 88M layout\n");
    fflush(stdout);
}

static void
test_valid_hierarchy(void)
{
    Fixture f = fixture_create(true);

    /* Make this a real hierarchical fixture by putting node zero at level 1. */
    {
        uint32_t upper_size = 2 * sizeof(int);
        write_at(f.hnsw_fd, &upper_size, sizeof(upper_size),
                 HNSWLIB_HEADER_BYTES + 2 * 28);
    }
    assert(preflight(&f, 2, 2, CUVS_METRIC_COSINE, false, NULL));
    fixture_close(&f);
}

static void
test_disk_location_layout(void)
{
    HnswNodeLocation location;

    assert(hnsw_layout_location(0, 5, 0, true, 2, &location));
    assert(location.elem_blkno == 1 && location.elem_offno == 1);
    assert(hnsw_layout_location(1, 5, 0, true, 2, &location));
    assert(location.elem_blkno == 1 && location.elem_offno == 3);
    assert(hnsw_layout_location(2, 5, 0, true, 2, &location));
    assert(location.elem_blkno == 2 && location.elem_offno == 1);
    assert(hnsw_layout_location(2, 5, 3, false, 1, &location));
    assert(location.elem_blkno == 3 && location.elem_offno == 1 &&
           location.level == 3);
    assert(!hnsw_layout_location(0, 1, 1, true, 2, &location));
}

static void
test_empty_page_images(void)
{
    Page metapage = calloc(1, BLCKSZ);
    Page first_data_page = calloc(1, BLCKSZ);
    PgvHnswMeta *meta;
    PgvHnswPageOpaque *opaque;

    assert(metapage != NULL && first_data_page != NULL);
    assert(hnsw_init_empty_pages(metapage, first_data_page, 4, 32, 128));
    meta = (PgvHnswMeta *)PageGetContents(metapage);
    assert(meta->magicNumber == PGV_HNSW_MAGIC);
    assert(meta->version == PGV_HNSW_VERSION);
    assert(meta->dimensions == 4 && meta->m == 32 &&
           meta->efConstruction == 128);
    assert(meta->entryBlkno == InvalidBlockNumber);
    assert(meta->entryOffno == InvalidOffsetNumber && meta->entryLevel == -1);
    assert(meta->insertPage == 1);
    assert(((PageHeader)metapage)->pd_lower ==
           SizeOfPageHeaderData + sizeof(PgvHnswMeta));
    opaque = (PgvHnswPageOpaque *)PageGetSpecialPointer(metapage);
    assert(opaque->page_id == PGV_HNSW_PAGE_ID &&
           opaque->nextblkno == InvalidBlockNumber);
    opaque = (PgvHnswPageOpaque *)PageGetSpecialPointer(first_data_page);
    assert(opaque->page_id == PGV_HNSW_PAGE_ID &&
           opaque->nextblkno == InvalidBlockNumber && opaque->unused == 0);
    assert(((PageHeader)first_data_page)->pd_lower == SizeOfPageHeaderData);
    assert(!hnsw_init_empty_pages(metapage, first_data_page, 0, 32, 128));
    assert(!hnsw_init_empty_pages(metapage, first_data_page, 4, 32, 0));
    free(metapage);
    free(first_data_page);
}

static void
test_packed_page_geometry(void)
{
    const int dim = 16;
    const int m = 32;
    const int bytes_per_dim = 4;
    uint32_t pack_k;
    uint32_t page_count;
    uint64_t n_nodes;
    size_t esize = elem_tuple_size(dim, bytes_per_dim);
    size_t nsize = neigh_tuple_size(0, m);
    size_t reserved_pair_bytes = esize + nsize + 4 * PGV_ITEM_OVERHEAD;
    Page page;
    HnswNodeLocation location;
    float vector[16] = {0};

    assert(hnsw_compute_pack_k(dim, bytes_per_dim, m, &pack_k));
    assert(pack_k > 1);
    assert((uint64_t)pack_k * reserved_pair_bytes <= PGV_USABLE_BYTES);
    assert((uint64_t)(pack_k + 1) * reserved_pair_bytes > PGV_USABLE_BYTES);
    n_nodes = 2 * (uint64_t)pack_k + 1;
    page_count = 3;
    assert(hnsw_layout_location(n_nodes - 1, n_nodes, 0, true, pack_k,
                                &location));
    assert(location.elem_blkno == page_count && location.elem_offno == 1);

    page = calloc(1, BLCKSZ);
    assert(page != NULL);
    hnsw_init_disk_page(page);
    for (uint32_t slot = 0; slot < pack_k; slot++)
    {
        ElemDesc elem = {0};
        OffsetNumber elem_off = (OffsetNumber)(1 + 2 * slot);
        OffsetNumber neigh_off = (OffsetNumber)(elem_off + 1);

        elem.level = 0;
        elem.tid_encoded = cuvs_tid_encode((uint32_t)slot + 1, 1);
        elem.elem_blkno = 1;
        elem.elem_offno = elem_off;
        elem.neigh_blkno = 1;
        elem.neigh_offno = neigh_off;
        write_elem_pair(page, page, &elem, vector, dim, bytes_per_dim, m,
                        (size_t)n_nodes, hnsw_lookup_elem_array, &elem);
    }
    assert(PageGetMaxOffsetNumber(page) == (OffsetNumber)(2 * pack_k));
    assert(((PageHeader)page)->pd_lower ==
           SizeOfPageHeaderData + 2 * pack_k * sizeof(ItemIdData));
    assert(((PageHeader)page)->pd_upper >= ((PageHeader)page)->pd_lower);
    assert(((PageHeader)page)->pd_upper ==
           BLCKSZ - sizeof(PgvHnswPageOpaque) - pack_k * (esize + nsize));
    free(page);
}

static void
test_legacy_writer_page_chains(void)
{
    ElemDesc elems[5] = {{0}};
    float vectors[5][2] = {{0}};
    HnswNodeLocation location;

    /* The hierarchical/one-node-per-page writer must link actual page images. */
    for (size_t node = 0; node < 3; node++)
    {
        elems[node].level = 0;
        elems[node].tid_encoded = cuvs_tid_encode((uint32_t)node + 1, 1);
        elems[node].elem_blkno = (uint32_t)node + 1;
        elems[node].elem_offno = 1;
        elems[node].neigh_blkno = (uint32_t)node + 1;
        elems[node].neigh_offno = 2;
        vectors[node][0] = (float)node;
    }

    chain_test_reset();
    for (size_t node = 0; node < 3; node++)
        write_elem_page(TEST_OLD_REL, (uint32_t)node + 1, &elems[node], vectors[node],
                        2, 4, 1, 3, true, hnsw_lookup_elem_array, elems);
    assert_source_data_page_chain(3);

    /* Exercise the packed legacy writer across a final partial third page. */
    for (size_t node = 0; node < 5; node++)
    {
        assert(hnsw_layout_location(node, 5, 0, true, 2, &location));
        elems[node].level = 0;
        elems[node].tid_encoded = cuvs_tid_encode((uint32_t)node + 1, 1);
        elems[node].elem_blkno = location.elem_blkno;
        elems[node].elem_offno = location.elem_offno;
        elems[node].neigh_blkno = location.elem_blkno;
        elems[node].neigh_offno = (uint16_t)(location.elem_offno + 1);
        vectors[node][0] = (float)node;
    }

    chain_test_reset();
    write_elem_pages_packed(TEST_OLD_REL, elems, &vectors[0][0], 2, 4, 1, 5,
                            true, hnsw_lookup_elem_array, elems);
    assert_source_data_page_chain(3);
}

/* pgvector 0.8's names: its CPU build reports subphase 2. */
static char *
test_pgvector_phasename(int64 phasenum)
{
    return phasenum == 1 ? "pgvector initializing" :
           phasenum == 2 ? "loading tuples" : NULL;
}

/* pg_stat_progress_create_index shows "building index: <name>". */
static void
test_build_phase_names(void)
{
    assert(strcmp(cuvs_hnsw_build_phase_name(PROGRESS_CREATEIDX_SUBPHASE_INITIALIZE),
                  "initializing") == 0);
    assert(strcmp(cuvs_hnsw_build_phase_name(CUVS_HNSW_SUBPHASE_SPOOL),
                  "spooling heap rows") == 0);
    assert(strcmp(cuvs_hnsw_build_phase_name(CUVS_HNSW_SUBPHASE_DAEMON),
                  "building graph in the GPU daemon") == 0);
    assert(strcmp(cuvs_hnsw_build_phase_name(CUVS_HNSW_SUBPHASE_CHECK),
                  "checking graph files") == 0);
    assert(strcmp(cuvs_hnsw_build_phase_name(CUVS_HNSW_SUBPHASE_WRITE),
                  "writing index pages") == 0);
    assert(cuvs_hnsw_build_phase_name(0) == NULL);
    /* pgvector's subphase 2 is unassigned here. */
    assert(cuvs_hnsw_build_phase_name(2) == NULL);
    assert(cuvs_hnsw_build_phase_name(CUVS_HNSW_SUBPHASE_WRITE + 1) == NULL);
    assert(cuvs_hnsw_buildphasename(CUVS_HNSW_SUBPHASE_WRITE) ==
           (char *)cuvs_hnsw_build_phase_name(CUVS_HNSW_SUBPHASE_WRITE));
    /* A build handed to pgvector reports pgvector's subphases. */
    cuvs_hnsw_pgvector_phasename = NULL;
    assert(cuvs_hnsw_buildphasename(2) == NULL);
    cuvs_hnsw_pgvector_phasename = test_pgvector_phasename;
    assert(strcmp(cuvs_hnsw_buildphasename(2), "loading tuples") == 0);
    assert(strcmp(cuvs_hnsw_buildphasename(PROGRESS_CREATEIDX_SUBPHASE_INITIALIZE),
                  "initializing") == 0);
    assert(strcmp(cuvs_hnsw_buildphasename(CUVS_HNSW_SUBPHASE_WRITE),
                  "writing index pages") == 0);
    cuvs_hnsw_pgvector_phasename = NULL;
    printf("PASS build phase names\n");
    fflush(stdout);
}

static void
test_disk_writer_page_chain_case(bool hierarchical, uint16_t heap_m)
{
    Fixture f = fixture_create(hierarchical);
    struct BufFile table_file = {.fd = make_temp_fd()};
    HnswLocationTable locations;
    HnswlibHeader header;
    CuvsTidsHeader tids_header;
    char error[256] = {0};

    memset(&locations, 0, sizeof(locations));
    locations.file = &table_file;
    locations.n_nodes = 2;
    assert(hnsw_file_preflight(f.hnsw_fd, f.tids_fd, 2, 2,
                               CUVS_METRIC_COSINE, 4, !hierarchical, heap_m,
                               &header, &tids_header,
                               hnsw_location_table_append, &locations, NULL,
                               error, sizeof(error)));
    assert(locations.n_written == 2);

    int layout_m = heap_m ? heap_m : (int)header.M;
    chain_test_reset();
    test_progress_reset();
    hnsw_write_disk_pages(TEST_OLD_REL, f.hnsw_fd, f.tids_fd, &header, layout_m, 2, 2, 4,
                          1, true, heap_m != 0, &locations);
    assert(test_progress_updates[PROGRESS_CREATEIDX_SUBPHASE] == (heap_m != 0));
    assert_source_data_page_chain(1);
    Page page = (Page)chain_test_pages[1];
    assert(PageGetMaxOffsetNumber(page) == 4);
    if (hierarchical)
    {
        ItemId iid = PageGetItemId(page, 2);
        PgvHnswNeighHdr *tuple = (PgvHnswNeighHdr *)PageGetItem(page, iid);
        PgvItemPointer *neighbors = (PgvItemPointer *)((char *)tuple + sizeof(*tuple));

        assert(tuple->count == 3 * layout_m);
        assert(ItemPointerGetOffsetNumber((ItemPointer)&neighbors[0]) == 3);
        assert(ItemPointerGetOffsetNumber((ItemPointer)&neighbors[layout_m]) == 3);
        assert(!ItemPointerIsValid((ItemPointer)&neighbors[2 * layout_m]));
    }

    BufFileClose(&table_file);
    fixture_close(&f);
}

static void
test_disk_writer_page_chain(void)
{
    test_disk_writer_page_chain_case(true, 0);
    test_disk_writer_page_chain_case(false, 0);
    test_disk_writer_page_chain_case(true, 24);
}

static void
test_hierarchical_preflight_packs_locations(void)
{
    Fixture f = fixture_create(true);
    struct BufFile table_file = {.fd = make_temp_fd()};
    HnswLocationTable locations = {0};
    HnswlibHeader header;
    CuvsTidsHeader tids_header;
    HnswNodeLocation first;
    HnswNodeLocation second;
    char error[256] = {0};

    locations.file = &table_file;
    locations.n_nodes = 2;
    assert(hnsw_file_preflight(f.hnsw_fd, f.tids_fd, 2, 2,
                               CUVS_METRIC_COSINE, 4, false, 0,
                               &header, &tids_header,
                               hnsw_location_table_append, &locations, NULL,
                               error, sizeof(error)));
    assert(hnsw_location_table_rewind(&locations, 2));
    assert(hnsw_location_table_lookup(&locations, 0, &first));
    assert(hnsw_location_table_lookup(&locations, 1, &second));
    assert(first.elem_blkno == 1 && first.elem_offno == 1 && first.level == 1);
    assert(second.elem_blkno == 1 && second.elem_offno == 3 && second.level == 0);
    BufFileClose(&table_file);
    fixture_close(&f);
}

static void
test_hierarchical_packing_cursor_bounds(void)
{
    HnswPackingCursor cursor = {0};
    HnswNodeLocation location;

    assert(!hnsw_pack_location_next(&cursor, 1, 3, 0, 898, 4, 32, &location));
    assert(cursor.next_node == 0 && cursor.block == 0);
    assert(!hnsw_pack_location_next(&cursor, 0, 3, 0, 0, 4, 32, &location));
    assert(!hnsw_pack_location_next(&cursor, 0, 3, 0, 898, 3, 32, &location));
    assert(!hnsw_pack_location_next(&cursor, 0, 3, 256, 898, 4, 32, &location));
    assert(!hnsw_pack_location_next(&cursor, 0, 3, 0, INT16_MAX, 4, 32, &location));
    /* At D898/M32, two conservative reservations exactly fill 8160 bytes. */
    assert(hnsw_pack_location_next(&cursor, 0, 3, 0, 898, 4, 32, &location));
    assert(location.elem_blkno == 1 && location.elem_offno == 1);
    assert(hnsw_pack_location_next(&cursor, 1, 3, 0, 898, 4, 32, &location));
    assert(location.elem_blkno == 1 && location.elem_offno == 3);
    assert(cursor.remaining == 0);
    assert(hnsw_pack_location_next(&cursor, 2, 3, 0, 898, 4, 32, &location));
    assert(location.elem_blkno == 2 && location.elem_offno == 1);
    assert(!hnsw_pack_location_next(&cursor, 3, 3, 0, 898, 4, 32, &location));
    cursor = (HnswPackingCursor){.block = InvalidBlockNumber - 1};
    assert(!hnsw_pack_location_next(&cursor, 0, 1, 0, 898, 4, 32, &location));
}

/* a pair too large for one page keeps the element and puts its neighbor tuple first on the next page, pgvector's build
 * rule (hnswbuild.c); each tuple must still fit a page by itself. */
static void
test_packing_cursor_splits_large_pairs(void)
{
    HnswPackingCursor cursor = {0};
    HnswNodeLocation location;

    /* D2000/fp32/M32: even a level-0 pair exceeds a page. */
    assert(hnsw_pack_location_next(&cursor, 0, 3, 0, 2000, 4, 32, &location));
    assert(location.elem_blkno == 1 && location.elem_offno == 1 &&
           location.reserved == HNSW_LOCATION_SPLIT);
    assert(hnsw_location_neigh_blkno(&location) == 2 &&
           hnsw_location_neigh_offno(&location) == 1);
    assert(hnsw_pack_location_next(&cursor, 1, 3, 0, 2000, 4, 32, &location));
    assert(location.elem_blkno == 3 && location.elem_offno == 1);
    assert(hnsw_pack_location_next(&cursor, 2, 3, 0, 2000, 4, 32, &location));
    assert(location.elem_blkno == 5 && cursor.block == 6);

    /* D1900: a level-0 pair fits one page, a level-1 pair does not. */
    cursor = (HnswPackingCursor){0};
    assert(hnsw_pack_location_next(&cursor, 0, 3, 0, 1900, 4, 32, &location));
    assert(location.reserved == 0 && hnsw_location_neigh_blkno(&location) == 1 &&
           hnsw_location_neigh_offno(&location) == 2);
    assert(hnsw_pack_location_next(&cursor, 1, 3, 1, 1900, 4, 32, &location));
    assert(location.elem_blkno == 2 && location.elem_offno == 1 &&
           location.reserved == HNSW_LOCATION_SPLIT &&
           hnsw_location_neigh_blkno(&location) == 3);
    /* An element tuple larger than a page is refused. */
    assert(!hnsw_pack_location_next(&cursor, 2, 3, 0, 2100, 4, 32, &location));
}

/* the CAGRA-source writer puts a split pair's neighbor tuple first on the next page and keeps the chain contiguous. */
static void
test_packed_writer_split_pairs(void)
{
    enum { N = 3, D = 2000 };
    static float vectors[N][D];
    ElemDesc elems[N] = {{0}};
    HnswPackingCursor cursor = {0};
    HnswNodeLocation location;

    for (size_t node = 0; node < N; node++)
    {
        assert(hnsw_pack_location_next(&cursor, node, N, 0, D, 4, 32, &location));
        elems[node].level = 0;
        elems[node].tid_encoded = cuvs_tid_encode((uint32_t)node + 1, 1);
        elems[node].elem_blkno = location.elem_blkno;
        elems[node].elem_offno = location.elem_offno;
        elems[node].neigh_blkno = hnsw_location_neigh_blkno(&location);
        elems[node].neigh_offno = hnsw_location_neigh_offno(&location);
        vectors[node][0] = (float)node;
    }
    assert(elems[0].neigh_blkno == 2 && elems[2].neigh_blkno == 6);

    chain_test_reset();
    write_elem_pages_packed(TEST_OLD_REL, elems, &vectors[0][0], D, 4, 32, N,
                            true, hnsw_lookup_elem_array, elems);
    assert_source_data_page_chain(6);
    for (uint32_t block = 1; block <= 6; block++)
        assert(PageGetMaxOffsetNumber((Page)chain_test_pages[block]) == 1);
}

static uint32_t
test_pointer_block(const PgvItemPointer *pointer)
{
    return ((uint32_t)pointer->ip_blkid.bi_hi << 16) | pointer->ip_blkid.bi_lo;
}

/* Exercise native files -> production preflight/location table -> staged
 * metapage/page writer. Compare every tuple against the same row-local
 * consumer rendered with the original one-pair layout, translating only
 * physical pointers. Reversed labels and duplicate ordered edges are kept. */
static void
test_hierarchical_native_packing_case(int dim, int bytes_per_dim, int m)
{
    enum { N = 7 };
    const int levels[N] = {0, 2, 0, 1, 0, 0, 0};
    Fixture f = {make_temp_fd(), make_temp_fd()};
    struct BufFile table_file = {.fd = make_temp_fd()};
    HnswLocationTable table = {.file = &table_file, .n_nodes = N};
    HnswlibHeader header = {0};
    HnswlibHeader parsed;
    CuvsTidsHeader tids_header = {0};
    CuvsTidsHeader parsed_tids;
    CuvsHnswPolicy policy = {0};
    HnswNodeLocation locations[N];
    ElemDesc reference_locations[N] = {{0}};
    uint64_t tids[N];
    size_t row_bytes = (size_t)(1 + 2 * m) * sizeof(int)
        + (size_t)dim * sizeof(float) + sizeof(size_t);
    char *raw_row = calloc(1, row_bytes);
    char error[256] = {0};
    char *packed;
    uint32_t n_pages;
    HnswDiskRow row;
    uint64_t upper_cursor;

    assert(raw_row != NULL);
    header.maxElements = header.curElementCount = N;
    header.sizeDataPerElement = row_bytes;
    header.offsetData = (size_t)(1 + 2 * m) * sizeof(int);
    header.labelOffset = header.offsetData + (size_t)dim * sizeof(float);
    header.maxlevel = 2;
    header.enterpointNode = 1;
    header.maxM = header.M = (size_t)m;
    header.maxM0 = (size_t)(2 * m);
    header.mult = 1.0;
    header.efConstruction = 200;
    assert(write(f.hnsw_fd, &header, sizeof(header)) == sizeof(header));
    for (int node = 0; node < N; node++)
    {
        int count = 3;
        int links[3] = {N - 1, N - 1, 0};
        size_t label = (size_t)(N - 1 - node);
        memset(raw_row, 0, row_bytes);
        memcpy(raw_row, &count, sizeof(count));
        memcpy(raw_row + sizeof(count), links, sizeof(links));
        for (int d = 0; d < dim; d++)
        {
            float value = (float)(node * 16 + d) / 32.0f;
            memcpy(raw_row + header.offsetData + (size_t)d * sizeof(float),
                   &value, sizeof(value));
        }
        memcpy(raw_row + header.labelOffset, &label, sizeof(label));
        assert(write(f.hnsw_fd, raw_row, row_bytes) == (ssize_t)row_bytes);
        tids[node] = cuvs_tid_encode((uint32_t)(100 + node), (uint16_t)(node + 1));
        reference_locations[node].elem_blkno = (uint32_t)node + 1;
        reference_locations[node].elem_offno = 1;
    }
    free(raw_row);
    for (int node = 0; node < N; node++)
    {
        uint32_t bytes = (uint32_t)(levels[node] * (m + 1) * sizeof(int));
        int *links = calloc((size_t)(m + 1), sizeof(int));
        assert(links != NULL);
        links[0] = 2;
        links[1] = links[2] = 1;
        assert(write(f.hnsw_fd, &bytes, sizeof(bytes)) == sizeof(bytes));
        for (int level = 0; level < levels[node]; level++)
            assert(write(f.hnsw_fd, links, (size_t)(m + 1) * sizeof(int)) ==
                   (ssize_t)((m + 1) * sizeof(int)));
        free(links);
    }
    tids_header.magic = CUVS_TIDS_MAGIC;
    tids_header.version = CUVS_TIDS_VERSION;
    tids_header.n_vecs = N;
    tids_header.dim = (uint32_t)dim;
    tids_header.metric = CUVS_METRIC_L2;
    tids_header.body_crc32 = cuvs_crc32(tids, sizeof(tids));
    assert(write(f.tids_fd, &tids_header, sizeof(tids_header)) == sizeof(tids_header));
    assert(write(f.tids_fd, tids, sizeof(tids)) == sizeof(tids));
    assert(hnsw_file_preflight(f.hnsw_fd, f.tids_fd, N, (uint32_t)dim,
                               CUVS_METRIC_L2, bytes_per_dim, false, 0,
                               &parsed, &parsed_tids, hnsw_location_table_append,
                               &table, NULL, error, sizeof(error)));
    assert(hnsw_location_table_rewind(&table, N));
    for (int node = 0; node < N; node++)
        assert(hnsw_location_table_lookup(&table, (uint32_t)node, &locations[node]));
    n_pages = hnsw_location_neigh_blkno(&locations[N - 1]);
    assert(n_pages > 0 && n_pages <= 2 * N);
    /* The pre-build estimate packs every node as level 0: never above the
     * real layout, and equal where upper levels still fit two per page. */
    assert(cuvs_hnsw_estimate_index_bytes(N, dim, bytes_per_dim, m) <=
           (uint64_t)(n_pages + 1) * BLCKSZ);
    if (dim == 768 && bytes_per_dim == 4 && m == 32)
        assert(cuvs_hnsw_estimate_index_bytes(N, dim, bytes_per_dim, m) ==
               (uint64_t)(n_pages + 1) * BLCKSZ);
    policy.magic = CUVS_HNSW_POLICY_MAGIC;
    policy.version = CUVS_HNSW_POLICY_VERSION;
    policy.bytes = sizeof(policy);
    policy.route = CUVS_HNSW_ROUTE_TINY;
    policy.internal_builder = 1;
    policy.requested_ef = 64;
    policy.guard_passed = 1;
    chain_test_reset();
    chain_test_nblocks = 0;
    hnsw_write_disk_metapage(TEST_OLD_REL, &parsed, (uint16_t)parsed.M, (uint32_t)dim, n_pages,
                             false, &table, &policy, NULL, NULL, NULL);
    test_progress_reset();
    test_progress_record = true;
    hnsw_write_disk_pages(TEST_OLD_REL, f.hnsw_fd, f.tids_fd, &parsed, (int)parsed.M, N,
                          (uint32_t)dim, bytes_per_dim, n_pages, false, true, &table);
    test_progress_record = false;
    /* One write phase; total nodes; done starts at 0, then rises once per
     * published data page and ends at the node count. */
    assert(test_progress_updates[PROGRESS_CREATEIDX_SUBPHASE] == 1);
    assert(test_progress_last[PROGRESS_CREATEIDX_SUBPHASE] == CUVS_HNSW_SUBPHASE_WRITE);
    assert(test_progress_updates[PROGRESS_CREATEIDX_TUPLES_TOTAL] == 1);
    assert(test_progress_last[PROGRESS_CREATEIDX_TUPLES_TOTAL] == N);
    assert(test_progress_updates[PROGRESS_CREATEIDX_TUPLES_DONE] == n_pages + 1);
    assert(test_progress_last[PROGRESS_CREATEIDX_TUPLES_DONE] == N);
    for (uint32_t block = 0, complete = 0; block <= (uint32_t)n_pages; block++)
    {
        while (complete < N && hnsw_location_neigh_blkno(&locations[complete]) <= block)
            complete++;
        assert(test_progress_done[block] == (int64)complete);
    }

    assert(chain_test_wal_images == n_pages + 1);
    assert(CritSectionCount == 0);
    assert_source_data_page_chain(n_pages);
    if (dim == 1900)
    {
        /* The level-2 neighbor tuple spills onto the next page. The legacy
         * reference writer below can render only unsplit pairs. */
        assert(hnsw_location_neigh_blkno(&locations[1]) > locations[1].elem_blkno);
        BufFileClose(&table_file);
        fixture_close(&f);
        return;
    }
    {
        PgvHnswMeta *meta = (PgvHnswMeta *)PageGetContents(chain_test_pages[0]);
        assert(meta->entryBlkno == locations[1].elem_blkno &&
               meta->entryOffno == locations[1].elem_offno && meta->entryLevel == 2);
        assert(meta->insertPage == n_pages);
        assert(memcmp((char *)meta + sizeof(*meta), &policy, sizeof(policy)) == 0);
        if (dim == 768 && bytes_per_dim == 4 && m == 32)
            assert(n_pages == 4 && meta->entryOffno == 3);
    }
    packed = malloc(chain_test_nblocks * BLCKSZ);
    assert(packed != NULL);
    memcpy(packed, chain_test_pages, chain_test_nblocks * BLCKSZ);
    if (getenv("HNSW_PACKING_FIXTURE_OUTPUT") != NULL && (m == 32 || m == 4))
    {
        char directory[1024];
        char path[1100];
        const int fds[2] = {f.hnsw_fd, f.tids_fd};
        const char *names[2] = {"native.bin", "tids.bin"};
        FILE *out;
        unsigned char buffer[65536];

        assert(snprintf(directory, sizeof(directory), "%s/d%d-b%d-m%d",
                        getenv("HNSW_PACKING_FIXTURE_OUTPUT"), dim,
                        bytes_per_dim, m) < (int)sizeof(directory));
        assert(mkdir(directory, 0700) == 0);
        for (int input = 0; input < 2; input++)
        {
            off_t offset = 0;
            ssize_t bytes;
            snprintf(path, sizeof(path), "%s/%s", directory, names[input]);
            out = fopen(path, "wbx");
            assert(out != NULL);
            while ((bytes = pread(fds[input], buffer, sizeof(buffer), offset)) > 0)
            {
                assert(fwrite(buffer, 1, (size_t)bytes, out) == (size_t)bytes);
                offset += bytes;
            }
            assert(bytes == 0 && fclose(out) == 0);
        }
        snprintf(path, sizeof(path), "%s/pgindex", directory);
        out = fopen(path, "wbx");
        assert(out != NULL && fwrite(packed, BLCKSZ, n_pages + 1, out) == n_pages + 1);
        assert(fclose(out) == 0);
    }

    chain_test_reset();
    hnsw_disk_row_init(&row, &parsed, (uint32_t)dim);
    upper_cursor = HNSWLIB_HEADER_BYTES + N * parsed.sizeDataPerElement;
    for (int node = 0; node < N; node++)
    {
        hnsw_read_disk_row(f.hnsw_fd, f.tids_fd, &parsed, N, (uint32_t)dim,
                           (uint64_t)node, &upper_cursor, &table, &row);
        row.elem.elem_blkno = row.elem.neigh_blkno = (uint32_t)node + 1;
        row.elem.elem_offno = 1;
        row.elem.neigh_offno = 2;
        write_elem_page(TEST_OLD_REL, (uint32_t)node + 1, &row.elem, row.vector,
                        dim, bytes_per_dim, m, N, true,
                        hnsw_lookup_elem_array, reference_locations);
    }
    for (int node = 0; node < N; node++)
    {
        Page old_page = chain_test_pages[node + 1];
        Page new_page = packed + (size_t)locations[node].elem_blkno * BLCKSZ;
        char *old_element = PageGetItem(old_page, PageGetItemId(old_page, 1));
        char *new_element = PageGetItem(new_page, PageGetItemId(new_page, locations[node].elem_offno));
        char *old_neighbors = PageGetItem(old_page, PageGetItemId(old_page, 2));
        char *new_neighbors = PageGetItem(new_page, PageGetItemId(new_page, locations[node].elem_offno + 1));
        size_t esize = elem_tuple_size(dim, bytes_per_dim);
        int slots = (levels[node] + 2) * m;
        PgvItemPointer *op = (PgvItemPointer *)(old_neighbors + sizeof(PgvHnswNeighHdr));
        PgvItemPointer *np = (PgvItemPointer *)(new_neighbors + sizeof(PgvHnswNeighHdr));
        PgvHnswElemHdr *elem = (PgvHnswElemHdr *)new_element;
        assert(memcmp(old_element, new_element, 64) == 0);
        assert(memcmp(old_element + 70, new_element + 70, esize - 70) == 0);
        assert(test_pointer_block(&elem->heaptids[0]) == (uint32_t)(100 + N - 1 - node));
        assert(elem->heaptids[0].ip_posid == N - node);
        assert(test_pointer_block(&elem->neighbortid) == locations[node].elem_blkno);
        assert(elem->neighbortid.ip_posid == locations[node].elem_offno + 1);
        assert(memcmp(old_neighbors, new_neighbors, sizeof(PgvHnswNeighHdr)) == 0);
        for (int slot = 0; slot < slots; slot++)
        {
            if (op[slot].ip_posid == 0)
                assert(memcmp(&op[slot], &np[slot], sizeof(*op)) == 0);
            else
            {
                uint32_t target = test_pointer_block(&op[slot]) - 1;
                assert(target < N);
                assert(test_pointer_block(&np[slot]) == locations[target].elem_blkno);
                assert(np[slot].ip_posid == locations[target].elem_offno);
            }
        }
    }
    free(packed);
    BufFileClose(&table_file);
    fixture_close(&f);
}

static void
test_hierarchical_native_packing_shapes(void)
{
    test_hierarchical_native_packing_case(768, 4, 32);
    test_hierarchical_native_packing_case(1536, 4, 32);
    test_hierarchical_native_packing_case(1900, 4, 32);
    test_hierarchical_native_packing_case(768, 2, 32);
    test_hierarchical_native_packing_case(1536, 2, 32);
    test_hierarchical_native_packing_case(3072, 2, 32);
    test_hierarchical_native_packing_case(768, 2, 4);
    test_hierarchical_native_packing_case(8, 4, 2);
    test_hierarchical_native_packing_case(16, 4, 64);
}

static void
test_pgvector_page_version_range(void)
{
    assert(hnsw_pgvector_version_supported("0.5.0"));
    assert(hnsw_pgvector_version_supported("0.8.7"));
    assert(hnsw_pgvector_version_supported("1.0.0"));
    assert(hnsw_pgvector_version_supported("1.0.3"));
    assert(!hnsw_pgvector_version_supported("0.4.9"));
    assert(!hnsw_pgvector_version_supported("0.9.0"));
    assert(!hnsw_pgvector_version_supported("1.1.0"));
    assert(!hnsw_pgvector_version_supported("2.0.0"));
    assert(!hnsw_pgvector_version_supported("unknown"));
}

static void
test_buffered_location_table_contract(void)
{
    struct BufFile file = {.fd = make_temp_fd()};
    HnswLocationTable table;
    HnswNodeLocation first = {1, 1, 0, 0};
    HnswNodeLocation second = {2, 3, 1, 0};
    HnswNodeLocation got;
    struct stat backing_stat;
    char error[128] = {0};

    memset(&table, 0, sizeof(table));
    table.file = &file;
    table.n_nodes = 2;
    assert(hnsw_location_table_append(&table, 0, &first,
                                      error, sizeof(error)));
    assert(hnsw_location_table_append(&table, 1, &second,
                                      error, sizeof(error)));
    /* Buffered writes are logically present while the backing fd is empty. */
    assert(fstat(file.fd, &backing_stat) == 0 && backing_stat.st_size == 0);
    assert(hnsw_location_table_rewind(&table, 2));
    assert(!hnsw_location_table_rewind(&table, 3));
    assert(hnsw_location_table_lookup(&table, 1, &got));
    assert(got.elem_blkno == second.elem_blkno &&
           got.elem_offno == second.elem_offno && got.level == second.level);
    file.logical_size -= sizeof(second);
    assert(!hnsw_location_table_rewind(&table, 2));
    BufFileClose(&file);
}

static void
test_location_readback_interrupt(void)
{
    struct BufFile *file = calloc(1, sizeof(*file));
    HnswLocationTable table = {0};
    HnswNodeLocation record = {1, 1, 0, 0};
    char error[128] = {0};

    assert(file != NULL);
    file->fd = make_temp_fd();
    table.file = file;
    table.n_nodes = HNSW_LOCATION_ROWS_PER_PAGE * 2 + 1;
    for (uint64_t node = 0; node < table.n_nodes; node++)
        assert(hnsw_location_table_append(&table, node, &record,
                                          error, sizeof(error)));
    test_readback_reads = 0;
    test_readback_cancel_enabled = true;
    if (setjmp(test_interrupt_jump) == 0)
    {
        (void)hnsw_location_table_rewind(&table, table.n_nodes);
        assert(!"location readback did not service cancellation between chunks");
    }
    test_readback_cancel_enabled = false;
    assert(test_readback_reads == 1);
    BufFileClose(file);
    free(file);
}

/* Independent row oracle: location addresses repeat every two nodes, while
 * levels vary independently.  Full lookups must retain the authoritative
 * level even after they replace the borrowed legacy cache template. */
static HnswNodeLocation
address_oracle(uint32_t node, bool irregular)
{
    HnswNodeLocation location;

    location.elem_blkno = 1 + node / 2 + (irregular && node >= 1000 ? 1 : 0);
    location.elem_offno = (uint16_t)(1 + 2 * (node % 2));
    location.level = (uint8_t)(node % 37 == 0 ? 2 : node % 13 == 0 ? 1 : 0);
    location.reserved = 0;
    return location;
}

static void
test_address_formula_independent_of_levels(bool irregular)
{
    struct BufFile file = {.fd = make_temp_fd()};
    HnswLocationTable table = {0};
    const uint32_t probes[] = {0, 1024, 2048, 3072, 4096, 5120, 38, 1, 4097, 1024};
    char error[128] = {0};

    table.file = &file;
    table.n_nodes = HNSW_LOCATION_ROWS_PER_PAGE * 5 + 7;
    for (uint32_t node = 0; node < table.n_nodes; node++)
    {
        HnswNodeLocation expected = address_oracle(node, irregular);
        assert(hnsw_location_table_append(&table, node, &expected,
                                          error, sizeof(error)));
    }
    assert(hnsw_location_table_rewind(&table, table.n_nodes));
    assert(!table.formula_ready); /* variable levels never synthesize a level */
    assert(table.address_ready == !irregular);
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++)
    {
        HnswNodeLocation actual, expected = address_oracle(probes[i], irregular);
        assert(hnsw_location_table_lookup(&table, probes[i], &actual));
        assert(memcmp(&actual, &expected, sizeof(actual)) == 0);
    }
    /* Full lookups above can overwrite cache[0]; the address template must
     * survive, without any address lookup returning a fabricated level. */
    test_readback_reads = 0;
    test_readback_cancel_enabled = true;
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++)
    {
        HnswNodeAddress actual;
        HnswNodeLocation expected = address_oracle(probes[i], irregular);
        assert(hnsw_location_table_address_lookup(&table, probes[i], &actual));
        assert(actual.elem_blkno == expected.elem_blkno &&
               actual.elem_offno == expected.elem_offno);
    }
    test_readback_cancel_enabled = false;
    if (irregular)
        assert(test_readback_reads > 0);
    else
        assert(test_readback_reads == 0 && table.address_ready);
    assert(sizeof(table.address_template) <= BLCKSZ);
    BufFileClose(&file);
}

static void
test_address_readback_rejects_changed_and_short_file(void)
{
    struct BufFile file = {.fd = make_temp_fd()};
    HnswLocationTable table = {0};
    HnswNodeAddress actual;
    char error[128] = {0};

    table.file = &file;
    table.n_nodes = HNSW_LOCATION_ROWS_PER_PAGE + 1;
    for (uint32_t node = 0; node < table.n_nodes; node++)
    {
        HnswNodeLocation expected = address_oracle(node, false);
        assert(hnsw_location_table_append(&table, node, &expected,
                                          error, sizeof(error)));
    }
    /* Change a stored address after append; full readback is authoritative. */
    HnswNodeLocation changed = address_oracle(HNSW_LOCATION_ROWS_PER_PAGE, false);
    changed.elem_blkno++;
    memcpy(file.logical_bytes + HNSW_LOCATION_ROWS_PER_PAGE * sizeof(changed),
           &changed, sizeof(changed));
    assert(hnsw_location_table_rewind(&table, table.n_nodes));
    assert(!table.address_ready);
    assert(hnsw_location_table_address_lookup(&table, HNSW_LOCATION_ROWS_PER_PAGE,
                                               &actual));
    assert(actual.elem_blkno == changed.elem_blkno &&
           actual.elem_offno == changed.elem_offno);
    file.logical_size -= sizeof(changed);
    assert(!hnsw_location_table_rewind(&table, table.n_nodes));
    assert(!table.address_ready);
    BufFileClose(&file);
}

static void
test_address_single_page_and_out_of_range(void)
{
    struct BufFile file = {.fd = make_temp_fd()};
    HnswLocationTable table = {0};
    HnswNodeAddress actual;
    HnswNodeLocation first = {1, 1, 2, 0}, second = {1, 3, 0, 0};
    char error[128] = {0};
    pid_t child;
    int status;

    table.file = &file;
    table.n_nodes = 2;
    assert(hnsw_location_table_append(&table, 0, &first, error, sizeof(error)));
    assert(hnsw_location_table_append(&table, 1, &second, error, sizeof(error)));
    /* Before complete readback no address is predicted. */
    assert(!table.address_ready);
    /* Even a stale ready flag cannot bypass the verified-row guard. */
    table.address_ready = true;
    table.address_verified_rows = 0;
    test_readback_reads = 0;
    test_readback_cancel_enabled = true;
    assert(hnsw_location_table_address_lookup(&table, 1, &actual));
    test_readback_cancel_enabled = false;
    assert(test_readback_reads > 0 && actual.elem_blkno == 1 &&
           actual.elem_offno == 3);
    table.address_ready = false;
    assert(hnsw_location_table_rewind(&table, 2));
    assert(table.address_ready && table.address_period == 0);
    assert(hnsw_location_table_address_lookup(&table, 1, &actual));
    assert(actual.elem_blkno == 1 && actual.elem_offno == 3);
    child = fork();
    assert(child >= 0);
    if (child == 0)
    {
        assert(freopen("/dev/null", "w", stderr) != NULL);
        (void)hnsw_location_table_address_lookup(&table, 2, &actual);
        _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    BufFileClose(&file);
}

static void
test_disk_location_table_roundtrip(void)
{
    Fixture f = fixture_create(false);
    struct BufFile fake_file = {.fd = make_temp_fd()};
    HnswLocationTable table;
    HnswlibHeader hnsw_hdr;
    CuvsTidsHeader tids_hdr;
    HnswNodeLocation location;
    uint32_t pack_k;
    char error[256] = {0};

    memset(&table, 0, sizeof(table));
    table.file = &fake_file;
    table.n_nodes = 2;
    assert(hnsw_file_preflight(f.hnsw_fd, f.tids_fd, 2, 2,
                               CUVS_METRIC_COSINE, 4, true, 0,
                               &hnsw_hdr, &tids_hdr,
                               hnsw_location_table_append, &table, NULL,
                               error, sizeof(error)));
    assert(table.n_written == 2);
    assert(hnsw_compute_pack_k(2, 4, 1, &pack_k));
    assert(hnsw_location_table_lookup(&table, 0, &location));
    assert(location.elem_blkno == 1 && location.elem_offno == 1 &&
           location.level == 0);
    assert(hnsw_location_table_lookup(&table, 1, &location));
    assert(location.elem_blkno == 1 && location.elem_offno == 3 &&
           location.level == 0);
    assert(pack_k > 1);
    fixture_close(&f);
    BufFileClose(&fake_file);

    memset(&fake_file, 0, sizeof(fake_file));
    fake_file.fd = make_temp_fd();
    memset(&table, 0, sizeof(table));
    table.file = &fake_file;
    table.n_nodes = HNSW_LOCATION_ROWS_PER_PAGE + 1;
    for (uint64_t node = 0; node < table.n_nodes; node++)
    {
        HnswNodeLocation record = {
            .elem_blkno = (uint32_t)node + 1,
            .elem_offno = 1,
            .level = (uint8_t)(node % 4),
            .reserved = 0
        };
        assert(hnsw_location_table_append(&table, node, &record,
                                          error, sizeof(error)));
    }
    assert(hnsw_location_table_lookup(&table,
                                      HNSW_LOCATION_ROWS_PER_PAGE - 1,
                                      &location));
    assert(location.elem_blkno == HNSW_LOCATION_ROWS_PER_PAGE);
    assert(hnsw_location_table_lookup(&table, HNSW_LOCATION_ROWS_PER_PAGE,
                                      &location));
    assert(location.elem_blkno == HNSW_LOCATION_ROWS_PER_PAGE + 1);
    BufFileClose(&fake_file);
}

static void
test_rejects_count_dimension_metric_and_version_mismatch(void)
{
    Fixture f = fixture_create(false);
    CuvsTidsHeader tids_hdr;

    assert(!preflight(&f, 3, 2, CUVS_METRIC_COSINE, true, NULL));
    assert(!preflight(&f, 2, 3, CUVS_METRIC_COSINE, true, NULL));
    assert(!preflight(&f, 2, 2, CUVS_METRIC_L2, true, NULL));
    assert(pread(f.tids_fd, &tids_hdr, sizeof(tids_hdr), 0) ==
           (ssize_t)sizeof(tids_hdr));
    tids_hdr.version++;
    write_at(f.tids_fd, &tids_hdr, sizeof(tids_hdr), 0);
    assert(!preflight(&f, 2, 2, CUVS_METRIC_COSINE, true, NULL));
    fixture_close(&f);
}

static void
test_rejects_bad_crc_and_truncated_inputs(void)
{
    Fixture f = fixture_create(false);
    uint64_t tid = 0;

    tid = cuvs_tid_encode(2, 2);
    write_at(f.tids_fd, &tid, sizeof(tid), sizeof(CuvsTidsHeader));
    assert(!preflight(&f, 2, 2, CUVS_METRIC_COSINE, true, NULL));
    fixture_close(&f);

    f = fixture_create(false);
    assert(ftruncate(f.hnsw_fd, HNSWLIB_HEADER_BYTES + 4) == 0);
    assert(!preflight(&f, 2, 2, CUVS_METRIC_COSINE, true, NULL));
    fixture_close(&f);
}

static void
test_rejects_invalid_heap_tid_offset_and_tids_size(void)
{
    Fixture f = fixture_create(false);
    CuvsTidsHeader tids_hdr;
    uint64_t tids[2] = {
        cuvs_tid_encode(4, MaxOffsetNumber + 1),
        cuvs_tid_encode(8, 3)
    };

    assert(pread(f.tids_fd, &tids_hdr, sizeof(tids_hdr), 0) ==
           (ssize_t)sizeof(tids_hdr));
    tids_hdr.body_crc32 = cuvs_crc32(tids, sizeof(tids));
    write_at(f.tids_fd, &tids_hdr, sizeof(tids_hdr), 0);
    write_at(f.tids_fd, tids, sizeof(tids), sizeof(tids_hdr));
    assert(!preflight(&f, 2, 2, CUVS_METRIC_COSINE, true, NULL));
    fixture_close(&f);

    f = fixture_create(false);
    assert(ftruncate(f.tids_fd, sizeof(tids_hdr) + sizeof(uint64_t)) == 0);
    assert(!preflight(&f, 2, 2, CUVS_METRIC_COSINE, true, NULL));
    fixture_close(&f);
}

static void
test_rejects_invalid_offsets_labels_and_links(void)
{
    Fixture f = fixture_create(false);
    HnswlibHeader h;
    size_t bad_label = 9;
    int bad_link = 9;

    assert(pread(f.hnsw_fd, &h, sizeof(h), 0) == (ssize_t)sizeof(h));
    h.offsetData = SIZE_MAX - 4;
    write_at(f.hnsw_fd, &h, sizeof(h), 0);
    assert(!preflight(&f, 2, 2, CUVS_METRIC_COSINE, true, NULL));
    fixture_close(&f);

    f = fixture_create(false);
    write_at(f.hnsw_fd, &bad_label, sizeof(bad_label),
             HNSWLIB_HEADER_BYTES + 20);
    assert(!preflight(&f, 2, 2, CUVS_METRIC_COSINE, true, NULL));
    fixture_close(&f);

    f = fixture_create(false);
    write_at(f.hnsw_fd, &bad_link, sizeof(bad_link),
             HNSWLIB_HEADER_BYTES + sizeof(int));
    assert(!preflight(&f, 2, 2, CUVS_METRIC_COSINE, true, NULL));
    fixture_close(&f);
}

static void
test_rejects_malformed_upper_links_and_overflow(void)
{
    Fixture f = fixture_create(true);
    uint32_t bad_size = 1;
    HnswlibHeader h;
    size_t bad_record_size = SIZE_MAX;

    write_at(f.hnsw_fd, &bad_size, sizeof(bad_size),
             HNSWLIB_HEADER_BYTES + 2 * 28);
    assert(!preflight(&f, 2, 2, CUVS_METRIC_COSINE, false, NULL));
    fixture_close(&f);

    f = fixture_create(false);
    assert(pread(f.hnsw_fd, &h, sizeof(h), 0) == (ssize_t)sizeof(h));
    h.sizeDataPerElement = bad_record_size;
    write_at(f.hnsw_fd, &h, sizeof(h), 0);
    assert(!preflight(&f, 2, 2, CUVS_METRIC_COSINE, true, NULL));
    fixture_close(&f);
}

static void test_stored_policy_versions(void)
{
    Page page = calloc(1, BLCKSZ), saved = malloc(BLCKSZ);
    CuvsHnswPolicy p = {0}, out;
    assert(page && saved && hnsw_init_metapage(page, 768, 32, 200, 1, FirstOffsetNumber, 0, 1));
    Size prefix = ((PageHeader)page)->pd_lower;
    assert(hnsw_read_disk_policy(page, &out) == CUVS_HNSW_POLICY_NOT_RECORDED);
    p.magic = CUVS_HNSW_POLICY_MAGIC; p.version = CUVS_HNSW_POLICY_LEGACY_VERSION;
    p.bytes = sizeof(p); p.route = CUVS_HNSW_ROUTE_ACE;
    p.requested_algo = CUVS_HNSW_ALGO_AUTO; p.requested_ef = 64; p.guard_passed = 1;
    memcpy((char *)page + prefix, &p, sizeof(p));
    ((PageHeader)page)->pd_lower += sizeof(p); memcpy(saved, page, BLCKSZ);
    assert(hnsw_read_disk_policy(page, &out) == CUVS_HNSW_POLICY_RECORDED && out.version == 1);
    assert(!memcmp(saved, page, BLCKSZ)); /* read never rewrites historical metadata */
    p.version = CUVS_HNSW_POLICY_VERSION; p.requested_algo = CUVS_HNSW_ALGO_ACE;
    p.internal_builder = 3; p.partitions = 2;
    memcpy((char *)page + prefix, &p, sizeof(p));
    assert(hnsw_read_disk_policy(page, &out) == CUVS_HNSW_POLICY_RECORDED && out.version == 2);
    p.requested_algo = CUVS_HNSW_ALGO_AUTO; memcpy((char *)page + prefix, &p, sizeof(p));
    assert(hnsw_read_disk_policy(page, &out) == CUVS_HNSW_POLICY_CORRUPT);
    p.version = 99; memcpy((char *)page + prefix, &p, sizeof(p));
    assert(hnsw_read_disk_policy(page, &out) == CUVS_HNSW_POLICY_UNSUPPORTED);
    ((PageHeader)page)->pd_lower = prefix + 2;
    assert(hnsw_read_disk_policy(page, &out) == CUVS_HNSW_POLICY_CORRUPT);
    ((PageHeader)page)->pd_lower = BLCKSZ + 1;
    assert(hnsw_read_disk_policy(page, &out) == CUVS_HNSW_POLICY_CORRUPT);
    assert(!memcmp(PageGetContents(saved), PageGetContents(page), sizeof(PgvHnswMeta)));
    free(saved); free(page);
    puts("PASS stored policy page v1/v2, no receipt, truncation/future/corruption, prefix and historical bytes unchanged");
}

/* d0a51e7 B2: the ACE partition-builder readback written by the production metapage
 * writer reads back byte-for-byte at prefix + receipt, a resident receipt carries no
 * tail, and an invalid readback is refused by the writer (backend ERROR). */
static void
test_ace_readback_metapage_roundtrip(void)
{
    Fixture f = fixture_create(false);
    struct BufFile fake_file = {.fd = make_temp_fd()};
    HnswLocationTable table;
    HnswlibHeader hdr;
    CuvsTidsHeader tids_hdr;
    CuvsHnswPolicy p = {0}, out, other, resident;
    CuvsHnswAceReadback ace, ace_out;
    char error[256] = {0}, saved_prefix[sizeof(PgvHnswMeta)];
    const Size prefix = SizeOfPageHeaderData + sizeof(PgvHnswMeta);
    Page meta;
    pid_t child;
    int status;

    memset(&table, 0, sizeof(table));
    table.file = &fake_file;
    table.n_nodes = 2;
    assert(hnsw_file_preflight(f.hnsw_fd, f.tids_fd, 2, 2, CUVS_METRIC_COSINE, 4, true, 0,
                               &hdr, &tids_hdr, hnsw_location_table_append, &table, NULL,
                               error, sizeof(error)));
    p.magic = CUVS_HNSW_POLICY_MAGIC; p.version = CUVS_HNSW_POLICY_VERSION; p.bytes = sizeof(p);
    p.route = CUVS_HNSW_ROUTE_ACE; p.internal_builder = CUVS_HNSW_ROUTE_ACE;
    p.requested_algo = CUVS_HNSW_ALGO_ACE; p.requested_ef = 64; p.guard_passed = 1;
    p.partitions = 2; p.degree = 64; p.intermediate = 128; p.ace_ef = 240;
    p.n_rows = 999000; p.dim = 2;
    assert(cuvs_hnsw_policy_valid(&p));
    cuvs_hnsw_ace_readback_fill(&ace, CUVS_HNSW_ACE_QUALITY_AUTO, p.ace_ef, p.degree,
                                p.n_rows, p.partitions, 20);
    assert(cuvs_hnsw_ace_readback_valid(&ace, &p));

    {
        CuvsConnectivity c={0}, readback;
        c.magic=CUVS_CONNECTIVITY_MAGIC;c.version=1;c.available=1;c.nodes=p.n_rows;c.unreachable=70;c.wcc_all=1;
        chain_test_reset();
        hnsw_write_disk_metapage(TEST_OLD_REL,&hdr,(uint16_t)hdr.M,2,1,true,&table,&p,&ace,NULL,&c);
        meta=(Page)chain_test_pages[chain_test_nblocks-1];
        readback=hnsw_read_connectivity(meta);
        assert(readback.magic==c.magic && readback.unreachable==70 && readback.wcc_all==1);
    }
    /* a graph converted from a CAGRA index carries no build receipt. */
    chain_test_reset();
    hnsw_write_disk_metapage(TEST_OLD_REL, &hdr, (uint16_t)hdr.M, 2, 1, true, &table, NULL, NULL, NULL, NULL);
    meta = (Page)chain_test_pages[chain_test_nblocks - 1];
    assert(((PageHeader)meta)->pd_lower == prefix);
    assert(hnsw_read_disk_policy(meta, &out) == CUVS_HNSW_POLICY_NOT_RECORDED);
    assert(((PgvHnswMeta *)PageGetContents(meta))->dimensions == 2);
    chain_test_reset();
    hnsw_write_disk_metapage(TEST_OLD_REL, &hdr, (uint16_t)hdr.M, 2, 1, true, &table, &p, &ace, NULL, NULL);
    meta = (Page)chain_test_pages[chain_test_nblocks - 1];
    if (((PageHeader)meta)->pd_lower != prefix + sizeof(p) + sizeof(ace))
    {
        fputs("\nFAIL ACE metapage extent omits the readback\n", stderr);
        exit(1);
    }
    assert(memcmp((char *)meta + prefix, &p, sizeof(p)) == 0); /* receipt bytes unchanged */
    assert(((PgvHnswMeta *)PageGetContents(meta))->dimensions == 2);
    memcpy(saved_prefix, PageGetContents(meta), sizeof(saved_prefix));
    assert(hnsw_read_disk_policy(meta, &out) == CUVS_HNSW_POLICY_RECORDED);
    assert(memcmp(&out, &p, sizeof(p)) == 0);
    if (hnsw_read_disk_ace(meta, &out, &ace_out) != CUVS_HNSW_POLICY_RECORDED)
    {
        fputs("\nFAIL ACE metapage readback could not be decoded\n", stderr);
        exit(1);
    }
    assert(memcmp(&ace_out, &ace, sizeof(ace)) == 0);
    assert(ace_out.quality == 15 && ace_out.local_intermediate == 96 && ace_out.local_iterations == 20);
    assert(memcmp(saved_prefix, PageGetContents(meta), sizeof(saved_prefix)) == 0);

    /* An ACE index built before the readback existed: receipt only, no tail. */
    ((PageHeader)meta)->pd_lower = prefix + sizeof(p);
    assert(hnsw_read_disk_ace(meta, &out, &ace_out) == CUVS_HNSW_POLICY_NOT_RECORDED);
    ((PageHeader)meta)->pd_lower = prefix + sizeof(p) + sizeof(ace);
    /* A tail that does not belong to this receipt is corrupt, not silently accepted. */
    other = p; other.ace_ef = 112;
    assert(hnsw_read_disk_ace(meta, &other, &ace_out) == CUVS_HNSW_POLICY_CORRUPT);
    /* A truncated tail is corrupt. */
    ((PageHeader)meta)->pd_lower = prefix + sizeof(p) + sizeof(ace) - 1;
    assert(hnsw_read_disk_ace(meta, &out, &ace_out) == CUVS_HNSW_POLICY_CORRUPT);

    /* ACE built without the SDK source planner: the requested count is stored with the mark in
     * route_flags. The receipt keeps its size, the readback follows it unchanged, and the page
     * decodes back to a requested-only receipt. */
    {
        CuvsHnswPolicy marked = p;
        marked.route_flags |= CUVS_HNSW_ROUTE_FLAG_ACE_PARTITIONS_REQUESTED;
        assert(cuvs_hnsw_policy_valid(&marked));
        chain_test_reset();
        hnsw_write_disk_metapage(TEST_OLD_REL, &hdr, (uint16_t)hdr.M, 2, 1, true, &table, &marked, &ace, NULL, NULL);
        meta = (Page)chain_test_pages[chain_test_nblocks - 1];
        assert(((PageHeader)meta)->pd_lower == prefix + sizeof(marked) + sizeof(ace));
        assert(memcmp((char *)meta + prefix, &marked, sizeof(marked)) == 0);
        assert(hnsw_read_disk_policy(meta, &out) == CUVS_HNSW_POLICY_RECORDED
               && out.route_flags == CUVS_HNSW_ROUTE_FLAG_ACE_PARTITIONS_REQUESTED
               && out.partitions == 2 && cuvs_hnsw_ace_partitions_unverified(&out));
        assert(hnsw_read_disk_ace(meta, &out, &ace_out) == CUVS_HNSW_POLICY_RECORDED);
        assert(memcmp(&ace_out, &ace, sizeof(ace)) == 0);
        /* The page bytes of an unmarked receipt are the ones stored before the mark existed. */
        chain_test_reset();
        hnsw_write_disk_metapage(TEST_OLD_REL, &hdr, (uint16_t)hdr.M, 2, 1, true, &table, &p, &ace, NULL, NULL);
        meta = (Page)chain_test_pages[chain_test_nblocks - 1];
        assert(hnsw_read_disk_policy(meta, &out) == CUVS_HNSW_POLICY_RECORDED
               && out.route_flags == 0 && !cuvs_hnsw_ace_partitions_unverified(&out));
    }

    /* A resident receipt writes no tail, even when a readback is passed. */
    resident = p;
    resident.route = resident.internal_builder = CUVS_HNSW_ROUTE_IVF_PQ;
    resident.requested_algo = CUVS_HNSW_ALGO_IVF_PQ; resident.partitions = 0;
    assert(cuvs_hnsw_policy_valid(&resident));
    chain_test_reset();
    hnsw_write_disk_metapage(TEST_OLD_REL, &hdr, (uint16_t)hdr.M, 2, 1, true, &table, &resident, &ace, NULL, NULL);
    meta = (Page)chain_test_pages[chain_test_nblocks - 1];
    assert(((PageHeader)meta)->pd_lower == prefix + sizeof(resident));

    /* An ACE receipt without a valid readback is refused by the writer. */
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0)
    {
        CuvsHnswAceReadback bad = ace;
        bad.local_intermediate = 128;
        assert(freopen("/dev/null", "w", stderr) != NULL);
        chain_test_reset();
        hnsw_write_disk_metapage(TEST_OLD_REL, &hdr, (uint16_t)hdr.M, 2, 1, true, &table, &p, &bad, NULL, NULL);
        _exit(0); /* reaching here means the writer accepted it */
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);

    /* Production writer/reader roundtrip for the v3 NN tail. */
    CuvsHnswNnReadback nn = {0};
    p.version = CUVS_HNSW_POLICY_NN_VERSION;
    p.route = p.internal_builder = CUVS_HNSW_ROUTE_NN_DESCENT;
    p.requested_algo = CUVS_HNSW_ALGO_NN_DESCENT; p.partitions = 0; p.ace_ef = 0;
    p.n_rows = 10000; p.degree = 64; p.intermediate = 128;
    nn.magic = CUVS_HNSW_NN_READBACK_MAGIC; nn.version = 1; nn.bytes = sizeof(nn);
    nn.graph_degree = 128; nn.internal_degree = 192; nn.sdk_default_iterations = 20;
    nn.max_iterations = 20; nn.dtype = CUVS_HNSW_NN_DTYPE_FP32; nn.termination_threshold = 0.0001f;
    chain_test_reset();
    hnsw_write_disk_metapage(TEST_OLD_REL, &hdr, (uint16_t)hdr.M, 2, 1, true, &table, &p, &ace, &nn, NULL);
    meta = (Page)chain_test_pages[chain_test_nblocks - 1];
    assert(((PageHeader)meta)->pd_lower == prefix + sizeof(p) + sizeof(nn));
    assert(hnsw_read_disk_policy(meta, &out) == CUVS_HNSW_POLICY_RECORDED);
    assert(memcmp((char *)meta + prefix + sizeof(p), &nn, sizeof(nn)) == 0);
    ((PageHeader)meta)->pd_lower--;
    assert(hnsw_read_disk_policy(meta, &out) == CUVS_HNSW_POLICY_CORRUPT);
    /* The NN route carries the connectivity record in the tail outside the WAL hole, measured or
     * disabled, and neither record disturbs the receipt or the NN readback in front of it. */
    {
        CuvsConnectivity cm = {0}, cd, rb;
        const CuvsConnectivity *records[2] = {&cm, &cd};
        cm.magic = CUVS_CONNECTIVITY_MAGIC; cm.version = 1; cm.available = CUVS_CONNECTIVITY_MEASURED;
        cm.nodes = 10000; cm.unreachable = 3; cm.wcc_all = 1; cm.elapsed_us = 7;
        cuvs_connectivity_set_disabled(&cd);
        for (int i = 0; i < 2; i++)
        {
            chain_test_reset();
            hnsw_write_disk_metapage(TEST_OLD_REL, &hdr, (uint16_t)hdr.M, 2, 1, true, &table, &p, &ace, &nn, records[i]);
            meta = (Page)chain_test_pages[chain_test_nblocks - 1];
            assert(((PageHeader)meta)->pd_lower == prefix + sizeof(p) + sizeof(nn));
            assert(hnsw_read_disk_policy(meta, &out) == CUVS_HNSW_POLICY_RECORDED);
            assert(memcmp((char *)meta + prefix + sizeof(p), &nn, sizeof(nn)) == 0);
            rb = hnsw_read_connectivity(meta);
            assert(rb.magic == CUVS_CONNECTIVITY_MAGIC && rb.available == records[i]->available &&
                   rb.nodes == records[i]->nodes && rb.unreachable == records[i]->unreachable);
        }
    }

    fixture_close(&f);
    BufFileClose(&fake_file);
    puts("PASS ACE readback metapage roundtrip: bytes at prefix+receipt, pd_lower, older/foreign/truncated tails, requested-only receipt stored and read back, resident has none, writer refuses invalid");
    puts("PASS NN v3 metapage roundtrip and truncated tail rejection (CPU fixture)");
    puts("PASS NN route stores a measured or disabled connectivity record next to the readback");
}

/* The row reader reserves each level-0 record before reading its fields, so
 * a window always starts at a record boundary.  With labels and vectors
 * stored before the link list, a window that started at the link count
 * would miss the record's earlier fields and refill.  Use a 3.2-record
 * window and count level-0 reads: one per three records, fields intact. */
static void
test_row_reader_reserves_records(void)
{
    enum { N = 40, DIM = 4, M = 2, MAXM0 = 2 * M };
    const size_t vec_off = 0, label_off = DIM * sizeof(float);
    const size_t links_off = label_off + sizeof(size_t);
    const size_t row_bytes = links_off + (1 + MAXM0) * sizeof(int);
    const size_t capacity = 3 * row_bytes + 12;
    Fixture f = {make_temp_fd(), make_temp_fd()};
    struct BufFile table_file = {.fd = make_temp_fd()};
    HnswLocationTable table = {.file = &table_file, .n_nodes = N};
    HnswlibHeader header = {0};
    HnswlibHeader parsed;
    CuvsTidsHeader tids_header = {0};
    CuvsTidsHeader parsed_tids;
    uint64_t tids[N];
    unsigned char raw[64];
    unsigned char *small;
    char error[256] = {0};
    HnswDiskRow row;
    uint64_t upper_start = HNSWLIB_HEADER_BYTES + (uint64_t)N * row_bytes;
    uint64_t upper_cursor = upper_start;
    off_t at = 0;

    assert(row_bytes <= sizeof(raw));
    header.maxElements = header.curElementCount = N;
    header.sizeDataPerElement = row_bytes;
    header.offsetData = vec_off;
    header.labelOffset = label_off;
    header.offsetLevel0 = links_off;
    header.maxlevel = 1;
    header.enterpointNode = 0;
    header.maxM = header.M = M;
    header.maxM0 = MAXM0;
    header.mult = 1.0;
    header.efConstruction = 64;
    write_at(f.hnsw_fd, &header, sizeof(header), at);
    at += sizeof(header);
    for (int node = 0; node < N; node++)
    {
        int count = 2;
        int links[MAXM0] = {(node + 1) % N, (node + 7) % N, -1, -1};
        size_t label = (size_t)(N - 1 - node);

        memset(raw, 0, sizeof(raw));
        for (int d = 0; d < DIM; d++)
        {
            float value = (float)(node * 10 + d);
            memcpy(raw + vec_off + d * sizeof(float), &value, sizeof(value));
        }
        memcpy(raw + label_off, &label, sizeof(label));
        memcpy(raw + links_off, &count, sizeof(count));
        memcpy(raw + links_off + sizeof(int), links, sizeof(links));
        write_at(f.hnsw_fd, raw, row_bytes, at);
        at += (off_t)row_bytes;
        tids[node] = cuvs_tid_encode((uint32_t)(10 + node), (uint16_t)(1 + node % 7));
    }
    for (int node = 0; node < N; node++)
    {
        uint32_t no_upper = 0;
        write_at(f.hnsw_fd, &no_upper, sizeof(no_upper), at);
        at += sizeof(no_upper);
    }
    tids_header.magic = CUVS_TIDS_MAGIC;
    tids_header.version = CUVS_TIDS_VERSION;
    tids_header.n_vecs = N;
    tids_header.dim = DIM;
    tids_header.metric = CUVS_METRIC_L2;
    tids_header.body_crc32 = cuvs_crc32(tids, sizeof(tids));
    write_at(f.tids_fd, &tids_header, sizeof(tids_header), 0);
    write_at(f.tids_fd, tids, sizeof(tids), sizeof(tids_header));
    assert(hnsw_file_preflight(f.hnsw_fd, f.tids_fd, N, DIM, CUVS_METRIC_L2,
                               4, true, 0, &parsed, &parsed_tids,
                               hnsw_location_table_append, &table, NULL,
                               error, sizeof(error)));
    assert(hnsw_location_table_rewind(&table, N));

    chain_test_reset();
    hnsw_disk_row_init(&row, &parsed, DIM);
    small = malloc(capacity);
    assert(small != NULL);
    hnsw_window_init(&row.level0, -1, small, capacity);
    test_fault_fd = f.hnsw_fd;
    test_fault_count_below = upper_start;
    test_fault_calls_below = 0;
    for (int node = 0; node < N; node++)
    {
        hnsw_read_disk_row(f.hnsw_fd, f.tids_fd, &parsed, N, DIM,
                           (uint64_t)node, &upper_cursor, &table, &row);
        assert(row.elem.lv0_count == 2);
        assert(row.elem.lv0_links[0] == (node + 1) % N &&
               row.elem.lv0_links[1] == (node + 7) % N);
        for (int d = 0; d < DIM; d++)
            assert(row.vector[d] == (float)(node * 10 + d));
        assert(row.elem.tid_encoded == tids[N - 1 - node]);
    }
    /* One level-0 fill per three records; the window never went direct. */
    if (test_fault_calls_below != (N + 2) / 3)
    {
        fprintf(stderr, "row-reserve read-count mismatch: level0 reads=%lu "
                "expected=%d\n", test_fault_calls_below, (N + 2) / 3);
        abort();
    }
    assert(row.level0.buffer == small);
    test_fault_fd = -1;
    test_fault_count_below = 0;
    free(small);
    BufFileClose(&table_file);
    fixture_close(&f);
    puts("PASS row reader reserves level-0 records");
}

/* Differential test of the import read windows against hnsw_pread_exact.
 * Small capacities make reads straddle window ends, exceed the capacity
 * (direct path), cross EOF, hit failed or short fills, and drive a window
 * into its direct mode.  Every read must return the same result as the
 * direct reader and, on success, the file's bytes. */
static uint32_t
test_window_rand(uint32_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

static void
test_read_window_matches_direct_reads(void)
{
    enum { FILE_BYTES = 997, GUARD = 128, READS = 3000 };
    static const size_t capacities[] = {7, 64, 256};
    unsigned char file[FILE_BYTES];
    unsigned char got[512];
    unsigned char want[512];
    uint32_t state = 0x9e3779b9u;
    int fd = make_temp_fd();
    unsigned long straddles = 0, oversized = 0, eof_reads = 0;
    unsigned long eof_partial_fills = 0, failed_fills_tolerated = 0;
    unsigned long direct_modes = 0, total = 0;

    for (size_t i = 0; i < FILE_BYTES; i++)
        file[i] = (unsigned char)(i * 131u + 7u);
    write_at(fd, file, FILE_BYTES, 0);
    test_fault_fd = fd;

    for (size_t c = 0; c < sizeof(capacities) / sizeof(capacities[0]); c++)
        for (int mode = 0; mode < 6; mode++)
        {
            size_t capacity = capacities[c];
            unsigned char *buffer = malloc(capacity + GUARD);
            HnswReadWindow window;
            uint64_t cursor = 0;

            assert(buffer != NULL);
            /* Bytes past the valid window prefix never match the file. */
            memset(buffer, 0xEE, capacity + GUARD);
            hnsw_window_init(&window, fd, buffer, capacity);
            test_fault_eio_lo = test_fault_eio_hi = UINT64_MAX;
            test_fault_eintr_every = test_fault_short_every = 0;
            test_fault_calls = 0;
            if (mode == 1)          /* persistent EIO band mid-file */
            {
                test_fault_eio_lo = 300 + capacity;
                test_fault_eio_hi = test_fault_eio_lo + capacity / 2 + 3;
            }
            if (mode == 2)
                test_fault_eintr_every = 3;
            if (mode == 3)
                test_fault_short_every = 2;
            if (mode == 4)          /* EIO to EOF with short reads and EINTR */
            {
                test_fault_eio_lo = 700;
                test_fault_short_every = 3;
                test_fault_eintr_every = 5;
            }
            for (int i = 0; i < READS; i++)
            {
                uint32_t r = test_window_rand(&state);
                uint64_t offset;
                size_t length;
                bool covered_before;
                bool served_after;
                unsigned long eio_before = test_fault_eio_hits;
                bool window_ok;
                bool direct_ok;

                if (mode == 5)                  /* scattered: idle fills */
                {
                    offset = test_window_rand(&state) % (FILE_BYTES + 40);
                    length = test_window_rand(&state) % (capacity + 9);
                }
                else                            /* forward, small gaps */
                {
                    /* Mostly small reads so a fill serves many of them; some
                     * reach or exceed the capacity. */
                    length = r % 11 == 0
                        ? test_window_rand(&state) % (capacity + 4)
                        : test_window_rand(&state) % (capacity / 12 + 2);
                    offset = cursor;
                    cursor += length + test_window_rand(&state) % 2;
                    if (cursor > FILE_BYTES + 20)
                        cursor = test_window_rand(&state) % 64;
                }
                if (r % 41 == 0)
                    hnsw_window_reserve(&window, offset,
                                        test_window_rand(&state) % (capacity + 2));
                covered_before = window.buffer != NULL &&
                    hnsw_window_covers(&window, offset, length);
                if (window.buffer != NULL && window.filled && !covered_before &&
                    length > 0 && length <= capacity && offset >= window.start &&
                    offset < window.start + window.length)
                    straddles++;
                if (length > capacity)
                    oversized++;
                if (offset + length > FILE_BYTES)
                    eof_reads++;
                memset(got, 0xAA, sizeof(got));
                memset(want, 0x55, sizeof(want));
                window_ok = hnsw_window_read(&window, got, length, offset);
                served_after = window.buffer != NULL &&
                    hnsw_window_covers(&window, offset, length);
                if (window_ok && test_fault_eio_hits > eio_before)
                    failed_fills_tolerated++;
                if (served_after && window.length < capacity &&
                    window.start + window.length == FILE_BYTES)
                    eof_partial_fills++;
                direct_ok = hnsw_pread_exact(fd, want, length, offset);
                total++;
                if (window_ok != direct_ok ||
                    (window_ok && memcmp(got, want, length) != 0) ||
                    (window_ok && length > 0 &&
                     (offset + length > FILE_BYTES ||
                      memcmp(got, file + offset, length) != 0)))
                {
                    fprintf(stderr,
                            "window-vs-direct mismatch case=capacity%zu/mode%d "
                            "read=%d off=%llu len=%zu window=%d direct=%d\n",
                            capacity, mode, i, (unsigned long long)offset,
                            length, window_ok, direct_ok);
                    abort();
                }
            }
            if (window.buffer == NULL)
                direct_modes++;
            free(buffer);
        }
    test_fault_fd = -1;
    test_fault_eio_lo = test_fault_eio_hi = UINT64_MAX;
    test_fault_eintr_every = test_fault_short_every = 0;
    close(fd);
    fprintf(stderr, "read windows: %lu reads, %lu straddles, %lu oversized, %lu EOF, "
           "%lu EOF partial fills, %lu failed fills tolerated, %lu direct\n",
           total, straddles, oversized, eof_reads, eof_partial_fills,
           failed_fills_tolerated, direct_modes);
    /* Each path the windows can take must actually have been exercised. */
    assert(straddles > 0 && oversized > 0 && eof_reads > 0);
    assert(eof_partial_fills > 0 && failed_fills_tolerated > 0);
    assert(direct_modes > 0);
    puts("PASS read windows match direct reads");
}

/* Execute the real file adapter and metapage writer, not just the graph kernel. */
char *DataDir = NULL;
int temp_file_limit = -1;
int maintenance_work_mem = 65536;
volatile sig_atomic_t InterruptPending = 0;
/* The GUC lives in pg_cuvs.c; the fixture owns its own. The existing adapter
 * tests run with the check on; test_connectivity_guc_off() covers the default. */
bool cuvs_hnsw_connectivity_check = true;
static void test_connectivity_guc_off(void)
{
    Fixture f=fixture_create(false);
    HnswlibHeader h;
    CuvsConnectivity c, back;
    StringInfoData json;
    unsigned before;
    assert(pread(f.hnsw_fd,&h,sizeof(h),0)==sizeof(h));
    cuvs_hnsw_connectivity_check=false;
    /* An unusable descriptor, no temp directory and a zero memory budget would make a
     * check that runs end as 'unavailable'. Only a check that never starts is 'disabled'. */
    maintenance_work_mem=0;DataDir="/nonexistent-conn203-parent/path";
    memset(&c,0xAA,sizeof(c));
    hnsw_check_connectivity(-1,&h,&c);
    assert(c.magic==CUVS_CONNECTIVITY_MAGIC && c.version==1 && c.available==CUVS_CONNECTIVITY_DISABLED);
    assert(c.nodes==0 && c.unreachable==0 && c.unreachable_l0==0 && c.wcc_all==0 && c.wcc_l0==0 &&
           c.elapsed_us==0 && c.spilled==0);
    /* The element adapter must not even look at its input when the check is off. */
    c=hnsw_check_elements(NULL,5,0);
    assert(c.available==CUVS_CONNECTIVITY_DISABLED && c.nodes==0 && c.elapsed_us==0);
    before=test_errmsg_calls;
    hnsw_notice_connectivity(&c);
    assert(test_errmsg_calls==before); /* no NOTICE for a check that was not run */
    initStringInfo(&json);
    hnsw_append_connectivity(&json,&c);
    assert(strstr(json.data,"\"status\":\"disabled\"") && strstr(json.data,"cuvs.hnsw_connectivity_check") &&
           !strstr(json.data,"not_recorded") && !strstr(json.data,"measured") && !strstr(json.data,"unavailable"));
    /* The disabled record survives the metapage tail and reads back as disabled, not as not_recorded. */
    {
        static char page[BLCKSZ];
        PageHeader ph=(PageHeader)page;
        memset(page,0,sizeof(page));
        ph->pd_lower=SizeOfPageHeaderData+64;ph->pd_upper=BLCKSZ;ph->pd_special=BLCKSZ;
        hnsw_store_connectivity((Page)page,&c);
        assert(ph->pd_upper==BLCKSZ-sizeof(c));
        back=hnsw_read_connectivity((Page)page);
        assert(back.magic==CUVS_CONNECTIVITY_MAGIC && back.available==CUVS_CONNECTIVITY_DISABLED);
        /* A disabled record that carries counters is corrupt: reported as not_recorded. */
        ((CuvsConnectivity*)(page+ph->pd_upper))->nodes=7;
        back=hnsw_read_connectivity((Page)page);
        assert(back.magic==0);
    }
    /* Positive control: the same fixture measures once the setting is on. */
    cuvs_hnsw_connectivity_check=true;
    maintenance_work_mem=65536;DataDir=NULL;
    hnsw_check_connectivity(f.hnsw_fd,&h,&c);
    assert(c.available==CUVS_CONNECTIVITY_MEASURED && c.wcc_all==1 && c.unreachable==0);
    before=test_errmsg_calls;
    hnsw_notice_connectivity(&c);
    assert(test_errmsg_calls==before+1); /* the counter above can see a NOTICE */
    fixture_close(&f);
    puts("PASS connectivity check off by setting: disabled record, no work, no NOTICE, status disabled, tail roundtrip");
}
static void test_connectivity_file_path(void)
{
    Fixture f=fixture_create(false);
    HnswlibHeader h;
    CuvsConnectivity c, saved;
    uint32_t zero=0;
    assert(pread(f.hnsw_fd,&h,sizeof(h),0)==sizeof(h));
    hnsw_check_connectivity(f.hnsw_fd,&h,&c);
    assert(c.available && c.unreachable==0 && c.wcc_all==1);
    /* Delete only the root's outgoing edge: WCC stays one, one node is unreachable. */
    write_at(f.hnsw_fd,&zero,4,HNSWLIB_HEADER_BYTES);
    hnsw_check_connectivity(f.hnsw_fd,&h,&c);
    assert(c.available && c.unreachable==1 && c.wcc_all==1);
    maintenance_work_mem=0;
    hnsw_check_connectivity(f.hnsw_fd,&h,&c);
    assert(c.available && c.spilled && c.unreachable==1);
    temp_file_limit=0;
    hnsw_check_connectivity(f.hnsw_fd,&h,&c);
    assert(!c.available); /* A finite operator cap is never bypassed. */
    temp_file_limit=-1;
    {
        char dir[]="/tmp/conn203-data-XXXXXX", base[MAXPGPATH], scratch[MAXPGPATH];
        assert(mkdtemp(dir));snprintf(base,sizeof(base),"%s/base",dir);assert(mkdir(base,0700)==0);
        DataDir=dir;hnsw_check_connectivity(f.hnsw_fd,&h,&c);
        assert(c.available && c.spilled);
        snprintf(scratch,sizeof(scratch),"%s/base/pgsql_tmp",dir);
        assert(rmdir(scratch)==0 && rmdir(base)==0 && rmdir(dir)==0);
    }
    DataDir="/nonexistent-conn203-parent/path";
    hnsw_check_connectivity(f.hnsw_fd,&h,&c);
    assert(!c.available); /* Temp creation failure is diagnostic, not a build ERROR. */
    DataDir=NULL;maintenance_work_mem=65536;
    (void)saved;
    fixture_close(&f);
    puts("PASS connectivity file adapter, directed-miss RED fixture, automatic file spill");
}

static void
test_conc_filter_2hop_and_chains(void)
{
    enum { N = 24, M = 4, MAXM0 = 8, MAXLV = 2 };
    ElemDesc elems[N] = {{0}};
    HnswConcFilter f;
    /* Node 1 is the sole level-2 node (original entrypoint); 3, 7, 11 are level 1. */
    const int levels[N] = {
        0, 2, 0, 1, 0, 0, 0, 1,
        0, 0, 0, 1, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0
    };

    for (int i = 0; i < N; i++)
    {
        elems[i].level = levels[i];
        elems[i].tid_encoded = cuvs_tid_encode((uint32_t)(10 + i), 1);
        elems[i].lv0_count = MAXM0;
        elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
        assert(elems[i].lv0_links != NULL);
        for (int j = 0; j < MAXM0; j++)
            elems[i].lv0_links[j] = (i + j + 1) % N;
        if (levels[i] > 0)
        {
            elems[i].upper_links = calloc((size_t)levels[i], sizeof(int *));
            elems[i].upper_counts = calloc((size_t)levels[i], sizeof(int));
            assert(elems[i].upper_links && elems[i].upper_counts);
            for (int lv = 0; lv < levels[i]; lv++)
            {
                elems[i].upper_links[lv] = malloc((size_t)M * sizeof(int));
                assert(elems[i].upper_links[lv] != NULL);
            }
        }
    }
    /* Wire dead chain at level 0: node 2 -> 4 -> 5 -> {9, 10, 12, ...} */
    elems[2].lv0_links[0] = 4;
    elems[4].lv0_links[0] = 5;
    elems[4].lv0_links[1] = 17;
    elems[5].lv0_links[0] = 19;
    /* Wire upper level-1 links: 1 <-> {3, 7, 11}; 3 <-> {1, 7}; 7 <-> {1, 3}; 11 <-> {1} */
    elems[1].upper_counts[0] = 3;
    elems[1].upper_links[0][0] = 3;
    elems[1].upper_links[0][1] = 7;
    elems[1].upper_links[0][2] = 11;
    elems[1].upper_counts[1] = 0; /* sole level-2 node */
    elems[3].upper_counts[0] = 2;
    elems[3].upper_links[0][0] = 1;
    elems[3].upper_links[0][1] = 7;
    elems[7].upper_counts[0] = 2;
    elems[7].upper_links[0][0] = 1;
    elems[7].upper_links[0][1] = 3;
    /* Node 11 only pointed to node 1 at level 1 — deleting node 1 tests 2-hop / peer relink! */
    elems[11].upper_counts[0] = 1;
    elems[11].upper_links[0][0] = 1;

    /* Mark original entrypoint (1), level-1 node (3), and dead chain (4, 5) as DEAD. */
    hnsw_conc_filter_init(&f, N, M, MAXM0, MAXLV, 1);
    hnsw_conc_mark_dead(&f, 1);
    hnsw_conc_mark_dead(&f, 3);
    hnsw_conc_mark_dead(&f, 4);
    hnsw_conc_mark_dead(&f, 5);
    hnsw_conc_prepare_and_repair_elems(&f, elems, M);

    assert(f.n_dead == 4 && f.n_live == 20);
    assert(f.entry_replaced);
    assert(f.max_level == 1 && f.entry_level == 1);
    assert(!hnsw_conc_is_dead(&f, f.entry_node));
    assert(levels[f.entry_node] == 1); /* 7 (first live level-1 neighbor of old ep 1) */
    assert(f.entry_node == 7);

    /* Replacement entrypoint 7 must inherit node 11 from dead entrypoint 1 at level 1. */
    assert(elems[7].upper_counts[0] >= 1);
    assert(hnsw_conc_vec_contains_int(elems[7].upper_links[0], elems[7].upper_counts[0], 11));
    /* Node 11 lost its sole level-1 link (1) and must now point to live level-1 peer (7). */
    assert(elems[11].upper_counts[0] == 1 && elems[11].upper_links[0][0] == 7);
    /* Node 2 had dead chain 4 -> 5 -> 19 and 4 -> 17; verify 17 entered its level-0 links. */
    assert(hnsw_conc_vec_contains_int(elems[2].lv0_links, elems[2].lv0_count, 17));

    for (int i = 0; i < N; i++)
    {
        if (hnsw_conc_is_dead(&f, (uint64_t)i))
            continue;
        assert(elems[i].lv0_count == MAXM0);
        for (int j = 0; j < elems[i].lv0_count; j++)
        {
            int nb = elems[i].lv0_links[j];
            assert(nb >= 0 && nb < N && nb != i);
            assert(!hnsw_conc_is_dead(&f, (uint64_t)nb));
            for (int k = 0; k < j; k++)
                assert(elems[i].lv0_links[k] != nb);
        }
        for (int lv = 1; lv <= elems[i].level; lv++)
        {
            int cnt = elems[i].upper_counts[lv - 1];
            assert(cnt >= 1 && cnt <= M);
            for (int j = 0; j < cnt; j++)
            {
                int nb = elems[i].upper_links[lv - 1][j];
                assert(nb >= 0 && nb < N && nb != i);
                assert(!hnsw_conc_is_dead(&f, (uint64_t)nb));
                assert(elems[nb].level >= lv);
                for (int k = 0; k < j; k++)
                    assert(elems[i].upper_links[lv - 1][k] != nb);
            }
        }
    }

    hnsw_conc_filter_free(&f);
    free_elem_descs(elems, N, MAXM0);
    puts("PASS concurrent filter 2-hop repair, dead chains, upper levels, and entrypoint replacement");
}

static void
test_conc_filter_disk_pages_end_to_end(void)
{
    enum { N = 32, DIM = 4, M = 4, MAXM0 = 8, MAXLV = 2 };
    const int levels[N] = {
        2, 0, 0, 0, 1, 0, 0, 0,
        2, 0, 0, 0, 1, 0, 0, 0,
        1, 0, 0, 0, 1, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0
    };
    Fixture f = {make_temp_fd(), make_temp_fd()};
    struct BufFile table_file = {.fd = make_temp_fd()};
    HnswLocationTable locations = {0};
    HnswConcFilter filter;
    HnswlibHeader hdr = {0}, parsed;
    CuvsTidsHeader tids_hdr = {0}, parsed_tids;
    uint64_t tids[N];
    size_t row_bytes = (size_t)(1 + MAXM0) * sizeof(int) + (size_t)DIM * sizeof(float) + sizeof(size_t);
    char *raw = calloc(1, row_bytes);
    char error[256] = {0};
    HnswNodeLocation last_loc;
    uint32_t data_pages;
    PgvHnswMeta *meta;
    uint32_t live_blks[N];
    uint16_t live_offs[N];
    uint8_t live_lvs[N];
    size_t live_seen = 0;
    bool entry_found = false;

    assert(raw != NULL);
    hdr.maxElements = hdr.curElementCount = N;
    hdr.sizeDataPerElement = row_bytes;
    hdr.offsetLevel0 = 0;
    hdr.offsetData = (size_t)(1 + MAXM0) * sizeof(int);
    hdr.labelOffset = hdr.offsetData + (size_t)DIM * sizeof(float);
    hdr.maxlevel = MAXLV;
    hdr.enterpointNode = 0; /* node 0 will be marked DEAD */
    hdr.maxM = hdr.M = M;
    hdr.maxM0 = MAXM0;
    hdr.mult = 1.0;
    hdr.efConstruction = 64;
    assert(write(f.hnsw_fd, &hdr, sizeof(hdr)) == sizeof(hdr));

    for (int node = 0; node < N; node++)
    {
        int cnt = MAXM0;
        int links[MAXM0];
        size_t label = (size_t)node;

        for (int j = 0; j < MAXM0; j++)
            links[j] = (node + j + 1) % N;
        memset(raw, 0, row_bytes);
        memcpy(raw, &cnt, sizeof(cnt));
        memcpy(raw + sizeof(cnt), links, sizeof(links));
        for (int d = 0; d < DIM; d++)
        {
            float val = (float)(node * 10 + d);
            memcpy(raw + hdr.offsetData + (size_t)d * sizeof(float), &val, sizeof(val));
        }
        memcpy(raw + hdr.labelOffset, &label, sizeof(label));
        assert(write(f.hnsw_fd, raw, row_bytes) == (ssize_t)row_bytes);
        tids[node] = cuvs_tid_encode((uint32_t)(50 + node), (uint16_t)(1 + (node % 7)));
    }
    free(raw);

    /* Upper levels: lv1 nodes are {0,4,8,12,16,20}, lv2 nodes are {0,8}. */
    for (int node = 0; node < N; node++)
    {
        uint32_t bytes = (uint32_t)(levels[node] * (M + 1) * sizeof(int));
        assert(write(f.hnsw_fd, &bytes, sizeof(bytes)) == sizeof(bytes));
        if (levels[node] >= 1)
        {
            const int lv1_pool[6] = {0, 4, 8, 12, 16, 20};
            int rec[1 + M];
            int cnt = 0;

            memset(rec, 0, sizeof(rec));
            for (int j = 0; j < 6 && cnt < M; j++)
                if (lv1_pool[j] != node)
                    rec[1 + cnt++] = lv1_pool[j];
            rec[0] = cnt;
            assert(write(f.hnsw_fd, rec, sizeof(rec)) == sizeof(rec));
        }
        if (levels[node] >= 2)
        {
            int rec[1 + M];
            memset(rec, 0, sizeof(rec));
            rec[0] = 1;
            rec[1] = (node == 0) ? 8 : 0;
            assert(write(f.hnsw_fd, rec, sizeof(rec)) == sizeof(rec));
        }
    }

    tids_hdr.magic = CUVS_TIDS_MAGIC;
    tids_hdr.version = CUVS_TIDS_VERSION;
    tids_hdr.n_vecs = N;
    tids_hdr.dim = DIM;
    tids_hdr.metric = CUVS_METRIC_L2;
    tids_hdr.body_crc32 = cuvs_crc32(tids, sizeof(tids));
    assert(write(f.tids_fd, &tids_hdr, sizeof(tids_hdr)) == sizeof(tids_hdr));
    assert(write(f.tids_fd, tids, sizeof(tids)) == sizeof(tids));

    assert(hnsw_file_preflight(f.hnsw_fd, f.tids_fd, N, DIM, CUVS_METRIC_L2,
                               4, false, 0, &parsed, &parsed_tids,
                               NULL, NULL, NULL, error, sizeof(error)));

    /* Kill first+entrypoint (0), level-1 (4), level-0 (15), and last (31). */
    hnsw_conc_filter_init(&filter, N, M, MAXM0, parsed.maxlevel, (uint32_t)parsed.enterpointNode);
    hnsw_conc_mark_dead(&filter, 0);
    hnsw_conc_mark_dead(&filter, 4);
    hnsw_conc_mark_dead(&filter, 15);
    hnsw_conc_mark_dead(&filter, 31);

    chain_test_reset();
    locations.file = &table_file;
    locations.n_nodes = N;
    hnsw_conc_build_layout_and_dead_disk(f.hnsw_fd, &parsed, M, DIM, 4, false, &filter, &locations);
    assert(filter.n_dead == 4 && filter.n_live == N - 4);
    assert(filter.entry_replaced && filter.entry_node == 8 && filter.entry_level == 2);
    assert(filter.last_live_node == 30);
    assert(hnsw_location_table_rewind(&locations, N));
    assert(hnsw_location_table_lookup(&locations, (uint32_t)filter.last_live_node, &last_loc));
    data_pages = hnsw_location_neigh_blkno(&last_loc);
    assert(data_pages >= 1);

    /* Address lookup on an excluded dead node must fail loudly. */
    {
        pid_t child = fork();
        int status = 0;

        assert(child >= 0);
        if (child == 0)
        {
            HnswNodeAddress bad_addr;
            assert(freopen("/dev/null", "w", stderr) != NULL);
            (void)hnsw_location_table_address_lookup(&locations, 0, &bad_addr);
            _exit(0);
        }
        assert(waitpid(child, &status, 0) == child);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }

    chain_test_reset();
    chain_test_nblocks = 0;
    hnsw_write_disk_metapage_for_entry(TEST_OLD_REL, &parsed, filter.entry_node,
                                       M, DIM, data_pages, true, &locations,
                                       NULL, NULL, NULL, NULL);
    hnsw_write_disk_pages_filtered(TEST_OLD_REL, f.hnsw_fd, f.tids_fd, &parsed, M, N,
                                   DIM, 4, data_pages, true, false, &locations, &filter);
    assert_source_data_page_chain(data_pages);

    meta = (PgvHnswMeta *)PageGetContents((Page)chain_test_pages[0]);
    assert(meta->entryLevel == 2 && meta->insertPage == data_pages);

    /* Pass 1: collect all live elements written to disk pages. */
    for (uint32_t blk = 1; blk <= data_pages; blk++)
    {
        Page page = (Page)chain_test_pages[blk];
        OffsetNumber maxoff = PageGetMaxOffsetNumber(page);

        for (OffsetNumber off = FirstOffsetNumber; off <= maxoff; off = OffsetNumberNext(off))
        {
            ItemId iid = PageGetItemId(page, off);
            PgvHnswElemHdr *etup = (PgvHnswElemHdr *)PageGetItem(page, iid);

            if (etup->type != 1)
                continue;
            assert(etup->deleted == 0);
            assert(etup->heaptids[0].ip_posid != 0);
            /* None of the 4 dead TIDs may appear on disk. */
            {
                uint32_t hb = ((uint32_t)etup->heaptids[0].ip_blkid.bi_hi << 16) |
                              etup->heaptids[0].ip_blkid.bi_lo;
                assert(hb != 50 && hb != 54 && hb != 65 && hb != 81);
            }
            if (blk == meta->entryBlkno && off == meta->entryOffno)
            {
                assert(etup->level == 2);
                entry_found = true;
            }
            live_blks[live_seen] = blk;
            live_offs[live_seen] = off;
            live_lvs[live_seen] = etup->level;
            live_seen++;
        }
    }
    assert(live_seen == N - 4 && entry_found);

    /* Pass 2: verify every neighbor tuple (zero dangling, full L0, valid levels, level1_unlinked==0). */
    for (uint32_t blk = 1; blk <= data_pages; blk++)
    {
        Page page = (Page)chain_test_pages[blk];
        OffsetNumber maxoff = PageGetMaxOffsetNumber(page);

        for (OffsetNumber off = FirstOffsetNumber; off <= maxoff; off = OffsetNumberNext(off))
        {
            ItemId iid = PageGetItemId(page, off);
            PgvHnswElemHdr *etup = (PgvHnswElemHdr *)PageGetItem(page, iid);
            uint32_t nblk;
            OffsetNumber noff;
            Page npage;
            PgvHnswNeighHdr *ntup;
            PgvItemPointer *slots;

            if (etup->type != 1)
                continue;
            nblk = test_pointer_block(&etup->neighbortid);
            noff = etup->neighbortid.ip_posid;
            assert(nblk >= 1 && nblk <= data_pages);
            npage = (Page)chain_test_pages[nblk];
            ntup = (PgvHnswNeighHdr *)PageGetItem(npage, PageGetItemId(npage, noff));
            assert(ntup->type == 2 && ntup->count == (etup->level + 2) * M);
            slots = (PgvItemPointer *)((char *)ntup + sizeof(*ntup));

            /* pgvector NeedsUpdated() line 215 check: last L0 slot MUST be valid. */
            assert(slots[ntup->count - 1].ip_posid != 0);

            /* Check upper levels and level-1 linkage. */
            for (int lv = etup->level; lv >= 1; lv--)
            {
                int base = (etup->level - lv) * M;
                int lv_valid = 0;

                for (int s = 0; s < M; s++)
                {
                    if (slots[base + s].ip_posid == 0)
                        continue;
                    {
                        uint32_t tb = test_pointer_block(&slots[base + s]);
                        uint16_t to = slots[base + s].ip_posid;
                        bool matched = false;

                        assert(!(tb == blk && to == off));
                        for (size_t k = 0; k < live_seen; k++)
                        {
                            if (live_blks[k] == tb && live_offs[k] == to)
                            {
                                assert(live_lvs[k] >= lv);
                                matched = true;
                                break;
                            }
                        }
                        assert(matched);
                        lv_valid++;
                    }
                }
                if (lv == 1)
                    assert(lv_valid >= 1); /* level1_unlinked == 0 */
            }

            /* Check all 2*M level-0 slots point to distinct live non-self elements. */
            {
                int l0_base = etup->level * M;
                for (int s = 0; s < MAXM0; s++)
                {
                    uint32_t tb = test_pointer_block(&slots[l0_base + s]);
                    uint16_t to = slots[l0_base + s].ip_posid;
                    bool matched = false;

                    assert(to != 0 && !(tb == blk && to == off));
                    for (size_t k = 0; k < live_seen; k++)
                    {
                        if (live_blks[k] == tb && live_offs[k] == to)
                        {
                            matched = true;
                            break;
                        }
                    }
                    assert(matched);
                    for (int p = 0; p < s; p++)
                        assert(!(test_pointer_block(&slots[l0_base + p]) == tb &&
                                 slots[l0_base + p].ip_posid == to));
                }
            }
        }
    }

    hnsw_conc_filter_free(&filter);
    BufFileClose(&table_file);
    fixture_close(&f);
    puts("PASS concurrent filter disk pages end-to-end (zero dead links, full L0, level1_unlinked=0, entrypoint replaced)");
}

static void
test_location_table_memory_and_spill(void)
{
    enum { N = 32, DIM = 8, M = 4, MAXM0 = 8, MAXLV = 2 };
    const int levels[N] = {
        2, 0, 0, 0, 1, 0, 0, 0,
        2, 0, 0, 0, 1, 0, 0, 0,
        1, 0, 0, 0, 1, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0
    };
    int saved_mwm = maintenance_work_mem;
    HnswLocationTable table;
    HnswNodeLocation loc = {1, 1, 0, 0};
    HnswNodeLocation got;
    HnswNodeAddress addr;
    char error[256] = {0};

    /* 1. Exact maintenance_work_mem boundary: 1 KiB == 128 * sizeof(HnswNodeLocation). */
    assert(sizeof(HnswNodeLocation) == 8);
    maintenance_work_mem = 1;
    test_buffile_create_calls = 0;
    hnsw_location_table_init(&table, 128);
    assert(table.rows != NULL && table.file == NULL);
    assert(test_buffile_create_calls == 0);
    hnsw_location_table_close(&table);
    assert(table.rows == NULL && table.file == NULL);

    /* 129 rows = 1032 bytes > 1024 bytes -> must spill to BufFile. */
    hnsw_location_table_init(&table, 129);
    assert(table.rows == NULL && table.file != NULL);
    assert(test_buffile_create_calls == 1);
    hnsw_location_table_close(&table);
    assert(table.rows == NULL && table.file == NULL);

    /* Zero / negative budget -> must spill to BufFile. */
    maintenance_work_mem = 0;
    hnsw_location_table_init(&table, 1);
    assert(table.rows == NULL && table.file != NULL);
    assert(test_buffile_create_calls == 2);
    hnsw_location_table_close(&table);

    maintenance_work_mem = -1;
    hnsw_location_table_init(&table, 1);
    assert(table.rows == NULL && table.file != NULL);
    assert(test_buffile_create_calls == 3);
    hnsw_location_table_close(&table);

    /* OOM fallback: malloc() returning NULL within budget must spill to BufFile. */
    maintenance_work_mem = 65536;
    test_buffile_create_calls = 0;
    test_fail_next_malloc = true;
    hnsw_location_table_init(&table, 128);
    assert(!test_fail_next_malloc);
    assert(table.rows == NULL && table.file != NULL);
    assert(table.mem_bytes == 0);
    assert(test_buffile_create_calls == 1);
    for (uint64_t i = 0; i < 128; i++)
    {
        HnswNodeLocation row_loc = {(uint32_t)(i + 1), 1, 0, 0};
        assert(hnsw_location_table_append(&table, i, &row_loc, error, sizeof(error)));
    }
    assert(hnsw_location_table_rewind(&table, 128));
    assert(hnsw_location_table_lookup(&table, 0, &got));
    assert(got.elem_blkno == 1 && got.elem_offno == 1);
    assert(hnsw_location_table_lookup(&table, 127, &got));
    assert(got.elem_blkno == 128 && got.elem_offno == 1);
    hnsw_location_table_close(&table);

    /* 2. In-memory order, rewind, unwritten, out-of-range, and excluded-node guards. */
    maintenance_work_mem = 65536;
    test_buffile_create_calls = 0;
    hnsw_location_table_init(&table, 3);
    assert(table.rows != NULL && table.file == NULL);
    assert(test_buffile_create_calls == 0);
    assert(!hnsw_location_table_append(&table, 1, &loc, error, sizeof(error)));
    assert(hnsw_location_table_append(&table, 0, &loc, error, sizeof(error)));
    assert(!hnsw_location_table_rewind(&table, 3));
    {
        HnswNodeLocation excluded = {0, 0, 0, 0};
        HnswNodeLocation third = {2, 3, 1, 0};
        assert(hnsw_location_table_append(&table, 1, &excluded, error, sizeof(error)));
        /* Lookup on unwritten slot 2 must fail loudly. */
        {
            pid_t child = fork();
            int status = 0;
            assert(child >= 0);
            if (child == 0)
            {
                assert(freopen("/dev/null", "w", stderr) != NULL);
                (void)hnsw_location_table_lookup(&table, 2, &got);
                _exit(0);
            }
            assert(waitpid(child, &status, 0) == child);
            assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
        }
        assert(hnsw_location_table_append(&table, 2, &third, error, sizeof(error)));
        assert(!hnsw_location_table_rewind(&table, 2));
        assert(hnsw_location_table_rewind(&table, 3));
        assert(hnsw_location_table_lookup(&table, 2, &got));
        assert(got.elem_blkno == 2 && got.elem_offno == 3 && got.level == 1);
        assert(hnsw_location_table_address_lookup(&table, 2, &addr));
        assert(addr.elem_blkno == 2 && addr.elem_offno == 3);
        /* Excluded node (elem_blkno == 0) must fail loudly in in-memory address_lookup. */
        {
            pid_t child = fork();
            int status = 0;
            assert(child >= 0);
            if (child == 0)
            {
                assert(freopen("/dev/null", "w", stderr) != NULL);
                (void)hnsw_location_table_address_lookup(&table, 1, &addr);
                _exit(0);
            }
            assert(waitpid(child, &status, 0) == child);
            assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
        }
        /* Out-of-range node must fail loudly in in-memory lookup. */
        {
            pid_t child = fork();
            int status = 0;
            assert(child >= 0);
            if (child == 0)
            {
                assert(freopen("/dev/null", "w", stderr) != NULL);
                (void)hnsw_location_table_lookup(&table, 3, &got);
                _exit(0);
            }
            assert(waitpid(child, &status, 0) == child);
            assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
        }
    }
    hnsw_location_table_close(&table);

    /* 3. Bit-for-bit identical PG pages between memory-backed and BufFile-backed
     *    tables for BOTH direct heap builds (conc_filter=NULL, heap_build=true)
     *    AND concurrent filtered source builds (conc_filter!=NULL, heap_build=false). */
    {
        Fixture f = {make_temp_fd(), make_temp_fd()};
        HnswlibHeader hdr = {0}, parsed;
        CuvsTidsHeader tids_hdr = {0}, parsed_tids;
        uint64_t tids[N];
        size_t row_bytes = (size_t)(1 + MAXM0) * sizeof(int) + (size_t)DIM * sizeof(float) + sizeof(size_t);
        char *raw = calloc(1, row_bytes);
        char *mem_pages = calloc(CHAIN_TEST_MAX_BLOCKS, BLCKSZ);
        size_t mem_nblocks = 0;
        HnswNodeLocation last_loc;
        uint32_t data_pages;

        assert(raw != NULL && mem_pages != NULL);
        hdr.maxElements = hdr.curElementCount = N;
        hdr.sizeDataPerElement = row_bytes;
        hdr.offsetLevel0 = 0;
        hdr.offsetData = (size_t)(1 + MAXM0) * sizeof(int);
        hdr.labelOffset = hdr.offsetData + (size_t)DIM * sizeof(float);
        hdr.maxlevel = MAXLV;
        hdr.enterpointNode = 0;
        hdr.maxM = hdr.M = M;
        hdr.maxM0 = MAXM0;
        hdr.mult = 1.0;
        hdr.efConstruction = 64;
        assert(write(f.hnsw_fd, &hdr, sizeof(hdr)) == sizeof(hdr));
        for (int node = 0; node < N; node++)
        {
            int cnt = MAXM0;
            int links[MAXM0];
            size_t label = (size_t)node;
            for (int j = 0; j < MAXM0; j++)
                links[j] = (node + j + 1) % N;
            memset(raw, 0, row_bytes);
            memcpy(raw, &cnt, sizeof(cnt));
            memcpy(raw + sizeof(cnt), links, sizeof(links));
            for (int d = 0; d < DIM; d++)
            {
                float val = (float)(node * 7 + d);
                memcpy(raw + hdr.offsetData + (size_t)d * sizeof(float), &val, sizeof(val));
            }
            memcpy(raw + hdr.labelOffset, &label, sizeof(label));
            assert(write(f.hnsw_fd, raw, row_bytes) == (ssize_t)row_bytes);
            tids[node] = cuvs_tid_encode((uint32_t)(100 + node), (uint16_t)(1 + (node % 5)));
        }
        free(raw);
        for (int node = 0; node < N; node++)
        {
            uint32_t bytes = (uint32_t)(levels[node] * (M + 1) * sizeof(int));
            assert(write(f.hnsw_fd, &bytes, sizeof(bytes)) == sizeof(bytes));
            if (levels[node] >= 1)
            {
                const int lv1_pool[6] = {0, 4, 8, 12, 16, 20};
                int rec[1 + M];
                int cnt = 0;
                memset(rec, 0, sizeof(rec));
                for (int j = 0; j < 6 && cnt < M; j++)
                    if (lv1_pool[j] != node)
                        rec[1 + cnt++] = lv1_pool[j];
                rec[0] = cnt;
                assert(write(f.hnsw_fd, rec, sizeof(rec)) == sizeof(rec));
            }
            if (levels[node] >= 2)
            {
                int rec[1 + M];
                memset(rec, 0, sizeof(rec));
                rec[0] = 1;
                rec[1] = (node == 0) ? 8 : 0;
                assert(write(f.hnsw_fd, rec, sizeof(rec)) == sizeof(rec));
            }
        }
        tids_hdr.magic = CUVS_TIDS_MAGIC;
        tids_hdr.version = CUVS_TIDS_VERSION;
        tids_hdr.n_vecs = N;
        tids_hdr.dim = DIM;
        tids_hdr.metric = CUVS_METRIC_L2;
        tids_hdr.body_crc32 = cuvs_crc32(tids, sizeof(tids));
        assert(write(f.tids_fd, &tids_hdr, sizeof(tids_hdr)) == sizeof(tids_hdr));
        assert(write(f.tids_fd, tids, sizeof(tids)) == sizeof(tids));

        /* 3a. Direct heap build (conc_filter = NULL, heap_build = true). */
        for (int pass = 0; pass < 2; pass++)
        {
            maintenance_work_mem = (pass == 0) ? 65536 : 0;
            test_buffile_create_calls = 0;
            hnsw_location_table_init(&table, N);
            if (pass == 0)
                assert(table.rows != NULL && table.file == NULL && test_buffile_create_calls == 0);
            else
                assert(table.rows == NULL && table.file != NULL && test_buffile_create_calls == 1);
            /* Keep identical filter repair budget across both passes so we test
             * bit-for-bit parity of the location table itself. */
            maintenance_work_mem = 65536;

            assert(hnsw_file_preflight(f.hnsw_fd, f.tids_fd, N, DIM, CUVS_METRIC_L2,
                                       4, false, M, &parsed, &parsed_tids,
                                       hnsw_location_table_append, &table, NULL,
                                       error, sizeof(error)));
            assert(hnsw_location_table_rewind(&table, N));
            assert(hnsw_location_table_lookup(&table, N - 1, &last_loc));
            data_pages = hnsw_location_neigh_blkno(&last_loc);
            chain_test_reset();
            chain_test_nblocks = 0;
            hnsw_write_disk_metapage(TEST_OLD_REL, &parsed, M, DIM, data_pages,
                                     true, &table, NULL, NULL, NULL, NULL);
            hnsw_write_disk_pages(TEST_OLD_REL, f.hnsw_fd, f.tids_fd, &parsed, M, N,
                                  DIM, 4, data_pages, true, true, &table);
            assert_source_data_page_chain(data_pages);
            hnsw_location_table_close(&table);

            if (pass == 0)
            {
                mem_nblocks = chain_test_nblocks;
                assert(mem_nblocks == (size_t)data_pages + 1);
                memcpy(mem_pages, chain_test_pages, mem_nblocks * BLCKSZ);
            }
            else
            {
                assert(chain_test_nblocks == mem_nblocks);
                assert(memcmp(mem_pages, chain_test_pages, mem_nblocks * BLCKSZ) == 0);
            }
        }

        /* 3b. Concurrent filtered source build (conc_filter != NULL, heap_build = false). */
        for (int pass = 0; pass < 2; pass++)
        {
            HnswConcFilter filter;

            maintenance_work_mem = (pass == 0) ? 65536 : 0;
            test_buffile_create_calls = 0;
            hnsw_location_table_init(&table, N);
            if (pass == 0)
                assert(table.rows != NULL && table.file == NULL && test_buffile_create_calls == 0);
            else
                assert(table.rows == NULL && table.file != NULL && test_buffile_create_calls == 1);
            /* Keep identical filter repair budget across both passes so we test
             * bit-for-bit parity of the location table itself. */
            maintenance_work_mem = 65536;

            assert(hnsw_file_preflight(f.hnsw_fd, f.tids_fd, N, DIM, CUVS_METRIC_L2,
                                       4, false, 0, &parsed, &parsed_tids,
                                       NULL, NULL, NULL, error, sizeof(error)));
            hnsw_conc_filter_init(&filter, N, M, MAXM0, parsed.maxlevel,
                                  (uint32_t)parsed.enterpointNode);
            hnsw_conc_mark_dead(&filter, 0);
            hnsw_conc_mark_dead(&filter, 4);
            hnsw_conc_mark_dead(&filter, 31);
            chain_test_reset();
            hnsw_conc_build_layout_and_dead_disk(f.hnsw_fd, &parsed, M, DIM, 4,
                                                 false, &filter, &table);
            assert(hnsw_location_table_rewind(&table, N));
            assert(hnsw_location_table_lookup(&table, (uint32_t)filter.last_live_node,
                                              &last_loc));
            data_pages = hnsw_location_neigh_blkno(&last_loc);
            chain_test_reset();
            chain_test_nblocks = 0;
            hnsw_write_disk_metapage_for_entry(TEST_OLD_REL, &parsed, filter.entry_node,
                                               M, DIM, data_pages, true, &table,
                                               NULL, NULL, NULL, NULL);
            hnsw_write_disk_pages_filtered(TEST_OLD_REL, f.hnsw_fd, f.tids_fd, &parsed,
                                           M, N, DIM, 4, data_pages, true, false,
                                           &table, &filter);
            assert_source_data_page_chain(data_pages);
            hnsw_conc_filter_free(&filter);
            hnsw_location_table_close(&table);

            if (pass == 0)
            {
                mem_nblocks = chain_test_nblocks;
                assert(mem_nblocks == (size_t)data_pages + 1);
                memcpy(mem_pages, chain_test_pages, mem_nblocks * BLCKSZ);
            }
            else
            {
                assert(chain_test_nblocks == mem_nblocks);
                assert(memcmp(mem_pages, chain_test_pages, mem_nblocks * BLCKSZ) == 0);
            }
        }

        free(mem_pages);
        fixture_close(&f);
    }

    maintenance_work_mem = saved_mwm;
    puts("PASS location table in-memory budget, BufFile spill fallback, OOM fallback, and bit-for-bit page parity (heap + filtered source)");
}

/* Helper: verify top-down upper-layer reachability on ElemDesc[] from
 * (entry_node, max_level) via descending upper-layer edges only. */
static uint64_t
test_count_unreachable_upper_elems(const ElemDesc *elems, const HnswConcFilter *f)
{
    uint64_t unreachable = 0;
    uint8_t *seen;
    uint32_t *stack;
    size_t sp = 0;

    if (f->n_live == 0 || f->max_level == 0)
        return 0;
    seen = calloc((size_t)f->n_orig, 1);
    stack = malloc((size_t)f->n_orig * sizeof(uint32_t));
    assert(seen != NULL && stack != NULL);

    seen[f->entry_node] = f->max_level;
    stack[sp++] = f->entry_node;
    while (sp > 0)
    {
        uint32_t u = stack[--sp];
        uint8_t max_l = seen[u];

        for (int lv = 1; lv <= (int)max_l && lv <= elems[u].level; lv++)
        {
            int cnt = elems[u].upper_counts ? elems[u].upper_counts[lv - 1] : 0;
            const int *links = (elems[u].upper_links && elems[u].upper_links[lv - 1])
                ? elems[u].upper_links[lv - 1] : NULL;

            for (int k = 0; k < cnt && links; k++)
            {
                int v = links[k];

                assert(v >= 0 && (uint64_t)v < f->n_orig);
                assert(!hnsw_conc_is_dead(f, (uint64_t)v));
                assert(elems[v].level >= lv);
                if (seen[v] < (uint8_t)lv)
                {
                    seen[v] = (uint8_t)lv;
                    stack[sp++] = (uint32_t)v;
                }
            }
        }
    }

    for (uint64_t i = 0; i < f->n_orig; i++)
    {
        if (hnsw_conc_is_dead(f, i))
            continue;
        if (elems[i].level >= 1 && seen[i] < (uint8_t)elems[i].level)
            unreachable++;
    }
    free(seen);
    free(stack);
    return unreachable;
}

/* Helper: inspect raw PG HNSW pages written into chain_test_pages[0..data_pages]
 * and assert every structural invariant, live vectors, dead exclusion, full L0,
 * level1_unlinked==0, and top-down upper-layer reachability on disk pages. */
static void
test_verify_written_pages(uint32_t data_pages, size_t expected_live,
                          int dim, int m, uint32_t expected_entry_blk,
                          uint16_t expected_entry_off, int expected_entry_level,
                          const uint32_t *dead_heap_blks, size_t n_dead_blks,
                          uint32_t heap_blk_base, float vec_mul,
                          bool check_upper_reach)
{
    PgvHnswMeta *meta;
    uint32_t live_blks[128];
    uint16_t live_offs[128];
    uint8_t live_lvs[128];
    size_t live_seen = 0;
    size_t entry_idx = SIZE_MAX;
    int maxM0 = 2 * m;

    assert(expected_live <= 128);
    assert_source_data_page_chain(data_pages);
    meta = (PgvHnswMeta *)PageGetContents((Page)chain_test_pages[0]);
    assert(meta->entryBlkno == expected_entry_blk);
    assert(meta->entryOffno == expected_entry_off);
    assert(meta->entryLevel == expected_entry_level);
    assert(meta->insertPage == data_pages);

    for (uint32_t blk = 1; blk <= data_pages; blk++)
    {
        Page page = (Page)chain_test_pages[blk];
        OffsetNumber maxoff = PageGetMaxOffsetNumber(page);

        for (OffsetNumber off = FirstOffsetNumber; off <= maxoff; off = OffsetNumberNext(off))
        {
            ItemId iid = PageGetItemId(page, off);
            PgvHnswElemHdr *etup = (PgvHnswElemHdr *)PageGetItem(page, iid);

            if (etup->type != 1)
                continue;
            assert(etup->deleted == 0);
            assert(etup->heaptids[0].ip_posid != 0);
            {
                uint32_t hb = test_pointer_block(&etup->heaptids[0]);
                const float *vptr = (const float *)((const char *)etup + sizeof(PgvHnswElemHdr) + PGV_VEC_HEADER_SIZE);

                for (size_t d = 0; d < n_dead_blks; d++)
                    assert(hb != dead_heap_blks[d]);
                if (vec_mul > 0.0f)
                {
                    uint32_t orig_node = hb - heap_blk_base;
                    for (int k = 0; k < dim; k++)
                        assert(vptr[k] == (float)orig_node * vec_mul + (float)k);
                }
            }
            if (blk == meta->entryBlkno && off == meta->entryOffno)
            {
                assert((int)etup->level == expected_entry_level);
                entry_idx = live_seen;
            }
            live_blks[live_seen] = blk;
            live_offs[live_seen] = off;
            live_lvs[live_seen] = etup->level;
            live_seen++;
        }
    }
    assert(live_seen == expected_live && entry_idx != SIZE_MAX);

    /* Pass 2: verify every neighbor tuple and optionally check disk upper reachability. */
    {
        uint8_t seen_lv[128] = {0};
        size_t stack[128];
        size_t sp = 0;
        int lv_peers[16] = {0};

        for (size_t k = 0; k < live_seen; k++)
            for (int lv = 1; lv <= live_lvs[k] && lv < 16; lv++)
                lv_peers[lv]++;

        for (size_t idx = 0; idx < live_seen; idx++)
        {
            uint32_t blk = live_blks[idx];
            uint16_t off = live_offs[idx];
            Page page = (Page)chain_test_pages[blk];
            PgvHnswElemHdr *etup = (PgvHnswElemHdr *)PageGetItem(page, PageGetItemId(page, off));
            uint32_t nblk = test_pointer_block(&etup->neighbortid);
            OffsetNumber noff = etup->neighbortid.ip_posid;
            Page npage = (Page)chain_test_pages[nblk];
            PgvHnswNeighHdr *ntup = (PgvHnswNeighHdr *)PageGetItem(npage, PageGetItemId(npage, noff));
            PgvItemPointer *slots = (PgvItemPointer *)((char *)ntup + sizeof(*ntup));
            int lv0_target = ((int)live_seen - 1 < maxM0) ? ((int)live_seen - 1) : maxM0;
            int l0_base = etup->level * m;

            assert(nblk >= 1 && nblk <= data_pages);
            assert(ntup->type == 2 && ntup->count == (etup->level + 2) * m);
            if (lv0_target == maxM0)
                assert(slots[ntup->count - 1].ip_posid != 0);

            for (int lv = etup->level; lv >= 1; lv--)
            {
                int base = (etup->level - lv) * m;
                int lv_valid = 0;

                for (int s = 0; s < m; s++)
                {
                    if (slots[base + s].ip_posid == 0)
                        continue;
                    {
                        uint32_t tb = test_pointer_block(&slots[base + s]);
                        uint16_t to = slots[base + s].ip_posid;
                        bool matched = false;

                        assert(!(tb == blk && to == off));
                        for (size_t k = 0; k < live_seen; k++)
                        {
                            if (live_blks[k] == tb && live_offs[k] == to)
                            {
                                assert(live_lvs[k] >= lv);
                                matched = true;
                                break;
                            }
                        }
                        assert(matched);
                        for (int p = 0; p < s; p++)
                            assert(!(test_pointer_block(&slots[base + p]) == tb &&
                                     slots[base + p].ip_posid == to));
                        lv_valid++;
                    }
                }
                if (lv < 16 && lv_peers[lv] >= 2)
                    assert(lv_valid >= 1);
            }

            for (int s = 0; s < lv0_target; s++)
            {
                uint32_t tb = test_pointer_block(&slots[l0_base + s]);
                uint16_t to = slots[l0_base + s].ip_posid;
                bool matched = false;

                assert(to != 0 && !(tb == blk && to == off));
                for (size_t k = 0; k < live_seen; k++)
                {
                    if (live_blks[k] == tb && live_offs[k] == to)
                    {
                        matched = true;
                        break;
                    }
                }
                assert(matched);
                for (int p = 0; p < s; p++)
                    assert(!(test_pointer_block(&slots[l0_base + p]) == tb &&
                             slots[l0_base + p].ip_posid == to));
            }
        }

        if (check_upper_reach && expected_entry_level >= 1)
        {
            seen_lv[entry_idx] = (uint8_t)expected_entry_level;
            stack[sp++] = entry_idx;
            while (sp > 0)
            {
                size_t ui = stack[--sp];
                Page page = (Page)chain_test_pages[live_blks[ui]];
                PgvHnswElemHdr *etup = (PgvHnswElemHdr *)PageGetItem(page, PageGetItemId(page, live_offs[ui]));
                uint32_t nblk = test_pointer_block(&etup->neighbortid);
                Page npage = (Page)chain_test_pages[nblk];
                PgvHnswNeighHdr *ntup = (PgvHnswNeighHdr *)PageGetItem(npage, PageGetItemId(npage, etup->neighbortid.ip_posid));
                PgvItemPointer *slots = (PgvItemPointer *)((char *)ntup + sizeof(*ntup));

                for (int lv = seen_lv[ui]; lv >= 1; lv--)
                {
                    int base = (etup->level - lv) * m;

                    for (int s = 0; s < m; s++)
                    {
                        if (slots[base + s].ip_posid == 0)
                            continue;
                        {
                            uint32_t tb = test_pointer_block(&slots[base + s]);
                            uint16_t to = slots[base + s].ip_posid;

                            for (size_t k = 0; k < live_seen; k++)
                            {
                                if (live_blks[k] == tb && live_offs[k] == to)
                                {
                                    if (seen_lv[k] < (uint8_t)lv)
                                    {
                                        seen_lv[k] = (uint8_t)lv;
                                        stack[sp++] = k;
                                    }
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            for (size_t k = 0; k < live_seen; k++)
                if (live_lvs[k] >= 1)
                    assert(seen_lv[k] >= live_lvs[k]);
        }
    }
}

/* B1: exercise the hnswlib conversion path layout, dead-node exclusion,
 * metapage (ep/n_live/insertPage), connectivity check, and page writing. */
static void
test_conc_filter_hnswlib_path_end_to_end(void)
{
    enum { N = 28, DIM = 4, M = 4, MAXM0 = 8, MAXLV = 2 };
    const int levels[N] = {
        2, 0, 0, 0, 1, 0, 0, 0,
        2, 0, 0, 0, 1, 0, 0, 0,
        1, 0, 0, 0, 1, 0, 0, 0,
        0, 0, 0, 0
    };
    const uint32_t dead_blks[4] = {200, 204, 213, 227};
    HnswlibHeader hdr = {0};
    ElemDesc elems[N] = {{0}};
    HnswConcFilter filter;
    CuvsConnectivity conn = {0};
    size_t row_bytes = (size_t)(1 + MAXM0) * sizeof(int) +
                       (size_t)DIM * sizeof(float) + sizeof(size_t);
    char *raw = calloc(1, row_bytes);
    float vec_buf[DIM];
    int fd = make_temp_fd();
    FILE *hf;

    assert(raw != NULL);
    hdr.maxElements = hdr.curElementCount = N;
    hdr.sizeDataPerElement = row_bytes;
    hdr.offsetLevel0 = 0;
    hdr.offsetData = (size_t)(1 + MAXM0) * sizeof(int);
    hdr.labelOffset = hdr.offsetData + (size_t)DIM * sizeof(float);
    hdr.maxlevel = MAXLV;
    hdr.enterpointNode = 0; /* marked dead below */
    hdr.maxM = hdr.M = M;
    hdr.maxM0 = MAXM0;
    hdr.mult = 1.0;
    hdr.efConstruction = 64;
    assert(write(fd, &hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr));

    for (int i = 0; i < N; i++)
    {
        int cnt = MAXM0;
        size_t label = (size_t)i;

        elems[i].level = levels[i];
        elems[i].tid_encoded = cuvs_tid_encode((uint32_t)(200 + i), (uint16_t)(1 + (i % 5)));
        elems[i].lv0_count = MAXM0;
        elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
        assert(elems[i].lv0_links != NULL);
        for (int j = 0; j < MAXM0; j++)
            elems[i].lv0_links[j] = (i + j + 1) % N;

        memset(raw, 0, row_bytes);
        memcpy(raw, &cnt, sizeof(cnt));
        memcpy(raw + sizeof(cnt), elems[i].lv0_links, (size_t)MAXM0 * sizeof(int));
        for (int d = 0; d < DIM; d++)
        {
            float val = (float)i * 13.0f + (float)d;
            memcpy(raw + hdr.offsetData + (size_t)d * sizeof(float), &val, sizeof(val));
        }
        memcpy(raw + hdr.labelOffset, &label, sizeof(label));
        assert(write(fd, raw, row_bytes) == (ssize_t)row_bytes);

        if (levels[i] > 0)
        {
            const int lv1_pool[6] = {0, 4, 8, 12, 16, 20};
            elems[i].upper_links = calloc((size_t)levels[i], sizeof(int *));
            elems[i].upper_counts = calloc((size_t)levels[i], sizeof(int));
            assert(elems[i].upper_links && elems[i].upper_counts);
            elems[i].upper_links[0] = malloc((size_t)M * sizeof(int));
            assert(elems[i].upper_links[0] != NULL);
            for (int j = 0; j < 6 && elems[i].upper_counts[0] < M; j++)
                if (lv1_pool[j] != i)
                    elems[i].upper_links[0][elems[i].upper_counts[0]++] = lv1_pool[j];
            if (levels[i] >= 2)
            {
                elems[i].upper_links[1] = malloc((size_t)M * sizeof(int));
                assert(elems[i].upper_links[1] != NULL);
                elems[i].upper_links[1][0] = (i == 0) ? 8 : 0;
                elems[i].upper_counts[1] = 1;
            }
        }
    }
    free(raw);

    hf = fdopen(fd, "rb");
    assert(hf != NULL);

    hnsw_conc_filter_init(&filter, N, M, MAXM0, MAXLV, 0);
    hnsw_conc_mark_dead(&filter, 0);
    hnsw_conc_mark_dead(&filter, 4);
    hnsw_conc_mark_dead(&filter, 13);
    hnsw_conc_mark_dead(&filter, 27);
    hnsw_conc_prepare_and_repair_elems(&filter, elems, M);
    assert(filter.n_live == N - 4 && filter.entry_replaced && filter.entry_node == 8);

    chain_test_reset();
    chain_test_nblocks = 0;
    hnsw_hnswlib_layout_and_write_pages(TEST_OLD_REL, hf, &hdr, elems, N,
                                        DIM, 4, M, 64, true, &filter,
                                        vec_buf, &conn);
    assert(conn.available == CUVS_CONNECTIVITY_MEASURED);
    assert(conn.nodes == N - 4 && conn.unreachable == 0);
    assert(chain_test_nblocks == (size_t)(N - 4) + 1);
    assert(elems[0].elem_blkno == 0 && elems[4].elem_blkno == 0 &&
           elems[13].elem_blkno == 0 && elems[27].elem_blkno == 0);

    /* Excluded dead node must be rejected loudly by hnsw_lookup_elem_array. */
    {
        pid_t child = fork();
        int status = 0;
        assert(child >= 0);
        if (child == 0)
        {
            HnswNodeAddress bad;
            assert(freopen("/dev/null", "w", stderr) != NULL);
            (void)hnsw_lookup_elem_array(elems, 0, &bad);
            _exit(0);
        }
        assert(waitpid(child, &status, 0) == child);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }

    test_verify_written_pages((uint32_t)(N - 4), N - 4, DIM, M,
                              elems[filter.entry_node].elem_blkno,
                              elems[filter.entry_node].elem_offno,
                              2, dead_blks, 4, 200, 13.0f, true);

    fclose(hf);
    hnsw_conc_filter_free(&filter);
    free_elem_descs(elems, N, MAXM0);
    puts("PASS concurrent filter hnswlib path end-to-end (dead exclusion, layout, metapage, pages)");
}

/* B1: exercise the EXPORT_ADJACENCY packed path layout, dead-node exclusion,
 * metapage (ep/n_live/last_live/insertPage), connectivity check, and page writing. */
static void
test_conc_filter_cagra_ipc_path_end_to_end(void)
{
    enum { N = 32, DIM = 8, M = 4, MAXM0 = 8, MAXLV = 2 };
    const int levels[N] = {
        2, 0, 0, 0, 1, 0, 0, 0,
        2, 0, 0, 0, 1, 0, 0, 0,
        1, 0, 0, 0, 1, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0
    };
    const uint32_t dead_blks[4] = {300, 304, 315, 331};
    ElemDesc elems[N] = {{0}};
    float vecs[N * DIM];
    HnswConcFilter filter;
    CuvsConnectivity conn = {0};
    uint32_t data_pages;

    for (int i = 0; i < N; i++)
    {
        elems[i].level = levels[i];
        elems[i].tid_encoded = cuvs_tid_encode((uint32_t)(300 + i), (uint16_t)(1 + (i % 7)));
        elems[i].lv0_count = MAXM0;
        elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
        assert(elems[i].lv0_links != NULL);
        for (int j = 0; j < MAXM0; j++)
            elems[i].lv0_links[j] = (i + j + 1) % N;
        for (int d = 0; d < DIM; d++)
            vecs[i * DIM + d] = (float)i * 11.0f + (float)d;

        if (levels[i] > 0)
        {
            const int lv1_pool[6] = {0, 4, 8, 12, 16, 20};
            elems[i].upper_links = calloc((size_t)levels[i], sizeof(int *));
            elems[i].upper_counts = calloc((size_t)levels[i], sizeof(int));
            assert(elems[i].upper_links && elems[i].upper_counts);
            elems[i].upper_links[0] = malloc((size_t)M * sizeof(int));
            assert(elems[i].upper_links[0] != NULL);
            for (int j = 0; j < 6 && elems[i].upper_counts[0] < M; j++)
                if (lv1_pool[j] != i)
                    elems[i].upper_links[0][elems[i].upper_counts[0]++] = lv1_pool[j];
            if (levels[i] >= 2)
            {
                elems[i].upper_links[1] = malloc((size_t)M * sizeof(int));
                assert(elems[i].upper_links[1] != NULL);
                elems[i].upper_links[1][0] = (i == 0) ? 8 : 0;
                elems[i].upper_counts[1] = 1;
            }
        }
    }

    hnsw_conc_filter_init(&filter, N, M, MAXM0, MAXLV, 0);
    hnsw_conc_mark_dead(&filter, 0);
    hnsw_conc_mark_dead(&filter, 4);
    hnsw_conc_mark_dead(&filter, 15);
    hnsw_conc_mark_dead(&filter, 31);
    hnsw_conc_prepare_and_repair_elems(&filter, elems, M);
    assert(filter.n_live == N - 4 && filter.entry_replaced && filter.entry_node == 8);
    assert(filter.last_live_node == 30);

    chain_test_reset();
    chain_test_nblocks = 0;
    hnsw_cagra_ipc_layout_and_write_pages(TEST_OLD_REL, elems, vecs, N,
                                          DIM, 4, M, MAXM0, MAXLV, 0,
                                          64, true, &filter, &conn);
    assert(conn.available == CUVS_CONNECTIVITY_MEASURED);
    assert(conn.nodes == N - 4 && conn.unreachable == 0);
    data_pages = elems[filter.last_live_node].neigh_blkno;
    assert(data_pages >= 1 && data_pages < N - 4); /* multiple pairs packed per page */
    assert(chain_test_nblocks == (size_t)data_pages + 1);
    assert(elems[0].elem_blkno == 0 && elems[4].elem_blkno == 0 &&
           elems[15].elem_blkno == 0 && elems[31].elem_blkno == 0);

    {
        pid_t child = fork();
        int status = 0;
        assert(child >= 0);
        if (child == 0)
        {
            HnswNodeAddress bad;
            assert(freopen("/dev/null", "w", stderr) != NULL);
            (void)hnsw_lookup_elem_array(elems, 31, &bad);
            _exit(0);
        }
        assert(waitpid(child, &status, 0) == child);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }

    test_verify_written_pages(data_pages, N - 4, DIM, M,
                              elems[filter.entry_node].elem_blkno,
                              elems[filter.entry_node].elem_offno,
                              2, dead_blks, 4, 300, 11.0f, true);

    hnsw_conc_filter_free(&filter);
    free_elem_descs(elems, N, MAXM0);
    puts("PASS concurrent filter EXPORT_ADJACENCY path end-to-end (dead exclusion, packed layout, metapage, pages)");
}

/* B2 + upper-layer reachability: deterministic targeted cases covering every
 * repair branch: m2b, m3, m3b, m5, m5b, m6, m7, m8, plus top-down upper-layer
 * reachability on both in-memory ElemDesc and disk-stream paths. */
static void
test_conc_filter_repair_branches(void)
{
    /* Case A (m2b): level-0 linear fallback when 2-hop candidates are exhausted. */
    {
        enum { N = 12, M = 4, MAXM0 = 8 };
        ElemDesc elems[N] = {{0}};
        HnswConcFilter f;

        for (int i = 0; i < N; i++)
        {
            elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
            assert(elems[i].lv0_links != NULL);
            elems[i].lv0_count = MAXM0;
            for (int j = 0; j < MAXM0; j++)
                elems[i].lv0_links[j] = (i + j + 1) % N;
        }
        /* Dead nodes {1..5} point ONLY to {0..5}, so they yield 0 new live 2-hop candidates. */
        for (int d = 1; d <= 5; d++)
        {
            int c = 0;
            for (int k = 0; k <= 5; k++)
                if (k != d)
                    elems[d].lv0_links[c++] = k;
            elems[d].lv0_count = c;
        }
        elems[0].lv0_count = 8;
        for (int j = 0; j < 8; j++)
            elems[0].lv0_links[j] = j + 1; /* {1,2,3,4,5(dead), 6,7,8(live)} */

        hnsw_conc_filter_init(&f, N, M, MAXM0, 0, 0);
        for (int d = 1; d <= 5; d++)
            hnsw_conc_mark_dead(&f, (uint64_t)d);
        hnsw_conc_prepare_and_repair_elems(&f, elems, M);
        /* n_live = 7 -> lv0_target = min(6, 8) = 6; must refill {9,10,11} via linear fallback. */
        assert(elems[0].lv0_count == 6);
        assert(hnsw_conc_vec_contains_int(elems[0].lv0_links, elems[0].lv0_count, 9));
        assert(hnsw_conc_vec_contains_int(elems[0].lv0_links, elems[0].lv0_count, 10));
        assert(hnsw_conc_vec_contains_int(elems[0].lv0_links, elems[0].lv0_count, 11));
        hnsw_conc_filter_free(&f);
        free_elem_descs(elems, N, MAXM0);
    }

    /* Case B (m3 + m3b): 3-dead-node chain requiring 2 transitive-closure passes
     * at both level 0 and upper level 1 (ascending IDs: 1 -> 2 -> 3 -> 18). */
    {
        enum { N = 20, M = 2, MAXM0 = 4, MAXLV = 1 };
        ElemDesc elems[N] = {{0}};
        HnswConcFilter f;
        const int lv1_nodes[7] = {0, 1, 2, 3, 4, 5, 18};

        for (int i = 0; i < N; i++)
        {
            elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
            assert(elems[i].lv0_links != NULL);
            elems[i].lv0_count = MAXM0;
            for (int j = 0; j < MAXM0; j++)
                elems[i].lv0_links[j] = (i + j + 6) % N;
        }
        /* Level-0 dead chain: 0 -> {6,7,8,1}, 1 -> {2}, 2 -> {3}, 3 -> {18}.
         * Live nodes 4 and 5 sit right after 0 so linear fallback would pick 4, not 18. */
        elems[0].lv0_links[0] = 6; elems[0].lv0_links[1] = 7;
        elems[0].lv0_links[2] = 8; elems[0].lv0_links[3] = 1;
        elems[1].lv0_count = 1; elems[1].lv0_links[0] = 2;
        elems[2].lv0_count = 1; elems[2].lv0_links[0] = 3;
        elems[3].lv0_count = 1; elems[3].lv0_links[0] = 18;

        for (int idx = 0; idx < 7; idx++)
        {
            int u = lv1_nodes[idx];
            elems[u].level = 1;
            elems[u].upper_links = calloc(1, sizeof(int *));
            elems[u].upper_counts = calloc(1, sizeof(int));
            elems[u].upper_links[0] = malloc((size_t)M * sizeof(int));
            assert(elems[u].upper_links && elems[u].upper_counts && elems[u].upper_links[0]);
        }
        /* Upper level-1 chain: 0 -> {4, 1}, 1 -> {2}, 2 -> {3}, 3 -> {18}.
         * Keep 18 already reachable via 0 -> 4 -> 5 -> 18 so reachability patching is idle. */
        elems[0].upper_counts[0] = 2; elems[0].upper_links[0][0] = 4; elems[0].upper_links[0][1] = 1;
        elems[1].upper_counts[0] = 1; elems[1].upper_links[0][0] = 2;
        elems[2].upper_counts[0] = 1; elems[2].upper_links[0][0] = 3;
        elems[3].upper_counts[0] = 1; elems[3].upper_links[0][0] = 18;
        elems[4].upper_counts[0] = 1; elems[4].upper_links[0][0] = 5;
        elems[5].upper_counts[0] = 1; elems[5].upper_links[0][0] = 18;
        elems[18].upper_counts[0] = 1; elems[18].upper_links[0][0] = 0;

        hnsw_conc_filter_init(&f, N, M, MAXM0, MAXLV, 0);
        hnsw_conc_mark_dead(&f, 1);
        hnsw_conc_mark_dead(&f, 2);
        hnsw_conc_mark_dead(&f, 3);
        hnsw_conc_prepare_and_repair_elems(&f, elems, M);

        /* Pass 0: d2(2) learns 18 from d3(3); Pass 1: d1(1) learns 18 from d2(2). */
        assert(hnsw_conc_vec_contains_int(elems[0].lv0_links, elems[0].lv0_count, 18));
        assert(hnsw_conc_vec_contains_int(elems[0].upper_links[0], elems[0].upper_counts[0], 18));
        assert(f.upper_patch_count == 0);
        hnsw_conc_filter_free(&f);
        free_elem_descs(elems, N, MAXM0);
    }

    /* Case C (m5 + m5b): invalid lower-level live neighbor at level 1 must
     * trigger repair (m5) and be filtered out inside the repair loop (m5b). */
    {
        enum { N = 12, M = 4, MAXM0 = 8, MAXLV = 1 };
        ElemDesc elems[N] = {{0}};
        HnswConcFilter f;

        for (int i = 0; i < N; i++)
        {
            elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
            assert(elems[i].lv0_links != NULL);
            elems[i].lv0_count = MAXM0;
            for (int j = 0; j < MAXM0; j++)
                elems[i].lv0_links[j] = (i + j + 1) % N;
            if (i <= 4)
            {
                elems[i].level = 1;
                elems[i].upper_links = calloc(1, sizeof(int *));
                elems[i].upper_counts = calloc(1, sizeof(int));
                elems[i].upper_links[0] = malloc((size_t)M * sizeof(int));
                assert(elems[i].upper_links && elems[i].upper_counts && elems[i].upper_links[0]);
            }
        }
        /* Node 5 is level 0 (live); node 4 is dead (level 1). */
        elems[0].upper_counts[0] = 3;
        elems[0].upper_links[0][0] = 1; elems[0].upper_links[0][1] = 2; elems[0].upper_links[0][2] = 3;
        /* Node 1 has NO dead upper neighbors — only invalid level-0 node 5 triggers repair (m5). */
        elems[1].upper_counts[0] = 2;
        elems[1].upper_links[0][0] = 0; elems[1].upper_links[0][1] = 5;
        /* Node 2 has dead neighbor 4 AND invalid level-0 node 5 — exercises repair loop filter (m5b). */
        elems[2].upper_counts[0] = 3;
        elems[2].upper_links[0][0] = 4; elems[2].upper_links[0][1] = 5; elems[2].upper_links[0][2] = 0;
        elems[3].upper_counts[0] = 1; elems[3].upper_links[0][0] = 0;
        elems[4].upper_counts[0] = 1; elems[4].upper_links[0][0] = 3;

        hnsw_conc_filter_init(&f, N, M, MAXM0, MAXLV, 0);
        hnsw_conc_mark_dead(&f, 4);
        hnsw_conc_prepare_and_repair_elems(&f, elems, M);

        assert(!hnsw_conc_vec_contains_int(elems[1].upper_links[0], elems[1].upper_counts[0], 5));
        assert(!hnsw_conc_vec_contains_int(elems[2].upper_links[0], elems[2].upper_counts[0], 5));
        for (int u = 0; u <= 3; u++)
            for (int k = 0; k < elems[u].upper_counts[0]; k++)
                assert(elems[elems[u].upper_links[0][k]].level >= 1);
        hnsw_conc_filter_free(&f);
        free_elem_descs(elems, N, MAXM0);
    }

    /* Case D (m6 + m8): replacement entrypoint inherits dead entrypoint's live
     * upper links even when new_ep has no dead neighbors and target is already
     * reachable via another live path. */
    {
        enum { N = 12, M = 4, MAXM0 = 8, MAXLV = 1 };
        ElemDesc elems[N] = {{0}};
        HnswConcFilter f;

        for (int i = 0; i < N; i++)
        {
            elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
            assert(elems[i].lv0_links != NULL);
            elems[i].lv0_count = MAXM0;
            for (int j = 0; j < MAXM0; j++)
                elems[i].lv0_links[j] = (i + j + 1) % N;
            if (i >= 1 && i <= 4)
            {
                elems[i].level = 1;
                elems[i].upper_links = calloc(1, sizeof(int *));
                elems[i].upper_counts = calloc(1, sizeof(int));
                elems[i].upper_links[0] = malloc((size_t)M * sizeof(int));
                assert(elems[i].upper_links && elems[i].upper_counts && elems[i].upper_links[0]);
            }
        }
        /* Old entrypoint 1 (dead) links to {2, 4}; finalize picks 2 as new_ep.
         * Node 2 links ONLY to live node 3 (no dead neighbor!). 3 links to {4, 2}
         * so 4 is already reachable from 2 without reachability patching. */
        elems[1].upper_counts[0] = 2; elems[1].upper_links[0][0] = 2; elems[1].upper_links[0][1] = 4;
        elems[2].upper_counts[0] = 1; elems[2].upper_links[0][0] = 3;
        elems[3].upper_counts[0] = 2; elems[3].upper_links[0][0] = 4; elems[3].upper_links[0][1] = 2;
        elems[4].upper_counts[0] = 1; elems[4].upper_links[0][0] = 3;

        hnsw_conc_filter_init(&f, N, M, MAXM0, MAXLV, 1);
        hnsw_conc_mark_dead(&f, 1);
        hnsw_conc_prepare_and_repair_elems(&f, elems, M);

        assert(f.entry_replaced && f.entry_node == 2);
        assert(f.upper_patch_count == 0);
        assert(hnsw_conc_vec_contains_int(elems[2].upper_links[0], elems[2].upper_counts[0], 3));
        assert(hnsw_conc_vec_contains_int(elems[2].upper_links[0], elems[2].upper_counts[0], 4));
        hnsw_conc_filter_free(&f);
        free_elem_descs(elems, N, MAXM0);
    }

    /* Case E (m7): upper-level node whose sole dead neighbor only points back
     * to itself ends with out_n == 0 and must relink to a live peer. */
    {
        enum { N = 12, M = 4, MAXM0 = 8, MAXLV = 1 };
        ElemDesc elems[N] = {{0}};
        HnswConcFilter f;

        for (int i = 0; i < N; i++)
        {
            elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
            assert(elems[i].lv0_links != NULL);
            elems[i].lv0_count = MAXM0;
            for (int j = 0; j < MAXM0; j++)
                elems[i].lv0_links[j] = (i + j + 1) % N;
            if (i >= 1 && i <= 4)
            {
                elems[i].level = 1;
                elems[i].upper_links = calloc(1, sizeof(int *));
                elems[i].upper_counts = calloc(1, sizeof(int));
                elems[i].upper_links[0] = malloc((size_t)M * sizeof(int));
                assert(elems[i].upper_links && elems[i].upper_counts && elems[i].upper_links[0]);
            }
        }
        /* Entry 1 -> {3, 4} already reaches all live level-1 nodes.
         * Dead node 2 -> {3} only; live node 3 -> {2} only -> 2-hop yields only self! */
        elems[1].upper_counts[0] = 2; elems[1].upper_links[0][0] = 3; elems[1].upper_links[0][1] = 4;
        elems[2].upper_counts[0] = 1; elems[2].upper_links[0][0] = 3;
        elems[3].upper_counts[0] = 1; elems[3].upper_links[0][0] = 2;
        elems[4].upper_counts[0] = 1; elems[4].upper_links[0][0] = 1;

        hnsw_conc_filter_init(&f, N, M, MAXM0, MAXLV, 1);
        hnsw_conc_mark_dead(&f, 2);
        hnsw_conc_prepare_and_repair_elems(&f, elems, M);

        assert(f.upper_patch_count == 0);
        assert(elems[3].upper_counts[0] == 1);
        assert(elems[3].upper_links[0][0] == 1 || elems[3].upper_links[0][0] == 4);
        hnsw_conc_filter_free(&f);
        free_elem_descs(elems, N, MAXM0);
    }

    /* Case F1 (upper reachability, free-slot bridge): dead level-2 node 1 was
     * the sole descending path (0,lv2)->(1,lv2)->(1,lv1)->(3,lv1) to live node 3. */
    {
        enum { N = 16, M = 2, MAXM0 = 4, MAXLV = 2 };
        ElemDesc elems[N] = {{0}};
        HnswConcFilter f;
        CuvsConnectivity conn;

        for (int i = 0; i < N; i++)
        {
            elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
            assert(elems[i].lv0_links != NULL);
            elems[i].lv0_count = MAXM0;
            for (int j = 0; j < MAXM0; j++)
                elems[i].lv0_links[j] = (i + j + 1) % N;
            if (i <= 3)
            {
                int lv = (i <= 1) ? 2 : 1;
                elems[i].level = lv;
                elems[i].upper_links = calloc((size_t)lv, sizeof(int *));
                elems[i].upper_counts = calloc((size_t)lv, sizeof(int));
                assert(elems[i].upper_links && elems[i].upper_counts);
                for (int l = 0; l < lv; l++)
                {
                    elems[i].upper_links[l] = malloc((size_t)M * sizeof(int));
                    assert(elems[i].upper_links[l] != NULL);
                }
            }
        }
        elems[0].upper_counts[1] = 1; elems[0].upper_links[1][0] = 1;
        elems[1].upper_counts[1] = 1; elems[1].upper_links[1][0] = 0;
        elems[0].upper_counts[0] = 1; elems[0].upper_links[0][0] = 2;
        elems[2].upper_counts[0] = 1; elems[2].upper_links[0][0] = 0;
        elems[1].upper_counts[0] = 1; elems[1].upper_links[0][0] = 3;
        elems[3].upper_counts[0] = 1; elems[3].upper_links[0][0] = 2;

        hnsw_conc_filter_init(&f, N, M, MAXM0, MAXLV, 0);
        hnsw_conc_mark_dead(&f, 1);
        hnsw_conc_prepare_and_repair_elems(&f, elems, M);

        assert(f.upper_patch_count >= 1);
        assert(test_count_unreachable_upper_elems(elems, &f) == 0);
        conn = hnsw_check_elements_filtered(elems, &f);
        assert(conn.available == CUVS_CONNECTIVITY_MEASURED && conn.unreachable == 0);
        hnsw_conc_filter_free(&f);
        free_elem_descs(elems, N, MAXM0);
    }

    /* Case F2 (upper reachability, non-tree-edge replacement at M = 1):
     * {0<->1} and {2<->3} are disjoint full cycles of degree M=1. */
    {
        enum { N = 10, M = 1, MAXM0 = 2, MAXLV = 1 };
        ElemDesc elems[N] = {{0}};
        HnswConcFilter f;

        for (int i = 0; i < N; i++)
        {
            elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
            assert(elems[i].lv0_links != NULL);
            elems[i].lv0_count = MAXM0;
            elems[i].lv0_links[0] = (i + 1) % N;
            elems[i].lv0_links[1] = (i + 2) % N;
            if (i <= 4)
            {
                elems[i].level = 1;
                elems[i].upper_links = calloc(1, sizeof(int *));
                elems[i].upper_counts = calloc(1, sizeof(int));
                elems[i].upper_links[0] = malloc((size_t)M * sizeof(int));
                assert(elems[i].upper_links && elems[i].upper_counts && elems[i].upper_links[0]);
            }
        }
        elems[0].upper_counts[0] = 1; elems[0].upper_links[0][0] = 1;
        elems[1].upper_counts[0] = 1; elems[1].upper_links[0][0] = 0;
        elems[2].upper_counts[0] = 1; elems[2].upper_links[0][0] = 3;
        elems[3].upper_counts[0] = 1; elems[3].upper_links[0][0] = 2;
        elems[4].upper_counts[0] = 1; elems[4].upper_links[0][0] = 2;

        hnsw_conc_filter_init(&f, N, M, MAXM0, MAXLV, 0);
        hnsw_conc_mark_dead(&f, 4);
        hnsw_conc_prepare_and_repair_elems(&f, elems, M);

        assert(f.upper_patch_count >= 1);
        assert(test_count_unreachable_upper_elems(elems, &f) == 0);
        for (int u = 0; u <= 3; u++)
            assert(elems[u].upper_counts[0] == 1);
        hnsw_conc_filter_free(&f);
        free_elem_descs(elems, N, MAXM0);
    }

    /* Case G (disk-stream upper reachability end-to-end): same level-2 -> dead -> level-1
     * topology serialized to disk files and verified on raw PG pages. */
    {
        enum { N = 16, DIM = 4, M = 2, MAXM0 = 4, MAXLV = 2 };
        const int levels[N] = {2, 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        const uint32_t dead_blks[1] = {401};
        Fixture fx = {make_temp_fd(), make_temp_fd()};
        HnswLocationTable locations = {0};
        HnswConcFilter filter;
        HnswlibHeader hdr = {0}, parsed;
        CuvsTidsHeader tids_hdr = {0}, parsed_tids;
        CuvsConnectivity conn = {0};
        uint64_t tids[N];
        size_t row_bytes = (size_t)(1 + MAXM0) * sizeof(int) +
                           (size_t)DIM * sizeof(float) + sizeof(size_t);
        char *raw = calloc(1, row_bytes);
        char error[256] = {0};
        HnswNodeLocation last_loc, ep_loc;
        uint32_t data_pages;

        assert(raw != NULL);
        hdr.maxElements = hdr.curElementCount = N;
        hdr.sizeDataPerElement = row_bytes;
        hdr.offsetLevel0 = 0;
        hdr.offsetData = (size_t)(1 + MAXM0) * sizeof(int);
        hdr.labelOffset = hdr.offsetData + (size_t)DIM * sizeof(float);
        hdr.maxlevel = MAXLV;
        hdr.enterpointNode = 0;
        hdr.maxM = hdr.M = M;
        hdr.maxM0 = MAXM0;
        hdr.mult = 1.0;
        hdr.efConstruction = 64;
        assert(write(fx.hnsw_fd, &hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr));

        for (int node = 0; node < N; node++)
        {
            int cnt = MAXM0;
            int links[MAXM0];
            size_t label = (size_t)node;
            for (int j = 0; j < MAXM0; j++)
                links[j] = (node + j + 1) % N;
            memset(raw, 0, row_bytes);
            memcpy(raw, &cnt, sizeof(cnt));
            memcpy(raw + sizeof(cnt), links, sizeof(links));
            for (int d = 0; d < DIM; d++)
            {
                float val = (float)node * 5.0f + (float)d;
                memcpy(raw + hdr.offsetData + (size_t)d * sizeof(float), &val, sizeof(val));
            }
            memcpy(raw + hdr.labelOffset, &label, sizeof(label));
            assert(write(fx.hnsw_fd, raw, row_bytes) == (ssize_t)row_bytes);
            tids[node] = cuvs_tid_encode((uint32_t)(400 + node), 1);
        }
        free(raw);

        for (int node = 0; node < N; node++)
        {
            uint32_t bytes = (uint32_t)(levels[node] * (M + 1) * sizeof(int));
            assert(write(fx.hnsw_fd, &bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes));
            if (levels[node] >= 1)
            {
                int rec1[1 + M] = {1, 0, 0};
                if (node == 0) rec1[1] = 2;
                else if (node == 1) rec1[1] = 3;
                else if (node == 2) rec1[1] = 0;
                else if (node == 3) rec1[1] = 2;
                assert(write(fx.hnsw_fd, rec1, sizeof(rec1)) == (ssize_t)sizeof(rec1));
            }
            if (levels[node] >= 2)
            {
                int rec2[1 + M] = {1, (node == 0) ? 1 : 0, 0};
                assert(write(fx.hnsw_fd, rec2, sizeof(rec2)) == (ssize_t)sizeof(rec2));
            }
        }
        tids_hdr.magic = CUVS_TIDS_MAGIC;
        tids_hdr.version = CUVS_TIDS_VERSION;
        tids_hdr.n_vecs = N;
        tids_hdr.dim = DIM;
        tids_hdr.metric = CUVS_METRIC_L2;
        tids_hdr.body_crc32 = cuvs_crc32(tids, sizeof(tids));
        assert(write(fx.tids_fd, &tids_hdr, sizeof(tids_hdr)) == (ssize_t)sizeof(tids_hdr));
        assert(write(fx.tids_fd, tids, sizeof(tids)) == (ssize_t)sizeof(tids));

        assert(hnsw_file_preflight(fx.hnsw_fd, fx.tids_fd, N, DIM, CUVS_METRIC_L2,
                                   4, false, 0, &parsed, &parsed_tids,
                                   NULL, NULL, NULL, error, sizeof(error)));
        hnsw_location_table_init(&locations, N);
        hnsw_conc_filter_init(&filter, N, M, MAXM0, parsed.maxlevel, (uint32_t)parsed.enterpointNode);
        hnsw_conc_mark_dead(&filter, 1);
        chain_test_reset();
        hnsw_conc_build_layout_and_dead_disk(fx.hnsw_fd, &parsed, M, DIM, 4,
                                             false, &filter, &locations);
        assert(filter.upper_patch_count >= 1);
        assert(filter.upper_live_offsets == NULL); /* freed immediately after reachability */
        hnsw_check_connectivity_filtered(fx.hnsw_fd, &parsed, M, &filter,
                                         locations.mem_bytes, &conn);
        assert(conn.available == CUVS_CONNECTIVITY_MEASURED && conn.unreachable == 0);
        assert(hnsw_location_table_rewind(&locations, N));
        assert(hnsw_location_table_lookup(&locations, (uint32_t)filter.last_live_node, &last_loc));
        assert(hnsw_location_table_lookup(&locations, filter.entry_node, &ep_loc));
        data_pages = hnsw_location_neigh_blkno(&last_loc);

        chain_test_reset();
        chain_test_nblocks = 0;
        hnsw_write_disk_metapage_for_entry(TEST_OLD_REL, &parsed, filter.entry_node,
                                           M, DIM, data_pages, true, &locations,
                                           NULL, NULL, NULL, &conn);
        hnsw_write_disk_pages_filtered(TEST_OLD_REL, fx.hnsw_fd, fx.tids_fd, &parsed,
                                       M, N, DIM, 4, data_pages, true, false,
                                       &locations, &filter);
        test_verify_written_pages(data_pages, N - 1, DIM, M,
                                  ep_loc.elem_blkno, ep_loc.elem_offno, 2,
                                  dead_blks, 1, 400, 5.0f, true);

        hnsw_conc_filter_free(&filter);
        hnsw_location_table_close(&locations);
        fixture_close(&fx);
    }

    puts("PASS concurrent filter repair branches (m2b, m3, m3b, m5, m5b, m6, m7, m8, upper reachability mem+disk)");
}

/* R2: disk-stream reachability fixtures. A case is a small upper-level graph:
 * levels[node], and per upper level lv (1-based) the neighbor list of each node
 * (links[lv-1][node][0..cnt-1]). Node 0 is the entrypoint; `dead` is a
 * level-0-only node whose death switches the filter on. */
typedef struct DiskUpperCase
{
    int        n;               /* total nodes (<= 32) */
    int        m;               /* upper-level degree */
    int        max_level;
    int        dead;
    int        expect_patches;  /* exact patch count, or -1 for >= 1 */
    int        levels[32];
    int        cnt[3][32];
    int        links[3][32][4];
} DiskUpperCase;

static void
run_disk_upper_case(const DiskUpperCase *c)
{
    enum { DIM = 4 };
    const int N = c->n, M = c->m, MAXM0 = 2 * c->m;
    const uint32_t dead_blks[1] = {(uint32_t)(400 + c->dead)};
    Fixture fx = {make_temp_fd(), make_temp_fd()};
    HnswLocationTable locations = {0};
    HnswConcFilter filter;
    HnswlibHeader hdr = {0}, parsed;
    CuvsTidsHeader tids_hdr = {0}, parsed_tids;
    CuvsConnectivity conn = {0};
    uint64_t tids[32];
    size_t row_bytes = (size_t)(1 + MAXM0) * sizeof(int) +
                       (size_t)DIM * sizeof(float) + sizeof(size_t);
    char *raw = calloc(1, row_bytes);
    char error[256] = {0};
    HnswNodeLocation last_loc, ep_loc;
    uint32_t data_pages;

    assert(raw != NULL && N <= 32 && M <= 4 && c->max_level <= 3);
    hdr.maxElements = hdr.curElementCount = (size_t)N;
    hdr.sizeDataPerElement = row_bytes;
    hdr.offsetLevel0 = 0;
    hdr.offsetData = (size_t)(1 + MAXM0) * sizeof(int);
    hdr.labelOffset = hdr.offsetData + (size_t)DIM * sizeof(float);
    hdr.maxlevel = c->max_level;
    hdr.enterpointNode = 0;
    hdr.maxM = hdr.M = (size_t)M;
    hdr.maxM0 = (size_t)MAXM0;
    hdr.mult = 1.0;
    hdr.efConstruction = 64;
    assert(write(fx.hnsw_fd, &hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr));
    for (int node = 0; node < N; node++)
    {
        int cnt = MAXM0;
        int links[8];
        size_t label = (size_t)node;

        for (int j = 0; j < MAXM0; j++)
            links[j] = (node + j + 1) % N;
        memset(raw, 0, row_bytes);
        memcpy(raw, &cnt, sizeof(cnt));
        memcpy(raw + sizeof(cnt), links, (size_t)MAXM0 * sizeof(int));
        for (int d = 0; d < DIM; d++)
        {
            float val = (float)node * 5.0f + (float)d;
            memcpy(raw + hdr.offsetData + (size_t)d * sizeof(float), &val, sizeof(val));
        }
        memcpy(raw + hdr.labelOffset, &label, sizeof(label));
        assert(write(fx.hnsw_fd, raw, row_bytes) == (ssize_t)row_bytes);
        tids[node] = cuvs_tid_encode((uint32_t)(400 + node), 1);
    }
    free(raw);
    for (int node = 0; node < N; node++)
    {
        int lv = c->levels[node];
        uint32_t bytes = (uint32_t)(lv * (M + 1) * sizeof(int));

        assert(write(fx.hnsw_fd, &bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes));
        for (int l = 1; l <= lv; l++)
        {
            int rec[5] = {0, 0, 0, 0, 0};

            rec[0] = c->cnt[l - 1][node];
            for (int k = 0; k < rec[0]; k++)
                rec[1 + k] = c->links[l - 1][node][k];
            assert(write(fx.hnsw_fd, rec, (size_t)(1 + M) * sizeof(int)) ==
                   (ssize_t)((size_t)(1 + M) * sizeof(int)));
        }
    }
    tids_hdr.magic = CUVS_TIDS_MAGIC;
    tids_hdr.version = CUVS_TIDS_VERSION;
    tids_hdr.n_vecs = (uint64_t)N;
    tids_hdr.dim = DIM;
    tids_hdr.metric = CUVS_METRIC_L2;
    tids_hdr.body_crc32 = cuvs_crc32(tids, (size_t)N * sizeof(uint64_t));
    assert(write(fx.tids_fd, &tids_hdr, sizeof(tids_hdr)) == (ssize_t)sizeof(tids_hdr));
    assert(write(fx.tids_fd, tids, (size_t)N * sizeof(uint64_t)) ==
           (ssize_t)((size_t)N * sizeof(uint64_t)));

    assert(hnsw_file_preflight(fx.hnsw_fd, fx.tids_fd, (size_t)N, DIM, CUVS_METRIC_L2,
                               4, false, 0, &parsed, &parsed_tids,
                               NULL, NULL, NULL, error, sizeof(error)));
    hnsw_location_table_init(&locations, (uint64_t)N);
    hnsw_conc_filter_init(&filter, (uint64_t)N, M, MAXM0, parsed.maxlevel,
                          (uint32_t)parsed.enterpointNode);
    hnsw_conc_mark_dead(&filter, (uint64_t)c->dead);
    chain_test_reset();
    hnsw_conc_build_layout_and_dead_disk(fx.hnsw_fd, &parsed, M, DIM, 4,
                                         false, &filter, &locations);
    if (c->expect_patches >= 0)
        assert(filter.upper_patch_count == (size_t)c->expect_patches);
    else
        assert(filter.upper_patch_count >= 1);
    /* The patch array is sorted by (node, level, seq) after recording. */
    for (size_t i = 1; i < filter.upper_patch_count; i++)
    {
        const HnswConcUpperPatch *a = &filter.upper_patches[i - 1];
        const HnswConcUpperPatch *b = &filter.upper_patches[i];

        assert(a->node < b->node || (a->node == b->node && a->level < b->level));
    }
    hnsw_check_connectivity_filtered(fx.hnsw_fd, &parsed, M, &filter,
                                     locations.mem_bytes, &conn);
    assert(conn.available == CUVS_CONNECTIVITY_MEASURED && conn.unreachable == 0);
    assert(hnsw_location_table_rewind(&locations, (uint64_t)N));
    assert(hnsw_location_table_lookup(&locations, (uint32_t)filter.last_live_node, &last_loc));
    assert(hnsw_location_table_lookup(&locations, filter.entry_node, &ep_loc));
    data_pages = hnsw_location_neigh_blkno(&last_loc);

    chain_test_reset();
    chain_test_nblocks = 0;
    hnsw_write_disk_metapage_for_entry(TEST_OLD_REL, &parsed, filter.entry_node,
                                       M, DIM, data_pages, true, &locations,
                                       NULL, NULL, NULL, &conn);
    hnsw_write_disk_pages_filtered(TEST_OLD_REL, fx.hnsw_fd, fx.tids_fd, &parsed,
                                   M, N, DIM, 4, data_pages, true, false,
                                   &locations, &filter);
    /* Reachability is checked on the written pages (check_upper_reach). */
    test_verify_written_pages(data_pages, (size_t)(N - 1), DIM, M,
                              ep_loc.elem_blkno, ep_loc.elem_offno, c->max_level,
                              dead_blks, 1, 400, 5.0f, true);
    hnsw_conc_filter_free(&filter);
    hnsw_location_table_close(&locations);
    fixture_close(&fx);
}

/* Patches recorded out of (node, level) order: level 2 is recorded before
 * level 1 and both patch node 0, so the array is unsorted until the final
 * sort. Without the sort the binary search in hnsw_conc_find_upper_patch_start
 * misses the (0, level 1) patch and nodes 2..5 stay unreachable. */
static void
test_conc_filter_disk_patch_order(void)
{
    static DiskUpperCase c;

    memset(&c, 0, sizeof(c));
    c.n = 24; c.m = 2; c.max_level = 2; c.dead = 20; c.expect_patches = 3;
    {
        const int lv[10] = {2, 2, 1, 1, 1, 1, 0, 0, 2, 2};
        const int l1[10] = {1, 0, 3, 2, 5, 4, -1, -1, 9, 8};
        const int l2[10] = {1, 0, -1, -1, -1, -1, -1, -1, 9, 8};

        for (int i = 0; i < 10; i++)
        {
            c.levels[i] = lv[i];
            c.cnt[0][i] = l1[i] >= 0; c.links[0][i][0] = l1[i] >= 0 ? l1[i] : 0;
            c.cnt[1][i] = l2[i] >= 0; c.links[1][i][0] = l2[i] >= 0 ? l2[i] : 0;
        }
    }
    run_disk_upper_case(&c);
    puts("PASS concurrent filter disk patch ordering");
}

/* A source upper-level list with a repeated neighbor id: the patch slot is
 * chosen on the raw list, so the write-time list must keep the same slot
 * layout. Nodes 0..2 are full (M = 3) and node 3 is unreachable; the patch
 * replaces node 0's repeated slot. If the writer deduplicated first, the
 * patch would overwrite node 0's only link to node 2. */
static void
test_conc_filter_disk_duplicate_upper_link(void)
{
    static DiskUpperCase c;

    memset(&c, 0, sizeof(c));
    c.n = 16; c.m = 3; c.max_level = 1; c.dead = 10; c.expect_patches = -1;
    for (int i = 0; i < 4; i++)
        c.levels[i] = 1;
    c.cnt[0][0] = 3; c.links[0][0][0] = 1; c.links[0][0][1] = 1; c.links[0][0][2] = 2;
    c.cnt[0][1] = 3; c.links[0][1][0] = 0; c.links[0][1][1] = 0; c.links[0][1][2] = 0;
    c.cnt[0][2] = 3; c.links[0][2][0] = 0; c.links[0][2][1] = 0; c.links[0][2][2] = 0;
    c.cnt[0][3] = 0;
    run_disk_upper_case(&c);
    puts("PASS concurrent filter disk duplicate upper link");
}

/* B2 + #1: fixed-seed deterministic randomized property test over 2,000 graphs
 * (plus 20 disk-stream graphs), asserting zero dead/self/dup links, full L0,
 * valid upper levels, peer_unlinked == 0, valid entrypoint, and 0 unreachable
 * upper-level nodes across every single graph. */
static void
test_conc_filter_random_properties(void)
{
    uint32_t rng = 0x57425331u;
    const int m_choices[3] = {2, 4, 8};
    unsigned total_entry_replaced = 0;
    unsigned total_patched_graphs = 0;

    for (int trial = 0; trial < 2000; trial++)
    {
        int n = 6 + (int)(test_window_rand(&rng) % 59); /* 6..64 */
        int m = m_choices[test_window_rand(&rng) % 3];
        int maxM0 = 2 * m;
        int max_lv = 0;
        int ep = 0;
        ElemDesc *elems = calloc((size_t)n, sizeof(ElemDesc));
        HnswConcFilter f;
        uint32_t dead_pct = test_window_rand(&rng) % 71; /* 0..70% */
        bool kill_ep = (test_window_rand(&rng) % 2) == 0;
        bool inject_bad_lv = (trial % 10) == 0;
        int lv_peers[4] = {0, 0, 0, 0};

        assert(elems != NULL);
        for (int i = 0; i < n; i++)
        {
            uint32_t r = test_window_rand(&rng) % 100;
            int lv = (r < 4) ? 3 : (r < 14) ? 2 : (r < 34) ? 1 : 0;

            elems[i].level = lv;
            elems[i].tid_encoded = cuvs_tid_encode((uint32_t)(1000 + i), 1);
            if (lv > max_lv)
            {
                max_lv = lv;
                ep = i;
            }
            elems[i].lv0_links = malloc((size_t)maxM0 * sizeof(int));
            assert(elems[i].lv0_links != NULL);
            {
                int want = (int)(test_window_rand(&rng) % (uint32_t)(maxM0 + 1));
                int c = 0;

                for (int tries = 0; tries < want * 3 && c < want; tries++)
                {
                    int nb = (int)(test_window_rand(&rng) % (uint32_t)n);
                    if (nb != i && !hnsw_conc_vec_contains_int(elems[i].lv0_links, c, nb))
                        elems[i].lv0_links[c++] = nb;
                }
                elems[i].lv0_count = c;
            }
            if (lv > 0)
            {
                elems[i].upper_links = calloc((size_t)lv, sizeof(int *));
                elems[i].upper_counts = calloc((size_t)lv, sizeof(int));
                assert(elems[i].upper_links && elems[i].upper_counts);
                for (int l = 0; l < lv; l++)
                {
                    elems[i].upper_links[l] = malloc((size_t)m * sizeof(int));
                    assert(elems[i].upper_links[l] != NULL);
                }
            }
        }
        /* Populate upper-level links. */
        for (int i = 0; i < n; i++)
        {
            for (int lv = 1; lv <= elems[i].level; lv++)
            {
                int want = (int)(test_window_rand(&rng) % (uint32_t)(m + 1));
                int c = 0;

                for (int tries = 0; tries < want * 4 && c < want; tries++)
                {
                    int nb = (int)(test_window_rand(&rng) % (uint32_t)n);
                    if (nb == i)
                        continue;
                    if (elems[nb].level >= lv || (inject_bad_lv && c == 0 && elems[nb].level < lv))
                    {
                        if (!hnsw_conc_vec_contains_int(elems[i].upper_links[lv - 1], c, nb))
                            elems[i].upper_links[lv - 1][c++] = nb;
                    }
                }
                elems[i].upper_counts[lv - 1] = c;
            }
        }

        hnsw_conc_filter_init(&f, (uint64_t)n, m, maxM0, max_lv, (uint32_t)ep);
        for (int i = 0; i < n; i++)
        {
            if (i == ep)
            {
                if (kill_ep && dead_pct > 0)
                    hnsw_conc_mark_dead(&f, (uint64_t)i);
            }
            else if ((test_window_rand(&rng) % 100) < dead_pct)
            {
                hnsw_conc_mark_dead(&f, (uint64_t)i);
            }
        }
        hnsw_conc_prepare_and_repair_elems(&f, elems, m);

        if (f.n_live > 0)
        {
            int lv0_target = (f.n_live - 1 < (uint64_t)maxM0) ? (int)(f.n_live - 1) : maxM0;
            int obs_max_lv = 0;

            if (f.entry_replaced)
                total_entry_replaced++;
            if (f.upper_patch_count > 0)
                total_patched_graphs++;

            assert(!hnsw_conc_is_dead(&f, f.entry_node));
            for (int i = 0; i < n; i++)
            {
                if (hnsw_conc_is_dead(&f, (uint64_t)i))
                    continue;
                if (elems[i].level > obs_max_lv)
                    obs_max_lv = elems[i].level;
                for (int lv = 1; lv <= elems[i].level && lv < 4; lv++)
                    lv_peers[lv]++;
            }
            assert(elems[f.entry_node].level == obs_max_lv);
            assert((int)f.max_level == obs_max_lv);
            assert((int)f.entry_level == obs_max_lv);

            if (f.n_dead > 0)
            {
                for (int i = 0; i < n; i++)
                {
                    if (hnsw_conc_is_dead(&f, (uint64_t)i))
                        continue;
                    assert(elems[i].lv0_count == lv0_target);
                    for (int j = 0; j < elems[i].lv0_count; j++)
                    {
                        int nb = elems[i].lv0_links[j];
                        assert(nb >= 0 && nb < n && nb != i);
                        assert(!hnsw_conc_is_dead(&f, (uint64_t)nb));
                        for (int k = 0; k < j; k++)
                            assert(elems[i].lv0_links[k] != nb);
                    }
                    for (int lv = 1; lv <= elems[i].level; lv++)
                    {
                        int cnt = elems[i].upper_counts[lv - 1];
                        assert(cnt >= 0 && cnt <= m);
                        if (lv < 4 && lv_peers[lv] >= 2)
                            assert(cnt >= 1);
                        for (int j = 0; j < cnt; j++)
                        {
                            int nb = elems[i].upper_links[lv - 1][j];
                            assert(nb >= 0 && nb < n && nb != i);
                            assert(!hnsw_conc_is_dead(&f, (uint64_t)nb));
                            assert(elems[nb].level >= lv);
                            for (int k = 0; k < j; k++)
                                assert(elems[i].upper_links[lv - 1][k] != nb);
                        }
                    }
                }
                /* Top-down upper-layer reachability invariant: 0 unreachable upper nodes. */
                assert(test_count_unreachable_upper_elems(elems, &f) == 0);
            }
        }

        hnsw_conc_filter_free(&f);
        free_elem_descs(elems, (size_t)n, (size_t)maxM0);
        free(elems);
    }

    assert(total_entry_replaced > 500);
    assert(total_patched_graphs > 50);
    printf("PASS concurrent filter fixed-seed property test (2000 graphs, ep_replaced=%u, reach_patched=%u, 0 unreachable upper)\n",
           total_entry_replaced, total_patched_graphs);
}

/* #3: verify that HnswLocationTable + HnswConcFilter (dead_entries) +
 * hnsw_connectivity_workspace stay within maintenance_work_mem across
 * non-CIC and CIC paths, including tight-budget dead_entries capping and
 * node_levels binary-search fallback. */
static void
test_combined_work_mem_budget(void)
{
    int saved_mwm = maintenance_work_mem;
    bool saved_conn = cuvs_hnsw_connectivity_check;
    cuvs_hnsw_connectivity_check = true;

    /* 0. Direct reserved_bytes boundary on hnsw_location_table_init_budget. */
    {
        HnswLocationTable table;

        maintenance_work_mem = 1; /* 1024 B */
        /* 64 * 8 = 512 B == 1024 - 512 -> fits in RAM. */
        hnsw_location_table_init_budget(&table, 64, 512);
        assert(table.rows != NULL && table.file == NULL && table.mem_bytes == 512);
        hnsw_location_table_close(&table);
        /* 65 * 8 = 520 B > 1024 - 512 -> must spill to BufFile. */
        hnsw_location_table_init_budget(&table, 65, 512);
        assert(table.rows == NULL && table.file != NULL && table.mem_bytes == 0);
        hnsw_location_table_close(&table);
    }

    /* 1. Non-CIC: location table + connectivity workspace share maintenance_work_mem. */
    {
        enum { N = 256, DIM = 4, M = 2, MAXM0 = 4 };
        Fixture fx = {make_temp_fd(), make_temp_fd()};
        HnswlibHeader hdr = {0}, parsed;
        CuvsTidsHeader tids_hdr = {0}, parsed_tids;
        HnswLocationTable table;
        CuvsConnectivity c;
        size_t row_bytes = (size_t)(1 + MAXM0) * sizeof(int) +
                           (size_t)DIM * sizeof(float) + sizeof(size_t);
        char *raw = calloc(1, row_bytes);
        uint64_t tids[N];
        char error[256] = {0};

        assert(raw != NULL);
        hdr.maxElements = hdr.curElementCount = N;
        hdr.sizeDataPerElement = row_bytes;
        hdr.offsetData = (size_t)(1 + MAXM0) * sizeof(int);
        hdr.labelOffset = hdr.offsetData + (size_t)DIM * sizeof(float);
        hdr.maxM = hdr.M = M;
        hdr.maxM0 = MAXM0;
        hdr.mult = 1.0;
        hdr.efConstruction = 32;
        assert(write(fx.hnsw_fd, &hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr));
        for (int i = 0; i < N; i++)
        {
            int cnt = 2;
            int links[MAXM0] = {(i + 1) % N, (i + 2) % N, 0, 0};
            size_t label = (size_t)i;
            memset(raw, 0, row_bytes);
            memcpy(raw, &cnt, sizeof(cnt));
            memcpy(raw + sizeof(cnt), links, sizeof(links));
            memcpy(raw + hdr.labelOffset, &label, sizeof(label));
            assert(write(fx.hnsw_fd, raw, row_bytes) == (ssize_t)row_bytes);
            tids[i] = cuvs_tid_encode((uint32_t)(500 + i), 1);
        }
        free(raw);
        for (int i = 0; i < N; i++)
        {
            uint32_t zero = 0;
            assert(write(fx.hnsw_fd, &zero, sizeof(zero)) == (ssize_t)sizeof(zero));
        }
        tids_hdr.magic = CUVS_TIDS_MAGIC;
        tids_hdr.version = CUVS_TIDS_VERSION;
        tids_hdr.n_vecs = N;
        tids_hdr.dim = DIM;
        tids_hdr.metric = CUVS_METRIC_L2;
        tids_hdr.body_crc32 = cuvs_crc32(tids, sizeof(tids));
        assert(write(fx.tids_fd, &tids_hdr, sizeof(tids_hdr)) == (ssize_t)sizeof(tids_hdr));
        assert(write(fx.tids_fd, tids, sizeof(tids)) == (ssize_t)sizeof(tids));

        /* locations = 256 * 8 = 2048 B; connectivity workspace = 256 * 29 = 7424 B;
         * sum = 9472 B > 8 KiB, so with budget = 8 KiB connectivity must spill! */
        maintenance_work_mem = 8;
        hnsw_location_table_init_budget(&table, N, 0);
        assert(table.rows != NULL && table.mem_bytes == N * sizeof(HnswNodeLocation));
        assert(hnsw_file_preflight(fx.hnsw_fd, fx.tids_fd, N, DIM, CUVS_METRIC_L2,
                                   4, true, 0, &parsed, &parsed_tids,
                                   hnsw_location_table_append, &table, NULL,
                                   error, sizeof(error)));
        hnsw_connectivity_reserved_bytes = table.mem_bytes;
        hnsw_check_connectivity(fx.hnsw_fd, &parsed, &c);
        hnsw_connectivity_reserved_bytes = 0;
        assert(c.available == CUVS_CONNECTIVITY_MEASURED && c.unreachable == 0);
        assert(c.spilled == 1); /* 2048 + 7424 > 8192 -> spilled! */
        assert(table.mem_bytes <= (uint64_t)maintenance_work_mem * 1024ULL);
        hnsw_location_table_close(&table);

        /* With budget = 16 KiB, 2048 + 7424 = 9472 <= 16384 -> both stay in RAM. */
        maintenance_work_mem = 16;
        hnsw_location_table_init_budget(&table, N, 0);
        assert(table.rows != NULL && table.mem_bytes == N * sizeof(HnswNodeLocation));
        hnsw_connectivity_reserved_bytes = table.mem_bytes;
        hnsw_check_connectivity(fx.hnsw_fd, &parsed, &c);
        hnsw_connectivity_reserved_bytes = 0;
        assert(c.available == CUVS_CONNECTIVITY_MEASURED && c.unreachable == 0);
        assert(c.spilled == 0);
        hnsw_location_table_close(&table);
        fixture_close(&fx);
    }

    /* 2. CIC: combined budget across locations + conc_filter (dead_entries) + connectivity. */
    {
        enum { N = 128, DIM = 4, M = 4, MAXM0 = 8, MAXLV = 1, NDEAD = 20 };
        Fixture fx = {make_temp_fd(), make_temp_fd()};
        HnswlibHeader hdr = {0}, parsed;
        CuvsTidsHeader tids_hdr = {0}, parsed_tids;
        size_t row_bytes = (size_t)(1 + MAXM0) * sizeof(int) +
                           (size_t)DIM * sizeof(float) + sizeof(size_t);
        char *raw = calloc(1, row_bytes);
        uint64_t tids[N];
        char error[256] = {0};

        assert(raw != NULL);
        hdr.maxElements = hdr.curElementCount = N;
        hdr.sizeDataPerElement = row_bytes;
        hdr.offsetData = (size_t)(1 + MAXM0) * sizeof(int);
        hdr.labelOffset = hdr.offsetData + (size_t)DIM * sizeof(float);
        hdr.maxlevel = MAXLV;
        hdr.enterpointNode = 0;
        hdr.maxM = hdr.M = M;
        hdr.maxM0 = MAXM0;
        hdr.mult = 1.0;
        hdr.efConstruction = 64;
        assert(write(fx.hnsw_fd, &hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr));
        for (int i = 0; i < N; i++)
        {
            int cnt = MAXM0;
            int links[MAXM0];
            size_t label = (size_t)i;
            for (int j = 0; j < MAXM0; j++)
                links[j] = (i + j + 1) % N;
            memset(raw, 0, row_bytes);
            memcpy(raw, &cnt, sizeof(cnt));
            memcpy(raw + sizeof(cnt), links, sizeof(links));
            memcpy(raw + hdr.labelOffset, &label, sizeof(label));
            assert(write(fx.hnsw_fd, raw, row_bytes) == (ssize_t)row_bytes);
            tids[i] = cuvs_tid_encode((uint32_t)(600 + i), 1);
        }
        free(raw);
        for (int i = 0; i < N; i++)
        {
            int lv = (i % 8 == 0) ? 1 : 0;
            uint32_t bytes = (uint32_t)(lv * (M + 1) * sizeof(int));
            assert(write(fx.hnsw_fd, &bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes));
            if (lv == 1)
            {
                int rec[1 + M] = {2, (i + 8) % N, (i + 16) % N, 0, 0};
                assert(write(fx.hnsw_fd, rec, sizeof(rec)) == (ssize_t)sizeof(rec));
            }
        }
        tids_hdr.magic = CUVS_TIDS_MAGIC;
        tids_hdr.version = CUVS_TIDS_VERSION;
        tids_hdr.n_vecs = N;
        tids_hdr.dim = DIM;
        tids_hdr.metric = CUVS_METRIC_L2;
        tids_hdr.body_crc32 = cuvs_crc32(tids, sizeof(tids));
        assert(write(fx.tids_fd, &tids_hdr, sizeof(tids_hdr)) == (ssize_t)sizeof(tids_hdr));
        assert(write(fx.tids_fd, tids, sizeof(tids)) == (ssize_t)sizeof(tids));
        assert(hnsw_file_preflight(fx.hnsw_fd, fx.tids_fd, N, DIM, CUVS_METRIC_L2,
                                   4, false, 0, &parsed, &parsed_tids,
                                   NULL, NULL, NULL, error, sizeof(error)));

        /* (a) Ample budget (64 MB): all three stay in RAM. */
        {
            HnswLocationTable table;
            HnswConcFilter filter;
            CuvsConnectivity c;
            uint64_t loc_res = 0, conc_bud = 0;

            maintenance_work_mem = 65536;
            hnsw_conc_filter_init(&filter, N, M, MAXM0, MAXLV, 0);
            for (int d = 0; d < NDEAD; d++)
                hnsw_conc_mark_dead(&filter, (uint64_t)(d * 3));
            hnsw_plan_conc_memory_budget(N, &filter, &loc_res, &conc_bud);
            hnsw_location_table_init_budget(&table, N, loc_res);
            hnsw_conc_filter_set_budget(&filter, hnsw_work_mem_budget_bytes() - table.mem_bytes);
            chain_test_reset();
            hnsw_conc_build_layout_and_dead_disk(fx.hnsw_fd, &parsed, M, DIM, 4, false, &filter, &table);
            hnsw_check_connectivity_filtered(fx.hnsw_fd, &parsed, M, &filter, table.mem_bytes, &c);
            assert(table.rows != NULL && table.mem_bytes == N * sizeof(HnswNodeLocation));
            assert(filter.dead_filled == NDEAD && filter.node_levels != NULL);
            assert(c.available == CUVS_CONNECTIVITY_MEASURED && c.spilled == 0 && c.unreachable == 0);
            assert(table.mem_bytes + filter.mem_bytes <= hnsw_work_mem_budget_bytes());
            hnsw_conc_filter_free(&filter);
            hnsw_location_table_close(&table);
        }

        /* (b) Tight budget (1 KiB): locations spills to BufFile, dead_entries is
         * capped within 1 KiB, connectivity spills, yet pages remain 100% valid. */
        {
            HnswLocationTable table;
            HnswConcFilter filter;
            CuvsConnectivity c;
            uint64_t loc_res = 0, conc_bud = 0;
            uint64_t total_bud;
            HnswNodeLocation last_loc, ep_loc;
            uint32_t data_pages;
            uint32_t dead_blks[NDEAD];

            maintenance_work_mem = 1; /* 1024 B */
            total_bud = hnsw_work_mem_budget_bytes();
            hnsw_conc_filter_init(&filter, N, M, MAXM0, MAXLV, 0);
            for (int d = 0; d < NDEAD; d++)
            {
                hnsw_conc_mark_dead(&filter, (uint64_t)(d * 3));
                dead_blks[d] = (uint32_t)(600 + d * 3);
            }
            hnsw_plan_conc_memory_budget(N, &filter, &loc_res, &conc_bud);
            hnsw_location_table_init_budget(&table, N, loc_res);
            assert(table.rows == NULL && table.file != NULL && table.mem_bytes == 0);
            hnsw_conc_filter_set_budget(&filter, total_bud - table.mem_bytes);
            chain_test_reset();
            hnsw_conc_build_layout_and_dead_disk(fx.hnsw_fd, &parsed, M, DIM, 4, false, &filter, &table);
            assert(filter.dead_filled < NDEAD);
            assert(table.mem_bytes + filter.mem_bytes <= total_bud);
            hnsw_check_connectivity_filtered(fx.hnsw_fd, &parsed, M, &filter, table.mem_bytes, &c);
            assert(c.available == CUVS_CONNECTIVITY_MEASURED && c.spilled == 1);
            assert(hnsw_location_table_rewind(&table, N));
            assert(hnsw_location_table_lookup(&table, (uint32_t)filter.last_live_node, &last_loc));
            assert(hnsw_location_table_lookup(&table, filter.entry_node, &ep_loc));
            data_pages = hnsw_location_neigh_blkno(&last_loc);
            chain_test_reset();
            chain_test_nblocks = 0;
            hnsw_write_disk_metapage_for_entry(TEST_OLD_REL, &parsed, filter.entry_node,
                                               M, DIM, data_pages, true, &table,
                                               NULL, NULL, NULL, &c);
            hnsw_write_disk_pages_filtered(TEST_OLD_REL, fx.hnsw_fd, fx.tids_fd, &parsed,
                                           M, N, DIM, 4, data_pages, true, false,
                                           &table, &filter);
            test_verify_written_pages(data_pages, N - NDEAD, DIM, M,
                                      ep_loc.elem_blkno, ep_loc.elem_offno,
                                      filter.entry_level, dead_blks, NDEAD, 600, 0.0f, false);
            hnsw_conc_filter_free(&filter);
            hnsw_location_table_close(&table);
        }

        /* (c) Mid budget (5 KiB): locations (1 KiB) fits in <= total/2 while
         * dead_entries (~2 KiB) + connectivity (~3.8 KiB) exceeds total ->
         * locations + conc_filter stay in RAM <= 5 KiB and connectivity spills. */
        {
            HnswLocationTable table;
            HnswConcFilter filter;
            CuvsConnectivity c;
            uint64_t loc_res = 0, conc_bud = 0;
            uint64_t total_bud;

            maintenance_work_mem = 5; /* 5120 B */
            total_bud = hnsw_work_mem_budget_bytes();
            hnsw_conc_filter_init(&filter, N, M, MAXM0, MAXLV, 0);
            for (int d = 0; d < NDEAD; d++)
                hnsw_conc_mark_dead(&filter, (uint64_t)(d * 3));
            hnsw_plan_conc_memory_budget(N, &filter, &loc_res, &conc_bud);
            hnsw_location_table_init_budget(&table, N, loc_res);
            assert(table.rows != NULL && table.mem_bytes == N * sizeof(HnswNodeLocation));
            hnsw_conc_filter_set_budget(&filter, total_bud - table.mem_bytes);
            chain_test_reset();
            hnsw_conc_build_layout_and_dead_disk(fx.hnsw_fd, &parsed, M, DIM, 4, false, &filter, &table);
            assert(table.mem_bytes + filter.mem_bytes <= total_bud);
            hnsw_check_connectivity_filtered(fx.hnsw_fd, &parsed, M, &filter, table.mem_bytes, &c);
            assert(c.available == CUVS_CONNECTIVITY_MEASURED && c.spilled == 1);
            hnsw_conc_filter_free(&filter);
            hnsw_location_table_close(&table);
        }

        /* (d) The connectivity workspace is charged for BOTH the filter and the
         * location table. Pick the one budget (multiple of 1 KiB) where the
         * workspace fits beside the filter alone but not beside the filter plus
         * the 1 KiB location table: it must spill. */
        {
            HnswLocationTable table;
            HnswConcFilter filter;
            CuvsConnectivity c;
            uint64_t loc_res = 0, conc_bud = 0, aux, ws, k_kb;

            maintenance_work_mem = 65536;
            hnsw_conc_filter_init(&filter, N, M, MAXM0, MAXLV, 0);
            for (int d = 0; d < NDEAD; d++)
                hnsw_conc_mark_dead(&filter, (uint64_t)(d * 3));
            hnsw_plan_conc_memory_budget(N, &filter, &loc_res, &conc_bud);
            hnsw_location_table_init_budget(&table, N, loc_res);
            assert(table.rows != NULL && table.mem_bytes == N * sizeof(HnswNodeLocation));
            hnsw_conc_filter_set_budget(&filter, hnsw_work_mem_budget_bytes() - table.mem_bytes);
            chain_test_reset();
            hnsw_conc_build_layout_and_dead_disk(fx.hnsw_fd, &parsed, M, DIM, 4, false, &filter, &table);
            aux = ((filter.n_live * 17 + 7) & ~(uint64_t)7);
            ws = aux + filter.n_orig * sizeof(size_t) +
                 (filter.n_live + filter.n_orig) * sizeof(uint32_t);
            k_kb = (ws + filter.mem_bytes + 1023) / 1024;
            assert(k_kb * 1024 >= ws + filter.mem_bytes);
            assert(k_kb * 1024 < ws + filter.mem_bytes + table.mem_bytes);
            maintenance_work_mem = (int)k_kb;
            hnsw_check_connectivity_filtered(fx.hnsw_fd, &parsed, M, &filter, table.mem_bytes, &c);
            assert(c.available == CUVS_CONNECTIVITY_MEASURED && c.spilled == 1);
            /* One more KiB makes room for all three: no spill. */
            maintenance_work_mem = (int)k_kb + 1;
            hnsw_check_connectivity_filtered(fx.hnsw_fd, &parsed, M, &filter, table.mem_bytes, &c);
            assert(c.available == CUVS_CONNECTIVITY_MEASURED && c.spilled == 0);
            hnsw_conc_filter_free(&filter);
            hnsw_location_table_close(&table);
        }

        fixture_close(&fx);
    }

    /* 3. node_levels binary-search fallback when budget is too small for node_levels. */
    {
        enum { N = 256, M = 2, MAXM0 = 4, MAXLV = 1 };
        ElemDesc elems[N] = {{0}};
        HnswConcFilter f;

        for (int i = 0; i < N; i++)
        {
            elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
            assert(elems[i].lv0_links != NULL);
            elems[i].lv0_count = MAXM0;
            for (int j = 0; j < MAXM0; j++)
                elems[i].lv0_links[j] = (i + j + 1) % N;
            if (i <= 3)
            {
                elems[i].level = 1;
                elems[i].upper_links = calloc(1, sizeof(int *));
                elems[i].upper_counts = calloc(1, sizeof(int));
                elems[i].upper_links[0] = malloc((size_t)M * sizeof(int));
                assert(elems[i].upper_links && elems[i].upper_counts && elems[i].upper_links[0]);
            }
        }
        elems[0].upper_counts[0] = 2; elems[0].upper_links[0][0] = 1; elems[0].upper_links[0][1] = 2;
        elems[1].upper_counts[0] = 2; elems[1].upper_links[0][0] = 0; elems[1].upper_links[0][1] = 10; /* level-0 invalid! */
        elems[2].upper_counts[0] = 1; elems[2].upper_links[0][0] = 0;
        elems[3].upper_counts[0] = 1; elems[3].upper_links[0][0] = 0;

        hnsw_conc_filter_init(&f, N, M, MAXM0, MAXLV, 0);
        /* Budget 160 B: fits dead_bits(32) + meta(28) + upper_live_nodes(64) = 124 B,
         * but skips node_levels(256 B) so binary-search fallback must run. */
        hnsw_conc_filter_set_budget(&f, 160);
        hnsw_conc_mark_dead(&f, 3);
        hnsw_conc_prepare_and_repair_elems(&f, elems, M);
        assert(f.node_levels == NULL && !f.upper_live_truncated);
        assert(f.mem_bytes <= 160);
        assert(!hnsw_conc_vec_contains_int(elems[1].upper_links[0], elems[1].upper_counts[0], 10));
        assert(hnsw_conc_live_node_level(&f, 0) == 1 && hnsw_conc_live_node_level(&f, 10) == 0);
        hnsw_conc_filter_free(&f);
        free_elem_descs(elems, N, MAXM0);
    }

    maintenance_work_mem = saved_mwm;
    cuvs_hnsw_connectivity_check = saved_conn;
    puts("PASS combined maintenance_work_mem budget (locations + conc_filter dead_entries + connectivity workspace)");
}

/* R2: budget wiring that only shows in results at a boundary.
 * (1) hnsw_conc_record_upper_patch charges the transient BFS scratch together
 *     with the patch-array growth.
 * (2) The in-memory filtered connectivity check charges the filter's own
 *     memory to the connectivity workspace. */
static void
test_conc_budget_boundaries(void)
{
    int saved_mwm = maintenance_work_mem;
    bool saved_conn = cuvs_hnsw_connectivity_check;

    cuvs_hnsw_connectivity_check = true;

    /* (1) patch-array growth plus transient scratch against the budget. */
    {
        HnswConcFilter f;
        uint64_t grow = 16ULL * sizeof(HnswConcUpperPatch);
        uint64_t transient = 100;

        maintenance_work_mem = 65536;
        hnsw_conc_filter_init(&f, 8, 2, 4, 1, 0);
        f.mem_budget_bytes = f.mem_bytes + grow + transient - 1;
        assert(!hnsw_conc_record_upper_patch(&f, 0, 1, 0, 1, 0, transient));
        assert(f.upper_patch_count == 0 && f.upper_patches == NULL);
        f.mem_budget_bytes = f.mem_bytes + grow + transient;
        assert(hnsw_conc_record_upper_patch(&f, 0, 1, 0, 1, 0, transient));
        assert(f.upper_patch_count == 1);
        hnsw_conc_filter_free(&f);
    }

    /* (2) in-memory filtered connectivity: workspace + filter memory. */
    {
        enum { N = 2048, M = 2, MAXM0 = 4, MAXLV = 1 };
        ElemDesc *elems = calloc(N, sizeof(ElemDesc));
        HnswConcFilter f;
        CuvsConnectivity c;
        uint64_t aux, ws, k_kb;

        assert(elems != NULL);
        for (int i = 0; i < N; i++)
        {
            elems[i].lv0_links = malloc((size_t)MAXM0 * sizeof(int));
            assert(elems[i].lv0_links != NULL);
            elems[i].lv0_count = MAXM0;
            for (int j = 0; j < MAXM0; j++)
                elems[i].lv0_links[j] = (i + j + 1) % N;
            if (i <= 3)
            {
                elems[i].level = 1;
                elems[i].upper_links = calloc(1, sizeof(int *));
                elems[i].upper_counts = calloc(1, sizeof(int));
                elems[i].upper_links[0] = malloc((size_t)M * sizeof(int));
                assert(elems[i].upper_links && elems[i].upper_counts && elems[i].upper_links[0]);
                elems[i].upper_counts[0] = 1;
                elems[i].upper_links[0][0] = (i + 1) % 4;
            }
        }
        maintenance_work_mem = 65536;
        hnsw_conc_filter_init(&f, N, M, MAXM0, MAXLV, 0);
        hnsw_conc_mark_dead(&f, 1000);
        hnsw_conc_prepare_and_repair_elems(&f, elems, M);
        aux = ((f.n_live * 17 + 7) & ~(uint64_t)7);
        ws = aux + (f.n_live + f.n_orig) * sizeof(uint32_t);
        assert(f.mem_bytes > 1024);
        k_kb = (ws + 1023) / 1024;
        /* The workspace fits alone but not next to the filter's memory. */
        assert(k_kb * 1024 >= ws && k_kb * 1024 < ws + f.mem_bytes);
        maintenance_work_mem = (int)k_kb;
        c = hnsw_check_elements_filtered(elems, &f);
        assert(c.available == CUVS_CONNECTIVITY_MEASURED && c.unreachable == 0);
        assert(c.spilled == 1);
        maintenance_work_mem = (int)((ws + f.mem_bytes + 1023) / 1024) + 1;
        c = hnsw_check_elements_filtered(elems, &f);
        assert(c.available == CUVS_CONNECTIVITY_MEASURED && c.spilled == 0);
        hnsw_conc_filter_free(&f);
        free_elem_descs(elems, N, MAXM0);
        free(elems);
    }

    maintenance_work_mem = saved_mwm;
    cuvs_hnsw_connectivity_check = saved_conn;
    puts("PASS concurrent budget boundaries (patch transient, filtered connectivity reservation)");
}

int
main(int argc, char **argv)
{
    /* HNSW_WINDOW_TESTS_ONLY=1 runs only the read-window tests, so a fault
     * in an earlier fixture cannot hide their result. */
    if (getenv("HNSW_WINDOW_TESTS_ONLY") != NULL)
    {
        test_read_window_matches_direct_reads();
        test_row_reader_reserves_records();
        puts("hnsw read-window tests: ok");
        return 0;
    }
    if(argc==3 && (strcmp(argv[1],"--connectivity-file")==0 || strcmp(argv[1],"--connectivity-file-spill")==0)) {
        if(strcmp(argv[1],"--connectivity-file-spill")==0)maintenance_work_mem=1;
        int fd=open(argv[2],O_RDONLY);HnswlibHeader h;CuvsConnectivity c;
        assert(fd>=0 && pread(fd,&h,sizeof(h),0)==sizeof(h));
        for(int i=0;i<3;i++) {
            hnsw_check_connectivity(fd,&h,&c);
            printf("{\"rows\":%llu,\"available\":%u,\"unreachable\":%llu,\"wcc\":%llu,\"us\":%llu,\"spilled\":%u}\n",
                (unsigned long long)c.nodes,c.available,(unsigned long long)c.unreachable,
                (unsigned long long)c.wcc_all,(unsigned long long)c.elapsed_us,c.spilled);
            assert(c.available);
        }
        close(fd);return 0;
    }
    test_connectivity_file_path();
    test_connectivity_guc_off();
    test_stored_policy_versions();
    test_ace_readback_metapage_roundtrip();
    test_valid_flat_and_original_labels();
    test_index_estimate_matches_the_88m_layout();
    test_valid_hierarchy();
    test_disk_location_layout();
    test_empty_page_images();
    test_packed_page_geometry();
    test_legacy_writer_page_chains();
    test_hierarchical_preflight_packs_locations();
    test_disk_writer_page_chain();
    test_batched_data_page_publication();
    test_hierarchical_packing_cursor_bounds();
    test_packing_cursor_splits_large_pairs();
    test_packed_writer_split_pairs();
    test_hierarchical_native_packing_shapes();
    test_pgvector_page_version_range();
    test_build_phase_names();
    test_buffered_location_table_contract();
    test_location_readback_interrupt();
    test_address_formula_independent_of_levels(false);
    test_address_formula_independent_of_levels(true);
    test_address_readback_rejects_changed_and_short_file();
    test_address_single_page_and_out_of_range();
    test_disk_location_table_roundtrip();
    test_rejects_count_dimension_metric_and_version_mismatch();
    test_rejects_bad_crc_and_truncated_inputs();
    test_rejects_invalid_heap_tid_offset_and_tids_size();
    test_rejects_invalid_offsets_labels_and_links();
    test_rejects_malformed_upper_links_and_overflow();
    test_read_window_matches_direct_reads();
    test_row_reader_reserves_records();
    test_conc_filter_2hop_and_chains();
    test_conc_filter_disk_pages_end_to_end();
    test_conc_filter_hnswlib_path_end_to_end();
    test_conc_filter_cagra_ipc_path_end_to_end();
    test_conc_filter_repair_branches();
    test_conc_filter_disk_patch_order();
    test_conc_filter_disk_duplicate_upper_link();
    test_conc_filter_random_properties();
    test_location_table_memory_and_spill();
    test_combined_work_mem_budget();
    test_conc_budget_boundaries();
    puts("hnsw converter preflight fixtures: ok");
    return 0;
}
