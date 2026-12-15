#include "postgres.h"
#include "cuvs_pg_compat.h"

#ifdef CUVS_PAGE_FORMAT
#include "access/genam.h"
#include "access/relation.h"
#include "access/table.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "catalog/pg_class.h"
#include "catalog/pg_database.h"
#include "commands/defrem.h"
#include "cuvs_cagra_history.h"
#include "cuvs_cagra_pages.h"
#include "cuvs_cagra_pending_search.h"
#include "cuvs_ipc.h"
#include "fmgr.h"
#include "nodes/pg_list.h"
#include "libpq/pqsignal.h"
#include "miscadmin.h"
#include "postmaster/bgworker.h"
#include "port/atomics.h"
#include "storage/dsm.h"
#include "storage/latch.h"
#include "storage/lmgr.h"
#include "storage/proc.h"
#include "storage/procarray.h"
#include "tcop/tcopprot.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/snapmgr.h"
#include "cuvs_page_recovery.h"
#include <limits.h>
#include <time.h>
#include <unistd.h>
#ifdef CUVS_CAGRA_FOLD_ENABLED
#include "storage/ipc.h"
#include "utils/timestamp.h"
#include "utils/wait_event.h"
#endif

extern char *cuvs_socket_path;
PGDLLEXPORT void cuvs_cagra_fold_worker_main(Datum arg);

#ifdef CUVS_CAGRA_FOLD_ENABLED
typedef struct CuvsFoldWorkerScope
{
    Oid index_oid;
    uint64 index_nonce;
    dsm_handle report;
    bool fold_now;
    bool rebuild;      /* compaction rebuild instead of a fold step */
    int race_pauses;   /* test hook: rebuild attempts to pause before publication */
    int rebuild_timeout_s; /* test hook: rebuild IPC wait, 0 keeps the default */
} CuvsFoldWorkerScope;

/* The report segment. The outcome stays first, where fold steps read it. */
typedef struct CuvsFoldWorkerShared
{
    pg_atomic_uint32 outcome;
    uint32 width_before;
    uint32 width_after;
} CuvsFoldWorkerShared;

typedef enum CuvsFoldWorkerReport
{
    FOLD_WORKER_FAILED,
    FOLD_WORKER_IDLE,
    FOLD_WORKER_PENDING,
    FOLD_WORKER_DEFERRED,
    FOLD_WORKER_DISCARDED,
    FOLD_WORKER_PUBLISHED,
    FOLD_WORKER_ACK_PENDING,
    FOLD_WORKER_UNAVAILABLE,
    FOLD_WORKER_NO_GRAPH,
    FOLD_WORKER_HOST_BUDGET,
    FOLD_WORKER_SUPPLIED,
    /* The launching backend reports these two. No worker started. */
    FOLD_WORKER_NO_SHM,
    FOLD_WORKER_NO_SLOT,
    /* Compaction rebuild outcomes. IDLE means nothing to rebuild. */
    FOLD_WORKER_REBUILT,
    FOLD_WORKER_REBUILD_NO_VRAM,
} CuvsFoldWorkerReport;

StaticAssertDecl(sizeof(CuvsFoldWorkerScope) <= BGW_EXTRALEN, "fold worker scope");

/* Supply only a contiguous, committed prefix, using the same page and heap
 * readers as a search. An in-progress or invisible TID stops the prefix.
 * fold_now asks the daemon to fold the covered range without policy waits. */
static CuvsFoldWorkerReport
fold_supply_index(Relation index, uint64 system_identifier, uint64 boot_id,
                   uint64 index_nonce, bool fold_now)
{
    CuvsCagraMeta meta;
    CuvsPageOverlayRequest request = {.boot_id = boot_id};
    CuvsPageProgress progress;
    uint64 tail, from;
    BlockNumber blocks = RelationGetNumberOfBlocks(index);
    Oid index_oid = RelationGetRelid(index);
    Oid heap_oid = index->rd_index->indrelid;
    CuvsFoldWorkerReport result = FOLD_WORKER_IDLE;
    Relation heap;
    int rc;

    if (!RelationNeedsWAL(index) || !cuvs_cagra_read_meta(index, &meta) ||
        meta.index_nonce != index_nonce)
        return FOLD_WORKER_UNAVAILABLE;
    if (!meta.graph_nonce || !meta.n_slots)
        return FOLD_WORKER_NO_GRAPH;
    if (!cuvs_cagra_read_tail(index, &meta, blocks, &tail) || tail <= meta.folded)
        return result;

    request.base = (CuvsPageSearchRequest) {
        .system_identifier = system_identifier, .index_nonce = meta.index_nonce,
        .base_nonce = meta.base_nonce, .graph_nonce = meta.graph_nonce,
        .n_slots = meta.n_slots, .folded = meta.folded, .tail = meta.folded,
        .dead_slots = meta.dead_slots,
    };
    request.from = meta.folded;
    for (uint64 slot = 0; slot < meta.n_slots && slot < UINT32_MAX; ++slot)
    {
        ItemPointerData tid;
        CuvsCagraSlotResult state;

        CHECK_FOR_INTERRUPTS();
        state = cuvs_cagra_slot_tid(index, &meta, blocks, slot, &tid);
        if (state == CUVS_CAGRA_SLOT_BAD)
            break;
        if (state == CUVS_CAGRA_SLOT_LIVE)
        {
            request.base.reserved = (uint32) slot + 1;
            break;
        }
    }
    rc = cuvs_ipc_fold_supply_pages(cuvs_socket_path, MyDatabaseId, index_oid, &request,
                                    meta.dim, meta.metric, NULL, fold_now, &progress);
    if (rc != CUVS_STATUS_OK || progress.covered_upto < meta.folded)
        return FOLD_WORKER_UNAVAILABLE;

    from = progress.covered_upto;
    if (from > meta.folded)
        result = FOLD_WORKER_PENDING;
    if (from >= tail)
        return result;
    if (!ConditionalLockRelationOid(heap_oid, AccessShareLock))
        return FOLD_WORKER_DEFERRED;
    heap = table_open(heap_oid, NoLock);
    /* A single invocation feeds at most one batch. Repeated calls can keep
     * supplying while the daemon's candidate is in flight. */
    CuvsPageSupplement supplement = {0};
    uint64 upto = from + Min(tail - from, (uint64) CUVS_PAGE_BATCH_MAX);

    if (cuvs_cagra_fold_supplement(index, heap, GetActiveSnapshot(), &meta,
                                   blocks, from, upto, &supplement) && supplement.positions)
    {
        request.from = from;
        request.base.tail = from + supplement.positions;
        rc = cuvs_ipc_fold_supply_pages(cuvs_socket_path, MyDatabaseId, index_oid, &request,
                                        meta.dim, meta.metric, &supplement, fold_now, &progress);
        if (rc == CUVS_STATUS_PAGE_OVERLAY_HOST_FULL)
            result = FOLD_WORKER_HOST_BUDGET;
        else
            result = rc == CUVS_STATUS_OK ? FOLD_WORKER_SUPPLIED : FOLD_WORKER_DEFERRED;
    }
    cuvs_cagra_free_supplement(&supplement);
    table_close(heap, AccessShareLock);
    return result;
}

#ifdef CUVS_TEST_HOOKS
/* Hold the candidate until a concurrent VACUUM publishes its generation,
 * so a test can drive the discard path deterministically. */
static void
rebuild_test_race(Relation index, const CuvsCagraMeta *parent)
{
    CuvsCagraMeta meta;

    elog(LOG, "page-format rebuild paused before publication");
    for (int i = 0; i < 3000; ++i)
    {
        CHECK_FOR_INTERRUPTS();
        if (cuvs_cagra_read_meta(index, &meta) &&
            meta.delete_generation != parent->delete_generation)
            break;
        pg_usleep(10000L);
    }
}
#endif

/*
 * Rebuild the current graph from its live slots at the index's width. The
 * daemon builds from its resident copy of the exact head copied here, and
 * PG publishes the result as a new base unless VACUUM, a fold or another
 * rebuild changed the index meanwhile. A changed index is retried once.
 */
