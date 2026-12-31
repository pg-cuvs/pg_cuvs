/*
 * ivfflat_cosine_audit.c — Complete sequential BAS_BULKREAD entry-page audit,
 * persistent audit state table (pg_extension_config_dump-backed), build-time
 * clean recording hooks (RelcacheCallback+ReindexIsProcessingIndex,
 * OAT_POST_CREATE, OAT_TRUNCATE, PG 19 OAT_POST_ALTER for REPACK CONCURRENTLY),
 * LWLock-protected O(1) shmem hash table, O(1) local hash cache, zero-page-read
 * planner path exclusion, observability SRF, and manual synchronous recovery.
 *
 * Fail-closed invariant: an index is treated as clean ONLY when its current
 * relfilenode is explicitly recorded as 'clean' (audited clean or directly
 * observed being built by native pgvector or fixed pg_cuvs_build_ivfflat).
 * Any unknown, relfilenode-mismatched, or unrecognized-metapage state is
 * excluded from query plans for exact sequential scan results.
 */
#include "ivfflat_cosine_recover.h"
#include "ivfflat_export.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/itup.h"
#include "access/parallel.h"
#include "access/relation.h"
#include "access/table.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "catalog/index.h"
#include "catalog/indexing.h"
#include "catalog/namespace.h"
#include "catalog/pg_authid.h"
#include "catalog/pg_class.h"
#include "catalog/pg_database.h"
#include "catalog/pg_index.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_opclass.h"
#include "catalog/pg_type.h"
#include "commands/dbcommands.h"
#include "commands/defrem.h"
#include "commands/extension.h"
#include "executor/spi.h"
#include "funcapi.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "nodes/parsenodes.h"
#if PG_VERSION_NUM >= 190000
#include "optimizer/pathnode.h"
#else
#include "optimizer/plancat.h"
#endif
#include "storage/bufmgr.h"
#include "storage/ipc.h"
#include "storage/lmgr.h"
#include "storage/lwlock.h"
#include "storage/shmem.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/plancache.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/tuplestore.h"

#include <math.h>
#include <string.h>

PG_FUNCTION_INFO_V1(pg_cuvs_init_ivfflat_cosine_audit);
PG_FUNCTION_INFO_V1(pg_cuvs_audit_ivfflat_cosine);
PG_FUNCTION_INFO_V1(pg_cuvs_ivfflat_cosine_recovery_status);
PG_FUNCTION_INFO_V1(pg_cuvs_recover_ivfflat_cosine);

typedef struct {
    Oid spcOid, dbOid;
    RelFileNumber relNumber;
    uint8 state;
} IvfLocalEntry;

typedef struct {
    Oid oid;
    SubTransactionId subid;
} IvfPendingOid;

typedef struct {
    RelFileLocator loc;
    Oid idxoid;
    Oid heapoid;
    bool mark_new_clean;
    char qname[NAMEDATALEN * 2 + 4];
    SubTransactionId subid;
} IvfCommitShmClean;

static bool cuvs_ivfflat_cosine_auto_recover = true;
#ifdef CUVS_TEST_HOOKS
bool cuvs_test_ivfflat_skip_cosine_norm = false;
bool cuvs_test_ivfflat_hook_inject_error = false;
bool cuvs_test_ivfflat_post_hook_inject_error = false;
int  cuvs_test_ivfflat_fake_meta_version = 0;
bool cuvs_test_ivfflat_worker_fail_after_ccnew = false;
int  cuvs_test_ivfflat_recover_retry_ms = 0;
int  cuvs_test_ivfflat_recover_lease_ms = 0;
int  cuvs_test_ivfflat_recover_long_retry_ms = 0;
int  cuvs_test_ivfflat_audit_delay_ms = 0;
#endif

static IvfCosShmem *g_ivf_shm = NULL;
static LWLock      *g_ivf_lock = NULL;
static shmem_request_hook_type prev_ivf_shmem_request = NULL;
static shmem_startup_hook_type prev_ivf_shmem_startup = NULL;
#if PG_VERSION_NUM >= 190000
static build_simple_rel_hook_type prev_ivf_rel_hook = NULL;
#else
static get_relation_info_hook_type prev_ivf_rel_hook = NULL;
#endif

static Oid b_cache_db = InvalidOid, b_ivf_am = InvalidOid;
static Oid b_vec_cos_opf = InvalidOid, b_hv_cos_opf = InvalidOid;

/* Cached extension / state-table state for ALL 3 states (invalidated on RELNAMENSP). */
static Oid b_ext_cache_db = InvalidOid;
static enum IvfExtState b_ext_cache_state = IVF_EXT_ABSENT;
static Oid b_ext_state_relid = InvalidOid, b_ext_pk_oid = InvalidOid;

/* O(1) open-addressed local cache (IVF_COS_LOCAL_SLOTS = 2048). */
static uint64 b_local_gen = 0;
static IvfLocalEntry b_local[IVF_COS_LOCAL_SLOTS];

static Oid b_warned_old_sql_db = InvalidOid, b_warned_overflow_db = InvalidOid;
static Oid b_warned_err_oids[32];
static int b_warned_err_n = 0;
static Oid b_warned_excl_oids[64];
static int b_warned_excl_n = 0;

/* Subtransaction-aware build-time observation & commit-time shmem queues. */
#define IVF_MAX_PENDING 4096
static IvfPendingOid     g_pending_built[IVF_MAX_PENDING];
static int               g_pending_built_n = 0;
static IvfPendingOid     g_pending_trunc[IVF_MAX_PENDING];
static int               g_pending_trunc_n = 0;
static IvfPendingOid     g_pending_drop[IVF_MAX_PENDING];
static int               g_pending_drop_n = 0;
static IvfCommitShmClean g_commit_clean[IVF_MAX_PENDING];
static int               g_commit_clean_n = 0;
static IvfPendingOid     g_commit_drop[IVF_MAX_PENDING];
static int               g_commit_drop_n = 0;

static int  g_in_cuvs_build_ivfflat = 0;
static int  g_in_repack_stmt = 0;
static int  g_in_ddl_rebuild = 0;
static bool g_in_flush_pending = false;

IvfCosShmem *ivf_cos_shm(void) { return g_ivf_shm; }
Oid          ivf_cos_ivf_am(void) { return b_ivf_am; }

void
ivf_cos_shm_lock(LWLockMode mode)
{
    if (g_ivf_lock) LWLockAcquire(g_ivf_lock, mode);
}

void
ivf_cos_shm_unlock(void)
{
    if (g_ivf_lock) LWLockRelease(g_ivf_lock);
}

const char *
ivf_cos_state_name(uint8 state)
{
    static const char *const st_names[] = {
        "empty", "clean", "unknown", "auditing", "contaminated",
        "rebuilding", "recovered", "failed", "skipped"
    };
    return (state <= IVF_COS_SKIPPED) ? st_names[state] : "unknown";
}

char *
ivf_cos_rel_qname(Relation r)
{
    const char *nsp = get_namespace_name(RelationGetNamespace(r));
    return quote_qualified_identifier(nsp ? nsp : "pg_temp", RelationGetRelationName(r));
}

void
ivf_cos_shm_set_meta(IvfCosSlot *sl, Oid idxoid, Oid heapoid, const char *qname)
{
    sl->indexOid = idxoid;
    sl->heapOid = heapoid;
    if (qname) strlcpy(sl->index_name, qname, sizeof(sl->index_name));
}

void
cuvs_ivfflat_cosine_set_custom_build(bool enter)
{
    if (enter) g_in_cuvs_build_ivfflat++;
    else if (g_in_cuvs_build_ivfflat > 0) g_in_cuvs_build_ivfflat--;
}

static void
ivf_append_pending_oid(IvfPendingOid *arr, int *n, Oid oid)
{
    SubTransactionId subid;
    if (!OidIsValid(oid) || *n >= IVF_MAX_PENDING) return;
    subid = GetCurrentSubTransactionId();
    for (int i = *n - 1; i >= 0; i--) {
        if (arr[i].oid == oid && arr[i].subid == subid) return;
    }
    arr[*n].oid = oid;
    arr[*n].subid = subid;
    (*n)++;
}

static void
ivf_cos_relnamensp_inval(Datum arg, int cacheid, uint32 hashvalue)
{
    (void) arg; (void) cacheid; (void) hashvalue;
    b_ext_cache_db = InvalidOid;
    b_ext_cache_state = IVF_EXT_ABSENT;
    b_ext_state_relid = InvalidOid;
    b_ext_pk_oid = InvalidOid;
    b_cache_db = InvalidOid;
}

static void
ivf_cos_relcache_inval(Datum arg, Oid relid)
{
    (void) arg;
    /* Observe every index rebuilt via reindex_index() (REINDEX non-concurrent,
     * VACUUM FULL, CLUSTER, PG 19 non-concurrent REPACK, table-rewriting ALTER TABLE).
     * Never fires for skipped tables or ALTER INDEX SET TABLESPACE. Zero locks/catalog I/O. */
    if (OidIsValid(relid) && !IsBinaryUpgrade && ReindexIsProcessingIndex(relid))
        ivf_append_pending_oid(g_pending_built, &g_pending_built_n, relid);

    if (relid == InvalidOid || relid == b_ext_state_relid) {
        b_ext_cache_db = InvalidOid;
        b_ext_cache_state = IVF_EXT_ABSENT;
        b_ext_state_relid = InvalidOid;
        b_ext_pk_oid = InvalidOid;
        memset(b_local, 0, sizeof(b_local));
    }
}

void
ivf_cos_refresh_opclass_cache(void)
{
    Relation rel; ScanKeyData skey; SysScanDesc scan; HeapTuple tup;

    if (b_cache_db == MyDatabaseId)
        return;
    b_cache_db = MyDatabaseId;
    b_ivf_am = get_am_oid("ivfflat", true);
    b_vec_cos_opf = b_hv_cos_opf = InvalidOid;
    if (!OidIsValid(b_ivf_am)) return;

    rel = table_open(OperatorClassRelationId, AccessShareLock);
    ScanKeyInit(&skey, Anum_pg_opclass_opcmethod, BTEqualStrategyNumber, F_OIDEQ,
                ObjectIdGetDatum(b_ivf_am));
    scan = systable_beginscan(rel, InvalidOid, false, NULL, 1, &skey);
    while (HeapTupleIsValid(tup = systable_getnext(scan))) {
        Form_pg_opclass opc = (Form_pg_opclass) GETSTRUCT(tup);
        if (strcmp(NameStr(opc->opcname), "vector_cosine_ops") == 0)
            b_vec_cos_opf = opc->opcfamily;
        else if (strcmp(NameStr(opc->opcname), "halfvec_cosine_ops") == 0)
            b_hv_cos_opf = opc->opcfamily;
    }
    systable_endscan(scan);
    table_close(rel, AccessShareLock);
}

bool
ivf_cos_is_cosine_opfamily(Oid opf, bool *is_hv)
{
    if (OidIsValid(b_vec_cos_opf) && opf == b_vec_cos_opf) { *is_hv = false; return true; }
    if (OidIsValid(b_hv_cos_opf) && opf == b_hv_cos_opf)   { *is_hv = true;  return true; }
    return false;
}

bool
ivf_cos_caller_can_see(Oid idxoid, Oid heapoid)
{
    if (superuser() || has_privs_of_role(GetUserId(), ROLE_PG_MONITOR)) return true;
    if (OidIsValid(idxoid) && object_ownercheck(RelationRelationId, idxoid, GetUserId())) return true;
    return (OidIsValid(heapoid) && pg_class_aclcheck(heapoid, GetUserId(), ACL_SELECT) == ACLCHECK_OK);
}

