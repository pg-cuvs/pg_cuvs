/* Row-level security decisions shared by the GPU result paths (see cuvs_rls.h). */
#include "postgres.h"
#include "access/genam.h"
#include "access/htup_details.h"
#include "access/skey.h"
#include "access/table.h"
#include "access/tableam.h"
#include "catalog/index.h"
#include "catalog/namespace.h"
#include "catalog/pg_class.h"
#include "catalog/pg_index.h"
#include "catalog/pg_type.h"
#include "executor/executor.h"
#include "executor/spi.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/parsenodes.h"
#include "nodes/readfuncs.h"
#include "optimizer/optimizer.h"
#include "storage/itemptr.h"
#include "fmgr.h"
#include "utils/array.h"
#include "utils/fmgroids.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rls.h"
#include "utils/guc.h"
#include "utils/ruleutils.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "cuvs_util.h"
#include "cuvs_rls.h"

bool
cuvs_rls_applies_to_caller(Oid table_oid)
{
    /* noError = false: row_security = off for a role the policy applies to raises 42501. */
    return check_enable_rls(table_oid, InvalidOid, false) == RLS_ENABLED;
}

bool
cuvs_rls_plan_protected(const RangeTblEntry *rte)
{
    if (rte->securityQuals != NIL)
        return true;
    /* The security quals are the precise sign; the second test is a net for a plan whose
     * security quals were not attached to this entry. Anything it cannot rule out stays out. */
    return rte->rtekind == RTE_RELATION &&
           check_enable_rls(rte->relid, InvalidOid, true) == RLS_ENABLED;
}

static int
cuvs_rls_key_cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *) a;
    uint64_t y = *(const uint64_t *) b;

    return (x > y) - (x < y);
}

/* Run a query that returns one ctid column as the calling role, under the snapshot of the
 * statement that called the function (read_only = true takes the active snapshot as it is, so
 * the answer is the one the rest of the statement sees), and return the encoded TIDs sorted.
 * The rows are read through a cursor in chunks, so the only memory that grows with the
 * result is the 8-byte key array, which cannot be longer than the keys asked about. */
static uint64_t *
cuvs_rls_spi_keys(const char *sql, int nargs, Oid *types, Datum *values, int64 *n_out)
{
    MemoryContext outer = CurrentMemoryContext;
    int64         cap = 1024;
    int64         n = 0;
    uint64_t     *keys = (uint64_t *) MemoryContextAllocHuge(outer, (Size) cap * sizeof(uint64_t));
    Portal        portal;

    if (SPI_connect() != SPI_OK_CONNECT)
        elog(ERROR, "cuvs_rls: SPI_connect failed");
    portal = SPI_cursor_open_with_args(NULL, sql, nargs, types, values, NULL, true, 0);
    for (;;)
    {
        SPI_cursor_fetch(portal, true, 8192);
        if (SPI_processed == 0)
            break;
        for (uint64 i = 0; i < SPI_processed; i++)
        {
            bool        isnull;
            Datum       d = SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull);
            ItemPointer ip;

            if (isnull)
                continue;
            if (n == cap)
            {
                cap *= 2;
                keys = (uint64_t *) repalloc_huge(keys, (Size) cap * sizeof(uint64_t));
            }
            ip = DatumGetItemPointer(d);
            keys[n++] = cuvs_tid_encode(ItemPointerGetBlockNumber(ip), ItemPointerGetOffsetNumber(ip));
        }
        SPI_freetuptable(SPI_tuptable);
        CHECK_FOR_INTERRUPTS();
    }
    SPI_cursor_close(portal);
    SPI_finish();
    qsort(keys, (size_t) n, sizeof(uint64_t), cuvs_rls_key_cmp);
    *n_out = n;
    return keys;
}

