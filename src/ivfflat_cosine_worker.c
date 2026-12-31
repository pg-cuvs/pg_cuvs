/*
 * ivfflat_cosine_worker.c — Dynamic background audit (for unknown indexes) and
 * REINDEX INDEX CONCURRENTLY recovery worker (for contaminated indexes) with
 * LWLock-protected O(1) shmem tracking, configurable concurrency cap,
 * batched snapshot-free entry-page audit, non-blocking DROP/CREATE DATABASE
 * worker shutdown, liveness/lease monitoring, FATAL exit cleanup, bounded
 * exponential backoff, post-exhaustion long-backoff automatic retry, manual
 * retry SRF, OID-pinned execution, exact own-_ccnew matching, and bounded
 * worker lock acquisition.
 */
#include "ivfflat_cosine_recover.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/relation.h"
#include "access/table.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "catalog/index.h"
#include "catalog/pg_class.h"
#include "catalog/pg_index.h"
#include "funcapi.h"
#include "libpq/pqsignal.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/parsenodes.h"
#include "postmaster/bgworker.h"
#include "postmaster/interrupt.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/lmgr.h"
#include "storage/lock.h"
#include "storage/proc.h"
#include "storage/procarray.h"
#include "tcop/dest.h"
#include "tcop/pquery.h"
#include "tcop/tcopprot.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/portal.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/tuplestore.h"
#include "utils/wait_event.h"

#include <ctype.h>
#include <signal.h>
#include <string.h>

PG_FUNCTION_INFO_V1(pg_cuvs_retry_ivfflat_cosine_recovery);

typedef struct {
    RelFileLocator loc;
    uint8 mode; /* enum IvfWorkerMode */
} IvfWorkerExtra;

static int cuvs_ivfflat_cosine_max_workers = IVF_COS_DEFAULT_MAX_WORKERS;
static bool w_owns_slot = false;
static RelFileLocator w_loc;

void
cuvs_ivfflat_cosine_worker_init_gucs(void)
{
    DefineCustomIntVariable(
        "cuvs.ivfflat_cosine_max_workers",
        "Maximum concurrent background IVFFlat cosine audit/recovery workers.",
        "Caps concurrent dynamic background workers performing IVFFlat cosine "
        "audits or REINDEX INDEX CONCURRENTLY rebuilds so background recovery "
        "does not exhaust max_worker_processes or I/O.",
        &cuvs_ivfflat_cosine_max_workers, IVF_COS_DEFAULT_MAX_WORKERS,
        1, 8, PGC_SIGHUP, 0, NULL, NULL, NULL);
}

static int64
ivf_retry_delay_us(int attempts)
{
    int shift = (attempts > 1) ? (attempts - 1) : 0;
    int64 delay;
#ifdef CUVS_TEST_HOOKS
    if (cuvs_test_ivfflat_recover_retry_ms > 0)
        return (int64) cuvs_test_ivfflat_recover_retry_ms * 1000;
#endif
    if (shift > 4) shift = 4;
    delay = IVF_COS_RETRY_BASE_US << shift;
    return (delay > IVF_COS_RETRY_MAX_US) ? IVF_COS_RETRY_MAX_US : delay;
}

static int64
ivf_slot_busy_us(void)
{
#ifdef CUVS_TEST_HOOKS
    if (cuvs_test_ivfflat_recover_retry_ms > 0)
        return (int64) cuvs_test_ivfflat_recover_retry_ms * 1000;
#endif
    return IVF_COS_SLOT_BUSY_US;
}

static int64
ivf_long_retry_us(void)
{
#ifdef CUVS_TEST_HOOKS
    if (cuvs_test_ivfflat_recover_long_retry_ms > 0)
        return (int64) cuvs_test_ivfflat_recover_long_retry_ms * 1000;
#endif
    return IVF_COS_LONG_RETRY_US;
}

static int64
ivf_lease_us(void)
{
#ifdef CUVS_TEST_HOOKS
    if (cuvs_test_ivfflat_recover_lease_ms > 0)
        return (int64) cuvs_test_ivfflat_recover_lease_ms * 1000;
#endif
    return IVF_COS_LEASE_US;
}

/* Signal all active audit/recovery workers connected to target_db so DROP DATABASE
 * and CREATE DATABASE ... TEMPLATE do not block on background recovery workers. */
void
ivf_cos_worker_signal_db_exit(Oid target_db)
{
    IvfCosShmem *shm = ivf_cos_shm();
    pid_t pids[IVF_COS_SLOTS];
    int npids = 0;

    if (!shm || !OidIsValid(target_db)) return;

    ivf_cos_shm_lock(LW_SHARED);
    for (int i = 0; i < IVF_COS_SLOTS; i++) {
        IvfCosSlot *sl = &shm->slots[i];
        if (sl->dbOid == target_db &&
            (sl->state == IVF_COS_AUDITING || sl->state == IVF_COS_REBUILDING) &&
            sl->worker_pid > 0)
            pids[npids++] = sl->worker_pid;
    }
    ivf_cos_shm_unlock();

    if (npids == 0) return;

    for (int i = 0; i < npids; i++) {
        if (BackendPidGetProc(pids[i]) != NULL)
            (void) kill(pids[i], SIGTERM);
    }

    /* Wait briefly (up to 1 s) for signaled workers to disconnect cleanly. */
    for (int wait_iter = 0; wait_iter < 50; wait_iter++) {
        bool any_alive = false;
        CHECK_FOR_INTERRUPTS();
        for (int i = 0; i < npids; i++) {
            if (pids[i] > 0 && BackendPidGetProc(pids[i]) != NULL) {
                any_alive = true;
                break;
            }
        }
        if (!any_alive) break;
        pg_usleep(20000L);
    }
}

/* Reclaim any expired dead active workers across the table so active_workers stays accurate. */
static void
ivf_reclaim_expired_workers(TimestampTz now, int64 lease_us)
{
    IvfCosShmem *shm = ivf_cos_shm();
    RelFileLocator check_locs[IVF_COS_SLOTS];
    pid_t check_pids[IVF_COS_SLOTS];
    int ncheck = 0;

    if (!shm) return;

    ivf_cos_shm_lock(LW_SHARED);
    if (shm->active_workers > 0) {
        for (int i = 0; i < IVF_COS_SLOTS; i++) {
            IvfCosSlot *sl = &shm->slots[i];
            if ((sl->state == IVF_COS_REBUILDING || sl->state == IVF_COS_AUDITING) &&
                now >= sl->lease_until) {
                check_locs[ncheck] = (RelFileLocator) { sl->spcOid, sl->dbOid, sl->relNumber };
                check_pids[ncheck] = sl->worker_pid;
                ncheck++;
            }
        }
    }
    ivf_cos_shm_unlock();

    if (ncheck == 0) return;

    for (int i = 0; i < ncheck; i++) {
        bool alive = (check_pids[i] > 0 && BackendPidGetProc(check_pids[i]) != NULL);
        bool bumped = false;
        IvfCosSlot *sl;

        ivf_cos_shm_lock(LW_EXCLUSIVE);
        sl = ivf_cos_shm_find_locked(&check_locs[i], false, false);
        if (sl && (sl->state == IVF_COS_REBUILDING || sl->state == IVF_COS_AUDITING) &&
            sl->worker_pid == check_pids[i]) {
            if (alive) {
                sl->lease_until = now + lease_us;
            } else {
                ivf_cos_shm_set_state_locked(sl, IVF_COS_FAILED);
                sl->worker_pid = 0;
                if (sl->attempts >= IVF_COS_MAX_ATTEMPTS) {
                    sl->not_before = now + ivf_long_retry_us();
                    sl->needs_ccnew_cleanup = !sl->needs_audit;
                    snprintf(sl->last_error, sizeof(sl->last_error),
                             "max retry attempts (%d) reached (next automatic retry in 1h; or call pg_cuvs_retry_ivfflat_cosine_recovery()): worker exited unexpectedly",
                             IVF_COS_MAX_ATTEMPTS);
                } else {
                    sl->not_before = now + ivf_retry_delay_us(sl->attempts);
                    strlcpy(sl->last_error, "background worker exited unexpectedly; retrying", sizeof(sl->last_error));
                }
                bumped = true;
            }
        }
        ivf_cos_shm_unlock();
        if (bumped) pg_atomic_fetch_add_u64(&shm->generation, 1);
    }
}