static CuvsFoldWorkerReport
rebuild_index(Relation index, uint64 system_identifier, uint64 boot_id, uint64 index_nonce,
              int race_pauses, CuvsFoldWorkerShared *shared)
{
    Oid index_oid = RelationGetRelid(index);
    int degree, intermediate;
    bool keep_width;
    uint64 build_xid;

    (void) race_pauses;
    if (!RelationNeedsWAL(index))
        return FOLD_WORKER_UNAVAILABLE;
    cuvs_cagra_compact_width_params(index, &degree, &intermediate, &keep_width);
    /* The new base's checkpoint names this transaction as its builder. */
    build_xid = U64FromFullTransactionId(GetTopFullTransactionId());
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        CuvsCagraMeta meta;
        uint32 *keep;
        ItemPointerData *tids;
        uint64 live;
        CuvsPageRebuildRequest request;
        CuvsPageRebuildReply reply = {0};
        CuvsPageRebuildResult result;
        CuvsCagraFoldStatus status;
        XLogRecPtr lsn;
        int rc;

        status = cuvs_cagra_prepare_rebuild(index, &meta, &keep, &tids, &live);
        if (status == CUVS_CAGRA_FOLD_DEFERRED)
            return FOLD_WORKER_DEFERRED;
        if (status != CUVS_CAGRA_FOLD_PREPARED)
            return FOLD_WORKER_UNAVAILABLE;
        if (meta.index_nonce != index_nonce || meta.n_slots < 2 || live < 2)
        {
            pfree(keep);
            pfree(tids);
            return meta.index_nonce != index_nonce ? FOLD_WORKER_UNAVAILABLE : FOLD_WORKER_IDLE;
        }
        request = (CuvsPageRebuildRequest) {
            .length = sizeof(request), .system_identifier = system_identifier, .boot_id = boot_id,
            .index_nonce = meta.index_nonce, .base_nonce = meta.base_nonce,
            .graph_nonce = meta.graph_nonce, .n_slots = meta.n_slots, .folded = meta.folded,
            .live_slots = live, .build_xid = build_xid,
        };
        rc = cuvs_ipc_page_rebuild(cuvs_socket_path, MyDatabaseId, index_oid, meta.dim, meta.metric,
                                   keep_width ? 0 : (uint32) degree,
                                   keep_width ? 0 : (uint32) intermediate, &request, keep, &reply);
        pfree(keep);
        /* Every exit below with a registered graph reports it, so the daemon
         * frees an unpublished graph now rather than at eviction. */
        result = (CuvsPageRebuildResult) {
            .length = sizeof(result), .system_identifier = system_identifier,
            .index_nonce = meta.index_nonce, .parent_base_nonce = meta.base_nonce,
            .graph_nonce = reply.graph_nonce,
        };
        if (rc == CUVS_STATUS_OK && reply.graph_nonce && reply.n_slots != live)
        {
            (void) cuvs_ipc_page_rebuild_result(cuvs_socket_path, MyDatabaseId, index_oid, &result);
            rc = CUVS_STATUS_ERROR;
        }
        if (rc != CUVS_STATUS_OK)
        {
            pfree(tids);
            return rc == CUVS_STATUS_OOM_FALLBACK ? FOLD_WORKER_REBUILD_NO_VRAM : FOLD_WORKER_UNAVAILABLE;
        }
        shared->width_before = reply.width_before;
        shared->width_after = reply.width_after;
        if (!reply.graph_nonce)
        {
            pfree(tids);
            return FOLD_WORKER_IDLE;
        }
        PG_TRY();
        {
#ifdef CUVS_TEST_HOOKS
            if (attempt < race_pauses)
                rebuild_test_race(index, &meta);
#endif
            status = cuvs_cagra_publish_rebuild(index, &meta, reply.graph_nonce,
                                                 reply.width_after, tids, live, &lsn);
        }
        PG_CATCH();
        {
            /* An error inside publication precedes its transition record,
             * which ends with only unlocks and a flush. */
            (void) cuvs_ipc_page_rebuild_result(cuvs_socket_path, MyDatabaseId, index_oid, &result);
            PG_RE_THROW();
        }
        PG_END_TRY();
        pfree(tids);
        if (status == CUVS_CAGRA_FOLD_PUBLISHED)
            result.transition_lsn = lsn;
        /* A lost result leaves only VRAM until eviction or the next PG
         * lifetime's recovery. No PG request names the replaced base. */
        rc = cuvs_ipc_page_rebuild_result(cuvs_socket_path, MyDatabaseId, index_oid, &result);
        if (rc != CUVS_STATUS_OK)
            elog(DEBUG1, "CAGRA rebuild result for index %u not acknowledged: status %d", index_oid, rc);
        if (status == CUVS_CAGRA_FOLD_PUBLISHED)
            return FOLD_WORKER_REBUILT;
        if (status == CUVS_CAGRA_FOLD_DEFERRED)
            return FOLD_WORKER_DEFERRED;
        elog(DEBUG1, "CAGRA rebuild candidate for index %u no longer matches the index", index_oid);
    }
    return FOLD_WORKER_DISCARDED;
}
#endif

/*
 * Process one event in the requested database. The daemon keeps it available
 * until its exact result is received, including after worker exit.
 */
void
cuvs_cagra_fold_worker_main(Datum arg)
{
    Oid database = DatumGetObjectId(arg);
    uint64 system_identifier;
    uint64 boot_id = cuvs_cagra_pg_boot_id();
    CuvsPageFoldEvent event;
    CuvsCagraFoldCandidate candidate;
    CuvsCagraFoldStatus status = CUVS_CAGRA_FOLD_DEFERRED;
    XLogRecPtr lsn = InvalidXLogRecPtr;
    uint32 transition_xid = InvalidTransactionId;
    Oid target = InvalidOid;
    bool ready;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    CuvsFoldWorkerScope scope;
    pg_atomic_uint32 *report = NULL;
    CuvsFoldWorkerReport outcome = FOLD_WORKER_DEFERRED;
#endif

    if (!cuvs_pg_is_bgworker() || !OidIsValid(database) || RecoveryInProgress() ||
        !boot_id || !cuvs_socket_path || !cuvs_socket_path[0])
        return;

    pqsignal(SIGTERM, die);
    BackgroundWorkerUnblockSignals();
    BackgroundWorkerInitializeConnectionByOid(database, InvalidOid, 0);

#ifdef CUVS_CAGRA_FOLD_ENABLED
    memcpy(&scope, MyBgworkerEntry->bgw_extra, sizeof(scope));
    target = scope.index_oid;
    if (OidIsValid(target))
    {
        dsm_segment *segment = dsm_attach(scope.report);

        if (!segment || !scope.index_nonce)
            return;
        report = dsm_segment_address(segment);
    }
#endif
    system_identifier = GetSystemIdentifier();
    int ready_rc;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    /* A rebuild takes no fold event. A pending event stays with the daemon. */
    if (report && scope.rebuild)
        ready_rc = CUVS_STATUS_NOT_FOUND;
    else if (report)
        ready_rc = cuvs_page_resident_search ?
            cuvs_ipc_page_fold_resident_ready(cuvs_socket_path, MyDatabaseId, target,
                                               scope.index_nonce, system_identifier, boot_id,
                                               cuvs_cagra_pg_boot_started_us(), &event) :
            cuvs_ipc_page_fold_ready_index(cuvs_socket_path, MyDatabaseId, target,
                                            scope.index_nonce, system_identifier, boot_id, &event);
    else
#endif
        ready_rc = cuvs_page_resident_search ?
            cuvs_ipc_page_fold_resident_ready(cuvs_socket_path, MyDatabaseId, 0, 0,
                                               system_identifier, boot_id,
                                               cuvs_cagra_pg_boot_started_us(), &event) :
            cuvs_ipc_page_fold_ready(cuvs_socket_path, MyDatabaseId, system_identifier, boot_id, &event);
    ready = ready_rc == CUVS_STATUS_OK;
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (report && ready_rc != CUVS_STATUS_OK && ready_rc != CUVS_STATUS_NOT_FOUND)
    {
        pg_atomic_write_u32(report, FOLD_WORKER_UNAVAILABLE);
        return;
    }
#endif
    if (!ready && !OidIsValid(target))
        return;
    CHECK_FOR_INTERRUPTS();

    if (ready)
        target = event.index_oid;
    if (ready)
        candidate = (CuvsCagraFoldCandidate) {
        .index_nonce = event.index_nonce,
        .base_nonce = event.base_nonce,
        .parent_graph_nonce = event.parent_graph_nonce,
        .parent_n_slots = event.parent_n_slots,
        .parent_folded = event.parent_folded,
        .graph_nonce = event.graph_nonce,
        .positions = event.positions,
    };

    SetCurrentStatementStartTimestamp();
    StartTransactionCommand();
    PushActiveSnapshot(GetTransactionSnapshot());
    if (!XactReadOnly && ConditionalLockRelationOid(target, RowExclusiveLock))
    {
        Relation index = try_relation_open(target, NoLock);

        status = CUVS_CAGRA_FOLD_DISCARD;
        if (index)
        {
            if (index->rd_rel->relkind == RELKIND_INDEX &&
                index->rd_rel->relam == get_am_oid("cagra", true) &&
                index->rd_index->indisvalid && index->rd_index->indisready &&
                index->rd_index->indislive && cuvs_cagra_has_pages(index))
            {
                if (ready)
                {
                    status = cuvs_cagra_publish_fold(index, &candidate, &lsn);
                    if (cuvs_page_resident_search && status == CUVS_CAGRA_FOLD_PUBLISHED)
                        (void) cuvs_cagra_history_transition_lookup(index, &candidate,
                                                                   &transition_xid);
                }
#ifdef CUVS_CAGRA_FOLD_ENABLED
                else if (scope.rebuild)
                {
                    if (scope.rebuild_timeout_s > 0)
                        cuvs_ipc_page_rebuild_timeout_sec = scope.rebuild_timeout_s;
                    outcome = rebuild_index(index, system_identifier, boot_id, scope.index_nonce,
                                            scope.race_pauses, (CuvsFoldWorkerShared *) report);
                }
                else
                    outcome = fold_supply_index(index, system_identifier, boot_id, scope.index_nonce,
                                                scope.fold_now);
#endif
            }
            relation_close(index, NoLock);
        }
    }
    if (!XactReadOnly && ready && cuvs_page_resident_search && status == CUVS_CAGRA_FOLD_DEFERRED)
        cuvs_cagra_history_collect_database(get_am_oid("cagra", true), GetActiveSnapshot());
    PopActiveSnapshot();
    CommitTransactionCommand();

    CHECK_FOR_INTERRUPTS();
    if (ready && (status == CUVS_CAGRA_FOLD_PUBLISHED || status == CUVS_CAGRA_FOLD_DISCARD))
    {
        int rc = CUVS_STATUS_NOT_FOUND;

        if (cuvs_page_resident_search && status == CUVS_CAGRA_FOLD_PUBLISHED)
        {
            /* A published page is irreversible. If its original XID could
             * not be proved, leave READY outstanding for another attempt. */
            if (TransactionIdIsNormal(transition_xid))
            {
                rc = cuvs_ipc_page_fold_resident_result(cuvs_socket_path, &event, lsn,
                                                         transition_xid);
                if (rc == CUVS_STATUS_OK)
                    cuvs_cagra_history_acknowledged(target, &candidate, transition_xid);
            }
        }
        else
            rc = cuvs_ipc_page_fold_result(cuvs_socket_path, &event, lsn);

#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (status == CUVS_CAGRA_FOLD_PUBLISHED)
            outcome = rc == CUVS_STATUS_OK ? FOLD_WORKER_PUBLISHED : FOLD_WORKER_ACK_PENDING;
        else
            outcome = FOLD_WORKER_DISCARDED;
#else
        (void) rc;
#endif
    }
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (report)
        pg_atomic_write_u32(report, outcome);
#endif
}