static char *
cuvs_rls_table_name(Oid heap_oid)
{
    char *nsp = get_namespace_name(get_rel_namespace(heap_oid));
    char *rel = get_rel_name(heap_oid);

    if (nsp == NULL || rel == NULL)
        ereport(ERROR, (errcode(ERRCODE_UNDEFINED_TABLE),
                        errmsg("relation with OID %u does not exist", heap_oid)));
    return quote_qualified_identifier(nsp, rel);
}

/* The keys (block << 16 | offset) as a tid[] datum. */
static Datum
cuvs_rls_tid_array(const uint64_t *keys, int64 n)
{
    Datum           *elems = (Datum *) palloc((Size) n * sizeof(Datum));
    ItemPointerData *ips = (ItemPointerData *) palloc((Size) n * sizeof(ItemPointerData));
    ArrayType       *arr;

    for (int64 i = 0; i < n; i++)
    {
        uint32_t blk;
        uint16_t off;

        cuvs_tid_decode(keys[i], &blk, &off);
        ItemPointerSet(&ips[i], blk, off);
        elems[i] = PointerGetDatum(&ips[i]);
    }
    arr = construct_array(elems, (int) n, TIDOID, sizeof(ItemPointerData), false, TYPALIGN_SHORT);
    pfree(elems);
    pfree(ips);
    return PointerGetDatum(arr);
}

uint64_t *
cuvs_rls_visible_of(Oid heap_oid, const uint64_t *keys, int64 n, int64 *n_out)
{
    StringInfoData sql;
    Oid            types[1] = {TIDARRAYOID};
    Datum          values[1];
    uint64_t      *out;

    if (n <= 0)
    {
        *n_out = 0;
        return (uint64_t *) palloc(sizeof(uint64_t));
    }
    values[0] = cuvs_rls_tid_array(keys, n);
    initStringInfo(&sql);
    appendStringInfo(&sql, "SELECT ctid FROM ONLY %s WHERE ctid = ANY ($1)", cuvs_rls_table_name(heap_oid));
    out = cuvs_rls_spi_keys(sql.data, 1, types, values, n_out);
    pfree(sql.data);
    return out;
}

struct CuvsRlsScan
{
    Portal portal;
    bool   done;
};

int64
cuvs_rls_chunk_keys(void)
{
    return (int64) cuvs_rls_exact_chunk_keys;
}

CuvsRlsScan *
cuvs_rls_scan_begin(Oid heap_oid)
{
    CuvsRlsScan   *s = (CuvsRlsScan *) palloc0(sizeof(CuvsRlsScan));
    StringInfoData sql;

    initStringInfo(&sql);
    appendStringInfo(&sql, "SELECT ctid FROM ONLY %s", cuvs_rls_table_name(heap_oid));
    if (SPI_connect() != SPI_OK_CONNECT)
        elog(ERROR, "cuvs_rls: SPI_connect failed");
    s->portal = SPI_cursor_open_with_args(NULL, sql.data, 0, NULL, NULL, NULL, true, 0);
    pfree(sql.data);
    return s;
}

bool
cuvs_rls_scan_next(CuvsRlsScan *s, uint64_t *buf, int64 cap, int64 *n_out)
{
    int64 n = 0;

    while (n < cap && !s->done)
    {
        SPI_cursor_fetch(s->portal, true, (long) Min(8192, cap - n));
        if (SPI_processed == 0)
        {
            s->done = true;
            break;
        }
        for (uint64 i = 0; i < SPI_processed; i++)
        {
            bool        isnull;
            Datum       d = SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull);
            ItemPointer ip;

            if (isnull)
                continue;
            ip = DatumGetItemPointer(d);
            buf[n++] = cuvs_tid_encode(ItemPointerGetBlockNumber(ip), ItemPointerGetOffsetNumber(ip));
        }
        SPI_freetuptable(SPI_tuptable);
        CHECK_FOR_INTERRUPTS();
    }
    qsort(buf, (size_t) n, sizeof(uint64_t), cuvs_rls_key_cmp);
    *n_out = n;
    return n > 0;
}