/* Check existing shmem slot, reclaim expired dead workers, enforce concurrency cap, decide spawn. */
uint8
ivf_cos_worker_check_existing_slot(Oid idxoid, const RelFileLocator *loc,
                                   char persistence, TimestampTz now,
                                   bool *need_spawn, uint8 *spawn_mode)
{
    IvfCosShmem *shm = ivf_cos_shm();
    IvfCosSlot *sl;
    uint8 state = IVF_COS_EMPTY;
    int64 lease_us = ivf_lease_us();
    bool need_reclaim = false;
    (void) idxoid;

    /* Fast shared-lock lookup for CLEAN entries (no exclusive lock or atomic traffic). */
    ivf_cos_shm_lock(LW_SHARED);
    sl = ivf_cos_shm_find_locked(loc, false, false);
    if (sl) {
        state = sl->state;
        if (state == IVF_COS_CLEAN) {
            ivf_cos_shm_unlock();
            return IVF_COS_CLEAN;
        }
        if ((state == IVF_COS_REBUILDING || state == IVF_COS_AUDITING) && now >= sl->lease_until)
            need_reclaim = true;
        else if (shm->active_workers >= cuvs_ivfflat_cosine_max_workers)
            need_reclaim = true;
    }
    ivf_cos_shm_unlock();

    if (state == IVF_COS_EMPTY) return IVF_COS_EMPTY;
    if (need_reclaim) ivf_reclaim_expired_workers(now, lease_us);

    ivf_cos_shm_lock(LW_EXCLUSIVE);
    sl = ivf_cos_shm_find_locked(loc, false, false);
    if (sl) {
        state = sl->state;
        if (state != IVF_COS_CLEAN) {
            sl->excluded_plans++;
            if (persistence != RELPERSISTENCE_TEMP && !RecoveryInProgress()) {
                bool can_retry_window = (state == IVF_COS_CONTAMINATED || state == IVF_COS_UNKNOWN ||
                                         state == IVF_COS_FAILED) && now >= sl->not_before;
                if (can_retry_window) {
                    if (shm->active_workers < cuvs_ivfflat_cosine_max_workers) {
                        /* After long post-exhaustion backoff, open a fresh 3-attempt window automatically. */
                        if (state == IVF_COS_FAILED && sl->attempts >= IVF_COS_MAX_ATTEMPTS)
                            sl->attempts = 0;
                        if (sl->attempts < IVF_COS_MAX_ATTEMPTS) {
                            uint8 mode = sl->needs_audit ? IVF_WORKER_AUDIT : IVF_WORKER_REBUILD;
                            ivf_cos_shm_set_state_locked(sl, sl->needs_audit ? IVF_COS_AUDITING : IVF_COS_REBUILDING);
                            sl->rebuild_started_at = now;
                            sl->lease_until = now + lease_us;
                            sl->worker_pid = 0;
                            sl->attempts++;
                            *need_spawn = true;
                            *spawn_mode = mode;
                            state = sl->state;
                        }
                    } else {
                        sl->not_before = now + ivf_slot_busy_us();
                        if (sl->last_error[0] == '\0' || strstr(sl->last_error, "concurrency cap") != NULL)
                            snprintf(sl->last_error, sizeof(sl->last_error),
                                     "concurrency cap (%d workers) reached; waiting for free worker slot",
                                     cuvs_ivfflat_cosine_max_workers);
                    }
                } else if (state == IVF_COS_FAILED && sl->needs_ccnew_cleanup) {
                    sl->needs_ccnew_cleanup = false;
                    *need_spawn = true;
                    *spawn_mode = IVF_WORKER_CLEANUP;
                }
            } else if ((state == IVF_COS_CONTAMINATED || state == IVF_COS_UNKNOWN) && sl->last_error[0] == '\0') {
                if (persistence == RELPERSISTENCE_TEMP)
                    strlcpy(sl->last_error, "temporary index; run REINDEX INDEX or pg_cuvs_recover_ivfflat_cosine() in owning session",
                            sizeof(sl->last_error));
                else if (RecoveryInProgress())
                    strlcpy(sl->last_error, "standby in recovery; excluded until audited/rebuilt on primary",
                            sizeof(sl->last_error));
            }
        }
    }
    ivf_cos_shm_unlock();
    return state;
}

/* Called under LW_EXCLUSIVE when a newly discovered unknown/contaminated slot is initialized. */
uint8
ivf_cos_worker_on_new_nonclean(IvfCosSlot *sl, uint8 initial_state,
                               char persistence, TimestampTz now,
                               bool *need_spawn, uint8 *spawn_mode)
{
    IvfCosShmem *shm = ivf_cos_shm();

    if (sl->detected_at == 0) sl->detected_at = now;
    sl->excluded_plans++;
    sl->needs_audit = (initial_state == IVF_COS_UNKNOWN);
    if (persistence == RELPERSISTENCE_TEMP) {
        ivf_cos_shm_set_state_locked(sl, initial_state);
        strlcpy(sl->last_error, "temporary index; run REINDEX INDEX or pg_cuvs_recover_ivfflat_cosine() in owning session",
                sizeof(sl->last_error));
        return initial_state;
    }
    if (RecoveryInProgress()) {
        ivf_cos_shm_set_state_locked(sl, initial_state);
        strlcpy(sl->last_error, "standby in recovery; excluded until audited/rebuilt on primary",
                sizeof(sl->last_error));
        return initial_state;
    }
    if (shm && shm->active_workers >= cuvs_ivfflat_cosine_max_workers) {
        ivf_cos_shm_set_state_locked(sl, initial_state);
        sl->not_before = now + ivf_slot_busy_us();
        snprintf(sl->last_error, sizeof(sl->last_error),
                 "concurrency cap (%d workers) reached; waiting for free worker slot",
                 cuvs_ivfflat_cosine_max_workers);
        return initial_state;
    }
    ivf_cos_shm_set_state_locked(sl, sl->needs_audit ? IVF_COS_AUDITING : IVF_COS_REBUILDING);
    sl->rebuild_started_at = now;
    sl->lease_until = now + ivf_lease_us();
    sl->worker_pid = 0;
    sl->attempts++;
    *need_spawn = true;
    *spawn_mode = sl->needs_audit ? IVF_WORKER_AUDIT : IVF_WORKER_REBUILD;
    return sl->state;
}

/* On FATAL / pg_terminate_backend / SIGTERM, never leave REBUILDING/AUDITING wedged. */
static void
ivf_worker_shmem_exit(int code, Datum arg)
{
    IvfCosShmem *shm = ivf_cos_shm();
    (void) code; (void) arg;
    if (!w_owns_slot || !shm || MyProc == NULL) return;
    w_owns_slot = false;
    {
        TimestampTz now = GetCurrentTimestamp();
        IvfCosSlot *sl;
        bool bumped = false;

        ivf_cos_shm_lock(LW_EXCLUSIVE);
        sl = ivf_cos_shm_find_locked(&w_loc, false, false);
        if (sl && (sl->state == IVF_COS_REBUILDING || sl->state == IVF_COS_AUDITING)) {
            ivf_cos_shm_set_state_locked(sl, IVF_COS_FAILED);
            sl->worker_pid = 0;
            if (sl->attempts >= IVF_COS_MAX_ATTEMPTS) {
                sl->not_before = now + ivf_long_retry_us();
                sl->needs_ccnew_cleanup = !sl->needs_audit;
                snprintf(sl->last_error, sizeof(sl->last_error),
                         "max retry attempts (%d) reached (next automatic retry in 1h; or call pg_cuvs_retry_ivfflat_cosine_recovery()): worker terminated before completion",
                         IVF_COS_MAX_ATTEMPTS);
            } else {
                sl->not_before = now + ivf_retry_delay_us(sl->attempts);
                strlcpy(sl->last_error, "worker terminated before completion; retrying", sizeof(sl->last_error));
            }
            bumped = true;
        }
        ivf_cos_shm_unlock();
        if (bumped) pg_atomic_fetch_add_u64(&shm->generation, 1);
    }
}

