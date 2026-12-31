/*
 * ivfflat_export.c — Export GPU-trained IVF-Flat clusters into a real
 * pgvector IVFFlat index (D-07a / WBS 2.1).
 *
 * Writes pgvector's on-disk IVFFlat format (IVFFLAT_VERSION = 1,
 * IVFFLAT_MAGIC_NUMBER = 0x14FF1A7, IVFFLAT_PAGE_ID = 0xFF84) directly via
 * ReadBuffer(P_NEW) + MarkBufferDirty + log_newpage_buffer, following the
 * same page-publishing pattern as src/hnsw_export.c.
 *
 * Supported formats and opclasses (verified against pgvector 0.7/0.8/1.0):
 *   - vector  : vector_l2_ops, vector_ip_ops, vector_cosine_ops (dim <= 2000)
 *   - halfvec : halfvec_l2_ops, halfvec_ip_ops, halfvec_cosine_ops (dim <= 4000)
 *   - bit     : bit_hamming_ops (column or expression e.g. binary_quantize(v)::bit(D))
 *
 * Any unverified pgvector version, opclass, or page-fit violation is refused
 * before writing pages.
 */
#include "ivfflat_export.h"
#include "cuvs_pg_compat.h"
#include "cuvs_ipc.h"
#include "cuvs_util.h"

#include "access/genam.h"
#include "access/heapam.h"
#include "access/htup_details.h"
#include "access/itup.h"
#include "access/reloptions.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "access/xloginsert.h"
#include "catalog/index.h"
#include "catalog/namespace.h"
#include "catalog/pg_am.h"
#include "catalog/pg_extension.h"
#include "catalog/pg_opclass.h"
#include "catalog/pg_type.h"
#include "catalog/storage.h"
#include "commands/defrem.h"
#include "commands/extension.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/execnodes.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/parsenodes.h"
#include "optimizer/optimizer.h"
#include "parser/analyze.h"
#include "parser/parse_collate.h"
#include "parser/parse_expr.h"
#include "parser/parse_node.h"
#include "parser/parse_relation.h"
#include "parser/parser.h"
#include "storage/bufmgr.h"
#include "storage/bufpage.h"
#include "storage/smgr.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/varbit.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* External GUC defined in src/pg_cuvs.c */
extern char *cuvs_socket_path;

/* ---- pgvector IVFFlat on-disk binary constants (pgvector src/ivfflat.h) ---- */
#define PGV_IVFFLAT_VERSION       1u
#define PGV_IVFFLAT_MAGIC_NUMBER  0x14FF1A7u
#define PGV_IVFFLAT_PAGE_ID       0xFF84u
#define PGV_IVFFLAT_MIN_LISTS     1
#define PGV_IVFFLAT_MAX_LISTS     32768
#define PGV_IVFFLAT_VECTOR_MAX_DIM  2000
#define PGV_IVFFLAT_HALFVEC_MAX_DIM 4000
#define PGV_IVFFLAT_BIT_MAX_DIM     64000

typedef struct PgvIvfflatMetaPageData
{
    uint32 magicNumber;
    uint32 version;
    uint16 dimensions;
    uint16 lists;
} PgvIvfflatMetaPageData;

typedef struct PgvIvfflatPageOpaqueData
{
    BlockNumber nextblkno;
    uint16      unused;
    uint16      page_id;
} PgvIvfflatPageOpaqueData;

/* First 8 bytes of IvfflatListData; varlena center follows immediately at offset 8. */
typedef struct PgvIvfflatListHeader
{
    BlockNumber startPage;
    BlockNumber insertPage;
} PgvIvfflatListHeader;

typedef struct PgvVector
{
    int32  vl_len_;
    int16  dim;
    int16  unused;
    float  x[FLEXIBLE_ARRAY_MEMBER];
} PgvVector;

typedef struct PgvHalfVector
{
    int32   vl_len_;
    int16   dim;
    int16   unused;
    uint16  x[FLEXIBLE_ARRAY_MEMBER];
} PgvHalfVector;

typedef struct IvfListLoc
{
    BlockNumber blkno;
    OffsetNumber offno;
} IvfListLoc;

typedef enum IvfFormatKind
{
    IVF_FMT_VECTOR = 0,
    IVF_FMT_HALFVEC = 1,
    IVF_FMT_BIT = 2
} IvfFormatKind;

typedef struct IvfOpclassSpec
{
    const char   *name;
    IvfFormatKind fmt;
    uint32_t      metric;
    int           max_dim;
    bool          normalize;
} IvfOpclassSpec;