#if defined(CUVS_TEST_HOOKS) || defined(CUVS_CAGRA_FOLD_ENABLED)
static BackgroundWorker
fold_worker_config(void)
{
    BackgroundWorker worker = {0};

    strlcpy(worker.bgw_name, "pg_cuvs fold worker", sizeof(worker.bgw_name));
    strlcpy(worker.bgw_type, "pg_cuvs fold worker", sizeof(worker.bgw_type));
    strlcpy(worker.bgw_library_name, "pg_cuvs", sizeof(worker.bgw_library_name));
    strlcpy(worker.bgw_function_name, "cuvs_cagra_fold_worker_main",
            sizeof(worker.bgw_function_name));
    worker.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
    worker.bgw_start_time = BgWorkerStart_RecoveryFinished;
    worker.bgw_restart_time = BGW_NEVER_RESTART;
    worker.bgw_main_arg = ObjectIdGetDatum(MyDatabaseId);
    worker.bgw_notify_pid = MyProcPid;
    return worker;
}
#endif

static bool
recovery_head_matches(Relation index, const CuvsCagraMeta *expected)
{
    CuvsCagraMeta current;

    return cuvs_cagra_read_meta(index, &current) &&
        current.index_nonce == expected->index_nonce && current.base_nonce == expected->base_nonce &&
        current.graph_nonce == expected->graph_nonce && current.n_slots == expected->n_slots &&
        current.folded == expected->folded;
}

static int
recovery_nonce_cmp(const void *a, const void *b)
{
    const CuvsPageRecoveryHead *left = a, *right = b;

    return (left->graph_nonce > right->graph_nonce) - (left->graph_nonce < right->graph_nonce);
}

static void
reconcile_index_checkpoints(Relation index, const CuvsCagraMeta *meta,
                            CuvsPageRecoveryRequest request, const char *root,
                            int degree, int intermediate, uint32 algo)
{
    Oid db = MyDatabaseId, oid = RelationGetRelid(index);
    CuvsPageRecoveryHead *lineage = NULL;
    uint32 lineage_count = 0;
    uint64 cursor = 0;

    for (;;)
    {
        CuvsPageCheckpointRef refs[CUVS_PAGE_RECOVERY_BATCH];
        uint32 listed, approved = 0, removed;
        int status;

        CHECK_FOR_INTERRUPTS();
        request.operation = CUVS_PAGE_RECOVERY_LIST;
        request.source.graph_nonce = cursor;
        request.count = 0;
        status = cuvs_ipc_page_reconcile(cuvs_socket_path, db, oid, meta->dim, meta->metric,
                                         degree, intermediate, algo, root, &request, refs, &listed);
        if (status != CUVS_STATUS_OK || !listed || !recovery_head_matches(index, meta))
            break;
        /* The listed files predate the authority check. Publication appends
         * a fresh nonce, so it cannot later adopt any of these rejected heads. */
        if (!lineage)
        {
            XLogRecPtr lsn;

            lineage = cuvs_cagra_read_lineage(index, meta, &lineage_count, &lsn);
            if (!lineage)
                break;
            XLogFlush(lsn);
            qsort(lineage, lineage_count, sizeof(*lineage), recovery_nonce_cmp);
            for (uint32 i = 1; i < lineage_count; ++i)
                if (lineage[i - 1].graph_nonce == lineage[i].graph_nonce)
                    goto done;
        }

        for (uint32 i = 0; i < listed; ++i)
        {
            if (refs[i].head.graph_nonce <= cursor || refs[i].reserved ||
                refs[i].action != CUVS_PAGE_CHECKPOINT_KEEP)
                goto done;
            cursor = refs[i].head.graph_nonce;
        }

        uint64 next = U64FromFullTransactionId(ReadNextFullTransactionId());

        for (uint32 i = 0; i < listed; ++i)
        {
            CuvsPageCheckpointRef *ref = &refs[i];
            const CuvsPageRecoveryHead *record = bsearch(&ref->head, lineage, lineage_count,
                                                          sizeof(*lineage), recovery_nonce_cmp);
            enum CuvsPageCheckpointAction action =
                cuvs_page_checkpoint_action(&ref->head, &request.target, record);

            if (action == CUVS_PAGE_CHECKPOINT_KEEP ||
                !cuvs_page_checkpoint_xid_in_window(ref->build_xid, next) ||
                TransactionIdIsInProgress(XidFromFullTransactionId(FullTransactionIdFromU64(ref->build_xid))))
                continue;
            ref->action = action;
            refs[approved++] = *ref;
        }
        if (approved)
        {
            if (!recovery_head_matches(index, meta))
                break;
            request.operation = CUVS_PAGE_RECOVERY_PRUNE;
            request.count = approved;
            status = cuvs_ipc_page_reconcile(cuvs_socket_path, db, oid, meta->dim, meta->metric,
                                             degree, intermediate, algo, root, &request, refs, &removed);
            if (status != CUVS_STATUS_OK)
                break;
        }
        if (listed < CUVS_PAGE_RECOVERY_BATCH)
            break;
    }

done:
    if (lineage)
        pfree(lineage);
}

static bool
recovery_state_matches(Relation index, RelFileLocator locator, const CuvsCagraMeta *meta)
{
    return index->rd_locator.spcOid == locator.spcOid &&
        index->rd_locator.dbOid == locator.dbOid &&
        index->rd_locator.relNumber == locator.relNumber &&
        recovery_head_matches(index, meta);
}

/* Acquire relid in lockmode via PostgreSQL's lock manager (native deadlock
 * detection, lock_timeout, cancel) bounded to max_wait_ms in a subxact. */