enum IvfExtState
ivf_cos_state_table_oids(Oid *state_relid, Oid *pk_oid)
{
    Oid extoid, extnsp, relid, pk;

    if (b_ext_cache_db == MyDatabaseId) {
        *state_relid = b_ext_state_relid;
        if (pk_oid) *pk_oid = b_ext_pk_oid;
        return b_ext_cache_state;
    }

    *state_relid = InvalidOid;
    if (pk_oid) *pk_oid = InvalidOid;
    extoid = get_extension_oid("pg_cuvs", true);
    if (!OidIsValid(extoid)) {
        b_ext_cache_db = MyDatabaseId;
        b_ext_cache_state = IVF_EXT_ABSENT;
        b_ext_state_relid = InvalidOid;
        b_ext_pk_oid = InvalidOid;
        return IVF_EXT_ABSENT;
    }
    extnsp = get_extension_schema(extoid);
    if (!OidIsValid(extnsp)) {
        b_ext_cache_db = MyDatabaseId;
        b_ext_cache_state = IVF_EXT_OLD_SQL;
        b_ext_state_relid = InvalidOid;
        b_ext_pk_oid = InvalidOid;
        return IVF_EXT_OLD_SQL;
    }
    relid = get_relname_relid(IVF_COS_STATE_TABLE, extnsp);
    if (!OidIsValid(relid)) {
        b_ext_cache_db = MyDatabaseId;
        b_ext_cache_state = IVF_EXT_OLD_SQL;
        b_ext_state_relid = InvalidOid;
        b_ext_pk_oid = InvalidOid;
        return IVF_EXT_OLD_SQL;
    }
    pk = get_relname_relid(IVF_COS_STATE_PK, extnsp);

    b_ext_cache_db = MyDatabaseId;
    b_ext_cache_state = IVF_EXT_READY;
    b_ext_state_relid = relid;
    b_ext_pk_oid = pk;

    *state_relid = relid;
    if (pk_oid) *pk_oid = pk;
    return IVF_EXT_READY;
}

bool
ivf_cos_state_table_read(Oid state_relid, Oid pk_oid, Oid idxoid,
                         RelFileNumber *relnum_out, char *status_out, size_t status_sz,
                         bool *rebuild_in_prog_out, Oid **pre_invalids_out, int *n_pre_out)
{
    Relation rel = table_open(state_relid, AccessShareLock);
    TupleDesc tdesc = RelationGetDescr(rel);
    ScanKeyData skey; SysScanDesc scan; HeapTuple tup;
    bool found = false;

    if (relnum_out) *relnum_out = InvalidRelFileNumber;
    if (status_out && status_sz > 0) status_out[0] = '\0';
    if (rebuild_in_prog_out) *rebuild_in_prog_out = false;
    if (pre_invalids_out) *pre_invalids_out = NULL;
    if (n_pre_out) *n_pre_out = 0;

    ScanKeyInit(&skey, 1, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(idxoid));
    scan = systable_beginscan(rel, pk_oid, OidIsValid(pk_oid), NULL, 1, &skey);
    tup = systable_getnext(scan);
    if (HeapTupleIsValid(tup)) {
        bool isnull = false; Datum d;
        found = true;
        if (relnum_out) {
            d = heap_getattr(tup, 2, tdesc, &isnull);
            *relnum_out = isnull ? InvalidRelFileNumber : (RelFileNumber) DatumGetObjectId(d);
        }
        if (status_out && status_sz > 0) {
            d = heap_getattr(tup, 3, tdesc, &isnull);
            if (!isnull) { char *s = TextDatumGetCString(d); strlcpy(status_out, s, status_sz); pfree(s); }
        }
        if (rebuild_in_prog_out) {
            d = heap_getattr(tup, 5, tdesc, &isnull);
            *rebuild_in_prog_out = (!isnull && DatumGetBool(d));
        }
        if (pre_invalids_out && n_pre_out) {
            d = heap_getattr(tup, 6, tdesc, &isnull);
            if (!isnull) {
                ArrayType *arr = DatumGetArrayTypeP(d);
                int nelems = ArrayGetNItems(ARR_NDIM(arr), ARR_DIMS(arr));
                if (nelems > 0 && !ARR_HASNULL(arr)) {
                    Oid *copy = (Oid *) palloc(sizeof(Oid) * nelems);
                    memcpy(copy, ARR_DATA_PTR(arr), sizeof(Oid) * nelems);
                    *pre_invalids_out = copy; *n_pre_out = nelems;
                }
            }
        }
    }
    systable_endscan(scan);
    table_close(rel, AccessShareLock);
    return found;
}

void
ivf_cos_state_table_upsert(Oid state_relid, Oid pk_oid, Oid idxoid,
                           RelFileNumber relnum, const char *status,
                           bool rebuild_in_prog, const Oid *pre_invalids, int n_pre)
{
    /* ShareRowExclusiveLock serializes all concurrent state-table writes (avoiding
     * "tuple concurrently updated") while remaining compatible with AccessShareLock reads. */
    Relation rel = table_open(state_relid, ShareRowExclusiveLock);
    TupleDesc tdesc = RelationGetDescr(rel);
    CatalogIndexState indstate = CatalogOpenIndexes(rel);
    ScanKeyData skey; SysScanDesc scan; HeapTuple oldtup, newtup;
    Datum vals[6], *oid_datums = NULL;
    bool nulls[6] = {false, false, false, false, false, false};
    ArrayType *oid_arr;

    if (n_pre > 0 && pre_invalids) {
        oid_datums = (Datum *) palloc(sizeof(Datum) * n_pre);
        for (int i = 0; i < n_pre; i++) oid_datums[i] = ObjectIdGetDatum(pre_invalids[i]);
        oid_arr = construct_array(oid_datums, n_pre, OIDOID, sizeof(Oid), true, TYPALIGN_INT);
    } else
        oid_arr = construct_empty_array(OIDOID);

    vals[0] = ObjectIdGetDatum(idxoid);
    vals[1] = ObjectIdGetDatum((Oid) relnum);
    vals[2] = CStringGetTextDatum(status);
    vals[3] = TimestampTzGetDatum(GetCurrentTimestamp());
    vals[4] = BoolGetDatum(rebuild_in_prog);
    vals[5] = PointerGetDatum(oid_arr);
    newtup = heap_form_tuple(tdesc, vals, nulls);

    ScanKeyInit(&skey, 1, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(idxoid));
    scan = systable_beginscan(rel, pk_oid, OidIsValid(pk_oid), NULL, 1, &skey);
    oldtup = systable_getnext(scan);
    if (HeapTupleIsValid(oldtup))
        CatalogTupleUpdateWithInfo(rel, &oldtup->t_self, newtup, indstate);
    else
        CatalogTupleInsertWithInfo(rel, newtup, indstate);
    systable_endscan(scan);

    heap_freetuple(newtup);
    if (oid_datums) pfree(oid_datums);
    pfree(oid_arr);
    CatalogCloseIndexes(indstate);
    table_close(rel, ShareRowExclusiveLock);
    CommandCounterIncrement();
}

void
ivf_cos_state_table_delete(Oid state_relid, Oid pk_oid, Oid idxoid)
{
    Relation rel = try_relation_open(state_relid, ShareRowExclusiveLock);
    ScanKeyData skey; SysScanDesc scan; HeapTuple tup;

    if (!rel) return;
    ScanKeyInit(&skey, 1, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(idxoid));
    scan = systable_beginscan(rel, pk_oid, OidIsValid(pk_oid), NULL, 1, &skey);
    if (HeapTupleIsValid(tup = systable_getnext(scan)))
        CatalogTupleDelete(rel, &tup->t_self);
    systable_endscan(scan);
    table_close(rel, ShareRowExclusiveLock);
}

static double
ivf_datum_norm2(struct varlena *raw, bool is_hv)
{
    double n2 = 0.0;
    if (!is_hv) {
        PgvVector *v = (PgvVector *) raw;
        for (int k = 0; k < v->dim; k++) n2 += (double) v->x[k] * (double) v->x[k];
    } else {
        PgvHalfVector *hv = (PgvHalfVector *) raw;
        for (int k = 0; k < hv->dim; k++) {
            double x = (double) ivf_half_to_float(hv->x[k]);
            n2 += x * x;
        }
    }
    return n2;
}

/* Complete (or batched) sequential BAS_BULKREAD entry-page scan (zero sampling).
 * Fail-closed: unrecognized metapage magic/version or lists == 0 returns IVF_AUDIT_UNREADABLE. */
enum IvfAuditOutcome
ivf_cos_scan_entry_pages_seq(Relation idxrel, bool is_hv, bool stop_on_first,
                             BlockNumber start_blk, BlockNumber max_entry_pages,
                             BlockNumber *next_blk_out, IvfAuditCounts *out)
{
    BlockNumber nblocks = RelationGetNumberOfBlocks(idxrel), list_blk = 1, list_pages = 0;
    BlockNumber blk, entry_pages_this_call = 0;
    TupleDesc tupdesc = RelationGetDescr(idxrel);
    double eps = is_hv ? IVF_COS_HV_EPS : IVF_COS_VEC_EPS;
    PgvIvfflatMetaPageData meta;
    Buffer mbuf; Page mpage; BufferAccessStrategy bstrat; uint8 *is_list; MemoryContext scratch;
    bool bad = false;

    memset(out, 0, sizeof(*out));
    if (next_blk_out) *next_blk_out = InvalidBlockNumber;
    if (nblocks == 0) return IVF_AUDIT_CLEAN;

    mbuf = ReadBuffer(idxrel, 0);
    LockBuffer(mbuf, BUFFER_LOCK_SHARE);
    mpage = BufferGetPage(mbuf);
    if (PageIsNew(mpage)) {
        UnlockReleaseBuffer(mbuf);
        return IVF_AUDIT_CLEAN;
    }
    memcpy(&meta, PageGetContents(mpage), sizeof(meta));
    UnlockReleaseBuffer(mbuf);

#ifdef CUVS_TEST_HOOKS
    if (cuvs_test_ivfflat_fake_meta_version > 0)
        meta.version = (uint32) cuvs_test_ivfflat_fake_meta_version;
#endif
    if (meta.magicNumber != PGV_IVFFLAT_MAGIC_NUMBER ||
        meta.version != PGV_IVFFLAT_VERSION ||
        meta.lists == 0)
        return IVF_AUDIT_UNREADABLE;

    if (nblocks < 2) return IVF_AUDIT_CLEAN;

    bstrat = GetAccessStrategy(BAS_BULKREAD);
    is_list = (uint8 *) palloc0((size_t) ((nblocks + 7) / 8 + 1));
    is_list[0] |= 1;
    while (BlockNumberIsValid(list_blk) && list_blk < nblocks && list_pages++ < nblocks) {
        Buffer lbuf = ReadBufferExtended(idxrel, MAIN_FORKNUM, list_blk, RBM_NORMAL, bstrat);
        Page lpage; BlockNumber next_list;
        CHECK_FOR_INTERRUPTS();
        is_list[list_blk >> 3] |= (uint8) (1u << (list_blk & 7));
        LockBuffer(lbuf, BUFFER_LOCK_SHARE);
        lpage = BufferGetPage(lbuf);
        next_list = PageIsNew(lpage) ? InvalidBlockNumber :
            ((PgvIvfflatPageOpaqueData *) PageGetSpecialPointer(lpage))->nextblkno;
        UnlockReleaseBuffer(lbuf);
        list_blk = next_list;
    }

    scratch = AllocSetContextCreate(CurrentMemoryContext, "IvfCosAuditPage", ALLOCSET_SMALL_SIZES);
    for (blk = (start_blk < 1 ? 1 : start_blk); blk < nblocks; blk++) {
        Buffer ebuf; Page epage; OffsetNumber maxoff, off;
        if (is_list[blk >> 3] & (1u << (blk & 7))) continue;
        CHECK_FOR_INTERRUPTS();
        ebuf = ReadBufferExtended(idxrel, MAIN_FORKNUM, blk, RBM_NORMAL, bstrat);
        LockBuffer(ebuf, BUFFER_LOCK_SHARE);
        epage = BufferGetPage(ebuf);
        if (!PageIsNew(epage)) {
            out->pages++;
            entry_pages_this_call++;
            maxoff = PageGetMaxOffsetNumber(epage);
            for (off = FirstOffsetNumber; off <= maxoff; off++) {
                ItemId iid = PageGetItemId(epage, off);
                bool isnull = false; Datum d; struct varlena *raw; MemoryContext oldc; double n2;
                if (!ItemIdIsNormal(iid)) continue;
                d = index_getattr((IndexTuple) PageGetItem(epage, iid), 1, tupdesc, &isnull);
                if (isnull || VARATT_IS_EXTERNAL(DatumGetPointer(d))) continue;
                oldc = MemoryContextSwitchTo(scratch);
                raw = PG_DETOAST_DATUM(d);
                n2 = ivf_datum_norm2(raw, is_hv);
                if ((Pointer) raw != DatumGetPointer(d)) pfree(raw);
                MemoryContextSwitchTo(oldc);
                out->tuples++;
                if (!(n2 > 0.0)) { out->zero_norm++; bad = true; if (stop_on_first) break; }
                else if (fabs(n2 - 1.0) > eps) { out->non_unit++; bad = true; if (stop_on_first) break; }
            }
        }
        UnlockReleaseBuffer(ebuf);
        MemoryContextReset(scratch);
        if (bad && stop_on_first) break;
        if (max_entry_pages > 0 && entry_pages_this_call >= max_entry_pages) {
            if (next_blk_out && blk + 1 < nblocks) *next_blk_out = blk + 1;
            break;
        }
    }
    MemoryContextDelete(scratch);
    FreeAccessStrategy(bstrat);
    pfree(is_list);
    return bad ? IVF_AUDIT_CONTAMINATED : IVF_AUDIT_CLEAN;
}