static const IvfOpclassSpec k_supported_opclasses[] = {
    { "vector_l2_ops",      IVF_FMT_VECTOR,  CUVS_METRIC_L2,     PGV_IVFFLAT_VECTOR_MAX_DIM,  false },
    { "vector_ip_ops",      IVF_FMT_VECTOR,  CUVS_METRIC_IP,     PGV_IVFFLAT_VECTOR_MAX_DIM,  false },
    { "vector_cosine_ops",  IVF_FMT_VECTOR,  CUVS_METRIC_COSINE, PGV_IVFFLAT_VECTOR_MAX_DIM,  true  },
    { "halfvec_l2_ops",     IVF_FMT_HALFVEC, CUVS_METRIC_L2,     PGV_IVFFLAT_HALFVEC_MAX_DIM, false },
    { "halfvec_ip_ops",     IVF_FMT_HALFVEC, CUVS_METRIC_IP,     PGV_IVFFLAT_HALFVEC_MAX_DIM, false },
    { "halfvec_cosine_ops", IVF_FMT_HALFVEC, CUVS_METRIC_COSINE, PGV_IVFFLAT_HALFVEC_MAX_DIM, true  },
    { "bit_hamming_ops",    IVF_FMT_BIT,     CUVS_METRIC_L2,     PGV_IVFFLAT_BIT_MAX_DIM,     false },
};

/* ---- Portable IEEE 754 binary16 <-> float32 helpers ---- */

static float
ivf_half_to_float(uint16 h)
{
    uint32 sign = ((uint32) (h & 0x8000u)) << 16;
    uint32 exp  = (h >> 10) & 0x1Fu;
    uint32 mant = h & 0x03FFu;
    uint32 bits;

    if (exp == 0)
    {
        if (mant == 0)
        {
            bits = sign;
        }
        else
        {
            exp = 127 - 14;
            while ((mant & 0x0400u) == 0)
            {
                mant <<= 1;
                exp--;
            }
            mant &= 0x03FFu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    }
    else if (exp == 31)
    {
        bits = sign | 0x7F800000u | (mant << 13);
    }
    else
    {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

static uint16
ivf_float_to_half(float f)
{
    uint32 bits;
    memcpy(&bits, &f, sizeof(bits));
    uint32 sign = (bits >> 16) & 0x8000u;
    int    exp  = (int) ((bits >> 23) & 0xFFu) - 127 + 15;
    uint32 mant = bits & 0x007FFFFFu;

    if (exp <= 0)
    {
        if (exp < -10)
            return (uint16) sign;
        mant = (mant | 0x00800000u) >> (1 - exp);
        return (uint16) (sign | ((mant + 0x00001000u) >> 13));
    }
    if (exp >= 31)
    {
        if (exp == (255 - 127 + 15) && mant != 0)
            return (uint16) (sign | 0x7E00u | (mant >> 13));
        return (uint16) (sign | 0x7C00u);
    }
    uint32 h = sign | ((uint32) exp << 10) | ((mant + 0x00001000u) >> 13);
    return (uint16) h;
}

/* ---- pgvector extension version & opclass verification ---- */

static bool
ivf_pgvector_version_supported(const char *version)
{
    int major = -1;
    int minor = -1;

    return version && sscanf(version, "%d.%d", &major, &minor) == 2 &&
        ((major == 0 && (minor == 7 || minor == 8)) ||
         (major == 1 && minor == 0));
}

static void
ivf_check_pgvector_version(void)
{
    Oid ext_oid = get_extension_oid("vector", true);
    if (!OidIsValid(ext_oid))
        ereport(ERROR,
                (errcode(ERRCODE_UNDEFINED_OBJECT),
                 errmsg("pg_cuvs_build_ivfflat: pgvector extension \"vector\" is not installed")));

    HeapTuple ext_tup = SearchSysCache1(EXTENSIONOID, ObjectIdGetDatum(ext_oid));
    if (!HeapTupleIsValid(ext_tup))
        ereport(ERROR,
                (errcode(ERRCODE_UNDEFINED_OBJECT),
                 errmsg("pg_cuvs_build_ivfflat: pgvector extension \"vector\" is not installed")));

    bool isnull = false;
    Datum vdatum = SysCacheGetAttr(EXTENSIONOID, ext_tup,
                                   Anum_pg_extension_extversion, &isnull);
    if (isnull)
    {
        ReleaseSysCache(ext_tup);
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_cuvs_build_ivfflat: cannot verify installed pgvector version")));
    }
    char *ver = TextDatumGetCString(vdatum);
    ReleaseSysCache(ext_tup);

    if (!ivf_pgvector_version_supported(ver))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_cuvs_build_ivfflat: unsupported pgvector version \"%s\"", ver),
                 errdetail("Verified IVFFlat on-disk compatibility covers pgvector 0.7.x, 0.8.x, and 1.0.x (IVFFLAT_VERSION = 1)."),
                 errhint("Install a verified pgvector 0.7.x, 0.8.x, or 1.0.x release.")));
    pfree(ver);
}

static const IvfOpclassSpec *
ivf_lookup_opclass_spec(const char *opclass_name)
{
    for (size_t i = 0; i < sizeof(k_supported_opclasses) / sizeof(k_supported_opclasses[0]); i++)
    {
        if (strcmp(opclass_name, k_supported_opclasses[i].name) == 0)
            return &k_supported_opclasses[i];
    }
    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("pg_cuvs_build_ivfflat: unsupported operator class \"%s\"", opclass_name),
             errdetail("Supported operator classes are vector_l2_ops, vector_ip_ops, vector_cosine_ops, "
                       "halfvec_l2_ops, halfvec_ip_ops, halfvec_cosine_ops, and bit_hamming_ops.")));
    return NULL;
}