static bool
page_recovery_lock_relation_bounded(Oid relid, LOCKMODE lockmode, int64 max_wait_ms)
{
    int           saved_timeout = LockTimeout, effective_ms;
    MemoryContext oldcxt = CurrentMemoryContext;
    ResourceOwner oldowner = CurrentResourceOwner;
    volatile bool got = false;

    if (ConditionalLockRelationOid(relid, lockmode))
        return true;
    if (max_wait_ms <= 0)
        return false;
    effective_ms = (max_wait_ms > INT_MAX) ? INT_MAX : (int) max_wait_ms;
    if (saved_timeout > 0 && saved_timeout < effective_ms)
        effective_ms = saved_timeout;
    BeginInternalSubTransaction(NULL);
    PG_TRY();
    {
        LockTimeout = effective_ms;
        LockRelationOid(relid, lockmode);
        LockTimeout = saved_timeout;
        ReleaseCurrentSubTransaction();
        got = true;
    }
    PG_CATCH();
    {
        ErrorData *edata;

        LockTimeout = saved_timeout;
        MemoryContextSwitchTo(oldcxt);
        edata = CopyErrorData();
        FlushErrorState();
        RollbackAndReleaseCurrentSubTransaction();
        if (edata->sqlerrcode != ERRCODE_LOCK_NOT_AVAILABLE)
            ReThrowError(edata);
        FreeErrorData(edata);
    }
    PG_END_TRY();
    MemoryContextSwitchTo(oldcxt);
    CurrentResourceOwner = oldowner;
    if (got && oldowner != CurTransactionResourceOwner)
    {
        /* Transfer subtransaction-reassigned lock ownership back to oldowner. */
        LockRelationOid(relid, lockmode);
        CurrentResourceOwner = CurTransactionResourceOwner;
        UnlockRelationOid(relid, lockmode);
        CurrentResourceOwner = oldowner;
    }
    return got;
}

/* Set when the last recovery attempt failed to obtain the index lock (as
 * opposed to the table lock), so the caller can name the right lock. */
static bool page_recovery_index_lock_busy = false;

bool
cuvs_cagra_load_busy_on_index(void)
{
    return page_recovery_index_lock_busy;
}

static bool
page_recovery_reopen_index(Oid oid, Oid expected_heap, int64 max_wait_ms,
                           Relation *index_p, int *status_p,
                           bool *lock_busy_p, bool *rel_missing_p)
{
    Relation index;

    if (!page_recovery_lock_relation_bounded(oid, AccessShareLock, max_wait_ms))
    {
        if (status_p) *status_p = CUVS_STATUS_PAGE_RECOVERY_BUSY;
        if (lock_busy_p) *lock_busy_p = true;
        page_recovery_index_lock_busy = true;
        return false;
    }
    index = try_relation_open(oid, NoLock);
    if (!index)
    {
        UnlockRelationOid(oid, AccessShareLock);
        if (rel_missing_p) *rel_missing_p = true;
        if (status_p) *status_p = CUVS_STATUS_NOT_CURRENT;
        return false;
    }
    if (index->rd_rel->relkind != RELKIND_INDEX ||
        index->rd_rel->relam != get_am_oid("cagra", true) ||
        !cuvs_cagra_has_pages(index) ||
        (OidIsValid(expected_heap) && index->rd_index->indrelid != expected_heap) ||
        !index->rd_index->indisvalid || !index->rd_index->indisready ||
        !index->rd_index->indislive)
    {
        index_close(index, AccessShareLock);
        if (status_p) *status_p = CUVS_STATUS_ERROR;
        return false;
    }
    *index_p = index;
    return true;
}

static int
authorize_index_recovery(Relation *index_p, Oid index_oid, RelFileLocator locator,
                       bool release_during_wait, const CuvsCagraMeta *meta,
                       CuvsPageRecoveryRequest *request, const char *root,
                       int degree, int intermediate, uint32 algo, File corpus,
                       XLogRecPtr lsn, uint32 physical_dead_slots,
                       bool *lock_busy_out, bool *rel_missing_out)
{
    CuvsPageRecoveryAuthority authority = {
        .wal_lsn = lsn, .tablespace_oid = locator.spcOid,
        .database_oid = locator.dbOid, .rel_number = locator.relNumber,
        .physical_dead_slots = physical_dead_slots,
    };
    CuvsPageRecoveryOffer offer;
    int connection;
    volatile int status;

    if (release_during_wait && *index_p != NULL)
    {
        index_close(*index_p, AccessShareLock);
        *index_p = NULL;
    }
    status = cuvs_ipc_page_install_begin(cuvs_socket_path, MyDatabaseId, index_oid,
                       meta->dim, meta->metric, degree, intermediate, algo, root, request,
                       corpus < 0 ? -1 : FileGetRawDesc(corpus), &authority, &offer, &connection);

    if (connection < 0)
        return status;
    status = CUVS_STATUS_NOT_FOUND;
    PG_TRY();
    {
        CHECK_FOR_INTERRUPTS();
        if (release_during_wait && *index_p == NULL)
        {
            int reopen_status = CUVS_STATUS_ERROR;

            /* Try-lock only: daemon holds scope->gate during grant (DROP/REINDEX waits on gate). */
            if (!page_recovery_reopen_index(index_oid, InvalidOid, 0, index_p,
                                            &reopen_status, lock_busy_out, rel_missing_out))
                status = reopen_status;
        }
        if (*index_p != NULL &&
            cuvs_page_recovery_offer_matches(&offer, request, &authority,
                                               MyDatabaseId, index_oid) &&
            ConditionalLockPage(*index_p, 0, ShareLock))
        {
            /* FCL keeps the WAL head fixed through the registry decision.
             * Destructors, file I/O and GPU preparation run outside this grant. */
            if (!RecoveryInProgress() && cuvs_cagra_pg_boot_id() == offer.boot_id)
                status = recovery_state_matches(*index_p, locator, meta)
                    ? cuvs_ipc_page_install_confirm(connection, &offer)
                    : CUVS_STATUS_NOT_CURRENT;
            UnlockPage(*index_p, 0, ShareLock);
        }
    }
    PG_FINALLY();
    {
        close(connection);
    }
    PG_END_TRY();
    return status;
}

/* Foreground bounded recovery wait: daemon 15 s/RPC; backend up to 4 attempts
 * (100 ms backoff) within a 60 s foreground budget (~60.3 s GPU busy alone;
 * heap SUE wait shares the 60 s budget and honors lower lock_timeout; up to
 * ~75 s combined if a near-60 s heap wait precedes one 15 s daemon RPC).
 * Transient head changes (NOT_CURRENT) restart up to 3 times within budget. */
#define PAGE_RECOVERY_FOREGROUND_WAIT_MS 60000LL
#define PAGE_RECOVERY_BUSY_MAX_RETRIES   3
#define PAGE_RECOVERY_HEAD_MAX_RETRIES   3

static int64
page_recovery_mono_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64) ts.tv_sec * 1000LL + (int64) (ts.tv_nsec / 1000000L);
}

static int
page_recovery_check_resident(Oid db, Oid oid, const CuvsCagraMeta *meta,
                             int degree, int intermediate, uint32 algo,
                             const char *root, const CuvsPageRecoveryRequest *base_req)
{
    CuvsPageRecoveryRequest check_req = *base_req;

    check_req.operation = CUVS_PAGE_RECOVERY_CHECK;
    check_req.source = (CuvsPageRecoveryHead) {0};
    check_req.count = check_req.placeholder_rows = 0;
    return cuvs_ipc_page_recover(cuvs_socket_path, db, oid, meta->dim, meta->metric,
                                 degree, intermediate, algo, root, &check_req, NULL, -1, NULL, NULL);
}

#ifdef CUVS_TEST_HOOKS
static void
page_recovery_spool_test_gate(void)
{
    const char *dir = getenv("CUVS_TEST_PAGE_RECOVERY_SPOOL_GATE");
    char armed[MAXPGPATH], entered[MAXPGPATH], release[MAXPGPATH];

    if (!dir || !dir[0] ||
        snprintf(armed, sizeof(armed), "%s/armed", dir) >= (int) sizeof(armed) ||
        snprintf(entered, sizeof(entered), "%s/entered", dir) >= (int) sizeof(entered) ||
        snprintf(release, sizeof(release), "%s/release", dir) >= (int) sizeof(release) ||
        rename(armed, entered) != 0)
        return;
    for (int i = 0; i < 500 && access(release, F_OK) != 0; ++i)
    {
        CHECK_FOR_INTERRUPTS();
        pg_usleep(20000L);
    }
}
#endif

/* One attempt on the committed metapage. Use the same current head for
 * selecting an artifact, reading its missing rows, and registering it.
 * Returns true when the index needs nothing: the sweep cannot recover it,
 * or the daemon holds its head. */
