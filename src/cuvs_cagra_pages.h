#ifndef CUVS_CAGRA_PAGES_H
#define CUVS_CAGRA_PAGES_H

#include "access/amapi.h"
#include "access/xlogdefs.h"
#include "storage/bufmgr.h"
#include "utils/rel.h"

bool cuvs_index_is_ivfpq(Relation indexRel);
bool cuvs_shard_policy_page(Relation index);

static inline bool
cuvs_cagra_has_pages(Relation index)
{
    /* A legacy write-policy page is not a CAGRA metapage. */
    return RelationGetNumberOfBlocks(index) != 0 && !cuvs_index_is_ivfpq(index) &&
           !cuvs_shard_policy_page(index);
}

typedef struct CuvsCagraRelCache
{
    bool        page_format;
    bool        stale_sent;
    /* the build identity of a legacy build (pg_cuvs.c, cuvs_build_current_ex), judged once per relcache life */
    bool        identity_checked;    /* identity_current holds a result */
    bool        identity_current;
    int         identity_reason;     /* CuvsIdentityReason of that result */
    bool        identity_noticed;    /* the NOTICE for a build that is not current was considered in this relcache life */
#ifdef CUVS_PAGE_FORMAT
    uint64      index_nonce;
    BlockNumber tail;
    int         dim;
    bool        pending_vectors;
#endif
} CuvsCagraRelCache;

CuvsCagraRelCache *cuvs_cagra_relation_cache(Relation index);
void cuvs_cagra_require_legacy(Relation index);

#ifdef CUVS_PAGE_FORMAT
#include "storage/bufpage.h"

#define CUVS_CAGRA_PAGE_MAGIC 0x43565047U
#define CUVS_CAGRA_REINDEX_REQUIRED 1U  /* reserved across all format versions */
#define CUVS_CAGRA_PAGE_MAJOR 0   /* development format, never accepted by a release */
#define CUVS_CAGRA_PAGE_EXTENT 64
#define CUVS_CAGRA_PAGE_DIR 1950
#define CUVS_CAGRA_TIDS_PER_PAGE 1357
#define CUVS_CAGRA_SLOTS_PER_EXTENT (CUVS_CAGRA_PAGE_EXTENT * CUVS_CAGRA_TIDS_PER_PAGE)
#define CUVS_CAGRA_PENDING_PER_PAGE 1356
#define CUVS_CAGRA_PENDING_VECTOR 2U

/* WAL fold log layout shared by publication and ACK recovery. */
#define CUVS_PAGE_FOLDLOG 3

typedef struct CuvsCagraFoldPage
{
    uint16      kind;
    uint16      flags;
    uint32      count;
    BlockNumber next;
} CuvsCagraFoldPage;

typedef struct CuvsCagraFoldRecord
{
    uint64      graph_nonce;
    uint64      n_slots;
    uint64      folded;
} CuvsCagraFoldRecord;

#define CUVS_CAGRA_FOLD_RECORDS_PER_PAGE \
    ((BLCKSZ - MAXALIGN(SizeOfPageHeaderData) - MAXALIGN(sizeof(CuvsCagraFoldPage))) / \
     sizeof(CuvsCagraFoldRecord))

typedef struct CuvsCagraMeta
{
    uint32      magic;
    uint16      major;
    uint16      minor;
    uint32      flags;
    uint32      dim;
    uint32      metric;
    uint64      index_nonce;
    uint64      base_nonce;
    uint64      graph_nonce;
    uint64      n_slots;
    uint64      folded;
    uint64      base_slots;
    uint64      delete_generation;
    uint64      dead_slots;
    BlockNumber pending_head;
    BlockNumber pending_tail;
    BlockNumber foldlog_head;
    BlockNumber foldlog_tail;
    BlockNumber foldlog_spare;
    uint32      n_extents;
    BlockNumber extent_reclaim_from; /* first block to inspect for orphaned extents */
    uint64      last_fold_xid;
    int64       last_fold_time;
    BlockNumber extents[CUVS_CAGRA_PAGE_DIR];
    /* Fields below follow the directory. A metapage written before they
     * existed ends at extents[] and reads them as zero. */
    uint64      pending_origin; /* pending page position of logical position 0 */
    uint64      compact_count;  /* published compaction rebuilds */
    uint64      retire_xid;     /* full XID of the rebuild that last retired a base */
    TimestampTz last_compact_time; /* publication of the last rebuild; 0 if none */
    uint32      graph_degree; /* actual width of the published graph; 0 if unknown */
} CuvsCagraMeta;