static Oid
ivf_resolve_opclass_oid(Oid am_oid, const char *opclass_name)
{
    List *names = list_make1(makeString(pstrdup(opclass_name)));
    Oid   oid = get_opclass_oid(am_oid, names, true);
    if (!OidIsValid(oid))
        ereport(ERROR,
                (errcode(ERRCODE_UNDEFINED_OBJECT),
                 errmsg("pg_cuvs_build_ivfflat: operator class \"%s\" does not exist for access method \"ivfflat\"",
                        opclass_name)));
    return oid;
}

/* ---- Heap scan corpus collection ---- */

typedef struct IvfRowEntry
{
    ItemPointerData tid;
    Datum           datum; /* detoasted copy in scan_cxt */
} IvfRowEntry;

typedef struct IvfScanState
{
    const IvfOpclassSpec *spec;
    MemoryContext         scan_cxt;
    int                   dim;
    int64_t               n_rows;
    int64_t               cap;
    IvfRowEntry          *rows;
    float                *vecs; /* [n_rows * dim] float32 */
} IvfScanState;

static void
ivf_scan_grow(IvfScanState *st, int dim)
{
    int64_t new_cap = (st->cap == 0) ? 256 : st->cap * 2;
    if (st->rows == NULL)
    {
        st->rows = MemoryContextAlloc(st->scan_cxt, (size_t) new_cap * sizeof(IvfRowEntry));
        st->vecs = MemoryContextAllocHuge(st->scan_cxt, (size_t) new_cap * (size_t) dim * sizeof(float));
    }
    else
    {
        st->rows = repalloc(st->rows, (size_t) new_cap * sizeof(IvfRowEntry));
        st->vecs = repalloc_huge(st->vecs, (size_t) new_cap * (size_t) dim * sizeof(float));
    }
    st->cap = new_cap;
}

static Datum ivf_make_center_datum(IvfFormatKind fmt, const float *ctr, int dim, Size *out_size);

static void
ivf_scan_callback(Relation index, ItemPointer tid, Datum *values, bool *isnull,
                  bool tupleIsAlive, void *state)
{
    IvfScanState *st = (IvfScanState *) state;
    (void) index;

    if (!tupleIsAlive || isnull[0])
        return;

    MemoryContext old = MemoryContextSwitchTo(st->scan_cxt);
    struct varlena *detoasted = PG_DETOAST_DATUM_COPY(values[0]);
    int d = 0;

    if (st->spec->fmt == IVF_FMT_VECTOR)
    {
        PgvVector *v = (PgvVector *) detoasted;
        d = (int) v->dim;
    }
    else if (st->spec->fmt == IVF_FMT_HALFVEC)
    {
        PgvHalfVector *hv = (PgvHalfVector *) detoasted;
        d = (int) hv->dim;
    }
    else
    {
        VarBit *vb = (VarBit *) detoasted;
        d = (int) VARBITLEN(vb);
    }

    if (d <= 0 || d > st->spec->max_dim)
        ereport(ERROR,
                (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                 errmsg("pg_cuvs_build_ivfflat: vector dimension %d out of supported range 1..%d",
                        d, st->spec->max_dim)));
    if (st->dim == 0)
        st->dim = d;
    else if (st->dim != d)
        ereport(ERROR,
                (errcode(ERRCODE_DATA_EXCEPTION),
                 errmsg("pg_cuvs_build_ivfflat: mixed vector dimensions (%d vs %d)", st->dim, d)));

    if (st->n_rows == st->cap)
        ivf_scan_grow(st, st->dim);

    float *dst = st->vecs + (size_t) st->n_rows * (size_t) st->dim;
    if (st->spec->fmt == IVF_FMT_VECTOR)
    {
        PgvVector *v = (PgvVector *) detoasted;
        memcpy(dst, v->x, (size_t) d * sizeof(float));
    }
    else if (st->spec->fmt == IVF_FMT_HALFVEC)
    {
        PgvHalfVector *hv = (PgvHalfVector *) detoasted;
        for (int j = 0; j < d; j++)
            dst[j] = ivf_half_to_float(hv->x[j]);
    }
    else
    {
        VarBit *vb = (VarBit *) detoasted;
        const uint8 *bits = VARBITS(vb);
        for (int j = 0; j < d; j++)
            dst[j] = ((bits[j >> 3] & (0x80u >> (j & 7))) != 0) ? 1.0f : 0.0f;
    }

    if (st->spec->normalize)
    {
        double n2 = 0.0;
        for (int j = 0; j < d; j++)
            n2 += (double) dst[j] * (double) dst[j];
        /* Match pgvector ivfbuild.c / ivfutils.c (l2_normalize / halfvec_l2_normalize):
         * skip zero-norm vectors (norm <= 0) and store L2-normalized vectors in
         * entry tuples because ivfflat cosine scans rank stored tuples with
         * *_negative_inner_product. Divide each element by double norm (matching
         * pgvector's ax[i] / norm) rather than multiplying by (float)(1.0 / norm),
         * which overflows to +Inf for denormal-scale norms below ~2.9e-39. Free
         * the detoasted copy first so scan_cxt holds at most two copies per row
         * (st->vecs plus the normalized datum) and never leaks on zero-norm rows. */
        pfree(detoasted);
        {
            double norm = sqrt(n2);
            Size   nsz = 0;
            if (!(norm > 0.0))
            {
                MemoryContextSwitchTo(old);
                return;
            }
            for (int j = 0; j < d; j++)
                dst[j] = (float) ((double) dst[j] / norm);
            st->rows[st->n_rows].tid = *tid;
            st->rows[st->n_rows].datum = ivf_make_center_datum(st->spec->fmt, dst, d, &nsz);
        }
    }
    else
    {
        st->rows[st->n_rows].tid = *tid;
        st->rows[st->n_rows].datum = PointerGetDatum(detoasted);
    }
    st->n_rows++;
    MemoryContextSwitchTo(old);
}