void
ivf_cos_spawn_worker(Oid idxoid, const RelFileLocator *loc, uint8 mode)
{
    BackgroundWorker w; BackgroundWorkerHandle *h; IvfWorkerExtra extra;
    IvfCosShmem *shm = ivf_cos_shm();

    memset(&w, 0, sizeof(w));
    memset(&extra, 0, sizeof(extra));
    extra.loc = *loc;
    extra.mode = mode;
    snprintf(w.bgw_name, BGW_MAXLEN, "pg_cuvs ivfflat cosine recover %u", idxoid);
    snprintf(w.bgw_type, BGW_MAXLEN, "pg_cuvs ivfflat cosine recover");
    w.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
    w.bgw_start_time = BgWorkerStart_RecoveryFinished;
    w.bgw_restart_time = BGW_NEVER_RESTART;
    snprintf(w.bgw_library_name, BGW_MAXLEN, "pg_cuvs");
    snprintf(w.bgw_function_name, BGW_MAXLEN, "cuvs_ivfflat_cosine_recover_worker_main");
    w.bgw_main_arg = ObjectIdGetDatum(idxoid);
    memcpy(w.bgw_extra, &extra, sizeof(extra));

    if (!RegisterDynamicBackgroundWorker(&w, &h) && shm && mode != IVF_WORKER_CLEANUP) {
        TimestampTz now = GetCurrentTimestamp();
        IvfCosSlot *sl;
        ivf_cos_shm_lock(LW_EXCLUSIVE);
        sl = ivf_cos_shm_find_locked(loc, false, false);
        if (sl && (sl->state == IVF_COS_REBUILDING || sl->state == IVF_COS_AUDITING)) {
            ivf_cos_shm_set_state_locked(sl, sl->needs_audit ? IVF_COS_UNKNOWN : IVF_COS_CONTAMINATED);
            sl->worker_pid = 0;
            if (sl->attempts > 0) sl->attempts--;
            sl->not_before = now + ivf_slot_busy_us();
            strlcpy(sl->last_error, "no free background worker slot; retrying", sizeof(sl->last_error));
        }
        ivf_cos_shm_unlock();
    }
}

/* Match ONLY exact PostgreSQL ChooseRelationName _ccnew[digits] output for orig_relname.
 * Never matches a shorter-prefix unrelated index such as idx_ccnew5 against idx_emb. */
static bool
ivf_name_matches_ccnew(const char *cand_name, const char *orig_relname)
{
    const char *p, *q;
    size_t orig_len, cand_len, prefix_len, suffix_len, expected_prefix;

    if (!cand_name || !orig_relname || !orig_relname[0]) return false;
    p = strstr(cand_name, "_ccnew");
    if (!p) return false;
    while ((q = strstr(p + 1, "_ccnew")) != NULL) p = q;

    for (q = p + 6; *q != '\0'; q++)
        if (!isdigit((unsigned char) *q)) return false;

    orig_len = strlen(orig_relname);
    cand_len = strlen(cand_name);
    prefix_len = (size_t) (p - cand_name);
    suffix_len = cand_len - prefix_len;

    if (orig_len + suffix_len < NAMEDATALEN) {
        if (prefix_len != orig_len) return false;
    } else {
        expected_prefix = (NAMEDATALEN - 1 > suffix_len) ? (NAMEDATALEN - 1 - suffix_len) : 0;
        if (expected_prefix == 0 || cand_len != NAMEDATALEN - 1 || prefix_len != expected_prefix)
            return false;
    }
    return (strncmp(cand_name, orig_relname, prefix_len) == 0);
}

static bool
ivf_oid_in_list(Oid target, const Oid *list, int n)
{
    for (int i = 0; i < n; i++) if (list[i] == target) return true;
    return false;
}

static int
ivf_collect_invalid_indexes(Oid heap_oid, Oid *out_oids, int max_oids)
{
    Relation pg_idx = table_open(IndexRelationId, AccessShareLock);
    ScanKeyData skey; SysScanDesc scan; HeapTuple tup;
    int n = 0;
    ScanKeyInit(&skey, Anum_pg_index_indrelid, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(heap_oid));
    scan = systable_beginscan(pg_idx, IndexIndrelidIndexId, true, NULL, 1, &skey);
    while (HeapTupleIsValid(tup = systable_getnext(scan))) {
        Form_pg_index ix = (Form_pg_index) GETSTRUCT(tup);
        if (!ix->indisvalid && n < max_oids) out_oids[n++] = ix->indexrelid;
    }
    systable_endscan(scan);
    table_close(pg_idx, AccessShareLock);
    return n;
}

/* Drop ONLY invalid _ccnew IVFFlat indexes created by our own failed attempt. */
static void
ivf_cleanup_own_ccnew(Oid heap_oid, const char *orig_relname, const Oid *pre_invalids, int n_pre)
{
    Oid ivf_am, drop_oids[32];
    int n_drop = 0;
    if (!OidIsValid(heap_oid) || !orig_relname || !orig_relname[0]) return;

    StartTransactionCommand(); PushActiveSnapshot(GetTransactionSnapshot());
    ivf_cos_refresh_opclass_cache();
    ivf_am = ivf_cos_ivf_am();
    if (OidIsValid(ivf_am)) {
        Oid cur_inv[64];
        int n_cur = ivf_collect_invalid_indexes(heap_oid, cur_inv, 64);
        for (int i = 0; i < n_cur && n_drop < 32; i++) {
            Relation cand;
            if (ivf_oid_in_list(cur_inv[i], pre_invalids, n_pre)) continue;
            if (!(cand = try_relation_open(cur_inv[i], AccessShareLock))) continue;
            if (cand->rd_rel->relkind == RELKIND_INDEX && cand->rd_rel->relam == ivf_am &&
                !cand->rd_index->indisvalid && ivf_name_matches_ccnew(RelationGetRelationName(cand), orig_relname))
                drop_oids[n_drop++] = cur_inv[i];
            relation_close(cand, AccessShareLock);
        }
    }
    PopActiveSnapshot(); CommitTransactionCommand();

    for (int i = 0; i < n_drop; i++) {
        MemoryContext cmd_cxt = AllocSetContextCreate(TopMemoryContext, "IvfCosDropCcnew", ALLOCSET_DEFAULT_SIZES), old_cxt;
        Relation cand; char *nsp, *rname, *sql;
        DropStmt *stmt; PlannedStmt *pstmt; List *stmts; Portal portal; QueryCompletion qc;

        StartTransactionCommand();
        LockRelationOid(drop_oids[i], ShareUpdateExclusiveLock);
        cand = try_relation_open(drop_oids[i], NoLock);
        if (!cand || cand->rd_rel->relkind != RELKIND_INDEX || cand->rd_index->indisvalid ||
            !ivf_name_matches_ccnew(RelationGetRelationName(cand), orig_relname)) {
            if (cand) relation_close(cand, NoLock);
            CommitTransactionCommand(); MemoryContextDelete(cmd_cxt); continue;
        }
        old_cxt = MemoryContextSwitchTo(cmd_cxt);
        nsp = pstrdup(get_namespace_name(RelationGetNamespace(cand)));
        rname = pstrdup(RelationGetRelationName(cand));
        sql = psprintf("DROP INDEX CONCURRENTLY IF EXISTS %s", quote_qualified_identifier(nsp, rname));
        stmt = makeNode(DropStmt);
        stmt->removeType = OBJECT_INDEX;
        stmt->objects = list_make1(list_make2(makeString(pstrdup(nsp)), makeString(pstrdup(rname))));
        stmt->behavior = DROP_RESTRICT; stmt->missing_ok = true; stmt->concurrent = true;
        pstmt = makeNode(PlannedStmt);
        pstmt->commandType = CMD_UTILITY; pstmt->utilityStmt = (Node *) stmt; pstmt->canSetTag = true;
        stmts = list_make1(pstmt);
        MemoryContextSwitchTo(old_cxt);
        relation_close(cand, NoLock);

        ereport(LOG, (errmsg("pg_cuvs: cleaning up invalid leftover index %s.%s", nsp, rname)));
        portal = CreateNewPortal(); portal->visible = false;
        PortalDefineQuery(portal, NULL, sql, CMDTAG_DROP_INDEX, stmts, NULL);
        PortalStart(portal, NULL, 0, InvalidSnapshot);
#if PG_VERSION_NUM >= 180000
        (void) PortalRun(portal, FETCH_ALL, true, None_Receiver, None_Receiver, &qc);
#else
        (void) PortalRun(portal, FETCH_ALL, true, true, None_Receiver, None_Receiver, &qc);
#endif
        PortalDrop(portal, false);
        CommitTransactionCommand();
        MemoryContextDelete(cmd_cxt);
    }
}