/* The metapage prefix every page-format index has. */
#define CUVS_CAGRA_META_V0_SIZE offsetof(CuvsCagraMeta, pending_origin)

uint64 cuvs_cagra_nonce(void);
uint64 cuvs_cagra_pg_boot_id(void);
uint64 cuvs_cagra_pg_boot_started_us(void);
bool cuvs_cagra_read_meta(Relation index, CuvsCagraMeta *meta);
/* Given a locked CAGRA index, inspect only the common metapage prefix. */
bool cuvs_cagra_reindex_required(Relation index);

typedef enum CuvsCagraSlotResult
{
    CUVS_CAGRA_SLOT_BAD,
    CUVS_CAGRA_SLOT_DEAD,
    CUVS_CAGRA_SLOT_LIVE
} CuvsCagraSlotResult;

bool cuvs_cagra_read_tail(Relation index, const CuvsCagraMeta *meta,
                          BlockNumber nblocks, uint64 *tail);
typedef struct CuvsCagraPendingLocation
{
    BlockNumber block;
    ItemPointerData tid;
} CuvsCagraPendingLocation;

bool cuvs_cagra_copy_pending(Relation index, const CuvsCagraMeta *meta,
                             BlockNumber nblocks, uint64 from, uint64 upto,
                             CuvsCagraPendingLocation *locations, float *vectors);

/* Local PG storage input. The caller has already authenticated the worker's
 * database, relation and postmaster lifetime before preparing this candidate. */
typedef struct CuvsCagraFoldCandidate
{
    uint64 index_nonce;
    uint64 base_nonce;
    uint64 parent_graph_nonce;
    uint64 parent_n_slots;
    uint64 parent_folded;
    uint64 graph_nonce;
    uint32 positions;
} CuvsCagraFoldCandidate;

typedef enum CuvsCagraFoldStatus
{
    CUVS_CAGRA_FOLD_PREPARED,
    CUVS_CAGRA_FOLD_PUBLISHED,
    CUVS_CAGRA_FOLD_DEFERRED,
    CUVS_CAGRA_FOLD_DISCARD
} CuvsCagraFoldStatus;

/* Caller holds the relation lock and supplies storage for candidate->positions
 * entries. A successful preparation retains the exclusive FCL (page lock 0).
 * Use the copied positions only under that lock. Failure retains no FCL.
 * Preparation does not change any published page. */
CuvsCagraFoldStatus cuvs_cagra_prepare_fold(Relation index,
                        const CuvsCagraFoldCandidate *candidate,
                        CuvsCagraMeta *base, CuvsCagraPendingLocation *locations);

/* Standalone writable background worker operation on a WAL-logged index. The
 * caller holds RowExclusiveLock and has verified the candidate's origin and PG life.
 * PUBLISHED returns a flushed physical transition LSN and no FCL, including
 * for a redelivered candidate that is already the published head. The
 * caller may send FOLD_COMMITTED after this result. */
CuvsCagraFoldStatus cuvs_cagra_publish_fold(Relation index,
                        const CuvsCagraFoldCandidate *candidate, XLogRecPtr *commit_lsn);
struct CuvsPageRecoveryHead;
struct CuvsPageRecoveryHead *cuvs_cagra_read_lineage(Relation index,
    const CuvsCagraMeta *expected, uint32 *count, XLogRecPtr *lsn);
bool cuvs_cagra_load_committed(Relation index, bool *loaded);
bool cuvs_cagra_load_committed_status(Relation *index_p, bool *loaded, int *status_out,
                                      bool *lock_busy_out, bool *rel_missing_out);
bool cuvs_cagra_load_busy_on_index(void);
const char *cuvs_cagra_recovery_options(Relation index, int *degree,
                                      int *intermediate, uint32 *algo);
#ifdef CUVS_CAGRA_FOLD_ENABLED
void cuvs_cagra_run_fold_worker(Relation index);
#ifdef CUVS_TEST_HOOKS
extern bool cuvs_test_fold_single_step;
extern bool cuvs_test_page_rebuild;
extern int cuvs_test_rebuild_race;
extern int cuvs_test_page_rebuild_timeout_s;
#endif
void cuvs_cagra_register_recovery_launcher(void);