static bool
recover_index(Relation *index_p, bool can_release_index, bool *loaded,
              int *status_out, bool *lock_busy_out, bool *rel_missing_out)
{
    Oid db = MyDatabaseId, oid, heap_oid;
    int status = CUVS_STATUS_ERROR, head_attempt = 0, degree, intermediate;
    bool installed = false, resident = false, lock_busy = false, rel_missing = false;
    bool rehydrate, reconcile_due;
    int64 total_deadline_ms = loaded ? page_recovery_mono_ms() + PAGE_RECOVERY_FOREGROUND_WAIT_MS : 0;
    Relation index, heap;
    RelFileLocator locator;
    CuvsCagraMeta meta;
    CuvsPageRecoveryRequest request;
    CuvsPageRecoveryHead *lineage;
    uint32 remaining, algo;
    XLogRecPtr lsn;
    char *root;
    File corpus;

    if (loaded) *loaded = false;
    if (status_out) *status_out = CUVS_STATUS_ERROR;
    if (lock_busy_out) *lock_busy_out = false;
    if (rel_missing_out) *rel_missing_out = false;
    page_recovery_index_lock_busy = false;

restart_head:
    index = *index_p;
    oid = RelationGetRelid(index);
    heap_oid = index->rd_index->indrelid;
    locator = index->rd_locator;
    request = (CuvsPageRecoveryRequest) {
        .length = sizeof(request), .operation = CUVS_PAGE_RECOVERY_CHECK,
        .boot_id = cuvs_cagra_pg_boot_id(), .system_identifier = GetSystemIdentifier(),
    };
    corpus = -1;
    heap = NULL;
    rehydrate = reconcile_due = installed = resident = lock_busy = false;
    status = CUVS_STATUS_ERROR;
    if (!RelationNeedsWAL(index) || !cuvs_cagra_has_pages(index) ||
        !cuvs_cagra_read_meta(index, &meta) || !meta.graph_nonce || meta.n_slots < 2)
        return loaded == NULL;
    request.index_nonce = meta.index_nonce;
    request.base_nonce = meta.base_nonce;
    request.target = (CuvsPageRecoveryHead) {
        .graph_nonce = meta.graph_nonce, .n_slots = meta.n_slots, .folded = meta.folded,
    };
    root = pstrdup(cuvs_cagra_recovery_options(index, &degree, &intermediate, &algo));
    /* A heap rehydration replaces the same published graph. Keep its width
     * even if ALTER INDEX changed the options for the next rebuild. */
    if (meta.graph_degree > 0 && meta.graph_degree <= 512)
    {
        degree = (int) meta.graph_degree;
        intermediate = Max(intermediate, degree);
    }
    status = cuvs_ipc_page_recover(cuvs_socket_path, db, oid, meta.dim, meta.metric, degree,
                                   intermediate, algo, root, &request, NULL, -1, NULL, &reconcile_due);
    if (reconcile_due)
        reconcile_index_checkpoints(index, &meta, request, root, degree, intermediate, algo);
    if (status != CUVS_STATUS_NOT_FOUND)
    {
        pfree(root);
        if (status_out)
            *status_out = status;
        return status == CUVS_STATUS_OK;
    }
    lineage = cuvs_cagra_read_lineage(index, &meta, &remaining, &lsn);
    if (!lineage)
    {
        pfree(root);
        return false;
    }
#ifndef CUVS_CAGRA_FOLD_ENABLED
    /* A fold-off build authorizes the same committed base, but hydrates it
     * from PostgreSQL rather than reading a native-fold checkpoint. */
    remaining = 0;
#endif
    XLogFlush(lsn);
    /* A previous PG life may hold the only copy that fits the VRAM budget.
     * Confirm its retirement before staging a replacement or selecting a file. */
    request.operation = CUVS_PAGE_RECOVERY_RETIRE_AUTHORIZED;
    status = authorize_index_recovery(&index, oid, locator, false, &meta, &request, root,
                                      degree, intermediate, algo, -1, lsn, 0, NULL, NULL);
    if (status != CUVS_STATUS_OK)
        goto after_install;

    for (;;)
    {
        uint64 from = 0;
        uint32 physical_dead_slots = 0;

        CHECK_FOR_INTERRUPTS();
        if (remaining)
        {
            uint32 count = Min(remaining, CUVS_PAGE_RECOVERY_BATCH);
            uint32 first = remaining - count;
            CuvsPageRecoveryHead found;
            uint32 i;

            request.operation = CUVS_PAGE_RECOVERY_FIND;
            request.count = count;
            request.placeholder_rows = 0;
            status = cuvs_ipc_page_recover(cuvs_socket_path, db, oid, meta.dim, meta.metric,
                                           degree, intermediate, algo, root, &request,
                                           lineage + first, -1, &found, NULL);
            if (status == CUVS_STATUS_NOT_FOUND)
            {
                if (meta.n_slots - lineage[first].n_slots > CUVS_PAGE_OVERLAY_MAX)
                    remaining = 0;
                else
                    remaining = first;
                continue;
            }
            if (status != CUVS_STATUS_OK)
                break;
            for (i = first; i < remaining; ++i)
                if (cuvs_page_recovery_head_matches(&lineage[i], &found))
                    break;
            if (i == remaining || meta.n_slots - lineage[i].n_slots > CUVS_PAGE_OVERLAY_MAX)
            {
                status = CUVS_STATUS_ERROR;
                break;
            }
            request.source = lineage[i];
            remaining = i;
            from = request.source.n_slots;
        }
        else
        {
            request.source = (CuvsPageRecoveryHead) {0};
            request.build_xid = U64FromFullTransactionId(GetTopFullTransactionId());
            rehydrate = true;
        }
        request.operation = CUVS_PAGE_RECOVERY_INSTALL_AUTHORIZED;
        request.count = 0;
        request.placeholder_rows = 0;
        /* Reset status so an early break never inherits CUVS_STATUS_OK from RETIRE/FIND. */
        status = CUVS_STATUS_ERROR;
        lock_busy = false;
        if (from < meta.n_slots)
        {
            bool read, waited_heap = false;
            bool got_heap_lock = ConditionalLockRelationOid(heap_oid, ShareUpdateExclusiveLock);

            if (!got_heap_lock && loaded)
            {
                /* Release index AccessShareLock before blocking on heap SUE so
                 * lock order is canonical (heap -> index) in PG's lock manager. */
                if (can_release_index && *index_p != NULL)
                {
                    index_close(*index_p, AccessShareLock);
                    *index_p = NULL;
                }
                waited_heap = true;
                got_heap_lock = page_recovery_lock_relation_bounded(
                    heap_oid, ShareUpdateExclusiveLock, total_deadline_ms - page_recovery_mono_ms());
                if (!got_heap_lock)
                {
                    int check_st = page_recovery_check_resident(db, oid, &meta, degree,
                                                                intermediate, algo, root, &request);
                    status = (check_st != CUVS_STATUS_NOT_FOUND) ? check_st
                                                                 : CUVS_STATUS_PAGE_RECOVERY_BUSY;
                    lock_busy = (status == CUVS_STATUS_PAGE_RECOVERY_BUSY);
                    break;
                }
            }
            else if (!got_heap_lock)
            {
                status = CUVS_STATUS_PAGE_RECOVERY_BUSY;
                lock_busy = true;
                break;
            }
            if ((*index_p == NULL &&
                 !page_recovery_reopen_index(oid, heap_oid, Max(total_deadline_ms - page_recovery_mono_ms(), 1000),
                                             index_p, &status, &lock_busy, &rel_missing)) ||
                !recovery_state_matches(*index_p, locator, &meta))
            {
                UnlockRelationOid(heap_oid, ShareUpdateExclusiveLock);
                if (*index_p != NULL)
                    status = CUVS_STATUS_NOT_CURRENT;
                break;
            }
            index = *index_p;
            if (waited_heap)
            {
                int check_st = page_recovery_check_resident(db, oid, &meta, degree,
                                                            intermediate, algo, root, &request);
                if (check_st != CUVS_STATUS_NOT_FOUND)
                {
                    UnlockRelationOid(heap_oid, ShareUpdateExclusiveLock);
                    resident = (check_st == CUVS_STATUS_OK);
                    status = check_st;
                    break;
                }
            }
            /* Only reading the heap needs a snapshot. Release it, and the
             * catalog snapshot table_open took, before the daemon round trips. */
            PushActiveSnapshot(GetTransactionSnapshot());
            heap = table_open(heap_oid, NoLock);
            corpus = OpenTemporaryFile(false);
#ifdef CUVS_TEST_HOOKS
            page_recovery_spool_test_gate();
#endif
            read = recovery_head_matches(index, &meta) &&
                cuvs_cagra_spool_recovery(index, heap, &meta, from, corpus, &request.placeholder_rows,
                                          &physical_dead_slots);
            table_close(heap, ShareUpdateExclusiveLock);
            PopActiveSnapshot();
            InvalidateCatalogSnapshot();
            if (!read)
            {
                status = recovery_head_matches(index, &meta) ? CUVS_STATUS_ERROR : CUVS_STATUS_NOT_CURRENT;
                break;
            }
        }
        else if (*index_p == NULL &&
                 !page_recovery_reopen_index(oid, heap_oid, Max(total_deadline_ms - page_recovery_mono_ms(), 1000),
                                             index_p, &status, &lock_busy, &rel_missing))
            break;
        index = *index_p;
        if (!recovery_state_matches(index, locator, &meta))
        {
            status = CUVS_STATUS_NOT_CURRENT;
            break;
        }
        for (int attempt = 0;; ++attempt)
        {
            status = authorize_index_recovery(index_p, oid, locator, loaded != NULL && can_release_index,
                                              &meta, &request, root, degree, intermediate, algo,
                                              corpus, lsn, physical_dead_slots, &lock_busy, &rel_missing);
            if (!loaded || status != CUVS_STATUS_PAGE_RECOVERY_BUSY || lock_busy ||
                attempt >= PAGE_RECOVERY_BUSY_MAX_RETRIES ||
                page_recovery_mono_ms() >= total_deadline_ms)
                break;
            CHECK_FOR_INTERRUPTS();
            pg_usleep(100000L);
            CHECK_FOR_INTERRUPTS();
            if (*index_p && !recovery_head_matches(*index_p, &meta))
            {
                status = CUVS_STATUS_NOT_CURRENT;
                break;
            }
        }
        if (corpus >= 0)
        {
            FileClose(corpus);
            corpus = -1;
        }
        if (status == CUVS_STATUS_OK)
        {
            installed = (*index_p != NULL);
            break;
        }
        if (rehydrate || (status != CUVS_STATUS_NOT_FOUND && status != CUVS_STATUS_PAGE_OVERLAY_HOST_FULL))
            break;
    }
after_install:
    if (corpus >= 0)
        FileClose(corpus);
    pfree(lineage);
    pfree(root);
    if (status == CUVS_STATUS_OK && !installed && !resident &&
        (*index_p != NULL || page_recovery_reopen_index(oid, heap_oid, 2000, index_p,
                                                        &status, &lock_busy, &rel_missing)))
        resident = true;
    else if (status == CUVS_STATUS_ERROR && loaded && can_release_index &&
             *index_p == NULL && !rel_missing)
    {
        if (page_recovery_reopen_index(oid, heap_oid, 2000, index_p, NULL, NULL, &rel_missing) &&
            !recovery_state_matches(*index_p, locator, &meta))
            status = CUVS_STATUS_NOT_CURRENT;
        else if (rel_missing)
            status = CUVS_STATUS_NOT_CURRENT;
    }
    if (!installed && !resident && loaded && !rel_missing &&
        status == CUVS_STATUS_NOT_CURRENT && head_attempt < PAGE_RECOVERY_HEAD_MAX_RETRIES &&
        page_recovery_mono_ms() < total_deadline_ms &&
        (*index_p != NULL ||
         page_recovery_reopen_index(oid, heap_oid, Max(total_deadline_ms - page_recovery_mono_ms(), 1000),
                                    index_p, &status, &lock_busy, &rel_missing)))
    {
        CHECK_FOR_INTERRUPTS();
        ++head_attempt;
        goto restart_head;
    }
    if (status_out)
        *status_out = status;
    if (lock_busy_out)
        *lock_busy_out = lock_busy;
    if (rel_missing_out)
        *rel_missing_out = rel_missing;
    if (loaded && (installed || resident))
    {
        *loaded = installed;
        return true;
    }
    /* The next sweep confirms what this attempt registered. */
    return false;
}