/* ---- O(1) LWLock-protected shared-memory hash table -------------------- */

static inline uint32
shm_hash_loc(const RelFileLocator *loc)
{
    uint32 h = ((uint32) loc->relNumber * 2654435761u) ^
               ((uint32) loc->dbOid * 2246822519u) ^
               ((uint32) loc->spcOid * 3266489917u);
    return (h ^ (h >> 16)) & IVF_COS_HASH_MASK;
}

static void
ivf_cos_shm_rehash_locked(void)
{
    for (int i = 0; i < IVF_COS_HASH_BUCKETS; i++)
        g_ivf_shm->buckets[i] = IVF_HASH_EMPTY;
    g_ivf_shm->tombstones = 0;
    for (int s = 0; s < IVF_COS_SLOTS; s++) {
        IvfCosSlot *sl = &g_ivf_shm->slots[s];
        RelFileLocator loc;
        uint32 b;
        if (sl->state == IVF_COS_EMPTY) continue;
        loc.spcOid = sl->spcOid;
        loc.dbOid = sl->dbOid;
        loc.relNumber = sl->relNumber;
        b = shm_hash_loc(&loc);
        for (int step = 0; step < IVF_COS_HASH_BUCKETS; step++) {
            uint32 idx = (b + (uint32) step) & IVF_COS_HASH_MASK;
            if (g_ivf_shm->buckets[idx] == IVF_HASH_EMPTY) {
                g_ivf_shm->buckets[idx] = (int16) s;
                break;
            }
        }
    }
}

void
ivf_cos_shm_set_state_locked(IvfCosSlot *sl, uint8 new_state)
{
    bool was_active = (sl->state == IVF_COS_AUDITING || sl->state == IVF_COS_REBUILDING);
    bool now_active = (new_state == IVF_COS_AUDITING || new_state == IVF_COS_REBUILDING);
    if (was_active && !now_active && g_ivf_shm->active_workers > 0)
        g_ivf_shm->active_workers--;
    else if (!was_active && now_active)
        g_ivf_shm->active_workers++;
    sl->state = new_state;
}

void
ivf_cos_shm_free_slot_locked(IvfCosSlot *sl)
{
    RelFileLocator loc;
    uint32 b;
    int slot_idx = (int) (sl - g_ivf_shm->slots);

    if (sl->state == IVF_COS_EMPTY) return;
    ivf_cos_shm_set_state_locked(sl, IVF_COS_EMPTY);
    loc.spcOid = sl->spcOid;
    loc.dbOid = sl->dbOid;
    loc.relNumber = sl->relNumber;
    b = shm_hash_loc(&loc);
    for (int step = 0; step < IVF_COS_HASH_BUCKETS; step++) {
        uint32 idx = (b + (uint32) step) & IVF_COS_HASH_MASK;
        int16 cur = g_ivf_shm->buckets[idx];
        if (cur == IVF_HASH_EMPTY) break;
        if (cur == (int16) slot_idx) {
            g_ivf_shm->buckets[idx] = IVF_HASH_TOMBSTONE;
            g_ivf_shm->tombstones++;
            break;
        }
    }
    if (g_ivf_shm->used_slots > 0) g_ivf_shm->used_slots--;
    memset(sl, 0, sizeof(*sl));
    if (g_ivf_shm->tombstones > IVF_COS_HASH_BUCKETS / 4)
        ivf_cos_shm_rehash_locked();
}

IvfCosSlot *
ivf_cos_shm_find_locked(const RelFileLocator *loc, bool create, bool is_clean_hint)
{
    uint32 b = shm_hash_loc(loc);
    int first_tomb = -1;
    int target_slot = -1;

    for (int step = 0; step < IVF_COS_HASH_BUCKETS; step++) {
        uint32 idx = (b + (uint32) step) & IVF_COS_HASH_MASK;
        int16 cur = g_ivf_shm->buckets[idx];
        if (cur == IVF_HASH_EMPTY) {
            if (!create) return NULL;
            if (first_tomb < 0) first_tomb = (int) idx;
            break;
        }
        if (cur == IVF_HASH_TOMBSTONE) {
            if (first_tomb < 0) first_tomb = (int) idx;
            continue;
        }
        if (cur >= 0 && cur < IVF_COS_SLOTS) {
            IvfCosSlot *sl = &g_ivf_shm->slots[cur];
            if (sl->state != IVF_COS_EMPTY && sl->spcOid == loc->spcOid &&
                sl->dbOid == loc->dbOid && sl->relNumber == loc->relNumber)
                return sl;
        }
    }

    if (!create) return NULL;

    /* Find a free slot or evict a CLEAN/RECOVERED/SKIPPED slot (never overwrite active non-clean). */
    if (g_ivf_shm->used_slots < IVF_COS_SLOTS) {
        for (int i = 0; i < IVF_COS_SLOTS; i++) {
            int s = (int) ((g_ivf_shm->evict_cursor + (uint16) i) % IVF_COS_SLOTS);
            if (g_ivf_shm->slots[s].state == IVF_COS_EMPTY) {
                target_slot = s;
                g_ivf_shm->evict_cursor = (uint16) ((s + 1) % IVF_COS_SLOTS);
                break;
            }
        }
    }
    if (target_slot < 0) {
        for (int i = 0; i < IVF_COS_SLOTS; i++) {
            int s = (int) ((g_ivf_shm->evict_cursor + (uint16) i) % IVF_COS_SLOTS);
            uint8 st = g_ivf_shm->slots[s].state;
            if (st == IVF_COS_CLEAN || st == IVF_COS_RECOVERED || st == IVF_COS_SKIPPED) {
                ivf_cos_shm_free_slot_locked(&g_ivf_shm->slots[s]);
                target_slot = s;
                g_ivf_shm->evict_cursor = (uint16) ((s + 1) % IVF_COS_SLOTS);
                first_tomb = -1; /* rehash may have moved buckets */
                break;
            }
        }
    }
    if (target_slot < 0) {
        if (!is_clean_hint)
            pg_atomic_fetch_add_u64(&g_ivf_shm->overflow_drops, 1);
        return NULL;
    }

    if (g_ivf_shm->tombstones > IVF_COS_HASH_BUCKETS / 4) {
        ivf_cos_shm_rehash_locked();
        first_tomb = -1;
    }
    if (first_tomb < 0) {
        for (int step = 0; step < IVF_COS_HASH_BUCKETS; step++) {
            uint32 idx = (b + (uint32) step) & IVF_COS_HASH_MASK;
            if (g_ivf_shm->buckets[idx] == IVF_HASH_EMPTY || g_ivf_shm->buckets[idx] == IVF_HASH_TOMBSTONE) {
                first_tomb = (int) idx;
                break;
            }
        }
    }
    if (first_tomb < 0) {
        ivf_cos_shm_rehash_locked();
        for (int step = 0; step < IVF_COS_HASH_BUCKETS; step++) {
            uint32 idx = (b + (uint32) step) & IVF_COS_HASH_MASK;
            if (g_ivf_shm->buckets[idx] == IVF_HASH_EMPTY) {
                first_tomb = (int) idx;
                break;
            }
        }
    }
    if (first_tomb < 0) return NULL;
    if (g_ivf_shm->buckets[first_tomb] == IVF_HASH_TOMBSTONE && g_ivf_shm->tombstones > 0)
        g_ivf_shm->tombstones--;

    memset(&g_ivf_shm->slots[target_slot], 0, sizeof(IvfCosSlot));
    g_ivf_shm->slots[target_slot].spcOid = loc->spcOid;
    g_ivf_shm->slots[target_slot].dbOid = loc->dbOid;
    g_ivf_shm->slots[target_slot].relNumber = loc->relNumber;
    g_ivf_shm->buckets[first_tomb] = (int16) target_slot;
    g_ivf_shm->used_slots++;
    return &g_ivf_shm->slots[target_slot];
}

static inline uint32
local_hash(const RelFileLocator *loc)
{
    uint32 h = ((uint32) loc->relNumber * 2654435761u) ^
               ((uint32) loc->dbOid * 2246822519u) ^
               (uint32) loc->spcOid;
    return h & IVF_COS_LOCAL_MASK;
}

static uint8
local_get(const RelFileLocator *loc)
{
    uint32 base = local_hash(loc);
    for (uint32 step = 0; step < 4; step++) {
        const IvfLocalEntry *e = &b_local[(base + step) & IVF_COS_LOCAL_MASK];
        if (e->state == IVF_COS_EMPTY) return IVF_COS_EMPTY;
        if (e->spcOid == loc->spcOid && e->dbOid == loc->dbOid && e->relNumber == loc->relNumber)
            return e->state;
    }
    return IVF_COS_EMPTY;
}

static void
local_put(const RelFileLocator *loc, uint8 state)
{
    uint32 base = local_hash(loc);
    for (uint32 step = 0; step < 4; step++) {
        IvfLocalEntry *e = &b_local[(base + step) & IVF_COS_LOCAL_MASK];
        if (e->state == IVF_COS_EMPTY ||
            (e->spcOid == loc->spcOid && e->dbOid == loc->dbOid && e->relNumber == loc->relNumber)) {
            e->spcOid = loc->spcOid;
            e->dbOid = loc->dbOid;
            e->relNumber = loc->relNumber;
            e->state = state;
            return;
        }
    }
    b_local[base] = (IvfLocalEntry) { loc->spcOid, loc->dbOid, loc->relNumber, state };
}

static bool
ivf_warned_oid_once(Oid *arr, int *n, int cap, Oid idxoid)
{
    for (int i = 0; i < *n; i++)
        if (arr[i] == idxoid) return true;
    if (*n < cap) arr[(*n)++] = idxoid;
    return false;
}

/* Queue shmem retirement + clean slot update to be applied atomically at XACT_EVENT_COMMIT. */
static void
ivf_queue_commit_shm_clean(Relation index_rel, bool mark_new_clean)
{
    IvfCommitShmClean *c;
    char *qname;

    if (!g_ivf_shm || g_commit_clean_n >= IVF_MAX_PENDING) return;
    c = &g_commit_clean[g_commit_clean_n++];
    c->loc = index_rel->rd_locator;
    c->idxoid = RelationGetRelid(index_rel);
    c->heapoid = index_rel->rd_index ? index_rel->rd_index->indrelid : InvalidOid;
    c->mark_new_clean = mark_new_clean;
    qname = ivf_cos_rel_qname(index_rel);
    strlcpy(c->qname, qname, sizeof(c->qname));
    pfree(qname);
    c->subid = GetCurrentSubTransactionId();
}

static void
ivf_apply_shm_clean_now(const RelFileLocator *loc, Oid idxoid, Oid heapoid,
                        const char *qname, bool mark_new_clean, bool retire_old)
{
    TimestampTz now;
    bool replaced_nonclean = false;

    if (!g_ivf_shm) return;
    now = GetCurrentTimestamp();
    ivf_cos_shm_lock(LW_EXCLUSIVE);
    if (retire_old) {
        for (int i = 0; i < IVF_COS_SLOTS; i++) {
            IvfCosSlot *old = &g_ivf_shm->slots[i];
            if (old->state != IVF_COS_EMPTY && old->dbOid == loc->dbOid &&
                old->indexOid == idxoid && old->relNumber != loc->relNumber) {
                if (old->state == IVF_COS_CLEAN) {
                    ivf_cos_shm_free_slot_locked(old);
                } else if (old->state != IVF_COS_RECOVERED && old->state != IVF_COS_SKIPPED) {
                    ivf_cos_shm_set_state_locked(old, IVF_COS_RECOVERED);
                    old->worker_pid = 0;
                    old->recovered_at = now;
                    old->last_error[0] = '\0';
                    replaced_nonclean = true;
                }
            }
        }
    }
    if (mark_new_clean) {
        IvfCosSlot *sl = ivf_cos_shm_find_locked(loc, true, true);
        if (sl) {
            if (sl->state != IVF_COS_EMPTY && sl->state != IVF_COS_CLEAN)
                replaced_nonclean = true;
            ivf_cos_shm_set_meta(sl, idxoid, heapoid, qname);
            ivf_cos_shm_set_state_locked(sl, IVF_COS_CLEAN);
            sl->needs_audit = false;
            sl->worker_pid = 0;
            sl->last_error[0] = '\0';
            if (replaced_nonclean) sl->recovered_at = now;
        }
    }
    ivf_cos_shm_unlock();

    if (replaced_nonclean) {
        pg_atomic_fetch_add_u64(&g_ivf_shm->generation, 1);
        if (IsTransactionState()) {
            if (OidIsValid(heapoid)) CacheInvalidateRelcacheByRelid(heapoid);
            CacheInvalidateRelcacheByRelid(idxoid);
        }
    }
}

