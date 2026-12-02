/* Row-level security decisions shared by the GPU result paths (see cuvs_rls.h). */
#include "postgres.h"
#include "access/genam.h"
#include "access/htup_details.h"
#include "access/table.h"
#include "access/tableam.h"
#include "catalog/index.h"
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

/* Does the key of this index run a function (an expression or a predicate)? Read from the pg_index row. A plain column index evaluates
 * nothing: its key is the column of the heap tuple. */
bool
cuvs_rls_index_has_user_code(Relation index)
{
    return !heap_attisnull(index->rd_indextuple, Anum_pg_index_indexprs, NULL) ||
           !heap_attisnull(index->rd_indextuple, Anum_pg_index_indpred, NULL);
}

/* The expressions and the predicate of an index are the table owner's functions. A call that does not carry them in a query of its own does not
 * evaluate them, with the rights of the caller or any other: the vectors the index stores answer (cuvs_rls_exact_from_daemon), and where they
 * cannot, the call ends here with an error that says so. */
void
cuvs_rls_refuse_user_code(Relation index)
{
    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("pg_cuvs: index \"%s\" has an expression or a predicate, and the vectors it stores cannot answer this call now",
                    RelationGetRelationName(index)),
             errdetail("The call names no expression of its own, so the expressions and the predicate of the index are not evaluated for it. "
                       "The stored vectors cannot answer for the rows this role may see when a row was added to the graph after the build, "
                       "when there is no usable .vectors file, or when the index is sharded."),
             errhint("REINDEX the index so that its stored vectors are usable, or query the table with ORDER BY <index expression> <-> <vector> "
                     "LIMIT k, which evaluates the expression with the caller's rights.")));
}

#define CUVS_RLS_VECTOR_BATCH 1024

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
    IndexInfo      *ii;
    EState         *estate = CreateExecutorState();
    ExprContext    *econtext = GetPerTupleExprContext(estate);
    TupleTableSlot *slot = table_slot_create(heap, NULL);
    Snapshot        snap = GetActiveSnapshot();     /* the one a read-only SPI query uses: the statement's */
    ItemPointerData *tids = (ItemPointerData *) palloc(CUVS_RLS_VECTOR_BATCH * sizeof(ItemPointerData));

    /* an expression or a predicate would be the owner's function: not evaluated for this call (see rls_refuse_user_code) */
    if (cuvs_rls_index_has_user_code(index))
        cuvs_rls_refuse_user_code(index);
    ii = BuildIndexInfo(index);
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

        /* the vector of each row: the column of the row version this statement sees */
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
            FormIndexDatum(ii, slot, estate, values, isnull);
            if (isnull[0])
                continue;
            fn(arg, cuvs_tid_encode(ItemPointerGetBlockNumber(&tids[i]), ItemPointerGetOffsetNumber(&tids[i])), values[0]);
        }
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
