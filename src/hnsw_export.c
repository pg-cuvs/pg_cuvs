/*
 * hnsw_export.c — Phase 3I-2: import hnswlib binary sidecar into a pgvector
 * HNSW relation.
 *
 * The hnswlib binary format is described in the Phase 3I-2 design doc.
 * We parse it in pure C (no C++ / hnswlib headers) and write pgvector-
 * compatible pages using ReadBuffer(P_NEW) + MarkBufferDirty + log_newpage_buffer.
 * GenericXLogFinish was tried but the FULL_IMAGE copy-back was unreliable on
 * PG16 for direct-to-PageGetContents writes; the pgvector build path (direct
 * buffer write + log_newpage) is correct and crash-safe.
 *
 * WAL safety: every new page is logged via log_newpage_buffer(buf, true) before
 * UnlockReleaseBuffer.  Crash recovery replays the full-page images.
 *
 * pgvector version dependency: structs are pinned to pgvector 0.5.0+ layout
 * (HNSW_VERSION=1, stable since Aug 2023).  A pgvector major-version bump that
 * changes the on-disk format would require updating the PgvHnsw* structs and
 * the HNSW_VERSION / HNSW_MAGIC constants below.
 *
 * pgvector HNSW on-disk layout (all sizes in bytes, LE):
 *   Block 0: metapage (HnswMetaPageData + HnswPageOpaqueData)
 *   Data blocks: interleaved element tuples (type=1) and neighbor tuples (type=2).
 *     Source-less imports pack consecutive pairs, including variable levels;
 *     legacy import paths may retain one page per pair.
 *
 * We do NOT include pgvector's hnsw.h (not installed).  All structs are
 * defined locally matching the pgvector 0.8.x / 1.0.x binary layout.
 */

#include "postgres.h"
#include "cuvs_pg_compat.h"
#include <sys/mman.h>
#include <time.h>
#include "cuvs_connectivity.h"
#include "fmgr.h"
#include "access/generic_xlog.h"
#include "access/xlog.h"            /* log_newpage_buffer */
#include "access/genam.h"
#include "access/heapam.h"
#include "catalog/pg_attribute.h"  /* Form_pg_attribute, ATTNUM */
#include "catalog/pg_cast.h"
#include "catalog/pg_class.h"
#include "catalog/pg_index.h"      /* Anum_pg_index_indclass */
#include "catalog/pg_opclass.h"    /* Form_pg_opclass, CLAOID */
#include "utils/syscache.h"        /* SearchSysCache1/2, RELOID, ATTNUM, INDEXRELID, CLAOID */
#include "common/relpath.h"
#include "storage/bufmgr.h"
#include "storage/itemptr.h"
#include "storage/smgr.h"
#include "storage/lmgr.h"         /* CheckRelationLockedByMe */
#include "catalog/storage.h"       /* RelationTruncate */
#include "utils/rel.h"
#include "cuvs_cagra_pages.h"
#include "utils/relcache.h"
#include "utils/builtins.h"
#include "catalog/index.h"       /* index_create, INDEX_CREATE_SKIP_BUILD, BuildIndexInfo */
#if PG_VERSION_NUM >= 170000
#include "catalog/namespace.h"   /* get_relname_relid */
#endif
#if PG_VERSION_NUM >= 170000 && PG_VERSION_NUM < 180000
#include "utils/float.h"         /* get_float8_infinity */
#endif
#include "storage/lmgr.h"         /* LockRelationOid */
#include "catalog/pg_am.h"        /* AMOID, Form_pg_am */
#include "commands/defrem.h"     /* get_am_oid */
#include "commands/extension.h"  /* get_extension_oid */
#include "access/amapi.h"        /* IndexAmRoutine, makeNode(T_IndexAmRoutine) */
#include "access/reloptions.h"   /* relopt_kind, add_*_reloption, build_reloptions */
#include "utils/regproc.h"       /* regclassin */
#include "miscadmin.h"
#include "libpq/pqsignal.h"
#include "nodes/pg_list.h"       /* list_make1 */
#include "nodes/parsenodes.h"    /* DefElem */
#include "nodes/makefuncs.h"
#include "parser/parse_func.h"
#include "access/genam.h"        /* GetSysCacheOid3 */
#include "access/table.h"        /* table_open/table_close (pgvector version guard) */
#include "access/tableam.h"
#include "executor/executor.h"
#include "access/stratnum.h"     /* BTEqualStrategyNumber */
#include "catalog/pg_extension.h"/* ExtensionRelationId, Anum_pg_extension_* */
#include "utils/fmgroids.h"      /* F_OIDEQ */
#include "utils/acl.h"
#include "utils/lsyscache.h"     /* get_rel_name */
#include "utils/jsonb.h"
#include "funcapi.h"               /* get_call_result_type (layer counts) */
#include "utils/guc.h"
#include "utils/snapmgr.h"
#include "catalog/pg_type.h"     /* Form_pg_type (#162: vector/halfvec type detection) */
#include "commands/progress.h"
#include "utils/backend_progress.h"
#include "cuvs_hnsw_progress.h"

#include <math.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cuvs_ipc.h"
#include "cuvs_util.h"
#include "cuvs_hnsw_source.h"
#include "cuvs_hnsw_build.h"
#include "hnsw_export.h"
#include "cuvs_hnsw_scan.h"
#include "cuvs_cover_format.h"
#include "cuvs_cover_ledger.h"
#include "cuvs_cover_insert.h"
#include "cuvs_cover_recert.h"
#include "storage/buffile.h"
#include "storage/fd.h"
#include "access/htup_details.h" /* MaxHeapTuplesPerPage */
#include "access/tableam.h"      /* table_index_fetch_tuple (page source rows) */
#include "executor/executor.h"   /* CreateExecutorState, FormIndexDatum's EState */
#include "utils/snapmgr.h"       /* InitNonVacuumableSnapshot */

/* GUC declared in pg_cuvs.c — socket path for daemon IPC */
extern char *cuvs_socket_path;

/* #162: read-only accessor into pg_cuvs.c's local CuvsCagraOptions —
 * used by the pre-GPU dim-ceiling check below. */
extern int cuvs_cagra_reloption_graph_degree(Relation cagra_rel);
extern void cuvs_require_maintained_index(Relation index_rel, bool require_valid, const char *caller);
/* (pg_cuvs.c): the build identity of the source cagra index. */
extern bool cuvs_build_current_oid(Oid index_oid);
extern bool cuvs_build_current_strict_oid(Oid index_oid);   /* exports need the table's relfilenode too */
extern bool cuvs_index_sharded_oid(Oid index_oid);

/* pg_cuvs_hnsw builds from the graph of one CAGRA index; a sharded index has one graph per shard and the daemon
 * refuses to export it (status 3, reported as a bare "export failed"). Stop before the export with the reason. */
static void
hnsw_refuse_sharded_source(Oid cagra_oid)
{
    char *name;

    if (!cuvs_index_sharded_oid(cagra_oid))
        return;
    name = get_rel_name(cagra_oid);
    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("pg_cuvs_hnsw: source index \"%s\" is sharded", name ? name : "?"),
             errdetail("A pg_cuvs_hnsw index is built from the graph of one CAGRA index; a sharded index has one graph per shard."),
             errhint("Use a single-GPU CAGRA index as the source: SET cuvs.shard_count = 1; REINDEX INDEX %s;",
                     name ? quote_identifier(name) : "?")));
}
extern void cuvs_identity_oid(Oid index_oid);
extern CUVS_PG_NORETURN_PREFIX void cuvs_report_not_current(Oid index_oid) CUVS_PG_NORETURN_SUFFIX;

static uint32_t cagra_index_metric(Oid index_oid);

/* ----------------------------------------------------------------
 * pgvector HNSW on-disk constants (must match pgvector source)
 * ---------------------------------------------------------------- */
#define PGV_HNSW_MAGIC          0xA953A953u
#define PGV_HNSW_VERSION        1u
#define PGV_HNSW_PAGE_ID        0xFF90u
/* Heap builds default to M 32, which requests a graph degree of 64. */
#define CUVS_HNSW_DEFAULT_M     32

/* Byte size of the 13-field hnswlib binary header (fixed across versions):
 * 10 × size_t(8) + 2 × int(4) + 1 × double(8) = 96 bytes. */
#define HNSWLIB_HEADER_BYTES    96

/* Maximum heaptids stored inline in an element tuple */
#define PGV_HNSW_MAX_HEAPTIDS   10

/*
 * ItemPointerData: (BlockIdData blkhi:blklo, OffsetNumber).
 * BlockIdData is { uint16 bi_hi, uint16 bi_lo }.
 * We replicate the struct so we do not need to include heapam internals.
 */
typedef struct {
    uint16_t bi_hi;
    uint16_t bi_lo;
} PgvBlockId;

typedef struct {
    PgvBlockId  ip_blkid;
    uint16_t    ip_posid;
} PgvItemPointer;   /* 6 bytes */

/* ---- metapage (block 0) ---- */
typedef struct {
    uint32_t        magicNumber;
    uint32_t        version;
    uint32_t        dimensions;
    uint16_t        m;
    uint16_t        efConstruction;
    uint32_t        entryBlkno;
    uint16_t        entryOffno;
    int16_t         entryLevel;
    uint32_t        insertPage;
} PgvHnswMeta;      /* 28 bytes */

/* Reserve a metadata tail OUTSIDE the WAL free-space hole. pd_lower and the
 * historical policy/ACE receipt prefix remain unchanged for older readers. */
/* cuvs.hnsw_connectivity_check (defined and registered in pg_cuvs.c). When off
 * the adapters return a "disabled" record before any scratch allocation, input
 * mapping, interrupt poll or graph traversal, and report no NOTICE. */
extern bool cuvs_hnsw_connectivity_check;

static uint64_t
hnsw_work_mem_budget_bytes(void)
{
    if (maintenance_work_mem <= 0)
        return 0;
    return (uint64_t)maintenance_work_mem * 1024ULL;
}

static uint64_t hnsw_connectivity_reserved_bytes = 0;

/* Anonymous scratch respects maintenance_work_mem. Larger checks use a
 * preallocated, immediately unlinked file under the default PG temp directory.
 * File-backed pages can be reclaimed by the OS instead of requiring swap.
 * Reserve disk space before mmap writes, avoiding ENOSPC-induced SIGBUS. */
static void *
hnsw_connectivity_workspace_budget(size_t bytes, uint64_t reserved_bytes, bool *spilled)
{
    void *p;
    char path[MAXPGPATH], dir[MAXPGPATH];
    int fd, rc, save_errno;
    sigset_t save_sigmask;
    uint64_t budget = hnsw_work_mem_budget_bytes();
    *spilled=false;
    if(reserved_bytes <= budget && bytes <= budget - reserved_bytes) {
        p=malloc(bytes);
        if(p)return p;
    }
    /* This independent mapping is not charged by PostgreSQL VFD accounting.
     * Never bypass an explicitly finite temp_file_limit: report unavailable
     * instead. The ANN build itself continues under its existing policy. */
    if(temp_file_limit>=0)return NULL;
    if(DataDir) {
        if(snprintf(dir,sizeof(dir),"%s/base/pgsql_tmp",DataDir)>=(int)sizeof(dir))return NULL;
        if(mkdir(dir,0700) && errno!=EEXIST)return NULL;
    } else snprintf(dir,sizeof(dir),"/tmp"); /* standalone CPU fixture */
    if(snprintf(path,sizeof(path),"%s/conn203-XXXXXX",dir)>=(int)sizeof(path))return NULL;
    fd=mkstemp(path);
    if(fd<0)return NULL;
    unlink(path);
    /* As in dsm_impl_posix_resize, repeated SIGUSR1 must not keep restarting
     * this all-or-nothing reservation. Defer backend signals until allocation
     * finishes; SIGCONT can still require an EINTR retry. Do not run CFI here:
     * the raw fd is not yet protected by the caller's PG_FINALLY block. */
    if(IsUnderPostmaster)
        sigprocmask(SIG_SETMASK,&BlockSig,&save_sigmask);
    do { rc=posix_fallocate(fd,0,(off_t)bytes); } while(rc==EINTR);
    if(IsUnderPostmaster) {
        save_errno=errno;
        sigprocmask(SIG_SETMASK,&save_sigmask,NULL);
        errno=save_errno;
    }
    if(rc!=0){close(fd);errno=rc;return NULL;}
    p=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    close(fd);
    if(p==MAP_FAILED)return NULL;
    *spilled=true;
    return p;
}
static void *
hnsw_connectivity_workspace(size_t bytes, bool *spilled)
{
    return hnsw_connectivity_workspace_budget(bytes, hnsw_connectivity_reserved_bytes, spilled);
}
static void
hnsw_connectivity_workspace_free(void *p,size_t bytes,bool spilled)
{
    if(!p)return;
    if(spilled)munmap(p,bytes);else free(p);
}
static void
hnsw_store_connectivity(Page page, const CuvsConnectivity *c)
{
    PageHeader h=(PageHeader)page;
    Size at=h->pd_special-sizeof(*c);
    if (!c || h->pd_special<sizeof(*c) || h->pd_lower>at) return;
    memcpy((char*)page+at,c,sizeof(*c));
    h->pd_upper=at;
}

/* An index whose access method routine came from the NEW handler symbol carries a
 * cover descriptor above pd_upper; one from the old symbol is built exactly as before. The routine is the marker:
 * only the new one installs cuvs_cover_buildempty. */
static void cuvs_cover_buildempty(Relation indexRel);
StaticAssertDecl(sizeof(CuvsConnectivity) == CUVS_COVER_CONN_SIZE, "connectivity record is 64 bytes");

static bool
hnsw_cover_enabled(Relation rel)
{
    return rel->rd_indam != NULL && rel->rd_indam->ambuildempty == cuvs_cover_buildempty;
}

bool
cuvs_hnsw_index_is_cover(Relation rel)
{
    return hnsw_cover_enabled(rel);
}

/* The single place that finishes a metapage. `empty` is a build over zero rows: nothing can be
 * unreachable, so it starts CERTIFIED with an empty ledger at block 2. Every other build starts LOST(uncertified)
 * until a certification has run. For an old-symbol index this is hnsw_store_connectivity and nothing else. */
static void
hnsw_stage_metapage_tail(Relation rel, Page page, const CuvsConnectivity *c, bool empty)
{
    CuvsCoverDescriptor d;

    if (!hnsw_cover_enabled(rel))
    {
        hnsw_store_connectivity(page, c);
        return;
    }
    memset(&d, 0, sizeof(d));
    d.magic = CUVS_COVER_D_MAGIC;
    d.format_version = CUVS_COVER_FORMAT_VERSION;
    d.min_reader_version = 1;
    d.d_len = CUVS_COVER_D_SIZE;
    d.free_head = CUVS_COVER_INVALID_BLOCK;
    d.ledger_head = CUVS_COVER_INVALID_BLOCK;
    d.ledger_tail = CUVS_COVER_INVALID_BLOCK;
    if (empty)
    {
        d.state = CUVS_COVER_STATE_CERTIFIED;
        d.generation = 1;
        d.ledger_head = d.ledger_tail = 2;
        d.graph_nblocks_at_cert = 3;
    }
    else
    {
        d.state = CUVS_COVER_STATE_LOST;
        d.reason = CUVS_COVER_REASON_UNCERTIFIED;
    }
    cuvs_cover_descriptor_seal(&d);
    if (cuvs_cover_stage_tail((uint8_t *) page, (const uint8_t *) c, &d) != 0)
        ereport(ERROR, (errmsg("pg_cuvs: the metapage has no room for the cover descriptor")));
}

/* Fail closed: a pgvector metapage of a cover index is only written when it classifies as a descriptor state. */
static void
hnsw_cover_check_metapage(Relation rel, Page staged)
{
    CuvsCoverResult r;

    if (!hnsw_cover_enabled(rel) || cuvs_cover_get32((const uint8_t *) staged, CUVS_COVER_OFF_PGV_MAGIC) != CUVS_COVER_PGV_MAGIC)
        return;
    cuvs_cover_classify((const uint8_t *) staged, NULL, &r);
    if (!((r.cls == CUVS_COVER_CERTIFIED || r.cls == CUVS_COVER_LOST || r.cls == CUVS_COVER_OFF) && r.writable))
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED),
                        errmsg("pg_cuvs: refusing to publish a metapage without a cover descriptor")));
}
static CuvsConnectivity
hnsw_read_connectivity(Page page)
{
    CuvsConnectivity c={0};
    PageHeader h=(PageHeader)page;
    /* The record sits right below the special area. An index with a cover descriptor has pd_upper further down
     * (above the descriptor), so the position is special - 64, not pd_upper; a page whose pd_upper is the special
     * offset has no record. */
    if(h->pd_special<=BLCKSZ && h->pd_special>=sizeof(c) &&
       h->pd_upper<=h->pd_special-sizeof(c) && h->pd_lower<=h->pd_upper)
        memcpy(&c,(char*)page+h->pd_special-sizeof(c),sizeof(c));
    if(c.magic!=CUVS_CONNECTIVITY_MAGIC || c.version!=1 ||
       c.available>CUVS_CONNECTIVITY_DISABLED || c.spilled>1 ||
       c.unreachable>c.nodes || c.unreachable_l0>c.nodes ||
       c.wcc_all>c.nodes || c.wcc_l0>c.nodes ||
       (c.available==CUVS_CONNECTIVITY_DISABLED &&
        (c.spilled || c.nodes || c.unreachable || c.unreachable_l0 ||
         c.wcc_l0 || c.wcc_all || c.elapsed_us)))
        memset(&c,0,sizeof(c));
    return c;
}
static void
hnsw_append_connectivity(StringInfo json, const CuvsConnectivity *c)
{
    if(c->magic!=CUVS_CONNECTIVITY_MAGIC)
        appendStringInfoString(json,",\"connectivity\":{\"status\":\"not_recorded\",\"scope\":\"build_snapshot\"}");
    else if(c->available==CUVS_CONNECTIVITY_DISABLED)
        appendStringInfoString(json,",\"connectivity\":{\"status\":\"disabled\",\"scope\":\"build_snapshot\",\"setting\":\"cuvs.hnsw_connectivity_check\"}");
    else if(c->available!=CUVS_CONNECTIVITY_MEASURED)
        appendStringInfo(json,",\"connectivity\":{\"status\":\"unavailable\",\"scope\":\"build_snapshot\",\"nodes\":%llu,\"unreachable\":null}",(unsigned long long)c->nodes);
    else
        appendStringInfo(json,",\"connectivity\":{\"status\":\"measured\",\"scope\":\"build_snapshot\",\"nodes\":%llu,\"unreachable\":%llu,\"unreachable_l0\":%llu,\"wcc_all\":%llu,\"wcc_l0\":%llu,\"check_us\":%llu,\"spilled\":%s}",
            (unsigned long long)c->nodes,(unsigned long long)c->unreachable,
            (unsigned long long)c->unreachable_l0,(unsigned long long)c->wcc_all,
            (unsigned long long)c->wcc_l0,(unsigned long long)c->elapsed_us,c->spilled?"true":"false");
}
static void
hnsw_notice_connectivity(const CuvsConnectivity *c)
{
    if(c->available==CUVS_CONNECTIVITY_DISABLED)
        return; /* The check was not run; there is nothing to report. */
    if(c->available==CUVS_CONNECTIVITY_MEASURED)
        ereport(NOTICE,(errmsg("pg_cuvs: build connectivity: unreachable=%llu, L0 unreachable=%llu, WCC=%llu (L0=%llu), check_us=%llu",
            (unsigned long long)c->unreachable,(unsigned long long)c->unreachable_l0,
            (unsigned long long)c->wcc_all,(unsigned long long)c->wcc_l0,
            (unsigned long long)c->elapsed_us),
            errdetail("Structural possible-path check; it does not guarantee finite-ef recall. Search policy is unchanged.")));
    else
        ereport(NOTICE,(errmsg("pg_cuvs: build connectivity check unavailable; search policy is unchanged")));
}

/* Keep the pgvector prefix untouched. The shared bounded decoder consumes
 * only the stored receipt tail, never current GUCs or a guessed build route. */
static CuvsHnswPolicyReadStatus
hnsw_read_disk_policy(Page page, CuvsHnswPolicy *out)
{
    Size prefix = SizeOfPageHeaderData + sizeof(PgvHnswMeta);
    PageHeader header = (PageHeader)page;
    memset(out, 0, sizeof(*out));
    if (header->pd_lower < prefix) return CUVS_HNSW_POLICY_NOT_RECORDED;
    if (header->pd_lower > BLCKSZ || header->pd_lower > header->pd_upper)
        return CUVS_HNSW_POLICY_CORRUPT;
    return cuvs_hnsw_policy_read((const char *)page + prefix,
                                 header->pd_lower - prefix, out);
}

/* The ACE partition-builder readback after a recorded ACE receipt. */
static CuvsHnswPolicyReadStatus
hnsw_read_disk_ace(Page page, const CuvsHnswPolicy *policy, CuvsHnswAceReadback *out)
{
    Size at = SizeOfPageHeaderData + sizeof(PgvHnswMeta) + sizeof(*policy);
    PageHeader header = (PageHeader)page;
    memset(out, 0, sizeof(*out));
    if (header->pd_lower <= at) return CUVS_HNSW_POLICY_NOT_RECORDED;
    return cuvs_hnsw_ace_readback_read((const char *)page + at, header->pd_lower - at,
                                       policy, out);
}

/* ---- page opaque (special area, 8 bytes) ---- */
typedef struct {
    uint32_t    nextblkno;
    uint16_t    unused;
    uint16_t    page_id;
} PgvHnswPageOpaque;   /* 8 bytes */

static void
hnsw_init_disk_page(Page page)
{
    PgvHnswPageOpaque *opaque;

    PageInit(page, BLCKSZ, sizeof(PgvHnswPageOpaque));
    opaque = (PgvHnswPageOpaque *)PageGetSpecialPointer(page);
    opaque->nextblkno = InvalidBlockNumber;
    opaque->unused = 0;
    opaque->page_id = PGV_HNSW_PAGE_ID;
}

/* pgvector's vacuum walkers start at block 1 and follow nextblkno. */
static bool
hnsw_set_disk_page_chain(Page page, uint64_t data_blkno,
                         uint64_t data_page_count)
{
    PgvHnswPageOpaque *opaque;

    if (page == NULL || data_blkno == 0 || data_page_count == 0 ||
        data_page_count >= (uint64_t)InvalidBlockNumber ||
        data_blkno > data_page_count)
        return false;

    opaque = (PgvHnswPageOpaque *)PageGetSpecialPointer(page);
    if (opaque->page_id != PGV_HNSW_PAGE_ID)
        return false;

    opaque->nextblkno = data_blkno < data_page_count
        ? (BlockNumber)(data_blkno + 1)
        : InvalidBlockNumber;
    return true;
}

static bool
hnsw_init_metapage(Page page, uint32_t dim, uint16_t m, uint16_t ef_construction,
                   BlockNumber entry_blkno, OffsetNumber entry_offno,
                   int16_t entry_level, BlockNumber insert_page)
{
    PgvHnswMeta *metap;

    if (page == NULL || dim == 0 || dim > INT16_MAX || m == 0 ||
        ef_construction == 0 || insert_page == InvalidBlockNumber)
        return false;
    if (entry_blkno == InvalidBlockNumber)
    {
        if (entry_offno != InvalidOffsetNumber || entry_level != -1)
            return false;
    }
    else if (entry_offno == InvalidOffsetNumber || entry_level < 0)
        return false;

    hnsw_init_disk_page(page);
    metap = (PgvHnswMeta *)PageGetContents(page);
    memset(metap, 0, sizeof(*metap));
    metap->magicNumber = PGV_HNSW_MAGIC;
    metap->version = PGV_HNSW_VERSION;
    metap->dimensions = dim;
    metap->m = m;
    metap->efConstruction = ef_construction;
    metap->entryBlkno = entry_blkno;
    metap->entryOffno = entry_offno;
    metap->entryLevel = entry_level;
    metap->insertPage = insert_page;
    ((PageHeader)page)->pd_lower =
        (uint16_t)(((char *)metap + sizeof(PgvHnswMeta)) - (char *)page);
    return true;
}

static bool
hnsw_init_empty_pages(Page metapage, Page first_data_page, uint32_t dim,
                      uint16_t m, uint16_t ef_construction)
{
    if (metapage == NULL || first_data_page == NULL ||
        !hnsw_init_metapage(metapage, dim, m, ef_construction,
                            InvalidBlockNumber, InvalidOffsetNumber, -1, 1))
        return false;
    hnsw_init_disk_page(first_data_page);
    return true;
}

/*
 * Element tuple header (type = 1).
 * The varlena vector follows immediately after the fixed header.
 * Vector varlena layout: int32 vl_len_ | int16 dim | int16 unused | float x[dim]
 */
typedef struct {
    uint8_t         type;           /* 1 */
    uint8_t         level;
    uint8_t         deleted;        /* 0 */
    uint8_t         version;        /* 0 */
    PgvItemPointer  heaptids[PGV_HNSW_MAX_HEAPTIDS]; /* 60 bytes */
    PgvItemPointer  neighbortid;    /* 6 bytes — points to neighbor tuple */
    uint16_t        unused;         /* 0 */
    /* followed by: int32 vl_len_ | int16 dim | int16 unused | float x[dim] */
} PgvHnswElemHdr;   /* 72 bytes */

/* Neighbor tuple header (type = 2) */
typedef struct {
    uint8_t         type;           /* 2 */
    uint8_t         version;        /* 0 */
    uint16_t        count;          /* total slots = (level+2)*m */
    /* followed by: PgvItemPointer indextids[count] */
} PgvHnswNeighHdr;  /* 4 bytes */

/* ----------------------------------------------------------------
 * Page geometry
 * ---------------------------------------------------------------- */
#define BLCKSZ_VAL              8192
#define PG_PAGE_HEADER_SIZE     24      /* SizeOfPageHeaderData */
#define PGV_OPAQUE_SIZE         8       /* sizeof(PgvHnswPageOpaque), MAXALIGN'd */
#define PGV_USABLE_BYTES        (BLCKSZ_VAL - PG_PAGE_HEADER_SIZE - PGV_OPAQUE_SIZE)
/* Each item also uses 4 bytes in the ItemId array at the page head */
#define PGV_ITEM_OVERHEAD       4

/* MAXALIGN to 8 bytes (standard on x86-64 LP64) */
#define MAXALIGN8(n)  (((n) + 7) & ~7)

/* Vector varlena header: 4 bytes vl_len_ + 2 bytes dim + 2 bytes unused */
#define PGV_VEC_HEADER_SIZE     8

/*
 * Size of an element tuple for a vector of `dim` elements, each
 * `bytes_per_dim` wide (4 for pgvector `vector`/fp32, 2 for `halfvec`/fp16).
 * = MAXALIGN(sizeof(PgvHnswElemHdr) + PGV_VEC_HEADER_SIZE + dim*bytes_per_dim)
 */
static size_t
elem_tuple_size(int dim, int bytes_per_dim)
{
    return MAXALIGN8(sizeof(PgvHnswElemHdr) + PGV_VEC_HEADER_SIZE
                     + (size_t)dim * (size_t)bytes_per_dim);
}

/*
 * Size of a neighbor tuple for an element at `level` with graph M.
 * count = (level + 2) * m  (level 0 uses 2m, each upper level uses m)
 * = MAXALIGN(sizeof(PgvHnswNeighHdr) + count * sizeof(PgvItemPointer))
 */
static size_t
neigh_tuple_size(int level, int m)
{
    int count = (level + 2) * m;
    return MAXALIGN8(sizeof(PgvHnswNeighHdr)
                     + (size_t)count * sizeof(PgvItemPointer));
}

/*
 * How many element+neighbor pairs at (dim, bytes_per_dim, m, level) fit on
 * one page (#161). 0 means not even one pair fits. Shared by
 * check_hnsw_page_fit() (below) and the #161 packed-layout pass, which
 * needs the same arithmetic to pick a fixed pairs-per-page count.
 *
 * A negative dim (no typmod, e.g. an unconstrained `vector` column or an
 * expression index whose typmod didn't resolve) would make the size_t
 * arithmetic below wrap around instead of erroring — silently claiming
 * pairs fit that don't. Downstream code (pgvector's own "column does not
 * have dimensions" check) still catches this, but not before this pre-check
 * would have claimed the build is safe.
 */
static int
elems_per_page(int dim, int bytes_per_dim, int m, int level)
{
    if (dim <= 0)
        ereport(ERROR,
                (errmsg("pg_cuvs: target index column has no fixed dimension "
                        "(dim=%d) — cannot size-check the HNSW page layout",
                        dim)));
    size_t esize  = elem_tuple_size(dim, bytes_per_dim);
    size_t nsize  = neigh_tuple_size(level, m);
    size_t needed = esize + 2 * PGV_ITEM_OVERHEAD + nsize + 2 * PGV_ITEM_OVERHEAD;
    return (int)((size_t)PGV_USABLE_BYTES / needed);
}

/*
 * Errors if the element tuple or the neighbor tuple at the worst-case level
 * does not fit on a page by itself (#162/#161) — a failure here means the
 * index cannot be built at all with this dim/type/M. A pair that does not fit
 * one page together is split the way pgvector's own build splits it (
 * hnswbuild.c keeps the element and puts its neighbor tuple first on the next
 * page; hnsw_pack_location_next()).
 */
static void
check_hnsw_page_fit(int dim, int bytes_per_dim, int m, int maxlevel)
{
    if (dim <= 0)
        (void) elems_per_page(dim, bytes_per_dim, m, maxlevel);	/* its "no fixed dimension" ERROR */
    {
        size_t eneed = elem_tuple_size(dim, bytes_per_dim) + 2 * PGV_ITEM_OVERHEAD;
        size_t nneed = neigh_tuple_size(maxlevel, m) + 2 * PGV_ITEM_OVERHEAD;

        if (eneed > (size_t) PGV_USABLE_BYTES || nneed > (size_t) PGV_USABLE_BYTES)
            ereport(ERROR,
                    (errmsg("pg_cuvs: HNSW tuple too large for one page: "
                            "element=%zu, neighbor=%zu, available=%d "
                            "(dim=%d, bytes_per_dim=%d, maxlevel=%d, M=%d)",
                            eneed, nneed, PGV_USABLE_BYTES, dim, bytes_per_dim,
                            maxlevel, m)));
    }
}

/*
 * The one-pair-per-page layout (the CAGRA-source 'hnswlib' / 'hnswlib_file'
 * import, write_elem_page()) has no split pairs: errors unless one
 * element+neighbor pair at the worst-case level fits a page.
 */
static void
check_hnsw_pair_fit(int dim, int bytes_per_dim, int m, int maxlevel)
{
    if (elems_per_page(dim, bytes_per_dim, m, maxlevel) < 1)
    {
        size_t esize  = elem_tuple_size(dim, bytes_per_dim);
        size_t nsize  = neigh_tuple_size(maxlevel, m);
        size_t needed = esize + 2 * PGV_ITEM_OVERHEAD + nsize + 2 * PGV_ITEM_OVERHEAD;
        ereport(ERROR,
                (errmsg("pg_cuvs: element+neighbor tuple pair too large for "
                        "one page: needed=%zu, available=%d "
                        "(dim=%d, bytes_per_dim=%d, maxlevel=%d, M=%d)",
                        needed, PGV_USABLE_BYTES, dim, bytes_per_dim,
                        maxlevel, m)));
    }
}

/*
 * IEEE-754 round-to-nearest-even float32 -> float16 (#162). Matches
 * pgvector halfvec's `half` representation: 1 sign + 5 exponent + 10
 * mantissa bits. Hand-rolled because this is plain-C PGXS backend code (no
 * CUDA __float2half available here — that intrinsic backs the *other* fp16
 * feature in this codebase, cuvs_wrapper.cu's brute-force precision='float16',
 * which is a .cu translation unit; this file is deliberately not one, see
 * ADR-001) and pgvector's own internal conversion routine is not an exported
 * stable C ABI this file may depend on (file header: "We do NOT include
 * pgvector's hnsw.h... All structs are defined locally").
 *
 * Verified bit-exact against a live pgvector 0.8.6 install's own
 * `vector::halfvec` cast across 335 finite in-range values, including an
 * exact round-to-even tie (-1.5229491687270953 -> both this function and
 * pgvector agree on 0xbe18, not the nearer-looking-but-wrong 0xbe17 a naive
 * reference — numpy's float32->float16 cast — produces for that same tie).
 */
static uint16_t
float_to_half(float f)
{
    uint32_t x;
    memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t  exp  = (int32_t)((x >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;

    if (((x >> 23) & 0xFF) == 0xFF)              /* Inf/NaN */
        return (uint16_t)(sign | 0x7C00u | (mant ? 0x0200u : 0));
    if (exp >= 0x1F)                              /* overflow -> Inf */
        return (uint16_t)(sign | 0x7C00u);
    if (exp <= 0)                                 /* underflow -> subnormal/zero */
    {
        if (exp < -10) return (uint16_t)sign;     /* too small, flush to zero */
        mant |= 0x800000u;                        /* implicit leading 1 */
        uint32_t shift = (uint32_t)(14 - exp);
        uint32_t half_mant = mant >> shift;
        /* round to nearest even */
        if ((mant >> (shift - 1)) & 1)
            if (((mant & ((1u << (shift - 1)) - 1)) != 0) || (half_mant & 1))
                half_mant++;
        return (uint16_t)(sign | half_mant);
    }
    /* normal range: round mantissa from 23 to 10 bits, RNE */
    uint32_t half_mant = mant >> 13;
    if (mant & 0x1000u)
        if ((mant & 0xFFFu) || (half_mant & 1))
            half_mant++;
    if (half_mant & 0x400u)
    {
        half_mant = 0;
        exp++;
        if (exp >= 0x1F) return (uint16_t)(sign | 0x7C00u);
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | half_mant);
}

/*
 * Resolve a target column's element width in bytes from its actual PG type
 * OID (#162): 4 for vector (fp32), 2 for halfvec (fp16). ERRORs on anything
 * else — this file only ever writes pgvector-compatible vector/halfvec page
 * bytes, so a third type reaching here is a caller bug, not a runtime
 * condition to degrade gracefully from.
 *
 * Looks up the type NAME from the OID via a direct syscache hit, rather
 * than resolving vector/halfvec's OID from their names via
 * TypenameGetTypid() (an earlier version of this function did that, cached
 * process-lifetime). TypenameGetTypid() resolves an UNQUALIFIED name
 * through the CALLER'S search_path (namespace.c) — under a restricted
 * search_path (SECURITY DEFINER, a schema-qualified extension install,
 * `SET search_path = ''`) it can return InvalidOid even though pgvector's
 * vector/halfvec types are perfectly well-defined by the OID this function
 * was actually given, turning an ordinary fp32 build into a spurious ERROR.
 * An OID->name lookup has no such dependency.
 */
static int
bytes_per_dim_for_typid(Oid typid)
{
    HeapTuple   tup = SearchSysCache1(TYPEOID, ObjectIdGetDatum(typid));
    const char *name;

    if (!HeapTupleIsValid(tup))
        ereport(ERROR,
                (errmsg("pg_cuvs: target index column type (typoid=%u) not found",
                        typid)));
    name = NameStr(((Form_pg_type) GETSTRUCT(tup))->typname);
    if (strcmp(name, "halfvec") == 0)
    {
        ReleaseSysCache(tup);
        return 2;
    }
    if (strcmp(name, "vector") == 0)
    {
        ReleaseSysCache(tup);
        return 4;
    }
    ereport(ERROR,
            (errmsg("pg_cuvs: target index column type (typoid=%u, typname=\"%s\") "
                    "is neither vector nor halfvec", typid, name)));
    return 4; /* unreached */
}

/* ----------------------------------------------------------------
 * hnswlib binary header (all fields are size_t / int / double)
 * ---------------------------------------------------------------- */
typedef struct {
    size_t  offsetLevel0;
    size_t  maxElements;
    size_t  curElementCount;
    size_t  sizeDataPerElement;
    size_t  labelOffset;
    size_t  offsetData;
    int     maxlevel;
    int     enterpointNode;
    size_t  maxM;
    size_t  maxM0;
    size_t  M;
    double  mult;
    size_t  efConstruction;
} HnswlibHeader;

_Static_assert(sizeof(HnswlibHeader) == HNSWLIB_HEADER_BYTES,
               "hnswlib binary header layout changed");
_Static_assert(sizeof(CuvsTidsHeader) == 32,
               "CuvsTidsHeader layout changed");

/* One fixed-size, disk-backed record per serialized node.  A location is
 * enough to resolve every neighbor reference; node vectors, links, TIDs and
 * ElemDesc records remain row-local scratch in the source-less importer. */
typedef struct HnswNodeLocation
{
    uint32_t elem_blkno;
    uint16_t elem_offno;
    uint8_t  level;
    uint8_t  reserved;	/* 0, or HNSW_LOCATION_SPLIT */
} HnswNodeLocation;

/* a pair too large for one page keeps the element at (elem_blkno, elem_offno) and puts its neighbor tuple first on the next
 * page, as pgvector's build does (hnswbuild.c: neighborPage = blkno + 1, neighborOffno = FirstOffsetNumber). Otherwise the neighbor
 * tuple follows the element on the same page. */
#define HNSW_LOCATION_SPLIT 1

static inline uint32_t
hnsw_location_neigh_blkno(const HnswNodeLocation *location)
{
    return location->elem_blkno + (location->reserved == HNSW_LOCATION_SPLIT ? 1 : 0);
}

static inline uint16_t
hnsw_location_neigh_offno(const HnswNodeLocation *location)
{
    return location->reserved == HNSW_LOCATION_SPLIT ? 1 : (uint16_t) (location->elem_offno + 1);
}

_Static_assert(sizeof(HnswNodeLocation) == 8,
               "HNSW location records must stay compact");

/* Neighbor links consume only the address; they must never receive a
 * synthesized level from the periodic address fast path. */
typedef struct HnswNodeAddress
{
    uint32_t elem_blkno;
    uint16_t elem_offno;
} HnswNodeAddress;

_Static_assert(sizeof(HnswNodeAddress) <= sizeof(HnswNodeLocation),
               "HNSW address template must fit in one location-table page");

/* The callback owns the two scratch allocations only if it throws. */
typedef void (*HnswInterruptCheck)(int *links, void *window_buffer);
typedef bool (*HnswLocationWriter)(void *arg, uint64_t node,
                                   const HnswNodeLocation *location,
                                   char *error, size_t error_size);

#define HNSW_FILE_IO_CHUNK (64 * 1024)

static bool
hnsw_set_file_error(char *error, size_t error_size, const char *message)
{
    if (error && error_size > 0)
        snprintf(error, error_size, "%s", message);
    return false;
}

static bool
hnsw_set_file_errorf(char *error, size_t error_size,
                     const char *format, uint64_t a, uint64_t b)
{
    if (error && error_size > 0)
        snprintf(error, error_size, format, (unsigned long long)a,
                 (unsigned long long)b);
    return false;
}

static bool
hnsw_add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a > UINT64_MAX - b)
        return false;
    *out = a + b;
    return true;
}

static bool
hnsw_mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0 && b > UINT64_MAX / a)
        return false;
    *out = a * b;
    return true;
}

static bool
hnsw_pread_exact(int fd, void *buffer, size_t length, uint64_t offset)
{
    char *p = (char *)buffer;
    size_t done = 0;

    if (offset > (uint64_t)INT64_MAX ||
        length > (uint64_t)INT64_MAX - offset)
        return false;
    while (done < length)
    {
        ssize_t n = pread(fd, p + done, length - done,
                          (off_t)(offset + (uint64_t)done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        done += (size_t)n;
    }
    return true;
}

/* Bounded read-ahead for the sequential import passes.  Each logical field
 * read keeps hnsw_pread_exact's bounds and result: a window only supplies
 * bytes it already holds completely, and any request it cannot satisfy is
 * read with hnsw_pread_exact itself.  A failed or short window fill is never
 * reported; only the requested range decides success, as before.  A fill
 * that serves fewer than HNSW_READ_WINDOW_MIN_SERVED reads is idle; after two
 * consecutive or eight total idle fills (scattered TID labels) the stream
 * reads directly for the rest of its life, so it never issues more than a
 * few reads beyond the direct path. */
#define HNSW_READ_WINDOW_BYTES (1024 * 1024)
#define HNSW_READ_WINDOW_MIN_SERVED 8
#define HNSW_READ_WINDOW_IDLE_RUN 2
#define HNSW_READ_WINDOW_IDLE_TOTAL 8

typedef struct HnswReadWindow
{
    int fd;
    unsigned char *buffer;      /* NULL: every read is hnsw_pread_exact */
    size_t capacity;
    uint64_t start;
    size_t length;              /* valid bytes at start */
    bool filled;                /* a fill has been attempted at start */
    uint32_t served;            /* reads served by the current fill */
    uint32_t idle_run;          /* consecutive idle fills */
    uint32_t idle_total;        /* idle fills over the window's life */
} HnswReadWindow;

static void
hnsw_window_init(HnswReadWindow *window, int fd, void *buffer, size_t capacity)
{
    window->fd = fd;
    window->buffer = (unsigned char *)buffer;
    window->capacity = buffer ? capacity : 0;
    window->start = 0;
    window->length = 0;
    window->filled = false;
    window->served = 0;
    window->idle_run = 0;
    window->idle_total = 0;
}

static void
hnsw_window_bind(HnswReadWindow *window, int fd)
{
    if (window->fd == fd)
        return;
    window->fd = fd;
    window->start = 0;
    window->length = 0;
    window->filled = false;
    window->served = 0;
    window->idle_run = 0;
    window->idle_total = 0;
}

static bool
hnsw_window_covers(const HnswReadWindow *window, uint64_t offset, size_t length)
{
    return window->filled && offset >= window->start &&
        offset - window->start <= window->length &&
        length <= window->length - (size_t)(offset - window->start);
}

/* Read up to capacity bytes from offset.  Stops at EOF or a read error;
 * retries EINTR and continues after short positive reads. */
static void
hnsw_window_fill(HnswReadWindow *window, uint64_t offset)
{
    size_t want = window->capacity;

    if (window->filled)
    {
        if (window->served < HNSW_READ_WINDOW_MIN_SERVED)
        {
            window->idle_run++;
            window->idle_total++;
        }
        else
            window->idle_run = 0;
        if (window->idle_run >= HNSW_READ_WINDOW_IDLE_RUN ||
            window->idle_total >= HNSW_READ_WINDOW_IDLE_TOTAL)
        {
            window->buffer = NULL;      /* direct reads from now on */
            window->capacity = 0;
            window->filled = false;
            window->length = 0;
            return;
        }
    }
    window->start = offset;
    window->length = 0;
    window->filled = true;
    window->served = 0;
    if (offset > (uint64_t)INT64_MAX)
        return;
    if ((uint64_t)want > (uint64_t)INT64_MAX - offset)
        want = (size_t)((uint64_t)INT64_MAX - offset);
    while (window->length < want)
    {
        ssize_t n = pread(window->fd, window->buffer + window->length,
                          want - window->length,
                          (off_t)(offset + (uint64_t)window->length));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        window->length += (size_t)n;
    }
}

/* Make [offset, offset + length) resident when it fits; never fails. */
static void
hnsw_window_reserve(HnswReadWindow *window, uint64_t offset, uint64_t length)
{
    if (window->buffer == NULL || length > window->capacity ||
        offset > (uint64_t)INT64_MAX ||
        length > (uint64_t)INT64_MAX - offset ||
        hnsw_window_covers(window, offset, (size_t)length))
        return;
    hnsw_window_fill(window, offset);
}

static bool
hnsw_window_read(HnswReadWindow *window, void *buffer, size_t length,
                 uint64_t offset)
{
    if (offset > (uint64_t)INT64_MAX ||
        length > (uint64_t)INT64_MAX - offset)
        return false;
    if (length == 0)
        return true;
    if (window->buffer != NULL && length <= window->capacity)
    {
        if (!hnsw_window_covers(window, offset, length))
            hnsw_window_fill(window, offset);
        if (window->buffer != NULL &&
            hnsw_window_covers(window, offset, length))
        {
            memcpy(buffer, window->buffer + (offset - window->start), length);
            window->served++;
            return true;
        }
    }
    return hnsw_pread_exact(window->fd, buffer, length, offset);
}

static bool
hnsw_tid_is_valid(uint64_t tid)
{
    uint32_t block;
    uint16_t offset;

    cuvs_tid_decode(tid, &block, &offset);
    return block != InvalidBlockNumber && offset > InvalidOffsetNumber &&
        offset <= MaxOffsetNumber;
}

static bool
hnsw_read_tid_window(HnswReadWindow *tids, uint64_t n_vecs, uint64_t label,
                     uint64_t *tid_out, char *error, size_t error_size)
{
    uint64_t body_offset;
    uint64_t file_offset;
    uint64_t tid;

    if (label >= n_vecs)
        return hnsw_set_file_error(error, error_size,
                                   "HNSW label is outside the TID row count");
    if (!hnsw_mul_u64(label, sizeof(uint64_t), &body_offset) ||
        !hnsw_add_u64(sizeof(CuvsTidsHeader), body_offset, &file_offset) ||
        !hnsw_window_read(tids, &tid, sizeof(tid), file_offset))
        return hnsw_set_file_error(error, error_size,
                                   "cannot read TID for HNSW label");
    if (!hnsw_tid_is_valid(tid))
        return hnsw_set_file_error(error, error_size,
                                   "TID file contains an invalid heap TID");
    *tid_out = tid;
    return true;
}

pg_attribute_unused()
static bool
hnsw_read_tid_for_label(int tids_fd, uint64_t n_vecs, uint64_t label,
                        uint64_t *tid_out, char *error, size_t error_size)
{
    HnswReadWindow direct;

    hnsw_window_init(&direct, tids_fd, NULL, 0);
    return hnsw_read_tid_window(&direct, n_vecs, label, tid_out,
                                error, error_size);
}

static bool
hnsw_layout_location(uint64_t node, uint64_t n_nodes, uint8_t level,
                     bool packed_nsw, uint32_t pairs_per_page,
                     HnswNodeLocation *location)
{
    uint64_t block;
    uint64_t slot;

    if (node >= n_nodes)
        return false;
    if (packed_nsw)
    {
        if (pairs_per_page == 0 || level != 0)
            return false;
        block = 1 + node / pairs_per_page;
        slot = node % pairs_per_page;
        location->elem_offno = (uint16_t)(1 + 2 * slot);
    }
    else
    {
        block = 1 + node;
        location->elem_offno = 1;
    }
    if (block >= (uint64_t)InvalidBlockNumber ||
        location->elem_offno == InvalidOffsetNumber ||
        location->elem_offno + 1 > MaxOffsetNumber)
        return false;
    location->elem_blkno = (uint32_t)block;
    location->level = level;
    location->reserved = 0;
    return true;
}

static bool
hnsw_compute_pack_k(int dim, int bytes_per_dim, int m, uint32_t *k_out)
{
    size_t esize;
    size_t nsize;
    size_t needed;

    if (dim <= 0 || (bytes_per_dim != 2 && bytes_per_dim != 4) || m <= 0)
        return false;
    esize = elem_tuple_size(dim, bytes_per_dim);
    nsize = neigh_tuple_size(0, m);
    needed = esize + nsize + 4 * PGV_ITEM_OVERHEAD;
    if (needed == 0 || needed > PGV_USABLE_BYTES)
        return false;
    *k_out = (uint32_t)(PGV_USABLE_BYTES / needed);
    return *k_out > 0;
}

/* Each tuple fits a page by itself; a pair too large for one page is split (HNSW_LOCATION_SPLIT). */
static bool
hnsw_page_pair_fits(int dim, int bytes_per_dim, int m, int level)
{
    if (dim <= 0 || (bytes_per_dim != 2 && bytes_per_dim != 4) ||
        m <= 0 || level < 0)
        return false;
    return elem_tuple_size(dim, bytes_per_dim) + 2 * PGV_ITEM_OVERHEAD <= PGV_USABLE_BYTES &&
        neigh_tuple_size(level, m) + 2 * PGV_ITEM_OVERHEAD <= PGV_USABLE_BYTES;
}

/* Metapage plus the data pages needed when every node is level 0. Upper
 * levels can increase the page count. A split level-0 pair consumes two
 * pages: the next element cannot share the previous neighbor's page. */
uint64_t
cuvs_hnsw_estimate_index_bytes(uint64_t n, int dim, int bytes_per_dim, int m)
{
    uint32_t pairs_per_page;
    uint64_t data_pages;

    if (n == 0 || n >= InvalidBlockNumber ||
        !hnsw_page_pair_fits(dim, bytes_per_dim, m, 0))
        return 0;
    if (hnsw_compute_pack_k(dim, bytes_per_dim, m, &pairs_per_page))
        data_pages = 1 + (n - 1) / pairs_per_page;
    else
        data_pages = 2 * n;
    return data_pages < InvalidBlockNumber ? (data_pages + 1) * BLCKSZ : 0;
}

/* A bounded cursor assigns hierarchical rows in their serialized order.
 * The reservation matches the existing page-fit check, including its
 * conservative item-pointer margin. Node/edge order never changes. */
typedef struct HnswPackingCursor
{
    uint64_t next_node;
    uint32_t block;
    uint16_t next_offset;
    size_t remaining;
} HnswPackingCursor;

static bool
hnsw_pack_location_next(HnswPackingCursor *cursor,
                        uint64_t node, uint64_t n_nodes, int level,
                        int dim, int bytes_per_dim, int m,
                        HnswNodeLocation *location)
{
    size_t esize;
    size_t nsize;
    size_t needed;
    bool split;

    if (!cursor || !location || node != cursor->next_node || node >= n_nodes ||
        level < 0 || level > UINT8_MAX ||
        !hnsw_page_pair_fits(dim, bytes_per_dim, m, level))
        return false;
    esize = elem_tuple_size(dim, bytes_per_dim) + 2 * PGV_ITEM_OVERHEAD;
    nsize = neigh_tuple_size(level, m) + 2 * PGV_ITEM_OVERHEAD;
    /* pgvector's build rule (hnswbuild.c): keep the pair on one page if it fits one page, else the element here and its
     * neighbor tuple first on the next page. */
    split = esize + nsize > PGV_USABLE_BYTES;
    needed = split ? esize : esize + nsize;
    if (cursor->block == 0 || cursor->remaining < needed)
    {
        if (cursor->block >= InvalidBlockNumber - 1)
            return false;
        cursor->block++;
        cursor->next_offset = 1;
        cursor->remaining = PGV_USABLE_BYTES;
    }
    if (cursor->next_offset == InvalidOffsetNumber ||
        cursor->next_offset + 1 > MaxOffsetNumber)
        return false;
    location->elem_blkno = cursor->block;
    location->elem_offno = cursor->next_offset;
    location->level = (uint8_t)level;
    location->reserved = split ? HNSW_LOCATION_SPLIT : 0;
    if (split)
    {
        if (cursor->block >= InvalidBlockNumber - 1)
            return false;
        cursor->block++;
        cursor->next_offset = 2;
        cursor->remaining = PGV_USABLE_BYTES - nsize;
    }
    else
    {
        cursor->remaining -= needed;
        cursor->next_offset += 2;
    }
    cursor->next_node++;
    return true;
}

static bool
hnsw_file_preflight(int hnsw_fd, int tids_fd,
                    uint64_t expected_n_vecs,
                    uint32_t expected_dim, uint32_t expected_metric,
                    int bytes_per_dim, bool packed_nsw, uint16_t heap_m,
                    HnswlibHeader *hnsw_out,
                    CuvsTidsHeader *tids_out,
                    HnswLocationWriter location_writer,
                    void *location_writer_arg,
                    HnswInterruptCheck check_interrupts,
                    char *error, size_t error_size)
{
    struct stat hs;
    struct stat ts;
    HnswlibHeader h;
    CuvsTidsHeader tids_hdr;
    uint64_t level0_bytes;
    uint64_t level0_end;
    uint64_t expected_tids_body;
    uint64_t expected_tids_size;
    uint64_t file_cursor;
    uint64_t observed_max_level = 0;
    uint64_t entrypoint_level = UINT64_MAX;
    uint64_t per_level_bytes;
    uint32_t pairs_per_page = 0;
    HnswPackingCursor packing = {0};
    unsigned char crc_buffer[HNSW_FILE_IO_CHUNK];
    uint32_t crc_state;
    uint64_t tids_remaining;
    uint64_t tids_offset;
    int *links = NULL;
    void *window_buffer = NULL;
    HnswReadWindow window;
    bool ok = false;

    if (fstat(hnsw_fd, &hs) != 0 || fstat(tids_fd, &ts) != 0)
        return hnsw_set_file_error(error, error_size,
                                   "cannot stat HNSW or TID input file");
    if (!S_ISREG(hs.st_mode) || !S_ISREG(ts.st_mode) ||
        hs.st_size < 0 || ts.st_size < 0)
        return hnsw_set_file_error(error, error_size,
                                   "HNSW and TID inputs must be regular files");
    if ((uint64_t)hs.st_size > (uint64_t)INT64_MAX ||
        (uint64_t)ts.st_size > (uint64_t)INT64_MAX)
        return hnsw_set_file_error(error, error_size,
                                   "HNSW or TID input exceeds supported file size");
    if (expected_n_vecs == 0 || expected_n_vecs > CUVS_TIDS_MAX_VECS ||
        expected_dim == 0 || expected_dim > INT16_MAX || expected_metric > CUVS_METRIC_IP)
        return hnsw_set_file_error(error, error_size,
                                   "invalid expected HNSW build dimensions or count");
    if (sizeof(size_t) != 8 || sizeof(int) != 4 || sizeof(double) != 8)
        return hnsw_set_file_error(error, error_size,
                                   "unsupported hnswlib host ABI");
    {
        const uint16_t endian_probe = 1;
        if (*(const uint8_t *)&endian_probe != 1)
            return hnsw_set_file_error(error, error_size,
                                       "hnswlib and TID inputs require little-endian host ABI");
    }
    if ((uint64_t)hs.st_size < HNSWLIB_HEADER_BYTES ||
        !hnsw_pread_exact(hnsw_fd, &h, sizeof(h), 0))
        return hnsw_set_file_error(error, error_size,
                                   "short read on hnswlib header");
    if ((uint64_t)ts.st_size < sizeof(tids_hdr) ||
        !hnsw_pread_exact(tids_fd, &tids_hdr, sizeof(tids_hdr), 0))
        return hnsw_set_file_error(error, error_size,
                                   "short read on TID header");
    if (tids_hdr.magic != CUVS_TIDS_MAGIC ||
        tids_hdr.version != CUVS_TIDS_VERSION || tids_hdr.reserved != 0)
        return hnsw_set_file_error(error, error_size,
                                   "unsupported or malformed TID file version");
    if (tids_hdr.n_vecs <= 0 ||
        (uint64_t)tids_hdr.n_vecs != expected_n_vecs ||
        tids_hdr.dim != expected_dim || tids_hdr.metric != expected_metric)
        return hnsw_set_file_error(error, error_size,
                                   "TID header count, dimension or metric mismatch");
    if (!hnsw_mul_u64(expected_n_vecs, sizeof(uint64_t), &expected_tids_body) ||
        !hnsw_add_u64(sizeof(tids_hdr), expected_tids_body, &expected_tids_size) ||
        expected_tids_size != (uint64_t)ts.st_size)
        return hnsw_set_file_error(error, error_size,
                                   "TID file size does not match its row count");

    crc_state = cuvs_crc32_stream_begin();
    tids_remaining = expected_tids_body;
    tids_offset = sizeof(tids_hdr);
    while (tids_remaining > 0)
    {
        size_t chunk = tids_remaining > sizeof(crc_buffer)
            ? sizeof(crc_buffer) : (size_t)tids_remaining;
        uint64_t *chunk_tids = (uint64_t *)crc_buffer;

        if (check_interrupts)
            check_interrupts(links, window_buffer);
        if (!hnsw_pread_exact(tids_fd, crc_buffer, chunk, tids_offset))
        {
            hnsw_set_file_error(error, error_size,
                                "short read on TID body");
            goto done;
        }
        crc_state = cuvs_crc32_stream_update(crc_state, crc_buffer, chunk);
        for (size_t off = 0; off < chunk / sizeof(uint64_t); off++)
        {
            if (!hnsw_tid_is_valid(chunk_tids[off]))
            {
                hnsw_set_file_error(error, error_size,
                                    "TID file contains an invalid heap TID");
                goto done;
            }
        }
        tids_remaining -= chunk;
        tids_offset += chunk;
    }
    if (cuvs_crc32_stream_end(crc_state) != tids_hdr.body_crc32)
    {
        hnsw_set_file_error(error, error_size, "TID body checksum mismatch");
        goto done;
    }

    if (h.curElementCount != expected_n_vecs || h.maxElements < h.curElementCount ||
        h.sizeDataPerElement == 0 || h.maxlevel < 0 || h.maxlevel > UINT8_MAX ||
        h.enterpointNode < 0 || (uint64_t)h.enterpointNode >= expected_n_vecs ||
        h.M == 0 || h.M > INT_MAX || h.maxM != h.M ||
        h.M > SIZE_MAX / 2 || h.maxM0 != 2 * h.M || h.maxM0 > INT_MAX ||
        h.efConstruction == 0 || h.efConstruction > UINT16_MAX ||
        !isfinite(h.mult) || h.mult <= 0.0)
    {
        hnsw_set_file_error(error, error_size, "invalid hnswlib header fields");
        goto done;
    }
    /* Decode the actual graph width and reserve the heap index's full
     * configured neighbor capacity in the PostgreSQL layout. */
    int layout_m = heap_m ? heap_m : (int)h.M;
    int layout_maxlevel = packed_nsw ? 0 : h.maxlevel;

    if ((size_t)layout_m < h.M)
    {
        hnsw_set_file_error(error, error_size,
                            "HNSW graph width exceeds the requested heap M");
        goto done;
    }
    if ((uint64_t)(layout_maxlevel + 2) * layout_m > UINT16_MAX)
    {
        hnsw_set_file_error(error, error_size,
                            "HNSW neighbor slot count exceeds the page format");
        goto done;
    }
    if (!hnsw_page_pair_fits((int)expected_dim, bytes_per_dim,
                             layout_m, layout_maxlevel))
    {
        hnsw_set_file_error(error, error_size,
                            "HNSW element and neighbor tuples do not fit on a page");
        goto done;
    }
    if (packed_nsw && h.maxlevel > 1)
    {
        hnsw_set_file_error(error, error_size,
                            "NSW header maximum level exceeds the serializer allowance");
        goto done;
    }
    if (packed_nsw && !hnsw_compute_pack_k((int)expected_dim, bytes_per_dim,
                                          layout_m, &pairs_per_page))
    {
        hnsw_set_file_error(error, error_size,
                            "NSW element and neighbor tuples do not fit on a page");
        goto done;
    }
    if (!hnsw_mul_u64(expected_n_vecs, h.sizeDataPerElement, &level0_bytes) ||
        !hnsw_add_u64(HNSWLIB_HEADER_BYTES, level0_bytes, &level0_end) ||
        level0_end > (uint64_t)hs.st_size)
    {
        hnsw_set_file_error(error, error_size,
                            "level-0 element count or file offset overflows input size");
        goto done;
    }

    {
        uint64_t links_bytes;
        uint64_t links_end;
        uint64_t vector_bytes;
        uint64_t vector_end;
        uint64_t label_end;

        if (!hnsw_mul_u64(h.maxM0, sizeof(int), &links_bytes) ||
            !hnsw_add_u64(links_bytes, sizeof(int), &links_bytes) ||
            !hnsw_add_u64(h.offsetLevel0, links_bytes, &links_end) ||
            !hnsw_mul_u64(expected_dim, sizeof(float), &vector_bytes) ||
            !hnsw_add_u64(h.offsetData, vector_bytes, &vector_end) ||
            !hnsw_add_u64(h.labelOffset, sizeof(size_t), &label_end) ||
            links_end > h.sizeDataPerElement || vector_end > h.sizeDataPerElement ||
            label_end > h.sizeDataPerElement ||
            (h.offsetLevel0 < vector_end && h.offsetData < links_end) ||
            (h.offsetLevel0 < label_end && h.labelOffset < links_end) ||
            (h.offsetData < label_end && h.labelOffset < vector_end))
        {
            hnsw_set_file_error(error, error_size,
                                "hnswlib element offsets overlap or exceed record size");
            goto done;
        }
    }

    links = (int *)malloc((size_t)h.maxM0 * sizeof(int));
    if (!links)
    {
        hnsw_set_file_error(error, error_size,
                            "cannot allocate bounded HNSW link scratch");
        goto done;
    }
    /* Without the optional read-ahead buffer every read stays direct. */
    window_buffer = malloc(HNSW_READ_WINDOW_BYTES);
    hnsw_window_init(&window, hnsw_fd, window_buffer, HNSW_READ_WINDOW_BYTES);
    for (uint64_t node = 0; node < expected_n_vecs; node++)
    {
        uint64_t row_offset;
        uint64_t base;
        uint64_t label_offset;
        int count;
        size_t label;

        if (check_interrupts)
            check_interrupts(links, window_buffer);
        if (hnsw_mul_u64(node, h.sizeDataPerElement, &row_offset) &&
            hnsw_add_u64(HNSWLIB_HEADER_BYTES, row_offset, &base))
            hnsw_window_reserve(&window, base, h.sizeDataPerElement);
        if (!hnsw_mul_u64(node, h.sizeDataPerElement, &row_offset) ||
            !hnsw_add_u64(HNSWLIB_HEADER_BYTES, row_offset, &base) ||
            !hnsw_add_u64(base, h.offsetLevel0, &row_offset) ||
            !hnsw_window_read(&window, &count, sizeof(count), row_offset) ||
            count < 0 || (uint64_t)count > h.maxM0)
        {
            hnsw_set_file_errorf(error, error_size,
                                 "invalid level-0 link count at node %llu (capacity %llu)",
                                 node, h.maxM0);
            goto done;
        }
        if (!hnsw_add_u64(row_offset, sizeof(count), &row_offset) ||
            !hnsw_window_read(&window, links, (size_t)count * sizeof(int), row_offset))
        {
            hnsw_set_file_error(error, error_size,
                                "short read on level-0 links");
            goto done;
        }
        for (int link = 0; link < count; link++)
        {
            if (links[link] < 0 || (uint64_t)links[link] >= expected_n_vecs)
            {
                hnsw_set_file_error(error, error_size,
                                    "level-0 link is outside the HNSW node count");
                goto done;
            }
        }
        if (!hnsw_add_u64(base, h.labelOffset, &label_offset) ||
            !hnsw_window_read(&window, &label, sizeof(label), label_offset) ||
            (uint64_t)label >= expected_n_vecs)
        {
            hnsw_set_file_error(error, error_size,
                                "HNSW label is outside the original row count");
            goto done;
        }
    }

    per_level_bytes = (h.M + 1) * sizeof(int);
    file_cursor = level0_end;
    hnsw_window_init(&window, hnsw_fd, window_buffer, HNSW_READ_WINDOW_BYTES);
    for (uint64_t node = 0; node < expected_n_vecs; node++)
    {
        uint32_t list_bytes;
        uint64_t links_start;
        uint64_t row_end;
        uint64_t level;
        uint64_t location_node = node;
        HnswNodeLocation location;

        if (check_interrupts)
            check_interrupts(links, window_buffer);
        if (file_cursor > (uint64_t)hs.st_size ||
            (uint64_t)hs.st_size - file_cursor < sizeof(list_bytes) ||
            !hnsw_window_read(&window, &list_bytes, sizeof(list_bytes), file_cursor))
        {
            hnsw_set_file_error(error, error_size,
                                "short read on upper-level link size");
            goto done;
        }
        if (!hnsw_add_u64(file_cursor, sizeof(list_bytes), &links_start) ||
            !hnsw_add_u64(links_start, list_bytes, &row_end) ||
            row_end > (uint64_t)hs.st_size ||
            (list_bytes != 0 &&
             (per_level_bytes == 0 || list_bytes % per_level_bytes != 0)))
        {
            hnsw_set_file_error(error, error_size,
                                "upper-level link length is malformed or out of bounds");
            goto done;
        }
        level = list_bytes == 0 ? 0 : list_bytes / per_level_bytes;
        if (level > (uint64_t)h.maxlevel || level > UINT8_MAX)
        {
            hnsw_set_file_error(error, error_size,
                                "node level exceeds the HNSW header maximum");
            goto done;
        }
        for (uint64_t lv = 0; lv < level; lv++)
        {
            int upper_count;
            uint64_t level_offset;

            if (!hnsw_mul_u64(lv, per_level_bytes, &level_offset) ||
                !hnsw_add_u64(links_start, level_offset, &level_offset) ||
                !hnsw_window_read(&window, &upper_count, sizeof(upper_count),
                                  level_offset) ||
                upper_count < 0 || (uint64_t)upper_count > h.M)
            {
                hnsw_set_file_error(error, error_size,
                                    "invalid upper-level neighbor count");
                goto done;
            }
            if (!hnsw_add_u64(level_offset, sizeof(upper_count), &level_offset) ||
                !hnsw_window_read(&window, links,
                                  (size_t)upper_count * sizeof(int), level_offset))
            {
                hnsw_set_file_error(error, error_size,
                                    "short read on upper-level links");
                goto done;
            }
            for (int link = 0; link < upper_count; link++)
            {
                if (links[link] < 0 || (uint64_t)links[link] >= expected_n_vecs)
                {
                    hnsw_set_file_error(error, error_size,
                                        "upper-level link is outside the HNSW node count");
                    goto done;
                }
            }
        }
        if (level > observed_max_level)
            observed_max_level = level;
        if (node == (uint64_t)h.enterpointNode)
            entrypoint_level = level;
        if (!(packed_nsw
              ? hnsw_layout_location(node, expected_n_vecs, (uint8_t)level,
                                      true, pairs_per_page, &location)
              : hnsw_pack_location_next(&packing, node, expected_n_vecs,
                                         (int)level, (int)expected_dim,
                                         bytes_per_dim, layout_m, &location)))
        {
            hnsw_set_file_error(error, error_size,
                                "HNSW node layout exceeds PostgreSQL page limits");
            goto done;
        }
        if (location_writer &&
            !location_writer(location_writer_arg, location_node, &location,
                             error, error_size))
            goto done;
        file_cursor = row_end;
    }
    if (file_cursor != (uint64_t)hs.st_size)
    {
        hnsw_set_file_error(error, error_size,
                            "hnswlib input has trailing bytes after upper-level data");
        goto done;
    }
    if ((packed_nsw &&
         (observed_max_level != 0 || entrypoint_level != 0)) ||
        (!packed_nsw &&
         (observed_max_level != (uint64_t)h.maxlevel ||
          entrypoint_level != observed_max_level)))
    {
        hnsw_set_file_error(error, error_size,
                            "HNSW row levels and entrypoint metadata disagree");
        goto done;
    }
    if (hnsw_out)
        *hnsw_out = h;
    if (tids_out)
        *tids_out = tids_hdr;
    ok = true;

done:
    free(window_buffer);
    free(links);
    return ok;
}

/* ----------------------------------------------------------------
 * In-memory element descriptor (filled during parse phase)
 * ---------------------------------------------------------------- */
typedef struct {
    int             level;          /* max level for this element */
    uint64_t        tid_encoded;    /* heap TID from .tids sidecar */
    /* layer-0 links: link_count + links[maxM0] */
    int             lv0_count;
    int            *lv0_links;      /* malloc'd; size maxM0 */
    /* upper-level links: for levels 1..level */
    /* upper_links[l-1] is an array of int[link_count_l], length upper_counts[l-1] */
    int           **upper_links;    /* malloc'd outer array; NULL if level==0 */
    int            *upper_counts;
    /* assigned page layout (filled in pass 2) */
    uint32_t        elem_blkno;
    uint16_t        elem_offno;
    uint32_t        neigh_blkno;
    uint16_t        neigh_offno;
} ElemDesc;

typedef bool (*HnswNodeAddressLookup)(void *arg, uint32_t node,
                                      HnswNodeAddress *address);

static int hnsw_connectivity_cancel(void *arg);

static const unsigned char *
hnsw_element_links(void *ctx,uint32_t node,uint32_t level,uint32_t *count)
{
    ElemDesc *e=&((ElemDesc*)ctx)[node];
    if(level>(uint32_t)e->level){*count=UINT32_MAX;return NULL;}
    *count=level ? e->upper_counts[level-1] : e->lv0_count;
    return (const unsigned char*)(level ? e->upper_links[level-1] : e->lv0_links);
}
static CuvsConnectivity
hnsw_check_elements(ElemDesc *elems,size_t n,int entry)
{
    CuvsConnectivity c={0};
    struct timespec start,end;
    uint32_t maxlevel=0;
    void *workspace;size_t bytes;bool spilled;
    if(!cuvs_hnsw_connectivity_check){cuvs_connectivity_set_disabled(&c);return c;}
    CHECK_FOR_INTERRUPTS();
    c.magic=CUVS_CONNECTIVITY_MAGIC;c.version=1;c.nodes=n;
    if(n==0){c.available=CUVS_CONNECTIVITY_MEASURED;return c;}
    if(n>UINT32_MAX || entry<0 || (size_t)entry>=n || n>SIZE_MAX/17)return c;
    bytes=n*17;workspace=hnsw_connectivity_workspace(bytes,&spilled);
    if(!workspace){CHECK_FOR_INTERRUPTS();return c;}
    clock_gettime(CLOCK_MONOTONIC,&start);
    PG_TRY();
    {
        for(size_t i=0;i<n;i++) {
            if((i&4095)==0)CHECK_FOR_INTERRUPTS();
            if((uint32_t)elems[i].level>maxlevel)maxlevel=elems[i].level;
        }
        (void)cuvs_connectivity_scratch((uint32_t)n,(uint32_t)entry,elems[entry].level,maxlevel,
            hnsw_element_links,elems,hnsw_connectivity_cancel,workspace,&c);
        c.spilled=spilled;
    }
    PG_FINALLY();
    {
        hnsw_connectivity_workspace_free(workspace,bytes,spilled);
    }
    PG_END_TRY();
    CHECK_FOR_INTERRUPTS();
    clock_gettime(CLOCK_MONOTONIC,&end);
    c.elapsed_us=(uint64_t)(end.tv_sec-start.tv_sec)*1000000+(end.tv_nsec-start.tv_nsec)/1000;
    return c;
}

static bool
hnsw_lookup_elem_array(void *arg, uint32_t node, HnswNodeAddress *address)
{
    const ElemDesc *elems = (const ElemDesc *)arg;

    if (elems[node].elem_blkno == 0 || elems[node].elem_offno == 0)
        ereport(ERROR,
                (errmsg("pg_cuvs: HNSW neighbor points to an excluded node %u", node)));
    address->elem_blkno = elems[node].elem_blkno;
    address->elem_offno = elems[node].elem_offno;
    return true;
}

/* ----------------------------------------------------------------
 * Pre-write concurrent source filter, 2-hop neighbor repair, and
 * top-down upper-layer reachability repair.
 *
 * Excludes nodes dead in the CIC build snapshot before any PostgreSQL
 * index pages are written, replaces dead neighbor slots with live 2-hop
 * neighbors (deduplicated, excluding self, keeping level-0 full whenever
 * enough live nodes exist), replaces the entrypoint when the original
 * entrypoint is dead, keeps every upper-level node with peers linked
 * (>= 1 live outgoing link), and runs a top-down reachability pass across
 * levels max_level..1 so every live upper-level node is reachable from
 * (entry_node, entry_level) via descending upper-layer edges whenever the
 * O(upper_nodes) scratch fits within maintenance_work_mem.
 * ---------------------------------------------------------------- */
typedef struct HnswConcDeadEntry
{
    uint32_t   node;
    uint8_t    level;
    uint16_t   lv0_live_count;
    uint16_t   lv0_live_cap;
    uint16_t   lv0_dead_count;
    uint16_t   lv0_dead_cap;
    uint32_t  *lv0_live;
    uint32_t  *lv0_dead;
    uint16_t  *upper_live_counts;
    uint16_t  *upper_live_caps;
    uint16_t  *upper_dead_counts;
    uint16_t  *upper_dead_caps;
    uint32_t **upper_live;
    uint32_t **upper_dead;
} HnswConcDeadEntry;

typedef struct HnswConcUpperPatch
{
    uint32_t node;
    uint16_t level;     /* 1-based upper level */
    uint16_t slot;      /* slot index to replace or append at */
    uint32_t target;
    uint32_t seq;       /* insertion order */
} HnswConcUpperPatch;

typedef struct HnswConcFilter
{
    uint64_t           n_orig;
    uint64_t           n_live;
    uint64_t           n_dead;
    uint8_t           *dead_bits;
    uint32_t           orig_entry;
    uint8_t            orig_entry_level;
    uint32_t           entry_node;
    uint8_t            entry_level;
    uint8_t            max_level;
    bool               entry_replaced;
    uint64_t           last_live_node;
    int                m;
    int                maxM0;

    HnswConcDeadEntry *dead_entries;
    uint64_t           dead_entry_cap;
    uint64_t           dead_filled;
    uint32_t          *dead_hash_keys;
    uint32_t          *dead_hash_vals;
    uint32_t           dead_hash_mask;
    bool               orig_entry_recorded;

    int                n_upper_levels;
    uint32_t          *upper_live_counts;
    uint32_t          *upper_live_totals;
    uint32_t          *upper_live_caps;
    uint32_t         **upper_live_nodes;
    uint32_t          *upper_peer0;
    uint32_t          *upper_peer1;
    bool               upper_live_truncated;

    /* Disk-path temporary file offsets parallel to upper_live_nodes[0];
     * freed right after upper-layer reachability repair completes. */
    uint64_t          *upper_live_offsets;
    uint32_t           upper_live_offsets_cap;
    bool               upper_offsets_disabled;

    uint8_t           *node_levels;

    HnswConcUpperPatch *upper_patches;
    size_t              upper_patch_count;
    size_t              upper_patch_cap;

    bool                budget_explicit;
    uint64_t            mem_budget_bytes;
    uint64_t            mem_bytes;       /* total live bytes accounted in this filter */
    uint64_t            dead_mem_bytes;  /* live bytes in dead_entries / hash / dead lists */
} HnswConcFilter;

static inline bool
hnsw_conc_is_dead(const HnswConcFilter *f, uint64_t node)
{
    return f && f->dead_bits && node < f->n_orig &&
        ((f->dead_bits[node >> 3] >> (node & 7)) & 1u) != 0;
}

static inline void
hnsw_conc_mark_dead(HnswConcFilter *f, uint64_t node)
{
    if (!hnsw_conc_is_dead(f, node))
    {
        f->dead_bits[node >> 3] |= (uint8_t)(1u << (node & 7));
        f->n_dead++;
    }
}

static inline uint32_t
hnsw_conc_hash_u32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static inline bool
hnsw_conc_can_alloc(const HnswConcFilter *f, uint64_t add_bytes)
{
    return f->mem_bytes <= f->mem_budget_bytes &&
        add_bytes <= f->mem_budget_bytes - f->mem_bytes;
}

static inline void
hnsw_conc_mem_sub(uint64_t *counter, uint64_t bytes)
{
    if (*counter >= bytes)
        *counter -= bytes;
    else
        *counter = 0;
}

static void
hnsw_conc_filter_set_budget(HnswConcFilter *f, uint64_t budget_bytes)
{
    f->budget_explicit = true;
    f->mem_budget_bytes = budget_bytes;
}

static uint64_t
hnsw_conc_filter_estimate_bytes(const HnswConcFilter *f)
{
    uint64_t total = f ? f->mem_bytes : 0;
    uint64_t n_live;
    uint64_t cap;
    uint64_t tmp = 0;

    if (!f || f->n_dead == 0 || f->n_orig <= f->n_dead)
        return total;
    n_live = f->n_orig - f->n_dead;
    if (!hnsw_add_u64(total, f->n_orig, &total))
        return UINT64_MAX;
    if (!hnsw_mul_u64(f->n_dead, sizeof(HnswConcDeadEntry), &tmp) ||
        !hnsw_add_u64(total, tmp, &total))
        return UINT64_MAX;
    cap = 16;
    while (cap < f->n_dead * 2 && cap < (UINT64_C(1) << 31))
        cap <<= 1;
    if (!hnsw_mul_u64(cap, 2ULL * sizeof(uint32_t), &tmp) ||
        !hnsw_add_u64(total, tmp, &total))
        return UINT64_MAX;
    if (!hnsw_mul_u64(f->n_dead, (uint64_t)f->maxM0 * 2ULL * sizeof(uint32_t), &tmp) ||
        !hnsw_add_u64(total, tmp, &total))
        return UINT64_MAX;
    if (f->n_upper_levels > 0)
    {
        uint64_t upper_est = (n_live / (uint64_t)(f->m > 1 ? f->m : 2) + 64ULL) *
            2ULL * sizeof(uint32_t);

        if (!hnsw_add_u64(total, upper_est, &total))
            return UINT64_MAX;
    }
    return total;
}

static void
hnsw_conc_filter_free_upper_offsets(HnswConcFilter *f)
{
    if (!f || !f->upper_live_offsets)
        return;
    hnsw_conc_mem_sub(&f->mem_bytes,
                      (uint64_t)f->upper_live_offsets_cap * sizeof(uint64_t));
    free(f->upper_live_offsets);
    f->upper_live_offsets = NULL;
    f->upper_live_offsets_cap = 0;
}

static void
hnsw_conc_filter_free(HnswConcFilter *f)
{
    if (!f)
        return;
    if (f->dead_entries)
    {
        for (uint64_t i = 0; i < f->dead_filled; i++)
        {
            HnswConcDeadEntry *de = &f->dead_entries[i];

            free(de->lv0_live);
            free(de->lv0_dead);
            if (de->upper_live)
            {
                for (int lv = 0; lv < de->level; lv++)
                    free(de->upper_live[lv]);
                free(de->upper_live);
            }
            if (de->upper_dead)
            {
                for (int lv = 0; lv < de->level; lv++)
                    free(de->upper_dead[lv]);
                free(de->upper_dead);
            }
            free(de->upper_live_counts);
            free(de->upper_live_caps);
            free(de->upper_dead_counts);
            free(de->upper_dead_caps);
        }
        free(f->dead_entries);
    }
    free(f->dead_hash_keys);
    free(f->dead_hash_vals);
    if (f->upper_live_nodes)
    {
        for (int lv = 0; lv < f->n_upper_levels; lv++)
            free(f->upper_live_nodes[lv]);
        free(f->upper_live_nodes);
    }
    free(f->upper_live_counts);
    free(f->upper_live_totals);
    free(f->upper_live_caps);
    free(f->upper_peer0);
    free(f->upper_peer1);
    free(f->upper_live_offsets);
    free(f->upper_patches);
    free(f->node_levels);
    free(f->dead_bits);
    memset(f, 0, sizeof(*f));
}

static void
hnsw_conc_filter_init(HnswConcFilter *f, uint64_t n_orig, int m, int maxM0,
                      int orig_maxlevel, uint32_t orig_entry)
{
    size_t bit_bytes;

    memset(f, 0, sizeof(*f));
    f->n_orig = n_orig;
    f->orig_entry = orig_entry;
    f->entry_node = orig_entry;
    f->m = m;
    f->maxM0 = maxM0;
    f->n_upper_levels = orig_maxlevel > 0 ? orig_maxlevel : 0;
    f->mem_budget_bytes = hnsw_work_mem_budget_bytes();
    bit_bytes = (size_t)((n_orig + 7) / 8);
    if (bit_bytes == 0)
        bit_bytes = 1;
    f->dead_bits = (uint8_t *)calloc(bit_bytes, 1);
    if (!f->dead_bits)
        ereport(ERROR, (errmsg("pg_cuvs: out of memory for concurrent source bitset")));
    f->mem_bytes = (uint64_t)bit_bytes;
}

static bool
hnsw_conc_upper_list_contains(const uint32_t *arr, uint32_t count,
                              uint32_t target, uint32_t *idx_out)
{
    uint32_t lo = 0;
    uint32_t hi = count;

    while (lo < hi)
    {
        uint32_t mid = lo + ((hi - lo) >> 1);

        if (arr[mid] == target)
        {
            if (idx_out)
                *idx_out = mid;
            return true;
        }
        if (arr[mid] < target)
            lo = mid + 1;
        else
            hi = mid;
    }
    return false;
}

static uint8_t
hnsw_conc_live_node_level(const HnswConcFilter *f, uint32_t node)
{
    uint8_t lv = 0;

    if (f->node_levels)
        return f->node_levels[node];
    if (f->upper_live_truncated || !f->upper_live_nodes || !f->upper_live_counts)
        return f->max_level;
    for (int l = 1; l <= (int)f->max_level && l <= f->n_upper_levels; l++)
    {
        if (hnsw_conc_upper_list_contains(f->upper_live_nodes[l - 1],
                                          f->upper_live_counts[l - 1],
                                          node, NULL))
            lv = (uint8_t)l;
        else
            break;
    }
    return lv;
}

static void
hnsw_conc_filter_prepare_dead_tables(HnswConcFilter *f)
{
    uint64_t cap = 0;
    uint64_t want;
    uint64_t rem;
    uint64_t upper_reserve = 0;
    uint64_t dead_rem;
    uint64_t lv0_pair;

    if (!f->budget_explicit)
        f->mem_budget_bytes = hnsw_work_mem_budget_bytes();
    f->n_live = f->n_orig - f->n_dead;
    f->max_level = 0;
    f->last_live_node = 0;
    f->dead_entry_cap = 0;
    f->orig_entry_recorded = false;
    f->upper_live_truncated = false;
    if (f->n_dead == 0 || f->n_live == 0)
        return;

    if (f->n_upper_levels > 0)
    {
        uint64_t meta_bytes = (uint64_t)f->n_upper_levels *
            (sizeof(uint32_t) * 5ULL + sizeof(uint32_t *));

        f->upper_live_counts = (uint32_t *)calloc((size_t)f->n_upper_levels, sizeof(uint32_t));
        f->upper_live_totals = (uint32_t *)calloc((size_t)f->n_upper_levels, sizeof(uint32_t));
        f->upper_live_caps = (uint32_t *)calloc((size_t)f->n_upper_levels, sizeof(uint32_t));
        f->upper_live_nodes = (uint32_t **)calloc((size_t)f->n_upper_levels, sizeof(uint32_t *));
        f->upper_peer0 = (uint32_t *)malloc((size_t)f->n_upper_levels * sizeof(uint32_t));
        f->upper_peer1 = (uint32_t *)malloc((size_t)f->n_upper_levels * sizeof(uint32_t));
        if (!f->upper_live_counts || !f->upper_live_totals || !f->upper_live_caps ||
            !f->upper_live_nodes || !f->upper_peer0 || !f->upper_peer1)
            ereport(ERROR, (errmsg("pg_cuvs: out of memory for concurrent upper-level lists")));
        for (int lv = 0; lv < f->n_upper_levels; lv++)
        {
            f->upper_peer0[lv] = UINT32_MAX;
            f->upper_peer1[lv] = UINT32_MAX;
        }
        f->mem_bytes += meta_bytes;
        /* Reserve headroom for upper_live_nodes before sizing dead_entries. */
        upper_reserve = ((f->n_live / (uint64_t)(f->m > 1 ? f->m : 2)) +
                         (uint64_t)f->n_upper_levels * 16ULL) * sizeof(uint32_t);
    }

    if (hnsw_conc_can_alloc(f, f->n_orig))
    {
        f->node_levels = (uint8_t *)calloc((size_t)f->n_orig, sizeof(uint8_t));
        if (f->node_levels)
            f->mem_bytes += f->n_orig;
    }

    rem = (f->mem_bytes < f->mem_budget_bytes)
        ? (f->mem_budget_bytes - f->mem_bytes) : 0;
    dead_rem = (rem > upper_reserve) ? (rem - upper_reserve) : 0;
    lv0_pair = (uint64_t)(f->maxM0 > 0 ? f->maxM0 : 0) * 2ULL * sizeof(uint32_t);
    want = f->n_dead;
    while (want > 0)
    {
        uint64_t table_bytes = 0;
        uint64_t lv0_bytes = 0;
        uint64_t total_need = 0;

        cap = 16;
        while (cap < want * 2 && cap < (UINT64_C(1) << 31))
            cap <<= 1;
        if (hnsw_mul_u64(want, sizeof(HnswConcDeadEntry), &table_bytes) &&
            hnsw_add_u64(table_bytes, cap * 2ULL * sizeof(uint32_t), &table_bytes))
        {
            if (hnsw_mul_u64(want, lv0_pair, &lv0_bytes) &&
                hnsw_add_u64(table_bytes, lv0_bytes, &total_need) &&
                total_need <= dead_rem && table_bytes <= SIZE_MAX)
                break;
            if (want == 1 && table_bytes <= dead_rem && table_bytes <= SIZE_MAX)
                break;
        }
        {
            uint64_t per_entry = sizeof(HnswConcDeadEntry) + lv0_pair + 16ULL;
            uint64_t est = (per_entry > 0) ? (dead_rem / per_entry) : 0;

            if (est >= want)
                want >>= 1;
            else if (est > 0)
                want = est;
            else if (want > 1)
                want = 1;
            else
                want = 0;
        }
    }

    if (want == 0)
        return;

    f->dead_entries = (HnswConcDeadEntry *)calloc((size_t)want,
                                                  sizeof(HnswConcDeadEntry));
    f->dead_hash_mask = (uint32_t)(cap - 1);
    f->dead_hash_keys = (uint32_t *)malloc((size_t)cap * sizeof(uint32_t));
    f->dead_hash_vals = (uint32_t *)malloc((size_t)cap * sizeof(uint32_t));
    if (!f->dead_entries || !f->dead_hash_keys || !f->dead_hash_vals)
        ereport(ERROR, (errmsg("pg_cuvs: out of memory for concurrent dead-node table")));
    for (uint64_t i = 0; i < cap; i++)
    {
        f->dead_hash_keys[i] = UINT32_MAX;
        f->dead_hash_vals[i] = UINT32_MAX;
    }
    f->dead_entry_cap = want;
    {
        uint64_t table_bytes = want * sizeof(HnswConcDeadEntry) +
            cap * 2ULL * sizeof(uint32_t);
        f->mem_bytes += table_bytes;
        f->dead_mem_bytes += table_bytes;
    }
}

static const HnswConcDeadEntry *
hnsw_conc_find_dead(const HnswConcFilter *f, uint32_t node)
{
    uint32_t slot;

    if (!f || !f->dead_hash_keys || f->dead_filled == 0)
        return NULL;
    slot = hnsw_conc_hash_u32(node) & f->dead_hash_mask;
    for (;;)
    {
        uint32_t key = f->dead_hash_keys[slot];

        if (key == node)
            return &f->dead_entries[f->dead_hash_vals[slot]];
        if (key == UINT32_MAX)
            return NULL;
        slot = (slot + 1) & f->dead_hash_mask;
    }
}

static bool
hnsw_conc_vec_contains_u32(const uint32_t *arr, uint16_t count, uint32_t target)
{
    for (uint16_t i = 0; i < count; i++)
        if (arr[i] == target)
            return true;
    return false;
}

static bool
hnsw_conc_vec_contains_int(const int *arr, int count, int target)
{
    for (int i = 0; i < count; i++)
        if (arr[i] == target)
            return true;
    return false;
}

static void
hnsw_conc_filter_record_live_level(HnswConcFilter *f, uint32_t node, uint8_t level)
{
    if (level > f->max_level)
        f->max_level = level;
    f->last_live_node = node;
    if (node == f->orig_entry)
        f->orig_entry_level = level;
    if (f->node_levels)
        f->node_levels[node] = level;
    if (f->n_dead == 0 || !f->upper_live_nodes)
        return;
    for (int lv = 1; lv <= (int)level && lv <= f->n_upper_levels; lv++)
    {
        int idx = lv - 1;

        f->upper_live_totals[idx]++;
        if (f->upper_peer0[idx] == UINT32_MAX)
            f->upper_peer0[idx] = node;
        else if (f->upper_peer1[idx] == UINT32_MAX)
            f->upper_peer1[idx] = node;

        if (f->upper_live_truncated)
            continue;
        if (f->upper_live_counts[idx] == f->upper_live_caps[idx])
        {
            uint32_t old_cap = f->upper_live_caps[idx];
            uint32_t new_cap = old_cap ? old_cap * 2 : 16;
            uint64_t delta_bytes = (uint64_t)(new_cap - old_cap) * sizeof(uint32_t);
            uint32_t *grown;

            if (!hnsw_conc_can_alloc(f, delta_bytes))
            {
                f->upper_live_truncated = true;
                continue;
            }
            grown = (uint32_t *)realloc(f->upper_live_nodes[idx],
                                        (size_t)new_cap * sizeof(uint32_t));
            if (!grown)
            {
                f->upper_live_truncated = true;
                continue;
            }
            f->upper_live_nodes[idx] = grown;
            f->upper_live_caps[idx] = new_cap;
            f->mem_bytes += delta_bytes;
        }
        f->upper_live_nodes[idx][f->upper_live_counts[idx]++] = node;
    }
}

static void
hnsw_conc_filter_record_live_offset(HnswConcFilter *f, uint64_t links_start)
{
    uint32_t idx;

    if (!f || f->n_dead == 0 || f->upper_offsets_disabled ||
        !f->upper_live_counts || f->upper_live_counts[0] == 0)
        return;
    idx = f->upper_live_counts[0] - 1;
    if (idx >= f->upper_live_offsets_cap)
    {
        uint32_t old_cap = f->upper_live_offsets_cap;
        uint32_t new_cap = old_cap ? old_cap * 2 : 64;
        uint64_t delta_bytes;
        uint64_t *grown;

        while (new_cap <= idx)
            new_cap *= 2;
        delta_bytes = (uint64_t)(new_cap - old_cap) * sizeof(uint64_t);
        if (!hnsw_conc_can_alloc(f, delta_bytes))
        {
            hnsw_conc_filter_free_upper_offsets(f);
            f->upper_offsets_disabled = true;
            return;
        }
        grown = (uint64_t *)realloc(f->upper_live_offsets,
                                    (size_t)new_cap * sizeof(uint64_t));
        if (!grown)
        {
            hnsw_conc_filter_free_upper_offsets(f);
            f->upper_offsets_disabled = true;
            return;
        }
        f->upper_live_offsets = grown;
        f->upper_live_offsets_cap = new_cap;
        f->mem_bytes += delta_bytes;
    }
    f->upper_live_offsets[idx] = links_start;
}

static void
hnsw_conc_filter_record_dead(HnswConcFilter *f, uint32_t node, uint8_t level,
                             const int *lv0_links, int lv0_count,
                             int *const *upper_links, const int *upper_counts)
{
    uint32_t idx;
    uint32_t slot;
    HnswConcDeadEntry *de;
    bool reserve_for_ep;
    uint64_t limit;

    if (node == f->orig_entry)
        f->orig_entry_level = level;
    if (f->node_levels)
        f->node_levels[node] = level;
    if (f->n_live == 0 || !f->dead_entries || f->dead_entry_cap == 0)
        return;
    reserve_for_ep = hnsw_conc_is_dead(f, f->orig_entry) &&
        !f->orig_entry_recorded && node != f->orig_entry;
    limit = reserve_for_ep ? (f->dead_entry_cap - 1) : f->dead_entry_cap;
    if (f->dead_filled >= limit)
        return;
    if (node == f->orig_entry)
        f->orig_entry_recorded = true;

    idx = (uint32_t)f->dead_filled++;
    de = &f->dead_entries[idx];
    de->node = node;
    de->level = level;

    slot = hnsw_conc_hash_u32(node) & f->dead_hash_mask;
    while (f->dead_hash_keys[slot] != UINT32_MAX)
        slot = (slot + 1) & f->dead_hash_mask;
    f->dead_hash_keys[slot] = node;
    f->dead_hash_vals[slot] = idx;

    if (lv0_count > 0 && lv0_links)
    {
        uint16_t live_cap = (uint16_t)(f->maxM0 > lv0_count ? f->maxM0 : lv0_count);
        uint64_t live_bytes = (uint64_t)live_cap * sizeof(uint32_t);
        uint64_t dead_bytes = (uint64_t)lv0_count * sizeof(uint32_t);

        if (hnsw_conc_can_alloc(f, live_bytes))
        {
            de->lv0_live = (uint32_t *)malloc((size_t)live_bytes);
            if (de->lv0_live)
            {
                de->lv0_live_cap = live_cap;
                f->mem_bytes += live_bytes;
                f->dead_mem_bytes += live_bytes;
            }
        }
        if (hnsw_conc_can_alloc(f, dead_bytes))
        {
            de->lv0_dead = (uint32_t *)malloc((size_t)dead_bytes);
            if (de->lv0_dead)
            {
                de->lv0_dead_cap = (uint16_t)lv0_count;
                f->mem_bytes += dead_bytes;
                f->dead_mem_bytes += dead_bytes;
            }
        }
        for (int i = 0; i < lv0_count; i++)
        {
            int nb = lv0_links[i];
            uint32_t unb;

            if (nb < 0 || (uint64_t)nb >= f->n_orig || (uint32_t)nb == node)
                continue;
            unb = (uint32_t)nb;
            if (hnsw_conc_is_dead(f, unb))
            {
                if (de->lv0_dead && de->lv0_dead_count < de->lv0_dead_cap &&
                    !hnsw_conc_vec_contains_u32(de->lv0_dead, de->lv0_dead_count, unb))
                    de->lv0_dead[de->lv0_dead_count++] = unb;
            }
            else if (de->lv0_live && de->lv0_live_count < de->lv0_live_cap &&
                     !hnsw_conc_vec_contains_u32(de->lv0_live, de->lv0_live_count, unb))
            {
                de->lv0_live[de->lv0_live_count++] = unb;
            }
        }
    }

    if (level > 0 && upper_links && upper_counts)
    {
        uint64_t meta_live = (uint64_t)level * (sizeof(uint16_t) * 2ULL + sizeof(uint32_t *));
        uint64_t meta_dead = (uint64_t)level * (sizeof(uint16_t) * 2ULL + sizeof(uint32_t *));

        if (hnsw_conc_can_alloc(f, meta_live))
        {
            de->upper_live_counts = (uint16_t *)calloc((size_t)level, sizeof(uint16_t));
            de->upper_live_caps = (uint16_t *)calloc((size_t)level, sizeof(uint16_t));
            de->upper_live = (uint32_t **)calloc((size_t)level, sizeof(uint32_t *));
            if (de->upper_live_counts && de->upper_live_caps && de->upper_live)
            {
                f->mem_bytes += meta_live;
                f->dead_mem_bytes += meta_live;
            }
            else
            {
                free(de->upper_live_counts); de->upper_live_counts = NULL;
                free(de->upper_live_caps); de->upper_live_caps = NULL;
                free(de->upper_live); de->upper_live = NULL;
            }
        }
        if (hnsw_conc_can_alloc(f, meta_dead))
        {
            de->upper_dead_counts = (uint16_t *)calloc((size_t)level, sizeof(uint16_t));
            de->upper_dead_caps = (uint16_t *)calloc((size_t)level, sizeof(uint16_t));
            de->upper_dead = (uint32_t **)calloc((size_t)level, sizeof(uint32_t *));
            if (de->upper_dead_counts && de->upper_dead_caps && de->upper_dead)
            {
                f->mem_bytes += meta_dead;
                f->dead_mem_bytes += meta_dead;
            }
            else
            {
                free(de->upper_dead_counts); de->upper_dead_counts = NULL;
                free(de->upper_dead_caps); de->upper_dead_caps = NULL;
                free(de->upper_dead); de->upper_dead = NULL;
            }
        }

        for (int lv = 0; lv < (int)level; lv++)
        {
            int cnt = upper_counts[lv];

            if (cnt <= 0 || !upper_links[lv])
                continue;
            {
                uint16_t live_cap = (uint16_t)(f->m > cnt ? f->m : cnt);
                uint64_t live_bytes = (uint64_t)live_cap * sizeof(uint32_t);
                uint64_t dead_bytes = (uint64_t)cnt * sizeof(uint32_t);

                if (de->upper_live && hnsw_conc_can_alloc(f, live_bytes))
                {
                    de->upper_live[lv] = (uint32_t *)malloc((size_t)live_bytes);
                    if (de->upper_live[lv])
                    {
                        de->upper_live_caps[lv] = live_cap;
                        f->mem_bytes += live_bytes;
                        f->dead_mem_bytes += live_bytes;
                    }
                }
                if (de->upper_dead && hnsw_conc_can_alloc(f, dead_bytes))
                {
                    de->upper_dead[lv] = (uint32_t *)malloc((size_t)dead_bytes);
                    if (de->upper_dead[lv])
                    {
                        de->upper_dead_caps[lv] = (uint16_t)cnt;
                        f->mem_bytes += dead_bytes;
                        f->dead_mem_bytes += dead_bytes;
                    }
                }
                for (int i = 0; i < cnt; i++)
                {
                    int nb = upper_links[lv][i];
                    uint32_t unb;

                    if (nb < 0 || (uint64_t)nb >= f->n_orig || (uint32_t)nb == node)
                        continue;
                    unb = (uint32_t)nb;
                    if (hnsw_conc_is_dead(f, unb))
                    {
                        if (de->upper_dead && de->upper_dead[lv] &&
                            de->upper_dead_counts[lv] < de->upper_dead_caps[lv] &&
                            !hnsw_conc_vec_contains_u32(de->upper_dead[lv],
                                                        de->upper_dead_counts[lv], unb))
                            de->upper_dead[lv][de->upper_dead_counts[lv]++] = unb;
                    }
                    else if (de->upper_live && de->upper_live[lv] &&
                             de->upper_live_counts[lv] < de->upper_live_caps[lv] &&
                             !hnsw_conc_vec_contains_u32(de->upper_live[lv],
                                                         de->upper_live_counts[lv], unb))
                    {
                        de->upper_live[lv][de->upper_live_counts[lv]++] = unb;
                    }
                }
            }
        }
    }
}

static void
hnsw_conc_filter_finalize(HnswConcFilter *f)
{
    if (!f || f->n_live == 0)
        return;
    if (f->n_dead == 0)
    {
        f->entry_node = f->orig_entry;
        f->entry_level = f->max_level;
        f->entry_replaced = false;
        return;
    }

    /* Enforce level >= lv on every dead node's recorded upper live neighbors,
     * then perform two-pass transitive closure across dead-to-dead chains. */
    for (uint64_t i = 0; i < f->dead_filled; i++)
    {
        HnswConcDeadEntry *de = &f->dead_entries[i];

        if (de->upper_live)
        {
            for (int lv = 0; lv < (int)de->level; lv++)
            {
                uint16_t keep = 0;

                if (!de->upper_live[lv])
                    continue;
                for (uint16_t j = 0; j < de->upper_live_counts[lv]; j++)
                {
                    uint32_t w = de->upper_live[lv][j];

                    if (hnsw_conc_live_node_level(f, w) >= (uint8_t)(lv + 1))
                        de->upper_live[lv][keep++] = w;
                }
                de->upper_live_counts[lv] = keep;
            }
        }
    }

    for (int pass = 0; pass < 2; pass++)
    {
        bool changed = false;

        for (uint64_t i = 0; i < f->dead_filled; i++)
        {
            HnswConcDeadEntry *de = &f->dead_entries[i];

            if (de->lv0_dead_count > 0 && de->lv0_live_count < (uint16_t)f->maxM0)
            {
                if (!de->lv0_live)
                {
                    uint64_t need = (uint64_t)f->maxM0 * sizeof(uint32_t);

                    if (hnsw_conc_can_alloc(f, need))
                    {
                        de->lv0_live = (uint32_t *)malloc((size_t)need);
                        if (de->lv0_live)
                        {
                            de->lv0_live_cap = (uint16_t)f->maxM0;
                            f->mem_bytes += need;
                            f->dead_mem_bytes += need;
                        }
                    }
                }
                if (de->lv0_live)
                {
                    uint16_t cap_lim = de->lv0_live_cap < (uint16_t)f->maxM0
                        ? de->lv0_live_cap : (uint16_t)f->maxM0;

                    for (uint16_t j = 0;
                         j < de->lv0_dead_count && de->lv0_live_count < cap_lim;
                         j++)
                    {
                        const HnswConcDeadEntry *d2 = hnsw_conc_find_dead(f, de->lv0_dead[j]);

                        if (!d2 || !d2->lv0_live)
                            continue;
                        for (uint16_t k = 0;
                             k < d2->lv0_live_count && de->lv0_live_count < cap_lim;
                             k++)
                        {
                            uint32_t w = d2->lv0_live[k];

                            if (w != de->node &&
                                !hnsw_conc_vec_contains_u32(de->lv0_live, de->lv0_live_count, w))
                            {
                                de->lv0_live[de->lv0_live_count++] = w;
                                changed = true;
                            }
                        }
                    }
                }
            }
            if (de->upper_dead && de->upper_live)
            {
                for (int lv = 0; lv < (int)de->level; lv++)
                {
                    uint16_t cap_lim;

                    if (de->upper_dead_counts[lv] == 0 ||
                        de->upper_live_counts[lv] >= (uint16_t)f->m)
                        continue;
                    if (!de->upper_live[lv])
                    {
                        uint64_t need = (uint64_t)f->m * sizeof(uint32_t);

                        if (hnsw_conc_can_alloc(f, need))
                        {
                            de->upper_live[lv] = (uint32_t *)malloc((size_t)need);
                            if (de->upper_live[lv])
                            {
                                de->upper_live_caps[lv] = (uint16_t)f->m;
                                f->mem_bytes += need;
                                f->dead_mem_bytes += need;
                            }
                        }
                    }
                    if (!de->upper_live[lv])
                        continue;
                    cap_lim = de->upper_live_caps[lv] < (uint16_t)f->m
                        ? de->upper_live_caps[lv] : (uint16_t)f->m;
                    for (uint16_t j = 0;
                         j < de->upper_dead_counts[lv] && de->upper_live_counts[lv] < cap_lim;
                         j++)
                    {
                        const HnswConcDeadEntry *d2 = hnsw_conc_find_dead(f, de->upper_dead[lv][j]);

                        if (!d2 || (int)d2->level <= lv || !d2->upper_live || !d2->upper_live[lv])
                            continue;
                        for (uint16_t k = 0;
                             k < d2->upper_live_counts[lv] && de->upper_live_counts[lv] < cap_lim;
                             k++)
                        {
                            uint32_t w = d2->upper_live[lv][k];

                            if (w != de->node &&
                                hnsw_conc_live_node_level(f, w) >= (uint8_t)(lv + 1) &&
                                !hnsw_conc_vec_contains_u32(de->upper_live[lv],
                                                            de->upper_live_counts[lv], w))
                            {
                                de->upper_live[lv][de->upper_live_counts[lv]++] = w;
                                changed = true;
                            }
                        }
                    }
                }
            }
        }
        if (!changed)
            break;
    }

    for (uint64_t i = 0; i < f->dead_filled; i++)
    {
        HnswConcDeadEntry *de = &f->dead_entries[i];

        if (de->lv0_dead)
        {
            uint64_t freed = (uint64_t)de->lv0_dead_cap * sizeof(uint32_t);
            free(de->lv0_dead);
            de->lv0_dead = NULL;
            de->lv0_dead_count = 0;
            de->lv0_dead_cap = 0;
            hnsw_conc_mem_sub(&f->mem_bytes, freed);
            hnsw_conc_mem_sub(&f->dead_mem_bytes, freed);
        }
        if (de->upper_dead)
        {
            uint64_t meta_dead = (uint64_t)de->level * (sizeof(uint16_t) * 2ULL + sizeof(uint32_t *));

            for (int lv = 0; lv < (int)de->level; lv++)
            {
                if (de->upper_dead[lv])
                {
                    uint64_t freed = (uint64_t)de->upper_dead_caps[lv] * sizeof(uint32_t);
                    free(de->upper_dead[lv]);
                    hnsw_conc_mem_sub(&f->mem_bytes, freed);
                    hnsw_conc_mem_sub(&f->dead_mem_bytes, freed);
                }
            }
            free(de->upper_dead);
            de->upper_dead = NULL;
            free(de->upper_dead_counts);
            de->upper_dead_counts = NULL;
            free(de->upper_dead_caps);
            de->upper_dead_caps = NULL;
            hnsw_conc_mem_sub(&f->mem_bytes, meta_dead);
            hnsw_conc_mem_sub(&f->dead_mem_bytes, meta_dead);
        }
    }

    /* Resolve entrypoint: keep original if live, else pick highest-level live
     * neighbor of the old entrypoint or the first live node at max_level. */
    if (!hnsw_conc_is_dead(f, f->orig_entry))
    {
        f->entry_node = f->orig_entry;
        f->entry_level = f->orig_entry_level;
        f->entry_replaced = false;
    }
    else
    {
        const HnswConcDeadEntry *old_ep = hnsw_conc_find_dead(f, f->orig_entry);
        uint32_t chosen = UINT32_MAX;

        f->entry_replaced = true;
        f->entry_level = f->max_level;
        if (f->max_level >= 1)
        {
            if (old_ep)
            {
                int top = (int)old_ep->level < (int)f->max_level
                    ? (int)old_ep->level : (int)f->max_level;

                for (int lv = top; lv >= 1 && chosen == UINT32_MAX; lv--)
                {
                    if (!old_ep->upper_live || !old_ep->upper_live[lv - 1])
                        continue;
                    for (uint16_t j = 0; j < old_ep->upper_live_counts[lv - 1]; j++)
                    {
                        uint32_t w = old_ep->upper_live[lv - 1][j];

                        if (hnsw_conc_live_node_level(f, w) == f->max_level)
                        {
                            chosen = w;
                            break;
                        }
                    }
                }
                for (uint16_t j = 0; j < old_ep->lv0_live_count && chosen == UINT32_MAX; j++)
                {
                    uint32_t w = old_ep->lv0_live[j];

                    if (hnsw_conc_live_node_level(f, w) == f->max_level)
                        chosen = w;
                }
            }
            if (chosen == UINT32_MAX &&
                f->upper_peer0 &&
                f->upper_peer0[f->max_level - 1] != UINT32_MAX)
                chosen = f->upper_peer0[f->max_level - 1];
        }
        else
        {
            if (old_ep && old_ep->lv0_live && old_ep->lv0_live_count > 0)
                chosen = old_ep->lv0_live[0];
            if (chosen == UINT32_MAX)
            {
                for (uint64_t u = 0; u < f->n_orig; u++)
                {
                    if (!hnsw_conc_is_dead(f, u))
                    {
                        chosen = (uint32_t)u;
                        break;
                    }
                }
            }
        }
        if (chosen == UINT32_MAX)
            ereport(ERROR, (errmsg("pg_cuvs: could not select a live HNSW entrypoint")));
        f->entry_node = chosen;
    }
}

static int
hnsw_conc_cmp_upper_patch(const void *a, const void *b)
{
    const HnswConcUpperPatch *pa = (const HnswConcUpperPatch *)a;
    const HnswConcUpperPatch *pb = (const HnswConcUpperPatch *)b;

    if (pa->node != pb->node)
        return pa->node < pb->node ? -1 : 1;
    if (pa->level != pb->level)
        return pa->level < pb->level ? -1 : 1;
    if (pa->seq != pb->seq)
        return pa->seq < pb->seq ? -1 : 1;
    return 0;
}

static size_t
hnsw_conc_find_upper_patch_start(const HnswConcFilter *f, uint32_t node, int lv)
{
    size_t lo = 0;
    size_t hi;

    if (!f || !f->upper_patches || f->upper_patch_count == 0)
        return SIZE_MAX;
    hi = f->upper_patch_count;
    while (lo < hi)
    {
        size_t mid = lo + ((hi - lo) >> 1);
        const HnswConcUpperPatch *p = &f->upper_patches[mid];

        if (p->node < node || (p->node == node && (int)p->level < lv))
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < f->upper_patch_count &&
        f->upper_patches[lo].node == node &&
        (int)f->upper_patches[lo].level == lv)
        return lo;
    return SIZE_MAX;
}

static void
hnsw_conc_apply_upper_patches(const HnswConcFilter *f, uint32_t node, int lv, int m,
                              int *out, int *out_n)
{
    size_t idx = hnsw_conc_find_upper_patch_start(f, node, lv);

    if (idx == SIZE_MAX)
        return;
    for (; idx < f->upper_patch_count; idx++)
    {
        const HnswConcUpperPatch *p = &f->upper_patches[idx];

        if (p->node != node || (int)p->level != lv)
            break;
        if (p->target == node || hnsw_conc_vec_contains_int(out, *out_n, (int)p->target))
            continue;
        if ((int)p->slot < *out_n)
            out[p->slot] = (int)p->target;
        else if (*out_n < m)
            out[(*out_n)++] = (int)p->target;
    }
}

static bool
hnsw_conc_record_upper_patch(HnswConcFilter *f, uint32_t node, uint16_t level,
                             uint16_t slot, uint32_t target, uint32_t seq,
                             uint64_t transient_bytes)
{
    if (f->upper_patch_count == f->upper_patch_cap)
    {
        size_t old_cap = f->upper_patch_cap;
        size_t new_cap = old_cap ? old_cap * 2 : 16;
        uint64_t delta_bytes = (uint64_t)(new_cap - old_cap) * sizeof(HnswConcUpperPatch);
        HnswConcUpperPatch *grown;

        if (!hnsw_conc_can_alloc(f, transient_bytes + delta_bytes))
            return false;
        grown = (HnswConcUpperPatch *)realloc(f->upper_patches,
                                              new_cap * sizeof(HnswConcUpperPatch));
        if (!grown)
            return false;
        f->upper_patches = grown;
        f->upper_patch_cap = new_cap;
        f->mem_bytes += delta_bytes;
    }
    f->upper_patches[f->upper_patch_count].node = node;
    f->upper_patches[f->upper_patch_count].level = level;
    f->upper_patches[f->upper_patch_count].slot = slot;
    f->upper_patches[f->upper_patch_count].target = target;
    f->upper_patches[f->upper_patch_count].seq = seq;
    f->upper_patch_count++;
    return true;
}

static void
hnsw_conc_repair_upper_level(const HnswConcFilter *f, uint32_t node, int lv, int m,
                             const int *orig_links, int orig_cnt,
                             bool apply_patches,
                             int *dst_links, int *dst_cnt)
{
    int lv_idx = lv - 1;
    bool is_new_ep = f->entry_replaced && node == f->entry_node;
    bool has_peers = lv <= f->n_upper_levels && f->upper_live_totals &&
        f->upper_live_totals[lv_idx] >= 2;
    bool has_patch = apply_patches &&
        hnsw_conc_find_upper_patch_start(f, node, lv) != SIZE_MAX;
    bool needs_repair = is_new_ep || (orig_cnt == 0 && has_peers) || has_patch;

    if (!needs_repair)
    {
        for (int i = 0; i < orig_cnt; i++)
        {
            int nb = orig_links[i];

            /* A repeated neighbor id also needs the canonical rewrite: the
             * reachability patch slots are chosen on this function's output
             * (apply_patches == false), and the write-time call (== true)
             * must see the same slot layout. */
            if (nb < 0 || (uint64_t)nb >= f->n_orig ||
                (uint32_t)nb == node || hnsw_conc_is_dead(f, (uint64_t)nb) ||
                hnsw_conc_live_node_level(f, (uint32_t)nb) < (uint8_t)lv ||
                hnsw_conc_vec_contains_int(orig_links, i, nb))
            {
                needs_repair = true;
                break;
            }
        }
    }
    if (!needs_repair)
    {
        if (dst_links && orig_links && dst_links != orig_links && orig_cnt > 0)
            memcpy(dst_links, orig_links, (size_t)orig_cnt * sizeof(int));
        *dst_cnt = orig_cnt;
        return;
    }

    {
        int out_stack[256];
        uint32_t dead_stack[256];
        int *out = m <= 256 ? out_stack : (int *)malloc((size_t)m * sizeof(int));
        uint32_t *dead_nbs = (orig_cnt <= 256)
            ? dead_stack : (uint32_t *)malloc((size_t)orig_cnt * sizeof(uint32_t));
        int out_n = 0;
        int n_dead_nbs = 0;
        int target_cnt = orig_cnt > 0 ? (orig_cnt < m ? orig_cnt : m) : (has_peers ? 1 : 0);
        uint16_t max_rank = 0;

        if (!out || !dead_nbs)
        {
            if (out != out_stack) free(out);
            if (dead_nbs != dead_stack) free(dead_nbs);
            ereport(ERROR, (errmsg("pg_cuvs: out of memory repairing upper links")));
        }

        for (int i = 0; i < orig_cnt; i++)
        {
            int nb = orig_links[i];

            if (nb < 0 || (uint64_t)nb >= f->n_orig || (uint32_t)nb == node)
                continue;
            if (hnsw_conc_is_dead(f, (uint64_t)nb))
            {
                const HnswConcDeadEntry *de = hnsw_conc_find_dead(f, (uint32_t)nb);

                dead_nbs[n_dead_nbs++] = (uint32_t)nb;
                if (de && (int)de->level >= lv && de->upper_live_counts &&
                    de->upper_live_counts[lv_idx] > max_rank)
                    max_rank = de->upper_live_counts[lv_idx];
            }
            else if (hnsw_conc_live_node_level(f, (uint32_t)nb) >= (uint8_t)lv &&
                     out_n < m && !hnsw_conc_vec_contains_int(out, out_n, nb))
            {
                out[out_n++] = nb;
            }
        }

        for (uint16_t rank = 0; rank < max_rank && out_n < target_cnt; rank++)
        {
            for (int d = 0; d < n_dead_nbs && out_n < target_cnt; d++)
            {
                const HnswConcDeadEntry *de = hnsw_conc_find_dead(f, dead_nbs[d]);

                if (!de || (int)de->level < lv || !de->upper_live ||
                    !de->upper_live[lv_idx] || rank >= de->upper_live_counts[lv_idx])
                    continue;
                {
                    uint32_t w = de->upper_live[lv_idx][rank];

                    if (w != node && hnsw_conc_live_node_level(f, w) >= (uint8_t)lv &&
                        !hnsw_conc_vec_contains_int(out, out_n, (int)w))
                        out[out_n++] = (int)w;
                }
            }
        }

        /* A replacement entrypoint inherits the deleted entrypoint's live
         * upper links into any spare slots to preserve entry reachability. */
        if (is_new_ep && out_n < m)
        {
            const HnswConcDeadEntry *old_ep = hnsw_conc_find_dead(f, f->orig_entry);

            if (old_ep && (int)old_ep->level >= lv && old_ep->upper_live &&
                old_ep->upper_live[lv_idx])
            {
                for (uint16_t j = 0; j < old_ep->upper_live_counts[lv_idx] && out_n < m; j++)
                {
                    uint32_t w = old_ep->upper_live[lv_idx][j];

                    if (w != node && hnsw_conc_live_node_level(f, w) >= (uint8_t)lv &&
                        !hnsw_conc_vec_contains_int(out, out_n, (int)w))
                        out[out_n++] = (int)w;
                }
            }
        }

        /* Keep every upper-layer element linked when peers exist at this level. */
        if (out_n == 0 && has_peers)
        {
            uint32_t peers = f->upper_live_counts ? f->upper_live_counts[lv_idx] : 0;

            if (!f->upper_live_truncated && peers >= 2 && f->upper_live_nodes &&
                f->upper_live_nodes[lv_idx])
            {
                uint32_t start = (uint32_t)(((uint64_t)node * 2654435761ULL) % peers);

                for (uint32_t step = 0; step < peers; step++)
                {
                    uint32_t w = f->upper_live_nodes[lv_idx][(start + step) % peers];

                    if (w != node)
                    {
                        out[out_n++] = (int)w;
                        break;
                    }
                }
            }
            else if (f->upper_peer0 && f->upper_peer1)
            {
                uint32_t w = (f->upper_peer0[lv_idx] != node)
                    ? f->upper_peer0[lv_idx] : f->upper_peer1[lv_idx];

                if (w != UINT32_MAX && w != node)
                    out[out_n++] = (int)w;
            }
        }

        if (has_patch)
            hnsw_conc_apply_upper_patches(f, node, lv, m, out, &out_n);

        if (out_n > 0 && dst_links)
            memcpy(dst_links, out, (size_t)out_n * sizeof(int));
        *dst_cnt = out_n;

        if (out != out_stack) free(out);
        if (dead_nbs != dead_stack) free(dead_nbs);
    }
}

static void
hnsw_conc_repair_elem(const HnswConcFilter *f, uint32_t node, int m, ElemDesc *elem)
{
    int maxM0 = 2 * m;
    int lv0_target;
    bool lv0_needs_repair = false;

    if (!f || f->n_dead == 0 || f->n_live == 0)
        return;

    lv0_target = (f->n_live - 1 < (uint64_t)maxM0)
        ? (int)(f->n_live - 1) : maxM0;

    /* Fast path for level 0: skip when every slot is valid, live, and full. */
    if (elem->lv0_count < lv0_target || elem->lv0_count > maxM0)
        lv0_needs_repair = true;
    else
    {
        for (int i = 0; i < elem->lv0_count; i++)
        {
            int nb = elem->lv0_links[i];

            if (nb < 0 || (uint64_t)nb >= f->n_orig ||
                (uint32_t)nb == node || hnsw_conc_is_dead(f, (uint64_t)nb))
            {
                lv0_needs_repair = true;
                break;
            }
        }
    }

    if (lv0_needs_repair)
    {
        int out_stack[256];
        uint32_t dead_stack[256];
        int *out = maxM0 <= 256 ? out_stack : (int *)malloc((size_t)maxM0 * sizeof(int));
        uint32_t *dead_nbs = (elem->lv0_count <= 256)
            ? dead_stack : (uint32_t *)malloc((size_t)elem->lv0_count * sizeof(uint32_t));
        int out_n = 0;
        int n_dead_nbs = 0;
        uint16_t max_rank = 0;

        if (!out || !dead_nbs)
        {
            if (out != out_stack) free(out);
            if (dead_nbs != dead_stack) free(dead_nbs);
            ereport(ERROR, (errmsg("pg_cuvs: out of memory repairing level-0 links")));
        }

        for (int i = 0; i < elem->lv0_count; i++)
        {
            int nb = elem->lv0_links[i];

            if (nb < 0 || (uint64_t)nb >= f->n_orig || (uint32_t)nb == node)
                continue;
            if (hnsw_conc_is_dead(f, (uint64_t)nb))
            {
                const HnswConcDeadEntry *de = hnsw_conc_find_dead(f, (uint32_t)nb);

                dead_nbs[n_dead_nbs++] = (uint32_t)nb;
                if (de && de->lv0_live_count > max_rank)
                    max_rank = de->lv0_live_count;
            }
            else if (out_n < lv0_target && !hnsw_conc_vec_contains_int(out, out_n, nb))
            {
                out[out_n++] = nb;
            }
        }

        /* Round-robin nearest-first 2-hop substitution from removed dead neighbors. */
        for (uint16_t rank = 0; rank < max_rank && out_n < lv0_target; rank++)
        {
            for (int d = 0; d < n_dead_nbs && out_n < lv0_target; d++)
            {
                const HnswConcDeadEntry *de = hnsw_conc_find_dead(f, dead_nbs[d]);

                if (!de || !de->lv0_live || rank >= de->lv0_live_count)
                    continue;
                {
                    int w = (int)de->lv0_live[rank];

                    if ((uint32_t)w != node && !hnsw_conc_vec_contains_int(out, out_n, w))
                        out[out_n++] = w;
                }
            }
        }

        /* Fallback if 2-hop candidates were exhausted before reaching lv0_target. */
        if (out_n < lv0_target)
        {
            for (uint64_t step = 1; step < f->n_orig && out_n < lv0_target; step++)
            {
                uint32_t w = (uint32_t)(((uint64_t)node + step) % f->n_orig);

                if (w != node && !hnsw_conc_is_dead(f, w) &&
                    !hnsw_conc_vec_contains_int(out, out_n, (int)w))
                    out[out_n++] = (int)w;
            }
        }

        if (out_n > 0 && !elem->lv0_links)
        {
            elem->lv0_links = (int *)malloc((size_t)maxM0 * sizeof(int));
            if (!elem->lv0_links)
            {
                if (out != out_stack) free(out);
                if (dead_nbs != dead_stack) free(dead_nbs);
                ereport(ERROR, (errmsg("pg_cuvs: out of memory allocating repaired level-0 links")));
            }
        }
        if (out_n > 0)
            memcpy(elem->lv0_links, out, (size_t)out_n * sizeof(int));
        elem->lv0_count = out_n;

        if (out != out_stack) free(out);
        if (dead_nbs != dead_stack) free(dead_nbs);
    }

    /* Upper levels (1 .. elem->level): maintain pgvector's w.level >= lv
     * invariant, per-node linkage (level1_unlinked = 0), and reachability patches. */
    for (int lv = 1; lv <= elem->level; lv++)
    {
        int lv_idx = lv - 1;
        int orig_cnt = (elem->upper_counts && elem->upper_links && elem->upper_links[lv_idx])
            ? elem->upper_counts[lv_idx] : 0;
        const int *orig_links = (elem->upper_links && elem->upper_links[lv_idx])
            ? elem->upper_links[lv_idx] : NULL;
        int *dst_links = (elem->upper_links && elem->upper_links[lv_idx])
            ? elem->upper_links[lv_idx] : NULL;
        int out_n = orig_cnt;

        hnsw_conc_repair_upper_level(f, node, lv, m, orig_links, orig_cnt,
                                     true, dst_links, &out_n);
        if (elem->upper_counts)
            elem->upper_counts[lv_idx] = out_n;
    }
}

typedef bool (*HnswConcUpperFetchFn)(void *ctx, uint32_t node, int lv, int m,
                                     int *out_links, int *out_cnt);

typedef struct HnswConcReachScratch
{
    uint8_t  *reached;
    uint32_t *queue;
    int      *deg;
    uint64_t *tree_mask;
    int      *link_buf;
    bool      link_heap;
} HnswConcReachScratch;

/* Top-down reachability repair across upper levels max_level..1.
 * Guarantees that every live node with level >= lv is reachable from
 * (entry_node, entry_level) via descending upper-layer edges whenever the
 * O(upper_nodes) BFS scratch fits within f->mem_budget_bytes. */
static void
hnsw_conc_ensure_upper_reachability_core(HnswConcFilter *f, int m,
                                         HnswConcUpperFetchFn fetch_fn,
                                         void *fetch_ctx)
{
    volatile HnswConcReachScratch sc;
    int link_stack[256];
    uint32_t patch_seq = 0;

    if (!f || f->n_dead == 0 || f->n_live == 0 || f->max_level == 0 ||
        m <= 0 || f->upper_live_truncated ||
        !f->upper_live_nodes || !f->upper_live_counts)
        return;

    memset((void *)&sc, 0, sizeof(sc));
    if (m <= 256)
    {
        sc.link_buf = link_stack;
        sc.link_heap = false;
    }
    else
    {
        sc.link_buf = (int *)malloc((size_t)m * sizeof(int));
        if (!sc.link_buf)
            return;
        sc.link_heap = true;
    }

    PG_TRY();
    {
        HnswConcReachScratch *s = (HnswConcReachScratch *)&sc;
        size_t mask_words = ((size_t)m + 63u) / 64u;

        for (int lv = (int)f->max_level; lv >= 1; lv--)
        {
            int lv_idx = lv - 1;
            uint32_t u_cnt = (lv <= f->n_upper_levels) ? f->upper_live_counts[lv_idx] : 0;
            const uint32_t *nodes = (lv <= f->n_upper_levels) ? f->upper_live_nodes[lv_idx] : NULL;
            uint64_t per_node;
            uint64_t scratch_bytes = 0;
            uint32_t qhead = 0;
            uint32_t qtail = 0;
            uint32_t scan_vi = 0;
            uint32_t free_qpos = 0;
            uint32_t replace_qpos = 0;

            if (u_cnt <= 1 || !nodes)
                continue;
            per_node = 1ULL + sizeof(uint32_t) + sizeof(int) +
                (uint64_t)mask_words * sizeof(uint64_t);
            if (!hnsw_mul_u64(u_cnt, per_node, &scratch_bytes) ||
                scratch_bytes > SIZE_MAX ||
                !hnsw_conc_can_alloc(f, scratch_bytes))
                break;

            s->reached = (uint8_t *)calloc((size_t)u_cnt, 1);
            s->queue = (uint32_t *)malloc((size_t)u_cnt * sizeof(uint32_t));
            s->deg = (int *)malloc((size_t)u_cnt * sizeof(int));
            s->tree_mask = (uint64_t *)calloc((size_t)u_cnt * mask_words, sizeof(uint64_t));
            if (!s->reached || !s->queue || !s->deg || !s->tree_mask)
            {
                free(s->reached); s->reached = NULL;
                free(s->queue); s->queue = NULL;
                free(s->deg); s->deg = NULL;
                free(s->tree_mask); s->tree_mask = NULL;
                break;
            }
            for (uint32_t i = 0; i < u_cnt; i++)
                s->deg[i] = -1;

            if (lv == (int)f->max_level)
            {
                uint32_t ep_idx = 0;

                if (hnsw_conc_upper_list_contains(nodes, u_cnt, f->entry_node, &ep_idx))
                {
                    s->reached[ep_idx] = 1;
                    s->queue[qtail++] = ep_idx;
                }
            }
            else if (lv < f->n_upper_levels && f->upper_live_nodes[lv] &&
                     f->upper_live_counts[lv] > 0)
            {
                const uint32_t *hi_nodes = f->upper_live_nodes[lv];
                uint32_t hi_cnt = f->upper_live_counts[lv];
                uint32_t pos = 0;

                for (uint32_t h = 0; h < hi_cnt; h++)
                {
                    while (pos < u_cnt && nodes[pos] < hi_nodes[h])
                        pos++;
                    if (pos < u_cnt && nodes[pos] == hi_nodes[h] && !s->reached[pos])
                    {
                        s->reached[pos] = 1;
                        s->queue[qtail++] = pos;
                    }
                }
            }
            if (qtail == 0)
            {
                uint32_t ep_idx = 0;

                if (hnsw_conc_upper_list_contains(nodes, u_cnt, f->entry_node, &ep_idx))
                {
                    s->reached[ep_idx] = 1;
                    s->queue[qtail++] = ep_idx;
                }
            }

            for (;;)
            {
                uint32_t vi;
                uint32_t pi = u_cnt;
                uint16_t slot = 0;
                bool is_append = false;

                while (qhead < qtail)
                {
                    uint32_t ui = s->queue[qhead++];
                    int cnt = 0;

                    if ((qhead & 4095) == 0)
                        CHECK_FOR_INTERRUPTS();
                    if (!fetch_fn(fetch_ctx, nodes[ui], lv, m, s->link_buf, &cnt))
                        cnt = 0;
                    if (cnt < 0)
                        cnt = 0;
                    if (cnt > m)
                        cnt = m;
                    s->deg[ui] = cnt;
                    for (int k = 0; k < cnt; k++)
                    {
                        uint32_t yi = 0;

                        if (s->link_buf[k] < 0)
                            continue;
                        if (hnsw_conc_upper_list_contains(nodes, u_cnt,
                                                          (uint32_t)s->link_buf[k], &yi) &&
                            !s->reached[yi])
                        {
                            s->tree_mask[(size_t)ui * mask_words + ((size_t)k >> 6)] |=
                                (UINT64_C(1) << (k & 63));
                            s->reached[yi] = 1;
                            s->queue[qtail++] = yi;
                        }
                    }
                }

                while (scan_vi < u_cnt && s->reached[scan_vi])
                    scan_vi++;
                if (scan_vi >= u_cnt)
                    break;
                vi = scan_vi;

                /* Prefer a reached node with a free slot (< m). */
                while (free_qpos < qtail && s->deg[s->queue[free_qpos]] >= m)
                    free_qpos++;
                if (free_qpos < qtail)
                {
                    pi = s->queue[free_qpos];
                    slot = (uint16_t)s->deg[pi];
                    is_append = true;
                }
                else
                {
                    /* Every reached node has degree m: replace a non-tree edge. */
                    while (replace_qpos < qtail && pi == u_cnt)
                    {
                        uint32_t cand = s->queue[replace_qpos];
                        int k;

                        for (k = 0; k < s->deg[cand]; k++)
                        {
                            if ((s->tree_mask[(size_t)cand * mask_words + ((size_t)k >> 6)] &
                                 (UINT64_C(1) << (k & 63))) == 0)
                            {
                                pi = cand;
                                slot = (uint16_t)k;
                                break;
                            }
                        }
                        if (pi == u_cnt)
                            replace_qpos++;
                    }
                }
                if (pi == u_cnt)
                    break;
                if (!hnsw_conc_record_upper_patch(f, nodes[pi], (uint16_t)lv, slot,
                                                  nodes[vi], patch_seq++, scratch_bytes))
                    break;
                s->tree_mask[(size_t)pi * mask_words + ((size_t)slot >> 6)] |=
                    (UINT64_C(1) << (slot & 63));
                if (is_append)
                    s->deg[pi]++;
                s->reached[vi] = 1;
                s->queue[qtail++] = vi;
            }

            free(s->reached); s->reached = NULL;
            free(s->queue); s->queue = NULL;
            free(s->deg); s->deg = NULL;
            free(s->tree_mask); s->tree_mask = NULL;
        }
    }
    PG_FINALLY();
    {
        HnswConcReachScratch *s = (HnswConcReachScratch *)&sc;
        free(s->reached);
        free(s->queue);
        free(s->deg);
        free(s->tree_mask);
        if (s->link_heap)
            free(s->link_buf);
    }
    PG_END_TRY();

    if (f->upper_patch_count > 1)
        qsort(f->upper_patches, f->upper_patch_count,
              sizeof(HnswConcUpperPatch), hnsw_conc_cmp_upper_patch);
}

typedef struct HnswConcElemFetchCtx
{
    const ElemDesc *elems;
} HnswConcElemFetchCtx;

static bool
hnsw_conc_fetch_upper_elems(void *ctx, uint32_t node, int lv, int m,
                            int *out_links, int *out_cnt)
{
    const HnswConcElemFetchCtx *ec = (const HnswConcElemFetchCtx *)ctx;
    const ElemDesc *e = &ec->elems[node];
    int lv_idx = lv - 1;
    int cnt;

    if (lv > e->level || !e->upper_counts || !e->upper_links || !e->upper_links[lv_idx])
    {
        *out_cnt = 0;
        return true;
    }
    cnt = e->upper_counts[lv_idx];
    if (cnt > m)
        cnt = m;
    if (cnt > 0)
        memcpy(out_links, e->upper_links[lv_idx], (size_t)cnt * sizeof(int));
    *out_cnt = cnt;
    return true;
}

static void
hnsw_conc_ensure_upper_reachability_elems(HnswConcFilter *f, ElemDesc *elems, int m)
{
    HnswConcElemFetchCtx ctx;

    ctx.elems = elems;
    hnsw_conc_ensure_upper_reachability_core(f, m, hnsw_conc_fetch_upper_elems, &ctx);

    for (size_t i = 0; i < f->upper_patch_count; i++)
    {
        const HnswConcUpperPatch *p = &f->upper_patches[i];
        ElemDesc *e = &elems[p->node];
        int lv_idx = (int)p->level - 1;
        int cnt;

        if (lv_idx < 0 || lv_idx >= e->level)
            continue;
        if (!e->upper_links)
            e->upper_links = (int **)calloc((size_t)e->level, sizeof(int *));
        if (!e->upper_counts)
            e->upper_counts = (int *)calloc((size_t)e->level, sizeof(int));
        if (!e->upper_links || !e->upper_counts)
            ereport(ERROR, (errmsg("pg_cuvs: out of memory applying upper reachability patch")));
        if (!e->upper_links[lv_idx])
        {
            e->upper_links[lv_idx] = (int *)malloc((size_t)m * sizeof(int));
            if (!e->upper_links[lv_idx])
                ereport(ERROR, (errmsg("pg_cuvs: out of memory allocating upper link patch array")));
        }
        cnt = e->upper_counts[lv_idx];
        if (p->target == p->node ||
            hnsw_conc_vec_contains_int(e->upper_links[lv_idx], cnt, (int)p->target))
            continue;
        if ((int)p->slot < cnt)
            e->upper_links[lv_idx][p->slot] = (int)p->target;
        else if (cnt < m)
            e->upper_links[lv_idx][e->upper_counts[lv_idx]++] = (int)p->target;
    }
}

typedef struct HnswConcDiskFetchCtx
{
    const HnswConcFilter *f;
    int                   hnsw_fd;
    const unsigned char  *map;
    size_t                map_size;
    const HnswlibHeader  *header;
    uint64_t              per_level_bytes;
    int                  *raw_buf;
    int                   raw_cap;
} HnswConcDiskFetchCtx;

static bool
hnsw_conc_fetch_upper_disk(void *ctx, uint32_t node, int lv, int m,
                           int *out_links, int *out_cnt)
{
    HnswConcDiskFetchCtx *dc = (HnswConcDiskFetchCtx *)ctx;
    uint32_t idx1 = 0;
    uint64_t off;
    int raw_cnt = 0;

    if (!dc->f->upper_live_offsets || !dc->f->upper_live_nodes ||
        !hnsw_conc_upper_list_contains(dc->f->upper_live_nodes[0],
                                       dc->f->upper_live_counts[0],
                                       node, &idx1))
    {
        *out_cnt = 0;
        return false;
    }
    off = dc->f->upper_live_offsets[idx1] + (uint64_t)(lv - 1) * dc->per_level_bytes;
    if (dc->map != NULL)
    {
        if (off + sizeof(int) > dc->map_size)
            return false;
        memcpy(&raw_cnt, dc->map + off, sizeof(int));
        if (raw_cnt < 0 || (uint64_t)raw_cnt > dc->header->M)
            raw_cnt = 0;
        if (raw_cnt > 0)
        {
            size_t copy_bytes = (size_t)raw_cnt * sizeof(int);
            if (off + sizeof(int) + copy_bytes > dc->map_size || raw_cnt > dc->raw_cap)
                return false;
            memcpy(dc->raw_buf, dc->map + off + sizeof(int), copy_bytes);
        }
    }
    else
    {
        if (!hnsw_pread_exact(dc->hnsw_fd, &raw_cnt, sizeof(int), off))
            return false;
        if (raw_cnt < 0 || (uint64_t)raw_cnt > dc->header->M)
            raw_cnt = 0;
        if (raw_cnt > 0 &&
            (raw_cnt > dc->raw_cap ||
             !hnsw_pread_exact(dc->hnsw_fd, dc->raw_buf,
                               (size_t)raw_cnt * sizeof(int), off + sizeof(int))))
            return false;
    }
    hnsw_conc_repair_upper_level(dc->f, node, lv, m, dc->raw_buf, raw_cnt,
                                 false, out_links, out_cnt);
    return true;
}

static void
hnsw_conc_ensure_upper_reachability_disk(HnswConcFilter *f, int hnsw_fd,
                                         const HnswlibHeader *header, int m)
{
    struct stat st;
    volatile HnswConcDiskFetchCtx vdc;
    int raw_stack[256];
    volatile bool raw_heap = false;

    if (!f || f->n_dead == 0 || f->n_live == 0 || f->max_level == 0 ||
        f->upper_offsets_disabled || !f->upper_live_offsets || m <= 0)
    {
        hnsw_conc_filter_free_upper_offsets(f);
        return;
    }

    memset((void *)&vdc, 0, sizeof(vdc));
    vdc.f = f;
    vdc.hnsw_fd = hnsw_fd;
    vdc.header = header;
    vdc.per_level_bytes = (header->M + 1) * sizeof(int);
    vdc.raw_cap = (int)header->M;
    if (header->M <= 256)
    {
        vdc.raw_buf = raw_stack;
        raw_heap = false;
    }
    else
    {
        vdc.raw_buf = (int *)malloc((size_t)header->M * sizeof(int));
        if (!vdc.raw_buf)
        {
            hnsw_conc_filter_free_upper_offsets(f);
            return;
        }
        raw_heap = true;
    }

    if (fstat(hnsw_fd, &st) == 0 && st.st_size > 0 && (uint64_t)st.st_size <= SIZE_MAX)
    {
        void *mapped = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, hnsw_fd, 0);
        if (mapped != MAP_FAILED)
        {
            vdc.map = (const unsigned char *)mapped;
            vdc.map_size = (size_t)st.st_size;
        }
    }

    PG_TRY();
    {
        HnswConcDiskFetchCtx *dc = (HnswConcDiskFetchCtx *)&vdc;
        hnsw_conc_ensure_upper_reachability_core(f, m, hnsw_conc_fetch_upper_disk, dc);
    }
    PG_FINALLY();
    {
        HnswConcDiskFetchCtx *dc = (HnswConcDiskFetchCtx *)&vdc;
        if (dc->map != NULL)
        {
            munmap((void *)dc->map, dc->map_size);
            dc->map = NULL;
        }
        if (raw_heap)
            free(dc->raw_buf);
        hnsw_conc_filter_free_upper_offsets(f);
    }
    PG_END_TRY();
}

typedef struct HnswFilteredElemConn
{
    const ElemDesc *elems;
    const uint32_t *live_to_orig;
    const uint32_t *orig_to_live;
    uint32_t       *scratch;
    size_t          scratch_cap;
} HnswFilteredElemConn;

static const unsigned char *
hnsw_filtered_elem_links(void *ctx, uint32_t live_node, uint32_t level, uint32_t *count)
{
    HnswFilteredElemConn *fc = (HnswFilteredElemConn *)ctx;
    uint32_t orig = fc->live_to_orig[live_node];
    const ElemDesc *e = &fc->elems[orig];
    const int *src;
    int cnt;
    uint32_t out = 0;

    if (level > (uint32_t)e->level)
    {
        *count = UINT32_MAX;
        return NULL;
    }
    cnt = level ? e->upper_counts[level - 1] : e->lv0_count;
    src = level ? e->upper_links[level - 1] : e->lv0_links;
    for (int i = 0; i < cnt && (size_t)out < fc->scratch_cap; i++)
    {
        uint32_t mapped = fc->orig_to_live[src[i]];

        if (mapped != UINT32_MAX)
            fc->scratch[out++] = mapped;
    }
    *count = out;
    return (const unsigned char *)fc->scratch;
}

static CuvsConnectivity
hnsw_check_elements_filtered(ElemDesc *elems, const HnswConcFilter *f)
{
    CuvsConnectivity c = {0};
    struct timespec start, end;
    void *workspace = NULL;
    uint32_t *live_to_orig = NULL;
    uint32_t *orig_to_live = NULL;
    uint32_t *scratch = NULL;
    size_t aux;
    size_t bytes;
    uint64_t total_bytes = 0;
    bool spilled = false;
    uint32_t n_live;

    if (!cuvs_hnsw_connectivity_check)
    {
        cuvs_connectivity_set_disabled(&c);
        return c;
    }
    if (!f || f->n_dead == 0)
    {
        uint64_t prev_reserved = hnsw_connectivity_reserved_bytes;

        hnsw_connectivity_reserved_bytes = f ? f->mem_bytes : 0;
        PG_TRY();
        {
            c = hnsw_check_elements(elems, (size_t)f->n_orig, (int)f->entry_node);
        }
        PG_FINALLY();
        {
            hnsw_connectivity_reserved_bytes = prev_reserved;
        }
        PG_END_TRY();
        return c;
    }
    CHECK_FOR_INTERRUPTS();
    n_live = (uint32_t)f->n_live;
    c.magic = CUVS_CONNECTIVITY_MAGIC;
    c.version = 1;
    c.nodes = n_live;
    if (n_live == 0)
    {
        c.available = CUVS_CONNECTIVITY_MEASURED;
        return c;
    }
    if (f->n_live > UINT32_MAX || f->n_orig > UINT32_MAX || f->n_live > SIZE_MAX / 17)
        return c;
    aux = ((size_t)n_live * 17 + 7) & ~(size_t)7;
    if (!hnsw_add_u64((uint64_t)aux, (f->n_live + f->n_orig) * sizeof(uint32_t), &total_bytes) ||
        total_bytes > SIZE_MAX)
        return c;
    bytes = (size_t)total_bytes;
    workspace = hnsw_connectivity_workspace_budget(bytes, f->mem_bytes, &spilled);
    if (!workspace)
    {
        CHECK_FOR_INTERRUPTS();
        return c;
    }
    live_to_orig = (uint32_t *)((char *)workspace + aux);
    orig_to_live = live_to_orig + n_live;
    clock_gettime(CLOCK_MONOTONIC, &start);
    PG_TRY();
    {
        HnswFilteredElemConn fc = {0};
        uint32_t li = 0;
        uint32_t entry_live;

        scratch = (uint32_t *)malloc((size_t)(f->maxM0 > 0 ? f->maxM0 : 1) * sizeof(uint32_t));
        if (scratch)
        {
            for (uint64_t u = 0; u < f->n_orig; u++)
            {
                if (hnsw_conc_is_dead(f, u))
                    orig_to_live[u] = UINT32_MAX;
                else
                {
                    orig_to_live[u] = li;
                    live_to_orig[li++] = (uint32_t)u;
                }
            }
            entry_live = orig_to_live[f->entry_node];
            fc.elems = elems;
            fc.live_to_orig = live_to_orig;
            fc.orig_to_live = orig_to_live;
            fc.scratch = scratch;
            fc.scratch_cap = (size_t)(f->maxM0 > 0 ? f->maxM0 : 1);
            (void)cuvs_connectivity_scratch(n_live, entry_live,
                                            (uint32_t)elems[f->entry_node].level,
                                            (uint32_t)f->max_level,
                                            hnsw_filtered_elem_links, &fc,
                                            hnsw_connectivity_cancel, workspace, &c);
            c.spilled = spilled;
        }
    }
    PG_FINALLY();
    {
        free(scratch);
        hnsw_connectivity_workspace_free(workspace, bytes, spilled);
    }
    PG_END_TRY();
    CHECK_FOR_INTERRUPTS();
    clock_gettime(CLOCK_MONOTONIC, &end);
    c.elapsed_us = (uint64_t)(end.tv_sec - start.tv_sec) * 1000000 +
                   (end.tv_nsec - start.tv_nsec) / 1000;
    return c;
}

/* ----------------------------------------------------------------
 * Helper: set a PgvItemPointer from block + offset
 * ---------------------------------------------------------------- */
static void
set_item_ptr(PgvItemPointer *ip, uint32_t blkno, uint16_t offno)
{
    ip->ip_blkid.bi_hi = (uint16_t)(blkno >> 16);
    ip->ip_blkid.bi_lo = (uint16_t)(blkno & 0xFFFF);
    ip->ip_posid       = offno;
}

static void
set_invalid_item_ptr(PgvItemPointer *ip)
{
    ip->ip_blkid.bi_hi = 0xFFFF;
    ip->ip_blkid.bi_lo = 0xFFFF;
    ip->ip_posid       = 0;
}

/* ----------------------------------------------------------------
 * Helper: decode heap TID from .tids encoding into a PgvItemPointer.
 * cuvs_tid_encode: block<<16 | offset
 * ---------------------------------------------------------------- */
static void
tid_to_item_ptr(uint64_t encoded, PgvItemPointer *ip)
{
    uint32_t block;
    uint16_t offset;
    cuvs_tid_decode(encoded, &block, &offset);
    set_item_ptr(ip, block, offset);
}

/* ----------------------------------------------------------------
 * Free all memory owned by an ElemDesc array
 * ---------------------------------------------------------------- */
static void
free_elem_descs(ElemDesc *elems, size_t n, size_t maxM0)
{
    for (size_t i = 0; i < n; i++)
    {
        if (elems[i].lv0_links)
            free(elems[i].lv0_links);
        if (elems[i].upper_links)
        {
            for (int l = 0; l < elems[i].level; l++)
                if (elems[i].upper_links[l])
                    free(elems[i].upper_links[l]);
            free(elems[i].upper_links);
        }
        if (elems[i].upper_counts)
            free(elems[i].upper_counts);
    }
    (void)maxM0;
}

/* ----------------------------------------------------------------
 * Raw (non-palloc) resources held by the fill_hnsw_from_* bodies.
 *
 * Every PG throw site inside those bodies — write_elem_page's PageAddItem
 * checks, index_open, RelationTruncate, ReadBuffer, ... — longjmps past
 * plain malloc/fopen cleanup.  The bodies therefore register each buffer
 * here as soon as they own it and never free on the error path; the
 * PG_TRY/PG_FINALLY wrappers below run hnsw_fill_res_free() on both the
 * success and the error path.
 * ---------------------------------------------------------------- */
typedef enum HnswSourceTidResult
{
    HNSW_SOURCE_TIDS_UNIQUE,
    HNSW_SOURCE_TIDS_REDUNDANT,
    HNSW_SOURCE_TIDS_CONFLICTING,
    HNSW_SOURCE_FILE_ABSENT         /* page format: the head has no build-time hnswlib file */
} HnswSourceTidResult;

/* A page-format HNSW source: the exact published head that the daemon exports
 * and the heap TIDs of its slots, read from the index's TID pages. A legacy
 * source leaves active false. */
typedef struct HnswPageSource
{
    bool        active;
    CuvsPageSearchRequest head;
    uint32      dim;
    uint32      metric;
    uint64      delete_generation;
    uint64     *tids;           /* head.n_slots entries */
} HnswPageSource;

typedef struct HnswFillRes
{
    FILE     *hf;           /* .hnsw sidecar */
    uint64_t *tids;         /* .tids payload / IPC tids */
    char     *lv0_block;    /* hnswlib level-0 block */
    char     *llbuf;        /* hnswlib per-element upper-link block */
    ElemDesc *elems;
    size_t    n_elems;      /* live element count written / returned to caller */
    size_t    elems_cap;    /* allocated length of elems[] for cleanup */
    size_t    n_exported;   /* source graph slots exported by daemon (for page proxy offset) */
    size_t    elems_maxM0;
    uint32_t *adj;          /* IPC CAGRA adjacency */
    float    *vecs;         /* IPC corpus vectors */
    int      *cand_buf;     /* heuristic candidate scratch */
    int       shm_fd;       /* #165: SCM_RIGHTS sidecar fd (-1 = none) */
    int       tids_fd;      /* EXPORT_HNSW_UPPER TID memfd (-1 = none) */
    HnswSourceTidResult tid_result;
    HnswConcFilter conc_filter;
#ifdef CUVS_PAGE_FORMAT
    File      page_tids;    /* slot TIDs handed to the daemon (-1 = none) */
#endif
} HnswFillRes;

#ifdef CUVS_PAGE_FORMAT
/* Write the slot TIDs as a CuvsTidsHeader file and describe the export of
 * the page head. hnsw_fill_res_free closes the temporary file. */
static const CuvsPageExportSource *
hnsw_page_export_source(const HnswPageSource *page, HnswFillRes *res,
                        CuvsPageExportSource *out)
{
    const size_t chunk = (size_t) 64 << 20;
    CuvsTidsHeader header = {0};
    size_t bytes;
    File file;

    if (page == NULL || !page->active)
        return NULL;
    bytes = (size_t) page->head.n_slots * sizeof(uint64);
    header.magic = CUVS_TIDS_MAGIC;
    header.version = CUVS_TIDS_VERSION;
    header.n_vecs = (int64_t) page->head.n_slots;
    header.dim = page->dim;
    header.metric = page->metric;
    header.body_crc32 = cuvs_crc32(page->tids, bytes);
    file = OpenTemporaryFile(false);
    res->page_tids = file;
    if (FileWrite(file, &header, sizeof(header), 0, 0) != (int) sizeof(header))
        ereport(ERROR, (errcode_for_file_access(),
                        errmsg("pg_cuvs: could not write the source CAGRA TIDs: %m")));
    for (size_t done = 0; done < bytes;)
    {
        size_t amount = Min(chunk, bytes - done);

        CHECK_FOR_INTERRUPTS();
        if (FileWrite(file, (const char *) page->tids + done, amount,
                      (off_t) (sizeof(header) + done), 0) != (int) amount)
            ereport(ERROR, (errcode_for_file_access(),
                            errmsg("pg_cuvs: could not write the source CAGRA TIDs: %m")));
        done += amount;
    }
    out->head = page->head;
    out->tids_fd = FileGetRawDesc(file);
    out->dim = page->dim;
    out->metric = page->metric;
    /* hnsw_page_insert_rows inserts the slots past the exported graph rows. */
    out->flags = CUVS_PAGE_EXPORT_GRAPH_PREFIX;
    return out;
}

/* A page-format export failed in the daemon. Explain the states that the
 * source check cannot see from PostgreSQL. */
static void
hnsw_report_page_export(Oid cagra_oid, int rc)
{
    const char *name = get_rel_name(cagra_oid);

    if (rc == CUVS_STATUS_CANCELED)
        CHECK_FOR_INTERRUPTS();
    cuvs_report_proto_mismatch(rc);
    if (rc == CUVS_STATUS_UNAVAILABLE)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_cuvs: pg_cuvs_server is unavailable to export source CAGRA index \"%s\"",
                        name),
                 errhint("Start pg_cuvs_server and retry, or build the HNSW index from the heap.")));
    if (rc == CUVS_STATUS_NOT_FOUND)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_cuvs: the GPU graph of source CAGRA index \"%s\" is not resident in pg_cuvs_server",
                        name),
                 errhint("Retry after pg_cuvs_server has loaded the index again, REINDEX the source CAGRA index, or build the HNSW index from the heap.")));
    if (rc == CUVS_STATUS_PAGE_HNSW_FILE_IO)
        ereport(ERROR,
                (errcode(ERRCODE_IO_ERROR),
                 errmsg("pg_cuvs: pg_cuvs_server could not read the hnswlib file of source CAGRA index \"%s\"",
                        name),
                 errhint("Check the daemon log. Mode hnswlib serializes the graph again without that file.")));
    /* This extension accepts a graph restored without all of its rows, so
     * only a daemon that predates that refuses it. */
    if (rc == CUVS_STATUS_PAGE_GRAPH_PARTIAL)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_cuvs: the GPU graph of source CAGRA index \"%s\" was restored without all of its rows",
                        name),
                 errdetail("A pg_cuvs_server older than this extension cannot export such a graph."),
                 errhint("Restart pg_cuvs_server after installing the extension, REINDEX the source CAGRA index, or build the HNSW index from the heap.")));
    if (rc == CUVS_STATUS_PAGE_GRAPH_PLACEHOLDERS)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_cuvs: the GPU graph of source CAGRA index \"%s\" was rebuilt with placeholder rows",
                        name),
                 errdetail("Recovery gave rows it found dead a copy of another row's vector."),
                 errhint("REINDEX the source CAGRA index before converting it, or build the HNSW index from the heap.")));
    ereport(ERROR,
            (errmsg("pg_cuvs: pg_cuvs_server could not export source CAGRA index \"%s\" (status %d)",
                    name, rc),
             errhint("A daemon older than this extension answers this request with status 1 (unknown op): "
                     "restart pg_cuvs_server after installing the extension. Otherwise check the daemon log.")));
}
#endif

/*
 * #166 review: read the hnswlib sidecar through the descriptor the daemon
 * passed, never by re-opening a path. The segment's name is already unlinked,
 * and a "/proc/self/fd/N" stand-in re-checks inode permissions — which fails
 * EACCES cross-uid as soon as the daemon's umask leaves the file 0600. Each
 * caller gets its own dup so the two read passes hold independent offsets and
 * fclose() stays symmetric; the original fd is owned by HnswFillRes.
 */
static FILE *
hnsw_open_stream(const char *path, int passed_fd)
{
    int   dupfd;
    FILE *f;

    if (passed_fd < 0)
        return fopen(path, "rb");      /* index_dir sidecar (use_shm = false) */

    dupfd = dup(passed_fd);
    if (dupfd < 0)
        return NULL;
    f = fdopen(dupfd, "rb");
    if (!f)
    {
        close(dupfd);
        return NULL;
    }
    rewind(f);
    return f;
}

static void
hnsw_fill_res_free(HnswFillRes *r)
{
    if (r->hf)        { fclose(r->hf);      r->hf = NULL; }
    if (r->shm_fd >= 0) { close(r->shm_fd); r->shm_fd = -1; }
    if (r->tids_fd >= 0) { close(r->tids_fd); r->tids_fd = -1; }
#ifdef CUVS_PAGE_FORMAT
    if (r->page_tids >= 0) { FileClose(r->page_tids); r->page_tids = -1; }
#endif
    if (r->tids)      { free(r->tids);      r->tids = NULL; }
    if (r->lv0_block) { free(r->lv0_block); r->lv0_block = NULL; }
    if (r->llbuf)     { free(r->llbuf);     r->llbuf = NULL; }
    if (r->cand_buf)  { free(r->cand_buf);  r->cand_buf = NULL; }
    if (r->adj)       { free(r->adj);       r->adj = NULL; }
    if (r->vecs)      { free(r->vecs);      r->vecs = NULL; }
    if (r->elems)
    {
        size_t cap = r->elems_cap ? r->elems_cap : r->n_elems;
        free_elem_descs(r->elems, cap, r->elems_maxM0);
        free(r->elems);
        r->elems = NULL;
    }
    hnsw_conc_filter_free(&r->conc_filter);
}

/* ----------------------------------------------------------------
 * Write one element+neighbor tuple pair onto an ALREADY-OPEN page (#161:
 * extracted from write_elem_page() so a caller can pack multiple pairs
 * onto one page — buffer lifecycle (ReadBuffer/PageInit/dirty/WAL/release)
 * is the caller's responsibility, not this function's). e->elem_offno /
 * e->neigh_offno (set by the layout pass) determine where on THIS page
 * the tuples land; this function does not choose or validate offsets
 * itself, it only asserts PageAddItem returns them.
 * ---------------------------------------------------------------- */
static void
write_elem_pair(Page page,
                Page npage,
                ElemDesc *e,
                const float *vec,
                int dim,
                int bytes_per_dim,
                int m,
                size_t n_elems,
                HnswNodeAddressLookup location_lookup,
                void *location_lookup_arg)
{
    /* elem tuple */
    size_t esize = elem_tuple_size(dim, bytes_per_dim);
    size_t nsize = neigh_tuple_size(e->level, m);

    PgvHnswElemHdr *etup = (PgvHnswElemHdr *) palloc0(esize);
    etup->type    = 1;
    etup->level   = (uint8_t) e->level;
    etup->deleted = 0;
    etup->version = 0;

    /* fill heaptids[0] with the heap TID; rest are invalid */
    tid_to_item_ptr(e->tid_encoded, &etup->heaptids[0]);
    for (int t = 1; t < PGV_HNSW_MAX_HEAPTIDS; t++)
        set_invalid_item_ptr(&etup->heaptids[t]);

    /* neighbortid points to the neighbor tuple on the same page, at
     * whatever offno the layout pass assigned (e->neigh_offno — always 2
     * for one-pair-per-page, but a packed page's Nth pair lands at a
     * higher offno; see the layout pass in fill_hnsw_from_cagra_ipc_impl). */
    set_item_ptr(&etup->neighbortid, e->neigh_blkno, e->neigh_offno);
    etup->unused = 0;

    /* write the vector varlena immediately after the element header.
     * pgvector uses SET_VARSIZE (standard 4-byte varlena): vl_len_ = size << 2.
     * `vec` is always the fp32 buffer read from the .hnsw sidecar / IPC
     * adjacency (#162: GPU CAGRA build stays fp32 throughout — cuVS has no
     * fp16 CAGRA path, ADR-054). The narrow-cast to halfvec happens ONLY
     * here, at the final page-write boundary, never upstream. */
    char *vdata = (char *)etup + sizeof(PgvHnswElemHdr);
    int32_t vl_len = (int32_t)(PGV_VEC_HEADER_SIZE + (size_t)dim * (size_t)bytes_per_dim);
    int32_t vl_len_field = vl_len << 2;
    memcpy(vdata, &vl_len_field, 4);
    int16_t vdim   = (int16_t)dim;
    int16_t vunused = 0;
    memcpy(vdata + 4, &vdim,    2);
    memcpy(vdata + 6, &vunused, 2);
    if (bytes_per_dim == 4)
    {
        memcpy(vdata + 8, vec, (size_t)dim * sizeof(float));
    }
    else /* bytes_per_dim == 2: halfvec */
    {
        uint16_t *hbuf = (uint16_t *) (vdata + 8);
        for (int i = 0; i < dim; i++)
            hbuf[i] = float_to_half(vec[i]);
    }

    /* neighbor tuple */
    int count = (e->level + 2) * m;
    PgvHnswNeighHdr *ntup = (PgvHnswNeighHdr *) palloc0(nsize);
    ntup->type    = 2;
    ntup->version = 0;
    ntup->count   = (uint16_t)count;

    PgvItemPointer *slots = (PgvItemPointer *)((char *)ntup + sizeof(PgvHnswNeighHdr));

    /*
     * Slots are stored DESCENDING by level (highest level first):
     *   slots[0..m-1]:      level e->level neighbors
     *   slots[m..2m-1]:     level e->level-1 neighbors
     *   ...
     *   slots[(level+1)*m .. (level+2)*m-1]:  level 0 neighbors (2m slots)
     *
     * Note: level 0 always has 2m slots (HnswGetLayerM(m,0)=2m), but all
     * other levels have m slots each.  The total = m*(level) + 2m = (level+2)*m.
     */
    int slot = 0;

    /* highest level first, down to level 1 (each m slots) */
    for (int lv = e->level; lv >= 1; lv--)
    {
        int lv_idx = lv - 1;   /* upper_links index (0 = level 1) */
        int lv_count = (lv_idx < e->level && e->upper_links)
                       ? e->upper_counts[lv_idx] : 0;
        for (int s = 0; s < m; s++, slot++)
        {
            if (s < lv_count && e->upper_links && e->upper_links[lv_idx])
            {
                int nb = e->upper_links[lv_idx][s];
                HnswNodeAddress location;
                if (nb >= 0 && (size_t)nb < n_elems &&
                    location_lookup(location_lookup_arg, (uint32_t)nb, &location))
                    set_item_ptr(&slots[slot], location.elem_blkno,
                                 location.elem_offno);
                else
                    set_invalid_item_ptr(&slots[slot]);
            }
            else
                set_invalid_item_ptr(&slots[slot]);
        }
    }

    /* level 0 — 2m slots */
    for (int s = 0; s < 2 * m; s++, slot++)
    {
        if (s < e->lv0_count && e->lv0_links)
        {
            int nb = e->lv0_links[s];
            HnswNodeAddress location;
            if (nb >= 0 && (size_t)nb < n_elems &&
                location_lookup(location_lookup_arg, (uint32_t)nb, &location))
                set_item_ptr(&slots[slot], location.elem_blkno,
                             location.elem_offno);
            else
                set_invalid_item_ptr(&slots[slot]);
        }
        else
            set_invalid_item_ptr(&slots[slot]);
    }

    /* Add element tuple. InvalidOffsetNumber lets PG choose the next free
     * slot on THIS page — for a single-pair page that is always offno 1,
     * for a packed page it is whatever slot this pair falls into. Assert
     * it matches what the layout pass already assigned to e->elem_offno
     * (set_item_ptr()-encoded neighbor references elsewhere depend on that
     * assignment being correct, not on what PageAddItem happens to return). */
    OffsetNumber eoff = cuvs_pg_page_add_item(page, etup, esize, InvalidOffsetNumber,
                                              false, false);
    if (eoff == InvalidOffsetNumber)
        ereport(ERROR,
                (errmsg("pg_cuvs: hnsw_export: element tuple does not fit on page "
                        "(esize=%zu, free=%zu)", esize,
                        (size_t)PageGetFreeSpace(page))));
    if (eoff != (OffsetNumber) e->elem_offno)
        ereport(ERROR,
                (errmsg("pg_cuvs: hnsw_export: internal error — element landed at "
                        "offno %u, layout pass assigned %u",
                        eoff, e->elem_offno)));

    /* Add neighbor tuple, same assertion. npage is page unless the layout split the pair (then the next page, at offno 1). */
    OffsetNumber noff = cuvs_pg_page_add_item(npage, ntup, nsize, InvalidOffsetNumber,
                                              false, false);
    if (noff == InvalidOffsetNumber)
        ereport(ERROR,
                (errmsg("pg_cuvs: hnsw_export: neighbor tuple does not fit on page "
                        "(nsize=%zu, free=%zu)", nsize,
                        (size_t)PageGetFreeSpace(npage))));
    if (noff != (OffsetNumber) e->neigh_offno)
        ereport(ERROR,
                (errmsg("pg_cuvs: hnsw_export: internal error — neighbor tuple "
                        "landed at offno %u, layout pass assigned %u",
                        noff, e->neigh_offno)));

    pfree(etup);
    pfree(ntup);
}

/* ----------------------------------------------------------------
 * Write a single page holding exactly one element+neighbor pair — the
 * layout used by every caller except #161's packed nsw write loop
 * (write_elem_pages_packed() below). Thin wrapper: owns the buffer
 * lifecycle, delegates the tuple construction to write_elem_pair().
 * ---------------------------------------------------------------- */
static void hnsw_publish_staged_page(Relation rel, Page staged, bool skip_wal);

static void
write_elem_page_chained(Relation rel,
                        uint32_t blkno,
                        uint32_t data_page_count,
                        ElemDesc *e,
                        const float *vec,
                        int dim,
                        int bytes_per_dim,
                        int m,
                        size_t n_elems,
                        bool skip_wal,
                        HnswNodeAddressLookup location_lookup,
                        void *location_lookup_arg)
{
    Page                page = (Page)palloc(BLCKSZ);
    PgvHnswPageOpaque  *opaque;

    /* Validate/allocate tuples in private memory.  Only publication touches
     * shared buffers, in the common helper's critical section. */
    PageInit(page, BLCKSZ, sizeof(PgvHnswPageOpaque));

    opaque = (PgvHnswPageOpaque *) PageGetSpecialPointer(page);
    opaque->nextblkno = InvalidBlockNumber;
    opaque->unused    = 0;
    opaque->page_id   = PGV_HNSW_PAGE_ID;
    if (!hnsw_set_disk_page_chain(page, blkno, data_page_count))
        ereport(ERROR,
                (errmsg("pg_cuvs: invalid HNSW data page chain position")));

    write_elem_pair(page, page, e, vec, dim, bytes_per_dim, m, n_elems,
                    location_lookup, location_lookup_arg);

    hnsw_publish_staged_page(rel, page, skip_wal);
    pfree(page);
}

pg_attribute_unused()
static void
write_elem_page(Relation rel,
                uint32_t blkno,
                ElemDesc *e,
                const float *vec,
                int dim,
                int bytes_per_dim,
                int m,
                size_t n_elems,
                bool skip_wal,
                HnswNodeAddressLookup location_lookup,
                void *location_lookup_arg)
{
    write_elem_page_chained(rel, blkno, (uint32_t)n_elems, e, vec, dim,
                            bytes_per_dim, m, n_elems, skip_wal,
                            location_lookup, location_lookup_arg);
}

/* #161: writes N element+neighbor pairs onto the pages the layout pass assigned: elems[i].elem_blkno must be ascending
 * from 1 with no gap, elems[i].elem_offno/neigh_offno the slots in that page in order, and a split pair's neighbor tuple
 * (neigh_blkno = elem_blkno + 1, neigh_offno 1) first on the next page (the layout pass's job, hnsw_pack_location_next()).
 * This function fills each page in element order and asserts (via write_elem_pair()) that each tuple lands where the
 * layout said. */
static void
hnsw_init_source_data_page(Page page, uint32_t blkno, uint32_t data_page_count)
{
    PgvHnswPageOpaque *opaque;

    PageInit(page, BLCKSZ, sizeof(PgvHnswPageOpaque));
    opaque = (PgvHnswPageOpaque *) PageGetSpecialPointer(page);
    opaque->nextblkno = InvalidBlockNumber;
    opaque->unused    = 0;
    opaque->page_id   = PGV_HNSW_PAGE_ID;
    if (!hnsw_set_disk_page_chain(page, (uint64_t) blkno, data_page_count))
        ereport(ERROR,
                (errmsg("pg_cuvs: invalid packed HNSW data page chain position")));
}

static void
write_elem_pages_packed_chained(Relation rel,
                                ElemDesc *elems,
                                const float *vecs,
                                int dim,
                                int bytes_per_dim,
                                int m,
                                size_t n_elems,
                                uint32_t data_page_count,
                                bool skip_wal,
                                HnswNodeAddressLookup location_lookup,
                                void *location_lookup_arg)
{
    Page cur;
    Page next;
    uint32_t cur_blkno = 0;
    bool next_started = false;

    if (n_elems == 0 || data_page_count == 0)
        return;
    if (data_page_count >= InvalidBlockNumber)
        ereport(ERROR,
                (errmsg("pg_cuvs: invalid packed HNSW data page count")));

    cur = (Page)palloc(BLCKSZ);
    next = (Page)palloc(BLCKSZ);
    for (size_t i = 0; i < n_elems; i++)
    {
        ElemDesc *e = &elems[i];
        const float *vec = vecs + i * (size_t) dim;

        if (e->elem_blkno == 0)
            continue;
        if (e->elem_blkno != cur_blkno)
        {
            if (cur_blkno != 0)
                hnsw_publish_staged_page(rel, cur, skip_wal);
            if (next_started)
            {
                /* the page holding the last split pair's neighbor tuple; the element may start on it or on the page after */
                Page t = cur;

                cur = next;
                next = t;
                next_started = false;
                cur_blkno++;
                if (e->elem_blkno != cur_blkno)
                    hnsw_publish_staged_page(rel, cur, skip_wal);
            }
            if (e->elem_blkno != cur_blkno)
            {
                if (e->elem_blkno != cur_blkno + 1)
                    ereport(ERROR,
                            (errmsg("pg_cuvs: packed HNSW layout skips a page after block %u", cur_blkno)));
                hnsw_init_source_data_page(cur, e->elem_blkno, data_page_count);
                cur_blkno = e->elem_blkno;
            }
        }
        if (e->neigh_blkno == cur_blkno)
            write_elem_pair(cur, cur, e, vec, dim, bytes_per_dim, m,
                            n_elems, location_lookup, location_lookup_arg);
        else
        {
            if (e->neigh_blkno != cur_blkno + 1 || e->neigh_offno != 1 || next_started)
                ereport(ERROR,
                        (errmsg("pg_cuvs: packed HNSW layout places a neighbor tuple off the next page's first slot")));
            hnsw_init_source_data_page(next, cur_blkno + 1, data_page_count);
            next_started = true;
            write_elem_pair(cur, next, e, vec, dim, bytes_per_dim, m,
                            n_elems, location_lookup, location_lookup_arg);
        }
    }
    if (cur_blkno != 0)
        hnsw_publish_staged_page(rel, cur, skip_wal);
    if (next_started)
        hnsw_publish_staged_page(rel, next, skip_wal);
    pfree(cur);
    pfree(next);
}

pg_attribute_unused()
static void
write_elem_pages_packed(Relation rel,
                        ElemDesc *elems,
                        const float *vecs,
                        int dim,
                        int bytes_per_dim,
                        int m,
                        size_t n_elems,
                        bool skip_wal,
                        HnswNodeAddressLookup location_lookup,
                        void *location_lookup_arg)
{
    uint32_t data_page_count;

    if (n_elems == 0)
        return;
    data_page_count = elems[n_elems - 1].neigh_blkno;
    if (elems[0].elem_blkno != 1 || data_page_count == 0 ||
        data_page_count >= InvalidBlockNumber)
        ereport(ERROR,
                (errmsg("pg_cuvs: invalid packed HNSW data page count")));
    write_elem_pages_packed_chained(rel, elems, vecs, dim, bytes_per_dim, m,
                                    n_elems, data_page_count, skip_wal,
                                    location_lookup, location_lookup_arg);
}

/* pg_cuvs writes pgvector on-disk HNSW_VERSION=1 pages, tested with pgvector
 * 0.5.x–0.8.x and 1.0.x. Existing import callers retain warning-only behavior;
 * the source-less converter rejects versions outside that range before touching
 * target pages. */
static bool
hnsw_pgvector_version_supported(const char *version)
{
    int major = -1;
    int minor = -1;

    return version && sscanf(version, "%d.%d", &major, &minor) == 2 &&
        ((major == 0 && minor >= 5 && minor <= 8) ||
         (major == 1 && minor == 0));
}

static bool
cuvs_warn_pgvector_version(void)
{
    Oid          ext_oid = get_extension_oid("vector", true /* missing_ok */);
    Relation     rel;
    SysScanDesc  scan;
    ScanKeyData  key;
    HeapTuple    tup;

    bool supported = false;

    if (!OidIsValid(ext_oid))
        return false;   /* absence is handled (ERROR) by the callers */

    rel = table_open(ExtensionRelationId, AccessShareLock);
    ScanKeyInit(&key, Anum_pg_extension_oid, BTEqualStrategyNumber,
                F_OIDEQ, ObjectIdGetDatum(ext_oid));
    scan = systable_beginscan(rel, ExtensionOidIndexId, true, NULL, 1, &key);
    tup = systable_getnext(scan);
    if (HeapTupleIsValid(tup))
    {
        bool  isnull;
        Datum d = heap_getattr(tup, Anum_pg_extension_extversion,
                               RelationGetDescr(rel), &isnull);
        if (!isnull)
        {
            char *ver = text_to_cstring(DatumGetTextPP(d));

            /* known-good: pgvector 0.5.x–0.8.x and 1.0.x (HNSW_VERSION=1). */
            if (hnsw_pgvector_version_supported(ver))
                supported = true;
            else
                ereport(WARNING,
                        (errmsg("pg_cuvs: pgvector %s is outside the tested range "
                                "(0.5.x–0.8.x, 1.0.x) for HNSW page export", ver),
                         errhint("pg_cuvs writes pgvector HNSW_VERSION=1 on-disk pages; "
                                 "a pgvector on-disk format change could make exported "
                                 "indexes unreadable. Verify compatibility before "
                                 "relying on this build.")));
            pfree(ver);
        }
    }
    systable_endscan(scan);
    table_close(rel, AccessShareLock);
    return supported;
}

/* ================================================================
 * Main SQL function
 * ================================================================ */
/* A zero request is internal only: the source decides M when m was omitted. */
static void
hnsw_report_source_m(int requested_m, int actual_m)
{
    if (requested_m != 0 && requested_m != actual_m)
        ereport(WARNING,
                (errmsg("pg_cuvs_hnsw: source graph uses M = %d, ignoring m = %d",
                        actual_m, requested_m)));
}

typedef struct HnswTidMember
{
    uint64_t tid;
    uint32_t label;
} HnswTidMember;

static int
hnsw_compare_tid_member(const void *a, const void *b)
{
    uint64_t x = ((const HnswTidMember *) a)->tid;
    uint64_t y = ((const HnswTidMember *) b)->tid;

    return (x > y) - (x < y);
}

/* Keep original graph labels in the sorted copy. The common heap-order
 * source needs neither sorting nor vector reads. */
static HnswTidMember *
hnsw_duplicate_members(const uint64_t *tids, size_t n)
{
    HnswTidMember *members;
    size_t i;

    if (n < 2)
        return NULL;
    for (i = 1; i < n && tids[i - 1] < tids[i]; i++)
        ;
    if (i == n)
        return NULL;
    if (n > CUVS_TIDS_MAX_VECS)
        ereport(ERROR, (errmsg("pg_cuvs: exported CAGRA TID count is out of range")));
    members = palloc_extended(n * sizeof(*members), MCXT_ALLOC_HUGE);
    for (i = 0; i < n; i++)
    {
        members[i].tid = tids[i];
        members[i].label = (uint32_t) i;
    }
    qsort(members, n, sizeof(*members), hnsw_compare_tid_member);
    for (i = 1; i < n && members[i - 1].tid != members[i].tid; i++)
        ;
    if (i < n)
        return members;
    pfree(members);
    return NULL;
}

static bool
hnsw_source_vectors_equal(const float *a, const float *b, uint32_t dim)
{
    if (memcmp(a, b, (size_t) dim * sizeof(*a)) == 0)
        return true;
    for (uint32_t i = 0; i < dim; i++)
        if (a[i] != b[i])
            return false;
    return true;
}

static HnswSourceTidResult
hnsw_array_tid_result(const uint64_t *tids, const float *vecs, size_t n, uint32_t dim)
{
    HnswTidMember *members = hnsw_duplicate_members(tids, n);
    HnswSourceTidResult result = HNSW_SOURCE_TIDS_REDUNDANT;

    if (members == NULL)
        return HNSW_SOURCE_TIDS_UNIQUE;
    for (size_t i = 1; i < n; i++)
        if (members[i - 1].tid == members[i].tid &&
            !hnsw_source_vectors_equal(vecs + (size_t) members[i - 1].label * dim,
                                       vecs + (size_t) members[i].label * dim, dim))
        {
            result = HNSW_SOURCE_TIDS_CONFLICTING;
            break;
        }
    pfree(members);
    return result;
}

/*
 * A page-format export carries graph rows [0, n) of the head with the first n
 * slot TIDs that PostgreSQL supplied. n is the head's slot count unless the
 * daemon restored the graph from an older checkpoint. Then
 * hnsw_page_insert_rows() inserts slots [n, n_slots) from the heap after the
 * import, and a TID shared by two slots would index one heap row twice: such
 * a source is rebuilt from the heap, as a legacy source with redundant
 * entries is. A legacy source (page NULL) keeps its result.
 */
static HnswSourceTidResult
hnsw_page_rows_result(const HnswPageSource *page, const uint64_t *tids, uint64_t n,
                      HnswSourceTidResult result)
{
    HnswTidMember *members;

    if (page == NULL || !page->active)
        return result;
    if (n == 0 || n > page->head.n_slots ||
        memcmp(tids, page->tids, (size_t) n * sizeof(*tids)) != 0)
        ereport(ERROR,
                (errmsg("pg_cuvs: pg_cuvs_server exported %llu rows that are not a prefix of the %llu source CAGRA slots",
                        (unsigned long long) n, (unsigned long long) page->head.n_slots)));
    if (result != HNSW_SOURCE_TIDS_UNIQUE || n == page->head.n_slots)
        return result;
    members = hnsw_duplicate_members(page->tids, (size_t) page->head.n_slots);
    if (members == NULL)
        return HNSW_SOURCE_TIDS_UNIQUE;
    pfree(members);
    return HNSW_SOURCE_TIDS_REDUNDANT;
}

static void
hnsw_pg_check_interrupts(int *links, void *window_buffer)
{
    if (!INTERRUPTS_PENDING_CONDITION())
        return;

    PG_TRY();
    {
        CHECK_FOR_INTERRUPTS();
    }
    PG_CATCH();
    {
        free(window_buffer);
        free(links);
        PG_RE_THROW();
    }
    PG_END_TRY();
}

static HnswSourceTidResult
hnsw_file_tid_result(int graph_fd, int tids_fd, const uint64_t *tids,
                     const CuvsTidsHeader *tids_header, int bytes_per_dim)
{
    size_t n = (size_t) tids_header->n_vecs;
    uint32_t dim = tids_header->dim;
    HnswTidMember *members = hnsw_duplicate_members(tids, n);
    HnswlibHeader header;
    char error[160];
    HnswReadWindow window;
    void *window_buffer;
    uint32_t *row_for_label;
    float *a, *b;
    size_t vector_bytes;
    HnswSourceTidResult result = HNSW_SOURCE_TIDS_REDUNDANT;

    if (members == NULL)
        return HNSW_SOURCE_TIDS_UNIQUE;
    if (!hnsw_file_preflight(graph_fd, tids_fd, n, dim, tids_header->metric,
                             bytes_per_dim, false, 0, &header, NULL, NULL, NULL,
                             hnsw_pg_check_interrupts, error, sizeof(error)))
        ereport(ERROR, (errmsg("pg_cuvs: cannot validate duplicate source entries: %s", error)));

    /* Level-0 rows need not be in label order. Validate the label mapping
     * and only compare vectors in duplicate TID groups. */
    row_for_label = palloc_extended(n * sizeof(*row_for_label), MCXT_ALLOC_HUGE);
    memset(row_for_label, 0xff, n * sizeof(*row_for_label));
    window_buffer = palloc(HNSW_READ_WINDOW_BYTES);
    hnsw_window_init(&window, graph_fd, window_buffer, HNSW_READ_WINDOW_BYTES);
    for (size_t node = 0; node < n; node++)
    {
        uint64_t offset = HNSWLIB_HEADER_BYTES +
                          (uint64_t) node * header.sizeDataPerElement + header.labelOffset;
        size_t label;

        CHECK_FOR_INTERRUPTS();
        if (!hnsw_window_read(&window, &label, sizeof(label), offset) ||
            label >= n || row_for_label[label] != UINT32_MAX)
            ereport(ERROR, (errmsg("pg_cuvs: invalid source graph label mapping")));
        row_for_label[label] = (uint32_t) node;
    }

    vector_bytes = (size_t) dim * sizeof(float);
    a = palloc(vector_bytes);
    b = palloc(vector_bytes);
    for (size_t i = 1; i < n; i++)
    {
        if (members[i - 1].tid != members[i].tid)
            continue;
        CHECK_FOR_INTERRUPTS();
        uint64_t offset_a = HNSWLIB_HEADER_BYTES + header.offsetData +
            (uint64_t) row_for_label[members[i - 1].label] * header.sizeDataPerElement;
        uint64_t offset_b = HNSWLIB_HEADER_BYTES + header.offsetData +
            (uint64_t) row_for_label[members[i].label] * header.sizeDataPerElement;
        if (!hnsw_pread_exact(graph_fd, a, vector_bytes, offset_a) ||
            !hnsw_pread_exact(graph_fd, b, vector_bytes, offset_b))
            ereport(ERROR, (errmsg("pg_cuvs: cannot read duplicate source vectors")));
        if (!hnsw_source_vectors_equal(a, b, dim))
        {
            result = HNSW_SOURCE_TIDS_CONFLICTING;
            break;
        }
    }
    pfree(a);
    pfree(b);
    pfree(window_buffer);
    pfree(row_for_label);
    pfree(members);
    return result;
}

static void
hnsw_check_exported_tids(HnswFillRes *res, int bytes_per_dim, const HnswPageSource *page)
{
    FILE *file = hnsw_open_stream("exported CAGRA TIDs", res->tids_fd);
    CuvsTidsHeader header;
    int rc;

    if (file == NULL)
        ereport(ERROR, (errmsg("pg_cuvs: cannot open exported CAGRA TIDs: %m")));
    rc = cuvs_tids_read(file, &header, &res->tids);
    fclose(file);
    if (rc != 0)
        ereport(ERROR, (errmsg("pg_cuvs: invalid exported CAGRA TIDs")));
    res->tid_result = hnsw_page_rows_result(page, res->tids, (uint64_t) header.n_vecs,
                                            hnsw_file_tid_result(res->shm_fd, res->tids_fd,
                                                                 res->tids, &header,
                                                                 bytes_per_dim));
    free(res->tids);
    res->tids = NULL;
}

static CUVS_PG_NORETURN_PREFIX void hnsw_reject_missing_file_binding(void) CUVS_PG_NORETURN_SUFFIX;
static CUVS_PG_NORETURN_PREFIX void hnsw_reject_conflicting_source_tids(void) CUVS_PG_NORETURN_SUFFIX;

static void
hnsw_reject_conflicting_source_tids(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             errmsg("pg_cuvs: source CAGRA index has duplicate heap TIDs with different vectors"),
             errhint("REINDEX the source CAGRA index before converting it, or build the HNSW index from the heap.")));
}

static void
hnsw_reject_missing_file_binding(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             errmsg("pg_cuvs: hnswlib_file sidecar has no matching CAGRA generation binding"),
             errhint("Use mode 'nsw' to convert the current CAGRA graph, or REINDEX the source with cuvs.cpu_hnsw_fallback enabled. "
                     "If CREATE INDEX CONCURRENTLY left an invalid target index, drop that index before retrying.")));
}

static bool
hnsw_source_binding_cancel_pending(void)
{
    return QueryCancelPending || ProcDiePending;
}

static bool
hnsw_source_binding_matches(const char *graph_path, FILE *graph, FILE *tids)
{
    char path[1056];
    CuvsHnswSourceBinding recorded;
    FILE *file;
    bool found;

    snprintf(path, sizeof(path), "%s%s", graph_path, CUVS_HNSW_SOURCE_SUFFIX);
    file = AllocateFile(path, PG_BINARY_R);
    if (file == NULL)
        return false;
    found = cuvs_hnsw_source_binding_read(file, fileno(graph), fileno(tids),
                                         &recorded, hnsw_source_binding_cancel_pending);
    FreeFile(file);
    CHECK_FOR_INTERRUPTS();
    return found;
}

/*
 * A concurrent build can only write a new, not-ready target. Replacing the
 * pages of an existing index still requires the caller's exclusive lock.
 */
static void
hnsw_prepare_source_target(Relation target)
{
    BlockNumber current = RelationGetNumberOfBlocks(target);

    if (current > 0)
    {
        if (!CheckRelationLockedByMe(target, AccessExclusiveLock, false))
            ereport(ERROR,
                    (errmsg("pg_cuvs: HNSW build target \"%s\" already has %u pages",
                            RelationGetRelationName(target), current)));
        RelationTruncate(target, 0);
    }
    RelationSetTargetBlock(target, InvalidBlockNumber);
}

static void hnsw_import_empty_build_result(Relation indexRel,
                                           const CuvsHnswBuildResult *build,
                                           uint16_t m, uint16_t metapage_ef);

/* Compare an exported fp32 vector (as it will be stored on the target page)
 * against the value produced by the target index expression. */
static bool
hnsw_source_vector_matches(const float *stored_fp32, Datum value,
                           int dim, int bytes_per_dim, uint32_t metric)
{
    struct varlena *vec = PG_DETOAST_DATUM(value);
    const char *data = (const char *)vec;
    const float *row = (const float *)(data + PGV_VEC_HEADER_SIZE);
    int16 vdim;
    bool division_matches = true;
    bool reciprocal_matches = true;
    double squared = 0.0;
    double norm;
    float inv;

    if (VARSIZE(vec) != (uint32)(PGV_VEC_HEADER_SIZE + dim * bytes_per_dim))
        return false;
    memcpy(&vdim, data + VARHDRSZ, sizeof(vdim));
    if (vdim != dim)
        return false;
    if (bytes_per_dim == sizeof(uint16))
    {
        for (int i = 0; i < dim; i++)
        {
            uint16 expected;

            memcpy(&expected, data + PGV_VEC_HEADER_SIZE + (size_t)i * sizeof(uint16),
                   sizeof(expected));
            if (float_to_half(stored_fp32[i]) != expected)
                return false;
        }
        return true;
    }
    if (metric != CUVS_METRIC_COSINE)
        return hnsw_source_vectors_equal(stored_fp32, row, dim);

    for (int i = 0; i < dim; i++)
        squared += (double)row[i] * row[i];
    if (squared <= 0.0)
        return false;
    norm = sqrt(squared);
    inv = (float)(1.0 / norm);
    for (int i = 0; i < dim && (division_matches || reciprocal_matches); i++)
    {
        /* Older upper-layer exports used a float reciprocal. */
        float a = (float)(row[i] / norm);
        float b = row[i] * inv;
        float actual = stored_fp32[i];

        if (!isfinite(actual))
            return false;
        division_matches &= actual == a;
        reciprocal_matches &= actual == b;
    }
    return division_matches || reciprocal_matches;
}

/*
 * Build-snapshot reconciliation matcher used before writing index pages
 * in concurrent source conversions (CREATE/REINDEX INDEX CONCURRENTLY).
 */
typedef struct HnswConcMatcher
{
    Snapshot             snapshot;
    IndexFetchTableData *fetch;
    EState              *estate;
    ExprContext         *context;
    TupleTableSlot      *slot;
    IndexInfo           *target_info;
    ExprState           *predicate;
    BlockNumber          heap_blocks;
    int                  dim;
    int                  bytes_per_dim;
    uint32_t             metric;
    Oid                  collation;
    FmgrInfo            *half_norm;
    FmgrInfo             half_normalize;
} HnswConcMatcher;

static void
hnsw_conc_matcher_init(HnswConcMatcher *m, Relation heap, Relation target)
{
    Form_pg_attribute attr = TupleDescAttr(RelationGetDescr(target), 0);

    memset(m, 0, sizeof(*m));
    m->snapshot = GetActiveSnapshot();
    Assert(m->snapshot != NULL && IsMVCCSnapshot(m->snapshot));
    Assert(!target->rd_index->indisready);
    m->fetch = cuvs_pg_table_index_fetch_begin(heap);
    m->estate = CreateExecutorState();
    m->context = GetPerTupleExprContext(m->estate);
    m->slot = table_slot_create(heap, NULL);
    m->target_info = BuildIndexInfo(target);
    Assert(m->target_info->ii_NumIndexAttrs == 1);
    m->predicate = ExecPrepareQual(m->target_info->ii_Predicate, m->estate);
    m->heap_blocks = RelationGetNumberOfBlocks(heap);
    m->dim = attr->atttypmod;
    m->bytes_per_dim = bytes_per_dim_for_typid(attr->atttypid);
    m->metric = cagra_index_metric(RelationGetRelid(target));
    m->collation = target->rd_indcollation[0];
    m->context->ecxt_scantuple = m->slot;

    if (m->bytes_per_dim == sizeof(uint16) && m->metric == CUVS_METRIC_COSINE)
    {
        const int norm_proc = 2; /* pgvector HNSW cosine support function */
        Oid type = attr->atttypid;
        Oid norm_oid = index_getprocid(target, 1, norm_proc);
        char *schema = get_namespace_name(get_func_namespace(norm_oid));
        List *name = list_make2(makeString(schema), makeString("l2_normalize"));

        m->half_norm = index_getprocinfo(target, 1, norm_proc);
        fmgr_info(LookupFuncName(name, 1, &type, false), &m->half_normalize);
    }
}

static bool
hnsw_conc_matcher_check(HnswConcMatcher *m, uint64_t tid_encoded,
                        const float *exported_vec)
{
    uint32_t heap_block;
    uint16_t heap_off;
    ItemPointerData tid;
    bool call_again = false;
    bool matches = false;

    cuvs_tid_decode(tid_encoded, &heap_block, &heap_off);
    ItemPointerSet(&tid, heap_block, heap_off);
    if (ItemPointerIsValid(&tid) && heap_block < m->heap_blocks &&
        table_index_fetch_tuple(m->fetch, &tid, m->snapshot, m->slot,
                                &call_again, NULL) &&
        ExecQual(m->predicate, m->context))
    {
        Datum value;
        bool isnull;
        MemoryContext old;

        FormIndexDatum(m->target_info, m->slot, m->estate, &value, &isnull);
        old = MemoryContextSwitchTo(m->context->ecxt_per_tuple_memory);
        if (!isnull && m->half_norm)
        {
            if (DatumGetFloat8(FunctionCall1Coll(m->half_norm, m->collation, value)) > 0)
                value = FunctionCall1Coll(&m->half_normalize, m->collation, value);
            else
                isnull = true;
        }
        if (!isnull)
            matches = hnsw_source_vector_matches(exported_vec, value,
                                                 m->dim, m->bytes_per_dim, m->metric);
        MemoryContextSwitchTo(old);
    }
    ExecClearTuple(m->slot);
    ResetExprContext(m->context);
    return matches;
}

static void
hnsw_conc_matcher_end(HnswConcMatcher *m)
{
    if (m->fetch)
    {
        table_index_fetch_end(m->fetch);
        m->fetch = NULL;
    }
    if (m->slot)
    {
        ExecDropSingleTupleTableSlot(m->slot);
        m->slot = NULL;
    }
    if (m->estate)
    {
        FreeExecutorState(m->estate);
        m->estate = NULL;
    }
}

/* Populate dead_entries, upper_live_nodes, and finalized entrypoint directly
 * from an in-memory ElemDesc array, then repair all surviving elements. */
static void
hnsw_conc_prepare_and_repair_elems(HnswConcFilter *f, ElemDesc *elems, int m)
{
    hnsw_conc_filter_prepare_dead_tables(f);
    if (f->n_live == 0)
        return;
    for (uint64_t i = 0; i < f->n_orig; i++)
    {
        if (hnsw_conc_is_dead(f, i))
            hnsw_conc_filter_record_dead(f, (uint32_t)i, (uint8_t)elems[i].level,
                                         elems[i].lv0_links, elems[i].lv0_count,
                                         elems[i].upper_links, elems[i].upper_counts);
        else
            hnsw_conc_filter_record_live_level(f, (uint32_t)i, (uint8_t)elems[i].level);
    }
    hnsw_conc_filter_finalize(f);
    if (f->n_dead > 0)
    {
        for (uint64_t i = 0; i < f->n_orig; i++)
        {
            if ((i & 4095) == 0)
                CHECK_FOR_INTERRUPTS();
            if (!hnsw_conc_is_dead(f, i))
                hnsw_conc_repair_elem(f, (uint32_t)i, m, &elems[i]);
        }
        hnsw_conc_ensure_upper_reachability_elems(f, elems, m);
    }
}

/* Layout, connectivity check, metapage, and one-pair-per-page writer for the
 * hnswlib / hnswlib_file source conversion path. conc_filter is non-NULL only
 * during concurrent builds with n_live > 0. */
static void
hnsw_hnswlib_layout_and_write_pages(Relation hnsw_rel, FILE *hf,
                                    const HnswlibHeader *hdr, ElemDesc *elems,
                                    size_t N, int dim, int bytes_per_dim, int M,
                                    uint16_t metapage_ef, bool hnsw_unlogged,
                                    const HnswConcFilter *conc_filter,
                                    float *vec_buf,
                                    CuvsConnectivity *connectivity_out)
{
    size_t n_live = (conc_filter != NULL) ? (size_t)conc_filter->n_live : N;
    int    ep = (conc_filter != NULL) ? (int)conc_filter->entry_node : hdr->enterpointNode;
    int    eff_maxlevel = (conc_filter != NULL) ? (int)conc_filter->max_level : hdr->maxlevel;
    uint32_t next_blkno = 1;
    CuvsConnectivity connectivity;
    Page page;
    PgvHnswPageOpaque *opaque;
    PgvHnswMeta *metap;

    /*
     * One page per live element (elem tuple at offno=1, neigh tuple at offno=2).
     * Block 0 is the metapage, so live elements start at block 1.
     */
    for (size_t i = 0; i < N; i++)
    {
        if (conc_filter != NULL && hnsw_conc_is_dead(conc_filter, (uint64_t)i))
        {
            elems[i].elem_blkno  = 0;
            elems[i].elem_offno  = 0;
            elems[i].neigh_blkno = 0;
            elems[i].neigh_offno = 0;
            continue;
        }
        elems[i].elem_blkno  = next_blkno;
        elems[i].elem_offno  = 1;
        elems[i].neigh_blkno = next_blkno;
        elems[i].neigh_offno = 2;
        next_blkno++;
    }

    check_hnsw_pair_fit(dim, bytes_per_dim, M, eff_maxlevel);

    connectivity = (conc_filter != NULL && conc_filter->n_dead > 0)
        ? hnsw_check_elements_filtered(elems, conc_filter)
        : hnsw_check_elements(elems, N, ep);
    hnsw_notice_connectivity(&connectivity);
    if (connectivity_out)
        *connectivity_out = connectivity;

    /* ---- Write metapage (block 0) ---- */
    page = (Page)palloc(BLCKSZ);
    PageInit(page, BLCKSZ, sizeof(PgvHnswPageOpaque));

    opaque = (PgvHnswPageOpaque *) PageGetSpecialPointer(page);
    opaque->nextblkno = InvalidBlockNumber;
    opaque->unused    = 0;
    opaque->page_id   = PGV_HNSW_PAGE_ID;

    metap = (PgvHnswMeta *) PageGetContents(page);
    memset(metap, 0, sizeof(*metap));
    metap->magicNumber    = PGV_HNSW_MAGIC;
    metap->version        = PGV_HNSW_VERSION;
    metap->dimensions     = (uint32_t)dim;
    metap->m              = (uint16_t)M;
    metap->efConstruction = metapage_ef ? metapage_ef : (uint16_t)hdr->efConstruction;

    if (ep >= 0 && (size_t)ep < N && elems[ep].elem_blkno != 0)
    {
        metap->entryBlkno  = elems[ep].elem_blkno;
        metap->entryOffno  = elems[ep].elem_offno;
        metap->entryLevel  = (int16_t)elems[ep].level;
    }
    else
    {
        metap->entryBlkno  = InvalidBlockNumber;
        metap->entryOffno  = 0;
        metap->entryLevel  = -1;
    }
    /* insertPage: last element block (block n_live = last element page). */
    metap->insertPage = (uint32_t)n_live;

    ((PageHeader)page)->pd_lower =
        (uint16_t)(((char *)metap + sizeof(PgvHnswMeta)) - (char *)page);
    hnsw_stage_metapage_tail(hnsw_rel,page,&connectivity,false);

    hnsw_publish_staged_page(hnsw_rel, page, hnsw_unlogged);
    pfree(page);

    /* ---- Write element+neighbor pages ---- */
    for (size_t i = 0; i < N; i++)
    {
        long elem_offset;

        if (elems[i].elem_blkno == 0)
            continue;
        elem_offset = (long)HNSWLIB_HEADER_BYTES
                    + (long)hdr->offsetLevel0
                    + (long)(i * hdr->sizeDataPerElement)
                    + (long)hdr->offsetData;
        if (fseek(hf, elem_offset, SEEK_SET) != 0)
        {
            ereport(ERROR,
                    (errmsg("pg_cuvs: fseek to vector for element %zu failed",
                            i)));
        }

        if (fread(vec_buf, sizeof(float), (size_t)dim, hf) != (size_t)dim)
        {
            ereport(ERROR,
                    (errmsg("pg_cuvs: short read on vector for element %zu", i)));
        }

        write_elem_page_chained(hnsw_rel,
                                elems[i].elem_blkno,
                                (uint32_t)n_live,
                                &elems[i],
                                vec_buf,
                                dim, bytes_per_dim, M,
                                N, hnsw_unlogged,
                                hnsw_lookup_elem_array, elems);
    }
}

/* Internal helper: fill an existing HNSW index from hnswlib sidecar.
 * Called by pg_cuvs_build_hnsw() for modes 'hnswlib' and 'hnswlib_file'.
 * use_shm=true  → daemon runs from_cagra() → /dev/shm (no disk I/O)
 * use_shm=false → reads pre-built .hnsw sidecar from index_dir */
static void
fill_hnsw_from_hnswlib_impl(Oid cagra_oid, Relation hnsw_rel, Relation conc_heap,
                           bool use_shm, int source_m, uint16_t metapage_ef,
                           HnswFillRes *res, const HnswPageSource *page)
{
    Oid hnsw_oid = RelationGetRelid(hnsw_rel);
    const CuvsPageExportSource *page_export = NULL;
#ifdef CUVS_PAGE_FORMAT
    CuvsPageExportSource page_buffer;
#endif
    /* A page-format index keeps its files in the daemon's private storage,
     * so hnswlib_file receives the build's file from the daemon too. */
    bool from_daemon = use_shm || page != NULL;

    /* ---- 0. pgvector compatibility check ---- */
    /* pg_cuvs_import_hnsw is pinned to pgvector HNSW_VERSION=1 (stable since
     * pgvector 0.5.0, Aug 2023). Warn if pgvector is not installed; error if
     * the target index's metapage format would be unreadable. */
    {
        Oid vec_oid = get_extension_oid("vector", true /* missing_ok */);
        if (!OidIsValid(vec_oid))
            ereport(ERROR,
                    (errmsg("pg_cuvs: pgvector extension is not installed; "
                            "pg_cuvs_build_hnsw requires pgvector 0.5.0+"),
                     errhint("Run: CREATE EXTENSION vector;")));
        cuvs_warn_pgvector_version();   /* Wave 1: version-range guard */
    }

    /* ---- 1. Open CAGRA source index to get db_oid, index_oid, dim ---- */
    Relation cagra_rel = index_open(cagra_oid, AccessShareLock);

    uint32_t db_oid    = (uint32_t)MyDatabaseId;
    uint32_t index_oid = (uint32_t)cagra_oid;
    const char *idir   = pstrdup(cuvs_resolve_index_dir_rel(cagra_rel));

    /* Infer dim from the index tuple descriptor (atttypmod on the first attr). */
    int dim = 0;
    if (RelationGetDescr(cagra_rel)->natts >= 1)
        dim = (int)TupleDescAttr(RelationGetDescr(cagra_rel), 0)->atttypmod;

    if (dim <= 0)
        ereport(ERROR,
                (errmsg("pg_cuvs: cannot determine vector dimension from cagra "
                        "index %u; atttypmod=%d", cagra_oid, dim)));

    index_close(cagra_rel, AccessShareLock);

    /* ---- 1b. Validate target index before opening it ---- */
    /* Look up via syscache to avoid opening a non-HNSW index first. */
    bool hnsw_unlogged = false;  /* set below; true = skip WAL on page writes */
    int  bytes_per_dim = 4;      /* #162: set from the target's actual type below */
    {
        HeapTuple tup = SearchSysCache1(RELOID, ObjectIdGetDatum(hnsw_oid));
        if (!HeapTupleIsValid(tup))
            ereport(ERROR,
                    (errmsg("pg_cuvs: target relation with OID %u not found",
                            hnsw_oid)));

        Form_pg_class cf = (Form_pg_class) GETSTRUCT(tup);

        /* Must be an index */
        if (cf->relkind != RELKIND_INDEX)
        {
            char *name = pstrdup(NameStr(cf->relname));
            ReleaseSysCache(tup);
            ereport(ERROR,
                    (errmsg("pg_cuvs: \"%s\" is not an index", name)));
        }

        /* Must use the 'hnsw' or 'pg_cuvs_hnsw' access method. The latter is
         * the Phase 3K AM whose ambuild fills its own relation in pgvector
         * page format, so it is a valid conversion target as well. */
        {
            Oid hnsw_amoid      = get_am_oid("hnsw", true);
            Oid cuvs_hnsw_amoid = get_am_oid("pg_cuvs_hnsw", true);
            if (cf->relam != hnsw_amoid && cf->relam != cuvs_hnsw_amoid)
            {
                char *name = pstrdup(NameStr(cf->relname));
                ReleaseSysCache(tup);
                ereport(ERROR,
                        (errmsg("pg_cuvs: index \"%s\" is not a pgvector HNSW index; "
                                "pg_cuvs_build_hnsw requires USING hnsw",
                                name)));
            }
        }

        /* Dimension must match the source CAGRA index */
        {
            int tgt_dim = 0;
            AttrNumber  natts = cf->relnatts;
            if (natts >= 1)
            {
                HeapTuple attup = SearchSysCache2(ATTNUM,
                                                   ObjectIdGetDatum(hnsw_oid),
                                                   Int16GetDatum(1));
                if (HeapTupleIsValid(attup))
                {
                    Form_pg_attribute att = (Form_pg_attribute) GETSTRUCT(attup);
                    tgt_dim = (int)att->atttypmod;
                    /* #162: must read atttypid before ReleaseSysCache — the
                     * tuple (and att, which points into it) is invalid after. */
                    bytes_per_dim = bytes_per_dim_for_typid(att->atttypid);
                    ReleaseSysCache(attup);
                }
            }
            if (tgt_dim > 0 && tgt_dim != dim)
            {
                char *name = pstrdup(NameStr(cf->relname));
                ReleaseSysCache(tup);
                ereport(ERROR,
                        (errmsg("pg_cuvs: dimension mismatch: source CAGRA index has "
                                "dim=%d but target HNSW index \"%s\" has dim=%d",
                                dim, name, tgt_dim)));
            }
        }

        /* Detect UNLOGGED target: WAL will be skipped for faster import.
         * UNLOGGED indexes are not crash-safe; the caller is responsible
         * for rebuilding after crash recovery. */
        hnsw_unlogged = (cf->relpersistence == RELPERSISTENCE_UNLOGGED);

        ReleaseSysCache(tup);
    }

    if (hnsw_unlogged)
        ereport(NOTICE,
                (errmsg("pg_cuvs: target HNSW index is UNLOGGED — "
                        "WAL skipped for faster import; "
                        "index must be rebuilt after crash recovery")));

    /* ---- 2. Build sidecar paths ---- */
    char hnsw_path[1024];
    char tids_path[1024];

    if (from_daemon)
    {
        /* Request daemon to run from_cagra() → /dev/shm (no disk I/O), or
         * for a page-format hnswlib_file, to pass the build's file. */
        if (!cuvs_socket_path || cuvs_socket_path[0] == '\0')
            ereport(ERROR, (errmsg("pg_cuvs: daemon socket not set")));
#ifdef CUVS_PAGE_FORMAT
        page_export = hnsw_page_export_source(page, res, &page_buffer);
        if (page_export != NULL && !use_shm)
            page_buffer.flags |= CUVS_PAGE_EXPORT_HNSW_FILE;
#endif
        cuvs_identity_oid(cagra_oid);
        int shm_rc = cuvs_ipc_export_hnsw_shm(
            cuvs_socket_path, db_oid, index_oid, hnsw_path, sizeof(hnsw_path),
            &res->shm_fd, &res->tids_fd, page_export);
        if (shm_rc != CUVS_STATUS_OK)
        {
#ifdef CUVS_PAGE_FORMAT
            /* As a legacy file without a binding: the caller refuses it, or
             * rebuilds an existing target from the heap. */
            if (page_export != NULL && shm_rc == CUVS_STATUS_PAGE_HNSW_FILE_ABSENT)
            {
                res->tid_result = HNSW_SOURCE_FILE_ABSENT;
                return;
            }
            if (page_export != NULL)
                hnsw_report_page_export(cagra_oid, shm_rc);
#endif
            cuvs_report_proto_mismatch(shm_rc);
            ereport(ERROR,
                    (errmsg("pg_cuvs: export_hnsw_shm failed (status=%d); "
                            "ensure cagra index %u is loaded in daemon", shm_rc, cagra_oid)));
        }
        snprintf(tids_path, sizeof(tids_path), "exported CAGRA TIDs");
    }
    else
    {
        snprintf(hnsw_path, sizeof(hnsw_path), "%s/%u_%u.hnsw", idir, db_oid, index_oid);
        snprintf(tids_path, sizeof(tids_path), "%s/%u_%u.tids", idir, db_oid, index_oid);
    }

    /* ---- 3. Parse hnswlib binary header ---- */
    FILE *hf = hnsw_open_stream(hnsw_path, res->shm_fd);
    if (!hf)
        ereport(ERROR,
                (errmsg("pg_cuvs: cannot open .hnsw sidecar \"%s\": %m",
                        hnsw_path)));
    res->hf = hf;

    /* Read the matching TID file before parsing the graph. */
    FILE *tf = from_daemon ? hnsw_open_stream(tids_path, res->tids_fd)
                          : AllocateFile(tids_path, PG_BINARY_R);
    if (!tf)
    {
        ereport(ERROR,
                (errmsg("pg_cuvs: cannot open .tids sidecar \"%s\": %m",
                        tids_path)));
    }

    if (!from_daemon && !hnsw_source_binding_matches(hnsw_path, hf, tf))
    {
        FreeFile(tf);
        hnsw_reject_missing_file_binding();
    }

    CuvsTidsHeader tids_hdr;
    uint64_t *tids = NULL;

    PG_TRY();
    {
        if (cuvs_tids_read(tf, &tids_hdr, &tids) != 0)
            ereport(ERROR,
                    (errmsg("pg_cuvs: failed to read/validate .tids sidecar \"%s\"",
                            tids_path)));
        res->tids = tids;
        res->tid_result = hnsw_page_rows_result(page, tids, (uint64_t) tids_hdr.n_vecs,
                                                hnsw_file_tid_result(fileno(hf), fileno(tf), tids,
                                                                     &tids_hdr, bytes_per_dim));
    }
    PG_FINALLY();
    {
        if (from_daemon)
            fclose(tf);
        else
            FreeFile(tf);
    }
    PG_END_TRY();
#ifdef CUVS_PAGE_FORMAT
    /* A page-format hnswlib_file is a file the daemon read from disk. Check
     * its whole layout against the TIDs before parsing it. */
    if (page_export != NULL && !use_shm)
    {
        HnswlibHeader checked;
        char error[160];

        if (!hnsw_file_preflight(res->shm_fd, res->tids_fd, (uint64_t) tids_hdr.n_vecs,
                                 tids_hdr.dim, tids_hdr.metric, bytes_per_dim, false, 0,
                                 &checked, NULL, NULL, NULL, hnsw_pg_check_interrupts,
                                 error, sizeof(error)))
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_CORRUPTED),
                     errmsg("pg_cuvs: the hnswlib file of source CAGRA index %u is invalid: %s",
                            cagra_oid, error),
                     errhint("REINDEX the source CAGRA index with cuvs.cpu_hnsw_fallback enabled, or use mode hnswlib.")));
    }
#endif
    if (res->tid_result != HNSW_SOURCE_TIDS_UNIQUE)
        return;

    HnswlibHeader hdr;
    memset(&hdr, 0, sizeof(hdr));

    if (fread(&hdr.offsetLevel0,       sizeof(size_t), 1, hf) != 1 ||
        fread(&hdr.maxElements,        sizeof(size_t), 1, hf) != 1 ||
        fread(&hdr.curElementCount,    sizeof(size_t), 1, hf) != 1 ||
        fread(&hdr.sizeDataPerElement, sizeof(size_t), 1, hf) != 1 ||
        fread(&hdr.labelOffset,        sizeof(size_t), 1, hf) != 1 ||
        fread(&hdr.offsetData,         sizeof(size_t), 1, hf) != 1 ||
        fread(&hdr.maxlevel,           sizeof(int),    1, hf) != 1 ||
        fread(&hdr.enterpointNode,     sizeof(int),    1, hf) != 1 ||
        fread(&hdr.maxM,               sizeof(size_t), 1, hf) != 1 ||
        fread(&hdr.maxM0,              sizeof(size_t), 1, hf) != 1 ||
        fread(&hdr.M,                  sizeof(size_t), 1, hf) != 1 ||
        fread(&hdr.mult,               sizeof(double), 1, hf) != 1 ||
        fread(&hdr.efConstruction,     sizeof(size_t), 1, hf) != 1)
    {
        ereport(ERROR,
                (errmsg("pg_cuvs: short read on .hnsw header \"%s\"",
                        hnsw_path)));
    }

    size_t N  = hdr.curElementCount;
    int    M  = (int)hdr.M;
    int    M0 = (int)hdr.maxM0;   /* should == 2*M */

    if (N == 0)
    {
        ereport(ERROR, (errmsg("pg_cuvs: .hnsw sidecar is empty (N=0)")));
    }
    if (M <= 0 || M0 <= 0)
    {
        ereport(ERROR, (errmsg("pg_cuvs: invalid M=%d M0=%d in .hnsw header",
                               M, M0)));
    }

    /* Every field the parser reads must lie inside one element slot, and the
     * level-0 block must fit in memory arithmetic. A file need not have been
     * written by this daemon's serializer. */
    {
        uint64_t links_end, label_end, block_bytes;

        if (!hnsw_add_u64(hdr.offsetLevel0, ((uint64_t) M0 + 1) * sizeof(int), &links_end) ||
            !hnsw_add_u64(hdr.labelOffset, sizeof(size_t), &label_end) ||
            links_end > hdr.sizeDataPerElement || label_end > hdr.sizeDataPerElement ||
            !hnsw_mul_u64(N, hdr.sizeDataPerElement, &block_bytes) || block_bytes > SIZE_MAX / 2)
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_CORRUPTED),
                     errmsg("pg_cuvs: .hnsw header in \"%s\" places links or labels outside an element",
                            hnsw_path)));
    }

    hnsw_report_source_m(source_m, M);

    if ((size_t)tids_hdr.n_vecs != N)
    {
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_cuvs: .tids has %lld entries but .hnsw has %zu elements",
                        (long long)tids_hdr.n_vecs, N),
                 errhint("Build the HNSW index from the heap, or use mode 'nsw' to convert the resident CAGRA graph.")));
    }

    /* ---- 4b. Metric (opclass) compatibility check ---- */
    /* Map the target HNSW's opclass name to a CUVS_METRIC_* value and verify
     * it matches the source CAGRA's metric stored in the .tids header.
     * Importing L2 CAGRA into cosine/IP HNSW would return nonsense distances. */
    {
        HeapTuple   idxtup;
        Datum       indclassDatum;
        bool        isnull;
        uint32_t    tgt_metric = CUVS_METRIC_L2; /* default if lookup fails */

        idxtup = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(hnsw_oid));
        if (HeapTupleIsValid(idxtup))
        {
            indclassDatum = SysCacheGetAttr(INDEXRELID, idxtup,
                                             Anum_pg_index_indclass, &isnull);
            if (!isnull)
            {
                oidvector *indclass = (oidvector *) DatumGetPointer(indclassDatum);
                Oid        opclassOid = indclass->values[0];
                HeapTuple  opctup = SearchSysCache1(CLAOID,
                                                     ObjectIdGetDatum(opclassOid));
                if (HeapTupleIsValid(opctup))
                {
                    Form_pg_opclass opcf = (Form_pg_opclass) GETSTRUCT(opctup);
                    const char *nm = NameStr(opcf->opcname);
                    if (strstr(nm, "cosine"))    tgt_metric = CUVS_METRIC_COSINE;
                    else if (strstr(nm, "_ip"))  tgt_metric = CUVS_METRIC_IP;
                    ReleaseSysCache(opctup);
                }
            }
            ReleaseSysCache(idxtup);
        }

        if (tgt_metric != (uint32_t)tids_hdr.metric)
        {
            static const char *mname[] = { "l2", "cosine", "ip" };
            const char *src_m = (tids_hdr.metric < 3) ? mname[tids_hdr.metric] : "unknown";
            const char *tgt_m = (tgt_metric < 3) ? mname[tgt_metric] : "unknown";
            ereport(ERROR,
                    (errmsg("pg_cuvs: metric mismatch: source CAGRA uses %s "
                            "but target HNSW opclass uses %s",
                            src_m, tgt_m)));
        }
    }

    /* ---- 5. Read level-0 block into memory ---- */
    /*
     * After reading the 13 header fields the file pointer is at position 96
     * (the header byte count). The level-0 DATA block starts immediately after
     * the header; hdr.offsetLevel0 is an INTRA-ELEMENT offset (where the link
     * array sits within each sizeDataPerElement slot), not a file offset.
     *
     * No seek needed here: file is already positioned at byte 96 = start of
     * the level-0 block. (An explicit seek with SEEK_SET would rewind to 0.)
     */

    size_t lv0_block_bytes = N * hdr.sizeDataPerElement;
    char  *lv0_block = (char *) malloc(lv0_block_bytes);
    if (!lv0_block)
    {
        ereport(ERROR, (errmsg("pg_cuvs: out of memory for level-0 block "
                               "(%zu bytes)", lv0_block_bytes)));
    }
    res->lv0_block = lv0_block;

    if (fread(lv0_block, 1, lv0_block_bytes, hf) != lv0_block_bytes)
    {
        ereport(ERROR,
                (errmsg("pg_cuvs: short read on level-0 block in \"%s\"",
                        hnsw_path)));
    }

    /* ---- 6. Parse element descriptors ---- */
    ElemDesc *elems = (ElemDesc *) calloc(N, sizeof(ElemDesc));
    if (!elems)
    {
        ereport(ERROR, (errmsg("pg_cuvs: out of memory for element descriptors")));
    }
    res->elems       = elems;
    res->elems_cap   = N;
    res->n_elems     = N;
    res->n_exported  = N;
    res->elems_maxM0 = (size_t)M0;

    /* Each label names one TID row once. A zero-filled or repeated label
     * would otherwise bind several elements to one heap TID. */
    uint8 *label_seen = palloc_extended((N + 7) / 8, MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);

    for (size_t i = 0; i < N; i++)
    {
        char *base = lv0_block + i * hdr.sizeDataPerElement;

        /* level-0 links: [int link_count][int links[M0]] at offsetLevel0 within element */
        char *lv0ptr = base + hdr.offsetLevel0;
        int lv0_count;
        memcpy(&lv0_count, lv0ptr, sizeof(int));
        if (lv0_count < 0 || lv0_count > M0)
            lv0_count = 0;

        elems[i].lv0_count = lv0_count;
        elems[i].lv0_links = (int *) malloc((size_t)M0 * sizeof(int));
        if (!elems[i].lv0_links)
        {
            ereport(ERROR, (errmsg("pg_cuvs: out of memory for lv0 links")));
        }
        memcpy(elems[i].lv0_links, lv0ptr + sizeof(int),
               (size_t)M0 * sizeof(int));

        /* label (item_id) at labelOffset — used to look up heap TID.
         * An out-of-range label has no heap TID; falling back to 0 would write
         * an invalid ItemPointer (posid=0), and pgvector's heaptids loop stops
         * at the first invalid entry — the element would silently return
         * nothing and look deletable to vacuum.  Fail loudly instead. */
        size_t label;
        memcpy(&label, base + hdr.labelOffset, sizeof(size_t));
        if (label >= (size_t)tids_hdr.n_vecs)
            ereport(ERROR,
                    (errmsg("pg_cuvs: .hnsw element %zu has label %zu but "
                            ".tids has only %lld entries",
                            i, label, (long long)tids_hdr.n_vecs)));
        if (label_seen[label / 8] & (1u << (label % 8)))
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_CORRUPTED),
                     errmsg("pg_cuvs: .hnsw element %zu repeats label %zu in \"%s\"",
                            i, label, hnsw_path)));
        label_seen[label / 8] |= (uint8) (1u << (label % 8));
        elems[i].tid_encoded = tids[label];

        /* level and upper links come from the upper-level block; set defaults */
        elems[i].level        = 0;
        elems[i].upper_links  = NULL;
        elems[i].upper_counts = NULL;
    }

    pfree(label_seen);
    free(lv0_block);
    res->lv0_block = NULL;

    /* ---- 7. Read upper-level link lists ---- */
    /*
     * Upper-level data follows the level-0 block.  For each element i:
     *   uint32 linkListSize
     *   if linkListSize > 0:
     *     for levels 1..element_level: [int link_count][int links[M]]
     *     element_level = linkListSize / sizeLinksPerElement
     *     sizeLinksPerElement = (M + 1) * sizeof(int)
     */
    size_t sizeLinksPerElement = ((size_t)M + 1) * sizeof(int);

    for (size_t i = 0; i < N; i++)
    {
        uint32_t llsize = 0;
        if (fread(&llsize, sizeof(uint32_t), 1, hf) != 1)
        {
            ereport(ERROR,
                    (errmsg("pg_cuvs: short read on upper-level size for "
                            "element %zu in \"%s\"", i, hnsw_path)));
        }

        if (llsize == 0)
        {
            elems[i].level = 0;
            continue;
        }

        int elem_level = (int)(llsize / sizeLinksPerElement);
        if (elem_level <= 0)
        {
            /* skip unexpected data */
            fseek(hf, (long)llsize, SEEK_CUR);
            elems[i].level = 0;
            continue;
        }

        elems[i].level = elem_level;

        char *llbuf = (char *) malloc(llsize);
        if (!llbuf)
        {
            ereport(ERROR, (errmsg("pg_cuvs: out of memory for upper links "
                                   "element %zu", i)));
        }
        res->llbuf = llbuf;

        if (fread(llbuf, 1, llsize, hf) != llsize)
        {
            ereport(ERROR,
                    (errmsg("pg_cuvs: short read on upper links for element "
                            "%zu in \"%s\"", i, hnsw_path)));
        }

        elems[i].upper_links  = (int **) calloc((size_t)elem_level, sizeof(int *));
        elems[i].upper_counts = (int *)  calloc((size_t)elem_level, sizeof(int));
        if (!elems[i].upper_links || !elems[i].upper_counts)
        {
            ereport(ERROR, (errmsg("pg_cuvs: out of memory for upper link arrays")));
        }

        char *p = llbuf;
        /* levels 1..elem_level stored in order from level 1 upward */
        for (int lv = 1; lv <= elem_level; lv++)
        {
            int lv_idx = lv - 1;
            int lcount;
            memcpy(&lcount, p, sizeof(int));
            p += sizeof(int);
            if (lcount < 0 || lcount > M)
                lcount = 0;
            elems[i].upper_counts[lv_idx] = lcount;
            elems[i].upper_links[lv_idx]  = (int *) malloc((size_t)M * sizeof(int));
            if (!elems[i].upper_links[lv_idx])
            {
                ereport(ERROR,
                        (errmsg("pg_cuvs: out of memory for upper links lv=%d", lv)));
            }
            memcpy(elems[i].upper_links[lv_idx], p, (size_t)M * sizeof(int));
            p += (size_t)M * sizeof(int);
        }

        free(llbuf);
        res->llbuf = NULL;
    }

    fclose(hf);
    res->hf = NULL;
    free(tids);
    res->tids = NULL;

    /* ---- 8. Pre-write concurrent reconciliation (if CIC) + Layout pass ---- */
    size_t n_live = N;
    int    eff_maxlevel = hdr.maxlevel;
    float *vec_buf = (float *) palloc((size_t)dim * sizeof(float));

    if (conc_heap != NULL)
    {
        volatile bool matcher_open = false;
        HnswConcMatcher matcher;

        /* Re-open .hnsw to read vectors for snapshot reconciliation. */
        hf = hnsw_open_stream(hnsw_path, res->shm_fd);
        if (!hf)
            ereport(ERROR,
                    (errmsg("pg_cuvs: cannot re-open .hnsw \"%s\": %m", hnsw_path)));
        res->hf = hf;

        hnsw_conc_filter_init(&res->conc_filter, (uint64_t)N, M, M0,
                              hdr.maxlevel, (uint32_t)hdr.enterpointNode);
        PG_TRY();
        {
            hnsw_conc_matcher_init(&matcher, conc_heap, hnsw_rel);
            matcher_open = true;
            for (size_t i = 0; i < N; i++)
            {
                long elem_offset = (long)HNSWLIB_HEADER_BYTES
                                 + (long)hdr.offsetLevel0
                                 + (long)(i * hdr.sizeDataPerElement)
                                 + (long)hdr.offsetData;

                CHECK_FOR_INTERRUPTS();
                if (fseek(hf, elem_offset, SEEK_SET) != 0 ||
                    fread(vec_buf, sizeof(float), (size_t)dim, hf) != (size_t)dim)
                    ereport(ERROR,
                            (errmsg("pg_cuvs: failed reading vector for element %zu during reconciliation", i)));
                if (!hnsw_conc_matcher_check(&matcher, elems[i].tid_encoded, vec_buf))
                    hnsw_conc_mark_dead(&res->conc_filter, (uint64_t)i);
            }
        }
        PG_FINALLY();
        {
            if (matcher_open)
                hnsw_conc_matcher_end(&matcher);
        }
        PG_END_TRY();

        hnsw_conc_prepare_and_repair_elems(&res->conc_filter, elems, M);
        n_live = (size_t)res->conc_filter.n_live;
        res->n_elems = n_live;
        if (n_live == 0)
        {
            CuvsHnswBuildResult empty_build;

            pfree(vec_buf);
            memset(&empty_build, 0, sizeof(empty_build));
            empty_build.hnsw_fd = -1;
            empty_build.tids_fd = -1;
            empty_build.n_vecs = 0;
            empty_build.dim = (uint32_t)dim;
            empty_build.metric = (uint32_t)tids_hdr.metric;
            hnsw_import_empty_build_result(hnsw_rel, &empty_build, (uint16_t)M,
                                           metapage_ef ? metapage_ef : (uint16_t)hdr.efConstruction);
            return;
        }
        eff_maxlevel = (int)res->conc_filter.max_level;
    }

    /* Verify that elem+neigh fit on one page for the worst-case element level
     * before truncating or publishing target pages. */
    check_hnsw_pair_fit(dim, bytes_per_dim, M, eff_maxlevel);

    /* ---- 9. Re-open .hnsw to read vectors sequentially ---- */
    if (!res->hf)
    {
        hf = hnsw_open_stream(hnsw_path, res->shm_fd);
        if (!hf)
        {
            ereport(ERROR,
                    (errmsg("pg_cuvs: cannot re-open .hnsw \"%s\": %m", hnsw_path)));
        }
        res->hf = hf;
    }

    /* Seek to level-0 block, then to the offsetData of element 0 */
    if (fseek(hf, (long)hdr.offsetLevel0, SEEK_SET) != 0)
    {
        ereport(ERROR,
                (errmsg("pg_cuvs: fseek failed on re-opened \"%s\"", hnsw_path)));
    }

    hnsw_prepare_source_target(hnsw_rel);

    hnsw_hnswlib_layout_and_write_pages(hnsw_rel, hf, &hdr, elems, N,
                                        dim, bytes_per_dim, M, metapage_ef,
                                        hnsw_unlogged,
                                        conc_heap != NULL ? &res->conc_filter : NULL,
                                        vec_buf, NULL);

    pfree(vec_buf);
    /* hf / elems are released by the PG_FINALLY in fill_hnsw_from_hnswlib(). */

    ereport(NOTICE,
            (errmsg("pg_cuvs: imported %zu elements (dim=%d, M=%d) from "
                    "\"%s\" (use_shm=%d) into hnsw index %u",
                    n_live, dim, M, hnsw_path, (int)use_shm, hnsw_oid)));

    /* #165: nothing to unlink — the daemon removed the name before handing the
     * fd over, and this process (a different uid) could not have removed it.
     * hnsw_fill_res_free() closes the fd, which releases the inode. */
}

/* #161: returns the actual element count written, so ambuild() can report
 * accurate index_tuples/heap_tuples without inferring it from the relation's
 * block count — an inference that assumed exactly one element per page and
 * breaks once packing (fill_hnsw_from_cagra_ipc()'s nsw path) makes that
 * assumption false. res.n_elems is set by the _impl on the success path
 * (before PG_FINALLY frees the pointer fields, which never touches this
 * scalar) and is unreachable on the error path, where PG_TRY's longjmp
 * skips the return entirely — no stale-value case to guard against. */
static size_t
fill_hnsw_from_hnswlib(Oid cagra_oid, Relation hnsw_rel, Relation conc_heap,
                      bool use_shm, int source_m, uint16_t metapage_ef,
                      HnswSourceTidResult *tid_result, size_t *exported_out,
                      const HnswPageSource *page)
{
    /*
     * #166 review 3: `res` is written inside PG_TRY (through the pointer the
     * impl receives) and read in PG_FINALLY, i.e. across a possible longjmp.
     * PostgreSQL requires such locals to be volatile; the cast back is the
     * usual idiom, safe because the value is only consumed after the jump.
     */
    volatile HnswFillRes res;

    /* the source's build must be the one made for the cagra index as the catalog has it now (not a rolled-back or emptied one,
     * which names other rows); there is no exact path to take instead. Both entries (pg_cuvs_hnsw source mode, pg_cuvs_build_hnsw)
     * come through here. */
    if (!cuvs_build_current_strict_oid(cagra_oid))
        cuvs_report_not_current(cagra_oid);
    hnsw_refuse_sharded_source(cagra_oid);

    memset((void *) &res, 0, sizeof(res));
    res.shm_fd = -1;            /* #165: 0 is stdin — never a valid sentinel */
    res.tids_fd = -1;
#ifdef CUVS_PAGE_FORMAT
    res.page_tids = -1;
#endif
    PG_TRY();
    {
        fill_hnsw_from_hnswlib_impl(cagra_oid, hnsw_rel, conc_heap, use_shm,
                                    source_m, metapage_ef, (HnswFillRes *) &res, page);
    }
    PG_FINALLY();
    {
        hnsw_fill_res_free((HnswFillRes *) &res);
    }
    PG_END_TRY();
    *tid_result = res.tid_result;
    if (exported_out)
        *exported_out = res.n_exported;
    return res.n_elems;
}

/* ----------------------------------------------------------------
 * Source-less HNSW conversion.  The serialized graph is validated in a
 * bounded first pass while node locations are written to a PostgreSQL temp
 * tablespace BufFile.  A second pass reads one node, its vector, links and
 * label at a time, then emits staged PostgreSQL pages.  No graph-sized heap
 * arrays are created on this path.
 * ---------------------------------------------------------------- */
#define HNSW_LOCATION_CACHE_PAGES 4
#define HNSW_LOCATION_ROWS_PER_PAGE (BLCKSZ / sizeof(HnswNodeLocation))

_Static_assert(BLCKSZ % sizeof(HnswNodeLocation) == 0,
               "location records must tile PostgreSQL temp-file blocks");

typedef struct HnswLocationCachePage
{
    bool valid;
    uint64 page_no;
    size_t n_rows;
    HnswNodeLocation rows[HNSW_LOCATION_ROWS_PER_PAGE];
} HnswLocationCachePage;

typedef struct HnswLocationTable
{
    BufFile *file;
    HnswNodeLocation *rows;
    uint64_t mem_bytes;
    uint64_t n_nodes;
    uint64_t n_written;
    bool formula_candidate;
    bool formula_ready;
    uint32_t formula_template_rows;
    uint32_t formula_period;
    uint64_t formula_stride;
    uint64_t formula_verified_rows;
    HnswLocationCachePage cache[HNSW_LOCATION_CACHE_PAGES];
    /* Independent of the borrowed full-location cache: a full lookup may
     * replace cache[0] while neighbor addresses remain periodic. */
    bool address_candidate;
    bool address_ready;
    uint32_t address_template_rows;
    uint32_t address_period;
    uint64_t address_stride;
    uint64_t address_verified_rows;
    HnswNodeAddress address_template[HNSW_LOCATION_ROWS_PER_PAGE];
} HnswLocationTable;

typedef struct HnswDiskImportState
{
    HnswLocationTable locations;
    Relation target;
    HnswConcFilter conc_filter;
    HnswConcMatcher matcher;
    bool matcher_open;
} HnswDiskImportState;

typedef struct HnswDiskRow
{
    ElemDesc elem;
    float *vector;
    int **upper_links;
    int *upper_counts;
    int *upper_data;
    /* Read-ahead for level-0 records, upper-level records and TIDs.  The
     * buffers live in the caller's memory context for the whole import. */
    HnswReadWindow level0;
    HnswReadWindow upper;
    HnswReadWindow tids;
} HnswDiskRow;

/* Reuse one existing cache row array as a bounded first-data-page template.
 * The spill file and its full readback remain authoritative. */
static bool
hnsw_location_formula(const HnswLocationTable *table, uint64_t node,
                       HnswNodeLocation *location)
{
    uint32_t count = table->formula_template_rows;
    const HnswNodeLocation *pattern;
    uint64_t page;
    uint64_t delta;
    uint64_t block;

    if (!table->formula_candidate || count == 0 ||
        count > HNSW_LOCATION_ROWS_PER_PAGE || node >= table->n_nodes ||
        (table->formula_period != 0 && table->formula_period != count))
        return false;
    page = node / count;
    if (table->formula_period == 0 && page != 0)
        return false; /* No second page was observed: only this page is proved. */
    pattern = &table->cache[0].rows[node % count];
    if (!hnsw_mul_u64(page, table->formula_stride, &delta) ||
        !hnsw_add_u64(pattern->elem_blkno, delta, &block) ||
        block == 0 || block >= (uint64_t)InvalidBlockNumber)
        return false;
    location->elem_blkno = (uint32_t)block;
    location->elem_offno = pattern->elem_offno;
    location->level = pattern->level;
    location->reserved = pattern->reserved;
    return true;
}

static bool
hnsw_location_formula_matches(const HnswLocationTable *table, uint64_t node,
                               const HnswNodeLocation *location)
{
    HnswNodeLocation expected;

    return hnsw_location_formula(table, node, &expected) &&
        expected.elem_blkno == location->elem_blkno &&
        expected.elem_offno == location->elem_offno &&
        expected.level == location->level &&
        expected.reserved == location->reserved;
}

static void
hnsw_location_formula_append(HnswLocationTable *table, uint64_t node,
                              const HnswNodeLocation *location)
{
    if (node == 0)
    {
        table->formula_candidate = true;
        table->formula_period = table->formula_template_rows = 0;
        table->formula_stride = table->formula_verified_rows = 0;
        /* Do not overwrite an already-populated legacy cache on reuse. */
        for (int i = 0; i < HNSW_LOCATION_CACHE_PAGES; i++)
            if (table->cache[i].valid)
                table->formula_candidate = false;
    }
    table->formula_ready = false;
    if (!table->formula_candidate)
        return;
    if (location->elem_blkno == 0)
    {
        table->formula_candidate = false;
        return;
    }
    if (table->formula_template_rows == 0 ||
        (table->formula_period == 0 &&
         location->elem_blkno == table->cache[0].rows[0].elem_blkno))
    {
        if (table->formula_template_rows >= HNSW_LOCATION_ROWS_PER_PAGE)
        {
            table->formula_candidate = false;
            return;
        }
        table->cache[0].rows[table->formula_template_rows++] = *location;
        return;
    }
    if (table->formula_period == 0)
    {
        if (location->elem_blkno <= table->cache[0].rows[0].elem_blkno)
        {
            table->formula_candidate = false;
            return;
        }
        table->formula_period = table->formula_template_rows;
        table->formula_stride = (uint64_t)location->elem_blkno -
            table->cache[0].rows[0].elem_blkno;
    }
    if (!hnsw_location_formula_matches(table, node, location))
        table->formula_candidate = false;
}

/* Only block/offset are predicted.  The full location, including level,
 * always uses its own independently verified formula or the spill file. */
static bool
hnsw_address_formula(const HnswLocationTable *table, uint64_t node,
                     HnswNodeAddress *address)
{
    uint32_t count = table->address_template_rows;
    const HnswNodeAddress *pattern;
    uint64_t page, delta, block;

    if (!table->address_candidate || count == 0 ||
        count > HNSW_LOCATION_ROWS_PER_PAGE || node >= table->n_nodes ||
        (table->address_period != 0 && table->address_period != count))
        return false;
    page = node / count;
    if (table->address_period == 0 && page != 0)
        return false;
    pattern = &table->address_template[node % count];
    if (!hnsw_mul_u64(page, table->address_stride, &delta) ||
        !hnsw_add_u64(pattern->elem_blkno, delta, &block) ||
        block == 0 || block >= (uint64_t)InvalidBlockNumber)
        return false;
    address->elem_blkno = (uint32_t)block;
    address->elem_offno = pattern->elem_offno;
    return true;
}

static bool
hnsw_address_formula_matches(const HnswLocationTable *table, uint64_t node,
                             const HnswNodeLocation *location)
{
    HnswNodeAddress expected;

    return hnsw_address_formula(table, node, &expected) &&
        expected.elem_blkno == location->elem_blkno &&
        expected.elem_offno == location->elem_offno;
}

static void
hnsw_address_formula_append(HnswLocationTable *table, uint64_t node,
                            const HnswNodeLocation *location)
{
    if (node == 0)
    {
        table->address_candidate = true;
        table->address_period = table->address_template_rows = 0;
        table->address_stride = table->address_verified_rows = 0;
    }
    table->address_ready = false;
    if (!table->address_candidate)
        return;
    if (location->elem_blkno == 0)
    {
        table->address_candidate = false;
        return;
    }
    if (table->address_template_rows == 0 ||
        (table->address_period == 0 &&
         location->elem_blkno == table->address_template[0].elem_blkno))
    {
        HnswNodeAddress *slot;

        if (table->address_template_rows >= HNSW_LOCATION_ROWS_PER_PAGE)
        {
            table->address_candidate = false;
            return;
        }
        slot = &table->address_template[table->address_template_rows++];
        slot->elem_blkno = location->elem_blkno;
        slot->elem_offno = location->elem_offno;
        return;
    }
    if (table->address_period == 0)
    {
        if (location->elem_blkno <= table->address_template[0].elem_blkno)
        {
            table->address_candidate = false;
            return;
        }
        table->address_period = table->address_template_rows;
        table->address_stride = (uint64_t)location->elem_blkno -
            table->address_template[0].elem_blkno;
    }
    if (!hnsw_address_formula_matches(table, node, location))
        table->address_candidate = false;
}

static bool
hnsw_location_table_fits_memory_budget(uint64_t n_nodes, uint64_t reserved_bytes,
                                       size_t *bytes_out)
{
    uint64_t need_bytes = 0;
    uint64_t budget_bytes;

    if (n_nodes == 0 || maintenance_work_mem <= 0)
        return false;
    budget_bytes = (uint64_t)maintenance_work_mem * 1024ULL;
    if (reserved_bytes >= budget_bytes)
        return false;
    if (!hnsw_mul_u64(n_nodes, sizeof(HnswNodeLocation), &need_bytes) ||
        need_bytes > budget_bytes - reserved_bytes || need_bytes > SIZE_MAX)
        return false;
    if (bytes_out)
        *bytes_out = (size_t)need_bytes;
    return true;
}

pg_attribute_unused()
static bool
hnsw_location_table_fits_memory(uint64_t n_nodes, size_t *bytes_out)
{
    return hnsw_location_table_fits_memory_budget(n_nodes, 0, bytes_out);
}

static void
hnsw_location_table_init_budget(HnswLocationTable *table, uint64_t n_nodes,
                                uint64_t reserved_bytes)
{
    size_t need_bytes = 0;

    memset(table, 0, sizeof(*table));
    table->n_nodes = n_nodes;
    if (hnsw_location_table_fits_memory_budget(n_nodes, reserved_bytes, &need_bytes))
    {
        table->rows = (HnswNodeLocation *)malloc(need_bytes);
        if (table->rows != NULL)
        {
            table->mem_bytes = (uint64_t)need_bytes;
            return;
        }
    }
    table->file = BufFileCreateTemp(false);
    if (!table->file)
        ereport(ERROR,
                (errmsg("pg_cuvs: cannot create disk-backed HNSW location table")));
}

pg_attribute_unused()
static void
hnsw_location_table_init(HnswLocationTable *table, uint64_t n_nodes)
{
    hnsw_location_table_init_budget(table, n_nodes, 0);
}

static void
hnsw_location_table_close(HnswLocationTable *table)
{
    if (!table)
        return;
    if (table->rows)
    {
        free(table->rows);
        table->rows = NULL;
    }
    table->mem_bytes = 0;
    if (table->file)
    {
        BufFileClose(table->file);
        table->file = NULL;
    }
}

static bool
hnsw_location_table_append(void *arg, uint64_t node,
                           const HnswNodeLocation *location,
                           char *error, size_t error_size)
{
    HnswLocationTable *table = (HnswLocationTable *)arg;

    if ((!table->rows && !table->file) ||
        node != table->n_written || node >= table->n_nodes)
        return hnsw_set_file_error(error, error_size,
                                   "internal node-location table write order error");
    if (table->rows)
    {
        table->rows[node] = *location;
        table->n_written++;
        return true;
    }
    BufFileWrite(table->file, (void *)location, sizeof(*location));
    hnsw_location_formula_append(table, node, location);
    hnsw_address_formula_append(table, node, location);
    table->n_written++;
    return true;
}

static bool
hnsw_location_table_rewind(HnswLocationTable *table, uint64_t expected_rows)
{
    HnswNodeLocation rows[HNSW_LOCATION_ROWS_PER_PAGE];
    uint64_t logical_bytes;
    uint64_t bytes_remaining;
    uint64_t read_node = 0;

    if (table)
    {
        table->formula_ready = false;
        table->address_ready = false;
    }
    if (table && table->rows)
        return table->n_nodes == expected_rows &&
            table->n_written == expected_rows;
    if (!table || !table->file || table->n_nodes != expected_rows ||
        table->n_written != expected_rows ||
        !hnsw_mul_u64(expected_rows, sizeof(HnswNodeLocation), &logical_bytes) ||
        (logical_bytes > 0 && (logical_bytes - 1) / BLCKSZ > LONG_MAX))
        return false;

    /* BufFile is buffered and BufFileSize only supports shared filesets. */
    if (BufFileSeekBlock(table->file, 0) != 0)
        return false;
    bytes_remaining = logical_bytes;
    while (bytes_remaining > 0)
    {
        size_t bytes = bytes_remaining > sizeof(rows)
            ? sizeof(rows) : (size_t)bytes_remaining;

        CHECK_FOR_INTERRUPTS();
        if (BufFileRead(table->file, rows, bytes) != bytes)
            return false;
        if (table->formula_candidate)
            for (size_t i = 0; i < bytes / sizeof(rows[0]); i++)
                if (!hnsw_location_formula_matches(table, read_node + i, &rows[i]))
                {
                    table->formula_candidate = false;
                    break;
                }
        if (table->address_candidate)
            for (size_t i = 0; i < bytes / sizeof(rows[0]); i++)
                if (!hnsw_address_formula_matches(table, read_node + i, &rows[i]))
                {
                    table->address_candidate = false;
                    break;
                }
        read_node += bytes / sizeof(rows[0]);
        bytes_remaining -= bytes;
    }

    /* Rewind after readback so the first lookup starts at logical row zero. */
    if (BufFileSeekBlock(table->file, 0) != 0)
        return false;
    table->formula_ready = table->formula_candidate && expected_rows > 0 &&
        read_node == expected_rows && table->formula_template_rows > 0;
    table->formula_verified_rows = table->formula_ready ? expected_rows : 0;
    table->address_ready = table->address_candidate && expected_rows > 0 &&
        read_node == expected_rows && table->address_template_rows > 0;
    table->address_verified_rows = table->address_ready ? expected_rows : 0;
    return true;
}

static bool
hnsw_location_table_lookup(void *arg, uint32_t node,
                           HnswNodeLocation *location)
{
    HnswLocationTable *table = (HnswLocationTable *)arg;
    uint64_t page_no;
    uint64_t first_node;
    size_t row_index;
    HnswLocationCachePage *cache;

    if ((uint64_t)node >= table->n_nodes)
        ereport(ERROR,
                (errmsg("pg_cuvs: HNSW node-location lookup is out of range")));
    if (table->rows)
    {
        if ((uint64_t)node >= table->n_written)
            ereport(ERROR,
                    (errmsg("pg_cuvs: HNSW node-location lookup is out of range")));
        *location = table->rows[node];
        return true;
    }
    if (table->formula_ready && table->file &&
        table->formula_verified_rows == table->n_nodes &&
        table->n_written == table->n_nodes &&
        hnsw_location_formula(table, node, location))
        return true;
    /* Any legacy lookup can replace the borrowed template rows. */
    table->formula_ready = table->formula_candidate = false;
    page_no = (uint64_t)node / HNSW_LOCATION_ROWS_PER_PAGE;
    first_node = page_no * HNSW_LOCATION_ROWS_PER_PAGE;
    row_index = (size_t)((uint64_t)node - first_node);
    cache = &table->cache[page_no % HNSW_LOCATION_CACHE_PAGES];
    if (!cache->valid || cache->page_no != page_no)
    {
        uint64_t remaining = table->n_nodes - first_node;
        size_t n_rows = remaining > HNSW_LOCATION_ROWS_PER_PAGE
            ? HNSW_LOCATION_ROWS_PER_PAGE : (size_t)remaining;
        size_t n_bytes = n_rows * sizeof(HnswNodeLocation);

        if (page_no > LONG_MAX ||
            BufFileSeekBlock(table->file, (long)page_no) != 0 ||
            BufFileRead(table->file, cache->rows, n_bytes) != n_bytes)
            ereport(ERROR,
                    (errmsg("pg_cuvs: cannot read disk-backed HNSW node locations")));
        cache->page_no = page_no;
        cache->n_rows = n_rows;
        cache->valid = true;
    }
    if (row_index >= cache->n_rows)
        ereport(ERROR,
                (errmsg("pg_cuvs: HNSW node-location cache entry is out of range")));
    *location = cache->rows[row_index];
    return true;
}

static bool
hnsw_location_table_address_lookup(void *arg, uint32_t node,
                                   HnswNodeAddress *address)
{
    HnswLocationTable *table = (HnswLocationTable *)arg;
    HnswNodeLocation location;

    if ((uint64_t)node >= table->n_nodes)
        ereport(ERROR,
                (errmsg("pg_cuvs: HNSW node-location lookup is out of range")));
    if (table->rows)
    {
        if ((uint64_t)node >= table->n_written)
            ereport(ERROR,
                    (errmsg("pg_cuvs: HNSW node-location lookup is out of range")));
        location = table->rows[node];
        if (location.elem_blkno == 0 || location.elem_offno == 0)
            ereport(ERROR,
                    (errmsg("pg_cuvs: HNSW neighbor points to an excluded node %u", node)));
        address->elem_blkno = location.elem_blkno;
        address->elem_offno = location.elem_offno;
        return true;
    }
    if (table->address_ready && table->file &&
        table->address_verified_rows == table->n_nodes &&
        table->n_written == table->n_nodes &&
        hnsw_address_formula(table, node, address))
        return true;
    if (!hnsw_location_table_lookup(arg, node, &location))
        return false;
    if (location.elem_blkno == 0 || location.elem_offno == 0)
        ereport(ERROR,
                (errmsg("pg_cuvs: HNSW neighbor points to an excluded node %u", node)));
    address->elem_blkno = location.elem_blkno;
    address->elem_offno = location.elem_offno;
    return true;
}

static void
hnsw_disk_row_init(HnswDiskRow *row, const HnswlibHeader *header,
                   uint32_t dim)
{
    size_t upper_values;

    memset(row, 0, sizeof(*row));
    row->elem.lv0_links = (int *)palloc((size_t)header->maxM0 * sizeof(int));
    row->vector = (float *)palloc((size_t)dim * sizeof(float));
    if (header->maxlevel > 0)
    {
        upper_values = (size_t)header->maxlevel * (size_t)header->M;
        row->upper_links = (int **)palloc0((size_t)header->maxlevel * sizeof(int *));
        row->upper_counts = (int *)palloc0((size_t)header->maxlevel * sizeof(int));
        row->upper_data = (int *)palloc(upper_values * sizeof(int));
        for (int level = 0; level < header->maxlevel; level++)
            row->upper_links[level] = row->upper_data +
                (size_t)level * (size_t)header->M;
    }
    hnsw_window_init(&row->level0, -1, palloc(HNSW_READ_WINDOW_BYTES),
                     HNSW_READ_WINDOW_BYTES);
    hnsw_window_init(&row->upper, -1, palloc(HNSW_READ_WINDOW_BYTES),
                     HNSW_READ_WINDOW_BYTES);
    hnsw_window_init(&row->tids, -1, palloc(HNSW_READ_WINDOW_BYTES),
                     HNSW_READ_WINDOW_BYTES);
}

static void
hnsw_read_disk_row(int hnsw_fd, int tids_fd,
                   const HnswlibHeader *header, uint64_t n_nodes,
                   uint32_t dim, uint64_t node, uint64_t *upper_cursor,
                   HnswLocationTable *locations, HnswDiskRow *row)
{
    uint64_t row_delta;
    uint64_t row_base;
    uint64_t field_offset;
    uint64_t level0_links_offset;
    uint64_t label;
    uint64_t tid;
    uint32_t upper_bytes;
    uint64_t per_level_bytes = (header->M + 1) * sizeof(int);
    int link_count;
    HnswNodeLocation location;
    char error[256] = {0};

    hnsw_window_bind(&row->level0, hnsw_fd);
    hnsw_window_bind(&row->upper, hnsw_fd);
    hnsw_window_bind(&row->tids, tids_fd);
    if (node < n_nodes &&
        hnsw_mul_u64(node, header->sizeDataPerElement, &row_delta) &&
        hnsw_add_u64(HNSWLIB_HEADER_BYTES, row_delta, &row_base))
        hnsw_window_reserve(&row->level0, row_base,
                            header->sizeDataPerElement);
    if (node >= n_nodes ||
        !hnsw_mul_u64(node, header->sizeDataPerElement, &row_delta) ||
        !hnsw_add_u64(HNSWLIB_HEADER_BYTES, row_delta, &row_base) ||
        !hnsw_add_u64(row_base, header->offsetLevel0, &level0_links_offset) ||
        !hnsw_window_read(&row->level0, &link_count, sizeof(link_count),
                          level0_links_offset) ||
        link_count < 0 || (uint64_t)link_count > header->maxM0 ||
        !hnsw_add_u64(level0_links_offset, sizeof(link_count), &field_offset) ||
        !hnsw_window_read(&row->level0, row->elem.lv0_links,
                          (size_t)link_count * sizeof(int), field_offset))
        ereport(ERROR,
                (errmsg("pg_cuvs: cannot read HNSW level-0 row %llu",
                        (unsigned long long)node)));

    if (!hnsw_add_u64(row_base, header->offsetData, &field_offset) ||
        !hnsw_window_read(&row->level0, row->vector,
                          (size_t)dim * sizeof(float), field_offset) ||
        !hnsw_add_u64(row_base, header->labelOffset, &field_offset) ||
        !hnsw_window_read(&row->level0, &label, sizeof(size_t), field_offset) ||
        !hnsw_read_tid_window(&row->tids, n_nodes, label, &tid,
                              error, sizeof(error)) ||
        !hnsw_location_table_lookup(locations, (uint32_t)node, &location))
        ereport(ERROR,
                (errmsg("pg_cuvs: cannot read HNSW vector, label or location for row %llu: %s",
                        (unsigned long long)node, error)));

    row->elem.level = location.level;
    row->elem.tid_encoded = tid;
    row->elem.lv0_count = link_count;
    row->elem.upper_links = row->upper_links;
    row->elem.upper_counts = row->upper_counts;
    row->elem.elem_blkno = location.elem_blkno;
    row->elem.elem_offno = location.elem_offno;
    row->elem.neigh_blkno = hnsw_location_neigh_blkno(&location);
    row->elem.neigh_offno = hnsw_location_neigh_offno(&location);

    if (!hnsw_window_read(&row->upper, &upper_bytes, sizeof(upper_bytes),
                          *upper_cursor))
        ereport(ERROR,
                (errmsg("pg_cuvs: cannot read HNSW upper-level size for row %llu",
                        (unsigned long long)node)));
    if ((uint64_t)upper_bytes != (uint64_t)location.level * per_level_bytes)
        ereport(ERROR,
                (errmsg("pg_cuvs: HNSW row level changed after preflight")));
    if (!hnsw_add_u64(*upper_cursor, sizeof(upper_bytes), &field_offset))
        ereport(ERROR, (errmsg("pg_cuvs: HNSW upper-level offset overflow")));
    for (int level = 0; level < location.level; level++)
    {
        uint64_t level_delta;
        uint64_t links_offset;
        int count;

        if (!hnsw_mul_u64((uint64_t)level, per_level_bytes, &level_delta) ||
            !hnsw_add_u64(field_offset, level_delta, &links_offset) ||
            !hnsw_window_read(&row->upper, &count, sizeof(count), links_offset) ||
            count < 0 || (uint64_t)count > header->M ||
            !hnsw_add_u64(links_offset, sizeof(count), &links_offset) ||
            !hnsw_window_read(&row->upper, row->upper_links[level],
                              (size_t)header->M * sizeof(int), links_offset))
            ereport(ERROR,
                    (errmsg("pg_cuvs: cannot read HNSW upper-level links for row %llu",
                            (unsigned long long)node)));
        row->upper_counts[level] = count;
    }
    row->elem.level = location.level;
    if (!hnsw_add_u64(*upper_cursor,
                      sizeof(upper_bytes) + upper_bytes, upper_cursor))
        ereport(ERROR, (errmsg("pg_cuvs: HNSW upper-level cursor overflow")));
}

static void
hnsw_publish_staged_page(Relation rel, Page staged, bool skip_wal)
{
    Buffer buf;

    hnsw_cover_check_metapage(rel, staged);
    buf = ReadBuffer(rel, P_NEW);
    LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
    START_CRIT_SECTION();
    memcpy(BufferGetPage(buf), staged, BLCKSZ);
    MarkBufferDirty(buf);
    if (!skip_wal)
        log_newpage_buffer(buf, true);
    UnlockReleaseBuffer(buf);
    END_CRIT_SECTION();
}

/* Source-less data pages have a checked, contiguous layout.  Extend a
 * bounded group while retaining the existing per-page WAL image and order.
 * Buffer pins belong to the current ResourceOwner, including on ERROR. */
#define HNSW_DISK_EXTEND_BATCH 32
typedef struct HnswDiskPageBatch
{
    Buffer buffers[HNSW_DISK_EXTEND_BATCH];
    uint32 count;
    uint32 next;
} HnswDiskPageBatch;

static void
hnsw_publish_staged_data_page(Relation rel, Page staged, bool skip_wal,
                              uint32 expected_block, uint32 page_count,
                              HnswDiskPageBatch *batch)
{
#if PG_VERSION_NUM >= 160000
    Buffer buf;

    if (expected_block == 0 || expected_block > page_count)
        ereport(ERROR, (errmsg("pg_cuvs: invalid HNSW data page position")));
    if (batch->next == batch->count)
    {
        uint32 remaining = page_count - expected_block + 1;
        uint32 requested = Min(remaining, (uint32)HNSW_DISK_EXTEND_BATCH);
        BlockNumber first;

        batch->next = 0;
        batch->count = 0;
        first = ExtendBufferedRelBy(BMR_REL(rel), MAIN_FORKNUM, NULL, 0,
                                    requested, batch->buffers, &batch->count);
        /* PostgreSQL may return fewer buffers than requested. */
        if (first != expected_block || batch->count == 0 ||
            batch->count > requested)
            ereport(ERROR, (errmsg("pg_cuvs: unexpected HNSW relation extension")));
    }
    buf = batch->buffers[batch->next];
    if (BufferGetBlockNumber(buf) != expected_block)
        ereport(ERROR, (errmsg("pg_cuvs: noncontiguous HNSW extension buffers")));
    LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
    START_CRIT_SECTION();
    memcpy(BufferGetPage(buf), staged, BLCKSZ);
    MarkBufferDirty(buf);
    if (!skip_wal)
        log_newpage_buffer(buf, true);
    UnlockReleaseBuffer(buf);
    END_CRIT_SECTION();
    batch->next++;
#else
    hnsw_publish_staged_page(rel, staged, skip_wal);
#endif
}

static void
hnsw_write_disk_pages_filtered(Relation rel, int hnsw_fd, int tids_fd,
                               const HnswlibHeader *header, int m, uint64_t n_nodes,
                               uint32_t dim, int bytes_per_dim, uint32_t data_page_count,
                               bool skip_wal, bool report_progress,
                               HnswLocationTable *locations,
                               const HnswConcFilter *filter)
{
    HnswDiskRow row;
    Page staged = (Page)palloc(BLCKSZ);
    Page next = (Page)palloc(BLCKSZ);
    bool next_started = false;
    uint64_t upper_cursor;
    uint64_t level0_bytes;
    uint32_t current_block = 0;
    uint64_t total_live = filter ? filter->n_live : n_nodes;
    uint64_t live_written = 0;
    HnswDiskPageBatch batch = {0};

    if (!hnsw_mul_u64(n_nodes, header->sizeDataPerElement, &level0_bytes) ||
        !hnsw_add_u64(HNSWLIB_HEADER_BYTES, level0_bytes, &upper_cursor))
        ereport(ERROR, (errmsg("pg_cuvs: HNSW level-0 offset overflow")));
    hnsw_disk_row_init(&row, header, dim);
    if (report_progress)
    {
        pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_TOTAL, (int64)total_live);
        pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_DONE, 0);
        pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, CUVS_HNSW_SUBPHASE_WRITE);
    }

    for (uint64_t node = 0; node < n_nodes; node++)
    {
        CHECK_FOR_INTERRUPTS();
        if (filter && hnsw_conc_is_dead(filter, node))
        {
            uint32_t upper_bytes;

            hnsw_window_bind(&row.upper, hnsw_fd);
            if (!hnsw_window_read(&row.upper, &upper_bytes, sizeof(upper_bytes), upper_cursor) ||
                !hnsw_add_u64(upper_cursor, (uint64_t)sizeof(upper_bytes) + upper_bytes, &upper_cursor))
                ereport(ERROR,
                        (errmsg("pg_cuvs: cannot skip dead HNSW upper-level record %llu",
                                (unsigned long long)node)));
            continue;
        }
        hnsw_read_disk_row(hnsw_fd, tids_fd, header, n_nodes, dim,
                           node, &upper_cursor, locations, &row);
        if (filter && filter->n_dead > 0)
            hnsw_conc_repair_elem(filter, (uint32_t)node, m, &row.elem);
        if (row.elem.elem_blkno != current_block)
        {
            if (current_block != 0)
            {
                hnsw_publish_staged_data_page(rel, staged, skip_wal,
                                              current_block, data_page_count, &batch);
                /* With a split pair, the preceding node's neighbor page is still staged. */
                if (report_progress)
                    pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_DONE,
                                                 (int64)live_written - next_started);
            }
            if (next_started)
            {
                /* the page holding the last split pair's neighbor tuple; the element may start on it or on the page after */
                Page t = staged;

                staged = next;
                next = t;
                next_started = false;
                current_block++;
                if (row.elem.elem_blkno != current_block)
                {
                    hnsw_publish_staged_data_page(rel, staged, skip_wal,
                                                  current_block, data_page_count, &batch);
                    if (report_progress)
                        pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_DONE, (int64)live_written);
                }
            }
            if (row.elem.elem_blkno != current_block)
            {
                if (row.elem.elem_blkno != current_block + 1 ||
                    row.elem.elem_blkno > data_page_count)
                    ereport(ERROR,
                            (errmsg("pg_cuvs: noncontiguous source-less HNSW page layout")));
                current_block = row.elem.elem_blkno;
                hnsw_init_disk_page(staged);
                if (!hnsw_set_disk_page_chain(staged, current_block, data_page_count))
                    ereport(ERROR,
                            (errmsg("pg_cuvs: invalid source-less HNSW data page chain position")));
            }
        }
        if (row.elem.neigh_blkno == current_block)
            write_elem_pair(staged, staged, &row.elem, row.vector, (int)dim,
                            bytes_per_dim, m, (size_t)n_nodes,
                            hnsw_location_table_address_lookup, locations);
        else
        {
            /* a split pair's neighbor tuple goes first on the next page (pgvector's build rule). */
            if (row.elem.neigh_blkno != current_block + 1 || row.elem.neigh_offno != 1 ||
                next_started || row.elem.neigh_blkno > data_page_count)
                ereport(ERROR,
                        (errmsg("pg_cuvs: source-less HNSW layout places a neighbor tuple off the next page's first slot")));
            hnsw_init_disk_page(next);
            if (!hnsw_set_disk_page_chain(next, row.elem.neigh_blkno, data_page_count))
                ereport(ERROR,
                        (errmsg("pg_cuvs: invalid source-less HNSW data page chain position")));
            next_started = true;
            write_elem_pair(staged, next, &row.elem, row.vector, (int)dim,
                            bytes_per_dim, m, (size_t)n_nodes,
                            hnsw_location_table_address_lookup, locations);
        }
        live_written++;
    }
    if (current_block + (next_started ? 1 : 0) != data_page_count)
        ereport(ERROR,
                (errmsg("pg_cuvs: source-less HNSW page count differs from layout")));
    if (current_block != 0)
    {
        hnsw_publish_staged_data_page(rel, staged, skip_wal,
                                      current_block, data_page_count, &batch);
        if (report_progress)
            pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_DONE,
                                         (int64)live_written - next_started);
    }
    if (next_started)
    {
        hnsw_publish_staged_data_page(rel, next, skip_wal,
                                      current_block + 1, data_page_count, &batch);
        if (report_progress)
            pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_DONE, (int64)live_written);
    }
    if (batch.next != batch.count)
        ereport(ERROR, (errmsg("pg_cuvs: unused HNSW extension buffers")));
}

pg_attribute_unused()
static void
hnsw_write_disk_pages(Relation rel, int hnsw_fd, int tids_fd,
                      const HnswlibHeader *header, int m, uint64_t n_nodes,
                      uint32_t dim, int bytes_per_dim, uint32_t data_page_count,
                      bool skip_wal, bool report_progress,
                      HnswLocationTable *locations)
{
    hnsw_write_disk_pages_filtered(rel, hnsw_fd, tids_fd, header, m, n_nodes,
                                   dim, bytes_per_dim, data_page_count,
                                   skip_wal, report_progress, locations, NULL);
}

/* Reconcile all exported rows in (hnsw_fd, tids_fd) against the CIC build
 * snapshot before writing any index pages. Marks dead bits in filter. */
static void
hnsw_conc_reconcile_disk(int hnsw_fd, int tids_fd,
                         const HnswlibHeader *header, uint64_t n_nodes,
                         uint32_t dim, HnswConcMatcher *matcher,
                         HnswConcFilter *filter)
{
    HnswReadWindow level0_win;
    HnswReadWindow tids_win;
    float *vec = (float *)palloc((size_t)dim * sizeof(float));
    void *level0_buf = palloc(HNSW_READ_WINDOW_BYTES);
    void *tids_buf = palloc(HNSW_READ_WINDOW_BYTES);
    char error[256] = {0};

    hnsw_window_init(&level0_win, hnsw_fd, level0_buf, HNSW_READ_WINDOW_BYTES);
    hnsw_window_init(&tids_win, tids_fd, tids_buf, HNSW_READ_WINDOW_BYTES);

    for (uint64_t node = 0; node < n_nodes; node++)
    {
        uint64_t row_delta;
        uint64_t row_base;
        uint64_t field_offset;
        size_t label;
        uint64_t tid;

        CHECK_FOR_INTERRUPTS();
        if (!hnsw_mul_u64(node, header->sizeDataPerElement, &row_delta) ||
            !hnsw_add_u64(HNSWLIB_HEADER_BYTES, row_delta, &row_base))
            ereport(ERROR, (errmsg("pg_cuvs: HNSW row offset overflow during reconciliation")));
        hnsw_window_reserve(&level0_win, row_base, header->sizeDataPerElement);
        if (!hnsw_add_u64(row_base, header->offsetData, &field_offset) ||
            !hnsw_window_read(&level0_win, vec, (size_t)dim * sizeof(float), field_offset) ||
            !hnsw_add_u64(row_base, header->labelOffset, &field_offset) ||
            !hnsw_window_read(&level0_win, &label, sizeof(label), field_offset) ||
            !hnsw_read_tid_window(&tids_win, n_nodes, (uint64_t)label, &tid, error, sizeof(error)))
            ereport(ERROR,
                    (errmsg("pg_cuvs: cannot read HNSW vector or TID for row %llu during reconciliation: %s",
                            (unsigned long long)node, error)));
        if (!hnsw_conc_matcher_check(matcher, tid, vec))
            hnsw_conc_mark_dead(filter, node);
    }

    pfree(vec);
    pfree(level0_buf);
    pfree(tids_buf);
}

/* After dead bits are known, pack compacted page locations for live nodes
 * (writing sentinel {0,0,0,0} for dead nodes), collect dead nodes' live
 * neighbors for 2-hop substitution, and finalize the repaired entrypoint. */
static void
hnsw_conc_build_layout_and_dead_disk(int hnsw_fd,
                                     const HnswlibHeader *header,
                                     uint16_t layout_m, uint32_t dim,
                                     int bytes_per_dim, bool packed_nsw,
                                     HnswConcFilter *filter,
                                     HnswLocationTable *locations)
{
    uint64_t n_nodes = filter->n_orig;
    uint64_t level0_bytes;
    uint64_t upper_cursor;
    uint64_t per_level_bytes = (header->M + 1) * sizeof(int);
    uint64_t live_idx = 0;
    uint32_t pairs_per_page = 0;
    HnswPackingCursor packing = {0};
    HnswReadWindow upper_win;
    void *upper_buf = palloc(HNSW_READ_WINDOW_BYTES);
    int *lv0_scratch = NULL;
    int *upper_data = NULL;
    int **upper_ptrs = NULL;
    int *upper_cnts = NULL;
    char error[256] = {0};

    hnsw_conc_filter_prepare_dead_tables(filter);
    if (filter->n_live == 0)
    {
        pfree(upper_buf);
        return;
    }
    if (packed_nsw && !hnsw_compute_pack_k((int)dim, bytes_per_dim, layout_m, &pairs_per_page))
        ereport(ERROR, (errmsg("pg_cuvs: NSW element and neighbor tuples do not fit on a page")));
    if (!hnsw_mul_u64(n_nodes, header->sizeDataPerElement, &level0_bytes) ||
        !hnsw_add_u64(HNSWLIB_HEADER_BYTES, level0_bytes, &upper_cursor))
        ereport(ERROR, (errmsg("pg_cuvs: HNSW level-0 offset overflow")));

    hnsw_window_init(&upper_win, hnsw_fd, upper_buf, HNSW_READ_WINDOW_BYTES);
    if (filter->n_dead > 0)
    {
        lv0_scratch = (int *)palloc((size_t)header->maxM0 * sizeof(int));
        if (header->maxlevel > 0)
        {
            upper_data = (int *)palloc((size_t)header->maxlevel * (size_t)header->M * sizeof(int));
            upper_ptrs = (int **)palloc((size_t)header->maxlevel * sizeof(int *));
            upper_cnts = (int *)palloc0((size_t)header->maxlevel * sizeof(int));
            for (int lv = 0; lv < header->maxlevel; lv++)
                upper_ptrs[lv] = upper_data + (size_t)lv * (size_t)header->M;
        }
    }

    for (uint64_t node = 0; node < n_nodes; node++)
    {
        uint32_t list_bytes;
        uint64_t links_start;
        uint64_t row_end;
        uint64_t level;
        HnswNodeLocation location;

        if ((node & 4095) == 0)
            CHECK_FOR_INTERRUPTS();
        if (!hnsw_window_read(&upper_win, &list_bytes, sizeof(list_bytes), upper_cursor) ||
            !hnsw_add_u64(upper_cursor, sizeof(list_bytes), &links_start) ||
            !hnsw_add_u64(links_start, list_bytes, &row_end))
            ereport(ERROR, (errmsg("pg_cuvs: cannot read HNSW upper-level size during layout")));
        level = list_bytes == 0 ? 0 : list_bytes / per_level_bytes;

        if (hnsw_conc_is_dead(filter, node))
        {
            uint64_t row_delta;
            uint64_t row_base;
            uint64_t lv0_off;
            int lv0_count = 0;

            memset(&location, 0, sizeof(location));
            if (!hnsw_location_table_append(locations, node, &location, error, sizeof(error)))
                ereport(ERROR, (errmsg("pg_cuvs: %s", error)));

            if (!hnsw_mul_u64(node, header->sizeDataPerElement, &row_delta) ||
                !hnsw_add_u64(HNSWLIB_HEADER_BYTES, row_delta, &row_base) ||
                !hnsw_add_u64(row_base, header->offsetLevel0, &lv0_off) ||
                !hnsw_pread_exact(hnsw_fd, &lv0_count, sizeof(lv0_count), lv0_off) ||
                lv0_count < 0 || (uint64_t)lv0_count > header->maxM0 ||
                (lv0_count > 0 &&
                 !hnsw_pread_exact(hnsw_fd, lv0_scratch, (size_t)lv0_count * sizeof(int),
                                   lv0_off + sizeof(lv0_count))))
                ereport(ERROR, (errmsg("pg_cuvs: cannot read dead node %llu level-0 links",
                                       (unsigned long long)node)));

            for (uint64_t lv = 0; lv < level; lv++)
            {
                uint64_t lv_delta;
                uint64_t lv_off;
                int ucount = 0;

                if (!hnsw_mul_u64(lv, per_level_bytes, &lv_delta) ||
                    !hnsw_add_u64(links_start, lv_delta, &lv_off) ||
                    !hnsw_window_read(&upper_win, &ucount, sizeof(ucount), lv_off) ||
                    ucount < 0 || (uint64_t)ucount > header->M ||
                    (ucount > 0 &&
                     !hnsw_window_read(&upper_win, upper_ptrs[lv],
                                       (size_t)ucount * sizeof(int), lv_off + sizeof(ucount))))
                    ereport(ERROR, (errmsg("pg_cuvs: cannot read dead node %llu upper links",
                                           (unsigned long long)node)));
                upper_cnts[lv] = ucount;
            }
            hnsw_conc_filter_record_dead(filter, (uint32_t)node, (uint8_t)level,
                                         lv0_scratch, lv0_count, upper_ptrs, upper_cnts);
        }
        else
        {
            if (!(packed_nsw
                  ? hnsw_layout_location(live_idx, filter->n_live, (uint8_t)level,
                                         true, pairs_per_page, &location)
                  : hnsw_pack_location_next(&packing, live_idx, filter->n_live,
                                            (int)level, (int)dim,
                                            bytes_per_dim, layout_m, &location)))
                ereport(ERROR, (errmsg("pg_cuvs: HNSW node layout exceeds PostgreSQL page limits")));
            if (!hnsw_location_table_append(locations, node, &location, error, sizeof(error)))
                ereport(ERROR, (errmsg("pg_cuvs: %s", error)));
            hnsw_conc_filter_record_live_level(filter, (uint32_t)node, (uint8_t)level);
            if (level >= 1)
                hnsw_conc_filter_record_live_offset(filter, links_start);
            live_idx++;
        }
        upper_cursor = row_end;
    }

    hnsw_conc_filter_finalize(filter);
    hnsw_conc_ensure_upper_reachability_disk(filter, hnsw_fd, header, (int)layout_m);

    if (lv0_scratch) pfree(lv0_scratch);
    if (upper_data) pfree(upper_data);
    if (upper_ptrs) pfree(upper_ptrs);
    if (upper_cnts) pfree(upper_cnts);
    pfree(upper_buf);
}

/* Inputs have passed hnsw_file_preflight. Only adjacency pages are touched;
 * vector bytes are not copied into another host buffer. */
typedef struct HnswConnectivityInput {
    const unsigned char *map;
    const HnswlibHeader *h;
    size_t *upper;
    uint32_t *levels;
} HnswConnectivityInput;
static const unsigned char *
hnsw_connectivity_links(void *arg, uint32_t node, uint32_t level, uint32_t *count)
{
    HnswConnectivityInput *in = arg;
    const unsigned char *p;
    uint16_t n;
    *count = 0;
    if (level > in->levels[node]) { *count=UINT32_MAX; return NULL; }
    p = level ? in->map + in->upper[node] + (size_t)(level-1)*(4+4*in->h->maxM)
              : in->map + sizeof(HnswlibHeader) + (size_t)node*in->h->sizeDataPerElement + in->h->offsetLevel0;
    memcpy(&n, p, 2); *count=n;
    return p+4;
}
static int hnsw_connectivity_cancel(void *arg)
{
    (void)arg;
    /* InterruptPending also covers routine PG work (barriers, memory-context
     * logging, etc.). Let PG service it and distinguish cancellation/termination.
     * Those errors propagate through the adapters' workspace cleanup blocks. */
    CHECK_FOR_INTERRUPTS();
    return 0;
}
static void
hnsw_check_connectivity(int fd, const HnswlibHeader *h, CuvsConnectivity *out)
{
    struct stat st;
    struct timespec start, end;
    HnswConnectivityInput in = {0};
    size_t cursor, aux, bytes;
    uint32_t n = (uint32_t)h->curElementCount;
    void *workspace=NULL;
    bool spilled=false;
    if(!cuvs_hnsw_connectivity_check){cuvs_connectivity_set_disabled(out);return;}
    CHECK_FOR_INTERRUPTS();
    memset(out, 0, sizeof(*out));
    out->magic=CUVS_CONNECTIVITY_MAGIC;out->version=1;out->nodes=n;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (fstat(fd,&st) || st.st_size<=0 || (uint64_t)st.st_size>SIZE_MAX || (uint64_t)n*29+8>SIZE_MAX)return;
    in.map=mmap(NULL,(size_t)st.st_size,PROT_READ,MAP_PRIVATE,fd,0);
    if(in.map==MAP_FAILED)return;
    aux=((size_t)n*17+7)&~(size_t)7;bytes=aux+(size_t)n*12;
    workspace=hnsw_connectivity_workspace(bytes,&spilled);
    if(workspace) {
        in.h=h;in.upper=(size_t*)((char*)workspace+aux);in.levels=(uint32_t*)(in.upper+n);
    }
    PG_TRY();
    {
      if(workspace) {
        cursor=sizeof(*h)+(size_t)n*h->sizeDataPerElement;
        for(uint32_t i=0;i<n;i++) {
            uint32_t length;
            if((i&4095)==0)CHECK_FOR_INTERRUPTS();
            memcpy(&length,in.map+cursor,4);cursor+=4;
            in.upper[i]=cursor;in.levels[i]=length/(4+4*h->maxM);cursor+=length;
        }
        (void)cuvs_connectivity_scratch(n,(uint32_t)h->enterpointNode,in.levels[h->enterpointNode],(uint32_t)h->maxlevel,
            hnsw_connectivity_links,&in,hnsw_connectivity_cancel,workspace,out);
      }
        out->spilled=spilled;
    }
    PG_FINALLY();
    {
        hnsw_connectivity_workspace_free(workspace,bytes,spilled);
        munmap((void*)in.map,(size_t)st.st_size);
    }
    PG_END_TRY();
    clock_gettime(CLOCK_MONOTONIC,&end);
    out->elapsed_us=(uint64_t)(end.tv_sec-start.tv_sec)*1000000+(end.tv_nsec-start.tv_nsec)/1000;
    CHECK_FOR_INTERRUPTS();
}

/* Connectivity check over the post-repair live graph (only called when
 * cuvs.hnsw_connectivity_check = on and filter->n_dead > 0). */
typedef struct HnswFilteredDiskConn
{
    const unsigned char *map;
    const HnswlibHeader *h;
    int                  m;
    const HnswConcFilter *filter;
    const size_t        *upper;
    const uint32_t      *live_to_orig;
    const uint32_t      *orig_to_live;
    ElemDesc             scratch_elem;
    int                 *lv0_buf;
    int                **upper_ptrs;
    int                 *upper_cnts;
    int                 *upper_data;
    uint32_t            *mapped_links;
    size_t               mapped_cap;
} HnswFilteredDiskConn;

static const unsigned char *
hnsw_filtered_disk_links(void *arg, uint32_t live_node, uint32_t level, uint32_t *count)
{
    HnswFilteredDiskConn *dc = (HnswFilteredDiskConn *)arg;
    uint32_t orig = dc->live_to_orig[live_node];
    uint8_t node_lv = hnsw_conc_live_node_level(dc->filter, orig);
    const unsigned char *p;
    int cnt;
    const int *src;
    uint32_t out = 0;

    if (level > (uint32_t)node_lv)
    {
        *count = UINT32_MAX;
        return NULL;
    }
    dc->scratch_elem.level = (int)node_lv;
    p = dc->map + sizeof(HnswlibHeader) + (size_t)orig * dc->h->sizeDataPerElement + dc->h->offsetLevel0;
    memcpy(&cnt, p, sizeof(int));
    if (cnt < 0 || (uint64_t)cnt > dc->h->maxM0) cnt = 0;
    dc->scratch_elem.lv0_count = cnt;
    if (cnt > 0)
        memcpy(dc->lv0_buf, p + sizeof(int), (size_t)cnt * sizeof(int));
    for (int lv = 0; lv < (int)node_lv; lv++)
    {
        const unsigned char *up = dc->map + dc->upper[orig] + (size_t)lv * (4 + 4 * dc->h->maxM);
        int ucnt = 0;

        memcpy(&ucnt, up, sizeof(int));
        if (ucnt < 0 || (uint64_t)ucnt > dc->h->maxM) ucnt = 0;
        dc->upper_cnts[lv] = ucnt;
        if (ucnt > 0)
            memcpy(dc->upper_ptrs[lv], up + sizeof(int), (size_t)ucnt * sizeof(int));
    }
    hnsw_conc_repair_elem(dc->filter, orig, dc->m, &dc->scratch_elem);
    cnt = level ? dc->scratch_elem.upper_counts[level - 1] : dc->scratch_elem.lv0_count;
    src = level ? dc->scratch_elem.upper_links[level - 1] : dc->scratch_elem.lv0_links;
    for (int i = 0; i < cnt && (size_t)out < dc->mapped_cap; i++)
    {
        uint32_t mapped = dc->orig_to_live[src[i]];

        if (mapped != UINT32_MAX)
            dc->mapped_links[out++] = mapped;
    }
    *count = out;
    return (const unsigned char *)dc->mapped_links;
}

static void
hnsw_check_connectivity_filtered(int fd, const HnswlibHeader *h, int m,
                                 const HnswConcFilter *filter,
                                 uint64_t extra_reserved,
                                 CuvsConnectivity *out)
{
    struct stat st;
    struct timespec start, end;
    void *workspace = NULL;
    const unsigned char *map = MAP_FAILED;
    size_t *upper = NULL;
    uint32_t *live_to_orig = NULL;
    uint32_t *orig_to_live = NULL;
    int *lv0_buf = NULL;
    int **upper_ptrs = NULL;
    int *upper_cnts = NULL;
    int *upper_data = NULL;
    uint32_t *mapped_links = NULL;
    size_t aux = 0;
    size_t bytes = 0;
    uint64_t total_bytes = 0;
    uint64_t reserved = extra_reserved + (filter ? filter->mem_bytes : 0);
    bool spilled = false;
    uint32_t n_live;

    if (!cuvs_hnsw_connectivity_check)
    {
        cuvs_connectivity_set_disabled(out);
        return;
    }
    if (!filter || filter->n_dead == 0)
    {
        uint64_t prev_reserved = hnsw_connectivity_reserved_bytes;

        hnsw_connectivity_reserved_bytes = reserved;
        PG_TRY();
        {
            hnsw_check_connectivity(fd, h, out);
        }
        PG_FINALLY();
        {
            hnsw_connectivity_reserved_bytes = prev_reserved;
        }
        PG_END_TRY();
        return;
    }
    CHECK_FOR_INTERRUPTS();
    n_live = (uint32_t)filter->n_live;
    memset(out, 0, sizeof(*out));
    out->magic = CUVS_CONNECTIVITY_MAGIC;
    out->version = 1;
    out->nodes = n_live;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (fstat(fd, &st) || st.st_size <= 0 || (uint64_t)st.st_size > SIZE_MAX ||
        filter->n_live > UINT32_MAX || filter->n_orig > UINT32_MAX ||
        (uint64_t)n_live * 17 > SIZE_MAX)
        return;
    aux = ((size_t)n_live * 17 + 7) & ~(size_t)7;
    if (!hnsw_add_u64((uint64_t)aux, filter->n_orig * sizeof(size_t), &total_bytes) ||
        !hnsw_add_u64(total_bytes, (filter->n_live + filter->n_orig) * sizeof(uint32_t),
                      &total_bytes) ||
        total_bytes > SIZE_MAX)
        return;
    bytes = (size_t)total_bytes;
    map = (const unsigned char *)mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED)
        return;
    workspace = hnsw_connectivity_workspace_budget(bytes, reserved, &spilled);
    PG_TRY();
    {
        if (workspace)
        {
            size_t cursor = sizeof(*h) + (size_t)h->curElementCount * h->sizeDataPerElement;
            uint32_t li = 0;
            HnswFilteredDiskConn dc = {0};

            upper = (size_t *)((char *)workspace + aux);
            live_to_orig = (uint32_t *)(upper + filter->n_orig);
            orig_to_live = live_to_orig + n_live;
            lv0_buf = (int *)malloc((size_t)h->maxM0 * sizeof(int));
            mapped_links = (uint32_t *)malloc((size_t)h->maxM0 * sizeof(uint32_t));
            if (h->maxlevel > 0)
            {
                upper_ptrs = (int **)calloc((size_t)h->maxlevel, sizeof(int *));
                upper_cnts = (int *)calloc((size_t)h->maxlevel, sizeof(int));
                upper_data = (int *)malloc((size_t)h->maxlevel * (size_t)h->M * sizeof(int));
                if (upper_ptrs && upper_data)
                    for (int lv = 0; lv < h->maxlevel; lv++)
                        upper_ptrs[lv] = upper_data + (size_t)lv * (size_t)h->M;
            }
            if (lv0_buf && mapped_links &&
                (h->maxlevel == 0 || (upper_ptrs && upper_cnts && upper_data)))
            {
                for (uint64_t i = 0; i < filter->n_orig; i++)
                {
                    uint32_t length;

                    if ((i & 4095) == 0)
                        CHECK_FOR_INTERRUPTS();
                    memcpy(&length, map + cursor, 4);
                    cursor += 4;
                    upper[i] = cursor;
                    cursor += length;
                    if (hnsw_conc_is_dead(filter, i))
                        orig_to_live[i] = UINT32_MAX;
                    else
                    {
                        orig_to_live[i] = li;
                        live_to_orig[li++] = (uint32_t)i;
                    }
                }
                dc.map = map;
                dc.h = h;
                dc.m = m;
                dc.filter = filter;
                dc.upper = upper;
                dc.live_to_orig = live_to_orig;
                dc.orig_to_live = orig_to_live;
                dc.lv0_buf = lv0_buf;
                dc.upper_ptrs = upper_ptrs;
                dc.upper_cnts = upper_cnts;
                dc.upper_data = upper_data;
                dc.scratch_elem.lv0_links = lv0_buf;
                dc.scratch_elem.upper_links = upper_ptrs;
                dc.scratch_elem.upper_counts = upper_cnts;
                dc.mapped_links = mapped_links;
                dc.mapped_cap = (size_t)h->maxM0;
                (void)cuvs_connectivity_scratch(n_live, orig_to_live[filter->entry_node],
                                                (uint32_t)filter->entry_level,
                                                (uint32_t)filter->max_level,
                                                hnsw_filtered_disk_links, &dc,
                                                hnsw_connectivity_cancel, workspace, out);
            }
            out->spilled = spilled;
        }
    }
    PG_FINALLY();
    {
        free(lv0_buf);
        free(upper_ptrs);
        free(upper_cnts);
        free(upper_data);
        free(mapped_links);
        hnsw_connectivity_workspace_free(workspace, bytes, spilled);
        munmap((void *)map, (size_t)st.st_size);
    }
    PG_END_TRY();
    clock_gettime(CLOCK_MONOTONIC, &end);
    out->elapsed_us = (uint64_t)(end.tv_sec - start.tv_sec) * 1000000 +
                      (end.tv_nsec - start.tv_nsec) / 1000;
    CHECK_FOR_INTERRUPTS();
}

static void
hnsw_write_disk_metapage_for_entry(Relation rel, const HnswlibHeader *header,
                                   uint32_t entry_node,
                                   uint16_t m, uint32_t dim, uint32_t n_data_pages, bool skip_wal,
                                   HnswLocationTable *locations, const CuvsHnswPolicy *policy,
                                   const CuvsHnswAceReadback *ace, const CuvsHnswNnReadback *nn,
                                   const CuvsConnectivity *connectivity)
{
    Page staged = (Page)palloc(BLCKSZ);
    HnswNodeLocation entry;

    if (!hnsw_location_table_lookup(locations, entry_node, &entry) ||
        entry.elem_blkno == 0 || entry.elem_offno == 0)
        ereport(ERROR, (errmsg("pg_cuvs: cannot resolve HNSW entrypoint")));
    if (!hnsw_init_metapage(staged, dim, m, (uint16_t)header->efConstruction,
                            entry.elem_blkno, entry.elem_offno, entry.level,
                            n_data_pages))
        ereport(ERROR, (errmsg("pg_cuvs: invalid HNSW metapage fields")));
    /* a graph converted from a CAGRA index (policy NULL) has no build
     * receipt, as the backend's own conversion writes none. */
    if (policy && !cuvs_hnsw_policy_valid(policy))
        ereport(ERROR, (errmsg("pg_cuvs: missing or invalid native HNSW build policy receipt")));
    if (policy)
    {
        memcpy((char *)PageGetContents(staged) + sizeof(PgvHnswMeta), policy, sizeof(*policy));
        ((PageHeader)staged)->pd_lower += sizeof(*policy);
    }
    /* ACE partition-builder readback right after the receipt (receipt layout unchanged). */
    if (policy && policy->route == CUVS_HNSW_ROUTE_ACE)
    {
        if (!cuvs_hnsw_ace_readback_valid(ace, policy))
            ereport(ERROR, (errmsg("pg_cuvs: missing or invalid ACE partition-builder readback")));
        memcpy((char *)PageGetContents(staged) + sizeof(PgvHnswMeta) + sizeof(*policy),
               ace, sizeof(*ace));
        ((PageHeader)staged)->pd_lower += sizeof(*ace);
    }
    if (policy && policy->route == CUVS_HNSW_ROUTE_NN_DESCENT)
    {
        if (!cuvs_hnsw_nn_readback_valid(nn, policy)
            || ((PageHeader)staged)->pd_lower + sizeof(*nn) > ((PageHeader)staged)->pd_upper)
            ereport(ERROR, (errmsg("pg_cuvs: invalid NN readback or insufficient metapage space")));
        memcpy((char *)PageGetContents(staged) + sizeof(PgvHnswMeta) + sizeof(*policy),
               nn, sizeof(*nn));
        ((PageHeader)staged)->pd_lower += sizeof(*nn);
    }
    hnsw_stage_metapage_tail(rel, staged, connectivity, false);
    hnsw_publish_staged_page(rel, staged, skip_wal);
    pfree(staged);
}

pg_attribute_unused()
static void
hnsw_write_disk_metapage(Relation rel, const HnswlibHeader *header,
                         uint16_t m, uint32_t dim, uint32_t n_data_pages, bool skip_wal,
                         HnswLocationTable *locations, const CuvsHnswPolicy *policy,
                         const CuvsHnswAceReadback *ace, const CuvsHnswNnReadback *nn,
                         const CuvsConnectivity *connectivity)
{
    hnsw_write_disk_metapage_for_entry(rel, header, (uint32_t)header->enterpointNode,
                                       m, dim, n_data_pages, skip_wal, locations,
                                       policy, ace, nn, connectivity);
}

static void
hnsw_validate_build_target(Relation indexRel,
                           const CuvsHnswBuildResult *build)
{
    Oid index_oid = RelationGetRelid(indexRel);
    Oid vector_ext = get_extension_oid("vector", true);
    Oid hnsw_am = get_am_oid("hnsw", true);
    Oid cuvs_hnsw_am = get_am_oid("pg_cuvs_hnsw", true);
    Form_pg_class index_form = RelationGetForm(indexRel);
    Form_pg_attribute attr = TupleDescAttr(RelationGetDescr(indexRel), 0);
    int dim = (int)attr->atttypmod;

    if (!OidIsValid(vector_ext))
        ereport(ERROR,
                (errmsg("pg_cuvs: pgvector extension is not installed; "
                        "HNSW conversion requires pgvector 0.5.0+")));
    if (!cuvs_warn_pgvector_version())
        ereport(ERROR,
                (errmsg("pg_cuvs: unsupported pgvector HNSW page format version"),
                 errhint("Source-less conversion requires pgvector 0.5.x–0.8.x or 1.0.x.")));
    if (index_form->relkind != RELKIND_INDEX ||
        (index_form->relam != hnsw_am && index_form->relam != cuvs_hnsw_am))
        ereport(ERROR,
                (errmsg("pg_cuvs: target relation is not a pgvector HNSW index")));
    if (dim <= 0 || (uint32_t)dim != build->dim)
        ereport(ERROR,
                (errmsg("pg_cuvs: HNSW build dimension %u does not match target dimension %d",
                        build->dim, dim)));
    if (cagra_index_metric(index_oid) != build->metric)
        ereport(ERROR,
                (errmsg("pg_cuvs: HNSW build metric does not match target opclass")));
}

static void
hnsw_import_empty_build_result(Relation indexRel,
                               const CuvsHnswBuildResult *build,
                               uint16_t m, uint16_t metapage_ef)
{
    volatile HnswDiskImportState state;
    bool skip_wal;

    memset((void *)&state, 0, sizeof(state));
    PG_TRY();
    {
        HnswDiskImportState *s = (HnswDiskImportState *)&state;
        Page metapage = (Page)palloc(BLCKSZ);
        Page first_data_page = (Page)palloc(BLCKSZ);
        Oid index_oid = RelationGetRelid(indexRel);

        hnsw_validate_build_target(indexRel, build);
        if (build->n_vecs != 0 || build->hnsw_fd != -1 || build->tids_fd != -1)
            ereport(ERROR,
                    (errmsg("pg_cuvs: empty HNSW build returned files or a nonzero count")));
        if (!hnsw_init_empty_pages(metapage, first_data_page, build->dim,
                                   m, metapage_ef))
            ereport(ERROR, (errmsg("pg_cuvs: cannot initialize empty HNSW pages")));

        {
            CuvsConnectivity c={0};
            if(cuvs_hnsw_connectivity_check){
                c.magic=CUVS_CONNECTIVITY_MAGIC;c.version=1;c.available=CUVS_CONNECTIVITY_MEASURED;
            } else
                cuvs_connectivity_set_disabled(&c);
            hnsw_stage_metapage_tail(indexRel,metapage,&c,true);
            hnsw_notice_connectivity(&c);
        }
        /* The caller holds the lock its command takes on the index being built: AccessExclusiveLock for CREATE INDEX
         * and REINDEX, RowExclusiveLock for a concurrent build (index_concurrently_build). Asking for more here would
         * make every writer of the table wait, since a writer opens a not-yet-ready index with RowExclusiveLock too
         * (ExecOpenIndices); nobody else reads or writes the pages of an index that is not ready. */
        s->target = index_open(index_oid, NoLock);
        skip_wal = RelationGetForm(s->target)->relpersistence == RELPERSISTENCE_UNLOGGED;
        if (skip_wal)
            ereport(NOTICE,
                    (errmsg("pg_cuvs: target HNSW index is UNLOGGED — WAL skipped; "
                            "index must be rebuilt after crash recovery")));
        {
            SMgrRelation smgr = RelationGetSmgr(s->target);
            BlockNumber current = smgrnblocks(smgr, MAIN_FORKNUM);
            if (current > 0)
            {
                /* Only an AccessExclusiveLock holder may cut pages others could read; a concurrent build's new
                 * relation has none. */
                if (!CheckRelationLockedByMe(s->target, AccessExclusiveLock, false))
                    ereport(ERROR,
                            (errmsg("pg_cuvs: HNSW build target \"%s\" already has %u pages",
                                    RelationGetRelationName(s->target), current)));
                RelationTruncate(s->target, 0);
            }
            RelationSetTargetBlock(s->target, InvalidBlockNumber);
        }
        hnsw_publish_staged_page(s->target, metapage, skip_wal);
        hnsw_publish_staged_page(s->target, first_data_page, skip_wal);
        if (hnsw_cover_enabled(indexRel))
        {
            Page ledger_page = (Page)palloc(BLCKSZ);

            cuvs_ledger_page_init((uint8_t *) ledger_page, CUVS_LEDGER_KIND_KEYS, 1, 0, CUVS_LEDGER_NO_BLOCK, 3);
            hnsw_publish_staged_page(s->target, ledger_page, skip_wal);
            pfree(ledger_page);
            if (RelationGetNumberOfBlocks(s->target) != 3)
                ereport(ERROR, (errmsg("pg_cuvs: the ledger page of an empty index must be block 2")));
        }
        index_close(s->target, NoLock);
        s->target = NULL;
    }
    PG_FINALLY();
    {
        HnswDiskImportState *s = (HnswDiskImportState *)&state;
        if (s->target)
        {
            index_close(s->target, NoLock);
            s->target = NULL;
        }
    }
    PG_END_TRY();
}

/* Coordinate maintenance_work_mem across HnswLocationTable and HnswConcFilter
 * so their simultaneous RAM sum (plus the subsequent connectivity workspace)
 * never exceeds maintenance_work_mem. */
static void
hnsw_plan_conc_memory_budget(uint64_t n_vecs, const HnswConcFilter *filter,
                             uint64_t *loc_reserved_out, uint64_t *conc_budget_out)
{
    uint64_t total = hnsw_work_mem_budget_bytes();
    uint64_t base = filter ? filter->mem_bytes : 0;
    uint64_t est = filter ? hnsw_conc_filter_estimate_bytes(filter) : 0;
    uint64_t loc_need = 0;
    bool loc_valid = n_vecs > 0 &&
        hnsw_mul_u64(n_vecs, sizeof(HnswNodeLocation), &loc_need) &&
        loc_need <= SIZE_MAX;

    if (total == 0 || !loc_valid)
    {
        *loc_reserved_out = total;
        *conc_budget_out = total;
        return;
    }
    if (est <= total && loc_need <= total - est)
    {
        *loc_reserved_out = est;
        *conc_budget_out = total - loc_need;
        return;
    }
    if (base <= total && loc_need <= total - base &&
        base + loc_need <= total / 2)
    {
        *loc_reserved_out = base;
        *conc_budget_out = total - loc_need;
        return;
    }
    *loc_reserved_out = total;
    *conc_budget_out = total;
}

static void
hnsw_import_build_result(Relation indexRel,
                         const CuvsHnswBuildResult *build,
                         bool packed_nsw, uint16_t heap_m, int source_m,
                         uint16_t metapage_ef, Relation conc_heap,
                         size_t *n_written_out)
{
    volatile HnswDiskImportState state;
    volatile uint64_t prev_conn_reserved = hnsw_connectivity_reserved_bytes;
    HnswlibHeader header;
    CuvsConnectivity connectivity;
    CuvsTidsHeader tids_header;
    HnswNodeLocation last_location;
    char error[256] = {0};
    Oid index_oid = RelationGetRelid(indexRel);
    Form_pg_attribute attr = TupleDescAttr(RelationGetDescr(indexRel), 0);
    int bytes_per_dim = bytes_per_dim_for_typid(attr->atttypid);
    bool skip_wal;
    uint32_t data_page_count;
    uint16_t layout_m;
    uint32_t entry_node;
    uint64_t last_live_node;
    size_t n_written = 0;

    memset((void *)&state, 0, sizeof(state));
    PG_TRY();
    {
        HnswDiskImportState *s = (HnswDiskImportState *)&state;
        hnsw_validate_build_target(indexRel, build);
        if (build->n_vecs == 0 || build->hnsw_fd < 0 || build->tids_fd < 0 ||
            build->n_vecs > SIZE_MAX)
            ereport(ERROR,
                    (errmsg("pg_cuvs: source-less HNSW build returned invalid files or count")));

        if (heap_m)
            pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, CUVS_HNSW_SUBPHASE_CHECK);
        if (conc_heap == NULL)
            hnsw_location_table_init_budget(&s->locations, build->n_vecs, 0);
        if (!hnsw_file_preflight(build->hnsw_fd, build->tids_fd,
                                 build->n_vecs, build->dim, build->metric,
                                 bytes_per_dim, packed_nsw, heap_m,
                                 &header, &tids_header,
                                 conc_heap ? NULL : hnsw_location_table_append,
                                 conc_heap ? NULL : &s->locations,
                                 hnsw_pg_check_interrupts,
                                 error, sizeof(error)))
            ereport(ERROR,
                    (errmsg("pg_cuvs: invalid source-less HNSW files: %s", error)));
        hnsw_report_source_m(source_m, (int)header.M);
        layout_m = heap_m ? heap_m : (uint16_t)header.M;

        if (conc_heap != NULL)
        {
            uint64_t loc_reserved = 0;
            uint64_t conc_budget = 0;
            uint64_t total_budget = hnsw_work_mem_budget_bytes();
            hnsw_conc_filter_init(&s->conc_filter, build->n_vecs, (int)layout_m,
                                  (int)header.maxM0, header.maxlevel,
                                  (uint32_t)header.enterpointNode);
            hnsw_conc_matcher_init(&s->matcher, conc_heap, indexRel);
            s->matcher_open = true;
            hnsw_conc_reconcile_disk(build->hnsw_fd, build->tids_fd,
                                     &header, build->n_vecs, build->dim,
                                     &s->matcher, &s->conc_filter);
            hnsw_conc_matcher_end(&s->matcher);
            s->matcher_open = false;

            if (s->conc_filter.n_dead == build->n_vecs)
            {
                CuvsHnswBuildResult empty_build = *build;

                empty_build.n_vecs = 0;
                empty_build.hnsw_fd = -1;
                empty_build.tids_fd = -1;
                hnsw_import_empty_build_result(indexRel, &empty_build, layout_m,
                                               metapage_ef ? metapage_ef : (uint16_t)header.efConstruction);
                n_written = 0;
                goto done_import;
            }

            hnsw_plan_conc_memory_budget(build->n_vecs, &s->conc_filter,
                                         &loc_reserved, &conc_budget);
            hnsw_location_table_init_budget(&s->locations, build->n_vecs, loc_reserved);
            conc_budget = (total_budget > s->locations.mem_bytes)
                ? (total_budget - s->locations.mem_bytes) : 0;
            hnsw_conc_filter_set_budget(&s->conc_filter, conc_budget);
            hnsw_conc_build_layout_and_dead_disk(build->hnsw_fd, &header,
                                                 layout_m, build->dim,
                                                 bytes_per_dim, packed_nsw,
                                                 &s->conc_filter, &s->locations);
            hnsw_check_connectivity_filtered(build->hnsw_fd, &header, (int)layout_m,
                                             &s->conc_filter, s->locations.mem_bytes,
                                             &connectivity);
            entry_node = s->conc_filter.entry_node;
            last_live_node = s->conc_filter.last_live_node;
            n_written = (size_t)s->conc_filter.n_live;
        }
        else
        {
            hnsw_connectivity_reserved_bytes = s->locations.mem_bytes;
            hnsw_check_connectivity(build->hnsw_fd, &header, &connectivity);
            hnsw_connectivity_reserved_bytes = prev_conn_reserved;
            entry_node = (uint32_t)header.enterpointNode;
            last_live_node = build->n_vecs - 1;
            n_written = (size_t)build->n_vecs;
        }
        hnsw_notice_connectivity(&connectivity);
        if (!hnsw_location_table_rewind(&s->locations, build->n_vecs))
            ereport(ERROR,
                    (errmsg("pg_cuvs: incomplete disk-backed HNSW location table")));
        if (!hnsw_location_table_lookup(&s->locations,
                                         (uint32_t)last_live_node,
                                         &last_location) ||
            last_location.elem_blkno == 0 ||
            last_location.elem_blkno == InvalidBlockNumber)
            ereport(ERROR,
                    (errmsg("pg_cuvs: HNSW data page count exceeds block number limits")));
        data_page_count = hnsw_location_neigh_blkno(&last_location);	/* a split last pair ends one page later */

        /* The caller holds the lock its command takes on the index being built: AccessExclusiveLock for CREATE INDEX
         * and REINDEX, RowExclusiveLock for a concurrent build (index_concurrently_build). Asking for more here would
         * make every writer of the table wait, since a writer opens a not-yet-ready index with RowExclusiveLock too
         * (ExecOpenIndices); nobody else reads or writes the pages of an index that is not ready. */
        s->target = index_open(index_oid, NoLock);
        skip_wal = RelationGetForm(s->target)->relpersistence == RELPERSISTENCE_UNLOGGED;
        if (skip_wal)
            ereport(NOTICE,
                    (errmsg("pg_cuvs: target HNSW index is UNLOGGED — WAL skipped; "
                            "index must be rebuilt after crash recovery")));
        {
            SMgrRelation smgr = RelationGetSmgr(s->target);
            BlockNumber current = smgrnblocks(smgr, MAIN_FORKNUM);
            if (current > 0)
            {
                /* Only an AccessExclusiveLock holder may cut pages others could read; a concurrent build's new
                 * relation has none. */
                if (!CheckRelationLockedByMe(s->target, AccessExclusiveLock, false))
                    ereport(ERROR,
                            (errmsg("pg_cuvs: HNSW build target \"%s\" already has %u pages",
                                    RelationGetRelationName(s->target), current)));
                RelationTruncate(s->target, 0);
            }
            RelationSetTargetBlock(s->target, InvalidBlockNumber);
        }
        /* The receipt already records the effective serialized effort.
         * Build-time SQL options belong in the PostgreSQL metapage. */
        if (metapage_ef)
            header.efConstruction = metapage_ef;
        hnsw_write_disk_metapage_for_entry(s->target, &header, entry_node,
                                           layout_m, build->dim,
                                           data_page_count, skip_wal, &s->locations,
                                           /* Only direct heap builds carry a native receipt. */
                                           heap_m ? &build->policy : NULL,
                                           &build->ace, &build->nn, &connectivity);
        hnsw_write_disk_pages_filtered(s->target, build->hnsw_fd, build->tids_fd,
                                       &header, layout_m, build->n_vecs, build->dim,
                                       bytes_per_dim, data_page_count, skip_wal, heap_m != 0,
                                       &s->locations,
                                       conc_heap ? &s->conc_filter : NULL);
        index_close(s->target, NoLock);
        s->target = NULL;
done_import:
        ;
    }
    PG_FINALLY();
    {
        HnswDiskImportState *s = (HnswDiskImportState *)&state;
        hnsw_connectivity_reserved_bytes = prev_conn_reserved;
        if (s->matcher_open)
        {
            hnsw_conc_matcher_end(&s->matcher);
            s->matcher_open = false;
        }
        hnsw_conc_filter_free(&s->conc_filter);
        if (s->target)
        {
            index_close(s->target, NoLock);
            s->target = NULL;
        }
        hnsw_location_table_close(&s->locations);
    }
    PG_END_TRY();
    if (n_written_out)
        *n_written_out = n_written;
}

/* ================================================================
 * pg_cuvs_import_cagra — Phase 3J: direct CAGRA → pgvector HNSW
 *
 * Skips the hnswlib intermediate format of mode 'hnswlib'. For 'nsw' and
 * 'hnsw' the daemon builds the upper layers over a copy of the CAGRA graph
 * (CUVS_OP_EXPORT_HNSW_UPPER) and the heap build's importer writes the
 * pages; if the daemon builds none (CUVS_STATUS_HNSW_UPPER_SKIPPED), CAGRA
 * adjacency + corpus vectors come over IPC and the levels are drawn here.
 *
 * Does NOT require cuvs.cpu_hnsw_fallback=on.
 * Supports UNLOGGED target for faster import (see pg_cuvs_import_hnsw).
 * ================================================================ */

/* ----------------------------------------------------------------
 * Squared L2 distance between two float32 vectors.
 * Used by heuristic_select_neighbors; squared form is sufficient
 * for comparisons (monotone with actual L2).
 * ---------------------------------------------------------------- */
static float
vec_dist_sq(const float *a, const float *b, int dim)
{
    float d = 0.0f;
    for (int k = 0; k < dim; k++)
    {
        float diff = a[k] - b[k];
        d += diff * diff;
    }
    return d;
}

/* ----------------------------------------------------------------
 * HNSW heuristic neighbor selection (Algorithm 4, Malkov & Yashunin 2018).
 *
 * For each candidate c (processed nearest-first to q), add c to the
 * result only if d(q, c) < d(c, s) for ALL s already selected.
 * This ensures selected neighbors cover diverse directions from q rather
 * than clustering in one region.
 *
 * candidates    : CAGRA neighbor indices, assumed approximately sorted by
 *                 distance to q (NSG adjacency is nearest-first in practice).
 * n_candidates  : number of candidates
 * M             : max neighbors to select
 * out_selected  : output array of size >= M
 * returns       : number of neighbors selected (<= M)
 * ---------------------------------------------------------------- */
static int
heuristic_select_neighbors(
    const float *query_vec,
    const float *all_vecs,
    int          dim,
    const int   *candidates,
    int          n_candidates,
    int          M,
    int         *out_selected)
{
    int n_sel = 0;
    for (int i = 0; i < n_candidates && n_sel < M; i++)
    {
        int          c     = candidates[i];
        const float *c_vec = all_vecs + (size_t)c * dim;
        float        d_q_c = vec_dist_sq(query_vec, c_vec, dim);

        /* c is kept only if it is closer to q than to every selected s */
        bool dominated = false;
        for (int j = 0; j < n_sel && !dominated; j++)
        {
            const float *s_vec = all_vecs + (size_t)out_selected[j] * dim;
            /* hnswlib condition: reject if any selected s is closer to c than q is
             * (strict < matches getNeighborsByHeuristic2 in hnswalg.h line 470) */
            if (vec_dist_sq(c_vec, s_vec, dim) < d_q_c)
                dominated = true;
        }

        if (!dominated)
            out_selected[n_sel++] = c;
    }
    return n_sel;
}

/* ----------------------------------------------------------------
 * Level assignment helper for HNSW mode.
 * Uses geometric distribution: level = floor(-log(r) / log(M)).
 * Matches hnswlib / from_cagra() convention.
 * ---------------------------------------------------------------- */
static int
cagra_assign_level(int M, unsigned int *seed)
{
    double mL = 1.0 / log((double)(M > 1 ? M : 2));
    /* (0,1) exclusive to avoid log(0) */
    double r = ((double)rand_r(seed) + 1.0) / ((double)RAND_MAX + 2.0);
    int lv   = (int)(-log(r) * mL);
    return (lv > 16) ? 16 : lv;   /* cap to avoid degenerate indexes */
}

/* Packed layout, connectivity check, metapage, and packed page writer for the
 * EXPORT_ADJACENCY source conversion path. conc_filter is non-NULL only during
 * concurrent builds with n_live > 0. */
static void
hnsw_cagra_ipc_layout_and_write_pages(Relation hnsw_rel, ElemDesc *elems,
                                      const float *vecs, size_t N,
                                      int ipc_dim, int bytes_per_dim,
                                      int M, int M0, int orig_max_level,
                                      size_t orig_entry_elem,
                                      uint16_t metapage_ef, bool hnsw_unlogged,
                                      const HnswConcFilter *conc_filter,
                                      CuvsConnectivity *connectivity_out)
{
    size_t n_live = (conc_filter != NULL) ? (size_t)conc_filter->n_live : N;
    size_t entry_elem = (conc_filter != NULL)
        ? (size_t)conc_filter->entry_node : orig_entry_elem;
    int max_level = (conc_filter != NULL)
        ? (int)conc_filter->max_level : orig_max_level;
    size_t last_live = (conc_filter != NULL)
        ? (size_t)conc_filter->last_live_node : (N > 0 ? N - 1 : 0);
    HnswPackingCursor packing;
    uint64_t live_idx = 0;
    CuvsConnectivity connectivity;
    uint32_t data_page_count;
    Page page;
    PgvHnswPageOpaque *opaque;
    PgvHnswMeta *metap;

    check_hnsw_page_fit(ipc_dim, bytes_per_dim, M, max_level);

    memset(&packing, 0, sizeof(packing));
    for (size_t i = 0; i < N; i++)
    {
        HnswNodeLocation location;

        if (conc_filter != NULL && hnsw_conc_is_dead(conc_filter, (uint64_t)i))
        {
            elems[i].elem_blkno  = 0;
            elems[i].elem_offno  = 0;
            elems[i].neigh_blkno = 0;
            elems[i].neigh_offno = 0;
            continue;
        }
        if (!hnsw_pack_location_next(&packing, live_idx, (uint64_t)n_live, elems[i].level,
                                     ipc_dim, bytes_per_dim, M, &location))
            ereport(ERROR,
                    (errmsg("pg_cuvs: HNSW element %zu (level %d) does not fit the page layout "
                            "(dim=%d, bytes_per_dim=%d, M=%d)",
                            i, elems[i].level, ipc_dim, bytes_per_dim, M)));
        elems[i].elem_blkno  = location.elem_blkno;
        elems[i].elem_offno  = location.elem_offno;
        elems[i].neigh_blkno = hnsw_location_neigh_blkno(&location);
        elems[i].neigh_offno = hnsw_location_neigh_offno(&location);
        live_idx++;
    }

    connectivity = (conc_filter != NULL && conc_filter->n_dead > 0)
        ? hnsw_check_elements_filtered(elems, conc_filter)
        : hnsw_check_elements(elems, N, (int)entry_elem);
    hnsw_notice_connectivity(&connectivity);
    if (connectivity_out)
        *connectivity_out = connectivity;

    data_page_count = (n_live > 0) ? elems[last_live].neigh_blkno : 0;

    page = (Page)palloc(BLCKSZ);
    PageInit(page, BLCKSZ, sizeof(PgvHnswPageOpaque));

    opaque = (PgvHnswPageOpaque *) PageGetSpecialPointer(page);
    opaque->nextblkno = InvalidBlockNumber;
    opaque->unused    = 0;
    opaque->page_id   = PGV_HNSW_PAGE_ID;

    metap = (PgvHnswMeta *) PageGetContents(page);
    memset(metap, 0, sizeof(*metap));
    metap->magicNumber    = PGV_HNSW_MAGIC;
    metap->version        = PGV_HNSW_VERSION;
    metap->dimensions     = (uint16_t)ipc_dim;
    metap->m              = (uint16_t)M;
    metap->efConstruction = metapage_ef ? metapage_ef : (uint16_t)(M0 * 2);
    if (n_live > 0)
    {
        metap->entryBlkno = elems[entry_elem].elem_blkno;
        metap->entryOffno = elems[entry_elem].elem_offno;
        metap->entryLevel = (int16_t)elems[entry_elem].level;
    }
    else
    {
        metap->entryBlkno = InvalidBlockNumber;
        metap->entryOffno = 0;
        metap->entryLevel = -1;
    }
    metap->insertPage = data_page_count;

    ((PageHeader)page)->pd_lower =
        (uint16_t)(((char *)metap + sizeof(PgvHnswMeta)) - (char *)page);
    hnsw_stage_metapage_tail(hnsw_rel,page,&connectivity,false);

    hnsw_publish_staged_page(hnsw_rel, page, hnsw_unlogged);
    pfree(page);

    write_elem_pages_packed_chained(hnsw_rel, elems, vecs, ipc_dim, bytes_per_dim,
                                    M, N, data_page_count, hnsw_unlogged,
                                    hnsw_lookup_elem_array, elems);
}

/* Internal helper: fill an existing HNSW index from CAGRA adjacency via IPC.
 * Called by pg_cuvs_build_hnsw() for modes 'nsw' and 'hnsw'.
 * mode='nsw' and mode='hnsw' → upper layers from the daemon (CUVS_OP_EXPORT_HNSW_UPPER); levels drawn here and
 * heuristic neighbor selection among each row's CAGRA neighbors only when it builds none ('nsw' was level 0 only) */
static void
fill_hnsw_from_cagra_ipc_impl(Oid cagra_oid, Relation hnsw_rel, Relation conc_heap,
                             const char *mode, int source_m, uint16_t metapage_ef,
                             HnswFillRes *res, const HnswPageSource *page)
{
    Oid hnsw_oid = RelationGetRelid(hnsw_rel);
    const CuvsPageExportSource *page_export = NULL;
#ifdef CUVS_PAGE_FORMAT
    CuvsPageExportSource page_buffer;
#endif
    /* 'nsw' assigns levels and links the upper layers too. A graph with layer 0 only lets pgvector's insert make a new element
     * the entry point (hnswinsert.c, HNSW_UPDATE_ENTRY_GREATER) and link the upper layers among inserted rows only, so a search
     * descends to them and misses the converted rows when the inserted rows lie elsewhere. */
    bool do_hierarchy = (strcmp(mode, "hnsw") == 0 || strcmp(mode, "nsw") == 0);

    /* ---- 0. pgvector compatibility check ---- */
    {
        Oid vec_oid = get_extension_oid("vector", true);
        if (!OidIsValid(vec_oid))
            ereport(ERROR,
                    (errmsg("pg_cuvs: pgvector extension is not installed; "
                            "pg_cuvs_import_cagra requires pgvector 0.5.0+"),
                     errhint("Run: CREATE EXTENSION vector;")));
        cuvs_warn_pgvector_version();   /* Wave 1: version-range guard */
    }

    /* ---- 1. Source CAGRA index: get dim ---- */
    Relation cagra_rel = index_open(cagra_oid, AccessShareLock);
    int dim = 0;
    if (RelationGetDescr(cagra_rel)->natts >= 1)
        dim = (int)TupleDescAttr(RelationGetDescr(cagra_rel), 0)->atttypmod;
    if (dim <= 0)
        ereport(ERROR,
                (errmsg("pg_cuvs: cannot determine vector dimension from cagra "
                        "index %u", cagra_oid)));
    index_close(cagra_rel, AccessShareLock);

    /* ---- 1b. Validate target index (AM, dim, metric) ---- */
    bool hnsw_unlogged = false;
    uint32_t tgt_metric = CUVS_METRIC_L2;
    int  bytes_per_dim = 4;  /* #162: set from the target's actual type below */
    {
        HeapTuple tup = SearchSysCache1(RELOID, ObjectIdGetDatum(hnsw_oid));
        if (!HeapTupleIsValid(tup))
            ereport(ERROR,
                    (errmsg("pg_cuvs: target relation %u not found", hnsw_oid)));
        Form_pg_class cf = (Form_pg_class) GETSTRUCT(tup);

        if (cf->relkind != RELKIND_INDEX)
        {
            char *name = pstrdup(NameStr(cf->relname));
            ReleaseSysCache(tup);
            ereport(ERROR, (errmsg("pg_cuvs: \"%s\" is not an index", name)));
        }
        Oid hnsw_amoid      = get_am_oid("hnsw", true);
        Oid cuvs_hnsw_amoid = get_am_oid("pg_cuvs_hnsw", true);  /* Phase 3K AM */
        if (cf->relam != hnsw_amoid && cf->relam != cuvs_hnsw_amoid)
        {
            char *name = pstrdup(NameStr(cf->relname));
            ReleaseSysCache(tup);
            ereport(ERROR,
                    (errmsg("pg_cuvs: \"%s\" is not a pgvector HNSW index", name)));
        }
        /* Dimension check */
        {
            int tgt_dim = 0;
            HeapTuple attup = SearchSysCache2(ATTNUM,
                                               ObjectIdGetDatum(hnsw_oid),
                                               Int16GetDatum(1));
            if (HeapTupleIsValid(attup))
            {
                Form_pg_attribute att = (Form_pg_attribute) GETSTRUCT(attup);
                tgt_dim = (int)att->atttypmod;
                /* #162: read atttypid before ReleaseSysCache — att points
                 * into the tuple, invalid after release. */
                bytes_per_dim = bytes_per_dim_for_typid(att->atttypid);
                ReleaseSysCache(attup);
            }
            if (tgt_dim > 0 && tgt_dim != dim)
            {
                char *name = pstrdup(NameStr(cf->relname));
                ReleaseSysCache(tup);
                ereport(ERROR,
                        (errmsg("pg_cuvs: dimension mismatch: source CAGRA dim=%d "
                                "but target HNSW \"%s\" dim=%d", dim, name, tgt_dim)));
            }
        }
        /* Opclass → metric */
        {
            HeapTuple idxtup = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(hnsw_oid));
            if (HeapTupleIsValid(idxtup))
            {
                bool isnull;
                Datum d = SysCacheGetAttr(INDEXRELID, idxtup,
                                           Anum_pg_index_indclass, &isnull);
                if (!isnull)
                {
                    oidvector *ov = (oidvector *)DatumGetPointer(d);
                    HeapTuple opctup = SearchSysCache1(CLAOID,
                                                        ObjectIdGetDatum(ov->values[0]));
                    if (HeapTupleIsValid(opctup))
                    {
                        const char *nm = NameStr(((Form_pg_opclass)GETSTRUCT(opctup))->opcname);
                        if (strstr(nm, "cosine"))   tgt_metric = CUVS_METRIC_COSINE;
                        else if (strstr(nm, "_ip")) tgt_metric = CUVS_METRIC_IP;
                        ReleaseSysCache(opctup);
                    }
                }
                ReleaseSysCache(idxtup);
            }
        }
        hnsw_unlogged = (cf->relpersistence == RELPERSISTENCE_UNLOGGED);
        ReleaseSysCache(tup);
    }

    if (hnsw_unlogged)
        ereport(NOTICE,
                (errmsg("pg_cuvs: target HNSW is UNLOGGED — WAL skipped; "
                        "index must be rebuilt after crash recovery")));

    /* ---- 2. Fetch adjacency + vectors + tids from daemon ---- */
    if (cuvs_socket_path == NULL || cuvs_socket_path[0] == '\0')
        ereport(ERROR,
                (errmsg("pg_cuvs: daemon socket not set (cuvs.socket_path); "
                        "is pg_cuvs_server running?")));
#ifdef CUVS_PAGE_FORMAT
    /* Both requests below export the same pinned head with these TIDs. */
    page_export = hnsw_page_export_source(page, res, &page_buffer);
#endif

    /* the upper layers come from the daemon, built by hnswlib insertion
     * over a copy of this graph (CUVS_OP_EXPORT_HNSW_UPPER), and are written by
     * the heap build's importer. Levels drawn here and linked among each
     * row's CAGRA neighbors leave most upper-layer elements without a link on
     * level 1. This path is kept for graphs the daemon builds no upper layers
     * for (CUVS_STATUS_HNSW_UPPER_SKIPPED). */
    if (do_hierarchy)
    {
        size_t up_n = 0;
        int    up_degree = 0, up_dim = 0;
        int    urc;

        cuvs_identity_oid(cagra_oid);   /* the daemon refuses a build that is not the source's current one */
        urc = cuvs_ipc_export_hnsw_upper(cuvs_socket_path, (uint32_t)MyDatabaseId,
                                         (uint32_t)cagra_oid, &res->shm_fd,
                                         &res->tids_fd, &up_n, &up_degree, &up_dim,
                                         page_export);

        if (urc == CUVS_STATUS_OK)
        {
            CuvsTidsHeader th;
            CuvsHnswBuildResult build;
            size_t n_written = 0;

            if (pread(res->tids_fd, &th, sizeof(th), 0) != (ssize_t) sizeof(th))
                ereport(ERROR,
                        (errmsg("pg_cuvs: cannot read the TID header from the daemon")));
            if (th.metric != tgt_metric)
            {
                static const char *mname[] = {"l2", "cosine", "ip"};
                ereport(ERROR,
                        (errmsg("pg_cuvs: metric mismatch: source CAGRA uses %s but "
                                "target HNSW uses %s",
                                th.metric < 3 ? mname[th.metric] : "unknown",
                                tgt_metric < 3 ? mname[tgt_metric] : "unknown")));
            }
            if (up_dim != dim)
                ereport(ERROR,
                        (errmsg("pg_cuvs: dimension mismatch: daemon graph dim=%d but "
                                "source CAGRA dim=%d", up_dim, dim)));
            memset(&build, 0, sizeof(build));
            build.hnsw_fd = res->shm_fd;
            build.tids_fd = res->tids_fd;
            build.n_vecs  = up_n;
            build.dim     = (uint32_t) up_dim;
            build.metric  = tgt_metric;
            hnsw_check_exported_tids(res, bytes_per_dim, page);
            if (res->tid_result != HNSW_SOURCE_TIDS_UNIQUE)
                return;
            hnsw_import_build_result(hnsw_rel, &build, false, 0, source_m, metapage_ef,
                                     conc_heap, &n_written);
            ereport(NOTICE,
                    (errmsg("pg_cuvs: direct import %zu elements (dim=%d, M=%d, "
                            "graph_degree=%d, upper layers built by the daemon, mode=%s) "
                            "from cagra index %u into hnsw index %u",
                            n_written, up_dim, up_degree / 2, up_degree, mode,
                            cagra_oid, hnsw_oid)));
            res->n_elems = n_written;    /* the element count returned; elems stays NULL */
            res->n_exported = up_n;
            return;
        }
        if (urc == CUVS_STATUS_CANCELED)
            CHECK_FOR_INTERRUPTS();     /* the wait stopped for a pending cancel */
        if (urc != CUVS_STATUS_HNSW_UPPER_SKIPPED)
        {
#ifdef CUVS_PAGE_FORMAT
            if (page_export != NULL)
                hnsw_report_page_export(cagra_oid, urc);
#endif
            cuvs_report_proto_mismatch(urc);
            ereport(ERROR,
                    (errmsg("pg_cuvs: IPC export_hnsw_upper failed (status=%d); "
                            "ensure index %u is loaded in daemon", urc, cagra_oid),
                     urc == CUVS_STATUS_ERROR
                     ? errhint("A daemon older than this extension answers this request with status 1 "
                               "(unknown op): restart pg_cuvs_server after installing the extension.")
                     : 0));
        }
    }

    uint32_t *adj   = NULL;
    float    *vecs  = NULL;
    uint64_t *tids  = NULL;
    size_t    N;
    int       graph_degree, ipc_dim;
    uint32_t  src_metric;
    char      export_err[sizeof(((CuvsReplyHeader *) 0)->error)] = {0};

#ifdef CUVS_PAGE_FORMAT
    /* fd.c may have closed and reopened the temporary file since the first
     * request. Hand the daemon its current descriptor. */
    if (page_export != NULL)
        page_buffer.tids_fd = FileGetRawDesc(res->page_tids);
#endif
    cuvs_identity_oid(cagra_oid);
    int rc = cuvs_ipc_export_adjacency(
        cuvs_socket_path,
        (uint32_t)MyDatabaseId,
        (uint32_t)cagra_oid,
        &adj, &vecs, &tids,
        &N, &graph_degree, &ipc_dim,
        &src_metric, page_export, export_err, sizeof(export_err));

    if (rc != CUVS_STATUS_OK)
    {
#ifdef CUVS_PAGE_FORMAT
        if (page_export != NULL)
            hnsw_report_page_export(cagra_oid, rc);
#endif
        cuvs_report_proto_mismatch(rc);
        if (export_err[0] && strstr(export_err, "shared memory segment needed") != NULL)
            ereport(ERROR,   /* the daemon's reason: /dev/shm too small for the graph and vectors */
                    (errcode(ERRCODE_DISK_FULL),
                     errmsg("pg_cuvs: the daemon could not hand over index %u: %s", cagra_oid, export_err),
                     errhint("A source build passes the graph and the vectors through shared memory; if /dev/shm is too "
                             "small, enlarge it (in a container, --shm-size) or build without a source index.")));
        if (export_err[0])   /* another reason the daemon gave */
            ereport(ERROR,
                    (errcode(ERRCODE_INTERNAL_ERROR),
                     errmsg("pg_cuvs: the daemon could not hand over index %u: %s", cagra_oid, export_err),
                     errhint("Ensure index %u is loaded in the daemon.", cagra_oid)));
        ereport(ERROR,
                (errmsg("pg_cuvs: IPC export_adjacency failed (status=%d); "
                        "ensure index %u is loaded in daemon", rc, cagra_oid)));
    }
    res->adj  = adj;
    res->vecs = vecs;
    res->tids = tids;
    res->tid_result = hnsw_page_rows_result(page, tids, N,
                                            hnsw_array_tid_result(tids, vecs, N, (uint32_t) ipc_dim));
    if (res->tid_result != HNSW_SOURCE_TIDS_UNIQUE)
        return;

    /* Metric mismatch check */
    if (src_metric != tgt_metric)
    {
        static const char *mname[] = {"l2", "cosine", "ip"};
        const char *sm = (src_metric < 3) ? mname[src_metric] : "unknown";
        const char *tm = (tgt_metric < 3) ? mname[tgt_metric] : "unknown";
        ereport(ERROR,
                (errmsg("pg_cuvs: metric mismatch: source CAGRA uses %s but "
                        "target HNSW uses %s", sm, tm)));
    }

    /* ---- 3. Build ElemDesc array ---- */
    /* M0 = level-0 neighbor slots (pgvector: 2*M).
     * Clamp graph_degree to M0 = min(graph_degree, 64); M = M0/2. */
    int M0 = (graph_degree < 64) ? graph_degree : 64;
    if (M0 % 2 != 0) M0--;
    if (M0 < 2) M0 = 2;
    int M = M0 / 2;
    hnsw_report_source_m(source_m, M);

    ElemDesc *elems = (ElemDesc *)calloc(N, sizeof(ElemDesc));
    if (!elems)
    {
        ereport(ERROR, (errmsg("pg_cuvs: out of memory for element descriptors")));
    }
    res->elems       = elems;
    res->elems_cap   = N;
    res->n_elems     = N;
    res->n_exported  = N;
    res->elems_maxM0 = (size_t)M0;

    int    max_level  = 0;
    size_t entry_elem = 0;

    if (do_hierarchy)
    {
        /* ---- 3a. Assign levels (geometric distribution, same as hnswlib) ---- */
        unsigned int seed = (unsigned int)(N * 31337u ^ (size_t)M * 13u);
        for (size_t i = 0; i < N; i++)
        {
            elems[i].level = cagra_assign_level(M, &seed);
            if (elems[i].level > max_level)
            {
                max_level  = elems[i].level;
                entry_elem = i;
            }
        }
    }
    /* else: all elems[i].level remain 0 (calloc'd), max_level=0, entry_elem=0 */

    /* ---- 3b. Level-0 and upper-level links ---- */
    for (size_t i = 0; i < N; i++)
    {
        elems[i].tid_encoded = tids[i];
        const uint32_t *row = adj + i * (size_t)graph_degree;

        /* Level 0: up to M0 CAGRA neighbors */
        int cnt0 = (graph_degree < M0) ? graph_degree : M0;
        elems[i].lv0_count = cnt0;
        if (cnt0 > 0)
        {
            elems[i].lv0_links = (int *)malloc((size_t)cnt0 * sizeof(int));
            if (!elems[i].lv0_links)
            {
                ereport(ERROR, (errmsg("pg_cuvs: out of memory for lv0_links")));
            }
            for (int j = 0; j < cnt0; j++)
                elems[i].lv0_links[j] = (int)row[j];
        }

        /* Upper levels (only when do_hierarchy and level > 0) */
        int lv = elems[i].level;
        if (do_hierarchy && lv > 0)
        {
            elems[i].upper_links  = (int **)calloc((size_t)lv, sizeof(int *));
            elems[i].upper_counts = (int  *)calloc((size_t)lv, sizeof(int));
            if (!elems[i].upper_links || !elems[i].upper_counts)
            {
                ereport(ERROR, (errmsg("pg_cuvs: out of memory for upper_links")));
            }
            /* Convert CAGRA uint32_t adjacency to int candidates for heuristic */
            int *cand_buf = (int *)malloc((size_t)graph_degree * sizeof(int));
            int  n_cand   = 0;
            if (!cand_buf)
            {
                ereport(ERROR, (errmsg("pg_cuvs: out of memory for heuristic candidates")));
            }
            res->cand_buf = cand_buf;
            for (int j = 0; j < graph_degree; j++)
            {
                uint32_t c = row[j];
                if ((size_t)c < N)
                    cand_buf[n_cand++] = (int)c;
            }

            for (int l = 1; l <= lv; l++)
            {
                int keep = 0;

                elems[i].upper_links[l - 1]  = (int *)malloc((size_t)M * sizeof(int));
                if (!elems[i].upper_links[l - 1])
                {
                    ereport(ERROR, (errmsg("pg_cuvs: out of memory for upper_links[%d]", l)));
                }
                /*
                 * pgvector requires that an element linked at level lc has
                 * level >= lc: HnswGetNeighborArray computes
                 * start = (level - lc) * m and would read before the neighbor
                 * array for a level-0 element parked in a level-3 list.
                 * Levels here come from cagra_assign_level (geometric), so most
                 * candidates are level 0 and must be dropped.
                 *
                 * The filter is monotone in l, so compacting cand_buf in place
                 * carries over to the next iteration: level l+1 sees a strict
                 * subset of level l's candidates.  That is also what gives each
                 * level a distinct neighbor list — heuristic_select_neighbors is
                 * deterministic, so an unchanged candidate set would hand every
                 * upper level the exact same links.
                 */
                for (int j = 0; j < n_cand; j++)
                    if (elems[cand_buf[j]].level >= l)
                        cand_buf[keep++] = cand_buf[j];
                n_cand = keep;

                /* Heuristic neighbor selection: diverse coverage of directions */
                int n_sel = heuristic_select_neighbors(
                    vecs + (size_t)i * ipc_dim,
                    vecs,
                    ipc_dim,
                    cand_buf,
                    n_cand,
                    M,
                    elems[i].upper_links[l - 1]);
                elems[i].upper_counts[l - 1] = n_sel;
            }
            free(cand_buf);
            res->cand_buf = NULL;
        }
    }
    free(adj);
    res->adj = NULL;
    free(tids);
    res->tids = NULL;

    /* ---- 3c. Pre-write concurrent reconciliation (if CIC) ---- */
    size_t n_live = N;

    if (conc_heap != NULL)
    {
        volatile bool matcher_open = false;
        HnswConcMatcher matcher;

        hnsw_conc_filter_init(&res->conc_filter, (uint64_t)N, M, M0,
                              max_level, (uint32_t)entry_elem);
        PG_TRY();
        {
            hnsw_conc_matcher_init(&matcher, conc_heap, hnsw_rel);
            matcher_open = true;
            for (size_t i = 0; i < N; i++)
            {
                CHECK_FOR_INTERRUPTS();
                if (!hnsw_conc_matcher_check(&matcher, elems[i].tid_encoded,
                                             vecs + i * (size_t)ipc_dim))
                    hnsw_conc_mark_dead(&res->conc_filter, (uint64_t)i);
            }
        }
        PG_FINALLY();
        {
            if (matcher_open)
                hnsw_conc_matcher_end(&matcher);
        }
        PG_END_TRY();

        hnsw_conc_prepare_and_repair_elems(&res->conc_filter, elems, M);
        n_live = (size_t)res->conc_filter.n_live;
        res->n_elems = n_live;
        if (n_live == 0)
        {
            CuvsHnswBuildResult empty_build;

            memset(&empty_build, 0, sizeof(empty_build));
            empty_build.hnsw_fd = -1;
            empty_build.tids_fd = -1;
            empty_build.n_vecs = 0;
            empty_build.dim = (uint32_t)ipc_dim;
            empty_build.metric = tgt_metric;
            hnsw_import_empty_build_result(hnsw_rel, &empty_build, (uint16_t)M,
                                           metapage_ef ? metapage_ef : (uint16_t)(M0 * 2));
            return;
        }
        entry_elem = (size_t)res->conc_filter.entry_node;
        max_level = (int)res->conc_filter.max_level;
    }

    /* ---- 4. Layout pass + target write ---- */
    check_hnsw_page_fit((int)ipc_dim, bytes_per_dim, M, max_level);
    hnsw_prepare_source_target(hnsw_rel);

    hnsw_cagra_ipc_layout_and_write_pages(hnsw_rel, elems, vecs, N,
                                          ipc_dim, bytes_per_dim, M, M0,
                                          max_level, entry_elem,
                                          metapage_ef, hnsw_unlogged,
                                          conc_heap != NULL ? &res->conc_filter : NULL,
                                          NULL);

    /* vecs / elems are released by the PG_FINALLY in fill_hnsw_from_cagra_ipc(). */

    ereport(NOTICE,
            (errmsg("pg_cuvs: direct import %zu elements (dim=%d, M=%d, "
                    "graph_degree=%d, max_level=%d, mode=%s) "
                    "from cagra index %u into hnsw index %u",
                    n_live, ipc_dim, M, graph_degree, max_level, mode,
                    cagra_oid, hnsw_oid)));
}

/* #161: returns the actual element count — see the matching comment on
 * fill_hnsw_from_hnswlib(). */
static size_t
fill_hnsw_from_cagra_ipc(Oid cagra_oid, Relation hnsw_rel, Relation conc_heap,
                        const char *mode, int source_m, uint16_t metapage_ef,
                        HnswSourceTidResult *tid_result, size_t *exported_out,
                        const HnswPageSource *page)
{
    /* #166 review 3: volatile across the longjmp — see fill_hnsw_from_hnswlib. */
    volatile HnswFillRes res;

    /* the source's build must be the one made for the cagra index as the catalog has it now (not a rolled-back or emptied one,
     * which names other rows); there is no exact path to take instead. Both entries (pg_cuvs_hnsw source mode, pg_cuvs_build_hnsw)
     * come through here. */
    if (!cuvs_build_current_strict_oid(cagra_oid))
        cuvs_report_not_current(cagra_oid);
    hnsw_refuse_sharded_source(cagra_oid);

    memset((void *) &res, 0, sizeof(res));
    res.shm_fd = -1;            /* #165: 0 is stdin — never a valid sentinel */
    res.tids_fd = -1;
#ifdef CUVS_PAGE_FORMAT
    res.page_tids = -1;
#endif
    PG_TRY();
    {
        fill_hnsw_from_cagra_ipc_impl(cagra_oid, hnsw_rel, conc_heap, mode,
                                      source_m, metapage_ef,
                                      (HnswFillRes *) &res, page);
    }
    PG_FINALLY();
    {
        hnsw_fill_res_free((HnswFillRes *) &res);
    }
    PG_END_TRY();
    *tid_result = res.tid_result;
    if (exported_out)
        *exported_out = res.n_exported;
    return res.n_elems;
}

/* page is NULL for a legacy source. */
static size_t
hnsw_fill_source(Oid source, Relation target, Relation conc_heap,
                 const char *mode, int source_m, uint16_t metapage_ef,
                 HnswSourceTidResult *tid_result, size_t *exported_out,
                 const HnswPageSource *page)
{
    if (strcmp(mode, "nsw") == 0 || strcmp(mode, "hnsw") == 0)
        return fill_hnsw_from_cagra_ipc(source, target, conc_heap, mode,
                                        source_m, metapage_ef, tid_result,
                                        exported_out, page);
    return fill_hnsw_from_hnswlib(source, target, conc_heap,
                                  strcmp(mode, "hnswlib") == 0,
                                  source_m, metapage_ef, tid_result,
                                  exported_out, page);
}

/* ================================================================
 * pg_cuvs_build_hnsw — unified GPU import: creates HNSW WITHOUT CPU build.
 *
 * Creates the target with INDEX_CREATE_SKIP_BUILD. Import normally populates
 * it directly. Redundant source entries require an ordinary heap build.
 *
 * Usage: SELECT pg_cuvs_build_hnsw('my_cagra'::regclass, 'hnsw');
 * Returns: OID of the newly created HNSW index (regclass).
 * ================================================================ */

/* ---- find HNSW opclass OID by metric ---- */
static Oid
find_hnsw_opclass_oid(uint32_t metric)
{
    const char *opcname;
    switch (metric) {
        case CUVS_METRIC_COSINE: opcname = "vector_cosine_ops"; break;
        case CUVS_METRIC_IP:     opcname = "vector_ip_ops";     break;
        default:                  opcname = "vector_l2_ops";     break;
    }
    Oid hnsw_amoid = get_am_oid("hnsw", true);
    if (!OidIsValid(hnsw_amoid))
        ereport(ERROR, (errmsg("pg_cuvs: pgvector hnsw AM not found")));

    Relation    opcrel = table_open(OperatorClassRelationId, AccessShareLock);
    SysScanDesc sc     = systable_beginscan(opcrel, InvalidOid, false, NULL, 0, NULL);
    HeapTuple   tup;
    Oid         result = InvalidOid;
    while (HeapTupleIsValid(tup = systable_getnext(sc))) {
        Form_pg_opclass opc = (Form_pg_opclass) GETSTRUCT(tup);
        if (opc->opcmethod == hnsw_amoid &&
            strcmp(NameStr(opc->opcname), opcname) == 0) {
            result = opc->oid;
            break;
        }
    }
    systable_endscan(sc);
    table_close(opcrel, AccessShareLock);

    if (!OidIsValid(result))
        ereport(ERROR,
                (errmsg("pg_cuvs: HNSW opclass '%s' not found; install pgvector",
                        opcname)));
    return result;
}

/* ---- detect CAGRA metric from its opclass name ---- */
static uint32_t
cagra_index_metric(Oid cagra_oid)
{
    HeapTuple idxtup = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(cagra_oid));
    if (!HeapTupleIsValid(idxtup)) return CUVS_METRIC_L2;
    bool isnull = false;
    Datum d   = SysCacheGetAttr(INDEXRELID, idxtup, Anum_pg_index_indclass, &isnull);
    oidvector *ov = (oidvector *) DatumGetPointer(d);
    Oid cagra_opc = ov->values[0];
    ReleaseSysCache(idxtup);

    HeapTuple opctup = SearchSysCache1(CLAOID, ObjectIdGetDatum(cagra_opc));
    if (!HeapTupleIsValid(opctup)) return CUVS_METRIC_L2;
    const char *nm = NameStr(((Form_pg_opclass) GETSTRUCT(opctup))->opcname);
    uint32_t metric = CUVS_METRIC_L2;
    if (strstr(nm, "cosine"))   metric = CUVS_METRIC_COSINE;
    else if (strstr(nm, "_ip")) metric = CUVS_METRIC_IP;
    ReleaseSysCache(opctup);
    return metric;
}

/* ---- create empty HNSW on parent table, no CPU build ---- */
static Oid
create_empty_hnsw(Relation heap_rel, Relation cagra_rel)
{
    Oid      cagra_oid    = RelationGetRelid(cagra_rel);
    uint32_t metric       = cagra_index_metric(cagra_oid);
    Oid      hnsw_opclass = find_hnsw_opclass_oid(metric);
    Form_pg_attribute att = TupleDescAttr(RelationGetDescr(cagra_rel), 0);
    char  *col_name  = pstrdup(NameStr(att->attname));
    Oid    collation = cagra_rel->rd_indcollation[0];
    int16  coloption = 0;

    IndexInfo *iinfo = BuildIndexInfo(cagra_rel);

    /* Include a sequence so multiple calls with the same CAGRA produce unique names. */
    static int hnsw_build_seq = 0;
    char *idx_name = psprintf("pg_cuvs_hnsw_%u_%d", cagra_oid,
                               __atomic_fetch_add(&hnsw_build_seq, 1, __ATOMIC_RELAXED));

    /* INDEX_CREATE_SKIP_BUILD: catalog entries created, ambuild() skipped.
     * pgvector CPU build (285s for 1M×1024) is never called. */
    Oid tablespace = heap_rel->rd_rel->reltablespace;
    if (!OidIsValid(tablespace))
        tablespace = MyDatabaseTableSpace;

    Oid hnsw_oid = index_create(
        heap_rel,
        idx_name,
        InvalidOid,           /* auto-assign OID */
        InvalidOid,           /* parentIndexRelid */
        InvalidOid,           /* parentConstraintId */
        InvalidRelFileNumber, /* auto relfilenode */
        iinfo,
        list_make1(makeString(col_name)),
        get_am_oid("hnsw", false),
        tablespace,
        &collation,           /* collationObjectId */
        &hnsw_opclass,        /* classObjectId */
#if PG_VERSION_NUM >= 170000
        NULL,                 /* opclassOptions */
#endif
        &coloption,           /* coloptions */
#if PG_VERSION_NUM >= 170000
        NULL,                 /* stattargets */
#endif
        (Datum) 0,            /* reloptions: defaults (m=16, ef=64) */
        INDEX_CREATE_SKIP_BUILD,  /* flags: skip pgvector CPU build */
        0,                    /* constr_flags */
        false,                /* allow_system_table_mods */
        true,                 /* is_internal */
        NULL);                /* constraintId */

    CommandCounterIncrement();
    return hnsw_oid;
}

#ifdef CUVS_PAGE_FORMAT
/*
 * A page-format source is exported from the daemon's graph of the published
 * head read here, with the heap TIDs of its slots [0, n_slots).
 *
 * The caller holds ShareLock on the heap (ShareUpdateExclusiveLock for a
 * concurrent build) and AccessShareLock on the source. VACUUM, the only
 * writer of slot TIDs, cannot run. Folding publishes only appended slots, and
 * without a pending position nothing can be folded. A concurrent build admits
 * new inserts, so a fold can publish a newer head; the slots of this head stay
 * fixed, but the daemon may then no longer hold its graph and the export fails
 * with "not resident". hnsw_page_source_recheck() confirms the slots after the
 * import.
 *
 * Dead slots are refused: an element without a heap TID is not a valid
 * pgvector element (see hnsw_read_tid_window). Pending positions are refused
 * as the legacy .delta is. Both checks precede any daemon request. A daemon
 * that restored the head's graph from an older checkpoint exports fewer rows
 * than the head has slots; hnsw_page_insert_rows() inserts the others.
 */
static const char *
hnsw_page_source_problem(Relation source, HnswPageSource *page, char **hint)
{
    CuvsCagraMeta meta;
    BlockNumber nblocks;
    uint64 tail, dead;
    uint64 *tids;

    /* VACUUM FULL and CLUSTER rebuild the indexes of the new heap one at a
     * time. A source not rebuilt yet still holds the old heap's TIDs. */
    if (ReindexIsProcessingIndex(RelationGetRelid(source)))
        return "does not match the current heap generation";
    nblocks = RelationGetNumberOfBlocks(source);
    if (cuvs_cagra_reindex_required(source) || !cuvs_cagra_read_meta(source, &meta))
        return "has an unreadable page-format metapage";
    if (meta.graph_nonce == 0 || meta.n_slots == 0)
    {
        *hint = pstrdup("A source needs a GPU graph: REINDEX the source CAGRA index once its table has at least two rows, or build the HNSW index from the heap.");
        return "has no GPU graph";
    }
    if (meta.n_slots > INT32_MAX)
        return "has more rows than an HNSW conversion supports";
    tids = palloc_extended((Size) meta.n_slots * sizeof(*tids), MCXT_ALLOC_HUGE);
    if (!cuvs_cagra_copy_slot_tids(source, &meta, nblocks, tids, &dead))
    {
        pfree(tids);
        return "has an unreadable TID page";
    }
    /* Page format has no compaction, so only a REINDEX removes these. */
    if (dead != 0)
    {
        pfree(tids);
        return "has rows removed by VACUUM";
    }
    if (!cuvs_cagra_read_tail(source, &meta, nblocks, &tail) || tail < meta.folded)
    {
        pfree(tids);
        return "has an unreadable pending list";
    }
    if (tail > meta.folded)
    {
        pfree(tids);
#ifdef CUVS_CAGRA_FOLD_ENABLED
        *hint = psprintf("Fold them by repeating SELECT pg_cuvs_compact(%s) until none remain, "
                         "REINDEX the source CAGRA index, or build the HNSW index from the heap.",
                         quote_literal_cstr(quote_qualified_identifier(
                             get_namespace_name(RelationGetNamespace(source)),
                             RelationGetRelationName(source))));
#endif
        return "has pending inserts";
    }

    page->active = true;
    page->head = (CuvsPageSearchRequest) {
        .length = sizeof(page->head),
        .system_identifier = GetSystemIdentifier(),
        .index_nonce = meta.index_nonce,
        .base_nonce = meta.base_nonce,
        .graph_nonce = meta.graph_nonce,
        .n_slots = meta.n_slots,
        .folded = meta.folded,
        .tail = tail,
    };
    page->dim = meta.dim;
    page->metric = meta.metric;
    page->delete_generation = meta.delete_generation;
    page->tids = tids;
    return NULL;
}
#endif

/*
 * Insert the source slots that the exported graph does not hold, and return
 * how many were inserted.
 *
 * A daemon that restored the source's graph from a checkpoint older than the
 * published head exports its graph rows, slots [0, exported). It holds slots
 * [exported, n_slots), folded after that checkpoint, as proxy vectors outside
 * the graph. These slots enter the target through pgvector's insert, as rows
 * inserted after a conversion do, with the target's own key over the heap row.
 *
 * A slot's TID is the root of a HOT chain whose members share the indexed
 * value. As an index build does, insert every row that some transaction can
 * still see, deleted or not yet committed ones included, and skip a row that
 * no transaction can see any longer: its TOAST chunks may be gone already.
 * The caller's lock on the heap keeps VACUUM from removing these TIDs. The
 * insert goes through the access method as an index build writes its own
 * pages: REINDEX marks the target as being rebuilt, and index_insert() would
 * refuse it.
 */
static size_t
hnsw_page_insert_rows(Relation heap, Relation target, IndexInfo *info,
                      const HnswPageSource *page, size_t exported, Relation source)
{
    size_t inserted = 0;
#ifdef CUVS_PAGE_FORMAT
    Datum values[INDEX_MAX_KEYS];
    bool isnull[INDEX_MAX_KEYS];
    BlockNumber heap_blocks;
    IndexFetchTableData *fetch;
    TupleTableSlot *slot;
    EState *estate;
    ExprContext *econtext;
    Oid saved_user;
    int saved_sec, nest_level;
    size_t dead = 0;
    Snapshot fetch_snap;
    ExprState *predicate = NULL;
    SnapshotData visible_to_any = {0};

    if (!page->active || exported >= page->head.n_slots)
        return 0;
    /* As index_build does, evaluate the key as the table owner. */
    GetUserIdAndSecContext(&saved_user, &saved_sec);
    SetUserIdAndSecContext(heap->rd_rel->relowner, saved_sec | SECURITY_RESTRICTED_OPERATION);
    nest_level = NewGUCNestLevel();
#if PG_VERSION_NUM >= 170000
    RestrictSearchPath();
#endif
    if (info->ii_Concurrent)
        fetch_snap = GetActiveSnapshot();
    else
    {
        InitNonVacuumableSnapshot(visible_to_any, GlobalVisTestFor(heap));
        fetch_snap = &visible_to_any;
    }
    estate = CreateExecutorState();
    econtext = GetPerTupleExprContext(estate);
    slot = table_slot_create(heap, NULL);
    econtext->ecxt_scantuple = slot;
    if (info->ii_Concurrent)
        predicate = ExecPrepareQual(info->ii_Predicate, estate);
    fetch = cuvs_pg_table_index_fetch_begin(heap);
    heap_blocks = RelationGetNumberOfBlocks(heap);
    for (uint64 i = exported; i < page->head.n_slots; ++i)
    {
        ItemPointerData root, member;
        uint32_t block;
        uint16_t offset;
        bool call_again = false;

        CHECK_FOR_INTERRUPTS();
        cuvs_tid_decode(page->tids[i], &block, &offset);
        if (block >= heap_blocks || offset == InvalidOffsetNumber || offset > MaxHeapTuplesPerPage)
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_CORRUPTED),
                     errmsg("pg_cuvs: source CAGRA index \"%s\" has slot %llu outside its table",
                            RelationGetRelationName(source), (unsigned long long) i)));
        ItemPointerSet(&root, block, offset);
        member = root;
        table_index_fetch_reset(fetch);
        if (!table_index_fetch_tuple(fetch, &member, fetch_snap, slot, &call_again, NULL))
        {
            ++dead;
            continue;
        }
        ResetExprContext(econtext);
        if (predicate != NULL && !ExecQual(predicate, econtext))
        {
            ++dead;
            continue;
        }
        FormIndexDatum(info, slot, estate, values, isnull);
        if (isnull[0])
            continue;
        /* index_insert() refuses an index that REINDEX is building. */
        (void) target->rd_indam->aminsert(target, values, isnull, &root, heap, UNIQUE_CHECK_NO,
                                          false, info);
        ++inserted;
    }
    table_index_fetch_end(fetch);
    ExecDropSingleTupleTableSlot(slot);
    FreeExecutorState(estate);
    /* The prepared expressions lived in the freed executor state. */
    info->ii_ExpressionsState = NIL;
    info->ii_PredicateState = NULL;
#if PG_VERSION_NUM >= 170000
    if (target->rd_indam->aminsertcleanup)
        target->rd_indam->aminsertcleanup(target, info);
#endif
    AtEOXact_GUC(false, nest_level);
    SetUserIdAndSecContext(saved_user, saved_sec);
    ereport(NOTICE,
            (errmsg("pg_cuvs: inserted %zu rows from the heap after the %zu graph rows of source CAGRA index \"%s\"",
                    inserted, exported, RelationGetRelationName(source)),
             dead == 0 ?
             errdetail("pg_cuvs_server restored that graph from a checkpoint older than the index.") :
             errdetail("pg_cuvs_server restored that graph from a checkpoint older than the index. "
                       "%zu slots point to rows that no transaction can see any longer.", dead)));
#else
    (void) heap;
    (void) target;
    (void) info;
    (void) page;
    (void) exported;
    (void) source;
#endif
    return inserted;
}

/* The exported head is still the published prefix of the source: same
 * incarnation and base, no VACUUM since the check, at least as many slots. */
static void
hnsw_page_source_recheck(Relation source, const HnswPageSource *page)
{
#ifdef CUVS_PAGE_FORMAT
    CuvsCagraMeta meta;

    if (!page->active)
        return;
    if (!cuvs_cagra_read_meta(source, &meta) ||
        meta.index_nonce != page->head.index_nonce || meta.base_nonce != page->head.base_nonce ||
        meta.n_slots < page->head.n_slots || meta.delete_generation != page->delete_generation)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_cuvs: source CAGRA index \"%s\" changed during the conversion",
                        RelationGetRelationName(source)),
                 errhint("Retry the conversion.")));
#endif
}

static void
hnsw_page_source_free(HnswPageSource *page)
{
    if (page->tids != NULL)
        pfree(page->tids);
    page->tids = NULL;
}

/* A pending file with a valid empty header contains no work. Treat missing
 * files as empty, but refuse files whose emptiness cannot be established. */
static bool
hnsw_pending_file_empty(const char *stem,
                        const char *suffix)
{
    char path[MAXPGPATH];
    struct stat st;
    FILE *file;
    bool empty = false;

    if (snprintf(path, sizeof(path), "%s.%s", stem, suffix) >= sizeof(path))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                        errmsg("pg_cuvs: CAGRA source path is too long")));
    file = AllocateFile(path, PG_BINARY_R);
    if (file == NULL && errno == ENOENT)
        return true;
    if (file != NULL)
    {
        if (fstat(fileno(file), &st) == 0 && S_ISREG(st.st_mode))
        {
            if (strcmp(suffix, "delta") == 0)
            {
                CuvsDeltaHeader header;
                empty = st.st_size == sizeof(header) &&
                    cuvs_delta_read_header(file, &header) == 0 &&
                    cuvs_delta_validate(&header, 0) == 0;
            }
            else
            {
                CuvsTombstoneHeader header;
                empty = st.st_size == sizeof(header) &&
                    cuvs_tombstone_read_header(file, &header) == 0 &&
                    cuvs_tombstone_validate(&header, 0) == 0;
            }
        }
        FreeFile(file);
    }
    return empty;
}

/* A non-NULL hint replaces the default REINDEX hint. A usable page-format
 * source fills page. */
static const char *
hnsw_cagra_source_problem(Relation source, Relation heap, HnswPageSource *page, char **hint)
{
    char stem[MAXPGPATH];
    char path[MAXPGPATH];
    struct stat st;
    FILE *file;
    uint32 heap_rfn, table_oid;
    bool same_heap;

    memset(page, 0, sizeof(*page));
    *hint = NULL;
#ifndef CUVS_PAGE_FORMAT
    cuvs_cagra_require_legacy(source);
#endif
    if (!source->rd_index->indisvalid || !source->rd_index->indislive)
        return "is not valid";
#ifdef CUVS_PAGE_FORMAT
    if (cuvs_cagra_has_pages(source))
        return hnsw_page_source_problem(source, page, hint);
#endif

    if ((size_t) snprintf(stem, sizeof(stem), "%s/%u_%u",
                          cuvs_resolve_index_dir_rel(source), MyDatabaseId,
                          RelationGetRelid(source)) > sizeof(path) - sizeof(".relfilenode"))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                        errmsg("pg_cuvs: CAGRA source path is too long")));
    snprintf(path, sizeof(path), "%s.stale", stem);
    if (stat(path, &st) == 0)
        return "is stale";
    if (errno != ENOENT)
        return "has an unreadable stale marker";

    /* The sidecar describes the heap whose TIDs were exported by CAGRA.
     * VACUUM FULL and CLUSTER can rebuild the HNSW target before CAGRA. */
    snprintf(path, sizeof(path), "%s.relfilenode", stem);
    file = AllocateFile(path, PG_BINARY_R);
    same_heap = file != NULL &&
        fscanf(file, "%u %u", &heap_rfn, &table_oid) == 2 &&
        table_oid == RelationGetRelid(heap) && heap_rfn == heap->rd_rel->relfilenode;
    if (file != NULL)
        FreeFile(file);
    if (!same_heap)
        return "does not match the current heap generation";
    /* the build must also be the one made for the source index as the catalog has it now (not a rolled-back
     * or emptied one, which names other rows): its build record names the index's current relfilenode. */
    if (!cuvs_build_current_strict_oid(RelationGetRelid(source)))
        return "has no GPU build for its current contents";
    if (cuvs_index_sharded_oid(RelationGetRelid(source)))
        return "is sharded (one graph per shard)";

    if (!hnsw_pending_file_empty(stem, "delta"))
        return "has pending inserts or an unreadable delta file";
    if (!hnsw_pending_file_empty(stem, "tombstone"))
        return "has pending deletes or an unreadable tombstone file";
    return NULL;
}

static void
hnsw_report_source_problem(Relation source, const char *problem, const char *hint)
{
    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             errmsg("pg_cuvs: source CAGRA index \"%s\" %s",
                    RelationGetRelationName(source), problem),
             errhint("%s", hint != NULL ? hint :
                     "REINDEX the source CAGRA index before converting it, or build the HNSW index from the heap.")));
}

static bool
hnsw_file_source_available(Relation source)
{
    const char *dir = cuvs_resolve_index_dir_rel(source);
    char graph_path[MAXPGPATH];
    char tids_path[MAXPGPATH];
    FILE *graph;
    FILE *tids;
    bool available;

    if ((size_t) snprintf(graph_path, sizeof(graph_path), "%s/%u_%u.hnsw",
                          dir, MyDatabaseId, RelationGetRelid(source)) >= sizeof(graph_path) ||
        (size_t) snprintf(tids_path, sizeof(tids_path), "%s/%u_%u.tids",
                          dir, MyDatabaseId, RelationGetRelid(source)) >= sizeof(tids_path))
        return false;
    graph = AllocateFile(graph_path, PG_BINARY_R);
    tids = AllocateFile(tids_path, PG_BINARY_R);
    available = graph != NULL && tids != NULL &&
                hnsw_source_binding_matches(graph_path, graph, tids);
    if (graph != NULL)
        FreeFile(graph);
    if (tids != NULL)
        FreeFile(tids);
    return available;
}

/* The existing vector -> halfvec import applies the pgvector cast in the
 * page writer. Keep that conversion when it wraps exactly the source key. */
static bool
hnsw_source_key_matches(Relation source, Relation target)
{
    AttrNumber src_attno = source->rd_index->indkey.values[0];
    AttrNumber dst_attno = target->rd_index->indkey.values[0];
    List *src_exprs = RelationGetIndexExpressions(source);
    List *dst_exprs = RelationGetIndexExpressions(target);
    Form_pg_attribute src = TupleDescAttr(RelationGetDescr(source), 0);
    Form_pg_attribute dst = TupleDescAttr(RelationGetDescr(target), 0);
    FuncExpr *cast;
    HeapTuple cast_tuple;
    Oid cast_function;
    Node *source_key;

    if (src_attno == dst_attno && equal(src_exprs, dst_exprs))
        return true;
    if (dst_attno != 0 || list_length(dst_exprs) != 1 ||
        !IsA(linitial(dst_exprs), FuncExpr) ||
        bytes_per_dim_for_typid(dst->atttypid) != 2 ||
        src->atttypmod != dst->atttypmod)
        return false;

    cast = linitial_node(FuncExpr, dst_exprs);
    cast_tuple = SearchSysCache2(CASTSOURCETARGET,
                                ObjectIdGetDatum(src->atttypid),
                                ObjectIdGetDatum(dst->atttypid));
    if (!HeapTupleIsValid(cast_tuple))
        return false;
    cast_function = ((Form_pg_cast) GETSTRUCT(cast_tuple))->castfunc;
    ReleaseSysCache(cast_tuple);
    if (cast->funcid != cast_function || cast->args == NIL)
        return false;

    source_key = src_attno != 0
        ? (Node *) makeVar(1, src_attno, src->atttypid, src->atttypmod,
                          src->attcollation, 0)
        : linitial(src_exprs);
    return equal(source_key, linitial(cast->args));
}

PG_FUNCTION_INFO_V1(pg_cuvs_build_hnsw);
Datum
pg_cuvs_build_hnsw(PG_FUNCTION_ARGS)
{
    Oid         cagra_oid = PG_GETARG_OID(0);
    const char *mode = (PG_NARGS() >= 2 && !PG_ARGISNULL(1)) ?
                       text_to_cstring(PG_GETARG_TEXT_PP(1)) : "nsw";
    Oid heap_oid = IndexGetRelation(cagra_oid, false);
    Relation heap_rel;
    Relation cagra_rel;
    int graph_degree;
    int dim;
    Oid hnsw_oid;

    /* Phase 3K (ADR-038): the function form is deprecated in favor of the
     * CREATE INDEX ... USING pg_cuvs_hnsw DDL, which integrates with the
     * catalog, DROP INDEX/REINDEX, and pg_dump. Kept working for back-compat. */
    ereport(NOTICE,
            (errmsg("pg_cuvs_build_hnsw() is deprecated; prefer "
                    "CREATE INDEX ... USING pg_cuvs_hnsw (col opclass) "
                    "WITH (source = '<cagra index>', mode = '<mode>')"),
             errhint("The DDL form integrates with pg_indexes, DROP INDEX, "
                     "REINDEX, and pg_dump.")));

    /* #162: dim-ceiling pre-check, before any GPU work. This deprecated
     * function form only ever creates a vector (fp32) target — see
     * find_hnsw_opclass_oid()/create_empty_hnsw() below, which hardcode
     * vector_*_ops opclasses — so bytes_per_dim is always 4 here; a halfvec
     * target requires the CREATE INDEX ... USING pg_cuvs_hnsw DDL form
     * instead (cuvs_hnsw_ambuild(), which carries its own pre-check).
     *
     * Validate cagra_oid IS a cagra index before reading its reloptions as
     * CuvsCagraOptions: this runs before create_empty_hnsw()'s own AM check
     * further down, and cuvs_cagra_reloption_graph_degree() blindly casts
     * rd_options to CuvsCagraOptions, so a non-cagra argument here would
     * read that AM's option struct at CuvsCagraOptions's field offsets
     * instead of failing with a clear "not a cagra index" error. */
    if (!object_ownercheck(RelationRelationId, heap_oid, GetUserId()))
        aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_TABLE, get_rel_name(heap_oid));
    heap_rel = table_open(heap_oid, ShareLock);
    cagra_rel = index_open(cagra_oid, AccessShareLock);
    if (cagra_rel->rd_rel->relam != get_am_oid("cagra", false))
    {
        Oid ivfpq_am = get_am_oid("ivfpq", true);
        if (OidIsValid(ivfpq_am) && cagra_rel->rd_rel->relam == ivfpq_am)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("pg_cuvs_build_hnsw: \"%s\" is an IVF-PQ index, not a cagra index",
                            get_rel_name(cagra_oid)),
                     errdetail("pg_cuvs_build_hnsw converts a single-GPU CAGRA graph; an IVF-PQ index has no CAGRA graph to export."),
                     errhint("Build a CAGRA index first: CREATE INDEX ... USING cagra (col opclass).")));
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("pg_cuvs_build_hnsw: \"%s\" is not a cagra index",
                        get_rel_name(cagra_oid)),
                 errhint("Build a CAGRA index first: CREATE INDEX ... USING cagra (col opclass).")));
    }
    cuvs_require_maintained_index(cagra_rel, true, "pg_cuvs_build_hnsw");
    HnswPageSource page;
    char *hint;
    const char *problem;

    hnsw_refuse_sharded_source(RelationGetRelid(cagra_rel));   /* 0A000 with its own hint, before the generic 55000 */
    problem = hnsw_cagra_source_problem(cagra_rel, heap_rel, &page, &hint);
    if (problem != NULL)
        hnsw_report_source_problem(cagra_rel, problem, hint);
    dim = (int) TupleDescAttr(RelationGetDescr(cagra_rel), 0)->atttypmod;
    graph_degree = cuvs_cagra_reloption_graph_degree(cagra_rel);
    check_hnsw_page_fit(dim, 4, Min(graph_degree, 64) / 2, 5);

    /* Create empty HNSW on parent table — INDEX_CREATE_SKIP_BUILD, no CPU build */
    hnsw_oid = create_empty_hnsw(heap_rel, cagra_rel);

    /* Dispatch to internal C helpers — no SQL/SPI overhead.
     *
     * RECOMMENDED modes:
     *   'nsw'     — level 0 from the CAGRA graph, upper layers built by the daemon
     *               (the same as 'hnsw' now). The 117s / 2.4x of the old level-0-only
     *               conversion (Cohere 1M×1024) are not measured again.
     *   'hnswlib' — from_cagra() hierarchy via /dev/shm (no disk I/O). 139s, 2.0x.
     *               Slight recall advantage at ef<20.
     *
     * HIDDEN modes (kept for research, not recommended):
     *   'hnsw'         — direct hierarchy with heuristic neighbor selection.
     *                    Currently 144s with no quality gain over 'nsw'.
     *                    Retained pending future improvement of level assignment.
     *   'hnswlib_file' — on-disk .hnsw sidecar; superceded by 'hnswlib' (shm).
     */
    HnswSourceTidResult tid_result;

    Relation target = index_open(hnsw_oid, AccessExclusiveLock);
    size_t exported = 0;

    (void) hnsw_fill_source(cagra_oid, target, NULL, mode, 0, 0, &tid_result,
                            &exported, page.active ? &page : NULL);

    if (tid_result == HNSW_SOURCE_TIDS_UNIQUE && page.active && exported < page.head.n_slots)
    {
        (void) hnsw_page_insert_rows(heap_rel, target, BuildIndexInfo(target), &page, exported,
                                     cagra_rel);
    }
    hnsw_page_source_recheck(cagra_rel, &page);
    hnsw_page_source_free(&page);
    if (tid_result == HNSW_SOURCE_FILE_ABSENT)
        hnsw_reject_missing_file_binding();
    if (tid_result == HNSW_SOURCE_TIDS_CONFLICTING)
        hnsw_reject_conflicting_source_tids();
    if (tid_result == HNSW_SOURCE_TIDS_REDUNDANT)
    {
        IndexInfo *index_info = BuildIndexInfo(target);

        /* Let PostgreSQL run expressions and predicates as the heap owner,
         * with security-restricted operations and command-local GUCs. */
#if PG_VERSION_NUM >= 190000
        index_build(heap_rel, target, index_info, false, false, true);
#else
        index_build(heap_rel, target, index_info, false, false);
#endif
        ereport(NOTICE,
                (errmsg("pg_cuvs_hnsw: rebuilt from the heap because the source has redundant entries")));
    }

    index_close(target, AccessExclusiveLock);

    /* the same tail as a build by CREATE INDEX: certify the new index (it started LOST, uncertified) */
    {
        Relation hnsw_idx = index_open(hnsw_oid, ShareUpdateExclusiveLock);

        if (hnsw_cover_enabled(hnsw_idx))
        {
            Relation hnsw_heap = table_open(IndexGetRelation(hnsw_oid, false), ShareUpdateExclusiveLock);

            cuvs_cover_certify_after_build(hnsw_heap, hnsw_idx);
            table_close(hnsw_heap, NoLock);
        }
        index_close(hnsw_idx, NoLock);
    }
    index_close(cagra_rel, AccessShareLock);
    /* As in a regular CREATE INDEX, block table writes through commit of the
     * populated, ready index. The source probe and the import use one lock. */
    table_close(heap_rel, NoLock);
    PG_RETURN_OID(hnsw_oid);
}

/* ================================================================
 * Phase 3K — pg_cuvs_hnsw access method (ADR-038).
 *
 * Exposes the pg_cuvs_build_hnsw() conversion as standard DDL:
 *
 *   CREATE INDEX my_idx ON items USING pg_cuvs_hnsw (embedding vector_l2_ops)
 *     WITH (source = 'my_cagra', mode = 'nsw');
 *
 * ambuild() writes pgvector-HNSW page format into the index's OWN relation
 * (reusing fill_hnsw_from_cagra_ipc / fill_hnsw_from_hnswlib). The read path
 * (scan/cost/insert/bulkdelete/vacuum) delegates to pgvector's hnsw AM. The
 * wrapper supplies the build callbacks and reloption parser. A single catalog
 * index results, so pg_indexes / DROP INDEX / REINDEX / pg_dump behave naturally.
 * ================================================================ */

/* WITH() storage. The m / ef_construction prefix mirrors pgvector's HnswOptions
 * so that any delegated pgvector code inspecting rd_options sees a compatible
 * layout; source / mode are pg_cuvs extensions. */
typedef struct CuvsHnswOptions
{
    int32 vl_len_;          /* varlena header — do not access directly */
    int   m;                /* pgvector HnswOptions-compatible */
    int   ef_construction;  /* pgvector HnswOptions-compatible */
    int   source_offset;    /* relopt string offset: source CAGRA index name */
    int   mode_offset;      /* relopt string offset: conversion mode */
    int   build_algo_offset; /* HNSW policy only */
} CuvsHnswOptions;

static relopt_kind cuvs_hnsw_relopt_kind;

/* Restrict mode to the four conversion strategies fill_* understand. */
static void
cuvs_hnsw_validate_mode(const char *value)
{
    if (value == NULL || value[0] == '\0')
        return;  /* empty -> default applied in ambuild */
    if (strcmp(value, "nsw") != 0 && strcmp(value, "hnsw") != 0 &&
        strcmp(value, "hnswlib") != 0 && strcmp(value, "hnswlib_file") != 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_cuvs_hnsw: invalid mode \"%s\"", value),
                 errhint("Valid modes: nsw (default), hnsw, hnswlib, hnswlib_file.")));
}

static void
cuvs_hnsw_validate_build_algo(const char *value)
{
    if (cuvs_hnsw_algo_supported(cuvs_hnsw_algo_from_name(value))) return;
    ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
        errmsg("pg_cuvs_hnsw: invalid build_algo \"%s\"", value),
        errhint("Valid supported values: auto, ivf_pq, nn_descent, ace.")));
}

/* One-time relopt registration; called from _PG_init. */
void
cuvs_hnsw_init_reloptions(void)
{
    cuvs_hnsw_relopt_kind = add_reloption_kind();
    add_string_reloption(cuvs_hnsw_relopt_kind, "source",
                         "Source CAGRA index whose graph is converted to HNSW",
                         "", NULL, AccessExclusiveLock);
    add_string_reloption(cuvs_hnsw_relopt_kind, "mode",
                         "Conversion mode: nsw (default), hnsw, hnswlib, hnswlib_file",
                         "nsw", cuvs_hnsw_validate_mode, AccessExclusiveLock);
    add_string_reloption(cuvs_hnsw_relopt_kind, "build_algo",
                         "HNSW route: auto=tiny/resident IVF-PQ, explicit ivf_pq, nn_descent or ace; estimates are not memory upper bounds",
                         "auto", cuvs_hnsw_validate_build_algo, AccessExclusiveLock);
    add_int_reloption(cuvs_hnsw_relopt_kind, "m",
                      "HNSW M for heap builds; source builds use the converted graph's M and warn about a differing explicit m",
                      CUVS_HNSW_DEFAULT_M, 2, 100, AccessExclusiveLock);
    add_int_reloption(cuvs_hnsw_relopt_kind, "ef_construction",
                      "Construction effort: default 64 preserves route defaults; changes intermediate degree / ACE effort",
                      64, 4, 1000, AccessExclusiveLock);
}

static bytea *
cuvs_hnsw_amoptions(Datum reloptions, bool validate)
{
    static const relopt_parse_elt tab[] = {
        {"m",               RELOPT_TYPE_INT,    offsetof(CuvsHnswOptions, m)},
        {"ef_construction", RELOPT_TYPE_INT,    offsetof(CuvsHnswOptions, ef_construction)},
        {"source",          RELOPT_TYPE_STRING, offsetof(CuvsHnswOptions, source_offset)},
        {"mode",            RELOPT_TYPE_STRING, offsetof(CuvsHnswOptions, mode_offset)},
        {"build_algo",      RELOPT_TYPE_STRING, offsetof(CuvsHnswOptions, build_algo_offset)},
    };
    return (bytea *) build_reloptions(reloptions, validate,
                                      cuvs_hnsw_relopt_kind,
                                      sizeof(CuvsHnswOptions),
                                      tab, lengthof(tab));
}

/* A concurrent build writes the pages of an index that is not ready yet without a lock that keeps readers out (its
 * writers' RowExclusiveLock must not wait), so a function that reads those pages refuses the index until it is ready;
 * a failed concurrent build leaves such an index behind too. */
static void
hnsw_require_ready_index(Relation rel, const char *fn)
{
    if (!rel->rd_index->indisready)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("%s: index \"%s\" is not ready: a concurrent build is writing it, or one failed",
                        fn, RelationGetRelationName(rel)),
                 errhint("Wait for CREATE INDEX CONCURRENTLY to finish, or DROP INDEX the invalid index and build it again.")));
}

/* Read the build-time receipt, never infer history from today's GUCs. The
 * pgvector-compatible prefix stays unchanged, including for INSERT/VACUUM. */
PG_FUNCTION_INFO_V1(pg_cuvs_hnsw_build_info);
Datum
pg_cuvs_hnsw_build_info(PG_FUNCTION_ARGS)
{
    Oid oid = PG_GETARG_OID(0);
    Relation rel = index_open(oid, AccessShareLock);
    CuvsHnswPolicy policy = {0};
    CuvsHnswPolicyReadStatus policy_status = CUVS_HNSW_POLICY_NOT_RECORDED;
    CuvsHnswAceReadback ace = {0};
    CuvsHnswNnReadback nn = {0};
    CuvsHnswPolicyReadStatus ace_status = CUVS_HNSW_POLICY_NOT_RECORDED;
    StringInfoData json;
    CuvsConnectivity connectivity = {0};
    uint16_t meta_m = 0;
    Oid heap;
    if (rel->rd_rel->relam != get_am_oid("pg_cuvs_hnsw", true))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
            errmsg("pg_cuvs_hnsw_build_info requires a pg_cuvs_hnsw index")));
    hnsw_require_ready_index(rel, "pg_cuvs_hnsw_build_info");
    heap = IndexGetRelation(oid, false);
    if (pg_class_aclcheck(heap, GetUserId(), ACL_SELECT) != ACLCHECK_OK)
        aclcheck_error(ACLCHECK_NO_PRIV, OBJECT_TABLE, get_rel_name(heap));
    if (RelationGetNumberOfBlocks(rel) > 0)
    {
        Buffer buffer = ReadBuffer(rel, 0);
        Page page;
        LockBuffer(buffer, BUFFER_LOCK_SHARE);
        page = BufferGetPage(buffer);
        policy_status = hnsw_read_disk_policy(page, &policy);
        if (policy_status == CUVS_HNSW_POLICY_RECORDED)
            meta_m = ((const PgvHnswMeta *)PageGetContents(page))->m;
        if (policy_status == CUVS_HNSW_POLICY_RECORDED && policy.route == CUVS_HNSW_ROUTE_ACE)
            ace_status = hnsw_read_disk_ace(page, &policy, &ace);
        if (policy_status == CUVS_HNSW_POLICY_RECORDED && policy.route == CUVS_HNSW_ROUTE_NN_DESCENT)
            memcpy(&nn, (const char *)PageGetContents(page) + sizeof(PgvHnswMeta) + sizeof(policy), sizeof(nn));
        connectivity=hnsw_read_connectivity(page);
        UnlockReleaseBuffer(buffer);
    }
    index_close(rel, AccessShareLock);
    if (policy_status == CUVS_HNSW_POLICY_UNSUPPORTED)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
            errmsg("pg_cuvs: unsupported stored HNSW policy receipt version"),
            errhint("Use an extension version supporting this receipt; do not rewrite historical metadata.")));
    if (policy_status == CUVS_HNSW_POLICY_CORRUPT)
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED),
            errmsg("pg_cuvs: invalid stored HNSW policy receipt")));
    if (policy_status == CUVS_HNSW_POLICY_NOT_RECORDED)
    {
        initStringInfo(&json);
        appendStringInfoString(&json,"{\"status\":\"not_recorded\",\"reason\":\"native build policy not recorded\"");
        hnsw_append_connectivity(&json,&connectivity);
        appendStringInfoChar(&json,'}');
        PG_RETURN_DATUM(DirectFunctionCall1(jsonb_in,CStringGetDatum(json.data)));
    }
    if (ace_status == CUVS_HNSW_POLICY_UNSUPPORTED)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
            errmsg("pg_cuvs: unsupported stored ACE partition-builder readback version")));
    if (ace_status == CUVS_HNSW_POLICY_CORRUPT)
        ereport(ERROR, (errcode(ERRCODE_INDEX_CORRUPTED),
            errmsg("pg_cuvs: invalid stored ACE partition-builder readback")));
    initStringInfo(&json);
    appendStringInfo(&json,
        "{\"status\":\"recorded\",\"policy_version\":%u,\"route\":\"%s\","
        "\"rows\":%llu,\"dimensions\":%u,\"metric\":%u,"
        "\"requested_algo\":\"%s\",\"requested_ef_construction\":%u,"
        "\"graph_degree\":%u,\"intermediate_degree\":%u,\"hierarchy\":%u,"
        "\"hierarchy_ef_construction\":%u,\"ace_ef_construction\":%u,"
        "\"ace_partitions\":%u,\"ace_partitions_origin\":\"%s\",\"internal_builder\":\"%s\","
        "\"n_lists\":%u,\"pq_dim\":%u,\"pq_bits\":%u,\"n_probes\":%u,\"query_batch\":%u,"
        "\"resident_training_requested\":%llu,\"resident_training_actual\":%llu,"
        "\"resident_host_estimate_bytes\":%llu,\"resident_gpu_estimate_bytes\":%llu,"
        "\"host_budget_bytes\":%llu,\"gpu_budget_bytes\":%llu,"
        "\"sdk_host_budget_bytes\":%llu,\"sdk_gpu_budget_bytes\":%llu,"
        "\"auto_overflow\":%s,\"route_decided\":\"%s\","
        "\"ivfpq_distance_dtype\":\"%s\",\"graph_fallback\":%s,"
        "\"guard\":\"selected_route_returned\",\"memory_upper_bound_guaranteed\":false",
        policy.version, cuvs_hnsw_route_name(policy.route),
        (unsigned long long)policy.n_rows, policy.dim, policy.metric,
        cuvs_hnsw_algo_name(policy.requested_algo), policy.requested_ef,
        policy.degree, policy.intermediate, policy.hierarchy,
        policy.hierarchy_ef, policy.ace_ef, policy.partitions,
        cuvs_hnsw_ace_partitions_origin(&policy),
        policy.internal_builder == 1 ? "exact" : policy.internal_builder == 2 ? "ivf_pq" : "nn_descent",
        policy.n_lists, policy.pq_dim, policy.pq_bits, policy.n_probes, policy.query_batch,
        (unsigned long long)policy.training_requested, (unsigned long long)policy.training_actual,
        (unsigned long long)policy.host_estimate, (unsigned long long)policy.gpu_estimate,
        (unsigned long long)policy.host_budget, (unsigned long long)policy.gpu_budget,
        (unsigned long long)policy.sdk_host_budget, (unsigned long long)policy.sdk_gpu_budget,
        (policy.route_flags & CUVS_HNSW_ROUTE_FLAG_AUTO_OVERFLOW) ? "true" : "false",
        cuvs_hnsw_route_decided_name(policy.route_flags),
        policy.route != CUVS_HNSW_ROUTE_IVF_PQ ? "not_applicable"
            : (policy.route_flags & CUVS_HNSW_ROUTE_FLAG_IVFPQ_FP32) ? "fp32" : "fp16",
        (policy.route_flags & CUVS_HNSW_ROUTE_FLAG_GRAPH_FALLBACK) ? "true" : "false");
    if (policy.degree < 2u * meta_m)
        appendStringInfoString(&json, ",\"graph_degree_limited_by\":\"input_rows\"");
    /* ace_ef_construction above is A; the SDK consumes q = A / 16 (cuvs_hnsw_policy.h). */
    if (policy.route != CUVS_HNSW_ROUTE_ACE)
        appendStringInfoString(&json, ",\"ace_readback\":\"not_applicable\"");
    else if (ace_status != CUVS_HNSW_POLICY_RECORDED)
        appendStringInfoString(&json, ",\"ace_readback\":\"not_recorded\"");
    else
    {
        appendStringInfo(&json,
            ",\"ace_readback\":\"recorded\",\"ace_build_quality_source\":\"%s\","
            "\"ace_build_quality\":%u,\"ace_local_intermediate_degree\":%u,",
            ace.quality_source == CUVS_HNSW_ACE_SOURCE_MANUAL ? "manual" : "auto",
            ace.quality, ace.local_intermediate);
        if (!cuvs_hnsw_ace_iterations_guaranteed(&policy, &ace))
            appendStringInfoString(&json, "\"ace_local_nn_descent_iterations\":\"not_guaranteed\"");
        else if (ace.local_iterations)
            appendStringInfo(&json, "\"ace_local_nn_descent_iterations\":%u", ace.local_iterations);
        else
            appendStringInfoString(&json, "\"ace_local_nn_descent_iterations\":\"varies_by_partition\"");
    }
    /* Before the NN branch: test_hnsw_nn_upper_receipt.py compiles the NN branch (up to the closing
     * brace) as a fixture without this helper. JSON key order carries no meaning. */
    hnsw_append_connectivity(&json, &connectivity);
    if (policy.route == CUVS_HNSW_ROUTE_NN_DESCENT)
        appendStringInfo(&json,
            ",\"nn_readback_version\":%u,\"nn_graph_degree\":%u,\"nn_internal_degree\":%u,"
            "\"nn_sdk_default_iterations\":%u,\"nn_configured_max_iterations\":%u,"
            "\"nn_actual_iterations\":null,\"nn_seed\":null,\"nn_distance_dtype\":\"%s\",\"nn_termination_threshold\":%.9g,"
            "\"nn_upper_builder\":\"%s\",\"nn_upper_dtype\":\"%s\","
            "\"nn_upper_dtype_configured\":%s",
            nn.version, nn.graph_degree, nn.internal_degree, nn.sdk_default_iterations, nn.max_iterations,
            nn.dtype == CUVS_HNSW_NN_DTYPE_FP32 ? "fp32" : "fp16", nn.termination_threshold,
            policy.hierarchy ? "configured_nn_descent_if_built" : "not_applicable",
            policy.hierarchy ? "per_level_not_recorded" : "not_applicable",
            policy.hierarchy ? "null" : "\"not_applicable\"");
    appendStringInfoChar(&json, '}');
    PG_RETURN_DATUM(DirectFunctionCall1(jsonb_in, CStringGetDatum(json.data)));
}

/* The parsed rd_options fills in defaults. Keep the catalog's distinction
 * between omission and an explicit default, including after ALTER or REINDEX. */
static bool
cuvs_hnsw_m_is_explicit(Oid index_oid)
{
    HeapTuple tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(index_oid));
    bool isnull;
    Datum options;
    List *defs;
    ListCell *cell;

    if (!HeapTupleIsValid(tuple))
        elog(ERROR, "cache lookup failed for relation %u", index_oid);
    options = SysCacheGetAttr(RELOID, tuple, Anum_pg_class_reloptions, &isnull);
    defs = isnull ? NIL : untransformRelOptions(options);
    ReleaseSysCache(tuple);

    foreach(cell, defs)
    {
        DefElem *def = lfirst_node(DefElem, cell);

        if (strcmp(def->defname, "m") == 0)
            return true;
    }
    return false;
}

/* ambuild: build a pgvector-HNSW index, served by pgvector (Phase 3K).
 *
 * Two modes (ADR-041):
 *   WITH (source = 'my_cagra')  reuse an existing CAGRA index (saves a build;
 *                               keeps the CAGRA for GPU search alongside).
 *   source omitted              build an EPHEMERAL CAGRA from the heap, convert
 *                               it into this index's pages, then drop it. One
 *                               self-contained DDL; REINDEX rebuilds from the
 *                               heap with no source dependency. The CAGRA is an
 *                               intermediate build artifact (like a .o), so it
 *                               is dropped — to keep a CAGRA, use source mode. */
/* pgvector uses the target's IndexInfo and reads its options from the
 * pgvector-compatible prefix of CuvsHnswOptions. A source index can store
 * a pair that pgvector would reject at build time, so raise ef locally.
 * A NULL heap skips the scan. A NULL IndexInfo selects the init fork. */
static IndexBuildResult *
hnsw_cpu_build(Relation heap, Relation index, IndexInfo *index_info,
               const char *reason)
{
#if PG_VERSION_NUM >= 190000
    const IndexAmRoutine *hnsw = GetIndexAmRoutineByAmId(get_am_oid("hnsw", false), false);
#else
    IndexAmRoutine *hnsw = GetIndexAmRoutineByAmId(get_am_oid("hnsw", false), false);
#endif
    ambuild_function build = hnsw->ambuild;
    ambuildempty_function build_empty = hnsw->ambuildempty;
    CuvsHnswOptions *opts = (CuvsHnswOptions *) index->rd_options;
    int m = opts ? opts->m : 16;
    int configured_ef = opts ? opts->ef_construction : 64;
    bool adjust_ef = opts != NULL && opts->source_offset != 0 &&
        ((const char *) opts)[opts->source_offset] != '\0' &&
        configured_ef < 2 * m;
    int build_ef = adjust_ef ? 2 * m : configured_ef;
    int guc_nestlevel = adjust_ef && heap != NULL ? NewGUCNestLevel() : 0;
    IndexBuildResult *result = NULL;

#if PG_VERSION_NUM < 190000
    pfree(hnsw);
#endif
    PG_TRY();
    {
        /* Workers reopen the index and read the catalog's unadjusted
         * options. pgvector chooses its own worker count via this GUC. */
        if (guc_nestlevel != 0)
            set_config_option("max_parallel_maintenance_workers", "0",
                              PGC_USERSET, PGC_S_SESSION, GUC_ACTION_SAVE,
                              true, ERROR, false);
        if (adjust_ef)
            opts->ef_construction = build_ef;
        if (index_info != NULL)
            result = build(heap, index, index_info);
        else
            build_empty(index);
    }
    PG_FINALLY();
    {
        /* If relcache reloaded the options, it restored the catalog value. */
        if (adjust_ef && index->rd_options == (bytea *) opts)
            opts->ef_construction = configured_ef;
        if (guc_nestlevel != 0)
            AtEOXact_GUC(false, guc_nestlevel);
    }
    PG_END_TRY();

    if (reason != NULL)
        ereport(NOTICE,
                (errmsg("pg_cuvs_hnsw: rebuilt from the heap because %s", reason),
                 errdetail("pgvector build used m = %d, ef_construction = %d (configured ef_construction = %d).",
                           m, build_ef, configured_ef)));
    return result;
}

static void
cuvs_hnsw_ambuildempty(Relation index)
{
    (void) hnsw_cpu_build(NULL, index, NULL, NULL);
}

static IndexBuildResult *
cuvs_hnsw_ambuild_impl(Relation heapRel, Relation indexRel, IndexInfo *indexInfo)
{
    CuvsHnswOptions *opts = (CuvsHnswOptions *) indexRel->rd_options;
    const char *source_name = (opts != NULL && opts->source_offset != 0)
        ? (const char *) opts + opts->source_offset : "";
    const char *mode = (opts != NULL && opts->mode_offset != 0)
        ? (const char *) opts + opts->mode_offset : "nsw";
    if (mode[0] == '\0')
        mode = "nsw";
    const char *algorithm = (opts && opts->build_algo_offset)
        ? (const char *)opts + opts->build_algo_offset : "auto";
    uint32_t requested_ef = opts ? opts->ef_construction : 64;
    uint32_t requested_m = opts ? (uint32_t) opts->m : CUVS_HNSW_DEFAULT_M;
    cuvs_hnsw_validate_build_algo(algorithm);
    uint32_t build_algo = cuvs_hnsw_algo_from_name(algorithm);
    if (source_name[0] && build_algo != CUVS_HNSW_ALGO_AUTO)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
            errmsg("pg_cuvs_hnsw: build_algo applies to heap builds, not source graph reuse")));


    Oid self_oid = RelationGetRelid(indexRel);
    IndexBuildResult *result = palloc0(sizeof(IndexBuildResult));

    /* #162: dim-ceiling pre-check, before any GPU work. The real ceiling is
     * maxlevel-dependent (narrower at higher levels); safe_maxlevel=5 is a
     * fixed conservative bound chosen to always reject before paying for a
     * CAGRA build or IPC round-trip, per the issue's "다소 보수적으로
     * 거부하더라도 항상 GPU 작업 전에" policy. check_hnsw_page_fit() below
     * (after the real M/maxlevel are known) remains as a backstop for the
     * rare case where this pre-check's M assumption undershoots the actual
     * build.
     *
     * every mode builds upper layers, and the check asks that the element
     * tuple and the level-5 neighbor tuple each fit a page (a pair too large for
     * one page is split as pgvector's build splits it), so the bound of 5 no
     * longer narrows the dimension ceiling below pgvector's own. */
    Form_pg_attribute precheck_att = TupleDescAttr(RelationGetDescr(indexRel), 0);
    int precheck_dim           = (int) precheck_att->atttypmod;
    int precheck_bytes_per_dim = bytes_per_dim_for_typid(precheck_att->atttypid);
    const int safe_maxlevel = 5;	/* nsw builds upper layers too, so its elements reach nonzero levels like every other mode */

    /* ── Source-less: build and convert from regular disk files. ── */
    if (source_name[0] == '\0')
    {
        volatile CuvsHnswBuildResult build;

        /* The daemon builds the graph with degree 2 * m, which serializes HNSW M = m. */
        check_hnsw_page_fit(precheck_dim, precheck_bytes_per_dim,
                            (int) requested_m, safe_maxlevel);
        memset((void *)&build, 0, sizeof(build));
        ((CuvsHnswBuildResult *)&build)->hnsw_fd = -1;
        ((CuvsHnswBuildResult *)&build)->tids_fd = -1;
        PG_TRY();
        {
            CuvsHnswBuildResult *b = (CuvsHnswBuildResult *)&build;
            cuvs_build_hnsw_from_heap(heapRel, indexRel, indexInfo, mode, build_algo, requested_ef, requested_m, b);
            result->heap_tuples = b->reltuples;
            result->index_tuples = (double)b->n_vecs;
            if (b->n_vecs > 0)
                hnsw_import_build_result(indexRel, b, false, (uint16_t)requested_m, 0,
                                         (uint16_t)requested_ef, NULL, NULL);	/* the graph has upper layers, so not the level-0-only packing */
            else
                hnsw_import_empty_build_result(indexRel, b, (uint16_t)requested_m,
                                               (uint16_t)requested_ef);
        }
        PG_FINALLY();
        {
            CuvsHnswBuildResult *b = (CuvsHnswBuildResult *)&build;
            if (b->hnsw_fd >= 0)
            {
                close(b->hnsw_fd);
                b->hnsw_fd = -1;
            }
            if (b->tids_fd >= 0)
            {
                close(b->tids_fd);
                b->tids_fd = -1;
            }
        }
        PG_END_TRY();

        return result;
    }

    /* ── Source mode: reuse an existing CAGRA index. ── */
    bool rebuilding = ReindexIsProcessingIndex(self_oid);

    /* In-place TRUNCATE rebuilds an existing index without setting the
     * reindex flag. A regular CREATE has a newly created index with relpages
     * zero until index_build() records the pages, even for an empty HNSW.
     * Concurrent CREATE also gets a new index, in an earlier transaction.
     * Leave both CREATE paths subject to the source checks below. */
    bool existing_index = !indexInfo->ii_Concurrent &&
        (indexRel->rd_createSubid == InvalidSubTransactionId ||
         indexRel->rd_rel->relpages > 0);
    if ((rebuilding || existing_index) && RelationGetNumberOfBlocks(heapRel) == 0)
    {
        pfree(result);
        /* pgvector can initialize the main fork without planning a scan or
         * consulting expressions/predicates from the dummy IndexInfo. */
        return hnsw_cpu_build(NULL, indexRel, indexInfo, "the heap is empty");
    }

#if PG_VERSION_NUM >= 170000
    /* PG 17+ runs index_build() under RestrictSearchPath() (pg_catalog, pg_temp),
     * so regclassin() cannot resolve unqualified names in user schemas. Resolve
     * unqualified non-numeric names in the indexed heap's namespace first
     * (same-table indexes always share their heap's namespace), falling back to
     * regclassin() for schema-qualified names and numeric OID strings. */
    Oid cagra_oid = InvalidOid;
    if (source_name[0] != '\0' && strspn(source_name, "0123456789") != strlen(source_name))
    {
        List *names = stringToQualifiedNameList(source_name, NULL);
        RangeVar *rv = makeRangeVarFromNameList(names);

        if (rv->schemaname == NULL && rv->catalogname == NULL)
            cagra_oid = get_relname_relid(rv->relname, RelationGetNamespace(heapRel));
    }
    if (!OidIsValid(cagra_oid))
        cagra_oid = DatumGetObjectId(
            DirectFunctionCall1(regclassin, CStringGetDatum((char *) source_name)));
#else
    /* Resolve source name (schema-qualified, search_path aware) to an OID. */
    Oid cagra_oid = DatumGetObjectId(
        DirectFunctionCall1(regclassin, CStringGetDatum((char *) source_name)));
#endif
    Relation cagra_rel;

    /* Source must be a cagra index on the same table we are indexing. */
    {
        HeapTuple ixtup = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(cagra_oid));
        if (!HeapTupleIsValid(ixtup))
            ereport(ERROR,
                    (errmsg("pg_cuvs_hnsw: source \"%s\" is not an index", source_name)));
        Oid src_heap = ((Form_pg_index) GETSTRUCT(ixtup))->indrelid;
        ReleaseSysCache(ixtup);
        if (src_heap != RelationGetRelid(heapRel))
            ereport(ERROR,
                    (errmsg("pg_cuvs_hnsw: source index \"%s\" is on a different "
                            "table than the one being indexed", source_name)));

        Oid cagra_am = get_am_oid("cagra", true);
        HeapTuple ctup = SearchSysCache1(RELOID, ObjectIdGetDatum(cagra_oid));
        Oid src_relam = HeapTupleIsValid(ctup)
            ? ((Form_pg_class) GETSTRUCT(ctup))->relam : InvalidOid;
        if (HeapTupleIsValid(ctup))
            ReleaseSysCache(ctup);
        if (!OidIsValid(cagra_am) || src_relam != cagra_am)
        {
            Oid ivfpq_am = get_am_oid("ivfpq", true);
            if (OidIsValid(ivfpq_am) && src_relam == ivfpq_am)
                ereport(ERROR,
                        (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                         errmsg("pg_cuvs_hnsw: source \"%s\" is an IVF-PQ index, not a cagra index",
                                source_name),
                         errdetail("pg_cuvs_hnsw converts a single-GPU CAGRA graph; an IVF-PQ index has no CAGRA graph to export."),
                         errhint("Build a CAGRA index first: CREATE INDEX ... USING cagra (col opclass).")));
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("pg_cuvs_hnsw: source \"%s\" must be a cagra index",
                            source_name),
                     errhint("Build it first: CREATE INDEX ... USING cagra (col opclass).")));
        }

        /* #162: dim-ceiling pre-check using the source CAGRA's own
         * graph_degree reloption, before paying the IPC round-trip. */
        cagra_rel = index_open(cagra_oid, AccessShareLock);
        /* A rebuild of an existing index falls back to a CPU build below when the source is not valid. */
        if (!rebuilding)
            cuvs_require_maintained_index(cagra_rel, true, "pg_cuvs_hnsw");
        int graph_degree = cuvs_cagra_reloption_graph_degree(cagra_rel);
        check_hnsw_page_fit(precheck_dim, precheck_bytes_per_dim,
                            Min(graph_degree, 64) / 2, safe_maxlevel);

        /* Fail fast: the source CAGRA's metric must match this index's opclass
         * BEFORE paying an IPC round-trip. cagra_index_metric() is opclass-name
         * based, so it works for both the cagra and pg_cuvs_hnsw AMs. fill_*
         * re-checks after fetching the adjacency; this just gives an earlier,
         * clearer error (a CAGRA graph is bound to its build metric and cannot
         * be reinterpreted under a different one). */
        uint32_t src_metric = cagra_index_metric(cagra_oid);
        uint32_t tgt_metric = cagra_index_metric(self_oid);
        if (src_metric != tgt_metric)
        {
            static const char *mname[] = {"l2", "cosine", "ip"};
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_TABLE_DEFINITION),
                     errmsg("pg_cuvs_hnsw: metric mismatch: source cagra \"%s\" uses %s "
                            "but this index uses %s",
                            source_name,
                            (src_metric < 3) ? mname[src_metric] : "unknown",
                            (tgt_metric < 3) ? mname[tgt_metric] : "unknown"),
                     errhint("Use the same opclass (vector_l2_ops / vector_cosine_ops "
                             "/ vector_ip_ops) as the source cagra index.")));
        }
    }

    int source_m = cuvs_hnsw_m_is_explicit(self_oid) ? (int) requested_m : 0;
    HnswPageSource page;
    char *hint;
    const char *problem;

    if (!rebuilding)   /* a rebuild of an existing HNSW index falls back to the heap below, with the reason */
        hnsw_refuse_sharded_source(RelationGetRelid(cagra_rel));
    problem = hnsw_cagra_source_problem(cagra_rel, heapRel, &page, &hint);
    bool predicate_matches = equal(RelationGetIndexPredicate(cagra_rel),
                                  RelationGetIndexPredicate(indexRel));
    bool key_matches = predicate_matches && hnsw_source_key_matches(cagra_rel, indexRel);
    if (rebuilding && problem == NULL)
    {
        if (!predicate_matches || !key_matches)
            problem = "does not match the target definition";
        /* A page-format source's file is the daemon's; the import below
         * reports whether the head has one. */
        else if (strcmp(mode, "hnswlib_file") == 0 && !page.active &&
                 !hnsw_file_source_available(cagra_rel))
            problem = "has no matching HNSW file binding";
    }
    if (problem != NULL && rebuilding)
    {
        char *reason = psprintf("source CAGRA index \"%s\" %s",
                                RelationGetRelationName(cagra_rel), problem);

        hnsw_page_source_free(&page);
        index_close(cagra_rel, AccessShareLock);
        pfree(result);
        return hnsw_cpu_build(heapRel, indexRel, indexInfo, reason);
    }
    if (problem != NULL)
        hnsw_report_source_problem(cagra_rel, problem, hint);
    if (!predicate_matches)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_TABLE_DEFINITION),
                 errmsg("pg_cuvs_hnsw: source CAGRA predicate does not match the target"),
                 errhint("Use the same WHERE clause as the source index, or build from the heap without a source.")));
    if (!key_matches)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_TABLE_DEFINITION),
                 errmsg("pg_cuvs_hnsw: source CAGRA index key does not match the target"),
                 errhint("Use the same column or expression as the source index, or build from the heap without a source.")));

    /* Keep the target lock supplied by PostgreSQL. In a concurrent build
     * writers also open the not-ready index with RowExclusiveLock. */
    HnswSourceTidResult tid_result;
    size_t exported_slots = 0;
    size_t n_elems_written = hnsw_fill_source(cagra_oid, indexRel,
                                             indexInfo->ii_Concurrent ? heapRel : NULL,
                                             mode, source_m,
                                             (uint16_t)requested_ef, &tid_result,
                                             &exported_slots,
                                             page.active ? &page : NULL);

    if (tid_result == HNSW_SOURCE_TIDS_UNIQUE)
        n_elems_written += hnsw_page_insert_rows(heapRel, indexRel, indexInfo, &page,
                                                 exported_slots, cagra_rel);
    hnsw_page_source_recheck(cagra_rel, &page);
    hnsw_page_source_free(&page);

    if (tid_result == HNSW_SOURCE_FILE_ABSENT)
    {
        char *reason = psprintf("source CAGRA index \"%s\" has no matching HNSW file binding",
                                RelationGetRelationName(cagra_rel));

        if (!rebuilding)
            hnsw_reject_missing_file_binding();
        index_close(cagra_rel, AccessShareLock);
        pfree(result);
        return hnsw_cpu_build(heapRel, indexRel, indexInfo, reason);
    }
    if (tid_result == HNSW_SOURCE_TIDS_CONFLICTING && !rebuilding)
        hnsw_reject_conflicting_source_tids();
    if (tid_result != HNSW_SOURCE_TIDS_UNIQUE)
    {
        index_close(cagra_rel, AccessShareLock);
        pfree(result);
        return hnsw_cpu_build(heapRel, indexRel, indexInfo, "the source contains duplicate TIDs");
    }
    index_close(cagra_rel, AccessShareLock);

    /* #161: element count from fill_*'s own return, not inferred from block
     * count. nblocks-1 == N only holds while every page carries exactly one
     * element — true today, but a later commit packs multiple elements per
     * page on the nsw path, at which point that inference goes silently
     * wrong. Switching to the exact count now removes the assumption before
     * it can be violated. */
    {
        double ntuples = (double) n_elems_written;
        /* A source check visits imported roots only. Preserve existing heap statistics. */
        result->heap_tuples  = indexInfo->ii_Concurrent ? -1.0 : ntuples;
        result->index_tuples = ntuples;
    }
    return result;
}

/*
 * mode='nsw' before 0.9.3 wrote every element of a pg_cuvs_hnsw index at level 0, so the upper layers of such an index
 * hold only rows pgvector inserted after the build, and a search that descends through them can miss the built rows. This
 * counts, for one index, the elements that are not marked deleted, those above level 0, the metapage's m and entry level,
 * the hierarchy flag of the heap build's policy receipt (NULL when the build recorded none, e.g. a CAGRA-source build), and
 * how many elements above level 0 have no link at level 1 (a search descending through level 1 stops at such an element;
 * a connected upper layer has none). pg_cuvs_hnsw_layer_status() turns these into a verdict. It reads every page of the
 * index, and the neighbor tuple of every element above level 0.
 */
PG_FUNCTION_INFO_V1(pg_cuvs_hnsw_layer_counts);
Datum
pg_cuvs_hnsw_layer_counts(PG_FUNCTION_ARGS)
{
    Oid oid = PG_GETARG_OID(0);
    Relation rel;
    Oid heap;
    TupleDesc tupdesc;
    Datum values[6];
    bool nulls[6] = {false, false, true, true, true, false};
    int64 elements = 0;
    int64 upper = 0;
    int64 unlinked = 0;
    int m = 0;
    BlockNumber nblocks;
    BufferAccessStrategy strategy;
    ItemPointerData *ntids = NULL;
    uint8 *nlevels = NULL;
    int64 nupper_alloc = 0;

    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        elog(ERROR, "pg_cuvs_hnsw_layer_counts: return type must be a row type");
    heap = IndexGetRelation(oid, false);
    if (pg_class_aclcheck(heap, GetUserId(), ACL_SELECT) != ACLCHECK_OK)
        aclcheck_error(ACLCHECK_NO_PRIV, OBJECT_TABLE, get_rel_name(heap));
    rel = index_open(oid, AccessShareLock);
    if (rel->rd_rel->relam != get_am_oid("pg_cuvs_hnsw", true))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
            errmsg("pg_cuvs_hnsw_layer_counts requires a pg_cuvs_hnsw index")));
    hnsw_require_ready_index(rel, "pg_cuvs_hnsw_layer_counts");
    nblocks = RelationGetNumberOfBlocks(rel);
    if (nblocks > 0)
    {
        Buffer buffer = ReadBuffer(rel, 0);
        Page page;
        PgvHnswMeta *meta;
        CuvsHnswPolicy policy = {0};

        LockBuffer(buffer, BUFFER_LOCK_SHARE);
        page = BufferGetPage(buffer);
        meta = (PgvHnswMeta *) PageGetContents(page);
        if (meta->magicNumber == PGV_HNSW_MAGIC)
        {
            values[2] = Int32GetDatum((int32) meta->m);
            m = (int) meta->m;
            values[3] = Int32GetDatum((int32) meta->entryLevel);
            nulls[2] = nulls[3] = false;
        }
        if (hnsw_read_disk_policy(page, &policy) == CUVS_HNSW_POLICY_RECORDED)
        {
            values[4] = Int32GetDatum((int32) policy.hierarchy);
            nulls[4] = false;
        }
        UnlockReleaseBuffer(buffer);
    }
    strategy = GetAccessStrategy(BAS_BULKREAD);
    for (BlockNumber blkno = 1; blkno < nblocks; blkno++)
    {
        Buffer buffer;
        Page page;
        OffsetNumber maxoff;

        CHECK_FOR_INTERRUPTS();
        buffer = ReadBufferExtended(rel, MAIN_FORKNUM, blkno, RBM_NORMAL, strategy);
        LockBuffer(buffer, BUFFER_LOCK_SHARE);
        page = BufferGetPage(buffer);
        maxoff = PageGetMaxOffsetNumber(page);
        for (OffsetNumber off = FirstOffsetNumber; off <= maxoff; off = OffsetNumberNext(off))
        {
            ItemId item = PageGetItemId(page, off);
            const PgvHnswElemHdr *etup;

            if (!ItemIdIsUsed(item) || !ItemIdHasStorage(item) ||
                ItemIdGetLength(item) < sizeof(PgvHnswElemHdr))
                continue;
            etup = (const PgvHnswElemHdr *) PageGetItem(page, item);
            if (etup->type != 1 || etup->deleted)
                continue;
            elements++;
            if (etup->level > 0)
            {
                if (upper == nupper_alloc)
                {
                    nupper_alloc = nupper_alloc ? 2 * nupper_alloc : 1024;
                    ntids = ntids ? repalloc(ntids, nupper_alloc * sizeof(ItemPointerData))
                        : palloc(nupper_alloc * sizeof(ItemPointerData));
                    nlevels = nlevels ? repalloc(nlevels, nupper_alloc) : palloc(nupper_alloc);
                }
                ItemPointerSet(&ntids[upper],
                               ((BlockNumber) etup->neighbortid.ip_blkid.bi_hi << 16) | etup->neighbortid.ip_blkid.bi_lo,
                               etup->neighbortid.ip_posid);
                nlevels[upper] = etup->level;
                upper++;
            }
        }
        UnlockReleaseBuffer(buffer);
    }
    /* Level-1 links of the elements above level 0: their neighbor tuple lists the highest level first, m slots per level
     * above 0, so level 1 is slots [(level - 1) * m, level * m). An empty slot has offset 0. */
    for (int64 i = 0; i < upper && m > 0; i++)
    {
        BlockNumber nblk = ItemPointerGetBlockNumber(&ntids[i]);
        OffsetNumber noff = ItemPointerGetOffsetNumber(&ntids[i]);
        Buffer buffer;
        Page page;
        bool linked = false;

        CHECK_FOR_INTERRUPTS();
        if (nblk == 0 || nblk >= nblocks)
        {
            unlinked++;
            continue;
        }
        buffer = ReadBufferExtended(rel, MAIN_FORKNUM, nblk, RBM_NORMAL, strategy);
        LockBuffer(buffer, BUFFER_LOCK_SHARE);
        page = BufferGetPage(buffer);
        if (noff >= FirstOffsetNumber && noff <= PageGetMaxOffsetNumber(page))
        {
            ItemId item = PageGetItemId(page, noff);
            const PgvHnswNeighHdr *ntup = (const PgvHnswNeighHdr *) PageGetItem(page, item);
            size_t first = (size_t) (nlevels[i] - 1) * (size_t) m;

            if (ItemIdHasStorage(item) && ntup->type == 2 &&
                first + (size_t) m <= ntup->count &&
                ItemIdGetLength(item) >= sizeof(PgvHnswNeighHdr) + (first + (size_t) m) * sizeof(PgvItemPointer))
            {
                const PgvItemPointer *slots = (const PgvItemPointer *) ((const char *) ntup + sizeof(PgvHnswNeighHdr));

                for (int s = 0; s < m && !linked; s++)
                    linked = slots[first + s].ip_posid != 0;
            }
        }
        UnlockReleaseBuffer(buffer);
        if (!linked)
            unlinked++;
    }
    FreeAccessStrategy(strategy);
    index_close(rel, AccessShareLock);
    values[0] = Int64GetDatum(elements);
    values[1] = Int64GetDatum(upper);
    values[5] = Int64GetDatum(unlinked);
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

_Static_assert(CUVS_HNSW_SUBPHASE_INITIALIZE == PROGRESS_CREATEIDX_SUBPHASE_INITIALIZE,
               "the AM's first subphase is PostgreSQL's initializing subphase");

/* pgvector's own phase names. A build handed to pgvector's CPU build reports
 * pgvector's subphases (2 is "loading tuples"). */
static char *(*cuvs_hnsw_pgvector_phasename)(int64 phasenum);

static char *
cuvs_hnsw_buildphasename(int64 phasenum)
{
    const char *name = cuvs_hnsw_build_phase_name(phasenum);
    if (!name && cuvs_hnsw_pgvector_phasename)
        return cuvs_hnsw_pgvector_phasename(phasenum);
    return (char *)name;
}

/* ambuild: the build above, then (for an index of the new handler symbol) the certification every build of rows ends with.
 * An empty table starts CERTIFIED already and the certification finds nothing to do. */
static IndexBuildResult *
cuvs_hnsw_ambuild(Relation heapRel, Relation indexRel, IndexInfo *indexInfo)
{
    IndexBuildResult *result = cuvs_hnsw_ambuild_impl(heapRel, indexRel, indexInfo);

    if (hnsw_cover_enabled(indexRel))
        cuvs_cover_certify_after_build(heapRel, indexRel);
    return result;
}

/* ambuildempty of a cover index: let pgvector write the init fork, then give its metapage the descriptor (CERTIFIED,
 * empty ledger) and append the ledger page as block 2. UNLOGGED indexes are copied from this fork by crash recovery,
 * so a crash reset yields the same classification as a fresh empty build. */
static void (*pgv_ambuildempty) (Relation) = NULL;

static void
cuvs_cover_buildempty(Relation indexRel)
{
    Buffer      buf;
    Page        meta = (Page) palloc(BLCKSZ);
    Page        ledger = (Page) palloc(BLCKSZ);
    CuvsConnectivity c;

    Assert(pgv_ambuildempty != NULL);
    pgv_ambuildempty(indexRel);

    memset(&c, 0, sizeof(c));
    if (cuvs_hnsw_connectivity_check)
    {
        c.magic = CUVS_CONNECTIVITY_MAGIC;
        c.version = 1;
        c.available = CUVS_CONNECTIVITY_MEASURED;
    }
    else
        cuvs_connectivity_set_disabled(&c);

    buf = ReadBufferExtended(indexRel, INIT_FORKNUM, 0, RBM_NORMAL, NULL);
    LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
    memcpy(meta, BufferGetPage(buf), BLCKSZ);
    hnsw_stage_metapage_tail(indexRel, meta, &c, true);
    hnsw_cover_check_metapage(indexRel, meta);
    START_CRIT_SECTION();
    memcpy(BufferGetPage(buf), meta, BLCKSZ);
    MarkBufferDirty(buf);
    log_newpage_buffer(buf, true);
    END_CRIT_SECTION();
    UnlockReleaseBuffer(buf);

    cuvs_ledger_page_init((uint8_t *) ledger, CUVS_LEDGER_KIND_KEYS, 1, 0, CUVS_LEDGER_NO_BLOCK, 3);
    buf = ReadBufferExtended(indexRel, INIT_FORKNUM, P_NEW, RBM_NORMAL, NULL);
    LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
    if (BufferGetBlockNumber(buf) != 2)
        ereport(ERROR, (errmsg("pg_cuvs: the ledger page of an empty index must be block 2, got %u", BufferGetBlockNumber(buf))));
    START_CRIT_SECTION();
    memcpy(BufferGetPage(buf), ledger, BLCKSZ);
    MarkBufferDirty(buf);
    log_newpage_buffer(buf, true);
    END_CRIT_SECTION();
    UnlockReleaseBuffer(buf);
    pfree(meta);
    pfree(ledger);
}


/*
 * Two C symbols name the same access method handler on purpose.
 *
 *   pg_cuvs_hnsw_handler      the OLD symbol: SQL of 0.9.3 and earlier points here. It must
 *                             keep returning the routine of an index without a cover
 *                             descriptor (no cover wrappers), so a cluster that has not run
 *                             ALTER EXTENSION UPDATE never gets a new-format index.
 *   pg_cuvs_hnsw_handler_c1p  the NEW symbol: SQL of 0.9.4 points here. An older library does
 *                             not export it, so an index of an updated database cannot be
 *                             opened by it: the failure is loud (could not find function)
 *                             instead of an old build writing into a new-format index.
 *
 * Both return the same routine today because no cover wrapper is wired into the product yet.
 * When one is, only the NEW symbol may install it; test-cover-symbols checks that both
 * symbols are exported and that the SQL points at the right one.
 */
#if PG_VERSION_NUM >= 170000 && PG_VERSION_NUM < 180000
static amcostestimate_function pgv_hnsw_amcostestimate = NULL;

/*
 * pgvector 1.0's hnswcostestimate() sets both indexStartupCost and
 * indexTotalCost to DBL_MAX / Infinity when rejecting a scan (no ORDER BY, or
 * no LIMIT with enable_seqscan = on). On PG 17, cost_index() then computes
 * indexTotalCost - indexStartupCost = Infinity - Infinity = NaN, which
 * propagates into Incremental Sort (cost=NaN..NaN) and beats Sort + Seq Scan
 * even when enable_indexscan = off. Keeping total cost at +Infinity preserves
 * rejection against any finite-cost plan (including extreme seq_page_cost),
 * while using a large finite startup cost prevents Infinity - Infinity = NaN.
 * PG 16 is unaffected, and PG 18+ rejects via Path.disabled_nodes before cost.
 */
static void
cuvs_hnsw_amcostestimate(struct PlannerInfo *root, struct IndexPath *path, double loop_count,
                         Cost *indexStartupCost, Cost *indexTotalCost,
                         Selectivity *indexSelectivity,
                         double *indexCorrelation, double *indexPages)
{
    pgv_hnsw_amcostestimate(root, path, loop_count,
                            indexStartupCost, indexTotalCost,
                            indexSelectivity, indexCorrelation, indexPages);
    if (!isfinite(*indexStartupCost) || !isfinite(*indexTotalCost) ||
        *indexStartupCost >= 1e300 || *indexTotalCost >= 1e300)
    {
        *indexStartupCost = 1e100;
        *indexTotalCost = get_float8_infinity();
    }
}
#endif

static
#if PG_VERSION_NUM >= 190000
const IndexAmRoutine *
#else
IndexAmRoutine *
#endif
cuvs_hnsw_handler_routine(bool cover)
{
    /* Borrow pgvector's build-independent operations and read capabilities.
     * The scan wrapper delegates by default and selects exact heap execution
     * only when the explicit session policy requests it. */
    Oid hnsw_am = get_am_oid("hnsw", false);
    HeapTuple amtup = SearchSysCache1(AMOID, ObjectIdGetDatum(hnsw_am));
    if (!HeapTupleIsValid(amtup))
        ereport(ERROR, (errmsg("pg_cuvs_hnsw: pgvector hnsw access method not found")));
    Oid amhandler = ((Form_pg_am) GETSTRUCT(amtup))->amhandler;
    ReleaseSysCache(amtup);
    if (!OidIsValid(amhandler))
        ereport(ERROR, (errmsg("pg_cuvs_hnsw: pgvector hnsw AM has no handler")));

#if PG_VERSION_NUM >= 190000
    /* PG 19 expects statically allocated IndexAmRoutine structs and never
     * copies or frees them; pgvector's hnswhandler returns static const
     * memory in .rodata, so copy into our own static routine before wrapping. */
    static IndexAmRoutine routine_plain;
    static IndexAmRoutine routine_cover;
    const IndexAmRoutine *pgv_routine = (const IndexAmRoutine *)
        DatumGetPointer(OidFunctionCall1(amhandler, (Datum) 0));
    IndexAmRoutine tmp = *pgv_routine;
    IndexAmRoutine *amroutine = &tmp;
#else
    IndexAmRoutine *amroutine = (IndexAmRoutine *)
        DatumGetPointer(OidFunctionCall1(amhandler, (Datum) 0));
#endif

    amroutine->ambuild = cuvs_hnsw_ambuild;   /* GPU CAGRA -> HNSW pages */
    amroutine->ambuildempty = cuvs_hnsw_ambuildempty;
    amroutine->amoptions = cuvs_hnsw_amoptions;  /* WITH (source, mode, ...) */
#if PG_VERSION_NUM >= 170000 && PG_VERSION_NUM < 180000
    pgv_hnsw_amcostestimate = amroutine->amcostestimate;
    amroutine->amcostestimate = cuvs_hnsw_amcostestimate;
#endif
    cuvs_hnsw_pgvector_phasename = amroutine->ambuildphasename;
    amroutine->ambuildphasename = cuvs_hnsw_buildphasename;
    /* Inserts and vacuum retain pgvector's behavior. The scan wrapper keeps
     * its delegate path and connects the explicitly selected exact heap mode. */
    cuvs_hnsw_scan_wrap(amroutine);

    /* cover wrappers belong here and only when `cover`. ambuildempty is also the marker hnsw_cover_enabled() looks for. */
    if (cover)
    {
        pgv_ambuildempty = amroutine->ambuildempty;
        amroutine->ambuildempty = cuvs_cover_buildempty;
        cuvs_cover_wrap_insert(amroutine);
        cuvs_cover_wrap_vacuum(amroutine);
    }

#if PG_VERSION_NUM >= 190000
    if (cover)
    {
        routine_cover = tmp;
        return &routine_cover;
    }
    routine_plain = tmp;
    return &routine_plain;
#else
    return amroutine;
#endif
}

PG_FUNCTION_INFO_V1(pg_cuvs_hnsw_handler);
Datum
pg_cuvs_hnsw_handler(PG_FUNCTION_ARGS)
{
    PG_RETURN_POINTER(cuvs_hnsw_handler_routine(false));
}

PG_FUNCTION_INFO_V1(pg_cuvs_hnsw_handler_c1p);
Datum
pg_cuvs_hnsw_handler_c1p(PG_FUNCTION_ARGS)
{
    PG_RETURN_POINTER(cuvs_hnsw_handler_routine(true));
}