/* OID-pinned REINDEX INDEX CONCURRENTLY: holds ShareUpdateExclusiveLock on idxoid across RangeVar resolution. */
static bool
ivf_run_reindex_by_oid(Oid idxoid, const RelFileLocator *old_loc,
                       char **out_nsp, Oid *out_nsp_oid, char **out_rel)
{
    MemoryContext cmd_cxt = AllocSetContextCreate(TopMemoryContext, "IvfCosReindexCmd", ALLOCSET_DEFAULT_SIZES), old_cxt;
    Relation idxrel; char *nsp, *rel, *sql; Oid nsp_oid;
    ReindexStmt *stmt; PlannedStmt *pstmt; List *stmts; Portal portal; QueryCompletion qc;

    StartTransactionCommand();
    LockRelationOid(idxoid, ShareUpdateExclusiveLock);
    idxrel = try_relation_open(idxoid, NoLock);
    if (!idxrel || idxrel->rd_rel->relkind != RELKIND_INDEX ||
        idxrel->rd_rel->relpersistence == RELPERSISTENCE_TEMP ||
        idxrel->rd_locator.spcOid != old_loc->spcOid ||
        idxrel->rd_locator.dbOid != old_loc->dbOid ||
        idxrel->rd_locator.relNumber != old_loc->relNumber) {
        if (idxrel) relation_close(idxrel, NoLock);
        CommitTransactionCommand(); MemoryContextDelete(cmd_cxt); return false;
    }

    nsp_oid = RelationGetNamespace(idxrel);
    old_cxt = MemoryContextSwitchTo(cmd_cxt);
    nsp = pstrdup(get_namespace_name(nsp_oid));
    rel = pstrdup(RelationGetRelationName(idxrel));
    sql = psprintf("REINDEX INDEX CONCURRENTLY %s", quote_qualified_identifier(nsp, rel));
    stmt = makeNode(ReindexStmt);
    stmt->kind = REINDEX_OBJECT_INDEX;
    stmt->relation = makeRangeVar(pstrdup(nsp), pstrdup(rel), -1);
    stmt->params = list_make1(makeDefElem("concurrently", NULL, -1));
    pstmt = makeNode(PlannedStmt);
    pstmt->commandType = CMD_UTILITY; pstmt->utilityStmt = (Node *) stmt; pstmt->canSetTag = true;
    stmts = list_make1(pstmt);
    MemoryContextSwitchTo(old_cxt);

    *out_nsp = MemoryContextStrdup(TopMemoryContext, nsp);
    *out_nsp_oid = nsp_oid;
    *out_rel = MemoryContextStrdup(TopMemoryContext, rel);
    relation_close(idxrel, NoLock);

    ereport(LOG, (errmsg("pg_cuvs: starting background %s (oid=%u)", sql, idxoid)));
    portal = CreateNewPortal(); portal->visible = false;
    PortalDefineQuery(portal, NULL, sql, CMDTAG_REINDEX, stmts, NULL);
    PortalStart(portal, NULL, 0, InvalidSnapshot);
#if PG_VERSION_NUM >= 180000
    (void) PortalRun(portal, FETCH_ALL, true, None_Receiver, None_Receiver, &qc);
#else
    (void) PortalRun(portal, FETCH_ALL, true, true, None_Receiver, None_Receiver, &qc);
#endif
    PortalDrop(portal, false);
    CommitTransactionCommand();
    MemoryContextDelete(cmd_cxt);
    return true;
}