/* ---- Build center varlena datum for a given format ---- */

static Datum
ivf_make_center_datum(IvfFormatKind fmt, const float *ctr, int dim, Size *out_size)
{
    if (fmt == IVF_FMT_VECTOR)
    {
        Size sz = offsetof(PgvVector, x) + (size_t) dim * sizeof(float);
        PgvVector *v = (PgvVector *) palloc0(sz);
        SET_VARSIZE(v, sz);
        v->dim = (int16) dim;
        memcpy(v->x, ctr, (size_t) dim * sizeof(float));
        *out_size = sz;
        return PointerGetDatum(v);
    }
    if (fmt == IVF_FMT_HALFVEC)
    {
        Size sz = offsetof(PgvHalfVector, x) + (size_t) dim * sizeof(uint16);
        PgvHalfVector *hv = (PgvHalfVector *) palloc0(sz);
        SET_VARSIZE(hv, sz);
        hv->dim = (int16) dim;
        for (int j = 0; j < dim; j++)
            hv->x[j] = ivf_float_to_half(ctr[j]);
        *out_size = sz;
        return PointerGetDatum(hv);
    }
    /* IVF_FMT_BIT: VarBit (MSB-first packing matching PostgreSQL varbit) */
    Size sz = VARBITTOTALLEN(dim);
    VarBit *vb = (VarBit *) palloc0(sz);
    SET_VARSIZE(vb, sz);
    VARBITLEN(vb) = dim;
    uint8 *bits = VARBITS(vb);
    for (int j = 0; j < dim; j++)
    {
        if (ctr[j] > 0.5f)
            bits[j >> 3] |= (uint8) (0x80u >> (j & 7));
    }
    *out_size = sz;
    return PointerGetDatum(vb);
}

/* ---- Page publishing helpers (ReadBuffer + MarkBufferDirty + log_newpage_buffer) ---- */

static Buffer
ivf_new_page(Relation index, Page *page_out)
{
    Buffer buf = ReadBuffer(index, P_NEW);
    LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
    Page page = BufferGetPage(buf);
    PageInit(page, BLCKSZ, sizeof(PgvIvfflatPageOpaqueData));
    PgvIvfflatPageOpaqueData *opaque = (PgvIvfflatPageOpaqueData *) PageGetSpecialPointer(page);
    opaque->nextblkno = InvalidBlockNumber;
    opaque->unused = 0;
    opaque->page_id = PGV_IVFFLAT_PAGE_ID;
    *page_out = page;
    return buf;
}

static void
ivf_commit_page(Relation index, Buffer buf, bool use_wal)
{
    START_CRIT_SECTION();
    MarkBufferDirty(buf);
    if (use_wal)
        log_newpage_buffer(buf, true);
    END_CRIT_SECTION();
    UnlockReleaseBuffer(buf);
}

/* ---- Expression parsing helper for expression indexes (e.g. binary_quantize(v)::bit(768)) ---- */

static bool
ivf_expr_var_walker(Node *node, void *context)
{
    if (node == NULL)
        return false;
    if (IsA(node, Var))
    {
        Var *var = (Var *) node;
        if (var->varno != 1 || var->varlevelsup != 0)
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_COLUMN_REFERENCE),
                     errmsg("pg_cuvs_build_ivfflat: index expression may only reference columns of the target table")));
        if (var->varattno <= 0)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("index creation on system columns is not supported")));
        return false;
    }
    return expression_tree_walker(node, ivf_expr_var_walker, context);
}