bool
cuvs_cagra_load_committed_status(Relation *index_p, bool *loaded, int *status_out,
                                 bool *lock_busy_out, bool *rel_missing_out)
{
    return recover_index(index_p, true, loaded, status_out, lock_busy_out, rel_missing_out);
}

bool
cuvs_cagra_load_committed(Relation index, bool *loaded)
{
    return recover_index(&index, false, loaded, NULL, NULL, NULL);
}

#ifdef CUVS_CAGRA_FOLD_ENABLED
PGDLLEXPORT void cuvs_cagra_recovery_launcher_main(Datum arg);
PGDLLEXPORT void cuvs_cagra_recovery_worker_main(Datum arg);

/* The launcher's answer for one database, passed in bgw_extra. */
typedef struct RecoverySweepGrant
{
    uint64 generation;
    bool reported; /* the daemon answered, so a sweep with nothing to do says DONE */
} RecoverySweepGrant;

StaticAssertDecl(sizeof(RecoverySweepGrant) <= BGW_EXTRALEN, "recovery sweep grant fits bgw_extra");

static void
recovery_sweep_request(CuvsPageSweepRequest *request, uint32 operation, uint64 generation)
{
    *request = (CuvsPageSweepRequest) {
        .length = sizeof(*request), .operation = operation, .generation = generation,
        .system_identifier = GetSystemIdentifier(), .boot_id = cuvs_cagra_pg_boot_id(),
    };
}

void
cuvs_cagra_recovery_worker_main(Datum arg)
{
    Oid database = DatumGetObjectId(arg);
    MemoryContext sweep;
    List *indexes = NIL;
    Relation catalog;
    SysScanDesc scan;
    HeapTuple tuple;
    Oid am;
    RecoverySweepGrant grant;
    volatile bool settled = true;

    if (!cuvs_pg_is_bgworker() || !OidIsValid(database) || RecoveryInProgress() ||
        !cuvs_cagra_pg_boot_id() || !cuvs_socket_path || !cuvs_socket_path[0])
        return;
    pqsignal(SIGTERM, die);
    BackgroundWorkerUnblockSignals();
    BackgroundWorkerInitializeConnectionByOid(database, InvalidOid, 0);
    memcpy(&grant, MyBgworkerEntry->bgw_extra, sizeof(grant));
    sweep = AllocSetContextCreate(TopMemoryContext, "CAGRA recovery sweep", ALLOCSET_SMALL_SIZES);

    SetCurrentStatementStartTimestamp();
    StartTransactionCommand();
    am = get_am_oid("cagra", true);
    if (OidIsValid(am))
    {
        catalog = table_open(RelationRelationId, AccessShareLock);
        scan = systable_beginscan(catalog, InvalidOid, false, NULL, 0, NULL);
        while (HeapTupleIsValid(tuple = systable_getnext(scan)))
        {
            Form_pg_class row = (Form_pg_class) GETSTRUCT(tuple);

            if (row->relkind == RELKIND_INDEX && row->relam == am)
            {
                MemoryContext previous = MemoryContextSwitchTo(sweep);
                indexes = lappend_oid(indexes, row->oid);
                MemoryContextSwitchTo(previous);
            }
        }
        systable_endscan(scan);
        table_close(catalog, AccessShareLock);
    }
    CommitTransactionCommand();

    ListCell *cell;
    foreach(cell, indexes)
    {
        Oid oid = lfirst_oid(cell);

        CHECK_FOR_INTERRUPTS();
        PG_TRY();
        {
            SetCurrentStatementStartTimestamp();
            StartTransactionCommand();
            /* No MVCC snapshot: checking an index reads only its pages and
             * talks to the daemon. Opening it builds the relcache entry under
             * the catalog snapshot, whose xmin would hold back VACUUM in this
             * database during the daemon round trip, so drop it once open. */
            if (ConditionalLockRelationOid(oid, AccessShareLock))
            {
                Relation index = try_relation_open(oid, NoLock);

                InvalidateCatalogSnapshot();
                if (index && index->rd_rel->relkind == RELKIND_INDEX && index->rd_rel->relam == am &&
                    index->rd_index->indisvalid && index->rd_index->indisready &&
                    index->rd_index->indislive &&
                    !recover_index(&index, false, NULL, NULL, NULL, NULL))
                    settled = false;
                if (index)
                    relation_close(index, NoLock);
            }
            else
                settled = false;
            CommitTransactionCommand();
        }
        PG_CATCH();
        {
            MemoryContextSwitchTo(TopMemoryContext);
            FlushErrorState();
            AbortCurrentTransaction();
            settled = false;
            elog(DEBUG1, "CAGRA recovery deferred for index %u", oid);
        }
        PG_END_TRY();
    }
    MemoryContextDelete(sweep);
    if (settled && grant.reported)
    {
        CuvsPageSweepRequest request;
        bool work;

        recovery_sweep_request(&request, CUVS_PAGE_SWEEP_DONE, grant.generation);
        (void) cuvs_ipc_page_sweep(cuvs_socket_path, database, &request, &work);
    }
}

#define CUVS_RECOVERY_WORKERS 4

/* Asks the daemon whether the database has recovery work. A daemon that does
 * not answer, or an older one without the query, gets a sweep as before;
 * *answering then turns false so the rest of this pass does not ask again. */
static bool
recovery_sweep_due(Oid database, RecoverySweepGrant *grant, bool *answering)
{
    CuvsPageSweepRequest request;
    bool work = true;

    *grant = (RecoverySweepGrant) {0};
    if (!*answering)
        return true;
    recovery_sweep_request(&request, CUVS_PAGE_SWEEP_QUERY, 0);
    grant->reported = cuvs_ipc_page_sweep(cuvs_socket_path, database, &request, &work) == CUVS_STATUS_OK;
    grant->generation = request.generation;
    *answering = grant->reported;
    return work;
}