void
cuvs_ivfflat_cosine_mark_clean(Relation index_rel)
{
    RelFileLocator loc = index_rel->rd_locator;
    Oid idxoid = RelationGetRelid(index_rel);
    Oid heapoid = index_rel->rd_index ? index_rel->rd_index->indrelid : InvalidOid;
    Oid state_relid, pk_oid;
    bool is_valid = (index_rel->rd_index && index_rel->rd_index->indisvalid);

    if (!RecoveryInProgress() && ivf_cos_state_table_oids(&state_relid, &pk_oid) == IVF_EXT_READY)
        ivf_cos_state_table_upsert(state_relid, pk_oid, idxoid,
                                   loc.relNumber, "clean", false, NULL, 0);
    if (is_valid) {
        local_put(&loc, IVF_COS_CLEAN);
        ivf_queue_commit_shm_clean(index_rel, true);
        if (IsTransactionState()) {
            if (OidIsValid(heapoid)) CacheInvalidateRelcacheByRelid(heapoid);
            CacheInvalidateRelcacheByRelid(idxoid);
        }
    }
}

/* ---- Direct build-time observation & transactional flush hooks --------- */

void
cuvs_ivfflat_cosine_on_post_create(Oid relid)
{
    if (IsBinaryUpgrade || g_in_cuvs_build_ivfflat > 0 || RecoveryInProgress() || !IsTransactionState())
        return;
    if (b_ext_cache_db == MyDatabaseId && b_ext_cache_state != IVF_EXT_READY)
        return;
    ivf_append_pending_oid(g_pending_built, &g_pending_built_n, relid);
}

void
cuvs_ivfflat_cosine_on_truncate(Oid heapoid)
{
    if (IsBinaryUpgrade || RecoveryInProgress() || !IsTransactionState())
        return;
    if (b_ext_cache_db == MyDatabaseId && b_ext_cache_state != IVF_EXT_READY)
        return;
    ivf_append_pending_oid(g_pending_trunc, &g_pending_trunc_n, heapoid);
}

void
cuvs_ivfflat_cosine_on_post_alter(Oid relid, bool is_internal)
{
#if PG_VERSION_NUM >= 190000
    /* PG 19 REPACK (CONCURRENTLY) builds fresh normalized indexes and swaps their
     * storage onto the surviving index OIDs via swap_relation_files(ind_old, ind_new),
     * firing OAT_POST_ALTER(RelationRelationId, ind_old, is_internal=true). */
    if (!IsBinaryUpgrade && g_in_repack_stmt > 0 && is_internal &&
        !RecoveryInProgress() && IsTransactionState())
        ivf_append_pending_oid(g_pending_built, &g_pending_built_n, relid);
#else
    (void) relid; (void) is_internal;
#endif
}

void
cuvs_ivfflat_cosine_on_drop(Oid relid, Oid relam)
{
    if (IsBinaryUpgrade || RecoveryInProgress() || !IsTransactionState() || IsInParallelMode())
        return;
    if (b_ext_cache_db == MyDatabaseId && b_ext_cache_state != IVF_EXT_READY)
        return;
    ivf_cos_refresh_opclass_cache();
    if (!OidIsValid(b_ivf_am) || relam != b_ivf_am)
        return;
    /*
     * Defer state-table deletion to ivf_cos_flush_pending() (after_utility /
     * XACT_EVENT_PRE_COMMIT) so OAT_DROP never assigns a top-level XID before
     * index_drop(..., concurrent=true) checks GetTopTransactionIdIfAny()!
     */
    ivf_append_pending_oid(g_pending_drop, &g_pending_drop_n, relid);
}

/* Subtransaction-isolated flush of observed newly built/rebuilt/truncated/dropped cosine IVFFlat indexes.
 * Never aborts an already-successful user DDL; on error logs WARNING and leaves index UNKNOWN. */
static void
ivf_cos_flush_pending(void)
{
    Oid state_relid, pk_oid;
    int n_built, n_trunc, n_drop = 0;
    Oid built_copy[IVF_MAX_PENDING];
    Oid trunc_copy[IVF_MAX_PENDING];
    Oid drop_copy[IVF_MAX_PENDING];
    MemoryContext oldcxt;
    ResourceOwner oldowner;

    if (g_in_flush_pending) return;
    if (g_pending_built_n == 0 && g_pending_trunc_n == 0 && g_pending_drop_n == 0) return;

    if (IsBinaryUpgrade || RecoveryInProgress() || !IsTransactionState() || IsInParallelMode()) {
        g_pending_built_n = 0;
        g_pending_trunc_n = 0;
        g_pending_drop_n = 0;
        return;
    }
    if (b_ext_cache_db == MyDatabaseId && b_ext_cache_state != IVF_EXT_READY) {
        g_pending_built_n = 0;
        g_pending_trunc_n = 0;
        g_pending_drop_n = 0;
        return;
    }

    /* Only flush drops whose pg_class entry is already gone (leaves DROP INDEX CONCURRENTLY
     * Phase 1/2 entries queued until Phase 3 actually drops the relation). */
    if (g_pending_drop_n > 0) {
        int keep = 0;
        for (int i = 0; i < g_pending_drop_n; i++) {
            Oid oid = g_pending_drop[i].oid;
            if (SearchSysCacheExists1(RELOID, ObjectIdGetDatum(oid)))
                g_pending_drop[keep++] = g_pending_drop[i];
            else
                drop_copy[n_drop++] = oid;
        }
        g_pending_drop_n = keep;
    }

    n_built = g_pending_built_n;
    n_trunc = g_pending_trunc_n;
    if (n_built > 0) {
        for (int i = 0; i < n_built; i++) built_copy[i] = g_pending_built[i].oid;
        g_pending_built_n = 0;
    }
    if (n_trunc > 0) {
        for (int i = 0; i < n_trunc; i++) trunc_copy[i] = g_pending_trunc[i].oid;
        g_pending_trunc_n = 0;
    }

    if (n_built == 0 && n_trunc == 0 && n_drop == 0)
        return;

    g_in_flush_pending = true;
    oldcxt = CurrentMemoryContext;
    oldowner = CurrentResourceOwner;
    BeginInternalSubTransaction(NULL);
    PG_TRY();
    {
        bool pushed = !ActiveSnapshotSet();
        if (pushed) PushActiveSnapshot(GetTransactionSnapshot());

        ivf_cos_refresh_opclass_cache();
        if (OidIsValid(b_ivf_am) && ivf_cos_state_table_oids(&state_relid, &pk_oid) == IVF_EXT_READY) {
            /* Clean up state rows for completed DROP INDEX / DROP TABLE / REINDEX CONCURRENTLY _ccold drops. */
            for (int i = 0; i < n_drop; i++) {
                Oid oid = drop_copy[i];
                if (oid == state_relid) continue;
                ivf_cos_state_table_delete(state_relid, pk_oid, oid);
                if (g_ivf_shm)
                    ivf_append_pending_oid(g_commit_drop, &g_commit_drop_n, oid);
            }
            if (n_drop > 0)
                CommandCounterIncrement();

            /* Expand truncated heaps (we already hold AccessExclusiveLock from TRUNCATE). */
            for (int i = 0; i < n_trunc; i++) {
                Relation hrel = try_relation_open(trunc_copy[i], AccessShareLock);
                List *idxlist;
                ListCell *lc;
                if (!hrel) continue;
                idxlist = RelationGetIndexList(hrel);
                foreach(lc, idxlist) {
                    if (n_built < IVF_MAX_PENDING)
                        built_copy[n_built++] = lfirst_oid(lc);
                }
                list_free(idxlist);
                relation_close(hrel, AccessShareLock);
            }

            for (int i = 0; i < n_built; i++) {
                Oid oid = built_copy[i];
                bool dup = false;
                Relation idxrel;
                bool is_hv;

                for (int j = 0; j < i; j++) {
                    if (built_copy[j] == oid) { dup = true; break; }
                }
                if (dup || !OidIsValid(oid)) continue;

                idxrel = try_relation_open(oid, AccessShareLock);
                if (!idxrel) continue;
                if (!RELATION_IS_OTHER_TEMP(idxrel) &&
                    idxrel->rd_rel->relkind == RELKIND_INDEX &&
                    idxrel->rd_rel->relam == b_ivf_am &&
                    idxrel->rd_index->indnkeyatts >= 1 &&
                    ivf_cos_is_cosine_opfamily(idxrel->rd_opfamily[0], &is_hv)) {
#ifdef CUVS_TEST_HOOKS
                    if (cuvs_test_ivfflat_post_hook_inject_error) {
                        relation_close(idxrel, AccessShareLock);
                        ereport(ERROR, (errmsg("injected post-hook state recording failure")));
                    }
#endif
                    /* Mark clean at current relfilenode. For CONCURRENTLY Tx 1 (!indisvalid),
                     * records only in the persistent table so queries see clean the instant
                     * Tx 3/4 makes the index valid (zero WaitForLockers exclusion window)
                     * without polluting shmem if Tx 2 fails. */
                    cuvs_ivfflat_cosine_mark_clean(idxrel);
                }
                relation_close(idxrel, AccessShareLock);
            }
        }

        if (pushed) PopActiveSnapshot();
        ReleaseCurrentSubTransaction();
        MemoryContextSwitchTo(oldcxt);
        CurrentResourceOwner = oldowner;
    }
    PG_CATCH();
    {
        ErrorData *edata;
        MemoryContextSwitchTo(oldcxt);
        edata = CopyErrorData();
        FlushErrorState();
        RollbackAndReleaseCurrentSubTransaction();
        MemoryContextSwitchTo(oldcxt);
        CurrentResourceOwner = oldowner;
        ereport(WARNING,
                (errmsg("pg_cuvs: failed to record IVFFlat cosine state after DDL (index left unverified/fail-closed): %s",
                        edata->message ? edata->message : "unknown error")));
        FreeErrorData(edata);
    }
    PG_END_TRY();
    g_in_flush_pending = false;
}

static void
ivf_cos_apply_commit_shm(void)
{
    if (!g_ivf_shm) {
        g_commit_clean_n = 0;
        g_commit_drop_n = 0;
        return;
    }

    for (int i = 0; i < g_commit_clean_n; i++) {
        IvfCommitShmClean *c = &g_commit_clean[i];
        ivf_apply_shm_clean_now(&c->loc, c->idxoid, c->heapoid, c->qname, c->mark_new_clean, true);
    }
    g_commit_clean_n = 0;

    if (g_commit_drop_n > 0) {
        TimestampTz now = GetCurrentTimestamp();
        bool changed = false;
        ivf_cos_shm_lock(LW_EXCLUSIVE);
        for (int k = 0; k < g_commit_drop_n; k++) {
            Oid drop_oid = g_commit_drop[k].oid;
            for (int i = 0; i < IVF_COS_SLOTS; i++) {
                IvfCosSlot *sl = &g_ivf_shm->slots[i];
                if (sl->state != IVF_COS_EMPTY && sl->dbOid == MyDatabaseId && sl->indexOid == drop_oid) {
                    if (sl->state == IVF_COS_CLEAN) {
                        ivf_cos_shm_free_slot_locked(sl);
                    } else if (sl->state != IVF_COS_RECOVERED && sl->state != IVF_COS_SKIPPED) {
                        ivf_cos_shm_set_state_locked(sl, IVF_COS_RECOVERED);
                        sl->worker_pid = 0;
                        sl->recovered_at = now;
                        sl->last_error[0] = '\0';
                        changed = true;
                    }
                }
            }
        }
        ivf_cos_shm_unlock();
        if (changed) pg_atomic_fetch_add_u64(&g_ivf_shm->generation, 1);
        g_commit_drop_n = 0;
    }
}