static Node *
ivf_parse_index_expr(Relation heap_rel, const char *expr_text)
{
    const char *nsp = get_namespace_name(RelationGetNamespace(heap_rel));
    const char *rel = RelationGetRelationName(heap_rel);
    StringInfoData sql;
    initStringInfo(&sql);
    appendStringInfo(&sql, "CREATE INDEX _pg_cuvs_ivf_expr ON %s.%s ((%s))",
                     quote_identifier(nsp), quote_identifier(rel), expr_text);

    List *parsetree_list = raw_parser(sql.data, RAW_PARSE_DEFAULT);
    if (list_length(parsetree_list) != 1)
        ereport(ERROR,
                (errcode(ERRCODE_SYNTAX_ERROR),
                 errmsg("pg_cuvs_build_ivfflat: invalid index expression \"%s\"", expr_text)));

    RawStmt *raw = linitial_node(RawStmt, parsetree_list);
    if (!IsA(raw->stmt, IndexStmt))
        ereport(ERROR,
                (errcode(ERRCODE_SYNTAX_ERROR),
                 errmsg("pg_cuvs_build_ivfflat: invalid index expression \"%s\"", expr_text)));

    IndexStmt *istmt = (IndexStmt *) raw->stmt;
    if (list_length(istmt->indexParams) != 1 || istmt->whereClause != NULL)
        ereport(ERROR,
                (errcode(ERRCODE_SYNTAX_ERROR),
                 errmsg("pg_cuvs_build_ivfflat: invalid index expression \"%s\"", expr_text)));

    IndexElem *ielem = linitial_node(IndexElem, istmt->indexParams);
    if (ielem->expr == NULL)
        ereport(ERROR,
                (errcode(ERRCODE_SYNTAX_ERROR),
                 errmsg("pg_cuvs_build_ivfflat: invalid index expression \"%s\"", expr_text)));

    ParseState *pstate = make_parsestate(NULL);
    pstate->p_sourcetext = sql.data;
    ParseNamespaceItem *nsitem = addRangeTableEntryForRelation(pstate, heap_rel,
                                                               AccessShareLock,
                                                               NULL, false, true);
    addNSItemToQuery(pstate, nsitem, false, true, true);

    /* Transform using PostgreSQL's own EXPR_KIND_INDEX_EXPRESSION rules
     * (automatically rejects subqueries, aggregates, window functions, SRFs). */
    Node *expr = transformExpr(pstate, ielem->expr, EXPR_KIND_INDEX_EXPRESSION);
    assign_expr_collations(pstate, expr);
    free_parsestate(pstate);
    pfree(sql.data);

    /* Match PostgreSQL ComputeIndexAttrs: reject system columns and require
     * immutability via contain_mutable_functions_after_planning only. */
    ivf_expr_var_walker(expr, NULL);
    if (contain_mutable_functions_after_planning((Expr *) expr))
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
                 errmsg("functions in index expression must be marked IMMUTABLE")));

    return (Node *) copyObject(expr);
}

/* ---- Main SQL entry point ---- */

PG_FUNCTION_INFO_V1(pg_cuvs_build_ivfflat);

/*
 * pg_cuvs_build_ivfflat(
 *     table_oid     regclass,
 *     col_or_expr   text,
 *     index_name    text,
 *     lists         int4 DEFAULT 100,
 *     opclass       text DEFAULT 'vector_l2_ops'
 * ) RETURNS oid
 */