void
cuvs_rls_scan_end(CuvsRlsScan *s)
{
    SPI_cursor_close(s->portal);
    SPI_finish();
    pfree(s);
}

bool
cuvs_rls_key_in(const uint64_t *sorted, int64 n, uint64_t key)
{
    return n > 0 && bsearch(&key, sorted, (size_t) n, sizeof(uint64_t), cuvs_rls_key_cmp) != NULL;
}

/* The expressions and the predicate of an index are functions of the table owner. The one name lookup the search_path of the owner's context
 * (pg_catalog, pg_temp) cannot keep away from the caller is the session's own temporary schema: PostgreSQL puts it first in every path that does
 * not name it (namespace.c, recomputeNamespacePath), and the lookup of a relation name (RelnameGetRelid) and of a type name
 * (TypenameGetTypidExtended) searches it, so a view or a domain the caller made there answers a name an owner's function uses without a schema, and
 * the functions it calls run as the owner. The lookup of a function, an operator, an operator class and family, a collation, a conversion, a
 * statistics object and the text search objects skips that schema. So the session's temporary schema is a hole exactly when it holds a relation or
 * a type; a session that has none, or has not made a temporary object at all, has nothing for a name to resolve to.
 * An index with an expression or a predicate evaluated while the session has either is refused, not evaluated. Both conditions are read from the
 * catalogs with the snapshot that sees the session's own changes of the current command too (SnapshotSelf), a superset of what a lookup sees. */
static bool
rls_temp_schema_has_row(Oid catalog, AttrNumber nsp_attno, Oid nsp)
{
    Relation    rel = table_open(catalog, AccessShareLock);
    ScanKeyData key;
    SysScanDesc scan;
    bool        found;

    ScanKeyInit(&key, nsp_attno, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(nsp));
    scan = systable_beginscan(rel, InvalidOid, false, SnapshotSelf, 1, &key);
    found = HeapTupleIsValid(systable_getnext(scan));
    systable_endscan(scan);
    table_close(rel, AccessShareLock);
    return found;
}

bool
cuvs_rls_session_has_temp_names(void)
{
    Oid     temp_ns, temp_toast_ns;

    GetTempNamespaceState(&temp_ns, &temp_toast_ns);
    if (!OidIsValid(temp_ns))
        return false;
    return rls_temp_schema_has_row(RelationRelationId, Anum_pg_class_relnamespace, temp_ns) ||
           rls_temp_schema_has_row(TypeRelationId, Anum_pg_type_typnamespace, temp_ns);
}

/* Does evaluating the key of this index run functions of the owner (an expression or a predicate)?  A plain column index evaluates nothing. Read
 * from the pg_index row, not from the relcache's trees: building those evaluates constants in the caller's session. */
bool
cuvs_rls_index_runs_owner_code(Relation index)
{
    return !heap_attisnull(index->rd_indextuple, Anum_pg_index_indexprs, NULL) ||
           !heap_attisnull(index->rd_indextuple, Anum_pg_index_indpred, NULL);
}

/* Called before every entry into the owner's context, once for each chunk of rows (the caller's own query that decides which rows it may see runs
 * between the chunks, and can make a temporary object). Ends the call with an error that names the cause and what to do. */
static void
rls_refuse_temp_names(Relation index)
{
    if (!cuvs_rls_index_runs_owner_code(index) || !cuvs_rls_session_has_temp_names())
        return;
    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("pg_cuvs: cannot search with index \"%s\" while this session has temporary relations or types",
                    RelationGetRelationName(index)),
             errdetail("The expressions or the predicate of the index are the table owner's functions and run with the owner's rights, and a name such a "
                       "function uses without a schema is looked up in this session's temporary schema first, where a temporary view or type of the "
                       "session could answer it."),
             errhint("Drop the temporary tables, views and types of this session, or run the search in a session that has none, or use an ordinary "
                     "ORDER BY query on the table, which evaluates the index expression with the caller's rights.")));
}