void
cuvs_ivfflat_cosine_recover_worker_main(Datum main_arg)
{
    Oid idxoid = DatumGetObjectId(main_arg);
    IvfWorkerExtra extra; RelFileLocator old_loc; LOCKTAG tag;
    IvfCosShmem *shm = ivf_cos_shm();
    char *volatile nspname = NULL, *volatile relname = NULL;
    volatile Oid nsp_oid = InvalidOid, heap_oid = InvalidOid;
    volatile bool still_needed = false, was_dropped = false, audited_clean = false;
    volatile bool is_hv = false;
    volatile uint8 cur_mode;
    Oid *volatile pre_invalids = NULL;
    volatile int n_pre = 0;

    pqsignal(SIGINT, StatementCancelHandler);
    pqsignal(SIGTERM, die);
    pqsignal(SIGHUP, SignalHandlerForConfigReload);
    BackgroundWorkerUnblockSignals();
    memcpy(&extra, MyBgworkerEntry->bgw_extra, sizeof(extra));
    old_loc = extra.loc;
    cur_mode = extra.mode;
    w_loc = old_loc;
    w_owns_slot = (cur_mode != IVF_WORKER_CLEANUP);

    BackgroundWorkerInitializeConnectionByOid(old_loc.dbOid, InvalidOid, 0);
    /* Register after InitPostgres so ivf_worker_shmem_exit runs LIFO before ProcKill (MyProc valid). */
    on_shmem_exit(ivf_worker_shmem_exit, 0);

    if (shm && cur_mode != IVF_WORKER_CLEANUP) {
        TimestampTz now = GetCurrentTimestamp();
        int64 lease_us = ivf_lease_us();
        IvfCosSlot *sl;
        ivf_cos_shm_lock(LW_EXCLUSIVE);
        sl = ivf_cos_shm_find_locked(&old_loc, false, false);
        if (sl && (sl->state == IVF_COS_REBUILDING || sl->state == IVF_COS_AUDITING)) {
            sl->worker_pid = MyProcPid;
            sl->lease_until = now + lease_us;
        }
        ivf_cos_shm_unlock();
    }

    /*
     * Serialize per-index workers in USER_LOCKMETHOD (advisory lock space with
     * dedicated objsubid IVF_COS_LOCKSUBID) with a bounded wait so a duplicate
     * worker never blocks indefinitely.
     */
    SET_LOCKTAG_ADVISORY(tag, MyDatabaseId, RelationRelationId, idxoid, IVF_COS_LOCKSUBID);
    if (cur_mode == IVF_WORKER_CLEANUP) {
        if (LockAcquire(&tag, ExclusiveLock, true, true) == LOCKACQUIRE_NOT_AVAIL) {
            w_owns_slot = false;
            proc_exit(0);
        }
    } else {
        bool got_lock = false;
        for (int tries = 0; tries < 20; tries++) {
            if (LockAcquire(&tag, ExclusiveLock, true, true) != LOCKACQUIRE_NOT_AVAIL) {
                got_lock = true;
                break;
            }
            CHECK_FOR_INTERRUPTS();
            pg_usleep(25000L);
        }
        if (!got_lock) {
            if (shm) {
                TimestampTz now = GetCurrentTimestamp();
                IvfCosSlot *sl;
                ivf_cos_shm_lock(LW_EXCLUSIVE);
                sl = ivf_cos_shm_find_locked(&old_loc, false, false);
                if (sl && (sl->state == IVF_COS_REBUILDING || sl->state == IVF_COS_AUDITING)) {
                    ivf_cos_shm_set_state_locked(sl, sl->needs_audit ? IVF_COS_UNKNOWN : IVF_COS_CONTAMINATED);
                    sl->worker_pid = 0;
                    if (sl->attempts > 0) sl->attempts--;
                    sl->not_before = now + ivf_slot_busy_us();
                    strlcpy(sl->last_error, "another recovery worker holds index lock; retrying", sizeof(sl->last_error));
                }
                ivf_cos_shm_unlock();
            }
            w_owns_slot = false;
            proc_exit(0);
        }
    }

    PG_TRY();
    {
        Oid prior_pre_buf[64], state_relid = InvalidOid, pk_oid = InvalidOid;
        RelFileNumber row_relnum = InvalidRelFileNumber;
        char row_status[32] = {0};
        int n_prior_pre = 0;
        bool prior_in_prog = false, has_row = false;

        StartTransactionCommand(); PushActiveSnapshot(GetTransactionSnapshot());
        ivf_cos_refresh_opclass_cache();
        if (!RecoveryInProgress()) {
            Relation idxrel = try_relation_open(idxoid, AccessShareLock);
            if (!idxrel) {
                was_dropped = true;
            } else {
                bool hv_flag = false;
                if (idxrel->rd_rel->relkind == RELKIND_INDEX &&
                    idxrel->rd_rel->relpersistence != RELPERSISTENCE_TEMP &&
                    idxrel->rd_rel->relam == ivf_cos_ivf_am() &&
                    idxrel->rd_index->indnkeyatts >= 1 &&
                    ivf_cos_is_cosine_opfamily(idxrel->rd_opfamily[0], &hv_flag) &&
                    idxrel->rd_locator.spcOid == old_loc.spcOid &&
                    idxrel->rd_locator.dbOid == old_loc.dbOid &&
                    idxrel->rd_locator.relNumber == old_loc.relNumber) {
                    nsp_oid = RelationGetNamespace(idxrel);
                    nspname = MemoryContextStrdup(TopMemoryContext, get_namespace_name(nsp_oid));
                    relname = MemoryContextStrdup(TopMemoryContext, RelationGetRelationName(idxrel));
                    heap_oid = idxrel->rd_index->indrelid;
                    is_hv = hv_flag;
                    still_needed = true;
                }
                relation_close(idxrel, AccessShareLock);
            }
            if (still_needed && ivf_cos_state_table_oids(&state_relid, &pk_oid) == IVF_EXT_READY) {
                Oid *tmp_pre = NULL; int tmp_n = 0;
                has_row = ivf_cos_state_table_read(state_relid, pk_oid, idxoid,
                                                   &row_relnum, row_status, sizeof(row_status),
                                                   &prior_in_prog, &tmp_pre, &tmp_n);
                if (has_row && tmp_pre) {
                    n_prior_pre = (tmp_n < 64) ? tmp_n : 64;
                    memcpy(prior_pre_buf, tmp_pre, sizeof(Oid) * n_prior_pre);
                    pfree(tmp_pre);
                }
            }
        }
        PopActiveSnapshot(); CommitTransactionCommand();

        /* Batched snapshot-free background audit: scans IVF_AUDIT_BATCH_PAGES per
         * short transaction without holding an ActiveSnapshot (never blocks VACUUM
         * horizon), releasing AccessShareLock and re-verifying relNumber per batch. */
        if (still_needed && cur_mode != IVF_WORKER_CLEANUP &&
            (cur_mode == IVF_WORKER_AUDIT || !has_row || row_relnum != old_loc.relNumber)) {
            BlockNumber next_blk = 1;
            int64 total_pages = 0;
            enum IvfAuditOutcome outcome = IVF_AUDIT_CLEAN;

            for (;;) {
                Relation idxrel;
                BlockNumber next_after = InvalidBlockNumber;
                IvfAuditCounts batch_cnt;

                CHECK_FOR_INTERRUPTS();
                if (ConfigReloadPending) {
                    ConfigReloadPending = false;
                    ProcessConfigFile(PGC_SIGHUP);
                }
#ifdef CUVS_TEST_HOOKS
                if (cuvs_test_ivfflat_audit_delay_ms > 0) {
                    TimestampTz delay_end = GetCurrentTimestamp() +
                        (int64) cuvs_test_ivfflat_audit_delay_ms * 1000;
                    while (GetCurrentTimestamp() < delay_end) {
                        long rem_ms;
                        if (ConfigReloadPending) {
                            ConfigReloadPending = false;
                            ProcessConfigFile(PGC_SIGHUP);
                            if (cuvs_test_ivfflat_audit_delay_ms <= 0)
                                break;
                        }
                        rem_ms = (long) ((delay_end - GetCurrentTimestamp()) / 1000) + 1;
                        ResetLatch(MyLatch);
                        CHECK_FOR_INTERRUPTS();
                        (void) WaitLatch(MyLatch, WL_LATCH_SET | WL_TIMEOUT | WL_POSTMASTER_DEATH,
                                         rem_ms, PG_WAIT_EXTENSION);
                        CHECK_FOR_INTERRUPTS();
                    }
                }
#endif
                StartTransactionCommand();
                idxrel = try_relation_open(idxoid, AccessShareLock);
                if (!idxrel || idxrel->rd_locator.relNumber != old_loc.relNumber) {
                    if (idxrel) relation_close(idxrel, AccessShareLock);
                    CommitTransactionCommand();
                    still_needed = false;
                    break;
                }
                outcome = ivf_cos_scan_entry_pages_seq(idxrel, is_hv, true,
                                                       next_blk, IVF_AUDIT_BATCH_PAGES,
                                                       &next_after, &batch_cnt);
                total_pages += batch_cnt.pages;
                relation_close(idxrel, AccessShareLock);
                CommitTransactionCommand();

                if (shm) {
                    TimestampTz bnow = GetCurrentTimestamp();
                    int64 lease_us = ivf_lease_us();
                    IvfCosSlot *sl;
                    ivf_cos_shm_lock(LW_EXCLUSIVE);
                    sl = ivf_cos_shm_find_locked(&old_loc, false, false);
                    if (sl && (sl->state == IVF_COS_AUDITING || sl->state == IVF_COS_REBUILDING)) {
                        sl->lease_until = bnow + lease_us;
                        sl->pages_scanned = (uint32) total_pages;
                    }
                    ivf_cos_shm_unlock();
                }

                if (outcome != IVF_AUDIT_CLEAN || !BlockNumberIsValid(next_after))
                    break;
                next_blk = next_after;
            }

            if (still_needed) {
                TimestampTz now = GetCurrentTimestamp();
                char *qname = quote_qualified_identifier(nspname ? nspname : "public",
                                                         relname ? relname : "(unknown)");

                if (outcome == IVF_AUDIT_UNREADABLE) {
                    /* Fail-closed: never mark unrecognized metapage clean or enter rebuild loop. */
                    if (shm) {
                        IvfCosSlot *sl;
                        ivf_cos_shm_lock(LW_EXCLUSIVE);
                        sl = ivf_cos_shm_find_locked(&old_loc, false, false);
                        if (sl) {
                            ivf_cos_shm_set_state_locked(sl, IVF_COS_FAILED);
                            sl->worker_pid = 0;
                            sl->attempts = IVF_COS_MAX_ATTEMPTS;
                            sl->not_before = now + ivf_long_retry_us();
                            strlcpy(sl->last_error,
                                    "unrecognized IVFFlat metapage format; excluded for exact results",
                                    sizeof(sl->last_error));
                        }
                        ivf_cos_shm_unlock();
                        pg_atomic_fetch_add_u64(&shm->generation, 1);
                    }
                    ereport(WARNING,
                            (errmsg("pg_cuvs: background audit found unrecognized metapage format on %s (oid=%u); leaving excluded",
                                    qname, idxoid)));
                    pfree(qname);
                    w_owns_slot = false;
                    LockRelease(&tag, ExclusiveLock, true);
                    proc_exit(0);
                } else if (outcome == IVF_AUDIT_CLEAN) {
                    StartTransactionCommand(); PushActiveSnapshot(GetTransactionSnapshot());
                    if (ivf_cos_state_table_oids(&state_relid, &pk_oid) == IVF_EXT_READY)
                        ivf_cos_state_table_upsert(state_relid, pk_oid, idxoid, old_loc.relNumber,
                                                   "clean", false, NULL, 0);
                    if (OidIsValid(heap_oid)) CacheInvalidateRelcacheByRelid(heap_oid);
                    CacheInvalidateRelcacheByRelid(idxoid);
                    PopActiveSnapshot(); CommitTransactionCommand();

                    if (shm) {
                        IvfCosSlot *sl;
                        ivf_cos_shm_lock(LW_EXCLUSIVE);
                        sl = ivf_cos_shm_find_locked(&old_loc, false, true);
                        if (sl) {
                            ivf_cos_shm_set_meta(sl, idxoid, heap_oid, qname);
                            ivf_cos_shm_set_state_locked(sl, IVF_COS_CLEAN);
                            sl->needs_audit = false;
                            sl->worker_pid = 0;
                            sl->pages_scanned = (uint32) total_pages;
                            sl->recovered_at = now;
                            sl->last_error[0] = '\0';
                        }
                        ivf_cos_shm_unlock();
                        pg_atomic_fetch_add_u64(&shm->generation, 1);
                    }
                    ereport(LOG, (errmsg("pg_cuvs: background audit confirmed clean IVFFlat cosine index %s (oid=%u, %lld pages)",
                                         qname, idxoid, (long long) total_pages)));
                    audited_clean = true;
                    still_needed = false;
                } else {
                    StartTransactionCommand(); PushActiveSnapshot(GetTransactionSnapshot());
                    if (ivf_cos_state_table_oids(&state_relid, &pk_oid) == IVF_EXT_READY)
                        ivf_cos_state_table_upsert(state_relid, pk_oid, idxoid, old_loc.relNumber,
                                                   "contaminated", prior_in_prog,
                                                   prior_in_prog ? prior_pre_buf : NULL,
                                                   prior_in_prog ? n_prior_pre : 0);
                    PopActiveSnapshot(); CommitTransactionCommand();

                    if (shm) {
                        int64 lease_us = ivf_lease_us();
                        IvfCosSlot *sl;
                        ivf_cos_shm_lock(LW_EXCLUSIVE);
                        sl = ivf_cos_shm_find_locked(&old_loc, false, false);
                        if (sl) {
                            ivf_cos_shm_set_state_locked(sl, IVF_COS_REBUILDING);
                            sl->needs_audit = false;
                            sl->pages_scanned = (uint32) total_pages;
                            sl->lease_until = now + lease_us;
                        }
                        ivf_cos_shm_unlock();
                    }
                    cur_mode = IVF_WORKER_REBUILD;
                }
                pfree(qname);
            }

            if (audited_clean) {
                w_owns_slot = false;
                LockRelease(&tag, ExclusiveLock, true);
                proc_exit(0);
            }
        }

        if (still_needed && prior_in_prog) {
            volatile bool prior_cleaned = false;
            PG_TRY(2);
            {
                if (cur_mode != IVF_WORKER_CLEANUP)
                    SetConfigOption("lock_timeout", "500ms", PGC_USERSET, PGC_S_SESSION);
                ivf_cleanup_own_ccnew(heap_oid, relname, prior_pre_buf, n_prior_pre);
                SetConfigOption("lock_timeout", "0", PGC_USERSET, PGC_S_SESSION);
                prior_cleaned = true;
            }
            PG_CATCH(2);
            {
                if (geterrcode() != ERRCODE_LOCK_NOT_AVAILABLE) {
                    SetConfigOption("lock_timeout", "0", PGC_USERSET, PGC_S_SESSION);
                    PG_RE_THROW();
                }
                MemoryContextSwitchTo(TopMemoryContext); FlushErrorState(); AbortCurrentTransaction();
                SetConfigOption("lock_timeout", "0", PGC_USERSET, PGC_S_SESSION);
            }
            PG_END_TRY(2);
            if (prior_cleaned) prior_in_prog = false;
        }

        if (cur_mode == IVF_WORKER_CLEANUP) {
            if (still_needed && OidIsValid(state_relid) && !prior_in_prog) {
                StartTransactionCommand(); PushActiveSnapshot(GetTransactionSnapshot());
                ivf_cos_state_table_upsert(state_relid, pk_oid, idxoid, old_loc.relNumber, "contaminated", false, NULL, 0);
                PopActiveSnapshot(); CommitTransactionCommand();
            }
            w_owns_slot = false;
            LockRelease(&tag, ExclusiveLock, true);
            proc_exit(0);
        }

        if (still_needed) {
            StartTransactionCommand(); PushActiveSnapshot(GetTransactionSnapshot());
            if (prior_in_prog) {
                if (n_prior_pre > 0) {
                    pre_invalids = (Oid *) MemoryContextAlloc(TopMemoryContext, sizeof(Oid) * n_prior_pre);
                    memcpy(pre_invalids, prior_pre_buf, sizeof(Oid) * n_prior_pre);
                    n_pre = n_prior_pre;
                }
            } else {
                Oid cur_inv[64]; int n_cur = ivf_collect_invalid_indexes(heap_oid, cur_inv, 64);
                if (n_cur > 0) {
                    pre_invalids = (Oid *) MemoryContextAlloc(TopMemoryContext, sizeof(Oid) * n_cur);
                    memcpy(pre_invalids, cur_inv, sizeof(Oid) * n_cur);
                    n_pre = n_cur;
                }
                if (ivf_cos_state_table_oids(&state_relid, &pk_oid) == IVF_EXT_READY)
                    ivf_cos_state_table_upsert(state_relid, pk_oid, idxoid, old_loc.relNumber,
                                               "contaminated", true, pre_invalids, n_pre);
            }
            PopActiveSnapshot(); CommitTransactionCommand();

#ifdef CUVS_TEST_HOOKS
            if (cuvs_test_ivfflat_worker_fail_after_ccnew)
                ereport(ERROR, (errmsg("injected worker rebuild failure")));
#endif
            if (!ivf_run_reindex_by_oid(idxoid, &old_loc, (char **) &nspname, (Oid *) &nsp_oid, (char **) &relname))
                still_needed = false;
        }

        if (still_needed) {
            StartTransactionCommand(); PushActiveSnapshot(GetTransactionSnapshot());
            {
                Oid new_idxoid = get_relname_relid(relname, nsp_oid);
                Relation idxrel = OidIsValid(new_idxoid) ? try_relation_open(new_idxoid, AccessShareLock) : NULL;
                TimestampTz now = GetCurrentTimestamp();
                RelFileLocator new_loc = old_loc;
                bool has_new = false;
                char *qname = quote_qualified_identifier(nspname, relname);
                if (idxrel) {
                    new_loc = idxrel->rd_locator;
                    has_new = (new_loc.relNumber != old_loc.relNumber);
                    relation_close(idxrel, AccessShareLock);
                }
                if (ivf_cos_state_table_oids(&state_relid, &pk_oid) == IVF_EXT_READY) {
                    if (new_idxoid != idxoid)
                        ivf_cos_state_table_delete(state_relid, pk_oid, idxoid);
                    if (has_new && OidIsValid(new_idxoid))
                        ivf_cos_state_table_upsert(state_relid, pk_oid, new_idxoid, new_loc.relNumber, "clean", false, NULL, 0);
                }
                if (OidIsValid(heap_oid)) CacheInvalidateRelcacheByRelid(heap_oid);
                if (OidIsValid(new_idxoid)) CacheInvalidateRelcacheByRelid(new_idxoid);
                PopActiveSnapshot(); CommitTransactionCommand();

                if (shm) {
                    IvfCosSlot *old_sl;
                    ivf_cos_shm_lock(LW_EXCLUSIVE);
                    old_sl = ivf_cos_shm_find_locked(&old_loc, false, false);
                    if (old_sl) {
                        ivf_cos_shm_set_meta(old_sl, idxoid, heap_oid, qname);
                        ivf_cos_shm_set_state_locked(old_sl, IVF_COS_RECOVERED);
                        old_sl->needs_audit = false;
                        old_sl->worker_pid = 0;
                        old_sl->recovered_at = now;
                        old_sl->last_error[0] = '\0';
                    }
                    if (has_new) {
                        IvfCosSlot *new_sl = ivf_cos_shm_find_locked(&new_loc, true, true);
                        if (new_sl) {
                            ivf_cos_shm_set_meta(new_sl, new_idxoid, heap_oid, qname);
                            ivf_cos_shm_set_state_locked(new_sl, IVF_COS_CLEAN);
                            new_sl->needs_audit = false;
                            new_sl->recovered_at = now;
                            new_sl->last_error[0] = '\0';
                        }
                    }
                    ivf_cos_shm_unlock();
                    pg_atomic_fetch_add_u64(&shm->generation, 1);
                }
                pfree(qname);
                ereport(LOG, (errmsg("pg_cuvs: background recovery completed for %s.%s", nspname, relname)));
            }
            w_owns_slot = false;
        } else if (shm) {
            IvfCosSlot *sl;
            ivf_cos_shm_lock(LW_EXCLUSIVE);
            sl = ivf_cos_shm_find_locked(&old_loc, false, false);
            if (sl && (sl->state == IVF_COS_REBUILDING || sl->state == IVF_COS_AUDITING)) {
                ivf_cos_shm_set_state_locked(sl, IVF_COS_SKIPPED);
                sl->worker_pid = 0;
                strlcpy(sl->last_error, was_dropped ? "index dropped before rebuild" : "index relfilenode already replaced",
                        sizeof(sl->last_error));
            }
            ivf_cos_shm_unlock();
            pg_atomic_fetch_add_u64(&shm->generation, 1);
            w_owns_slot = false;
        }
    }
    PG_CATCH();
    {
        ErrorData *edata; TimestampTz now; char errmsg_buf[128];
        volatile bool cleanup_done = false;
        MemoryContextSwitchTo(TopMemoryContext);
        edata = CopyErrorData(); FlushErrorState(); AbortCurrentTransaction();
        strlcpy(errmsg_buf, edata->message ? edata->message : "REINDEX CONCURRENTLY failed", sizeof(errmsg_buf));
        FreeErrorData(edata);

        if (cur_mode != IVF_WORKER_AUDIT && OidIsValid(heap_oid) && relname) {
            PG_TRY(2);
            {
                Oid state_relid, pk_oid;
                SetConfigOption("lock_timeout", "500ms", PGC_USERSET, PGC_S_SESSION);
                ivf_cleanup_own_ccnew(heap_oid, relname, pre_invalids, n_pre);
                SetConfigOption("lock_timeout", "0", PGC_USERSET, PGC_S_SESSION);
                StartTransactionCommand(); PushActiveSnapshot(GetTransactionSnapshot());
                if (ivf_cos_state_table_oids(&state_relid, &pk_oid) == IVF_EXT_READY)
                    ivf_cos_state_table_upsert(state_relid, pk_oid, idxoid, old_loc.relNumber, "contaminated", false, NULL, 0);
                PopActiveSnapshot(); CommitTransactionCommand();
                cleanup_done = true;
            }
            PG_CATCH(2);
            {
                MemoryContextSwitchTo(TopMemoryContext); FlushErrorState(); AbortCurrentTransaction();
                SetConfigOption("lock_timeout", "0", PGC_USERSET, PGC_S_SESSION);
            }
            PG_END_TRY(2);
        }

        now = GetCurrentTimestamp();
        if (shm) {
            IvfCosSlot *sl;
            ivf_cos_shm_lock(LW_EXCLUSIVE);
            sl = ivf_cos_shm_find_locked(&old_loc, false, false);
            if (sl) {
                ivf_cos_shm_set_state_locked(sl, IVF_COS_FAILED);
                sl->worker_pid = 0;
                if (sl->attempts >= IVF_COS_MAX_ATTEMPTS) {
                    sl->not_before = now + ivf_long_retry_us();
                    if (cur_mode != IVF_WORKER_AUDIT && !cleanup_done) sl->needs_ccnew_cleanup = true;
                    snprintf(sl->last_error, sizeof(sl->last_error),
                             "max retry attempts (%d) reached (next automatic retry in 1h; or call pg_cuvs_retry_ivfflat_cosine_recovery()): %s",
                             IVF_COS_MAX_ATTEMPTS, errmsg_buf);
                } else {
                    sl->not_before = now + ivf_retry_delay_us(sl->attempts);
                    strlcpy(sl->last_error, errmsg_buf, sizeof(sl->last_error));
                }
            }
            ivf_cos_shm_unlock();
            pg_atomic_fetch_add_u64(&shm->generation, 1);
        }
        w_owns_slot = false;
        ereport(LOG, (errmsg("pg_cuvs: background IVFFlat cosine recovery failed for index %u: %s", idxoid, errmsg_buf)));
    }
    PG_END_TRY();
    LockRelease(&tag, ExclusiveLock, true);
    proc_exit(0);
}