static void
ivf_cos_xact_callback(XactEvent event, void *arg)
{
    (void) arg;
    switch (event) {
        case XACT_EVENT_PRE_COMMIT:
        case XACT_EVENT_PRE_PREPARE:
            ivf_cos_flush_pending();
            break;
        case XACT_EVENT_COMMIT:
        case XACT_EVENT_PREPARE:
            ivf_cos_apply_commit_shm();
            break;
        case XACT_EVENT_ABORT:
        case XACT_EVENT_PARALLEL_ABORT:
            g_pending_built_n = 0;
            g_pending_trunc_n = 0;
            g_pending_drop_n = 0;
            g_commit_clean_n = 0;
            g_commit_drop_n = 0;
            g_in_cuvs_build_ivfflat = 0;
            g_in_flush_pending = false;
            memset(b_local, 0, sizeof(b_local));
            break;
        default:
            break;
    }
}

static void
ivf_cos_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
                         SubTransactionId parentSubid, void *arg)
{
    (void) arg;
    if (event == SUBXACT_EVENT_ABORT_SUB) {
        int dst = 0;
        for (int i = 0; i < g_pending_built_n; i++)
            if (g_pending_built[i].subid != mySubid) g_pending_built[dst++] = g_pending_built[i];
        g_pending_built_n = dst;

        dst = 0;
        for (int i = 0; i < g_pending_trunc_n; i++)
            if (g_pending_trunc[i].subid != mySubid) g_pending_trunc[dst++] = g_pending_trunc[i];
        g_pending_trunc_n = dst;

        dst = 0;
        for (int i = 0; i < g_pending_drop_n; i++)
            if (g_pending_drop[i].subid != mySubid) g_pending_drop[dst++] = g_pending_drop[i];
        g_pending_drop_n = dst;

        dst = 0;
        for (int i = 0; i < g_commit_clean_n; i++)
            if (g_commit_clean[i].subid != mySubid) g_commit_clean[dst++] = g_commit_clean[i];
        g_commit_clean_n = dst;

        dst = 0;
        for (int i = 0; i < g_commit_drop_n; i++)
            if (g_commit_drop[i].subid != mySubid) g_commit_drop[dst++] = g_commit_drop[i];
        g_commit_drop_n = dst;

        memset(b_local, 0, sizeof(b_local));
    } else if (event == SUBXACT_EVENT_COMMIT_SUB) {
        for (int i = 0; i < g_pending_built_n; i++)
            if (g_pending_built[i].subid == mySubid) g_pending_built[i].subid = parentSubid;
        for (int i = 0; i < g_pending_trunc_n; i++)
            if (g_pending_trunc[i].subid == mySubid) g_pending_trunc[i].subid = parentSubid;
        for (int i = 0; i < g_pending_drop_n; i++)
            if (g_pending_drop[i].subid == mySubid) g_pending_drop[i].subid = parentSubid;
        for (int i = 0; i < g_commit_clean_n; i++)
            if (g_commit_clean[i].subid == mySubid) g_commit_clean[i].subid = parentSubid;
        for (int i = 0; i < g_commit_drop_n; i++)
            if (g_commit_drop[i].subid == mySubid) g_commit_drop[i].subid = parentSubid;
    }
}

static bool
ivf_caller_can_createdb(void)
{
    HeapTuple tup;
    bool ok = false;
    if (superuser()) return true;
    tup = SearchSysCache1(AUTHOID, ObjectIdGetDatum(GetUserId()));
    if (HeapTupleIsValid(tup)) {
        ok = ((Form_pg_authid) GETSTRUCT(tup))->rolcreatedb;
        ReleaseSysCache(tup);
    }
    return ok;
}

void
cuvs_ivfflat_cosine_before_utility(Node *parsetree, IvfUtilityTrack *track)
{
    if (!parsetree || IsBinaryUpgrade) return;
#if PG_VERSION_NUM >= 190000
    if (IsA(parsetree, RepackStmt)) {
        g_in_repack_stmt++;
        track->in_repack = true;
        g_in_ddl_rebuild++;
        track->in_ddl_rebuild = true;
    } else if (IsA(parsetree, VacuumStmt)) {
        g_in_ddl_rebuild++;
        track->in_ddl_rebuild = true;
    }
#else
    if (IsA(parsetree, ClusterStmt) || IsA(parsetree, VacuumStmt)) {
        g_in_ddl_rebuild++;
        track->in_ddl_rebuild = true;
    }
#endif
    if (IsA(parsetree, DropdbStmt)) {
        DropdbStmt *dstmt = (DropdbStmt *) parsetree;
        if (dstmt->dbname && IsTransactionState()) {
            Oid dboid = get_database_oid(dstmt->dbname, true);
            if (OidIsValid(dboid)) {
                track->is_dropdb = true;
                track->dropdb_oid = dboid;
                if (superuser() || object_ownercheck(DatabaseRelationId, dboid, GetUserId()))
                    ivf_cos_worker_signal_db_exit(dboid);
            }
        }
    } else if (IsA(parsetree, CreatedbStmt) && IsTransactionState() && ivf_caller_can_createdb()) {
        CreatedbStmt *cstmt = (CreatedbStmt *) parsetree;
        const char *tpl_name = "template1";
        ListCell *lc;
        Oid tpl_oid;
        foreach(lc, cstmt->options) {
            DefElem *defel = lfirst_node(DefElem, lc);
            if (strcmp(defel->defname, "template") == 0 && defel->arg != NULL) {
                tpl_name = defGetString(defel);
                break;
            }
        }
        tpl_oid = get_database_oid(tpl_name, true);
        if (OidIsValid(tpl_oid))
            ivf_cos_worker_signal_db_exit(tpl_oid);
    }
}

void
cuvs_ivfflat_cosine_after_utility(Node *parsetree, IvfUtilityTrack *track)
{
    (void) parsetree;
    if (IsBinaryUpgrade) return;

    if (track->is_dropdb && OidIsValid(track->dropdb_oid) && g_ivf_shm) {
        ivf_cos_shm_lock(LW_EXCLUSIVE);
        for (int i = 0; i < IVF_COS_SLOTS; i++) {
            IvfCosSlot *sl = &g_ivf_shm->slots[i];
            if (sl->state != IVF_COS_EMPTY && sl->dbOid == track->dropdb_oid)
                ivf_cos_shm_free_slot_locked(sl);
        }
        ivf_cos_shm_unlock();
        pg_atomic_fetch_add_u64(&g_ivf_shm->generation, 1);
    }

    ivf_cos_flush_pending();
}

void
cuvs_ivfflat_cosine_cleanup_utility(IvfUtilityTrack *track)
{
    if (track->in_repack) {
        if (g_in_repack_stmt > 0) g_in_repack_stmt--;
        track->in_repack = false;
    }
    if (track->in_ddl_rebuild) {
        if (g_in_ddl_rebuild > 0) g_in_ddl_rebuild--;
        track->in_ddl_rebuild = false;
    }
    track->is_dropdb = false;
    track->dropdb_oid = InvalidOid;
}

/* ---- Zero-index-page-read planner decision ----------------------------- */

static bool
ivf_check_and_maybe_recover_inner(Oid idxoid)
{
    Oid state_relid, pk_oid;
    enum IvfExtState ext_st;
    Relation idxrel;
    RelFileLocator loc;
    char persistence;
    uint8 state = IVF_COS_EMPTY;
    bool slot_overflow = false;
    TimestampTz now = GetCurrentTimestamp();

#ifdef CUVS_TEST_HOOKS
    if (cuvs_test_ivfflat_hook_inject_error)
        ereport(ERROR, (errmsg("injected hook failure for error isolation test")));
#endif

    ext_st = ivf_cos_state_table_oids(&state_relid, &pk_oid);
    if (ext_st == IVF_EXT_ABSENT) return false;
    if (ext_st == IVF_EXT_OLD_SQL) {
        if (b_warned_old_sql_db != MyDatabaseId) {
            char *rname = get_rel_name(idxoid);
            b_warned_old_sql_db = MyDatabaseId;
            ereport(WARNING,
                    (errmsg("pg_cuvs: extension SQL version is older than the loaded library; excluding IVFFlat cosine index \"%s\" for exact results",
                            rname ? rname : "(unknown)"),
                     errhint("Run ALTER EXTENSION pg_cuvs UPDATE to audit existing IVFFlat cosine indexes.")));
        }
        return true;
    }

    idxrel = index_open(idxoid, AccessShareLock);
    loc = idxrel->rd_locator;
    persistence = idxrel->rd_rel->relpersistence;

    {
        bool need_spawn = false;
        uint8 spawn_mode = IVF_WORKER_REBUILD;

        if (g_in_ddl_rebuild > 0) {
            /* Inside CLUSTER / VACUUM FULL / REPACK internal cost estimation:
             * still exclude non-clean indexes, but do not spawn a background
             * worker for the table this DDL is about to rebuild. */
            RelFileNumber row_relnum = InvalidRelFileNumber;
            char row_status[32];
            bool found = ivf_cos_state_table_read(state_relid, pk_oid, idxoid,
                                                  &row_relnum, row_status, sizeof(row_status),
                                                  NULL, NULL, NULL);
            bool is_clean = (found && row_relnum == loc.relNumber && strcmp(row_status, "clean") == 0);
            index_close(idxrel, AccessShareLock);
            return !is_clean;
        }

        if (g_ivf_shm)
            state = ivf_cos_worker_check_existing_slot(idxoid, &loc, persistence, now,
                                                       &need_spawn, &spawn_mode);

        if (state == IVF_COS_EMPTY) {
            RelFileNumber row_relnum = InvalidRelFileNumber;
            char row_status[32];
            bool found = ivf_cos_state_table_read(state_relid, pk_oid, idxoid,
                                                  &row_relnum, row_status, sizeof(row_status),
                                                  NULL, NULL, NULL);
            if (found && row_relnum == loc.relNumber && strcmp(row_status, "clean") == 0)
                state = IVF_COS_CLEAN;
            else if (found && strcmp(row_status, "contaminated") == 0)
                state = IVF_COS_CONTAMINATED;
            else
                state = IVF_COS_UNKNOWN;

            if (g_ivf_shm) {
                char *qname = ivf_cos_rel_qname(idxrel);
                IvfCosSlot *sl;
                ivf_cos_shm_lock(LW_EXCLUSIVE);
                sl = ivf_cos_shm_find_locked(&loc, true, state == IVF_COS_CLEAN);
                if (!sl) {
                    if (state != IVF_COS_CLEAN) slot_overflow = true;
                } else {
                    ivf_cos_shm_set_meta(sl, idxoid,
                                         idxrel->rd_index ? idxrel->rd_index->indrelid : InvalidOid, qname);
                    if (state != IVF_COS_CLEAN)
                        state = ivf_cos_worker_on_new_nonclean(sl, state, persistence, now,
                                                               &need_spawn, &spawn_mode);
                    else
                        ivf_cos_shm_set_state_locked(sl, IVF_COS_CLEAN);
                }
                ivf_cos_shm_unlock();
                pfree(qname);
                if (state != IVF_COS_CLEAN && !slot_overflow &&
                    pg_atomic_fetch_add_u64(&g_ivf_shm->generation, 1) == b_local_gen)
                    b_local_gen++;
            } else if (state != IVF_COS_CLEAN &&
                       !ivf_warned_oid_once(b_warned_excl_oids, &b_warned_excl_n, 64, idxoid)) {
                char *qname = ivf_cos_rel_qname(idxrel);
                ereport(WARNING,
                        (errmsg("pg_cuvs: IVFFlat cosine index \"%s\" is %s; excluding index path for exact results",
                                RelationGetRelationName(idxrel), ivf_cos_state_name(state)),
                         errhint("Add pg_cuvs to shared_preload_libraries and restart PostgreSQL, or run SELECT * FROM pg_cuvs_recover_ivfflat_cosine('%s'); or REINDEX INDEX CONCURRENTLY %s; inspect all excluded indexes via pg_cuvs_ivfflat_cosine_recovery_status().",
                                 qname, qname)));
                pfree(qname);
            }
        }

        if (slot_overflow && state != IVF_COS_CLEAN && b_warned_overflow_db != MyDatabaseId) {
            b_warned_overflow_db = MyDatabaseId;
            ereport(WARNING,
                    (errmsg("pg_cuvs: IVFFlat cosine recovery slot table (%d slots) is full; keeping non-clean index \"%s\" excluded for exact results without spawning background recovery",
                            IVF_COS_SLOTS, RelationGetRelationName(idxrel)),
                     errhint("Run SELECT * FROM pg_cuvs_recover_ivfflat_cosine(); or REINDEX INDEX CONCURRENTLY on affected indexes.")));
        }
        index_close(idxrel, AccessShareLock);
        if (!slot_overflow) local_put(&loc, state);
        if (need_spawn && g_ivf_shm) ivf_cos_spawn_worker(idxoid, &loc, spawn_mode);
        return (state != IVF_COS_CLEAN && state != IVF_COS_EMPTY);
    }
}