void
cuvs_cagra_recovery_launcher_main(Datum arg)
{
    BackgroundWorkerHandle *running[CUVS_RECOVERY_WORKERS] = {0};
    Oid active[CUVS_RECOVERY_WORKERS] = {0};
    Oid last = InvalidOid;
    MemoryContext pass;

    (void) arg;
    if (!cuvs_pg_is_bgworker() || RecoveryInProgress() || !cuvs_cagra_pg_boot_id())
        return;
    pqsignal(SIGTERM, die);
    BackgroundWorkerUnblockSignals();
    /* No database connection: only the shared database catalog is read. */
    BackgroundWorkerInitializeConnection(NULL, NULL, 0);
    pass = AllocSetContextCreate(TopMemoryContext, "CAGRA recovery launcher pass", ALLOCSET_SMALL_SIZES);
    for (;;)
    {
        Oid candidates[CUVS_RECOVERY_WORKERS] = {0};
        RecoverySweepGrant grants[CUVS_RECOVERY_WORKERS] = {0};
        int available = 0;

        CHECK_FOR_INTERRUPTS();
        for (int i = 0; i < CUVS_RECOVERY_WORKERS; ++i)
        {
            pid_t pid;
            if (running[i] && GetBackgroundWorkerPid(running[i], &pid) == BGWH_STOPPED)
            {
                pfree(running[i]);
                running[i] = NULL;
                active[i] = InvalidOid;
            }
            if (!running[i])
                ++available;
        }
        if (available)
        {
            Relation catalog;
            SysScanDesc scan;
            HeapTuple tuple;
            List *databases = NIL;
            ListCell *cell;
            bool answering = true;

            SetCurrentStatementStartTimestamp();
            StartTransactionCommand();
            catalog = table_open(DatabaseRelationId, AccessShareLock);
            scan = systable_beginscan(catalog, InvalidOid, false, NULL, 0, NULL);
            while (HeapTupleIsValid(tuple = systable_getnext(scan)))
            {
                Form_pg_database row = (Form_pg_database) GETSTRUCT(tuple);
                bool busy = false;
                MemoryContext previous;

                if (!row->datallowconn)
                    continue;
                for (int i = 0; i < CUVS_RECOVERY_WORKERS; ++i)
                    busy |= active[i] == row->oid;
                if (busy)
                    continue;
                previous = MemoryContextSwitchTo(pass);
                databases = lappend_oid(databases, row->oid);
                MemoryContextSwitchTo(previous);
            }
            systable_endscan(scan);
            table_close(catalog, AccessShareLock);
            CommitTransactionCommand();

            /* Ask outside the transaction. A database with nothing to recover
             * gets no worker, so no snapshot of it holds back VACUUM. */
            foreach(cell, databases)
            {
                Oid next = lfirst_oid(cell);
                RecoverySweepGrant grant;

                CHECK_FOR_INTERRUPTS();
                if (!recovery_sweep_due(next, &grant, &answering))
                    continue;
                /* Round-robin by OID, wrapping after the last database. */
                for (int i = 0; i < available; ++i)
                    if (!OidIsValid(candidates[i]) ||
                        (next > last && candidates[i] <= last) ||
                        ((next > last) == (candidates[i] > last) && next < candidates[i]))
                    {
                        Oid displaced = candidates[i];
                        RecoverySweepGrant moved = grants[i];

                        candidates[i] = next;
                        grants[i] = grant;
                        if (!OidIsValid(displaced))
                            break;
                        next = displaced;
                        grant = moved;
                    }
            }
            MemoryContextReset(pass);

            int next = 0;
            for (int i = 0; i < CUVS_RECOVERY_WORKERS && next < available && OidIsValid(candidates[next]); ++i)
            {
                if (running[i])
                    continue;
                BackgroundWorker worker = fold_worker_config();

                strlcpy(worker.bgw_name, "pg_cuvs CAGRA recovery", sizeof(worker.bgw_name));
                strlcpy(worker.bgw_type, "pg_cuvs CAGRA recovery", sizeof(worker.bgw_type));
                strlcpy(worker.bgw_function_name, "cuvs_cagra_recovery_worker_main",
                        sizeof(worker.bgw_function_name));
                worker.bgw_main_arg = ObjectIdGetDatum(candidates[next]);
                memcpy(worker.bgw_extra, &grants[next], sizeof(grants[next]));
                MemoryContext previous = MemoryContextSwitchTo(TopMemoryContext);
                bool registered = RegisterDynamicBackgroundWorker(&worker, &running[i]);

                MemoryContextSwitchTo(previous);
                if (!registered)
                    break;
                active[i] = last = candidates[next++];
            }
        }
        ResetLatch(MyLatch);
        (void) WaitLatch(MyLatch, WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
                         1500L, PG_WAIT_EXTENSION);
    }
}

void
cuvs_cagra_register_recovery_launcher(void)
{
    BackgroundWorker worker = fold_worker_config();

    strlcpy(worker.bgw_name, "pg_cuvs CAGRA recovery launcher", sizeof(worker.bgw_name));
    strlcpy(worker.bgw_type, "pg_cuvs CAGRA recovery launcher", sizeof(worker.bgw_type));
    strlcpy(worker.bgw_function_name, "cuvs_cagra_recovery_launcher_main",
            sizeof(worker.bgw_function_name));
    worker.bgw_main_arg = (Datum) 0;
    worker.bgw_notify_pid = 0;
    worker.bgw_restart_time = 5;
    RegisterBackgroundWorker(&worker);
}

/* The daemon's fold producer polls every 100 ms and backs off for 1 s after
 * a deferral. A manual fold stops when no step has made progress for 30 s
 * and a later call continues. statement_timeout and cancellation can end it
 * sooner. */
#define FOLD_COMPACT_POLL_MS 100L
#define FOLD_COMPACT_STALL_MS 30000

#ifdef CUVS_TEST_HOOKS
bool cuvs_test_fold_single_step = false;
bool cuvs_test_page_rebuild = true;
int cuvs_test_rebuild_race = 0;
int cuvs_test_page_rebuild_timeout_s = 0;
#endif

/* Launch one worker step for this index and return its outcome. A rebuild
 * step also returns the graph width before and after. */
static CuvsFoldWorkerReport
run_fold_step(Relation index, uint64 index_nonce, bool fold_now, bool rebuild,
              uint32 *width_before, uint32 *width_after)
{
    BackgroundWorker worker = fold_worker_config();
    BackgroundWorkerHandle *handle;
    dsm_segment *segment;
    CuvsFoldWorkerShared *report;
    CuvsFoldWorkerScope scope;
    CuvsFoldWorkerReport outcome;

    segment = dsm_create(sizeof(*report), DSM_CREATE_NULL_IF_MAXSEGMENTS);
    if (!segment)
        return FOLD_WORKER_NO_SHM;
    report = dsm_segment_address(segment);
    memset(report, 0, sizeof(*report));
    pg_atomic_init_u32(&report->outcome, FOLD_WORKER_FAILED);
    scope = (CuvsFoldWorkerScope) {.index_oid = RelationGetRelid(index),
                                 .index_nonce = index_nonce,
                                 .report = dsm_segment_handle(segment),
                                 .fold_now = fold_now,
                                 .rebuild = rebuild};
#ifdef CUVS_TEST_HOOKS
    if (rebuild)
    {
        scope.race_pauses = cuvs_test_rebuild_race;
        scope.rebuild_timeout_s = cuvs_test_page_rebuild_timeout_s;
    }
#endif
    memcpy(worker.bgw_extra, &scope, sizeof(scope));
    if (!RegisterDynamicBackgroundWorker(&worker, &handle))
    {
        dsm_detach(segment);
        return FOLD_WORKER_NO_SLOT;
    }
    PG_TRY();
    {
        if (WaitForBackgroundWorkerShutdown(handle) != BGWH_STOPPED)
            ereport(ERROR, (errmsg("could not wait for the CAGRA fold worker")));
    }
    PG_CATCH();
    {
        TerminateBackgroundWorker(handle);
        PG_RE_THROW();
    }
    PG_END_TRY();
    outcome = pg_atomic_read_u32(&report->outcome);
    if (width_before)
        *width_before = report->width_before;
    if (width_after)
        *width_after = report->width_after;
    dsm_detach(segment);
    pfree(handle);
    return outcome;
}