static void
ivf_retry_emit_row(Tuplestorestate *tstore, TupleDesc tdesc,
                   Oid idxoid, const char *qname, const char *prev_st, const char *new_st)
{
    Datum vals[4]; bool nulls[4] = {0};
    vals[0] = ObjectIdGetDatum(idxoid);
    vals[1] = CStringGetTextDatum(qname);
    vals[2] = CStringGetTextDatum(prev_st);
    vals[3] = CStringGetTextDatum(new_st);
    tuplestore_putvalues(tstore, tdesc, vals, nulls);
}

/* Reset retry backoff/attempts on failed/contaminated/unknown indexes and spawn
 * immediate background recovery (respecting cuvs.ivfflat_cosine_max_workers) without restart. */
Datum
pg_cuvs_retry_ivfflat_cosine_recovery(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    IvfCosShmem *shm = ivf_cos_shm();
    Oid state_relid, pk_oid;
    TimestampTz now = GetCurrentTimestamp();
    int64 lease_us = ivf_lease_us();

    InitMaterializedSRF(fcinfo, 0);
    if (RecoveryInProgress())
        ereport(ERROR, (errcode(ERRCODE_READ_ONLY_SQL_TRANSACTION),
                        errmsg("cannot retry background IVFFlat cosine recovery during recovery")));
    if (!shm)
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("pg_cuvs must be in shared_preload_libraries for background recovery"),
                        errhint("Use pg_cuvs_recover_ivfflat_cosine() or REINDEX INDEX CONCURRENTLY instead.")));
    ivf_cos_refresh_opclass_cache();
    if (!OidIsValid(ivf_cos_ivf_am())) return (Datum) 0;
    if (ivf_cos_state_table_oids(&state_relid, &pk_oid) != IVF_EXT_READY)
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("pg_cuvs extension SQL version must be updated first"),
                        errhint("Run ALTER EXTENSION pg_cuvs UPDATE;")));

    ivf_reclaim_expired_workers(now, lease_us);

    if (!PG_ARGISNULL(0)) {
        Oid idxoid = PG_GETARG_OID(0);
        Relation idxrel = relation_open(idxoid, AccessShareLock);
        bool is_hv;
        RelFileLocator loc;
        Oid heapoid;
        char *qname;
        uint8 prev_state = IVF_COS_EMPTY, new_state = IVF_COS_EMPTY, spawn_mode = IVF_WORKER_REBUILD;
        bool need_spawn = false;

        if (RELATION_IS_OTHER_TEMP(idxrel)) {
            relation_close(idxrel, AccessShareLock);
            ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                            errmsg("cannot access temporary tables of other sessions")));
        }
        if (idxrel->rd_rel->relkind != RELKIND_INDEX) {
            relation_close(idxrel, AccessShareLock);
            ereport(ERROR, (errcode(ERRCODE_WRONG_OBJECT_TYPE),
                            errmsg("\"%s\" is not an index", get_rel_name(idxoid))));
        }
        if (!superuser() && !object_ownercheck(RelationRelationId, idxoid, GetUserId())) {
            char *rname = pstrdup(RelationGetRelationName(idxrel));
            relation_close(idxrel, AccessShareLock);
            aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_INDEX, rname);
        }
        if (idxrel->rd_rel->relam != ivf_cos_ivf_am() || idxrel->rd_index->indnkeyatts < 1 ||
            !ivf_cos_is_cosine_opfamily(idxrel->rd_opfamily[0], &is_hv)) {
            relation_close(idxrel, AccessShareLock);
            ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                            errmsg("pg_cuvs_retry_ivfflat_cosine_recovery: index must use ivfflat vector_cosine_ops or halfvec_cosine_ops")));
        }
        if (idxrel->rd_rel->relpersistence == RELPERSISTENCE_TEMP) {
            relation_close(idxrel, AccessShareLock);
            ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                            errmsg("background recovery cannot rebuild temporary indexes"),
                            errhint("Run REINDEX INDEX or pg_cuvs_recover_ivfflat_cosine() in the owning session.")));
        }

        loc = idxrel->rd_locator;
        heapoid = idxrel->rd_index->indrelid;
        qname = ivf_cos_rel_qname(idxrel);
        relation_close(idxrel, AccessShareLock);

        {
            RelFileNumber row_relnum = InvalidRelFileNumber;
            char row_status[32];
            bool found = ivf_cos_state_table_read(state_relid, pk_oid, idxoid,
                                                  &row_relnum, row_status, sizeof(row_status),
                                                  NULL, NULL, NULL);
            uint8 disk_state;
            IvfCosSlot *sl;

            if (found && row_relnum == loc.relNumber && strcmp(row_status, "clean") == 0)
                disk_state = IVF_COS_CLEAN;
            else if (found && strcmp(row_status, "contaminated") == 0)
                disk_state = IVF_COS_CONTAMINATED;
            else
                disk_state = IVF_COS_UNKNOWN;

            ivf_cos_shm_lock(LW_EXCLUSIVE);
            sl = ivf_cos_shm_find_locked(&loc, disk_state != IVF_COS_CLEAN, disk_state == IVF_COS_CLEAN);
            if (!sl) {
                prev_state = disk_state;
                new_state = disk_state;
            } else {
                prev_state = (sl->state == IVF_COS_EMPTY) ? disk_state : sl->state;
                if (prev_state == IVF_COS_CLEAN) {
                    new_state = IVF_COS_CLEAN;
                } else if (prev_state == IVF_COS_REBUILDING || prev_state == IVF_COS_AUDITING) {
                    new_state = prev_state;
                } else {
                    ivf_cos_shm_set_meta(sl, idxoid, heapoid, qname);
                    sl->needs_audit = (disk_state == IVF_COS_UNKNOWN);
                    sl->not_before = 0;
                    if (sl->detected_at == 0) sl->detected_at = now;
                    if (shm->active_workers < cuvs_ivfflat_cosine_max_workers) {
                        spawn_mode = sl->needs_audit ? IVF_WORKER_AUDIT : IVF_WORKER_REBUILD;
                        ivf_cos_shm_set_state_locked(sl, sl->needs_audit ? IVF_COS_AUDITING : IVF_COS_REBUILDING);
                        sl->attempts = 1;
                        sl->rebuild_started_at = now;
                        sl->lease_until = now + lease_us;
                        sl->worker_pid = 0;
                        sl->last_error[0] = '\0';
                        new_state = sl->state;
                        need_spawn = true;
                    } else {
                        ivf_cos_shm_set_state_locked(sl, sl->needs_audit ? IVF_COS_UNKNOWN : IVF_COS_CONTAMINATED);
                        sl->attempts = 0;
                        snprintf(sl->last_error, sizeof(sl->last_error),
                                 "concurrency cap (%d workers) reached; reset for next available slot",
                                 cuvs_ivfflat_cosine_max_workers);
                        new_state = sl->state;
                    }
                }
            }
            ivf_cos_shm_unlock();
        }

        if (need_spawn) {
            pg_atomic_fetch_add_u64(&shm->generation, 1);
            ivf_cos_spawn_worker(idxoid, &loc, spawn_mode);
        }
        ivf_retry_emit_row(rsinfo->setResult, rsinfo->setDesc, idxoid, qname,
                           ivf_cos_state_name(prev_state), ivf_cos_state_name(new_state));
        pfree(qname);
        return (Datum) 0;
    }

    if (!superuser())
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                        errmsg("must be superuser to run pg_cuvs_retry_ivfflat_cosine_recovery() across all indexes")));

    {
        typedef struct { Oid idxoid; RelFileLocator loc; uint8 prev_st, new_st, mode; bool spawn; char qname[NAMEDATALEN * 2 + 4]; } RetryItem;
        RetryItem *items = (RetryItem *) palloc(sizeof(RetryItem) * IVF_COS_SLOTS);
        int nitems = 0;

        ivf_cos_shm_lock(LW_EXCLUSIVE);
        for (int i = 0; i < IVF_COS_SLOTS; i++) {
            IvfCosSlot *sl = &shm->slots[i];
            if (sl->dbOid != MyDatabaseId) continue;
            if (sl->state != IVF_COS_FAILED && sl->state != IVF_COS_CONTAMINATED && sl->state != IVF_COS_UNKNOWN)
                continue;
            if (strstr(sl->last_error, "temporary index") != NULL) continue;
            items[nitems].idxoid = sl->indexOid;
            items[nitems].loc = (RelFileLocator) { sl->spcOid, sl->dbOid, sl->relNumber };
            items[nitems].prev_st = sl->state;
            items[nitems].mode = sl->needs_audit ? IVF_WORKER_AUDIT : IVF_WORKER_REBUILD;
            sl->not_before = 0;
            if (shm->active_workers < cuvs_ivfflat_cosine_max_workers) {
                ivf_cos_shm_set_state_locked(sl, sl->needs_audit ? IVF_COS_AUDITING : IVF_COS_REBUILDING);
                sl->attempts = 1;
                sl->rebuild_started_at = now;
                sl->lease_until = now + lease_us;
                sl->worker_pid = 0;
                sl->last_error[0] = '\0';
                items[nitems].spawn = true;
            } else {
                ivf_cos_shm_set_state_locked(sl, sl->needs_audit ? IVF_COS_UNKNOWN : IVF_COS_CONTAMINATED);
                sl->attempts = 0;
                snprintf(sl->last_error, sizeof(sl->last_error),
                         "concurrency cap (%d workers) reached; reset for next available slot",
                         cuvs_ivfflat_cosine_max_workers);
                items[nitems].spawn = false;
            }
            items[nitems].new_st = sl->state;
            strlcpy(items[nitems].qname, sl->index_name[0] ? sl->index_name : "(unknown)", sizeof(items[nitems].qname));
            nitems++;
        }
        ivf_cos_shm_unlock();

        if (nitems > 0) pg_atomic_fetch_add_u64(&shm->generation, 1);
        for (int i = 0; i < nitems; i++) {
            if (items[i].spawn)
                ivf_cos_spawn_worker(items[i].idxoid, &items[i].loc, items[i].mode);
            ivf_retry_emit_row(rsinfo->setResult, rsinfo->setDesc, items[i].idxoid, items[i].qname,
                               ivf_cos_state_name(items[i].prev_st), ivf_cos_state_name(items[i].new_st));
        }
        pfree(items);
    }
    return (Datum) 0;
}