/* Isolate planner hook errors via internal subtransaction; fail closed to excluded. */
static bool
ivf_check_and_maybe_recover(Oid idxoid)
{
    MemoryContext oldcxt = CurrentMemoryContext;
    ResourceOwner oldowner = CurrentResourceOwner;
    bool exclude = true;

    if (g_ivf_shm) {
        uint64 gen = pg_atomic_read_u64(&g_ivf_shm->generation);
        if (b_local_gen != gen) {
            memset(b_local, 0, sizeof(b_local));
            b_local_gen = gen;
        }
    }
    if (
#ifdef CUVS_TEST_HOOKS
        !cuvs_test_ivfflat_hook_inject_error &&
#endif
        true) {
        Relation idxrel = try_relation_open(idxoid, AccessShareLock);
        if (idxrel) {
            RelFileLocator loc = idxrel->rd_locator;
            relation_close(idxrel, AccessShareLock);
            if (local_get(&loc) == IVF_COS_CLEAN)
                return false;
        }
    }

    if (!IsTransactionState() || IsParallelWorker())
        return ivf_check_and_maybe_recover_inner(idxoid);

    BeginInternalSubTransaction(NULL);
    PG_TRY();
    {
        exclude = ivf_check_and_maybe_recover_inner(idxoid);
        ReleaseCurrentSubTransaction();
        MemoryContextSwitchTo(oldcxt);
        CurrentResourceOwner = oldowner;
    }
    PG_CATCH();
    {
        ErrorData *edata;
        MemoryContextSwitchTo(oldcxt);
        edata = CopyErrorData();
        FlushErrorState();
        RollbackAndReleaseCurrentSubTransaction();
        MemoryContextSwitchTo(oldcxt);
        CurrentResourceOwner = oldowner;
        exclude = true;
        if (!ivf_warned_oid_once(b_warned_err_oids, &b_warned_err_n, 32, idxoid))
            ereport(WARNING,
                    (errmsg("pg_cuvs: IVFFlat cosine recovery check failed for index %u (%s); excluding index path for exact results",
                            idxoid, edata->message ? edata->message : "unknown error")));
        FreeErrorData(edata);
    }
    PG_END_TRY();
    return exclude;
}

#if PG_VERSION_NUM >= 190000
static void
ivf_cos_rel_hook(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte)
{
    ListCell *lc;
    if (prev_ivf_rel_hook) prev_ivf_rel_hook(root, rel, rte);
    if (!cuvs_ivfflat_cosine_auto_recover || rel->indexlist == NIL) return;
#else
static void
ivf_cos_rel_hook(PlannerInfo *root, Oid relation_oid, bool inhparent, RelOptInfo *rel)
{
    ListCell *lc;
    if (prev_ivf_rel_hook) prev_ivf_rel_hook(root, relation_oid, inhparent, rel);
    if (!cuvs_ivfflat_cosine_auto_recover || rel->indexlist == NIL) return;
#endif
    if (b_ext_cache_db == MyDatabaseId && b_ext_cache_state == IVF_EXT_ABSENT) return;
    ivf_cos_refresh_opclass_cache();
    if (!OidIsValid(b_ivf_am)) return;
    foreach(lc, rel->indexlist) {
        IndexOptInfo *idx = lfirst_node(IndexOptInfo, lc);
        bool is_hv;
        if (idx->relam != b_ivf_am || idx->nkeycolumns < 1 ||
            !ivf_cos_is_cosine_opfamily(idx->opfamily[0], &is_hv)) continue;
        if (ivf_check_and_maybe_recover(idx->indexoid))
            rel->indexlist = foreach_delete_current(rel->indexlist, lc);
    }
}

/* ---- SQL functions ----------------------------------------------------- */

static void
ivf_prune_dead_state_rows(Oid state_relid)
{
    Relation rel = table_open(state_relid, ShareRowExclusiveLock);
    TupleDesc tdesc = RelationGetDescr(rel);
    SysScanDesc scan = systable_beginscan(rel, InvalidOid, false, NULL, 0, NULL);
    HeapTuple tup;

    while (HeapTupleIsValid(tup = systable_getnext(scan))) {
        bool isnull = false;
        Oid idxoid = DatumGetObjectId(heap_getattr(tup, 1, tdesc, &isnull));
        if (!isnull && get_rel_name(idxoid) == NULL)
            CatalogTupleDelete(rel, &tup->t_self);
    }
    systable_endscan(scan);
    table_close(rel, ShareRowExclusiveLock);
    CommandCounterIncrement();
}

/* Complete audit of all existing cosine IVFFlat indexes at ALTER EXTENSION UPDATE / CREATE EXTENSION. */
Datum
pg_cuvs_init_ivfflat_cosine_audit(PG_FUNCTION_ARGS)
{
    Oid state_relid, pk_oid;
    Relation pg_idx; SysScanDesc scan; HeapTuple tup;
    StringInfoData contam_list;
    int n_contam = 0;

    if (!superuser())
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                        errmsg("must be superuser to run pg_cuvs_init_ivfflat_cosine_audit")));
    b_ext_cache_db = InvalidOid;
    ivf_cos_refresh_opclass_cache();
    if (!OidIsValid(b_ivf_am) || ivf_cos_state_table_oids(&state_relid, &pk_oid) != IVF_EXT_READY)
        PG_RETURN_VOID();

    ivf_prune_dead_state_rows(state_relid);

    initStringInfo(&contam_list);
    pg_idx = table_open(IndexRelationId, AccessShareLock);
    scan = systable_beginscan(pg_idx, InvalidOid, false, NULL, 0, NULL);
    while (HeapTupleIsValid(tup = systable_getnext(scan))) {
        Form_pg_index ix = (Form_pg_index) GETSTRUCT(tup);
        Relation idxrel; bool is_hv;

        if (!ix->indisvalid || ix->indnkeyatts < 1) continue;
        idxrel = try_relation_open(ix->indexrelid, AccessShareLock);
        if (!idxrel) continue;
        if (RELATION_IS_OTHER_TEMP(idxrel)) { relation_close(idxrel, AccessShareLock); continue; }
        if (idxrel->rd_rel->relkind == RELKIND_INDEX && idxrel->rd_rel->relam == b_ivf_am &&
            idxrel->rd_index->indnkeyatts >= 1 && ivf_cos_is_cosine_opfamily(idxrel->rd_opfamily[0], &is_hv)) {
            IvfAuditCounts cnt;
            RelFileLocator loc = idxrel->rd_locator;
            Oid heapoid = idxrel->rd_index->indrelid;
            char *qname = ivf_cos_rel_qname(idxrel);
            enum IvfAuditOutcome outcome = ivf_cos_scan_entry_pages_seq(idxrel, is_hv, true, 1, 0, NULL, &cnt);

            if (outcome == IVF_AUDIT_UNREADABLE) {
                /* Fail closed: never record clean for unrecognized metapage format. */
                ivf_cos_state_table_delete(state_relid, pk_oid, ix->indexrelid);
                CommandCounterIncrement();
                ereport(WARNING,
                        (errmsg("pg_cuvs: IVFFlat cosine index %s has unrecognized metapage format; leaving unverified (excluded for exact results)",
                                qname)));
            } else {
                ivf_cos_state_table_upsert(state_relid, pk_oid, ix->indexrelid,
                                           loc.relNumber,
                                           outcome == IVF_AUDIT_CONTAMINATED ? "contaminated" : "clean",
                                           false, NULL, 0);
            }

            if (g_ivf_shm) {
                IvfCosSlot *sl;
                ivf_cos_shm_lock(LW_EXCLUSIVE);
                sl = ivf_cos_shm_find_locked(&loc, true, outcome == IVF_AUDIT_CLEAN);
                if (sl) {
                    ivf_cos_shm_set_meta(sl, ix->indexrelid, heapoid, qname);
                    sl->pages_scanned = (uint32) cnt.pages;
                    if (outcome == IVF_AUDIT_CONTAMINATED) {
                        sl->needs_audit = false;
                        if (sl->state == IVF_COS_EMPTY || sl->state == IVF_COS_CLEAN || sl->state == IVF_COS_UNKNOWN)
                            ivf_cos_shm_set_state_locked(sl, IVF_COS_CONTAMINATED);
                        if (sl->detected_at == 0) sl->detected_at = GetCurrentTimestamp();
                        if (idxrel->rd_rel->relpersistence == RELPERSISTENCE_TEMP && sl->last_error[0] == '\0')
                            strlcpy(sl->last_error, "temporary index; run REINDEX INDEX or pg_cuvs_recover_ivfflat_cosine() in owning session",
                                    sizeof(sl->last_error));
                    } else if (outcome == IVF_AUDIT_UNREADABLE) {
                        sl->needs_audit = true;
                        ivf_cos_shm_set_state_locked(sl, IVF_COS_UNKNOWN);
                        if (sl->detected_at == 0) sl->detected_at = GetCurrentTimestamp();
                        strlcpy(sl->last_error, "unrecognized IVFFlat metapage format; excluded for exact results",
                                sizeof(sl->last_error));
                    } else {
                        sl->needs_audit = false;
                        ivf_cos_shm_set_state_locked(sl, IVF_COS_CLEAN);
                        sl->last_error[0] = '\0';
                    }
                }
                ivf_cos_shm_unlock();
            }
            if (outcome == IVF_AUDIT_CONTAMINATED) {
                if (n_contam > 0) appendStringInfoString(&contam_list, ", ");
                appendStringInfoString(&contam_list, qname);
                n_contam++;
            }
            CacheInvalidateRelcacheByRelid(heapoid);
            CacheInvalidateRelcacheByRelid(ix->indexrelid);
            pfree(qname);
        }
        relation_close(idxrel, AccessShareLock);
    }
    systable_endscan(scan);
    table_close(pg_idx, AccessShareLock);

    memset(b_local, 0, sizeof(b_local));
    if (g_ivf_shm) pg_atomic_fetch_add_u64(&g_ivf_shm->generation, 1);
    if (n_contam > 0 && !g_ivf_shm)
        ereport(WARNING,
                (errmsg("pg_cuvs: found %d contaminated pre-fix IVFFlat cosine index(es): %s; pg_cuvs is not in shared_preload_libraries so automatic exclusion and recovery are inactive",
                        n_contam, contam_list.data),
                 errhint("Add pg_cuvs to shared_preload_libraries and restart PostgreSQL, or run SELECT * FROM pg_cuvs_recover_ivfflat_cosine(); or REINDEX INDEX CONCURRENTLY on each listed index.")));
    pfree(contam_list.data);
    PG_RETURN_VOID();
}

static void
ivf_audit_one(Relation idxrel, bool is_hv, Tuplestorestate *tstore, TupleDesc tupdesc)
{
    IvfAuditCounts cnt; Datum vals[9]; bool nulls[9] = {0};
    char *qname = ivf_cos_rel_qname(idxrel);
    enum IvfAuditOutcome outcome = ivf_cos_scan_entry_pages_seq(idxrel, is_hv, false, 1, 0, NULL, &cnt);

    if (outcome == IVF_AUDIT_UNREADABLE)
        ereport(WARNING,
                (errmsg("pg_cuvs: IVFFlat cosine index %s has unrecognized metapage format; flagging needs_reindex=true (fail-closed)",
                        qname)));

    vals[0] = ObjectIdGetDatum(RelationGetRelid(idxrel));
    vals[1] = CStringGetTextDatum(qname);
    vals[2] = CStringGetTextDatum(is_hv ? "halfvec_cosine_ops" : "vector_cosine_ops");
    vals[3] = ObjectIdGetDatum(idxrel->rd_locator.relNumber);
    vals[4] = BoolGetDatum(outcome != IVF_AUDIT_CLEAN);
    vals[5] = Int64GetDatum(cnt.pages);
    vals[6] = Int64GetDatum(cnt.tuples);
    vals[7] = Int64GetDatum(cnt.non_unit);
    vals[8] = Int64GetDatum(cnt.zero_norm);
    tuplestore_putvalues(tstore, tupdesc, vals, nulls);
    pfree(qname);
}