/* The key expression of the index, as the text pg_get_indexdef gives it (a column name, quoted when it
 * needs it, or an expression). */
/* The expressions and the predicate of an index are functions of the table owner. They are evaluated as the owner, in a security-restricted
 * operation, with a search_path that names no schema of the caller (pg_catalog, pg_temp: the value PostgreSQL 17 gives a maintenance operation) and
 * with changes of settings undone at the end; never with the privileges of the caller. A name an owner's function uses without a schema is
 * looked up in that path, so a function of the caller's schema of the same name is not what runs; a function that relies on such a name fails, as
 * an index build does from PostgreSQL 17 on. The settings the caller has made are otherwise in force, as they are for an index build.
 * (What the caller may see is decided by its own query, below, and by nothing here.) */
typedef struct RlsOwnerContext { Oid userid; int sec_context; int nest_level; } RlsOwnerContext;

static void
rls_owner_enter(Relation heap, RlsOwnerContext *c)
{
    GetUserIdAndSecContext(&c->userid, &c->sec_context);
    SetUserIdAndSecContext(heap->rd_rel->relowner, c->sec_context | SECURITY_RESTRICTED_OPERATION);
    c->nest_level = NewGUCNestLevel();
    (void) set_config_option("search_path", "pg_catalog, pg_temp", PGC_USERSET, PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);
}

static void
rls_owner_leave(const RlsOwnerContext *c)
{
    AtEOXact_GUC(false, c->nest_level);
    SetUserIdAndSecContext(c->userid, c->sec_context);
}

#define CUVS_RLS_VECTOR_BATCH 1024

/* The expressions and the predicate of the index, read from the catalog and made ready here, in the owner's context, and not taken from the
 * relcache. The relcache keeps them as the first session that opened the index made them, and a function of the owner's that is a plain SQL
 * function is inlined with the search_path of that session: a caller who planned a statement on the table with a path of its own would leave the
 * tree bound to its functions. */
static void
rls_fresh_index_trees(Relation index, IndexInfo *ii)
{
    HeapTuple   tup = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(RelationGetRelid(index)));
    Datum       d;
    bool        isnull;

    if (!HeapTupleIsValid(tup))
        elog(ERROR, "cache lookup failed for index %u", RelationGetRelid(index));
    if (ii->ii_Expressions != NIL)
    {
        d = SysCacheGetAttr(INDEXRELID, tup, Anum_pg_index_indexprs, &isnull);
        if (!isnull)
        {
            char       *str = TextDatumGetCString(d);
            List       *exprs = (List *) stringToNode(str);

            fix_opfuncids((Node *) exprs);
            exprs = (List *) eval_const_expressions(NULL, (Node *) exprs);
            fix_opfuncids((Node *) exprs);
            ii->ii_Expressions = exprs;
            ii->ii_ExpressionsState = NIL;
            pfree(str);
        }
    }
    if (ii->ii_Predicate != NIL)
    {
        d = SysCacheGetAttr(INDEXRELID, tup, Anum_pg_index_indpred, &isnull);
        if (!isnull)
        {
            char       *str = TextDatumGetCString(d);
            Node       *pred = (Node *) stringToNode(str);

            pred = eval_const_expressions(NULL, pred);
            ii->ii_Predicate = make_ands_implicit((Expr *) pred);
            fix_opfuncids((Node *) ii->ii_Predicate);
            ii->ii_PredicateState = NULL;
            pfree(str);
        }
    }
    ReleaseSysCache(tup);
}