/* Report routine step outcomes at the given level. Refusals stay NOTICEs. */
static void
report_fold_step(CuvsFoldWorkerReport outcome, int level)
{
    switch (outcome)
    {
        case FOLD_WORKER_IDLE:
            ereport(level, (errmsg("no eligible CAGRA pending rows to fold")));
            break;
        case FOLD_WORKER_PENDING:
        case FOLD_WORKER_SUPPLIED:
            ereport(level, (errmsg("CAGRA pending rows supplied or already queued")));
            break;
        case FOLD_WORKER_DEFERRED:
            ereport(level, (errmsg("CAGRA fold deferred")));
            break;
        case FOLD_WORKER_DISCARDED:
            ereport(level, (errmsg("CAGRA fold candidate no longer matches the index")));
            break;
        case FOLD_WORKER_PUBLISHED:
            ereport(level, (errmsg("CAGRA fold published")));
            break;
        case FOLD_WORKER_ACK_PENDING:
            ereport(level, (errmsg("CAGRA fold published with daemon acknowledgment pending")));
            break;
        case FOLD_WORKER_UNAVAILABLE:
            ereport(NOTICE, (errmsg("CAGRA fold daemon or graph unavailable")));
            break;
        case FOLD_WORKER_NO_GRAPH:
            ereport(NOTICE, (errmsg("CAGRA fold requires an existing base GPU graph")));
            break;
        case FOLD_WORKER_HOST_BUDGET:
            ereport(NOTICE, (errmsg("CAGRA fold supply deferred because the overlay host budget is full")));
            break;
        case FOLD_WORKER_NO_SHM:
            ereport(NOTICE, (errmsg("CAGRA fold deferred because shared memory is busy")));
            break;
        case FOLD_WORKER_NO_SLOT:
            ereport(NOTICE, (errmsg("CAGRA fold deferred because no worker slot is available")));
            break;
        default:
            ereport(ERROR, (errmsg("CAGRA fold worker exited before reporting an outcome")));
    }
}

/*
 * Rebuild the graph without its dead slots, at the index's graph_degree.
 * Report it as legacy compaction does: a NOTICE when the width changes, a
 * WARNING when the reloptions keep it, nothing otherwise. A rebuild that
 * could not run is reported at level: a NOTICE from pg_cuvs_compact, DEBUG1
 * from VACUUM, which ignores a failed legacy compaction too.
 */
static void
run_rebuild_step(Relation index, uint64 index_nonce, int level)
{
    int degree, intermediate;
    bool keep_width;
    uint32 before = 0, after = 0;
    CuvsFoldWorkerReport outcome;
    const char *reason = NULL;

#ifdef CUVS_TEST_HOOKS
    if (!cuvs_test_page_rebuild)
        return;
#endif
    cuvs_cagra_compact_width_params(index, &degree, &intermediate, &keep_width);
    outcome = run_fold_step(index, index_nonce, false, true, &before, &after);
    switch (outcome)
    {
        case FOLD_WORKER_IDLE:
            return;
        case FOLD_WORKER_REBUILT:
            cuvs_cagra_report_compact_width(index, keep_width, degree, intermediate, before, after);
            return;
        case FOLD_WORKER_DEFERRED:
            reason = "the index is busy";
            break;
        case FOLD_WORKER_DISCARDED:
            reason = "the index changed during the rebuild";
            break;
        case FOLD_WORKER_REBUILD_NO_VRAM:
            reason = "GPU memory is not available";
            break;
        case FOLD_WORKER_UNAVAILABLE:
            reason = "the daemon graph is unavailable";
            break;
        case FOLD_WORKER_NO_SHM:
            reason = "shared memory is busy";
            break;
        case FOLD_WORKER_NO_SLOT:
            reason = "no worker slot is available";
            break;
        default:
            ereport(level == NOTICE ? WARNING : LOG,
                    (errmsg("CAGRA compaction rebuild of index \"%s\" exited before reporting an outcome",
                            RelationGetRelationName(index))));
            return;
    }
    ereport(level, (errmsg("CAGRA compaction rebuild of index \"%s\" deferred because %s",
                            RelationGetRelationName(index), reason),
                     errhint("Call pg_cuvs_compact again, or let the next VACUUM compact the index.")));
}

void
cuvs_cagra_run_rebuild_worker(Relation index)
{
    CuvsCagraMeta meta;

    if (!cuvs_socket_path || !cuvs_socket_path[0] || !cuvs_cagra_pg_boot_id() ||
        RecoveryInProgress() || !RelationNeedsWAL(index) || !cuvs_cagra_read_meta(index, &meta))
        return;
    run_rebuild_step(index, meta.index_nonce, DEBUG1);
}

/*
 * Fold the pending rows present at the start of the call. Each step supplies
 * one batch or publishes one ready candidate. A queued candidate, a deferral
 * or a discarded candidate is polled until a step makes progress again.
 * IDLE means no committed visible prefix remains to supply. Once the rows
 * are folded, the graph is rebuilt without dead slots at the index's width.
 */
void
cuvs_cagra_run_fold_worker(Relation index)
{
    CuvsCagraMeta meta;
    uint64 target;
    TimestampTz progress_at;
    bool ack_pending = false;

    if (!cuvs_cagra_pg_boot_id() || RecoveryInProgress())
        ereport(ERROR, (errmsg("CAGRA fold requires a preloaded primary")));
    if (!cuvs_cagra_read_meta(index, &meta))
        ereport(ERROR, (errmsg("could not read the CAGRA metapage")));
#ifdef CUVS_TEST_HOOKS
    if (cuvs_test_fold_single_step)
    {
        report_fold_step(run_fold_step(index, meta.index_nonce, false, false, NULL, NULL), NOTICE);
        return;
    }
#endif
    /* Rows appended during the call do not extend it. Without a readable
     * tail, the worker's IDLE ends the call. */
    if (!cuvs_cagra_read_tail(index, &meta, RelationGetNumberOfBlocks(index), &target))
        target = PG_UINT64_MAX;

    /* The first step also retries an unacknowledged publication. */
    progress_at = GetCurrentTimestamp();
    do
    {
        uint64 folded = meta.folded;
        CuvsFoldWorkerReport outcome = run_fold_step(index, meta.index_nonce, true, false,
                                                     NULL, NULL);

        report_fold_step(outcome, DEBUG1);
        switch (outcome)
        {
            case FOLD_WORKER_ACK_PENDING:
                ack_pending = true;
                break;
            case FOLD_WORKER_PUBLISHED:
                ack_pending = false;
                break;
            case FOLD_WORKER_PENDING:
            case FOLD_WORKER_SUPPLIED:
            case FOLD_WORKER_DEFERRED:
            case FOLD_WORKER_DISCARDED:
                break;
            case FOLD_WORKER_IDLE:
                /* Nothing more can be supplied now. Rows that are not yet
                 * committed stay pending relative to a rebuilt base. */
                if (!ack_pending)
                    run_rebuild_step(index, meta.index_nonce, NOTICE);
                return;
            default:
                return;
        }
        if (!cuvs_cagra_read_meta(index, &meta))
            ereport(ERROR, (errmsg("could not read the CAGRA metapage")));
        if (meta.folded > folded || outcome == FOLD_WORKER_SUPPLIED ||
            outcome == FOLD_WORKER_PUBLISHED)
            progress_at = GetCurrentTimestamp();
        else if (TimestampDifferenceExceeds(progress_at, GetCurrentTimestamp(),
                                            FOLD_COMPACT_STALL_MS))
        {
            if (ack_pending)
                ereport(NOTICE, (errmsg("CAGRA fold published with daemon acknowledgment pending")));
            else
                ereport(NOTICE,
                        (errmsg("CAGRA fold stopped with pending rows remaining"),
                         errhint("Call pg_cuvs_compact again to continue folding.")));
            return;
        }
        else
        {
            ResetLatch(MyLatch);
            (void) WaitLatch(MyLatch, WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
                             FOLD_COMPACT_POLL_MS, PG_WAIT_EXTENSION);
        }
        CHECK_FOR_INTERRUPTS();
    } while (meta.folded < target || ack_pending);
    run_rebuild_step(index, meta.index_nonce, NOTICE);
}
#endif

#ifdef CUVS_TEST_HOOKS
PG_FUNCTION_INFO_V1(cuvs_test_launch_fold_worker);

Datum
cuvs_test_launch_fold_worker(PG_FUNCTION_ARGS)
{
    BackgroundWorker worker = fold_worker_config();
    BackgroundWorkerHandle *handle;

    if (!superuser())
        ereport(ERROR, (errmsg("the fold worker test requires a superuser")));
    if (!cuvs_cagra_pg_boot_id() || RecoveryInProgress())
        ereport(ERROR, (errmsg("the fold worker test requires a preloaded primary")));
    if (!RegisterDynamicBackgroundWorker(&worker, &handle))
        ereport(ERROR, (errmsg("could not start the fold worker test")));
    if (WaitForBackgroundWorkerShutdown(handle) != BGWH_STOPPED)
        ereport(ERROR, (errmsg("the fold worker test did not stop")));
    pfree(handle);
    PG_RETURN_VOID();
}
#endif
#endif