Datum
pg_cuvs_audit_ivfflat_cosine(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    InitMaterializedSRF(fcinfo, 0);
    ivf_cos_refresh_opclass_cache();
    if (!OidIsValid(b_ivf_am)) return (Datum) 0;

    if (!PG_ARGISNULL(0)) {
        Oid idxoid = PG_GETARG_OID(0);
        Relation idxrel = relation_open(idxoid, AccessShareLock);
        bool is_hv;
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
        if (!ivf_cos_caller_can_see(idxoid, idxrel->rd_index->indrelid)) {
            char *rname = pstrdup(RelationGetRelationName(idxrel));
            relation_close(idxrel, AccessShareLock);
            aclcheck_error(ACLCHECK_NO_PRIV, OBJECT_INDEX, rname);
        }
        if (idxrel->rd_rel->relam != b_ivf_am || idxrel->rd_index->indnkeyatts < 1 ||
            !ivf_cos_is_cosine_opfamily(idxrel->rd_opfamily[0], &is_hv)) {
            relation_close(idxrel, AccessShareLock);
            ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                            errmsg("pg_cuvs_audit_ivfflat_cosine: index must use ivfflat vector_cosine_ops or halfvec_cosine_ops")));
        }
        ivf_audit_one(idxrel, is_hv, rsinfo->setResult, rsinfo->setDesc);
        relation_close(idxrel, AccessShareLock);
        return (Datum) 0;
    }

    {
        Relation pg_idx = table_open(IndexRelationId, AccessShareLock);
        SysScanDesc scan = systable_beginscan(pg_idx, InvalidOid, false, NULL, 0, NULL);
        HeapTuple tup;
        while (HeapTupleIsValid(tup = systable_getnext(scan))) {
            Form_pg_index ix = (Form_pg_index) GETSTRUCT(tup);
            Relation idxrel; bool is_hv;
            if (!ix->indisvalid || ix->indnkeyatts < 1 || !ivf_cos_caller_can_see(ix->indexrelid, ix->indrelid)) continue;
            if (!(idxrel = try_relation_open(ix->indexrelid, AccessShareLock))) continue;
            if (!RELATION_IS_OTHER_TEMP(idxrel) && idxrel->rd_rel->relkind == RELKIND_INDEX &&
                idxrel->rd_rel->relam == b_ivf_am && idxrel->rd_index->indnkeyatts >= 1 &&
                ivf_cos_is_cosine_opfamily(idxrel->rd_opfamily[0], &is_hv))
                ivf_audit_one(idxrel, is_hv, rsinfo->setResult, rsinfo->setDesc);
            relation_close(idxrel, AccessShareLock);
        }
        systable_endscan(scan);
        table_close(pg_idx, AccessShareLock);
    }
    return (Datum) 0;
}

static bool
ivf_snap_has_loc(const IvfCosSlot *snap, int nsnap, const RelFileLocator *loc)
{
    for (int i = 0; i < nsnap; i++) {
        if (snap[i].spcOid == loc->spcOid && snap[i].dbOid == loc->dbOid &&
            snap[i].relNumber == loc->relNumber)
            return true;
    }
    return false;
}

/* Observability SRF: emits shmem slots AND any current-DB cosine IVFFlat index
 * whose persistent state is non-clean/unknown (or all current-DB cosine indexes
 * when pg_cuvs is not preloaded), so pooled connections always see exclusions. */
Datum
pg_cuvs_ivfflat_cosine_recovery_status(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    IvfCosShmem *shm = g_ivf_shm;
    IvfCosSlot *snap = NULL;
    int nsnap = 0;
    bool is_priv = superuser() || has_privs_of_role(GetUserId(), ROLE_PG_MONITOR);
    Oid state_relid = InvalidOid, pk_oid = InvalidOid;
    enum IvfExtState ext_st;

    InitMaterializedSRF(fcinfo, 0);

    if (shm) {
        snap = (IvfCosSlot *) palloc(sizeof(IvfCosSlot) * IVF_COS_SLOTS);
        ivf_cos_shm_lock(LW_SHARED);
        for (int i = 0; i < IVF_COS_SLOTS; i++)
            if (shm->slots[i].state != IVF_COS_EMPTY) snap[nsnap++] = shm->slots[i];
        ivf_cos_shm_unlock();

        for (int i = 0; i < nsnap; i++) {
            IvfCosSlot *sl = &snap[i];
            Datum vals[12]; bool nulls[12] = {0}; char *qname = NULL;
            if (!is_priv && sl->dbOid != MyDatabaseId) continue;
            if (sl->dbOid == MyDatabaseId) {
                Oid live_heap = IndexGetRelation(sl->indexOid, true);
                Oid check_heap = OidIsValid(live_heap) ? live_heap : sl->heapOid;
                bool heap_alive = OidIsValid(check_heap) && (get_rel_name(check_heap) != NULL);
                if (!OidIsValid(live_heap) && sl->state == IVF_COS_CLEAN) continue;
                if (!is_priv && (!heap_alive || !ivf_cos_caller_can_see(OidIsValid(live_heap) ? sl->indexOid : InvalidOid, check_heap)))
                    continue;
                if (OidIsValid(live_heap)) {
                    char *rname = get_rel_name(sl->indexOid);
                    Oid nsp = get_rel_namespace(sl->indexOid);
                    if (rname && OidIsValid(nsp))
                        qname = quote_qualified_identifier(get_namespace_name(nsp), rname);
                } else if ((sl->state == IVF_COS_RECOVERED || sl->state == IVF_COS_SKIPPED) && heap_alive && sl->index_name[0])
                    qname = pstrdup(sl->index_name);
            } else {
                if (!get_database_name(sl->dbOid)) { if (sl->state == IVF_COS_CLEAN) continue; }
                else if (sl->index_name[0]) qname = pstrdup(sl->index_name);
            }
            vals[0] = ObjectIdGetDatum(sl->dbOid);
            vals[1] = ObjectIdGetDatum(sl->indexOid);
            if (qname) vals[2] = CStringGetTextDatum(qname); else nulls[2] = true;
            vals[3] = ObjectIdGetDatum(sl->relNumber);
            vals[4] = CStringGetTextDatum(ivf_cos_state_name(sl->state));
            vals[5] = Int64GetDatum((int64) sl->excluded_plans);
            vals[6] = Int64GetDatum((int64) sl->pages_scanned);
            vals[7] = Int32GetDatum(sl->attempts);
            if (sl->detected_at)        vals[8]  = TimestampTzGetDatum(sl->detected_at);        else nulls[8]  = true;
            if (sl->rebuild_started_at) vals[9]  = TimestampTzGetDatum(sl->rebuild_started_at); else nulls[9]  = true;
            if (sl->recovered_at)       vals[10] = TimestampTzGetDatum(sl->recovered_at);       else nulls[10] = true;
            if (sl->last_error[0])      vals[11] = CStringGetTextDatum(sl->last_error);         else nulls[11] = true;
            tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, vals, nulls);
            if (qname) pfree(qname);
        }
    }

    /* Augment with current-DB catalog/state-table entries not already in shmem:
     * - When preloaded: any non-clean/unknown/unaudited cosine index (e.g. before first query or on slot overflow).
     * - When not preloaded: all visible cosine indexes so operators and pooled connections see exclusions. */
    ivf_cos_refresh_opclass_cache();
    ext_st = ivf_cos_state_table_oids(&state_relid, &pk_oid);
    if (OidIsValid(b_ivf_am) && ext_st != IVF_EXT_ABSENT) {
        Relation pg_idx = table_open(IndexRelationId, AccessShareLock);
        SysScanDesc scan = systable_beginscan(pg_idx, InvalidOid, false, NULL, 0, NULL);
        HeapTuple tup;
        while (HeapTupleIsValid(tup = systable_getnext(scan))) {
            Form_pg_index ix = (Form_pg_index) GETSTRUCT(tup);
            Relation idxrel; bool is_hv;
            RelFileLocator loc;
            const char *st_str = "unknown";
            const char *err_str = NULL;
            char *qname;
            Datum vals[12]; bool nulls[12] = {0};

            if (!ix->indisvalid || ix->indnkeyatts < 1 || !ivf_cos_caller_can_see(ix->indexrelid, ix->indrelid)) continue;
            if (!(idxrel = try_relation_open(ix->indexrelid, AccessShareLock))) continue;
            if (RELATION_IS_OTHER_TEMP(idxrel) || idxrel->rd_rel->relkind != RELKIND_INDEX ||
                idxrel->rd_rel->relam != b_ivf_am || idxrel->rd_index->indnkeyatts < 1 ||
                !ivf_cos_is_cosine_opfamily(idxrel->rd_opfamily[0], &is_hv)) {
                relation_close(idxrel, AccessShareLock);
                continue;
            }
            loc = idxrel->rd_locator;
            if (snap && ivf_snap_has_loc(snap, nsnap, &loc)) {
                relation_close(idxrel, AccessShareLock);
                continue;
            }

            if (ext_st == IVF_EXT_OLD_SQL) {
                st_str = "unaudited";
                err_str = "extension SQL version older than loaded library; run ALTER EXTENSION pg_cuvs UPDATE";
            } else {
                RelFileNumber row_relnum = InvalidRelFileNumber;
                char row_status[32];
                bool found = ivf_cos_state_table_read(state_relid, pk_oid, ix->indexrelid,
                                                      &row_relnum, row_status, sizeof(row_status),
                                                      NULL, NULL, NULL);
                if (found && row_relnum == loc.relNumber && strcmp(row_status, "clean") == 0) {
                    st_str = "clean";
                } else if (found && strcmp(row_status, "contaminated") == 0) {
                    st_str = "contaminated";
                    err_str = shm
                        ? "contaminated in state table; excluded on query until recovered"
                        : "pg_cuvs not in shared_preload_libraries; run pg_cuvs_recover_ivfflat_cosine() or REINDEX INDEX CONCURRENTLY";
                } else {
                    st_str = "unknown";
                    err_str = shm
                        ? "unverified relfilenode; excluded on query until audited or recovered"
                        : "pg_cuvs not in shared_preload_libraries; unverified relfilenode (run pg_cuvs_recover_ivfflat_cosine())";
                }
            }

            if (shm && strcmp(st_str, "clean") == 0) {
                relation_close(idxrel, AccessShareLock);
                continue;
            }

            qname = ivf_cos_rel_qname(idxrel);
            relation_close(idxrel, AccessShareLock);

            vals[0] = ObjectIdGetDatum(MyDatabaseId);
            vals[1] = ObjectIdGetDatum(ix->indexrelid);
            vals[2] = CStringGetTextDatum(qname);
            vals[3] = ObjectIdGetDatum(loc.relNumber);
            vals[4] = CStringGetTextDatum(st_str);
            vals[5] = Int64GetDatum(0);
            vals[6] = Int64GetDatum(0);
            vals[7] = Int32GetDatum(0);
            nulls[8] = true;
            nulls[9] = true;
            nulls[10] = true;
            if (err_str) vals[11] = CStringGetTextDatum(err_str); else nulls[11] = true;
            tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, vals, nulls);
            pfree(qname);
        }
        systable_endscan(scan);
        table_close(pg_idx, AccessShareLock);
    }

    if (snap) pfree(snap);
    return (Datum) 0;
}

static void
ivf_recover_emit_row(Tuplestorestate *tstore, TupleDesc tdesc,
                     Oid idxoid, const char *qname, const char *action, const char *detail)
{
    Datum vals[4]; bool nulls[4] = {0};
    vals[0] = ObjectIdGetDatum(idxoid);
    vals[1] = CStringGetTextDatum(qname);
    vals[2] = CStringGetTextDatum(action);
    vals[3] = CStringGetTextDatum(detail);
    tuplestore_putvalues(tstore, tdesc, vals, nulls);
}