void
cuvs_rls_foreach_vector(Oid heap_oid, Oid index_oid, const uint64_t *keys, int64 nkeys,
                        CuvsRlsVectorFn fn, void *arg)
{
    StringInfoData  sql;
    Portal          portal;
    Oid             keytypes[1] = {TIDARRAYOID};
    Datum           keyvalues[1];
    char           *name = cuvs_rls_table_name(heap_oid);
    Relation        heap = table_open(heap_oid, AccessShareLock);
    Relation        index = index_open(index_oid, AccessShareLock);
    IndexInfo      *ii = NULL;
    EState         *estate = CreateExecutorState();
    ExprContext    *econtext = GetPerTupleExprContext(estate);
    TupleTableSlot *slot = table_slot_create(heap, NULL);
    ExprState      *pred = NULL;
    Snapshot        snap = GetActiveSnapshot();     /* the one a read-only SPI query uses: the statement's */
    ItemPointerData *tids = (ItemPointerData *) palloc(CUVS_RLS_VECTOR_BATCH * sizeof(ItemPointerData));

    if (SPI_connect() != SPI_OK_CONNECT)
        elog(ERROR, "cuvs_rls: SPI_connect failed");
    /* Which rows the caller may see is the caller's own query: policies and privileges apply as for any statement of it. It returns the
     * TIDs only; no text of the index definition goes into it. */
    initStringInfo(&sql);
    appendStringInfo(&sql, "SELECT ctid FROM ONLY %s", name);
    if (keys != NULL)
        appendStringInfoString(&sql, " WHERE ctid = ANY ($1)");
    if (keys != NULL)
    {
        keyvalues[0] = cuvs_rls_tid_array(keys, nkeys > 0 ? nkeys : 0);
        portal = SPI_cursor_open_with_args(NULL, sql.data, 1, keytypes, keyvalues, NULL, true, 0);
    }
    else
        portal = SPI_cursor_open_with_args(NULL, sql.data, 0, NULL, NULL, NULL, true, 0);
    pfree(sql.data);
    for (;;)
    {
        RlsOwnerContext octx;
        uint64          n;

        SPI_cursor_fetch(portal, true, CUVS_RLS_VECTOR_BATCH);
        n = SPI_processed;
        if (n == 0)
            break;
        for (uint64 i = 0; i < n; i++)
        {
            bool        isnull;
            Datum       td = SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &isnull);

            if (isnull)
                ItemPointerSetInvalid(&tids[i]);
            else
                tids[i] = *DatumGetItemPointer(td);
        }
        SPI_freetuptable(SPI_tuptable);

        /* the vector of each row: the owner's expressions, on the version of the row this statement sees */
        rls_refuse_temp_names(index);
        rls_owner_enter(heap, &octx);
        if (ii == NULL)
        {
            /* in the owner's context, so that a name an owner's function uses without a schema is looked up in the owner's path */
            ii = BuildIndexInfo(index);
            rls_fresh_index_trees(index, ii);
            if (ii->ii_Predicate != NIL)
                pred = ExecPrepareQual(ii->ii_Predicate, estate);
        }
        for (uint64 i = 0; i < n; i++)
        {
            Datum       values[INDEX_MAX_KEYS];
            bool        isnull[INDEX_MAX_KEYS];

            if (!ItemPointerIsValid(&tids[i]))
                continue;
            ResetExprContext(econtext);
            if (!table_tuple_fetch_row_version(heap, &tids[i], snap, slot))
                continue;
            econtext->ecxt_scantuple = slot;
            if (pred != NULL && !ExecQual(pred, econtext))
                continue;
            FormIndexDatum(ii, slot, estate, values, isnull);
            if (isnull[0])
                continue;
            fn(arg, cuvs_tid_encode(ItemPointerGetBlockNumber(&tids[i]), ItemPointerGetOffsetNumber(&tids[i])), values[0]);
        }
        rls_owner_leave(&octx);
        CHECK_FOR_INTERRUPTS();
    }
    SPI_cursor_close(portal);
    SPI_finish();
    ExecDropSingleTupleTableSlot(slot);
    FreeExecutorState(estate);
    pfree(tids);
    index_close(index, AccessShareLock);
    table_close(heap, AccessShareLock);
}