Datum
pg_cuvs_build_ivfflat(PG_FUNCTION_ARGS)
{
    Oid         heap_oid    = PG_GETARG_OID(0);
    char       *col_or_expr = text_to_cstring(PG_GETARG_TEXT_PP(1));
    char       *index_name  = text_to_cstring(PG_GETARG_TEXT_PP(2));
    int         lists       = PG_GETARG_INT32(3);
    char       *opclass_str = text_to_cstring(PG_GETARG_TEXT_PP(4));

    if (lists < PGV_IVFFLAT_MIN_LISTS || lists > PGV_IVFFLAT_MAX_LISTS)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_cuvs_build_ivfflat: lists must be between %d and %d (got %d)",
                        PGV_IVFFLAT_MIN_LISTS, PGV_IVFFLAT_MAX_LISTS, lists)));

    if (!object_ownercheck(RelationRelationId, heap_oid, GetUserId()))
        aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_TABLE, get_rel_name(heap_oid));

    ivf_check_pgvector_version();
    const IvfOpclassSpec *spec = ivf_lookup_opclass_spec(opclass_str);
    Oid ivfflat_am = get_am_oid("ivfflat", false);
    Oid opclass_oid = ivf_resolve_opclass_oid(ivfflat_am, spec->name);

    Relation heap_rel = table_open(heap_oid, ShareLock);
    Oid      nsp_oid  = RelationGetNamespace(heap_rel);

    /* Build IndexInfo for either plain column or expression index. */
    IndexInfo *indexInfo = makeNode(IndexInfo);
    indexInfo->ii_NumIndexAttrs = 1;
    indexInfo->ii_NumIndexKeyAttrs = 1;
    indexInfo->ii_Unique = false;
    indexInfo->ii_NullsNotDistinct = false;
    indexInfo->ii_ReadyForInserts = true;
    indexInfo->ii_Concurrent = false;

    AttrNumber attnum = get_attnum(heap_oid, col_or_expr);
    Oid key_type = InvalidOid;
    int32 key_typmod = -1;
    Oid key_collation = InvalidOid;
    List *col_names = list_make1(makeString(pstrdup(col_or_expr)));

    if (attnum < 0)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("index creation on system columns is not supported")));

    if (attnum != InvalidAttrNumber)
    {
        Form_pg_attribute attr = TupleDescAttr(RelationGetDescr(heap_rel), attnum - 1);
        if (attr->attisdropped)
            ereport(ERROR,
                    (errcode(ERRCODE_UNDEFINED_COLUMN),
                     errmsg("pg_cuvs_build_ivfflat: column \"%s\" is dropped", col_or_expr)));
        indexInfo->ii_IndexAttrNumbers[0] = attnum;
        key_type = attr->atttypid;
        key_typmod = attr->atttypmod;
        key_collation = attr->attcollation;
    }
    else
    {
        Node *expr = ivf_parse_index_expr(heap_rel, col_or_expr);
        indexInfo->ii_IndexAttrNumbers[0] = 0;
        indexInfo->ii_Expressions = list_make1(expr);
        indexInfo->ii_ExpressionsState = NIL;
        key_type = exprType(expr);
        key_typmod = exprTypmod(expr);
        key_collation = exprCollation(expr);
        col_names = list_make1(makeString(pstrdup("expr")));
    }

    /* Verify key type matches the requested opclass input type before writing anything. */
    HeapTuple opctup = SearchSysCache1(CLAOID, ObjectIdGetDatum(opclass_oid));
    if (!HeapTupleIsValid(opctup))
        elog(ERROR, "cache lookup failed for opclass %u", opclass_oid);
    Oid opc_intype = ((Form_pg_opclass) GETSTRUCT(opctup))->opcintype;
    ReleaseSysCache(opctup);
    if (key_type != opc_intype)
        ereport(ERROR,
                (errcode(ERRCODE_DATATYPE_MISMATCH),
                 errmsg("pg_cuvs_build_ivfflat: operator class \"%s\" does not accept key type %s",
                        spec->name, format_type_be(key_type))));

    /* Build pgvector ivfflat reloptions Datum: WITH (lists = <lists>). */
    List *opt_list = list_make1(makeDefElem("lists", (Node *) makeInteger(lists), -1));
    Datum reloptions = transformRelOptions((Datum) 0, opt_list, NULL, NULL, true, false);
    Oid   collations[1] = { key_collation };
    Oid   opclasses[1]  = { opclass_oid };
    int16 coloptions[1] = { 0 };

    /* Create empty pgvector ivfflat index catalog entry (rolled back on any error). */
    Oid tablespace = heap_rel->rd_rel->reltablespace;
    if (!OidIsValid(tablespace))
        tablespace = MyDatabaseTableSpace;

    Oid index_oid = index_create(heap_rel,
                                 index_name,
                                 InvalidOid,
                                 InvalidOid,
                                 InvalidOid,
                                 InvalidRelFileNumber,
                                 indexInfo,
                                 col_names,
                                 ivfflat_am,
                                 tablespace,
                                 collations,
                                 opclasses,
#if PG_VERSION_NUM >= 170000
                                 NULL,
#endif
                                 coloptions,
#if PG_VERSION_NUM >= 170000
                                 NULL,
#endif
                                 reloptions,
                                 INDEX_CREATE_SKIP_BUILD,
                                 0,
                                 true,
                                 false,
                                 NULL);
    CommandCounterIncrement();

    Relation index_rel = index_open(index_oid, AccessExclusiveLock);
    bool     use_wal   = RelationNeedsWAL(index_rel);

    /* Scan heap once to collect live non-null rows and GPU float32 corpus. */
    MemoryContext scan_cxt = AllocSetContextCreate(CurrentMemoryContext,
                                                   "ivfflat_export_scan",
                                                   ALLOCSET_DEFAULT_SIZES);
    IvfScanState st;
    memset(&st, 0, sizeof(st));
    st.spec = spec;
    st.scan_cxt = scan_cxt;

    table_index_build_scan(heap_rel, index_rel, indexInfo, true, false,
                           ivf_scan_callback, &st, NULL);

    int dim = st.dim;
    if (dim == 0 && key_typmod > 0)
        dim = key_typmod;
    if (st.n_rows > 0 && dim <= 0)
        ereport(ERROR,
                (errcode(ERRCODE_DATA_EXCEPTION),
                 errmsg("pg_cuvs_build_ivfflat: unable to determine vector dimension")));

    /* Validate page-fit before writing any pages. */
    Size max_page_space = BLCKSZ - SizeOfPageHeaderData - MAXALIGN(sizeof(PgvIvfflatPageOpaqueData)) - sizeof(ItemIdData);
    if (dim > 0)
    {
        Size sample_center_sz = 0;
        if (spec->fmt == IVF_FMT_VECTOR)
            sample_center_sz = offsetof(PgvVector, x) + (size_t) dim * sizeof(float);
        else if (spec->fmt == IVF_FMT_HALFVEC)
            sample_center_sz = offsetof(PgvHalfVector, x) + (size_t) dim * sizeof(uint16);
        else
            sample_center_sz = VARBITTOTALLEN(dim);
        Size list_sz = MAXALIGN(sizeof(PgvIvfflatListHeader) + sample_center_sz);
        if (list_sz > max_page_space)
            ereport(ERROR,
                    (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                     errmsg("pg_cuvs_build_ivfflat: list entry size %zu exceeds page capacity %zu",
                            list_sz, max_page_space)));
    }

    int effective_lists = (st.n_rows == 0)
                              ? ((dim > 0) ? lists : 0)
                              : (lists > st.n_rows ? (int) st.n_rows : lists);
    float    *centers = NULL;
    uint32_t *labels  = NULL;

    if (st.n_rows == 0 && effective_lists > 0)
    {
        /* Empty typed table: pgvector expects list pages starting at Block 1
         * with zero-filled centers and one entry page per list so later
         * INSERTs succeed without reindexing. */
        centers = MemoryContextAllocZero(scan_cxt, (size_t) effective_lists * (size_t) dim * sizeof(float));
    }
    else if (st.n_rows > 0)
    {
        if (!cuvs_socket_path || cuvs_socket_path[0] == '\0')
            ereport(ERROR,
                    (errcode(ERRCODE_CONNECTION_FAILURE),
                     errmsg("pg_cuvs_build_ivfflat: cuvs.socket_path is not configured")));

        centers = MemoryContextAllocHuge(scan_cxt, (size_t) effective_lists * (size_t) dim * sizeof(float));
        labels  = MemoryContextAllocHuge(scan_cxt, (size_t) st.n_rows * sizeof(uint32_t));

        int rc = cuvs_ipc_train_ivfflat(cuvs_socket_path,
                                        st.vecs, st.n_rows, dim,
                                        spec->metric, (uint32_t) effective_lists,
                                        (spec->fmt == IVF_FMT_BIT) ? 1 : 0,
                                        centers, labels);
        if (rc == CUVS_STATUS_UNAVAILABLE)
            ereport(ERROR,
                    (errcode(ERRCODE_CONNECTION_FAILURE),
                     errmsg("pg_cuvs_build_ivfflat: GPU daemon unavailable")));
        if (rc != CUVS_STATUS_OK)
            ereport(ERROR,
                    (errcode(ERRCODE_INTERNAL_ERROR),
                     errmsg("pg_cuvs_build_ivfflat: daemon IVF-Flat training failed (status %d: %s)",
                            rc, cuvs_status_str(rc)),
                     errdetail("pg_cuvs_server: %s", cuvs_ipc_last_error())));
    }

    /* Truncate any pre-existing blocks before writing Block 0..N. */
    if (smgrnblocks(RelationGetSmgr(index_rel), MAIN_FORKNUM) > 0)
        RelationTruncate(index_rel, 0);

    /* 1. Block 0: Metapage */
    {
        Page   page;
        Buffer buf = ivf_new_page(index_rel, &page);
        PgvIvfflatMetaPageData *metap = (PgvIvfflatMetaPageData *) PageGetContents(page);
        metap->magicNumber = PGV_IVFFLAT_MAGIC_NUMBER;
        metap->version     = PGV_IVFFLAT_VERSION;
        metap->dimensions  = (uint16) dim;
        metap->lists       = (uint16) effective_lists;
        ((PageHeader) page)->pd_lower =
            (uint16) (((char *) metap + sizeof(PgvIvfflatMetaPageData)) - (char *) page);
        ivf_commit_page(index_rel, buf, use_wal);
    }

    if (effective_lists > 0)
    {
        /* 2. Block 1..L: List pages */
        IvfListLoc *locs = MemoryContextAlloc(scan_cxt, (size_t) effective_lists * sizeof(IvfListLoc));
        Page   page = NULL;
        Buffer buf  = ivf_new_page(index_rel, &page);

        for (int i = 0; i < effective_lists; i++)
        {
            Size  csz = 0;
            Datum cdatum = ivf_make_center_datum(spec->fmt,
                                                 centers + (size_t) i * (size_t) dim,
                                                 dim, &csz);
            Size  list_sz = MAXALIGN(sizeof(PgvIvfflatListHeader) + csz);
            char *item = palloc0(list_sz);
            PgvIvfflatListHeader *lh = (PgvIvfflatListHeader *) item;
            lh->startPage  = InvalidBlockNumber;
            lh->insertPage = InvalidBlockNumber;
            memcpy(item + sizeof(PgvIvfflatListHeader), DatumGetPointer(cdatum), csz);

            if (PageGetFreeSpace(page) < list_sz)
            {
                Page   next_page;
                Buffer next_buf = ivf_new_page(index_rel, &next_page);
                PgvIvfflatPageOpaqueData *opq = (PgvIvfflatPageOpaqueData *) PageGetSpecialPointer(page);
                opq->nextblkno = BufferGetBlockNumber(next_buf);
                ivf_commit_page(index_rel, buf, use_wal);
                buf = next_buf;
                page = next_page;
            }

            OffsetNumber offno = cuvs_pg_page_add_item(page, item, list_sz,
                                                       InvalidOffsetNumber, false, false);
            if (offno == InvalidOffsetNumber)
                elog(ERROR, "pg_cuvs_build_ivfflat: failed to add list item %d", i);
            locs[i].blkno = BufferGetBlockNumber(buf);
            locs[i].offno = offno;
            pfree(item);
            pfree(DatumGetPointer(cdatum));
        }
        ivf_commit_page(index_rel, buf, use_wal);

        /* 3. Counting-sort row indices by list id for 1-pass entry page writing. */
        int64_t *list_counts = MemoryContextAllocZero(scan_cxt, (size_t) effective_lists * sizeof(int64_t));
        int64_t *list_offs   = MemoryContextAlloc(scan_cxt, (size_t) (effective_lists + 1) * sizeof(int64_t));
        int64_t *order       = (st.n_rows > 0)
                                   ? MemoryContextAllocHuge(scan_cxt, (size_t) st.n_rows * sizeof(int64_t))
                                   : NULL;

        for (int64_t r = 0; r < st.n_rows; r++)
        {
            uint32_t l = labels[r];
            if (l >= (uint32_t) effective_lists)
                l = 0;
            list_counts[l]++;
        }
        list_offs[0] = 0;
        for (int i = 0; i < effective_lists; i++)
            list_offs[i + 1] = list_offs[i] + list_counts[i];
        int64_t *cursor = MemoryContextAlloc(scan_cxt, (size_t) effective_lists * sizeof(int64_t));
        memcpy(cursor, list_offs, (size_t) effective_lists * sizeof(int64_t));
        for (int64_t r = 0; r < st.n_rows; r++)
        {
            uint32_t l = labels[r];
            if (l >= (uint32_t) effective_lists)
                l = 0;
            order[cursor[l]++] = r;
        }

        /* 4. Entry pages: every list gets at least one entry page (matching pgvector ivfbuild.c). */
        TupleDesc    itupdesc = RelationGetDescr(index_rel);
        BlockNumber *start_pages  = MemoryContextAlloc(scan_cxt, (size_t) effective_lists * sizeof(BlockNumber));
        BlockNumber *insert_pages = MemoryContextAlloc(scan_cxt, (size_t) effective_lists * sizeof(BlockNumber));

        for (int i = 0; i < effective_lists; i++)
        {
            CHECK_FOR_INTERRUPTS();
            Page   epage;
            Buffer ebuf = ivf_new_page(index_rel, &epage);
            start_pages[i] = BufferGetBlockNumber(ebuf);

            for (int64_t p = list_offs[i]; p < list_offs[i + 1]; p++)
            {
                int64_t row = order[p];
                Datum   vals[1] = { st.rows[row].datum };
                bool    nulls[1] = { false };
                IndexTuple itup = index_form_tuple(itupdesc, vals, nulls);
                itup->t_tid = st.rows[row].tid;
                Size itemsz = MAXALIGN(IndexTupleSize(itup));

                if (PageGetFreeSpace(epage) < itemsz)
                {
                    Page   next_epage;
                    Buffer next_ebuf = ivf_new_page(index_rel, &next_epage);
                    PgvIvfflatPageOpaqueData *opq = (PgvIvfflatPageOpaqueData *) PageGetSpecialPointer(epage);
                    opq->nextblkno = BufferGetBlockNumber(next_ebuf);
                    ivf_commit_page(index_rel, ebuf, use_wal);
                    ebuf = next_ebuf;
                    epage = next_epage;
                }

                if (cuvs_pg_page_add_item(epage, itup, itemsz, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
                    elog(ERROR, "pg_cuvs_build_ivfflat: failed to add entry tuple");
                pfree(itup);
            }

            insert_pages[i] = BufferGetBlockNumber(ebuf);
            ivf_commit_page(index_rel, ebuf, use_wal);
        }

        /* 5. Patch startPage / insertPage on the list pages (grouped by block). */
        int i = 0;
        while (i < effective_lists)
        {
            BlockNumber blk = locs[i].blkno;
            Buffer lbuf = ReadBuffer(index_rel, blk);
            LockBuffer(lbuf, BUFFER_LOCK_EXCLUSIVE);
            Page lpage = BufferGetPage(lbuf);
            while (i < effective_lists && locs[i].blkno == blk)
            {
                PgvIvfflatListHeader *lh =
                    (PgvIvfflatListHeader *) PageGetItem(lpage, PageGetItemId(lpage, locs[i].offno));
                lh->startPage  = start_pages[i];
                lh->insertPage = insert_pages[i];
                i++;
            }
            ivf_commit_page(index_rel, lbuf, use_wal);
        }
    }
    else
    {
        /* Untyped empty table (dim == 0): emit empty Block 1 list page. */
        Page   page;
        Buffer buf = ivf_new_page(index_rel, &page);
        ivf_commit_page(index_rel, buf, use_wal);
    }

    MemoryContextDelete(scan_cxt);
    CacheInvalidateRelcache(index_rel);
    /* Retain ShareLock on heap_rel and AccessExclusiveLock on index_rel until
     * transaction commit/abort, matching PostgreSQL DefineIndex, so concurrent
     * writers cannot slip rows into the heap before the new index becomes
     * visible in the catalog. */
    index_close(index_rel, NoLock);
    table_close(heap_rel, NoLock);
    CommandCounterIncrement();

    (void) nsp_oid;
    PG_RETURN_OID(index_oid);
}