/* Compaction rebuild: copy the live slots of the current graph under a
 * shared FCL. On PREPARED, live_tids holds *live TIDs in slot order and keep
 * one bit per slot of meta->n_slots. Both are palloc'd. No lock is retained. */
CuvsCagraFoldStatus cuvs_cagra_prepare_rebuild(Relation index, CuvsCagraMeta *meta,
                        uint32 **keep, ItemPointerData **live_tids, uint64 *live);
/* Standalone background worker operation. parent is the prepared snapshot.
 * The new base graph_nonce names a daemon graph built from exactly the live
 * slots, in slot order. PUBLISHED returns a flushed LSN. DISCARD means the
 * index changed since the snapshot. Nothing is published unless PUBLISHED. */
CuvsCagraFoldStatus cuvs_cagra_publish_rebuild(Relation index, const CuvsCagraMeta *parent,
                        uint64 graph_nonce, uint32 graph_degree, const ItemPointerData *live_tids, uint64 live,
                        XLogRecPtr *commit_lsn);
/* Launch the rebuild step from VACUUM. Silent unless a rebuild ran or failed. */
void cuvs_cagra_run_rebuild_worker(Relation index);
/* The index's compaction width reloptions, without the build validation. */
void cuvs_cagra_compact_width_params(Relation index, int *degree, int *intermediate,
                                     bool *keep_width);
/* The legacy compaction width NOTICE or WARNING for one rebuild. */
void cuvs_cagra_report_compact_width(Relation index, bool keep_width, int degree,
                                     int intermediate, uint32 width_before, uint32 width_after);
#endif
CuvsCagraSlotResult cuvs_cagra_pending_tid(Relation index, const CuvsCagraMeta *meta,
                                         BlockNumber nblocks, BlockNumber block,
                                         uint64 position, ItemPointer tid);
CuvsCagraSlotResult cuvs_cagra_slot_tid(Relation index, const CuvsCagraMeta *meta,
                                      BlockNumber nblocks, uint64 slot, ItemPointer tid);

typedef struct CuvsCagraSlotExtent
{
    uint64 index_nonce;
    uint64 base_nonce;
    uint64 delete_generation;
    uint32 count;
} CuvsCagraSlotExtent;

/* Caller holds the index lock and supplies one extent of private storage.
 * A valid stamp describes only the populated prefix. Discard the copy on false. */
bool cuvs_cagra_copy_slot_extent(Relation index, uint32 extent, ItemPointer tids,
                               CuvsCagraSlotExtent *stamp);
bool cuvs_cagra_copy_slot_tids(Relation index, const CuvsCagraMeta *meta,
                               BlockNumber nblocks, uint64 *tids, uint64 *dead);
bool cuvs_cagra_slot_filter(Relation index, const CuvsCagraMeta *meta,
                            BlockNumber nblocks, const uint64 *roots, int nroots,
                            uint32 *excluded);
bool cuvs_cagra_snapshot_filter(Relation index, Relation heap, Snapshot snapshot,
                                const CuvsCagraMeta *meta, BlockNumber blocks, uint64 limit,
                                uint32 *excluded, uint64 *visible,
                                bool (*visit)(void *), void *visit_arg);
void cuvs_cagra_init_pages(Relation index, ForkNumber fork, uint64 index_nonce,
                          uint64 graph_nonce, int dim, uint32 metric, uint32 graph_degree,
                          const uint64 *tids, int64 n, bool pending_vectors);
bool cuvs_cagra_can_store_pending_vector(int dim);
void cuvs_cagra_append_pending(Relation index, ItemPointer tid, int dim,
                               const float *vector);
void cuvs_cagra_check_dim(Relation index, int expected, int actual);
void cuvs_cagra_check_query_vector_dim(int expected, int actual);
void cuvs_cagra_check_query_dim(Relation index, int dim);
IndexBulkDeleteResult *cuvs_cagra_page_bulkdelete(IndexVacuumInfo *info,
    IndexBulkDeleteResult *stats, IndexBulkDeleteCallback callback, void *callback_state);
IndexBulkDeleteResult *cuvs_cagra_page_vacuumcleanup(IndexVacuumInfo *info,
    IndexBulkDeleteResult *stats);
#ifdef CUVS_TEST_HOOKS
void cuvs_cagra_init_test_hooks(void);
#endif
#endif

#endif