static void
ivf_recover_one_sync(Oid idxoid, Oid state_relid, Oid pk_oid,
                     Tuplestorestate *tstore, TupleDesc tdesc)
{
    Relation idxrel; bool is_hv = false;
    RelFileNumber row_relnum = InvalidRelFileNumber, cur_relnum;
    Oid heapoid;
    char row_status[32], *qname;
    bool found;
    enum IvfAuditOutcome outcome;
    IvfAuditCounts cnt;

    idxrel = try_relation_open(idxoid, AccessShareLock);
    if (!idxrel) return;
    if (RELATION_IS_OTHER_TEMP(idxrel) || idxrel->rd_rel->relkind != RELKIND_INDEX ||
        idxrel->rd_rel->relam != b_ivf_am || !idxrel->rd_index->indisvalid ||
        idxrel->rd_index->indnkeyatts < 1 || !ivf_cos_is_cosine_opfamily(idxrel->rd_opfamily[0], &is_hv)) {
        relation_close(idxrel, AccessShareLock);
        return;
    }

    cur_relnum = idxrel->rd_locator.relNumber;
    heapoid = idxrel->rd_index->indrelid;
    qname = ivf_cos_rel_qname(idxrel);
    found = ivf_cos_state_table_read(state_relid, pk_oid, idxoid,
                                     &row_relnum, row_status, sizeof(row_status),
                                     NULL, NULL, NULL);
    if (found && row_relnum == cur_relnum && strcmp(row_status, "clean") == 0) {
        cuvs_ivfflat_cosine_mark_clean(idxrel);
        relation_close(idxrel, AccessShareLock);
        ivf_recover_emit_row(tstore, tdesc, idxoid, qname, "already_clean",
                             "recorded clean at current relfilenode");
        pfree(qname);
        return;
    }

    outcome = ivf_cos_scan_entry_pages_seq(idxrel, is_hv, true, 1, 0, NULL, &cnt);
    if (outcome == IVF_AUDIT_UNREADABLE) {
        relation_close(idxrel, AccessShareLock);
        ivf_recover_emit_row(tstore, tdesc, idxoid, qname, "skipped",
                             "unrecognized IVFFlat metapage format; left unverified (excluded)");
        pfree(qname);
        return;
    }
    if (outcome == IVF_AUDIT_CLEAN) {
        char detail[96];
        cuvs_ivfflat_cosine_mark_clean(idxrel);
        relation_close(idxrel, AccessShareLock);
        snprintf(detail, sizeof(detail), "audited %lld entry pages clean", (long long) cnt.pages);
        ivf_recover_emit_row(tstore, tdesc, idxoid, qname, "audited_clean", detail);
        pfree(qname);
        return;
    }

    /* Release AccessShareLock before acquiring ShareLock(heap) -> AccessExclusiveLock(index). */
    relation_close(idxrel, AccessShareLock);
    LockRelationOid(heapoid, ShareLock);
    LockRelationOid(idxoid, AccessExclusiveLock);
    idxrel = try_relation_open(idxoid, NoLock);
    if (!idxrel || idxrel->rd_rel->relkind != RELKIND_INDEX || idxrel->rd_index->indrelid != heapoid) {
        if (idxrel) relation_close(idxrel, NoLock);
        ivf_recover_emit_row(tstore, tdesc, idxoid, qname, "skipped", "index dropped before rebuild");
        pfree(qname);
        return;
    }
    {
        char *sql_cmd;
        int spi_rc;
        MemoryContext caller_cxt = CurrentMemoryContext;

        pfree(qname);
        qname = ivf_cos_rel_qname(idxrel);
        sql_cmd = psprintf("REINDEX INDEX %s", qname);
        relation_close(idxrel, NoLock);

        if (SPI_connect() != SPI_OK_CONNECT)
            ereport(ERROR, (errmsg("pg_cuvs_recover_ivfflat_cosine: SPI_connect failed")));
        spi_rc = SPI_execute(sql_cmd, false, 0);
        SPI_finish();
        MemoryContextSwitchTo(caller_cxt);
        pfree(sql_cmd);
        if (spi_rc != SPI_OK_UTILITY)
            ereport(ERROR, (errmsg("pg_cuvs_recover_ivfflat_cosine: REINDEX INDEX %s failed (rc=%d)", qname, spi_rc)));

        idxrel = try_relation_open(idxoid, NoLock);
        if (idxrel) {
            cuvs_ivfflat_cosine_mark_clean(idxrel);
            relation_close(idxrel, NoLock);
        }
        ivf_recover_emit_row(tstore, tdesc, idxoid, qname, "rebuilt",
                             "rebuilt via REINDEX INDEX and recorded clean");
        pfree(qname);
    }
}

/* Manual synchronous audit & rebuild SRF (works with or without background worker). */
Datum
pg_cuvs_recover_ivfflat_cosine(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    Oid state_relid, pk_oid;

    InitMaterializedSRF(fcinfo, 0);
    if (RecoveryInProgress())
        ereport(ERROR, (errcode(ERRCODE_READ_ONLY_SQL_TRANSACTION),
                        errmsg("cannot recover IVFFlat cosine indexes during recovery")));
    ivf_cos_refresh_opclass_cache();
    if (!OidIsValid(b_ivf_am)) return (Datum) 0;
    if (ivf_cos_state_table_oids(&state_relid, &pk_oid) != IVF_EXT_READY)
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("pg_cuvs extension SQL version must be updated first"),
                        errhint("Run ALTER EXTENSION pg_cuvs UPDATE;")));

    if (!PG_ARGISNULL(0)) {
        Oid idxoid = PG_GETARG_OID(0);
        Relation idxrel = relation_open(idxoid, AccessShareLock);
        bool is_hv;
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
        if (idxrel->rd_rel->relam != b_ivf_am || idxrel->rd_index->indnkeyatts < 1 ||
            !ivf_cos_is_cosine_opfamily(idxrel->rd_opfamily[0], &is_hv)) {
            relation_close(idxrel, AccessShareLock);
            ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                            errmsg("pg_cuvs_recover_ivfflat_cosine: index must use ivfflat vector_cosine_ops or halfvec_cosine_ops")));
        }
        relation_close(idxrel, AccessShareLock);
        ivf_recover_one_sync(idxoid, state_relid, pk_oid, rsinfo->setResult, rsinfo->setDesc);
        return (Datum) 0;
    }

    if (!superuser())
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                        errmsg("must be superuser to run pg_cuvs_recover_ivfflat_cosine() across all indexes")));

    {
        Relation pg_idx = table_open(IndexRelationId, AccessShareLock);
        SysScanDesc scan = systable_beginscan(pg_idx, InvalidOid, false, NULL, 0, NULL);
        HeapTuple tup;
        List *targets = NIL;
        ListCell *lc;

        while (HeapTupleIsValid(tup = systable_getnext(scan))) {
            Form_pg_index ix = (Form_pg_index) GETSTRUCT(tup);
            Relation idxrel; bool is_hv;
            if (!ix->indisvalid || ix->indnkeyatts < 1) continue;
            if (!(idxrel = try_relation_open(ix->indexrelid, AccessShareLock))) continue;
            if (!RELATION_IS_OTHER_TEMP(idxrel) && idxrel->rd_rel->relkind == RELKIND_INDEX &&
                idxrel->rd_rel->relam == b_ivf_am && idxrel->rd_index->indnkeyatts >= 1 &&
                ivf_cos_is_cosine_opfamily(idxrel->rd_opfamily[0], &is_hv))
                targets = lappend_oid(targets, ix->indexrelid);
            relation_close(idxrel, AccessShareLock);
        }
        systable_endscan(scan);
        table_close(pg_idx, AccessShareLock);

        foreach(lc, targets)
            ivf_recover_one_sync(lfirst_oid(lc), state_relid, pk_oid, rsinfo->setResult, rsinfo->setDesc);
        list_free(targets);
    }
    return (Datum) 0;
}

static void ivf_cos_assign_guc(bool newval, void *extra)
{ (void) extra; if (newval != cuvs_ivfflat_cosine_auto_recover) ResetPlanCache(); }

static void ivf_cos_shmem_request(void)
{
    if (prev_ivf_shmem_request) prev_ivf_shmem_request();
    RequestAddinShmemSpace(MAXALIGN(sizeof(IvfCosShmem)));
    RequestNamedLWLockTranche("pg_cuvs_ivf_cos", 1);
}

static void ivf_cos_shmem_startup(void)
{
    bool found;
    if (prev_ivf_shmem_startup) prev_ivf_shmem_startup();
    LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);
    g_ivf_shm = ShmemInitStruct("pg_cuvs_ivf_cos_recover", sizeof(IvfCosShmem), &found);
    g_ivf_lock = &(GetNamedLWLockTranche("pg_cuvs_ivf_cos"))->lock;
    if (!found) {
        memset(g_ivf_shm, 0, sizeof(*g_ivf_shm));
        for (int i = 0; i < IVF_COS_HASH_BUCKETS; i++)
            g_ivf_shm->buckets[i] = IVF_HASH_EMPTY;
        pg_atomic_init_u64(&g_ivf_shm->generation, 1);
        pg_atomic_init_u64(&g_ivf_shm->overflow_drops, 0);
    }
    LWLockRelease(AddinShmemInitLock);
}

void
cuvs_ivfflat_cosine_recover_init(void)
{
    DefineCustomBoolVariable(
        "cuvs.ivfflat_cosine_auto_recover",
        "Automatically exclude and recover unverified or pre-fix unnormalized IVFFlat cosine indexes.",
        "When on (default, requires shared_preload_libraries = 'pg_cuvs'), excludes "
        "unverified or contaminated cosine IVFFlat indexes from query plans for exact "
        "sequential scans until audited clean or rebuilt.",
        &cuvs_ivfflat_cosine_auto_recover, true, PGC_SUSET, 0, NULL, ivf_cos_assign_guc, NULL);
#ifdef CUVS_TEST_HOOKS
    DefineCustomBoolVariable("cuvs.test_ivfflat_skip_cosine_norm",
        "Test-only hook: skip cosine normalization in pg_cuvs_build_ivfflat.",
        NULL, &cuvs_test_ivfflat_skip_cosine_norm, false, PGC_SUSET, 0, NULL, NULL, NULL);
    DefineCustomBoolVariable("cuvs.test_ivfflat_hook_inject_error",
        "Test-only hook: inject an error inside the planner hook cold path.",
        NULL, &cuvs_test_ivfflat_hook_inject_error, false, PGC_SUSET, 0, NULL, NULL, NULL);
    DefineCustomBoolVariable("cuvs.test_ivfflat_post_hook_inject_error",
        "Test-only hook: inject an error inside the post-DDL state recording hook.",
        NULL, &cuvs_test_ivfflat_post_hook_inject_error, false, PGC_SUSET, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("cuvs.test_ivfflat_fake_meta_version",
        "Test-only hook: override IVFFlat metapage version seen by audit scanner (0 = real).",
        NULL, &cuvs_test_ivfflat_fake_meta_version, 0, 0, 999, PGC_SUSET, 0, NULL, NULL, NULL);
    DefineCustomBoolVariable("cuvs.test_ivfflat_worker_fail_after_ccnew",
        "Test-only hook: simulate failure in background recovery worker.",
        NULL, &cuvs_test_ivfflat_worker_fail_after_ccnew, false, PGC_SUSET, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("cuvs.test_ivfflat_recover_retry_ms",
        "Test-only hook: override retry backoff in milliseconds (0 = production schedule).",
        NULL, &cuvs_test_ivfflat_recover_retry_ms, 0, 0, 600000, PGC_SUSET, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("cuvs.test_ivfflat_recover_lease_ms",
        "Test-only hook: override worker liveness lease in milliseconds (0 = production 60s).",
        NULL, &cuvs_test_ivfflat_recover_lease_ms, 0, 0, 600000, PGC_SUSET, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("cuvs.test_ivfflat_recover_long_retry_ms",
        "Test-only hook: override post-exhaustion long retry backoff in milliseconds (0 = 1 hour).",
        NULL, &cuvs_test_ivfflat_recover_long_retry_ms, 0, 0, 3600000, PGC_SUSET, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("cuvs.test_ivfflat_audit_delay_ms",
        "Test-only hook: interruptible delay before each background audit batch in milliseconds (0 = none).",
        NULL, &cuvs_test_ivfflat_audit_delay_ms, 0, 0, 60000, PGC_SIGHUP, 0, NULL, NULL, NULL);
#endif
    cuvs_ivfflat_cosine_worker_init_gucs();
    CacheRegisterRelcacheCallback(ivf_cos_relcache_inval, 0);
    CacheRegisterSyscacheCallback(RELNAMENSP, ivf_cos_relnamensp_inval, 0);
    RegisterXactCallback(ivf_cos_xact_callback, NULL);
    RegisterSubXactCallback(ivf_cos_subxact_callback, NULL);
    if (process_shared_preload_libraries_in_progress) {
        prev_ivf_shmem_request = shmem_request_hook; shmem_request_hook = ivf_cos_shmem_request;
        prev_ivf_shmem_startup = shmem_startup_hook; shmem_startup_hook = ivf_cos_shmem_startup;
    }
#if PG_VERSION_NUM >= 190000
    prev_ivf_rel_hook = build_simple_rel_hook; build_simple_rel_hook = ivf_cos_rel_hook;
#else
    prev_ivf_rel_hook = get_relation_info_hook; get_relation_info_hook = ivf_cos_rel_hook;
#endif
}
