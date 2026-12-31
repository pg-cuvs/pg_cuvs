/*
 * pg_cuvs.c — GPU-accelerated vector search for PostgreSQL via NVIDIA cuVS.
 *
 * Architecture: PostgreSQL C extension registering a custom Index AM
 * (Access Method). The planner routes vector similarity queries to the
 * GPU sidecar daemon (pg_cuvs_server) via UDS+shm IPC, or avoids the
 * GPU path at plan time through local cost gates so PostgreSQL can use
 * pgvector HNSW / SeqScan. Runtime GPU failures ERROR rather than
 * pretending an index scan can switch plans mid-execution.
 *
 * C/C++ split (ADR-001): CUDA code lives in cuvs_wrapper.cu. This file
 * is pure C to avoid the PG/CUDA float4 typedef collision.
 */

#include "postgres.h"
#include "access/generic_xlog.h"
#include "storage/smgr.h"
#include "access/xloginsert.h"
#include "tcop/utility.h"
#include "utils/backend_status.h"
#include "lib/stringinfo.h"
#include "port/atomics.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "access/xlog.h"            /* GetSystemIdentifier: the build segments' instance tag */
#include "utils/guc.h"
#include "utils/rel.h"
#include "utils/rls.h"
#include "utils/ruleutils.h"
#include "executor/spi.h"
#include "optimizer/clauses.h"
#include "nodes/makefuncs.h"
#include "parser/parsetree.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/float.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/timestamp.h"
#include "utils/timeout.h"
#include "portability/instr_time.h"
#include "utils/tuplestore.h"
#include "cuvs_cover_verify.h"
#include "utils/json.h"          /* escape_json: I4 pool status text */
#include "access/amapi.h"
#include "access/heapam.h"
#include "access/tableam.h"
#include "access/table.h"          /* table_open/table_close (Phase 3M) */
#include "access/relation.h"       /* index_open/index_close (Phase 3M) */
#include "access/parallel.h"       /* ParallelContext (ADR-034 §4A-2 parallel build) */
#include "access/xact.h"           /* GetTransactionSnapshot (re-include safe) */
#include "replication/message.h"   /* LogLogicalMessage: fallback when XactLastRecEnd is invalid */
#include "optimizer/optimizer.h"   /* plan_create_index_workers (§4A-2) */
#include "storage/shm_toc.h"       /* shm_toc for the parallel DSM (§4A-2) */
#include "storage/dsm.h"           /* on_dsm_detach: partial cleanup when a parallel build is abandoned */
#include "port/atomics.h"         /* pg_atomic_*: partial names published across the parallel DSM */
#include "utils/snapmgr.h"         /* SnapshotAny / RegisterSnapshot (§4A-2) */
#include "utils/fmgroids.h"
#include "utils/hsearch.h"
#include "utils/inval.h"           /* relcache invalidation interface */
#include "storage/sinval.h"          /* immediate nontransactional plan invalidation */
#include "access/genam.h"          /* try_index_open (ADR-045 index_dir reloption) */
#include "access/reloptions.h"     /* CAGRA index_dir reloption (ADR-045) */
#include "utils/array.h"           /* deconstruct_array, ARR_ELEMTYPE (Phase 3M) */
#include "catalog/index.h"
#include "catalog/dependency.h"
#include "catalog/namespace.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_operator_d.h"
#include "catalog/pg_proc_d.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "commands/extension.h"
#include "commands/tablespace.h"
#include "common/cryptohash.h"
#include "cuvs_hnsw_digest.h"
#include "nodes/nodeFuncs.h"
#include "nodes/pg_list.h"
#include "nodes/value.h"
#include "nodes/pathnodes.h"
#include "optimizer/cost.h"
#include "storage/bufmgr.h"
#include "storage/fd.h"
#include "storage/itemptr.h"
#include "storage/lmgr.h"
#include "storage/ipc.h"       /* shmem_request_hook, shmem_startup_hook */
#include "storage/lwlock.h"    /* AddinShmemInitLock */
#include "storage/shmem.h"     /* ShmemInitStruct, RequestAddinShmemSpace */
#include "utils/snapmgr.h"
#include "access/xact.h"
#include "access/transam.h"
#include "access/xlog.h"
#include "catalog/objectaccess.h"   /* object_access_hook, OAT_DROP (Phase 3G.1) */
#include "catalog/pg_class.h"       /* RelationRelationId, RELKIND_INDEX, Form_pg_class */
#include "catalog/pg_database.h"    /* DatabaseRelationId (fallback slot cleanup on DROP DATABASE) */
#include "utils/syscache.h"         /* SearchSysCache1(RELOID) */
#include "commands/dbcommands.h"    /* get_database_name (ADR-046 orphan GC) */
#include "catalog/pg_opfamily.h"    /* OPFAMILYOID, Form_pg_opfamily */
#include "catalog/pg_amop.h"        /* AMOPOPID, Form_pg_amop, AMOP_ORDER (ADR-073 B metric) */
#include "utils/catcache.h"         /* CatCList (SearchSysCacheList1) */
#include "utils/acl.h"
#include "catalog/pg_authid.h"      /* ROLE_PG_MONITOR (I3-B status visibility) */
#include "nodes/extensible.h"       /* CustomPath, CustomScan (Option A D-wedge) */
#include "optimizer/paths.h"        /* set_rel_pathlist_hook */
#include "optimizer/plancat.h"      /* get_relation_info_hook */
#include "optimizer/planner.h"
#include "optimizer/pathnode.h"     /* add_path */
#include "optimizer/tlist.h"        /* get_sortgroupclause_tle */
#include "executor/executor.h"      /* ExecInitQual, ExecQual */
#include "storage/predicate.h"
#include "postmaster/bgworker.h"    /* BackgroundWorker, RegisterBackgroundWorker */

#include <sys/stat.h>
#include <sys/statvfs.h> /* local disk plan of source-less HNSW builds */
#include <sys/file.h>   /* flock */
#include <sys/mman.h>   /* shm_open/mmap (§4A-2 parallel partial merge) */
#include <fcntl.h>      /* O_RDWR, O_CREAT */
#include <unistd.h>     /* lseek, pread, pwrite, ftruncate, unlink */
#include <dirent.h>     /* opendir/readdir (ADR-046 orphan GC) */
#include <errno.h>
#include <math.h>       /* sqrt (cosine distance) */
#include <time.h>       /* time(): UC-2 breaker TTL clock */

#include "cuvs_pg_compat.h"
#if PG_VERSION_NUM >= 180000
#include "commands/explain_format.h"
#endif
#include "cuvs_wrapper.h"
#include "cuvs_cagra_pages.h"
#include "cuvs_cagra_history.h"
#include "cuvs_cagra_resident_supply.h"
#include "cuvs_cagra_pending_search.h"
#include "cuvs_hnsw_exact.h"
#include "cuvs_ipc.h"
#include "cuvs_util.h"
#include "cuvs_admission_contract.h"   /* CuvsAdmissionReason (UC-2 breaker reason) */
#include "cuvs_build_corpus.h"   /* ADR-057: leak-safe tiered build-corpus handoff */
#include "hnsw_export.h"
#include "cuvs_hnsw_scan.h"
#include "cuvs_rls.h"
#include "commands/progress.h"      /* PROGRESS_CREATEIDX_SUBPHASE */
#include "utils/backend_progress.h" /* pgstat_progress_update_param */
#include "pgstat.h"                 /* pgstat_count_index_scan */
#include "cuvs_hnsw_progress.h"
#include "cuvs_hnsw_build.h"
#include "cuvs_hnsw_build_common.h"
#include "cuvs_status_text.h"   /* I3-B status text parsing */
#include "cuvs_hnsw_disk_plan.h"
#include "common/relpath.h"         /* GetDatabasePath */
#include "access/xlog_internal.h"    /* XLOGDIR */
#include "cuvs_route_preflight.h"
#include "cuvs_vacuum_policy.h"   /* amvacuumcleanup: no compaction on ANALYZE */
#include "cuvs_cover_worker.h"    /* GUCs of the background recertification */
#include "cuvs_version.h"         /* PG_CUVS_VERSION */

#if PG_VERSION_NUM >= 180000
PG_MODULE_MAGIC_EXT(
    .name = "pg_cuvs",
    .version = PG_CUVS_VERSION
);
#else
PG_MODULE_MAGIC;
#endif

/* ----------------------------------------------------------------
 * Minimal pgvector Vector struct (avoids pgvector header dependency)
 * ---------------------------------------------------------------- */
typedef struct {
    int32  vl_len_;
    int16  dim;
    int16  unused;
    float  x[1];   /* flexible array */
} PgVector;

#define DatumGetPgVector(d)  ((PgVector *) PG_DETOAST_DATUM(d))

/* ----------------------------------------------------------------
 * GUCs
 * ---------------------------------------------------------------- */
bool  enable_cuvs                 = true;
bool  cuvs_debug                  = false;
/* ADR-075 Phase 2: use the measured physical cost formula when the hardware
 * profile is fully probed. Off → legacy heuristic constants (byte-identical). */
bool  enable_cuvs_phys_cost       = true;
static bool cuvs_hnsw_build_disk_check = true;  /* post-scan local disk refusal (53100) */
char *cuvs_socket_path            = NULL;
char *cuvs_index_dir              = NULL;
int   cuvs_daemon_uid             = -1;    /* #119: expected owner uid of cuvs.socket_path; -1 = no check */
int   cuvs_circuit_breaker_threshold = 3;
static int cuvs_circuit_breaker_transient_ttl_s = 30; /* UC-2: transient breaker half-open TTL */
int   cuvs_k                      = 100;   /* GPU top-k (pgvector ef_search analog) */
static bool cuvs_search_more      = false;
static int cuvs_search_more_max_components = CUVS_EXTRA_SEARCH_MAX_COMPONENTS;
static int cuvs_itopk_size        = 0;     /* CAGRA intermediate buffer floor; 0=legacy */
static int cuvs_search_width      = 0;     /* 0=SDK default */

static int cuvs_rmm_pool_mb       = 0;     /* show hook reads the daemon's applied value */
static int cuvs_rmm_pool_max_percent = 0;
static char *cuvs_rmm_pool_status = NULL;
int   cuvs_max_build_mem_mb       = 0;     /* 0 = auto (safety_ratio of the memory left, see cuvs_effective_build_cap_bytes); >0 = hard cap MB */
double cuvs_build_mem_safety_ratio = 0.5;  /* auto-limit fraction of the memory left */
double cuvs_max_stale_fraction     = 0.10; /* deleted-since-build fraction that reroutes to CPU */
int   cuvs_max_delta_rows          = 10000; /* pending-insert delta cap; 0 disables delta (Phase 3A) */
int   cuvs_delta_search_mode       = 0;    /* 0=auto, 1=cpu, 2=gpu (Phase 3A-3) */
int   cuvs_shard_count             = 0;    /* 0 = auto (Phase 3G); 1 = unsharded; >=2 = N GPU shards (Phase 3F) */
int   cuvs_shard_overfetch         = 0;    /* per-shard request k = k + this; recall slop at scale (Phase 3G) */
bool  cuvs_parallel_fanout         = true; /* dispatch shards concurrently in the daemon (Phase 3G) */
bool  cuvs_cpu_hnsw_fallback       = false; /* Phase 3I-1: prefer CPU HNSW over GPU CAGRA */
bool  cuvs_hnsw_connectivity_check = false; /* #203: post-build structural check of pg_cuvs_hnsw imports (hnsw_export.c) */
char *cuvs_snapshot_uri            = NULL;  /* "gs://bucket[/prefix]" — empty = disabled (Phase 3C) */
char *cuvs_cluster_id              = NULL;  /* multi-node identifier for GCS path (Phase 3C) */
char *cuvs_gcs_key_file            = NULL;  /* service account JSON path; "" = instance metadata (Phase 3C) */
int   cuvs_warmup_threads          = 2;    /* background download/load threads in daemon (Phase 3D) */
int   cuvs_search_mode             = 0;    /* 0=cagra (default), 1=brute_force (Phase 3L) */
int   cuvs_bf_precision            = 0;    /* 0=float32 (default), 1=float16 (Phase 3L) */
int   cuvs_bf_batch_wait_us        = 0;    /* daemon BF micro-batch window μs; 0=off (Phase 3L) */
int   cuvs_cagra_batch_wait_us     = 0;    /* daemon CAGRA micro-batch window μs; 0=off (#160) */
int   cuvs_max_batch_queries       = 1024; /* pg_cuvs_batch_search Q cap (Phase 3M) */
int   cuvs_rls_exact_chunk_keys    = CUVS_RLS_CHUNK_KEYS; /* TIDs per chunk of the row-level-security exact pass */
bool  cuvs_filtered_knn_hook_enabled = false; /* ADR-063 Option A custom scan hook */
/* Phase 4C: background auto-compaction */
bool   cuvs_auto_compact                = false;
int    cuvs_auto_compact_check_interval = 60;
double cuvs_auto_compact_threshold      = 0.10;
char  *cuvs_auto_compact_database       = NULL;
double cuvs_filter_auto_threshold = 0.0;     /* 3O: selectivity below which the approximate BITSET prefilter is used; 0 = always exact (ADR-082) */
double cuvs_stream_bf_selectivity_threshold = 0.004;  /* ADR-064: selectivity below which out-of-core stream BF is used; crossover vs D-wedge measured at ~0.004 (ADR-082); 0=off */
int    cuvs_stream_bf_chunk_vectors = 262144;       /* ADR-064: max vectors per GPU chunk (footprint knob) */
int   cuvs_ivfpq_n_probes          = 64;     /* 3P: IVF clusters probed per search (ivfpq AM) */
bool  cuvs_ivfpq_exact_rerank      = true;   /* exact .vectors rerank in daemon */
int   cuvs_extend_chunk_size       = 0;      /* 3Q: CAGRA extend max_chunk_size; 0 = auto */
double cuvs_compact_delete_ratio   = 0.10;   /* 3Q: auto-compact when dead/total >= this */
bool  cuvs_extend_sync             = false;  /* 3Q: reserved — passed to daemon in future */
/* ADR-073 B: transient no-index GPU brute-force routing. 0=off (default), 1=auto
 * (v1: behaves as off until Tier-2 calibration), 2=on (force the transient path). */
int   cuvs_gpu_bruteforce          = 0;
/* ADR-073 B: host-side hard cap (MB) on the per-query corpus the backend
 * materializes before H2D. Fail closed (ERROR) above this, before OOM. */
int   cuvs_gpu_bruteforce_max_mb   = 2048;

/* Enum option tables for the Phase 3L GUCs (string in SQL, mapped to int in C). */
static const struct config_enum_entry cuvs_search_mode_options[] = {
    {"cagra",       0, false},
    {"brute_force", 1, false},
    {NULL, 0, false}
};
static const struct config_enum_entry cuvs_bf_precision_options[] = {
    {"float32", 0, false},
    {"float16", 1, false},
    {NULL, 0, false}
};
/* Phase 3A delta search mode (string in SQL, mapped to int in C). */
static const struct config_enum_entry cuvs_delta_search_options[] = {
    {"auto", CUVS_DELTA_SEARCH_AUTO, false},   /* sent on the wire as is */
    {"cpu",  CUVS_DELTA_SEARCH_CPU,  false},
    {"gpu",  CUVS_DELTA_SEARCH_GPU,  false},
    {NULL, 0, false}
};
/* ADR-073 B: transient no-index GPU brute-force routing (string in SQL → int). */
static const struct config_enum_entry cuvs_gpu_bruteforce_options[] = {
    {"off",  0, false},
    {"auto", 1, false},
    {"on",   2, false},
    {NULL, 0, false}
};

/* ----------------------------------------------------------------
 * Last-search stats (process-local; one slot per backend)
 *
 * Populated on a successful search. For search_more, these describe the
 * verified initial request. Supplemental stats are available in EXPLAIN.
 * Exposed via pg_cuvs_last_search_* SQL functions and (when
 * cuvs.debug = on) via NOTICE messages that interleave with EXPLAIN
 * VERBOSE client output.
 * ---------------------------------------------------------------- */
static uint32_t cuvs_last_latency_us = 0;
static int32    cuvs_last_n_results = -1;        /* -1 = no scan yet */
static int32    cuvs_last_k_requested = 0;
static Oid      cuvs_last_index_oid = InvalidOid;
static uint32_t cuvs_last_metric    = 0;
#ifdef CUVS_PAGE_FORMAT
static uint64   cuvs_page_bad_slots;
#endif

void _PG_init(void);

/* ----------------------------------------------------------------
 * Phase 3G.1: notify the daemon to free + unlink a dropped index.
 *
 * PostgreSQL has no per-AM drop callback, so we chain object_access_hook to
 * observe DROP of a cagra index. We must NOT notify at drop-time (a rolled-back
 * DROP would destroy a still-live index's artifacts) — instead we record the
 * dropped index OIDs and fire cuvs_ipc_drop only at a COMMIT after which the index's pg_class row is gone (an ordinary DROP:
 * its own commit; DROP INDEX CONCURRENTLY: the commit that ends the command, see cuvs_xact_callback).
 * Daemon-down at commit is non-fatal: WARNING, and cleanup falls to a restart.
 *
 * ADR-060: each pending DROP remembers the subtransaction that observed it, and
 * a SubXactCallback discards drops whose subxact rolled back (ROLLBACK TO
 * savepoint) and reparents drops whose subxact committed. So
 * `SAVEPOINT s; DROP INDEX i; ROLLBACK TO s; COMMIT;` leaves i's artifacts
 * intact — matching PostgreSQL's own transactional outcome (i survives).
 * ---------------------------------------------------------------- */

/*
 * #77: surface a wire-protocol mismatch as an actionable error.
 *
 * The daemon refuses a frame whose magic/version does not match its own, which
 * means the .so and pg_cuvs_server were built from different revisions of
 * cuvs_ipc.h. Every path that would otherwise print a bare status number routes
 * through here first, so the operator gets the fix instead of "status 12".
 * No-op for any other status.
 */
void
cuvs_report_proto_mismatch(int rc)
{
    if (rc != CUVS_STATUS_PROTO_MISMATCH)
        return;
    ereport(ERROR,
            (errcode(ERRCODE_PROTOCOL_VIOLATION),
             errmsg("pg_cuvs: IPC protocol mismatch between the extension and "
                    "the GPU daemon"),
             errhint("The .so and pg_cuvs_server were built from different "
                     "revisions. Reinstall both together: make install && "
                     "make install-server, then restart the daemon.")));
}

/* ----------------------------------------------------------------
 * I3 admission rejections (v6 r18 C5, UC-2): the daemon's err_out becomes
 * the C5 errmsg/DETAIL/HINT with the per-reason SQLSTATE, and the last one
 * in this backend is kept for pg_cuvs_last_rejection().
 * ---------------------------------------------------------------- */
typedef struct CuvsLastRejection {
    bool                valid;
    CuvsAdmissionFields fields;
    const char         *requester;      /* BUILD, LOAD or SHARD */
    Oid                 index_oid;
    char                sqlstate[6];
    TimestampTz         at;
} CuvsLastRejection;

static CuvsLastRejection cuvs_last_rejection;

/* Same-DB index -> quote_qualified_identifier(schema, name). */
static int
cuvs_admission_index_name(void *ctx, uint32_t index_oid, char *buf, size_t cap)
{
    char *rel = get_rel_name((Oid) index_oid);
    char *nsp;

    (void) ctx;
    if (rel == NULL)
        return -1;
    nsp = get_namespace_name(get_rel_namespace((Oid) index_oid));
    if (nsp == NULL)
        return -1;
    snprintf(buf, cap, "%s", quote_qualified_identifier(nsp, rel));
    return 0;
}

/* C7 rule: the caller may unload an index it owns, or any as superuser. */
static int
cuvs_admission_can_unload(void *ctx, uint32_t db_oid, uint32_t index_oid)
{
    (void) ctx;
    if (superuser())
        return 1;
    if (db_oid != (uint32_t) MyDatabaseId || get_rel_name((Oid) index_oid) == NULL)
        return 0;
    return object_ownercheck(RelationRelationId, (Oid) index_oid, GetUserId()) ? 1 : 0;
}

/* The breaker consumes the same payload decoder as the error renderer. */
static CuvsAdmissionReason
cuvs_last_admission_reason(void)
{
    CuvsAdmissionFields fields;
    const char *raw = cuvs_ipc_last_err_out();
    return raw[0] && cuvs_admission_decode(raw, strlen(raw) + 1, &fields) == 0
        ? fields.reason : CUVS_ADMISSION_NONE;
}

/*
 * If the last daemon reply carried an admission payload, raise it as the C5
 * error and remember it; otherwise return so the caller keeps its legacy
 * message. obj is CAGRA, IVFPQ or LOAD; a payload with a shard number turns
 * CAGRA into SHARD. load_rel names the index for LOAD (may be NULL).
 */
static void
cuvs_report_admission_fields(const CuvsAdmissionFields *input,
                             CuvsAdmissionObject obj, Oid index_oid,
                             Relation load_rel, const char *extra_detail)
{
    CuvsAdmissionFields  f = *input;
    CuvsAdmissionCatalog cat;
    const char *state;
    char       *load_name = NULL;
    char        msg[CUVS_ADMISSION_MSG_BYTES];
    char        detail[CUVS_ADMISSION_MSG_BYTES];
    char        hint[CUVS_ADMISSION_MSG_BYTES];

    if (obj == CUVS_ADMISSION_OBJ_CAGRA && (f.present & CUVS_ADM_F_I))
        obj = CUVS_ADMISSION_OBJ_SHARD;
    if (load_rel != NULL)
        load_name = quote_qualified_identifier(
            get_namespace_name(RelationGetNamespace(load_rel)),
            RelationGetRelationName(load_rel));

    cat.my_db_oid = (uint32_t) MyDatabaseId;
    cat.superuser = superuser() ? 1 : 0;
    cat.index_name = cuvs_admission_index_name;
    cat.can_unload = cuvs_admission_can_unload;
    cat.ctx = NULL;
    state = cuvs_admission_format(&f, obj, load_name, &cat, msg, sizeof(msg),
                                  detail, sizeof(detail), hint, sizeof(hint));
    if (state == NULL)
        return;

    cuvs_last_rejection.valid = true;
    cuvs_last_rejection.fields = f;
    cuvs_last_rejection.requester = obj == CUVS_ADMISSION_OBJ_LOAD ? "LOAD"
                                  : obj == CUVS_ADMISSION_OBJ_SHARD ? "SHARD" : "BUILD";
    cuvs_last_rejection.index_oid = index_oid;
    strlcpy(cuvs_last_rejection.sqlstate, state, sizeof(cuvs_last_rejection.sqlstate));
    cuvs_last_rejection.at = GetCurrentTimestamp();

    ereport(ERROR,
            (errcode(MAKE_SQLSTATE(state[0], state[1], state[2], state[3], state[4])),
             errmsg("%s", msg),
             errdetail("%s%s%s", detail, extra_detail ? "; " : "",
                       extra_detail ? extra_detail : ""),
             errhint("%s", hint)));
}

static void
cuvs_report_admission(CuvsAdmissionObject obj, Oid index_oid, Relation load_rel)
{
    CuvsAdmissionFields fields;
    const char *payload = cuvs_ipc_last_err_out();
    if (payload[0] == '\0' ||
        cuvs_admission_decode(payload, strlen(payload) + 1, &fields) != 0)
        return;
    cuvs_report_admission_fields(&fields, obj, index_oid, load_rel, NULL);
}

/* A build or explicit load reply may carry up to three NOTICE/DETAIL pairs.
 * Consume them before any later IPC can replace the request-local fields. */
static char *
notice_index_name(const char *text, Oid oid)
{
    char old[32], name[CUVS_ADMISSION_MSG_BYTES];
    const char *at;
    at = strstr(text, "index ");
    if (at)
    {
        unsigned int db, victim;
        int consumed = 0;
        if (sscanf(at, "index %u:%u%n", &db, &victim, &consumed) == 2 &&
            db == (uint32_t)MyDatabaseId &&
            cuvs_admission_index_name(NULL, victim, name, sizeof(name)) == 0)
            return psprintf("%.*sindex %s%s", (int)(at - text), text, name, at + consumed);
        /* Never resolve another database's OID in the current catalog. */
        if (strchr(at, ':') && consumed > 0)
            return pstrdup(text);
    }
    snprintf(old, sizeof(old), "index %u", (uint32_t)oid);
    at = strstr(text, old);
    if (!at || cuvs_admission_index_name(NULL, (uint32_t)oid, name, sizeof(name)) != 0)
        return pstrdup(text);
    return psprintf("%.*s%s%s", (int)(at - text), text, name, at + strlen(old));
}

static void
cuvs_report_build_notice(Oid index_oid)
{
    const char *wire = cuvs_ipc_last_notice_out();
    CuvsNoticeBatch batch;
    if (!wire[0])
        return;
    if (cuvs_notice_decode(wire, CUVS_NOTICE_OUT_BYTES, &batch) != 0)
    {
        ereport(NOTICE, (errmsg("(+1 more)"),
                        errdetail("Complete NOTICE is in the daemon journal.")));
        return;
    }
    for (uint32_t i = 0; i < batch.count; i++)
    {
        char *message = notice_index_name(batch.pairs[i].message, index_oid);
        char *detail = notice_index_name(batch.pairs[i].detail, index_oid);
        if (!detail[0] && strncmp(message, "(+", 2) == 0)
        {
            pfree(detail);
            detail = pstrdup("Complete NOTICE is in the daemon journal.");
        }
        if (detail[0])
            ereport(NOTICE, (errmsg("%s", message), errdetail("%s", detail)));
        else
            ereport(NOTICE, (errmsg("%s", message)));
        pfree(message);
        pfree(detail);
    }
}

PG_FUNCTION_INFO_V1(pg_cuvs_last_rejection);

/* The last admission rejection of this backend as jsonb, or NULL. Backend
 * memory only (one entry, gone at session end); other-DB candidates are
 * reported by OID only, as in DETAIL. */
Datum
pg_cuvs_last_rejection(PG_FUNCTION_ARGS)
{
    const CuvsAdmissionFields *f = &cuvs_last_rejection.fields;
    StringInfoData j;

    if (!cuvs_last_rejection.valid)
        PG_RETURN_NULL();
    initStringInfo(&j);
    appendStringInfo(&j, "{\"reason\":\"%s\",\"sqlstate\":\"%s\",\"requester\":\"%s\","
                         "\"index_oid\":%u,\"at\":\"%s\",\"shard\":",
                     cuvs_admission_reason_name(f->reason), cuvs_last_rejection.sqlstate,
                     cuvs_last_rejection.requester, cuvs_last_rejection.index_oid,
                     timestamptz_to_str(cuvs_last_rejection.at));
    if (f->present & CUVS_ADM_F_I)
        appendStringInfo(&j, "%u", f->i);
    else
        appendStringInfoString(&j, "null");
    appendStringInfoString(&j, ",\"fields\":{");
    {
        bool first = true;
#define CUVS_J1(bit, key, v) \
        if (f->present & (bit)) { \
            appendStringInfo(&j, "%s\"" key "\":%u", first ? "" : ",", (v)); first = false; }
#define CUVS_J2(bit, key, a, b) \
        if (f->present & (bit)) { \
            appendStringInfo(&j, "%s\"" key "_mib\":%u,\"" key "_count\":%u", \
                             first ? "" : ",", (a), (b)); first = false; }
        CUVS_J1(CUVS_ADM_F_N, "need_mib", f->n);
        CUVS_J1(CUVS_ADM_F_F, "free_mib", f->f);
        CUVS_J1(CUVS_ADM_F_Q, "quota_mib", f->q);
        CUVS_J1(CUVS_ADM_F_P, "pending_mib", f->p);
        CUVS_J2(CUVS_ADM_F_H, "resident", f->h_mib, f->h_cnt);
        CUVS_J2(CUVS_ADM_F_E, "evictable", f->e_mib, f->e_cnt);
        CUVS_J2(CUVS_ADM_F_K, "pinned", f->k_mib, f->k_cnt);
        CUVS_J1(CUVS_ADM_F_L, "lw_ub_mib", f->l);
        CUVS_J1(CUVS_ADM_F_Y, "lw_pending_mib", f->y);
        CUVS_J1(CUVS_ADM_F_U, "phys_free_mib", f->u);
        CUVS_J1(CUVS_ADM_F_G, "host_guard_mib", f->g);
        CUVS_J1(CUVS_ADM_F_S, "self_resident_mib", f->s);
        CUVS_J1(CUVS_ADM_F_R, "reclaim_can_help", f->r);
        CUVS_J1(CUVS_ADM_F_D, "headroom_mib", f->d);
        CUVS_J1(CUVS_ADM_F_O, "pool_used_mib", f->o);
        if (f->present & CUVS_ADM_F_W)
        {
            appendStringInfo(&j, "%s\"wait\":%d", first ? "" : ",", f->w);
            first = false;
        }
#undef CUVS_J1
#undef CUVS_J2
    }
    appendStringInfoString(&j, "},\"candidates\":[");
    for (uint32_t c = 0; c < f->n_cand; c++)
        appendStringInfo(&j, "%s{\"db_oid\":%u,\"index_oid\":%u,\"mib\":%u,\"idle_s\":%d}",
                         c ? "," : "", f->cand[c].db_oid, f->cand[c].index_oid,
                         f->cand[c].mib, f->cand[c].idle_s);
    appendStringInfoString(&j, "]}");
    PG_RETURN_DATUM(DirectFunctionCall1(jsonb_in, CStringGetDatum(j.data)));
}

/* the catalog's identity of an index (its relfilenode and its table's) for the next daemon request about it (cuvs_ipc_set_index_identity: one
 * frame only). A build is made for it and a search, EXTEND or COMPACT is answered only by a build made for the same value. */
/* the relfilenode of the index's table now (relcache, no system call); 0 when it cannot be had. */
static uint32_t
cuvs_heap_rfn_of(Relation indexRel)
{
    uint32_t v = 0;
    Relation h;

    if (indexRel->rd_index == NULL)
        return 0;
    h = RelationIdGetRelation(indexRel->rd_index->indrelid);
    if (RelationIsValid(h))
    {
        v = (uint32_t) h->rd_rel->relfilenode;
        RelationClose(h);
    }
    return v;
}
static void
cuvs_identity_for(Oid index_oid, Relation indexRel)
{
    cuvs_ipc_set_index_identity((uint32_t) index_oid, (uint32_t) indexRel->rd_rel->relfilenode, cuvs_heap_rfn_of(indexRel));
}
void cuvs_identity_oid(Oid index_oid);
void
cuvs_identity_oid(Oid index_oid)
{
    Relation r = RelationIdGetRelation(index_oid);   /* relcache; the caller holds a lock on the index */
    if (RelationIsValid(r))
    {
        cuvs_identity_for(index_oid, r);
        RelationClose(r);
    }
}

static object_access_hook_type prev_object_access_hook = NULL;
static set_rel_pathlist_hook_type prev_set_rel_pathlist_hook = NULL; /* ADR-063 */
#if PG_VERSION_NUM >= 190000
static build_simple_rel_hook_type prev_build_simple_rel_hook = NULL;
#else
static get_relation_info_hook_type prev_get_relation_info_hook = NULL;
#endif
static planner_hook_type prev_planner_hook = NULL;
/* Backend-local planner scope. Never changes execution GUCs or caller identity. */
static bool cuvs_planning_short_fill_exact = false;
static IndexScanState *cuvs_short_fill_ann_scan = NULL;
typedef struct CuvsColdRead
{
    IndexScanState *ann;
    bool            use_exact;
} CuvsColdRead;
static CuvsColdRead *cuvs_cold_read = NULL;

static bool
cuvs_cold_read_allowed(IndexScanDesc scan)
{
    return cuvs_cold_read && cuvs_cold_read->ann->iss_ScanDesc == scan &&
        scan->heapRelation && scan->xs_snapshot && IsMVCCSnapshot(scan->xs_snapshot);
}

static Oid
cuvs_cold_read_table(IndexScanDesc scan)
{
    return cuvs_cold_read_allowed(scan) ? RelationGetRelid(scan->heapRelation) : InvalidOid;
}

static bool
cuvs_cold_read_requested(IndexScanDesc scan, int status)
{
    if (status != CUVS_STATUS_HNSW_COLD_EXACT || !cuvs_cold_read_allowed(scan))
        return false;
    cuvs_cold_read->use_exact = true;
    return true;
}

static PlannedStmt *cuvs_more_planner(Query *parse, const char *query_string,
                                     int cursor_options, ParamListInfo bound_params
#if PG_VERSION_NUM >= 190000
                                     , ExplainState *es
#endif
                                     );

#if PG_VERSION_NUM >= 190000
static void cuvs_exact_relation_info(PlannerInfo *root, RelOptInfo *rel,
                                     RangeTblEntry *rte);
#else
static void cuvs_exact_relation_info(PlannerInfo *root, Oid relation_oid,
                                     bool inhparent, RelOptInfo *rel);
#endif

/* Forward declarations for ADR-063 Option A custom scan (defined at file end). */
static void cuvs_filtered_set_rel_pathlist(PlannerInfo *root, RelOptInfo *rel,
                                            Index rti, RangeTblEntry *rte);
static void cuvs_dwedge_add_path(PlannerInfo *root, RelOptInfo *rel,
                                 Index rti, RangeTblEntry *rte);          /* ADR-063 */
static void cuvs_transient_bf_add_path(PlannerInfo *root, RelOptInfo *rel,
                                       Index rti, RangeTblEntry *rte);    /* ADR-073 B */
static int  cuvs_metric_from_order_op(Oid opno);   /* defined below; used by both hooks */
void cuvs_register_custom_scan(void);

/* A pending DROP and the subtransaction that observed it (ADR-060). */
typedef struct CuvsPendingDrop
{
    Oid              oid;
    SubTransactionId subid;
#ifdef CUVS_PAGE_FORMAT
    bool             page_format;
    /* Keep an overlong path overlong so the IPC layer can reject it. */
    char             index_dir[CUVS_PAGE_INDEX_DIR_SIZE + 1];
    uint64           reclaim_nonce;   /* a page-format rebuild without a graph: the commit asks the daemon to free the graphs
                                       * of any other index nonce (CUVS_OP_RECLAIM_PAGE_GRAPHS); 0 otherwise */
    uint64           pin_publish_nonce;
    bool             pin_publish_prepared;
#endif
    bool             row_left;   /* the index's pg_class row was still there at PRE_COMMIT (an internal commit of DROP INDEX CONCURRENTLY) */
    bool             empty_rebuild;   /* queued by a rebuild with no rows (to reclaim the old build), not by DROP; a later build
                                       * with rows in the same transaction takes it back */
    bool             fb_only;    /* non-daemon AM index: reclaim fallback slot on commit without sending daemon DROP IPC */
} CuvsPendingDrop;

static List *cuvs_pending_drops = NIL;   /* of CuvsPendingDrop*, in TopMemoryContext */
typedef struct CuvsPendingLegacyReindex
{
    Oid index;
    uint32_t old_rfn, new_rfn, heap_rfn;
    uint64_t xid;
    SubTransactionId subid;
    bool restore_pg_sidecars;
    bool discard_on_commit;
    struct CuvsPendingLegacyReindex *next;
} CuvsPendingLegacyReindex;

static CuvsPendingLegacyReindex *cuvs_pending_legacy_reindexes;
static bool cuvs_am_has_daemon_entry(Oid relam);
static bool cuvs_replay_legacy_reindex_rfn(Relation index, uint32_t expected_index_rfn);

/* These files are written by PostgreSQL, not by the daemon. Preserve
 * them below a PG-owned 0700 name before the daemon swaps the base. */
static const char *const legacy_pg_parts[] = {"delta", "deltaproof", "tombstone"};

#define CUVS_LEGACY_PG_MANIFEST_MAGIC 0x50474c524d4e4631ULL

typedef struct CuvsLegacyPgManifest {
    uint64_t magic;
    uint64_t xid;
    uint32_t db;
    uint32_t index;
    uint32_t old_rfn;
    uint32_t new_rfn;
    uint32_t heap_rfn;
    uint32_t present_mask;
} CuvsLegacyPgManifest;

#ifdef CUVS_TEST_HOOKS
static void
cuvs_test_latch_gate(const char *env_name)
{
    const char *dir = getenv(env_name);
    char armed[MAXPGPATH], entered[MAXPGPATH], release[MAXPGPATH];

    if (!dir || !dir[0])
        return;
    if (snprintf(armed, sizeof(armed), "%s/armed", dir) >= (int)sizeof(armed) ||
        snprintf(entered, sizeof(entered), "%s/entered", dir) >= (int)sizeof(entered) ||
        snprintf(release, sizeof(release), "%s/release", dir) >= (int)sizeof(release))
        return;
    if (rename(armed, entered) != 0)
        return;
    for (int i = 0; i < 500; i++)
    {
        if (access(release, F_OK) == 0)
            break;
        pg_usleep(20000L);
    }
}
#endif

static uint32_t
cuvs_legacy_xid_status(uint64_t xid)
{
    FullTransactionId full_xid = FullTransactionIdFromU64(xid);
    Datum value;
    char *status;
    uint32_t phase = 0;
    LOCAL_FCINFO(status_fcinfo, 1);

    if (!TransactionIdIsNormal(XidFromFullTransactionId(full_xid)) ||
        !FullTransactionIdPrecedes(full_xid, ReadNextFullTransactionId()))
        return 0;
    /* Use PostgreSQL's CLOG truncation and epoch checks. It returns NULL
     * when the full XID is too old to determine. */
    InitFunctionCallInfoData(*status_fcinfo, NULL, 1, InvalidOid, NULL, NULL);
    status_fcinfo->args[0].value = UInt64GetDatum(xid);
    status_fcinfo->args[0].isnull = false;
    value = pg_xact_status(status_fcinfo);
    if (status_fcinfo->isnull)
        return 0;
    status = TextDatumGetCString(value);
    if (strcmp(status, "committed") == 0)
        phase = CUVS_LEGACY_REINDEX_COMMIT;
    else if (strcmp(status, "aborted") == 0 ||
             (strcmp(status, "in progress") == 0 &&
              TransactionIdDidAbort(XidFromFullTransactionId(full_xid))))
        phase = CUVS_LEGACY_REINDEX_ABORT;
    pfree(status);
    return phase;
}

static void
cuvs_legacy_pg_archive(char *path, size_t n, Oid index, uint64_t xid)
{
    snprintf(path, n, "%s/.legacy-pg-reindex-%u-%u-%llu", cuvs_index_dir,
             MyDatabaseId, index, (unsigned long long)xid);
}

typedef struct CuvsLegacyPendingWrite {
    uint64_t xid;
    uint32_t old_rfn;
    uint32_t new_rfn;
    uint32_t heap_rfn;
    bool old_sharded;
} CuvsLegacyPendingWrite;

static void
cuvs_legacy_pg_pending_path(char *path, size_t len, Oid index)
{
    snprintf(path, len, "%s/.legacy-pg-reindex-%u-%u-current", cuvs_index_dir,
             MyDatabaseId, index);
}

static bool
cuvs_legacy_pg_pending_read(Oid index, CuvsLegacyPendingWrite *pending)
{
    char path[MAXPGPATH];
    struct stat st;
    int fd;
    bool ok;

    cuvs_legacy_pg_pending_path(path, sizeof(path), index);
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        st.st_size == sizeof(*pending) && pread(fd, pending, sizeof(*pending), 0) == sizeof(*pending) &&
        pending->xid != 0 && pending->old_rfn != 0 && pending->new_rfn != 0 && pending->heap_rfn != 0;
    close(fd);
    return ok;
}

static bool
cuvs_legacy_pg_sync_dir(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    bool ok;

    if (fd < 0)
        return false;
    ok = fsync(fd) == 0;
    close(fd);
    return ok;
}

static void
cuvs_legacy_pg_clear_dir(const char *dir)
{
    char path[MAXPGPATH];

    for (size_t i = 0; i < lengthof(legacy_pg_parts); i++)
    {
        snprintf(path, sizeof(path), "%s/%s", dir, legacy_pg_parts[i]);
        unlink(path);
        snprintf(path, sizeof(path), "%s/%s.restore", dir, legacy_pg_parts[i]);
        unlink(path);
    }
    snprintf(path, sizeof(path), "%s/pending.delta", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/sealed", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/manifest.tmp", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/manifest", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/restore.lock", dir);
    unlink(path);
    (void) rmdir(dir);
}

static void
cuvs_legacy_pg_clear(Oid index, uint64_t xid)
{
    char dir[MAXPGPATH], path[MAXPGPATH];
    CuvsLegacyPendingWrite pending;

    cuvs_legacy_pg_archive(dir, sizeof(dir), index, xid);
    cuvs_legacy_pg_clear_dir(dir);
    if (cuvs_legacy_pg_pending_read(index, &pending) && pending.xid == xid)
    {
        cuvs_legacy_pg_pending_path(path, sizeof(path), index);
        unlink(path);
    }
    (void) cuvs_legacy_pg_sync_dir(cuvs_index_dir);
}

/* Allocation-free sweep of every PG-owned legacy REINDEX journal for (db_oid, index).
 * Safe to invoke from XACT_EVENT_COMMIT (DROP INDEX or committed empty rebuild)
 * and pg_cuvs_gc_orphans(). */
static void
cuvs_legacy_pg_clear_any_db(uint32_t db_oid, Oid index)
{
    char prefix[128], full[MAXPGPATH];
    DIR *d;
    struct dirent *ent;
    bool removed = false;
    size_t plen;

    if (!cuvs_index_dir || !cuvs_index_dir[0])
        return;
    snprintf(prefix, sizeof(prefix), ".legacy-pg-reindex-%u-%u-", db_oid, index);
    plen = strlen(prefix);
    d = opendir(cuvs_index_dir);
    if (!d)
        return;
    while ((ent = readdir(d)) != NULL)
    {
        struct stat st;
        if (strncmp(ent->d_name, prefix, plen) != 0)
            continue;
        if (snprintf(full, sizeof(full), "%s/%s", cuvs_index_dir, ent->d_name) >= (int)sizeof(full))
            continue;
        if (lstat(full, &st) != 0 || st.st_uid != geteuid())
            continue;
        if (S_ISDIR(st.st_mode))
        {
            cuvs_legacy_pg_clear_dir(full);
            removed = true;
        }
        else if (S_ISREG(st.st_mode) && unlink(full) == 0)
            removed = true;
    }
    closedir(d);
    if (removed)
        (void) cuvs_legacy_pg_sync_dir(cuvs_index_dir);
}

static void
cuvs_legacy_pg_clear_any(Oid index)
{
    cuvs_legacy_pg_clear_any_db((uint32_t) MyDatabaseId, index);
}


static bool
cuvs_legacy_pg_preserve(Oid index, uint64_t xid, uint32_t old_rfn, uint32_t new_rfn, uint32_t heap_rfn)
{
    char dir[MAXPGPATH], from[MAXPGPATH], to[MAXPGPATH];
    struct stat st;
    uint32_t present_mask = 0;
    int fd;
    bool ok;

    cuvs_legacy_pg_archive(dir, sizeof(dir), index, xid);
    if (mkdir(dir, 0700) != 0)
        return false;
    for (size_t i = 0; i < lengthof(legacy_pg_parts); i++)
    {
        snprintf(from, sizeof(from), "%s/%u_%u.%s", cuvs_index_dir, MyDatabaseId, index, legacy_pg_parts[i]);
        snprintf(to, sizeof(to), "%s/%s", dir, legacy_pg_parts[i]);
        if (lstat(from, &st) != 0)
        {
            if (errno == ENOENT)
                continue;
            goto fail;
        }
        if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || link(from, to) != 0)
            goto fail;
        present_mask |= (1u << i);
    }
    snprintf(to, sizeof(to), "%s/restore.lock", dir);
    fd = open(to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        goto fail;
    close(fd);
    {
        CuvsLegacyPgManifest manifest = {
            .magic = CUVS_LEGACY_PG_MANIFEST_MAGIC,
            .xid = xid,
            .db = MyDatabaseId,
            .index = index,
            .old_rfn = old_rfn,
            .new_rfn = new_rfn,
            .heap_rfn = heap_rfn,
            .present_mask = present_mask
        };
        snprintf(from, sizeof(from), "%s/manifest.tmp", dir);
        snprintf(to, sizeof(to), "%s/manifest", dir);
        fd = open(from, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0)
            goto fail;
        ok = write(fd, &manifest, sizeof(manifest)) == sizeof(manifest) && fsync(fd) == 0;
        if (close(fd) != 0 || !ok || rename(from, to) != 0)
        {
            unlink(from);
            goto fail;
        }
    }
    if (!cuvs_legacy_pg_sync_dir(dir))
        goto fail;
    snprintf(from, sizeof(from), "%s/%u_%u.shards", cuvs_index_dir, MyDatabaseId, index);
    int shard_stat = lstat(from, &st);
    if (shard_stat != 0 && errno != ENOENT)
        goto fail;
    CuvsLegacyPendingWrite pending = {.xid = xid, .old_rfn = old_rfn, .new_rfn = new_rfn,
        .heap_rfn = heap_rfn, .old_sharded = shard_stat == 0};
    cuvs_legacy_pg_pending_path(from, sizeof(from), index);
    fd = open(from, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        goto fail;
    ok = write(fd, &pending, sizeof(pending)) == sizeof(pending) && fsync(fd) == 0;
    if (close(fd) == 0 && ok && cuvs_legacy_pg_sync_dir(cuvs_index_dir))
        return true;
    unlink(from);   /* This invocation created the failed record. */
fail:
    cuvs_legacy_pg_clear(index, xid);
    return false;
}

static bool
cuvs_legacy_pg_restore_file(const char *saved, const char *stage, const char *path, bool expected_present)
{
    struct stat st, canonical;

    if (!expected_present)
        return unlink(path) == 0 || errno == ENOENT;
    if (unlink(stage) != 0 && errno != ENOENT)
        return false;
#ifdef CUVS_TEST_HOOKS
    cuvs_test_latch_gate("CUVS_TEST_LEGACY_PG_RESTORE_GATE");
#endif
    if (link(saved, stage) != 0)
        return false;   /* expected_present: never unlink live sidecar on ENOENT */
    if (rename(stage, path) != 0)
    {
        unlink(stage);
        return false;
    }
    if (lstat(stage, &st) != 0)
        return errno == ENOENT;
    if (!S_ISREG(st.st_mode) || lstat(path, &canonical) != 0 ||
        st.st_dev != canonical.st_dev || st.st_ino != canonical.st_ino || unlink(stage) != 0)
        return false;
    return true;
}

/* Acquire the per-intent restore.lock without O_CREAT, verify lock inode, live
 * daemon intent, and manifest, then restore PG-owned sidecars once.
 * Returns:
 *   1: lock acquired (*lock_fd_out >= 0) and sidecars restored/synced; caller
 *      completes daemon ABORT, calls cuvs_legacy_pg_clear while holding
 *      *lock_fd_out, then closes *lock_fd_out.
 *   0: recovery already completed elsewhere (.legacy-reindex-* is ENOENT);
 *      live files were untouched and *lock_fd_out == -1.
 *  -1: busy (another backend holds restore.lock), corrupt/missing manifest,
 *      identity mismatch, or I/O error; caller must fence to exact heap. */
static int
cuvs_legacy_pg_restore_locked(Oid index, uint64_t xid, uint32_t expected_old_rfn,
                              uint32_t expected_new_rfn, uint32_t expected_heap_rfn,
                              int *lock_fd_out)
{
    char dir[MAXPGPATH], intent[MAXPGPATH], lock_path[MAXPGPATH], mpath[MAXPGPATH];
    char saved[MAXPGPATH], stage[MAXPGPATH], live[MAXPGPATH];
    struct stat st, fd_st, path_st;
    CuvsLegacyPgManifest manifest;
    int lock_fd = -1, mfd;
    bool ok;

    *lock_fd_out = -1;
    cuvs_legacy_pg_archive(dir, sizeof(dir), index, xid);
    snprintf(intent, sizeof(intent), "%s/.legacy-reindex-%u-%u", cuvs_index_dir, MyDatabaseId, index);
    snprintf(lock_path, sizeof(lock_path), "%s/restore.lock", dir);
    lock_fd = open(lock_path, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (lock_fd < 0)
    {
        if (errno == ENOENT && lstat(intent, &st) != 0 && errno == ENOENT)
            return 0;
        return -1;
    }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0)
    {
        close(lock_fd);
        return -1;
    }
    if (fstat(lock_fd, &fd_st) != 0 || !S_ISREG(fd_st.st_mode) || fd_st.st_uid != geteuid() ||
        lstat(lock_path, &path_st) != 0 ||
        fd_st.st_dev != path_st.st_dev || fd_st.st_ino != path_st.st_ino)
    {
        int saved_errno = errno;
        close(lock_fd);
        if (saved_errno == ENOENT && lstat(intent, &st) != 0 && errno == ENOENT)
            return 0;
        return -1;
    }
    if (lstat(intent, &st) != 0)
    {
        int saved_errno = errno;
        close(lock_fd);
        return saved_errno == ENOENT ? 0 : -1;
    }
    if (!S_ISDIR(st.st_mode))
    {
        close(lock_fd);
        return -1;
    }
    snprintf(mpath, sizeof(mpath), "%s/manifest", dir);
    mfd = open(mpath, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (mfd < 0)
    {
        close(lock_fd);
        return -1;
    }
    ok = fstat(mfd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        st.st_size == sizeof(manifest) &&
        pread(mfd, &manifest, sizeof(manifest), 0) == sizeof(manifest) &&
        manifest.magic == CUVS_LEGACY_PG_MANIFEST_MAGIC &&
        manifest.xid == xid && manifest.db == MyDatabaseId &&
        manifest.index == index && manifest.old_rfn == expected_old_rfn &&
        manifest.new_rfn == expected_new_rfn &&
        manifest.heap_rfn == expected_heap_rfn &&
        (manifest.present_mask & ~((1u << lengthof(legacy_pg_parts)) - 1u)) == 0;
    close(mfd);
    if (!ok)
    {
        close(lock_fd);
        return -1;
    }
    for (size_t i = 0; i < lengthof(legacy_pg_parts); i++)
    {
        bool expected_present = (manifest.present_mask & (1u << i)) != 0;
        snprintf(saved, sizeof(saved), "%s/%s", dir, legacy_pg_parts[i]);
        snprintf(stage, sizeof(stage), "%s/%s.restore", dir, legacy_pg_parts[i]);
        snprintf(live, sizeof(live), "%s/%u_%u.%s", cuvs_index_dir,
                 MyDatabaseId, index, legacy_pg_parts[i]);
        if (!cuvs_legacy_pg_restore_file(saved, stage, live, expected_present))
        {
            close(lock_fd);
            return -1;
        }
    }
    if (!cuvs_legacy_pg_sync_dir(cuvs_index_dir))
    {
        close(lock_fd);
        return -1;
    }
    *lock_fd_out = lock_fd;
    return 1;
}


static bool cuvs_index_sharded(Relation indexRel);

static void
cuvs_finish_legacy_reindex_entry(CuvsPendingLegacyReindex *pending, uint32_t phase)
{
    if (pending->discard_on_commit)
    {
        if (phase == CUVS_LEGACY_REINDEX_COMMIT)
        {
            int result = cuvs_ipc_legacy_reindex(cuvs_socket_path, CUVS_LEGACY_REINDEX_DISCARD,
                                                 MyDatabaseId, pending->index,
                                                 pending->new_rfn, pending->heap_rfn, pending->xid,
                                                 GetSystemIdentifier(), NULL, 0);
            if (result == CUVS_STATUS_OK && pending->xid != 0)
                cuvs_legacy_pg_clear(pending->index, pending->xid);
            else if (result != CUVS_STATUS_OK)
                elog(WARNING, "pg_cuvs: could not discard superseded legacy REINDEX intent for index %u",
                     pending->index);
        }
        pfree(pending);
        return;
    }
    int lock_fd = -1;
    if (phase == CUVS_LEGACY_REINDEX_ABORT && pending->restore_pg_sidecars)
    {
        int rrc = cuvs_legacy_pg_restore_locked(pending->index, pending->xid,
                                                pending->old_rfn, pending->new_rfn,
                                                pending->heap_rfn, &lock_fd);
        if (rrc == 0)
        {
            pfree(pending);
            return;
        }
        if (rrc < 0)
        {
            elog(WARNING, "pg_cuvs: could not restore PG-owned sidecars for legacy REINDEX abort on index %u",
                 pending->index);
            pfree(pending);
            return;
        }
    }
    int result = cuvs_ipc_legacy_reindex(cuvs_socket_path, phase, MyDatabaseId, pending->index,
                                         pending->new_rfn, pending->heap_rfn, pending->xid,
                                         GetSystemIdentifier(), NULL, 0);
    if (result == CUVS_STATUS_OK)
        cuvs_legacy_pg_clear(pending->index, pending->xid);
    else if (result != CUVS_STATUS_LEGACY_REINDEX_DEFERRED || phase != CUVS_LEGACY_REINDEX_ABORT)
        elog(WARNING, "pg_cuvs: legacy REINDEX outcome for index %u was not applied by the daemon",
             pending->index);
    if (lock_fd >= 0)
        close(lock_fd);
    pfree(pending);
}

static void
cuvs_finish_legacy_reindexes(XactEvent event)
{
    uint32_t phase;

    if (event == XACT_EVENT_COMMIT)
        phase = CUVS_LEGACY_REINDEX_COMMIT;
    else if (event == XACT_EVENT_ABORT)
        phase = CUVS_LEGACY_REINDEX_ABORT;
    else
        return;
    while (cuvs_pending_legacy_reindexes)
    {
        CuvsPendingLegacyReindex *pending = cuvs_pending_legacy_reindexes;
        cuvs_pending_legacy_reindexes = pending->next;
        cuvs_finish_legacy_reindex_entry(pending, phase);
    }
}

static void
cuvs_prepare_legacy_reindex(Oid index, uint32_t old_rfn, uint32_t new_rfn, uint32_t heap_rfn, bool restore_pg_sidecars)
{
    CuvsPendingLegacyReindex *pending;
    uint64_t xid;
    int rc;

    /* One active replacement per index in a transaction (top-level or savepoint).
     * Sequential replacements after ROLLBACK TO SAVEPOINT settle the aborted
     * subtransaction first; nested/duplicate REINDEX while one is still active
     * cannot stack a second backup generation. */
    for (pending = cuvs_pending_legacy_reindexes; pending; pending = pending->next)
        if (pending->index == index && !pending->discard_on_commit)
            ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                            errmsg("only one legacy REINDEX per index is supported in a transaction")));
    xid = U64FromFullTransactionId(GetCurrentFullTransactionId());
    /* Flush the transaction's WAL record (in REINDEX, pg_class already has a
     * record carrying this XID at XactLastRecEnd) before writing the intent so
     * an immediate crash after ROLLBACK cannot roll nextXid back and reuse the
     * same FullTransactionId. The LogLogicalMessage branch is a defensive
     * fallback only for callers where XactLastRecEnd is still invalid. */
    {
        XLogRecPtr lsn = XactLastRecEnd;
        if (lsn == InvalidXLogRecPtr)
#if PG_VERSION_NUM >= 170000
            lsn = LogLogicalMessage("pg_cuvs", "lr", 2, true, false);
#else
            lsn = LogLogicalMessage("pg_cuvs", "lr", 2, true);
#endif
        XLogFlush(lsn);
    }
    /* A previously retired generation can leave a PG-owned receipt if
     * its backend exited after daemon publication. Never replace an active one. */
    char intent[MAXPGPATH];
    struct stat existing;
    snprintf(intent, sizeof(intent), "%s/.legacy-reindex-%u-%u", cuvs_index_dir, MyDatabaseId, index);
    if (lstat(intent, &existing) != 0 && errno == ENOENT)
        cuvs_legacy_pg_clear_any(index);
    if (!cuvs_legacy_pg_preserve(index, xid, old_rfn, new_rfn, heap_rfn))
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("could not establish a writable legacy REINDEX recovery journal")));
    pending = MemoryContextAlloc(TopMemoryContext, sizeof(*pending));
    rc = cuvs_ipc_legacy_reindex(cuvs_socket_path, CUVS_LEGACY_REINDEX_PREPARE,
                                MyDatabaseId, index, new_rfn, heap_rfn, xid, GetSystemIdentifier(), NULL, 0);
    if (rc != CUVS_STATUS_OK)
    {
        cuvs_legacy_pg_clear(index, xid);
        pfree(pending);
        if (rc == CUVS_STATUS_NOT_FOUND)
            return;
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("could not preserve the prior legacy REINDEX generation")));
    }
    *pending = (CuvsPendingLegacyReindex) {.index = index, .old_rfn = old_rfn, .new_rfn = new_rfn,
        .heap_rfn = heap_rfn, .xid = xid, .subid = GetCurrentSubTransactionId(),
        .restore_pg_sidecars = restore_pg_sidecars,
        .discard_on_commit = false, .next = cuvs_pending_legacy_reindexes};
    cuvs_pending_legacy_reindexes = pending;
}

static void
cuvs_queue_legacy_discard(Oid index, uint32_t new_rfn, uint32_t heap_rfn, uint64_t prior_xid)
{
    SubTransactionId cur_subid = GetCurrentSubTransactionId();

    for (CuvsPendingLegacyReindex *p = cuvs_pending_legacy_reindexes; p; p = p->next)
    {
        if (p->index == index && p->discard_on_commit && p->subid == cur_subid)
        {
            p->new_rfn = new_rfn;
            p->heap_rfn = heap_rfn;
            if (prior_xid != 0)
                p->xid = prior_xid;
            return;
        }
    }
    CuvsPendingLegacyReindex *pending = MemoryContextAlloc(TopMemoryContext, sizeof(*pending));
    *pending = (CuvsPendingLegacyReindex) {.index = index, .old_rfn = 0, .new_rfn = new_rfn,
        .heap_rfn = heap_rfn, .xid = prior_xid, .subid = cur_subid,
        .restore_pg_sidecars = false,
        .discard_on_commit = true, .next = cuvs_pending_legacy_reindexes};
    cuvs_pending_legacy_reindexes = pending;
}

static void
cuvs_prepare_legacy_build(Relation heap, Relation index, Oid build_oid, bool concurrent)
{
    char path[MAXPGPATH], intent[MAXPGPATH];
    struct stat ist;
    unsigned saved_heap, saved_table, saved_index;
    bool is_cagra;
    bool own_pending = false;

    /* A replacement of the same legacy generation (cagra, flat, or ivfpq) can
     * retain the old build across both top-level and savepoint rollbacks. A
     * heap rewrite or a concurrent build uses the established catalog-identity
     * and heap fallback path. An index created in the same subtransaction has
     * no earlier subtransaction state to revert to. */
    if (concurrent || build_oid != RelationGetRelid(index) ||
        !cuvs_am_has_daemon_entry(index->rd_rel->relam) ||
        index->rd_createSubid == GetCurrentSubTransactionId() ||
        strcmp(cuvs_resolve_index_dir_rel(index), cuvs_index_dir) != 0)
        return;
    is_cagra = (index->rd_rel->relam == get_am_oid("cagra", true));
    for (CuvsPendingLegacyReindex *p = cuvs_pending_legacy_reindexes; p; p = p->next)
        if (p->index == build_oid && !p->discard_on_commit)
        {
            own_pending = true;
            break;
        }
    if (own_pending)
    {
        cuvs_prepare_legacy_reindex(build_oid, 0, index->rd_rel->relfilenode,
                                    heap->rd_rel->relfilenode, !is_cagra);
        return;
    }
    /* If a prior transaction crashed leaving an unsettled .legacy-reindex-*
     * intent on disk, settle it before preparing the new build (same heap), or
     * schedule commit-only discard if this transaction rewrote the heap. */
    snprintf(intent, sizeof(intent), "%s/.legacy-reindex-%u-%u", cuvs_index_dir, MyDatabaseId, build_oid);
    if (!own_pending && (lstat(intent, &ist) == 0 || errno != ENOENT))
    {
        CuvsLegacyPendingWrite prior;
        bool have_prior = cuvs_legacy_pg_pending_read(build_oid, &prior);
        if (have_prior && prior.heap_rfn == heap->rd_rel->relfilenode)
        {
            uint32_t prior_phase = cuvs_legacy_xid_status(prior.xid);
            uint32_t prior_rfn = prior_phase == CUVS_LEGACY_REINDEX_COMMIT ? prior.new_rfn :
                prior_phase == CUVS_LEGACY_REINDEX_ABORT ? prior.old_rfn : 0;
            if (!prior_rfn)
                ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                errmsg("could not settle prior legacy REINDEX recovery before REINDEX")));
            if (cuvs_replay_legacy_reindex_rfn(index, prior_rfn))
            {
                /* If the prior XID is finalized and the daemon is reachable, an
                 * unrecoverable PG archive (e.g. missing/damaged manifest) must not
                 * permanently wedge REINDEX: rebuild fresh from the heap and discard
                 * the broken journal when this REINDEX commits. */
                char desc[128], extra;
                unsigned q_old = 0, q_new = 0;
                unsigned long long q_xid = 0;
                int qrc = cuvs_ipc_legacy_reindex(cuvs_socket_path, CUVS_LEGACY_REINDEX_QUERY,
                                                  MyDatabaseId, build_oid, prior_rfn, prior.heap_rfn, 0,
                                                  GetSystemIdentifier(), desc, sizeof(desc));
                if (qrc == CUVS_STATUS_OK &&
                    sscanf(desc, "%u %u %llu %c", &q_old, &q_new, &q_xid, &extra) == 3 &&
                    q_xid == (unsigned long long)prior.xid)
                {
                    ereport(WARNING,
                            (errmsg("pg_cuvs: prior legacy REINDEX recovery journal for index \"%s\" "
                                    "could not be replayed; rebuilding fresh from heap",
                                    RelationGetRelationName(index))));
                    cuvs_queue_legacy_discard(build_oid, index->rd_rel->relfilenode,
                                              heap->rd_rel->relfilenode, prior.xid);
                    return;
                }
                ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                errmsg("could not settle prior legacy REINDEX recovery before REINDEX")));
            }
        }
        else if (have_prior && prior.heap_rfn != heap->rd_rel->relfilenode)
        {
            uint32_t prior_phase = cuvs_legacy_xid_status(prior.xid);
            /* If the prior transaction already committed, clear its obsolete
             * backup now so rolling back this heap-rewrite cannot leave a
             * COMMIT intent pointing at a superseded build. */
            if (prior_phase == CUVS_LEGACY_REINDEX_COMMIT &&
                cuvs_ipc_legacy_reindex(cuvs_socket_path, CUVS_LEGACY_REINDEX_COMMIT,
                                        MyDatabaseId, build_oid, prior.new_rfn,
                                        prior.heap_rfn, prior.xid, GetSystemIdentifier(),
                                        NULL, 0) == CUVS_STATUS_OK)
            {
                cuvs_legacy_pg_clear(build_oid, prior.xid);
                return;
            }
            cuvs_queue_legacy_discard(build_oid, index->rd_rel->relfilenode,
                                      heap->rd_rel->relfilenode, prior.xid);
            return;
        }
        else
        {
            FILE *rec;
            int cnt;
            snprintf(path, sizeof(path), "%s/%u_%u.relfilenode", cuvs_index_dir, MyDatabaseId, build_oid);
            rec = fopen(path, "r");
            cnt = rec ? fscanf(rec, "%u %u %u", &saved_heap, &saved_table, &saved_index) : 0;
            if (rec)
                fclose(rec);
            if (cnt == 3)
            {
                char desc[128], extra;
                unsigned q_old = 0, q_new = 0;
                unsigned long long q_xid = 0;
                uint64_t qx = 0;
                int qrc = cuvs_ipc_legacy_reindex(cuvs_socket_path, CUVS_LEGACY_REINDEX_QUERY,
                                                  MyDatabaseId, build_oid, saved_index, saved_heap, 0,
                                                  GetSystemIdentifier(), desc, sizeof(desc));
                if (qrc == CUVS_STATUS_OK &&
                    sscanf(desc, "%u %u %llu %c", &q_old, &q_new, &q_xid, &extra) == 3)
                    qx = (uint64_t)q_xid;
                if (saved_heap != heap->rd_rel->relfilenode)
                {
                    cuvs_queue_legacy_discard(build_oid, index->rd_rel->relfilenode,
                                              heap->rd_rel->relfilenode, qx);
                    return;
                }
                if (qx != 0 && cuvs_legacy_xid_status(qx) != 0)
                {
                    ereport(WARNING,
                            (errmsg("pg_cuvs: prior legacy REINDEX recovery journal for index \"%s\" "
                                    "is missing its PG receipt; rebuilding fresh from heap",
                                    RelationGetRelationName(index))));
                    cuvs_queue_legacy_discard(build_oid, index->rd_rel->relfilenode,
                                              heap->rd_rel->relfilenode, qx);
                    return;
                }
            }
            ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                            errmsg("could not settle prior legacy REINDEX recovery before REINDEX")));
        }
    }
    /* WBS 1.3.19: a sharded-to-sharded REINDEX preserves the fixed-name
     * generation in place and publishes into an immutable *.generations/g<rfn>
     * directory, so it does not use the in-place .legacy-reindex journal. */
    if (is_cagra && cuvs_shard_count >= 2)
    {
        struct stat sh_st;
        snprintf(path, sizeof(path), "%s/%u_%u.shards", cuvs_index_dir, MyDatabaseId, build_oid);
        if (lstat(path, &sh_st) == 0)
            return;
    }
    snprintf(path, sizeof(path), "%s/%u_%u.relfilenode", cuvs_index_dir, MyDatabaseId, build_oid);
    FILE *record = fopen(path, "r");
    if (!record)
        return;
    int count = fscanf(record, "%u %u %u", &saved_heap, &saved_table, &saved_index);
    fclose(record);
    if (count == 3 && saved_index && saved_index != index->rd_rel->relfilenode &&
        saved_heap == heap->rd_rel->relfilenode && saved_table == RelationGetRelid(heap))
        cuvs_prepare_legacy_reindex(build_oid, saved_index, index->rd_rel->relfilenode,
                                    heap->rd_rel->relfilenode, !is_cagra);
}

static void cuvs_empty_rebuild(Relation indexRel);   /* defined after cuvs_mark_index_stale */
static void cuvs_empty_rebuild_cancel(Oid oid);
#ifdef CUVS_PAGE_FORMAT
static void cuvs_page_empty_rebuild(Relation indexRel);
static void cuvs_page_queue_pin_publication(Relation indexRel);
#endif

/* the access methods whose indexes have a daemon entry (a GPU handle or cache) and files in index_dir, as one table. The DROP
 * notice and the planner's "has a pg_cuvs vector index" test read it; an access method added to pg_cuvs that keeps daemon state is
 * added here once. pg_cuvs_hnsw is not in it: its index lives in PostgreSQL pages and the daemon keeps nothing for it. */
static const char *const cuvs_daemon_entry_ams[] = {"cagra", "ivfpq", "flat"};

static bool
cuvs_am_has_daemon_entry(Oid relam)
{
    if (!OidIsValid(relam))
        return false;
    for (size_t i = 0; i < lengthof(cuvs_daemon_entry_ams); i++)
        if (relam == get_am_oid(cuvs_daemon_entry_ams[i], true))
            return true;
    return false;
}

/* Every pg_cuvs index AM, including AMs without daemon state (pg_cuvs_hnsw),
 * so fallback-slot reclamation on DROP is decoupled from daemon IPC cleanup. */
static bool
cuvs_am_tracks_fallback(Oid relam)
{
    if (!OidIsValid(relam))
        return false;
    return cuvs_am_has_daemon_entry(relam) ||
        relam == get_am_oid("pg_cuvs_hnsw", true);
}

static void cuvs_note_inplace_truncate(Oid relid);

/* Tracks index_create()'s OAT_POST_CREATE right before index_build() so
 * empty ambuild() recognizes CREATE INDEX (including partitions, ATTACH
 * PARTITION, and triggers) without ProcessUtility_hook or ActivePortal. */
static Oid              cuvs_post_create_oid = InvalidOid;
static CommandId        cuvs_post_create_cid = InvalidCommandId;
static SubTransactionId cuvs_post_create_subid = InvalidSubTransactionId;

/* Set on XACT_EVENT_PRE_COMMIT and cleared on COMMIT/ABORT/PREPARE.
 * PreCommit_on_commit_actions() (ON COMMIT DELETE ROWS) runs after
 * XACT_EVENT_PRE_COMMIT, whereas no user TRUNCATE can run there. */
static bool             cuvs_in_pre_commit = false;
static Oid              cuvs_pending_db_drop = InvalidOid;

static bool cuvs_fb_has_index(Oid db_oid, Oid index_oid);
static void cuvs_fb_clear_index(Oid db_oid, Oid index_oid);
static void cuvs_fb_clear_database(Oid db_oid);

static void
cuvs_object_access(ObjectAccessType access, Oid classId, Oid objectId,
                   int subId, void *arg)
{
    CommandId post_create_cid = InvalidCommandId;

    if (access == OAT_POST_CREATE && classId == RelationRelationId && subId == 0)
        post_create_cid = GetCurrentCommandId(false);

    if (prev_object_access_hook)
        prev_object_access_hook(access, classId, objectId, subId, arg);

    if (access == OAT_POST_CREATE && classId == RelationRelationId && subId == 0)
    {
        cuvs_post_create_oid = objectId;
        cuvs_post_create_cid = post_create_cid;
        cuvs_post_create_subid = GetCurrentSubTransactionId();
        return;
    }

    if (access == OAT_TRUNCATE && classId == RelationRelationId && subId == 0)
    {
        cuvs_note_inplace_truncate(objectId);
        return;
    }

    if (access == OAT_DROP && classId == DatabaseRelationId && subId == 0)
    {
        cuvs_pending_db_drop = objectId;
        return;
    }

    if (access == OAT_DROP && classId == RelationRelationId && subId == 0)
    {
        HeapTuple tup = SearchSysCache1(RELOID, ObjectIdGetDatum(objectId));
        if (HeapTupleIsValid(tup))
        {
            Form_pg_class cf = (Form_pg_class) GETSTRUCT(tup);
            /* Every index with daemon state notifies the daemon on commit; any
             * other pg_cuvs AM or any index holding a fallback slot queues an
             * fb_only drop so its shared-memory fallback slot is reclaimed too. */
            if (cf->relkind == RELKIND_INDEX)
            {
                bool daemon_entry = cuvs_am_has_daemon_entry(cf->relam);
                bool fb_only = !daemon_entry &&
                    (cuvs_am_tracks_fallback(cf->relam) ||
                     cuvs_fb_has_index(MyDatabaseId, objectId));

                if (daemon_entry || fb_only)
                {
                    CuvsPendingDrop pending = {
                        .oid = objectId, .subid = GetCurrentSubTransactionId(),
                        .empty_rebuild = false, .fb_only = fb_only
                    };
                    MemoryContext old;
                    CuvsPendingDrop *pd;

#ifdef CUVS_PAGE_FORMAT
                    if (daemon_entry && cf->relam == get_am_oid("cagra", true))
                    {
                        /* The deletion path already holds a lock on the index.
                         * Read reloptions before the catalog entry is removed. */
                        Relation index = try_index_open(objectId, NoLock);

                        if (index != NULL)
                        {
                            pending.page_format = cuvs_cagra_has_pages(index);
                            if (pending.page_format)
                                strlcpy(pending.index_dir, cuvs_resolve_index_dir_rel(index),
                                        sizeof(pending.index_dir));
                            index_close(index, NoLock);
                        }
                    }
#endif
                    old = MemoryContextSwitchTo(TopMemoryContext);
                    pd = palloc(sizeof(*pd));
                    *pd = pending;
                    cuvs_pending_drops = lappend(cuvs_pending_drops, pd);
                    MemoryContextSwitchTo(old);
                }
            }
            ReleaseSysCache(tup);
        }
    }
}

#ifdef CUVS_PAGE_FORMAT
static int
cuvs_page_pin_publication(const CuvsPendingDrop *pending, uint32 phase)
{
    CuvsPageReclaimRequest request = {
        .system_identifier = GetSystemIdentifier(), .index_nonce = pending->pin_publish_nonce,
    };
    return cuvs_ipc_page_pin_publication(cuvs_socket_path, MyDatabaseId, pending->oid, phase, &request);
}
#endif

/* heap_truncate_one_rel and ON COMMIT DELETE ROWS can erase block zero
 * in place before calling ambuild. Remember only that the file was sharded,
 * never a permission to refill. In-place resets of permanent files are
 * confined to the creating transaction. Temp indexes can outlive it. */
typedef struct CuvsLocalShard
{
    Oid oid;
    RelFileLocator locator;
    SubTransactionId subid;
    bool local;
    bool committed;
    bool keep;
} CuvsLocalShard;

static List *cuvs_local_shards;

/* Captures an existing policy page right before ExecuteTruncateGuts() ->
 * heap_truncate_one_rel() -> RelationTruncate(index, 0) wipes block zero of
 * a pre-existing physical index file (e.g. ALTER TABLE SET TABLESPACE +
 * TRUNCATE in the same subtransaction). */
typedef struct CuvsTruncatePolicy
{
    Oid oid;
    RelFileLocator locator;
    uint32 policy;
    SubTransactionId subid;
} CuvsTruncatePolicy;

static List *cuvs_truncate_policies;

static uint32
cuvs_take_truncate_policy(Oid oid, RelFileLocator locator)
{
    ListCell *cell;

    foreach(cell, cuvs_truncate_policies)
    {
        CuvsTruncatePolicy *p = (CuvsTruncatePolicy *) lfirst(cell);

        if (p->oid == oid && RelFileLocatorEquals(p->locator, locator))
        {
            uint32 policy = p->policy;

            cuvs_truncate_policies = foreach_delete_current(cuvs_truncate_policies, cell);
            pfree(p);
            return policy;
        }
    }
    return 0;
}

static bool
cuvs_local_shard(Oid oid, RelFileLocator locator)
{
    ListCell *cell;

    foreach(cell, cuvs_local_shards)
    {
        CuvsLocalShard *s = lfirst(cell);

        if (s->oid == oid && RelFileLocatorEquals(s->locator, locator))
            return true;
    }
    return false;
}

static void
cuvs_shard_xact(XactEvent event)
{
    ListCell *cell;

    foreach(cell, cuvs_local_shards)
    {
        CuvsLocalShard *s = lfirst(cell);

        if (event == XACT_EVENT_PRE_COMMIT && s->local)
        {
            HeapTuple t = SearchSysCache1(RELOID, ObjectIdGetDatum(s->oid));

            s->keep = HeapTupleIsValid(t) &&
                ((Form_pg_class) GETSTRUCT(t))->relfilenode == s->locator.relNumber;
            if (HeapTupleIsValid(t))
                ReleaseSysCache(t);
        }
        if (event == XACT_EVENT_COMMIT && s->keep)
        {
            s->committed = true;
            s->subid = InvalidSubTransactionId;
        }
        else if (event == XACT_EVENT_COMMIT || event == XACT_EVENT_PREPARE ||
                 (event == XACT_EVENT_ABORT && !s->committed))
        {
            cuvs_local_shards = foreach_delete_current(cuvs_local_shards, cell);
            pfree(s);
        }
    }
}

static void
cuvs_xact_callback(XactEvent event, void *arg)
{
    if (event == XACT_EVENT_PRE_COMMIT || event == XACT_EVENT_PARALLEL_PRE_COMMIT)
        cuvs_in_pre_commit = true;
    else if (event == XACT_EVENT_COMMIT || event == XACT_EVENT_ABORT ||
             event == XACT_EVENT_PREPARE ||
             event == XACT_EVENT_PARALLEL_COMMIT ||
             event == XACT_EVENT_PARALLEL_ABORT)
    {
        cuvs_in_pre_commit = false;
        cuvs_post_create_oid = InvalidOid;
        cuvs_post_create_cid = InvalidCommandId;
        cuvs_post_create_subid = InvalidSubTransactionId;
        if (cuvs_truncate_policies != NIL)
        {
            list_free_deep(cuvs_truncate_policies);
            cuvs_truncate_policies = NIL;
        }
    }

    if (event == XACT_EVENT_PRE_PREPARE && cuvs_pending_legacy_reindexes)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("transactional legacy REINDEX does not support prepared transactions")));
    cuvs_finish_legacy_reindexes(event);
    cuvs_shard_xact(event);
    if (cuvs_pending_db_drop != InvalidOid)
    {
        if (event == XACT_EVENT_COMMIT)
        {
            cuvs_fb_clear_database(cuvs_pending_db_drop);
            cuvs_pending_db_drop = InvalidOid;
        }
        else if (event == XACT_EVENT_ABORT || event == XACT_EVENT_PREPARE)
            cuvs_pending_db_drop = InvalidOid;
    }
    if (cuvs_pending_drops == NIL)
        return;

    /* DROP INDEX CONCURRENTLY runs the drop hook in its first transaction and commits twice before the index's pg_class row is
     * deleted (index_drop with concurrent = true); between those commits it waits for older transactions, which may still scan the
     * index. A drop whose row is still visible at PRE_COMMIT (the catalog can be read here, not at COMMIT) is therefore kept past this
     * commit; it is sent at the commit that deletes the row. An ordinary DROP deletes the row in its own transaction, so it is sent at
     * its commit as before. If DIC fails after its first commit, the abort discards the kept drop: the index stays in the catalog
     * (invalid) and a later DROP INDEX notifies the daemon. */
    if (event == XACT_EVENT_PRE_COMMIT)
    {
        ListCell *lc;
        foreach(lc, cuvs_pending_drops)
        {
            CuvsPendingDrop *pd = (CuvsPendingDrop *) lfirst(lc);
#ifdef CUVS_PAGE_FORMAT
            if (pd->pin_publish_nonce)
            {
                Relation index = try_relation_open(pd->oid, NoLock);
                CuvsCagraMeta meta;
                bool current = index && cuvs_cagra_has_pages(index) &&
                    cuvs_cagra_read_meta(index, &meta) && meta.index_nonce == pd->pin_publish_nonce;
                if (index)
                    relation_close(index, NoLock);

                /* Only the final incarnation of an index in this transaction
                 * can inherit the old pin. Others can remain ordinary cache. */
                if (current)
                {
                    pd->pin_publish_prepared = true;
                    if (cuvs_page_pin_publication(pd, CUVS_PAGE_PIN_PREPARE) != CUVS_STATUS_OK)
                        ereport(ERROR,
                                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                 errmsg("could not preserve the page-format index pin for REINDEX"),
                                 errhint("Retry once the new graph fits the pin budget, or unpin the old graph before rebuilding.")));
                }
                continue;
            }
#endif
            /* A rebuild with no rows keeps its index in the catalog and reclaims the old build at this commit. */
            pd->row_left = !pd->empty_rebuild &&
                SearchSysCacheExists1(RELOID, ObjectIdGetDatum(pd->oid));
        }
        return;
    }

    if (event == XACT_EVENT_COMMIT)
    {
        ListCell *lc;

        /* The commit is already recorded, and an ERROR here (an allocation failure, say) would abort a committed transaction, so
         * this loop allocates nothing: the drops kept for the next transaction stay in the list and the sent ones are removed. */
        foreach(lc, cuvs_pending_drops)
        {
            CuvsPendingDrop *pd = (CuvsPendingDrop *) lfirst(lc);
            int rc;
            if (pd->row_left)
            {
                /* the index is still in the catalog; it belongs to the next top transaction now. */
                pd->row_left = false;
                pd->subid = TopSubTransactionId;
                continue;
            }
            if (pd->fb_only)
            {
                cuvs_fb_clear_index(MyDatabaseId, pd->oid);
                cuvs_pending_drops = foreach_delete_current(cuvs_pending_drops, lc);
                pfree(pd);
                continue;
            }
#ifdef CUVS_PAGE_FORMAT
            if (pd->pin_publish_nonce)
            {
                if (pd->pin_publish_prepared)
                    (void) cuvs_page_pin_publication(pd, CUVS_PAGE_PIN_COMMIT);
                cuvs_pending_drops = foreach_delete_current(cuvs_pending_drops, lc);
                pfree(pd);
                continue;
            }
            if (pd->reclaim_nonce)
            {
                CuvsPageReclaimRequest reclaim = {
                    .system_identifier = GetSystemIdentifier(), .index_nonce = pd->reclaim_nonce
                };

                /* The old graphs cannot answer (their nonce is not the index's); a failure only leaves them to eviction. */
                (void) cuvs_ipc_reclaim_page_graphs(cuvs_socket_path, MyDatabaseId, pd->oid, &reclaim);
                cuvs_pending_drops = foreach_delete_current(cuvs_pending_drops, lc);
                pfree(pd);
                continue;
            }
            if (pd->page_format)
            {
                cuvs_fb_clear_index(MyDatabaseId, pd->oid);
                rc = cuvs_ipc_drop_pages(cuvs_socket_path, MyDatabaseId, pd->oid, pd->index_dir);
                if (rc != CUVS_STATUS_OK)
                    ereport(WARNING,
                            (errmsg("pg_cuvs: daemon page-format DROP-notify failed for index %u (status %d)",
                                    pd->oid, rc),
                             errhint("Check the daemon and the index directory; cached artifacts may remain.")));
                cuvs_pending_drops = foreach_delete_current(cuvs_pending_drops, lc);
                pfree(pd);
                continue;
            }
#endif
            if (!pd->empty_rebuild)
                cuvs_fb_clear_index(MyDatabaseId, pd->oid);
            rc = cuvs_ipc_drop(cuvs_socket_path, MyDatabaseId, pd->oid);
            if (rc == CUVS_STATUS_OK || !pd->empty_rebuild)
                cuvs_legacy_pg_clear_any(pd->oid);
            if (rc != CUVS_STATUS_OK && !pd->empty_rebuild)   /* an old build left by a rebuild with no rows is not used (its
                                            * record no longer matches); it is only not reclaimed until REINDEX */
                ereport(WARNING,
                        (errmsg("pg_cuvs: daemon DROP-notify failed for index %u (status %d)",
                                pd->oid, rc),
                         errhint("GPU VRAM/artifacts for the dropped index may persist; "
                                 "a daemon restart will NOT clean them (it reloads them as "
                                 "zombies). Run SELECT pg_cuvs_gc_orphans(true); to reclaim "
                                 "them, or follow the manual cleanup in ops-gpu-playbook.")));
            cuvs_pending_drops = foreach_delete_current(cuvs_pending_drops, lc);
            pfree(pd);
        }
        return;
    }

    /* Clear on ABORT or PREPARE (COMMIT returned above with only the drops it keeps). */
    if (event == XACT_EVENT_ABORT || event == XACT_EVENT_PREPARE)
    {
#ifdef CUVS_PAGE_FORMAT
        ListCell *lc;
        foreach(lc, cuvs_pending_drops)
        {
            CuvsPendingDrop *pd = (CuvsPendingDrop *) lfirst(lc);
            if (pd->pin_publish_prepared)
                (void) cuvs_page_pin_publication(pd, CUVS_PAGE_PIN_ABORT);
        }
#endif
        list_free_deep(cuvs_pending_drops);   /* frees the CuvsPendingDrop structs too */
        cuvs_pending_drops = NIL;
    }
}

/* ADR-060: a DROP collected inside a subtransaction follows that subxact's fate.
 * On ABORT (ROLLBACK TO savepoint, error rollback of a subxact) discard its
 * drops — the index is still live. On COMMIT (RELEASE SAVEPOINT) reparent its
 * drops to the parent subxact so they survive until the parent resolves; only a
 * fully-committed top transaction fires cuvs_ipc_drop. */
static void
cuvs_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
                      SubTransactionId parentSubid, void *arg)
{
    ListCell *lc;

    if (event == SUBXACT_EVENT_ABORT_SUB)
    {
        if (cuvs_post_create_subid == mySubid)
        {
            cuvs_post_create_oid = InvalidOid;
            cuvs_post_create_cid = InvalidCommandId;
            cuvs_post_create_subid = InvalidSubTransactionId;
        }
        foreach(lc, cuvs_local_shards)
        {
            CuvsLocalShard *s = (CuvsLocalShard *) lfirst(lc);

            if (!s->committed && s->subid == mySubid)
            {
                cuvs_local_shards = foreach_delete_current(cuvs_local_shards, lc);
                pfree(s);
            }
        }
        foreach(lc, cuvs_truncate_policies)
        {
            CuvsTruncatePolicy *p = (CuvsTruncatePolicy *) lfirst(lc);

            if (p->subid == mySubid)
            {
                cuvs_truncate_policies = foreach_delete_current(cuvs_truncate_policies, lc);
                pfree(p);
            }
        }
        foreach(lc, cuvs_pending_drops)
        {
            CuvsPendingDrop *pd = (CuvsPendingDrop *) lfirst(lc);
            if (pd->subid == mySubid)
            {
                pfree(pd);
                cuvs_pending_drops = foreach_delete_current(cuvs_pending_drops, lc);
            }
        }
        for (CuvsPendingLegacyReindex **pp = &cuvs_pending_legacy_reindexes; *pp; )
        {
            CuvsPendingLegacyReindex *pending = *pp;
            if (pending->subid == mySubid)
            {
                *pp = pending->next;
                cuvs_finish_legacy_reindex_entry(pending, CUVS_LEGACY_REINDEX_ABORT);
            }
            else
                pp = &pending->next;
        }
    }
    else if (event == SUBXACT_EVENT_COMMIT_SUB)
    {
        if (cuvs_post_create_subid == mySubid)
            cuvs_post_create_subid = parentSubid;
        foreach(lc, cuvs_local_shards)
        {
            CuvsLocalShard *s = (CuvsLocalShard *) lfirst(lc);

            if (!s->committed && s->subid == mySubid)
                s->subid = parentSubid;
        }
        foreach(lc, cuvs_truncate_policies)
        {
            CuvsTruncatePolicy *p = (CuvsTruncatePolicy *) lfirst(lc);

            if (p->subid == mySubid)
                p->subid = parentSubid;
        }
        foreach(lc, cuvs_pending_drops)
        {
            CuvsPendingDrop *pd = (CuvsPendingDrop *) lfirst(lc);
            if (pd->subid == mySubid)
                pd->subid = parentSubid;   /* drop now owned by the parent subxact */
        }
        for (CuvsPendingLegacyReindex *pending = cuvs_pending_legacy_reindexes;
             pending; pending = pending->next)
        {
            if (pending->subid == mySubid)
                pending->subid = parentSubid;
        }
    }
}

/* ----------------------------------------------------------------
 * ADR-045: per-index "index_dir" reloption.
 *
 * CAGRA artifacts (.tids/.cagra/.delta/.tombstone/...) are keyed only by
 * (db_oid, index_oid); the sole variable in their path is the directory, which
 * was historically resolved from the per-session cuvs.index_dir GUC. A backend
 * that did not SET the same value resolved a different path, so the planner
 * gates failed to find the artifact and silently routed to seqscan. Recording
 * the directory in the index's reloptions makes it catalog-durable and
 * cross-backend stable: every backend resolves the build-time directory
 * regardless of its session GUC. Mirrors the pg_cuvs_hnsw reloptions machinery
 * (hnsw_export.c). The option is build-time-immutable -> AccessExclusiveLock.
 * ---------------------------------------------------------------- */
/* LAYOUT CONTRACT: index_dir_offset MUST be the first field after vl_len_ in
 * EVERY AM options struct that cuvs_reloption_index_dir() can be handed —
 * cagra, flat, ivfpq — because that reader casts any AM's rd_options to
 * CuvsCagraOptions. #151: CuvsIvfPqOptions once put n_lists there, so an
 * `n_lists` value was read as a string offset and every WITH-clause ivfpq index
 * resolved a garbage artifact directory. */
typedef struct CuvsCagraOptions
{
    int32 vl_len_;          /* varlena header — do not access directly */
    int   index_dir_offset; /* relopt string offset; 0 = option absent */
    /* 3R: CAGRA build params. ints carry their default when the option is
     * absent; build_algo is a string offset (0 = absent = auto). */
    int   graph_degree;
    int   intermediate_graph_degree;
    int   build_algo_offset;
} CuvsCagraOptions;

static relopt_kind cuvs_cagra_relopt_kind;

/* 3R: validate the build_algo string reloption at DDL time (fail-closed on typo). */
static void
cuvs_validate_build_algo(const char *value)
{
    if (value == NULL || value[0] == '\0')
        return;   /* absent -> auto */
    if (strcmp(value, "auto") != 0 &&
        strcmp(value, "ivf_pq") != 0 &&
        strcmp(value, "nn_descent") != 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_cuvs: invalid build_algo \"%s\"", value),
                 errhint("Valid values: auto, ivf_pq, nn_descent.")));
}

/* One-time relopt registration; called from _PG_init. */
static void
cuvs_cagra_init_reloptions(void)
{
    cuvs_cagra_relopt_kind = add_reloption_kind();
    add_string_reloption(cuvs_cagra_relopt_kind, "index_dir",
                         "Directory holding this CAGRA index's artifacts "
                         "(overrides cuvs.index_dir for this index).",
                         "", NULL, AccessExclusiveLock);
    /* 3R: CAGRA graph-construction tuning. Build-time-immutable -> AccessExclusiveLock. */
    add_int_reloption(cuvs_cagra_relopt_kind, "graph_degree",
                      "CAGRA graph degree (neighbors per node).",
                      64, 8, 512, AccessExclusiveLock);
    add_int_reloption(cuvs_cagra_relopt_kind, "intermediate_graph_degree",
                      "CAGRA intermediate graph degree (must be >= graph_degree).",
                      128, 8, 1024, AccessExclusiveLock);
    add_string_reloption(cuvs_cagra_relopt_kind, "build_algo",
                         "CAGRA graph build algorithm: auto | ivf_pq | nn_descent.",
                         "auto", cuvs_validate_build_algo, AccessExclusiveLock);
}

static bytea *
cuvs_cagra_amoptions(Datum reloptions, bool validate)
{
    static const relopt_parse_elt tab[] = {
        {"index_dir", RELOPT_TYPE_STRING,
         offsetof(CuvsCagraOptions, index_dir_offset)},
        {"graph_degree", RELOPT_TYPE_INT,
         offsetof(CuvsCagraOptions, graph_degree)},
        {"intermediate_graph_degree", RELOPT_TYPE_INT,
         offsetof(CuvsCagraOptions, intermediate_graph_degree)},
        {"build_algo", RELOPT_TYPE_STRING,
         offsetof(CuvsCagraOptions, build_algo_offset)},
    };
    return (bytea *) build_reloptions(reloptions, validate,
                                      cuvs_cagra_relopt_kind,
                                      sizeof(CuvsCagraOptions),
                                      tab, lengthof(tab));
}

/* ----------------------------------------------------------------
 * 3P: IVF-PQ index reloptions — WITH (index_dir, n_lists, pq_bits, pq_dim)
 * ---------------------------------------------------------------- */
typedef struct {
    int32  vl_len_;     /* varlena header, DO NOT TOUCH */
    int    index_dir_offset; /* relopt string offset; 0 = absent (LAYOUT-COMPATIBLE
                              * with CuvsCagraOptions: must stay first) */
    int    n_lists;     /* IVF cluster count; 0 = auto → 1024 */
    int    pq_bits;     /* PQ bits per code; 0 = auto → 8 */
    int    pq_dim;      /* PQ subspace count; 0 = auto → ceil(dim/2) */
} CuvsIvfPqOptions;

static relopt_kind cuvs_ivfpq_relopt_kind;

static void
cuvs_ivfpq_init_reloptions(void)
{
    cuvs_ivfpq_relopt_kind = add_reloption_kind();
    add_string_reloption(cuvs_ivfpq_relopt_kind, "index_dir",
                         "Directory holding this IVF-PQ index's artifacts "
                         "(overrides cuvs.index_dir for this index).",
                         "", NULL, AccessExclusiveLock);
    add_int_reloption(cuvs_ivfpq_relopt_kind, "n_lists",
                      "IVF cluster count (0 = auto → 1024).",
                      1024, 1, 65536, AccessExclusiveLock);
    add_int_reloption(cuvs_ivfpq_relopt_kind, "pq_bits",
                      "PQ bits per code (4–8; 0 = auto → 8).",
                      8, 4, 8, AccessExclusiveLock);
    add_int_reloption(cuvs_ivfpq_relopt_kind, "pq_dim",
                      "PQ subspace count (0 = auto → ceil(dim/2)).",
                      0, 0, 65536, AccessExclusiveLock);
}

static bytea *
cuvs_ivfpq_amoptions(Datum reloptions, bool validate)
{
    static const relopt_parse_elt tab[] = {
        {"index_dir", RELOPT_TYPE_STRING,
         offsetof(CuvsIvfPqOptions, index_dir_offset)},
        {"n_lists", RELOPT_TYPE_INT, offsetof(CuvsIvfPqOptions, n_lists)},
        {"pq_bits", RELOPT_TYPE_INT, offsetof(CuvsIvfPqOptions, pq_bits)},
        {"pq_dim",  RELOPT_TYPE_INT, offsetof(CuvsIvfPqOptions, pq_dim)},
    };
    return (bytea *) build_reloptions(reloptions, validate,
                                      cuvs_ivfpq_relopt_kind,
                                      sizeof(CuvsIvfPqOptions),
                                      tab, lengthof(tab));
}

/* ----------------------------------------------------------------
 * ADR-073: flat AM reloptions — WITH (index_dir, precision)
 *
 * The flat AM is a standalone GPU exact brute-force index. It accepts the same
 * index_dir override as cagra, plus a `precision` (float32|float16) selecting the
 * resident BF index's precision. index_dir_offset MUST stay the first field after
 * vl_len_ so this struct is layout-compatible with CuvsCagraOptions and the shared
 * cuvs_reloption_index_dir / cuvs_resolve_index_dir_rel (which cast rd_options to
 * CuvsCagraOptions) read a flat index's index_dir correctly.
 * ---------------------------------------------------------------- */
typedef struct CuvsFlatOptions
{
    int32 vl_len_;          /* varlena header — do not access directly */
    int   index_dir_offset; /* relopt string offset; 0 = absent (LAYOUT-COMPATIBLE
                             * with CuvsCagraOptions: must stay first) */
    int   precision_offset; /* relopt string offset ('float32'|'float16');
                             * 0 = absent -> fall back to cuvs.bf_precision GUC */
} CuvsFlatOptions;

static relopt_kind cuvs_flat_relopt_kind;

/* Validate the precision string reloption at DDL time (fail-closed on typo). */
static void
cuvs_validate_precision(const char *value)
{
    if (value == NULL || value[0] == '\0')
        return;   /* absent -> GUC fallback */
    if (strcmp(value, "float32") != 0 && strcmp(value, "float16") != 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_cuvs: invalid precision \"%s\" for flat index", value),
                 errhint("Valid values: float32, float16.")));
}

/* One-time relopt registration; called from _PG_init. */
static void
cuvs_flat_init_reloptions(void)
{
    cuvs_flat_relopt_kind = add_reloption_kind();
    add_string_reloption(cuvs_flat_relopt_kind, "index_dir",
                         "Directory holding this flat index's artifacts "
                         "(overrides cuvs.index_dir for this index).",
                         "", NULL, AccessExclusiveLock);
    add_string_reloption(cuvs_flat_relopt_kind, "precision",
                         "Resident brute-force precision: float32 | float16.",
                         "float32", cuvs_validate_precision, AccessExclusiveLock);
}

static bytea *
cuvs_flat_amoptions(Datum reloptions, bool validate)
{
    static const relopt_parse_elt tab[] = {
        {"index_dir", RELOPT_TYPE_STRING,
         offsetof(CuvsFlatOptions, index_dir_offset)},
        {"precision", RELOPT_TYPE_STRING,
         offsetof(CuvsFlatOptions, precision_offset)},
    };
    return (bytea *) build_reloptions(reloptions, validate,
                                      cuvs_flat_relopt_kind,
                                      sizeof(CuvsFlatOptions),
                                      tab, lengthof(tab));
}

/* ADR-073: resolve a flat index's BF precision. A `precision` reloption wins;
 * absent, it falls back to the cuvs.bf_precision GUC (handoff: "reuse bf_precision").
 * Only called from the flat scan path (indexRel is a flat index). */
static uint32_t
cuvs_resolve_flat_precision(Relation indexRel)
{
    CuvsFlatOptions *opts = (CuvsFlatOptions *) indexRel->rd_options;

    if (opts != NULL && opts->precision_offset != 0)
    {
        const char *s = (const char *) opts + opts->precision_offset;
        if (strcmp(s, "float16") == 0)
            return 1;
        if (strcmp(s, "float32") == 0)
            return 0;
    }
    return (uint32_t) cuvs_bf_precision;   /* GUC fallback */
}

/* 3S: polled by cuvs_ipc_search's reply wait. Reports a pending query cancel /
 * statement_timeout / backend termination WITHOUT servicing it (no longjmp — the
 * IPC layer must still close its socket and free shm). The caller raises the
 * interrupt via CHECK_FOR_INTERRUPTS once cuvs_ipc_search returns CANCELED. */
static int
cuvs_search_wait_should_abort(void)
{
    return (QueryCancelPending || ProcDiePending) ? 1 : 0;
}

/* A query cancel delivered during approved publication must not turn the
 * daemon's terminal BUILD result into a cancellation. Leave termination
 * and other interrupt flags for PostgreSQL to process normally. */
static void
cuvs_build_terminal_received(void)
{
    if (QueryCancelPending && !ProcDiePending)
    {
        QueryCancelPending = false;
        (void) get_timeout_indicator(LOCK_TIMEOUT, true);
        (void) get_timeout_indicator(STATEMENT_TIMEOUT, true);
    }
}

/* ----------------------------------------------------------------
 * Fallback observability (shared memory)
 *
 * The GPU-vs-CPU routing decision is made in cuvsamcostestimate (plan time):
 * when any gate fires, the cost is set above disable_cost so the planner picks
 * seqscan/pgvector. That decision never reaches the daemon, so the daemon-sourced
 * pg_stat_gpu_search cannot show it. Operators otherwise have no SQL signal for
 * "this index is silently serving from CPU." We record per-(db,index) fallback
 * counts + last reason in a small shared-memory array (cluster-wide; filtered to
 * the current database by the SRF) so the pg_stat_gpu_fallback view can surface it.
 *
 * Counts are a RELATIVE pressure signal, not exact query counts: cuvsamcostestimate
 * may be called more than once per query during planning. Watch the trend against
 * the daemon's GPU search_count to tell whether queries are leaking to CPU.
 * ---------------------------------------------------------------- */
typedef enum CuvsFbReason
{
    CUVS_FB_NONE = 0,
    CUVS_FB_DISABLED,        /* enable_cuvs = off */
    CUVS_FB_BREAKER,         /* circuit breaker open (repeated runtime failures) */
    CUVS_FB_STALE,           /* .stale sidecar (heap writes since build) */
    CUVS_FB_DRIFT,           /* delete-drift gate */
    CUVS_FB_DAEMON_DOWN,     /* daemon socket missing */
    CUVS_FB_NO_ARTIFACT,     /* no .tids (built on empty table) */
    CUVS_FB_DELTA,           /* .delta corrupt / over cap / gen mismatch */
    CUVS_FB_TOMBSTONE,       /* .tombstone corrupt / over cap / gen mismatch */
    CUVS_FB_PAGE_HOST_BUDGET, /* page-overlay daemon host budget exhausted */
    CUVS_FB_NOT_CURRENT,     /* the build is not for the index's current relfilenode (or has no record) */
    CUVS_FB_PAGE_NOT_LOADED, /* the daemon holds no graph of the page-format index (unloaded, evicted, or not yet recovered) */
    CUVS_FB_GRAPH_DEGREE,    /* graph_degree above the GPU-searchable multi-CTA width */
    CUVS_FB_CAGRA_SHORT_FILL, /* successful legacy CAGRA search with too few candidates */
    CUVS_FB_HNSW_COLD_EXACT, /* a different heap owns HNSW admission during a cold search */
    CUVS_FB_PAGE_SERIALIZABLE, /* page-format SQL search under SERIALIZABLE isolation */
    CUVS_FB_PAGE_NON_HEAP_AM,  /* page-format SQL search on a non-heap table AM */
    CUVS_FB_PAGE_RLS,          /* page-format SQL search with active row-level security */
    CUVS_FB_PAGE_SNAPSHOT,     /* page-format SQL search whose snapshot cannot use the graph */
    CUVS_FB_PAGE_PENDING,      /* page-format SQL search with unfolded pending rows */
    CUVS_FB_PAGE_NO_BF_VECTORS, /* page-format SQL search while brute-force GPU copy is absent */
    CUVS_FB_PAGE_SHORT_FILL,   /* page-format SQL search shortlist had fewer than k visible rows */
    CUVS_FB_PAGE_GPU_ERROR,    /* page-format SQL search failed on the GPU/IPC path */
    CUVS_FB_PAGE_SQL_EXACT     /* page-format SQL search exact-heap fallback (other internal guard) */
} CuvsFbReason;

/* Cluster-wide fallback-counter table (~45 KiB shmem): 1024 active (db, index)
 * slots indexed by a 2048-bucket hash table and doubly-linked LRU list under an
 * LWLock (LW_SHARED for snapshot/probe, LW_EXCLUSIVE for O(1) record/clear). */
#define CUVS_FB_SLOTS    1024
#define CUVS_FB_BUCKETS  2048
#define CUVS_FB_NONE_IDX (-1)

typedef struct CuvsFbSlot
{
    Oid         db_oid;          /* MyDatabaseId; InvalidOid = empty */
    Oid         index_oid;
    uint64      fallback_count;
    int         last_reason;
    TimestampTz last_fallback_at;
    int16       hash_next;       /* next slot in bucket chain (or free list when unused) */
    int16       lru_prev;        /* doubly-linked LRU list (head = oldest, tail = newest) */
    int16       lru_next;
} CuvsFbSlot;

typedef struct CuvsFbShmem
{
    LWLock     lock;
    uint64     eviction_count;
    int16      used_count;
    int16      free_head;
    int16      lru_head;
    int16      lru_tail;
    int16      buckets[CUVS_FB_BUCKETS];
    CuvsFbSlot slots[CUVS_FB_SLOTS];
} CuvsFbShmem;

static CuvsFbShmem *g_fb = NULL;
static shmem_request_hook_type prev_shmem_request_hook = NULL;
static shmem_startup_hook_type prev_shmem_startup_hook = NULL;
#ifdef CUVS_PAGE_FORMAT
static struct
{
    uint64 id;
    uint64 started_us;
} *cuvs_page_boot;
bool cuvs_page_resident_search;
#ifdef CUVS_TEST_HOOKS
static int cuvs_resident_filter_pause_ms;
static int cuvs_test_page_sql_fail_chunk;
static int cuvs_test_page_sql_fail_status = CUVS_STATUS_OOM_FALLBACK;
#define CUVS_TEST_PAGE_SQL_CHUNKS_MAX 16
static struct
{
    int nchunks;
    int sizes[CUVS_TEST_PAGE_SQL_CHUNKS_MAX];
} page_sql_batch_proof;
#endif

uint64
cuvs_cagra_pg_boot_id(void)
{
    return cuvs_page_boot ? cuvs_page_boot->id : 0;
}

uint64
cuvs_cagra_pg_boot_started_us(void)
{
    return cuvs_page_boot ? cuvs_page_boot->started_us : 0;
}
#endif

static const char *
cuvs_fb_reason_name(int r)
{
    switch (r)
    {
        case CUVS_FB_DISABLED:    return "disabled";
        case CUVS_FB_BREAKER:     return "circuit_breaker";
        case CUVS_FB_STALE:       return "stale";
        case CUVS_FB_DRIFT:       return "delete_drift";
        case CUVS_FB_DAEMON_DOWN: return "daemon_down";
        case CUVS_FB_NO_ARTIFACT: return "no_artifact";
        case CUVS_FB_DELTA:       return "delta_unusable";
        case CUVS_FB_TOMBSTONE:   return "tombstone_unusable";
        case CUVS_FB_PAGE_HOST_BUDGET: return "page_overlay_host_budget";
        case CUVS_FB_NOT_CURRENT: return "not_current";
        case CUVS_FB_PAGE_NOT_LOADED: return "page_not_loaded";
        case CUVS_FB_GRAPH_DEGREE: return "graph_degree";
        case CUVS_FB_CAGRA_SHORT_FILL: return "cagra_short_fill";
        case CUVS_FB_HNSW_COLD_EXACT: return "hnsw_cold_exact";
        case CUVS_FB_PAGE_SERIALIZABLE: return "page_serializable";
        case CUVS_FB_PAGE_NON_HEAP_AM: return "page_non_heap_am";
        case CUVS_FB_PAGE_RLS:        return "page_rls";
        case CUVS_FB_PAGE_SNAPSHOT:   return "page_snapshot";
        case CUVS_FB_PAGE_PENDING:    return "page_pending_rows";
        case CUVS_FB_PAGE_NO_BF_VECTORS: return "page_no_bf_vectors";
        case CUVS_FB_PAGE_SHORT_FILL: return "page_short_fill";
        case CUVS_FB_PAGE_GPU_ERROR:  return "page_gpu_error";
        case CUVS_FB_PAGE_SQL_EXACT:  return "page_sql_exact";
        default:                  return "none";
    }
}

static Size
cuvs_fb_memsize(void)
{
    return MAXALIGN(sizeof(CuvsFbShmem));
}

static void
cuvs_fb_shmem_request(void)
{
    if (prev_shmem_request_hook)
        prev_shmem_request_hook();
    RequestAddinShmemSpace(cuvs_fb_memsize());
#ifdef CUVS_PAGE_FORMAT
    RequestAddinShmemSpace(sizeof(*cuvs_page_boot));
    if (cuvs_page_resident_search)
        RequestAddinShmemSpace(cuvs_cagra_history_shmem_memsize());
#endif
}

/* For cuvs_shm_reserve: would CHECK_FOR_INTERRUPTS end this statement now? Reads the flags only; the caller unlinks
 * what it reserved and returns, and the next CHECK_FOR_INTERRUPTS reports the cancel or termination. */
static int
cuvs_reserve_interrupted(void)
{
    if (!InterruptPending || InterruptHoldoffCount != 0 || CritSectionCount != 0)
        return 0;
    return ProcDiePending || (QueryCancelPending && QueryCancelHoldoffCount == 0);
}

/* Name this cluster's build segments (inherited by every backend the postmaster forks), so that the any-age reaper
 * below touches only this instance's: another cluster on the same host may be in the middle of a parallel build whose
 * partials no process holds (between the worker that wrote one and the daemon that reads it). The tag is a 64-bit hash
 * of the system identifier, the data directory's path and its device and inode, so it stays the same across restarts of
 * this cluster and differs for a copy of it (same identifier, or same path in another container). */
static void
cuvs_set_corpus_instance_tag(void)
{
    static bool tagged = false;   /* the postmaster keeps it across a crash reset */
    uint64      sysid, dev = 0, ino = 0;
    uint64      h = UINT64CONST(14695981039346656037);   /* FNV-1a, 64 bits */
    char        tag[24];
    const char *p;
    int         i;
    struct stat st;

    if (tagged)
        return;
    tagged = true;
    sysid = GetSystemIdentifier();
    /* the directory itself as well as its path: two containers that use the same path (an image's default) on one
     * /dev/shm, or a replica with the same system identifier, still differ */
    if (DataDir && stat(DataDir, &st) == 0)
    {
        dev = (uint64) st.st_dev;
        ino = (uint64) st.st_ino;
    }
    for (i = 0; i < 8; i++)
        h = (h ^ ((sysid >> (8 * i)) & 0xff)) * UINT64CONST(1099511628211);
    for (i = 0; i < 8; i++)
        h = (h ^ ((dev >> (8 * i)) & 0xff)) * UINT64CONST(1099511628211);
    for (i = 0; i < 8; i++)
        h = (h ^ ((ino >> (8 * i)) & 0xff)) * UINT64CONST(1099511628211);
    for (p = DataDir ? DataDir : ""; *p; p++)
        h = (h ^ (uint64) (unsigned char) *p) * UINT64CONST(1099511628211);
    snprintf(tag, sizeof(tag), "i%016llx", (unsigned long long) h);
    cuvs_corpus_set_instance_tag(tag);
}

static void
cuvs_fb_shmem_startup(void)
{
    bool found;

    if (prev_shmem_startup_hook)
        prev_shmem_startup_hook();

    /* In the postmaster, before it starts any backend: at start and again after a crash, when it resets shared memory.
     * No build of this instance can be running then, so every lock-free build segment this instance named belongs to
     * a process that is gone; reclaim those at any age (the reaper in _PG_init runs only at start and skips segments
     * younger than 10 s, which after a crash is all of them). A crashed build otherwise leaves its rows in /dev/shm
     * until a full restart. Another instance's segments are left to the aged reaper. */
    if (!IsUnderPostmaster)
    {
        cuvs_set_corpus_instance_tag();
        cuvs_corpus_reap_own_orphans(1);
    }

    LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);
    g_fb = ShmemInitStruct("pg_cuvs fallback stats", cuvs_fb_memsize(), &found);
    if (!found)
    {
        int i;

        memset(g_fb, 0, sizeof(*g_fb));
#if PG_VERSION_NUM >= 190000
        LWLockInitialize(&g_fb->lock, LWLockNewTrancheId("PgCuvsFallbackStats"));
#else
        LWLockInitialize(&g_fb->lock, LWLockNewTrancheId());
#endif
        g_fb->used_count = 0;
        g_fb->free_head = 0;
        g_fb->lru_head = CUVS_FB_NONE_IDX;
        g_fb->lru_tail = CUVS_FB_NONE_IDX;
        for (i = 0; i < CUVS_FB_BUCKETS; i++)
            g_fb->buckets[i] = CUVS_FB_NONE_IDX;
        for (i = 0; i < CUVS_FB_SLOTS; i++)
        {
            g_fb->slots[i].hash_next = (i + 1 < CUVS_FB_SLOTS) ? (int16) (i + 1) : CUVS_FB_NONE_IDX;
            g_fb->slots[i].lru_prev = CUVS_FB_NONE_IDX;
            g_fb->slots[i].lru_next = CUVS_FB_NONE_IDX;
        }
    }
#if PG_VERSION_NUM < 190000
    LWLockRegisterTranche(g_fb->lock.tranche, "PgCuvsFallbackStats");
#endif
#ifdef CUVS_PAGE_FORMAT
    /* A backend crash can recreate shared memory in the same postmaster. */
    cuvs_page_boot = ShmemInitStruct("pg_cuvs page boot identity",
                                    sizeof(*cuvs_page_boot), &found);
    if (!found)
    {
        instr_time started;

        INSTR_TIME_SET_CURRENT(started);
        cuvs_page_boot->id = cuvs_cagra_nonce();
        cuvs_page_boot->started_us = INSTR_TIME_GET_MICROSEC(started);
    }
    if (cuvs_page_resident_search)
        cuvs_cagra_history_shmem_startup();
#endif
    LWLockRelease(AddinShmemInitLock);
}

static inline int
cuvs_fb_hash(Oid db_oid, Oid index_oid)
{
    uint64 h = ((uint64) db_oid << 32) | (uint64) index_oid;

    h ^= h >> 33;
    h *= UINT64CONST(0xff51afd7ed558ccd);
    h ^= h >> 33;
    return (int) (h & (CUVS_FB_BUCKETS - 1));
}

static void
cuvs_fb_lru_unlink_locked(int16 idx)
{
    CuvsFbSlot *s = &g_fb->slots[idx];

    if (s->lru_prev != CUVS_FB_NONE_IDX)
        g_fb->slots[s->lru_prev].lru_next = s->lru_next;
    else
        g_fb->lru_head = s->lru_next;

    if (s->lru_next != CUVS_FB_NONE_IDX)
        g_fb->slots[s->lru_next].lru_prev = s->lru_prev;
    else
        g_fb->lru_tail = s->lru_prev;

    s->lru_prev = CUVS_FB_NONE_IDX;
    s->lru_next = CUVS_FB_NONE_IDX;
}

static void
cuvs_fb_lru_push_tail_locked(int16 idx)
{
    CuvsFbSlot *s = &g_fb->slots[idx];

    s->lru_prev = g_fb->lru_tail;
    s->lru_next = CUVS_FB_NONE_IDX;
    if (g_fb->lru_tail != CUVS_FB_NONE_IDX)
        g_fb->slots[g_fb->lru_tail].lru_next = idx;
    else
        g_fb->lru_head = idx;
    g_fb->lru_tail = idx;
}

static void
cuvs_fb_hash_unlink_locked(int16 idx)
{
    CuvsFbSlot *s = &g_fb->slots[idx];
    int         b = cuvs_fb_hash(s->db_oid, s->index_oid);
    int16      *pp = &g_fb->buckets[b];

    while (*pp != CUVS_FB_NONE_IDX)
    {
        if (*pp == idx)
        {
            *pp = s->hash_next;
            s->hash_next = CUVS_FB_NONE_IDX;
            return;
        }
        pp = &g_fb->slots[*pp].hash_next;
    }
}

static void
cuvs_fb_release_slot_locked(int16 idx)
{
    CuvsFbSlot *s = &g_fb->slots[idx];

    cuvs_fb_hash_unlink_locked(idx);
    cuvs_fb_lru_unlink_locked(idx);
    s->db_oid = InvalidOid;
    s->index_oid = InvalidOid;
    s->fallback_count = 0;
    s->last_reason = CUVS_FB_NONE;
    s->last_fallback_at = 0;
    s->hash_next = g_fb->free_head;
    g_fb->free_head = idx;
    g_fb->used_count--;
}

/* Record one fallback for (MyDatabaseId, index_oid) in O(1) under an exclusive
 * LWLock (the timestamp is taken outside the lock). When all slots are full,
 * evicts the least-recently-updated entry in O(1) instead of silently dropping
 * new fallbacks. */
static void
cuvs_fb_record(Oid index_oid, int reason)
{
    int         b;
    int16       idx;
    TimestampTz now;

    if (g_fb == NULL || reason == CUVS_FB_NONE || index_oid == InvalidOid)
        return;

    now = GetCurrentTimestamp();
    b = cuvs_fb_hash(MyDatabaseId, index_oid);
    LWLockAcquire(&g_fb->lock, LW_EXCLUSIVE);

    for (idx = g_fb->buckets[b]; idx != CUVS_FB_NONE_IDX; idx = g_fb->slots[idx].hash_next)
    {
        CuvsFbSlot *s = &g_fb->slots[idx];
        if (s->index_oid == index_oid && s->db_oid == MyDatabaseId)
        {
            s->fallback_count++;
            s->last_reason = reason;
            s->last_fallback_at = now;
            if (idx != g_fb->lru_tail)
            {
                cuvs_fb_lru_unlink_locked(idx);
                cuvs_fb_lru_push_tail_locked(idx);
            }
            LWLockRelease(&g_fb->lock);
            return;
        }
    }

    if (g_fb->free_head != CUVS_FB_NONE_IDX)
    {
        idx = g_fb->free_head;
        g_fb->free_head = g_fb->slots[idx].hash_next;
        g_fb->used_count++;
    }
    else
    {
        idx = g_fb->lru_head;
        cuvs_fb_hash_unlink_locked(idx);
        cuvs_fb_lru_unlink_locked(idx);
        g_fb->eviction_count++;
    }

    {
        CuvsFbSlot *s = &g_fb->slots[idx];
        s->db_oid = MyDatabaseId;
        s->index_oid = index_oid;
        s->fallback_count = 1;
        s->last_reason = reason;
        s->last_fallback_at = now;
        s->hash_next = g_fb->buckets[b];
        g_fb->buckets[b] = idx;
        cuvs_fb_lru_push_tail_locked(idx);
    }

    LWLockRelease(&g_fb->lock);
}

static bool
cuvs_fb_has_index(Oid db_oid, Oid index_oid)
{
    int   b;
    int16 idx;
    bool  found = false;

    if (g_fb == NULL || index_oid == InvalidOid)
        return false;

    b = cuvs_fb_hash(db_oid, index_oid);
    LWLockAcquire(&g_fb->lock, LW_SHARED);
    for (idx = g_fb->buckets[b]; idx != CUVS_FB_NONE_IDX; idx = g_fb->slots[idx].hash_next)
    {
        if (g_fb->slots[idx].index_oid == index_oid && g_fb->slots[idx].db_oid == db_oid)
        {
            found = true;
            break;
        }
    }
    LWLockRelease(&g_fb->lock);
    return found;
}

static void
cuvs_fb_clear_index(Oid db_oid, Oid index_oid)
{
    int   b;
    int16 idx;

    if (g_fb == NULL || index_oid == InvalidOid)
        return;

    b = cuvs_fb_hash(db_oid, index_oid);
    LWLockAcquire(&g_fb->lock, LW_EXCLUSIVE);
    for (idx = g_fb->buckets[b]; idx != CUVS_FB_NONE_IDX; idx = g_fb->slots[idx].hash_next)
    {
        if (g_fb->slots[idx].index_oid == index_oid && g_fb->slots[idx].db_oid == db_oid)
        {
            cuvs_fb_release_slot_locked(idx);
            break;
        }
    }
    LWLockRelease(&g_fb->lock);
}

static void
cuvs_fb_clear_database(Oid db_oid)
{
    int16 idx;

    if (g_fb == NULL || db_oid == InvalidOid)
        return;

    LWLockAcquire(&g_fb->lock, LW_EXCLUSIVE);
    idx = g_fb->lru_head;
    while (idx != CUVS_FB_NONE_IDX)
    {
        int16 next = g_fb->slots[idx].lru_next;
        if (g_fb->slots[idx].db_oid == db_oid)
            cuvs_fb_release_slot_locked(idx);
        idx = next;
    }
    LWLockRelease(&g_fb->lock);
}

/* #119: GUC assign hook — propagate cuvs.daemon_uid into cuvs_ipc.c's
 * g_expected_daemon_uid via the g_wait_cb-style setter (avoids threading a
 * new extern/param through ~30 cuvs_ipc_* call sites). */
static void
cuvs_daemon_uid_assign(int newval, void *extra)
{
    (void) extra;
    cuvs_ipc_set_daemon_uid(newval);
}

static bool
cuvs_itopk_size_check(int *newval, void **extra, GucSource source)
{
    (void) extra;
    (void) source;
    if (*newval % 32 != 0)
    {
        GUC_check_errdetail("cuvs.itopk_size must be 0 or a multiple of 32.");
        return false;
    }
    return true;
}

static void
cuvs_itopk_size_assign(int newval, void *extra)
{
    (void) extra;
    cuvs_ipc_set_cagra_search_params((uint32_t) newval, (uint32_t) cuvs_search_width);
}

static void
cuvs_search_width_assign(int newval, void *extra)
{
    (void) extra;
    cuvs_ipc_set_cagra_search_params((uint32_t) cuvs_itopk_size, (uint32_t) newval);
}

static const char *
cuvs_rmm_pool_mb_show(void)
{
    CuvsServerSettings settings;
    if (cuvs_ipc_server_settings(cuvs_socket_path, &settings) != CUVS_STATUS_OK)
        return "unavailable";
    return psprintf("%u", settings.rmm_pool_mb);
}

static const char *
cuvs_rmm_pool_max_percent_show(void)
{
    CuvsRmmPoolStatus status;
    if (cuvs_ipc_rmm_pool_status(cuvs_socket_path, &status) != CUVS_STATUS_OK)
        return "unavailable";
    return psprintf("%u", status.maximum_percent);
}

/* I3-B: append the daemon's RECLAIM_STATUS object members to the end of the
 * rmm_pool_status object. Append-only (existing keys keep their order); on any
 * failure or a non-object reply the JSON is left unchanged. */
static void
cuvs_append_reclaim_status(StringInfo json)
{
    char  *raw = NULL;
    char  *copy;
    size_t n = 0;
    size_t body_off;
    size_t body_len;

    if (cuvs_ipc_text(cuvs_socket_path, CUVS_OP_RECLAIM_STATUS, &raw, &n) != CUVS_STATUS_OK)
        return;
    copy = pnstrdup(raw, n);
    free(raw);
    if (!cuvs_status_json_body(copy, n, &body_off, &body_len) ||
        json->len == 0 || json->data[json->len - 1] != '}')
        return;
    json->data[--json->len] = '\0';
    appendStringInfoChar(json, ',');
    appendBinaryStringInfo(json, copy + body_off, (int) body_len);
    appendStringInfoChar(json, '}');
}

static bool cuvs_status_is_priv(void);   /* I3-E: defined with the status SRFs */
static void cuvs_manual_check_index(Oid relid);

static const char *
cuvs_rmm_pool_status_show(void)
{
    CuvsRmmPoolStatus status;
    StringInfoData json;
    if (cuvs_ipc_rmm_pool_status(cuvs_socket_path, &status) != CUVS_STATUS_OK)
        return "unavailable";
    initStringInfo(&json);
    appendStringInfo(&json, "{\"initial_mb\":%u,\"maximum_percent\":%u,\"devices\":[",
                     status.initial_mb, status.maximum_percent);
    for (uint32_t i = 0; i < status.n_devices; i++)
    {
        const CuvsRmmPoolStats *dev = &status.devices[i];
        appendStringInfo(&json,
                         "%s{\"device_id\":%u,\"maximum_bytes\":%llu,"
                         "\"reserved_bytes\":%llu,\"used_bytes\":%llu,"
                         "\"peak_bytes\":%llu,\"solo\":%u}",   /* I3-B append */
                         i ? "," : "", dev->device_id,
                         (unsigned long long)dev->maximum_bytes,
                         (unsigned long long)dev->reserved_bytes,
                         (unsigned long long)dev->used_bytes,
                         (unsigned long long)dev->peak_bytes, dev->solo);
    }
    /* v2 (I3): keys appended after "devices", I3-A first (append-only). */
    appendStringInfo(&json, "],\"version\":%u,\"scratch_permille\":%u}",
                     status.version, status.scratch_permille);
    cuvs_append_reclaim_status(&json);
    /* I3-C follows the A fields and B reclaim members (append-only). */
    json.data[--json.len] = '\0';
    appendStringInfo(&json, ",\"hnsw_auto_overflow\":\"%s\"}",
                     cuvs_hnsw_overflow_name(status.hnsw_auto_overflow));
    json.data[--json.len] = '\0';
    /* I4 keys (append-only): KB-4/5/6/24 effective values and C8 counters. */
    appendStringInfo(&json, ",\"cagra_build_overflow\":\"%s\",\"managed_overcommit\":\"%s\","
                     "\"lw_margin_permille\":%u,\"oom_score_adj\":%d,"
                     "\"oom_score_adj_effective\":%d,\"oom_score_adj_result\":",
                     status.cagra_build_overflow == 1 ? "managed" : "error",
                     status.managed_overcommit ? "on" : "off",
                     status.lw_margin_permille, status.oom_score_adj,
                     status.oom_score_adj_effective);
    status.oom_score_adj_result[sizeof(status.oom_score_adj_result) - 1] = '\0';
    escape_json(&json, status.oom_score_adj_result);
    appendStringInfoString(&json, ",\"managed_lw\":[");
    for (uint32_t i = 0; i < status.lw_n_devices; i++)
    {
        const CuvsLwDeviceStatus *d = &status.lw_devices[i];
        appendStringInfo(&json,
                         "%s{\"device_id\":%u,\"lw_pending_bytes\":%llu,"
                         "\"managed_spill_builds\":%llu,\"managed_spill_bytes_max\":%llu}",
                         i ? "," : "", d->device_id,
                         (unsigned long long)d->lw_pending_bytes,
                         (unsigned long long)d->managed_spill_builds,
                         (unsigned long long)d->managed_spill_bytes_max);
    }
    appendStringInfoString(&json, "]");
    /* I3-E keys (append-only, after I4): C8 in-flight builds. */
    appendStringInfo(&json, ",\"builds_unlisted\":%llu,\"rejects_no_gpu\":{",
                     (unsigned long long)status.builds_unlisted);
    for (int r = 0; r < CUVS_I3E_N_REJECT_REASONS; r++)
        appendStringInfo(&json, "%s\"ar%d\":%llu", r ? "," : "", r,
                         (unsigned long long)status.rejects_no_gpu[r]);
    /* builds carries other databases' OIDs: superusers and pg_monitor only,
     * as pg_cuvs_build_status (C8 privilege model); null for other roles and
     * outside a transaction (no catalog access for the role check). */
    if (!IsTransactionState() || !cuvs_status_is_priv())
    {
        appendStringInfoString(&json, "},\"builds\":null}");
        return json.data;
    }
    appendStringInfoString(&json, "},\"builds\":[");
    for (uint32_t i = 0; i < status.n_builds && i < CUVS_MAX_ACTIVE_BUILDS; i++)
    {
        CuvsBuildStatusRow *b = &status.builds[i];
        b->algo[sizeof(b->algo) - 1] = '\0';
        b->path[sizeof(b->path) - 1] = '\0';
        b->phase[sizeof(b->phase) - 1] = '\0';
        appendStringInfo(&json,
                         "%s{\"gpu\":%d,\"db_oid\":%u,\"index_oid\":%u,\"algo\":",
                         i ? "," : "", b->gpu, b->db_oid, b->index_oid);
        escape_json(&json, b->algo);
        appendStringInfoString(&json, ",\"path\":");
        escape_json(&json, b->path);
        appendStringInfo(&json,
                         ",\"started_at_us\":%lld,\"n\":%lld,\"dim\":%u,\"final\":%llu,"
                         "\"scratch\":%llu,\"reserved_n\":%llu,\"policy\":\"%s\",",
                         (long long)b->started_at_us, (long long)b->n, b->dim,
                         (unsigned long long)b->final_bytes,
                         (unsigned long long)b->scratch_bytes,
                         (unsigned long long)b->reserved_n_bytes,
                         b->policy == 1 ? "managed" : "error");
        if (b->lw_ub_valid)
            appendStringInfo(&json, "\"lw_ub\":%llu,\"lw_ub_src\":\"admission\",",
                             (unsigned long long)b->lw_ub_bytes);
        else
            appendStringInfoString(&json, "\"lw_ub\":null,\"lw_ub_src\":\"none\",");
        appendStringInfoString(&json, "\"phase\":");
        escape_json(&json, b->phase);
        appendStringInfoChar(&json, '}');
    }
    /* ADR-091 keys (append-only): the measured large-build cap on the C3 term. */
    appendStringInfo(&json, "],\"scratch_cap_permille\":%u,\"scratch_cap_mb\":%u}",
                     status.scratch_cap_permille, status.scratch_cap_mb);
    return json.data;
}

#ifdef CUVS_PAGE_FORMAT
static bool cuvs_page_preloaded;
#endif

/* An empty ambuild alone cannot distinguish TRUNCATE from CREATE,
 * REINDEX or a table rewrite. Track the innermost utility, including SPI
 * commands in triggers, and restore the caller even on subtransaction abort. */
static ProcessUtility_hook_type prev_cuvs_utility;
static Node *cuvs_utility_stmt;

static void
cuvs_process_utility(PlannedStmt *stmt, const char *query, bool readOnlyTree,
                     ProcessUtilityContext context, ParamListInfo params,
                     QueryEnvironment *env, DestReceiver *dest, QueryCompletion *qc)
{
    Node *saved = cuvs_utility_stmt;

    PG_TRY();
    {
        cuvs_utility_stmt = stmt->utilityStmt;
        (prev_cuvs_utility ? prev_cuvs_utility : standard_ProcessUtility)
            (stmt, query, readOnlyTree, context, params, env, dest, qc);
    }
    PG_FINALLY();
    {
        cuvs_utility_stmt = saved;
    }
    PG_END_TRY();
}

void
_PG_init(void)
{
#ifdef CUVS_PAGE_FORMAT
    cuvs_page_preloaded = process_shared_preload_libraries_in_progress;
    if (cuvs_page_preloaded)
    {
        DefineCustomBoolVariable(
            "cuvs.page_resident_search",
            "Use the daemon's resident pending rows for experimental page-format index scans.",
            NULL, &cuvs_page_resident_search, true, PGC_POSTMASTER, 0, NULL, NULL, NULL);
#ifdef CUVS_CAGRA_FOLD_ENABLED
        cuvs_cagra_resident_supply_register();
#endif
    }
#ifdef CUVS_TEST_HOOKS
    cuvs_cagra_init_test_hooks();
    DefineCustomIntVariable("cuvs.test_resident_filter_pause_ms",
                             "Pause while the resident cursor holds its snapshot filter lease.",
                             NULL, &cuvs_resident_filter_pause_ms, 0, 0, 20000, PGC_SUSET,
                             GUC_NOT_IN_SAMPLE, NULL, NULL, NULL);
    DefineCustomIntVariable("cuvs.test_page_sql_fail_chunk",
                             "Fail this 1-based page_search_sql GPU chunk (0 = disabled).",
                             NULL, &cuvs_test_page_sql_fail_chunk, 0, 0, 1024, PGC_SUSET,
                             GUC_NOT_IN_SAMPLE, NULL, NULL, NULL);
    DefineCustomIntVariable("cuvs.test_page_sql_fail_status",
                             "IPC status code injected by cuvs.test_page_sql_fail_chunk.",
                             NULL, &cuvs_test_page_sql_fail_status,
                             CUVS_STATUS_OOM_FALLBACK, 1, 32, PGC_SUSET,
                             GUC_NOT_IN_SAMPLE, NULL, NULL, NULL);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    DefineCustomBoolVariable("cuvs.test_fold_single_step",
                             "Run one page-format fold step per pg_cuvs_compact call.",
                             NULL, &cuvs_test_fold_single_step, false, PGC_SUSET,
                             GUC_NOT_IN_SAMPLE, NULL, NULL, NULL);
    DefineCustomBoolVariable("cuvs.test_page_rebuild",
                             "Let pg_cuvs_compact and VACUUM rebuild page-format graphs.",
                             NULL, &cuvs_test_page_rebuild, true, PGC_SUSET,
                             GUC_NOT_IN_SAMPLE, NULL, NULL, NULL);
    DefineCustomIntVariable("cuvs.test_rebuild_race",
                            "Pause this many page-format rebuild attempts before publication.",
                            NULL, &cuvs_test_rebuild_race, 0, 0, 2, PGC_SUSET,
                            GUC_NOT_IN_SAMPLE, NULL, NULL, NULL);
    DefineCustomIntVariable("cuvs.test_page_rebuild_timeout_s",
                            "Seconds a page-format rebuild worker waits for the daemon (0: default).",
                            NULL, &cuvs_test_page_rebuild_timeout_s, 0, 0, 600, PGC_SUSET,
                            GUC_NOT_IN_SAMPLE, NULL, NULL, NULL);
#endif
#endif
#endif
    /* Phase 3K: register pg_cuvs_hnsw WITH(source, mode, ...) reloptions. */
    cuvs_hnsw_init_reloptions();
    cuvs_hnsw_scan_init();

    /* ADR-045: register CAGRA WITH(index_dir) reloption. */
    cuvs_cagra_init_reloptions();

    /* 3P: register ivfpq WITH(index_dir, n_lists, pq_bits, pq_dim) reloptions. */
    cuvs_ivfpq_init_reloptions();

    /* ADR-073: register flat WITH(index_dir, precision) reloptions. */
    cuvs_flat_init_reloptions();

    DefineCustomBoolVariable(
        "enable_cuvs",
        "Enable GPU-accelerated vector search via pg_cuvs.",
        "When off, pg_cuvs AM routes all queries to pgvector CPU path.",
        &enable_cuvs,
        true,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomBoolVariable(
        "cuvs.cover_verify_inserts",
        "Do not write a ledger key for an inserted row that a search for it finds.",
        "After the insert the row is searched for with its own vector through pgvector's scan; a row the search returns was reachable from the "
        "entry point at that moment. On by default; a row verified this way is outside the ledger, and a later insert that cuts it off from "
        "the graph is outside the guarantee until the next recertification, as with pgvector. Off writes a key for every inserted row.",
        &cuvs_cover_verify_inserts,
        true,
        PGC_SUSET,
        0, NULL, NULL, NULL);

    DefineCustomBoolVariable(
        "cuvs.debug",
        "Emit per-search NOTICE messages with daemon latency and metric.",
        "Pairs with EXPLAIN VERBOSE so the client sees GPU-side stats inline. "
        "Off by default; rely on pg_cuvs_last_search_* functions for "
        "scriptable access without log spam.",
        &cuvs_debug,
        false,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomBoolVariable(
        "cuvs.enable_phys_cost",
        "Use the measured physical cost model when the hardware profile is fully probed.",
        "On (default): the cagra/flat cost is derived from the deployment's measured "
        "coefficients (ADR-075 Phase 2). Off, or when the profile is missing/partial: "
        "the legacy heuristic constants are used (byte-identical routing).",
        &enable_cuvs_phys_cost,
        true,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomBoolVariable(
        "cuvs.hnsw_build_disk_check",
        "Refuse a source-less pg_cuvs_hnsw build whose local disk estimate exceeds the free space.",
        "On (default): after the heap scan the build fails with SQLSTATE 53100 before any GPU "
        "work when PostgreSQL's estimated index pages and node-location spill exceed the free "
        "space of their filesystem. Off: the build proceeds; on a compressing filesystem the "
        "index can take less space than the estimate, and a real shortfall fails while writing.",
        &cuvs_hnsw_build_disk_check,
        true,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomStringVariable(
        "cuvs.socket_path",
        "UDS socket path for pg_cuvs_server.",
        "Default: /tmp/.s.pg_cuvs",
        &cuvs_socket_path,
        "/tmp/.s.pg_cuvs",
        PGC_SUSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.daemon_uid",
        "Expected owner uid of cuvs.socket_path; backend refuses to connect "
        "if the socket is owned by a different uid.",
        "-1 (default) disables the check. Set to the daemon's uid in "
        "different-uid or shared-host deployments to close the pre-bind "
        "socket-squat gap that SO_PEERCRED alone can't catch.",
        &cuvs_daemon_uid,
        -1, -1, INT_MAX,
        PGC_SUSET,
        0, NULL, cuvs_daemon_uid_assign, NULL);

    DefineCustomStringVariable(
        "cuvs.index_dir",
        "Directory for CAGRA index files.",
        "Default: $PGDATA/cuvs_indexes",
        &cuvs_index_dir,
        "",        /* empty = will be resolved to DataDir/cuvs_indexes at runtime */
        PGC_SUSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.circuit_breaker_threshold",
        "Consecutive GPU errors before circuit breaker trips.",
        "Use pg_cuvs_reset_circuit() to re-enable GPU routing.",
        &cuvs_circuit_breaker_threshold,
        3, 1, 100,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.circuit_breaker_transient_ttl_s",
        "Seconds before a breaker opened by a transient GPU failure half-opens.",
        "Transient reasons (VRAM pressure, reload, attempt timeout) allow one GPU "
        "attempt after this delay: success closes the breaker, failure re-opens "
        "it. 0 = half-open immediately. Permanent reasons still require "
        "pg_cuvs_reset_circuit().",
        &cuvs_circuit_breaker_transient_ttl_s,
        30, 0, 3600,                      /* KB-18 range (C6) */
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.k",
        "GPU top-k candidates fetched per cagra index scan.",
        "Analogous to hnsw.ef_search: the AM cannot read SQL LIMIT directly, so "
        "this bounds how many neighbors the GPU returns. The executor then "
        "applies the query's LIMIT. Larger values raise recall and VRAM/latency.",
        &cuvs_k,
        100, 1, 2000,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomBoolVariable(
        "cuvs.search_more",
        "Try one additional search for eligible CAGRA queries with too few visible rows.",
        NULL, &cuvs_search_more, false, PGC_USERSET, 0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.search_more_max_components",
        "Maximum row-by-dimension evaluations for the additional CAGRA search.",
        "Zero allows only the initial search.", &cuvs_search_more_max_components,
        CUVS_EXTRA_SEARCH_MAX_COMPONENTS, 0, CUVS_EXTRA_SEARCH_MAX_COMPONENTS,
        PGC_USERSET, 0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.itopk_size",
        "CAGRA intermediate search buffer size (0 = legacy auto).",
        "0 derives the size from the actual top-k, rounded up to 32 with a minimum "
        "of 64. An explicit multiple of 32 is raised if necessary to cover top-k, "
        "including shard and tombstone overfetch. Does not change returned k.",
        &cuvs_itopk_size,
        0, 0, INT_MAX - 31,
        PGC_USERSET,
        0, cuvs_itopk_size_check, cuvs_itopk_size_assign, NULL);

    DefineCustomIntVariable(
        "cuvs.search_width",
        "CAGRA search width (0 = SDK default).",
        "Number of graph vertices expanded per search iteration. Applies to "
        "single, filtered, sharded and batched CAGRA searches; ignored by exact BF.",
        &cuvs_search_width,
        0, 0, INT_MAX,
        PGC_USERSET,
        0, NULL, cuvs_search_width_assign, NULL);

    DefineCustomIntVariable(
        "cuvs.rmm_pool_mb",
        "Daemon's applied initial RMM pool reservation per GPU (MiB).",
        "Read-only status from --rmm-pool-mb. 0 means disabled; unavailable means "
        "the daemon cannot report it. Requires daemon restart to change.",
        &cuvs_rmm_pool_mb,
        0, 0, INT_MAX,
        PGC_INTERNAL,
        GUC_NOT_IN_SAMPLE, NULL, NULL, cuvs_rmm_pool_mb_show);

    DefineCustomIntVariable(
        "cuvs.rmm_pool_max_percent",
        "Daemon's applied RMM pool quota as a percentage of total device memory.",
        "Read-only status from --rmm-pool-max-percent; 0 when the pool is disabled. "
        "Unavailable means no compatible daemon reply.",
        &cuvs_rmm_pool_max_percent,
        0, 0, 100, PGC_INTERNAL,
        GUC_NOT_IN_SAMPLE, NULL, NULL, cuvs_rmm_pool_max_percent_show);

    DefineCustomStringVariable(
        "cuvs.rmm_pool_status",
        "Applied RMM pool limits and live per-GPU allocation counters as JSON.",
        "Read-only; maximum/reserved/used bytes cover the RMM pool only. "
        "Unavailable means no compatible daemon reply.",
        &cuvs_rmm_pool_status,
        "unavailable", PGC_INTERNAL,
        GUC_NOT_IN_SAMPLE, NULL, NULL, cuvs_rmm_pool_status_show);

    DefineCustomIntVariable(
        "cuvs.max_build_mem_mb",
        "CAGRA corpus limit / HNSW host route selection budget (MB).",
        "For HNSW this is an estimate-based route budget, not an RSS upper bound. "
        "0 = auto (cuvs.build_mem_safety_ratio of the memory left: MemAvailable, bounded for a CAGRA, flat or IVF-PQ corpus by the backend's cgroup v2 limits). >0 = corpus cap in MB. "
        "CREATE INDEX fails fast with a clear error instead of OOM-killing the backend.",
        &cuvs_max_build_mem_mb,
        0, 0, INT_MAX,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomRealVariable(
        "cuvs.build_mem_safety_ratio",
        "Fraction of the memory left (MemAvailable, bounded by the backend's cgroup v2 limits for a corpus the backend holds) usable for a build corpus when max_build_mem_mb=0 (auto).",
        "Only used in auto mode. Lower is safer against OOM; higher allows larger builds.",
        &cuvs_build_mem_safety_ratio,
        0.5, 0.01, 0.95,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomRealVariable(
        "cuvs.max_stale_fraction",
        "Deleted-since-build row fraction above which a cagra index reroutes to CPU.",
        "Backstop for delete drift that the .stale marker misses (e.g. when "
        "vacuum_index_cleanup is off or VACUUM's failsafe bypasses ambulkdelete). "
        "Compared at plan time against the .tids build count. 1.0 disables the gate.",
        &cuvs_max_stale_fraction,
        0.10, 0.0, 1.0,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomRealVariable(
        "cuvs.filter_auto_threshold",
        "Selectivity below which filtered BF uses GPU BITSET prefilter (3O) instead of D-wedge.",
        "Selectivity = |filter| / N. Below this value, the daemon searches the CAGRA "
        "graph under a GPU BITSET mask (3O) instead of the exact D-wedge post-filter. "
        "3O is APPROXIMATE and its recall collapses on selective filters: measured "
        "0.99 at sel>=1e-3 but 0.86 / 0.48 / 0.28 at 5e-4 / 2e-4 / 1e-4, where it also "
        "stops returning a full k (ADR-082). WARNING (ADR-083, #133): selectivity is "
        "NOT the predictive variable for this collapse -- filter *shape* (its "
        "correlation with the query) is. An anti-correlated filter measured recall "
        "0.0 across the ENTIRE 0.0001-0.5 selectivity range, including sel=0.5 "
        "(500k passing rows), so no threshold here filters the failure out. The "
        "daemon detects a materially short fill and retries on the GPU exact BF "
        "prefilter (gpu_bf_prefilter, NOT the D-wedge post-filter above -- different "
        "cost model; see pg_stat_gpu_search.prefilter_fallback_count) as a "
        "mitigation, not a guarantee for every filter shape. The exact paths cover the whole range "
        "faster, so this defaults to 0.0 = always exact; raise it only to trade "
        "correctness for 3O's flat ~2ms latency. 1.0 = always 3O. 3O also remains the "
        "automatic fallback when the .vectors sidecar is missing.",
        &cuvs_filter_auto_threshold,
        0.0, 0.0, 1.0,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomRealVariable(
        "cuvs.stream_bf_selectivity_threshold",
        "Selectivity below which filtered BF streams from the .vectors sidecar (out-of-core, ADR-064).",
        "Selectivity = |filter| / N. Below this value the daemon gathers ONLY the "
        "filter-passing vectors from the on-disk .vectors sidecar (never resident "
        "whole in VRAM) and runs chunked GPU brute force — exact, for datasets that "
        "exceed VRAM. Takes precedence over cuvs.filter_auto_threshold (3O) when both "
        "would fire and the sidecar is present; falls back to 3O when it is not. "
        "Its cost scales with |filter| while D-wedge's scales with 1/selectivity, so "
        "the two exact paths cross near 0.004 (measured D-wedge/stream_bf p50: "
        "3.6/12.9 ms at 5e-3 ... 4.3/3.1 ms at 3e-3 ... 35.4/0.45 ms at 1e-4, "
        "ADR-082) — hence the default. 0.0 = off.",
        &cuvs_stream_bf_selectivity_threshold,
        0.004, 0.0, 1.0,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.stream_bf_chunk_vectors",
        "Max vectors gathered to the GPU per chunk in streaming BF (ADR-064).",
        "Footprint knob only: chunk size bounds the per-dispatch GPU buffer but does "
        "NOT affect the result — the running top-k merge is exact for any chunking. "
        "Lower it to cap VRAM use on huge filter sets; raise it to reduce dispatch "
        "count. (RMM/mempool-aware auto-sizing is a tracked ADR-065 follow-up.)",
        &cuvs_stream_bf_chunk_vectors,
        262144, 1, INT_MAX,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.max_delta_rows",
        "Max pending-insert rows merged from the .delta sidecar before CPU reroute.",
        "Phase 3A: INSERT/UPDATE append the new vector to a per-index .delta file "
        "that a query merges (CPU-exact) with the base CAGRA results — no rebuild. "
        "Above this many pending rows the planner reroutes to CPU (REINDEX to "
        "absorb the delta). 0 disables the delta and falls back to mark-stale.",
        &cuvs_max_delta_rows,
        10000, 0, INT_MAX,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomEnumVariable(
        "cuvs.delta_search",
        "Delta search mode for a cagra scan: auto (default), cpu, or gpu.",
        "Controls how pending-delta rows are searched during a cagra scan. "
        "auto: GPU-merge when the daemon can, CPU-exact fallback otherwise. "
        "cpu: always CPU-exact merge, ignore the daemon delta cache. "
        "gpu: GPU-only, no CPU fallback (may miss delta rows).",
        &cuvs_delta_search_mode,
        0,
        cuvs_delta_search_options,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomEnumVariable(
        "cuvs.search_mode",
        "Search algorithm for cagra indexes: cagra (ANN, default) or brute_force (GPU exact).",
        "Phase 3L. brute_force runs an exact GPU k-NN over the index's .vectors "
        "sidecar (recall=1.0) instead of the CAGRA graph; useful for small indexes, "
        "ground-truth generation, or when CAGRA recall is insufficient. Requires the "
        ".vectors sidecar, which CREATE INDEX USING cagra writes automatically.",
        &cuvs_search_mode,
        0,
        cuvs_search_mode_options,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomEnumVariable(
        "cuvs.gpu_bruteforce",
        "EXPERIMENTAL: route no-index vector ORDER BY ... LIMIT to a transient GPU exact brute force: off (default), auto, or on.",
        "ADR-073/ADR-074 (B). EXPERIMENTAL, hardware-dependent: on a PCIe-attached GPU "
        "transient BF does NOT beat CPU pgvector (it is memory-bound + pays per-query H2D) "
        "— NOT recommended there; use a flat index (USING flat) for read-heavy or plain "
        "pgvector (no index) for write-heavy. It becomes a first-class W1 path only on "
        "unified-memory hardware (Grace Hopper / MI300A) where the H2D penalty collapses. "
        "on: force the transient CustomScan for a single-table top-k over a NO-index "
        "relation (always fresh, exact, recall=1.0). off: never fires. auto: reserved "
        "(behaves as off) until hardware-portable cost calibration auto-enables it where it wins.",
        &cuvs_gpu_bruteforce,
        0,
        cuvs_gpu_bruteforce_options,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.gpu_bruteforce_max_mb",
        "Host-side hard cap (MB) on the per-query corpus materialized for transient GPU brute force.",
        "ADR-073 (B). A no-index brute force detoasts matching vectors into backend memory "
        "before the GPU handoff. Above this many MB the query fails closed with a clear "
        "error (add a WHERE filter, lower LIMIT, or build a flat index) instead of OOM.",
        &cuvs_gpu_bruteforce_max_mb,
        2048, 1, INT_MAX,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomEnumVariable(
        "cuvs.bf_precision",
        "Numeric precision of the resident GPU brute-force index: float32 (default) or float16.",
        "Phase 3L. float16 halves the brute-force VRAM footprint and raises throughput "
        "at a small recall cost. Only affects cuvs.search_mode='brute_force'. Changing it "
        "rebuilds the resident BF index on the next brute_force search.",
        &cuvs_bf_precision,
        0,
        cuvs_bf_precision_options,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.bf_batch_wait_us",
        "Daemon brute-force micro-batch window in microseconds (0 = disabled).",
        "Phase 3L. When > 0, the daemon coalesces concurrent brute_force search "
        "requests arriving within this window into a single GPU dispatch, raising "
        "throughput for bandwidth-bound BF search. 0 dispatches each request immediately.",
        &cuvs_bf_batch_wait_us,
        0, 0, 10000,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.cagra_batch_wait_us",
        "Daemon CAGRA micro-batch window in microseconds (0 = disabled).",
        "When > 0, the daemon can coalesce compatible single-query CAGRA searches "
        "arriving within this window into one GPU dispatch. A resident cursor batches "
        "only its initial unfiltered GPU CAGRA search. The window adds latency when "
        "there are no compatible requests. Batch dispatch can change ANN candidates.",
        &cuvs_cagra_batch_wait_us,
        0, 0, 10000,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.max_batch_queries",
        "Maximum number of query vectors accepted by pg_cuvs_batch_search in one call.",
        "Phase 3M. Bounds the query batch size accepted by pg_cuvs_batch_search (1-4096). "
        "Page-format CAGRA indexes split calls larger than 1024 queries into balanced GPU "
        "IPC chunks of at most 1024 queries. A call with more than this many queries raises an error.",
        &cuvs_max_batch_queries,
        1024, 1, 4096,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.rls_exact_chunk_keys",
        "TIDs per chunk of the exact pass for a caller a row-level security policy applies to.",
        "pg_cuvs_batch_search and cuvs_filtered_knn answer a caller the table's policy applies to from "
        "the rows PostgreSQL shows that caller. When the nearest candidates are not enough, the visible "
        "rows are streamed in chunks of this many TIDs (8 bytes each), each searched on the GPU and "
        "merged, so the memory of the pass does not grow with the table. Lower values trade speed "
        "for memory; the result does not depend on the value.",
        &cuvs_rls_exact_chunk_keys,
        CUVS_RLS_CHUNK_KEYS, 1, 1 << 26,
        PGC_SUSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.shard_count",
        "Number of GPU shards to split a CAGRA index into at build time (Phase 3F).",
        "0 or 1 keeps the legacy single-GPU unsharded index. A value >= 2 splits "
        "the index into N standalone CAGRA shard artifacts over contiguous "
        "build-order ranges; the daemon places shards across GPUs and merges a "
        "global top-k at query time. Read at CREATE INDEX/REINDEX time only.",
        &cuvs_shard_count,
        0, 0, CUVS_SHARDS_MAX,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.shard_overfetch",
        "Extra candidates fetched per shard before the global top-k merge (Phase 3G).",
        "Each shard of a sharded index is searched for k + this many candidates; the "
        "daemon then merges a global top-k. 0 (default) keeps the legacy per-shard k "
        "and is byte-identical to Phase 3F. Raise it to defend recall as shard count "
        "grows. Ignored for unsharded indexes. Read per SEARCH.",
        &cuvs_shard_overfetch,
        0, 0, 4096,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomBoolVariable(
        "cuvs.parallel_fanout",
        "Dispatch a sharded index's per-shard searches concurrently in the daemon (Phase 3G).",
        "on (default) fans out to all shards in parallel and merges a global top-k, "
        "cutting per-query latency from the sum of per-shard times toward the max. "
        "off forces the legacy sequential fanout (useful for A/B latency comparison "
        "and as a kill switch). No effect on unsharded indexes. Read per SEARCH.",
        &cuvs_parallel_fanout,
        true,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomBoolVariable(
        "cuvs.cpu_hnsw_fallback",
        "Serve queries from the CPU HNSW sidecar instead of GPU CAGRA (Phase 3I-1).",
        "When on, the daemon loads the .hnsw sidecar built alongside the CAGRA index "
        "and searches it on CPU.  Useful for GPU-less testing or when latency "
        "requirements allow CPU serving.  Default off.",
        &cuvs_cpu_hnsw_fallback,
        false,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomBoolVariable(
        "cuvs.hnsw_connectivity_check",
        "Run the structural connectivity check after a pg_cuvs_hnsw build (#203).",
        "Off (default): the check, its scratch allocation and its NOTICE are skipped and "
        "pg_cuvs_hnsw_build_info()->'connectivity' reports status 'disabled'. On: the "
        "import records reachability and weak-component counts in that object and "
        "reports them in a NOTICE. The check only reads the finished graph; it never "
        "changes edges, seeds, search results or search policy. Read per index build.",
        &cuvs_hnsw_connectivity_check,
        false,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomStringVariable(
        "cuvs.snapshot_uri",
        "GCS root URI for artifact snapshots (Phase 3C).",
        "Format: gs://bucket[/prefix]. Empty string disables GCS upload/download.",
        &cuvs_snapshot_uri,
        "",
        PGC_SUSET,
        0, NULL, NULL, NULL);

    DefineCustomStringVariable(
        "cuvs.cluster_id",
        "Cluster identifier used in the GCS artifact path (Phase 3C).",
        "Distinguishes artifacts from multiple pg_cuvs clusters sharing a bucket.",
        &cuvs_cluster_id,
        "",
        PGC_SUSET,
        0, NULL, NULL, NULL);

    DefineCustomStringVariable(
        "cuvs.gcs_key_file",
        "Path to GCP service account JSON key file (Phase 3C).",
        "Empty string uses the GCP instance metadata server for authentication.",
        &cuvs_gcs_key_file,
        "",
        PGC_SUSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.warmup_threads",
        "Number of background warmup threads in the daemon (Phase 3D).",
        "Controls how many GCS downloads can run concurrently during startup "
        "or on-demand cache miss warmup. Passed to daemon via --warmup-threads.",
        &cuvs_warmup_threads,
        2, 1, 8,
        PGC_SUSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.ivfpq_n_probes",
        "IVF clusters probed per query for ivfpq indexes (3P).",
        "Higher values improve recall at the cost of latency. "
        "Must be <= n_lists used at build time.",
        &cuvs_ivfpq_n_probes,
        64, 1, 4096,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomBoolVariable(
        "cuvs.ivfpq_exact_rerank",
        "Recompute exact distances from the .vectors sidecar and re-sort IVF-PQ candidates in the daemon.",
        "When on (default), IVF-PQ candidates returned by the GPU are reranked using exact float32 "
        "distances read from the index's .vectors sidecar when available. Set off to return raw PQ "
        "approximate distances and order.",
        &cuvs_ivfpq_exact_rerank,
        true,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.extend_chunk_size",
        "CAGRA extend max_chunk_size (3Q); 0 = auto.",
        NULL,
        &cuvs_extend_chunk_size,
        0, 0, 65536,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    DefineCustomRealVariable(
        "cuvs.compact_delete_ratio",
        "Fraction of deleted vectors that triggers auto-compact after VACUUM (3Q).",
        "Set to 0 to disable auto-compact.",
        &cuvs_compact_delete_ratio,
        0.10, 0.0, 1.0,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    prev_cuvs_utility = ProcessUtility_hook;
    ProcessUtility_hook = cuvs_process_utility;
#if PG_VERSION_NUM >= 190000
    prev_build_simple_rel_hook = build_simple_rel_hook;
    build_simple_rel_hook = cuvs_exact_relation_info;
#else
    prev_get_relation_info_hook = get_relation_info_hook;
    get_relation_info_hook = cuvs_exact_relation_info;
#endif

    /* D-wedge spike (ADR-063): Option A custom scan. */
    cuvs_register_custom_scan();
    prev_set_rel_pathlist_hook = set_rel_pathlist_hook;
    set_rel_pathlist_hook = cuvs_filtered_set_rel_pathlist;
    prev_planner_hook = planner_hook;
    planner_hook = cuvs_more_planner;

    DefineCustomBoolVariable(
        "cuvs.filtered_knn_hook",
        "Enable D-wedge Custom Scan hook (ADR-063 spike, default off).",
        "Intercepts planner path generation for CAGRA-indexed relations with a "
        "WHERE filter, injecting a GPU BF post-filter path for comparison with "
        "the cuvs_filtered_knn() Function API (Option B).",
        &cuvs_filtered_knn_hook_enabled,
        false,
        PGC_USERSET,
        0, NULL, NULL, NULL);

    /* Phase 3G.1: observe DROP INDEX of cagra indexes and notify the daemon to
     * free + unlink artifacts at transaction commit. */
    prev_object_access_hook = object_access_hook;
    object_access_hook = cuvs_object_access;
    RegisterXactCallback(cuvs_xact_callback, NULL);
    RegisterSubXactCallback(cuvs_subxact_callback, NULL);  /* ADR-060 */
    cuvs_ipc_set_wait_callback(cuvs_search_wait_should_abort);  /* 3S: cancelable search */
    cuvs_ipc_set_build_terminal_callback(cuvs_build_terminal_received);
    cuvs_ipc_set_daemon_uid(cuvs_daemon_uid);  /* #119: seed from GUC default at load time */

    /* ADR-057: test seam — CUVS_FORCE_CORPUS=memfd|shm|heap pins the build tier
     * for every backend (inherited from the postmaster env). Unset => auto. Used
     * by the leak-verification harness to exercise the T2 reaper / heap path on
     * a memfd-capable host. */
    cuvs_corpus_force_kind(getenv("CUVS_FORCE_CORPUS"));
    /* A large shared memory reservation stops between its steps when a cancel or termination is pending. */
    cuvs_shm_set_reserve_interrupt(cuvs_reserve_interrupted);

    /* ADR-057: at server (re)start, reclaim any T2 build-corpus shm orphans a
     * crashed/killed build left in a previous lifetime. The default memfd tier
     * leaves no /dev/shm name (nothing to reap); this only matters where memfd
     * is unavailable (old kernel / seccomp) and named shm is used. flock-based:
     * only dead-owner segments are unlinked, never a live build's. */
    cuvs_corpus_reap_orphans(1);

    /* Phase 4C: background auto-compaction GUCs */
    DefineCustomBoolVariable(
        "cuvs.auto_compact",
        "Automatically REINDEX CAGRA indexes when extend_count exceeds threshold.",
        NULL,
        &cuvs_auto_compact,
        false,
        PGC_SIGHUP, 0, NULL, NULL, NULL);

    DefineCustomIntVariable(
        "cuvs.auto_compact_check_interval",
        "Seconds between auto-compaction checks.",
        NULL,
        &cuvs_auto_compact_check_interval,
        60, 10, 3600,
        PGC_SIGHUP, 0, NULL, NULL, NULL);

    DefineCustomRealVariable(
        "cuvs.auto_compact_threshold",
        "Trigger REINDEX when extend_count / n_vecs exceeds this ratio.",
        "Default 0.10 triggers at 10% extended vectors.",
        &cuvs_auto_compact_threshold,
        0.10, 0.01, 1.0,
        PGC_SIGHUP, 0, NULL, NULL, NULL);

    cuvs_cover_worker_init();

    /* This worker and its startup-only setting belong to the postmaster.
     * A backend loading page-format support on demand can still serve and
     * maintain an existing index without either of them. */
#ifdef CUVS_PAGE_FORMAT
    if (cuvs_page_preloaded)
#endif
    {
        extern PGDLLEXPORT void cuvs_compaction_worker_main(Datum);
        BackgroundWorker worker;

        DefineCustomStringVariable(
            "cuvs.auto_compact_database",
            "Database to monitor for auto-compaction (empty = disabled).",
            NULL,
            &cuvs_auto_compact_database,
            "",
            PGC_POSTMASTER, 0, NULL, NULL, NULL);
        memset(&worker, 0, sizeof(worker));
        snprintf(worker.bgw_name, BGW_MAXLEN, "pg_cuvs compaction worker");
        snprintf(worker.bgw_type, BGW_MAXLEN, "pg_cuvs compaction");
        worker.bgw_flags      = BGWORKER_SHMEM_ACCESS |
                                BGWORKER_BACKEND_DATABASE_CONNECTION;
        worker.bgw_start_time = BgWorkerStart_RecoveryFinished;
        worker.bgw_restart_time = 10;
        snprintf(worker.bgw_library_name, BGW_MAXLEN, "pg_cuvs");
        snprintf(worker.bgw_function_name, BGW_MAXLEN,
                 "cuvs_compaction_worker_main");
        RegisterBackgroundWorker(&worker);
    }

#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (cuvs_page_preloaded)
        cuvs_cagra_register_recovery_launcher();
#endif

    /* Fallback observability: claim shared memory for the per-index fallback
     * counters (pg_stat_gpu_fallback). Only valid from shared_preload_libraries. */
    if (process_shared_preload_libraries_in_progress)
    {
        prev_shmem_request_hook = shmem_request_hook;
        shmem_request_hook = cuvs_fb_shmem_request;
        prev_shmem_startup_hook = shmem_startup_hook;
        shmem_startup_hook = cuvs_fb_shmem_startup;
    }
}

/* Resolve cuvs.index_dir: if empty, default to DataDir/cuvs_indexes */
static const char *
get_index_dir(void)
{
    static char buf[MAXPGPATH];

    if (cuvs_index_dir && cuvs_index_dir[0] != '\0')
        return cuvs_index_dir;

    snprintf(buf, sizeof(buf), "%s/cuvs_indexes", DataDir);
    return buf;
}

/* ADR-045 directory resolution. Precedence: (1) the index's index_dir
 * reloption, (2) the cuvs.index_dir session GUC, (3) $PGDATA/cuvs_indexes.
 * (2)+(3) are get_index_dir(); the reloption is the catalog-durable override
 * that survives a backend not having SET the GUC. */

/* Read the index_dir reloption from an open index relation's parsed rd_options.
 * Returns the stored directory, or NULL when the option is absent. The pointer
 * is valid only while indexRel is open. indexRel may belong to ANY of the AMs
 * that register an index_dir reloption — see the LAYOUT CONTRACT above
 * CuvsCagraOptions, which is what makes this unconditional cast sound. */
static const char *
cuvs_reloption_index_dir(Relation indexRel)
{
    CuvsCagraOptions *opts = (CuvsCagraOptions *) indexRel->rd_options;

    if (opts != NULL && opts->index_dir_offset != 0)
    {
        const char *dir = (const char *) opts + opts->index_dir_offset;

        if (dir[0] != '\0')
            return dir;
    }
    return NULL;
}

/* Resolver for callers holding an open index Relation (build/insert/bulkdelete):
 * reads rd_options directly, so no relcache open. */
#include "cuvs_shard_generation.h"

static bool
shard_build_directory(Relation rel, char path[512])
{
    const char *dir = cuvs_reloption_index_dir(rel);
    const char *root = dir ? dir : get_index_dir();
    char parent[512];
    struct stat st;
    CuvsGenManifest manifest;

    if (!shard_gen_paths(root, MyDatabaseId, RelationGetRelid(rel),
                         rel->rd_rel->relfilenode, parent, path))
        return false;
    if (lstat(path, &st) != 0)
    {
        if (errno == ENOENT ||
            (errno == ENOTDIR && (lstat(root, &st) != 0 || !S_ISDIR(st.st_mode))))
            return false;
        ereport(ERROR, (errmsg("cannot inspect shard generation directory: %m")));
    }
    if (!S_ISDIR(st.st_mode) ||
        shard_generation_record(path, MyDatabaseId, RelationGetRelid(rel),
                                rel->rd_rel->relfilenode, &manifest, 0) != 0)
        ereport(ERROR, (errmsg("invalid shard generation descriptor")));
    return true;
}

const char *
cuvs_resolve_index_dir_rel(Relation indexRel)
{
    const char *reldir = cuvs_reloption_index_dir(indexRel);
    static char gen[512];
    char tmp[512];

    if (shard_build_directory(indexRel, tmp))
    {
        memcpy(gen, tmp, sizeof(gen));
        return gen;
    }
    return reldir != NULL ? reldir : get_index_dir();
}

/* 3R: read CAGRA build params from a cagra index's reloptions. ints carry
 * their reloption default (64/128) when rd_options is set; defaults are applied
 * when the index has no reloptions at all. build_algo string -> CUVS_CAGRA_BUILD_*.
 * No validation: also read by compaction (cuvs_compact_rel), inside VACUUM.
 * indexRel must be a cagra index. */
static void
cuvs_cagra_reloption_build_params(Relation indexRel, int *graph_degree,
                                  int *intermediate_graph_degree, uint32_t *build_algo)
{
    CuvsCagraOptions *opts = (CuvsCagraOptions *) indexRel->rd_options;

    *graph_degree              = 64;
    *intermediate_graph_degree = 128;
    *build_algo                = CUVS_CAGRA_BUILD_AUTO;

    if (opts != NULL)
    {
        *graph_degree              = opts->graph_degree;
        *intermediate_graph_degree = opts->intermediate_graph_degree;
        if (opts->build_algo_offset != 0)
        {
            const char *s = (const char *) opts + opts->build_algo_offset;
            if (strcmp(s, "ivf_pq") == 0)
                *build_algo = CUVS_CAGRA_BUILD_IVF_PQ;
            else if (strcmp(s, "nn_descent") == 0)
                *build_algo = CUVS_CAGRA_BUILD_NN_DESCENT;
            /* else "auto"/"" -> AUTO */
        }
    }
}

/* The CAGRA ambuild resolver: the reloptions above, validated
 * intermediate_graph_degree >= graph_degree (a cuVS requirement). */
static void
cuvs_resolve_build_params_rel(Relation indexRel, int *graph_degree,
                              int *intermediate_graph_degree, uint32_t *build_algo)
{
    cuvs_cagra_reloption_build_params(indexRel, graph_degree,
                                      intermediate_graph_degree, build_algo);
    if (*intermediate_graph_degree < *graph_degree)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("pg_cuvs: intermediate_graph_degree (%d) must be >= "
                        "graph_degree (%d)",
                        *intermediate_graph_degree, *graph_degree)));
}

#ifdef CUVS_PAGE_FORMAT
const char *
cuvs_cagra_recovery_options(Relation index, int *degree, int *intermediate, uint32 *algo)
{
    cuvs_resolve_build_params_rel(index, degree, intermediate, algo);
    return cuvs_resolve_index_dir_rel(index);
}
#endif

/* An index that DROP INDEX CONCURRENTLY has passed its second commit on (indislive and indisready are false), or that such a DROP
 * left behind when it failed after that commit, is no longer maintained: INSERT, UPDATE and VACUUM skip it, so the daemon's entry
 * for it misses every later write and may name reused TIDs. Its entry and files stay until the index leaves the catalog. Functions
 * that take an index OID and read that entry refuse such an index instead of answering from it. require_valid also refuses an
 * invalid index (a conversion source must be complete). An index that CREATE INDEX CONCURRENTLY has not made ready yet is
 * refused too, with its own message. Call with the index open and its table locked to the end of the transaction: each wait of
 * DROP INDEX CONCURRENTLY waits for the transactions that hold a lock on the table when it starts, and opening the index after
 * the lock accepts the invalidation that index_set_state_flags sends, so rd_index is current. */
void
cuvs_require_maintained_index(Relation index_rel, bool require_valid, const char *caller)
{
    Form_pg_index ix = index_rel->rd_index;

    if (!ix->indislive)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("%s: index \"%s\" is being dropped and is no longer maintained",
                        caller, RelationGetRelationName(index_rel)),
                 errhint("If a DROP INDEX CONCURRENTLY of it failed, finish with DROP INDEX.")));
    if (!ix->indisready)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("%s: index \"%s\" is not ready: CREATE INDEX CONCURRENTLY has not finished building it",
                        caller, RelationGetRelationName(index_rel)),
                 errhint("Wait for CREATE INDEX CONCURRENTLY to finish; if it failed, rebuild the index with REINDEX INDEX or drop it.")));
    if (require_valid && !ix->indisvalid)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("%s: index \"%s\" is not valid", caller, RelationGetRelationName(index_rel)),
                 errhint("Rebuild it with REINDEX INDEX, or drop it.")));
}

/* graph_degree above the multi-CTA search limit is built at the requested width (user decision):
 * the build warns; searches that cannot use the graph on the GPU are reported through GRAPH_DEGREE
 * and answered exactly on the CPU. */
static void
cuvs_warn_wide_graph_degree(int graph_degree)
{
    if (graph_degree <= CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE)
        return;
    ereport(WARNING,
            (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
             errmsg("pg_cuvs: graph_degree %d is above %d, the largest a CAGRA index scan can search on the GPU",
                    graph_degree, CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE),
             errdetail("The index is built at the requested width. A CAGRA search that would run the multi-CTA kernel uses the CPU instead."),
             errhint("Use graph_degree = %d or less for GPU index scans.", CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE)));
}

/* #162: minimal read-only accessor so hnsw_export.c's pre-GPU dim-ceiling
 * check can read an existing cagra index's graph_degree without depending
 * on the CuvsCagraOptions layout, which stays local to this file (unlike
 * cuvs_resolve_build_params_rel() above, this has no side-effect validation
 * — it is meant to inspect a *source* cagra index, not the one being built).
 * Returns the cuVS default (64) when the index has no reloptions set,
 * matching add_int_reloption's own default. */
int
cuvs_cagra_reloption_graph_degree(Relation cagra_rel)
{
    CuvsCagraOptions *opts;

    if (cagra_rel == NULL || cagra_rel->rd_indam == NULL ||
        cagra_rel->rd_indam->amoptions != cuvs_cagra_amoptions)
        return 64;
    opts = (CuvsCagraOptions *) cagra_rel->rd_options;

    return (opts != NULL) ? opts->graph_degree : 64;
}

/* Resolver for the plan-time gates and shared path builders, which hold only an
 * Oid. Opens the index relcache entry WITHOUT a lock: by cost-estimation time
 * the planner already holds the lock transitively (get_relation_info opened the
 * same entry), so this is a refcount-only relcache lookup — no IPC, no CUDA, no
 * lock-manager traffic — far below the stat()/fread() the gates already perform,
 * and negligible against the per-row file I/O on the aminsert/ambulkdelete delta
 * paths. try_index_open returns NULL if the index was concurrently dropped, in
 * which case we fall back to the GUC/DataDir path. The resolved string is copied
 * into a static buffer before close so no rd_options pointer escapes. */
static const char *
cuvs_resolve_index_dir(Oid index_oid)
{
    static char buf[MAXPGPATH];
    Relation    rel = try_index_open(index_oid, NoLock);
    bool        have_reldir = false;

    if (rel != NULL)
    {
        const char *reldir = cuvs_resolve_index_dir_rel(rel);

        if (reldir != NULL)
        {
            strlcpy(buf, reldir, sizeof(buf));
            have_reldir = true;
        }
        index_close(rel, NoLock);
    }
    return have_reldir ? buf : get_index_dir();
}

/* cuVS writes every scalar of the CAGRA serialization header as a tiny NumPy
 * scalar blob (raft::serialize_scalar): magic, version, uint16 header length,
 * a padded Python-dict header, then the payload. Read one 32-bit scalar and
 * advance *off; reject anything malformed rather than guessing a width. */
static uint32
cuvs_le32(const unsigned char *p)
{
    return (uint32) p[0] | ((uint32) p[1] << 8) | ((uint32) p[2] << 16) | ((uint32) p[3] << 24);
}

static int
cuvs_npy_scalar_u32(int fd, uint64 *off, const char *descr, uint32 *out)
{
    static const unsigned char magic[6] = {0x93, 'N', 'U', 'M', 'P', 'Y'};
    unsigned char fixed[10];
    unsigned char hbuf[1024];
    unsigned char payload[4];
    unsigned int hlen;
    uint64 base = *off;

    if (pread(fd, fixed, sizeof(fixed), (off_t) base) != (ssize_t) sizeof(fixed) ||
        memcmp(fixed, magic, sizeof(magic)) != 0 || fixed[6] != 1)
        return 0;
    hlen = (unsigned int) fixed[8] | ((unsigned int) fixed[9] << 8);
    if (hlen == 0 || hlen >= sizeof(hbuf) ||
        pread(fd, hbuf, hlen, (off_t) (base + sizeof(fixed))) != (ssize_t) hlen)
        return 0;
    hbuf[hlen] = '\0';
    if (strstr((char *) hbuf, "'descr': '") == NULL ||
        strstr((char *) hbuf, descr) == NULL ||
        strstr((char *) hbuf, "'shape': ()") == NULL)
        return 0;
    base += sizeof(fixed) + hlen;
    if (pread(fd, payload, sizeof(payload), (off_t) base) != (ssize_t) sizeof(payload))
        return 0;
    *out = cuvs_le32(payload);
    *off = base + sizeof(payload);
    return 1;
}

static int
cuvs_cagra_degree_file(const char *path)
{
    unsigned char hdr[20];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t got;

    if (fd < 0)
        return 0;
    got = pread(fd, hdr, sizeof(hdr), 0);
    if (got == (ssize_t) sizeof(hdr) && cuvs_le32(hdr) == 0x53484d31u)
    {
        /* Tier1 CPU shim (SHM1): magic/metric/dim u32, n u64 (20-byte header), rows, then the
         * effective degree as a trailer. The shim is the daemon-side test
         * double; recognizing it keeps Tier1 semantics aligned with cuVS. */
        uint32 dim = cuvs_le32(hdr + 8);
        uint64 n = (uint64) cuvs_le32(hdr + 12) | ((uint64) cuvs_le32(hdr + 16) << 32);
        uint64 off;
        unsigned char db[4];
        uint32 degree;
        if (dim == 0 || n > UINT32_MAX || dim > 65535)
        {
            close(fd);
            return 0;
        }
        off = 20u + n * (uint64) dim * sizeof(float);
        if (off > UINT64_MAX - sizeof(db) || pread(fd, db, sizeof(db), (off_t) off) != (ssize_t) sizeof(db))
        {
            close(fd);
            return 0;
        }
        close(fd);
        degree = cuvs_le32(db);
        return degree >= 1 && degree <= 1024 ? (int) degree : 0;
    }

    /* cuVS v5: the four-byte float dtype string, then NPY scalar blobs for
     * int32 version, uint32 rows, uint32 dim and uint32 graph_degree. */
    if (got >= 4 && hdr[0] == '<' && hdr[1] == 'f' && hdr[2] == '4' && hdr[3] == '\0')
    {
        uint64 off = 4;
        uint32 version, rows, dim, degree;
        if (cuvs_npy_scalar_u32(fd, &off, "'<i4'", &version) &&
            cuvs_npy_scalar_u32(fd, &off, "'<u4'", &rows) &&
            cuvs_npy_scalar_u32(fd, &off, "'<u4'", &dim) &&
            cuvs_npy_scalar_u32(fd, &off, "'<u4'", &degree) &&
            version == 5 && rows > 0 && dim > 0)
        {
            close(fd);
            return degree >= 1 && degree <= 1024 ? (int) degree : 0;
        }
    }
    close(fd);
    return 0;
}

/* Actual width of the persisted graph, not merely the current reloption. This
 * keeps an ALTER INDEX that has not been rebuilt, and a small table whose cuVS
 * graph was narrowed to rows-1, on the GPU path when the graph itself is
 * searchable. For a sharded index every shard is searched as one query, so use
 * the widest shard. Returns 0 when no readable current format is found; the
 * caller then falls back to the reloption. Pure local file reads, no IPC/CUDA. */
static int
cuvs_cagra_artifact_graph_degree(Oid index_oid)
{
    char dir[MAXPGPATH];
    char path[MAXPGPATH];
    char prefix[64];
    DIR *d;
    struct dirent *de;
    int degree = 0;

    strlcpy(dir, cuvs_resolve_index_dir(index_oid), sizeof(dir));
    snprintf(path, sizeof(path), "%s/%u_%u.cagra", dir,
             (uint32_t) MyDatabaseId, (uint32_t) index_oid);
    degree = cuvs_cagra_degree_file(path);
    if (degree > 0)
        return degree;

    snprintf(prefix, sizeof(prefix), "%u_%u.s", (uint32_t) MyDatabaseId, (uint32_t) index_oid);
    d = opendir(dir);
    if (d == NULL)
        return 0;
    while ((de = readdir(d)) != NULL)
    {
        size_t plen = strlen(prefix);
        size_t nlen = strlen(de->d_name);
        const char *digits;
        int one;

        if (nlen != plen + 3 + strlen(".cagra") ||
            strncmp(de->d_name, prefix, plen) != 0 ||
            strcmp(de->d_name + nlen - strlen(".cagra"), ".cagra") != 0)
            continue;
        digits = de->d_name + plen;
        if (!isdigit((unsigned char) digits[0]) || !isdigit((unsigned char) digits[1]) ||
            !isdigit((unsigned char) digits[2]))
            continue;
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        one = cuvs_cagra_degree_file(path);
        if (one > degree)
            degree = one;
    }
    closedir(d);
    return degree;
}

/* Plan-time stale check. The daemon writes a "<db>_<idx>.stale" sidecar when a
 * heap write marks the index stale (pg_cuvs_server.c stale_file_path); we read
 * it here so the planner can route around a stale CAGRA index. Pure stat() — no
 * IPC or CUDA, so it is safe in the cost path. Naming MUST match the daemon. */
static bool
cuvs_index_is_stale(Oid index_oid)
{
    char        path[MAXPGPATH];
    struct stat st;

    snprintf(path, sizeof(path), "%s/%u_%u.stale",
             cuvs_resolve_index_dir(index_oid), (uint32_t) MyDatabaseId, (uint32_t) index_oid);
    return stat(path, &st) == 0;
}

/* Plan-time delete-drift gate. The `.stale` marker is set by ambulkdelete, but
 * VACUUM can skip ambulkdelete entirely (vacuum_index_cleanup=off, the wraparound
 * failsafe, or the <2%-dead-pages bypass), leaving a stale graph unmarked and
 * silently eroding recall. As a backstop we read the build-time corpus size from
 * the `.tids` header (32-byte fixed header, no IPC/CUDA) and compare it to the
 * planner's current live-row estimate; if the deleted fraction exceeds
 * cuvs.max_stale_fraction, treat the index as stale. Inserts (live > build) are
 * already caught per-row by aminsert, so only deletions matter here. */
static bool
cuvs_index_delete_drift_stale(Oid index_oid, double live_rows)
{
    char            path[MAXPGPATH];
    FILE           *f;
    CuvsTidsHeader  hdr;
    size_t          got;

    if (cuvs_max_stale_fraction >= 1.0 || live_rows < 0.0)
        return false;   /* gate disabled, or live count unknown */

    snprintf(path, sizeof(path), "%s/%u_%u.tids",
             cuvs_resolve_index_dir(index_oid), (uint32_t) MyDatabaseId, (uint32_t) index_oid);
    f = AllocateFile(path, PG_BINARY_R);
    if (f == NULL)
        return false;   /* no persisted artifact -> other gates/paths handle it */
    got = fread(&hdr, 1, sizeof(hdr), f);
    FreeFile(f);

    if (got != sizeof(hdr) || hdr.magic != CUVS_TIDS_MAGIC
        || hdr.version != CUVS_TIDS_VERSION || hdr.n_vecs <= 0)
        return false;
    if (live_rows >= (double) hdr.n_vecs)
        return false;   /* no net deletions vs build */

    return ((double) hdr.n_vecs - live_rows) / (double) hdr.n_vecs
           > cuvs_max_stale_fraction;
}

/* ADR-075 Phase 1: read the GLOBAL hardware profile written by the daemon at boot
 * (<index_dir>/cuvs_hw_profile). Cheap plan-time read — NO IPC, NO CUDA — modeled
 * on the .tids header gate above. Returns true + fills *out on a valid profile;
 * false on absent/corrupt (caller uses compiled DEFAULT coefficients). Not yet
 * consumed by any cost decision (Phase 2). */
static bool
cuvs_hw_profile_load(CuvsHwProfile *out)
{
    char  path[MAXPGPATH];
    FILE *f;
    int   rc;

    snprintf(path, sizeof(path), "%s/cuvs_hw_profile", get_index_dir());
    f = AllocateFile(path, PG_BINARY_R);
    if (f == NULL)
        return false;
    rc = cuvs_hw_profile_read(f, out);
    FreeFile(f);
    return rc == 0;
}

/* Plan-time daemon availability gate. The daemon creates its UDS socket only
 * after full startup (warmup + index loading). A missing socket means the
 * daemon is not yet ready or was cleanly shut down; silently raise cost so the
 * planner routes to seqscan/pgvector instead of a GPU index that cannot serve.
 *
 * A crash leaves the socket file in place (stale socket). That case is handled
 * at runtime: UNAVAILABLE → ERROR + circuit-breaker record. After N consecutive
 * errors the breaker opens and the plan-time breaker gate (checked before this
 * one) routes the next query to CPU. */
static bool
cuvs_daemon_socket_ready(void)
{
    struct stat st;

    if (cuvs_socket_path == NULL || cuvs_socket_path[0] == '\0')
        return false;
    return stat(cuvs_socket_path, &st) == 0;
}

/* Plan-time artifact-existence gate. The daemon writes a .tids file when it
 * completes a build. An index created on an empty table (ambuildempty path)
 * skips the daemon entirely, so no .tids exists. Without this gate, a query on
 * such an index would reach amgettuple, get CUVS_STATUS_NOT_FOUND from the
 * daemon, and ERROR. Instead, silence it at plan time: no .tids → no GPU
 * artifact → route to seqscan/CPU. */
/* the build record "<db>_<idx>.relfilenode" in the index's directory:
 *   <heap relfilenode> <table oid> <index relfilenode> <postmaster start of the build, unlogged indexes only, else 0>
 * Written after a build with rows (never by a rebuild with no rows, so that a TRUNCATE that commits leaves a record that no
 * longer matches, and one that rolls back leaves the matching one). The first two fields are what the GCS cold registry reads. */
/* the daemon reads the build record when it loads a build from disk, and it may run as another uid (#87): the backend's umask
 * (077) would leave the record 0600. Every writer of the record opens it with this. */
static FILE *
cuvs_open_build_record(const char *path)
{
    FILE *f = fopen(path, "w");
    if (f)
        (void) fchmod(fileno(f), 0644);   /* guarantee daemon (other uid) read access, as for the other files it reads (#87) */
    return f;
}

static void
cuvs_write_build_record(Relation heapRel, Relation indexRel)
{
    char sidecar[MAXPGPATH];
    long long pm_start = indexRel->rd_rel->relpersistence == RELPERSISTENCE_UNLOGGED ? (long long) PgStartTime : 0;
    FILE *f;

    snprintf(sidecar, sizeof(sidecar), "%s/%u_%u.relfilenode",
             cuvs_resolve_index_dir_rel(indexRel), (uint32_t) MyDatabaseId, (uint32_t) RelationGetRelid(indexRel));
    f = cuvs_open_build_record(sidecar);
    if (f)
    {
        fprintf(f, "%u %u %u %lld\n", (uint32_t) heapRel->rd_rel->relfilenode, (uint32_t) RelationGetRelid(heapRel),
                (uint32_t) indexRel->rd_rel->relfilenode, pm_start);
        fclose(f);
    }
    /* Non-fatal: without a record the build is not used (cuvs_build_current) until the next REINDEX writes one. */
}

/* per relcache life of the index (rd_amcache is freed whenever the index's relcache entry is rebuilt, which every change of
 * its relfilenode causes): whether its build record matches the catalog's index. rd_amcache of a cagra, flat or ivfpq index
 * is the one CuvsCagraRelCache (cuvs_cagra_pages.h), which also holds the page-format flag and the aminsert stale mark of Phase 2,
 * so the identity fields live there. */
typedef CuvsCagraRelCache CuvsIndexAmCache;

/* why a build is or is not the one for the catalog's index (cuvs_build_identity). */
typedef enum CuvsIdentityReason
{
    CUVS_ID_CURRENT = 0,
    CUVS_ID_NO_RECORD,          /* no build record (an ivfpq index of an earlier version, or a build whose record could not be written) */
    CUVS_ID_OLDER_RECORD,       /* a record of an earlier version that does not match the table as it is now */
    CUVS_ID_OTHER_RELFILENODE,  /* built for another index relfilenode (rebuilt, rolled back, moved to another tablespace) */
    CUVS_ID_OTHER_HEAP,         /* the index's relfilenode, another of the table: moved by ALTER TABLE SET TABLESPACE (rows and TIDs as
                                 * they were; current for searches) or rewritten and its indexes not rebuilt yet (a source being
                                 * exported in the same statement: not current for that, cuvs_build_current_strict_oid) */
    CUVS_ID_DAEMON_REFUSED,     /* judged current here but refused by the daemon (it could not read or match the record) */
    CUVS_ID_EMPTIED,            /* emptied in place (TRUNCATE in the transaction that created it, ON COMMIT DELETE ROWS) */
    CUVS_ID_RESTARTED           /* an UNLOGGED index built before the running postmaster (or a record of an earlier version) */
} CuvsIdentityReason;

static const char *
cuvs_identity_reason_text(int r)
{
    switch (r)
    {
        case CUVS_ID_CURRENT:           return "current";
        case CUVS_ID_NO_RECORD:         return "no build record";
        case CUVS_ID_OLDER_RECORD:      return "build record of an earlier version that does not match the table";
        case CUVS_ID_OTHER_RELFILENODE: return "built for another relfilenode of the index";
        case CUVS_ID_OTHER_HEAP:        return "current; the table has another relfilenode since the build (SET TABLESPACE), so it is not exported as a source";
        case CUVS_ID_DAEMON_REFUSED:    return "the daemon refused its build (its record may be unreadable to the daemon's user)";
        case CUVS_ID_EMPTIED:           return "emptied in place since its build";
        case CUVS_ID_RESTARTED:         return "unlogged index built before the last restart";
        default:                        return "unknown";
    }
}

static CuvsIndexAmCache *
cuvs_index_amcache(Relation indexRel)
{
    return cuvs_cagra_relation_cache(indexRel);
}

/* is the build on disk (and in the daemon) the one made for the catalog's index as it is now? The record must name the index's
 * current relfilenode, and for an unlogged index the postmaster the build was made under (a crash restart resets unlogged relations
 * without changing their relfilenode; any restart is treated alike). Reads the record once per relcache life: no system call on a
 * search otherwise. Not current: the planner takes the heap, aminsert adds nothing, the functions refuse. */
/* judge the build record of indexRel against the catalog (see cuvs_build_current). A record of this version must name the
 * index's relfilenode and its table's (while a table is rewritten its indexes are rebuilt one by one, and one not
 * rebuilt yet still names its own relfilenode with the new heap). A record of an earlier version (two fields: heap relfilenode and
 * table oid, written by cagra and flat builds up to 0.9.2) is accepted when both still match the table, which is then the table the
 * build was made from. Nothing is written for it (a standby, a read-only index_dir, a full disk): the request
 * carries the heap relfilenode, and the daemon accepts a build loaded with such a record for that heap by the same rule
 * (entry_current). States in which accepting it is wrong are states 0.9.2 already answers wrongly from: see docs/reference.md. An
 * UNLOGGED index's earlier record is not accepted (no postmaster start time to rule out a crash reset). Only reads, no write. */
static int
cuvs_build_identity(Relation indexRel, bool make_readable)
{
    char path[MAXPGPATH];
    unsigned heap_rfn = 0, table_oid = 0, index_rfn = 0;
    long long pm_start = 0;
    FILE *f;
    int n = 0;
    bool unlogged = indexRel->rd_rel->relpersistence == RELPERSISTENCE_UNLOGGED;
    uint32_t heap_now;

    /* a page-format CAGRA index keeps its build in its own pages and names it with its nonces; it has no build record and
     * no legacy daemon entry to judge. Only legacy builds, including write-policy pages, are judged here. */
    if (cuvs_cagra_has_pages(indexRel))
        return CUVS_ID_CURRENT;
    heap_now = cuvs_heap_rfn_of(indexRel);
    snprintf(path, sizeof(path), "%s/%u_%u.relfilenode",
             cuvs_resolve_index_dir_rel(indexRel), (uint32_t) MyDatabaseId, (uint32_t) RelationGetRelid(indexRel));
    f = fopen(path, "r");
    if (!f)
        return CUVS_ID_NO_RECORD;
    n = fscanf(f, "%u %u %u %lld", &heap_rfn, &table_oid, &index_rfn, &pm_start);
    fclose(f);
    if (n == 4)
    {
        if (index_rfn == 0)
            return CUVS_ID_EMPTIED;
        if (index_rfn != (uint32_t) indexRel->rd_rel->relfilenode)
            return CUVS_ID_OTHER_RELFILENODE;
        if (heap_now == 0 || heap_rfn != heap_now)
            return CUVS_ID_OTHER_HEAP;
        if (unlogged && pm_start != (long long) PgStartTime)
            return CUVS_ID_RESTARTED;
        return CUVS_ID_CURRENT;
    }
    if (n == 2)
    {
        if ((Oid) table_oid != indexRel->rd_index->indrelid || heap_now == 0 || heap_rfn != heap_now)
            return CUVS_ID_OLDER_RECORD;
        if (unlogged)
            return CUVS_ID_RESTARTED;
        /* The daemon judges this record too, and may run as another uid (#87): an earlier version left it 0600 (the backend's umask).
         * Make it readable; only its mode changes, and where that fails (a read-only index_dir) the refusal below is what remains. */
        if (make_readable)
            (void) chmod(path, 0644);
        return CUVS_ID_CURRENT;
    }
    return CUVS_ID_NO_RECORD;
}

/* a build is used for searches, inserts and the functions when it was made for the index's relfilenode,
 * whatever the table's relfilenode is now: the only command that gives the table a new relfilenode and leaves its indexes alone is
 * ALTER TABLE SET TABLESPACE, which copies the blocks (rows and TIDs unchanged). Every rewrite (VACUUM FULL, CLUSTER, TRUNCATE, SET
 * LOGGED/UNLOGGED, SET ACCESS METHOD, a type change) rebuilds the indexes too, so they get new relfilenodes; between the heap's swap
 * and an index's own rebuild nothing but the same statement can use it (AccessExclusiveLock), and the one thing it does with another
 * index is export it as a source (pg_cuvs_hnsw), which asks cuvs_build_current_strict_oid. */
static bool
cuvs_identity_usable(int reason)
{
    return reason == CUVS_ID_CURRENT || reason == CUVS_ID_OTHER_HEAP;
}

/* is the build on disk (and in the daemon) the one made for the catalog's index as it is now? cuvs_build_identity decides,
 * once per relcache life (rd_amcache is freed whenever the index's relcache entry is rebuilt, which every change of its relfilenode
 * causes): no system call on a search otherwise. Not current: the planner takes the heap, aminsert adds nothing, the functions
 * refuse. With notice, a build that is not current is reported once per index in this backend (NOTICE): the planner and the
 * functions ask with it, aminsert without (not on every INSERT). Past 256 indexes nothing more is reported. */
static bool cuvs_build_refused(Relation indexRel);
#include "cuvs_legacy_replay_test.h"


/* Serialize same-UID flat/ivfpq legacy REINDEX abort recovery per index.
 * Holds ShareLock(heap) and restore.lock across PG sidecar restore, daemon
 * ABORT publication, and archive cleanup; concurrent readers hit EWOULDBLOCK
 * and are fenced to the exact heap scan. */
static bool
cuvs_replay_legacy_pg_abort(Relation index, unsigned old_rfn, unsigned new_rfn,
                            uint32 heap_rfn, uint64_t xid, bool check_index_rfn)
{
    Oid oid = RelationGetRelid(index);
    Oid heap = index->rd_index->indrelid;
    volatile int lock_fd = -1;
    volatile bool fence = true;

#ifdef CUVS_TEST_HOOKS
    cuvs_test_latch_gate("CUVS_TEST_LEGACY_REPLAY_PRELOCK_GATE");
#endif
    if (!ConditionalLockRelationOid(heap, ShareLock))
        return true;
    PG_TRY();
    {
        if ((!check_index_rfn || index->rd_rel->relfilenode == old_rfn) &&
            cuvs_heap_rfn_of(index) == heap_rfn)
        {
            int lfd = -1;
            int rrc = cuvs_legacy_pg_restore_locked(oid, xid, old_rfn, new_rfn, heap_rfn, &lfd);
            lock_fd = lfd;
            if (rrc == 0)
                fence = false;
            else if (rrc > 0)
            {
                int rc = cuvs_ipc_legacy_reindex(cuvs_socket_path, CUVS_LEGACY_REINDEX_ABORT,
                                                 MyDatabaseId, oid, new_rfn, heap_rfn, xid,
                                                 GetSystemIdentifier(), NULL, 0);
                if (rc == CUVS_STATUS_OK)
                {
                    cuvs_legacy_pg_clear(oid, xid);
                    fence = false;
                }
            }
        }
    }
    PG_FINALLY();
    {
        if (lock_fd >= 0)
            close(lock_fd);
        UnlockRelationOid(heap, ShareLock);
    }
    PG_END_TRY();
    return fence;
}

/* Return true while the intent must still fence the index path. Only a
 * backend with the matching catalog identity and a definite full-XID
 * outcome can request replay. The caller holds an index relation lock. */
static bool
cuvs_replay_legacy_reindex_rfn(Relation index, uint32_t expected_index_rfn)
{
    char dir[MAXPGPATH], description[128], extra;
    struct stat st;
    unsigned old_rfn, new_rfn;
    unsigned long long xid;
    uint32_t index_rfn, heap_rfn, phase, xid_phase;
    bool check_index_rfn = (expected_index_rfn == 0);
    Oid oid = RelationGetRelid(index);
    CuvsIndexAmCache *cache;
    int rc;

    if (!cuvs_index_dir || !cuvs_index_dir[0] || !cuvs_socket_path || !cuvs_socket_path[0])
        return false;
    rc = snprintf(dir, sizeof(dir), "%s/.legacy-reindex-%u-%u", cuvs_index_dir, MyDatabaseId, oid);
    if (rc < 0 || rc >= sizeof(dir))
        return false;
    rc = lstat(dir, &st);
    if (rc != 0 && errno == ENOENT)
        return false;
    if (!cuvs_am_has_daemon_entry(index->rd_rel->relam) ||
        strcmp(cuvs_resolve_index_dir_rel(index), cuvs_index_dir) != 0)
        return false;
#ifdef CUVS_PAGE_FORMAT
    if (index->rd_rel->relam == get_am_oid("cagra", true) && cuvs_cagra_has_pages(index))
        return false;
#endif
    cache = cuvs_index_amcache(index);
    cache->identity_checked = false;
    if (rc != 0 || !S_ISDIR(st.st_mode) || RecoveryInProgress())
        return true;

    index_rfn = check_index_rfn ? index->rd_rel->relfilenode : expected_index_rfn;
    heap_rfn = cuvs_heap_rfn_of(index);
    rc = cuvs_ipc_legacy_reindex(cuvs_socket_path, CUVS_LEGACY_REINDEX_QUERY,
                                MyDatabaseId, oid, index_rfn, heap_rfn, 0,
                                GetSystemIdentifier(), description, sizeof(description));
    if (rc == CUVS_STATUS_NOT_FOUND)
        return false;
    if (rc != CUVS_STATUS_OK ||
        sscanf(description, "%u %u %llu %c", &old_rfn, &new_rfn, &xid, &extra) != 3)
        return true;

    xid_phase = cuvs_legacy_xid_status(xid);
    phase = 0;
    if (index_rfn == new_rfn && xid_phase == CUVS_LEGACY_REINDEX_COMMIT)
        phase = CUVS_LEGACY_REINDEX_COMMIT;
    else if (index_rfn == old_rfn && xid_phase == CUVS_LEGACY_REINDEX_ABORT)
        phase = CUVS_LEGACY_REINDEX_ABORT;
    if (!phase)
        return true;
    if (phase == CUVS_LEGACY_REINDEX_ABORT)
    {
        char path[MAXPGPATH];
        if (st.st_uid != geteuid() ||
            (cuvs_daemon_uid >= 0 && (uid_t)cuvs_daemon_uid != geteuid()))
            return cuvs_test_replay_split(index, old_rfn, new_rfn, heap_rfn, xid, check_index_rfn);
        snprintf(path, sizeof(path), "%s/needs-selection", dir);
        if (lstat(path, &st) == 0)
            return cuvs_test_replay_dirty(index, dir, old_rfn, new_rfn, heap_rfn, xid, check_index_rfn);
        if (index->rd_rel->relam != get_am_oid("cagra", true))
            return cuvs_replay_legacy_pg_abort(index, old_rfn, new_rfn, heap_rfn, xid, check_index_rfn);
    }

    rc = cuvs_ipc_legacy_reindex(cuvs_socket_path, phase, MyDatabaseId, oid, new_rfn,
                                 heap_rfn, xid, GetSystemIdentifier(), NULL, 0);
    if (rc == CUVS_STATUS_OK)
        cuvs_legacy_pg_clear(oid, xid);
    return rc != CUVS_STATUS_OK;
}

static bool
cuvs_replay_legacy_reindex(Relation index, CuvsIndexAmCache *cache)
{
    (void) cache;
    return cuvs_replay_legacy_reindex_rfn(index, 0);
}

static bool
cuvs_build_current_ex(Relation indexRel, bool notice)
{
    CuvsIndexAmCache *c = cuvs_index_amcache(indexRel);

    if (notice && cuvs_replay_legacy_reindex(indexRel, c))
        return false;
    if (c->identity_checked && c->identity_reason == CUVS_ID_DAEMON_REFUSED && !cuvs_build_refused(indexRel))
        c->identity_checked = false;   /* the record changed since the refusal: judge it again */
    if (!c->identity_checked)
    {
        c->identity_reason = cuvs_build_identity(indexRel, true);
        if (cuvs_identity_usable(c->identity_reason) && cuvs_build_refused(indexRel))
            c->identity_reason = CUVS_ID_DAEMON_REFUSED;   /* outlives this relcache entry */
        c->identity_current = cuvs_identity_usable(c->identity_reason);
        c->identity_checked = true;
    }
    if (notice && !c->identity_current && !c->identity_noticed)
    {
        static Oid  noticed[256];
        static int  n_noticed;
        Oid         oid = RelationGetRelid(indexRel);
        bool        seen = false;

        c->identity_noticed = true;
        for (int i = 0; i < n_noticed; i++)
            if (noticed[i] == oid) { seen = true; break; }
        if (!seen && n_noticed < (int) lengthof(noticed))
        {
            noticed[n_noticed++] = oid;
            ereport(NOTICE,
                    (errmsg("pg_cuvs: index \"%s\" answers from the table until REINDEX: %s",
                            RelationGetRelationName(indexRel), cuvs_identity_reason_text(c->identity_reason)),
                     errhint("pg_cuvs_build_identity_status() lists every such index.")));
        }
    }
    return c->identity_current;
}
bool cuvs_build_current_oid(Oid index_oid);
/* A mixed pair found at startup may mark this index stale. Only an existing
 * interrupted intent may try the regular identity/outcome verifier before
 * this planner gate. A genuine stale marker still disables the path. */
static bool
cuvs_legacy_intent_present(Oid index)
{
    char path[MAXPGPATH];
    struct stat st;

    if (!cuvs_index_dir || !cuvs_index_dir[0])
        return false;
    snprintf(path, sizeof(path), "%s/.legacy-reindex-%u-%u", cuvs_index_dir, MyDatabaseId, index);
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool
cuvs_test_legacy_resume_stale(Oid index)
{
    return cuvs_legacy_intent_present(index) &&
        cuvs_build_current_oid(index) && !cuvs_index_is_stale(index);
}

static bool
cuvs_build_current(Relation indexRel)
{
    return cuvs_build_current_ex(indexRel, true);
}

bool cuvs_build_current_oid(Oid index_oid);
bool
cuvs_build_current_oid(Oid index_oid)
{
    Relation r = RelationIdGetRelation(index_oid);   /* relcache; the caller holds a lock on the index */
    bool     current = false;

    if (RelationIsValid(r))
    {
        current = cuvs_build_current(r);
        RelationClose(r);
    }
    return current;
}

/* for exporting a cagra build as the source of another index: the build must be of the
 * table's relfilenode too. In a rewrite (VACUUM FULL, CLUSTER, ALTER TABLE) the indexes are rebuilt in OID order after the heap's
 * swap, so a source rebuilt after the index being built still holds the old heap's TIDs. */
bool cuvs_build_current_strict_oid(Oid index_oid);
bool
cuvs_build_current_strict_oid(Oid index_oid)
{
    bool current = false;
    Relation r = RelationIdGetRelation(index_oid);
    if (RelationIsValid(r))
    {
        /* judged now, not from this relcache life's cache: a search earlier in the session may have cached CURRENT
         * before the rewrite swapped the heap. One fopen per export (exports are rare). */
        current = cuvs_build_identity(r, false) == CUVS_ID_CURRENT && !cuvs_build_refused(r);
        RelationClose(r);
    }
    return current;
}

/* every cagra, flat and ivfpq index of this database with whether its build is the one for the index as the
 * catalog has it now, and why not: the indexes that answer from the table until REINDEX (after an upgrade, the ones whose record could
 * not be accepted). It only judges: nothing is written, and an index whose lock another session holds (a REINDEX, a
 * DROP) is not waited for; its row says so, with current NULL. */
PG_FUNCTION_INFO_V1(pg_cuvs_build_identity_status);
Datum
pg_cuvs_build_identity_status(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc      tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext  per_query_ctx, oldcontext;
    Oid            ams[3];
    const char    *am_names[3] = {"cagra", "flat", "ivfpq"};
    List          *oids = NIL;
    List          *ams_of = NIL;
    ListCell      *lc, *lc2;
    Relation       pgclass;
    TableScanDesc  scan;
    HeapTuple      tup;

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo) || !(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED), errmsg("pg_cuvs_build_identity_status: set-valued function called in a context that cannot accept a set")));
    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        elog(ERROR, "pg_cuvs_build_identity_status: return type must be a row type");
    for (int i = 0; i < 3; i++)
        ams[i] = get_am_oid(am_names[i], true);

    pgclass = table_open(RelationRelationId, AccessShareLock);
    scan = table_beginscan_catalog(pgclass, 0, NULL);
    while ((tup = heap_getnext(scan, ForwardScanDirection)) != NULL)
    {
        Form_pg_class cf = (Form_pg_class) GETSTRUCT(tup);
        if (cf->relkind != RELKIND_INDEX)
            continue;
        for (int i = 0; i < 3; i++)
            if (OidIsValid(ams[i]) && cf->relam == ams[i])
            {
                oids = lappend_oid(oids, cf->oid);
                ams_of = lappend_int(ams_of, i);
                break;
            }
    }
    table_endscan(scan);
    table_close(pgclass, AccessShareLock);

    per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
    oldcontext = MemoryContextSwitchTo(per_query_ctx);
    tupstore = tuplestore_begin_heap(true, false, work_mem);
    rsinfo->returnMode = SFRM_Materialize;
    rsinfo->setResult = tupstore;
    rsinfo->setDesc = CreateTupleDescCopy(tupdesc);
    MemoryContextSwitchTo(oldcontext);

    forboth(lc, oids, lc2, ams_of)
    {
        Oid      oid = lfirst_oid(lc);
        Relation r;
        Datum    values[4];
        bool     nulls[4] = {false, false, false, false};
        int      reason;

        values[0] = ObjectIdGetDatum(oid);
        values[1] = DirectFunctionCall1(namein, CStringGetDatum(am_names[lfirst_int(lc2)]));
        if (!ConditionalLockRelationOid(oid, AccessShareLock))
        {
            nulls[2] = true;
            values[3] = CStringGetTextDatum("not judged: another session holds a lock on the index");
            tuplestore_putvalues(tupstore, rsinfo->setDesc, values, nulls);
            continue;
        }
        r = try_index_open(oid, NoLock);
        if (!r)
        {
            UnlockRelationOid(oid, AccessShareLock);
            continue;   /* dropped meanwhile */
        }
        reason = cuvs_build_identity(r, false);   /* the status function only judges, not even the mode */
        if (cuvs_identity_usable(reason) && cuvs_build_refused(r))
            reason = CUVS_ID_DAEMON_REFUSED;         /* what this backend's plans use; no cache is written */
        values[2] = BoolGetDatum(cuvs_identity_usable(reason));
        values[3] = CStringGetTextDatum(cuvs_identity_reason_text(reason));
        index_close(r, AccessShareLock);
        tuplestore_putvalues(tupstore, rsinfo->setDesc, values, nulls);
    }
    return (Datum) 0;
}

/* the daemon refused a request because its build is not the catalog's index (another session rolled back a rebuild, which
 * does not invalidate this backend's relcache): read the record again on the next plan. */
static void
cuvs_build_identity_forget(Oid index_oid)
{
    Relation r = RelationIdGetRelation(index_oid);
    if (RelationIsValid(r))
    {
        if (r->rd_amcache)
            ((CuvsIndexAmCache *) r->rd_amcache)->identity_checked = false;
        RelationClose(r);
    }
}

/* the daemon refused a build this backend judges current (it may not read the record: an earlier
 * version's record left 0600 with a daemon of another uid on a read-only index_dir). Remembered in this backend by (index, relfilenode)
 * so that it outlives relcache rebuilds (VACUUM, ANALYZE) and goes with the next REINDEX, and every cached plan on the table is told
 * at once (a nontransactional relcache invalidation, as cuvs_mark_index_stale does: the statement is about to fail, and a
 * transactional one is not sent on abort), so a generic plan is planned again and takes the heap. */
/* an entry also keeps what the record looked like (mode, owner, group, mtime) when the daemon refused it. Every
 * 60 s at most a backend that plans the index looks at the record again; if an operator changed it (chmod, chown, a new record), the
 * refusal is forgotten and the next statement asks the daemon again. A full table overwrites nothing: an index refused past 256 is
 * remembered for its relcache life only. */
#define CUVS_REFUSED_RECHECK_S 60
static struct { Oid oid; Oid relfilenode; mode_t mode; uid_t uid; gid_t gid; time_t mtime; time_t next_check; } cuvs_refused[256];
static int cuvs_n_refused;

static bool
cuvs_refused_record_stat(Relation indexRel, struct stat *st)
{
    char path[MAXPGPATH];
    snprintf(path, sizeof(path), "%s/%u_%u.relfilenode",
             cuvs_resolve_index_dir_rel(indexRel), (uint32_t) MyDatabaseId, (uint32_t) RelationGetRelid(indexRel));
    return stat(path, st) == 0;
}

static bool
cuvs_build_refused(Relation indexRel)
{
    for (int i = 0; i < cuvs_n_refused; i++)
    {
        struct stat st;
        time_t      now;

        if (cuvs_refused[i].oid != RelationGetRelid(indexRel) || cuvs_refused[i].relfilenode != indexRel->rd_rel->relfilenode)
            continue;
        now = time(NULL);
        if (now < cuvs_refused[i].next_check)
            return true;
        cuvs_refused[i].next_check = now + CUVS_REFUSED_RECHECK_S;
        if (cuvs_refused_record_stat(indexRel, &st)
            && st.st_mode == cuvs_refused[i].mode && st.st_uid == cuvs_refused[i].uid && st.st_gid == cuvs_refused[i].gid
            && st.st_mtime == cuvs_refused[i].mtime)
            return true;
        cuvs_refused[i] = cuvs_refused[--cuvs_n_refused];   /* the record changed: ask the daemon again */
        return false;
    }
    return false;
}

/* tell every cached plan on the index's table at once, this backend's too: a nontransactional relcache invalidation of the table
 * (the statement is about to fail, and a transactional one is not sent on abort), so a generic plan is planned again. */
static void
cuvs_replan_table_of(Oid index_oid)
{
    Relation r = RelationIdGetRelation(index_oid);
    if (RelationIsValid(r))
    {
        SharedInvalidationMessage msg;

        memset(&msg, 0, sizeof(msg));
        msg.rc.id = SHAREDINVALRELCACHE_ID;
        msg.rc.dbId = MyDatabaseId;
        msg.rc.relId = r->rd_index->indrelid;
        RelationClose(r);
        SendSharedInvalidMessages(&msg, 1);
    }
}

static void
cuvs_build_identity_refused(Oid index_oid)
{
    Relation r = RelationIdGetRelation(index_oid);
    if (RelationIsValid(r))
    {
        CuvsIndexAmCache *c = cuvs_index_amcache(r);

        if (!cuvs_build_refused(r) && cuvs_n_refused < (int) lengthof(cuvs_refused))
        {
            struct stat st;
            int slot = cuvs_n_refused++;

            memset(&st, 0, sizeof(st));
            (void) cuvs_refused_record_stat(r, &st);
            cuvs_refused[slot].oid = index_oid;
            cuvs_refused[slot].relfilenode = r->rd_rel->relfilenode;
            cuvs_refused[slot].mode = st.st_mode;
            cuvs_refused[slot].uid = st.st_uid;
            cuvs_refused[slot].gid = st.st_gid;
            cuvs_refused[slot].mtime = st.st_mtime;
            cuvs_refused[slot].next_check = time(NULL) + CUVS_REFUSED_RECHECK_S;
        }
        c->identity_reason = CUVS_ID_DAEMON_REFUSED;
        c->identity_current = false;
        c->identity_checked = true;
        RelationClose(r);
        cuvs_replan_table_of(index_oid);
    }
}

/* a rebuild with no rows under the SAME index relfilenode (PostgreSQL empties a table in place when it was created, or got a
 * new relfilenode, in the current (sub)transaction: TRUNCATE through heap_truncate_one_rel, and ON COMMIT DELETE ROWS through
 * heap_truncate; both rebuild every index with zero rows under its relfilenode). The record would still call the old build current,
 * so it is rewritten as an empty build (index relfilenode 0), and this backend's cached result is forgotten. When the record
 * names the current relfilenode: in place means a rollback throws that physical file away, so nothing that survives the rollback
 * depended on the record; a rebuild that got a new relfilenode leaves such a record alone (it no longer matches, and after a
 * rollback it matches the old relfilenode again). A record of an earlier version (heap and table only) is rewritten in either
 * case, because it would still match: after a rollback the old build is then not used until REINDEX. */
static void
cuvs_record_empty_in_place(Relation heapRel, Relation indexRel)
{
    char path[MAXPGPATH];
    unsigned heap_rfn = 0, table_oid = 0, index_rfn = 0;
    long long pm_start = 0;
    FILE *f;
    bool in_place = false;

    snprintf(path, sizeof(path), "%s/%u_%u.relfilenode",
             cuvs_resolve_index_dir_rel(indexRel), (uint32_t) MyDatabaseId, (uint32_t) RelationGetRelid(indexRel));
    f = fopen(path, "r");
    if (f)
    {
        int fields = fscanf(f, "%u %u %u %lld", &heap_rfn, &table_oid, &index_rfn, &pm_start);

        /* A record of an earlier version (heap and table only) still matches after a rebuild that keeps the heap, so
         * the emptied build must be named here too, or the old build answers again if its DROP is never delivered. */
        in_place = fields == 2 ||
                   (fields >= 3 && index_rfn != 0 && index_rfn == (uint32_t) indexRel->rd_rel->relfilenode);
        fclose(f);
    }
    if (in_place)
    {
        f = cuvs_open_build_record(path);
        if (f)
        {
            fprintf(f, "%u %u 0 0\n", (uint32_t) heapRel->rd_rel->relfilenode, (uint32_t) RelationGetRelid(heapRel));
            fclose(f);
        }
        else
            ereport(WARNING,
                    (errmsg("pg_cuvs: index \"%s\" was emptied in place and its build record could not be rewritten: %m",
                            RelationGetRelationName(indexRel)),
                     errhint("REINDEX INDEX %s before using it.", quote_identifier(RelationGetRelationName(indexRel)))));
    }
    if (indexRel->rd_amcache)
        ((CuvsIndexAmCache *) indexRel->rd_amcache)->identity_checked = false;
}

/* a function path asked for an index whose build is not the catalog's index; there is no exact path there. */
CUVS_PG_NORETURN_PREFIX void cuvs_report_not_current(Oid index_oid) CUVS_PG_NORETURN_SUFFIX;
void
cuvs_report_not_current(Oid index_oid)
{
    const char *name = get_rel_name(index_oid);
    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             errmsg("pg_cuvs: index %s has no GPU build for its current contents", name ? quote_identifier(name) : "<unknown>"),
             errdetail("The index was rebuilt, truncated or rolled back since its build, or its build has no record (built by an older version)."),
             errhint("REINDEX INDEX %s. Index scans answer from the table until then.", name ? quote_identifier(name) : "<index>")));
}

static bool
cuvs_index_has_artifact(Oid index_oid)
{
    char        path[MAXPGPATH];
    struct stat st;

    snprintf(path, sizeof(path), "%s/%u_%u.tids",
             cuvs_resolve_index_dir(index_oid), (uint32_t) MyDatabaseId, (uint32_t) index_oid);
    return stat(path, &st) == 0;
}

/* ----------------------------------------------------------------
 * Phase 3A pending-delta sidecar (CPU MVP)
 *
 * INSERT/UPDATE append the new vector to "<db>_<idx>.delta" instead of marking
 * the index stale, so the daemon keeps serving the base CAGRA and the backend
 * merges base + CPU-exact delta candidates at scan time. The delta is tied to
 * its base build via base_tids_crc32 (the .tids body CRC); a REINDEX rewrites
 * the base and invalidates a leftover delta. All reads here are local file I/O
 * (no IPC/CUDA), safe in the planner.
 * ---------------------------------------------------------------- */

/* Build "<index_dir>/<db>_<idx>.delta". */
static void
cuvs_delta_path(Oid index_oid, char *buf, size_t buflen)
{
    snprintf(buf, buflen, "%s/%u_%u.delta",
             cuvs_resolve_index_dir(index_oid), (uint32_t) MyDatabaseId, (uint32_t) index_oid);
}

/* Read only the base .tids header. A missing or unreadable artifact
 * supplies neither a generation token nor a known base dimension. */
static bool
cuvs_read_tids_header(Oid index_oid, const char *dir, CuvsTidsHeader *hdr)
{
    char path[MAXPGPATH];
    FILE *f;
    size_t got;

    snprintf(path, sizeof(path), "%s/%u_%u.tids",
             dir, (uint32_t) MyDatabaseId, (uint32_t) index_oid);
    f = AllocateFile(path, PG_BINARY_R);
    if (f == NULL)
        return false;
    got = fread(hdr, 1, sizeof(*hdr), f);
    FreeFile(f);
    return got == sizeof(*hdr) && hdr->magic == CUVS_TIDS_MAGIC
           && hdr->version == CUVS_TIDS_VERSION;
}

static bool
cuvs_read_tids_crc(Oid index_oid, uint32_t *crc_out)
{
    CuvsTidsHeader hdr;

    if (!cuvs_read_tids_header(index_oid, cuvs_resolve_index_dir(index_oid), &hdr))
        return false;
    *crc_out = hdr.body_crc32;
    return true;
}

/* Plan-time gate: a .delta that exists but cannot be merged forces CPU reroute.
 * Unusable = corrupt header, body-size mismatch (truncation), n_rows over
 * cuvs.max_delta_rows, or generation mismatch vs the current base .tids. A
 * missing .delta is usable (base-only path). Pure file reads. */
static bool
cuvs_index_delta_unusable(Oid index_oid)
{
    char            path[MAXPGPATH];
    FILE           *f;
    CuvsDeltaHeader hdr;
    long            fsize;
    uint32_t        base_crc;

    cuvs_delta_path(index_oid, path, sizeof(path));
    f = AllocateFile(path, PG_BINARY_R);
    if (f == NULL)
        return false;   /* no delta -> base-only path is fine */

    if (cuvs_delta_read_header(f, &hdr) != 0
        || fseek(f, 0, SEEK_END) != 0
        || (fsize = ftell(f)) < (long) sizeof(hdr))
    {
        FreeFile(f);
        return true;    /* corrupt / unreadable */
    }
    FreeFile(f);

    if (cuvs_delta_validate(&hdr, (int64_t) fsize - (int64_t) sizeof(hdr)) != 0)
        return true;    /* truncated / oversized body */
    if (hdr.n_rows > (int64_t) cuvs_max_delta_rows)
        return true;    /* too big to merge -> CPU reroute (REINDEX) */
    if (!cuvs_read_tids_crc(index_oid, &base_crc)
        || base_crc != hdr.base_tids_crc32)
        return true;    /* delta belongs to a previous base build */
    return false;
}

/* Remove the .delta sidecar (best-effort; called after a successful build). */
static void
cuvs_delta_unlink(Oid index_oid)
{
    char path[MAXPGPATH];

    cuvs_delta_path(index_oid, path, sizeof(path));
    (void) unlink(path);
    size_t length = strlen(path);
    if (length >= 6 && length - 6 + sizeof(".deltaproof") <= sizeof(path))
    {
        memcpy(path + length - 6, ".deltaproof", sizeof(".deltaproof"));
        (void) unlink(path);
    }
}

/* ----------------------------------------------------------------
 * Phase 3A-4 tombstone sidecar
 *
 * Records dead TIDs from ambulkdelete so base CAGRA results can be
 * filtered before merge, avoiding wasted k-slots on dead tuples.
 * ---------------------------------------------------------------- */
static void
cuvs_tombstone_path(Oid index_oid, char *buf, size_t buflen)
{
    snprintf(buf, buflen, "%s/%u_%u.tombstone",
             cuvs_resolve_index_dir(index_oid), (uint32_t) MyDatabaseId, (uint32_t) index_oid);
}

static int cuvs_pread_all(int fd, off_t off, void *buf, size_t len);

/* Does a record of the extend journal continue the .tids whose body_crc32 is tids_crc? true when it
 * cannot tell (an unreadable journal), so a tombstone is then kept. Header and size only. */
static bool
cuvs_xlog_has_rows(Oid index_oid, uint32_t tids_crc)
{
    char            path[MAXPGPATH];
    int             fd;
    off_t           fsize;
    CuvsXlogHeader  h;
    bool            rows = true;

    snprintf(path, sizeof(path), "%s/%u_%u.xlog",
             cuvs_resolve_index_dir(index_oid), (uint32_t) MyDatabaseId, (uint32_t) index_oid);
    fd = OpenTransientFile(path, O_RDONLY | PG_BINARY);
    if (fd < 0)
        return errno != ENOENT;
    fsize = lseek(fd, 0, SEEK_END);
    if (fsize == 0)
        rows = false;
    else if (fsize >= (off_t) sizeof(h) && cuvs_pread_all(fd, 0, &h, sizeof(h)) == 0
             && cuvs_xlog_header_ok(&h))
        rows = h.base_tids_crc32 == tids_crc
               && (size_t) fsize >= sizeof(h) + cuvs_xlog_record_bytes(h.dim);
    CloseTransientFile(fd);
    return rows;
}

/* The tids_body_crc32 the daemon's "<db>_<idx>.absorbed" names (cuvs_util.h), or 0 when there is none
 * or it cannot be read (no mark). */
static uint32_t
cuvs_absorbed_read(Oid index_oid)
{
    char          path[MAXPGPATH];
    unsigned char buf[sizeof(CuvsAbsorbed) + 1];
    int           fd;
    ssize_t       got;

    snprintf(path, sizeof(path), "%s/%u_%u.absorbed",
             cuvs_resolve_index_dir(index_oid), (uint32_t) MyDatabaseId, (uint32_t) index_oid);
    fd = OpenTransientFile(path, O_RDONLY | PG_BINARY);
    if (fd < 0)
        return 0;
    got = read(fd, buf, sizeof(buf));
    CloseTransientFile(fd);
    return got < 0 ? 0 : cuvs_absorbed_tids_crc(buf, (size_t) got);
}

/* A tombstone a compaction left behind after saving its records away (cuvs_tombstone_absorbed): it
 * filters nothing and is dropped by the next VACUUM. tids_crc = body_crc32 of the .tids on disk. Called
 * only with a tombstone in hand; reads the journal only when the .absorbed names this .tids. */
static bool
cuvs_tombstone_left_behind(Oid index_oid, uint32_t tids_crc)
{
    uint32_t absorbed = cuvs_absorbed_read(index_oid);

    if (absorbed == 0 || absorbed != tids_crc)
        return false;
    return cuvs_tombstone_absorbed(absorbed, tids_crc, cuvs_xlog_has_rows(index_oid, tids_crc) ? 1 : 0);
}

static void
cuvs_tombstone_unlink(Oid index_oid)
{
    char path[MAXPGPATH];
    cuvs_tombstone_path(index_oid, path, sizeof(path));
    (void) unlink(path);
}

static bool
cuvs_index_tombstone_unusable(Oid index_oid)
{
    char                 path[MAXPGPATH];
    FILE                *f;
    CuvsTombstoneHeader  hdr;
    long                 fsize;
    uint32_t             base_crc;

    cuvs_tombstone_path(index_oid, path, sizeof(path));
    f = AllocateFile(path, PG_BINARY_R);
    if (f == NULL)
        return false;   /* no tombstones -> fine */

    if (cuvs_tombstone_read_header(f, &hdr) != 0
        || fseek(f, 0, SEEK_END) != 0
        || (fsize = ftell(f)) < (long) sizeof(hdr))
    {
        FreeFile(f);
        return true;
    }
    FreeFile(f);

    if (cuvs_tombstone_validate(&hdr, (int64_t) fsize - (int64_t) sizeof(hdr)) != 0)
        return true;
    if (!cuvs_read_tids_crc(index_oid, &base_crc))
        return true;
    if (cuvs_tombstone_left_behind(index_oid, base_crc))
        return false;
    if (hdr.n_entries > (int64_t) cuvs_max_delta_rows)
        return true;
    if (base_crc != hdr.base_tids_crc32)
        return true;
    return false;
}

/* Phase 3A recall: the number of pending dead TIDs the .tombstone records for
 * the current base build, or 0 if there is no usable tombstone (missing,
 * corrupt, or belonging to a previous build). A query over-fetches the base by
 * this count so dead-TID filtering cannot starve the live top-k. Pure file
 * reads; mirrors cuvs_index_tombstone_unusable but returns the entry count. */
static int64_t
cuvs_tombstone_count(Oid index_oid)
{
    char                 path[MAXPGPATH];
    FILE                *f;
    CuvsTombstoneHeader  hdr;
    long                 fsize;
    uint32_t             base_crc;

    cuvs_tombstone_path(index_oid, path, sizeof(path));
    f = AllocateFile(path, PG_BINARY_R);
    if (f == NULL)
        return 0;

    if (cuvs_tombstone_read_header(f, &hdr) != 0
        || fseek(f, 0, SEEK_END) != 0
        || (fsize = ftell(f)) < (long) sizeof(hdr))
    {
        FreeFile(f);
        return 0;
    }
    FreeFile(f);

    if (cuvs_tombstone_validate(&hdr, (int64_t) fsize - (int64_t) sizeof(hdr)) != 0)
        return 0;
    if (!cuvs_read_tids_crc(index_oid, &base_crc)
        || base_crc != hdr.base_tids_crc32)
        return 0;       /* belongs to a previous base build */
    if (cuvs_tombstone_left_behind(index_oid, base_crc))
        return 0;       /* a compaction saved its records away */
    return hdr.n_entries;
}

static int
cuvs_k_with_tombstone_slack(Oid index_oid, int k)
{
    int64_t n_tombstones;

    if (cuvs_max_delta_rows <= 0)
        return k;
    n_tombstones = cuvs_tombstone_count(index_oid);
    if (n_tombstones <= 0)
        return k;
    if (n_tombstones > (int64_t) INT_MAX - k)
        ereport(ERROR,
                (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                 errmsg("tombstone slack exceeds the supported result limit")));
    return k + (int) n_tombstones;
}

/* pread/pwrite full-length wrappers (retry partials and EINTR). 0 on success. */
static int
cuvs_pwrite_all(int fd, off_t off, const void *buf, size_t len)
{
    const char *p = (const char *) buf;

    while (len > 0)
    {
        ssize_t w = pwrite(fd, p, len, off);
        if (w < 0)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (w == 0)
            return -1;
        p += w; off += w; len -= (size_t) w;
    }
    return 0;
}

static int
cuvs_pread_all(int fd, off_t off, void *buf, size_t len)
{
    char *p = (char *) buf;

    while (len > 0)
    {
        ssize_t r = pread(fd, p, len, off);
        if (r < 0)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            return -1;   /* short file */
        p += r; off += r; len -= (size_t) r;
    }
    return 0;
}

/* ----------------------------------------------------------------
 * Cost model (ADR-028)
 *
 * Calibrated against pilot benchmarks (bench/results/pilot.csv), dim=384, k=10:
 *
 *   N=1K:    CAGRA p50= 871us,  seqscan ~  100us  -> seqscan wins (correct)
 *   N=10K:   CAGRA p50=1146us,  seqscan ~  800us  -> GPU ~tied  (acceptable)
 *   N=100K:  CAGRA p50=1228us,  seqscan ~ 7700us  -> GPU 6.3x  [OK]
 *   N=1M:    CAGRA p50=1196us,  seqscan ~77000us  -> GPU 64x   [OK]
 *
 * Planner crossover (dim=384, seq_page_cost=1.0):
 *   seqscan_cost ~ N * (16 + dim*4) / 8192  ->  N * 0.189 at dim=384
 *   CAGRA_cost   = STARTUP + K_COST*k + ROWS_COST*N
 *   Crossover N  ~ STARTUP / 0.189  ~  5300 rows
 *
 * STARTUP_COST=1000 models the cold-path CUDA context initialisation
 * (~100ms on first query after a backend start).  Warm-path IPC round-trip
 * is ~0.5ms but the planner cannot distinguish warm vs cold.  The
 * conservative 1000 also ensures seqscan wins below ~5K rows, consistent
 * with the pilot: CAGRA p50=871us at N=1K where seqscan is ~100us.
 *
 * ROWS_COST=0.00001 reflects CAGRA's near-N-independence: p50 grows from
 * 871us (N=1K) to 1196us (N=1M) -- only 1.37x for a 1000x row increase.
 * The non-zero term lets seqscan compete at N->0 without a hard cutoff.
 *
 * dim scaling is implicit: wider rows produce more pages, so seqscan cost
 * grows automatically; CAGRA p50 rises only mildly (1228us at dim=384 ->
 * 1605us at dim=1536 for N=100K, 1.31x), meaning GPU advantage widens
 * at higher dimensions without any explicit dim term.
 * ---------------------------------------------------------------- */
#define CUVS_STARTUP_COST      1000.0
/* CAGRA returns k rows regardless of N; the k-term keeps this cost above
 * a pure-selectivity estimate and below seqscan for any practical k. */
#define CUVS_K_COST            0.5
/* Tiny N-term: CAGRA is ~N-independent but must not beat seqscan at N->0. */
#define CUVS_ROWS_COST         0.00001

/* ADR-073: flat AM startup cost. The shared CUVS_STARTUP_COST (1000) was
 * calibrated for CAGRA and leaves an exact flat scan losing to seqscan up to
 * ~23k rows (operational-guide self-admitted miscalibration). A dedicated, ~20x
 * lower constant fixes flat's calibration WITHOUT touching cagra's cost (the
 * plan's inviolable "cagra path unchanged" regression-fence principle): flat has
 * its own duplicated flat_amcostestimate, so this only moves the flat candidate. */
#define CUVS_FLAT_STARTUP_COST 50.0

/* ----------------------------------------------------------------
 * ADR-075 Phase 2: physical, hardware-anchored cost.
 *
 * κ = cpu_operator_cost * cpu_dist_tput / dim converts a GPU latency in
 * microseconds into the SAME PG cost-unit basis core uses for the competing CPU
 * seqscan+Sort (core charges the distance operator a flat, dim-blind per-call
 * cost; κ ∝ 1/dim correctly bends the crossover toward the GPU as dim grows).
 * The physical branch runs ONLY when the profile is fully probed for the actor's
 * required coefficients AND cuvs.enable_phys_cost is on; otherwise the caller
 * keeps the legacy constants — byte-identical routing for un-probed deployments
 * (Tier-1 shim writes probe_status=0; a missing/partial/corrupt profile → load
 * fails or bits unset). No CUDA/IPC: cuvs_hw_profile_load is a cheap file read,
 * dim is a syscache typmod lookup (no table_open). */
static int
cuvs_index_vector_dim(PlannerInfo *root, IndexOptInfo *index)
{
    AttrNumber      attno;
    Oid             heaprelid;
    RangeTblEntry  *rte;

    if (index == NULL || index->ncolumns < 1 || index->rel == NULL)
        return -1;
    if (index->rel->relid == 0 ||
        (int) index->rel->relid >= root->simple_rel_array_size)
        return -1;
    attno = index->indexkeys[0];
    if (attno <= 0)                       /* expression index — no plain column */
        return -1;
    /* simple_rte_array slots can be NULL for non-base RT entries — guard before
     * dereferencing (a NULL deref here would crash the planner). */
    rte = root->simple_rte_array[index->rel->relid];
    if (rte == NULL)
        return -1;
    heaprelid = rte->relid;
    if (!OidIsValid(heaprelid))
        return -1;
    {
        Oid   typid; int32 typmod; Oid collid;
        get_atttypetypmodcoll(heaprelid, attno, &typid, &typmod, &collid);
        return (int) typmod;              /* pgvector vector(d) typmod == d */
    }
}

static bool
cuvs_phys_cost_ready(uint32_t req_bits, int dim, CuvsHwProfile *prof, double *kappa)
{
    double k;

    if (!enable_cuvs_phys_cost || dim < 1)
        return false;
    if (!cuvs_hw_profile_load(prof))
        return false;
    if ((prof->probe_status & req_bits) != req_bits)
        return false;
    k = cpu_operator_cost * prof->cpu_dist_tput / (double) dim;
    if (!(k > 0.0) || isinf(k))           /* NaN / Inf / non-positive → distrust */
        return false;
    *kappa = k;
    return true;
}

/* UC-2: the breaker state this backend sees now, with the transient TTL
 * half-open transition applied. Plan-time gates and scans both read it, so a
 * half-open breaker restores the GPU path cost and lets the scan probe once. */
static CuvsCircuitState
cuvs_breaker_state(Oid index_oid)
{
    return cuvs_circuit_state((uint32_t) index_oid, (int64_t) time(NULL),
                              cuvs_circuit_breaker_transient_ttl_s);
}

/* UC-2: execution-time breaker gate for the GPU scan paths. A breaker can be
 * open at execution although the plan chose this index: a cached/prepared plan,
 * or failures recorded by an earlier scan in this backend after costing. Ending
 * the scan there returned 0 rows with no error, a silent wrong answer, so an
 * OPEN breaker raises 53200 instead and the re-run statement replans through
 * the plan-time gate. HALF_OPEN and CLOSED proceed to the GPU search. */
static void
cuvs_breaker_check_scan(Relation index_rel)
{
    Oid index_oid = RelationGetRelid(index_rel);

    if (cuvs_circuit_exec_action(cuvs_breaker_state(index_oid))
        == CUVS_CIRCUIT_EXEC_ERROR)
        ereport(ERROR,
                (errcode(ERRCODE_OUT_OF_MEMORY),   /* 53200 */
                 errmsg("pg_cuvs: GPU circuit breaker is open for index \"%s\"",
                        quote_qualified_identifier(
                            get_namespace_name(RelationGetNamespace(index_rel)),
                            RelationGetRelationName(index_rel))),
                 errhint("If an index build is in progress, retry; otherwise run "
                         "SELECT pg_cuvs_reset_circuit('<index>'). "
                         "Re-run the statement to replan.")));
}

/* PG16 amcostestimate is a direct C function pointer, not a SQL function.
 *
 * IMPORTANT: This runs in the planner on every query — once per candidate
 * index path. It must NOT touch the CUDA runtime: cudaGetDeviceCount() etc.
 * lazily initialize the CUDA context per backend, which costs ~100ms the
 * first time and inflates Planning Time. Eight plan-time gates short-circuit the
 * GPU route without IPC or CUDA: enable_cuvs (GUC), circuit breaker (repeated
 * runtime failures), .stale sidecar (heap writes since build), delete-drift
 * (.tids header vs live-row estimate), socket existence (daemon ready),
 * artifact existence (no .tids = empty-table build, no GPU artifact), delta
 * unusable, and tombstone unusable (see the gate chain below). A page-format
 * index takes the enable_cuvs and socket gates and the same cost model.
 *
 * DUP-SIBLING(cost): flat_amcostestimate is a duplicate (ADR-073). Change both
 * together; see the duplicate-pair inventory in ADR-073. */
static void
cuvsamcostestimate(PlannerInfo *root, IndexPath *path, double loop_count,
                   Cost *indexStartupCost, Cost *indexTotalCost,
                   Selectivity *indexSelectivity, double *indexCorrelation,
                   double *indexPages)
{
    double rows = path->path.rows;
    Oid    index_oid = path->indexinfo->indexoid;
    bool   gpu_off;
    bool   page_format = false;
    bool   page_protected = false;
    bool   wide_graph_degree = false;

    (void) loop_count;

    if (cuvs_planning_short_fill_exact)
    {
        cuvs_pg_disable_index_path(path);
        *indexStartupCost = 1e15;
        *indexTotalCost = 1e15;
        *indexSelectivity = 1.0;
        *indexCorrelation = 0.0;
        *indexPages = 0.0;
        return;
    }

    /* #141: the scan needs exactly one distance key. This is a query-shape
     * rejection, so it does not count as a GPU fallback. */
    if (list_length(path->indexorderbys) != 1)
    {
        cuvs_pg_disable_index_path(path);
#if PG_VERSION_NUM >= 170000
        /* Avoid cost_index() computing Infinity - Infinity = NaN on PG 17+,
         * which propagates into Incremental Sort (cost=NaN..NaN) and beats
         * Sort + Seq Scan on PG 17 even when enable_indexscan = off, and on
         * PG 18/19 when disabled_nodes ties at 2 (enable_seqscan=off +
         * enable_sort=off + parallel Gather -> add_path parallel_safe tie).
         * Keeping total cost at +Infinity preserves rejection against any
         * finite plan cost. */
        *indexStartupCost = 1e100;
        *indexTotalCost   = get_float8_infinity();
#else
        *indexStartupCost = get_float8_infinity();
        *indexTotalCost   = get_float8_infinity();
#endif
        *indexSelectivity = 1.0;
        *indexCorrelation = 0.0;
        *indexPages       = 0.0;
        return;
    }

    {
        Relation index = try_index_open(index_oid, NoLock);

        if (index != NULL)
        {
            uint32 graph_degree = 0;

            page_format = cuvs_cagra_relation_cache(index)->page_format;
            if (page_format)
            {
#ifdef CUVS_PAGE_FORMAT
                CuvsCagraMeta meta;

                /* Old metapages leave the width unknown. The daemon checks
                 * the actual graph at execution, which can fall back to heap. */
                if (cuvs_cagra_read_meta(index, &meta) && meta.graph_degree <= 512)
                    graph_degree = meta.graph_degree;
#else
                cuvs_cagra_require_legacy(index);
#endif
            }
            else if (index->rd_indam != NULL &&
                     index->rd_indam->amoptions == cuvs_cagra_amoptions)
            {
                int artifact_degree = cuvs_cagra_artifact_graph_degree(index_oid);

                graph_degree = artifact_degree > 0 ? artifact_degree
                               : cuvs_cagra_reloption_graph_degree(index);
            }
            wide_graph_degree = graph_degree > CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE;
            index_close(index, NoLock);
        }
    }

#ifdef CUVS_PAGE_FORMAT
    /* #267: a page-format path with more than one ORDER BY key, an index qual
     * or row-level security keeps its out-of-reach cost. Like #141 this is not
     * a GPU fallback and is not recorded. */
    if (page_format)
        page_protected = list_length(path->indexorderbys) != 1 || path->indexclauses != NIL ||
            root->parse->hasRowSecurity ||
            check_enable_rls(planner_rt_fetch(path->indexinfo->rel->relid, root)->relid,
                             InvalidOid, true) != RLS_NONE;
#endif

    /* Ten gates turn the GPU path off — all local file/state reads, no IPC.
     * Cost is set to 1e15 (> PG disable_cost 1e10) so the gated index loses
     * even when enable_seqscan = off, preventing empty-result or ERROR paths.
     *  1. enable_cuvs GUC
     *  2. circuit breaker (repeated runtime failures → breaker open)
     *  3. .stale sidecar (heap write marked index stale since build)
     *  4. delete-drift (.tids build count vs planner live-row estimate)
     *  5. socket existence (missing → daemon cleanly stopped or not yet started)
     *  6. artifact existence (no .tids → index was built on empty table)
     *  7. build record not for the index's current relfilenode (not_current)
     *  8. delta unusable (.delta corrupt / generation mismatch / over cap)
     *  9. tombstone unusable (.tombstone corrupt / over cap / gen mismatch)
     * 10. graph wider than the multi-CTA kernel (unless brute_force is selected)
     * A page-format index takes gates 1 and 5 only. With either one closed its
     * scan runs the exact heap search over every row (page_search_request,
     * daemon IPC), so it loses to another index on the column or to Seq Scan
     * as a legacy index does. Gates 3, 4, 6, 7, 8 and 9 read sidecar files or
     * the build record that page storage does not have; its pending rows and
     * dead slots are in the index pages and the scan accounts for them. Gate 2 is not taken because
     * page scans neither record failures in the breaker nor check it: a failed
     * page search falls back to the exact heap search instead of raising. */
    /* Evaluate the gates in priority order so we can record WHY the GPU path was
     * dropped (observability). Short-circuits exactly like the original OR chain:
     * each check runs only if no earlier one matched. */
    {
        int fb_reason = CUVS_FB_NONE;
        if (!enable_cuvs)
            fb_reason = CUVS_FB_DISABLED;
        else if (cuvs_search_mode != 1 && wide_graph_degree)
            fb_reason = CUVS_FB_GRAPH_DEGREE;
        else if (page_format)
        {
            if (!cuvs_daemon_socket_ready())
                fb_reason = CUVS_FB_DAEMON_DOWN;
        }
        else if (cuvs_breaker_state(index_oid) == CUVS_CIRCUIT_OPEN)
            fb_reason = CUVS_FB_BREAKER;
        else if (cuvs_index_is_stale(index_oid)
                 && !cuvs_test_legacy_resume_stale(index_oid)
                 )
            fb_reason = CUVS_FB_STALE;
        else if (cuvs_index_delete_drift_stale(index_oid, path->indexinfo->rel->tuples)
                 && !(cuvs_daemon_socket_ready() && cuvs_legacy_intent_present(index_oid)
                      && cuvs_build_current_oid(index_oid)
                      && !cuvs_index_delete_drift_stale(index_oid, path->indexinfo->rel->tuples)))
            fb_reason = CUVS_FB_DRIFT;
        else if (!cuvs_daemon_socket_ready())
            fb_reason = CUVS_FB_DAEMON_DOWN;
        else if (!cuvs_index_has_artifact(index_oid)
                 && !(cuvs_legacy_intent_present(index_oid)
                      && cuvs_build_current_oid(index_oid)
                      && cuvs_index_has_artifact(index_oid)))
            fb_reason = CUVS_FB_NO_ARTIFACT;
        else if (!cuvs_build_current_oid(index_oid))
            fb_reason = CUVS_FB_NOT_CURRENT;
        else if (cuvs_index_delta_unusable(index_oid))
            fb_reason = CUVS_FB_DELTA;
        else if (cuvs_index_tombstone_unusable(index_oid))
            fb_reason = CUVS_FB_TOMBSTONE;

        gpu_off = (fb_reason != CUVS_FB_NONE);
        if (gpu_off)
            cuvs_fb_record(index_oid, fb_reason);
    }

    /* Past the gates both storage formats share one cost model: a page scan
     * asks the daemon for the same cuvs.k and cuvs.search_mode search. */
    if (gpu_off || page_protected)
    {
        cuvs_pg_disable_index_path(path);
        *indexStartupCost = 1e15;
        *indexTotalCost   = 1e15;
    }
    else if (cuvs_search_mode == 1)
    {
        /* Phase 3L (ADR-039): brute_force is exact GPU k-NN — latency is
         * bandwidth-bound in the corpus size N, not in cuvs.k. Model it as a
         * small N-scaled cost with no per-k term; still far below a disabled
         * seqscan so the GPU path is chosen whenever the user opts into
         * brute_force. A missing .vectors sidecar is NOT gated here: it surfaces
         * as a clear ERROR at execution, not a silent CPU fallback. */
        double n = path->indexinfo->rel->tuples;
        if (n < 1) n = 1;
        *indexStartupCost = CUVS_STARTUP_COST;
        *indexTotalCost   = CUVS_STARTUP_COST + CUVS_ROWS_COST * n;
    }
    else
    {
        int           dim = cuvs_index_vector_dim(root, path->indexinfo);
        CuvsHwProfile prof;
        double        kappa;

        if (cuvs_phys_cost_ready(CUVS_HWPROBE_IPC_RTT | CUVS_HWPROBE_CAGRA_LAT |
                                 CUVS_HWPROBE_CPU_DIST, dim, &prof, &kappa))
        {
            /* Physical: CAGRA graph search is ~N-independent — a fixed GPU latency
             * floor + IPC roundtrip, in PG cost units via κ. The legacy tiny-N term
             * is dropped: at N->0 the CPU seqscan is ~free and wins automatically,
             * so the crossover where cagra beats seqscan is now hardware/dim-located
             * (κ ∝ 1/dim → cagra wins at lower N as dim grows). */
            double startup = kappa * (prof.ipc_rtt_us + prof.gpu_cagra_lat_us);
            *indexStartupCost = startup;
            *indexTotalCost   = startup * (1.0 + (double) cuvs_k / 100.0);
        }
        else
        {
            *indexStartupCost = CUVS_STARTUP_COST;
            *indexTotalCost   = CUVS_STARTUP_COST
                              + CUVS_K_COST    * (double) cuvs_k
                              + CUVS_ROWS_COST * rows;
        }
    }

    if (cuvs_debug)
        ereport(DEBUG1,
                (errmsg("pg_cuvs: costest oid=%u rows=%.0f k=%d gpu_off=%d total=%.1f",
                        (uint32_t) index_oid, rows, cuvs_k, (int) gpu_off,
                        *indexTotalCost)));

    *indexSelectivity = 1.0;
    *indexCorrelation = 0.0;
    *indexPages       = 0.0;
}

/* ----------------------------------------------------------------
 * ADR-073: flat AM cost estimate.
 *
 * DUP-SIBLING(cost). A DUPLICATE of cuvsamcostestimate (the plan mandates duplicate-not-refactor —
 * cagra's version is GUC-gated on cuvs_search_mode and would mis-cost flat). It
 * keeps ALL EIGHT plan-time gates verbatim (no IPC / no CUDA), but then ALWAYS
 * takes the exact brute-force N-cost branch regardless of cuvs.search_mode: a
 * flat index IS brute-force by construction. Uses the recalibrated
 * CUVS_FLAT_STARTUP_COST so a small-N flat scan is chosen over seqscan.
 * ---------------------------------------------------------------- */
static void
flat_amcostestimate(PlannerInfo *root, IndexPath *path, double loop_count,
                    Cost *indexStartupCost, Cost *indexTotalCost,
                    Selectivity *indexSelectivity, double *indexCorrelation,
                    double *indexPages)
{
    Oid    index_oid = path->indexinfo->indexoid;
    bool   gpu_off;

    (void) loop_count;

    /* #141: the scan needs exactly one distance key. This is a query-shape
     * rejection, so it does not count as a GPU fallback. */
    if (list_length(path->indexorderbys) != 1)
    {
        cuvs_pg_disable_index_path(path);
#if PG_VERSION_NUM >= 170000
        /* Same PG 17+ Inf - Inf = NaN guard as cuvsamcostestimate(). */
        *indexStartupCost = 1e100;
        *indexTotalCost   = get_float8_infinity();
#else
        *indexStartupCost = get_float8_infinity();
        *indexTotalCost   = get_float8_infinity();
#endif
        *indexSelectivity = 1.0;
        *indexCorrelation = 0.0;
        *indexPages       = 0.0;
        return;
    }

    /* Same eight gates as cuvsamcostestimate, same priority order. */
    {
        int fb_reason = CUVS_FB_NONE;
        if (!enable_cuvs)
            fb_reason = CUVS_FB_DISABLED;
        else if (cuvs_breaker_state(index_oid) == CUVS_CIRCUIT_OPEN)
            fb_reason = CUVS_FB_BREAKER;
        else if (cuvs_index_is_stale(index_oid)
                 && !cuvs_test_legacy_resume_stale(index_oid))
            fb_reason = CUVS_FB_STALE;
        else if (cuvs_index_delete_drift_stale(index_oid, path->indexinfo->rel->tuples)
                 && !(cuvs_daemon_socket_ready() && cuvs_legacy_intent_present(index_oid)
                      && cuvs_build_current_oid(index_oid)
                      && !cuvs_index_delete_drift_stale(index_oid, path->indexinfo->rel->tuples)))
            fb_reason = CUVS_FB_DRIFT;
        else if (!cuvs_daemon_socket_ready())
            fb_reason = CUVS_FB_DAEMON_DOWN;
        else if (!cuvs_index_has_artifact(index_oid)
                 && !(cuvs_legacy_intent_present(index_oid)
                      && cuvs_build_current_oid(index_oid)
                      && cuvs_index_has_artifact(index_oid)))
            fb_reason = CUVS_FB_NO_ARTIFACT;
        else if (!cuvs_build_current_oid(index_oid))
            fb_reason = CUVS_FB_NOT_CURRENT;
        else if (cuvs_index_delta_unusable(index_oid))
            fb_reason = CUVS_FB_DELTA;
        else if (cuvs_index_tombstone_unusable(index_oid))
            fb_reason = CUVS_FB_TOMBSTONE;

        gpu_off = (fb_reason != CUVS_FB_NONE);
        if (gpu_off)
            cuvs_fb_record(index_oid, fb_reason);
    }

    if (gpu_off)
    {
        cuvs_pg_disable_index_path(path);
        *indexStartupCost = 1e15;
        *indexTotalCost   = 1e15;
    }
    else
    {
        /* ALWAYS exact brute-force (GUC-independent): bandwidth-bound in the
         * corpus size N, no per-k term. */
        double        n = path->indexinfo->rel->tuples;
        int           dim = cuvs_index_vector_dim(root, path->indexinfo);
        CuvsHwProfile prof;
        double        kappa;
        if (n < 1) n = 1;

        double startup = 0.0, total = 0.0;
        bool   physical = cuvs_phys_cost_ready(CUVS_HWPROBE_IPC_RTT | CUVS_HWPROBE_HBM_BW |
                                               CUVS_HWPROBE_CPU_DIST, dim, &prof, &kappa);
        if (physical && prof.hbm_bw_bpus > 0.0)
        {
            /* Physical: resident corpus streamed once from HBM per query.
             * startup = κ·ipc_rtt (fixed roundtrip), total += κ·(N·dim·4 / hbm_bw). */
            double hbm_us = ((double) n * (double) dim * 4.0) / prof.hbm_bw_bpus;
            startup = kappa * prof.ipc_rtt_us;
            total   = startup + kappa * hbm_us;
            /* A pathological (tiny but in-band) hbm_bw could make total huge/Inf and
             * silently drop the flat path; fall back to legacy if not finite. */
            physical = isfinite(startup) && isfinite(total);
        }
        else
            physical = false;

        if (physical)
        {
            *indexStartupCost = startup;
            *indexTotalCost   = total;
        }
        else
        {
            /* Legacy: recalibrated startup keeps a small-N flat scan ahead of seqscan. */
            *indexStartupCost = CUVS_FLAT_STARTUP_COST;
            *indexTotalCost   = CUVS_FLAT_STARTUP_COST + CUVS_ROWS_COST * n;
        }
    }

    if (cuvs_debug)
        ereport(DEBUG1,
                (errmsg("pg_cuvs: flat costest oid=%u gpu_off=%d total=%.1f",
                        (uint32_t) index_oid, (int) gpu_off, *indexTotalCost)));

    *indexSelectivity = 1.0;
    *indexCorrelation = 0.0;
    *indexPages       = 0.0;
}

/* ----------------------------------------------------------------
 * Determine a cagra index's metric from its operator class.
 *
 * The three opclasses (vector_l2_ops / vector_cosine_ops / vector_ip_ops)
 * each create their own operator family. We resolve those three opfamily
 * OIDs once (by name, under the cagra AM) and compare the index's opfamily.
 * Used identically at build and scan so the two always agree. An unknown
 * family falls back to L2 with a one-time WARNING.
 * ---------------------------------------------------------------- */
static uint32_t
cuvs_index_metric(Relation indexRel)
{
    /* Resolve by opclass-family NAME (vector_l2_ops / vector_cosine_ops /
     * vector_ip_ops). pgvector names the family after the opclass, and both
     * the cagra and pg_cuvs_hnsw AMs reuse those same names, so this is AM-
     * agnostic and build/scan always agree. (The previous opfamily-OID cache
     * was AM-specific and mis-mapped when both AMs were used in one session.) */
    Oid       idxopf = indexRel->rd_opfamily[0];
    int       m = -1;
    HeapTuple oftup = SearchSysCache1(OPFAMILYOID, ObjectIdGetDatum(idxopf));
    if (HeapTupleIsValid(oftup))
    {
        const char *opfname =
            NameStr(((Form_pg_opfamily) GETSTRUCT(oftup))->opfname);
        m = cuvs_hnsw_metric_from_family(opfname);
        ReleaseSysCache(oftup);
    }

    if (m >= 0)
        return (uint32_t) m;

    ereport(WARNING,
            (errmsg("pg_cuvs: unrecognized opclass family for index %u; assuming L2",
                    RelationGetRelid(indexRel))));
    return CUVS_METRIC_L2;
}

/* ----------------------------------------------------------------
 * Build memory cap
 *
 * cuvs_ambuild accumulates the whole corpus in backend memory before handing
 * it to the daemon. On a large table that can OOM-kill the backend. The cap
 * lets a build fail fast with a clear error instead. See plan Step 5.
 * ---------------------------------------------------------------- */
/* Effective build-memory cap in bytes. 0 means "no limit" (hard cap unset and
 * MemAvailable unknown). basis (may be NULL) gets the sentence an error's detail uses.
 * bound_by_cgroup: the corpus is this backend's memory (CAGRA, flat, IVF-PQ: memfd, shm or
 * heap, charged to its cgroup). The HNSW input is a disk spool and the memory is the daemon's,
 * which bounds it by its own cgroup: the backend passes MemAvailable there, as before. */
static size_t
cuvs_effective_build_cap_bytes(bool bound_by_cgroup, char *basis, size_t basis_len)
{
    static bool fallback_logged = false;
    size_t      cap;
    int         fell_back = 0;
    char        why[320];

    if (cuvs_max_build_mem_mb > 0)
    {
        if (basis)
            snprintf(basis, basis_len, "Limit is the cuvs.max_build_mem_mb hard cap.");
        return (size_t) cuvs_max_build_mem_mb * 1024 * 1024;   /* operator hard cap */
    }

    /* auto: a fraction of the memory this backend may still use. A memfd corpus is charged to the backend's memory
     * cgroup, and in a container /proc/meminfo shows the host's: past the cgroup's limit the kernel kills the backend
     * (and PostgreSQL resets every connection), so the cgroup v2 limit bounds the cap. */
    {
        static const CuvsHostMemPaths system_paths = {"/proc/meminfo", "/proc/self/cgroup", "/sys/fs/cgroup"};
        cap = cuvs_build_cap_auto_at(&system_paths, cuvs_build_mem_safety_ratio, bound_by_cgroup ? 1 : 0,
                                     why, sizeof(why), &fell_back);
    }
    if (fell_back && !fallback_logged)
    {
        fallback_logged = true;   /* once per backend */
        ereport(LOG,
                (errmsg("pg_cuvs: the build memory limit falls back to MemAvailable: %s", why)));
    }
    if (basis)
        snprintf(basis, basis_len, "Limit is auto: cuvs.build_mem_safety_ratio (%.2f) of %s.",
                 cuvs_build_mem_safety_ratio, why);
    return cap;
}

/* Source-less HNSW input is an ordinary disk spool. Neither this scan nor its
 * TID mapping grows a corpus-sized allocation in the PostgreSQL backend. */
typedef struct CuvsHnswSpool {
    File vectors;
    File tids;
    uint64_t n;
    uint32_t dim;
    uint32_t metric;
    uint32_t crc;
    pg_cryptohash_ctx *input_hash;
    bool halfvec;
    float *row;
} CuvsHnswSpool;

static void
cuvs_hnsw_spool_write(File file, const void *data, size_t bytes, off_t offset)
{
    const char *p = data;
    while (bytes)
    {
        ssize_t n;
        CHECK_FOR_INTERRUPTS();
        n = FileWrite(file, (char *)p, bytes, offset, 0);
        if (n <= 0)
            ereport(ERROR, (errcode_for_file_access(),
                           errmsg("pg_cuvs: writing HNSW disk spool failed: %m")));
        p += n; bytes -= n; offset += n;
    }
}

static float
cuvs_half_to_float(uint16_t h)
{
    unsigned e = (h >> 10) & 31, m = h & 1023;
    float value = e == 0 ? ldexpf((float)m, -24)
        : e == 31 ? (m ? NAN : INFINITY)
        : ldexpf((float)(1024 + m), (int)e - 25);
    return h & 0x8000 ? -value : value;
}

/* K3: SHA-256 of the vectors spool file, computed by the backend itself
 * while it waits for the daemon's build reply (no helper thread). The scan
 * writes rows at n*rowbytes in scan order, so the file bytes are exactly
 * the accepted post-transform rows the per-row digest used to hash. The
 * chunk step lives in cuvs_hnsw_digest.h (unit-tested without PG). */
static int
cuvs_hnsw_digest_pg_update(void *ctx, const uint8_t *data, size_t len)
{
    return pg_cryptohash_update((pg_cryptohash_ctx *)ctx, data, len);
}

/* After the reply: hash what remains (interruptible between chunks) and emit
 * the same LOG line as the synchronous path. A digest error is an ERROR with
 * the synchronous path's message when the build succeeded. When the build
 * itself failed (rpc_ok false) the build error must stay the statement's
 * error, so a digest error is reported as a WARNING with the same message,
 * no LOG line is emitted, and the caller raises the build error. */
static void
cuvs_hnsw_digest_finish_log(CuvsHnswSpool *spool, CuvsHnswDigest *d, Relation indexRel,
                            bool rpc_ok)
{
    uint8 digest[32];
    char hex[65];
    struct stat input;
    const char digits[] = "0123456789abcdef";
    int level = rpc_ok ? ERROR : WARNING;
    /* An interrupt that arrived after the reply is followed here, before the
     * first chunk and between chunks; the digest and its LOG are dropped. */
    CHECK_FOR_INTERRUPTS();
    while (cuvs_hnsw_digest_step(d))
        CHECK_FOR_INTERRUPTS();
    if (d->hash_failed)
    {
        ereport(level, (errmsg("pg_cuvs: HNSW input digest failed: %s",
                              pg_cryptohash_error((pg_cryptohash_ctx *)d->ctx))));
        return;
    }
    if (d->read_failed)
    {
        if (d->read_errno)
        {
            errno = d->read_errno;
            ereport(level, (errcode_for_file_access(),
                            errmsg("pg_cuvs: HNSW input digest failed: cannot read HNSW spool: %m")));
        }
        else
            ereport(level, (errmsg("pg_cuvs: HNSW input digest failed: HNSW spool is shorter than written")));
        return;
    }
    if (pg_cryptohash_final((pg_cryptohash_ctx *)d->ctx, digest, sizeof(digest)) < 0)
    {
        ereport(level, (errmsg("pg_cuvs: cannot finalize HNSW input digest")));
        return;
    }
    if (fstat(FileGetRawDesc(spool->vectors), &input))
    {
        ereport(level, (errcode_for_file_access(), errmsg("pg_cuvs: cannot stat HNSW input: %m")));
        return;
    }
    for (int i = 0; i < 32; i++)
    { hex[i * 2] = digits[digest[i] >> 4]; hex[i * 2 + 1] = digits[digest[i] & 15]; }
    hex[64] = '\0';
    ereport(LOG, (errmsg("pg_cuvs: HNSW input kind=sha256-float32-native-row-scan-order digest=%s rows=%llu dim=%u metric=%u input_dev=%llu input_ino=%llu index_oid=%u",
        hex, (unsigned long long)spool->n, spool->dim, spool->metric,
        (unsigned long long)input.st_dev, (unsigned long long)input.st_ino,
        RelationGetRelid(indexRel))));
}

static void
cuvs_hnsw_spool_callback(Relation index, ItemPointer tid, Datum *values,
                          bool *isnull, bool alive, void *state)
{
    CuvsHnswSpool *spool = state;
    PgVector *v;
    uint64_t encoded;
    double norm2 = 0;
    size_t rowbytes;
    (void)index;
    if (!alive || isnull[0]) return;
    CHECK_FOR_INTERRUPTS();
    v = DatumGetPgVector(values[0]);
    if ((uint32_t)v->dim != spool->dim)
        ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
                       errmsg("pg_cuvs: HNSW input dimension mismatch")));
    for (uint32_t j = 0; j < spool->dim; j++)
    {
        float f = spool->halfvec ? cuvs_half_to_float(((uint16_t *)v->x)[j]) : v->x[j];
        if (!isfinite(f))
            ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
                           errmsg("pg_cuvs: HNSW input contains nonfinite values")));
        spool->row[j] = f;
        if (spool->metric == CUVS_METRIC_COSINE)
            norm2 += (double)f * f;
    }
    if ((void *)v != DatumGetPointer(values[0])) pfree(v);
    /* Match pgvector cosine builds: zero vectors are not index entries. */
    if (spool->metric == CUVS_METRIC_COSINE)
    {
        if (norm2 == 0) return;
        double norm = sqrt(norm2);
        for (uint32_t j = 0; j < spool->dim; j++)
            spool->row[j] = (float)(spool->row[j] / norm);
    }
    rowbytes = (size_t)spool->dim * sizeof(float);
    if (spool->n >= CUVS_TIDS_MAX_VECS
        || spool->n >= (uint64_t)INT64_MAX / rowbytes)
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                       errmsg("pg_cuvs: HNSW row count exceeds supported file offsets")));
    if (spool->vectors < 0)
    {
        // Empty/all-NULL/cosine-zero scans create no files or daemon work.
        spool->vectors = OpenTemporaryFile(false);
        spool->tids = OpenTemporaryFile(false);
        if (!cuvs_hnsw_regular_disk(FileGetRawDesc(spool->vectors))
            || !cuvs_hnsw_regular_disk(FileGetRawDesc(spool->tids)))
            ereport(ERROR, (errmsg("pg_cuvs: HNSW spool requires a regular disk tablespace; tmpfs is unsupported")));
    }
    encoded = cuvs_tid_encode(ItemPointerGetBlockNumber(tid), ItemPointerGetOffsetNumber(tid));
    cuvs_hnsw_spool_write(spool->vectors, spool->row, rowbytes, (off_t)(spool->n * rowbytes));
    cuvs_hnsw_spool_write(spool->tids, &encoded, sizeof(encoded),
        (off_t)(sizeof(CuvsTidsHeader) + spool->n * sizeof(encoded)));
    spool->crc = cuvs_crc32_stream_update(spool->crc, &encoded, sizeof(encoded));
    /* K3: the digest is computed from the spool file during the RPC. */
    spool->n++;
}

/* ADR-087 transition NOTICE (UC-5). Sent at the decision point: before the
 * scan from statistics (PN-1), right after the scan without statistics, or
 * as a last resort after the build if no forecast was available. */
static void
cuvs_hnsw_transition_notice(uint64_t host_est, uint64_t host_budget,
                            uint64_t gpu_est, uint64_t gpu_budget,
                            uint64_t disk_need, uint64_t disk_avail,
                            const char *index_dir, const char *when)
{
    uint64_t need, budget;
    const char *side;
    cuvs_hnsw_overflow_need(host_est, host_budget, gpu_est, gpu_budget, &need, &budget, &side);
    ereport(NOTICE,
        (errmsg("pg_cuvs: build_algo=auto exceeded the resident budget (need %u MiB, budget %u MiB); building with ACE on disk",
                cuvs_prespool_mib(need), cuvs_prespool_mib(budget)),
         errdetail("Exceeded %s budget; ACE-disk needs %u MiB of regular disk in a private workdir under %s (available %s%u MiB); route decided %s. "
                   "ACE quality and latency can differ from resident IVF-PQ.",
                   side, cuvs_prespool_mib(disk_need), index_dir && index_dir[0] ? index_dir : "the daemon index directory",
                   disk_avail ? "" : "unknown, ", cuvs_prespool_mib(disk_avail), when),
         errhint("Set build_algo='ivf_pq' or start the daemon with --hnsw-auto-overflow error to refuse instead.")));
}

/* hnsw status 13 (v5 C5, v6 C5): the DETAIL is exactly the six MiB fields
 * he hb ge gb rp rl (cuvs_hnsw_budget_detail); the daemon's reason text and
 * exact bytes are on its [hnsw_route] line. */
static void
cuvs_hnsw_budget_error(uint32_t build_algo, const CuvsHnswBudgetSnapshot *budget)
{
    char detail[CUVS_HNSW_BUDGET_DETAIL_MAX + 1];
    (void)cuvs_hnsw_budget_detail(detail, sizeof(detail), budget);
    ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
        errmsg("pg_cuvs: resident %s estimate exceeds the HNSW build budget",
               build_algo == CUVS_HNSW_ALGO_NN_DESCENT ? "NN-descent" : "IVF-PQ"),
        errdetail("%s", detail),
        build_algo == CUVS_HNSW_ALGO_AUTO
        ? errhint("Use build_algo=ace for an explicit disk build; this daemon refuses auto overflow (--hnsw-auto-overflow error), or ACE needs at least 256 rows.")
        : build_algo == CUVS_HNSW_ALGO_NN_DESCENT
        ? errhint("Raise the build budget or use build_algo=ace explicitly; explicit nn_descent never falls back.")
        : errhint("Use build_algo=ace for an explicit disk build; explicit ivf_pq never spills to ACE.")));
}

static void
cuvs_disk_probe(CuvsHnswDiskItem *item, const char *path)
{
    struct stat st;
    struct statvfs vfs;

    item->path = path;
    if (path && stat(path, &st) == 0 && statvfs(path, &vfs) == 0)
    {
        long double bytes = (long double)vfs.f_bavail * vfs.f_frsize;
        item->known = true;
        item->fs = (uint64_t)st.st_dev;
        item->avail = bytes > (long double)UINT64_MAX ? UINT64_MAX : (uint64_t)bytes;
    }
}

static void
cuvs_disk_probe_temp_path(CuvsHnswDiskItem *item, Oid spc)
{
    char path[MAXPGPATH];

    TempTablespacePath(path, OidIsValid(spc) ? spc : MyDatabaseTableSpace);
    cuvs_disk_probe(item, pstrdup(path));
    if (!item->known && errno == ENOENT)
    {
        /* PostgreSQL can create pgsql_tmp on demand. */
        char *slash = strrchr(path, '/');

        Assert(slash != NULL);
        *slash = '\0';
        cuvs_disk_probe(item, pstrdup(path));
    }
}

/* OpenTemporaryFile may use any configured tablespace or fall back to the
 * database default. Enforce a sum only when they resolve to one filesystem. */
static void
cuvs_disk_probe_temp(CuvsHnswDiskItem *item)
{
    const char *setting = GetConfigOption("temp_tablespaces", false, false);
    int capacity = 1;
    Oid *spaces;
    int n;

    /* Each list entry requires a delimiter or a character in the GUC. */
    for (const char *ch = setting; *ch; ch++)
        if (*ch == ',')
            capacity++;
    spaces = palloc_array(Oid, capacity);
    n = GetTempTablespaces(spaces, capacity);
    cuvs_disk_probe_temp_path(item, InvalidOid);
    for (int i = 0; i < n && item->known; i++)
    {
        CuvsHnswDiskItem other = {0};
        cuvs_disk_probe_temp_path(&other, spaces[i]);
        if (!other.known || other.fs != item->fs)
        {
            item->known = false;
            item->path = "temp_tablespaces and the database default";
        }
        else if (other.avail < item->avail)
            item->avail = other.avail;
    }
    pfree(spaces);
}

/* The vector and TID spools already occupy space. Check the remaining
 * PostgreSQL files before the build RPC, with daemon files shown separately. */
static void
cuvs_hnsw_disk_plan_check(Relation indexRel, const CuvsHnswPreflightReply *reply,
                         const CuvsHnswSpool *spool, uint32_t m, const char *when)
{
    CuvsHnswDiskItem items[CUVS_HNSW_DISK_ITEMS] = {{0}};
    CuvsHnswDiskVerdict verdict;
    struct stat st;
    char detail[1200];
    uint64_t index_bytes = cuvs_hnsw_estimate_index_bytes(spool->n, (int)spool->dim,
                                                         spool->halfvec ? 2 : 4, (int)m);
    Oid index_spc = indexRel->rd_rel->reltablespace;

    /* A path in the reply does not identify the daemon's mount. The daemon
     * checks its workdir. Show its estimates without grouping them with
     * a backend filesystem. */
    items[CUVS_HNSW_DISK_WORKDIR].need = reply->disk_need;
    items[CUVS_HNSW_DISK_WORKDIR].path =
        reply->index_dir[0] ? reply->index_dir : "the daemon index directory";
    items[CUVS_HNSW_DISK_GRAPH].path = items[CUVS_HNSW_DISK_WORKDIR].path;
    items[CUVS_HNSW_DISK_GRAPH].need = cuvs_hnsw_graph_file_need(spool->n, spool->dim, m);
    items[CUVS_HNSW_DISK_LOCATIONS].need = cuvs_hnsw_location_need(spool->n);
    cuvs_disk_probe_temp(&items[CUVS_HNSW_DISK_LOCATIONS]);
    items[CUVS_HNSW_DISK_INDEX].need = index_bytes;
    cuvs_disk_probe(&items[CUVS_HNSW_DISK_INDEX],
                    GetDatabasePath(MyDatabaseId,
                                    OidIsValid(index_spc) ? index_spc : MyDatabaseTableSpace));
    /* Match hnsw_import_build_result: the writer logs new pages even for
     * a new permanent index at wal_level=minimal. */
    if (RelationGetForm(indexRel)->relpersistence != RELPERSISTENCE_UNLOGGED)
    {
        items[CUVS_HNSW_DISK_WAL].need = index_bytes;
        cuvs_disk_probe(&items[CUVS_HNSW_DISK_WAL], XLOGDIR);
    }
    /* The vector spool is released before the index write. */
    if (fstat(FileGetRawDesc(spool->vectors), &st) == 0 && st.st_blocks > 0)
        cuvs_hnsw_disk_credit_vector_spool(items, (uint64_t)st.st_dev,
                                          (uint64_t)st.st_blocks * 512);

    cuvs_hnsw_disk_evaluate(items, &verdict);
    cuvs_hnsw_disk_detail(items, detail, sizeof(detail));
    if (cuvs_hnsw_disk_refuses(&verdict, cuvs_hnsw_build_disk_check))
        ereport(ERROR, (errcode(ERRCODE_DISK_FULL),
                        errmsg("pg_cuvs: HNSW build needs %llu MiB of local disk on the filesystem of %s during the %s; %llu MiB are available for that phase",
                               cuvs_hnsw_disk_need_mib(verdict.short_need),
                               items[verdict.short_item].path,
                               cuvs_hnsw_disk_phase_name(verdict.short_phase),
                               (unsigned long long)(verdict.short_avail >> 20)),
                        errdetail("%s. Decided %s; no GPU work was started.", detail, when),
                        errhint("Free space on that filesystem, or move temporary files (temp_tablespaces) or the index (TABLESPACE) to another one. "
                                "On a compressing filesystem, where the index takes less space than this estimate, "
                                "SET cuvs.hnsw_build_disk_check = off builds without this check; "
                                "if the space really runs out, the build then fails with an out-of-space error while writing.")));
    if (reply->route == CUVS_HNSW_ROUTE_ACE)
        ereport(NOTICE, (errmsg("pg_cuvs: ACE-disk build needs about %llu MiB of additional local disk at its peak%s",
                                cuvs_hnsw_disk_need_mib(verdict.peak_need),
                                verdict.wal_tight ? "; estimated WAL may exceed available space" : ""),
                         errdetail("%s. Decided %s.", detail, when)));
}

/* Op 40 with a row count; returns the backend action. A caller that only
 * refreshes the forecast passes NULL for when to suppress the transition. */
static CuvsHnswPrespoolAction
cuvs_hnsw_preflight(double rows, uint32_t dim, uint32_t hierarchy, uint32_t build_algo,
                   uint32_t ef_construction, uint32_t graph_degree, uint64_t host_cap,
                   bool may_reject, const char *when, CuvsHnswPreflightReply *postscan_reply)
{
    CuvsHnswPreflightRequest request = {0};
    CuvsHnswPreflightReply reply;
    CuvsHnswPrespoolAction action;
    int rc;
    request.version = CUVS_HNSW_PREFLIGHT_VERSION;
    request.hierarchy = hierarchy;
    request.build_algo = build_algo;
    request.ef_construction = ef_construction;
    request.dim = dim;
    request.graph_degree = graph_degree;
    request.intermediate_degree = 2 * graph_degree;
    request.after_scan = may_reject ? 0 : 1;
    request.n_estimate = cuvs_prespool_rows(rows);
    request.host_budget = host_cap;
    if (!request.n_estimate || !host_cap) return CUVS_HNSW_PRESPOOL_FALLBACK;
    rc = cuvs_ipc_hnsw_route_preflight(cuvs_socket_path, &request, &reply);
    action = cuvs_hnsw_prespool_action(rows, rc, reply.route, reply.overflowed, reply.disk_ok);
    if (!may_reject && (action == CUVS_HNSW_PRESPOOL_REJECT_BUDGET
                        || action == CUVS_HNSW_PRESPOOL_REJECT))
        return CUVS_HNSW_PRESPOOL_FALLBACK; /* the build op stays authoritative */
    if (action == CUVS_HNSW_PRESPOOL_REJECT_BUDGET)
    {
        CuvsHnswBudgetSnapshot budget = cuvs_hnsw_preflight_budget(&reply);
        cuvs_hnsw_budget_error(build_algo, &budget);
    }
    /* v5 C5 / Q4-4: the disk refusal is the message itself; status 5 stays
     * XX000 (UC-2 sub-question on its SQLSTATE is open). */
    if (action == CUVS_HNSW_PRESPOOL_REJECT && cuvs_hnsw_disk_refusal(rc, reply.header.error))
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("%s", reply.header.error),
                        errdetail("Decided %s; no rows were spooled.", when),
                        errhint("%s", CUVS_HNSW_DISK_HINT)));
    if (action == CUVS_HNSW_PRESPOOL_REJECT)
    {
        CuvsHnswBudgetSnapshot budget = cuvs_hnsw_preflight_budget(&reply);
        char detail[CUVS_HNSW_BUDGET_DETAIL_MAX + 1];
        (void)cuvs_hnsw_budget_detail(detail, sizeof(detail), &budget);
        ereport(ERROR, (errcode(cuvs_hnsw_prespool_budget_refusal(&reply)
                               ? ERRCODE_PROGRAM_LIMIT_EXCEEDED : ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_cuvs: temporary HNSW build failed (status %d): %s",
                               rc, reply.header.error),
                        errdetail("%s", detail),
                        errhint("The forecast ran %s and no rows were spooled; if the table statistics are stale, run ANALYZE and retry.",
                                when)));
    }
    if (action == CUVS_HNSW_PRESPOOL_NOTICE_OVERFLOW && when)
        cuvs_hnsw_transition_notice(reply.host_estimate, reply.host_budget,
            reply.gpu_estimate, reply.gpu_budget, reply.disk_need, reply.disk_avail,
            reply.index_dir, when);
    if (postscan_reply)
        *postscan_reply = reply;
    return action;
}

void
cuvs_build_hnsw_from_heap(Relation heapRel, Relation indexRel, IndexInfo *indexInfo,
                          const char *mode, uint32_t build_algo,
                          uint32_t ef_construction, uint32_t m, CuvsHnswBuildResult *out)
{
    CuvsHnswSpool *spool = palloc0(sizeof(*spool));
    Form_pg_attribute attr = TupleDescAttr(RelationGetDescr(indexRel), 0);
    HeapTuple type;
    const char *name;
    uint64_t cap;
    memset(out, 0, sizeof(*out));
    out->hnsw_fd = out->tids_fd = -1;
    spool->vectors = spool->tids = -1;
    if (!mode || (strcmp(mode, "nsw") && strcmp(mode, "hnsw")
                  && strcmp(mode, "hnswlib") && strcmp(mode, "hnswlib_file")))
        ereport(ERROR, (errmsg("pg_cuvs: unsupported HNSW build mode")));
    if (attr->atttypmod <= 0 || attr->atttypmod > 65535)
        ereport(ERROR, (errmsg("pg_cuvs: HNSW disk build requires a declared vector dimension")));
    type = SearchSysCache1(TYPEOID, ObjectIdGetDatum(attr->atttypid));
    if (!HeapTupleIsValid(type)) elog(ERROR, "pg_cuvs: input type does not exist");
    name = NameStr(((Form_pg_type)GETSTRUCT(type))->typname);
    spool->halfvec = strcmp(name, "halfvec") == 0;
    if (!spool->halfvec && strcmp(name, "vector"))
        ereport(ERROR, (errmsg("pg_cuvs: HNSW disk build supports vector and halfvec only")));
    ReleaseSysCache(type);
    spool->dim = (uint32_t)attr->atttypmod;
    spool->metric = cuvs_index_metric(indexRel);
    spool->crc = cuvs_crc32_stream_begin();
    spool->row = palloc((Size)spool->dim * sizeof(float));
    cap = cuvs_effective_build_cap_bytes(false, NULL, 0);
    PG_TRY();
    {
        CuvsTidsHeader header = {0};
        char error[128] = {0};
        int rc;
        /* every mode builds the upper layers. A graph with layer 0 only (the earlier nsw) lets pgvector's insert make a new
         * element the entry point (hnswinsert.c, HNSW_UPDATE_ENTRY_GREATER) and link the upper layers among inserted rows only, so a
         * search descends to them and misses the built rows when the inserted rows lie elsewhere. */
        uint32_t hierarchy = 1;
        uint32_t notices;
        CuvsHnswBudgetSnapshot budget;
        CuvsHnswDigest digest = {0};
        char when[96];
        /* The existing route forecast can announce a transition before the
         * scan. The PostgreSQL disk check needs the actual spool row count. */
        double stats_rows = heapRel->rd_rel->reltuples;
        CuvsHnswPrespoolAction prespool;
        bool transition_sent;
        snprintf(when, sizeof(when), "before the heap scan from reltuples=%.6g", stats_rows);
        /* A partial index holds only the rows its predicate accepts, so the
         * table's row count is no forecast of it: decide after the scan. */
        prespool = CUVS_HNSW_PRESPOOL_FALLBACK;
        if (indexInfo->ii_Predicate == NIL)
            prespool = cuvs_hnsw_preflight(stats_rows, spool->dim, hierarchy, build_algo,
                                          ef_construction, 2 * m, cap, true, when, NULL);
        transition_sent = prespool == CUVS_HNSW_PRESPOOL_NOTICE_OVERFLOW;
        spool->input_hash = pg_cryptohash_create(PG_SHA256);
        if (!spool->input_hash || pg_cryptohash_init(spool->input_hash) < 0)
            ereport(ERROR, (errmsg("pg_cuvs: cannot initialize HNSW input digest")));
        PrepareTempTablespaces();
        pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, CUVS_HNSW_SUBPHASE_SPOOL);
        out->reltuples = table_index_build_scan(heapRel, indexRel, indexInfo,
            true, true, cuvs_hnsw_spool_callback, spool, NULL);
        out->n_vecs = spool->n;
        out->dim = spool->dim;
        out->metric = spool->metric;
        if (spool->n > 0)
        {
            CuvsHnswPreflightReply postscan_reply = {0};
            bool announce_after_scan = prespool == CUVS_HNSW_PRESPOOL_FALLBACK;
            CuvsHnswPrespoolAction postscan;

            if (!cap)
                ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                               errmsg("pg_cuvs: HNSW build host capacity is unknown"),
                               errhint("Set cuvs.max_build_mem_mb to a bounded admission budget.")));
            header.magic = CUVS_TIDS_MAGIC;
            header.version = CUVS_TIDS_VERSION;
            header.n_vecs = (int64_t)spool->n;
            header.dim = spool->dim;
            header.metric = spool->metric;
            header.body_crc32 = cuvs_crc32_stream_end(spool->crc);
            cuvs_hnsw_spool_write(spool->tids, &header, sizeof(header), 0);
            digest.fd = FileGetRawDesc(spool->vectors);
            digest.ctx = spool->input_hash;
            digest.update = cuvs_hnsw_digest_pg_update;
            digest.total = cuvs_hnsw_digest_total(spool->n, spool->dim);
            digest.buf = palloc(CUVS_HNSW_DIGEST_CHUNK);
            /* A successful pre-scan forecast also needs a post-scan disk
             * decision: predicates, NULLs and stale stats can change n. */
            if (announce_after_scan)
                snprintf(when, sizeof(when), "after the heap scan (%s) from %llu spooled rows",
                         cuvs_hnsw_after_scan_reason(stats_rows),
                         (unsigned long long)spool->n);
            else
                snprintf(when, sizeof(when), "after the heap scan from %llu spooled rows",
                         (unsigned long long)spool->n);
            postscan = cuvs_hnsw_preflight((double)spool->n, spool->dim, hierarchy, build_algo,
                                         ef_construction, 2 * m, cap, false,
                                         announce_after_scan ? when : NULL, &postscan_reply);
            if (announce_after_scan)
                transition_sent = postscan == CUVS_HNSW_PRESPOOL_NOTICE_OVERFLOW;
            if (postscan == CUVS_HNSW_PRESPOOL_PROCEED || postscan == CUVS_HNSW_PRESPOOL_NOTICE_OVERFLOW)
                cuvs_hnsw_disk_plan_check(indexRel, &postscan_reply, spool, m, when);
            /* K3: hash the spool while the daemon builds; join after the reply. */
            pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, CUVS_HNSW_SUBPHASE_DAEMON);
            rc = cuvs_ipc_build_hnsw_file_idle(cuvs_socket_path,
                FileGetRawDesc(spool->vectors), spool->n, spool->dim, spool->metric,
                2 * m, 4 * m, hierarchy, cap,	/* HNSW M = m: level 0 holds 2 * m neighbours, as pgvector's */
                build_algo, ef_construction, &out->policy, &budget, &out->ace, &out->nn,
                &out->hnsw_fd, error, sizeof(error), cuvs_hnsw_digest_step, &digest,
                MyDatabaseId, RelationGetRelid(heapRel));
            /* The digest LOG also covers failed builds (daemon error reply,
             * including a daemon status CANCELED, IPC or reply-validation
             * failure), as the pre-RPC LOG did; the build error below is
             * raised after it. Only a wait the backend itself stopped for a
             * user interrupt (the IPC sent its cancel token) skips the digest,
             * and that interrupt is followed at once. */
#ifdef CUVS_HNSW_DIGEST_TEST_LATE_CANCEL
            /* Test only: a query cancel that arrives after the reply. */
            QueryCancelPending = true;
            InterruptPending = true;
#endif
            if (cuvs_ipc_hnsw_backend_cancelled())
                CHECK_FOR_INTERRUPTS();
            else
                cuvs_hnsw_digest_finish_log(spool, &digest, indexRel,
                                            rc == CUVS_STATUS_OK);
            pfree(digest.buf);
            cuvs_report_build_notice(RelationGetRelid(indexRel));
            if (rc != CUVS_STATUS_OK)
                cuvs_report_admission(CUVS_ADMISSION_OBJ_CAGRA, RelationGetRelid(indexRel), NULL);
            if (rc == CUVS_STATUS_HNSW_RESIDENT_BUDGET_EXCEEDED)
                cuvs_hnsw_budget_error(build_algo, &budget);
            if (rc == CUVS_STATUS_CANCELED) CHECK_FOR_INTERRUPTS();
            if (rc == CUVS_STATUS_OOM_FALLBACK) /* v6 C2: allocation failure after admission */
                ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), /* 53200 */
                    errmsg("pg_cuvs: memory exhausted during the HNSW build; CREATE INDEX aborted. No resident index was evicted"),
                    errdetail("%s", error),
                    errhint("%s", cuvs_hnsw_oom_hint(build_algo))));
            if (cuvs_hnsw_disk_refusal(rc, error)) /* v5 C5: the daemon's workdir check */
                ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                                errmsg("%s", error),
                                errdetail("Decided by the build after the heap scan."),
                                errhint("%s", CUVS_HNSW_DISK_HINT)));
            if (rc != CUVS_STATUS_OK)
                ereport(ERROR, (errmsg("pg_cuvs: temporary HNSW build failed (status %d): %s", rc, error)));
            uint32_t requested_intermediate = cuvs_hnsw_scaled_quality(
                128, ef_construction, 64, UINT32_MAX);
            if (requested_intermediate > CUVS_HNSW_MAX_INTERMEDIATE_DEGREE &&
                out->policy.intermediate == CUVS_HNSW_MAX_INTERMEDIATE_DEGREE)
                ereport(NOTICE,
                        (errmsg("pg_cuvs: HNSW intermediate graph degree capped at %u (requested %u)",
                                CUVS_HNSW_MAX_INTERMEDIATE_DEGREE, requested_intermediate)));
            out->policy.route_flags |= cuvs_hnsw_timing_flags(stats_rows, prespool);
            /* CK-17 (13): every auto -> ACE receipt gets its NOTICE lines. */
            notices = cuvs_hnsw_build_notices(&out->policy, transition_sent);
            if (notices & CUVS_HNSW_NOTICE_TRANSITION)
                cuvs_hnsw_transition_notice(out->policy.host_estimate, out->policy.host_budget,
                    out->policy.gpu_estimate, out->policy.gpu_budget,
                    cuvs_hnsw_disk_need(spool->n, spool->dim, 64), 0, NULL,
                    "by the build after the heap scan");
            if (notices & CUVS_HNSW_NOTICE_AUTO_COMPLETION)
                ereport(NOTICE, (errmsg("pg_cuvs: auto selected ACE-disk (%u partitions): resident IVF-PQ estimate exceeds budget", out->policy.partitions),
                    errdetail("Route selection uses memory estimates, not allocation or RSS upper bounds.")));
            if (notices & CUVS_HNSW_NOTICE_EXPLICIT_ACE)
                ereport(NOTICE, (errmsg("pg_cuvs: explicit build_algo=ace selected ACE-disk (%u partitions)", out->policy.partitions),
                    errdetail("Route selection uses memory estimates, not allocation or RSS upper bounds.")));
            if (notices & CUVS_HNSW_NOTICE_NOT_OVERFLOWED)
                ereport(NOTICE, (errmsg("pg_cuvs: build_algo=auto fit the resident budget after the heap scan; built %s instead of the announced ACE-disk",
                                        cuvs_hnsw_route_name(out->policy.route))));
            if (notices & CUVS_HNSW_NOTICE_GRAPH_FALLBACK)
                ereport(NOTICE, (errmsg("pg_cuvs: build_algo=auto built ACE-disk (%u partitions) because cuVS rejected the resident IVF-PQ kNN graph", out->policy.partitions),
                    errdetail("cuVS could not prune the IVF-PQ kNN graph (too many invalid or duplicated neighbors). Starting the daemon with --hnsw-auto-overflow error makes this build fail instead.")));
            /* ACE built without the SDK source planner: the receipt holds the requested count. */
            if (cuvs_hnsw_ace_partitions_unverified(&out->policy))
                ereport(NOTICE, (errmsg("pg_cuvs: ACE partition count %u is the requested count; the effective count is not guaranteed", out->policy.partitions),
                    errdetail("This pg_cuvs_server was built without the cuVS SDK source planner, so the receipt records the count that was requested and cannot confirm the count the SDK built. pg_cuvs_hnsw_build_info() reports ace_partitions_origin as requested_effective_not_guaranteed."),
                    errhint("Build pg_cuvs_server with CUVS_SDK_SOURCE_INCLUDE set to the cpp/src of the patched SDK source: neighbors/detail/cagra/cagra_build.cuh must be under it (the make build stops in its planner source check otherwise) and the wrapper must be compiled with OpenMP (-fopenmp), without which the planner is left out.")));
            out->tids_fd = dup(FileGetRawDesc(spool->tids));
            if (out->tids_fd < 0)
                ereport(ERROR, (errcode_for_file_access(), errmsg("pg_cuvs: cannot hand off TID spool: %m")));
            (void)fcntl(out->tids_fd, F_SETFD, FD_CLOEXEC);
        }
    }
    PG_CATCH();
    {
        if (out->hnsw_fd >= 0) close(out->hnsw_fd);
        if (out->tids_fd >= 0) close(out->tids_fd);
        out->hnsw_fd = out->tids_fd = -1;
        if (spool->vectors >= 0) FileClose(spool->vectors);
        if (spool->tids >= 0) FileClose(spool->tids);
        if (spool->input_hash) pg_cryptohash_free(spool->input_hash);
        PG_RE_THROW();
    }
    PG_END_TRY();
    if (spool->vectors >= 0) FileClose(spool->vectors);
    if (spool->tids >= 0) FileClose(spool->tids);
    if (spool->input_hash) pg_cryptohash_free(spool->input_hash);
    pfree(spool->row);
    pfree(spool);
}

/* ----------------------------------------------------------------
 * Build state for CREATE INDEX scan
 * ---------------------------------------------------------------- */
typedef struct CuvsBuildState {
#ifdef CUVS_PAGE_FORMAT
    bool strict_dim;
    bool expression_index;
#endif
    int      dim;
    int64_t  n_vecs;
    int64_t  n_allocated;
    float   *vectors;     /* [n_allocated][dim]: corpus.base for memfd/shm, else malloc'd */
    uint64_t *tids;       /* malloc'd: [n_allocated] — always heap (8B/row, tiny) */
    uint32_t metric;      /* CUVS_METRIC_* */
    double   reltuples;
    size_t   cap_bytes;   /* build memory limit (0 = none); see Step 5 */
    /* A participant of a parallel build: the bytes every participant has grown its partial to, together, which the
     * limit bounds (NULL: a single-process build); `reserved` is this participant's share of it. */
    pg_atomic_uint64 *shared_bytes;
    size_t   reserved;
    char     cap_basis[400];   /* what cap_bytes was computed from, for the error (empty in a parallel participant) */
    /* ADR-057: vectors accumulate in a leak-safe corpus (memfd -> shm -> heap).
     * For memfd/shm tiers, `vectors` aliases corpus.base; for the heap tier the
     * corpus is CORPUS_HEAP and `vectors` is a plain malloc'd buffer. */
    CuvsBuildCorpus corpus;
} CuvsBuildState;

/* An ereport aux argument: when the last request segment could not be allocated in /dev/shm, say so with the sizes and
 * what to do (it replaces a generic hint given before it); else nothing. */
static int
cuvs_shm_error_detail(void)
{
    const char *e = cuvs_ipc_take_shm_error();
    if (e == NULL || e[0] == '\0')
        return 0;
    errdetail_internal("%s", e);
    return errhint("pg_cuvs passes queries, filters and build rows to the GPU daemon through /dev/shm, which had no "
                   "room for this one; free it or enlarge it (in a container, --shm-size).");
}

/* Write len bytes at off into the build corpus (cuvs_corpus_write: a named /dev/shm corpus allocates them first), so a
 * /dev/shm too small for the table's rows ends the build with this error. The heap tier is a plain copy into the
 * caller's buffer. */
static void
cuvs_corpus_write_or_error(CuvsBuildCorpus *c, float *heap_vectors, size_t off, const void *src, size_t len)
{
    char msg[256];
    int  rc;
    if (c->kind == CORPUS_HEAP)
    {
        memcpy((char *) heap_vectors + off, src, len);
        return;
    }
    rc = cuvs_corpus_write(c, off, src, len, msg, sizeof(msg));
    if (rc != 0)
        CHECK_FOR_INTERRUPTS();   /* a reservation that stopped for a pending cancel reports the cancel */
    if (rc != 0)
        ereport(ERROR,
                (errcode(rc == ENOSPC ? ERRCODE_DISK_FULL : ERRCODE_OUT_OF_MEMORY),
                 errmsg("pg_cuvs: the build corpus could not take more rows: %s", msg),
                 rc == ENOSPC ? errhint("A parallel build, and a build where memfd is unavailable, pass the rows "
                                        "through /dev/shm, which must hold them (in a container, --shm-size); a "
                                        "build with max_parallel_maintenance_workers = 0 on a system with memfd does "
                                        "not.") : 0));
}

static void
grow_build_buffers(CuvsBuildState *bs)
{
    int64_t new_size = bs->n_allocated * 2;
    if (new_size < 64)
        new_size = 64;

    /* Runtime guard: catch tables whose preflight estimate was unavailable
     * (never ANALYZEd) or too low. On ERROR the caller's PG_FINALLY reclaims the
     * corpus + heap buffers, so we must not free here (would double-free). */
    if (bs->cap_bytes > 0)
    {
        size_t projected = (size_t) new_size * bs->dim * sizeof(float)
                         + (size_t) new_size * sizeof(uint64_t);
        if (bs->shared_bytes != NULL)
        {
            /* the partials of a parallel build add up in the same memory: the limit is on their sum */
            uint64 total = pg_atomic_add_fetch_u64(bs->shared_bytes, (int64) (projected - bs->reserved));

            bs->reserved = projected;
            if (total > bs->cap_bytes)
                ereport(ERROR,
                        (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                         errmsg("pg_cuvs: build corpus exceeds the build memory limit (%zu MB) across the parallel build's participants",
                                bs->cap_bytes / (1024 * 1024)),
                         errhint("Raise cuvs.max_build_mem_mb (hard cap) or "
                                 "cuvs.build_mem_safety_ratio, shard the table, or see "
                                 "docs/playbooks/large-dataset-benchmark.md.")));
        }
        else if (projected > bs->cap_bytes)
        {
            /* Doubling would pass the limit although the rows may not: grow to what fits under it instead, and refuse
             * only when the buffer already holds that much (a table of 420,000 x 384 rows was refused under a 731 MB
             * limit because the next doubling asked for 524,288 rows). */
            int64_t fit = (int64_t) (bs->cap_bytes / ((size_t) bs->dim * sizeof(float) + sizeof(uint64_t)));
            if (fit > bs->n_allocated)
            {
                new_size  = fit;
                projected = (size_t) new_size * bs->dim * sizeof(float) + (size_t) new_size * sizeof(uint64_t);
            }
        }
        if (bs->shared_bytes == NULL && projected > bs->cap_bytes)
            ereport(ERROR,
                    (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                     errmsg("pg_cuvs: build corpus exceeds the build memory limit (%zu MB)",
                            bs->cap_bytes / (1024 * 1024)),
                     bs->cap_basis[0] ? errdetail("%s", bs->cap_basis) : 0,
                     errhint("Raise cuvs.max_build_mem_mb (hard cap) or "
                             "cuvs.build_mem_safety_ratio, shard the table, or see "
                             "docs/playbooks/large-dataset-benchmark.md.")));
    }

    /* Vectors: grow the corpus in place (memfd/shm: ftruncate + remap; heap:
     * realloc). TIDs are always a small heap buffer either way. */
    if (bs->corpus.kind == CORPUS_HEAP)
    {
        bs->vectors = realloc(bs->vectors, (size_t)new_size * bs->dim * sizeof(float));
        if (!bs->vectors)
            ereport(ERROR,
                    (errcode(ERRCODE_OUT_OF_MEMORY),
                     errmsg("pg_cuvs: out of memory accumulating index vectors")));
    }
    else
    {
        if (cuvs_corpus_resize(&bs->corpus, (size_t)new_size * bs->dim * sizeof(float)) != 0)
            ereport(ERROR,
                    (errcode(ERRCODE_OUT_OF_MEMORY),
                     errmsg("pg_cuvs: failed to grow build corpus: %m")));
        bs->vectors = (float *) bs->corpus.base;
    }

    bs->tids = realloc(bs->tids, (size_t)new_size * sizeof(uint64_t));
    if (!bs->tids)
        ereport(ERROR,
                (errcode(ERRCODE_OUT_OF_MEMORY),
                 errmsg("pg_cuvs: out of memory accumulating index TIDs")));

    bs->n_allocated = new_size;
}

static void
cuvs_require_vector_dimension(Relation index, Relation heap, ItemPointer tid,
                              int expected, int actual)
{
    const char *table_name;

    if (expected == actual)
        return;
    table_name = heap ? RelationGetRelationName(heap) : get_rel_name(index->rd_index->indrelid);
    if (tid != NULL)
        ereport(ERROR,
                (errcode(ERRCODE_DATA_EXCEPTION),
                 errmsg("pg_cuvs: expected %d dimensions, not %d", expected, actual),
                 errdetail("Index \"%s\" on table \"%s\", index TID (%u,%u).",
                           RelationGetRelationName(index), table_name,
                           ItemPointerGetBlockNumber(tid),
                           ItemPointerGetOffsetNumber(tid)),
                 errhint("Use a vector column with a fixed dimension.")));
    ereport(ERROR,
            (errcode(ERRCODE_DATA_EXCEPTION),
             errmsg("pg_cuvs: expected %d dimensions, not %d", expected, actual),
             errdetail("Index \"%s\" on table \"%s\" recorded %d dimensions.",
                       RelationGetRelationName(index), table_name, expected),
             errhint("Use a vector column with a fixed dimension.")));
}

/* The SQL type enforces declared dimensions. Untyped legacy indexes infer
 * a dimension at build time and persist it in the base header. */
static void
cuvs_check_untyped_index_dimension(Relation index, Relation heap, Datum value)
{
    CuvsTidsHeader hdr;

    if (TupleDescAttr(RelationGetDescr(index), 0)->atttypmod > 0)
        return;
    /* only the build of the catalog's index has the dimension the index is built with: after TRUNCATE, or a rebuild that
     * found no rows, the files may still hold the previous build. A build the daemon refused is still the catalog's. */
    if (!cuvs_build_current_ex(index, false) &&
        cuvs_index_amcache(index)->identity_reason != CUVS_ID_DAEMON_REFUSED)
        return;
    if (cuvs_read_tids_header(RelationGetRelid(index), cuvs_resolve_index_dir_rel(index), &hdr) && hdr.dim != 0)
        cuvs_require_vector_dimension(index, heap, NULL, (int) hdr.dim, DatumGetPgVector(value)->dim);
}

/* Callback invoked for each heap tuple during CREATE INDEX scan */
static void
cuvs_build_callback(Relation index,
                    ItemPointer tid,
                    Datum *values,
                    bool  *isnull,
                    bool   tupleIsAlive,
                    void  *state)
{
    CuvsBuildState *bs = (CuvsBuildState *)state;

    if (!tupleIsAlive || isnull[0])
        return;

    PgVector *vec = DatumGetPgVector(values[0]);

    if (bs->dim == 0)
        bs->dim = (int) vec->dim;
    else if ((int) vec->dim != bs->dim)
    {
#ifdef CUVS_PAGE_FORMAT
        if (bs->strict_dim && bs->expression_index)
            ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
                            errmsg("expression CAGRA index has mixed vector dimensions"),
                            errhint("Cast the index expression to vector(n) to fix its dimension.")));
#endif
        cuvs_require_vector_dimension(index, NULL, tid, bs->dim, vec->dim);
    }

    if (bs->n_vecs >= bs->n_allocated)
        grow_build_buffers(bs);

    /* Copy vector floats into flat buffer */
    cuvs_corpus_write_or_error(&bs->corpus, bs->vectors, (size_t) bs->n_vecs * bs->dim * sizeof(float),
                               vec->x, (size_t) bs->dim * sizeof(float));

    /* Encode TID as block<<16|offset */
    bs->tids[bs->n_vecs] =
        cuvs_tid_encode(ItemPointerGetBlockNumber(tid),
                        ItemPointerGetOffsetNumber(tid));

    bs->n_vecs++;
}

/* ================================================================
 * ADR-034 §4A-2: parallel CAGRA build.
 *
 * Each participant (leader + workers) scans a DISJOINT share of the heap via a
 * shared ParallelTableScanDesc into its own named-shm (T2) partial corpus
 * ([vectors][tids]). After the workers finish, the leader concatenates all
 * partials into a single memfd corpus (ADR-057) and hands it to the daemon.
 *
 * Correctness: CAGRA is order-independent and the daemon shards the corpus by
 * POSITION with positional (vectors[i], tids[i]) pairing — so a plain concat
 * (no sort) of per-worker partials, which preserves each pair, is equivalent to
 * the single-process corpus. max_parallel_maintenance_workers = 0 keeps the
 * single-process path (byte-identical).
 * ================================================================ */
#define PCUVS_KEY_SHARED   UINT64CONST(0xC5005001)
#define PCUVS_KEY_SCAN     UINT64CONST(0xC5005002)

typedef struct CuvsPartialSlot {
    int64   n_vecs;          /* vectors this participant produced (0 = empty share) */
    double  reltuples;       /* heap tuples it scanned (for pg_class stats) */
    char    shm_name[64];    /* named-shm holding its [vecs][tids]; "" if empty */
    pg_atomic_uint32 named;  /* 1 once shm_name holds the whole name of a segment this participant created */
} CuvsPartialSlot;

typedef struct ParallelCuvsShared {
    Oid     heap_oid;
    Oid     index_oid;
    int     dim;
    uint32  metric;
    Size    cap_bytes;
    pg_atomic_uint64 corpus_bytes;   /* what the participants' partials have grown to, together (bounded by cap_bytes) */
    int     nparticipants;   /* nworkers + 1 (leader slot is slots[nparticipants-1]) */
    bool    collected;       /* leader copied the slots out after every participant finished: the partials are its now */
    pg_atomic_uint32 abandoned;   /* 1 once the leader left the build without collecting: partials are to be unlinked */
    CuvsPartialSlot slots[FLEXIBLE_ARRAY_MEMBER];
} ParallelCuvsShared;

/*
 * A participant's partial must not outlive a build the leader abandons (an error in any participant, a cancel, a
 * worker terminated by the leader's abort, which runs no PG_FINALLY). Each participant publishes the segment's name in
 * its slot as soon as it creates it (name first, then `named`). Two sides then unlink:
 *   - the leader, when it detaches the DSM without having collected (its abort, or a FATAL exit): it sets `abandoned`
 *     and then unlinks every published name;
 *   - a worker, when it detaches the DSM (its normal end or its exit after a terminate): it reads `abandoned` and, if
 *     set, unlinks its own name.
 * With a full barrier between each side's write and read, a name published after the leader's scan is seen by its
 * worker as abandoned. Unlinking a name twice, or one whose segment its owner already closed, is ENOENT and harmless.
 */
static void
cuvs_partials_leader_detach(dsm_segment *seg, Datum arg)
{
    ParallelCuvsShared *shared = (ParallelCuvsShared *) DatumGetPointer(arg);
    int         i;

    (void) seg;
    if (shared->collected)
        return;
    pg_atomic_write_u32(&shared->abandoned, 1);
    pg_memory_barrier();
    for (i = 0; i < shared->nparticipants; i++)
        if (pg_atomic_read_u32(&shared->slots[i].named))
            shm_unlink(shared->slots[i].shm_name);
}

static void
cuvs_partials_worker_detach(dsm_segment *seg, Datum arg)
{
    ParallelCuvsShared *shared = (ParallelCuvsShared *) DatumGetPointer(arg);
    CuvsPartialSlot    *slot = &shared->slots[ParallelWorkerNumber];

    (void) seg;
    pg_memory_barrier();
    if (pg_atomic_read_u32(&shared->abandoned) && pg_atomic_read_u32(&slot->named))
        shm_unlink(slot->shm_name);
}

/* Scan a (parallel) share into a named-shm partial; record (n_vecs, reltuples,
 * shm_name) into *slot. The segment is detached by name (the leader opens +
 * unlinks it at merge). On error or empty share, no live segment is left. */
static void
cuvs_scan_shm_partial(Relation heapRel, Relation indexRel, IndexInfo *indexInfo,
                      ParallelTableScanDesc pscan, int dim, uint32 metric,
                      Size cap_bytes, pg_atomic_uint64 *shared_bytes, CuvsPartialSlot *slot)
{
    CuvsBuildState bs;

    slot->n_vecs = 0;
    slot->reltuples = 0;
    slot->shm_name[0] = '\0';

    memset(&bs, 0, sizeof(bs));
    bs.metric = metric;
    bs.cap_bytes = cap_bytes;
    bs.shared_bytes = shared_bytes;
    bs.dim = dim;
    bs.corpus.kind = CORPUS_HEAP;
    bs.corpus.fd = -1;

    /* The partial must be openable by name from the leader -> force the shm tier
     * for this open only (restored immediately; corpus_open never longjmps). */
    cuvs_corpus_force_kind("shm");
    if (cuvs_corpus_open(&bs.corpus, (Size) 64 * dim * sizeof(float)) != 0
        || bs.corpus.kind != CORPUS_SHM)
    {
        cuvs_corpus_force_kind(NULL);
        if (bs.corpus.kind != CORPUS_NONE)
            cuvs_corpus_close(&bs.corpus);
        ereport(ERROR,
                (errcode(ERRCODE_OUT_OF_MEMORY),
                 errmsg("pg_cuvs: parallel build: shm partial unavailable: %m")));
    }
    cuvs_corpus_force_kind(NULL);
    /* Publish the name before anything can fail or be terminated (see cuvs_partials_leader_detach). */
    strlcpy(slot->shm_name, bs.corpus.shm_name, sizeof(slot->shm_name));
    pg_write_barrier();
    pg_atomic_write_u32(&slot->named, 1);
    bs.vectors = (float *) bs.corpus.base;
    bs.tids = (uint64_t *) malloc((Size) 64 * sizeof(uint64_t));
    if (bs.tids == NULL)
    {
        cuvs_corpus_close(&bs.corpus);
        ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                        errmsg("pg_cuvs: out of memory (parallel TID buffer)")));
    }
    bs.n_allocated = 64;

    PG_TRY();
    {
        /* table_index_build_scan needs a TableScanDesc; derive one from the
         * shared parallel scan (it ends the scan internally). */
        TableScanDesc scan = cuvs_pg_table_beginscan_parallel(heapRel, pscan);
        bs.reltuples = table_index_build_scan(heapRel, indexRel, indexInfo,
                                              true, true, cuvs_build_callback, &bs, scan);
        slot->reltuples = bs.reltuples;
        if (bs.n_vecs > 0)
        {
            Size vb = (Size) bs.n_vecs * dim * sizeof(float);
            Size tb = (Size) bs.n_vecs * sizeof(uint64_t);
            if (cuvs_corpus_resize(&bs.corpus, vb + tb) != 0)
                ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                                errmsg("pg_cuvs: parallel partial finalize: %m")));
            cuvs_corpus_write_or_error(&bs.corpus, bs.vectors, vb, bs.tids, tb);
            slot->n_vecs = bs.n_vecs;
            cuvs_corpus_detach(&bs.corpus, slot->shm_name, sizeof(slot->shm_name));
        }
        else
        {
            cuvs_corpus_close(&bs.corpus);   /* empty share: nothing to hand off */
        }
    }
    PG_FINALLY();
    {
        if (bs.tids)
            free(bs.tids);
        /* On error before detach, the segment is still ours -> unlink it. */
        if (bs.corpus.kind == CORPUS_SHM)
            cuvs_corpus_close(&bs.corpus);
    }
    PG_END_TRY();
}

/* Parallel worker entry point (resolved by ParallelContext via library+name). */
PGDLLEXPORT void cuvs_build_worker_main(dsm_segment *seg, shm_toc *toc);
void
cuvs_build_worker_main(dsm_segment *seg, shm_toc *toc)
{
    ParallelCuvsShared    *shared = shm_toc_lookup(toc, PCUVS_KEY_SHARED, false);
    ParallelTableScanDesc  pscan  = shm_toc_lookup(toc, PCUVS_KEY_SCAN, false);
    Relation   heapRel  = table_open(shared->heap_oid, ShareLock);
    Relation   indexRel = index_open(shared->index_oid, AccessExclusiveLock);
    IndexInfo *indexInfo = BuildIndexInfo(indexRel);

    on_dsm_detach(seg, cuvs_partials_worker_detach, PointerGetDatum(shared));
    cuvs_scan_shm_partial(heapRel, indexRel, indexInfo, pscan,
                          shared->dim, shared->metric, shared->cap_bytes, &shared->corpus_bytes,
                          &shared->slots[ParallelWorkerNumber]);

    index_close(indexRel, AccessExclusiveLock);
    table_close(heapRel, ShareLock);
}

/* Leader: run the build with `request_workers` parallel workers. Returns true if
 * it handled the build (caller returns), false to fall back to single-process
 * (e.g. DSM unavailable). Sets *out_n_vecs / *out_reltuples. */
static bool
cuvs_build_parallel(Relation heapRel, Relation indexRel, IndexInfo *indexInfo,
                    uint32_t build_index_oid, uint32_t shard_count, bool use_cpu_hnsw,
                    int dim, uint32 metric, Size cap_bytes, int request_workers,
                    int graph_degree, int intermediate_graph_degree, uint32_t build_algo,
                    int64_t *out_n_vecs, double *out_reltuples)
{
    ParallelContext       *pcxt;
    ParallelCuvsShared    *shared;
    ParallelTableScanDesc  pscan;
    Size       scan_sz, shared_sz;
    int        nparticipants = request_workers + 1;   /* leader participates */
    CuvsPartialDesc *descs_alloc;
    int        i;
    CuvsPartialSlot *slots;
    int64      total = 0;
    double     reltuples = 0;
    int        rc = CUVS_STATUS_OK;

    EnterParallelMode();
    pcxt = CreateParallelContext("pg_cuvs", "cuvs_build_worker_main", request_workers);

    scan_sz   = table_parallelscan_estimate(heapRel, SnapshotAny);
    shared_sz = offsetof(ParallelCuvsShared, slots)
              + (Size) nparticipants * sizeof(CuvsPartialSlot);
    shm_toc_estimate_chunk(&pcxt->estimator, shared_sz);
    shm_toc_estimate_chunk(&pcxt->estimator, scan_sz);
    shm_toc_estimate_keys(&pcxt->estimator, 2);

    InitializeParallelDSM(pcxt);
    if (pcxt->seg == NULL)
    {
        /* no DSM available -> caller falls back to single-process */
        DestroyParallelContext(pcxt);
        ExitParallelMode();
        return false;
    }

    shared = shm_toc_allocate(pcxt->toc, shared_sz);
    shared->heap_oid  = RelationGetRelid(heapRel);
    shared->index_oid = RelationGetRelid(indexRel);
    shared->dim       = dim;
    shared->metric    = metric;
    shared->cap_bytes = cap_bytes;
    pg_atomic_init_u64(&shared->corpus_bytes, 0);
    shared->nparticipants = nparticipants;
    shared->collected = false;
    pg_atomic_init_u32(&shared->abandoned, 0);
    for (i = 0; i < nparticipants; i++)
    {
        shared->slots[i].n_vecs = 0;
        shared->slots[i].reltuples = 0;
        shared->slots[i].shm_name[0] = '\0';
        pg_atomic_init_u32(&shared->slots[i].named, 0);
    }
    shm_toc_insert(pcxt->toc, PCUVS_KEY_SHARED, shared);
    on_dsm_detach(pcxt->seg, cuvs_partials_leader_detach, PointerGetDatum(shared));

    pscan = shm_toc_allocate(pcxt->toc, scan_sz);
    table_parallelscan_initialize(heapRel, pscan, SnapshotAny);
    shm_toc_insert(pcxt->toc, PCUVS_KEY_SCAN, pscan);

    LaunchParallelWorkers(pcxt);

    /* Leader scans its own share into the last slot. If it or any worker fails, the abort destroys the parallel
     * context and cuvs_partials_leader_detach / cuvs_partials_worker_detach unlink every partial: the cleanup below
     * covers only the daemon handoff, and a partial left in /dev/shm would hold its space until a restart reaps it. */
    cuvs_scan_shm_partial(heapRel, indexRel, indexInfo, pscan, dim, metric, cap_bytes, &shared->corpus_bytes,
                          &shared->slots[nparticipants - 1]);
    WaitForParallelWorkersToFinish(pcxt);

    /* Copy results out of DSM (freed by DestroyParallelContext), then leave
     * parallel mode before the daemon handoff. The partials persist by name. */
    slots = (CuvsPartialSlot *) palloc(nparticipants * sizeof(CuvsPartialSlot));
    /* allocated before `collected`: from there on only the PG_FINALLY below unlinks the partials, so nothing between
     * the two may raise */
    descs_alloc = (CuvsPartialDesc *) palloc(nparticipants * sizeof(CuvsPartialDesc));
    memcpy(slots, shared->slots, nparticipants * sizeof(CuvsPartialSlot));
    shared->collected = true;
    DestroyParallelContext(pcxt);
    ExitParallelMode();

    for (i = 0; i < nparticipants; i++)
    {
        total     += slots[i].n_vecs;
        reltuples += slots[i].reltuples;
    }
    *out_n_vecs = total;
    if (out_reltuples) *out_reltuples = reltuples;

    if (total == 0)
    {
        pfree(slots);
        pfree(descs_alloc);
        return true;   /* empty table — nothing to build */
    }

    /* ADR-059: hand the worker partials to the daemon directly — no leader
     * merge copy. The daemon shm_open's each named-shm partial and streams it to
     * the GPU (cuvs_cagra_build_multi). We own the partials and unlink them after
     * the daemon replies; on any error the flock reaper (ADR-057) is the backstop. */
    {
        CuvsPartialDesc *descs = descs_alloc;
        uint32  ndesc = 0;

        for (i = 0; i < nparticipants; i++)
        {
            if (slots[i].n_vecs == 0 || slots[i].shm_name[0] == '\0')
                continue;   /* empty worker share: nothing to hand off */
            strlcpy(descs[ndesc].shm_name, slots[i].shm_name,
                    sizeof(descs[ndesc].shm_name));
            descs[ndesc].n_vecs = slots[i].n_vecs;
            ndesc++;
        }

        PG_TRY();
        {
            cuvs_prepare_legacy_build(heapRel, indexRel, build_index_oid, indexInfo->ii_Concurrent);
            cuvs_identity_for(build_index_oid, indexRel);
            rc = cuvs_ipc_build_multi(
                cuvs_socket_path, (uint32_t) MyDatabaseId, build_index_oid,
                descs, ndesc, total, dim, metric,
                cuvs_resolve_index_dir_rel(indexRel),
                (uint32_t) RelationGetRelid(heapRel),
                (uint32_t) heapRel->rd_rel->relfilenode,
                shard_count, use_cpu_hnsw ? 1 : 0,
                (uint32_t) graph_degree, (uint32_t) intermediate_graph_degree, build_algo);

            cuvs_report_build_notice(build_index_oid);
            if (rc == CUVS_STATUS_CANCELED) CHECK_FOR_INTERRUPTS();
            if (rc != CUVS_STATUS_OK)
            {
                cuvs_report_proto_mismatch(rc);
                if (rc == CUVS_STATUS_OOM_FALLBACK)
                    cuvs_report_admission(CUVS_ADMISSION_OBJ_CAGRA, build_index_oid, NULL);
                ereport(ERROR,
                        (errcode(ERRCODE_INTERNAL_ERROR),
                         errmsg("pg_cuvs: BUILD failed (status %d); CREATE INDEX "
                                "aborted to preserve catalog durability", rc),
                         errhint("Check pg_cuvs_server journal (journalctl -u "
                                 "pg-cuvs-server)."),
                 cuvs_shm_error_detail()));
            }
        }
        PG_FINALLY();
        {
            for (i = 0; i < nparticipants; i++)
                if (slots[i].shm_name[0])
                    shm_unlink(slots[i].shm_name);
            pfree(descs);
        }
        PG_END_TRY();
    }

    pfree(slots);
    return true;
}

/* ----------------------------------------------------------------
 * Phase 3K: shared heap-scan + CAGRA build.
 *
 * Used by both cuvs_ambuild (USING cagra) and the source-less pg_cuvs_hnsw
 * path (ephemeral CAGRA — see src/hnsw_export.c). Scans the heap into a corpus
 * and asks the daemon to build a CAGRA index under (MyDatabaseId,
 * build_index_oid). On an empty heap, sets *out_n_vecs = 0 and builds nothing.
 * The corpus is freed internally; a build failure raises ERROR (DDL durability
 * contract).
 *
 * DUP-SIBLING(build-heap): cuvs_build_flat_from_heap is a duplicate (ADR-073).
 * Change both together; see the duplicate-pair inventory in ADR-073.
 * ---------------------------------------------------------------- */
#ifdef CUVS_PAGE_FORMAT
static void
check_page_build_root(int status)
{
    if (status == CUVS_STATUS_INVALID_PAGE_ROOT)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("invalid page-format CAGRA index_dir"),
                 errhint("Use an existing directory owned by the daemon user, "
                         "with a path shorter than %d bytes.", CUVS_PAGE_INDEX_DIR_SIZE)));
}
#endif

static bool
cuvs_build_cagra_from_heap_impl(Relation heapRel, Relation indexRel, IndexInfo *indexInfo,
                           uint32_t build_index_oid, uint32_t shard_count,
                           bool use_cpu_hnsw, int graph_degree,
                           int intermediate_graph_degree, uint32_t build_algo,
                           int64_t *out_n_vecs, double *out_reltuples, bool page_format)
{
    CuvsBuildState bs;
    AttrNumber heap_attno;
    int32  typmod;
    double reltuples_est;
    int    rc = CUVS_STATUS_OK;
    CuvsPageBuildRequest page_request = {0};
    uint64_t graph_nonce = 0;
    uint32_t page_degree = 0;
    bool page_pin = false;

    memset(&bs, 0, sizeof(bs));
#ifdef CUVS_PAGE_FORMAT
    bool expression = indexInfo->ii_IndexAttrNumbers[0] == 0;
    bool pending_vectors = page_format && expression;

    bs.strict_dim = page_format || expression;
    bs.expression_index = expression;
    if (page_format)
    {
        page_request.length = sizeof(page_request);
        page_request.flags = CUVS_PAGE_BUILD_DEFER_LEGACY;
        page_request.index_nonce = cuvs_cagra_nonce();
        page_request.system_identifier = GetSystemIdentifier();
    }
#endif
    bs.metric = cuvs_index_metric(indexRel);  /* baked into the CAGRA graph */
    bs.cap_bytes = cuvs_effective_build_cap_bytes(true, bs.cap_basis, sizeof(bs.cap_basis));
    bs.corpus.kind = CORPUS_HEAP;             /* until cuvs_corpus_open succeeds */
    bs.corpus.fd = -1;

    /* Preflight: estimate the corpus size from the planner's row estimate and
     * the indexed column's declared dimension. Used to (a) fail fast if it would
     * blow the build memory limit, and (b) size the corpus. */
    heap_attno = indexInfo->ii_IndexAttrNumbers[0];
    typmod = (heap_attno >= 1)
        ? TupleDescAttr(RelationGetDescr(heapRel), heap_attno - 1)->atttypmod
        : -1;
#ifdef CUVS_PAGE_FORMAT
    if (pending_vectors)
        typmod = TupleDescAttr(RelationGetDescr(indexRel), 0)->atttypmod;
#endif
    /* A partial index holds only the rows its predicate accepts, which the
     * table's row count does not tell: the checks below would refuse it for
     * rows it never holds. Without an estimate they are skipped, and the
     * scanned-row check in grow_build_buffers decides on the real count. */
    reltuples_est = indexInfo->ii_Predicate != NIL ? 0 : heapRel->rd_rel->reltuples;

    /* A partial index builds only the rows its predicate keeps: the table's row count would refuse a build whose rows
     * fit, so the limit is left to the runtime guard, which counts the rows read (review R2 N4). */
    if (bs.cap_bytes > 0 && typmod > 0 && reltuples_est > 0 && indexInfo->ii_Predicate == NIL)
    {
        size_t est = (size_t) reltuples_est * (size_t) typmod * sizeof(float)
                   + (size_t) reltuples_est * sizeof(uint64_t);
        if (est > bs.cap_bytes)
            ereport(ERROR,
                    (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                     errmsg("pg_cuvs: estimated build corpus %zu MB exceeds the "
                            "build memory limit (%zu MB)",
                            est / (1024 * 1024), bs.cap_bytes / (1024 * 1024)),
                     errdetail("%s", bs.cap_basis),
                     errhint("Raise cuvs.max_build_mem_mb (hard cap) or "
                             "cuvs.build_mem_safety_ratio, shard the table, or see "
                             "docs/playbooks/large-dataset-benchmark.md.")));
    }

    /* I3-C (C4 (iii), CK-17 (14)): reltuples-based AR0 before the scan. Only a
     * certain, permanent refusal is raised here; without statistics, without
     * a configured limit, when the daemon is unreachable or when the build
     * could be auto-sharded across GPUs, the current post-scan path decides.
     * Page-format builds take the same check: they are one shard on one GPU. */
    if (typmod > 0 && reltuples_est >= 1)
    {
        CuvsCagraPreflightReply limits;
        uint64_t estimate;
        if (cuvs_ipc_cagra_ar0_preflight(cuvs_socket_path, &limits) == CUVS_STATUS_OK
            && cuvs_cagra_prespool_ar0(reltuples_est, (uint32_t) typmod, graph_degree,
                                       shard_count, limits.n_devices, limits.max_limit,
                                       &estimate))
        {
            CuvsAdmissionFields fields = {0};
            fields.reason = CUVS_ADMISSION_AR0;
            fields.present = CUVS_ADM_F_N | CUVS_ADM_F_Q;
            fields.n = cuvs_prespool_mib(estimate);
            fields.q = cuvs_prespool_mib(limits.max_limit);
            cuvs_report_admission_fields(&fields, CUVS_ADMISSION_OBJ_CAGRA,
                (Oid)build_index_oid, NULL,
                psprintf("estimated from reltuples=%.0f before the heap scan, no rows were read; "
                         "ACE-disk requires regular disk in a private workdir under %s; "
                         "its disk requirement and availability are checked by the HNSW forecast, "
                         "not by this CAGRA preflight; if the statistics are stale, run ANALYZE and retry",
                         reltuples_est, cuvs_index_dir && cuvs_index_dir[0]
                         ? cuvs_index_dir : "the daemon index directory"));
        }
    }

    /* ADR-034 §4A-2: parallelize the heap scan + detoast across maintenance
     * workers when the planner grants any (respects max_parallel_maintenance_
     * workers + table size). Skipped for CONCURRENTLY (snapshot handling) and
     * undeclared-dim columns. When the parallel path runs it does the whole
     * build (scan -> merge -> daemon) and we return; it falls back to the
     * single-process path below only if DSM is unavailable. */
    if (!page_format && typmod > 0 && !indexInfo->ii_Concurrent)
    {
        int nworkers = plan_create_index_workers(RelationGetRelid(heapRel),
                                                 RelationGetRelid(indexRel));
        if (nworkers > 0
            && cuvs_build_parallel(heapRel, indexRel, indexInfo, build_index_oid,
                                   shard_count, use_cpu_hnsw, typmod, bs.metric,
                                   bs.cap_bytes, nworkers,
                                   graph_degree, intermediate_graph_degree, build_algo,
                                   out_n_vecs, out_reltuples))
            return false;
    }

    /* ADR-057: when the column has a declared dimension (vector(N), the common
     * case), accumulate vectors directly in a leak-safe corpus (memfd -> shm)
     * sized to the row estimate — no heap->shm copy, and a crash cannot orphan
     * the segment. A column with no declared dim falls back to the heap tier
     * (corpus_open returns CORPUS_HEAP), which the legacy grow/IPC path handles.
     * Pre-sizing n_allocated skips grow_build_buffers for the first init_rows
     * tuples, so the heap TID buffer (grown there) must be allocated up front. */
    if (typmod > 0)
    {
        int64_t init_rows = (reltuples_est > 0) ? (int64_t) reltuples_est : 64;
        if (init_rows < 64)
            init_rows = 64;
        if (cuvs_corpus_open(&bs.corpus,
                             (size_t) init_rows * (size_t) typmod * sizeof(float)) == 0
            && bs.corpus.kind != CORPUS_HEAP)
        {
            bs.tids = (uint64_t *) malloc((size_t) init_rows * sizeof(uint64_t));
            if (bs.tids == NULL)
            {
                cuvs_corpus_close(&bs.corpus);
                ereport(ERROR,
                        (errcode(ERRCODE_OUT_OF_MEMORY),
                         errmsg("pg_cuvs: out of memory allocating build TID buffer")));
            }
            bs.dim         = typmod;            /* declared dim; callback rechecks per row */
            bs.vectors     = (float *) bs.corpus.base;
            bs.n_allocated = init_rows;
        }
    }

    /* The scan can longjmp (query cancel, statement_timeout, detoast error, the
     * build-memory guard); PG_FINALLY reclaims the corpus + heap buffers on every
     * path. The memfd tier is additionally crash-safe by construction. */
    PG_TRY();
    {
        bs.reltuples = table_index_build_scan(
            heapRel, indexRel, indexInfo,
            true, true,
            cuvs_build_callback, &bs, NULL);

        if (out_reltuples) *out_reltuples = bs.reltuples;
        *out_n_vecs = bs.n_vecs;

#ifdef CUVS_PAGE_FORMAT
        if (page_format)
        {
            if (!cuvs_page_preloaded || RecoveryInProgress())
                ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                errmsg("cannot create a page-format CAGRA index on this server"),
                                errhint("Create the index on a primary with pg_cuvs in shared_preload_libraries.")));
            if (cuvs_shard_count > 1)
                ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                                errmsg("the experimental CAGRA page format is not sharded"),
                                errdetail("cuvs.shard_count is %d.", cuvs_shard_count),
                                errhint("Build a page-format CAGRA index on one GPU: set cuvs.shard_count to 0 or 1.")));
        }
#endif

        if (bs.n_vecs >= (page_format ? 2 : 1))
        {
            uint32_t heap_table_oid   = (uint32_t) RelationGetRelid(heapRel);
            uint32_t heap_relfilenode = (uint32_t) heapRel->rd_rel->relfilenode;

            /* Finalize the corpus to the daemon's exact [vectors][tids] layout:
             * shrink to the exact total and append the (small) TID region. The
             * heap tier hands its buffers to cuvs_ipc_build, which copies them. */
            if (bs.corpus.kind != CORPUS_HEAP)
            {
                size_t vec_bytes = (size_t) bs.n_vecs * bs.dim * sizeof(float);
                size_t tid_bytes = (size_t) bs.n_vecs * sizeof(uint64_t);
                if (cuvs_corpus_resize(&bs.corpus, vec_bytes + tid_bytes) != 0)
                    ereport(ERROR,
                            (errcode(ERRCODE_OUT_OF_MEMORY),
                             errmsg("pg_cuvs: failed to finalize build corpus: %m")));
                cuvs_corpus_write_or_error(&bs.corpus, bs.vectors, vec_bytes, bs.tids, tid_bytes);
            }

            if (page_format)
                page_request.build_xid = U64FromFullTransactionId(GetTopFullTransactionId());
            if (!page_format)
                cuvs_prepare_legacy_build(heapRel, indexRel, build_index_oid, indexInfo->ii_Concurrent);
            cuvs_identity_for(build_index_oid, indexRel);
            rc = cuvs_ipc_build(
                cuvs_socket_path,
                (uint32_t) MyDatabaseId,
                build_index_oid,
                &bs.corpus,
                bs.corpus.kind == CORPUS_HEAP ? bs.vectors : NULL,
                bs.corpus.kind == CORPUS_HEAP ? (const uint64_t *) bs.tids : NULL,
                bs.n_vecs,
                bs.dim,
                bs.metric,
                cuvs_resolve_index_dir_rel(indexRel),
                heap_table_oid,
                heap_relfilenode,
                page_format ? 1 : shard_count,
                use_cpu_hnsw ? 1 : 0,  /* Phase 3I-1: serialize .hnsw sidecar */
                (uint32_t) graph_degree,
                (uint32_t) intermediate_graph_degree,
                build_algo,
                page_format ? &page_request : NULL, &graph_nonce, &page_pin, &page_degree);

#ifdef CUVS_PAGE_FORMAT
            if (page_format)
                check_page_build_root(rc);
#endif
            cuvs_report_build_notice(build_index_oid);
            if (rc == CUVS_STATUS_CANCELED) CHECK_FOR_INTERRUPTS();
            if (rc != CUVS_STATUS_OK)
            {
                if (page_format)
                {
                    /* Same admission report as the legacy path below; a reply
                     * without an admission payload keeps the page error. */
                    if (rc == CUVS_STATUS_OOM_FALLBACK)
                        cuvs_report_admission(CUVS_ADMISSION_OBJ_CAGRA, build_index_oid, NULL);
                    ereport(ERROR,
                            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                             errmsg("page-format CAGRA build failed (status %d)", rc),
                             errhint("%s", rc == CUVS_STATUS_OOM_FALLBACK
                                     ? "Check the daemon log. A legacy graph is kept resident until the replacement commits."
                                     : "Use a daemon that supports the page format and check its log.")));
                }
                /* DDL durability contract: fail the transaction so the catalog
                 * entry rolls back and the user knows to retry. */
                const char *hint;
                switch (rc)
                {
                    case CUVS_STATUS_UNAVAILABLE:
                        hint = "pg_cuvs_server is not reachable. Start it and retry "
                               "CREATE INDEX, or use SET enable_cuvs = off + pgvector "
                               "HNSW if GPU acceleration is not required.";
                        break;
                    case CUVS_STATUS_OOM_FALLBACK:
                        hint = "GPU VRAM exhausted. Free VRAM (drop other cagra "
                               "indexes or restart pg_cuvs_server) and retry, or use "
                               "pgvector HNSW instead.";
                        break;
                    default:
                        hint = "Check pg_cuvs_server journal (journalctl -u "
                               "pg-cuvs-server) for the underlying error. "
                               "Common causes: disk full or permission denied on "
                               "cuvs.index_dir.";
                        break;
                }
                cuvs_report_proto_mismatch(rc);
                if (rc == CUVS_STATUS_OOM_FALLBACK)
                    cuvs_report_admission(CUVS_ADMISSION_OBJ_CAGRA, build_index_oid, NULL);
                ereport(ERROR,
                        (errcode(ERRCODE_INTERNAL_ERROR),
                         errmsg("pg_cuvs: BUILD failed (status %d); CREATE INDEX "
                                "aborted to preserve catalog durability", rc),
                         errhint("%s", hint),
                 cuvs_shm_error_detail()));
            }
        }

#ifdef CUVS_PAGE_FORMAT
        if (page_format)
        {
            if (bs.n_vecs < 2)
            {
                page_request.build_xid = U64FromFullTransactionId(GetTopFullTransactionId());
                rc = cuvs_ipc_mark_pages_empty(cuvs_socket_path, MyDatabaseId, build_index_oid,
                                               cuvs_resolve_index_dir_rel(indexRel), &page_request);
                /* An unreachable or older daemon can still serve heap-only pages. */
                check_page_build_root(rc);
            }
            cuvs_cagra_init_pages(indexRel, MAIN_FORKNUM, page_request.index_nonce,
                                  graph_nonce, bs.dim > 0 ? bs.dim : Max(typmod, 0),
                                  bs.metric, page_degree, bs.tids, bs.n_vecs, pending_vectors);
            if (page_pin && indexRel->rd_createSubid == InvalidSubTransactionId)
                cuvs_page_queue_pin_publication(indexRel);
        }
#endif
    }
    PG_FINALLY();
    {
        /* For memfd/shm, bs.vectors aliases corpus.base (freed by corpus_close);
         * only the heap tier owns bs.vectors. TIDs are always heap. */
        if (bs.corpus.kind == CORPUS_HEAP && bs.vectors)
            free(bs.vectors);
        cuvs_corpus_close(&bs.corpus);   /* munmap/close (+shm_unlink); no-op for heap */
        if (bs.tids)
            free(bs.tids);
    }
    PG_END_TRY();
    return page_format;
}

void
cuvs_build_cagra_from_heap(Relation heapRel, Relation indexRel, IndexInfo *indexInfo,
                           uint32_t build_index_oid, uint32_t shard_count,
                           bool use_cpu_hnsw, int graph_degree,
                           int intermediate_graph_degree, uint32_t build_algo,
                           int64_t *out_n_vecs, double *out_reltuples)
{
    cuvs_build_cagra_from_heap_impl(heapRel, indexRel, indexInfo, build_index_oid,
                                  shard_count, use_cpu_hnsw, graph_degree,
                                  intermediate_graph_degree, build_algo,
                                  out_n_vecs, out_reltuples, false);
}

/* The marker belongs to the new physical index. PostgreSQL discards it
 * on rollback or replacement, including a REINDEX with no vectors. A
 * sidecar keyed by OID would survive rollback. No daemon state is needed. */
#define IVFPQ_REFILL_MAGIC 0x49565051U
#define SHARD_LOCK_MAGIC   0x53484c4bU
#define SHARD_REFILL_MAGIC 0x53485246U

static void
cuvs_write_policy_page(Relation index, uint32 policy, ForkNumber fork)
{
    BlockNumber blkno = RelationGetNumberOfBlocksInFork(index, fork) == 0 ? P_NEW : 0;
    Buffer buf = ReadBufferExtended(index, fork, blkno, RBM_NORMAL, NULL);
    GenericXLogState *state;
    Page page;

    LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
    state = GenericXLogStart(index);
    page = GenericXLogRegisterBuffer(state, buf, GENERIC_XLOG_FULL_IMAGE);
    PageInit(page, BLCKSZ, MAXALIGN(sizeof(uint32)));
    *((uint32 *) PageGetSpecialPointer(page)) = policy;
    GenericXLogFinish(state);
    if (fork == INIT_FORKNUM)
    {
        log_newpage_buffer(buf, true);
        FlushOneBuffer(buf);
    }
    UnlockReleaseBuffer(buf);
    if (fork == MAIN_FORKNUM && policy != IVFPQ_REFILL_MAGIC &&
        !cuvs_local_shard(RelationGetRelid(index), index->rd_locator))
    {
        MemoryContext old = MemoryContextSwitchTo(TopMemoryContext);
        CuvsLocalShard *s = palloc0(sizeof(*s));

        s->oid = RelationGetRelid(index);
        s->locator = index->rd_locator;
        s->subid = GetCurrentSubTransactionId();
        s->local = RelationUsesLocalBuffers(index);
        cuvs_local_shards = lappend(cuvs_local_shards, s);
        MemoryContextSwitchTo(old);
    }
}

static bool
cuvs_is_shard_policy(uint32 policy)
{
    return policy == SHARD_LOCK_MAGIC || policy == SHARD_REFILL_MAGIC;
}

static bool
cuvs_is_policy_magic(uint32 policy)
{
    return policy == IVFPQ_REFILL_MAGIC || cuvs_is_shard_policy(policy);
}

static uint32
cuvs_policy_value(Buffer buf)
{
    Page page;
    uint32 policy = 0;

    LockBuffer(buf, BUFFER_LOCK_SHARE);
    page = BufferGetPage(buf);
    if (!PageIsNew(page) && PageGetSpecialSize(page) == MAXALIGN(sizeof(uint32)))
        policy = *((uint32 *) PageGetSpecialPointer(page));
    UnlockReleaseBuffer(buf);
    return cuvs_is_policy_magic(policy) ? policy : 0;
}

static uint32
cuvs_index_policy(Relation index)
{
    if (RelationGetNumberOfBlocks(index) != 1)
        return 0;
    return cuvs_policy_value(ReadBuffer(index, 0));
}

bool
cuvs_shard_policy_page(Relation index)
{
    return cuvs_is_shard_policy(cuvs_index_policy(index));
}

/* True when index's current physical file was created in the current
 * subtransaction, so PostgreSQL automatically unlinks it on subtransaction or
 * top-level rollback (and crash before commit). */
static bool
cuvs_index_storage_owned_by_subxact(Relation index)
{
    SubTransactionId mySubid = GetCurrentSubTransactionId();

    return index->rd_createSubid == mySubid ||
           index->rd_newRelfilelocatorSubid == mySubid;
}

static void
cuvs_note_inplace_truncate(Oid relid)
{
    Relation         rel;
    SubTransactionId mySubid;
    List            *indexes;
    ListCell        *lc;
    Oid              cagra_am;
    Oid              ivfpq_am;

    if (get_rel_relkind(relid) != RELKIND_RELATION)
        return;

    /* ExecuteTruncate() / ExecuteTruncateGuts() already holds AccessExclusiveLock
     * on relid before calling truncate_check_rel() -> InvokeObjectTruncateHook(). */
    rel = try_table_open(relid, NoLock);
    if (!rel)
        return;

    mySubid = GetCurrentSubTransactionId();
    if (rel->rd_createSubid != mySubid && rel->rd_newRelfilelocatorSubid != mySubid)
    {
        table_close(rel, NoLock);
        return;
    }

    cagra_am = get_am_oid("cagra", true);
    ivfpq_am = get_am_oid("ivfpq", true);
    indexes = RelationGetIndexList(rel);
    foreach(lc, indexes)
    {
        Oid       indexId = lfirst_oid(lc);
        HeapTuple tup = SearchSysCache1(RELOID, ObjectIdGetDatum(indexId));
        Oid       relam = InvalidOid;

        if (HeapTupleIsValid(tup))
        {
            Form_pg_class cf = (Form_pg_class) GETSTRUCT(tup);

            if (cf->relkind == RELKIND_INDEX)
                relam = cf->relam;
            ReleaseSysCache(tup);
        }
        if (!OidIsValid(relam) || (relam != cagra_am && relam != ivfpq_am))
            continue;
        if (!ConditionalLockRelationOid(indexId, AccessShareLock))
            continue;

        {
            Relation idx = try_index_open(indexId, NoLock);

            if (idx != NULL)
            {
                if (!cuvs_index_storage_owned_by_subxact(idx))
                {
                    uint32 policy = cuvs_index_policy(idx);

                    if (policy != 0)
                    {
                        ListCell *pcell;
                        bool      exists = false;

                        foreach(pcell, cuvs_truncate_policies)
                        {
                            CuvsTruncatePolicy *p = (CuvsTruncatePolicy *) lfirst(pcell);

                            if (p->oid == indexId &&
                                RelFileLocatorEquals(p->locator, idx->rd_locator))
                            {
                                exists = true;
                                break;
                            }
                        }
                        if (!exists)
                        {
                            MemoryContext       old = MemoryContextSwitchTo(TopMemoryContext);
                            CuvsTruncatePolicy *p = palloc0(sizeof(*p));

                            p->oid = indexId;
                            p->locator = idx->rd_locator;
                            p->policy = policy;
                            p->subid = mySubid;
                            cuvs_truncate_policies = lappend(cuvs_truncate_policies, p);
                            MemoryContextSwitchTo(old);
                        }
                    }
                }
                index_close(idx, AccessShareLock);
            }
            else
                UnlockRelationOid(indexId, AccessShareLock);
        }
    }
    list_free(indexes);
    table_close(rel, NoLock);
}

/* Consume OAT_POST_CREATE recorded by index_create() right before index_build(). */
static bool
cuvs_ambuild_is_create(Relation indexRel)
{
    Oid  oid = RelationGetRelid(indexRel);
    bool is_create = false;

    if (cuvs_post_create_oid == oid)
    {
        is_create = (cuvs_post_create_cid != InvalidCommandId &&
                     GetCurrentCommandId(false) == cuvs_post_create_cid + 1 &&
                     indexRel->rd_createSubid == GetCurrentSubTransactionId());
        cuvs_post_create_oid = InvalidOid;
        cuvs_post_create_cid = InvalidCommandId;
        cuvs_post_create_subid = InvalidSubTransactionId;
    }
    return is_create;
}

/* True while finish_heap_swap() is rewriting heapRel (CLUSTER, VACUUM FULL,
 * rewriting ALTER TABLE, REFRESH MATERIALIZED VIEW): make_new_heap() keeps
 * pg_temp_<heapOid> with relrewrite = heapOid in pg_class until after
 * reindex_relation() returns. */
static bool
cuvs_heap_in_rewrite(Relation heapRel)
{
    char      rewrite_name[NAMEDATALEN];
    HeapTuple tup;
    bool      rewriting = false;

    snprintf(rewrite_name, sizeof(rewrite_name), "pg_temp_%u",
             (unsigned) RelationGetRelid(heapRel));
    tup = SearchSysCache2(RELNAMENSP,
                          CStringGetDatum(rewrite_name),
                          ObjectIdGetDatum(RelationGetNamespace(heapRel)));
    if (HeapTupleIsValid(tup))
    {
        rewriting = ((Form_pg_class) GETSTRUCT(tup))->relrewrite == RelationGetRelid(heapRel);
        ReleaseSysCache(tup);
    }
    return rewriting;
}

/* True when heapRel's most recent relfilenode update in this transaction
 * changed its tablespace (ATExecSetTableSpace) rather than truncating it
 * (ExecuteTruncateGuts -> RelationSetNewRelfilenumber). */
static bool
cuvs_heap_rfn_from_tablespace_move(Relation heapRel)
{
    Relation    catalog;
    ScanKeyData key;
    SysScanDesc scan;
    HeapTuple   tuple;
    CommandId   latest = InvalidCommandId;
    Oid         prev_spc = InvalidOid;

    catalog = table_open(RelationRelationId, AccessShareLock);
    ScanKeyInit(&key, Anum_pg_class_oid, BTEqualStrategyNumber, F_OIDEQ,
                ObjectIdGetDatum(RelationGetRelid(heapRel)));
    scan = systable_beginscan(catalog, ClassOidIndexId, true, SnapshotAny, 1, &key);
    while (HeapTupleIsValid(tuple = systable_getnext(scan)))
    {
        Form_pg_class row = (Form_pg_class) GETSTRUCT(tuple);
        CommandId     cid;

        if (row->relfilenode == heapRel->rd_rel->relfilenode ||
            HeapTupleHeaderIsOnlyLocked(tuple->t_data) ||
            !TransactionIdIsCurrentTransactionId(HeapTupleHeaderGetUpdateXid(tuple->t_data)))
            continue;
        cid = HeapTupleHeaderGetCmax(tuple->t_data);
        if (latest == InvalidCommandId || cid > latest)
        {
            latest = cid;
            prev_spc = row->reltablespace;
        }
    }
    systable_endscan(scan);
    table_close(catalog, AccessShareLock);
    return latest != InvalidCommandId && prev_spc != heapRel->rd_rel->reltablespace;
}

/* Classify whether this empty ambuild() was invoked by TRUNCATE, using
 * PostgreSQL's own execution and catalog state (never ActivePortal->commandTag).
 * ProcessUtility_hook, when already loaded, narrows the innermost statement;
 * on an on-demand load (shared_preload_libraries=''), cuvs_utility_stmt is NULL
 * and the structural checks distinguish TRUNCATE from CREATE INDEX, REINDEX,
 * CLUSTER, VACUUM FULL, rewriting ALTER TABLE, REFRESH MATVIEW, and ON COMMIT
 * DELETE ROWS across DO blocks, functions, procedures, triggers, and partitions. */
static bool
cuvs_ambuild_is_truncate(Relation heapRel, Relation indexRel,
                         IndexInfo *indexInfo, bool is_create)
{
    Oid              heapOid = RelationGetRelid(heapRel);
    Oid              indexOid = RelationGetRelid(indexRel);
    SubTransactionId mySubid = GetCurrentSubTransactionId();

    if (cuvs_utility_stmt != NULL && !IsA(cuvs_utility_stmt, TruncateStmt))
        return false;

    if (indexInfo->ii_Concurrent || is_create || cuvs_in_pre_commit)
        return false;

    if (heapRel->rd_rel->relkind == RELKIND_MATVIEW)
        return false;

    /* Transactional TRUNCATE calls reindex_relation(REINDEX_REL_PROCESS_TOAST,
     * {0}) -> reindex_index() right after RelationSetNewRelfilenumber(heapRel). */
    if (ReindexIsProcessingIndex(indexOid))
    {
        if (heapRel->rd_newRelfilelocatorSubid != mySubid)
            return false;

        if (MyBEEntry != NULL && pgstat_track_activities)
        {
            if (MyBEEntry->st_progress_command == PROGRESS_COMMAND_CREATE_INDEX &&
                MyBEEntry->st_progress_param[PROGRESS_CREATEIDX_INDEX_OID] == (int64) indexOid)
                return false;
            if (MyBEEntry->st_progress_command == CUVS_PG_PROGRESS_COMMAND_CLUSTER &&
                MyBEEntry->st_progress_command_target == heapOid)
                return false;
        }

        if (cuvs_heap_in_rewrite(heapRel))
            return false;

        if (cuvs_heap_rfn_from_tablespace_move(heapRel))
            return false;

        return true;
    }

    /* In-place TRUNCATE calls heap_truncate_one_rel() -> RelationTruncateIndexes()
     * only when heapRel was created or given a new relfilenode in mySubid.
     * PreCommit_on_commit_actions() (ON COMMIT DELETE ROWS) is excluded above. */
    return heapRel->rd_createSubid == mySubid ||
           heapRel->rd_newRelfilelocatorSubid == mySubid;
}

static bool
cuvs_ambuild_is_concurrent_create(IndexInfo *indexInfo)
{
    if (!indexInfo->ii_Concurrent)
        return false;
    if (cuvs_utility_stmt != NULL)
        return IsA(cuvs_utility_stmt, IndexStmt);
    return MyBEEntry != NULL && pgstat_track_activities &&
           MyBEEntry->st_progress_command == PROGRESS_COMMAND_CREATE_INDEX &&
           MyBEEntry->st_progress_param[PROGRESS_CREATEIDX_COMMAND] ==
               PROGRESS_CREATEIDX_COMMAND_CREATE_CONCURRENTLY;
}

/* Pre-policy indexes have only a manifest. A rolled-back conversion
 * from single GPU to shards may leave a manifest belonging to a different
 * physical index. Never apply that lock to the surviving single-GPU file.
 * Missing, malformed and old records cannot disprove an existing manifest. */
static bool
cuvs_legacy_shard_lock(Relation index, Oid rfn)
{
    char path[MAXPGPATH];
    unsigned heap, table, file;
    long long start;
    FILE *record;
    int fields;

    if (!cuvs_index_sharded(index))
        return false;
    snprintf(path, sizeof(path), "%s/%u_%u.relfilenode",
             cuvs_resolve_index_dir_rel(index), MyDatabaseId, RelationGetRelid(index));
    record = fopen(path, "r");
    if (!record)
        return true;
    fields = fscanf(record, "%u %u %u %lld", &heap, &table, &file, &start);
    fclose(record);
    if (fields != 4 || file == 0 || file == rfn)
        return true;
    if (rfn != index->rd_rel->relfilenode)
    {
        /* A previous immutable generation uses its own subdirectory. */
        const char *dir = cuvs_reloption_index_dir(index);
        char parent[512], gen[512];
        CuvsGenManifest m;

        return shard_gen_paths(dir ? dir : get_index_dir(), MyDatabaseId,
                               RelationGetRelid(index), rfn, parent, gen) &&
               shard_generation_record(gen, MyDatabaseId, RelationGetRelid(index), rfn, &m, 0) == 0;
    }
    return false;
}

/* After an empty rebuild the daemon has reclaimed even the manifest.
 * During the next rewrite the index is already open under its new locator.
 * Find the immediately preceding physical file, still held until commit.
 * Only consider pg_class versions replaced by this transaction, never a
 * concurrent or aborted rewrite. No previous file can grant a refill. */
static bool
cuvs_previous_shard_policy(Relation index)
{
    Relation catalog;
    ScanKeyData key;
    SysScanDesc scan;
    HeapTuple tuple;
    RelFileLocator previous = index->rd_locator;
    CommandId latest = InvalidCommandId;

    if (index->rd_firstRelfilelocatorSubid == InvalidSubTransactionId)
        return cuvs_legacy_shard_lock(index, previous.relNumber);

    catalog = table_open(RelationRelationId, AccessShareLock);
    ScanKeyInit(&key, Anum_pg_class_oid, BTEqualStrategyNumber, F_OIDEQ,
                ObjectIdGetDatum(RelationGetRelid(index)));
    scan = systable_beginscan(catalog, ClassOidIndexId, true, SnapshotAny, 1, &key);
    while (HeapTupleIsValid(tuple = systable_getnext(scan)))
    {
        Form_pg_class row = (Form_pg_class) GETSTRUCT(tuple);
        CommandId cid;

        if (row->relfilenode == index->rd_rel->relfilenode ||
            HeapTupleHeaderIsOnlyLocked(tuple->t_data) ||
            !TransactionIdIsCurrentTransactionId(HeapTupleHeaderGetUpdateXid(tuple->t_data)))
            continue;
        cid = HeapTupleHeaderGetCmax(tuple->t_data);
        if (latest == InvalidCommandId || cid > latest)
        {
            latest = cid;
            previous.relNumber = row->relfilenode;
            previous.spcOid = row->reltablespace ? row->reltablespace : MyDatabaseTableSpace;
        }
    }
    systable_endscan(scan);
    table_close(catalog, AccessShareLock);
    if (cuvs_legacy_shard_lock(index, previous.relNumber))
        return true;
    if (latest == InvalidCommandId)
        return false;
    if (RelationUsesLocalBuffers(index))
        return cuvs_local_shard(RelationGetRelid(index), previous);
    if (smgrnblocks(smgropen(previous, index->rd_backend), MAIN_FORKNUM) != 1)
        return false;
    return cuvs_is_shard_policy(cuvs_policy_value(ReadBufferWithoutRelcache(
        previous, MAIN_FORKNUM, 0, RBM_NORMAL, NULL, RelationIsPermanent(index))));
}

static void
cuvs_finish_empty_legacy_cagra_build(Relation heapRel, Relation indexRel,
                                     IndexInfo *indexInfo, bool is_create)
{
    bool   is_truncate = cuvs_ambuild_is_truncate(heapRel, indexRel, indexInfo, is_create);
    uint32 prior_policy = cuvs_take_truncate_policy(RelationGetRelid(indexRel),
                                                    indexRel->rd_locator);
    bool   was_sharded = cuvs_is_shard_policy(prior_policy) ||
                         cuvs_local_shard(RelationGetRelid(indexRel), indexRel->rd_locator) ||
                         cuvs_previous_shard_policy(indexRel);
    bool   is_sharded = was_sharded ||
                        ((is_create || cuvs_ambuild_is_concurrent_create(indexInfo)) &&
                         cuvs_shard_count > 1);

    if (is_sharded && is_truncate && !cuvs_index_storage_owned_by_subxact(indexRel))
    {
        /* ExecuteTruncateGuts() took heap_truncate_one_rel() because heapRel
         * changed relfilenode in this subxact (e.g. ALTER TABLE SET TABLESPACE),
         * while indexRel still points to an older physical file that survives
         * rollback. Restore its prior policy page if RelationTruncate() cleared
         * it, then allocate a fresh relfilenode owned by this subxact so rollback
         * discards the refill marker and preserves the old build record. */
        if (prior_policy != 0)
            cuvs_write_policy_page(indexRel, prior_policy, MAIN_FORKNUM);
        else if (was_sharded)
            cuvs_write_policy_page(indexRel, SHARD_LOCK_MAGIC, MAIN_FORKNUM);
        RelationSetNewRelfilenumber(indexRel, indexRel->rd_rel->relpersistence);
    }

    if (is_sharded)
        cuvs_write_policy_page(indexRel,
                               is_truncate ? SHARD_REFILL_MAGIC : SHARD_LOCK_MAGIC,
                               MAIN_FORKNUM);

    cuvs_empty_rebuild(indexRel);
    cuvs_record_empty_in_place(heapRel, indexRel);
}

static void
cuvs_finish_legacy_cagra_build(Relation heapRel, Relation indexRel)
{
    char gen[512];

    if (cuvs_index_sharded(indexRel))
        cuvs_write_policy_page(indexRel, SHARD_LOCK_MAGIC, MAIN_FORKNUM);

    if (shard_build_directory(indexRel, gen))
    {
        /* Auto-sharding (cuvs.shard_count=0) may have prepared a 1.3.20 legacy
         * journal before BUILD resolved to >=2 shards. Because build_sharded
         * published an immutable generation without modifying fixed-name files,
         * retire our PG-owned pending journal now. */
        Oid idx_oid = RelationGetRelid(indexRel);
        for (CuvsPendingLegacyReindex **pp = &cuvs_pending_legacy_reindexes; *pp; pp = &(*pp)->next)
        {
            if ((*pp)->index == idx_oid && !(*pp)->discard_on_commit)
            {
                CuvsPendingLegacyReindex *p = *pp;
                *pp = p->next;
                cuvs_legacy_pg_clear(p->index, p->xid);
                pfree(p);
                break;
            }
        }
        return; /* daemon synced this generation's identity before BUILD returned */
    }
    /* Phase 3C / the build record (heap compatibility for GCS, and the index identity). */
    cuvs_write_build_record(heapRel, indexRel);

    /* Phase 3A: the fresh base absorbs all current rows, so any pending-insert
     * delta and tombstones from before this (RE)build are obsolete. Drop them;
     * the new base .tids CRC also invalidates leftovers via generation guard. */
    cuvs_delta_unlink(RelationGetRelid(indexRel));
    cuvs_tombstone_unlink(RelationGetRelid(indexRel));

}

/* ----------------------------------------------------------------
 * Index AM: ambuild — handles CREATE INDEX USING cagra
 *
 * DUP-SIBLING(ambuild): flat_ambuild is a duplicate (ADR-073). Change both
 * together; see the duplicate-pair inventory in ADR-073.
 * ---------------------------------------------------------------- */
static IndexBuildResult *
cuvs_ambuild(Relation heapRel, Relation indexRel, IndexInfo *indexInfo)
{
    IndexBuildResult *result = palloc0(sizeof(IndexBuildResult));
    int64_t n_vecs    = 0;
    double  reltuples = 0.0;
    bool    is_create = cuvs_ambuild_is_create(indexRel);

    /* Wave 1 release-hardening: build-time advisories (ADR-043 / OBJSTORE-03).
     * Emitted once per CREATE INDEX / REINDEX, for page and legacy storage;
     * never force a change. */
    {
        /* (1) TOAST: a toastable vector column pays detoast overhead when rows
         * are large enough to be stored out-of-line. Measured (ADR-044, 1M×1024):
         * detoast ~6.8s of the ~15.5s build backend, i.e. ~8% of total build time
         * (PLAIN also wins ~10% on INSERT + total disk). An earlier estimate of
         * "~25-35%" was an over-claim corrected by VM profiling.
         * pgvector's `vector` default storage is EXTERNAL ('e'); EXTENDED ('x')
         * also toasts. Only warn when the declared dimension is large enough that
         * rows actually TOAST (~2KB) — small vectors stay inline regardless of
         * storage class, so there is no detoast cost to avoid. Never force a change. */
        AttrNumber heap_attno = indexInfo->ii_IndexAttrNumbers[0];
        if (heap_attno >= 1)
        {
            Form_pg_attribute att =
                TupleDescAttr(RelationGetDescr(heapRel), heap_attno - 1);
            if (att->attstorage != 'p'   /* toastable (not PLAIN); vector default is 'e' */
                && att->atttypmod > 0
                && (int64) att->atttypmod * (int64) sizeof(float) >= 2000)
                ereport(NOTICE,
                        (errmsg("pg_cuvs: indexed column \"%s\" uses TOAST-able storage and "
                                "toasts at this dimension; PLAIN storage avoids detoast "
                                "overhead during build", NameStr(att->attname)),
                         errhint("For vector-only tables: ALTER TABLE %s ALTER COLUMN %s "
                                 "SET STORAGE PLAIN; VACUUM FULL; then rebuild. "
                                 "See docs/best-practices.md.",
                                 RelationGetRelationName(heapRel), NameStr(att->attname))));
        }

        /* (2) index_dir inside $PGDATA is copied wholesale by pg_basebackup
         * (backup bloat + standby-provisioning cost). Locality is satisfied by
         * any local volume, so a sibling dir OUTSIDE the PGDATA tree is preferred. */
        {
            const char *idir = cuvs_resolve_index_dir_rel(indexRel);
            size_t dlen = (DataDir != NULL) ? strlen(DataDir) : 0;
            if (idir != NULL && dlen > 0
                && strncmp(idir, DataDir, dlen) == 0
                && (idir[dlen] == '/' || idir[dlen] == '\0'))
                ereport(WARNING,
                        (errmsg("pg_cuvs: index_dir \"%s\" is inside the data directory; "
                                "its artifacts will be included in pg_basebackup", idir),
                         errhint("CAGRA artifacts are rebuildable and multi-GB. Place index_dir "
                                 "in a sibling directory on the same local volume but OUTSIDE "
                                 "$PGDATA (preserves locality, excludes from base backups). "
                                 "See docs/best-practices.md and ops-gpu-playbook section 6.")));
        }
    }

#ifdef CUVS_PAGE_FORMAT
    {
        int dim = TupleDescAttr(RelationGetDescr(indexRel), 0)->atttypmod;
        bool expression = indexInfo->ii_IndexAttrNumbers[0] == 0;

        if (!expression || (dim > 0 && cuvs_cagra_can_store_pending_vector(dim)))
        {
            int gd, igd;
            uint32_t algo;
            bool page_format;

            cuvs_resolve_build_params_rel(indexRel, &gd, &igd, &algo);
            cuvs_warn_wide_graph_degree(gd);
            page_format = cuvs_build_cagra_from_heap_impl(heapRel, indexRel, indexInfo,
                RelationGetRelid(indexRel), cuvs_shard_count, cuvs_cpu_hnsw_fallback,
                gd, igd, algo, &n_vecs, &reltuples, true);
            result->heap_tuples = reltuples;
            result->index_tuples = n_vecs;
            if (page_format && n_vecs < 2)
                cuvs_page_empty_rebuild(indexRel);
            else if (page_format)
                cuvs_empty_rebuild_cancel(RelationGetRelid(indexRel));
            else if (n_vecs == 0)
            {
                /* legacy format, nothing built: as below */
                cuvs_finish_empty_legacy_cagra_build(heapRel, indexRel, indexInfo, is_create);
            }
            else
            {
                cuvs_empty_rebuild_cancel(RelationGetRelid(indexRel));
                cuvs_finish_legacy_cagra_build(heapRel, indexRel);
            }
            return result;
        }
    }
#endif

    /* Scan the heap and build the CAGRA index on the daemon under this index's
     * own OID (shard_count / cpu_hnsw from GUCs; 3R build params from reloptions). */
    {
        int      gd, igd;
        uint32_t algo;
        cuvs_resolve_build_params_rel(indexRel, &gd, &igd, &algo);  /* validates igd >= gd */
        cuvs_warn_wide_graph_degree(gd);
        cuvs_build_cagra_from_heap(heapRel, indexRel, indexInfo,
                                   (uint32_t) RelationGetRelid(indexRel),
                                   (uint32_t) cuvs_shard_count,
                                   cuvs_cpu_hnsw_fallback,
                                   gd, igd, algo,
                                   &n_vecs, &reltuples);
    }

    result->heap_tuples  = reltuples;
    result->index_tuples = (double) n_vecs;

    if (n_vecs == 0)
    {
        /* Nothing built; the old build under this OID must not answer. Its delta and tombstones go with the drop at commit. */
        cuvs_finish_empty_legacy_cagra_build(heapRel, indexRel, indexInfo, is_create);
        return result;
    }
    cuvs_empty_rebuild_cancel(RelationGetRelid(indexRel));

    cuvs_finish_legacy_cagra_build(heapRel, indexRel);

    return result;
}

/* ----------------------------------------------------------------
 * ADR-073: scan the heap and build a flat (vectors-only) index on the daemon.
 *
 * DUP-SIBLING(build-heap). A DUPLICATE of cuvs_build_cagra_from_heap minus the CAGRA-specific parts: no
 * parallel-maintenance-worker build (cuvs_build_parallel builds a CAGRA graph)
 * and no graph-degree/build-algo params. The corpus accumulation
 * (cuvs_corpus_open + cuvs_build_callback + table_index_build_scan) is
 * metric/graph-agnostic and reused as-is; the finalized [vectors][tids] payload
 * is handed to cuvs_ipc_build_flat, which persists .tids + .vectors only.
 * ---------------------------------------------------------------- */
static void
cuvs_build_flat_from_heap(Relation heapRel, Relation indexRel, IndexInfo *indexInfo,
                          uint32_t build_index_oid,
                          int64_t *out_n_vecs, double *out_reltuples)
{
    CuvsBuildState bs;
    AttrNumber heap_attno;
    int32  typmod;
    double reltuples_est;
    int    rc = CUVS_STATUS_OK;

    memset(&bs, 0, sizeof(bs));
    bs.metric = cuvs_index_metric(indexRel);  /* baked into the .vectors sidecar */
    bs.cap_bytes = cuvs_effective_build_cap_bytes(true, bs.cap_basis, sizeof(bs.cap_basis));
    bs.corpus.kind = CORPUS_HEAP;             /* until cuvs_corpus_open succeeds */
    bs.corpus.fd = -1;

    heap_attno = indexInfo->ii_IndexAttrNumbers[0];
    typmod = (heap_attno >= 1)
        ? TupleDescAttr(RelationGetDescr(heapRel), heap_attno - 1)->atttypmod
        : -1;
    /* A partial index: no estimate, as in cuvs_build_cagra_from_heap_impl. */
    reltuples_est = indexInfo->ii_Predicate != NIL ? 0 : heapRel->rd_rel->reltuples;

    /* A partial index builds only the rows its predicate keeps: the table's row count would refuse a build whose rows
     * fit, so the limit is left to the runtime guard, which counts the rows read (review R2 N4). */
    if (bs.cap_bytes > 0 && typmod > 0 && reltuples_est > 0 && indexInfo->ii_Predicate == NIL)
    {
        size_t est = (size_t) reltuples_est * (size_t) typmod * sizeof(float)
                   + (size_t) reltuples_est * sizeof(uint64_t);
        if (est > bs.cap_bytes)
            ereport(ERROR,
                    (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                     errmsg("pg_cuvs: estimated build corpus %zu MB exceeds the "
                            "build memory limit (%zu MB)",
                            est / (1024 * 1024), bs.cap_bytes / (1024 * 1024)),
                     errdetail("%s", bs.cap_basis),
                     errhint("Raise cuvs.max_build_mem_mb (hard cap) or "
                             "cuvs.build_mem_safety_ratio, shard the table, or see "
                             "docs/playbooks/large-dataset-benchmark.md.")));
    }

    if (typmod > 0)
    {
        int64_t init_rows = (reltuples_est > 0) ? (int64_t) reltuples_est : 64;
        if (init_rows < 64)
            init_rows = 64;
        if (cuvs_corpus_open(&bs.corpus,
                             (size_t) init_rows * (size_t) typmod * sizeof(float)) == 0
            && bs.corpus.kind != CORPUS_HEAP)
        {
            bs.tids = (uint64_t *) malloc((size_t) init_rows * sizeof(uint64_t));
            if (bs.tids == NULL)
            {
                cuvs_corpus_close(&bs.corpus);
                ereport(ERROR,
                        (errcode(ERRCODE_OUT_OF_MEMORY),
                         errmsg("pg_cuvs: out of memory allocating build TID buffer")));
            }
            bs.dim         = typmod;            /* declared dim; callback rechecks per row */
            bs.vectors     = (float *) bs.corpus.base;
            bs.n_allocated = init_rows;
        }
    }

    PG_TRY();
    {
        bs.reltuples = table_index_build_scan(
            heapRel, indexRel, indexInfo,
            true, true,
            cuvs_build_callback, &bs, NULL);

        if (out_reltuples) *out_reltuples = bs.reltuples;
        *out_n_vecs = bs.n_vecs;

        if (bs.n_vecs > 0)
        {
            uint32_t heap_table_oid   = (uint32_t) RelationGetRelid(heapRel);
            uint32_t heap_relfilenode = (uint32_t) heapRel->rd_rel->relfilenode;

            if (bs.corpus.kind != CORPUS_HEAP)
            {
                size_t vec_bytes = (size_t) bs.n_vecs * bs.dim * sizeof(float);
                size_t tid_bytes = (size_t) bs.n_vecs * sizeof(uint64_t);
                if (cuvs_corpus_resize(&bs.corpus, vec_bytes + tid_bytes) != 0)
                    ereport(ERROR,
                            (errcode(ERRCODE_OUT_OF_MEMORY),
                             errmsg("pg_cuvs: failed to finalize build corpus: %m")));
                cuvs_corpus_write_or_error(&bs.corpus, bs.vectors, vec_bytes, bs.tids, tid_bytes);
            }

            cuvs_prepare_legacy_build(heapRel, indexRel, build_index_oid, indexInfo->ii_Concurrent);
            cuvs_identity_for(build_index_oid, indexRel);
            rc = cuvs_ipc_build_flat(
                cuvs_socket_path,
                (uint32_t) MyDatabaseId,
                build_index_oid,
                &bs.corpus,
                bs.corpus.kind == CORPUS_HEAP ? bs.vectors : NULL,
                bs.corpus.kind == CORPUS_HEAP ? (const uint64_t *) bs.tids : NULL,
                bs.n_vecs,
                bs.dim,
                bs.metric,
                cuvs_resolve_index_dir_rel(indexRel),
                heap_table_oid,
                heap_relfilenode);

            if (rc == CUVS_STATUS_CANCELED) CHECK_FOR_INTERRUPTS();
            if (rc != CUVS_STATUS_OK)
            {
                const char *hint;
                switch (rc)
                {
                    case CUVS_STATUS_UNAVAILABLE:
                        hint = "pg_cuvs_server is not reachable. Start it and retry "
                               "CREATE INDEX, or use SET enable_cuvs = off + pgvector "
                               "HNSW if GPU acceleration is not required.";
                        break;
                    case CUVS_STATUS_OOM_FALLBACK:
                        hint = "GPU VRAM cannot hold the flat corpus (N*dim*4 bytes). "
                               "Free VRAM, use WITH (precision='float16'), shard the "
                               "table, or use a cagra/ivfpq index instead.";
                        break;
                    default:
                        hint = "Check pg_cuvs_server journal (journalctl -u "
                               "pg-cuvs-server) for the underlying error. "
                               "Common causes: disk full or permission denied on "
                               "cuvs.index_dir.";
                        break;
                }
                cuvs_report_proto_mismatch(rc);
                ereport(ERROR,
                        (errcode(ERRCODE_INTERNAL_ERROR),
                         errmsg("pg_cuvs: flat BUILD failed (status %d); CREATE INDEX "
                                "aborted to preserve catalog durability", rc),
                         errhint("%s", hint),
                 cuvs_shm_error_detail()));
            }
        }
    }
    PG_FINALLY();
    {
        if (bs.corpus.kind == CORPUS_HEAP && bs.vectors)
            free(bs.vectors);
        cuvs_corpus_close(&bs.corpus);
        if (bs.tids)
            free(bs.tids);
    }
    PG_END_TRY();
}

/* ----------------------------------------------------------------
 * ADR-073: Index AM ambuild — handles CREATE INDEX USING flat.
 *
 * DUP-SIBLING(ambuild). A DUPLICATE of cuvs_ambuild: same TOAST / index_dir build advisories and the
 * same .relfilenode sidecar + delta/tombstone reset, but it builds a vectors-only
 * flat store (cuvs_build_flat_from_heap) instead of a CAGRA graph and does not
 * resolve CAGRA graph reloptions.
 * ---------------------------------------------------------------- */
static IndexBuildResult *
flat_ambuild(Relation heapRel, Relation indexRel, IndexInfo *indexInfo)
{
    IndexBuildResult *result = palloc0(sizeof(IndexBuildResult));
    int64_t n_vecs    = 0;
    double  reltuples = 0.0;

    /* Build-time advisories (shared with cagra; reuse verbatim). */
    {
        AttrNumber heap_attno = indexInfo->ii_IndexAttrNumbers[0];
        if (heap_attno >= 1)
        {
            Form_pg_attribute att =
                TupleDescAttr(RelationGetDescr(heapRel), heap_attno - 1);
            if (att->attstorage != 'p'
                && att->atttypmod > 0
                && (int64) att->atttypmod * (int64) sizeof(float) >= 2000)
                ereport(NOTICE,
                        (errmsg("pg_cuvs: indexed column \"%s\" uses TOAST-able storage and "
                                "toasts at this dimension; PLAIN storage avoids detoast "
                                "overhead during build", NameStr(att->attname)),
                         errhint("For vector-only tables: ALTER TABLE %s ALTER COLUMN %s "
                                 "SET STORAGE PLAIN; VACUUM FULL; then rebuild. "
                                 "See docs/best-practices.md.",
                                 RelationGetRelationName(heapRel), NameStr(att->attname))));
        }

        {
            const char *idir = cuvs_resolve_index_dir_rel(indexRel);
            size_t dlen = (DataDir != NULL) ? strlen(DataDir) : 0;
            if (idir != NULL && dlen > 0
                && strncmp(idir, DataDir, dlen) == 0
                && (idir[dlen] == '/' || idir[dlen] == '\0'))
                ereport(WARNING,
                        (errmsg("pg_cuvs: index_dir \"%s\" is inside the data directory; "
                                "its artifacts will be included in pg_basebackup", idir),
                         errhint("flat artifacts (.vectors) are rebuildable and can be "
                                 "multi-GB. Place index_dir in a sibling directory on the "
                                 "same local volume but OUTSIDE $PGDATA (preserves "
                                 "locality, excludes from base backups). "
                                 "See docs/best-practices.md and ops-gpu-playbook section 6.")));
        }
    }

    /* Scan the heap and build the flat (vectors-only) store on the daemon. */
    cuvs_build_flat_from_heap(heapRel, indexRel, indexInfo,
                              (uint32_t) RelationGetRelid(indexRel),
                              &n_vecs, &reltuples);

    result->heap_tuples  = reltuples;
    result->index_tuples = (double) n_vecs;

    if (n_vecs == 0)
    {
        /* Nothing built; the old build under this OID must not answer. */
        cuvs_empty_rebuild(indexRel);
        cuvs_record_empty_in_place(heapRel, indexRel);   /* an in-place TRUNCATE empties the build: say so in its record */
        return result;
    }
    cuvs_empty_rebuild_cancel(RelationGetRelid(indexRel));

    /* Phase 3C / the build record. */
    cuvs_write_build_record(heapRel, indexRel);

    /* A fresh base absorbs all current rows — drop obsolete delta/tombstones. */
    cuvs_delta_unlink(RelationGetRelid(indexRel));
    cuvs_tombstone_unlink(RelationGetRelid(indexRel));

    return result;
}

static void
cuvs_ambuildempty(Relation indexRel)
{
    /* Crash reset of an UNLOGGED shard restores the lock, never a refill. */
    if (cuvs_shard_policy_page(indexRel))
    {
        cuvs_write_policy_page(indexRel, SHARD_LOCK_MAGIC, INIT_FORKNUM);
        return;
    }
#ifdef CUVS_PAGE_FORMAT
    if (RelationGetForm(indexRel)->relam == get_am_oid("cagra", true) &&
        cuvs_cagra_has_pages(indexRel))
    {
        CuvsCagraMeta meta;

        if (!cuvs_cagra_read_meta(indexRel, &meta))
            elog(ERROR, "cannot initialize an unlogged CAGRA index without valid metadata");
        bool pending_vectors = (meta.flags & CUVS_CAGRA_PENDING_VECTOR) != 0;
        int dim = pending_vectors ? meta.dim :
            Max(0, TupleDescAttr(RelationGetDescr(indexRel), 0)->atttypmod);

        cuvs_cagra_init_pages(indexRel, INIT_FORKNUM, cuvs_cagra_nonce(), 0,
                             dim, meta.metric, 0, NULL, 0, pending_vectors);
    }
#else
    (void)indexRel;
#endif
}

/* ----------------------------------------------------------------
 * Scan state (stored in IndexScanDesc->opaque)
 * ---------------------------------------------------------------- */
typedef struct CuvsScanState {
    uint64_t *tids;       /* palloc'd result TIDs */
    float    *distances;  /* palloc'd result distances */
    double   *sql_dists;  /* exact SQL distances for tie-resolved slice */
    uint32_t  ivfpq_flags;/* CUVS_IVFPQ_REPLY_* flags from daemon */
    int       ivfpq_dim;  /* vector dimension for error interval bound */
    int       sql_sorted_end; /* lazy prefix resolved in exact SQL order */
    bool      ivfpq_has_expr; /* index key 0 is an expression (indkey == 0) */
    uint8_t   ivfpq_skip_reason; /* 0=allowed, 1=non-leakproof expr, 2=non-heap AM */
    int       n_results;
    int       cur;        /* next result to return */
    bool      searched;   /* cuvs_ipc_search already called */
    bool      page_format;
    uint32_t  metric;     /* CUVS_METRIC_* of index (SQL distance scale) */
    bool      short_fill_managed; /* CuvsShortFill(refill_short) owns short handling */
    bool      cont_active;        /* lazy exact continuation started after GPU shortlist */
    bool      cont_done;          /* continuation exhausted or not applicable */
    uint64_t *cont_seen_roots;    /* sorted encoded HOT root TIDs emitted before continuation */
    int       cont_n_seen;
    double    cont_last_dist;     /* last finite SQL distance emitted (monotonic guard) */
    bool      cont_has_last_dist;
    CuvsHnswExact *exact;
#ifdef CUVS_PAGE_FORMAT
    CuvsCagraMeta *page_meta;
    CuvsResult *page_results;
    bool page_heap_tids;
    BlockNumber page_blocks;
    int page_returned;
#endif
} CuvsScanState;

/* ----------------------------------------------------------------
 * Phase 3A delta merge (CPU MVP)
 *
 * After the daemon returns base CAGRA candidates, merge in the pending-insert
 * delta vectors computed exactly on the CPU. Distances MUST be on the same
 * scale as the daemon's cuVS output so the merged order is correct (the scan
 * sets xs_recheckorderby=false, i.e. the executor trusts this order):
 *   L2     -> squared L2  (cuVS L2Expanded), nearer = smaller
 *   cosine -> 1 - cossim  (cuVS CosineExpanded), nearer = smaller
 *   ip     -> raw dot     (cuVS InnerProduct), nearer = LARGER
 * ---------------------------------------------------------------- */
typedef struct CuvsCand {
    uint64_t tid;
    float    dist;
} CuvsCand;

/* Distance on the cuVS scale for the index metric (see table above). */
static float
cuvs_cpu_distance(uint32_t metric, const float *q, const float *v, int dim)
{
    double dot = 0.0, qn = 0.0, vn = 0.0, l2 = 0.0;

    for (int i = 0; i < dim; i++)
    {
        double qi = (double) q[i];
        double vi = (double) v[i];
        double d  = qi - vi;
        l2  += d * d;
        dot += qi * vi;
        qn  += qi * qi;
        vn  += vi * vi;
    }

    switch (metric)
    {
        case CUVS_METRIC_COSINE:
        {
            double denom = sqrt(qn) * sqrt(vn);
            return (denom > 0.0) ? (float) (1.0 - dot / denom) : 1.0f;
        }
        case CUVS_METRIC_IP:
            return (float) dot;        /* raw inner product */
        case CUVS_METRIC_L2:
        default:
            return (float) l2;         /* squared L2 */
    }
}


static int
page_tid_cmp(const void *a, const void *b)
{
    uint64 x = *(const uint64 *) a;
    uint64 y = *(const uint64 *) b;

    return (x > y) - (x < y);
}

/* A SELECT in the caller's snapshot supplies the visible TID and index
 * expression. Keep policy and expression evaluation in the SQL executor. */
static int
cuvs_cagra_sql_exact_selected(Oid index_oid, uint32 metric, int dim, const float *queries,
                             int nq, int k, uint64 *filter, uint32 nfilter,
                             uint64 *tids, float *dists, bool filter_implies_predicate,
                             const int *selected)
{
    Relation index = index_open(index_oid, AccessShareLock);
    Oid heap_oid = IndexGetRelation(index_oid, false);
    Relation heap = table_open(heap_oid, AccessShareLock);
    AttrNumber attno = index->rd_index->indkey.values[0];

    /* A CustomScan that proved the predicate supplies CTIDs from its own
     * quals on a plain column. Function calls still use stored index code
     * only where the caller is allowed to evaluate it. */
    Assert(!filter_implies_predicate || (attno > 0 && filter));
    if (!filter_implies_predicate && cuvs_rls_index_has_user_code(index) &&
        (check_enable_rls(heap_oid, InvalidOid, true) == RLS_ENABLED ||
         GetUserId() != heap->rd_rel->relowner))
        cuvs_rls_refuse_user_code(index);

    char *name = RelationGetRelationName(heap);
    char *qualified = quote_qualified_identifier(
        get_namespace_name(RelationGetNamespace(heap)), name);
    List *context = deparse_context_for(name, heap_oid);
    const char *expr = attno > 0 ? quote_identifier(get_attname(heap_oid, attno, false)) :
        deparse_expression(linitial(RelationGetIndexExpressions(index)), context, false, false);
    List *predicate = filter_implies_predicate ? NIL : RelationGetIndexPredicate(index);
    char *sql = psprintf("SELECT ctid, (%s) FROM ONLY %s AS %s%s%s",
                        expr, qualified, quote_identifier(name),
                        predicate == NIL ? "" : " WHERE ",
                        predicate == NIL ? "" :
                        deparse_expression((Node *) make_ands_explicit(predicate),
                                           context, false, false));
    int *counts = palloc0(nq * sizeof(int));
    SPIPlanPtr plan;
    Portal cursor;
    int first_count;
    bool descending = metric == CUVS_METRIC_IP;
    int expected_dim = TupleDescAttr(RelationGetDescr(index), 0)->atttypmod;

#ifdef CUVS_PAGE_FORMAT
    if (cuvs_cagra_has_pages(index))
        cuvs_cagra_check_query_dim(index, dim);
    else
#endif
    {
        if (expected_dim <= 0)
        {
            CuvsTidsHeader hdr;
            if (cuvs_read_tids_header(index_oid, cuvs_resolve_index_dir_rel(index), &hdr))
                expected_dim = (int) hdr.dim;
        }
        if (expected_dim > 0 && dim != expected_dim)
            cuvs_require_vector_dimension(index, heap, NULL, expected_dim, dim);
    }
    if (selected)
    {
        for (int q = 0; q < nq; q++)
            memset(tids + (size_t) selected[q] * k, 0, k * sizeof(*tids));
    }
    else
        memset(tids, 0, (size_t) nq * k * sizeof(*tids));
    if (filter)
        qsort(filter, nfilter, sizeof(*filter), page_tid_cmp);
    if (SPI_connect() != SPI_OK_CONNECT)
        elog(ERROR, "could not open the CAGRA exact heap scan");
    plan = SPI_prepare(sql, 0, NULL);
    if (!plan)
        elog(ERROR, "could not plan the CAGRA exact heap scan");
    cursor = SPI_cursor_open(NULL, plan, NULL, NULL, true);
    if (!cursor)
        elog(ERROR, "could not start the CAGRA exact heap scan");
    for (;;)
    {
        SPI_cursor_fetch(cursor, true, 256);
        if (SPI_processed == 0)
        {
            SPI_freetuptable(SPI_tuptable);
            break;
        }
        for (uint64 i = 0; i < SPI_processed; ++i)
        {
            bool isnull;
            HeapTuple tuple = SPI_tuptable->vals[i];
            TupleDesc desc = SPI_tuptable->tupdesc;
            ItemPointer tid = (ItemPointer) DatumGetPointer(SPI_getbinval(tuple, desc, 1, &isnull));
            Datum value;
            PgVector *vec;
            uint64 key;

            CHECK_FOR_INTERRUPTS();
            if (isnull)
                continue;
            key = cuvs_tid_encode(ItemPointerGetBlockNumber(tid), ItemPointerGetOffsetNumber(tid));
            if (filter && bsearch(&key, filter, nfilter, sizeof(*filter), page_tid_cmp) == NULL)
                continue;
            value = SPI_getbinval(tuple, desc, 2, &isnull);
            if (isnull)
                continue;
            vec = DatumGetPgVector(value);
            /* dim is the index's: the query width was checked above. */
            if (dim != (int) vec->dim)
                cuvs_require_vector_dimension(index, heap, NULL, dim, (int) vec->dim);
            for (int q = 0; q < nq; ++q)
            {
                int row = selected ? selected[q] : q;
                float dist = cuvs_cpu_distance(metric, queries + (size_t) row * dim, vec->x, dim);
                uint64 *tt = tids + (size_t) row * k;
                float *dd = dists + (size_t) row * k;
                int at = counts[q];

                if (!isfinite(dist))
                    continue;
                if (at == k)
                {
                    if (descending ? dist <= dd[k - 1] : dist >= dd[k - 1])
                        continue;
                    --at;
                }
                while (at > 0 && (descending ? dist > dd[at - 1] : dist < dd[at - 1]))
                {
                    dd[at] = dd[at - 1];
                    tt[at] = tt[at - 1];
                    --at;
                }
                dd[at] = dist;
                tt[at] = key;
                counts[q] = Min(counts[q] + 1, k);
            }
            if ((Pointer) vec != DatumGetPointer(value))
                pfree(vec);
        }
        SPI_freetuptable(SPI_tuptable);
    }
    SPI_cursor_close(cursor);
    SPI_finish();
    first_count = counts[0];
    pfree(counts);
    table_close(heap, AccessShareLock);
    index_close(index, AccessShareLock);
    return first_count;
}

static int
cuvs_cagra_sql_exact(Oid index_oid, uint32 metric, int dim, const float *queries,
                     int nq, int k, uint64 *filter, uint32 nfilter,
                     uint64_t *tids, float *dists, bool filter_implies_predicate)
{
    return cuvs_cagra_sql_exact_selected(index_oid, metric, dim, queries, nq, k,
                                         filter, nfilter, tids, dists, filter_implies_predicate, NULL);
}


/* qsort_arg comparator: order candidates nearest-first. arg = &metric. */
static int
cuvs_cand_cmp(const void *a, const void *b, void *arg)
{
    const CuvsCand *x = (const CuvsCand *) a;
    const CuvsCand *y = (const CuvsCand *) b;
    uint32_t metric = *(const uint32_t *) arg;

    if (metric == CUVS_METRIC_IP)   /* larger dot = nearer */
    {
        if (x->dist > y->dist) return -1;
        if (x->dist < y->dist) return 1;
        return 0;
    }
    if (x->dist < y->dist) return -1;   /* smaller distance = nearer */
    if (x->dist > y->dist) return 1;
    return 0;
}

/* The same snapshot-aware filter protects index scans and filtered SQL searches. */
static void
cuvs_apply_tombstones_filtered(Oid index_oid,
                               uint64_t *tids_out, float *dists_out,
                               int *n_results);

static void
cuvs_apply_tombstones(CuvsScanState *ss, Oid index_oid)
{
    cuvs_apply_tombstones_filtered(index_oid, ss->tids, ss->distances, &ss->n_results);
}

/* Merge the .delta pending-insert vectors into the base result set already in
 * *ss (tids/distances/n_results), keeping the nearest k overall. No delta ->
 * leaves the base set untouched. A delta that is corrupt / generation-mismatched
 * / oversized at scan time (a plan->execute race vs the cost gate) ERRORs so the
 * next query replans to CPU — never silently drop the pending rows. */
static void
cuvs_merge_delta(CuvsScanState *ss, Oid index_oid, const float *query,
                 int dim, int k, uint32_t metric)
{
    char            path[MAXPGPATH];
    int             fd;
    CuvsDeltaHeader hdr;
    off_t           fsize;
    size_t          rec_bytes = cuvs_delta_record_bytes((uint32_t) dim);
    uint32_t        base_crc;
    CuvsCand       *cands;
    char           *recbuf;
    int             n_base, n_total, out;

    cuvs_delta_path(index_oid, path, sizeof(path));
    fd = OpenTransientFile(path, O_RDONLY | PG_BINARY);
    if (fd < 0)
        return;     /* no delta -> base-only (matches the plan gate) */

    /* ADR-077: shared lock so a concurrent writer's LOCK_EX (cuvs_delta_append,
     * body-then-header ordering) completes before we read fsize/header. Without
     * it a torn append is observed as fsize > hdr.n_rows and errors "delta
     * sidecar unusable mid-scan". flock releases when fd is closed on every exit
     * path below (no explicit LOCK_UN needed). */
    while (flock(fd, LOCK_SH) != 0 && errno == EINTR)
        ;

    fsize = lseek(fd, 0, SEEK_END);
    if (cuvs_pread_all(fd, 0, &hdr, sizeof(hdr)) != 0
        || hdr.magic != CUVS_DELTA_MAGIC || hdr.version != CUVS_DELTA_VERSION
        || hdr.dim != (uint32_t) dim
        || fsize < 0
        || cuvs_delta_validate(&hdr, (int64_t) fsize - (int64_t) sizeof(hdr)) != 0
        || hdr.n_rows > (int64_t) cuvs_max_delta_rows
        || !cuvs_read_tids_crc(index_oid, &base_crc)
        || base_crc != hdr.base_tids_crc32)
    {
        CloseTransientFile(fd);
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_cuvs: delta sidecar unusable mid-scan; "
                        "retry will replan to CPU")));
    }
    if (hdr.n_rows == 0)
    {
        CloseTransientFile(fd);
        return;     /* empty delta -> base only */
    }

    n_base  = ss->n_results;
    n_total = n_base + (int) hdr.n_rows;
    cands   = (CuvsCand *) palloc((Size) n_total * sizeof(CuvsCand));

    for (int i = 0; i < n_base; i++)
    {
        cands[i].tid  = ss->tids[i];
        cands[i].dist = ss->distances[i];
    }

    recbuf = (char *) palloc(rec_bytes);
    for (int64_t i = 0; i < hdr.n_rows; i++)
    {
        off_t    off = (off_t) sizeof(hdr) + (off_t) i * (off_t) rec_bytes;
        uint64_t tid;

        if (cuvs_pread_all(fd, off, recbuf, rec_bytes) != 0)
        {
            CloseTransientFile(fd);
            ereport(ERROR,
                    (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                     errmsg("pg_cuvs: delta record read failed mid-scan; "
                            "retry will replan to CPU")));
        }
        memcpy(&tid, recbuf, sizeof(tid));
        cands[n_base + i].tid  = tid;
        cands[n_base + i].dist = cuvs_cpu_distance(metric, query,
                                                   (const float *) (recbuf + sizeof(tid)),
                                                   dim);
    }
    pfree(recbuf);
    CloseTransientFile(fd);

    qsort_arg(cands, (size_t) n_total, sizeof(CuvsCand), cuvs_cand_cmp, &metric);

    /* A row can be both in the graph and in .delta (its EXTEND was applied but not acknowledged):
     * keep the best-ranked copy so the scan does not return the heap tuple twice. */
    {
        int *keep = (int *) palloc((Size) (k > 0 ? k : 1) * sizeof(int));

        out = cuvs_first_unique_tids(cands, sizeof(CuvsCand), offsetof(CuvsCand, tid), n_total, k, keep);
        for (int i = 0; i < out; i++)
        {
            ss->tids[i]      = cands[keep[i]].tid;
            ss->distances[i] = cands[keep[i]].dist;
        }
        pfree(keep);
    }
    ss->n_results = out;
    pfree(cands);
}

/* Binary search: return true if enc_tid is in sorted filter_arr[0..n_filter). */
static bool
cuvs_tid_in_filter(uint64_t enc_tid, const uint64_t *filter_arr, uint32_t n_filter)
{
    uint32_t lo = 0, hi = n_filter;
    while (lo < hi)
    {
        uint32_t mid = lo + (hi - lo) / 2;
        if (filter_arr[mid] == enc_tid) return true;
        if (filter_arr[mid] <  enc_tid) lo = mid + 1;
        else                            hi = mid;
    }
    return false;
}

/* Filtered variant of cuvs_merge_delta: only delta rows whose TID is in
 * filter_arr (sorted, length n_filter) are merged. Operates directly on
 * caller-supplied tids_out/dists_out/*n_results arrays (no CuvsScanState). */
static bool
cuvs_merge_delta_filtered_soft(Oid index_oid, const float *query,
                               int dim, int k, uint32_t metric,
                               const uint64_t *filter_arr, uint32_t n_filter,
                               uint64_t *tids_out, float *dists_out, int *n_results,
                               bool soft)
{
    char            path[MAXPGPATH];
    int             fd;
    CuvsDeltaHeader hdr;
    off_t           fsize;
    size_t          rec_bytes = cuvs_delta_record_bytes((uint32_t) dim);
    uint32_t        base_crc;
    CuvsCand       *cands;
    char           *recbuf;
    int             n_base, n_cands, out;

    cuvs_delta_path(index_oid, path, sizeof(path));
    fd = OpenTransientFile(path, O_RDONLY | PG_BINARY);
    if (fd < 0)
        return true;

    /* ADR-077: shared lock (see cuvs_merge_delta) — wait out a concurrent
     * writer's LOCK_EX so we never read a torn append. Released on fd close. */
    while (flock(fd, LOCK_SH) != 0 && errno == EINTR)
        ;

    fsize = lseek(fd, 0, SEEK_END);
    if (cuvs_pread_all(fd, 0, &hdr, sizeof(hdr)) != 0
        || hdr.magic != CUVS_DELTA_MAGIC || hdr.version != CUVS_DELTA_VERSION
        || hdr.dim != (uint32_t) dim
        || fsize < 0
        || cuvs_delta_validate(&hdr, (int64_t) fsize - (int64_t) sizeof(hdr)) != 0
        || hdr.n_rows > (int64_t) cuvs_max_delta_rows
        || !cuvs_read_tids_crc(index_oid, &base_crc)
        || base_crc != hdr.base_tids_crc32)
    {
        CloseTransientFile(fd);
        if (soft)
            return false;
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_cuvs: delta sidecar unusable mid-scan; "
                        "retry will replan to CPU")));
    }
    if (hdr.n_rows == 0)
    {
        CloseTransientFile(fd);
        return true;
    }

    n_base  = *n_results;
    n_cands = n_base;
    cands   = (CuvsCand *) palloc((Size)(n_base + (int) hdr.n_rows) * sizeof(CuvsCand));

    for (int i = 0; i < n_base; i++)
    {
        cands[i].tid  = tids_out[i];
        cands[i].dist = dists_out[i];
    }

    recbuf = (char *) palloc(rec_bytes);
    for (int64_t i = 0; i < hdr.n_rows; i++)
    {
        off_t    off = (off_t) sizeof(hdr) + (off_t) i * (off_t) rec_bytes;
        uint64_t tid;

        if (cuvs_pread_all(fd, off, recbuf, rec_bytes) != 0)
        {
            CloseTransientFile(fd);
            pfree(recbuf);
            pfree(cands);
            if (soft)
                return false;
            ereport(ERROR,
                    (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                     errmsg("pg_cuvs: delta record read failed mid-scan; "
                            "retry will replan to CPU")));
        }
        memcpy(&tid, recbuf, sizeof(tid));
        /* Skip delta rows not in the caller's filter set. */
        if (n_filter > 0 && !cuvs_tid_in_filter(tid, filter_arr, n_filter))
            continue;
        cands[n_cands].tid  = tid;
        cands[n_cands].dist = cuvs_cpu_distance(metric, query,
                                                (const float *) (recbuf + sizeof(tid)),
                                                dim);
        n_cands++;
    }
    pfree(recbuf);
    CloseTransientFile(fd);

    qsort_arg(cands, (size_t) n_cands, sizeof(CuvsCand), cuvs_cand_cmp, &metric);

    {
        int *keep = (int *) palloc((Size) (k > 0 ? k : 1) * sizeof(int));   /* one copy per TID, as above */

        out = cuvs_first_unique_tids(cands, sizeof(CuvsCand), offsetof(CuvsCand, tid), n_cands, k, keep);
        for (int i = 0; i < out; i++)
        {
            tids_out[i]  = cands[keep[i]].tid;
            dists_out[i] = cands[keep[i]].dist;
        }
        pfree(keep);
    }
    *n_results = out;
    pfree(cands);
    return true;
}

static void
cuvs_merge_delta_filtered(Oid index_oid, const float *query,
                          int dim, int k, uint32_t metric,
                          const uint64_t *filter_arr, uint32_t n_filter,
                          uint64_t *tids_out, float *dists_out, int *n_results)
{
    (void) cuvs_merge_delta_filtered_soft(index_oid, query, dim, k, metric, filter_arr, n_filter,
                                          tids_out, dists_out, n_results, false);
}

/* Filter tombstoned TIDs visible to this snapshot. A base save can supersede the
 * tombstone between planning and execution, so recheck its generation here. */
static void
cuvs_apply_tombstones_filtered(Oid index_oid,
                               uint64_t *tids_out, float *dists_out,
                               int *n_results)
{
    char                 path[MAXPGPATH];
    int                  fd;
    CuvsTombstoneHeader  hdr;
    off_t                fsize;
    uint32_t             base_crc;
    bool                 absorbed;
    bool                 have_base;
    CuvsTombstoneRecord *recs;
    int                  out = 0;

    cuvs_tombstone_path(index_oid, path, sizeof(path));
    fd = OpenTransientFile(path, O_RDONLY | PG_BINARY);
    if (fd < 0)
        return;

    fsize = lseek(fd, 0, SEEK_END);
    if (fsize < (off_t) sizeof(hdr)
        || cuvs_pread_all(fd, 0, &hdr, sizeof(hdr)) != 0
        || hdr.magic != CUVS_TOMBSTONE_MAGIC
        || hdr.version != CUVS_TOMBSTONE_VERSION
        || cuvs_tombstone_validate(&hdr, (int64_t) fsize - (int64_t) sizeof(hdr)) != 0
        || hdr.n_entries == 0)
    {
        CloseTransientFile(fd);
        return;
    }

    have_base = cuvs_read_tids_crc(index_oid, &base_crc);

    absorbed = have_base && cuvs_tombstone_left_behind(index_oid, base_crc);
    if (!have_base || (!absorbed && base_crc != hdr.base_tids_crc32))
    {
        CloseTransientFile(fd);
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_cuvs: tombstone generation changed during search"),
                 errhint("Replan the query, compact the index, or REINDEX it.")));
    }
    if (absorbed)
    {
        CloseTransientFile(fd);
        return;
    }

    {
        size_t recs_bytes = (size_t) hdr.n_entries * sizeof(CuvsTombstoneRecord);
        Snapshot snap = GetActiveSnapshot();

        recs = (CuvsTombstoneRecord *) palloc(recs_bytes);
        if (cuvs_pread_all(fd, (off_t) sizeof(hdr), recs, recs_bytes) != 0)
        {
            CloseTransientFile(fd);
            pfree(recs);
            return;
        }
        CloseTransientFile(fd);

        for (int i = 0; i < *n_results; i++)
        {
            bool dead = false;
            for (int64_t t = 0; t < hdr.n_entries; t++)
            {
                if (recs[t].tid == tids_out[i])
                {
                    TransactionId xid = (TransactionId) recs[t].delete_xid;
                    if (TransactionIdDidCommit(xid)
                        && !XidInMVCCSnapshot(xid, snap))
                    {
                        dead = true;
                        break;
                    }
                }
            }
            if (!dead)
            {
                tids_out[out]  = tids_out[i];
                dists_out[out] = dists_out[i];
                out++;
            }
        }
        *n_results = out;
        pfree(recs);
    }
}

static inline double
cuvs_sql_distance(uint32_t metric, double raw_dist)
{
    if (metric == CUVS_METRIC_L2)
        return sqrt(Max(raw_dist, 0.0));
    if (metric == CUVS_METRIC_IP)
        return -raw_dist;
    return raw_dist;
}

static void
cuvs_scan_clear_continuation(CuvsScanState *ss)
{
    if (ss->cont_seen_roots)
    {
        pfree(ss->cont_seen_roots);
        ss->cont_seen_roots = NULL;
    }
    ss->cont_n_seen = 0;
    ss->cont_active = false;
    ss->cont_done = false;
    ss->cont_has_last_dist = false;
    ss->cont_last_dist = 0.0;
    ss->short_fill_managed = false;
}

/* Collect canonical HOT root TIDs for every candidate already handed to the
 * executor before exact continuation begins. Sorting raw TIDs by (block, offset)
 * first pins each heap page at most once. */
static void
cuvs_collect_emitted_roots(IndexScanDesc scan, CuvsScanState *ss, bool is_page)
{
    Relation    heap = scan->heapRelation;
    BlockNumber nblocks = RelationGetNumberOfBlocks(heap);
    BlockNumber cached_blk = InvalidBlockNumber;
    OffsetNumber root_offsets[MaxHeapTuplesPerPage];
    int         n_raw = ss->cur;
    uint64_t   *raw;
    int         n_valid = 0;
    int         n_roots = 0;

    if (n_raw <= 0)
        return;

    raw = palloc((size_t) n_raw * sizeof(uint64_t));
    for (int i = 0; i < n_raw; i++)
    {
        ItemPointerData tid;
        uint32          b;
        uint16          o;

        CHECK_FOR_INTERRUPTS();
#ifdef CUVS_PAGE_FORMAT
        if (is_page)
        {
            CuvsResult *cand = &ss->page_results[i];

            if (ss->page_heap_tids)
            {
                cuvs_tid_decode(cand->tid, &b, &o);
                ItemPointerSet(&tid, b, o);
            }
            else
            {
                CuvsCagraSlotResult st = cuvs_cagra_slot_tid(
                    scan->indexRelation, ss->page_meta, ss->page_blocks,
                    cand->tid, &tid);
                if (st != CUVS_CAGRA_SLOT_LIVE)
                    continue;
            }
        }
        else
#endif
        {
            (void) is_page;
            if (!ss->tids || (ss->tids[i] >> 48))
                continue;
            cuvs_tid_decode(ss->tids[i], &b, &o);
            ItemPointerSet(&tid, b, o);
        }

        if (ItemPointerGetBlockNumber(&tid) >= nblocks ||
            !OffsetNumberIsValid(ItemPointerGetOffsetNumber(&tid)) ||
            ItemPointerGetOffsetNumber(&tid) > MaxHeapTuplesPerPage)
            continue;
        raw[n_valid++] = cuvs_tid_encode(ItemPointerGetBlockNumber(&tid),
                                         ItemPointerGetOffsetNumber(&tid));
    }

    if (n_valid == 0)
    {
        pfree(raw);
        return;
    }
    if (n_valid > 1)
        qsort(raw, (size_t) n_valid, sizeof(uint64_t), page_tid_cmp);

    for (int i = 0; i < n_valid; i++)
    {
        uint32       b;
        uint16       o;
        BlockNumber  blk;
        OffsetNumber off;
        OffsetNumber root_off;

        CHECK_FOR_INTERRUPTS();
        cuvs_tid_decode(raw[i], &b, &o);
        blk = (BlockNumber) b;
        off = (OffsetNumber) o;
        if (blk != cached_blk)
        {
            Buffer buf = ReadBuffer(heap, blk);

            LockBuffer(buf, BUFFER_LOCK_SHARE);
            memset(root_offsets, 0, sizeof(root_offsets));
            heap_get_root_tuples(BufferGetPage(buf), root_offsets);
            UnlockReleaseBuffer(buf);
            cached_blk = blk;
        }
        /* For LP_REDIRECT (pruned HOT root), heap_get_root_tuples maps the
         * live child offset to the root offset and leaves root_offsets[root-1]
         * invalid, so keeping `off` preserves the exact canonical root TID. */
        root_off = root_offsets[off - 1];
        if (OffsetNumberIsValid(root_off))
            raw[n_roots++] = cuvs_tid_encode(blk, root_off);
        else
            raw[n_roots++] = cuvs_tid_encode(blk, off);
    }

    if (n_roots > 1)
    {
        int out = 1;

        qsort(raw, (size_t) n_roots, sizeof(uint64_t), page_tid_cmp);
        for (int i = 1; i < n_roots; i++)
            if (raw[i] != raw[out - 1])
                raw[out++] = raw[i];
        n_roots = out;
    }

    ss->cont_seen_roots = raw;
    ss->cont_n_seen = n_roots;
}

/* WBS 1.3.22 runtime continuation: when the executor pulls past the GPU
 * shortlist, rank the remaining visible rows and skip emitted HOT root TIDs.
 * The executor has already received the prefix, so SQL distances can decrease
 * at the boundary. Scans that stop inside the shortlist skip this heap work. */
static bool
cuvs_scan_exact_continue_next(IndexScanDesc scan, CuvsScanState *ss,
                              bool is_page, bool capped_at_k)
{
    if (ss->cont_done || ss->short_fill_managed)
        return false;

    if (!ss->cont_active)
    {
        Relation heap = scan->heapRelation;
        Relation index = scan->indexRelation;
        bool     has_rls;
        bool     has_expr;
        bool     has_pred;
        bool     eligible;

        if (!heap || !scan->xs_snapshot || !IsMVCCSnapshot(scan->xs_snapshot) ||
            RelationGetForm(heap)->relam != HEAP_TABLE_AM_OID ||
            scan->numberOfKeys != 0 || scan->numberOfOrderBys != 1 ||
            !scan->orderByData || (scan->orderByData[0].sk_flags & SK_ISNULL))
        {
            ss->cont_done = true;
            return false;
        }

        has_rls = RelationGetForm(heap)->relrowsecurity;
        has_expr = RelationGetIndexExpressions(index) != NIL;
        has_pred = RelationGetIndexPredicate(index) != NIL;

        if (has_rls)
            eligible = !has_expr && !has_pred;
        else
            eligible = (!has_expr || GetUserId() == heap->rd_rel->relowner) &&
                       (!has_pred || cuvs_hnsw_exact_predicate_builtin(index));

        if (!eligible)
        {
            ss->cont_done = true;
            if (capped_at_k)
                ereport(ERROR,
                        (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                         errmsg("pg_cuvs: index \"%s\" cannot continue past cuvs.k (%d) rows",
                                RelationGetRelationName(index), cuvs_k),
                         errdetail("Exact continuation cannot evaluate user index expressions or non-builtin predicates under this security context."),
                         errhint("Raise cuvs.k or run the query with Seq Scan (enable_seqscan = on).")));
            return false;
        }

        cuvs_collect_emitted_roots(scan, ss, is_page);
        ss->exact = has_rls ? cuvs_hnsw_exact_begin_cover(scan)
                            : cuvs_hnsw_exact_begin(scan);
        ss->cont_active = true;
    }

    for (;;)
    {
        ItemPointerData root;
        Datum           dist_datum;
        bool            dist_null;
        uint64_t        key;

        if (!cuvs_hnsw_exact_next(ss->exact, &root, &dist_datum, &dist_null))
        {
            ss->cont_done = true;
            return false;
        }
        key = cuvs_tid_encode(ItemPointerGetBlockNumber(&root),
                              ItemPointerGetOffsetNumber(&root));
        if (ss->cont_n_seen > 0 &&
            bsearch(&key, ss->cont_seen_roots, (size_t) ss->cont_n_seen,
                    sizeof(uint64_t), page_tid_cmp) != NULL)
            continue;

        scan->xs_heaptid = root;
        scan->xs_recheck = false;
        scan->xs_recheckorderby = false;
        if (scan->numberOfOrderBys > 0 && scan->xs_orderbyvals != NULL)
        {
            scan->xs_orderbynulls[0] = dist_null;
            if (dist_null)
                scan->xs_orderbyvals[0] = (Datum) 0;
            else
            {
                double d = DatumGetFloat8(dist_datum);

                if (ss->cont_has_last_dist && !isnan(d) && d < ss->cont_last_dist)
                    d = ss->cont_last_dist;
                if (!isnan(d))
                {
                    ss->cont_last_dist = d;
                    ss->cont_has_last_dist = true;
                }
                scan->xs_orderbyvals[0] = Float8GetDatum(d);
            }
            for (int i = 1; i < scan->numberOfOrderBys; i++)
                scan->xs_orderbynulls[i] = true;
        }
        return true;
    }
}

/* Count one index search for pg_stat_*_indexes and PG 18+ EXPLAIN ANALYZE
 * (matching pgvector hnswscan.c and core AMs such as nbtree).
 *
 * Scope: counted across index AM scans (cagra page/legacy, ivfpq, flat, and
 * pg_cuvs_hnsw delegated/merge/exact/early-fallback paths) plus index-backed
 * CustomScans (CuvsFilteredScan including zero-row filters, CuvsSearchMore
 * non-fallback). Intentionally NOT counted:
 *   - pg_cuvs_batch_search() and cuvs_filtered_knn() SRFs (explicit SQL
 *     function calls, not planner IndexScan nodes).
 *   - CuvsTransientBF (no-index table CustomScan; no index relation exists). */
static inline void
cuvs_count_index_scan(IndexScanDesc scan)
{
    pgstat_count_index_scan(scan->indexRelation);
#if PG_VERSION_NUM >= 180000
    if (scan->instrument)
        scan->instrument->nsearches++;
#endif
}

static IndexScanDesc
cuvs_beginscan(Relation rel, int nkeys, int norderbys)
{
    IndexScanDesc scan = RelationGetIndexScan(rel, nkeys, norderbys);
    CuvsScanState *ss  = palloc0(sizeof(CuvsScanState));
    scan->opaque = ss;
    ss->page_format = cuvs_cagra_relation_cache(rel)->page_format;

    /* RelationGetIndexScan does NOT allocate xs_orderbyvals/xs_orderbynulls;
     * an amcanorderbyop AM must allocate them itself (as pgvector does). The
     * executor's ORDER BY reorder path reads these arrays, so leaving them
     * uninitialized makes it dereference garbage -- a non-deterministic
     * segfault (it may survive one scan and crash the next). */
    if (scan->numberOfOrderBys > 0)
    {
        scan->xs_orderbyvals  = palloc0(sizeof(Datum) * scan->numberOfOrderBys);
        scan->xs_orderbynulls = palloc0(sizeof(bool) * scan->numberOfOrderBys);
    }
    return scan;
}

static void
cuvs_rescan(IndexScanDesc scan, ScanKey keys, int nkeys,
            ScanKey orderbys, int norderbys)
{
    CuvsScanState *ss = (CuvsScanState *)scan->opaque;
    cuvs_hnsw_exact_end(ss->exact);
    ss->exact = NULL;
    cuvs_scan_clear_continuation(ss);
#ifdef CUVS_PAGE_FORMAT
    if (ss->page_meta) { pfree(ss->page_meta); ss->page_meta = NULL; }
    if (ss->page_results) { pfree(ss->page_results); ss->page_results = NULL; }
    ss->page_heap_tids = false;
    ss->page_returned = 0;
#endif
    ss->searched  = false;
    ss->cur       = 0;
    ss->n_results = 0;

    if (ss->tids)      { pfree(ss->tids);      ss->tids      = NULL; }
    if (ss->distances) { pfree(ss->distances);  ss->distances = NULL; }
    if (ss->sql_dists) { pfree(ss->sql_dists);  ss->sql_dists = NULL; }
    ss->ivfpq_flags    = 0;
    ss->ivfpq_dim      = 0;
    ss->sql_sorted_end = 0;
    ss->ivfpq_has_expr = false;
    ss->ivfpq_skip_reason = 0;

    /* Clear the ORDER BY output arrays so a rescan (cursor MOVE/re-FETCH)
     * never reads distances left over from the previous scan. gettuple
     * re-seeds [0] before any read, but resetting here keeps the invariant
     * explicit. */
    if (scan->numberOfOrderBys > 0 && scan->xs_orderbyvals != NULL)
    {
        memset(scan->xs_orderbyvals, 0, sizeof(Datum) * scan->numberOfOrderBys);
        memset(scan->xs_orderbynulls, 0, sizeof(bool) * scan->numberOfOrderBys);
    }

    if (keys && scan->numberOfKeys > 0)
        memmove(scan->keyData, keys, scan->numberOfKeys * sizeof(ScanKeyData));
    if (orderbys && scan->numberOfOrderBys > 0)
        memmove(scan->orderByData, orderbys,
                scan->numberOfOrderBys * sizeof(ScanKeyData));
}

/* ----------------------------------------------------------------
 * gettuple — called repeatedly to iterate search results
 *
 * On the first call: extract query vector from orderByData, run IPC
 * search, store result set. Subsequent calls iterate stored results.
 *
 * DUP-SIBLING(gettuple): flat_gettuple is a duplicate (ADR-073). Change both
 * together; see the duplicate-pair inventory in ADR-073.
 * ---------------------------------------------------------------- */
/* GRAPH_DEGREE: the index was built (by an earlier version, which did not refuse it) with a graph wider than the CAGRA
 * search it was asked for can use (cuvs_cagra_degree_searchable). Not a GPU failure: a REINDEX at a smaller
 * graph_degree fixes it, and brute force does not read the graph. */
static void
cuvs_report_graph_degree(Oid index_oid)
{
    /* schema-qualified: the hint's ALTER and REINDEX must not reach a same-named index on search_path (review R1 L1) */
    const char *name = get_rel_name(index_oid);
    const char *nsp  = name ? get_namespace_name(get_rel_namespace(index_oid)) : NULL;
    const char *q    = name ? quote_qualified_identifier(nsp, name) : "<index>";
    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             errmsg("pg_cuvs: index %s was built with a graph_degree above %d, which this CAGRA search cannot use",
                    q, CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE),
             errdetail("A CAGRA search of fewer queries than twice the GPU's SMs (an index scan is one; a sharded index "
                       "searches each query on its own), or with an itopk above 512 (cuvs.itopk_size, raised to k), "
                       "keeps 32 + graph_degree candidates in a buffer of 256."),
             errhint("ALTER INDEX %s SET (graph_degree = %d) and REINDEX INDEX %s. Until then "
                     "cuvs.search_mode = 'brute_force' answers it.", q, CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE, q)));
}

/* A STALE reply is not end-of-scan: callers must never accept empty success. */
static void
cuvs_report_stale(Oid index_oid)
{
    const char *name = get_rel_name(index_oid);
    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             errmsg("pg_cuvs: index %s is stale", name ? quote_identifier(name) : "<unknown>"),
             errhint("REINDEX INDEX %s to restore GPU search. After rolling back the failed transaction, retry the query with a fresh CPU plan.",
                     name ? quote_identifier(name) : "<index>")));
}

/* #150: a parameterized NULL query vector reaches the scan. Fail instead of
 * returning a silent zero-row or arbitrary-order answer. */
static void
cuvs_reject_null_query(IndexScanDesc scan)
{
    if (scan->numberOfOrderBys > 0 && scan->orderByData &&
        (scan->orderByData[0].sk_flags & SK_ISNULL))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("cagra index scan does not support a NULL query vector"),
                 errhint("Bind a non-NULL vector, or guard the query with "
                         "IS NOT NULL. See issue #150.")));
}

#ifdef CUVS_PAGE_FORMAT
#ifdef CUVS_TEST_HOOKS
static struct
{
    Oid index_oid;
    uint64 scan_starts;
    uint64 exact_entries;
    uint64 overlay_retries;
    uint64 overlay_revalidation_failures;
    uint64 capacity_entries;
    bool capacity;
    bool valid;
    CuvsPageSearchRequest request;
    uint64 boot_id;
    uint64 daemon_id;
    uint64 covered;
    uint64 wire;
    uint64 local;
    int windows;
    int first_resident_candidates;
    int first_resident_visible;
    bool exhausted;
    bool base_filtered;
    int cursor_status;
} page_resident_proof;

PG_FUNCTION_INFO_V1(pg_cuvs_test_page_exact_stats);

Datum
pg_cuvs_test_page_exact_stats(PG_FUNCTION_ARGS)
{
    Oid oid = PG_GETARG_OID(0);
    bool reset = PG_GETARG_BOOL(1);
    const CuvsPageSearchRequest *request = &page_resident_proof.request;
    StringInfoData json;

    if (!superuser())
        ereport(ERROR, (errmsg("page search test diagnostics require a superuser")));
    if (reset || page_resident_proof.index_oid != oid)
    {
        memset(&page_resident_proof, 0, sizeof(page_resident_proof));
        page_resident_proof.index_oid = oid;
    }
    initStringInfo(&json);
    appendStringInfo(&json, "{\"scan_starts\":" UINT64_FORMAT ",\"exact_entries\":" UINT64_FORMAT
                     ",\"reasons\":{\"page_overlay_capacity\":" UINT64_FORMAT "},"
                     "\"overlay_retries\":" UINT64_FORMAT ",\"overlay_revalidation_failures\":" UINT64_FORMAT ","
                     "\"cursor_status\":%d,\"candidate_windows\":%d,\"last_page_search\":",
                     page_resident_proof.scan_starts, page_resident_proof.exact_entries,
                     page_resident_proof.capacity_entries, page_resident_proof.overlay_retries,
                     page_resident_proof.overlay_revalidation_failures, page_resident_proof.cursor_status,
                     page_resident_proof.windows);
    if (page_resident_proof.valid)
        appendStringInfo(&json,
                         "{\"scan_start\":" UINT64_FORMAT ",\"index_nonce\":" UINT64_FORMAT
                         ",\"base_nonce\":" UINT64_FORMAT ",\"graph_nonce\":" UINT64_FORMAT
                         ",\"postmaster_boot_id\":" UINT64_FORMAT ",\"daemon_id\":" UINT64_FORMAT
                         ",\"folded\":" UINT64_FORMAT ",\"tail\":" UINT64_FORMAT
                         ",\"covered_upto\":" UINT64_FORMAT ",\"resident_positions\":" UINT64_FORMAT
                         ",\"wire_positions\":" UINT64_FORMAT ",\"local_positions\":" UINT64_FORMAT
                         ",\"candidate_windows\":%d,\"first_resident_candidates\":%d"
                         ",\"first_resident_visible\":%d,\"candidates_exhausted\":%s"
                         ",\"base_visibility_filter\":%s}",
                         page_resident_proof.scan_starts, request->index_nonce, request->base_nonce,
                         request->graph_nonce, page_resident_proof.boot_id, page_resident_proof.daemon_id,
                         request->folded, request->tail, page_resident_proof.covered,
                         page_resident_proof.covered - request->folded,
                         page_resident_proof.wire, page_resident_proof.local,
                         page_resident_proof.windows, page_resident_proof.first_resident_candidates,
                         page_resident_proof.first_resident_visible,
                         page_resident_proof.exhausted ? "true" : "false",
                         page_resident_proof.base_filtered ? "true" : "false");
    else
        appendStringInfoString(&json, "null");
    appendStringInfoChar(&json, '}');
    PG_RETURN_DATUM(DirectFunctionCall1(jsonb_in, CStringGetDatum(json.data)));
}

PG_FUNCTION_INFO_V1(pg_cuvs_test_page_sql_chunks);

Datum
pg_cuvs_test_page_sql_chunks(PG_FUNCTION_ARGS)
{
    StringInfoData buf;

    if (!superuser())
        ereport(ERROR, (errmsg("page search test diagnostics require a superuser")));
    initStringInfo(&buf);
    for (int i = 0; i < page_sql_batch_proof.nchunks; ++i)
    {
        if (i > 0)
            appendStringInfoChar(&buf, ',');
        appendStringInfo(&buf, "%d", page_sql_batch_proof.sizes[i]);
    }
    PG_RETURN_TEXT_P(cstring_to_text_with_len(buf.data, buf.len));
}
#endif

static bool
page_search_request_reason(Relation index, Relation heap, Snapshot snapshot, int dim,
                           bool resident, CuvsCagraMeta *meta, BlockNumber *blocks,
                           CuvsPageSearchRequest *request, int *fb_reason)
{
    if (!enable_cuvs)
    {
        if (fb_reason) *fb_reason = CUVS_FB_DISABLED;
        return false;
    }
    if (!cuvs_page_preloaded)
    {
        if (fb_reason) *fb_reason = CUVS_FB_PAGE_SQL_EXACT;
        return false;
    }
    if (RecoveryInProgress() || !snapshot || !IsMVCCSnapshot(snapshot))
    {
        if (fb_reason) *fb_reason = CUVS_FB_PAGE_SNAPSHOT;
        return false;
    }
    *blocks = RelationGetNumberOfBlocks(index);
    if (!cuvs_cagra_read_meta(index, meta))
    {
        if (fb_reason) *fb_reason = CUVS_FB_PAGE_SQL_EXACT;
        return false;
    }
#ifdef CUVS_CAGRA_FOLD_ENABLED
    /* The physical transition can be newer than this query's MVCC snapshot.
     * Avoid ranking its newly folded rows for a snapshot that predates it. */
    if (!resident && meta->last_fold_xid &&
        XidInMVCCSnapshot((TransactionId) meta->last_fold_xid, snapshot))
    {
        if (fb_reason) *fb_reason = CUVS_FB_PAGE_SNAPSHOT;
        return false;
    }
#endif
    cuvs_cagra_check_query_vector_dim(meta->dim, dim);
    if (!meta->graph_nonce)
    {
        if (fb_reason) *fb_reason = CUVS_FB_NO_ARTIFACT;
        return false;
    }
    if (!cuvs_cagra_read_tail(index, meta, *blocks, &request->tail) ||
        request->tail < meta->folded)
    {
        if (fb_reason) *fb_reason = CUVS_FB_PAGE_SQL_EXACT;
        return false;
    }

    request->length = sizeof(*request);
    request->system_identifier = GetSystemIdentifier();
    request->index_nonce = meta->index_nonce;
    request->base_nonce = meta->base_nonce;
    request->graph_nonce = meta->graph_nonce;
    request->n_slots = meta->n_slots;
    request->folded = meta->folded;
    request->dead_slots = meta->dead_slots;
    if (resident && !cuvs_cagra_history_select(index, heap, snapshot, meta, request))
    {
        if (fb_reason) *fb_reason = CUVS_FB_PAGE_SNAPSHOT;
        return false;
    }
    return true;
}

static bool
page_search_request(Relation index, Relation heap, Snapshot snapshot, int dim, bool resident,
                    CuvsCagraMeta *meta, BlockNumber *blocks, CuvsPageSearchRequest *request)
{
    return page_search_request_reason(index, heap, snapshot, dim, resident,
                                      meta, blocks, request, NULL);
}

static uint64 *
page_filter_roots(Relation heap, const uint64 *visible, int count, int *nroots)
{
    OffsetNumber roots[MaxHeapTuplesPerPage];
    BlockNumber previous = InvalidBlockNumber;
    BlockNumber nblocks = RelationGetNumberOfBlocks(heap);
    uint64 *out = palloc((size_t) count * sizeof(*out));

    *nroots = 0;
    for (int i = 0; i < count; ++i)
    {
        uint32 block;
        uint16 offset;

        CHECK_FOR_INTERRUPTS();
        cuvs_tid_decode(visible[i], &block, &offset);
        if (block >= nblocks || !OffsetNumberIsValid(offset) || offset > MaxHeapTuplesPerPage)
            continue;
        if (block != previous)
        {
            Buffer buf = ReadBuffer(heap, block);

            LockBuffer(buf, BUFFER_LOCK_SHARE);
            memset(roots, 0, sizeof(roots));
            heap_get_root_tuples(BufferGetPage(buf), roots);
            UnlockReleaseBuffer(buf);
            previous = block;
        }
        if (OffsetNumberIsValid(roots[offset - 1]))
            out[(*nroots)++] = cuvs_tid_encode(block, roots[offset - 1]);
    }
    qsort(out, *nroots, sizeof(*out), page_tid_cmp);
    return out;
}

static bool
page_resolve_filtered(Relation index, Relation heap, Snapshot snapshot,
                      const CuvsCagraMeta *meta, BlockNumber blocks,
                      const CuvsResult *results, int count, int k,
                      const uint64 *visible, int nvisible,
                      uint64 *tids, float *dists, int *emitted)
{
    IndexFetchTableData *fetch = cuvs_pg_table_index_fetch_begin(heap);
    TupleTableSlot *slot = table_slot_create(heap, NULL);
    bool valid = true;

    *emitted = 0;
    for (int i = 0; i < count && *emitted < k; ++i)
    {
        ItemPointerData root;
        CuvsCagraSlotResult quality;
        bool again = false;
        bool dead;
        uint64 tid;

        CHECK_FOR_INTERRUPTS();
        quality = cuvs_cagra_slot_tid(index, meta, blocks, results[i].tid, &root);
        if (quality == CUVS_CAGRA_SLOT_BAD)
        {
            valid = false;
            break;
        }
        if (quality != CUVS_CAGRA_SLOT_LIVE ||
            !table_index_fetch_tuple(fetch, &root, snapshot, slot, &again, &dead))
            continue;
        tid = cuvs_tid_encode(ItemPointerGetBlockNumber(&slot->tts_tid),
                              ItemPointerGetOffsetNumber(&slot->tts_tid));
        if (!bsearch(&tid, visible, nvisible, sizeof(tid), page_tid_cmp))
            continue;
        tids[*emitted] = tid;
        dists[(*emitted)++] = results[i].distance;
    }
    table_index_fetch_end(fetch);
    ExecDropSingleTupleTableSlot(slot);
    return valid;
}

static bool
page_sql_index_visible(Relation index, Snapshot snapshot);

static bool
page_index_is_partial(Relation index)
{
    return !heap_attisnull(index->rd_indextuple, Anum_pg_index_indpred, NULL);
}

/* Add the exact scores of snapshot-visible pending entries. The partial
 * index's own entries supply predicate membership. The query's CTIDs can
 * narrow that membership, without evaluating index code for a SQL caller. */
static bool
page_merge_partial_pending(Relation index, Relation heap, Snapshot snapshot,
                           const CuvsCagraMeta *meta, BlockNumber blocks,
                           uint64 tail, const float *queries, int nq, int k,
                           const uint64 *visible, int nvisible,
                           uint64 *tids, float *dists, int *counts)
{
    uint64 *pending = palloc(CUVS_PAGE_BATCH_MAX * sizeof(*pending));
    bool descending = meta->metric == CUVS_METRIC_IP;
    bool ok = true;
    CuvsCagraMeta current;

    for (uint64 from = meta->folded; ok && from < tail;)
    {
        uint64 end = from + Min(tail - from, (uint64) CUVS_PAGE_BATCH_MAX);
        CuvsPageSupplement supplement = {0};

        ok = cuvs_cagra_filtered_supplement(index, heap, snapshot, meta, blocks,
                                            from, end, &supplement, pending);
        if (!ok)
            break;
        for (uint32 i = 0; i < supplement.vector_rows; ++i)
        {
            uint64 tid = pending[i];
            const float *vector = supplement.vectors + (size_t) i * meta->dim;

            CHECK_FOR_INTERRUPTS();
            if (visible && !bsearch(&tid, visible, nvisible, sizeof(tid), page_tid_cmp))
                continue;
            for (int q = 0; q < nq; ++q)
            {
                uint64 *row_tids = tids + (size_t) q * k;
                float *row_dists = dists + (size_t) q * k;
                float distance = cuvs_cpu_distance(meta->metric, queries + (size_t) q * meta->dim,
                                                   vector, meta->dim);
                int at = counts[q];

                if (!isfinite(distance))
                    continue;
                if (at == k)
                {
                    if (descending ? distance <= row_dists[k - 1] : distance >= row_dists[k - 1])
                        continue;
                    --at;
                }
                while (at > 0 && (descending ? distance > row_dists[at - 1] : distance < row_dists[at - 1]))
                {
                    row_tids[at] = row_tids[at - 1];
                    row_dists[at] = row_dists[at - 1];
                    --at;
                }
                row_tids[at] = tid;
                row_dists[at] = distance;
                counts[q] = Min(counts[q] + 1, k);
            }
        }
        cuvs_cagra_free_supplement(&supplement);
        from = end;
    }
    pfree(pending);

    /* A concurrent fold or rebuild can move the boundary we just used. */
    return ok && cuvs_cagra_read_meta(index, &current) &&
        current.index_nonce == meta->index_nonce && current.base_nonce == meta->base_nonce &&
        current.graph_nonce == meta->graph_nonce && current.folded == meta->folded;
}

static bool
page_search_filtered(Oid oid, Relation heap, Snapshot snapshot, const float *query,
                     int dim, int k, const uint64 *visible, int nvisible, uint32 strategy,
                     uint64 *tids, float *dists, int *nresults, uint32 *latency)
{
    Relation index;
    CuvsCagraMeta meta;
    CuvsPageSearchRequest request = {0};
    BlockNumber blocks;
    uint64 *roots;
    uint32 *excluded;
    uint32 words;
    uint64 tail;
    int nroots, search_k, rc, count;
    bool ok = false;
    bool partial;

    if (check_enable_rls(RelationGetRelid(heap), InvalidOid, true) == RLS_ENABLED ||
        RelationGetForm(heap)->relam != HEAP_TABLE_AM_OID)
        return false;
    index = index_open(oid, AccessShareLock);
    partial = page_index_is_partial(index);
    if (!page_search_request(index, heap, snapshot, dim, false, &meta, &blocks, &request) ||
        (partial && !page_sql_index_visible(index, snapshot)) ||
        (request.tail != request.folded &&
         (!partial || request.tail - request.folded > CUVS_PAGE_OVERLAY_MAX)))
    {
        index_close(index, AccessShareLock);
        return false;
    }

    tail = request.tail;
    request.tail = request.folded;  /* This IPC searches the folded slots. */
    search_k = k + (int) Min(meta.dead_slots, (uint64) k);
    roots = page_filter_roots(heap, visible, nvisible, &nroots);
    words = (meta.n_slots + 31) / 32;
    excluded = palloc((size_t) words * sizeof(*excluded));
    if (cuvs_cagra_slot_filter(index, &meta, blocks, roots, nroots, excluded))
    {
        CuvsResult *results = palloc((size_t) search_k * sizeof(*results));

        rc = cuvs_ipc_search_pages_filtered(cuvs_socket_path, MyDatabaseId, oid, &request, query,
                                            1, dim, search_k, meta.metric, cuvs_itopk_size,
                                            cuvs_search_width, cuvs_cpu_hnsw_fallback, 1,
                                            cuvs_bf_precision, 0, strategy, excluded, words,
                                            results, &count, latency, false);
        if (rc == CUVS_STATUS_CANCELED)
            CHECK_FOR_INTERRUPTS();
        if (rc == CUVS_STATUS_OK)
            ok = page_resolve_filtered(index, heap, snapshot, &meta, blocks, results,
                                       count, k, visible, nvisible, tids, dists, nresults);
        pfree(results);
    }
    if (ok && tail != request.folded)
        ok = page_merge_partial_pending(index, heap, snapshot, &meta, blocks, tail, query,
                                        1, k, visible, nvisible, tids, dists, nresults);
    pfree(excluded);
    pfree(roots);
    index_close(index, AccessShareLock);
    if (!ok)
        *latency = 0;
    return ok;
}

typedef struct PageVisibleTid
{
    uint64 slot;
    uint64 tid;
} PageVisibleTid;

static int
page_heap_probe_cmp(const void *a, const void *b)
{
    const PageVisibleTid *left = *(PageVisibleTid *const *) a;
    const PageVisibleTid *right = *(PageVisibleTid *const *) b;

    return page_tid_cmp(&left->tid, &right->tid);
}

/* Slot order often follows the heap, but can diverge after a fold. Probe in
 * block order while leaving the slot map in place for result emission. */
static void
page_check_visible_tids(Relation heap, Snapshot snapshot, PageVisibleTid *mapping,
                        size_t count, bool ordered)
{
    PageVisibleTid **probes = NULL;
    Buffer buffer = InvalidBuffer;
    BlockNumber previous = InvalidBlockNumber;
    HeapTupleData tuple;

    if (!ordered)
    {
        size_t nprobes = 0;

        probes = palloc(count * sizeof(*probes));
        for (size_t i = 0; i < count; ++i)
            if (mapping[i].tid != 0)
                probes[nprobes++] = &mapping[i];
        qsort(probes, nprobes, sizeof(*probes), page_heap_probe_cmp);
        count = nprobes;
    }
    for (size_t i = 0; i < count; ++i)
    {
        PageVisibleTid *row = probes ? probes[i] : &mapping[i];
        BlockNumber block;
        uint16 offset;
        ItemPointerData tid;

        if (row->tid == 0)
            continue;
        cuvs_tid_decode(row->tid, &block, &offset);
        if (block != previous || !BufferIsValid(buffer))
        {
            if (BufferIsValid(buffer))
                UnlockReleaseBuffer(buffer);
            CHECK_FOR_INTERRUPTS();
            buffer = ReadBuffer(heap, block);
            LockBuffer(buffer, BUFFER_LOCK_SHARE);
            previous = block;
        }
        ItemPointerSet(&tid, block, offset);
        row->tid = heap_hot_search_buffer(&tid, heap, buffer, snapshot, &tuple, NULL, true) ?
            cuvs_tid_encode(block, ItemPointerGetOffsetNumber(&tid)) : 0;
    }
    if (BufferIsValid(buffer))
        UnlockReleaseBuffer(buffer);
    if (probes)
        pfree(probes);
}

static bool
page_resolve_sql_rows(Relation index, Relation heap, Snapshot snapshot,
                      const CuvsCagraMeta *meta, BlockNumber blocks,
                      const CuvsResult *results, int nq, int stride, int k,
                      const uint64 *visible, int nvisible,
                      uint64 *tids, float *dists, int *counts, bool *bad_slot)
{
    size_t count = (size_t) nq * stride;
    PageVisibleTid *mapping = palloc(count * sizeof(*mapping));
    size_t nslots = 0;
    size_t unique = 0;
    BlockNumber previous = 0;
    bool ordered = true;
    bool complete = true;

    if (bad_slot)
        *bad_slot = false;
    for (size_t i = 0; i < count; ++i)
        if (results[i].tid != CUVS_PAGE_SLOT_INVALID)
            mapping[nslots++].slot = results[i].tid;
    qsort(mapping, nslots, sizeof(*mapping), page_tid_cmp);
    for (size_t i = 0; i < nslots; ++i)
    {
        uint64 number = mapping[i].slot;
        ItemPointerData root;
        CuvsCagraSlotResult quality;

        if (unique && number == mapping[unique - 1].slot)
            continue;
        CHECK_FOR_INTERRUPTS();
        quality = cuvs_cagra_slot_tid(index, meta, blocks, number, &root);
        if (quality == CUVS_CAGRA_SLOT_BAD)
        {
            if (bad_slot)
                *bad_slot = true;
            pfree(mapping);
            return false;
        }
        mapping[unique] = (PageVisibleTid) {.slot = number};
        if (quality == CUVS_CAGRA_SLOT_LIVE)
        {
            BlockNumber block = ItemPointerGetBlockNumber(&root);

            ordered = ordered && block >= previous;
            previous = block;
            mapping[unique].tid = cuvs_tid_encode(block, ItemPointerGetOffsetNumber(&root));
        }
        ++unique;
    }
    page_check_visible_tids(heap, snapshot, mapping, unique, ordered);

    memset(tids, 0, (size_t) nq * k * sizeof(*tids));
    for (int q = 0; q < nq; ++q)
    {
        int emitted = 0;

        for (int i = 0; i < stride && emitted < k; ++i)
        {
            const CuvsResult *item = &results[(size_t) q * stride + i];
            const PageVisibleTid *row;
            size_t output = (size_t) q * k + emitted;

            if (item->tid == CUVS_PAGE_SLOT_INVALID || !isfinite(item->distance))
                continue;
            row = bsearch(&item->tid, mapping, unique, sizeof(*mapping), page_tid_cmp);
            Assert(row != NULL);
            if (!row->tid || (visible &&
                !bsearch(&row->tid, visible, nvisible, sizeof(*visible), page_tid_cmp)))
                continue;
            tids[output] = row->tid;
            dists[output] = item->distance;
            ++emitted;
        }
        if (counts)
            counts[q] = emitted;
        complete = complete && emitted == k;
    }
    pfree(mapping);
    return counts != NULL || complete;
}

static bool
page_sql_index_visible(Relation index, Snapshot snapshot)
{
    HeapTuple tuple;
    TransactionId xmin;

    if (!index->rd_index->indisvalid ||
        (index->rd_index->indcheckxmin &&
         !TransactionIdPrecedes(HeapTupleHeaderGetXmin(index->rd_indextuple->t_data),
                                TransactionXmin)))
        return false;

    /* REINDEX can replace the graph behind the same OID. Its new pg_class
     * version tracks the relfilenumber change, even if indcheckxmin is clear.
     * A snapshot older than that version must read the heap to find rows the
     * rebuilt graph could have omitted. The caller holds the index lock. */
    tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(RelationGetRelid(index)));
    if (!HeapTupleIsValid(tuple))
        return false;
    xmin = HeapTupleHeaderGetXmin(tuple->t_data);
    ReleaseSysCache(tuple);
    return !TransactionIdIsNormal(xmin) ||
        (!TransactionIdIsCurrentTransactionId(xmin) && !XidInMVCCSnapshot(xmin, snapshot));
}

static int
page_sql_ipc_fb_reason(int rc)
{
    switch (rc)
    {
        case CUVS_STATUS_UNAVAILABLE:
            return CUVS_FB_DAEMON_DOWN;
        case CUVS_STATUS_NOT_FOUND:
            return CUVS_FB_PAGE_NOT_LOADED;
        case CUVS_STATUS_NO_VECTORS:
            return CUVS_FB_PAGE_NO_BF_VECTORS;
        case CUVS_STATUS_GRAPH_DEGREE:
            return CUVS_FB_GRAPH_DEGREE;
        default:
            return CUVS_FB_PAGE_GPU_ERROR;
    }
}

static bool
page_search_sql(Oid index_oid, Oid heap_oid, const float *queries, int nq, int dim,
                int k, int search_mode, uint64 *visible, int nvisible, uint32 strategy,
                uint64 *tids, float *dists, int *fb_reason)
{
    Relation heap = table_open(heap_oid, AccessShareLock);
    Relation index = index_open(index_oid, AccessShareLock);
    Snapshot snapshot = GetActiveSnapshot();
    CuvsCagraMeta meta = {0};
    CuvsPageSearchRequest request = {0};
    BlockNumber blocks;
    uint64 *roots = NULL;
    uint32 *excluded = NULL;
    uint32 words = 0;
    CuvsResult *results = NULL;
    int *pending_counts = NULL;
    uint64 tail;
    uint32 latency;
    int search_k, count, rc, nchunks, max_chunk;
    int reason = CUVS_FB_NONE;
    bool ok = false;

    if (fb_reason)
        *fb_reason = CUVS_FB_NONE;
#ifdef CUVS_TEST_HOOKS
    page_sql_batch_proof.nchunks = 0;
#endif

    if (nq < 1)
    {
        reason = CUVS_FB_PAGE_SQL_EXACT;
        goto done;
    }
    if (!enable_cuvs)
    {
        reason = CUVS_FB_DISABLED;
        goto done;
    }
    /* Let the executor track the heap predicate for serializable reads,
     * including rows outside the shortlist and future inserts. */
    if (IsolationIsSerializable())
    {
        reason = CUVS_FB_PAGE_SERIALIZABLE;
        goto done;
    }
    if (RelationGetForm(heap)->relam != HEAP_TABLE_AM_OID)
    {
        reason = CUVS_FB_PAGE_NON_HEAP_AM;
        goto done;
    }
    if (check_enable_rls(heap_oid, InvalidOid, true) == RLS_ENABLED)
    {
        reason = CUVS_FB_PAGE_RLS;
        goto done;
    }
    if (!page_search_request_reason(index, heap, snapshot, dim, false,
                                    &meta, &blocks, &request, &reason))
        goto done;
    if (!page_sql_index_visible(index, snapshot))
    {
        reason = CUVS_FB_PAGE_SNAPSHOT;
        goto done;
    }
    if (request.tail != request.folded &&
        (!page_index_is_partial(index) || request.tail - request.folded > CUVS_PAGE_OVERLAY_MAX))
    {
        reason = CUVS_FB_PAGE_PENDING;
        goto done;
    }

    tail = request.tail;
    request.tail = request.folded;
    if (tail != request.folded)
        pending_counts = palloc((size_t) nq * sizeof(*pending_counts));
    if (visible)
    {
        int nroots;

        qsort(visible, nvisible, sizeof(*visible), page_tid_cmp);
        roots = page_filter_roots(heap, visible, nvisible, &nroots);
        words = (meta.n_slots + 31) / 32;
        excluded = palloc((size_t) words * sizeof(*excluded));
        if (!cuvs_cagra_slot_filter(index, &meta, blocks, roots, nroots, excluded))
        {
            reason = CUVS_FB_PAGE_SQL_EXACT;
            goto done;
        }
    }
    search_k = k + (int) Min(meta.dead_slots, (uint64) k);
    /* Split batches above CUVS_PAGE_SEARCH_MAX_QUERIES into balanced GPU IPC
     * chunks so each RPC stays within the wire cap, bounds per-RPC inline UDS
     * reply memory and daemon mutex hold time, and keeps every chunk large
     * enough for wide CAGRA graphs (graph_degree > 224). */
    nchunks = cuvs_batch_chunk_count(nq, CUVS_PAGE_SEARCH_MAX_QUERIES);
    max_chunk = cuvs_batch_chunk_size(nq, nchunks, 0);
    results = palloc((size_t) max_chunk * search_k * sizeof(*results));

    ok = true;
    for (int chunk = 0, offset = 0; ok && chunk < nchunks; ++chunk)
    {
        int chunk_nq = cuvs_batch_chunk_size(nq, nchunks, chunk);
        bool bad_slot = false;

        CHECK_FOR_INTERRUPTS();
#ifdef CUVS_TEST_HOOKS
        if (page_sql_batch_proof.nchunks < CUVS_TEST_PAGE_SQL_CHUNKS_MAX)
            page_sql_batch_proof.sizes[page_sql_batch_proof.nchunks++] = chunk_nq;
        if (cuvs_test_page_sql_fail_chunk > 0 && chunk + 1 == cuvs_test_page_sql_fail_chunk)
        {
            rc = cuvs_test_page_sql_fail_status;
            count = 0;
        }
        else
#endif
        /* The base page reply uses the HNSW distance unchanged (1 - dot).
         * SQL inner-product results use raw dot on both search paths. */
        rc = cuvs_ipc_search_pages_filtered(cuvs_socket_path, MyDatabaseId, index_oid, &request,
                                  queries + (size_t) offset * dim, chunk_nq, dim, search_k,
                                  meta.metric, cuvs_itopk_size, cuvs_search_width,
                                  cuvs_cpu_hnsw_fallback && meta.metric != CUVS_METRIC_IP,
                                  search_mode, cuvs_bf_precision, 0, strategy,
                                  excluded, words, results, &count, &latency, false);
        if (rc == CUVS_STATUS_CANCELED)
            CHECK_FOR_INTERRUPTS();
        if (rc != CUVS_STATUS_OK)
        {
            ok = false;
            reason = page_sql_ipc_fb_reason(rc);
            break;
        }
        if (chunk_nq > 1 && count != chunk_nq * search_k)
        {
            ok = false;
            reason = CUVS_FB_PAGE_GPU_ERROR;
            break;
        }
        if (!page_resolve_sql_rows(index, heap, snapshot, &meta, blocks, results,
                                   chunk_nq, chunk_nq == 1 ? count : search_k, k,
                                   visible, nvisible,
                                   tids + (size_t) offset * k,
                                   dists + (size_t) offset * k,
                                   pending_counts ? pending_counts + offset : NULL,
                                   &bad_slot))
        {
            ok = false;
            reason = bad_slot ? CUVS_FB_PAGE_SQL_EXACT : CUVS_FB_PAGE_SHORT_FILL;
            break;
        }
        offset += chunk_nq;
    }
    if (ok && pending_counts)
    {
        if (!page_merge_partial_pending(index, heap, snapshot, &meta, blocks, tail, queries,
                                        nq, k, visible, nvisible, tids, dists, pending_counts))
        {
            ok = false;
            reason = CUVS_FB_PAGE_SQL_EXACT;
        }
        else
        {
            for (int q = 0; q < nq; ++q)
            {
                if (pending_counts[q] != k)
                {
                    ok = false;
                    reason = CUVS_FB_PAGE_SHORT_FILL;
                    break;
                }
            }
        }
    }

done:
    if (!ok && fb_reason)
        *fb_reason = reason != CUVS_FB_NONE ? reason : CUVS_FB_PAGE_SQL_EXACT;
    if (pending_counts)
        pfree(pending_counts);
    if (results)
        pfree(results);
    if (excluded)
        pfree(excluded);
    if (roots)
        pfree(roots);
    index_close(index, AccessShareLock);
    table_close(heap, AccessShareLock);
    return ok;
}

/* Resolve the merged shortlist under the scan snapshot before emitting a row.
 * Invisible candidates can leave fewer answers than cuvs.k. A bad slot identity
 * invalidates the shortlist before the scan has emitted any rows. */
static bool
page_resolve_overlay(IndexScanDesc scan, CuvsScanState *ss, const CuvsCagraMeta *meta,
                     const CuvsPageSearchRequest *request,
                     BlockNumber blocks, bool remap_folded,
                     const CuvsPageOverlayResult *results, int count)
{
    Relation heap = scan->heapRelation;
    IndexFetchTableData *fetch = cuvs_pg_table_index_fetch_begin(heap);
    TupleTableSlot *tuple = table_slot_create(heap, NULL);
    bool valid = true;
#ifdef CUVS_TEST_HOOKS
    bool first = remap_folded && page_resident_proof.windows == 1 &&
        page_resident_proof.index_oid == RelationGetRelid(scan->indexRelation);
#endif
#ifdef CUVS_CAGRA_FOLD_ENABLED
    uint64 physical_dead = 0;
    bool recovery_placeholders = !remap_folded && cuvs_ipc_page_overlay_used_recovery_placeholders();
    bool invisible_base = false;
#endif

    ss->n_results = 0;
    for (int i = 0; i < count && ss->n_results < cuvs_k; ++i)
    {
        const CuvsPageOverlayResult *candidate = &results[i];
        ItemPointerData root, visible;
        CuvsCagraSlotResult state;
        bool again = false, dead = false;
#ifdef CUVS_TEST_HOOKS
        bool resident = first && candidate->slot >= request->n_slots &&
            candidate->slot - request->n_slots < page_resident_proof.covered - request->folded;

        if (resident)
            ++page_resident_proof.first_resident_candidates;
#endif

        CHECK_FOR_INTERRUPTS();
        if (candidate->slot < request->n_slots)
            state = cuvs_cagra_slot_tid(scan->indexRelation, meta, blocks,
                                        candidate->slot, &root);
        else
        {
            uint64 pending = candidate->slot - request->n_slots;

            if (pending >= request->tail - request->folded)
            {
                ++cuvs_page_bad_slots;
                valid = false;
                break;
            }
            pending += request->folded;
            if (remap_folded && pending < meta->folded)
                state = cuvs_cagra_slot_tid(scan->indexRelation, meta, blocks,
                                            meta->base_slots + pending, &root);
            else
                state = cuvs_cagra_pending_tid(scan->indexRelation, meta, blocks,
                                               candidate->block, pending, &root);
        }
        if (state == CUVS_CAGRA_SLOT_BAD)
        {
            valid = false;
            break;
        }
        if (state == CUVS_CAGRA_SLOT_DEAD)
        {
#ifdef CUVS_CAGRA_FOLD_ENABLED
            /* VACUUM can WAL-log TID pages before publishing their count.
             * Use exact search if the physical losses exhaust the allowance. */
            if (!remap_folded &&
                (request->folded || (recovery_placeholders && candidate->slot < request->n_slots)) &&
                ++physical_dead > request->dead_slots)
            {
                valid = false;
                break;
            }
#endif
            continue;
        }
        /* Heap fetch may replace the root with a visible HOT child. The
         * PostgreSQL index scan must still give its caller the root TID. */
        visible = root;
        table_index_fetch_reset(fetch);
        if (!table_index_fetch_tuple(fetch, &visible, scan->xs_snapshot, tuple, &again, &dead))
        {
#ifdef CUVS_CAGRA_FOLD_ENABLED
            if (recovery_placeholders && candidate->slot < request->n_slots)
                invisible_base = true;
#endif
            continue;
        }
#ifdef CUVS_TEST_HOOKS
        if (resident)
            ++page_resident_proof.first_resident_visible;
#endif
        ss->page_results[ss->n_results++] = (CuvsResult) {
            .tid = cuvs_tid_encode(ItemPointerGetBlockNumber(&root),
                                   ItemPointerGetOffsetNumber(&root)),
            .distance = candidate->distance,
        };
    }
    table_index_fetch_end(fetch);
    ExecDropSingleTupleTableSlot(tuple);
#ifdef CUVS_CAGRA_FOLD_ENABLED
    /* Recovery may keep a globally dead chain's slot number even before
     * VACUUM counts it. If it consumed a ranked position in an underfilled
     * shortlist, let the exact executor path resolve the query. */
    if (invisible_base && ss->n_results < cuvs_k)
        return false;
#endif
    return valid;
}

static bool
page_candidate_before(const CuvsPageOverlayResult *a, const CuvsPageOverlayResult *b,
                      uint32 metric)
{
    if (a->distance == b->distance)
        return a->slot < b->slot;
    return metric == CUVS_METRIC_IP ? a->distance > b->distance : a->distance < b->distance;
}

static int
page_candidate_cmp(const void *a, const void *b, void *arg)
{
    uint32 metric = *(const uint32 *) arg;

    if (page_candidate_before(a, b, metric))
        return -1;
    return page_candidate_before(b, a, metric) ? 1 : 0;
}

/* Score only the suffix the daemon has not accepted. Reuse the regular
 * snapshot reader, including its treatment of HOT and expression indexes. */
static bool
page_local_candidates(IndexScanDesc scan, const CuvsCagraMeta *meta, BlockNumber blocks,
                      const CuvsPageSearchRequest *request, const float *query,
                      uint64 from, CuvsPageOverlayResult *results, int *nresults)
{
    uint32 metric = meta->metric;

    *nresults = 0;
    while (from < request->tail)
    {
        uint64 end = from + Min(request->tail - from, (uint64) CUVS_PAGE_BATCH_MAX);
        CuvsPageSupplement supplement = {0};
        const float *vector;

        if (!cuvs_cagra_resident_supplement(scan->indexRelation, scan->heapRelation,
                                         scan->xs_snapshot, meta, blocks, from, end,
                                         &supplement))
            return false;
        vector = supplement.vectors;
        for (uint32 pos = 0; pos < supplement.positions; ++pos)
        {
            float distance;

            if (supplement.marks[pos].state != CUVS_PAGE_POSITION_VECTOR)
                continue;
            distance = cuvs_cpu_distance(metric, query, vector, meta->dim);
            vector += meta->dim;
            if (isfinite(distance))
                results[(*nresults)++] = (CuvsPageOverlayResult) {
                    .slot = request->n_slots + from + pos - request->folded,
                    .distance = distance,
                    .block = supplement.marks[pos].block,
                };
        }
        cuvs_cagra_free_supplement(&supplement);
        from = end;
    }
    qsort_arg(results, *nresults, sizeof(*results), page_candidate_cmp, &metric);
    return true;
}

static bool
page_read_resident_meta(IndexScanDesc scan, const CuvsPageSearchRequest *request,
                        CuvsCagraMeta *current, BlockNumber *blocks)
{
    Relation index = scan->indexRelation;

    if (!cuvs_cagra_read_meta(index, current) ||
        current->index_nonce != request->index_nonce || current->base_nonce != request->base_nonce ||
        current->folded < request->folded ||
        (current->folded == request->folded && current->graph_nonce != request->graph_nonce) ||
        current->base_slots != request->n_slots - request->folded)
        return false;
    *blocks = RelationGetNumberOfBlocks(index);
    return true;
}

static bool
page_resolve_resident(IndexScanDesc scan, CuvsScanState *ss, const CuvsPageSearchRequest *request,
                      const CuvsPageOverlayResult *results, int count)
{
    CuvsCagraMeta current;
    BlockNumber blocks;

    return page_read_resident_meta(scan, request, &current, &blocks) &&
        page_resolve_overlay(scan, ss, &current, request, blocks, true, results, count);
}

typedef enum PageResidentSourceKind
{
    PAGE_RESIDENT_BASE, PAGE_RESIDENT_PENDING, PAGE_RESIDENT_LOCAL, PAGE_RESIDENT_SOURCES
} PageResidentSourceKind;

typedef struct PageResidentSource
{
    CuvsResult *rows;
    int count;
    float boundary;
    bool have_boundary;
} PageResidentSource;

typedef struct PageResidentHeartbeat
{
    CuvsPageResidentCursor *cursor;
    instr_time last;
} PageResidentHeartbeat;

static bool
page_resident_heartbeat(void *arg)
{
    PageResidentHeartbeat *heartbeat = arg;
    instr_time now, elapsed;

    INSTR_TIME_SET_CURRENT(now);
    elapsed = now;
    INSTR_TIME_SUBTRACT(elapsed, heartbeat->last);
    if (INSTR_TIME_GET_MICROSEC(elapsed) < 1000000)
        return true;
    heartbeat->last = now;
    return cuvs_ipc_hold_page_resident(heartbeat->cursor);
}

static bool
page_distance_before(uint32 metric, float a, float b)
{
    return metric == CUVS_METRIC_IP ? a > b : a < b;
}

static int
page_visible_cmp(const void *a, const void *b, void *arg)
{
    const CuvsResult *left = a;
    const CuvsResult *right = b;
    uint32 metric = *(const uint32 *) arg;

    if (left->distance != right->distance)
        return page_distance_before(metric, left->distance, right->distance) ? -1 : 1;
    return (left->tid > right->tid) - (left->tid < right->tid);
}

static void
page_offer_visible(PageResidentSource *source, CuvsResult result, uint32 metric)
{
    int lo = 0, hi = source->count;

    while (lo < hi)
    {
        int mid = lo + (hi - lo) / 2;

        if (page_visible_cmp(&result, &source->rows[mid], &metric) < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    if (lo == cuvs_k)
        return;
    if (source->count < cuvs_k)
        ++source->count;
    memmove(source->rows + lo + 1, source->rows + lo,
            (source->count - lo - 1) * sizeof(*source->rows));
    source->rows[lo] = result;
}

/* A sparse or disconnected filtered graph can exhaust its ANN candidates.
 * Rank the remaining visible base slots themselves with bounded memory. */
static bool
page_rank_visible_base(IndexScanDesc scan, const CuvsPageSearchRequest *request,
                       const CuvsCagraMeta *meta, BlockNumber blocks, const uint32 *excluded,
                       uint64 visible, PageResidentSource *source, PageResidentHeartbeat *heartbeat)
{
    IndexInfo *info = BuildIndexInfo(scan->indexRelation);
    EState *estate = CreateExecutorState();
    ExprContext *context = GetPerTupleExprContext(estate);
    Relation heap = scan->heapRelation;
    IndexFetchTableData *fetch = cuvs_pg_table_index_fetch_begin(heap);
    TupleTableSlot *tuple = table_slot_create(heap, NULL);
    uint32 metric = meta->metric;
    ScanKey order = &scan->orderByData[0];
    uint64 examined = 0;
    bool valid = true;

    for (uint64 pos = 0; pos < request->n_slots; ++pos)
    {
        ItemPointerData root, lookup;
        Datum values[INDEX_MAX_KEYS];
        bool nulls[INDEX_MAX_KEYS];
        bool again = false, dead = false;
        float8 distance;
        MemoryContext old;

        CHECK_FOR_INTERRUPTS();
        if (pos % CUVS_CAGRA_TIDS_PER_PAGE == 0 && !page_resident_heartbeat(heartbeat))
        {
            valid = false;
            break;
        }
        if (excluded[pos / 32] & ((uint32) 1 << (pos % 32)))
            continue;
        if (examined == visible ||
            cuvs_cagra_slot_tid(scan->indexRelation, meta, blocks, pos, &root) != CUVS_CAGRA_SLOT_LIVE)
        {
            valid = false;
            break;
        }
        ++examined;
        lookup = root;
        table_index_fetch_reset(fetch);
        if (!table_index_fetch_tuple(fetch, &lookup, scan->xs_snapshot, tuple, &again, &dead))
        {
            valid = false;
            break;
        }
        ResetExprContext(context);
        context->ecxt_scantuple = tuple;
        old = MemoryContextSwitchTo(context->ecxt_per_tuple_memory);
        FormIndexDatum(info, tuple, estate, values, nulls);
        distance = nulls[0] ? NAN : DatumGetFloat8(FunctionCall2Coll(&order->sk_func,
                                                                    order->sk_collation,
                                                                    values[0], order->sk_argument));
        MemoryContextSwitchTo(old);
        if (!isfinite(distance))
            continue;
        page_offer_visible(source, (CuvsResult) {
            .tid = cuvs_tid_encode(ItemPointerGetBlockNumber(&root), ItemPointerGetOffsetNumber(&root)),
            .distance = metric == CUVS_METRIC_L2 ? (float) (distance * distance) :
                (float) (metric == CUVS_METRIC_IP ? -distance : distance),
        }, metric);
    }
    table_index_fetch_end(fetch);
    ExecDropSingleTupleTableSlot(tuple);
    FreeExecutorState(estate);
    pfree(info);
    return valid && examined == visible;
}

static void
page_merge_visible(CuvsScanState *ss, PageResidentSource *sources, uint32 metric)
{
    int next[PAGE_RESIDENT_SOURCES] = {0};

    ss->n_results = 0;
    while (ss->n_results < cuvs_k)
    {
        int best = -1;

        for (int source = 0; source < PAGE_RESIDENT_SOURCES; ++source)
        {
            if (next[source] == sources[source].count)
                continue;
            if (best < 0 || page_distance_before(metric, sources[source].rows[next[source]].distance,
                                                 sources[best].rows[next[best]].distance))
                best = source;
        }
        if (best < 0)
            break;
        ss->page_results[ss->n_results++] = sources[best].rows[next[best]++];
    }
}

/* If the stream's remaining rows cannot displace the kth visible result,
 * there is no need to continue that stream. */
static bool
page_more_visible(const CuvsScanState *ss, const PageResidentSource *source, uint32 metric)
{
    return source->count < cuvs_k &&
        (ss->n_results < cuvs_k || !source->have_boundary ||
         page_distance_before(metric, source->boundary, ss->page_results[cuvs_k - 1].distance));
}

static bool
page_accept_resident_window(IndexScanDesc scan, CuvsScanState *scratch,
                            const CuvsPageSearchRequest *request, PageResidentSource *source,
                            const CuvsPageOverlayResult *rows, int count)
{
    int take;

    if (!count)
        return true;
    source->boundary = rows[count - 1].distance;
    source->have_boundary = true;
    if (!page_resolve_resident(scan, scratch, request, rows, count))
        return false;
    take = Min(scratch->n_results, cuvs_k - source->count);
    memcpy(source->rows + source->count, scratch->page_results, take * sizeof(*source->rows));
    source->count += take;
    return true;
}

static bool
page_finish_resident(IndexScanDesc scan, CuvsScanState *ss, CuvsPageResidentCursor *cursor,
                      const CuvsPageSearchRequest *request, const CuvsPageOverlayRequest *overlay,
                      uint32 metric, CuvsPageOverlayResult *base, CuvsPageOverlayResult *pending,
                      const CuvsPageOverlayResult *local, int nlocal, CuvsPageResidentWindow *window,
                      int *search_k, uint32 *latency, CuvsPageProgress *progress)
{
    CuvsResult *storage = palloc(PAGE_RESIDENT_SOURCES * cuvs_k * sizeof(*storage));
    CuvsScanState scratch = {.page_results = palloc(cuvs_k * sizeof(CuvsResult))};
    PageResidentSource sources[PAGE_RESIDENT_SOURCES] = {{0}};
    PageResidentSource *base_source = &sources[PAGE_RESIDENT_BASE];
    PageResidentSource *pending_source = &sources[PAGE_RESIDENT_PENDING];
    uint32 next_base = window->base_k;
    uint64 daemon = progress->daemon_id;
    uint32 *base_filter = NULL;
    uint32 base_filter_words = 0;
    uint64 filtered_remaining = 0;
    bool valid = false;
    bool filtered_base = false;
#ifdef CUVS_TEST_HOOKS
    bool prove = page_resident_proof.index_oid == RelationGetRelid(scan->indexRelation);
#endif

    for (int source = 0; source < PAGE_RESIDENT_SOURCES; ++source)
        sources[source].rows = storage + source * cuvs_k;
    if (nlocal && !page_accept_resident_window(scan, &scratch, request,
                                               &sources[PAGE_RESIDENT_LOCAL], local, nlocal))
        goto done;

    for (;;)
    {
        uint32 next_pending;
        uint32 filter_words = 0;
        bool missing_base;
        int rc;

#ifdef CUVS_TEST_HOOKS
        if (prove)
        {
            ++page_resident_proof.windows;
            page_resident_proof.covered = overlay->from;
        }
#endif
        if (next_base)
        {
            if (!filtered_base)
            {
                base_source->count = 0;
                base_source->have_boundary = false;
            }
            if (!page_accept_resident_window(scan, &scratch, request, base_source,
                                             base, (int) window->base_count))
                break;
            if (filtered_base)
            {
                bool malformed = false;

                if (!window->base_count && filtered_remaining)
                {
                    CuvsCagraMeta current;
                    BlockNumber blocks;
                    PageResidentHeartbeat heartbeat = {.cursor = cursor};

                    if (!cuvs_ipc_hold_page_resident(cursor) ||
                        !page_read_resident_meta(scan, request, &current, &blocks))
                        break;
                    INSTR_TIME_SET_CURRENT(heartbeat.last);
                    if (!page_rank_visible_base(scan, request, &current, blocks, base_filter,
                                                filtered_remaining, base_source, &heartbeat))
                        break;
                    filtered_remaining = 0;
                }
                for (uint32 i = 0; i < window->base_count; ++i)
                {
                    uint64 slot = base[i].slot;
                    uint32 bit = (uint32) 1 << (slot % 32);

                    if (slot >= request->n_slots || (base_filter[slot / 32] & bit))
                    {
                        malformed = true;
                        break;
                    }
                    base_filter[slot / 32] |= bit;
                    --filtered_remaining;
                }
                if (malformed)
                    break;
                qsort_arg(base_source->rows, base_source->count, sizeof(*base_source->rows),
                          page_visible_cmp, &metric);
            }
        }
        if (!page_accept_resident_window(scan, &scratch, request, pending_source,
                                         pending, (int) window->pending_count))
            break;
        page_merge_visible(ss, sources, metric);
        *search_k = (int) window->base_k;
        missing_base = (filtered_base ? filtered_remaining != 0 : window->base_k < request->n_slots) &&
            page_more_visible(ss, base_source, metric);
        next_base = 0;
        if (missing_base && !filtered_base && window->base_k < CUVS_PAGE_RESIDENT_BASE_MAX_K)
            next_base = Min(window->base_k * 2, CUVS_PAGE_RESIDENT_BASE_MAX_K);
        else if (missing_base && !filtered_base)
        {
            CuvsCagraMeta current;
            BlockNumber blocks;
            PageResidentHeartbeat heartbeat = {.cursor = cursor};

            if (!cuvs_ipc_hold_page_resident(cursor) ||
                !page_read_resident_meta(scan, request, &current, &blocks))
                break;
            INSTR_TIME_SET_CURRENT(heartbeat.last);
#ifdef CUVS_TEST_HOOKS
            for (int left = cuvs_resident_filter_pause_ms; left > 0; left -= 250)
            {
                pg_usleep(Min(left, 250) * 1000L);
                CHECK_FOR_INTERRUPTS();
                if (!page_resident_heartbeat(&heartbeat))
                    break;
            }
            if (cursor->fd < 0)
                break;
#endif
            base_filter_words = (uint32) ((request->n_slots + 31) / 32);
            base_filter = palloc((Size) base_filter_words * sizeof(*base_filter));
            if (!cuvs_cagra_snapshot_filter(scan->indexRelation, scan->heapRelation,
                                            scan->xs_snapshot, &current, blocks, request->n_slots,
                                            base_filter, &filtered_remaining,
                                            page_resident_heartbeat, &heartbeat))
                break;
            filtered_base = true;
#ifdef CUVS_TEST_HOOKS
            if (prove)
                page_resident_proof.base_filtered = true;
#endif
            base_source->count = 0;
            base_source->have_boundary = false;
            if (filtered_remaining && filtered_remaining <= CUVS_PAGE_RESIDENT_BASE_MAX_K)
            {
                if (!page_rank_visible_base(scan, request, &current, blocks, base_filter,
                                            filtered_remaining, base_source, &heartbeat))
                    break;
                filtered_remaining = 0;
            }
            page_merge_visible(ss, sources, metric);
            missing_base = filtered_remaining != 0;
        }
        if (missing_base && filtered_base)
        {
            next_base = Min(Min((uint64) (cuvs_k - base_source->count), filtered_remaining),
                            (uint64) CUVS_PAGE_RESIDENT_BASE_MAX_K);
            filter_words = base_filter_words;
        }
        next_pending = window->pending_left && page_more_visible(ss, pending_source, metric)
            ? Min(window->pending_left, CUVS_PAGE_SEARCH_MAX_K) : 0;
        if (!next_base && !next_pending)
        {
            valid = !missing_base;
            break;
        }
        rc = cuvs_ipc_advance_page_resident(cursor, next_base, next_pending, base_filter, filter_words,
                                           base, CUVS_PAGE_SEARCH_MAX_K, pending,
                                           CUVS_PAGE_SEARCH_MAX_K, window, latency, progress);
#ifdef CUVS_TEST_HOOKS
        if (prove)
            page_resident_proof.cursor_status = rc;
#endif
        if (rc == CUVS_STATUS_CANCELED)
            CHECK_FOR_INTERRUPTS();
        if (rc != CUVS_STATUS_OK || progress->daemon_id != daemon ||
            progress->covered_upto < overlay->from)
            break;
    }
done:
    if (base_filter)
        pfree(base_filter);
    pfree(scratch.page_results);
    pfree(storage);
    return valid;
}

static bool
page_start_resident(IndexScanDesc scan, CuvsScanState *ss, const CuvsCagraMeta *meta,
                    const CuvsPageSearchRequest *request, const PgVector *query,
                    int *search_k, uint32 *latency, bool *retry_overlay)
{
    Oid oid = RelationGetRelid(scan->indexRelation);
    CuvsPageOverlayRequest overlay = {.base = *request, .boot_id = cuvs_cagra_pg_boot_id(),
                                      .from = request->tail};
    CuvsPageProgress progress = {0};
    CuvsPageResidentWindow window = {0};
    CuvsPageOverlayResult *base, *pending, *local = NULL;
    CuvsPageResidentCursor *cursor;
    bool force_local = false;
    bool valid = false;

    *retry_overlay = false;
    if (request->tail - request->folded > CUVS_PAGE_OVERLAY_MAX)
    {
#ifdef CUVS_TEST_HOOKS
        if (page_resident_proof.index_oid == oid)
            page_resident_proof.capacity = true;
#endif
        return false;
    }
    if (!overlay.boot_id)
        return false;
    overlay.base.reserved = cuvs_cagra_history_horizon(scan->heapRelation, scan->xs_snapshot);
    *search_k = Min(*search_k, (int) CUVS_PAGE_RESIDENT_BASE_MAX_K);
    base = palloc(CUVS_PAGE_SEARCH_MAX_K * sizeof(*base));
    pending = palloc(CUVS_PAGE_SEARCH_MAX_K * sizeof(*pending));
    cursor = palloc(sizeof(*cursor));
    cursor->fd = -1;
    ss->page_results = palloc(cuvs_k * sizeof(*ss->page_results));
    for (int coverage_attempt = 0; coverage_attempt < 3; ++coverage_attempt)
    {
        CuvsPageSupplement supplement = {0};
        bool local_suffix = force_local || request->tail - overlay.from > CUVS_PAGE_BATCH_MAX;
        int nlocal = 0;
        int rc;

        overlay.base.tail = local_suffix ? overlay.from : request->tail;
        if (local_suffix)
        {
            if (!local)
                local = palloc((request->tail - request->folded) * sizeof(*local));
            if (!page_local_candidates(scan, meta, ss->page_blocks, request, query->x,
                                       overlay.from, local, &nlocal))
                break;
        }
        else if (overlay.from < overlay.base.tail &&
                 !cuvs_cagra_resident_supplement(scan->indexRelation, scan->heapRelation,
                                                scan->xs_snapshot, meta, ss->page_blocks,
                                                overlay.from, overlay.base.tail, &supplement))
            break;

        rc = cuvs_ipc_search_page_resident(cuvs_socket_path, MyDatabaseId, oid, &overlay,
                                          query->x, query->dim, *search_k, meta->metric,
                                          cuvs_itopk_size, cuvs_search_width, cuvs_cpu_hnsw_fallback,
                                          cuvs_search_mode, cuvs_bf_precision,
                                          (uint32) cuvs_cagra_batch_wait_us,
                                          (uint32) cuvs_bf_batch_wait_us,
                                          supplement.positions ? &supplement : NULL, cursor, base,
                                          CUVS_PAGE_SEARCH_MAX_K, pending, CUVS_PAGE_SEARCH_MAX_K,
                                          &window, latency, &progress, cuvs_cold_read_table(scan));
#ifdef CUVS_TEST_HOOKS
        if (page_resident_proof.index_oid == oid)
            page_resident_proof.cursor_status = rc;
#endif
        cuvs_cagra_free_supplement(&supplement);
        if (cuvs_cold_read_requested(scan, rc))
            break;
        if (rc == CUVS_STATUS_CANCELED)
            CHECK_FOR_INTERRUPTS();
        if (rc == CUVS_STATUS_NOT_FOUND)
            cuvs_fb_record(oid, CUVS_FB_PAGE_NOT_LOADED);
        if (rc == CUVS_STATUS_PAGE_GRAPH_PARTIAL)
        {
            *retry_overlay = true;
            break;
        }
        if (rc == CUVS_STATUS_OK)
        {
            PG_TRY();
            {
                valid = progress.daemon_id && progress.covered_upto >= overlay.from &&
                    page_finish_resident(scan, ss, cursor, request, &overlay, meta->metric,
                                         base, pending, local, nlocal, &window, search_k,
                                         latency, &progress);
            }
            PG_FINALLY();
            {
                cuvs_ipc_close_page_resident(cursor);
            }
            PG_END_TRY();
            break;
        }
        if (rc == CUVS_STATUS_PAGE_OVERLAY_HOST_FULL && !force_local &&
            request->tail > request->folded)
        {
            force_local = true;
            overlay.from = request->folded;
        }
        else if (rc == CUVS_STATUS_PAGE_NEED && progress.daemon_id &&
                 progress.covered_upto >= request->folded && progress.covered_upto < overlay.from)
            overlay.from = progress.covered_upto;
        else
            break;
    }

    pfree(cursor);
    pfree(base);
    pfree(pending);
    if (local)
        pfree(local);
    if (!valid)
    {
        pfree(ss->page_results);
        ss->page_results = NULL;
        return false;
    }
    ss->page_heap_tids = true;
#ifdef CUVS_TEST_HOOKS
    if (page_resident_proof.index_oid == oid)
    {
        page_resident_proof.valid = true;
        page_resident_proof.request = *request;
        page_resident_proof.boot_id = overlay.boot_id;
        page_resident_proof.daemon_id = progress.daemon_id;
        page_resident_proof.wire = overlay.base.tail - overlay.from;
        page_resident_proof.local = request->tail - overlay.base.tail;
        page_resident_proof.exhausted = !window.pending_left && window.base_k >= request->n_slots;
    }
#endif
    return true;
}

static bool
page_start_search(IndexScanDesc scan, CuvsScanState *ss)
{
    Relation index = scan->indexRelation;
    CuvsCagraMeta meta;
    CuvsPageSearchRequest request = {0};
    PgVector *query;
    uint32_t latency;
    int rc = CUVS_STATUS_NOT_FOUND, k;
    bool resident = cuvs_page_resident_search;
    bool retry_overlay = false;

    if (scan->numberOfOrderBys != 1 || !scan->orderByData ||
        (scan->orderByData[0].sk_flags & SK_ISNULL))
        return false;
    query = DatumGetPgVector(scan->orderByData[0].sk_argument);
    if (!page_search_request(index, scan->heapRelation, scan->xs_snapshot, query->dim,
                             resident,
                             &meta, &ss->page_blocks, &request))
        return false;
    k = cuvs_k + (int) Min(meta.dead_slots, (uint64) cuvs_k);
    if (resident)
    {
        if (page_start_resident(scan, ss, &meta, &request, query, &k, &latency, &retry_overlay))
            rc = CUVS_STATUS_OK;
        else if (retry_overlay)
        {
            /* Use the ordinary overlay's snapshot restrictions. A resident
             * request may have selected an older physical head. */
            resident = false;
            request = (CuvsPageSearchRequest) {0};
#ifdef CUVS_TEST_HOOKS
            if (page_resident_proof.index_oid == RelationGetRelid(index))
                ++page_resident_proof.overlay_retries;
#endif
            if (!page_search_request(index, scan->heapRelation, scan->xs_snapshot, query->dim,
                                     false, &meta, &ss->page_blocks, &request))
            {
#ifdef CUVS_TEST_HOOKS
                if (page_resident_proof.index_oid == RelationGetRelid(index))
                    ++page_resident_proof.overlay_revalidation_failures;
#endif
                return false;
            }
            k = cuvs_k + (int) Min(meta.dead_slots, (uint64) cuvs_k);
        }
    }
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (!resident && (request.folded != 0 || retry_overlay))
    {
        /* Known invalid slots consume places in the daemon's ranked list.
         * Ordinary MVCC invisibility is handled by the existing resolver. */
        if (meta.dead_slots > (uint64) (CUVS_PAGE_SEARCH_MAX_K - cuvs_k))
            return false;
        k = cuvs_k + (int) meta.dead_slots;
    }
#endif

    bool base_only = !retry_overlay && request.tail == request.folded && request.folded == 0;

    if (!resident && base_only)
    {
        ss->page_results = palloc(k * sizeof(*ss->page_results));
        rc = cuvs_ipc_search_pages(cuvs_socket_path, MyDatabaseId, RelationGetRelid(index),
                                   &request, query->x, 1, query->dim, k, meta.metric,
                                   cuvs_itopk_size, cuvs_search_width, cuvs_cpu_hnsw_fallback,
                                   cuvs_search_mode, cuvs_bf_precision,
                                   (uint32_t) cuvs_bf_batch_wait_us, NULL, 0,
                                   ss->page_results, &ss->n_results, &latency, cuvs_cold_read_table(scan));
        if (rc == CUVS_STATUS_NOT_FOUND)
            cuvs_fb_record(RelationGetRelid(index), CUVS_FB_PAGE_NOT_LOADED);
#ifdef CUVS_CAGRA_FOLD_ENABLED
        if (rc == CUVS_STATUS_PAGE_NEED)
        {
            /* A rehydrated base with placeholders needs a boot-bearing
             * request. Existing pending-position handling is unchanged. */
            pfree(ss->page_results);
            ss->page_results = NULL;
            base_only = false;
            if (meta.dead_slots > (uint64) (CUVS_PAGE_SEARCH_MAX_K - cuvs_k))
                return false;
            k = cuvs_k + (int) meta.dead_slots;
        }
#endif
    }
    if (!resident && !base_only)
    {
        CuvsPageOverlayRequest overlay = {.base = request, .boot_id = cuvs_cagra_pg_boot_id(),
                                          .from = request.folded};
        CuvsPageSupplement supplement = {0};
        CuvsPageProgress progress;
        CuvsPageOverlayResult *results;
        int count;

        /* A folded generation carries its PG life even with no pending
         * suffix, so the daemon can recognize it before the worker's ACK. */
        if (request.tail != request.folded &&
            !cuvs_cagra_local_supplement(index, scan->heapRelation, scan->xs_snapshot,
                                         &meta, ss->page_blocks, overlay.from, request.tail,
                                         &supplement))
            return false;
        results = palloc(k * sizeof(*results));
        rc = cuvs_ipc_search_page_overlay(cuvs_socket_path, MyDatabaseId, RelationGetRelid(index),
                                          &overlay, query->x, 1, query->dim, k, meta.metric,
                                          cuvs_itopk_size, cuvs_search_width, cuvs_cpu_hnsw_fallback,
                                          cuvs_search_mode, cuvs_bf_precision,
                                          supplement.positions ? &supplement : NULL,
                                          results, &count, &latency, &progress, cuvs_cold_read_table(scan));
        cuvs_cagra_free_supplement(&supplement);
        if (rc == CUVS_STATUS_OK)
        {
            ss->page_results = palloc(k * sizeof(*ss->page_results));
            /* A partial recovery's shortlist can spend its last position
             * on a tuple deleted before VACUUM counted its slot. Retry exact
             * before returning any of the incomplete results. */
            if (page_resolve_overlay(scan, ss, &meta, &request, ss->page_blocks, false, results, count) &&
                (!retry_overlay || ss->n_results >= cuvs_k))
                ss->page_heap_tids = true;
            else
            {
                pfree(ss->page_results);
                ss->page_results = NULL;
                rc = CUVS_STATUS_NOT_FOUND;
            }
        }
        else if (rc == CUVS_STATUS_PAGE_OVERLAY_HOST_FULL)
            cuvs_fb_record(RelationGetRelid(index), CUVS_FB_PAGE_HOST_BUDGET);
        else if (rc == CUVS_STATUS_NOT_FOUND)
            cuvs_fb_record(RelationGetRelid(index), CUVS_FB_PAGE_NOT_LOADED);
        pfree(results);
    }
    if (cuvs_cold_read_requested(scan, rc))
        return false;
    if (rc == CUVS_STATUS_CANCELED)
        CHECK_FOR_INTERRUPTS();
    if (rc != CUVS_STATUS_OK)
        return false;

    ss->page_meta = palloc(sizeof(*ss->page_meta));
    *ss->page_meta = meta;
    cuvs_last_latency_us = latency;
    cuvs_last_n_results = ss->n_results;
    cuvs_last_k_requested = k;
    cuvs_last_index_oid = RelationGetRelid(index);
    cuvs_last_metric = meta.metric;
    return true;
}

static void
page_start_exact(IndexScanDesc scan, CuvsScanState *ss)
{
    int dim = 0;

    if (scan->numberOfOrderBys == 1 && scan->orderByData != NULL &&
        !(scan->orderByData[0].sk_flags & SK_ISNULL))
        dim = DatumGetPgVector(scan->orderByData[0].sk_argument)->dim;
    cuvs_cagra_check_query_dim(scan->indexRelation, dim);
#ifdef CUVS_TEST_HOOKS
    if (page_resident_proof.index_oid == RelationGetRelid(scan->indexRelation))
    {
        ++page_resident_proof.exact_entries;
        if (page_resident_proof.capacity)
            ++page_resident_proof.capacity_entries;
    }
#endif
    cuvs_last_n_results = -1;
    ss->exact = cuvs_hnsw_exact_begin(scan);
}

static bool
page_gettuple(IndexScanDesc scan, CuvsScanState *ss)
{
    scan->xs_recheck = false;
    scan->xs_recheckorderby = false;
    if (!ss->searched)
    {
        ss->searched = true;
        cuvs_count_index_scan(scan);
        cuvs_reject_null_query(scan);
#ifdef CUVS_TEST_HOOKS
        if (page_resident_proof.index_oid == RelationGetRelid(scan->indexRelation))
        {
            ++page_resident_proof.scan_starts;
            page_resident_proof.capacity = false;
            page_resident_proof.valid = false;
            page_resident_proof.windows = 0;
            page_resident_proof.first_resident_candidates = 0;
            page_resident_proof.first_resident_visible = 0;
            page_resident_proof.base_filtered = false;
            page_resident_proof.cursor_status = -1;
        }
#endif
        if (!page_start_search(scan, ss))
        {
            if (cuvs_cold_read_allowed(scan) && cuvs_cold_read->use_exact)
                return false;
            page_start_exact(scan, ss);
        }
    }

    if (!ss->exact)
    {
        while (ss->cur < ss->n_results && ss->page_returned < cuvs_k)
        {
            CuvsResult *candidate = &ss->page_results[ss->cur++];
            CuvsCagraSlotResult state = CUVS_CAGRA_SLOT_LIVE;
            double distance = candidate->distance;

            if (ss->page_heap_tids)
            {
                uint32 block;
                uint16 offset;

                cuvs_tid_decode(candidate->tid, &block, &offset);
                ItemPointerSet(&scan->xs_heaptid, block, offset);
            }
            else
                state = cuvs_cagra_slot_tid(scan->indexRelation, ss->page_meta, ss->page_blocks,
                                            candidate->tid, &scan->xs_heaptid);

            if (state == CUVS_CAGRA_SLOT_DEAD)
                continue;
            if (state == CUVS_CAGRA_SLOT_BAD)
            {
                bool out_of_range = candidate->tid >= ss->page_meta->n_slots;

                if (out_of_range)
                    ++cuvs_page_bad_slots;
                if (ss->page_returned != 0)
                    ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
                                    errmsg("CAGRA slot identity changed during the scan")));
                if (out_of_range)
                    ereport(WARNING,
                            (errmsg("CAGRA daemon returned a slot outside the index range"),
                             errdetail("Out-of-range page slots in this backend: " UINT64_FORMAT,
                                       cuvs_page_bad_slots)));
                page_start_exact(scan, ss);
                break;
            }
            if (ss->page_meta->metric == CUVS_METRIC_L2)
                distance = sqrt(Max(distance, 0.0));
            else if (ss->page_meta->metric == CUVS_METRIC_IP)
                distance = -distance;
            if (!isnan(distance))
            {
                ss->cont_last_dist = distance;
                ss->cont_has_last_dist = true;
            }
            scan->xs_orderbyvals[0] = Float8GetDatum(distance);
            scan->xs_orderbynulls[0] = false;
            ++ss->page_returned;
            return true;
        }
        /* GPU shortlist exhausted while executor still asks for rows: lazily
         * continue via exact heap scan (WBS 1.3.22). */
        if (!ss->exact)
            return cuvs_scan_exact_continue_next(scan, ss, true,
                                                 ss->page_returned >= cuvs_k);
    }

    if (ss->cont_active)
        return cuvs_scan_exact_continue_next(scan, ss, true, true);

    if (!ss->exact ||
        !cuvs_hnsw_exact_next(ss->exact, &scan->xs_heaptid,
                             &scan->xs_orderbyvals[0], &scan->xs_orderbynulls[0]))
        return false;
    ++ss->page_returned;
    return true;
}
#endif

/* the daemon's identity check refused the request (CUVS_STATUS_NOT_CURRENT, never the writes-since-build
 * STALE above). Read the record again: if the build is not current for this backend either, another session rebuilt, truncated or
 * rolled back the index after this statement was planned; if it is, the daemon could not match the record (an earlier version's
 * record it cannot read), which this backend remembers so that the next plans take the heap. Either way the next plan answers from
 * the table. */
static void
cuvs_report_daemon_not_current(Oid index_oid)
{
    const char *name = get_rel_name(index_oid);
    bool        refused;

    cuvs_build_identity_forget(index_oid);
    refused = cuvs_build_current_oid(index_oid);
    if (refused)
        cuvs_build_identity_refused(index_oid);
    else
        cuvs_replan_table_of(index_oid);   /* a rollback in another session invalidated nothing here: a generic plan would keep the index */
    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             refused
             ? errmsg("pg_cuvs: the GPU daemon could not match the build of index %s", name ? quote_identifier(name) : "<unknown>")
             : errmsg("pg_cuvs: index %s was rebuilt, truncated or rolled back since this statement was planned",
                      name ? quote_identifier(name) : "<unknown>"),
             refused
             ? errdetail("Its build record may be unreadable to the daemon's user (a record of an earlier version left with mode 0600).")
             : errdetail("The GPU build of the index is not the one for its current contents."),
             errhint("Run the statement again: it then answers from the table until REINDEX INDEX %s.",
                     name ? quote_identifier(name) : "<index>")));
}

/* Keep the daemon's ranked order and the index TID. Heap fetch follows
 * HOT chains in this snapshot and can return a different, visible TID.
 * Deduplicate on that visible identity before deciding if there are k rows. */
static void
cuvs_legacy_visible_candidates(IndexScanDesc scan, CuvsScanState *ss)
{
    Relation heap = scan->heapRelation;
    BlockNumber blocks = RelationGetNumberOfBlocks(heap);
    IndexFetchTableData *fetch = cuvs_pg_table_index_fetch_begin(heap);
    TupleTableSlot *slot = table_slot_create(heap, NULL);
    HASHCTL ctl = {
        .keysize = sizeof(uint64_t),
        .entrysize = sizeof(uint64_t),
        .hcxt = CurrentMemoryContext,
    };
    HTAB *seen = hash_create("legacy CAGRA visible results", ss->n_results,
                             &ctl, HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
    int visible = 0;

    for (int i = 0; i < ss->n_results; ++i)
    {
        uint32 block;
        uint16 offset;
        ItemPointerData tid;
        bool again = false;
        bool duplicate;
        uint64_t key;

        CHECK_FOR_INTERRUPTS();
        cuvs_tid_decode(ss->tids[i], &block, &offset);
        if (ss->tids[i] >> 48 || block >= blocks ||
            !OffsetNumberIsValid(offset) || offset > MaxHeapTuplesPerPage)
            continue;
        ItemPointerSet(&tid, block, offset);
        table_index_fetch_reset(fetch);
        if (!table_index_fetch_tuple(fetch, &tid, scan->xs_snapshot, slot, &again, NULL))
            continue;
        key = cuvs_tid_encode(ItemPointerGetBlockNumber(&slot->tts_tid),
                              ItemPointerGetOffsetNumber(&slot->tts_tid));
        hash_search(seen, &key, HASH_ENTER, &duplicate);
        if (duplicate)
            continue;
        ss->tids[visible] = ss->tids[i];
        ss->distances[visible++] = ss->distances[i];
    }
    hash_destroy(seen);
    table_index_fetch_end(fetch);
    ExecDropSingleTupleTableSlot(slot);
    ss->n_results = visible;
}

static bool
cuvs_gettuple(IndexScanDesc scan, ScanDirection dir)
{
    CuvsScanState *ss = (CuvsScanState *)scan->opaque;
    bool executor_short_fill = cuvs_short_fill_ann_scan &&
        cuvs_short_fill_ann_scan->iss_ScanDesc == scan;

    (void)dir;

    if (ss->page_format)
    {
#ifdef CUVS_PAGE_FORMAT
        return page_gettuple(scan, ss);
#else
        cuvs_cagra_require_legacy(scan->indexRelation);
#endif
    }

    if (!ss->searched)
    {
        ss->searched = true;
        cuvs_count_index_scan(scan);
        ss->short_fill_managed = executor_short_fill;

        /* These should normally be caught by cuvsamcostestimate before this
         * index path is chosen. If enable_cuvs changes between planning and
         * execution, returning false ends this index scan; the next statement
         * replans through the cost gates. An open breaker raises instead
         * (UC-2, see cuvs_breaker_check_scan). */
        Oid index_oid = RelationGetRelid(scan->indexRelation);
        if (!enable_cuvs)
            return false;
        cuvs_breaker_check_scan(scan->indexRelation);

        /* Extract query vector from ORDER BY operator argument.
         *
         * #141 backstop: unreachable once cuvsamcostestimate costs the
         * no-ORDER-BY path at 1e15. If a path still gets here there is no query
         * vector, and the old `return false` produced a silent zero-row answer
         * (count(*) returning 0). Fail loudly instead. */
        if (scan->numberOfOrderBys < 1 || !scan->orderByData)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("cagra index does not support unordered scans"),
                     errhint("Use ORDER BY <vector column> <-> <query vector>, "
                             "or drop the index for unordered scans. See issue #141.")));

        /* #150 backstop: a NULL query vector reaching this scan. A LITERAL
         * `embedding <-> NULL::vector` const-folds away (the operator is
         * strict), so #141's planner exclusion sends it to the heap; but a
         * PARAMETERIZED NULL (prepared statement / generic plan) does not fold
         * and lands here. The old `return false` made that another silent
         * zero-row answer. There is no vector to search with, so fail loudly —
         * which also keeps DatumGetPgVector below from dereferencing NULL.
         *
         * Deliberate divergence from the heap path, which returns LIMIT n rows
         * in arbitrary order for an all-NULL sort key. An ERROR is never a
         * wrong answer, and a NULL query vector is in practice an unbound
         * parameter. Same call as DIM_MISMATCH below. */
        cuvs_reject_null_query(scan);

        Datum query_datum = scan->orderByData[0].sk_argument;
        PgVector *qvec    = DatumGetPgVector(query_datum);
        int       dim     = (int)qvec->dim;
        int       k       = cuvs_k;  /* GPU top-k; SQL LIMIT applied by executor */

        /* Phase 3A recall: over-fetch the base by the pending dead-TID count so
         * tombstone filtering (cuvs_apply_tombstones, below) cannot drop the
         * live result below cuvs_k when the base's nearest candidates are all
         * tombstoned. Bounded to one extra cuvs_k so a large tombstone set
         * cannot blow up GPU work — heavier delete drift is caught first by the
         * delete-drift gate. No-op when there are no tombstones, so the common
         * path is unchanged. */
        if (cuvs_max_delta_rows > 0)
        {
            int64_t n_tomb = cuvs_tombstone_count(index_oid);
            if (n_tomb > 0)
                k += (int) Min(n_tomb, (int64_t) cuvs_k);
        }

        ss->tids      = palloc(k * sizeof(uint64_t));
        ss->distances = palloc(k * sizeof(float));

        /* Metric is determined by the index's operator class (same source as
         * build), not the ORDER BY strategy number (all three opclasses use
         * strategy 1, so the old heuristic never fired and forced L2). */
        uint32_t metric = cuvs_index_metric(scan->indexRelation);
        ss->metric = metric;

        uint32_t latency_us = 0;
        int      delta_merged = 0;
        bool     exact_cpu = false;
        int rc;
        cuvs_identity_oid(index_oid);
        rc = cuvs_ipc_search(
            cuvs_socket_path,
            (uint32_t)MyDatabaseId,
            (uint32_t)index_oid,
            qvec->x,
            dim, k, metric,
            (uint32_t)cuvs_shard_overfetch,
            cuvs_parallel_fanout ? 1 : 0,
            cuvs_cpu_hnsw_fallback ? 1 : 0,  /* Phase 3I-1 */
            (uint32_t)cuvs_search_mode,      /* Phase 3L: 0=cagra, 1=brute_force */
            (uint32_t)cuvs_bf_precision,     /* Phase 3L: 0=float32, 1=float16 */
            (uint32_t)cuvs_bf_batch_wait_us, /* Phase 3L: BF micro-batch window μs */
            (uint32_t)cuvs_cagra_batch_wait_us, /* #160: CAGRA micro-batch window μs */
            (uint32_t)cuvs_delta_search_mode,   /* cpu: the daemon leaves .delta to us */
            ss->tids,
            ss->distances,
            &ss->n_results,
            &latency_us, cuvs_cold_read_table(scan),
            &delta_merged);

        if (cuvs_cold_read_requested(scan, rc))
            return false;

        bool ann_short = rc == CUVS_STATUS_OK &&
            strcmp(cuvs_ipc_last_error(), CUVS_LEGACY_ANN_SHORT) == 0;

        /* 3S: the reply wait was aborted by a pending cancel / statement_timeout.
         * Not a GPU failure — don't touch the circuit breaker; raise the actual
         * interrupt now that the IPC socket/shm are cleaned up. */
        if (rc == CUVS_STATUS_CANCELED)
        {
            CHECK_FOR_INTERRUPTS();   /* normally longjmps out here */
            return false;             /* fallback if the interrupt was cleared */
        }

        /* A graph wider than the multi-CTA kernel cannot be searched as this
         * one-query scan. Answer the scan exactly from the heap on the CPU
         * instead of making the user retry after breaker errors. The exact
         * scan sees the caller's snapshot and the index predicate, so it must
         * not be merged with the daemon's delta/tombstone sidecars below. */
        if (rc == CUVS_STATUS_GRAPH_DEGREE)
        {
            if (!executor_short_fill)
                ss->n_results = cuvs_cagra_sql_exact(index_oid, metric, dim, qvec->x, 1, k,
                                                     NULL, 0, ss->tids, ss->distances, false);
            exact_cpu = true;
            rc = CUVS_STATUS_OK;
            cuvs_fb_record(index_oid, CUVS_FB_GRAPH_DEGREE);
        }

        if (rc != CUVS_STATUS_OK)
        {
            /* Record error for circuit breaker. DIM_MISMATCH and METRIC_MISMATCH
             * are user/config errors. STALE is gated at plan time, and
             * SEARCH_RETRY reports a concurrent change. Repeatable daemon
             * failures count so subsequent queries can replan to CPU. */
            cuvs_circuit_record_status_reason((uint32_t)index_oid,
                                              cuvs_circuit_breaker_threshold,
                                              rc,
                                              cuvs_last_admission_reason(),
                                              (int64_t) time(NULL));

            switch (rc)
            {
                case CUVS_STATUS_STALE:
                    cuvs_report_stale(index_oid);
                    break;
                case CUVS_STATUS_NOT_CURRENT:
                    cuvs_report_daemon_not_current(index_oid);
                    break;
                case CUVS_STATUS_SEARCH_RETRY:
                    ereport(ERROR,
                            (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
                             errmsg("pg_cuvs: index changed during CAGRA search"),
                             errhint("Retry the query.")));
                    break;
                case CUVS_STATUS_METRIC_MISMATCH:
                    /* The index was built with a different metric (e.g. built
                     * before opclass-metric support, always L2). cuVS bakes the
                     * metric into the graph, so the only fix is a rebuild. Fail
                     * loudly rather than silently return wrong-metric results. */
                    ereport(ERROR,
                            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                             errmsg("pg_cuvs: cagra index was built with a different "
                                    "distance metric than this query's operator class"),
                             errhint("REINDEX the index to rebuild it with the current metric.")));
                    break;
                case CUVS_STATUS_GRAPH_DEGREE:
                    cuvs_report_graph_degree(index_oid);
                    break;
                case CUVS_STATUS_DIM_MISMATCH:
                    /* User error: query/index dimension differ. Fail loudly
                     * like pgvector does, rather than silently returning no
                     * rows from this index scan. */
                    ereport(ERROR,
                            (errcode(ERRCODE_DATA_EXCEPTION),
                             errmsg("pg_cuvs: query vector dimension %d does not "
                                    "match the cagra index dimension", dim)));
                    break;
                case CUVS_STATUS_PROTO_MISMATCH:
                    cuvs_report_proto_mismatch(rc);
                    break;
                case CUVS_STATUS_UNAVAILABLE:
                    /* The socket file existed at plan time, but the connect at
                     * execute time failed: the daemon stopped or restarted, or a
                     * running daemon could not be reached (#224). ERROR aborts
                     * this query; the breaker counts the failure and opens after
                     * cuvs.circuit_breaker_threshold consecutive ones, so the
                     * first failures do not open it yet. */
                    ereport(ERROR,
                            (errcode(ERRCODE_CONNECTION_FAILURE),
                             errmsg("pg_cuvs: GPU daemon unavailable after planning; "
                                    "connecting to the daemon socket failed"),
                             errhint("The daemon may have stopped or restarted, a running "
                                     "daemon could not be reached, or the socket failed the "
                                     "cuvs.daemon_uid owner check; for a running daemon a "
                                     "\"[cuvs_ipc]\" line in the server log gives the reason. "
                                     "This backend's circuit breaker counts the failure; "
                                     "after cuvs.circuit_breaker_threshold consecutive "
                                     "failures new plans use CPU.")));
                    break;
                case CUVS_STATUS_GPU_SEARCH_FAILED:
                    /* Not a memory shortage: e.g. a CUDA kernel launch error in one
                     * shard. Before this status it was reported as VRAM exhausted. */
                    ereport(ERROR,
                            (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                             errmsg("pg_cuvs: GPU search failed, not for lack of GPU memory; "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend"),
                             errdetail("pg_cuvs_server: %s", cuvs_ipc_last_error()),
                             errhint("The failure is inside the GPU search, so freeing GPU memory, "
                                     "REINDEX or a lower cuvs.k does not help; the pg_cuvs_server "
                                     "log has the full error.")));
                    break;
                case CUVS_STATUS_OOM_FALLBACK:
                    /* I3 (C5): a reload admission rejection carries err_out. */
                    cuvs_report_admission(CUVS_ADMISSION_OBJ_LOAD,
                                          RelationGetRelid(scan->indexRelation),
                                          scan->indexRelation);
                    ereport(ERROR,
                            (errcode(ERRCODE_OUT_OF_MEMORY),
                             errmsg("pg_cuvs: GPU VRAM exhausted; "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend"),
                             errhint("REINDEX or reduce cuvs.k to lower GPU memory use.")));
                    break;
                case CUVS_STATUS_NOT_FOUND:
                    ereport(ERROR,
                            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                             errmsg("pg_cuvs: cagra index not loaded on GPU daemon; "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend"),
                             errhint("REINDEX the index to reload it on the daemon.")));
                    break;
                case CUVS_STATUS_NO_VECTORS:
                    /* Phase 3L: brute_force requested but the .vectors sidecar is
                     * missing or stale. User/config error — fail loudly with
                     * guidance rather than silently returning ANN/no rows. */
                    if (k > CUVS_CAGRA_MAX_K && cuvs_search_mode != 1)
                        ereport(ERROR,
                                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                 errmsg("pg_cuvs: cuvs.k = %d is more than a CAGRA search returns (%d), and the "
                                        "brute-force data that answers such a scan is missing or stale for this index",
                                        k, CUVS_CAGRA_MAX_K),
                                 errhint("REINDEX the index to (re)build the brute-force vector sidecar, or SET cuvs.k to %d or less.",
                                         CUVS_CAGRA_MAX_K)));
                    ereport(ERROR,
                            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                             errmsg("pg_cuvs: brute_force search requires a .vectors "
                                    "sidecar that is missing or stale for this index"),
                             errhint("REINDEX the index to (re)build the brute_force "
                                     "vector sidecar, or SET cuvs.search_mode='cagra'.")));
                    break;
                default:
                    cuvs_report_proto_mismatch(rc);
                    ereport(ERROR,
                            (errcode(ERRCODE_INTERNAL_ERROR),
                             errmsg("pg_cuvs: GPU search failed (status %d); "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend", rc),
                 cuvs_shm_error_detail()));
                    break;
            }
            return false;
        }

        /* Successful search — reset consecutive error count */
        cuvs_circuit_record_success((uint32_t)index_oid);
        ss->cur = 0;

        /* Phase 3A-3 tri-mode delta search: auto=GPU-then-CPU, cpu=always CPU,
         * gpu=GPU-only (no CPU fallback). */
        if (!exact_cpu && cuvs_max_delta_rows > 0)
        {
            int do_cpu = (cuvs_delta_search_mode == 1)
                      || (cuvs_delta_search_mode == 0 && !delta_merged);
            if (do_cpu)
                cuvs_merge_delta(ss, index_oid, qvec->x, dim, k, metric);
        }

        /* Phase 3A-4: filter dead TIDs via tombstones (snapshot-aware). */
        int before_filter = ss->n_results;
        if (!exact_cpu && cuvs_max_delta_rows > 0)
            cuvs_apply_tombstones(ss, index_oid);

        bool heap_mvcc = scan->heapRelation && scan->xs_snapshot &&
            IsMVCCSnapshot(scan->xs_snapshot) &&
            RelationGetForm(scan->heapRelation)->relam == HEAP_TABLE_AM_OID;
        if (!exact_cpu && heap_mvcc && ss->n_results > 0)
            cuvs_legacy_visible_candidates(scan, ss);

        /* Decide before handing any TID to the executor. An invisible result
         * consumes a daemon slot, and appending exact rows later could break
         * ORDER BY or let LIMIT stop before the actual nearest visible row. */
        if (!executor_short_fill && !exact_cpu && ss->n_results < cuvs_k &&
            (ann_short || ss->n_results < before_filter) && heap_mvcc &&
            scan->numberOfKeys == 0 && scan->numberOfOrderBys == 1 &&
            !RelationGetForm(scan->heapRelation)->relrowsecurity &&
            (RelationGetIndexExpressions(scan->indexRelation) == NIL ||
             GetUserId() == scan->heapRelation->rd_rel->relowner) &&
            cuvs_hnsw_exact_predicate_builtin(scan->indexRelation))
        {
            ss->exact = cuvs_hnsw_exact_begin(scan);
            exact_cpu = true;
            cuvs_fb_record(index_oid, CUVS_FB_CAGRA_SHORT_FILL);
        }
        else if (!executor_short_fill && ann_short && ss->n_results < cuvs_k)
        {
            ss->n_results = cuvs_cagra_sql_exact(index_oid, metric, dim, qvec->x, 1,
                                                 cuvs_k, NULL, 0, ss->tids, ss->distances, false);
            exact_cpu = true;
            cuvs_fb_record(index_oid, CUVS_FB_CAGRA_SHORT_FILL);
        }

        /* Record per-search stats for pg_cuvs_last_search_* and EXPLAIN. */
        cuvs_last_latency_us   = latency_us;
        cuvs_last_n_results    = ss->n_results;
        cuvs_last_k_requested  = k;
        cuvs_last_index_oid    = index_oid;
        cuvs_last_metric       = metric;

        if (cuvs_debug && !executor_short_fill)
        {
            static const char * const metric_names[] = {"l2", "cosine", "ip"};
            const char *mname = (metric < 3) ? metric_names[metric] : "?";
            ereport(NOTICE,
                    (errmsg("pg_cuvs: cagra scan oid=%u dim=%d metric=%s "
                            "k=%d n=%d latency_us=%u source=%s",
                            (uint32_t)index_oid, dim, mname,
                            k, ss->n_results, latency_us,
                            exact_cpu ? "heap_exact" : "daemon_candidates")));
        }
    }

    if (ss->cont_active)
        return cuvs_scan_exact_continue_next(scan, ss, false, true);

    if (ss->exact)
    {
        bool found;

        scan->xs_recheck = false;
        scan->xs_recheckorderby = false;
        found = cuvs_hnsw_exact_next(ss->exact, &scan->xs_heaptid,
                                    &scan->xs_orderbyvals[0], &scan->xs_orderbynulls[0]);
        if (!found)
            return false;
        for (int i = 1; i < scan->numberOfOrderBys; i++)
            scan->xs_orderbynulls[i] = true;
        ++ss->cur;
        return true;
    }

    /* Iterate stored results */
    if (ss->cur >= ss->n_results)
        return cuvs_scan_exact_continue_next(scan, ss, false,
                                             ss->n_results >= cuvs_k);

    uint64_t tid     = ss->tids[ss->cur];
    uint32_t blk;
    uint16_t offset;
    cuvs_tid_decode(tid, &blk, &offset);

    ItemPointerSet(&scan->xs_heaptid, blk, offset);
    scan->xs_recheck = true;   /* recheck predicate on heap tuple */

    /* ORDER BY support. Because amcanorderbyop is true, the executor may use
     * IndexNextWithReorder, whose reorder queue reads xs_orderbyvals /
     * xs_orderbynulls for every returned tuple. If we leave them unset they
     * hold uninitialized/stale Datums and cmp_orderbyvals dereferences garbage
     * (segfault, typically on the 2nd scan in a backend once the array holds
     * stale values). Normalize to SQL distance scale (same as page_gettuple)
     * so continuation distances stay on the exact same monotonic scale. */
    if (scan->numberOfOrderBys > 0 && scan->xs_orderbyvals != NULL)
    {
        double distance = cuvs_sql_distance(ss->metric, (double) ss->distances[ss->cur]);
        if (!isnan(distance))
        {
            ss->cont_last_dist = distance;
            ss->cont_has_last_dist = true;
        }
        scan->xs_orderbyvals[0]  = Float8GetDatum(distance);
        scan->xs_orderbynulls[0] = false;
        /* false: trust the daemon's distance + CAGRA's sorted order (like
         * pgvector). The executor then does NOT recompute via
         * EvalOrderByExpressions; results stay in distance order. The values
         * are monotonic with the true <-> distance, so ordering (and recall)
         * is correct without paying a per-tuple recompute. */
        scan->xs_recheckorderby  = false;

        /* We only produce a distance for the first ORDER BY key. If a query
         * supplies more than one (e.g. two <-> operators on this column), mark
         * the rest NULL rather than leaving them holding stale/zero Datums that
         * the executor's reorder comparison would read. */
        for (int i = 1; i < scan->numberOfOrderBys; i++)
            scan->xs_orderbynulls[i] = true;
    }
    ss->cur++;

    return true;
}

/* ----------------------------------------------------------------
 * ADR-073: flat AM amgettuple — exact GPU brute-force scan.
 *
 * DUP-SIBLING(gettuple). A DUPLICATE of cuvs_gettuple. cagra's version passes the cuvs.search_mode GUC
 * to the daemon; flat MUST force brute_force (search_mode = 1) regardless of the
 * GUC — a flat index has no CAGRA graph, so a cagra-mode request would deref a
 * NULL handle on the daemon. Precision comes from the flat index's `precision`
 * reloption (falling back to cuvs.bf_precision). Delta-merge / tombstone freshness
 * is inherited unchanged (verified SOUND in the plan).
 * ---------------------------------------------------------------- */
static bool
flat_gettuple(IndexScanDesc scan, ScanDirection dir)
{
    CuvsScanState *ss = (CuvsScanState *)scan->opaque;
    (void)dir;

    if (!ss->searched)
    {
        ss->searched = true;
        cuvs_count_index_scan(scan);

        Oid index_oid = RelationGetRelid(scan->indexRelation);
        if (!enable_cuvs)
            return false;
        cuvs_breaker_check_scan(scan->indexRelation);   /* UC-2 — see cuvs_gettuple */

        /* #141 backstop — see cuvs_gettuple. */
        if (scan->numberOfOrderBys < 1 || !scan->orderByData)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("flat index does not support unordered scans"),
                     errhint("Use ORDER BY <vector column> <-> <query vector>, "
                             "or drop the index for unordered scans. See issue #141.")));

        /* #150 backstop — see cuvs_gettuple. */
        if (scan->orderByData[0].sk_flags & SK_ISNULL)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("flat index scan does not support a NULL query vector"),
                     errhint("Bind a non-NULL vector, or guard the query with "
                             "IS NOT NULL. See issue #150.")));

        Datum query_datum = scan->orderByData[0].sk_argument;
        PgVector *qvec    = DatumGetPgVector(query_datum);
        int       dim     = (int)qvec->dim;
        int       k       = cuvs_k;  /* GPU top-k; SQL LIMIT applied by executor */

        /* Over-fetch by the pending dead-TID count so tombstone filtering cannot
         * drop the live result below cuvs_k. No-op without tombstones. */
        if (cuvs_max_delta_rows > 0)
        {
            int64_t n_tomb = cuvs_tombstone_count(index_oid);
            if (n_tomb > 0)
                k += (int) Min(n_tomb, (int64_t) cuvs_k);
        }

        ss->tids      = palloc(k * sizeof(uint64_t));
        ss->distances = palloc(k * sizeof(float));

        uint32_t metric = cuvs_index_metric(scan->indexRelation);
        ss->metric = metric;

        uint32_t latency_us = 0;
        int      delta_merged = 0;
        int rc;
        cuvs_identity_oid(index_oid);
        rc = cuvs_ipc_search(
            cuvs_socket_path,
            (uint32_t)MyDatabaseId,
            (uint32_t)index_oid,
            qvec->x,
            dim, k, metric,
            (uint32_t)cuvs_shard_overfetch,
            cuvs_parallel_fanout ? 1 : 0,
            cuvs_cpu_hnsw_fallback ? 1 : 0,
            1u,                                          /* ADR-073: FORCE brute_force */
            cuvs_resolve_flat_precision(scan->indexRelation), /* reloption / GUC */
            (uint32_t)cuvs_bf_batch_wait_us,
            0,   /* cagra_batch_wait_us: this path forces brute_force (ADR-073) */
            (uint32_t)cuvs_delta_search_mode,
            ss->tids,
            ss->distances,
            &ss->n_results,
            &latency_us, false,
            &delta_merged);

        if (rc == CUVS_STATUS_CANCELED)
        {
            CHECK_FOR_INTERRUPTS();
            return false;
        }

        if (rc != CUVS_STATUS_OK)
        {
            cuvs_circuit_record_status_reason((uint32_t)index_oid,
                                              cuvs_circuit_breaker_threshold,
                                              rc,
                                              cuvs_last_admission_reason(),
                                              (int64_t) time(NULL));

            switch (rc)
            {
                case CUVS_STATUS_STALE:
                    cuvs_report_stale(index_oid);
                    break;
                case CUVS_STATUS_NOT_CURRENT:
                    cuvs_report_daemon_not_current(index_oid);
                    break;
                case CUVS_STATUS_METRIC_MISMATCH:
                    ereport(ERROR,
                            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                             errmsg("pg_cuvs: flat index was built with a different "
                                    "distance metric than this query's operator class"),
                             errhint("REINDEX the index to rebuild it with the current metric.")));
                    break;
                case CUVS_STATUS_DIM_MISMATCH:
                    ereport(ERROR,
                            (errcode(ERRCODE_DATA_EXCEPTION),
                             errmsg("pg_cuvs: query vector dimension %d does not "
                                    "match the flat index dimension", dim)));
                    break;
                case CUVS_STATUS_PROTO_MISMATCH:
                    cuvs_report_proto_mismatch(rc);
                    break;
                case CUVS_STATUS_UNAVAILABLE:
                    ereport(ERROR,
                            (errcode(ERRCODE_CONNECTION_FAILURE),
                             errmsg("pg_cuvs: GPU daemon unavailable after planning; "
                                    "connecting to the daemon socket failed"),
                             errhint("The daemon may have stopped or restarted, a running "
                                     "daemon could not be reached, or the socket failed the "
                                     "cuvs.daemon_uid owner check; for a running daemon a "
                                     "\"[cuvs_ipc]\" line in the server log gives the reason. "
                                     "This backend's circuit breaker counts the failure; "
                                     "after cuvs.circuit_breaker_threshold consecutive "
                                     "failures new plans use CPU.")));
                    break;
                case CUVS_STATUS_GPU_SEARCH_FAILED:
                    /* Not a memory shortage: e.g. a CUDA kernel launch error in one
                     * shard. Before this status it was reported as VRAM exhausted. */
                    ereport(ERROR,
                            (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                             errmsg("pg_cuvs: GPU search failed, not for lack of GPU memory; "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend"),
                             errdetail("pg_cuvs_server: %s", cuvs_ipc_last_error()),
                             errhint("The failure is inside the GPU search, so freeing GPU memory, "
                                     "REINDEX or a lower cuvs.k does not help; the pg_cuvs_server "
                                     "log has the full error.")));
                    break;
                case CUVS_STATUS_OOM_FALLBACK:
                    /* I3 (C5): a reload admission rejection carries err_out. */
                    cuvs_report_admission(CUVS_ADMISSION_OBJ_LOAD,
                                          RelationGetRelid(scan->indexRelation),
                                          scan->indexRelation);
                    ereport(ERROR,
                            (errcode(ERRCODE_OUT_OF_MEMORY),
                             errmsg("pg_cuvs: GPU VRAM exhausted; "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend"),
                             errhint("Use WITH (precision='float16'), shard the table, "
                                     "or free VRAM, then REINDEX.")));
                    break;
                case CUVS_STATUS_NOT_FOUND:
                    ereport(ERROR,
                            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                             errmsg("pg_cuvs: flat index not loaded on GPU daemon; "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend"),
                             errhint("REINDEX the index to reload it on the daemon.")));
                    break;
                case CUVS_STATUS_NO_VECTORS:
                    ereport(ERROR,
                            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                             errmsg("pg_cuvs: flat index .vectors sidecar is missing "
                                    "or stale for this index"),
                             errhint("REINDEX the index to (re)build the flat vector "
                                     "store.")));
                    break;
                default:
                    cuvs_report_proto_mismatch(rc);
                    ereport(ERROR,
                            (errcode(ERRCODE_INTERNAL_ERROR),
                             errmsg("pg_cuvs: GPU search failed (status %d); "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend", rc),
                 cuvs_shm_error_detail()));
                    break;
            }
            return false;
        }

        cuvs_circuit_record_success((uint32_t)index_oid);
        ss->cur = 0;

        if (cuvs_max_delta_rows > 0)
        {
            int do_cpu = (cuvs_delta_search_mode == 1)
                      || (cuvs_delta_search_mode == 0 && !delta_merged);
            if (do_cpu)
                cuvs_merge_delta(ss, index_oid, qvec->x, dim, k, metric);
        }

        if (cuvs_max_delta_rows > 0)
            cuvs_apply_tombstones(ss, index_oid);

        cuvs_last_latency_us   = latency_us;
        cuvs_last_n_results    = ss->n_results;
        cuvs_last_k_requested  = k;
        cuvs_last_index_oid    = index_oid;
        cuvs_last_metric       = metric;

        if (cuvs_debug)
        {
            static const char * const metric_names[] = {"l2", "cosine", "ip"};
            const char *mname = (metric < 3) ? metric_names[metric] : "?";
            ereport(NOTICE,
                    (errmsg("pg_cuvs: flat scan oid=%u dim=%d metric=%s "
                            "k=%d n=%d latency_us=%u",
                            (uint32_t)index_oid, dim, mname,
                            k, ss->n_results, latency_us)));
        }
    }

    if (ss->cont_active)
        return cuvs_scan_exact_continue_next(scan, ss, false, true);

    if (ss->cur >= ss->n_results)
        return cuvs_scan_exact_continue_next(scan, ss, false,
                                             ss->n_results >= cuvs_k);

    uint64_t tid     = ss->tids[ss->cur];
    uint32_t blk;
    uint16_t offset;
    cuvs_tid_decode(tid, &blk, &offset);

    ItemPointerSet(&scan->xs_heaptid, blk, offset);
    scan->xs_recheck = true;

    if (scan->numberOfOrderBys > 0 && scan->xs_orderbyvals != NULL)
    {
        double distance = cuvs_sql_distance(ss->metric, (double) ss->distances[ss->cur]);
        if (!isnan(distance))
        {
            ss->cont_last_dist = distance;
            ss->cont_has_last_dist = true;
        }
        scan->xs_orderbyvals[0]  = Float8GetDatum(distance);
        scan->xs_orderbynulls[0] = false;
        scan->xs_recheckorderby  = false;
        for (int i = 1; i < scan->numberOfOrderBys; i++)
            scan->xs_orderbynulls[i] = true;
    }
    ss->cur++;

    return true;
}

static void
cuvs_endscan(IndexScanDesc scan)
{
    CuvsScanState *ss = (CuvsScanState *)scan->opaque;
    cuvs_hnsw_exact_end(ss->exact);
    cuvs_scan_clear_continuation(ss);
#ifdef CUVS_PAGE_FORMAT
    if (ss->page_meta) pfree(ss->page_meta);
    if (ss->page_results) pfree(ss->page_results);
#endif
    if (ss->tids)      pfree(ss->tids);
    if (ss->distances) pfree(ss->distances);
    if (ss->sql_dists) pfree(ss->sql_dists);
    pfree(ss);
    scan->opaque = NULL;
}

/* The marker outlives transaction abort. Notify plans immediately as well:
 * transactional relcache invalidation alone is not sent on rollback. This is
 * only a cache notification, not durable marker publication (see #202). */
static void
cuvs_mark_index_stale(Relation indexRel)
{
    SharedInvalidationMessage msg;

    cuvs_identity_for(RelationGetRelid(indexRel), indexRel);
    (void) cuvs_ipc_mark_stale(cuvs_socket_path,
                              (uint32_t) MyDatabaseId,
                              (uint32_t) RelationGetRelid(indexRel));
    memset(&msg, 0, sizeof(msg));
    msg.rc.id = SHAREDINVALRELCACHE_ID;
    msg.rc.dbId = MyDatabaseId;
    msg.rc.relId = indexRel->rd_index->indrelid;
    SendSharedInvalidMessages(&msg, 1);
    AcceptInvalidationMessages();
}

/* a rebuild that found no rows (TRUNCATE; REINDEX, VACUUM FULL, CLUSTER or a rewriting ALTER TABLE of a table with no live rows)
 * keeps the index's OID, and the daemon still holds the old build under it. Whether a build may answer is decided by its record
 * (cuvs_build_current, entry_current): a rebuild with no rows writes none, so once it commits the old record names the old index
 * relfilenode and the old build is not used, and a rollback gives the old relfilenode back with the old build. What remains is the
 * reclaim: the OID goes on the DROP queue, flagged empty_rebuild, and the commit drops the old build from the daemon (with its files in
 * the daemon's index_dir). A later build of the same OID with rows in the same transaction takes the queued drop back
 * (cuvs_empty_rebuild_cancel). If the drop is not sent (PREPARE TRANSACTION, daemon down) the old build is only not reclaimed until a
 * REINDEX or DROP. */
static void
cuvs_empty_rebuild(Relation indexRel)
{
    Oid           oid = RelationGetRelid(indexRel);
    MemoryContext old;
    CuvsPendingDrop *pd;

    old = MemoryContextSwitchTo(TopMemoryContext);
    pd = (CuvsPendingDrop *) palloc0(sizeof(CuvsPendingDrop));
    pd->oid = oid;
    pd->subid = GetCurrentSubTransactionId();
    pd->empty_rebuild = true;
    cuvs_pending_drops = lappend(cuvs_pending_drops, pd);
    MemoryContextSwitchTo(old);
}

#ifdef CUVS_PAGE_FORMAT
static void
cuvs_page_queue_pin_publication(Relation indexRel)
{
    CuvsCagraMeta meta;
    if (!cuvs_cagra_read_meta(indexRel, &meta) || !meta.index_nonce)
        return;

    MemoryContext old = MemoryContextSwitchTo(TopMemoryContext);
    CuvsPendingDrop *pending = palloc0(sizeof(*pending));
    pending->oid = RelationGetRelid(indexRel);
    pending->subid = GetCurrentSubTransactionId();
    pending->pin_publish_nonce = meta.index_nonce;
    cuvs_pending_drops = lappend(cuvs_pending_drops, pending);
    MemoryContextSwitchTo(old);
}

/* A page-format build with fewer than two rows builds no graph (the daemon records an empty build), and the graphs the daemon
 * holds for the index under its earlier nonce can no longer answer. Unlike the legacy reclaim this frees memory only: the index's
 * files and its empty-build marker stay. A rollback gives the old nonce back with its graphs untouched; a later build with rows in
 * the same transaction takes the request back (cuvs_empty_rebuild_cancel). */
static void
cuvs_page_empty_rebuild(Relation indexRel)
{
    CuvsCagraMeta meta;
    MemoryContext old;
    CuvsPendingDrop *pd;

    if (!cuvs_cagra_read_meta(indexRel, &meta) || meta.index_nonce == 0)
        return;
    old = MemoryContextSwitchTo(TopMemoryContext);
    pd = (CuvsPendingDrop *) palloc0(sizeof(CuvsPendingDrop));
    pd->oid = RelationGetRelid(indexRel);
    pd->subid = GetCurrentSubTransactionId();
    pd->empty_rebuild = true;
    pd->reclaim_nonce = meta.index_nonce;
    cuvs_pending_drops = lappend(cuvs_pending_drops, pd);
    MemoryContextSwitchTo(old);
}
#endif

/* a build of the index with rows replaces what a rebuild with no rows queued: the commit must not drop the new build. */
static void
cuvs_empty_rebuild_cancel(Oid oid)
{
    ListCell *lc;

    foreach(lc, cuvs_pending_drops)
    {
        CuvsPendingDrop *pd = (CuvsPendingDrop *) lfirst(lc);
        if (pd->oid == oid && pd->empty_rebuild)
        {
            pfree(pd);
            cuvs_pending_drops = foreach_delete_current(cuvs_pending_drops, lc);
        }
    }
}

/* Append one {TID, vector} record to the index's .delta sidecar. flock-
 * serialized across backends; positions the record at the canonical offset
 * (sizeof(header) + n_rows*record_bytes) and ftruncates, so a torn tail from a
 * crashed prior append self-heals. Returns true on durable append; false on any
 * error or when the delta has reached cuvs.max_delta_rows (caller then fails
 * closed by marking the index stale). */
static bool
cuvs_delta_append(Relation indexRel, uint64_t tid, const float *vec, int dim,
                  uint32_t metric, const char *pending_dir)
{
    char            path[MAXPGPATH];
    int             fd;
    int             flags = O_RDWR | O_CREAT | PG_BINARY;
    CuvsDeltaHeader hdr;
    off_t           fsize, rec_off;
    size_t          rec_bytes = cuvs_delta_record_bytes((uint32_t) dim);
    bool            ok = false;

    if (pending_dir)
    {
        snprintf(path, sizeof(path), "%s/pending.delta", pending_dir);
        flags |= O_NOFOLLOW;
    }
    else
        cuvs_delta_path(RelationGetRelid(indexRel), path, sizeof(path));

    fd = OpenTransientFile(path, flags);
    if (fd < 0)
        return false;
    /* Serialize concurrent appends from other backends (O_CREAT does not
     * truncate, so racing creators share one file; flock orders the writes). */
    if (flock(fd, LOCK_EX) != 0)
    {
        CloseTransientFile(fd);
        return false;
    }
    /* VACUUM can replace a compacted delta by rename while this backend was
     * waiting on the old inode. Never append to that unlinked file. */
    {
        struct stat fdst, pathst;
        if (fstat(fd, &fdst) == 0 && stat(path, &pathst) == 0
            && (fdst.st_dev != pathst.st_dev || fdst.st_ino != pathst.st_ino))
        {
            flock(fd, LOCK_UN);
            CloseTransientFile(fd);
            fd = OpenTransientFile(path, flags);
            if (fd < 0)
                return false;
            if (flock(fd, LOCK_EX) != 0)
            {
                CloseTransientFile(fd);
                return false;
            }
        }
    }
    /* Sibling artifacts (.cagra/.tids) are 0644; the daemon reads .delta too, so
     * match them rather than the 0600 OpenTransientFile default. Access is gated
     * by the index directory's own permissions (0700 in production), and the
     * vectors are already readable via .cagra. */
    if (!pending_dir)
        (void) fchmod(fd, 0644);

    fsize = lseek(fd, 0, SEEK_END);
    if (fsize < 0)
        goto done;

    if (fsize == 0)
    {
        /* New delta: tie it to the current base build via the .tids body CRC. */
        uint32_t base_crc = 0;
        if (!pending_dir && !cuvs_read_tids_crc(RelationGetRelid(indexRel), &base_crc))
            goto done;   /* no base artifact -> can't establish generation */
        cuvs_delta_header_init(&hdr, (uint32_t) dim, metric, base_crc);
    }
    else if (fsize < (off_t) sizeof(hdr)
             || cuvs_pread_all(fd, 0, &hdr, sizeof(hdr)) != 0
             || hdr.magic != CUVS_DELTA_MAGIC
             || hdr.version != CUVS_DELTA_VERSION
             || hdr.dim != (uint32_t) dim)
    {
        goto done;       /* corrupt / dim drift -> fail closed */
    }

    if (hdr.n_rows >= (int64_t) cuvs_max_delta_rows)
        goto done;       /* cap reached -> caller marks stale, bounds growth */

    if (pending_dir && hdr.n_rows >= (MaxAllocSize - sizeof(hdr)) / rec_bytes)
        goto done;

    /* Write the record at the canonical slot, bump the count, trim torn tail. */
    rec_off = (off_t) sizeof(hdr) + (off_t) hdr.n_rows * (off_t) rec_bytes;
    if (cuvs_pwrite_all(fd, rec_off, &tid, sizeof(tid)) != 0)
        goto done;
    if (cuvs_pwrite_all(fd, rec_off + (off_t) sizeof(tid), vec,
                        (size_t) dim * sizeof(float)) != 0)
        goto done;
    hdr.n_rows++;
    if (cuvs_pwrite_all(fd, 0, &hdr, sizeof(hdr)) != 0)
        goto done;
    if (ftruncate(fd, (off_t) sizeof(hdr) + (off_t) hdr.n_rows * (off_t) rec_bytes) != 0)
        goto done;
    if (pg_fsync(fd) != 0)
        goto done;
    if (pending_dir && fsize == 0 && !cuvs_legacy_pg_sync_dir(pending_dir))
        goto done;
    ok = true;

done:
    flock(fd, LOCK_UN);
    CloseTransientFile(fd);
    return ok;
}

/* Whether the index's build is sharded: a "<db>_<idx>.shards" manifest in its index_dir (the directory the build-identity check
 * reads). One stat, no daemon round trip. */
static bool
cuvs_index_sharded(Relation indexRel)
{
    char        path[MAXPGPATH];
    struct stat st;

    snprintf(path, sizeof(path), "%s/%u_%u.shards",
             cuvs_resolve_index_dir_rel(indexRel), (uint32_t) MyDatabaseId, (uint32_t) RelationGetRelid(indexRel));
    return stat(path, &st) == 0;
}

/* cuvs_index_sharded for a caller that holds only the index OID (also hnsw_export.c). */
bool cuvs_index_sharded_oid(Oid index_oid);
bool
cuvs_index_sharded_oid(Oid index_oid)
{
    Relation r = index_open(index_oid, AccessShareLock);
    bool     sharded = cuvs_index_sharded(r);

    index_close(r, AccessShareLock);
    return sharded;
}

/* A filtered GPU search of a sharded index: the daemon searches each shard without the filter (it refuses the request), so
 * the caller stops here with the reason and the way to a filtering index instead of a bare "search failed (status 1)". */
static void
cuvs_refuse_sharded_filter(Oid index_oid)
{
    char *name = get_rel_name(index_oid);

    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("pg_cuvs: filtered search is not supported on sharded index \"%s\"", name ? name : "?"),
             errdetail("Only a single-GPU CAGRA index filters on the GPU; a sharded one searches each shard without the filter."),
             errhint("To filter on the GPU, rebuild the index as a single-GPU CAGRA index: SET cuvs.shard_count = 1; "
                     "REINDEX INDEX %s;", name ? quote_identifier(name) : "?")));
}

static void
cuvs_refuse_sharded_write(Relation indexRel)
{
    const char *name = RelationGetRelationName(indexRel);

    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("pg_cuvs: sharded index \"%s\" does not accept new rows", name),
             errdetail("Outside a TRUNCATE refill, a sharded CAGRA index is read-only: INSERT, COPY and an UPDATE "
                       "that adds an index entry are refused; DELETE, VACUUM and searches work."),
             errhint("For ongoing writes, rebuild the index as a single-GPU CAGRA index: SET cuvs.shard_count = 1; "
                     "REINDEX INDEX %s;", quote_identifier(name))));
}

/* aminsert fires per inserted/updated row. Phase 3A: record the new vector in
 * the durable .delta sidecar so a query merges it with the base CAGRA results
 * — no rebuild, no stale reroute. The daemon is NOT told stale, so it keeps
 * serving the base search. Fail closed: on any delta error (or the delta cap),
 * mark the index stale so the planner routes to CPU and the row is never lost.
 * DELETE/VACUUM use the tombstone path via ambulkdelete, with stale as the
 * fail-closed fallback when tombstones cannot be recorded safely. */
static bool
cuvs_aminsert(Relation indexRel, Datum *values, bool *isnull,
              ItemPointer heap_tid, Relation heapRel,
              IndexUniqueCheck checkUnique, bool indexUnchanged,
              IndexInfo *indexInfo)
{
    PgVector *vec;
    uint64_t  tid;
    uint32_t  metric;
    Oid       cagra_am;

    (void) heapRel; (void) checkUnique; (void) indexUnchanged; (void) indexInfo;

    if (cuvs_cagra_relation_cache(indexRel)->page_format)
    {
#ifdef CUVS_PAGE_FORMAT
        if (!isnull[0])
        {
            PgVector *value = DatumGetPgVector(values[0]);

            cuvs_cagra_append_pending(indexRel, heap_tid, value->dim, value->x);
        }
        return false;
#else
        cuvs_cagra_require_legacy(indexRel);
#endif
    }

    /* NULL vector: nothing to index (pgvector does not search NULLs either). */
    if (isnull[0])
        return false;

    cagra_am = get_am_oid("cagra", true);
    if (OidIsValid(cagra_am) && indexRel->rd_rel->relam == cagra_am && cuvs_index_dir &&
        strcmp(cuvs_resolve_index_dir_rel(indexRel), cuvs_index_dir) == 0)
    {
        char path[MAXPGPATH], archive[MAXPGPATH];
        struct stat st;
        Oid oid = RelationGetRelid(indexRel);
        snprintf(path, sizeof(path), "%s/.legacy-reindex-%u-%u", cuvs_index_dir, MyDatabaseId, oid);
        if (lstat(path, &st) == 0 || errno != ENOENT)
        {
            CuvsLegacyPendingWrite pending;
            if (!cuvs_legacy_pg_pending_read(oid, &pending))
                ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                errmsg("pg_cuvs: awaiting a legacy REINDEX outcome")));
            if (pending.heap_rfn != heapRel->rd_rel->relfilenode)
            {
                /* Heap was rewritten (e.g. TRUNCATE + INSERT before REINDEX): the
                 * prior-heap build is already mismatched and ignored below. */
            }
            else if (pending.new_rfn != indexRel->rd_rel->relfilenode)
            {
                if (pending.old_sharded)
                {
                    if (cuvs_replay_legacy_reindex(indexRel, cuvs_index_amcache(indexRel)))
                        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                                        errmsg("pg_cuvs: cannot add rows to a sharded legacy generation during REINDEX recovery")));
                }
                else
                {
                    cuvs_legacy_pg_archive(archive, sizeof(archive), oid, pending.xid);
                    snprintf(path, sizeof(path), "%s/sealed", archive);
                    if (lstat(path, &st) == 0 || errno != ENOENT)
                        ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
                                        errmsg("pg_cuvs: legacy REINDEX recovery is publishing")));
                    cuvs_check_untyped_index_dimension(indexRel, heapRel, values[0]);
                    vec = DatumGetPgVector(values[0]);
                    tid = cuvs_tid_encode(ItemPointerGetBlockNumber(heap_tid), ItemPointerGetOffsetNumber(heap_tid));
                    XLogFlush(XactLastRecEnd);
                    if (!cuvs_delta_append(indexRel, tid, vec->x, vec->dim, cuvs_index_metric(indexRel), archive))
                        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                        errmsg("pg_cuvs: could not record a row during legacy REINDEX recovery")));
                    return false;
                }
            }
            else if (!cuvs_build_current_ex(indexRel, false))
                ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                errmsg("pg_cuvs: the new REINDEX generation is unavailable")));
        }
    }
    else if (indexRel->rd_rel->relam == get_am_oid("flat", true) && cuvs_index_dir &&
             strcmp(cuvs_resolve_index_dir_rel(indexRel), cuvs_index_dir) == 0)
    {
        char path[MAXPGPATH];
        struct stat st;
        Oid oid = RelationGetRelid(indexRel);
        snprintf(path, sizeof(path), "%s/.legacy-reindex-%u-%u", cuvs_index_dir, MyDatabaseId, oid);
        if (lstat(path, &st) == 0 || errno != ENOENT)
        {
            CuvsLegacyPendingWrite pending;
            bool have_pending = cuvs_legacy_pg_pending_read(oid, &pending);
            if (have_pending && pending.heap_rfn == heapRel->rd_rel->relfilenode &&
                pending.new_rfn == indexRel->rd_rel->relfilenode)
            {
                /* Same-transaction INSERT after REINDEX on the new generation. */
                if (!cuvs_build_current_ex(indexRel, false))
                    ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                    errmsg("pg_cuvs: the new REINDEX generation is unavailable")));
            }
            else if (have_pending && pending.heap_rfn != heapRel->rd_rel->relfilenode)
            {
                /* Heap was rewritten (e.g. TRUNCATE + INSERT before REINDEX): the
                 * prior-heap build is already mismatched and ignored below. */
            }
            else if (cuvs_replay_legacy_reindex(indexRel, cuvs_index_amcache(indexRel)))
                ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                errmsg("pg_cuvs: awaiting a legacy REINDEX outcome")));
        }
    }

    /* A missing or mismatched record selects heap search. It cannot
     * grant writes to a shard, even if the daemon refused its identity. */
    if (indexRel->rd_indam->amoptions == cuvs_cagra_amoptions)
    {
        uint32 policy = cuvs_index_policy(indexRel);

        if (policy == SHARD_REFILL_MAGIC && !cuvs_build_current_ex(indexRel, false))
            return false;
        if (cuvs_is_shard_policy(policy) || cuvs_legacy_shard_lock(indexRel, indexRel->rd_rel->relfilenode))
            cuvs_refuse_sharded_write(indexRel);
    }

    /* For an unsharded build, the build is not the catalog's index (rebuilt, truncated or rolled back since, or no record): nothing to add to it. The
     * planner takes the heap for this index until REINDEX, which builds from the heap.
     * A build this backend judges current but the daemon refused (DAEMON_REFUSED) is another case: the refusal is this backend's
     * only, other backends add their rows to the build, and it is released without REINDEX once the record changes
     * (cuvs_build_refused). A row dropped here would then be missing from the answers. So the index is marked stale, and every
     * backend and the daemon answer from the heap until REINDEX; if the marker could not be written (the daemon is down), the row
     * goes to the delta like any other insert. */
    if (!cuvs_build_current_ex(indexRel, false))
    {
        Oid oid = RelationGetRelid(indexRel);

        if (cuvs_index_amcache(indexRel)->identity_reason != CUVS_ID_DAEMON_REFUSED)
            return false;
        if (!cuvs_index_is_stale(oid))
            cuvs_mark_index_stale(indexRel);
        if (cuvs_index_is_stale(oid))
            return false;
    }

    cuvs_check_untyped_index_dimension(indexRel, heapRel, values[0]);

    /* Delta disabled (GUC 0): fall back to Phase 2 behavior — mark stale once
     * per relcache life and route to CPU. */
    if (cuvs_max_delta_rows <= 0)
    {
        if (!cuvs_cagra_relation_cache(indexRel)->stale_sent)
        {
            cuvs_mark_index_stale(indexRel);
            /* The stale notification processes relcache invalidations. */
            cuvs_cagra_relation_cache(indexRel)->stale_sent = true;
        }
        return false;
    }

    /* Already stale (delete-driven via ambulkdelete): the planner reroutes to
     * CPU regardless, so don't grow the delta. Leave it until REINDEX. */
    if (cuvs_index_is_stale(RelationGetRelid(indexRel)))
        return false;

    vec    = DatumGetPgVector(values[0]);
    tid    = cuvs_tid_encode(ItemPointerGetBlockNumber(heap_tid),
                             ItemPointerGetOffsetNumber(heap_tid));
    metric = cuvs_index_metric(indexRel);

    /* The extend journal and .delta are outside PostgreSQL's WAL ordering. If
     * one becomes durable before this row's heap insert, a crash can replay no
     * heap tuple at all: the slot is empty rather than dead, VACUUM has nothing
     * to connect to the external entry, and the next row in the slot inherits
     * the dead vector's distance. Make the heap WAL durable first. Recovery
     * then leaves a dead tuple that scans ignore and VACUUM can connect to the
     * entry. This is one flush per row, the price of not WAL-logging the index
     * artifact itself. */
    XLogFlush(XactLastRecEnd);

    /* 3Q: EXTEND path — update the VRAM CAGRA graph in-place via IPC. Only the
     * cagra AM supports extend; flat/ivfpq have no GPU streaming write (the
     * daemon's handle_extend rejects a NULL handle), so they skip the wasted
     * round-trip + misleading "CAGRA index not loaded" rejection and append
     * straight to the delta below. */
    if (cuvs_socket_path && cuvs_socket_path[0] != '\0'
        && OidIsValid(cagra_am) && indexRel->rd_rel->relam == cagra_am)
    {
        int rc;
        cuvs_identity_for(RelationGetRelid(indexRel), indexRel);
        rc = cuvs_ipc_extend(cuvs_socket_path,
                                 (uint32_t) MyDatabaseId,
                                 (uint32_t) RelationGetRelid(indexRel),
                                 vec->x, &tid, 1, (int) vec->dim,
                                 (uint32_t) cuvs_extend_chunk_size,
                                 cuvs_resolve_index_dir_rel(indexRel));
        if (rc == CUVS_STATUS_OK)
            return false;
        if (rc == CUVS_STATUS_STALE)
            ereport(ERROR,
                    (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
                     errmsg("pg_cuvs: cannot insert while CAGRA compaction is pending"),
                     errhint("Complete compaction, or REINDEX if the index is stale, then retry the transaction.")));
        /* BUILD_FAILED / daemon down → fall through to delta. No error is raised, so a segment that could not be
         * allocated is not reported here; drop its message so that it is not attached to a later, unrelated error. */
        (void) cuvs_ipc_take_shm_error();
    }

    if (!cuvs_delta_append(indexRel, tid, vec->x, (int) vec->dim, metric, NULL))
        cuvs_mark_index_stale(indexRel);

    return false;   /* no in-index entry stored */
}

/* The TIDs of the extend journal "<dir>/<db>_<idx>.xlog" that continues the .tids VACUUM read (thdr),
 * in position order: rows EXTEND added since the last save are only there. Returns how many (0: no
 * journal, or one that a save absorbed or another build wrote), or -1 when it cannot be read or is
 * damaged (its rows cannot be seen). *out is palloc'd when the count is positive. */
static int64_t
cuvs_xlog_tids(const char *dir, Oid index_oid, const CuvsTidsHeader *thdr,
              uint64_t **out, int64_t *durable)
{
    char            path[MAXPGPATH];
    int             fd;
    off_t           fsize;
    struct stat     graph_stat;
    unsigned char  *buf;
    CuvsXlogScan    xs;
    size_t          rb = cuvs_xlog_record_bytes(thdr->dim);

    *out = NULL;
    *durable = 0;
    snprintf(path, sizeof(path), "%s/%u_%u.xlog", dir, (uint32_t) MyDatabaseId, (uint32_t) index_oid);
    fd = OpenTransientFile(path, O_RDONLY | PG_BINARY);
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    fsize = lseek(fd, 0, SEEK_END);
    if (fsize <= 0)
    {
        CloseTransientFile(fd);
        return -1;
    }
    buf = (unsigned char *) MemoryContextAllocHuge(CurrentMemoryContext, (Size) fsize);
    if (cuvs_pread_all(fd, 0, buf, (size_t) fsize) != 0)
    {
        CloseTransientFile(fd);
        pfree(buf);
        return -1;
    }
    CloseTransientFile(fd);
    cuvs_xlog_scan(buf, (size_t) fsize, thdr->dim, thdr->metric, thdr->n_vecs, thdr->body_crc32, &xs);
    if (xs.cls == CUVS_XLOG_CORRUPT)
    {
        pfree(buf);
        return -1;
    }
    if (xs.cls != CUVS_XLOG_REPLAY || xs.n_rows == 0)
    {
        pfree(buf);
        return 0;
    }
    snprintf(path, sizeof(path), "%s/%u_%u.cagra", dir, (uint32_t) MyDatabaseId, (uint32_t) index_oid);
    if (stat(path, &graph_stat) != 0 || xs.base_graph_inode != (uint64_t) graph_stat.st_ino)
    {
        pfree(buf);
        return -1;
    }
    *out = (uint64_t *) MemoryContextAllocHuge(CurrentMemoryContext, (Size) xs.n_rows * sizeof(uint64_t));
    for (int64_t i = 0; i < xs.n_rows; i++)
        memcpy(&(*out)[i], buf + sizeof(CuvsXlogHeader) + (size_t) i * rb + 8, sizeof(uint64_t));
    pfree(buf);
    *durable = xs.n_durable;
    return xs.n_rows;
}

/* Remove the daemon's .absorbed beside the tombstone. false when it is there and cannot be removed. */
static bool
cuvs_absorbed_unlink(Oid index_oid)
{
    char path[MAXPGPATH];

    snprintf(path, sizeof(path), "%s/%u_%u.absorbed",
             cuvs_resolve_index_dir(index_oid), (uint32_t) MyDatabaseId, (uint32_t) index_oid);
    return unlink(path) == 0 || errno == ENOENT;
}

/* Remove dead rows from the append-only .delta sidecar. The file is compacted
 * into a temporary file and atomically renamed: readers see either the whole old
 * file or the whole new one, and cuvs_delta_append revalidates the inode after
 * flock so a concurrent insert is never written into the unlinked old file.
 * Returns true when no delta exists or the compaction succeeds. */
static bool
cuvs_delta_vacuum(Oid index_oid,
                  IndexBulkDeleteCallback callback, void *callback_state)
{
    char path[MAXPGPATH], tmpath[MAXPGPATH];
    int fd = -1, tfd = -1;
    CuvsDeltaHeader hdr;
    size_t rec_bytes;
    char *rec = NULL;
    unsigned char *dead = NULL;
    off_t fsize;
    int64_t live = 0;
    bool ok = false, any_dead = false;

    cuvs_delta_path(index_oid, path, sizeof(path));
    snprintf(tmpath, sizeof(tmpath), "%s.vacuum.tmp", path);
    fd = OpenTransientFile(path, O_RDWR | PG_BINARY);
    if (fd < 0)
        return errno == ENOENT;
    if (flock(fd, LOCK_EX) != 0)
        goto done;
    fsize = lseek(fd, 0, SEEK_END);
    if (fsize == 0)
    {
        ok = true;
        goto done;
    }
    if (fsize < (off_t) sizeof(hdr)
        || cuvs_pread_all(fd, 0, &hdr, sizeof(hdr)) != 0
        || hdr.magic != CUVS_DELTA_MAGIC || hdr.version != CUVS_DELTA_VERSION
        || cuvs_delta_validate(&hdr, (int64_t) fsize - (int64_t) sizeof(hdr)) != 0)
        goto done;
    {
        uint32_t base_crc;
        if (!cuvs_read_tids_crc(index_oid, &base_crc) || base_crc != hdr.base_tids_crc32)
            goto done;
    }
    rec_bytes = cuvs_delta_record_bytes(hdr.dim);
    if (hdr.n_rows == 0)
    {
        ok = true;
        goto done;
    }

    dead = (unsigned char *) palloc0(((size_t) hdr.n_rows + 7) / 8);
    rec = (char *) palloc(rec_bytes);
    for (int64_t i = 0; i < hdr.n_rows; i++)
    {
        uint64_t tid;
        uint32_t blk;
        uint16_t off;
        ItemPointerData iptr;

        if (cuvs_pread_all(fd, (off_t) sizeof(hdr) + (off_t) i * (off_t) rec_bytes,
                           rec, rec_bytes) != 0)
            goto done;
        memcpy(&tid, rec, sizeof(tid));
        cuvs_tid_decode(tid, &blk, &off);
        ItemPointerSet(&iptr, blk, off);
        if (callback(&iptr, callback_state))
        {
            dead[i / 8] |= (unsigned char) (1u << (i % 8));
            any_dead = true;
        }
        else
            live++;
    }
    if (!any_dead)
    {
        ok = true;
        goto done;
    }

    tfd = OpenTransientFile(tmpath, O_RDWR | O_CREAT | O_TRUNC | PG_BINARY);
    if (tfd < 0)
        goto done;
    (void) fchmod(tfd, 0644);
    hdr.n_rows = live;
    if (cuvs_pwrite_all(tfd, 0, &hdr, sizeof(hdr)) != 0)
        goto done;
    {
        int64_t out = 0;
        int64_t old_rows = ((int64_t) fsize - (int64_t) sizeof(hdr)) / (int64_t) rec_bytes;

        for (int64_t i = 0; i < old_rows; i++)
        {
            if (dead[i / 8] & (unsigned char) (1u << (i % 8)))
                continue;
            if (cuvs_pread_all(fd, (off_t) sizeof(hdr) + (off_t) i * (off_t) rec_bytes,
                               rec, rec_bytes) != 0)
                goto done;
            if (cuvs_pwrite_all(tfd, (off_t) sizeof(hdr) + (off_t) out * (off_t) rec_bytes,
                                rec, rec_bytes) != 0)
                goto done;
            out++;
        }
    }
    if (pg_fsync(tfd) != 0)
        goto done;
    CloseTransientFile(tfd);
    tfd = -1;
    if (rename(tmpath, path) != 0)
        goto done;
    {
        char dirbuf[MAXPGPATH];
        char *slash;
        int dfd;
        strlcpy(dirbuf, path, sizeof(dirbuf));
        slash = strrchr(dirbuf, '/');
        if (slash)
            *slash = '\0';
        dfd = open(dirbuf, O_RDONLY);
        if (dfd >= 0)
        {
            (void) fsync(dfd);
            close(dfd);
        }
    }
    ok = true;

done:
    if (!ok)
        unlink(tmpath);
    if (tfd >= 0)
        CloseTransientFile(tfd);
    if (fd >= 0)
    {
        flock(fd, LOCK_UN);
        CloseTransientFile(fd);
    }
    if (rec)
        pfree(rec);
    if (dead)
        pfree(dead);
    return ok;
}

/* Before VACUUM adds to a .tombstone: drop one a compaction left behind after saving its records away
 * (cuvs_tombstone_absorbed, then its .absorbed too), and one whose bounds are positions of an earlier
 * numbering (a compaction or a build absorbed its records and the file stayed behind). With no
 * tombstone, an .absorbed left by an end of the daemon between its two unlinks is removed, so it never
 * names the tombstone VACUUM starts now. base_tids is the body of the .tids VACUUM read, n_xlog the
 * journal rows that continue it. Returns false when it cannot tell (caller marks stale). */
static bool
cuvs_tombstone_begin(Relation indexRel, const CuvsTidsHeader *thdr, const uint64_t *base_tids,
                     int64_t n_xlog)
{
    Oid                  index_oid = RelationGetRelid(indexRel);
    char                 path[MAXPGPATH];
    int                  fd;
    CuvsTombstoneHeader  hdr;
    bool                 ok = true;

    cuvs_tombstone_path(index_oid, path, sizeof(path));
    fd = OpenTransientFile(path, O_RDWR | PG_BINARY);
    if (fd < 0)
        return errno == ENOENT && cuvs_absorbed_unlink(index_oid);
    if (flock(fd, LOCK_EX) != 0)
    {
        CloseTransientFile(fd);
        return false;
    }
    if (cuvs_pread_all(fd, 0, &hdr, sizeof(hdr)) == 0
        && hdr.magic == CUVS_TOMBSTONE_MAGIC && hdr.version == CUVS_TOMBSTONE_VERSION)
    {
        if (cuvs_tombstone_absorbed(cuvs_absorbed_read(index_oid), thdr->body_crc32, n_xlog))
            ok = unlink(path) == 0 && cuvs_absorbed_unlink(index_oid);
        else if (!cuvs_tombstone_positions_hold(&hdr, base_tids, thdr->n_vecs))
            ok = unlink(path) == 0;
    }
    flock(fd, LOCK_UN);
    CloseTransientFile(fd);
    return ok;
}

/* Phase 3A-4: append a single dead TID to the .tombstone sidecar, with bound as the position below
 * which its items are dead (0: none). thdr is the .tids VACUUM read; a new file is started on it.
 * Returns true on success, false on any failure (caller marks stale). */
static bool
cuvs_tombstone_append(Relation indexRel, uint64_t tid, TransactionId delete_xid,
                      const CuvsTidsHeader *thdr, int64_t bound)
{
    char                 path[MAXPGPATH];
    int                  fd;
    CuvsTombstoneHeader  hdr;
    off_t                fsize, rec_off;
    CuvsTombstoneRecord  rec;
    bool                 ok = false;

    cuvs_tombstone_path(RelationGetRelid(indexRel), path, sizeof(path));
    fd = OpenTransientFile(path, O_RDWR | O_CREAT | PG_BINARY);
    if (fd < 0) return false;
    if (flock(fd, LOCK_EX) != 0) { CloseTransientFile(fd); return false; }
    (void) fchmod(fd, 0644);

    fsize = lseek(fd, 0, SEEK_END);
    if (fsize < 0) goto done;

    if (fsize == 0)
    {
        cuvs_tombstone_header_init(&hdr, thdr->body_crc32);
        hdr.base_n_vecs = (uint64_t) thdr->n_vecs;
    }
    else if (fsize < (off_t) sizeof(hdr)
             || cuvs_pread_all(fd, 0, &hdr, sizeof(hdr)) != 0
             || hdr.magic != CUVS_TOMBSTONE_MAGIC
             || hdr.version != CUVS_TOMBSTONE_VERSION)
    {
        goto done;
    }

    if (hdr.n_entries >= (int64_t) cuvs_max_delta_rows)
        goto done;

    rec.tid        = tid;
    rec.delete_xid = cuvs_tombstone_xid_word((uint32_t) delete_xid, bound);
    rec_off = (off_t) sizeof(hdr) + (off_t) hdr.n_entries * (off_t) sizeof(rec);

    if (cuvs_pwrite_all(fd, rec_off, &rec, sizeof(rec)) != 0)
        goto done;
    hdr.n_entries++;
    if (cuvs_pwrite_all(fd, 0, &hdr, sizeof(hdr)) != 0)
        goto done;
    if (ftruncate(fd, (off_t) sizeof(hdr) + (off_t) hdr.n_entries * (off_t) sizeof(rec)) != 0)
        goto done;
    if (pg_fsync(fd) != 0)
        goto done;
    ok = true;

done:
    flock(fd, LOCK_UN);
    CloseTransientFile(fd);
    return ok;
}

/* One message per compaction and index, nothing when there was nothing to
 * compact (width_after 0). A WARNING also reaches the server log from
 * autovacuum. Legacy and page-format compaction share these texts. */
static void
cuvs_report_compact_width(Relation indexRel, bool keep_width, int graph_degree,
                          int intermediate_graph_degree, uint32_t width_before, uint32_t width_after)
{
    if (width_after == 0)
        return;
    if (keep_width)
        ereport(WARNING,
                (errmsg("pg_cuvs: compaction of index \"%s\" kept graph width %u: "
                        "intermediate_graph_degree (%d) is below graph_degree (%d)",
                        RelationGetRelationName(indexRel), width_after,
                        intermediate_graph_degree, graph_degree),
                 errhint("Set intermediate_graph_degree to at least graph_degree with "
                         "ALTER INDEX ... SET; the next compaction or REINDEX then "
                         "builds the graph at graph_degree.")));
    /* Only a move to the configured width (an ALTERed graph_degree, or
     * a graph an earlier version compacted to 64): cuVS also narrows the
     * graph below the row count, which is no setting change. */
    else if (width_before > 0 && width_before != width_after &&
             width_after == (uint32_t) graph_degree)
        ereport(NOTICE,
                (errmsg("pg_cuvs: compaction rebuilt index \"%s\" at graph width %u (was %u)",
                        RelationGetRelationName(indexRel), width_after, width_before),
                 errdetail("The index's graph_degree is %d. The graph's GPU memory "
                           "changes with its width.", graph_degree)));
}

/* #261: COMPACT for a legacy index. cagra::merge rebuilds the kept rows, so a
 * CAGRA index sends its graph_degree and intermediate_graph_degree reloptions
 * for the rebuild; without them the merge used the cuVS defaults (64, 128).
 * Unlike the build resolver this does not raise an error, since VACUUM calls
 * it: reloptions that CREATE INDEX would reject (intermediate below
 * graph_degree, possible after ALTER INDEX ... SET) send 0, the daemon keeps
 * the resident graph's width, and a WARNING says so. A width change (e.g.
 * after ALTER INDEX ... SET (graph_degree)) gets a NOTICE. Other AMs (ivfpq, flat) have different
 * rd_options layouts and send 0 (they have no CAGRA graph to rebuild). */
bool
cuvs_index_is_ivfpq(Relation indexRel)
{
    return indexRel != NULL && indexRel->rd_indam != NULL &&
           indexRel->rd_indam->amoptions == cuvs_ivfpq_amoptions;
}

static int
cuvs_compact_rel(Relation indexRel, Oid index_oid)
{
    int      graph_degree = 0;
    int      intermediate_graph_degree = 0;
    uint32_t build_algo = CUVS_CAGRA_BUILD_AUTO;
    bool     keep_width = false;
    uint32_t width_before = 0;
    uint32_t width_after = 0;
    int      rc;

    /* The daemon compacts one CAGRA graph; for a sharded or IVF-PQ index it answered "not loaded", which every caller
     * took as nothing to do. Say so instead, once per compaction. */
    if (cuvs_index_is_ivfpq(indexRel))
    {
        ereport(NOTICE,
                (errmsg("pg_cuvs: IVF-PQ index \"%s\" is not compacted", RelationGetRelationName(indexRel)),
                 errdetail("Compaction rebuilds one single-GPU CAGRA graph; an IVF-PQ index is not compacted in place."),
                 errhint("REINDEX INDEX %s rebuilds the IVF-PQ index without deleted rows.",
                         quote_identifier(RelationGetRelationName(indexRel)))));
        return CUVS_STATUS_OK;
    }
    if (cuvs_index_sharded(indexRel))
    {
        ereport(NOTICE,
                (errmsg("pg_cuvs: sharded index \"%s\" is not compacted", RelationGetRelationName(indexRel)),
                 errdetail("Compaction rebuilds one CAGRA graph; a sharded index keeps its deleted rows as "
                           "tombstones, which searches skip."),
                 errhint("REINDEX INDEX %s removes the tombstones.",
                         quote_identifier(RelationGetRelationName(indexRel)))));
        return CUVS_STATUS_OK;
    }

    if (indexRel->rd_indam->amoptions == cuvs_cagra_amoptions)
        cuvs_cagra_reloption_build_params(indexRel, &graph_degree,
                                          &intermediate_graph_degree, &build_algo);
    if (intermediate_graph_degree < graph_degree)
        keep_width = true;
    /* build_algo is not sent: compaction keeps cuVS's auto builder. */
    cuvs_identity_for(index_oid, indexRel);
    rc = cuvs_ipc_compact(cuvs_socket_path,
                          (uint32_t) MyDatabaseId,
                          (uint32_t) index_oid,
                          cuvs_resolve_index_dir_rel(indexRel),
                          keep_width ? 0 : (uint32_t) graph_degree,
                          keep_width ? 0 : (uint32_t) intermediate_graph_degree,
                          &width_before, &width_after);
    /* A compaction ran when the daemon reports the width it built. */
    if (rc == CUVS_STATUS_OK)
        cuvs_report_compact_width(indexRel, keep_width, graph_degree,
                                  intermediate_graph_degree, width_before, width_after);
    return rc;
}

#ifdef CUVS_CAGRA_FOLD_ENABLED
/* A page-format compaction rebuild takes the same widths as cuvs_compact_rel. */
void
cuvs_cagra_compact_width_params(Relation index, int *degree, int *intermediate, bool *keep_width)
{
    uint32_t build_algo;

    cuvs_cagra_reloption_build_params(index, degree, intermediate, &build_algo);
    *keep_width = *intermediate < *degree;
}

void
cuvs_cagra_report_compact_width(Relation index, bool keep_width, int degree,
                                int intermediate, uint32 width_before, uint32 width_after)
{
    cuvs_report_compact_width(index, keep_width, degree, intermediate, width_before, width_after);
}
#endif

static void
cuvs_vacuum_settle_legacy_reindex(Relation indexRel)
{
    Oid index_oid = RelationGetRelid(indexRel);
    char intent_path[MAXPGPATH];
    struct stat intent_st;

    if (!cuvs_am_has_daemon_entry(indexRel->rd_rel->relam) || !cuvs_index_dir || !cuvs_index_dir[0] ||
        strcmp(cuvs_resolve_index_dir_rel(indexRel), cuvs_index_dir) != 0)
        return;
    snprintf(intent_path, sizeof(intent_path), "%s/.legacy-reindex-%u-%u",
             cuvs_index_dir, MyDatabaseId, index_oid);
    if ((lstat(intent_path, &intent_st) == 0 || errno != ENOENT) &&
        cuvs_replay_legacy_reindex(indexRel, cuvs_index_amcache(indexRel)))
    {
        /* VACUUM always runs outside a transaction block, so cuvs_heap_rfn_of()
         * is a committed heap relfilenode. If a committed TRUNCATE/heap rewrite
         * (e.g. while the daemon was down) moved the table past the intent's
         * heap relfilenode, discard the obsolete intent now instead of
         * permanently blocking VACUUM / autovacuum. */
        uint32_t cur_heap = cuvs_heap_rfn_of(indexRel);
        CuvsLegacyPendingWrite prior;
        bool have_prior = cuvs_legacy_pg_pending_read(index_oid, &prior);
        if (cur_heap != 0 && have_prior && prior.heap_rfn != cur_heap)
        {
            if (cuvs_ipc_legacy_reindex(cuvs_socket_path, CUVS_LEGACY_REINDEX_DISCARD,
                                        MyDatabaseId, index_oid,
                                        indexRel->rd_rel->relfilenode, cur_heap,
                                        prior.xid, GetSystemIdentifier(),
                                        NULL, 0) == CUVS_STATUS_OK)
            {
                cuvs_legacy_pg_clear(index_oid, prior.xid);
                return;
            }
        }
        else if (cur_heap != 0 && !have_prior)
        {
            char rec_path[MAXPGPATH];
            unsigned saved_heap = 0, saved_table = 0, saved_index = 0;
            FILE *rec;
            snprintf(rec_path, sizeof(rec_path), "%s/%u_%u.relfilenode",
                     cuvs_index_dir, MyDatabaseId, index_oid);
            rec = fopen(rec_path, "r");
            if (rec)
            {
                int cnt = fscanf(rec, "%u %u %u", &saved_heap, &saved_table, &saved_index);
                fclose(rec);
                if (cnt == 3 && saved_heap != cur_heap &&
                    cuvs_ipc_legacy_reindex(cuvs_socket_path, CUVS_LEGACY_REINDEX_DISCARD,
                                            MyDatabaseId, index_oid,
                                            indexRel->rd_rel->relfilenode, cur_heap,
                                            0, GetSystemIdentifier(),
                                            NULL, 0) == CUVS_STATUS_OK)
                    return;
            }
        }
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_cuvs: cannot vacuum while legacy REINDEX recovery is pending"),
                 errhint("Ensure the pg_cuvs daemon is running and retry VACUUM after legacy REINDEX recovery completes.")));
    }
}

/* ambulkdelete: Phase 3A-4 records dead TIDs as tombstones instead of
 * unconditionally marking stale. Falls back to mark-stale if tombstone
 * append fails or exceeds the cap. */
static IndexBulkDeleteResult *
cuvs_ambulkdelete(IndexVacuumInfo *info, IndexBulkDeleteResult *stats,
                  IndexBulkDeleteCallback callback, void *callback_state)
{
    Relation    indexRel = info->index;
    Oid         index_oid = RelationGetRelid(indexRel);
    bool        all_ok = true;
    if (cuvs_cagra_has_pages(info->index))
    {
#ifdef CUVS_PAGE_FORMAT
        return cuvs_cagra_page_bulkdelete(info, stats, callback, callback_state);
#else
        cuvs_cagra_require_legacy(info->index);
#endif
    }

    cuvs_vacuum_settle_legacy_reindex(indexRel);


    if (stats == NULL)
        stats = (IndexBulkDeleteResult *) palloc0(sizeof(IndexBulkDeleteResult));

    if (cuvs_max_delta_rows <= 0)
    {
        cuvs_mark_index_stale(indexRel);
        return stats;
    }

    if (cuvs_index_is_stale(index_oid))
        return stats;

    {
        char            tids_path[MAXPGPATH];
        const char     *dir = cuvs_resolve_index_dir_rel(indexRel);
        FILE           *f = NULL;
        CuvsTidsHeader  thdr;
        uint64_t       *base_tids = NULL;
        uint64_t       *xlog_tids = NULL;
        int64_t         n_xlog = 0;
        int64_t         n_durable = 0;
        int64_t         n_total_vecs = 0;
        bool            have = false;

        snprintf(tids_path, sizeof(tids_path), "%s/%u_%u.tids",
                 dir, (uint32_t) MyDatabaseId, (uint32_t) index_oid);
        /* The rows on disk: the .tids and the extend journal that continues it. A save between the
         * two reads writes a new .tids and removes the journal, so read again when the .tids changed. */
        for (int attempt = 0; attempt < 3 && !have; attempt++)
        {
            uint32_t crc_now;

            if (f)
                FreeFile(f);
            free(base_tids);
            base_tids = NULL;
            if (xlog_tids)
                pfree(xlog_tids);
            xlog_tids = NULL;
            f = AllocateFile(tids_path, PG_BINARY_R);
            if (!f || cuvs_tids_read(f, &thdr, &base_tids) != 0)
                break;
            n_xlog = cuvs_xlog_tids(dir, index_oid, &thdr, &xlog_tids, &n_durable);
            have = n_xlog >= 0 && cuvs_read_tids_crc(index_oid, &crc_now)
                   && crc_now == thdr.body_crc32;
        }
        if (have)
        {
            TransactionId delete_xid = GetCurrentTransactionId();
            /* Only positions in the durable prefix survive a refused EXTEND
             * or power loss. Refuse to free a slot whose dead graph entry
             * still lacks a durable position, even with the daemon down. */
            int64_t       bound = thdr.n_vecs + n_durable;

            n_total_vecs = thdr.n_vecs + n_xlog;
            if (bound > (int64_t) UINT32_MAX)
                bound = 0;                      /* cannot be recorded: remove by TID */
            all_ok = cuvs_tombstone_begin(indexRel, &thdr, base_tids, n_xlog);
            for (int64_t i = 0; all_ok && i < thdr.n_vecs + n_xlog; i++)
            {
                uint64_t tid = i < thdr.n_vecs ? base_tids[i] : xlog_tids[i - thdr.n_vecs];
                uint32_t blk;
                uint16_t off;
                ItemPointerData iptr;

                cuvs_tid_decode(tid, &blk, &off);
                ItemPointerSet(&iptr, blk, off);

                if (callback(&iptr, callback_state))
                {
                    if (i >= thdr.n_vecs + n_durable)
                    {
                        free(base_tids);
                        ereport(ERROR,
                                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                 errmsg("pg_cuvs: cannot vacuum an unconfirmed extend journal position"),
                                 errhint("Retry VACUUM after the journal is synced or rebuild the index.")));
                    }
                    stats->tuples_removed += 1;
                    if (!cuvs_tombstone_append(indexRel, tid, delete_xid, &thdr, bound))
                    {
                        all_ok = false;
                        break;
                    }
                }
            }
            free(base_tids);
            if (xlog_tids)
                pfree(xlog_tids);

            /* 3Q: advisory auto-compact when dead ratio >= threshold. Sharded and IVF-PQ indexes are not compacted;
             * amvacuumcleanup says so once per VACUUM. */
            if (all_ok && cuvs_compact_delete_ratio > 0 &&
                !cuvs_index_sharded(indexRel) && !cuvs_index_is_ivfpq(indexRel) &&
                n_total_vecs > 0 && cuvs_socket_path && cuvs_socket_path[0] != '\0' &&
                (double) stats->tuples_removed / (double) n_total_vecs
                    >= cuvs_compact_delete_ratio)
            {
                (void) cuvs_compact_rel(indexRel, index_oid);
                cuvs_report_build_notice(index_oid);
            }
        }
        else
        {
            free(base_tids);
            /* A stale notification requires the daemon. If this journal
             * becomes readable again on restart, its unseen TIDs can still
             * be replayed. Leave the heap slots unavailable for reuse. */
            if (n_xlog < 0)
                ereport(ERROR,
                        (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                         errmsg("pg_cuvs: cannot read the extend journal for VACUUM"),
                         errhint("Restore access to the journal or rebuild the index.")));
            all_ok = false;
        }
        if (f) FreeFile(f);
    }

    /* .delta rows have no graph position, so tombstones cannot distinguish a
     * dead row in a heap slot from a live row that later reuses that slot.
     * Remove dead delta rows themselves while VACUUM still knows which TID is
     * dead. */
    if (!cuvs_delta_vacuum(index_oid, callback, callback_state))
        all_ok = false;

    if (!all_ok)
        cuvs_mark_index_stale(indexRel);

    return stats;
}

/* amvacuumcleanup runs once per index after VACUUM (and autovacuum), and also
 * from ANALYZE (and autoanalyze) with info->analyze_only set. After a VACUUM,
 * an index that has a .tombstone file is sent COMPACT (69f31f3), which purges
 * the tombstoned vectors; failure is ignored (the tombstone stays and the
 * bitset filter keeps covering the dead rows). An ANALYZE does no index work,
 * as in btree: it returns before any compaction (cuvs_vacuum_policy.h).
 * cuvs.auto_compact does not gate this; it controls the background REINDEX on
 * delta growth. Returns stats unchanged (NULL when no ambulkdelete ran). The
 * handler must exist: without it VACUUM errors with "function amvacuumcleanup
 * is not defined" on any table that has one of these indexes. */
static IndexBulkDeleteResult *
cuvs_amvacuumcleanup(IndexVacuumInfo *info, IndexBulkDeleteResult *stats)
{
    Relation indexRel  = info->index;
    Oid      index_oid = RelationGetRelid(indexRel);
    char     tpath[MAXPGPATH];
    struct   stat st;

    if (info->analyze_only)
        return stats;

    if (cuvs_cagra_has_pages(info->index))
    {
#ifdef CUVS_PAGE_FORMAT
        return cuvs_cagra_page_vacuumcleanup(info, stats);
#else
        cuvs_cagra_require_legacy(info->index);
#endif
    }

    cuvs_vacuum_settle_legacy_reindex(indexRel);


    if (!cuvs_vacuum_cleanup_considers_compact(info->analyze_only,
                                               cuvs_socket_path && cuvs_socket_path[0] != '\0'))
        return stats;
    if (!cuvs_index_is_stale(index_oid))
    {
        cuvs_tombstone_path(index_oid, tpath, sizeof(tpath));
        if (stat(tpath, &st) == 0)
        {
            (void) cuvs_compact_rel(indexRel, index_oid);
            cuvs_report_build_notice(index_oid);
        }
    }
    return stats;
}

/* ----------------------------------------------------------------
 * 3P: IVF-PQ Access Method
 *
 * ivfpq_ambuild  — scans the heap and builds an IVF-PQ index via the daemon.
 * ivfpq_gettuple — runs one IVF-PQ search on first call, iterates results.
 * ivfpq_aminsert — allow heap-only refills after TRUNCATE.
 *
 * Scan state is the same CuvsScanState used by CAGRA (compatible allocation).
 * cuvs_beginscan and cuvs_endscan are reused directly.
 * ---------------------------------------------------------------- */
static IndexBuildResult *
ivfpq_ambuild(Relation heapRel, Relation indexRel, IndexInfo *indexInfo)
{
    IndexBuildResult *result = palloc0(sizeof(IndexBuildResult));
    CuvsBuildState    bs;
    double            reltuples = 0.0;
    bool              is_create = cuvs_ambuild_is_create(indexRel);

    memset(&bs, 0, sizeof(bs));
    bs.metric     = cuvs_index_metric(indexRel);
    bs.cap_bytes  = cuvs_effective_build_cap_bytes(true, bs.cap_basis, sizeof(bs.cap_basis));
    bs.corpus.kind = CORPUS_HEAP;
    bs.corpus.fd   = -1;

    /* Read IVF-PQ build params from index reloptions (or defaults). */
    CuvsIvfPqOptions *opts = (CuvsIvfPqOptions *) indexRel->rd_options;
    uint32_t n_lists = opts ? (uint32_t)opts->n_lists : 1024;
    uint32_t pq_bits = opts ? (uint32_t)opts->pq_bits : 8;
    uint32_t pq_dim  = opts ? (uint32_t)opts->pq_dim  : 0;

    PG_TRY();
    {
        reltuples = table_index_build_scan(
            heapRel, indexRel, indexInfo,
            true, true,
            cuvs_build_callback, &bs, NULL);

        if (bs.n_vecs > 0)
        {
            uint32_t table_oid   = (uint32_t) RelationGetRelid(heapRel);
            uint32_t relfilenode = (uint32_t) heapRel->rd_rel->relfilenode;

            int rc;
            cuvs_prepare_legacy_build(heapRel, indexRel, RelationGetRelid(indexRel), indexInfo->ii_Concurrent);
            cuvs_identity_for(RelationGetRelid(indexRel), indexRel);
            rc = cuvs_ipc_build_ivfpq(
                cuvs_socket_path,
                (uint32_t) MyDatabaseId,
                (uint32_t) RelationGetRelid(indexRel),
                bs.vectors,
                (const uint64_t *) bs.tids,
                bs.n_vecs,
                bs.dim,
                bs.metric,
                cuvs_resolve_index_dir_rel(indexRel),
                table_oid,
                relfilenode,
                n_lists, pq_bits, pq_dim);

            cuvs_report_build_notice(RelationGetRelid(indexRel));
            if (rc == CUVS_STATUS_CANCELED) CHECK_FOR_INTERRUPTS();

            if (rc != CUVS_STATUS_OK)
            {
                const char *hint;
                switch (rc)
                {
                    case CUVS_STATUS_UNAVAILABLE:
                        hint = "pg_cuvs_server is not reachable. Start it and retry "
                               "CREATE INDEX, or use pgvector HNSW.";
                        break;
                    case CUVS_STATUS_OOM_FALLBACK:
                        hint = "GPU VRAM exhausted. Free VRAM and retry CREATE INDEX.";
                        break;
                    default:
                        hint = "Check pg_cuvs_server logs for details.";
                        break;
                }
                cuvs_report_proto_mismatch(rc);
                if (rc == CUVS_STATUS_OOM_FALLBACK)
                    cuvs_report_admission(CUVS_ADMISSION_OBJ_IVFPQ,
                                          RelationGetRelid(indexRel), NULL);
                ereport(ERROR,
                        (errcode(ERRCODE_INTERNAL_ERROR),
                         errmsg("pg_cuvs: IVF-PQ BUILD failed (status %d); "
                                "CREATE INDEX aborted", rc),
                         errhint("%s", hint),
                 cuvs_shm_error_detail()));
            }
        }
    }
    PG_FINALLY();
    {
        if (bs.vectors)
            free(bs.vectors);
        if (bs.tids)
            free(bs.tids);
    }
    PG_END_TRY();

    result->heap_tuples  = reltuples;
    result->index_tuples = (double) bs.n_vecs;
    if (bs.n_vecs == 0)
    {
        bool   is_truncate = cuvs_ambuild_is_truncate(heapRel, indexRel, indexInfo, is_create);
        uint32 prior_policy = cuvs_take_truncate_policy(RelationGetRelid(indexRel),
                                                        indexRel->rd_locator);

        if (is_truncate && !cuvs_index_storage_owned_by_subxact(indexRel))
        {
            if (prior_policy != 0)
                cuvs_write_policy_page(indexRel, prior_policy, MAIN_FORKNUM);
            RelationSetNewRelfilenumber(indexRel, indexRel->rd_rel->relpersistence);
        }

        cuvs_empty_rebuild(indexRel);   /* nothing built: the old build is reclaimed at commit */
        cuvs_record_empty_in_place(heapRel, indexRel);   /* an in-place TRUNCATE empties the build: say so in its record */
        if (is_truncate)
            cuvs_write_policy_page(indexRel, IVFPQ_REFILL_MAGIC, MAIN_FORKNUM);
    }
    else
    {
        cuvs_empty_rebuild_cancel(RelationGetRelid(indexRel));
        cuvs_write_build_record(heapRel, indexRel);   /* ivfpq wrote no record before; without one its build is not used */
        cuvs_tombstone_unlink(RelationGetRelid(indexRel));
    }
    return result;
}

static void
ivfpq_ambuildempty(Relation indexRel)
{
    (void)indexRel;
}

static bool
ivfpq_aminsert(Relation indexRel, Datum *values, bool *isnull,
               ItemPointer ht_ctid, Relation heapRel,
               IndexUniqueCheck checkUnique,
               bool indexUnchanged, IndexInfo *indexInfo)
{
    const char *name;
    const char *qname;

    /* The planner already excludes this generation by build identity. */
    if (cuvs_index_policy(indexRel) == IVFPQ_REFILL_MAGIC && !cuvs_build_current_ex(indexRel, false))
        return false;

    name = RelationGetRelationName(indexRel);
    qname = quote_qualified_identifier(get_namespace_name(RelationGetNamespace(indexRel)), name);

    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("pg_cuvs: IVF-PQ index \"%s\" does not accept new rows", name),
             errdetail("Outside a TRUNCATE refill, an IVF-PQ index is read-only: INSERT, COPY and an UPDATE "
                       "that adds an index entry are refused; DELETE, VACUUM and searches work."),
             errhint("Use REINDEX INDEX %s to rebuild from existing rows. "
                     "For ongoing writes, replace this index with a single-GPU CAGRA index, "
                     "or build a replacement pgvector IVFFlat index with pg_cuvs_build_ivfflat(...) "
                     "and then DROP INDEX %s (see docs/reference.md).",
                     qname, qname)));
    return false;
}

static void
ivfpq_rescan(IndexScanDesc scan, ScanKey keys, int nkeys,
             ScanKey orderbys, int norderbys)
{
    /* Identical to cuvs_rescan — resets scan state for a new query vector. */
    CuvsScanState *ss = (CuvsScanState *)scan->opaque;
    cuvs_hnsw_exact_end(ss->exact);
    ss->exact = NULL;
    cuvs_scan_clear_continuation(ss);
    ss->searched  = false;
    ss->cur       = 0;
    ss->n_results = 0;

    if (ss->tids)      { pfree(ss->tids);      ss->tids      = NULL; }
    if (ss->distances) { pfree(ss->distances);  ss->distances = NULL; }
    if (ss->sql_dists) { pfree(ss->sql_dists);  ss->sql_dists = NULL; }
    ss->ivfpq_flags    = 0;
    ss->ivfpq_dim      = 0;
    ss->sql_sorted_end = 0;
    ss->ivfpq_has_expr = false;
    ss->ivfpq_skip_reason = 0;

    if (scan->numberOfOrderBys > 0 && scan->xs_orderbyvals != NULL)
    {
        memset(scan->xs_orderbyvals, 0, sizeof(Datum) * scan->numberOfOrderBys);
        memset(scan->xs_orderbynulls, 0, sizeof(bool) * scan->numberOfOrderBys);
    }

    if (keys && scan->numberOfKeys > 0)
        memmove(scan->keyData, keys, scan->numberOfKeys * sizeof(ScanKeyData));
    if (orderbys && scan->numberOfOrderBys > 0)
        memmove(scan->orderByData, orderbys,
                scan->numberOfOrderBys * sizeof(ScanKeyData));
}

typedef struct IvfpqTieItem {
    uint64_t tid;
    float    raw_dist;
    double   sql_dist;
    bool     visible;
} IvfpqTieItem;

/* Exact scalar Higham (u=2^-24) / Cauchy-Schwarz upper bound on |daemon_double - pgvec_f32|.
 * With k=dim+4, g=k*6e-8/(1-min(k*6e-8,0.5)) strictly exceeds gamma_{dim+3}:
 *   L2:     sqrt halves relative error -> 0.55*g*|d| + 1e-7
 *   Cosine: Cauchy-Schwarz bounds |dot_err|/(||q||*||v||) <= g -> 2.2*g + 5e-7
 *   IP:     non-cancelling 1.1*g*|d| + 1e-7 (daemon sets WIDE_ERR on cancellation) */
static double
ivfpq_err_bound(uint32_t metric, int dim, double d)
{
    double k = ((dim > 0) ? (double) dim : 1.0) + 4.0;
    double g = (k * 6.0e-8) / (1.0 - Min(k * 6.0e-8, 0.5));
    if (metric == CUVS_METRIC_COSINE)
        return 2.2 * g + 5.0e-7;
    if (metric == CUVS_METRIC_L2)
        return 0.55 * g * fabs(d) + 1.0e-7;
    return 1.1 * g * fabs(d) + 1.0e-7;
}

static int
ivfpq_tie_cmp(const void *pa, const void *pb)
{
    const IvfpqTieItem *a = (const IvfpqTieItem *) pa;
    const IvfpqTieItem *b = (const IvfpqTieItem *) pb;
    if (a->visible != b->visible) return a->visible ? -1 : 1;
    int an = isnan(a->sql_dist), bn = isnan(b->sql_dist);
    if (an != bn) return an ? 1 : -1;
    if (!an && a->sql_dist != b->sql_dist) return a->sql_dist < b->sql_dist ? -1 : 1;
    return (a->tid > b->tid) - (a->tid < b->tid);
}

enum IvfpqSkipReason { IVFPQ_SKIP_NONE = 0, IVFPQ_SKIP_EXPR = 1, IVFPQ_SKIP_NONHEAP = 2 };

static bool
ivfpq_func_not_leakproof(Oid func_id, void *context)
{
    (void) context;
    return !get_func_leakproof(func_id);
}

static bool
ivfpq_expr_has_non_leakproof(Node *node, void *context)
{
    if (node == NULL) return false;
    if (check_functions_in_node(node, ivfpq_func_not_leakproof, NULL)) return true;
    return expression_tree_walker(node, ivfpq_expr_has_non_leakproof, context);
}

/* Decide once per scan whether backend SQL evaluation of the index key is
 * allowed. Plain columns and all-leakproof expressions are allowed; a
 * non-leakproof expression is skipped if RLS is enabled or caller != owner. */
static void
ivfpq_check_sql_policy(IndexScanDesc scan, CuvsScanState *ss)
{
    Relation heap = scan->heapRelation;
    MemoryContext tmp, old;
    List *exprs;
    bool leaky;

    ss->ivfpq_has_expr = false;
    ss->ivfpq_skip_reason = IVFPQ_SKIP_NONE;
    if (!heap || !scan->xs_snapshot || RelationGetForm(heap)->relam != HEAP_TABLE_AM_OID)
    { ss->ivfpq_skip_reason = IVFPQ_SKIP_NONHEAP; return; }
    if (scan->indexRelation->rd_index->indkey.values[0] != 0) return;
    ss->ivfpq_has_expr = true;
    if (!RelationGetForm(heap)->relrowsecurity && GetUserId() == heap->rd_rel->relowner) return;
    tmp = AllocSetContextCreate(CurrentMemoryContext, "ivfpq_expr_chk", ALLOCSET_SMALL_SIZES);
    old = MemoryContextSwitchTo(tmp);
    exprs = RelationGetIndexExpressions(scan->indexRelation);
    leaky = (exprs != NIL) &&
        (contain_leaked_vars((Node *) exprs) || ivfpq_expr_has_non_leakproof((Node *) exprs, NULL));
    MemoryContextSwitchTo(old);
    MemoryContextDelete(tmp);
    if (leaky) ss->ivfpq_skip_reason = IVFPQ_SKIP_EXPR;
}

typedef struct IvfpqWarnKey { Oid oid; uint8_t kind; } IvfpqWarnKey;
static IvfpqWarnKey ivfpq_fb_warned[64];
static int ivfpq_fb_warned_n = 0, ivfpq_fb_warned_pos = 0;

static void
ivfpq_warn_heap_rerank_once(Relation idx_rel, uint8_t skip_reason, bool corrupt)
{
    Oid oid = RelationGetRelid(idx_rel);
    uint8_t kind = (uint8_t)(skip_reason * 2u + (corrupt ? 1u : 0u));
    const char *name, *st, *act, *detail, *hint_tail;

    for (int i = 0; i < ivfpq_fb_warned_n; i++)
        if (ivfpq_fb_warned[i].oid == oid && ivfpq_fb_warned[i].kind == kind) return;
    if (ivfpq_fb_warned_n < 64) ivfpq_fb_warned[ivfpq_fb_warned_n++] = (IvfpqWarnKey) {oid, kind};
    else ivfpq_fb_warned[(ivfpq_fb_warned_pos++) % 64] = (IvfpqWarnKey) {oid, kind};
    name = RelationGetRelationName(idx_rel);
    st = corrupt ? "a corrupted or unreadable" : "no";
    act = corrupt ? "repair" : "create";
    detail = (skip_reason == IVFPQ_SKIP_EXPR)
        ? " and cannot evaluate a non-leakproof index expression under RLS or non-owner privileges; returning approximate PQ order"
        : (skip_reason == IVFPQ_SKIP_NONHEAP)
            ? " and table does not use the heap access method; returning approximate PQ order"
            : "; reranking candidates from heap";
    hint_tail = (skip_reason == IVFPQ_SKIP_EXPR)
        ? " .vectors for daemon-side exact rerank, or mark index expression functions LEAKPROOF."
        : (corrupt ? " .vectors and restore fast daemon-side exact rerank."
                   : " .vectors for faster exact rerank.");
    ereport(WARNING,
            (errmsg("pg_cuvs: ivfpq index \"%s\" has %s .vectors sidecar%s", name, st, detail),
             errhint("Run REINDEX INDEX \"%s\" to %s%s", name, act, hint_tail)));
}

/* Lazy exact SQL-operator tie resolution (and full-shortlist heap rerank when
 * .vectors is missing/corrupted). Disjoint intervals need 0 heap reads;
 * [lo..hi] is sorted in place via order->sk_func under scan->xs_snapshot
 * without altering the TID set. */
static void
ivfpq_resolve_sql_window(IndexScanDesc scan, CuvsScanState *ss)
{
    int  lo = ss->cur, hi = lo;
    bool full_heap = (ss->ivfpq_flags & CUVS_IVFPQ_REPLY_HEAP_RERANK) != 0;
    if (ss->ivfpq_skip_reason != IVFPQ_SKIP_NONE)
    {
        ss->sql_sorted_end = ss->n_results;
        return;
    }
    if (ss->ivfpq_flags & (CUVS_IVFPQ_REPLY_WIDE_ERR | CUVS_IVFPQ_REPLY_HEAP_RERANK))
        hi = ss->n_results - 1;
    else
    {
        double d0 = cuvs_sql_distance(ss->metric, (double) ss->distances[lo]);
        if (isnan(d0))
        {
            while (hi + 1 < ss->n_results &&
                   isnan(cuvs_sql_distance(ss->metric, (double) ss->distances[hi + 1])))
                hi++;
            ss->sql_sorted_end = hi + 1;
            return;
        }
        double max_upper = d0 + ivfpq_err_bound(ss->metric, ss->ivfpq_dim, d0);
        while (hi + 1 < ss->n_results)
        {
            double dn = cuvs_sql_distance(ss->metric, (double) ss->distances[hi + 1]);
            if (isnan(dn)) break;
            double en = ivfpq_err_bound(ss->metric, ss->ivfpq_dim, dn);
            if (dn - en > max_upper) break;
            hi++;
            if (dn + en > max_upper) max_upper = dn + en;
        }
    }
    if (hi == lo && !full_heap)
    {
        ss->sql_sorted_end = hi + 1;
        return;
    }

    int count = hi - lo + 1;
    if (!ss->sql_dists)
    {
        ss->sql_dists = palloc((size_t) ss->n_results * sizeof(double));
        for (int i = 0; i < ss->n_results; i++) ss->sql_dists[i] = NAN;
    }

    Relation             heap = scan->heapRelation;
    BlockNumber          nblocks = RelationGetNumberOfBlocks(heap);
    IndexFetchTableData *fetch = cuvs_pg_table_index_fetch_begin(heap);
    TupleTableSlot      *slot = table_slot_create(heap, NULL);
    EState              *estate = CreateExecutorState();
    ExprContext         *ecxt = GetPerTupleExprContext(estate);
    ScanKey              order = &scan->orderByData[0];
    bool                 has_expr = ss->ivfpq_has_expr;
    AttrNumber           attno = has_expr ? 0 : scan->indexRelation->rd_index->indkey.values[0];
    MemoryContext        qold = MemoryContextSwitchTo(estate->es_query_cxt);
    IndexInfo           *info = has_expr ? BuildIndexInfo(scan->indexRelation) : NULL;
    IvfpqTieItem        *items = palloc((size_t) count * sizeof(IvfpqTieItem));
    MemoryContextSwitchTo(qold);

    for (int i = 0; i < count; i++)
    {
        uint64_t tid = ss->tids[lo + i];
        uint32_t blk; uint16_t off;
        ItemPointerData htid;
        bool again = false, isnull = true;
        Datum val;

        CHECK_FOR_INTERRUPTS();
        items[i] = (IvfpqTieItem) {tid, ss->distances[lo + i], NAN, false};
        if (tid >> 48) continue;
        cuvs_tid_decode(tid, &blk, &off);
        if (blk >= nblocks || !OffsetNumberIsValid(off) || off > MaxHeapTuplesPerPage) continue;
        ItemPointerSet(&htid, blk, off);
        table_index_fetch_reset(fetch);
        if (!table_index_fetch_tuple(fetch, &htid, scan->xs_snapshot, slot, &again, NULL)) continue;

        ResetExprContext(ecxt);
        ecxt->ecxt_scantuple = slot;
        MemoryContext old = MemoryContextSwitchTo(ecxt->ecxt_per_tuple_memory);
        if (has_expr)
        {
            Datum vals[INDEX_MAX_KEYS]; bool nls[INDEX_MAX_KEYS];
            FormIndexDatum(info, slot, estate, vals, nls);
            val = vals[0]; isnull = nls[0];
        }
        else
            val = slot_getattr(slot, attno, &isnull);
        items[i].sql_dist = isnull ? NAN : DatumGetFloat8(
            FunctionCall2Coll(&order->sk_func, order->sk_collation, val, order->sk_argument));
        items[i].visible = true;
        MemoryContextSwitchTo(old);
    }

    qsort(items, (size_t) count, sizeof(IvfpqTieItem), ivfpq_tie_cmp);
    for (int i = 0; i < count; i++)
    {
        ss->tids[lo + i] = items[i].tid;
        ss->distances[lo + i] = items[i].raw_dist;
        ss->sql_dists[lo + i] = items[i].sql_dist;
    }
    if (cuvs_debug)
        ereport(NOTICE, (errmsg("pg_cuvs: ivfpq tie_resolve lo=%d hi=%d heap_fetches=%d wide_err=%d heap_rerank=%d",
                                lo, hi, count,
                                (ss->ivfpq_flags & CUVS_IVFPQ_REPLY_WIDE_ERR) ? 1 : 0,
                                full_heap ? 1 : 0)));

    table_index_fetch_end(fetch);
    ExecDropSingleTupleTableSlot(slot);
    FreeExecutorState(estate);
    ss->sql_sorted_end = hi + 1;
}

static bool
ivfpq_gettuple(IndexScanDesc scan, ScanDirection dir)
{
    CuvsScanState *ss = (CuvsScanState *)scan->opaque;
    (void)dir;

    if (!ss->searched)
    {
        ss->searched = true;
        cuvs_count_index_scan(scan);

        Oid index_oid = RelationGetRelid(scan->indexRelation);
        if (!enable_cuvs)
            return false;
        /* The IVF-PQ daemon handler does not gate its stale flag. Backstop a
         * plan selected before the marker appeared, just like a STALE reply. */
        if (cuvs_index_is_stale(index_oid))
            cuvs_report_stale(index_oid);
        cuvs_breaker_check_scan(scan->indexRelation);   /* UC-2 — see cuvs_gettuple */

        /* #141 backstop — see cuvs_gettuple. */
        if (scan->numberOfOrderBys < 1 || !scan->orderByData)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("ivfpq index does not support unordered scans"),
                     errhint("Use ORDER BY <vector column> <-> <query vector>, "
                             "or drop the index for unordered scans. See issue #141.")));
        /* #150 backstop — see cuvs_gettuple. */
        if (scan->orderByData[0].sk_flags & SK_ISNULL)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("ivfpq index scan does not support a NULL query vector"),
                     errhint("Bind a non-NULL vector, or guard the query with "
                             "IS NOT NULL. See issue #150.")));

        Datum    query_datum = scan->orderByData[0].sk_argument;
        PgVector *qvec       = DatumGetPgVector(query_datum);
        int       dim        = (int)qvec->dim;
        int       k          = cuvs_k;
        uint32_t  metric     = cuvs_index_metric(scan->indexRelation);
        ss->metric           = metric;
        ss->ivfpq_dim        = dim;
        ss->ivfpq_flags      = 0;
        ss->sql_sorted_end   = 0;
        uint32_t  n_probes   = (uint32_t) cuvs_ivfpq_n_probes;
        uint32_t  latency_us = 0;

        ss->tids      = palloc(k * sizeof(uint64_t));
        ss->distances = palloc(k * sizeof(float));

        int rc;
        cuvs_identity_oid(index_oid);
        rc = cuvs_ipc_search_ivfpq(
            cuvs_socket_path,
            (uint32_t) MyDatabaseId,
            (uint32_t) index_oid,
            qvec->x,
            dim, k, metric, n_probes,
            cuvs_ivfpq_exact_rerank ? CUVS_IVFPQ_RERANK_ON : CUVS_IVFPQ_RERANK_OFF,
            ss->tids, ss->distances,
            &ss->n_results,
            &latency_us,
            &ss->ivfpq_flags);

        if (rc != CUVS_STATUS_OK)
        {
            cuvs_circuit_record_status_reason((uint32_t)index_oid,
                                              cuvs_circuit_breaker_threshold,
                                              rc,
                                              cuvs_last_admission_reason(),
                                              (int64_t) time(NULL));

            switch (rc)
            {
                case CUVS_STATUS_STALE:
                    cuvs_report_stale(index_oid);
                    break;
                case CUVS_STATUS_NOT_CURRENT:
                    cuvs_report_daemon_not_current(index_oid);
                    break;
                case CUVS_STATUS_METRIC_MISMATCH:
                    ereport(ERROR,
                            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                             errmsg("pg_cuvs: ivfpq index was built with a different metric"),
                             errhint("REINDEX to rebuild with the current metric.")));
                    break;
                case CUVS_STATUS_DIM_MISMATCH:
                    ereport(ERROR,
                            (errcode(ERRCODE_DATA_EXCEPTION),
                             errmsg("pg_cuvs: query vector dimension %d does not "
                                    "match the ivfpq index dimension", dim)));
                    break;
                case CUVS_STATUS_CANCELED:
                    /* 3S: the backend aborted the wait for a pending cancel or
                     * statement_timeout. That is not an engine failure — let the
                     * interrupt be raised and end the scan, exactly as before
                     * this switch gained a default arm. */
                    CHECK_FOR_INTERRUPTS();
                    break;
                case CUVS_STATUS_UNAVAILABLE:
                    ereport(ERROR,
                            (errcode(ERRCODE_CONNECTION_FAILURE),
                             errmsg("pg_cuvs: GPU daemon unavailable after planning; "
                                    "connecting to the daemon socket failed"),
                             errhint("The daemon may have stopped or restarted, a running "
                                     "daemon could not be reached, or the socket failed the "
                                     "cuvs.daemon_uid owner check; for a running daemon a "
                                     "\"[cuvs_ipc]\" line in the server log gives the reason. "
                                     "This backend's circuit breaker counts the failure; "
                                     "after cuvs.circuit_breaker_threshold consecutive "
                                     "failures new plans use CPU.")));
                    break;
                case CUVS_STATUS_GPU_SEARCH_FAILED:
                    ereport(ERROR,
                            (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                             errmsg("pg_cuvs: GPU search failed, not for lack of GPU memory; "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend"),
                             errdetail("pg_cuvs_server: %s", cuvs_ipc_last_error()),
                             errhint("The failure is inside the GPU search, so freeing GPU memory, "
                                     "REINDEX or a lower cuvs.k does not help; the pg_cuvs_server "
                                     "log has the full error.")));
                    break;
                case CUVS_STATUS_OOM_FALLBACK:
                    cuvs_report_admission(CUVS_ADMISSION_OBJ_LOAD,
                                          RelationGetRelid(scan->indexRelation),
                                          scan->indexRelation);
                    ereport(ERROR,
                            (errcode(ERRCODE_OUT_OF_MEMORY),
                             errmsg("pg_cuvs: GPU VRAM exhausted; "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend"),
                             errhint("REINDEX or reduce cuvs.k to lower GPU memory use.")));
                    break;
                case CUVS_STATUS_NOT_FOUND:
                    ereport(ERROR,
                            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                             errmsg("pg_cuvs: ivfpq index not loaded on GPU daemon; "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend"),
                             errhint("REINDEX the index to reload it on the daemon.")));
                    break;
                default:
                    /* Everything else used to fall through to `return false`,
                     * which ends the scan as "no more rows" — a daemon crash, a
                     * protocol mismatch or an OOM all became a silently empty
                     * result set that looks like a successful query. Report it
                     * like the cagra and flat paths do. */
                    cuvs_report_proto_mismatch(rc);
                    ereport(ERROR,
                            (errcode(ERRCODE_INTERNAL_ERROR),
                             errmsg("pg_cuvs: IVF-PQ search failed (status %d: %s); "
                                    "new plans use CPU after cuvs.circuit_breaker_threshold "
                                    "consecutive failures in this backend",
                                    rc, cuvs_status_str(rc)),
                             cuvs_shm_error_detail()));
                    break;
            }
            return false;
        }

        cuvs_circuit_record_success((uint32_t)index_oid);
        cuvs_last_latency_us  = latency_us;
        cuvs_last_n_results   = ss->n_results;
        cuvs_last_k_requested = k;
        cuvs_last_index_oid   = index_oid;
        cuvs_last_metric      = metric;
        ss->cur = 0;

        if (cuvs_ivfpq_exact_rerank &&
            (ss->ivfpq_flags & (CUVS_IVFPQ_REPLY_RERANKED | CUVS_IVFPQ_REPLY_HEAP_RERANK)))
        {
            ivfpq_check_sql_policy(scan, ss);
            if ((ss->ivfpq_flags & CUVS_IVFPQ_REPLY_HEAP_RERANK) &&
                (!(ss->ivfpq_flags & CUVS_IVFPQ_REPLY_CONCURRENT_GEN) ||
                 ss->ivfpq_skip_reason != IVFPQ_SKIP_NONE))
                ivfpq_warn_heap_rerank_once(scan->indexRelation, ss->ivfpq_skip_reason,
                                            (ss->ivfpq_flags & CUVS_IVFPQ_REPLY_CORRUPT_FB) != 0);
        }

        if (cuvs_debug)
            ereport(NOTICE,
                    (errmsg("pg_cuvs: ivfpq scan oid=%u dim=%d n_probes=%u "
                            "k=%d n=%d latency_us=%u",
                            (uint32_t)index_oid, dim, n_probes,
                            k, ss->n_results, latency_us)));
    }

    if (ss->cont_active)
        return cuvs_scan_exact_continue_next(scan, ss, false, true);

    if (ss->cur >= ss->n_results)
        return cuvs_scan_exact_continue_next(scan, ss, false,
                                             ss->n_results >= cuvs_k);

    if (cuvs_ivfpq_exact_rerank &&
        ss->ivfpq_skip_reason == IVFPQ_SKIP_NONE &&
        (ss->ivfpq_flags & (CUVS_IVFPQ_REPLY_RERANKED | CUVS_IVFPQ_REPLY_HEAP_RERANK)) &&
        ss->cur >= ss->sql_sorted_end &&
        scan->numberOfOrderBys > 0 && scan->orderByData != NULL &&
        !(scan->orderByData[0].sk_flags & SK_ISNULL))
        ivfpq_resolve_sql_window(scan, ss);

    uint64_t tid = ss->tids[ss->cur];
    uint32_t blk;
    uint16_t offset;
    cuvs_tid_decode(tid, &blk, &offset);

    ItemPointerSet(&scan->xs_heaptid, blk, offset);
    scan->xs_recheck = true;

    if (scan->numberOfOrderBys > 0 && scan->xs_orderbyvals != NULL)
    {
        double distance = (ss->sql_dists && !isnan(ss->sql_dists[ss->cur]))
            ? ss->sql_dists[ss->cur]
            : cuvs_sql_distance(ss->metric, (double) ss->distances[ss->cur]);
        if (!isnan(distance))
        {
            ss->cont_last_dist = distance;
            ss->cont_has_last_dist = true;
        }
        scan->xs_orderbyvals[0]  = Float8GetDatum(distance);
        scan->xs_orderbynulls[0] = false;
        scan->xs_recheckorderby  = false;
        for (int i = 1; i < scan->numberOfOrderBys; i++)
            scan->xs_orderbynulls[i] = true;
    }
    ss->cur++;
    return true;
}

/* ----------------------------------------------------------------
 * Index AM handler
 * ---------------------------------------------------------------- */
static const IndexAmRoutine cuvs_cagra_amroutine = {
    .type            = T_IndexAmRoutine,
    .amstrategies    = 0,
    .amsupport       = 1,
    .amcanmulticol   = false,
    .amsearcharray   = false,
    .amcanorderbyop  = true,
    .amoptionalkey   = true,

    .ambuild         = cuvs_ambuild,
    .ambuildempty    = cuvs_ambuildempty,
    .aminsert        = cuvs_aminsert,     /* appends pending delta */
    .ambulkdelete    = cuvs_ambulkdelete, /* tombstone or stale fallback */
    .amvacuumcleanup = cuvs_amvacuumcleanup,

    .ambeginscan     = cuvs_beginscan,
    .amrescan        = cuvs_rescan,
    .amgettuple      = cuvs_gettuple,
    .amendscan       = cuvs_endscan,
    .amcostestimate  = cuvsamcostestimate,
    .amoptions       = cuvs_cagra_amoptions, /* WITH (index_dir) */
};

PG_FUNCTION_INFO_V1(cuvsamhandler);
Datum
cuvsamhandler(PG_FUNCTION_ARGS)
{
#if PG_VERSION_NUM >= 190000
    PG_RETURN_POINTER(&cuvs_cagra_amroutine);
#else
    IndexAmRoutine *amroutine = makeNode(IndexAmRoutine);

    *amroutine = cuvs_cagra_amroutine;
    PG_RETURN_POINTER(amroutine);
#endif
}

/* ----------------------------------------------------------------
 * 3P: IVF-PQ AM handler
 * ---------------------------------------------------------------- */
static const IndexAmRoutine cuvs_ivfpq_amroutine = {
    .type            = T_IndexAmRoutine,
    .amstrategies    = 0,
    .amsupport       = 1,
    .amcanmulticol   = false,
    .amsearcharray   = false,
    .amcanorderbyop  = true,
    .amoptionalkey   = true,

    .ambuild         = ivfpq_ambuild,
    .ambuildempty    = ivfpq_ambuildempty,
    .aminsert        = ivfpq_aminsert,
    .ambulkdelete    = cuvs_ambulkdelete,
    .amvacuumcleanup = cuvs_amvacuumcleanup,

    .ambeginscan     = cuvs_beginscan,
    .amrescan        = ivfpq_rescan,
    .amgettuple      = ivfpq_gettuple,
    .amendscan       = cuvs_endscan,
    .amcostestimate  = cuvsamcostestimate,
    .amoptions       = cuvs_ivfpq_amoptions,
};

PG_FUNCTION_INFO_V1(ivfpqamhandler);
Datum
ivfpqamhandler(PG_FUNCTION_ARGS)
{
#if PG_VERSION_NUM >= 190000
    PG_RETURN_POINTER(&cuvs_ivfpq_amroutine);
#else
    IndexAmRoutine *amroutine = makeNode(IndexAmRoutine);

    *amroutine = cuvs_ivfpq_amroutine;
    PG_RETURN_POINTER(amroutine);
#endif
}

/* ----------------------------------------------------------------
 * ADR-073: flat AM handler — standalone GPU exact brute-force index.
 *
 * Reuses cagra's read-only scan/insert/delete callbacks verbatim (regression
 * safety; freshness inherited). Only the build, gettuple, cost, and options are
 * flat-specific: flat_ambuild (vectors-only), flat_gettuple (forces brute_force),
 * flat_amcostestimate (always exact N-cost), cuvs_flat_amoptions (precision).
 * ---------------------------------------------------------------- */
static const IndexAmRoutine cuvs_flat_amroutine = {
    .type            = T_IndexAmRoutine,
    .amstrategies    = 0,
    .amsupport       = 1,
    .amcanmulticol   = false,
    .amsearcharray   = false,
    .amcanorderbyop  = true,
    .amoptionalkey   = true,

    .ambuild         = flat_ambuild,      /* vectors-only, no graph */
    .ambuildempty    = cuvs_ambuildempty,
    .aminsert        = cuvs_aminsert,     /* appends pending delta */
    .ambulkdelete    = cuvs_ambulkdelete, /* tombstone or stale fallback */
    .amvacuumcleanup = cuvs_amvacuumcleanup,

    .ambeginscan     = cuvs_beginscan,
    .amrescan        = cuvs_rescan,
    .amgettuple      = flat_gettuple,     /* forces brute_force */
    .amendscan       = cuvs_endscan,
    .amcostestimate  = flat_amcostestimate, /* always exact N-cost */
    .amoptions       = cuvs_flat_amoptions, /* WITH (index_dir, precision) */
};

PG_FUNCTION_INFO_V1(flatamhandler);
Datum
flatamhandler(PG_FUNCTION_ARGS)
{
#if PG_VERSION_NUM >= 190000
    PG_RETURN_POINTER(&cuvs_flat_amroutine);
#else
    IndexAmRoutine *amroutine = makeNode(IndexAmRoutine);

    *amroutine = cuvs_flat_amroutine;
    PG_RETURN_POINTER(amroutine);
#endif
}

/* ----------------------------------------------------------------
 * pg_cuvs_reset_circuit(index_name text) — re-enable GPU routing
 * after circuit breaker tripped (FALLBACK-04 in requirements.md).
 * ---------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_cuvs_reset_circuit);
Datum
pg_cuvs_reset_circuit(PG_FUNCTION_ARGS)
{
    Oid index_oid = PG_GETARG_OID(0);

    /* The breaker is this backend's own, but the call names an index and says that it exists in its NOTICE:
     * as for unload, load and pin, only the owner of the index (and a superuser) may, and an OID that is not
     * an index is an error for every caller (42P01 when there is none, 42809 for another relation). */
    cuvs_manual_check_index(index_oid);
    cuvs_circuit_reset((uint32_t)index_oid);

    ereport(NOTICE,
            (errmsg("pg_cuvs: circuit breaker reset for index oid %u",
                    index_oid)));

    PG_RETURN_VOID();
}

/* ----------------------------------------------------------------
 * pg_cuvs_circuit_status() — UC-2: this backend's circuit breakers, one row
 * per tracked index. Breakers are process-local, so another session's rows are
 * not visible here. No IPC. The state is read through cuvs_breaker_state(), so
 * an elapsed transient TTL shows (and is counted) as half_open exactly as the
 * next plan would see it.
 * ---------------------------------------------------------------- */
#define CIRCUIT_STATUS_NCOLS 6

PG_FUNCTION_INFO_V1(pg_cuvs_circuit_status);
Datum
pg_cuvs_circuit_status(PG_FUNCTION_ARGS)
{
    ReturnSetInfo   *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc        tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext    per_query_ctx;
    MemoryContext    oldcontext;

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required, but it is not allowed in this context")));
    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("return type must be a row type")));

    per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
    oldcontext = MemoryContextSwitchTo(per_query_ctx);
    tupstore = tuplestore_begin_heap(true, false, work_mem);
    rsinfo->returnMode = SFRM_Materialize;
    rsinfo->setResult  = tupstore;
    rsinfo->setDesc    = tupdesc;
    MemoryContextSwitchTo(oldcontext);

    for (int i = 0; i < cuvs_n_circuit_breakers; i++)
    {
        const CuvsCircuitBreaker *b = &cuvs_circuit_breakers[i];
        CuvsCircuitState state = cuvs_breaker_state((Oid) b->index_oid);
        Datum values[CIRCUIT_STATUS_NCOLS];
        bool  nulls[CIRCUIT_STATUS_NCOLS];

        memset(nulls, 0, sizeof(nulls));
        values[0] = ObjectIdGetDatum((Oid) b->index_oid);
        values[1] = CStringGetTextDatum(cuvs_circuit_state_name(state));
        values[2] = BoolGetDatum(b->transient != 0);
        if (b->opened_at != 0)
            values[3] = TimestampTzGetDatum(time_t_to_timestamptz((pg_time_t) b->opened_at));
        else
            nulls[3] = true;   /* never opened */
        values[4] = Int64GetDatum((int64) b->half_open_count);
        values[5] = Int32GetDatum((int32) b->consecutive_errors);
        tuplestore_putvalues(tupstore, tupdesc, values, nulls);
    }

    return (Datum) 0;
}

/* ----------------------------------------------------------------
 * pg_cuvs_last_search_* — process-local last-scan stats.
 * Returns the stats from the most recent successful cagra index scan
 * in this backend. NULL if no scan has happened yet.
 * Use these for scriptable inspection; set cuvs.debug=on to also see
 * them inline with EXPLAIN VERBOSE output via NOTICE.
 * ---------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_cuvs_last_search_latency_us);
Datum
pg_cuvs_last_search_latency_us(PG_FUNCTION_ARGS)
{
    if (cuvs_last_n_results < 0)
        PG_RETURN_NULL();
    PG_RETURN_INT32((int32)cuvs_last_latency_us);
}

PG_FUNCTION_INFO_V1(pg_cuvs_last_search_n_results);
Datum
pg_cuvs_last_search_n_results(PG_FUNCTION_ARGS)
{
    if (cuvs_last_n_results < 0)
        PG_RETURN_NULL();
    PG_RETURN_INT32(cuvs_last_n_results);
}

PG_FUNCTION_INFO_V1(pg_cuvs_last_search_k);
Datum
pg_cuvs_last_search_k(PG_FUNCTION_ARGS)
{
    if (cuvs_last_n_results < 0)
        PG_RETURN_NULL();
    PG_RETURN_INT32(cuvs_last_k_requested);
}

PG_FUNCTION_INFO_V1(pg_cuvs_last_search_index);
Datum
pg_cuvs_last_search_index(PG_FUNCTION_ARGS)
{
    if (cuvs_last_n_results < 0)
        PG_RETURN_NULL();
    PG_RETURN_OID(cuvs_last_index_oid);
}

PG_FUNCTION_INFO_V1(pg_cuvs_last_search_metric);
Datum
pg_cuvs_last_search_metric(PG_FUNCTION_ARGS)
{
    if (cuvs_last_n_results < 0)
        PG_RETURN_NULL();
    const char *name;
    switch (cuvs_last_metric)
    {
        case CUVS_METRIC_L2:     name = "l2";     break;
        case CUVS_METRIC_COSINE: name = "cosine"; break;
        case CUVS_METRIC_IP:     name = "ip";     break;
        default:                 name = "unknown"; break;
    }
    PG_RETURN_TEXT_P(cstring_to_text(name));
}

/* ----------------------------------------------------------------
 * pg_cuvs_gpu_search_stats() — set-returning backing function for the
 * pg_stat_gpu_search view. Queries the sidecar daemon (the cross-backend
 * source of truth) for per-index search stats in the current database.
 *
 * Daemon-down policy: if the daemon is unreachable, return ZERO rows (not
 * an error). pg_stat_* views are polled by monitoring on tight loops, so
 * the view must stay queryable while the daemon restarts. (See plan: a
 * future liveness column can distinguish "down" from "idle".)
 * ---------------------------------------------------------------- */
#define GPU_STATS_NCOLS 40

static const char *
cuvs_metric_name(uint32_t metric)
{
    switch (metric)
    {
        case CUVS_METRIC_L2:     return "l2";
        case CUVS_METRIC_COSINE: return "cosine";
        case CUVS_METRIC_IP:     return "ip";
        default:                 return "unknown";
    }
}

static void
cuvs_require_table_select(Oid table_oid)
{
    AclResult acl_result = pg_class_aclcheck(
        table_oid, GetUserId(), ACL_SELECT);

    if (acl_result != ACLCHECK_OK)
        aclcheck_error(acl_result, OBJECT_TABLE, get_rel_name(table_oid));
}

static void
cuvs_require_index_owner(Oid index_oid)
{
    if (!object_ownercheck(RelationRelationId, index_oid, GetUserId()))
        aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_INDEX,
                       get_rel_name(index_oid));
}

/* ----------------------------------------------------------------
 * Row-level security for the functions that return rows of a table straight from the GPU index
 * (pg_cuvs_batch_search, cuvs_filtered_knn without a filter). A caller the policy applies to must
 * get the k nearest rows it may see, as an ORDER BY query would. PostgreSQL decides which rows those
 * are (cuvs_rls_visible_*, SPI as the calling role under the statement's snapshot); this asks the
 * GPU for more candidates than k and keeps the visible ones:
 *   round 1  k * CUVS_RLS_OVERSAMPLE candidates (at most the cap below);
 *   round 2  the cap in candidates, only for the queries whose full list left fewer than k visible;
 *   exact    for the queries still short: the visible rows of the table are streamed (one scan, shared) in
 *            chunks, each the whitelist of a filtered brute-force search per query, and the best k of the
 *            chunks are merged: the exact ranking of the rows the caller may see, in constant memory.
 * A candidate list that is not full means the index has no more rows, so such a query is finished.
 * The loop has at most two rounds and one exact pass (a scan of the table; no size of table makes it
 * fail), and every step can be cancelled.
 * ---------------------------------------------------------------- */
#define CUVS_RLS_OVERSAMPLE 4
#define CUVS_RLS_CAP        2000      /* the largest k a caller may ask for */
/* A CAGRA search returns at most 1024 results (cuVS: "topk must be lower than or equal to 1024"); a larger request
 * makes the GPU search throw. The rounds below ask the CAGRA graph for candidates, so they stay within it; the
 * brute-force data (the single-query path, the brute_force search mode) has no such limit. A call for more
 * than the cap skips the rounds and goes to the exact pass. (CUVS_CAGRA_MAX_K is in cuvs_wrapper.h.) */

static void
cuvs_rls_rc_error(int rc, Oid index_oid, int dim, const char *fn)
{
    switch (rc)
    {
        case CUVS_STATUS_CANCELED:
            CHECK_FOR_INTERRUPTS();
            ereport(ERROR, (errcode(ERRCODE_QUERY_CANCELED),
                            errmsg("%s: search canceled", fn)));
            break;
        case CUVS_STATUS_NO_VECTORS:
            ereport(ERROR,
                    (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                     errmsg("%s: brute_force requires a .vectors sidecar that is missing or stale for this index", fn),
                     errhint("REINDEX the index, or SET cuvs.search_mode='cagra'.")));
            break;
        case CUVS_STATUS_DIM_MISMATCH:
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_EXCEPTION),
                     errmsg("%s: query dim %d does not match the cagra index dimension", fn, dim)));
            break;
        case CUVS_STATUS_METRIC_MISMATCH:
            ereport(ERROR,
                    (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                     errmsg("%s: index built with a different metric than this query's operator class", fn),
                     errhint("REINDEX the index.")));
            break;
        case CUVS_STATUS_STALE:
            cuvs_report_stale(index_oid);
            break;
        case CUVS_STATUS_UNAVAILABLE:
            ereport(ERROR,
                    (errcode(ERRCODE_CONNECTION_FAILURE),
                     errmsg("%s: GPU daemon unavailable", fn)));
            break;
        case CUVS_STATUS_NOT_FOUND:
            ereport(ERROR,
                    (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                     errmsg("%s: cagra index not loaded on the GPU daemon", fn),
                     errhint("REINDEX the index to reload it on the daemon.")));
            break;
        default:
            cuvs_report_proto_mismatch(rc);
            ereport(ERROR,
                    (errcode(ERRCODE_INTERNAL_ERROR),
                     errmsg("%s: search failed (status %d)", fn, rc)));
            break;
    }
}

/* Merge the nearest-first list (nt, nd, nn) into the nearest-first running list (tids, dists, *have) of
 * at most k entries, keeping the k nearest. Zero TIDs in the new list are skipped. */
static void
cuvs_rls_merge_topk(uint32_t metric, uint64_t *tids, float *dists, int *have, int k,
                    const uint64_t *nt, const float *nd, int nn)
{
    uint64_t *mt = (uint64_t *) palloc((size_t) k * sizeof(uint64_t));
    float    *md = (float *) palloc((size_t) k * sizeof(float));
    int       a = 0, b = 0, m = 0;

    while (m < k)
    {
        bool take_old;

        while (b < nn && nt[b] == 0)
            b++;
        if (a >= *have && b >= nn)
            break;
        if (a >= *have)
            take_old = false;
        else if (b >= nn)
            take_old = true;
        else if (metric == CUVS_METRIC_IP)      /* larger dot = nearer */
            take_old = dists[a] >= nd[b];
        else
            take_old = dists[a] <= nd[b];
        if (take_old)
        {
            mt[m] = tids[a]; md[m] = dists[a]; a++;
        }
        else
        {
            mt[m] = nt[b]; md[m] = nd[b]; b++;
        }
        m++;
    }
    memcpy(tids, mt, (size_t) m * sizeof(uint64_t));
    memcpy(dists, md, (size_t) m * sizeof(float));
    *have = m;
    pfree(mt);
    pfree(md);
}

/* Offer one candidate to the nearest-first running list (tids, dists, *have) of at most k entries. */
static void
cuvs_rls_topk_offer(uint32_t metric, uint64_t *tids, float *dists, int *have, int k,
                    uint64_t tid, float dist)
{
    int pos = *have;

    if (pos == k)
    {
        bool nearer = (metric == CUVS_METRIC_IP) ? (dist > dists[k - 1]) : (dist < dists[k - 1]);

        if (!nearer)
            return;
        pos = k - 1;
    }
    else
        (*have)++;
    /* slide the farther entries down; the entry at `pos` is the one replaced or the new last one */
    while (pos > 0)
    {
        bool before = (metric == CUVS_METRIC_IP) ? (dist > dists[pos - 1]) : (dist < dists[pos - 1]);

        if (!before)
            break;
        tids[pos] = tids[pos - 1];
        dists[pos] = dists[pos - 1];
        pos--;
    }
    tids[pos] = tid;
    dists[pos] = dist;
}

/* The exact pass answered by the table itself: the state of the queries still short is every row the caller
 * can see, streamed once through PostgreSQL (policy and snapshot as for any query of the caller), each row
 * offered to the running k nearest of every query. Memory is k slots per query. */
typedef struct CuvsRlsHeapPass
{
    uint32_t     metric;
    int          dim, k, npend;
    const float *qbuf;
    const int   *pending;
    uint64_t    *out_tids;
    float       *out_dists;
    int         *have;
} CuvsRlsHeapPass;

static void
cuvs_rls_heap_row(void *arg, uint64_t tid, Datum vec)
{
    CuvsRlsHeapPass *hp = (CuvsRlsHeapPass *) arg;
    PgVector        *v = DatumGetPgVector(vec);

    if ((int) v->dim == hp->dim)
        for (int i = 0; i < hp->npend; i++)
        {
            int q = hp->pending[i];

            cuvs_rls_topk_offer(hp->metric, hp->out_tids + (size_t) q * hp->k,
                                hp->out_dists + (size_t) q * hp->k, &hp->have[i], hp->k, tid,
                                cuvs_cpu_distance(hp->metric, hp->qbuf + (size_t) q * hp->dim, v->x, hp->dim));
        }
    if ((Pointer) v != DatumGetPointer(vec))
        pfree(v);
}

static void
cuvs_rls_exact_from_table(Oid heap_oid, Oid index_oid, uint32_t metric, const float *qbuf, int dim, int k,
                          const int *pending, int npend, const uint64_t *keys, int64 nkeys,
                          uint64_t *out_tids, float *out_dists)
{
    CuvsRlsHeapPass hp;

    for (int i = 0; i < npend; i++)
    {
        memset(out_tids + (size_t) pending[i] * k, 0, (size_t) k * sizeof(uint64_t));
        memset(out_dists + (size_t) pending[i] * k, 0, (size_t) k * sizeof(float));
    }
    hp.metric = metric; hp.dim = dim; hp.k = k; hp.npend = npend; hp.qbuf = qbuf; hp.pending = pending;
    hp.out_tids = out_tids; hp.out_dists = out_dists;
    hp.have = (int *) palloc0((size_t) npend * sizeof(int));
    cuvs_rls_foreach_vector(heap_oid, index_oid, keys, nkeys, cuvs_rls_heap_row, &hp);
    pfree(hp.have);
}

/* A status in which the daemon says it has no answer for this index in this state, not that the request is
 * wrong: no brute-force data (`.vectors` missing or stale, e.g. after rows were added since the build),
 * a sharded index (filtered search is not implemented for it), no memory. The table holds the answer then. */
static bool
cuvs_rls_daemon_has_no_answer(int rc)
{
    return rc == CUVS_STATUS_NO_VECTORS || rc == CUVS_STATUS_OOM_FALLBACK ||
           rc == CUVS_STATUS_GPU_SEARCH_FAILED || rc == CUVS_STATUS_ERROR;
}

/* Is the daemon's brute-force data of the index incomplete or unusable for a filtered search?  Rows added to
 * the GPU index since the build (extend) are in its graph but not in the `.vectors` sidecar the brute-force
 * data is built from, and the daemon keeps answering from the data it holds (or, once that is dropped, has
 * none); a sharded index refuses a filtered search. The table is the complete answer for both.
 * `include_sharded` is false for the single-query path, whose search is unfiltered. */
static bool
cuvs_rls_brute_force_unusable(Oid index_oid, bool include_sharded)
{
    CuvsIndexStats st;
    int            n = 0;

    if (cuvs_ipc_stats(cuvs_socket_path, (uint32_t) MyDatabaseId, (uint32_t) index_oid, &st, 1, &n) != CUVS_STATUS_OK ||
        n < 1)
        return false;           /* unknown: the search itself reports what is wrong */
    return st.n_extended > 0 || (include_sharded && st.shard_count >= 2);
}

/* How many rows the daemon's graph holds (rows added since the build included); INT64_MAX when it cannot say.
 * A candidate list shorter than the request is "everything the index has" only when it is as long as this: an
 * approximate (CAGRA) search may stop short of the request while the index holds more rows. */
static int64_t
cuvs_rls_index_rows(Oid index_oid)
{
    CuvsIndexStats st;
    int            n = 0;

    if (cuvs_ipc_stats(cuvs_socket_path, (uint32_t) MyDatabaseId, (uint32_t) index_oid, &st, 1, &n) != CUVS_STATUS_OK ||
        n < 1)
        return INT64_MAX;
    return st.n_vecs;           /* the daemon counts the rows added since the build in n_vecs */
}

/* Rows the daemon returned for one query (zero TIDs are empty slots): drop the ones a committed delete
 * removed from the index (the tombstones, as for any other path), and zero the tail. Returns the number of
 * non-empty slots before the drop. */
static int
cuvs_rls_drop_tombstoned(Oid index_oid, uint64_t *t, float *d, uint32_t n)
{
    int m = 0, before;

    for (uint32_t j = 0; j < n; j++)
        if (t[j] != 0)
        {
            t[m] = t[j];
            d[m] = d[j];
            m++;
        }
    before = m;
    cuvs_apply_tombstones_filtered(index_oid, t, d, &m);
    for (uint32_t j = (uint32_t) m; j < n; j++)
        t[j] = 0;
    return before;
}

/* The pending delta rows (inserted since the build) are not in the daemon's brute-force data: merge them in
 * on the CPU as the filtered path does. False when the delta file cannot be used. */
static bool
cuvs_rls_merge_delta(Oid index_oid, const float *q, int dim, int k, uint32_t metric,
                     const uint64_t *filter, uint32_t n_filter,
                     uint64_t *tids, float *dists, int *n_results, int delta_merged)
{
    int do_cpu = (cuvs_delta_search_mode == 1) || (cuvs_delta_search_mode == 0 && !delta_merged);

    if (cuvs_max_delta_rows <= 0 || !do_cpu)
        return true;
    return cuvs_merge_delta_filtered_soft(index_oid, q, dim, k, metric, filter, n_filter,
                                          tids, dists, n_results, true);
}

/* Exact pass through the daemon: the visible rows of the table are streamed in chunks of
 * cuvs_rls_chunk_keys() TIDs. Each chunk is the whitelist of one filtered brute-force search per query that
 * is still short (the daemon's base rows, the tombstones applied, the pending delta rows merged in, as for
 * a caller the policy does not apply to), and the running best k of the query absorbs the chunk's best k.
 * The daemon's distances are on one scale, so the merged list is the exact ranking. Memory is one chunk and
 * k slots per query whatever the size of the table.
 * Returns false, with nothing left open, when the daemon has no answer (cuvs_rls_daemon_has_no_answer). */
static bool
cuvs_rls_exact_from_daemon(Oid heap_oid, Oid index_oid, uint32_t metric, const float *qbuf, int dim, int k,
                           const char *fn, const int *pending, int npend,
                           uint64_t *out_tids, float *out_dists)
{
    int64         chunk_cap = cuvs_rls_chunk_keys();
    int           k_fetch = cuvs_k_with_tombstone_slack(index_oid, k);
    uint64_t     *chunk = (uint64_t *) palloc((size_t) Min(chunk_cap, (int64) INT_MAX) * sizeof(uint64_t));
    uint64_t     *tids = (uint64_t *) palloc((size_t) k_fetch * sizeof(uint64_t));
    float        *dists = (float *) palloc((size_t) k_fetch * sizeof(float));
    int          *have = (int *) palloc0((size_t) npend * sizeof(int));
    int64         nchunk = 0;
    CuvsRlsScan  *scan;
    bool          answered = true;

    for (int i = 0; i < npend; i++)
    {
        memset(out_tids + (size_t) pending[i] * k, 0, (size_t) k * sizeof(uint64_t));
        memset(out_dists + (size_t) pending[i] * k, 0, (size_t) k * sizeof(float));
    }
    scan = cuvs_rls_scan_begin(heap_oid);
    while (answered && cuvs_rls_scan_next(scan, chunk, chunk_cap, &nchunk))
    {
        for (int i = 0; i < npend; i++)
        {
            int      q = pending[i];
            int      n_results = 0, delta_merged = 0;
            uint32_t latency_us = 0;
            int      rc;

            cuvs_identity_oid(index_oid);
            rc = cuvs_ipc_search_filtered(
                cuvs_socket_path, (uint32_t) MyDatabaseId, (uint32_t) index_oid,
                qbuf + (size_t) q * dim, dim, k_fetch, metric, 1, (uint32_t) cuvs_bf_precision,
                chunk, (uint32_t) nchunk, tids, dists, &n_results, &latency_us, &delta_merged,
                0, cuvs_stream_bf_chunk_vectors);

            if (cuvs_rls_daemon_has_no_answer(rc))
            {
                answered = false;
                break;
            }
            if (rc != CUVS_STATUS_OK)
            {
                cuvs_rls_rc_error(rc, index_oid, dim, fn);
                continue;
            }
            /* the base rows first: a tombstone names the row that was in the index at that TID, and the
             * delta rows are the ones added after it */
            if (k_fetch > k)                      /* the slack exists only while tombstones do */
            {
                uint32_t nr = (uint32_t) n_results;

                (void) cuvs_rls_drop_tombstoned(index_oid, tids, dists, nr);
                n_results = 0;
                for (uint32_t j = 0; j < nr && tids[j] != 0; j++)
                    n_results++;
            }
            if (!cuvs_rls_merge_delta(index_oid, qbuf + (size_t) q * dim, dim, k_fetch, metric,
                                      chunk, (uint32_t) nchunk, tids, dists, &n_results, delta_merged))
            {
                answered = false;
                break;
            }
            cuvs_rls_merge_topk(metric, out_tids + (size_t) q * k, out_dists + (size_t) q * k,
                                &have[i], k, tids, dists, n_results);
            CHECK_FOR_INTERRUPTS();
        }
    }
    cuvs_rls_scan_end(scan);
    pfree(chunk); pfree(tids); pfree(dists); pfree(have);
    return answered;
}

/* nq queries of `dim` floats in qbuf; out_tids / out_dists hold k slots per query, the visible
 * neighbours first in distance order and zero after them. `batch` selects the batched IPC (the
 * search mode of cuvs.search_mode), otherwise the single-query brute-force IPC of cuvs_filtered_knn.
 * A state in which the daemon has no brute-force answer for the index (cuvs_rls_daemon_has_no_answer) is
 * answered from the table, as an ordinary query of the caller would be: exact, slower, never an error. */
static void
cuvs_rls_search_visible(Oid heap_oid, Oid index_oid, uint32_t metric, const float *qbuf,
                        int nq, int dim, int k, bool batch, const char *fn,
                        uint64_t *out_tids, float *out_dists)
{
    int      *pending = (int *) palloc((size_t) nq * sizeof(int));
    int       npend = nq;
    int       cap = (batch && cuvs_search_mode != 1) ? Min(CUVS_RLS_CAP, CUVS_CAGRA_MAX_K) : CUVS_RLS_CAP;
    int       kreq = Min(cap, k * CUVS_RLS_OVERSAMPLE);
    int64_t   ntomb = (cuvs_max_delta_rows > 0) ? cuvs_tombstone_count(index_oid) : 0;
    int64_t   n_index = INT64_MAX;
    /* A search through the brute-force data (always for the single-query path, and in the brute_force search
     * mode) cannot see the rows the daemon added to its GPU index since the build. */
    bool      from_table = (!batch || cuvs_search_mode == 1) && cuvs_rls_brute_force_unusable(index_oid, false);

    memset(out_tids, 0, (size_t) nq * (size_t) k * sizeof(uint64_t));
    memset(out_dists, 0, (size_t) nq * (size_t) k * sizeof(float));
    for (int i = 0; i < nq; i++)
        pending[i] = i;
    if (!from_table && k <= cap)
        n_index = cuvs_rls_index_rows(index_oid);

    for (int round = 0; round < 2 && npend > 0 && !from_table && k <= cap; round++)
    {
        float    *sub = (float *) palloc((size_t) npend * (size_t) dim * sizeof(float));
        uint64_t *cand = (uint64_t *) palloc((size_t) npend * (size_t) kreq * sizeof(uint64_t));
        float    *cdist = (float *) palloc((size_t) npend * (size_t) kreq * sizeof(float));
        uint64_t *keys = (uint64_t *) palloc((size_t) npend * (size_t) kreq * sizeof(uint64_t));
        uint32_t  kout = 0, latency_us = 0;
        int64     nkeys = 0, nvis = 0;
        uint64_t *vis;
        int       rc;
        int       nnext = 0;
        int       delta_merged = 0;
        int      *ncand_of = (int *) palloc((size_t) npend * sizeof(int));

        for (int i = 0; i < npend; i++)
            memcpy(sub + (size_t) i * dim, qbuf + (size_t) pending[i] * dim, (size_t) dim * sizeof(float));

        if (batch)
        {
            cuvs_identity_oid(index_oid);
            rc = cuvs_ipc_search_batch(
                cuvs_socket_path, (uint32_t) MyDatabaseId, (uint32_t) index_oid,
                sub, (uint32_t) npend, dim, kreq, metric,
                (uint32_t) cuvs_shard_overfetch, cuvs_parallel_fanout ? 1 : 0,
                (uint32_t) cuvs_search_mode, (uint32_t) cuvs_bf_precision,
                cand, cdist, &kout, &latency_us);
        }
        else
        {
            int n_results = 0;

            cuvs_identity_oid(index_oid);
            rc = cuvs_ipc_search(
                cuvs_socket_path, (uint32_t) MyDatabaseId, (uint32_t) index_oid,
                sub, dim, kreq, metric, 1, 0, 0, 1, (uint32_t) cuvs_bf_precision, 0, 0,
                (uint32_t) cuvs_delta_search_mode,
                cand, cdist, &n_results, &latency_us, false, &delta_merged);
            kout = (uint32_t) kreq;               /* one query: row stride = kreq */
            for (int j = n_results; rc == CUVS_STATUS_OK && j < kreq; j++)
                cand[j] = 0;
        }
        if (!batch && cuvs_rls_daemon_has_no_answer(rc))
        {
            from_table = true;                    /* the single-query path always asks the brute-force data */
            break;
        }
        if (rc != CUVS_STATUS_OK)
            cuvs_rls_rc_error(rc, index_oid, dim, fn);

        /* Per query: the base rows a committed delete removed are dropped first (a tombstone names the row
         * that was in the index at that TID; a pending delta row may sit at the same TID), then the pending
         * delta rows are merged in, as for a call the policy does not apply to. The batched search does not
         * look at the delta sidecar at all. */
        {
            bool delta_ok = true;

            for (int i = 0; i < npend && delta_ok; i++)
            {
                uint64_t *rt = cand + (size_t) i * kout;
                float    *rd = cdist + (size_t) i * kout;
                int       n = 0;

                for (uint32_t j = 0; j < kout; j++)
                    if (rt[j] != 0)
                    {
                        rt[n] = rt[j];
                        rd[n] = rd[j];
                        n++;
                    }
                ncand_of[i] = n;                  /* a full list means the index may hold more */
                if (ntomb > 0)
                    cuvs_apply_tombstones_filtered(index_oid, rt, rd, &n);
                delta_ok = cuvs_rls_merge_delta(index_oid, sub + (size_t) i * dim, dim, (int) kout, metric,
                                                NULL, 0, rt, rd, &n, batch ? 0 : delta_merged);
                for (uint32_t j = (uint32_t) n; j < kout; j++)
                    rt[j] = 0;
                for (uint32_t j = 0; j < (uint32_t) n; j++)
                    keys[nkeys++] = rt[j];
            }
            if (!delta_ok)
            {
                from_table = true;                /* the delta file cannot be used */
                break;
            }
        }
        vis = cuvs_rls_visible_of(heap_oid, keys, nkeys, &nvis);

        for (int i = 0; i < npend; i++)
        {
            int  q = pending[i];
            int  got = 0;

            /* this round's list replaces the previous one whole (an approximate search can return fewer
             * visible rows the second time) */
            memset(out_tids + (size_t) q * k, 0, (size_t) k * sizeof(uint64_t));
            memset(out_dists + (size_t) q * k, 0, (size_t) k * sizeof(float));
            /* A list that is neither as long as the request nor every row of the index is not a nearest-first prefix
             * of the index (an approximate search stopped short): the visible rows in it, and the pending rows merged
             * into it, are not the nearest ones. It decides nothing; the next round or the exact pass does. */
            if (ncand_of[i] < kreq && ncand_of[i] < n_index)
            {
                pending[nnext++] = q;
                continue;
            }
            for (uint32_t j = 0; j < kout; j++)
            {
                uint64_t t = cand[(size_t) i * kout + j];

                if (t == 0)
                    continue;
                if (got < k && cuvs_rls_key_in(vis, nvis, t))
                {
                    out_tids[(size_t) q * k + got] = t;
                    out_dists[(size_t) q * k + got] = cdist[(size_t) i * kout + j];
                    got++;
                }
            }
            /* Short, and the list does not hold every row of the index: it may hold more candidates (a full list says
             * so, and so does a short list of an approximate search). */
            if (got < k && ncand_of[i] < n_index)
                pending[nnext++] = q;
        }
        npend = nnext;
        if (kreq >= cap)
            break;
        kreq = cap;
        pfree(sub); pfree(cand); pfree(cdist); pfree(keys); pfree(vis); pfree(ncand_of);
    }

    if (npend > 0)
    {
        if (from_table || cuvs_rls_brute_force_unusable(index_oid, true) ||
            !cuvs_rls_exact_from_daemon(heap_oid, index_oid, metric, qbuf, dim, k, fn, pending, npend,
                                        out_tids, out_dists))
            cuvs_rls_exact_from_table(heap_oid, index_oid, metric, qbuf, dim, k, pending, npend, NULL, 0,
                                      out_tids, out_dists);
    }
}

/* Keep the full ANN answers in a mixed batch. Rank all of its short queries
 * in one heap pass, then replace their rows in the original query order. */
static bool
cuvs_legacy_batch_fill(Oid index_oid, uint32 metric, const float *queries, int nq,
                       int dim, int k, uint32 stride, uint64 *tids, float *dists)
{
    int *short_queries = NULL;
    int nshort = 0;

    /* The daemon caps stride at the indexed population. Padding is a
     * short search only if it occurs inside that dispatch width. */
    for (int q = 0; q < nq; q++)
    {
        const uint64 *row = tids + (size_t) q * stride;

        for (uint32 j = 0; j < stride; j++)
        {
            if (row[j] == 0)
            {
                if (!short_queries)
                    short_queries = palloc(nq * sizeof(*short_queries));
                short_queries[nshort++] = q;
                break;
            }
        }
    }
    if (!nshort)
        return false;

    /* The buffers already have Q*k capacity. Widen their stride in place
     * from the end before exact search rewrites only the short rows. */
    if (stride < (uint32) k)
    {
        for (int q = nq - 1; q >= 0; q--)
        {
            size_t from = (size_t) q * stride;
            size_t to = (size_t) q * k;

            memmove(tids + to, tids + from, stride * sizeof(*tids));
            memmove(dists + to, dists + from, stride * sizeof(*dists));
            memset(tids + to + stride, 0, (k - stride) * sizeof(*tids));
        }
    }
    cuvs_cagra_sql_exact_selected(index_oid, metric, dim, queries, nshort, k, NULL, 0,
                                  tids, dists, false, short_queries);
    pfree(short_queries);
    return true;
}

/* ----------------------------------------------------------------
 * Phase 3M: pg_cuvs_batch_search(rel regclass, queries vector[], k int)
 *   RETURNS TABLE(query_idx int, ctid tid, distance float4)
 *
 * Sends Q queries to the daemon (one IPC round-trip for legacy indexes;
 * balanced chunks of at most CUVS_PAGE_SEARCH_MAX_QUERIES for page-format
 * indexes) and returns up to K = min(k, n_vecs) neighbors per query.
 * Legacy indexes return the daemon's stored TIDs. Page-format indexes
 * resolve the caller's visible ctids or use the exact heap search (recording
 * the reason in pg_stat_gpu_fallback).
 * ---------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(pg_cuvs_batch_search);
Datum
pg_cuvs_batch_search(PG_FUNCTION_ARGS)
{
    ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc       tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext   per_query_ctx, oldcontext;

    Oid        table_oid = PG_GETARG_OID(0);
    ArrayType *qarr      = PG_GETARG_ARRAYTYPE_P(1);
    int        k         = PG_GETARG_INT32(2);

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required, but it is not allowed in this context")));
    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("return type must be a row type")));

    if (k < 1 || k > 2000)
        ereport(ERROR,
                (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                 errmsg("pg_cuvs_batch_search: k must be between 1 and 2000")));

    cuvs_require_table_select(table_oid);
    /* Lock first, then decide (held to the end of the transaction, as the lock of a query is): a concurrent
     * ALTER TABLE ... ENABLE ROW LEVEL SECURITY waits for this call instead of slipping in between the
     * decision and the search. A caller the table's row-level security policy applies to gets only rows the
     * policy shows it. */
    LockRelationOid(table_oid, AccessShareLock);
    bool rls = cuvs_rls_applies_to_caller(table_oid);

    /* --- Resolve the USING cagra index on the table. --- */
    Relation  heapRel = table_open(table_oid, AccessShareLock);
    List     *indexes = RelationGetIndexList(heapRel);
    Oid       cagra_am = get_am_oid("cagra", true);
    Oid       index_oid = InvalidOid;
    ListCell *lc;

    foreach(lc, indexes)
    {
        Oid       io = lfirst_oid(lc);
        Relation  ir = index_open(io, AccessShareLock);
        bool      is_cagra = (OidIsValid(cagra_am) && ir->rd_rel->relam == cagra_am);
        index_close(ir, AccessShareLock);
        if (is_cagra) { index_oid = io; break; }
    }
    list_free(indexes);
    if (!OidIsValid(index_oid))
    {
        table_close(heapRel, AccessShareLock);
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_cuvs_batch_search: no \"USING cagra\" index on relation \"%s\"",
                        get_rel_name(table_oid))));
    }

    {
        Relation indexRel = index_open(index_oid, AccessShareLock);
        uint32_t metric   = cuvs_index_metric(indexRel);
#ifdef CUVS_PAGE_FORMAT
        bool page_format = cuvs_cagra_has_pages(indexRel);
        CuvsCagraMeta page_meta;
        uint32 page_dim = page_format && cuvs_cagra_read_meta(indexRel, &page_meta)
            ? page_meta.dim : 0;

        index_close(indexRel, page_format ? NoLock : AccessShareLock);
#else
        cuvs_cagra_require_legacy(indexRel);
        index_close(indexRel, AccessShareLock);
#endif
        table_close(heapRel, AccessShareLock);

        /* --- Deconstruct queries vector[] into a row-major float buffer. --- */
        Oid    elemtype = ARR_ELEMTYPE(qarr);
        int16  elmlen;
        bool   elmbyval;
        char   elmalign;
        Datum *elems;
        bool  *elnulls;
        int    Q;
        int    dim = 0;
        float *qbuf = NULL;

        get_typlenbyvalalign(elemtype, &elmlen, &elmbyval, &elmalign);
        deconstruct_array(qarr, elemtype, elmlen, elmbyval, elmalign,
                          &elems, &elnulls, &Q);

        if (Q < 1)
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_EXCEPTION),
                     errmsg("pg_cuvs_batch_search: queries array is empty")));
        if (Q > cuvs_max_batch_queries)
            ereport(ERROR,
                    (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                     errmsg("pg_cuvs_batch_search: %d queries exceeds cuvs.max_batch_queries (%d)",
                            Q, cuvs_max_batch_queries)));

        for (int q = 0; q < Q; q++)
        {
            PgVector *v;
            if (elnulls[q])
                ereport(ERROR,
                        (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                         errmsg("pg_cuvs_batch_search: NULL query vector at index %d", q)));
            v = DatumGetPgVector(elems[q]);
            if (q == 0)
            {
                dim  = (int) v->dim;
                qbuf = palloc((size_t) Q * (size_t) dim * sizeof(float));
            }
            else if ((int) v->dim != dim)
                ereport(ERROR,
                        (errcode(ERRCODE_DATA_EXCEPTION),
                         errmsg("pg_cuvs_batch_search: query %d has dim %d, expected %d",
                                q, (int) v->dim, dim)));
            memcpy(qbuf + (size_t) q * dim, v->x, (size_t) dim * sizeof(float));
        }

        /* --- One IPC round-trip; honors search_mode / bf_precision. --- */
        {
            uint64_t *tids = palloc((size_t) Q * (size_t) k * sizeof(uint64_t));
            float    *dists = palloc((size_t) Q * (size_t) k * sizeof(float));
            uint32_t  Kout = 0, latency_us = 0;
            int rc = CUVS_STATUS_OK;

#ifdef CUVS_PAGE_FORMAT
            if (page_format)
            {
                int fb_reason = CUVS_FB_NONE;

                if (page_dim != 0 && dim != page_dim)
                    cuvs_rls_rc_error(CUVS_STATUS_DIM_MISMATCH, index_oid, dim,
                                      "pg_cuvs_batch_search");
                /* Page-format rows are resolved through PostgreSQL either way; use that path for
                 * a caller row-level security applies to as well. The legacy IPC path cannot
                 * answer such an index. */
                if (!page_search_sql(index_oid, table_oid, qbuf, Q, dim, k, cuvs_search_mode,
                                     NULL, 0, CUVS_PAGE_FILTER_BF, tids, dists, &fb_reason))
                {
                    cuvs_fb_record(index_oid, fb_reason);
                    cuvs_cagra_sql_exact(index_oid, metric, dim, qbuf, Q, k, NULL, 0, tids, dists, false);
                }
                Kout = k;
                rc = CUVS_STATUS_OK;
            }
            else
#endif
            if (rls)
            {
                cuvs_rls_search_visible(table_oid, index_oid, metric, qbuf, Q, dim, k, true,
                                        "pg_cuvs_batch_search", tids, dists);
                Kout = (uint32_t) k;
            }
            else
            {
                if (!cuvs_build_current_oid(index_oid))   /* no exact path here */
                    cuvs_report_not_current(index_oid);
                cuvs_identity_oid(index_oid);
                rc = cuvs_ipc_search_batch(
                    cuvs_socket_path, (uint32_t) MyDatabaseId, (uint32_t) index_oid,
                    qbuf, (uint32_t) Q, dim, k, metric,
                    (uint32_t) cuvs_shard_overfetch, cuvs_parallel_fanout ? 1 : 0,
                    (uint32_t) cuvs_search_mode, (uint32_t) cuvs_bf_precision,
                    tids, dists, &Kout, &latency_us);
                if (rc == CUVS_STATUS_GRAPH_DEGREE)
                {
                    cuvs_cagra_sql_exact(index_oid, metric, dim, qbuf, Q, k, NULL, 0,
                                         tids, dists, false);
                    Kout = (uint32_t) k;
                    rc = CUVS_STATUS_OK;
                    cuvs_fb_record(index_oid, CUVS_FB_GRAPH_DEGREE);
                }
                else if (rc == CUVS_STATUS_OK && cuvs_search_mode == 0 && k <= CUVS_CAGRA_MAX_K &&
                         cuvs_legacy_batch_fill(index_oid, metric, qbuf, Q, dim, k, Kout, tids, dists))
                {
                    Kout = (uint32_t) k;
                    cuvs_fb_record(index_oid, CUVS_FB_CAGRA_SHORT_FILL);
                }
            }

            if (rc != CUVS_STATUS_OK)
            {
                switch (rc)
                {
                    case CUVS_STATUS_NO_VECTORS:
                        if (k > CUVS_CAGRA_MAX_K && cuvs_search_mode != 1)
                            ereport(ERROR,
                                    (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                     errmsg("pg_cuvs_batch_search: k = %d is more than a CAGRA search returns (%d), and the "
                                            "brute-force data that answers such a call is missing or stale for this index",
                                            k, CUVS_CAGRA_MAX_K),
                                     errhint("REINDEX the index, or ask for k = %d or less.", CUVS_CAGRA_MAX_K)));
                        ereport(ERROR,
                                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                 errmsg("pg_cuvs_batch_search: brute_force requires a .vectors "
                                        "sidecar that is missing or stale for this index"),
                                 errhint("REINDEX the index, or SET cuvs.search_mode='cagra'.")));
                        break;
                    case CUVS_STATUS_DIM_MISMATCH:
                        ereport(ERROR,
                                (errcode(ERRCODE_DATA_EXCEPTION),
                                 errmsg("pg_cuvs_batch_search: query dim %d does not match the "
                                        "cagra index dimension", dim)));
                        break;
                    case CUVS_STATUS_METRIC_MISMATCH:
                        ereport(ERROR,
                                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                 errmsg("pg_cuvs_batch_search: index built with a different metric "
                                        "than this query's operator class"),
                                 errhint("REINDEX the index.")));
                        break;
                    case CUVS_STATUS_GRAPH_DEGREE:
                        cuvs_report_graph_degree(index_oid);
                        break;
                    case CUVS_STATUS_STALE:
                        cuvs_report_stale(index_oid);
                        break;
                    case CUVS_STATUS_NOT_CURRENT:
                        cuvs_report_daemon_not_current(index_oid);
                        break;
                    case CUVS_STATUS_UNAVAILABLE:
                        ereport(ERROR,
                                (errcode(ERRCODE_CONNECTION_FAILURE),
                                 errmsg("pg_cuvs_batch_search: GPU daemon unavailable")));
                        break;
                    case CUVS_STATUS_NOT_FOUND:
                        ereport(ERROR,
                                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                 errmsg("pg_cuvs_batch_search: cagra index not loaded on the GPU daemon"),
                                 errhint("REINDEX the index to reload it on the daemon.")));
                        break;
                    default:
                        cuvs_report_proto_mismatch(rc);
                        ereport(ERROR,
                                (errcode(ERRCODE_INTERNAL_ERROR),
                                 errmsg("pg_cuvs_batch_search: batch search failed (status %d)", rc),
                 cuvs_shm_error_detail()));
                        break;
                }
            }

            /* --- Materialize (query_idx, ctid, distance) rows. --- */
            per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
            oldcontext = MemoryContextSwitchTo(per_query_ctx);
            tupstore = tuplestore_begin_heap(true, false, work_mem);
            rsinfo->returnMode = SFRM_Materialize;
            rsinfo->setResult  = tupstore;
            rsinfo->setDesc    = tupdesc;
            MemoryContextSwitchTo(oldcontext);

            for (int q = 0; q < Q; q++)
            {
                for (uint32_t j = 0; j < Kout; j++)
                {
                    uint64_t        tid = tids[(size_t) q * Kout + j];
                    uint32_t        blk;
                    uint16_t        off;
                    ItemPointerData iptr;
                    Datum           values[3];
                    bool            isnull[3] = {false, false, false};

                    if (tid == 0)
                        continue;   /* sentinel: this query had fewer than K neighbors */

                    cuvs_tid_decode(tid, &blk, &off);
                    ItemPointerSet(&iptr, blk, off);
                    values[0] = Int32GetDatum(q);
                    values[1] = PointerGetDatum(&iptr);
                    values[2] = Float4GetDatum(dists[(size_t) q * Kout + j]);
                    tuplestore_putvalues(tupstore, tupdesc, values, isnull);
                }
            }
        }
    }

    return (Datum) 0;
}

/* ----------------------------------------------------------------
 * ADR-075 Phase 1: pg_cuvs_hw_profile() — expose the measured (or DEFAULT)
 * hardware profile written by the daemon. Read-only, no IPC/CUDA. One row.
 * source = 'measured' (valid sidecar) | 'default' (absent/corrupt → compiled
 * defaults). matches_running_daemon compares the profile's gpu_name to the
 * daemon-identity sidecar's, so a stale profile after a GPU swap is visible.
 * NOT consumed by any cost decision yet (Phase 2).
 * ---------------------------------------------------------------- */
#define HWPROFILE_NCOLS 13

PG_FUNCTION_INFO_V1(pg_cuvs_hw_profile);
Datum
pg_cuvs_hw_profile(PG_FUNCTION_ARGS)
{
    ReturnSetInfo   *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc        tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext    per_query_ctx, oldcontext;
    CuvsHwProfile    p;
    bool             measured;
    bool             matches = false;
    Datum            values[HWPROFILE_NCOLS];
    bool             nulls[HWPROFILE_NCOLS];

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required, but it is not allowed in this context")));
    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("return type must be a row type")));

    per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
    oldcontext = MemoryContextSwitchTo(per_query_ctx);
    tupstore = tuplestore_begin_heap(true, false, work_mem);
    rsinfo->returnMode = SFRM_Materialize;
    rsinfo->setResult  = tupstore;
    rsinfo->setDesc    = tupdesc;
    MemoryContextSwitchTo(oldcontext);

    measured = cuvs_hw_profile_load(&p);
    if (!measured)
    {
        memset(&p, 0, sizeof(p));
        p.link_bw_bpus     = CUVS_HWP_DEFAULT_LINK_BW;
        p.hbm_bw_bpus      = CUVS_HWP_DEFAULT_HBM_BW;
        p.gpu_bf_tput      = CUVS_HWP_DEFAULT_BF_TPUT;
        p.ipc_rtt_us       = CUVS_HWP_DEFAULT_IPC_RTT;
        p.cpu_dist_tput    = CUVS_HWP_DEFAULT_CPU_DIST;
        p.gpu_cagra_lat_us = CUVS_HWP_DEFAULT_CAGRA_LAT;
    }
    else
    {
        /* compare profile gpu_name vs the running daemon's identity sidecar */
        char  idpath[MAXPGPATH], line[80];
        FILE *idf;
        snprintf(idpath, sizeof(idpath), "%s/cuvs_daemon_identity", get_index_dir());
        idf = AllocateFile(idpath, PG_BINARY_R);
        if (idf)
        {
            if (fgets(line, sizeof(line), idf))
            {
                size_t n = strlen(line);
                if (n > 0 && line[n - 1] == '\n') line[n - 1] = '\0';
                matches = (strncmp(line, p.gpu_name, sizeof(p.gpu_name)) == 0);
            }
            FreeFile(idf);
        }
    }

    memset(nulls, 0, sizeof(nulls));
    if (p.gpu_name[0] != '\0')
        values[0] = CStringGetTextDatum(p.gpu_name);
    else
        nulls[0] = true;
    values[1]  = Int32GetDatum((int32) p.n_gpus);
    values[2]  = Int64GetDatum(p.total_vram_bytes);
    values[3]  = Float8GetDatum(p.link_bw_bpus);
    values[4]  = Float8GetDatum(p.hbm_bw_bpus);
    values[5]  = Float8GetDatum(p.gpu_bf_tput);
    values[6]  = Float8GetDatum(p.ipc_rtt_us);
    values[7]  = Int64GetDatum(p.measured_at);
    values[8]  = Int32GetDatum((int32) p.probe_status);
    values[9]  = CStringGetTextDatum(measured ? "measured" : "default");
    values[10] = BoolGetDatum(matches);
    values[11] = Float8GetDatum(p.cpu_dist_tput);     /* v2 */
    values[12] = Float8GetDatum(p.gpu_cagra_lat_us);  /* v2 */

    tuplestore_putvalues(tupstore, tupdesc, values, nulls);
    return (Datum) 0;
}

/*
 * Which rows of the per-index statistics functions a caller may see (pg_cuvs_gpu_search_stats,
 * pg_cuvs_gpu_fallback_stats, pg_cuvs_gpu_shard_stats).  The row of an index carries its row count
 * (n_vecs) and counters that move with every search, and the number of searches a call of
 * pg_cuvs_batch_search or cuvs_filtered_knn makes depends on how many of the rows nearest to the query a
 * row-level security policy hides.  PostgreSQL withholds the statistics of a table from a role the table's
 * policy applies to (the pg_stats view: `NOT row_security_active`), and from a role without SELECT on it;
 * the same rule applies here.  A superuser and a member of pg_monitor or pg_read_all_stats see every row.
 * Daemon-wide totals that cannot be attributed to an index (pg_cuvs_gpu_cache_stats) are shown to those
 * roles only.
 */
static bool
cuvs_stats_row_visible(bool is_priv, Oid index_oid)
{
    Oid heap_oid;

    if (is_priv)
        return true;
    heap_oid = IndexGetRelation(index_oid, true);
    if (!OidIsValid(heap_oid))
        return false;                   /* an index that no longer resolves */
    if (pg_class_aclcheck(heap_oid, GetUserId(), ACL_SELECT) != ACLCHECK_OK)
        return false;
    return check_enable_rls(heap_oid, InvalidOid, true) != RLS_ENABLED;
}

#ifdef CUVS_PAGE_FORMAT
static bool
cuvs_relation_is_page_cagra(Relation index)
{
    return index->rd_rel->relam == get_am_oid("cagra", true) &&
        cuvs_cagra_has_pages(index);
}

/* With meta, a page index also reports its metapage's live slots (graph
 * slots minus dead slots) and published compaction rebuilds; live_slots is -1
 * when the metapage cannot be read. */
typedef struct CuvsPageStatsMeta
{
    int64 live_slots;
    uint64 compact_count;
    TimestampTz last_compact_time;
} CuvsPageStatsMeta;

static bool
cuvs_oid_is_page_cagra(Oid oid, CuvsPageStatsMeta *stats)
{
    Relation index;
    bool page_format = false;

    if (stats)
        *stats = (CuvsPageStatsMeta) {.live_slots = -1};
    if (!ConditionalLockRelationOid(oid, AccessShareLock))
        return false;
    index = try_relation_open(oid, NoLock);
    if (index)
    {
        CuvsCagraMeta meta;

        page_format = index->rd_rel->relkind == RELKIND_INDEX && cuvs_relation_is_page_cagra(index);
        if (page_format && stats && cuvs_cagra_read_meta(index, &meta))
        {
            if (meta.dead_slots <= meta.n_slots)
                stats->live_slots = (int64) (meta.n_slots - meta.dead_slots);
            stats->compact_count = meta.compact_count;
            stats->last_compact_time = meta.last_compact_time;
        }
        relation_close(index, NoLock);
    }
    UnlockRelationOid(oid, AccessShareLock);
    return page_format;
}

static void
cuvs_require_legacy_operation(Relation index)
{
    if (cuvs_relation_is_page_cagra(index))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("this operation requires a legacy CAGRA index")));
}
#endif

PG_FUNCTION_INFO_V1(pg_cuvs_gpu_search_stats);
Datum
pg_cuvs_gpu_search_stats(PG_FUNCTION_ARGS)
{
    ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc       tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext   per_query_ctx;
    MemoryContext   oldcontext;
    CuvsIndexStats  stats[CUVS_MAX_TRACKED_INDEXES];
    int             n = 0;
    bool            is_priv = cuvs_status_is_priv();

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required, but it is not allowed in this context")));
    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("return type must be a row type")));

    per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
    oldcontext = MemoryContextSwitchTo(per_query_ctx);
    tupstore = tuplestore_begin_heap(true, false, work_mem);
    rsinfo->returnMode = SFRM_Materialize;
    rsinfo->setResult  = tupstore;
    rsinfo->setDesc    = tupdesc;
    MemoryContextSwitchTo(oldcontext);

    /* index_oid == 0 -> all resident indexes for this database. A daemon-down
     * result (UNAVAILABLE) leaves n == 0, producing an empty (not failed) set. */
    cuvs_ipc_stats(cuvs_socket_path, (uint32_t) MyDatabaseId, 0,
                   stats, CUVS_MAX_TRACKED_INDEXES, &n);

    for (int i = 0; i < n; i++)
    {
        CuvsIndexStats *s = &stats[i];
        Datum   values[GPU_STATS_NCOLS];
        bool    nulls[GPU_STATS_NCOLS];
        char   *relname;
        double  avg_us;

#ifdef CUVS_PAGE_FORMAT
        CuvsPageStatsMeta page_meta;

        /* A page index shows only the daemon's page row. The daemon can still
         * hold a legacy entry under the same OID (deferred legacy files, a
         * rolled-back REINDEX's old graph), and that row would misreport. */
        if (cuvs_oid_is_page_cagra((Oid) s->index_oid, &page_meta) != (s->page_format != 0))
            continue;
#else
        if (s->page_format)
            continue;   /* this build cannot open page-format indexes */
#endif
        if (!cuvs_stats_row_visible(is_priv, (Oid) s->index_oid))
            continue;
        memset(nulls, 0, sizeof(nulls));

        values[0] = ObjectIdGetDatum((Oid) s->db_oid);
        values[1] = ObjectIdGetDatum((Oid) s->index_oid);

        relname = get_rel_name((Oid) s->index_oid);
        if (relname)
            values[2] = CStringGetTextDatum(relname);
        else
            nulls[2] = true;   /* index dropped since the daemon loaded it */

        values[3] = Int32GetDatum((int32) s->dim);
        values[4] = CStringGetTextDatum(cuvs_metric_name(s->metric));
        values[5] = Int64GetDatum(s->n_vecs);
#ifdef CUVS_PAGE_FORMAT
        if (s->page_format && page_meta.live_slots >= 0)
            values[5] = Int64GetDatum(page_meta.live_slots);   /* the daemon counts dead slots too */
#endif
        values[6] = Int64GetDatum((int64) s->vram_bytes);
        values[7] = BoolGetDatum(s->resident != 0);
        values[8] = Int64GetDatum((int64) s->search_count);
        values[9] = Int64GetDatum((int64) s->error_count);

        avg_us = (s->search_count > 0)
            ? (double) s->total_latency_us / (double) s->search_count
            : 0.0;
        values[10] = Float8GetDatum(avg_us);
        values[11] = Int32GetDatum((int32) s->p50_us);
        values[12] = Int32GetDatum((int32) s->p95_us);
        values[13] = Int32GetDatum((int32) s->p99_us);
        values[14] = CStringGetTextDatum(cuvs_status_str((int) s->last_status));

        if (s->last_error[0] != '\0')
            values[15] = CStringGetTextDatum(s->last_error);
        else
            nulls[15] = true;

        if (s->last_search_at != 0)
            values[16] = TimestampTzGetDatum(time_t_to_timestamptz((pg_time_t) s->last_search_at));
        else
            nulls[16] = true;

        values[17] = Int32GetDatum((int32) s->last_requested_k);
        values[18] = Int32GetDatum((int32) s->last_returned_k);
        values[19] = BoolGetDatum(s->stale != 0);
        if (s->stale_since != 0)
            values[20] = TimestampTzGetDatum(time_t_to_timestamptz((pg_time_t) s->stale_since));
        else
            nulls[20] = true;

        values[21] = Int64GetDatum(s->delta_rows);
        values[22] = Int64GetDatum((int64) s->delta_generation);
        values[23] = Int64GetDatum((int64) s->delta_vram_bytes);
        values[24] = Int64GetDatum((int64) s->delta_merged_count);
        values[25] = CStringGetTextDatum(
            s->delta_search_mode == 2 ? "gpu" :
            s->delta_search_mode == 1 ? "cpu" : "none");

        /* Phase 3D: warmup stats */
        {
            static const char *warmup_names[] = {
                "hot", "cold", "queued", "downloading", "loading", "failed"
            };
            values[26] = CStringGetTextDatum(
                s->warmup_state < 6 ? warmup_names[s->warmup_state] : "unknown");
        }
        if (s->last_warmup_at != 0)
            values[27] = TimestampTzGetDatum(
                time_t_to_timestamptz((pg_time_t) s->last_warmup_at));
        else
            nulls[27] = true;
        values[28] = Int32GetDatum((int32) s->warmup_duration_ms);
        values[29] = Int64GetDatum((int64) s->download_count);
        values[30] = Int64GetDatum((int64) s->cache_miss_count);
        /* Phase 3E: GPU device. For a sharded index the logical row has no
         * single device (gpu_device_id == 0xFFFFFFFF) -> NULL; per-shard GPUs
         * are in pg_stat_gpu_shards. */
        if (s->gpu_device_id != 0xFFFFFFFF)
            values[31] = Int32GetDatum((int32) s->gpu_device_id);
        else
            nulls[31] = true;

        /* Phase 3F: shard count (0/1 = unsharded). */
        values[32] = Int32GetDatum((int32) s->shard_count);

        /* Phase 3I-1 / 3L / 3P / 3O / ADR-064: last search mode for this index.
         * Values: 0=gpu_cagra, 1=cpu_hnsw, 2=cpu_fallback, 3=brute_force,
         *         4=cagra_prefilter, 5=ivfpq, 6=stream_bf */
        values[33] = CStringGetTextDatum(
            s->search_mode == 1 ? "cpu_hnsw" :
            s->search_mode == 2 ? "cpu_fallback" :
            s->search_mode == 3 ? "brute_force" :
            s->search_mode == 4 ? "cagra_prefilter" :
            s->search_mode == 5 ? "ivfpq" :
            s->search_mode == 6 ? "stream_bf" : "gpu_cagra");

        /* Phase 3L-9: coalesced brute_force micro-batch dispatch count. */
        values[34] = Int64GetDatum((int64) s->bf_batch_count);

        /* Phase 4C: streaming update and compaction observability. */
        values[35] = Int64GetDatum(s->n_extended);
        values[36] = Int64GetDatum((int64) s->compact_count);
        if (s->last_compact_at != 0)
            values[37] = TimestampTzGetDatum(
                time_t_to_timestamptz((pg_time_t) s->last_compact_at));
        else
            nulls[37] = true;
#ifdef CUVS_PAGE_FORMAT
        /* A page index counts its compaction rebuilds in the metapage. */
        if (s->page_format)
        {
            values[36] = Int64GetDatum((int64) page_meta.compact_count);
            nulls[37] = page_meta.last_compact_time == 0;
            if (!nulls[37])
                values[37] = TimestampTzGetDatum(page_meta.last_compact_time);
        }
#endif

        /* #133/ADR-083: 3O->gpu_bf_prefilter retries triggered by a short-fill
         * collapse detection (anti-correlated filter). Lets an operator see
         * this index "quietly went slow" without the query itself signaling
         * anything. */
        values[38] = Int64GetDatum((int64) s->prefilter_fallback_count);

        /* #160: coalesced CAGRA micro-batch dispatch count — the cagra twin of
         * bf_batch_count, and the only SQL-visible signal that
         * cuvs.cagra_batch_wait_us is actually routing through the worker. */
        values[39] = Int64GetDatum((int64) s->cagra_batch_count);

        tuplestore_putvalues(tupstore, tupdesc, values, nulls);
    }

    return (Datum) 0;
}

/* ----------------------------------------------------------------
 * pg_cuvs_gpu_cache_stats() — daemon-global VRAM tiered-cache counters,
 * backing the pg_stat_gpu_cache view. One row normally; zero rows when the
 * daemon is unreachable (same convention as pg_stat_gpu_search).
 * ---------------------------------------------------------------- */
#define GPU_CACHE_NCOLS 11

PG_FUNCTION_INFO_V1(pg_cuvs_gpu_cache_stats);
Datum
pg_cuvs_gpu_cache_stats(PG_FUNCTION_ARGS)
{
    ReturnSetInfo   *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc        tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext    per_query_ctx;
    MemoryContext    oldcontext;
    CuvsCacheStats   cs;
    int              rc;

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required, but it is not allowed in this context")));
    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("return type must be a row type")));

    per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
    oldcontext = MemoryContextSwitchTo(per_query_ctx);
    tupstore = tuplestore_begin_heap(true, false, work_mem);
    rsinfo->returnMode = SFRM_Materialize;
    rsinfo->setResult  = tupstore;
    rsinfo->setDesc    = tupdesc;
    MemoryContextSwitchTo(oldcontext);

    /* The counters add up the searches of every index and database: no row belongs to an index the caller
     * could be allowed to see, and a caller reads the searches one call causes from the change in `hits`. */
    if (cuvs_status_is_priv())
    {
        CuvsCacheStats rows[CUVS_MAX_GPUS];
        int n_rows = 0;
        rc = cuvs_ipc_cache_stats(cuvs_socket_path, rows, CUVS_MAX_GPUS, &n_rows);
        if (rc == CUVS_STATUS_OK)
        {
            for (int i = 0; i < n_rows; i++)
            {
                CuvsCacheStats *cs = &rows[i];
                Datum values[GPU_CACHE_NCOLS];
                bool  nulls[GPU_CACHE_NCOLS];

                memset(nulls, 0, sizeof(nulls));
                values[0] = Int32GetDatum((int32) cs->gpu_device_id);
                values[1] = Int64GetDatum((int64) cs->hits);
                values[2] = Int64GetDatum((int64) cs->misses);
                values[3] = Int64GetDatum((int64) cs->evictions);
                values[4] = Int64GetDatum((int64) cs->reloads);
                values[5] = Int64GetDatum((int64) cs->persist_failures);
                values[6] = Int32GetDatum((int32) cs->resident_count);
                values[7] = Int64GetDatum((int64) (cs->vram_used_bytes / (1024 * 1024)));
                values[8] = Int64GetDatum((int64) (cs->vram_budget_bytes / (1024 * 1024)));
                /* Phase 3L: resident brute-force index VRAM + precision. */
                values[9] = Int64GetDatum((int64) (cs->bf_vram_bytes / (1024 * 1024)));
                values[10] = CStringGetTextDatum(cs->bf_precision == 1 ? "float16" : "float32");
                tuplestore_putvalues(tupstore, tupdesc, values, nulls);
            }
        }
    }
    /* daemon down (UNAVAILABLE) -> empty result, not an error */

    return (Datum) 0;
}

/* ----------------------------------------------------------------
 * pg_cuvs_gpu_fallback_stats() — per-index CPU-fallback counters for indexes in
 * the current database, backing the pg_stat_gpu_fallback view. Reads the backend
 * shared-memory array that cuvsamcostestimate records into. Empty when nothing
 * has fallen back. Counts are a relative pressure signal (see the "Fallback
 * observability" note near _PG_init), not exact per-query counts.
 * ---------------------------------------------------------------- */
#define GPU_FB_NCOLS 4

PG_FUNCTION_INFO_V1(pg_cuvs_gpu_fallback_stats);
Datum
pg_cuvs_gpu_fallback_stats(PG_FUNCTION_ARGS)
{
    ReturnSetInfo   *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc        tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext    per_query_ctx;
    MemoryContext    oldcontext;

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required, but it is not allowed in this context")));
    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("return type must be a row type")));

    per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
    oldcontext = MemoryContextSwitchTo(per_query_ctx);
    tupstore = tuplestore_begin_heap(true, false, work_mem);
    rsinfo->returnMode = SFRM_Materialize;
    rsinfo->setResult  = tupstore;
    rsinfo->setDesc    = tupdesc;
    MemoryContextSwitchTo(oldcontext);

    if (g_fb != NULL)
    {
        CuvsFbSlot *snap = palloc(sizeof(g_fb->slots));
        int         n = 0, i;
        int16       idx;
        bool        is_priv = cuvs_status_is_priv();

        LWLockAcquire(&g_fb->lock, LW_SHARED);
        for (idx = g_fb->lru_head; idx != CUVS_FB_NONE_IDX; idx = g_fb->slots[idx].lru_next)
        {
            if (g_fb->slots[idx].db_oid == MyDatabaseId)
                snap[n++] = g_fb->slots[idx];
        }
        LWLockRelease(&g_fb->lock);

        for (i = 0; i < n; i++)
        {
            Datum values[GPU_FB_NCOLS];
            bool  nulls[GPU_FB_NCOLS];

            if (!cuvs_stats_row_visible(is_priv, snap[i].index_oid))
                continue;

            memset(nulls, 0, sizeof(nulls));
            values[0] = ObjectIdGetDatum(snap[i].index_oid);   /* regclass */
            values[1] = Int64GetDatum((int64) snap[i].fallback_count);
            values[2] = CStringGetTextDatum(cuvs_fb_reason_name(snap[i].last_reason));
            if (snap[i].last_fallback_at != 0)
                values[3] = TimestampTzGetDatum(snap[i].last_fallback_at);
            else
                nulls[3] = true;
            tuplestore_putvalues(tupstore, tupdesc, values, nulls);
        }
        pfree(snap);
    }

    return (Datum) 0;
}

/* ----------------------------------------------------------------
 * pg_cuvs_gpu_fallback_table_stats() — cluster-wide occupancy and cumulative
 * LRU eviction counter for the shared-memory table backing pg_stat_gpu_fallback.
 * Cluster-wide totals follow the pg_cuvs_gpu_cache_stats() / pg_cuvs_memory_status()
 * visibility rule: one row for superusers and members of pg_monitor or
 * pg_read_all_stats, zero rows (not an error) for other roles or when not preloaded.
 * ---------------------------------------------------------------- */
#define GPU_FB_TABLE_NCOLS 3

PG_FUNCTION_INFO_V1(pg_cuvs_gpu_fallback_table_stats);
Datum
pg_cuvs_gpu_fallback_table_stats(PG_FUNCTION_ARGS)
{
    ReturnSetInfo   *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc        tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext    per_query_ctx;
    MemoryContext    oldcontext;

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required, but it is not allowed in this context")));
    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("return type must be a row type")));

    per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
    oldcontext = MemoryContextSwitchTo(per_query_ctx);
    tupstore = tuplestore_begin_heap(true, false, work_mem);
    rsinfo->returnMode = SFRM_Materialize;
    rsinfo->setResult  = tupstore;
    rsinfo->setDesc    = tupdesc;
    MemoryContextSwitchTo(oldcontext);

    if (g_fb != NULL && cuvs_status_is_priv())
    {
        int16  used;
        uint64 evictions;
        Datum  values[GPU_FB_TABLE_NCOLS];
        bool   nulls[GPU_FB_TABLE_NCOLS];

        LWLockAcquire(&g_fb->lock, LW_SHARED);
        used = g_fb->used_count;
        evictions = g_fb->eviction_count;
        LWLockRelease(&g_fb->lock);

        memset(nulls, 0, sizeof(nulls));
        values[0] = Int32GetDatum((int32) used);
        values[1] = Int32GetDatum(CUVS_FB_SLOTS);
        values[2] = Int64GetDatum((int64) evictions);
        tuplestore_putvalues(tupstore, tupdesc, values, nulls);
    }

    return (Datum) 0;
}

/* ----------------------------------------------------------------
 * pg_cuvs_gpu_shard_stats() — per-shard rows for sharded CAGRA indexes in this
 * database (Phase 3F), backing the pg_stat_gpu_shards view. Zero rows when the
 * daemon is unreachable or no sharded index exists (same convention as the
 * other pg_stat_gpu_* views).
 * ---------------------------------------------------------------- */
#define GPU_SHARD_NCOLS 12
#define GPU_SHARD_MAXROWS 1024   /* sum of shards across all sharded indexes */

PG_FUNCTION_INFO_V1(pg_cuvs_gpu_shard_stats);
Datum
pg_cuvs_gpu_shard_stats(PG_FUNCTION_ARGS)
{
    ReturnSetInfo   *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc        tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext    per_query_ctx;
    MemoryContext    oldcontext;
    CuvsShardStats  *rows;
    int              n = 0;
    bool             is_priv = cuvs_status_is_priv();

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required, but it is not allowed in this context")));
    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("return type must be a row type")));

    per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
    oldcontext = MemoryContextSwitchTo(per_query_ctx);
    tupstore = tuplestore_begin_heap(true, false, work_mem);
    rsinfo->returnMode = SFRM_Materialize;
    rsinfo->setResult  = tupstore;
    rsinfo->setDesc    = tupdesc;
    MemoryContextSwitchTo(oldcontext);

    rows = (CuvsShardStats *) palloc(GPU_SHARD_MAXROWS * sizeof(CuvsShardStats));
    cuvs_ipc_shard_stats(cuvs_socket_path, (uint32_t) MyDatabaseId, 0,
                         rows, GPU_SHARD_MAXROWS, &n);

    for (int i = 0; i < n; i++)
    {
        CuvsShardStats *r = &rows[i];
        Datum   values[GPU_SHARD_NCOLS];
        bool    nulls[GPU_SHARD_NCOLS];
        char   *relname;

        if (!cuvs_stats_row_visible(is_priv, (Oid) r->index_oid))
            continue;
        memset(nulls, 0, sizeof(nulls));
        values[0] = ObjectIdGetDatum((Oid) r->db_oid);
        values[1] = ObjectIdGetDatum((Oid) r->index_oid);

        relname = get_rel_name((Oid) r->index_oid);
        if (relname)
            values[2] = CStringGetTextDatum(relname);
        else
            nulls[2] = true;

        values[3] = Int32GetDatum((int32) r->shard_id);
        values[4] = Int32GetDatum((int32) r->gpu_device_id);
        values[5] = Int64GetDatum(r->n_vecs);
        values[6] = Int64GetDatum(r->tid_offset);
        values[7] = Int64GetDatum((int64) (r->vram_bytes / (1024 * 1024)));
        values[8] = Int64GetDatum((int64) r->search_count);
        values[9] = Int64GetDatum((int64) r->error_count);
        values[10] = BoolGetDatum(r->resident != 0);
        values[11] = CStringGetTextDatum(cuvs_status_str((int) r->last_status));

        tuplestore_putvalues(tupstore, tupdesc, values, nulls);
    }

    return (Datum) 0;
}

/* ----------------------------------------------------------------
 * pg_cuvs_gc_orphans(do_delete boolean DEFAULT false) — ADR-046
 *
 * Backend-driven reconciliation of the daemon's index_dir against the
 * PostgreSQL catalog. The daemon is a standalone sidecar (ADR-002) with no
 * catalog access, so it cannot tell a live artifact from one left behind by a
 * daemon-down DROP or a DROP DATABASE; on restart startup_load_indexes() reloads
 * them as zombies (VRAM + disk leak). A backend HAS the catalog, so it does the
 * reconciliation here.
 *
 * Each artifact identity ("<db>_<idx>.cagra" unsharded, or "<db>_<idx>.shards"
 * sharded) is classified:
 *   - db_oid == MyDatabaseId, index OID absent from pg_class -> missing_in_catalog
 *   - db_oid not in pg_database                              -> dead_database
 *   - db_oid is some OTHER live database                     -> unverifiable_other_db
 *     (this backend cannot read that DB's catalog -> conservatively skipped;
 *      run the function in that database to reclaim it).
 * Live indexes in the current DB are not reported.
 *
 * do_delete=false (default): dry-run, reports candidates, removes nothing.
 * do_delete=true: for each orphan, cuvs_ipc_drop() (daemon frees VRAM + unlinks
 *   the whole artifact family); if the daemon is unreachable, the backend
 *   directly unlinks every "<db>_<idx>.*" file in index_dir.
 * ---------------------------------------------------------------- */
#define GC_ORPHANS_NCOLS 4

/* Direct-unlink fallback (daemon down): remove every "<db>_<idx>." prefixed file
 * in idir. The trailing dot makes "12_3." not match "12_34.cagra". Returns the
 * number unlinked, or -1 if the directory cannot be opened. */
static int
gc_unlink_family(const char *idir, uint32_t db_oid, uint32_t index_oid)
{
    char            prefix[64];
    char            path[MAXPGPATH];
    DIR            *dir;
    struct dirent  *ent;
    size_t          plen;
    int             removed = 0;

    snprintf(prefix, sizeof(prefix), "%u_%u.", db_oid, index_oid);
    plen = strlen(prefix);

    dir = opendir(idir);
    if (dir == NULL)
        return -1;
    while ((ent = readdir(dir)) != NULL)
    {
        if (strncmp(ent->d_name, prefix, plen) == 0)
        {
            snprintf(path, sizeof(path), "%s/%s", idir, ent->d_name);
            if (unlink(path) == 0)
                removed++;
        }
    }
    closedir(dir);
    return removed;
}

/* 3Q: manual COMPACT trigger — pg_cuvs_compact(index_rel regclass) */
PG_FUNCTION_INFO_V1(pg_cuvs_compact);
Datum
pg_cuvs_compact(PG_FUNCTION_ARGS)
{
    Oid      index_oid = PG_GETARG_OID(0);
    Relation indexRel;
    int      rc;

    indexRel = try_index_open(index_oid, AccessShareLock);
    if (!indexRel)
        ereport(ERROR,
                (errcode(ERRCODE_UNDEFINED_OBJECT),
                 errmsg("index %u does not exist", index_oid)));

    cuvs_require_index_owner(index_oid);
#ifdef CUVS_PAGE_FORMAT
#ifdef CUVS_CAGRA_FOLD_ENABLED
    if (cuvs_relation_is_page_cagra(indexRel))
    {
        if (XactReadOnly)
            ereport(ERROR, (errcode(ERRCODE_READ_ONLY_SQL_TRANSACTION),
                            errmsg("CAGRA fold cannot run in a read-only transaction")));
        if (IsTransactionBlock() || IsSubTransaction())
            ereport(ERROR, (errcode(ERRCODE_ACTIVE_SQL_TRANSACTION),
                            errmsg("CAGRA fold cannot run inside a transaction block or subtransaction")));
        cuvs_cagra_run_fold_worker(indexRel);
        index_close(indexRel, AccessShareLock);
        PG_RETURN_VOID();
    }
#endif
    cuvs_require_legacy_operation(indexRel);
#endif

    rc = cuvs_compact_rel(indexRel, index_oid);
    cuvs_report_build_notice(index_oid);

    index_close(indexRel, AccessShareLock);

    if (rc != CUVS_STATUS_OK && rc != CUVS_STATUS_NOT_FOUND)
    {
        cuvs_report_admission(CUVS_ADMISSION_OBJ_CAGRA, index_oid, NULL);
        cuvs_report_proto_mismatch(rc);
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_cuvs_compact: daemon returned status %d", rc)));
    }

    PG_RETURN_VOID();
}

/* pg_cuvs_set_vram_budget(budget_bytes bigint) — runtime VRAM cap override.
 * 0 = unlimited. Intended for testing and capacity management. */
PG_FUNCTION_INFO_V1(pg_cuvs_set_vram_budget);
Datum
pg_cuvs_set_vram_budget(PG_FUNCTION_ARGS)
{
    int64 budget_bytes = PG_GETARG_INT64(0);
    int   rc;

    rc = cuvs_ipc_set_vram_budget(cuvs_socket_path, (int64_t)budget_bytes);
    if (rc != CUVS_STATUS_OK && rc != CUVS_STATUS_UNAVAILABLE)
    {
        cuvs_report_proto_mismatch(rc);
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_cuvs_set_vram_budget: daemon returned status %d", rc)));
    }
    PG_RETURN_VOID();
}

/* pg_cuvs_eat_vram(leave_bytes bigint) — pre-allocate VRAM leaving only
 * leave_bytes free.  Forces physical CUDA OOM on the next large GPU op,
 * bypassing the budget-check path.  Test-only.  Device 0. */
PG_FUNCTION_INFO_V1(pg_cuvs_eat_vram);
Datum
pg_cuvs_eat_vram(PG_FUNCTION_ARGS)
{
    int64 leave_bytes = PG_GETARG_INT64(0);
    int   rc;

    rc = cuvs_ipc_eat_vram(cuvs_socket_path, (int64_t)leave_bytes, 0);
    if (rc != CUVS_STATUS_OK && rc != CUVS_STATUS_UNAVAILABLE)
    {
        cuvs_report_proto_mismatch(rc);
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_cuvs_eat_vram: daemon returned status %d", rc)));
    }
    PG_RETURN_VOID();
}

/* pg_cuvs_free_vram() — release the allocation from pg_cuvs_eat_vram.
 * Best-effort cleanup: never throws — failure to free is not a fatal error. */
PG_FUNCTION_INFO_V1(pg_cuvs_free_vram);
Datum
pg_cuvs_free_vram(PG_FUNCTION_ARGS)
{
    (void) cuvs_ipc_free_vram(cuvs_socket_path, 0);
    PG_RETURN_VOID();
}

/* pg_cuvs_inject_extend_oom(enable int) — arm (1) or disarm (0) synthetic OOM
 * injection in cuvs_cagra_extend.  When armed, the next extend throws bad_alloc,
 * exercises _pr.poison() → BUILD_FAILED → delta fallback.  Self-clears on fire.
 * Test-only; no-op if daemon is unavailable. */
PG_FUNCTION_INFO_V1(pg_cuvs_inject_extend_oom);
Datum
pg_cuvs_inject_extend_oom(PG_FUNCTION_ARGS)
{
    int32 enable = PG_GETARG_INT32(0);
    int   rc;

    rc = cuvs_ipc_inject_extend_oom(cuvs_socket_path, (int)enable);
    if (rc != CUVS_STATUS_OK && rc != CUVS_STATUS_UNAVAILABLE)
    {
        cuvs_report_proto_mismatch(rc);
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_cuvs_inject_extend_oom: daemon returned status %d", rc)));
    }
    PG_RETURN_VOID();
}

/* pg_cuvs_inject_build_oom(n_fail int) — ADR-070 Bug #3: arm synthetic OOM for
 * the next n_fail cuvs_cagra_build calls in the daemon (0 = disarm), so a test
 * can deterministically exercise the build evict-and-retry path. Test-only;
 * no-op if the daemon is unavailable. */
PG_FUNCTION_INFO_V1(pg_cuvs_inject_build_oom);
Datum
pg_cuvs_inject_build_oom(PG_FUNCTION_ARGS)
{
    int32 n_fail = PG_GETARG_INT32(0);
    int   rc;

    rc = cuvs_ipc_inject_build_oom(cuvs_socket_path, (int)n_fail);
    if (rc != CUVS_STATUS_OK && rc != CUVS_STATUS_UNAVAILABLE)
    {
        cuvs_report_proto_mismatch(rc);
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_cuvs_inject_build_oom: daemon returned status %d", rc)));
    }
    PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(pg_cuvs_gc_orphans);
Datum
pg_cuvs_gc_orphans(PG_FUNCTION_ARGS)
{
    /* (db, idx) identity collected from a ".cagra"/".shards" anchor file. */
    typedef struct { uint32_t db; uint32_t idx; } GcId;
    bool             do_delete = PG_GETARG_BOOL(0);
    ReturnSetInfo   *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc        tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext    per_query_ctx;
    MemoryContext    oldcontext;
    const char      *idir;
    DIR             *dir;
    struct dirent   *ent;
    GcId            *ids = NULL;
    int              n_ids = 0, cap = 0;

    if (do_delete && !superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("must be superuser to delete orphan pg_cuvs artifacts")));

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required, but it is not allowed in this context")));
    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("return type must be a row type")));

    per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
    oldcontext = MemoryContextSwitchTo(per_query_ctx);
    tupstore = tuplestore_begin_heap(true, false, work_mem);
    rsinfo->returnMode = SFRM_Materialize;
    rsinfo->setResult  = tupstore;
    rsinfo->setDesc    = tupdesc;
    MemoryContextSwitchTo(oldcontext);

    idir = get_index_dir();

    /* Pass 1: collect identity anchors, then close the dir BEFORE any unlink.
     * Mutating the directory while readdir() is mid-stream is unspecified by
     * POSIX, so deletion must happen after the scan completes. */
    dir = opendir(idir);
    if (dir == NULL)
    {
        ereport(NOTICE,
                (errmsg("pg_cuvs_gc_orphans: index_dir \"%s\" not accessible (%m); nothing to do",
                        idir)));
        return (Datum) 0;
    }
    while ((ent = readdir(dir)) != NULL)
    {
        uint32_t           db_oid, index_oid;
        unsigned long long pg_xid = 0;
        char               tail[16] = {0};
        char               extra;
        bool               dup = false;

        /* Identity anchors: unsharded ".cagra", sharded ".shards", flat ".vectors",
         * ivfpq ".ivfpq", and unsettled legacy REINDEX journals. */
        if (cuvs_parse_index_filename(ent->d_name, &db_oid, &index_oid) != 0)
        {
            if (sscanf(ent->d_name, "%u_%u.%15s", &db_oid, &index_oid, tail) == 3 &&
                (strcmp(tail, "shards") == 0 || strcmp(tail, "vectors") == 0 ||
                 strcmp(tail, "ivfpq") == 0))
            {
                /* matched */
            }
            else if (sscanf(ent->d_name, ".legacy-reindex-%u-%u%c", &db_oid, &index_oid, &extra) == 2 &&
                     db_oid && index_oid)
            {
                /* matched */
            }
            else if (sscanf(ent->d_name, ".legacy-pg-reindex-%u-%u-current%c", &db_oid, &index_oid, &extra) == 2 &&
                     db_oid && index_oid)
            {
                /* matched */
            }
            else if (sscanf(ent->d_name, ".legacy-pg-reindex-%u-%u-%llu%c", &db_oid, &index_oid, &pg_xid, &extra) == 3 &&
                     db_oid && index_oid && pg_xid)
            {
                /* matched */
            }
            else
                continue;
        }
        for (int j = 0; j < n_ids; j++)
            if (ids[j].db == db_oid && ids[j].idx == index_oid)
            {
                dup = true;
                break;
            }
        if (dup)
            continue;
        if (n_ids == cap)
        {
            cap = cap ? cap * 2 : 16;
            ids = ids ? repalloc(ids, cap * sizeof(GcId))
                      : palloc(cap * sizeof(GcId));
        }
        ids[n_ids].db = db_oid;
        ids[n_ids].idx = index_oid;
        n_ids++;
    }
    closedir(dir);

    /* Pass 2: classify against catalog authority, act, emit. */
    for (int i = 0; i < n_ids; i++)
    {
        uint32_t    db_oid = ids[i].db;
        uint32_t    index_oid = ids[i].idx;
        const char *reason;
        const char *action;
        bool        is_orphan;
        Datum       values[GC_ORPHANS_NCOLS];
        bool        nulls[GC_ORPHANS_NCOLS];

        if (db_oid == (uint32_t) MyDatabaseId)
        {
            HeapTuple tup = SearchSysCache1(RELOID, ObjectIdGetDatum((Oid) index_oid));
            if (HeapTupleIsValid(tup))
            {
                ReleaseSysCache(tup);
                continue;   /* live index in this DB — not an orphan */
            }
            reason = "missing_in_catalog";
            is_orphan = true;
        }
        else
        {
            char *dbname = get_database_name((Oid) db_oid);
            if (dbname == NULL)
            {
                reason = "dead_database";
                is_orphan = true;
            }
            else
            {
                pfree(dbname);
                reason = "unverifiable_other_db";   /* conservatively keep */
                is_orphan = false;
            }
        }

        if (!is_orphan)
            action = "skipped";
        else if (!do_delete)
            action = "would_delete";
        else
        {
            int rc = cuvs_ipc_drop(cuvs_socket_path, db_oid, index_oid);
            if (rc == CUVS_STATUS_OK)
            {
                cuvs_legacy_pg_clear_any_db(db_oid, (Oid) index_oid);
                action = "deleted";                 /* daemon freed VRAM + unlinked */
            }
            else
            {
                /* daemon down/unreachable — reclaim disk directly */
                int n = gc_unlink_family(idir, db_oid, index_oid);
                cuvs_legacy_pg_clear_any_db(db_oid, (Oid) index_oid);
                action = (n >= 0) ? "deleted" : "delete_failed";
            }
        }

        memset(nulls, 0, sizeof(nulls));
        values[0] = ObjectIdGetDatum((Oid) db_oid);
        values[1] = ObjectIdGetDatum((Oid) index_oid);
        values[2] = CStringGetTextDatum(reason);
        values[3] = CStringGetTextDatum(action);
        tuplestore_putvalues(tupstore, tupdesc, values, nulls);
    }

    return (Datum) 0;
}

/* ----------------------------------------------------------------
 * I3-B: manual cache control and cache/memory status (ops 30..37).
 *
 *   pg_cuvs_unload/load/pin/unpin(regclass)  index owner (or superuser)
 *   pg_cuvs_unload/unpin(db_oid, index_oid)  superuser only, any database
 *   pg_cuvs_reclaim_set(name, value)         superuser only
 *   pg_cuvs_index_status()                   rows filtered per caller
 *   pg_cuvs_memory_status()                  superuser or pg_monitor
 *
 * The SQL grants (REVOKE FROM PUBLIC) are the first gate; the checks here
 * hold even when a DBA grants EXECUTE more widely. Text parsing lives in
 * cuvs_status_text.c (unit tested without PG).
 * ---------------------------------------------------------------- */
#if PG_VERSION_NUM >= 160000
#define cuvs_rel_ownercheck(relid, roleid) \
    object_ownercheck(RelationRelationId, (relid), (roleid))
#else
#define cuvs_rel_ownercheck(relid, roleid) pg_class_ownercheck((relid), (roleid))
#endif

#define CUVS_MANUAL_MSG_LEN 256

static bool
cuvs_status_is_priv(void)
{
    /* pg_monitor is a member of pg_read_all_stats, so the second test covers both. */
    return superuser() || has_privs_of_role(GetUserId(), ROLE_PG_MONITOR) ||
           has_privs_of_role(GetUserId(), ROLE_PG_READ_ALL_STATS);
}

static void
cuvs_require_superuser(const char *fn)
{
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("must be superuser to call %s", fn)));
}

/* regclass target of a manual op: an existing index the caller owns. */
static void
cuvs_manual_check_index(Oid relid)
{
    char relkind = get_rel_relkind(relid);

    if (relkind == '\0')
        ereport(ERROR,
                (errcode(ERRCODE_UNDEFINED_TABLE),
                 errmsg("relation with OID %u does not exist", relid)));
    if (relkind != RELKIND_INDEX)
        ereport(ERROR,
                (errcode(ERRCODE_WRONG_OBJECT_TYPE),
                 errmsg("\"%s\" is not an index", get_rel_name(relid))));
    if (!cuvs_rel_ownercheck(relid, GetUserId()))
        aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_INDEX, get_rel_name(relid));
}

static Datum
cuvs_manual_result(int rc, const char *msg)
{
    if (rc == CUVS_STATUS_OK)
        PG_RETURN_TEXT_P(cstring_to_text(msg));
    if (rc == CUVS_STATUS_UNAVAILABLE)
        ereport(ERROR,
                (errcode(ERRCODE_CONNECTION_FAILURE),
                 errmsg("pg_cuvs: daemon unavailable")));
    cuvs_report_proto_mismatch(rc);
    if (msg[0] == '\0')
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_cuvs: daemon returned status %d", rc)));
    ereport(ERROR,
            (errcode(cuvs_status_msg_in_use(msg) ? ERRCODE_OBJECT_IN_USE
                                                 : ERRCODE_INTERNAL_ERROR),
             errmsg("pg_cuvs: %s", msg)));
    pg_unreachable();
}

static Datum
cuvs_manual_rel(FunctionCallInfo fcinfo, uint32 op)
{
    Oid  relid = PG_GETARG_OID(0);
    char msg[CUVS_MANUAL_MSG_LEN];
    int  rc;

    cuvs_manual_check_index(relid);
#ifdef CUVS_PAGE_FORMAT
    if (!ConditionalLockRelationOid(relid, AccessShareLock))
        ereport(ERROR, (errcode(ERRCODE_LOCK_NOT_AVAILABLE),
                        errmsg("could not check the index format while its relation is locked")));
    Relation target = index_open(relid, NoLock);
    if (cuvs_relation_is_page_cagra(target))
    {
        bool loaded = false;

        if (target->rd_createSubid != InvalidSubTransactionId ||
            target->rd_newRelfilelocatorSubid != InvalidSubTransactionId)
            ereport(ERROR,
                    (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                     errmsg("cannot manage the graph before the page-format build commits"),
                     errhint("Run the operation after committing the index build.")));
        if (op == CUVS_OP_LOAD || op == CUVS_OP_PIN)
        {
            int load_status = CUVS_STATUS_ERROR;
            bool lock_busy = false;
            bool rel_missing = false;
            const char *fn = (op == CUVS_OP_PIN) ? "pg_cuvs_pin" : "pg_cuvs_load";

            if (RecoveryInProgress() || !target->rd_index->indisvalid ||
                !target->rd_index->indisready || !target->rd_index->indislive)
                ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                errmsg("cannot load a page-format index during recovery or before it is usable")));
            if (!cuvs_cagra_load_committed_status(&target, &loaded, &load_status,
                                                  &lock_busy, &rel_missing))
            {
                if (target != NULL)
                    index_close(target, AccessShareLock);
                CHECK_FOR_INTERRUPTS();
                if (rel_missing)
                    ereport(ERROR, (errcode(ERRCODE_UNDEFINED_TABLE),
                                    errmsg("relation with OID %u does not exist", relid)));
                if (load_status == CUVS_STATUS_UNAVAILABLE)
                    ereport(ERROR, (errcode(ERRCODE_CONNECTION_FAILURE),
                                    errmsg("pg_cuvs: daemon unavailable")));
                if (load_status == CUVS_STATUS_PAGE_RECOVERY_BUSY)
                {
                    bool index_busy = lock_busy && cuvs_cagra_load_busy_on_index();

                    ereport(ERROR, (errcode(ERRCODE_LOCK_NOT_AVAILABLE),
                                    errmsg("could not load the committed page-format graph: %s",
                                           index_busy ? "index lock is busy"
                                           : lock_busy ? "table lock is busy"
                                                       : "recovery or GPU build is busy"),
                                    errdetail("%s", index_busy
                                              ? "Another DROP INDEX, REINDEX, or similar operation held a conflicting lock on the index."
                                              : lock_busy
                                              ? "Another recovery, VACUUM, or maintenance operation held ShareUpdateExclusiveLock on the table."
                                              : "Another page-format recovery or GPU build kept the GPU busy."),
                                    errhint("Retry %s() after the active operation finishes.", fn)));
                }
                if (load_status == CUVS_STATUS_PAGE_OVERLAY_HOST_FULL)
                    ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                                    errmsg("could not load the committed page-format graph: insufficient host memory budget"),
                                    errdetail("The daemon's page-overlay host budget (--page-overlay-host-bytes) is exhausted."),
                                    errhint("Retry later or raise --page-overlay-host-bytes.")));
                if (load_status == CUVS_STATUS_OOM_FALLBACK)
                    ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                                    errmsg("could not load the committed page-format graph: insufficient GPU capacity"),
                                    errdetail("Insufficient GPU capacity or index registry slots for the page-format graph.")));
                ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                errmsg("could not load the committed page-format graph")));
            }
            if (op == CUVS_OP_LOAD)
            {
                index_close(target, AccessShareLock);
                PG_RETURN_TEXT_P(cstring_to_text(loaded ? "loaded" : "already resident"));
            }
        }
        if (op == CUVS_OP_PIN || op == CUVS_OP_UNPIN)
        {
            CuvsCagraMeta meta;

            if (!cuvs_cagra_read_meta(target, &meta))
                ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                                errmsg("could not read the page-format graph identity")));
            CuvsPageSearchRequest request = {
                .length = sizeof(request), .system_identifier = GetSystemIdentifier(),
                .index_nonce = meta.index_nonce, .base_nonce = meta.base_nonce,
                .graph_nonce = meta.graph_nonce, .n_slots = meta.n_slots, .folded = meta.folded,
            };
            rc = cuvs_ipc_page_manual(cuvs_socket_path, op, MyDatabaseId, relid,
                                      &request, msg, sizeof(msg));
            index_close(target, AccessShareLock);
            if (rc == CUVS_STATUS_OK && loaded && strcmp(msg, "pinned") == 0)
                PG_RETURN_TEXT_P(cstring_to_text("loaded and pinned"));
            return cuvs_manual_result(rc, msg);
        }
        if (op != CUVS_OP_UNLOAD && op != CUVS_OP_UNPIN)
            cuvs_require_legacy_operation(target);
        if (op == CUVS_OP_UNLOAD)
            op = CUVS_OP_UNLOAD_PAGE_LEGACY;
    }
    cuvs_identity_for(relid, target);
    index_close(target, NoLock);
    UnlockRelationOid(relid, AccessShareLock);
#else
    {
        Relation target = index_open(relid, AccessShareLock);
        cuvs_identity_for(relid, target);
        index_close(target, AccessShareLock);
    }
#endif
    rc = cuvs_ipc_manual(cuvs_socket_path, op, (uint32_t) MyDatabaseId,
                         (uint32_t) relid, msg, sizeof(msg));
    cuvs_report_build_notice(relid);
    if (rc != CUVS_STATUS_OK && (op == CUVS_OP_LOAD || op == CUVS_OP_PIN))
    {
        Relation target = index_open(relid, AccessShareLock);
        cuvs_report_admission(CUVS_ADMISSION_OBJ_LOAD, relid, target);
        index_close(target, AccessShareLock);
    }
    return cuvs_manual_result(rc, msg);
}

static Datum
cuvs_manual_oid(FunctionCallInfo fcinfo, uint32 op, const char *fn)
{
    char msg[CUVS_MANUAL_MSG_LEN];
    int  rc;

    cuvs_require_superuser(fn);
#ifdef CUVS_PAGE_FORMAT
    if (op == CUVS_OP_UNPIN)
    {
        CuvsPageSearchRequest request = {
            .length = sizeof(request), .system_identifier = GetSystemIdentifier(),
        };
        rc = cuvs_ipc_page_manual(cuvs_socket_path, op, PG_GETARG_OID(0), PG_GETARG_OID(1),
                                  &request, msg, sizeof(msg));
        if (rc != CUVS_STATUS_NOT_FOUND)
            return cuvs_manual_result(rc, msg);
    }
#endif
    rc = cuvs_ipc_manual(cuvs_socket_path, op, (uint32_t) PG_GETARG_OID(0),
                         (uint32_t) PG_GETARG_OID(1), msg, sizeof(msg));
    return cuvs_manual_result(rc, msg);
}

PG_FUNCTION_INFO_V1(pg_cuvs_unload);
Datum
pg_cuvs_unload(PG_FUNCTION_ARGS)
{
    return cuvs_manual_rel(fcinfo, CUVS_OP_UNLOAD);
}

PG_FUNCTION_INFO_V1(pg_cuvs_load);
Datum
pg_cuvs_load(PG_FUNCTION_ARGS)
{
    return cuvs_manual_rel(fcinfo, CUVS_OP_LOAD);
}

PG_FUNCTION_INFO_V1(pg_cuvs_pin);
Datum
pg_cuvs_pin(PG_FUNCTION_ARGS)
{
    return cuvs_manual_rel(fcinfo, CUVS_OP_PIN);
}

PG_FUNCTION_INFO_V1(pg_cuvs_unpin);
Datum
pg_cuvs_unpin(PG_FUNCTION_ARGS)
{
    return cuvs_manual_rel(fcinfo, CUVS_OP_UNPIN);
}

PG_FUNCTION_INFO_V1(pg_cuvs_unload_oid);
Datum
pg_cuvs_unload_oid(PG_FUNCTION_ARGS)
{
    return cuvs_manual_oid(fcinfo, CUVS_OP_UNLOAD, "pg_cuvs_unload(oid, oid)");
}

PG_FUNCTION_INFO_V1(pg_cuvs_unpin_oid);
Datum
pg_cuvs_unpin_oid(PG_FUNCTION_ARGS)
{
    return cuvs_manual_oid(fcinfo, CUVS_OP_UNPIN, "pg_cuvs_unpin(oid, oid)");
}

PG_FUNCTION_INFO_V1(pg_cuvs_reclaim_set);
Datum
pg_cuvs_reclaim_set(PG_FUNCTION_ARGS)
{
    char *name;
    char *value;
    char  msg[CUVS_MANUAL_MSG_LEN];
    int   rc;

    cuvs_require_superuser("pg_cuvs_reclaim_set");
    name = text_to_cstring(PG_GETARG_TEXT_PP(0));
    value = text_to_cstring(PG_GETARG_TEXT_PP(1));
    rc = cuvs_ipc_reclaim_set(cuvs_socket_path, name, value, msg, sizeof(msg));
    if (rc == CUVS_STATUS_OK)
        PG_RETURN_TEXT_P(cstring_to_text(msg));
    if (rc == CUVS_STATUS_UNAVAILABLE)
        ereport(ERROR,
                (errcode(ERRCODE_CONNECTION_FAILURE),
                 errmsg("pg_cuvs: daemon unavailable")));
    cuvs_report_proto_mismatch(rc);
    ereport(ERROR,
            (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
             msg[0] ? errmsg("pg_cuvs: %s", msg)
                    : errmsg("pg_cuvs: daemon returned status %d", rc)));
    PG_RETURN_NULL();
}

/* Materialize-mode SRF setup shared by the two status functions. */
static Tuplestorestate *
cuvs_status_srf_begin(FunctionCallInfo fcinfo, TupleDesc *tupdesc)
{
    ReturnSetInfo   *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    Tuplestorestate *tupstore;
    MemoryContext    oldcontext;

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required, but it is not allowed in this context")));
    if (get_call_result_type(fcinfo, NULL, tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("return type must be a row type")));

    oldcontext = MemoryContextSwitchTo(rsinfo->econtext->ecxt_per_query_memory);
    tupstore = tuplestore_begin_heap(true, false, work_mem);
    rsinfo->returnMode = SFRM_Materialize;
    rsinfo->setResult  = tupstore;
    rsinfo->setDesc    = *tupdesc;
    MemoryContextSwitchTo(oldcontext);
    return tupstore;
}

/* Fetch a text op into palloc'd memory. NULL when the daemon is unreachable;
 * any other failure is an ERROR (e.g. a daemon that predates the op). */
static char *
cuvs_status_fetch(uint32 op, size_t *len)
{
    char  *raw = NULL;
    char  *copy;
    size_t n = 0;
    int    rc = cuvs_ipc_text(cuvs_socket_path, op, &raw, &n);

    if (rc == CUVS_STATUS_UNAVAILABLE)
        return NULL;
    if (rc != CUVS_STATUS_OK)
    {
        cuvs_report_proto_mismatch(rc);
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_cuvs: status op %u failed (daemon status %d)", op, rc)));
    }
    copy = palloc(n + 1);
    memcpy(copy, raw, n);
    copy[n] = '\0';
    free(raw);
    *len = n;
    return copy;
}

static void
cuvs_status_row_datums(char **f, const char *kinds, int ncols, int row,
                       Datum *values, bool *nulls)
{
    for (int c = 0; c < ncols; c++)
    {
        int64_t v;
        int     isnull;

        if (cuvs_status_parse_field(kinds[c], f[c], &v, &isnull) != 0)
            ereport(ERROR,
                    (errcode(ERRCODE_PROTOCOL_VIOLATION),
                     errmsg("pg_cuvs: malformed status field %d in row %d: \"%.64s\"",
                            c + 1, row, f[c])));
        nulls[c] = isnull != 0;
        values[c] = (Datum) 0;
        if (isnull)
            continue;
        switch (kinds[c])
        {
            case CUVS_SF_OID:
                values[c] = ObjectIdGetDatum((Oid) v);
                break;
            case CUVS_SF_INT:
            case CUVS_SF_GPU:
                values[c] = Int32GetDatum((int32) v);
                break;
            case CUVS_SF_I64:
            case CUVS_SF_I64N:      /* I3-E */
                values[c] = Int64GetDatum((int64) v);
                break;
            case CUVS_SF_TIME:
                values[c] = TimestampTzGetDatum(time_t_to_timestamptz((pg_time_t) v));
                break;
            case CUVS_SF_BOOL:
            case CUVS_SF_TRI:
                values[c] = BoolGetDatum(v != 0);
                break;
            case CUVS_SF_TEXT:
                values[c] = CStringGetTextDatum(f[c]);
                break;
        }
    }
}

/* Name and ownership of an index in this database, read from one syscache
 * tuple so a concurrent DROP yields "not found" rather than an ERROR. */
static bool
cuvs_status_index_info(Oid relid, char **qualname, bool *owns)
{
    HeapTuple     tup = SearchSysCache1(RELOID, ObjectIdGetDatum(relid));
    Form_pg_class form;
    bool          found = false;

    if (!HeapTupleIsValid(tup))
        return false;
    form = (Form_pg_class) GETSTRUCT(tup);
    if (form->relkind == RELKIND_INDEX)
    {
        *qualname = quote_qualified_identifier(get_namespace_name(form->relnamespace),
                                               NameStr(form->relname));
        *owns = superuser() || has_privs_of_role(GetUserId(), form->relowner);
        found = true;
    }
    ReleaseSysCache(tup);
    /* An owner a row-level security policy applies to (FORCE ROW LEVEL SECURITY) is a caller the policy hides
     * rows from: it does not get the counters of its own index either, which move with the rounds a call needs
     * (see cuvs_stats_row_visible). */
    if (found && *owns && !superuser())
    {
        Oid heap_oid = IndexGetRelation(relid, true);

        if (OidIsValid(heap_oid) && check_enable_rls(heap_oid, InvalidOid, true) == RLS_ENABLED)
            *owns = false;
    }
    return found;
}

/* Shared walk: header check, exact field count, typed columns. With
 * index_rows the first output column is index_name and rows are filtered by
 * cuvs_status_row_visible. */
static void
cuvs_status_emit(FunctionCallInfo fcinfo, uint32 op, const char *header,
                 int ncols, const char *kinds, bool index_rows)
{
    TupleDesc        tupdesc;
    Tuplestorestate *tupstore = cuvs_status_srf_begin(fcinfo, &tupdesc);
    int              off = index_rows ? 1 : 0;
    bool             is_priv = cuvs_status_is_priv();
    size_t           len = 0;
    size_t           pos = 0;
    char            *text;
    char           **f;
    Datum           *values;
    bool            *nulls;
    const char      *line;
    size_t           line_len;
    int              row = 0;
    int              r;

    if (tupdesc->natts != ncols + off)
        ereport(ERROR,
                (errcode(ERRCODE_DATATYPE_MISMATCH),
                 errmsg("pg_cuvs: status function returns %d columns, expected %d",
                        tupdesc->natts, ncols + off),
                 errhint("ALTER EXTENSION pg_cuvs UPDATE to match the installed library.")));

    text = cuvs_status_fetch(op, &len);
    if (text == NULL)
        return;     /* daemon down -> empty result, not an error */
    if (!cuvs_status_check_header(text, len, header, &pos))
        ereport(ERROR,
                (errcode(ERRCODE_PROTOCOL_VIOLATION),
                 errmsg("pg_cuvs: status layout mismatch"),
                 errdetail("The daemon's column header differs from this library's; "
                           "co-deploy pg_cuvs.so and pg_cuvs_server.")));

    f = palloc(sizeof(char *) * ncols);
    values = palloc(sizeof(Datum) * (ncols + off));
    nulls = palloc(sizeof(bool) * (ncols + off));
    while ((r = cuvs_status_next_line(text, len, &pos, &line, &line_len)) == 1)
    {
        row++;
        if (cuvs_status_split((char *) line, line_len, f, ncols) != ncols)
            ereport(ERROR,
                    (errcode(ERRCODE_PROTOCOL_VIOLATION),
                     errmsg("pg_cuvs: status row %d does not have %d fields", row, ncols)));
        cuvs_status_row_datums(f, kinds, ncols, row, values + off, nulls + off);
        if (index_rows)
        {
            Oid   row_db = DatumGetObjectId(values[1]);
            Oid   row_index = DatumGetObjectId(values[2]);
            char *qualname = NULL;
            bool  owns = false;

            if (row_db == MyDatabaseId)
                (void) cuvs_status_index_info(row_index, &qualname, &owns);
            if (!cuvs_status_row_visible(is_priv, row_db, MyDatabaseId, owns))
                continue;
#ifdef CUVS_PAGE_FORMAT
            if (row_db == MyDatabaseId && strcmp(f[3], "page_cagra") != 0 &&
                cuvs_oid_is_page_cagra(row_index, NULL))
                continue;
#endif
            nulls[0] = qualname == NULL;
            values[0] = qualname ? CStringGetTextDatum(qualname) : (Datum) 0;
        }
        tuplestore_putvalues(tupstore, tupdesc, values, nulls);
    }
    if (r < 0)
        ereport(ERROR,
                (errcode(ERRCODE_PROTOCOL_VIOLATION),
                 errmsg("pg_cuvs: status text truncated after row %d", row)));
}

PG_FUNCTION_INFO_V1(pg_cuvs_index_status);
Datum
pg_cuvs_index_status(PG_FUNCTION_ARGS)
{
    cuvs_status_emit(fcinfo, CUVS_OP_INDEX_STATUS,
                     CUVS_INDEX_STATUS_COLS CUVS_INDEX_STATUS_COLS_I3E CUVS_INDEX_STATUS_COLS_RERANK,
                     CUVS_INDEX_STATUS_NCOLS + CUVS_INDEX_STATUS_NCOLS_I3E + CUVS_INDEX_STATUS_NCOLS_RERANK,
                     CUVS_INDEX_STATUS_KINDS CUVS_INDEX_STATUS_KINDS_I3E CUVS_INDEX_STATUS_KINDS_RERANK, true);
    return (Datum) 0;
}

PG_FUNCTION_INFO_V1(pg_cuvs_memory_status);
Datum
pg_cuvs_memory_status(PG_FUNCTION_ARGS)
{
    /* Daemon-wide totals: rows for a superuser and for a member of pg_monitor or pg_read_all_stats; an empty
     * result, not an error, for everyone else (the same rule as pg_cuvs_gpu_cache_stats). */
    if (!cuvs_status_is_priv())
    {
        TupleDesc empty_desc;

        (void) cuvs_status_srf_begin(fcinfo, &empty_desc);
        return (Datum) 0;
    }
    cuvs_status_emit(fcinfo, CUVS_OP_MEMORY_STATUS,
                     CUVS_MEMORY_STATUS_COLS CUVS_MEMORY_STATUS_COLS_I3E,
                     CUVS_MEMORY_STATUS_NCOLS + CUVS_MEMORY_STATUS_NCOLS_I3E,
                     CUVS_MEMORY_STATUS_KINDS CUVS_MEMORY_STATUS_KINDS_I3E, false);
    return (Datum) 0;
}

/* I3-E (C8): in-flight unlocked CAGRA builds, read from the pool status v2
 * reply (builds[]). EXECUTE is PUBLIC; rows are filtered like index_status:
 * superuser and pg_monitor see every build, other roles only builds of an
 * index of the current database they own. A CREATE INDEX build's index is
 * not yet visible to other sessions, so only privileged callers see it.
 * Empty when the daemon (or its pool status) is unavailable. */
#define CUVS_BUILD_STATUS_NATTS 16
PG_FUNCTION_INFO_V1(pg_cuvs_build_status);
Datum
pg_cuvs_build_status(PG_FUNCTION_ARGS)
{
    TupleDesc          tupdesc;
    Tuplestorestate   *tupstore = cuvs_status_srf_begin(fcinfo, &tupdesc);
    bool               is_priv = cuvs_status_is_priv();
    CuvsRmmPoolStatus *st = palloc(sizeof(CuvsRmmPoolStatus));
    int                rc;

    if (tupdesc->natts != CUVS_BUILD_STATUS_NATTS)
        ereport(ERROR,
                (errcode(ERRCODE_DATATYPE_MISMATCH),
                 errmsg("pg_cuvs: status function returns %d columns, expected %d",
                        tupdesc->natts, CUVS_BUILD_STATUS_NATTS),
                 errhint("ALTER EXTENSION pg_cuvs UPDATE to match the installed library.")));
    rc = cuvs_ipc_rmm_pool_status(cuvs_socket_path, st);
    if (rc == CUVS_STATUS_UNAVAILABLE)
        return (Datum) 0;
    if (rc != CUVS_STATUS_OK)
    {
        cuvs_report_proto_mismatch(rc);
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pg_cuvs: pool status failed (daemon status %d)", rc)));
    }
    for (uint32_t i = 0; i < st->n_builds; i++)
    {
        CuvsBuildStatusRow *r = &st->builds[i];
        Datum  values[CUVS_BUILD_STATUS_NATTS];
        bool   nulls[CUVS_BUILD_STATUS_NATTS];
        char  *qualname = NULL;
        bool   owns = false;
        int    c = 0;

        if ((Oid) r->db_oid == MyDatabaseId)
            (void) cuvs_status_index_info((Oid) r->index_oid, &qualname, &owns);
        if (!cuvs_status_row_visible(is_priv, r->db_oid, (uint32_t) MyDatabaseId, owns))
            continue;
        r->algo[sizeof(r->algo) - 1] = '\0';
        r->path[sizeof(r->path) - 1] = '\0';
        r->phase[sizeof(r->phase) - 1] = '\0';
        memset(nulls, 0, sizeof(nulls));
        nulls[c] = qualname == NULL;
        values[c++] = qualname ? CStringGetTextDatum(qualname) : (Datum) 0;
        nulls[c] = r->gpu < 0;
        values[c++] = Int32GetDatum(r->gpu);
        values[c++] = ObjectIdGetDatum((Oid) r->db_oid);
        values[c++] = ObjectIdGetDatum((Oid) r->index_oid);
        values[c++] = CStringGetTextDatum(r->algo);
        values[c++] = CStringGetTextDatum(r->path);
        /* wall clock microseconds since the Unix epoch -> timestamptz */
        values[c++] = TimestampTzGetDatum((TimestampTz) r->started_at_us -
                                          ((TimestampTz) (POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) *
                                           SECS_PER_DAY * USECS_PER_SEC));
        values[c++] = Int64GetDatum(r->n);
        values[c++] = Int32GetDatum((int32) r->dim);
        values[c++] = Int64GetDatum((int64) r->final_bytes);
        values[c++] = Int64GetDatum((int64) r->scratch_bytes);
        values[c++] = Int64GetDatum((int64) r->reserved_n_bytes);
        values[c++] = CStringGetTextDatum(r->policy == 1 ? "managed" : "error");
        nulls[c] = !r->lw_ub_valid;
        values[c++] = Int64GetDatum(r->lw_ub_bytes > (uint64) PG_INT64_MAX
                                    ? PG_INT64_MAX : (int64) r->lw_ub_bytes);
        values[c++] = CStringGetTextDatum(r->lw_ub_valid ? "admission" : "none");
        values[c++] = CStringGetTextDatum(r->phase);
        Assert(c == CUVS_BUILD_STATUS_NATTS);
        tuplestore_putvalues(tupstore, tupdesc, values, nulls);
    }
    pfree(st);
    return (Datum) 0;
}

/* ----------------------------------------------------------------
 * cuvs_filtered_knn — D-wedge spike: Option B Function API
 *
 * cuvs_filtered_knn(index_rel regclass,
 *                   query     vector,
 *                   filter_tids bigint[],   -- sorted encoded TIDs; NULL = no filter
 *                   k         int)
 * RETURNS TABLE (ctid tid, distance float4)
 *
 * Bypasses the AM scan path so non-index quals (e.g. tenant_id = $1) can
 * be passed as an explicit TID set.  The daemon post-filters BF results to
 * only the provided TIDs.  Degrades to unfiltered BF only when filter_tids is
 * NULL; an empty array returns no rows.
 * ---------------------------------------------------------------- */
PG_FUNCTION_INFO_V1(cuvs_filtered_knn);
Datum
cuvs_filtered_knn(PG_FUNCTION_ARGS)
{
    ReturnSetInfo   *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    TupleDesc        tupdesc;
    Tuplestorestate *tupstore;
    MemoryContext    per_query_ctx, oldcontext;

    Oid        index_oid   = PG_GETARG_OID(0);
    Datum      query_datum = PG_GETARG_DATUM(1);
    /* arg 2: filter_tids bigint[] — may be NULL */
    int        k = PG_GETARG_INT32(3);

    if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("set-valued function called in context that cannot accept a set")));
    if (!(rsinfo->allowedModes & SFRM_Materialize))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("materialize mode required, but it is not allowed in this context")));
    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("return type must be a row type")));

    if (k < 1 || k > 2000)
        ereport(ERROR,
                (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                 errmsg("cuvs_filtered_knn: k must be between 1 and 2000")));

    /* --- The table first, then its index, as every query locks them. The lock is taken before the policy
     * is looked at (below), held to the end of the transaction as a query's lock is: a concurrent
     * ALTER TABLE ... ENABLE ROW LEVEL SECURITY waits for this call instead of slipping in between the
     * decision and the search. --- */
    {
        Oid first_heap = IndexGetRelation(index_oid, true);

        if (OidIsValid(first_heap))
        {
            cuvs_require_table_select(first_heap);
            LockRelationOid(first_heap, AccessShareLock);
        }
    }

    /* --- Open index to validate and get metric. --- */
    /* Lock the table first, to the end of the transaction, as a scan does: each wait of a DROP INDEX CONCURRENTLY waits for the
     * transactions holding a lock on the table when it starts, so an index this search found maintained stays so for the search's
     * snapshot. A relation that is not an index gets index_open's error. */
    {
        Oid knn_heap = IndexGetRelation(index_oid, true);
        if (OidIsValid(knn_heap))
            LockRelationOid(knn_heap, AccessShareLock);
        /* A lock this transaction already held does not process invalidations; read the current pg_index flags. */
        AcceptInvalidationMessages();
    }
    Relation  indexRel = index_open(index_oid, AccessShareLock);
    Oid       cagra_am = get_am_oid("cagra", true);
    if (!OidIsValid(cagra_am) || indexRel->rd_rel->relam != cagra_am)
    {
        bool is_ivfpq = cuvs_index_is_ivfpq(indexRel);
        char *index_name = pstrdup(RelationGetRelationName(indexRel));

        index_close(indexRel, AccessShareLock);
        if (is_ivfpq)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("pg_cuvs: filtered search is not supported for IVF-PQ index \"%s\"",
                            index_name),
                     errdetail("cuvs_filtered_knn and filtered GPU scans run on an unsharded CAGRA index only."),
                     errhint("For filtered GPU search, create a CAGRA index instead: "
                             "CREATE INDEX ... USING cagra (col opclass).")));
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("cuvs_filtered_knn: relation is not a \"USING cagra\" index")));
    }
    cuvs_require_maintained_index(indexRel, false, "cuvs_filtered_knn");
    uint32_t metric = cuvs_index_metric(indexRel);
    Oid heap_oid = IndexGetRelation(index_oid, false);
    bool page_format = cuvs_cagra_has_pages(indexRel);

    cuvs_require_table_select(heap_oid);
    /* The table is locked above, before this decision. A caller the table's row-level security policy
     * applies to gets only rows the policy shows it. */
    bool rls = cuvs_rls_applies_to_caller(heap_oid);
#ifndef CUVS_PAGE_FORMAT
    if (page_format)
        cuvs_cagra_require_legacy(indexRel);
#endif
    index_close(indexRel, page_format ? NoLock : AccessShareLock);

    /* --- Query vector. --- */
    PgVector *qvec = DatumGetPgVector(query_datum);
    int       dim  = qvec->dim;

    /* --- Deconstruct filter_tids bigint[] if provided. --- */
    uint64_t *filter_arr = NULL;
    uint32_t  n_filter   = 0;
    bool      empty_filter = false;   /* non-NULL array with zero elements */
    if (!PG_ARGISNULL(2))
    {
        ArrayType *farr = PG_GETARG_ARRAYTYPE_P(2);
        int16  elmlen;
        bool   elmbyval;
        char   elmalign;
        Datum *elems;
        bool  *elnulls;
        int    nelems;

        get_typlenbyvalalign(INT8OID, &elmlen, &elmbyval, &elmalign);
        deconstruct_array(farr, INT8OID, elmlen, elmbyval, elmalign,
                          &elems, &elnulls, &nelems);
        if (nelems > 0)
        {
            filter_arr = palloc((size_t)nelems * sizeof(uint64_t));
            for (int i = 0; i < nelems; i++)
                filter_arr[i] = elnulls[i] ? 0 : (uint64_t) DatumGetInt64(elems[i]);
            n_filter = (uint32_t) nelems;
        }
        else
            empty_filter = true;
    }

    /*
     * A caller the policy applies to: the whitelist keeps only the keys of rows it can see, so a key
     * of a row the policy hides cannot be probed. The result is then the one the visible keys alone
     * would give, and a whitelist without a visible key answers like an empty one.
     */
    if (rls && filter_arr != NULL && n_filter > 0)
    {
        int64     n_visible = 0;
        uint64_t *visible = cuvs_rls_visible_of(heap_oid, filter_arr, (int64) n_filter, &n_visible);

        if (n_visible == 0)
        {
            empty_filter = true;
            filter_arr = NULL;
            n_filter = 0;
        }
        else
        {
            filter_arr = visible;
            n_filter = (uint32_t) n_visible;
        }
    }

    /*
     * An EMPTY whitelist is not the same as NULL. NULL means "no filter" and
     * degrades to unfiltered BF, which is the documented contract. An empty
     * array means "nothing passes" and must return zero rows — collapsing it to
     * n_filter == 0 handed back the unfiltered top-k instead, so a predicate
     * that legitimately matches nothing returned the whole corpus. Answer here;
     * there is nothing to ask the daemon.
     */
    if (empty_filter)
    {
        oldcontext = MemoryContextSwitchTo(
            rsinfo->econtext->ecxt_per_query_memory);
        rsinfo->returnMode = SFRM_Materialize;
        rsinfo->setResult  = tuplestore_begin_heap(true, false, work_mem);
        rsinfo->setDesc    = tupdesc;
        MemoryContextSwitchTo(oldcontext);
        PG_RETURN_NULL();
    }

    /* --- IPC call. --- */
    /*
     * use_filter:    caller provided a non-empty TID whitelist.
     * use_prefilter: 3O GPU BITSET path when selectivity < filter_auto_threshold.
     */
    {
        bool      use_filter    = (filter_arr != NULL && n_filter > 0);
        bool      use_prefilter = false;
        bool      use_stream_bf = false;

        if (use_filter &&
            (cuvs_filter_auto_threshold > 0.0 ||
             cuvs_stream_bf_selectivity_threshold > 0.0))
        {
            Oid routing_heap_oid = IndexGetRelation((Oid) index_oid, true);
            if (OidIsValid(routing_heap_oid))
            {
                Relation hr = try_relation_open(routing_heap_oid, AccessShareLock);
                if (hr)
                {
                    double N = (double) hr->rd_rel->reltuples;
                    if (N > 0.0)
                    {
                        double sel = (double) n_filter / N;
                        /* ADR-064 streaming BF (out-of-core) takes precedence over
                         * the in-VRAM 3O prefilter when both thresholds fire. */
                        if (cuvs_stream_bf_selectivity_threshold > 0.0 &&
                            sel < cuvs_stream_bf_selectivity_threshold)
                            use_stream_bf = true;
                        else if (cuvs_filter_auto_threshold > 0.0 &&
                                 sel < cuvs_filter_auto_threshold)
                            use_prefilter = true;
                    }
                    relation_close(hr, AccessShareLock);
                }
            }
        }

        int       k_fetch    = use_filter && !page_format
                               ? cuvs_k_with_tombstone_slack((Oid)index_oid, k)
                               : k;
        int       emit_limit;
        int       rc;
        int       n_results  = 0;
        uint32_t  latency_us = 0;
        uint64_t *tids_out   = palloc((size_t)k_fetch * sizeof(uint64_t));
        float    *dists_out  = palloc((size_t)k_fetch * sizeof(float));

#ifdef CUVS_PAGE_FORMAT
        if (page_format)
        {
            int fb_reason = CUVS_FB_NONE;

            if (page_search_sql(index_oid, heap_oid, qvec->x, 1, dim, k, 1,
                                filter_arr, n_filter,
                                use_stream_bf ? CUVS_PAGE_FILTER_STREAM :
                                use_prefilter ? CUVS_PAGE_FILTER_CAGRA : CUVS_PAGE_FILTER_BF,
                                tids_out, dists_out, &fb_reason))
                n_results = k;
            else
            {
                cuvs_fb_record(index_oid, fb_reason);
                n_results = cuvs_cagra_sql_exact(index_oid, metric, dim, qvec->x, 1, k,
                                                 filter_arr, n_filter, tids_out, dists_out, false);
            }
            rc = CUVS_STATUS_OK;
        }
        else
#endif
        if (use_filter)
        {
            int  delta_merged = 0;
            /* Rows added to the GPU index since the build, and a sharded index, are not in what a filtered
             * search reads: the table answers for a caller the policy applies to. */
            bool answer_from_table = rls && cuvs_rls_brute_force_unusable(index_oid, true);

            rc = CUVS_STATUS_OK;
            if (answer_from_table)
                use_stream_bf = false;
            if (use_stream_bf)
            {
                if (!cuvs_build_current_oid(index_oid))   /* no exact path here */
                    cuvs_report_not_current(index_oid);
                cuvs_identity_oid(index_oid);
                rc = cuvs_ipc_search_stream_bf(
                    cuvs_socket_path,
                    (uint32_t) MyDatabaseId,
                    (uint32_t) index_oid,
                    qvec->x,
                    dim, k_fetch, metric,
                    filter_arr, n_filter,
                    cuvs_stream_bf_chunk_vectors,
                    tids_out, dists_out, &n_results, &latency_us);
                if (rc == CUVS_STATUS_NO_VECTORS)
                {
                    use_stream_bf = false;
                    use_prefilter = true;
                }
            }

            if (answer_from_table)
                rc = CUVS_STATUS_NO_VECTORS;      /* not asked: the table below answers */
            else if (!use_stream_bf)
            {
                if (!cuvs_build_current_oid(index_oid))   /* no exact path here */
                    cuvs_report_not_current(index_oid);
                /* A caller a policy applies to answers from the table above (answer_from_table). */
                if (cuvs_index_sharded_oid((Oid) index_oid))
                    cuvs_refuse_sharded_filter((Oid) index_oid);
                cuvs_identity_oid(index_oid);
                rc = cuvs_ipc_search_filtered(
                    cuvs_socket_path,
                    (uint32_t) MyDatabaseId,
                    (uint32_t) index_oid,
                    qvec->x,
                    dim, k_fetch, metric,
                    1,   /* search_mode = brute_force */
                    (uint32_t) cuvs_bf_precision,
                    filter_arr, n_filter,
                    tids_out, dists_out, &n_results, &latency_us, &delta_merged,
                    (int) use_prefilter, cuvs_stream_bf_chunk_vectors);
            }

            /* Merge .delta pending-insert rows (filtered) and apply tombstones. */
            if (rc == CUVS_STATUS_OK && cuvs_max_delta_rows > 0)
            {
                int do_cpu = (cuvs_delta_search_mode == 1)
                          || (cuvs_delta_search_mode == 0 && !delta_merged);

                if (rls)
                {
                    /* For a caller the policy applies to: the base rows a committed delete removed go first
                     * (a pending delta row may sit at the same TID), then the delta rows are merged in; a
                     * delta file that cannot be used sends the call to the table. */
                    cuvs_apply_tombstones_filtered((Oid) index_oid, tids_out, dists_out, &n_results);
                    if (do_cpu &&
                        !cuvs_merge_delta_filtered_soft((Oid) index_oid, qvec->x, dim, k_fetch, metric,
                                                        filter_arr, n_filter, tids_out, dists_out,
                                                        &n_results, true))
                        rc = CUVS_STATUS_NO_VECTORS;
                }
                else
                {
                    if (do_cpu)
                        cuvs_merge_delta_filtered(
                            (Oid) index_oid, qvec->x, dim, k_fetch, metric,
                            filter_arr, n_filter,
                            tids_out, dists_out, &n_results);
                    cuvs_apply_tombstones_filtered(
                        (Oid) index_oid, tids_out, dists_out, &n_results);
                }
            }
            /* A caller the policy applies to is never refused for a state of the index: the whitelist is
             * already reduced to visible rows, and the table holds their vectors (an index with rows added
             * since the build, no usable brute-force data, a sharded index). */
            if (rls && (answer_from_table ||
                        (rc != CUVS_STATUS_OK && cuvs_rls_daemon_has_no_answer(rc))))
            {
                int      one = 0;

                cuvs_rls_exact_from_table(heap_oid, index_oid, metric, qvec->x, dim, k, &one, 1,
                                          filter_arr, (int64) n_filter, tids_out, dists_out);
                rc = CUVS_STATUS_OK;
                n_results = 0;
                for (int i = 0; i < k && tids_out[i] != 0; i++)
                    n_results++;
            }
        }
        else if (rls)
        {
            /* No whitelist and a policy that applies: the k nearest rows the caller can see. */
            cuvs_rls_search_visible(heap_oid, index_oid, metric, qvec->x, 1, dim, k, false,
                                    "cuvs_filtered_knn", tids_out, dists_out);
            rc = CUVS_STATUS_OK;
            for (int i = 0; i < k && tids_out[i] != 0; i++)
                n_results++;
        }
        else
        {
            int delta_merged = 0;
            if (!cuvs_build_current_oid(index_oid))   /* no exact path here */
                cuvs_report_not_current(index_oid);
            cuvs_identity_oid(index_oid);
            rc = cuvs_ipc_search(
                cuvs_socket_path,
                (uint32_t) MyDatabaseId,
                (uint32_t) index_oid,
                qvec->x,
                dim, k, metric,
                1,   /* shard_overfetch */
                0,   /* parallel_fanout */
                0,   /* use_cpu_hnsw */
                1,   /* search_mode = brute_force */
                (uint32_t) cuvs_bf_precision,
                0,   /* bf_batch_wait_us */
                0,   /* cagra_batch_wait_us */
                (uint32_t) cuvs_delta_search_mode,
                tids_out, dists_out, &n_results,
                &latency_us, false, &delta_merged);
        }

        if (rc == CUVS_STATUS_CANCELED)
        {
            CHECK_FOR_INTERRUPTS();
            return (Datum) 0;
        }
        if (rc == CUVS_STATUS_STALE)
            cuvs_report_stale((Oid) index_oid);
        if (rc == CUVS_STATUS_NOT_CURRENT)
            cuvs_report_daemon_not_current((Oid) index_oid);
        if (rc != CUVS_STATUS_OK)
        {
            cuvs_report_proto_mismatch(rc);
            ereport(ERROR,
                    (errcode(ERRCODE_INTERNAL_ERROR),
                     errmsg("cuvs_filtered_knn: search failed (status %d)", rc),
                 cuvs_shm_error_detail()));
        }

        /* --- Materialize (ctid, distance) rows. --- */
        per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
        oldcontext = MemoryContextSwitchTo(per_query_ctx);
        tupstore = tuplestore_begin_heap(true, false, work_mem);
        rsinfo->returnMode = SFRM_Materialize;
        rsinfo->setResult  = tupstore;
        rsinfo->setDesc    = tupdesc;
        MemoryContextSwitchTo(oldcontext);

        emit_limit = Min(n_results, k);
        for (int i = 0; i < emit_limit; i++)
        {
            uint32_t        blk;
            uint16_t        off;
            ItemPointerData iptr;
            Datum           values[2];
            bool            isnull[2] = {false, false};

            if (tids_out[i] == 0)
                continue;

            cuvs_tid_decode(tids_out[i], &blk, &off);
            ItemPointerSet(&iptr, blk, off);
            values[0] = PointerGetDatum(&iptr);
            values[1] = Float4GetDatum(dists_out[i]);
            tuplestore_putvalues(tupstore, tupdesc, values, isnull);
        }
    }

    return (Datum) 0;
}

/* ================================================================
 * D-wedge spike: Option A — Custom Scan Node (ADR-063)
 *
 * GUC: cuvs.filtered_knn_hook = on  (default off)
 *
 * When on, set_rel_pathlist_hook fires for base relations that have:
 *   (1) a CAGRA index, (2) non-index quals, (3) an ORDER BY with a
 *   Const query vector.
 *
 * Execution:
 *   a. SeqScan heap with filter quals → sorted TID set
 *   b. cuvs_ipc_search_filtered (GPU BF post-filter)
 *   c. Return full heap tuples matched by result TIDs
 *
 * pgvector compatibility: transparent to standard SQL —
 *   SELECT ... WHERE tenant_id=5 ORDER BY emb <-> $q LIMIT k
 * ================================================================ */

/* ---- per-scan state ---- */
typedef struct CuvsFilteredScanState {
    CustomScanState css;
#ifdef CUVS_PAGE_FORMAT
    bool page_format;
    bool page_search_succeeded;
#endif
    Oid         index_oid;
    uint32_t    metric;
    Datum       query_datum;
    List       *filter_rinfos;  /* RestrictInfo* list from plan time */
    Oid         heap_oid;
    int         limit_k;        /* planned Const LIMIT bound (<= cuvs.k at plan time) */
    /* populated on first ExecCustomScan call */
    bool        built;
    uint64_t   *result_tids;
    float      *result_dists;
    int         n_results;
    int         cursor;
    Relation    heap_rel;
    /* heap-AM compatible slot for table_tuple_fetch_row_version */
    TupleTableSlot *heap_fetch_slot;
    /* timing: daemon-reported wall-clock latency of last GPU search (us) */
    uint32_t        last_latency_us;
} CuvsFilteredScanState;

/* ---- forward declarations ---- */
static Plan *cuvs_cs_create_plan(PlannerInfo *root, RelOptInfo *rel,
                                  CustomPath *best_path, List *tlist,
                                  List *clauses, List *custom_plans);
static Node *cuvs_cs_create_state(CustomScan *cscan);
static void  cuvs_cs_begin(CustomScanState *node, EState *estate, int eflags);
static TupleTableSlot *cuvs_cs_exec(CustomScanState *node);
static void  cuvs_cs_end(CustomScanState *node);
static void  cuvs_cs_rescan(CustomScanState *node);
static void  cuvs_cs_explain(CustomScanState *node, List *ancestors, ExplainState *es);

static CustomPathMethods cuvs_filtered_path_methods = {
    .CustomName    = "CuvsFilteredScan",
    .PlanCustomPath = cuvs_cs_create_plan,
};
static CustomScanMethods cuvs_filtered_scan_methods = {
    .CustomName          = "CuvsFilteredScan",
    .CreateCustomScanState = cuvs_cs_create_state,
};
static CustomExecMethods cuvs_filtered_exec_methods = {
    .CustomName        = "CuvsFilteredScan",
    .BeginCustomScan   = cuvs_cs_begin,
    .ExecCustomScan    = cuvs_cs_exec,
    .EndCustomScan     = cuvs_cs_end,
    .ReScanCustomScan  = cuvs_cs_rescan,
    .ExplainCustomScan = cuvs_cs_explain,
};

/* ---- planner path → plan ---- */
static Plan *
cuvs_cs_create_plan(PlannerInfo *root, RelOptInfo *rel,
                    CustomPath *best_path, List *tlist,
                    List *clauses, List *custom_plans)
{
    CustomScan *cscan = makeNode(CustomScan);
    cscan->scan.plan.targetlist = tlist;
    cscan->scan.scanrelid       = best_path->path.parent->relid;
    cscan->custom_scan_tlist    = NIL;
    cscan->methods              = &cuvs_filtered_scan_methods;
    cscan->custom_private       = best_path->custom_private;
    return (Plan *) cscan;
}

/* ---- plan → exec state ---- */
static Node *
cuvs_cs_create_state(CustomScan *cscan)
{
    CuvsFilteredScanState *state = palloc0(sizeof(CuvsFilteredScanState));
    NodeSetTag(state, T_CustomScanState);
    state->css.methods = &cuvs_filtered_exec_methods;
    return (Node *) state;
}

/* ---- BeginCustomScan ---- */
static void
cuvs_cs_begin(CustomScanState *node, EState *estate, int eflags)
{
    CuvsFilteredScanState *state = (CuvsFilteredScanState *) node;
    CustomScan *cscan = (CustomScan *) node->ss.ps.plan;

    List *priv = cscan->custom_private;

    /* custom_private: {index_oid_int, query_const, rinfos_list, heap_oid_int, limit_k_int} */
    state->index_oid    = (Oid) intVal(linitial(priv));
    state->query_datum  = ((Const *) lsecond(priv))->constvalue;
    state->filter_rinfos = (List *) lthird(priv);
    state->heap_oid     = (Oid) intVal(lfourth(priv));
    state->limit_k      = (list_length(priv) >= 5) ? intVal(list_nth(priv, 4)) : 0;
    state->built        = false;
    state->result_tids  = NULL;
    state->result_dists = NULL;
    state->n_results    = 0;
    state->cursor       = 0;

    state->heap_rel = table_open(state->heap_oid, AccessShareLock);

    /* Dedicated heap-AM slot for table_tuple_fetch_row_version.
     * We keep it separate from ss_ScanTupleSlot (virtual) to avoid
     * the PG type-check that fires when ExecInitScanTupleSlot replaces
     * the planner-derived virtual slot with the physical heap descriptor. */
    state->heap_fetch_slot = table_slot_create(state->heap_rel, NULL);

    /* Get metric from the CAGRA index. */
    {
        Relation indexRel = index_open(state->index_oid, AccessShareLock);
        state->metric = cuvs_index_metric(indexRel);
#ifdef CUVS_PAGE_FORMAT
        state->page_format = cuvs_cagra_has_pages(indexRel);
#endif
        index_close(indexRel, AccessShareLock);
    }
}

/* TID comparator for qsort */
static int
compare_tid_enc(const void *a, const void *b)
{
    uint64_t ua = *(const uint64_t *)a;
    uint64_t ub = *(const uint64_t *)b;
    return (ua > ub) - (ua < ub);
}

/* ---- Build TID set + GPU search (called on first ExecCustomScan) ---- */
static void
cuvs_cs_build(CuvsFilteredScanState *state, EState *estate)
{
    /* --- Step 1: seqscan heap, evaluate filter quals, collect TIDs. --- */
    List           *qual_exprs = NIL;
    ListCell       *lc;
    ExprState      *qual_state;
    ExprContext    *filter_ctx;
    TupleTableSlot *slot;
    int             cap   = 1024;
    int             ntids = 0;
    uint64_t       *tids;
    TableScanDesc   scan;

    foreach(lc, state->filter_rinfos)
    {
        RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);
        qual_exprs = lappend(qual_exprs, rinfo->clause);
    }

    /*
     * Use NULL parent so ExecInitQual does NOT embed the parent's virtual
     * ss_ScanTupleSlot pointer into EEOP_SCAN_FETCHSOME.  With a parent, the
     * slot-type optimization bakes the empty virtual slot into the ExprState;
     * every SCAN_VAR read then gets 0 from that slot (wrong).  With NULL,
     * the ExprState reads ecxt_scantuple dynamically at eval time, which is
     * exactly the heap-AM scan slot we supply below.
     */
    qual_state = ExecInitQual(qual_exprs, NULL);

    /* Standalone context to avoid polluting ps_ExprContext. */
    filter_ctx = CreateStandaloneExprContext();

    slot  = table_slot_create(state->heap_rel, NULL);
    tids  = palloc((size_t)cap * sizeof(uint64_t));

    scan = cuvs_pg_table_beginscan(state->heap_rel,
#ifdef CUVS_PAGE_FORMAT
                                   state->page_format ? estate->es_snapshot :
#endif
                                   GetTransactionSnapshot(), 0, NULL);
    while (table_scan_getnextslot(scan, ForwardScanDirection, slot))
    {
        ItemPointer iptr;
        uint64_t    enc;

        filter_ctx->ecxt_scantuple = slot;
        if (!ExecQual(qual_state, filter_ctx))
            continue;

        iptr = &slot->tts_tid;
        enc  = ((uint64_t) ItemPointerGetBlockNumber(iptr) << 16)
             | (uint64_t) ItemPointerGetOffsetNumber(iptr);
        if (ntids >= cap)
        {
            cap *= 2;
            tids = repalloc(tids, (size_t)cap * sizeof(uint64_t));
        }
        tids[ntids++] = enc;
    }
    table_endscan(scan);
    ExecDropSingleTupleTableSlot(slot);
    FreeExprContext(filter_ctx, true);

    if (ntids > 1)
        qsort(tids, (size_t)ntids, sizeof(uint64_t), compare_tid_enc);

    /* Count this index-backed CustomScan once, including zero-match filters
     * (ntids == 0), matching built-in AMs where zero-row searches still count. */
    {
        Relation indexRel = index_open(state->index_oid, AccessShareLock);
        pgstat_count_index_scan(indexRel);
        index_close(indexRel, AccessShareLock);
    }

    /*
     * The qual matched nothing. Passing n_filter_tids = 0 to the daemon means
     * "no filter", so the scan would answer with the UNFILTERED top-k — rows the
     * predicate explicitly excluded. An empty match set must produce an empty
     * scan.
     */
    if (ntids == 0)
    {
        state->n_results = 0;
        state->built     = true;
        state->cursor    = 0;
        pfree(tids);
        return;
    }

    /* --- Step 2: GPU BF search — 3O pre-filter or D-wedge based on selectivity. --- */
    PgVector *qvec = DatumGetPgVector(state->query_datum);
    int       dim  = qvec->dim;
    int       k    = (int) cuvs_k;

    bool use_prefilter = false;
    bool use_stream_bf = false;
    if (ntids > 0 && state->heap_rel->rd_rel->reltuples > 0.0
        && (cuvs_filter_auto_threshold > 0.0 ||
            cuvs_stream_bf_selectivity_threshold > 0.0))
    {
        double N   = (double) state->heap_rel->rd_rel->reltuples;
        double sel = (double) ntids / N;
        /* ADR-064 streaming BF takes precedence over 3O prefilter. */
        if (cuvs_stream_bf_selectivity_threshold > 0.0 &&
            sel < cuvs_stream_bf_selectivity_threshold)
            use_stream_bf = true;
        else if (cuvs_filter_auto_threshold > 0.0 &&
                 sel < cuvs_filter_auto_threshold)
            use_prefilter = true;
    }

#ifdef CUVS_PAGE_FORMAT
    if (state->page_format)
    {
        Snapshot snapshot = estate->es_snapshot;
        uint32 latency = 0;

        state->result_tids = palloc(k * sizeof(*state->result_tids));
        state->result_dists = palloc(k * sizeof(*state->result_dists));
        state->page_search_succeeded =
            page_search_filtered(state->index_oid, state->heap_rel, snapshot, qvec->x,
                                 dim, k, tids, ntids,
                                 use_stream_bf ? CUVS_PAGE_FILTER_STREAM :
                                 use_prefilter ? CUVS_PAGE_FILTER_CAGRA : CUVS_PAGE_FILTER_BF,
                                 state->result_tids,
                                 state->result_dists, &state->n_results, &latency);
        if (!state->page_search_succeeded)
        {
            PushActiveSnapshot(snapshot);
            state->n_results = cuvs_cagra_sql_exact(state->index_oid, state->metric,
                dim, qvec->x, 1, k, tids, ntids, state->result_tids, state->result_dists, true);
            PopActiveSnapshot();
        }
        /* WBS 1.3.22 runtime backstop: if cuvs.k was lowered after planning
         * (cached plan) or search underfilled while more filtered rows exist,
         * hand all filtered TIDs to PostgreSQL's Sort + Limit above us. */
        if (state->limit_k > 0 && state->n_results < state->limit_k &&
            state->n_results < ntids)
        {
            pfree(state->result_tids);
            state->result_tids = tids;
            state->n_results = ntids;
            tids = NULL;
        }
        state->last_latency_us = latency;
        state->built = true;
        state->cursor = 0;
        if (tids)
            pfree(tids);
        return;
    }
#endif
    int search_k = cuvs_k_with_tombstone_slack(state->index_oid, k);
    state->result_tids  = palloc((size_t)search_k * sizeof(uint64_t));
    state->result_dists = palloc((size_t)search_k * sizeof(float));
    uint32_t latency_us = 0;

    int delta_merged = 0;
    int rc;
    if (use_stream_bf)
    {
        if (!cuvs_build_current_oid(state->index_oid))   /* no exact path here */
            cuvs_report_not_current(state->index_oid);
        cuvs_identity_oid(state->index_oid);
        rc = cuvs_ipc_search_stream_bf(
            cuvs_socket_path,
            (uint32_t) MyDatabaseId,
            (uint32_t) state->index_oid,
            qvec->x, dim, search_k, state->metric,
            tids, (uint32_t) ntids,
            cuvs_stream_bf_chunk_vectors,
            state->result_tids, state->result_dists, &state->n_results,
            &latency_us);
        if (rc == CUVS_STATUS_NO_VECTORS)
        {
            use_stream_bf = false;
            use_prefilter = true;
        }
    }
    if (!use_stream_bf)
    {
        if (!cuvs_build_current_oid(state->index_oid))   /* no exact path here */
            cuvs_report_not_current(state->index_oid);
        if (cuvs_index_sharded_oid(state->index_oid))
            cuvs_refuse_sharded_filter(state->index_oid);
        cuvs_identity_oid(state->index_oid);
        rc = cuvs_ipc_search_filtered(
            cuvs_socket_path,
            (uint32_t) MyDatabaseId,
            (uint32_t) state->index_oid,
            qvec->x, dim, search_k, state->metric,
            1,   /* brute_force */
            (uint32_t) cuvs_bf_precision,
            tids, (uint32_t) ntids,
            state->result_tids, state->result_dists, &state->n_results,
            &latency_us, &delta_merged, (int) use_prefilter,
            cuvs_stream_bf_chunk_vectors);
    }

    state->last_latency_us = latency_us;

    if (rc == CUVS_STATUS_OK && cuvs_max_delta_rows > 0)
    {
        int do_cpu = (cuvs_delta_search_mode == 1)
                  || (cuvs_delta_search_mode == 0 && !delta_merged);
        if (do_cpu)
            cuvs_merge_delta_filtered(
                state->index_oid, qvec->x, dim, search_k, state->metric,
                tids, (uint32_t) ntids,
                state->result_tids, state->result_dists, &state->n_results);
        cuvs_apply_tombstones_filtered(
            state->index_oid,
            state->result_tids, state->result_dists, &state->n_results);
    }
    if (state->n_results > k)
        state->n_results = k;

    if (rc == CUVS_STATUS_OK && state->limit_k > 0 &&
        state->n_results < state->limit_k && state->n_results < ntids)
    {
        pfree(state->result_tids);
        state->result_tids = tids;
        state->n_results = ntids;
        tids = NULL;
    }

    if (tids)
        pfree(tids);

    if (rc == CUVS_STATUS_CANCELED)
        CHECK_FOR_INTERRUPTS();
    else if (rc == CUVS_STATUS_STALE)
        cuvs_report_stale(state->index_oid);
    else if (rc == CUVS_STATUS_NOT_CURRENT)
        cuvs_report_daemon_not_current(state->index_oid);
    else if (rc != CUVS_STATUS_OK)
    {
        cuvs_report_proto_mismatch(rc);
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("cuvs filtered scan: search failed (status %d)", rc),
                 cuvs_shm_error_detail()));
    }
    state->built  = true;
    state->cursor = 0;
}

/* ---- ExecCustomScan ---- */
static TupleTableSlot *
cuvs_cs_exec(CustomScanState *node)
{
    CuvsFilteredScanState *state = (CuvsFilteredScanState *) node;
    TupleTableSlot        *fetch = state->heap_fetch_slot;
    /* ps_ProjInfo was compiled against the virtual scan slot; use it as
     * the ecxt_scantuple so expression evaluation reads the right ops. */
    TupleTableSlot        *scan  = node->ss.ss_ScanTupleSlot;

    if (!state->built)
        cuvs_cs_build(state, node->ss.ps.state);

    while (state->cursor < state->n_results)
    {
        uint64_t        tid_enc = state->result_tids[state->cursor++];
        uint32_t        blk;
        uint16_t        off;
        ItemPointerData iptr;
        int             i;
        int             natts;

        if (tid_enc == 0)
            continue;

        cuvs_tid_decode(tid_enc, &blk, &off);
        ItemPointerSet(&iptr, blk, off);

        ExecClearTuple(fetch);
        if (!table_tuple_fetch_row_version(state->heap_rel, &iptr,
#ifdef CUVS_PAGE_FORMAT
                                           state->page_format ? node->ss.ps.state->es_snapshot :
#endif
                                           GetTransactionSnapshot(), fetch))
            continue;   /* dead / invisible tuple */

        /*
         * Deform the heap tuple and copy attribute values into the virtual
         * scan slot that ps_ProjInfo was compiled against.  ExecProject
         * crashes if given a heap-AM slot when the ExprState expects a virtual
         * slot (different tts_ops → wrong slot-type fast path).
         */
        slot_getallattrs(fetch);
        natts = scan->tts_tupleDescriptor->natts;
        ExecClearTuple(scan);
        for (i = 0; i < natts; i++)
        {
            scan->tts_values[i] = fetch->tts_values[i];
            scan->tts_isnull[i] = fetch->tts_isnull[i];
        }
        ExecStoreVirtualTuple(scan);

        /* No CUSTOMPATH_SUPPORT_PROJECTION -> the planner may place a Result
         * node above CuvsFilteredScan and leave ps_ProjInfo NULL (same guard
         * as cuvs_tbf_exec and cuvs_more_exec). Applies to both page-format
         * and legacy CAGRA so ExecProject(NULL) cannot SIGSEGV. */
        if (!node->ss.ps.ps_ProjInfo)
            return scan;
        node->ss.ps.ps_ExprContext->ecxt_scantuple = scan;
        return ExecProject(node->ss.ps.ps_ProjInfo);
    }

    return ExecClearTuple(node->ss.ps.ps_ResultTupleSlot);
}

/* ---- EndCustomScan ---- */
static void
cuvs_cs_end(CustomScanState *node)
{
    CuvsFilteredScanState *state = (CuvsFilteredScanState *) node;
    if (state->heap_fetch_slot)
    {
        ExecDropSingleTupleTableSlot(state->heap_fetch_slot);
        state->heap_fetch_slot = NULL;
    }
    if (state->heap_rel)
    {
        table_close(state->heap_rel, AccessShareLock);
        state->heap_rel = NULL;
    }
    if (state->result_tids)  { pfree(state->result_tids);  state->result_tids  = NULL; }
    if (state->result_dists) { pfree(state->result_dists); state->result_dists = NULL; }
}

/* ---- ReScanCustomScan ---- */
static void
cuvs_cs_rescan(CustomScanState *node)
{
    CuvsFilteredScanState *state = (CuvsFilteredScanState *) node;
    /* Re-run the build on next ExecCustomScan call. */
    state->built    = false;
    state->cursor   = 0;
    state->n_results = 0;
#ifdef CUVS_PAGE_FORMAT
    state->page_search_succeeded = false;
    if (state->page_format)
        state->last_latency_us = 0;
#endif
    if (state->result_tids)  { pfree(state->result_tids);  state->result_tids  = NULL; }
    if (state->result_dists) { pfree(state->result_dists); state->result_dists = NULL; }
}

/* ---- ExplainCustomScan ---- */
static void
cuvs_cs_explain(CustomScanState *node, List *ancestors, ExplainState *es)
{
    CuvsFilteredScanState *state = (CuvsFilteredScanState *) node;
    bool searched = state->last_latency_us > 0;
#ifdef CUVS_PAGE_FORMAT
    if (state->page_format)
        searched = state->page_search_succeeded;
#endif
    if (es->analyze && searched)
        ExplainPropertyInteger("GPU IPC latency", "us",
                               (int64) state->last_latency_us, es);
}

/* A draining plan and WITH TIES both need exact SQL ordering from row one. */
static bool
cuvs_order_requires_exact(PlannerInfo *root)
{
    return root->tuple_fraction <= 0 ||
        root->parse->limitOption == LIMIT_OPTION_WITH_TIES;
}

#if PG_VERSION_NUM >= 190000
static void
cuvs_exact_relation_info(PlannerInfo *root, RelOptInfo *rel,
                         RangeTblEntry *rte)
{
    ListCell *lc;

    if (prev_build_simple_rel_hook)
        prev_build_simple_rel_hook(root, rel, rte);
    if (rte->rtekind != RTE_RELATION || !cuvs_order_requires_exact(root))
        return;
#else
static void
cuvs_exact_relation_info(PlannerInfo *root, Oid relation_oid,
                         bool inhparent, RelOptInfo *rel)
{
    ListCell *lc;

    if (prev_get_relation_info_hook)
        prev_get_relation_info_hook(root, relation_oid, inhparent, rel);
    if (!cuvs_order_requires_exact(root))
        return;
#endif

    /* Remove these AMs before path construction so enable_seqscan = off
     * cannot make an index win on planner preferences. Both CAGRA formats
     * and IVF-PQ share cuvsamcostestimate. Leave other AMs eligible. */
    foreach(lc, rel->indexlist)
    {
        IndexOptInfo *index = lfirst_node(IndexOptInfo, lc);

        if (index->amcostestimate == (amcostestimate_function) cuvsamcostestimate ||
            index->amcostestimate == (amcostestimate_function) flat_amcostestimate)
            rel->indexlist = foreach_delete_current(rel->indexlist, lc);
    }
}

/* ---- set_rel_pathlist_hook: chain the prev hook, then offer the D-wedge
 * (ADR-063) and the transient BF (ADR-073 B) base-rel paths. Each self-gates
 * and self-returns. D-wedge behavior is preserved (regression-fenced) — its
 * body merely moved into its own function so B's trigger conditions are not
 * blocked by the D-wedge's early returns (the two are mutually exclusive: D-wedge
 * needs a CAGRA index + WHERE quals; B needs NO vector index). ---- */
static void
cuvs_filtered_set_rel_pathlist(PlannerInfo *root, RelOptInfo *rel,
                                Index rti, RangeTblEntry *rte)
{
    if (prev_set_rel_pathlist_hook)
        prev_set_rel_pathlist_hook(root, rel, rti, rte);

    cuvs_dwedge_add_path(root, rel, rti, rte);       /* ADR-063 filtered KNN */
    cuvs_transient_bf_add_path(root, rel, rti, rte); /* ADR-073 B transient BF */
}

/* ---- ADR-063 D-wedge: filtered KNN CustomScan over a CAGRA index. ---- */
static void
cuvs_dwedge_add_path(PlannerInfo *root, RelOptInfo *rel,
                     Index rti, RangeTblEntry *rte)
{
    Oid             cagra_am;
    Oid             index_oid = InvalidOid;
    ListCell       *lc;
    SortGroupClause *sgc;
    TargetEntry    *tle;
    OpExpr         *op;
    Expr           *arg1;
    Expr           *arg2;
    Const          *query_const = NULL;
    Var            *vcol = NULL;
    CustomPath     *cpath;

    if (!cuvs_filtered_knn_hook_enabled)
        return;
    if (rte->rtekind != RTE_RELATION || rel->reloptkind != RELOPT_BASEREL)
        return;
    if (rel->baserestrictinfo == NIL)
        return;
    /* WBS 1.3.22: CuvsFilteredScan has pathkeys = NIL, so PostgreSQL always
     * places a Sort above it that drains all returned tuples. Offer it ONLY
     * for provably bounded single-table top-k shapes (positive Const LIMIT <=
     * cuvs.k, LIMIT_OPTION_COUNT, no OFFSET/agg/group/distinct/window/setop/
     * join) and skip paths that require exact ordering from the first row.
     * Unbounded queries, generic LIMIT $1, WITH TIES, NOT IN, and cursors fall
     * back to Seq Scan or IndexScan (which has lazy exact continuation). */
    if (cuvs_order_requires_exact(root))
        return;
    {
        Query *q = root->parse;
        Const *lim;
        int64  k64;

        if (q == NULL || q->commandType != CMD_SELECT || q->setOperations != NULL)
            return;
        if (q->groupClause != NIL || q->distinctClause != NIL || q->hasAggs ||
            q->hasWindowFuncs || q->havingQual != NULL)
            return;
        if (q->limitOffset != NULL || q->limitOption != LIMIT_OPTION_COUNT)
            return;
        if (list_length(q->jointree->fromlist) != 1)
            return;
        {
            Node *fn = (Node *) linitial(q->jointree->fromlist);
            if (!IsA(fn, RangeTblRef) || ((RangeTblRef *) fn)->rtindex != (int) rti)
                return;
        }
        if (q->limitCount == NULL || !IsA(q->limitCount, Const))
            return;
        lim = (Const *) q->limitCount;
        if (lim->constisnull || lim->consttype != INT8OID)
            return;
        k64 = DatumGetInt64(lim->constvalue);
        if (k64 < 1 || k64 > cuvs_k)
            return;
        /* Passed provably-bounded LIMIT <= cuvs.k gate; store below. */
    }
    /* This path evaluates the quals of the relation on every row itself. When a row-level
     * security policy applies to the caller it would run an ordinary qual on rows the policy
     * hides before the policy decides, so the planner does not get this path. */
    if (cuvs_rls_plan_protected(rte))
        return;

    cagra_am = get_am_oid("cagra", true);
    if (!OidIsValid(cagra_am))
        return;

    /* Extract the query Const AND the vector column Var from the first ORDER BY:
     * one arg is this rel's vector Var, the other the query Const. */
    if (root->parse->sortClause == NIL)
        return;
    sgc = linitial_node(SortGroupClause, root->parse->sortClause);
    tle = get_sortgroupclause_tle(sgc, root->parse->targetList);
    if (tle == NULL || !IsA(tle->expr, OpExpr))
        return;
    op = (OpExpr *) tle->expr;
    if (list_length(op->args) != 2)
        return;
    if (cuvs_metric_from_order_op(op->opno) < 0)
        return;   /* not a cuVS vector-distance ORDER BY — same guard as transient BF */
    arg1 = linitial(op->args);
    arg2 = lsecond(op->args);
    if (IsA(arg1, Var) && ((Var *) arg1)->varno == (int) rti)
    { vcol = (Var *) arg1; if (IsA(arg2, Const)) query_const = (Const *) arg2; }
    else if (IsA(arg2, Var) && ((Var *) arg2)->varno == (int) rti)
    { vcol = (Var *) arg2; if (IsA(arg1, Const)) query_const = (Const *) arg1; }
    if (vcol == NULL || query_const == NULL)
        return;   /* not "<col> <-> <const>" on this rel (e.g. parametrized) — skip */

    /* Require a CAGRA index ON THIS COLUMN — not merely the first CAGRA index on
     * the table. With multiple vector columns, picking the first CAGRA index would
     * route the filtered KNN to the wrong column's graph. */
    foreach(lc, rel->indexlist)
    {
        IndexOptInfo *ioi = lfirst_node(IndexOptInfo, lc);
        if (ioi->relam == cagra_am && ioi->nkeycolumns >= 1 &&
            ioi->indexkeys[0] == vcol->varattno)
        {
            Relation index = try_index_open(ioi->indexoid, NoLock);
            bool usable;

            if (index == NULL)
                continue;
            usable = !cuvs_cagra_has_pages(index);
#ifdef CUVS_PAGE_FORMAT
            if (!usable)
                usable = !cuvs_rls_plan_protected(rte) &&
                    (ioi->indpred == NIL ||
                     predicate_implied_by(ioi->indpred, rel->baserestrictinfo, false));
#endif
            index_close(index, NoLock);
            if (usable)
            {
                index_oid = ioi->indexoid;
                break;
            }
        }
    }
    if (!OidIsValid(index_oid))
        return;
    if (!cuvs_build_current_oid(index_oid))
        return;   /* the build is not the catalog's index; the planner keeps the heap */

    /* Build the CustomPath. */
    cpath = makeNode(CustomPath);
    cpath->path.pathtype      = T_CustomScan;
    cpath->path.parent        = rel;
    cpath->path.pathtarget    = rel->reltarget;
    cpath->path.param_info    = NULL;
    cpath->path.parallel_aware  = false;
    cpath->path.parallel_safe   = rel->consider_parallel;
    cpath->path.parallel_workers = 0;
    cpath->path.rows          = rel->rows;
    /* Cost: competitive with index scan for high-selectivity filters. */
    cpath->path.startup_cost  = 0;
    cpath->path.total_cost    = rel->rows * cpu_tuple_cost + 200.0;
    cpath->flags              = 0;
    cpath->methods            = &cuvs_filtered_path_methods;
    /* custom_private: {index_oid, query_const, rinfos, heap_oid, limit_k} */
    cpath->custom_private = list_make5(
        makeInteger((long) index_oid),
        query_const,
        rel->baserestrictinfo,
        makeInteger((long) rte->relid),
        makeInteger((long) DatumGetInt64(((Const *) root->parse->limitCount)->constvalue)));

    add_path(rel, (Path *) cpath);
}

/* ================================================================
 * ADR-073 B: transient no-index GPU exact brute-force CustomScan
 *
 * GUC: cuvs.gpu_bruteforce = on  (default off; auto == off in v1)
 *
 * Fires for a SINGLE-TABLE top-k (ORDER BY veccol <-> q LIMIT k) over a
 * relation with NO vector index. The narrow shape (no join / OFFSET / agg /
 * multi-key) is the only one where LIMIT k provably bounds this rel — see the
 * adversarial review (FATAL-k). No pathkeys are claimed (Sort-accept), so the
 * planner keeps Limit→Sort→CustomScan and re-sorts our rows; correctness needs
 * only that the GPU returns the true top-k (it does, exactly).
 *
 * Execution: scan the live heap under estate->es_snapshot (WHERE consumed
 * natively — filter-first), detoast matching vectors into a per-query corpus,
 * bind the query vector at EXEC time (params, not plan-time Const → no downgrade
 * to approx cagra), hand the corpus to the daemon (CUVS_OP_SEARCH_BF_TRANSIENT),
 * fetch the top-k heap tuples. Always fresh; no delta merge.
 * ================================================================ */

typedef struct CuvsTransientBFScanState {
    CustomScanState css;
    uint32_t    metric;
    int         attno;          /* 1-based vector column attno */
    int         k;              /* LIMIT const */
    Oid         heap_oid;
    ExprState  *query_exprstate;/* compiled query-vector Expr (exec-time bind) */
    List       *filter_rinfos;  /* WHERE quals (RestrictInfo*) */
    bool        built;
    uint64_t   *result_tids;
    float      *result_dists;
    int         n_results;
    int         cursor;
    Relation    heap_rel;
    TupleTableSlot *heap_fetch_slot;
    uint32_t    last_latency_us;
} CuvsTransientBFScanState;

static Plan *cuvs_tbf_create_plan(PlannerInfo *root, RelOptInfo *rel,
                                  CustomPath *best_path, List *tlist,
                                  List *clauses, List *custom_plans);
static Node *cuvs_tbf_create_state(CustomScan *cscan);
static void  cuvs_tbf_begin(CustomScanState *node, EState *estate, int eflags);
static TupleTableSlot *cuvs_tbf_exec(CustomScanState *node);
static void  cuvs_tbf_end(CustomScanState *node);
static void  cuvs_tbf_rescan(CustomScanState *node);
static void  cuvs_tbf_explain(CustomScanState *node, List *ancestors, ExplainState *es);

static CustomPathMethods cuvs_transient_bf_path_methods = {
    .CustomName     = "CuvsTransientBF",
    .PlanCustomPath = cuvs_tbf_create_plan,
};
static CustomScanMethods cuvs_transient_bf_scan_methods = {
    .CustomName            = "CuvsTransientBF",
    .CreateCustomScanState = cuvs_tbf_create_state,
};
static CustomExecMethods cuvs_transient_bf_exec_methods = {
    .CustomName        = "CuvsTransientBF",
    .BeginCustomScan   = cuvs_tbf_begin,
    .ExecCustomScan    = cuvs_tbf_exec,
    .EndCustomScan     = cuvs_tbf_end,
    .ReScanCustomScan  = cuvs_tbf_rescan,
    .ExplainCustomScan = cuvs_tbf_explain,
};

/* opfamily OID → CUVS_METRIC_* via the opclass-family name (l2/ip/cosine). */
static int
cuvs_metric_from_opfamily(Oid opfamily)
{
    HeapTuple t = SearchSysCache1(OPFAMILYOID, ObjectIdGetDatum(opfamily));
    int       m;
    if (!HeapTupleIsValid(t))
        return -1;
    m = cuvs_metric_from_opclass_name(
            NameStr(((Form_pg_opfamily) GETSTRUCT(t))->opfname));
    ReleaseSysCache(t);
    return m;
}

/* Distance operator (`<->`/`<#>`/`<=>`) → CUVS_METRIC_* by finding the opfamily
 * in which it is an ORDER BY operator (pg_amop.amoppurpose='o') and mapping that
 * family's name. Distance ops are NOT btree ordering operators, so
 * get_ordering_op_properties does not find them — we scan pg_amop directly. */
static int
cuvs_metric_from_order_op(Oid opno)
{
    CatCList *catlist = SearchSysCacheList1(AMOPOPID, ObjectIdGetDatum(opno));
    int       metric  = -1;
    int       i;
    for (i = 0; i < catlist->n_members; i++)
    {
        HeapTuple    tup  = &catlist->members[i]->tuple;
        Form_pg_amop amop = (Form_pg_amop) GETSTRUCT(tup);
        if (amop->amoppurpose != AMOP_ORDER)
            continue;
        metric = cuvs_metric_from_opfamily(amop->amopfamily);
        if (metric >= 0)
            break;
    }
    ReleaseSysCacheList(catlist);
    return metric;
}

/* True iff a cagra/ivfpq/flat index has `attno` as its leading key. */
static bool
cuvs_rel_has_vector_index(RelOptInfo *rel, int attno)
{
    ListCell *lc;
    foreach(lc, rel->indexlist)
    {
        IndexOptInfo *ioi = lfirst_node(IndexOptInfo, lc);
        if (!cuvs_am_has_daemon_entry(ioi->relam))
            continue;
        if (ioi->nkeycolumns >= 1 && ioi->indexkeys[0] == attno)
            return true;
    }
    return false;
}

/* ---- planner: offer the transient BF base-rel path (ADR-073 B) ---- */
static void
cuvs_transient_bf_add_path(PlannerInfo *root, RelOptInfo *rel,
                           Index rti, RangeTblEntry *rte)
{
    Query           *q = root->parse;
    SortGroupClause *sgc;
    TargetEntry     *tle;
    OpExpr          *op;
    Expr            *a1, *a2;
    Var             *vcol = NULL;
    Expr            *qexpr = NULL;
    int              metric;
    int64            k64;
    int              k;
    CustomPath      *cpath;

    /* Only `on` (2) adds the path. `auto` (1) is reserved: the Tier-2 crossover
     * measurement (ADR-073, A100, 2026-06-14) found NO N where transient BF beats
     * a parallel CPU seqscan for unfiltered top-k (B is 2-8x slower across
     * 1k..300k, dim 384/768 — the per-query H2D re-marshal dominates). B's value
     * (always-fresh W1, filtered wedge, CPU-offload under concurrency) is a runtime
     * property plan-time cost cannot see, so auto-promotion would be regret-positive.
     * auto stays off-behavior pending runtime-adaptive routing. */
    if (cuvs_gpu_bruteforce != 2)
        return;
    if (rte->rtekind != RTE_RELATION || rel->reloptkind != RELOPT_BASEREL)
        return;
    /* Same reason as the filtered path: no path that evaluates the quals itself while a
     * row-level security policy applies to the caller. */
    if (cuvs_rls_plan_protected(rte))
        return;

    /* --- The provably-bounded single-table top-k shape (FATAL-k guards). --- */
    if (q->commandType != CMD_SELECT || q->setOperations != NULL)
        return;
    if (q->groupClause != NIL || q->distinctClause != NIL || q->hasAggs ||
        q->hasWindowFuncs || q->havingQual != NULL)
        return;
    if (q->limitOffset != NULL || q->limitOption != LIMIT_OPTION_COUNT) /* OFFSET/WITH TIES unbounded */
        return;
    if (list_length(q->jointree->fromlist) != 1) /* exactly one FROM item */
        return;
    {
        Node *fn = (Node *) linitial(q->jointree->fromlist);
        if (!IsA(fn, RangeTblRef) || ((RangeTblRef *) fn)->rtindex != (int) rti)
            return;                              /* the sole base rel, no join */
    }
    if (q->limitCount == NULL || !IsA(q->limitCount, Const))
        return;
    {
        Const *lc = (Const *) q->limitCount;
        if (lc->constisnull)
            return;
        k64 = DatumGetInt64(lc->constvalue);
    }
    if (k64 < 1 || k64 > 100000)                 /* sane k bound (buffer sizing) */
        return;
    k = (int) k64;
    if (list_length(q->sortClause) != 1)         /* single ORDER BY key only */
        return;

    /* --- The single sort key must be a cuVS distance OpExpr on this rel. --- */
    sgc = linitial_node(SortGroupClause, q->sortClause);
    tle = get_sortgroupclause_tle(sgc, q->targetList);
    if (tle == NULL || !IsA(tle->expr, OpExpr))
        return;
    op = (OpExpr *) tle->expr;
    if (list_length(op->args) != 2)
        return;
    metric = cuvs_metric_from_order_op(op->opno);
    if (metric < 0)
        return;                                  /* not a vector distance ORDER BY */

    /* One arg = the vector Var of THIS rel; the other = the query expr (constant
     * across the scan: no Var of this rel, not volatile → eval once at exec). */
    a1 = (Expr *) linitial(op->args);
    a2 = (Expr *) lsecond(op->args);
    if (IsA(a1, Var) && ((Var *) a1)->varno == (int) rti) { vcol = (Var *) a1; qexpr = a2; }
    else if (IsA(a2, Var) && ((Var *) a2)->varno == (int) rti) { vcol = (Var *) a2; qexpr = a1; }
    if (vcol == NULL)
        return;
    if (contain_var_clause((Node *) qexpr) || contain_volatile_functions((Node *) qexpr))
        return;

    /* B owns the no-index case only: skip when a flat/cagra/ivfpq index covers it. */
    if (cuvs_rel_has_vector_index(rel, vcol->varattno))
        return;

    /* --- CustomPath: Sort-accept (no pathkeys), NOT parallel-safe. --- */
    cpath = makeNode(CustomPath);
    cpath->path.pathtype       = T_CustomScan;
    cpath->path.parent         = rel;
    cpath->path.pathtarget     = rel->reltarget;
    cpath->path.param_info     = NULL;
    cpath->path.parallel_aware = false;
    cpath->path.parallel_safe  = false;  /* per-query corpus + fd handoff: not worker-safe */
    cpath->path.parallel_workers = 0;
    cpath->path.rows           = (rel->rows < (double) k) ? rel->rows : (double) k;

    /* `on` is an explicit opt-in override ("use GPU BF for no-index vector top-k"
     * — for always-fresh exactness or CPU-offload under concurrency), so force B:
     * a tiny constant cost below any seqscan wins regardless of N. A cost growing
     * with N (the earlier formula) let a cheaper seqscan win at small N, so `on`
     * failed to force (architect F5). The plan-time latency tradeoff is the user's
     * to accept under `on`; the regret-averse default lives in `auto` (= off). */
    cpath->path.startup_cost = 0;
    cpath->path.total_cost   = 1.0;
    cpath->flags             = 0;
    cpath->methods           = &cuvs_transient_bf_path_methods;

    /* custom_private: {metric, attno, k, heap_oid, rinfos, qexpr}. create_plan
     * moves qexpr to custom_exprs (setrefs/copy-safe for params). */
    cpath->custom_private = list_make5(
        makeInteger((long) metric),
        makeInteger((long) vcol->varattno),
        makeInteger((long) k),
        makeInteger((long) rte->relid),
        rel->baserestrictinfo);
    cpath->custom_private = lappend(cpath->custom_private, qexpr);

    add_path(rel, (Path *) cpath);
}

/* ---- path → plan: split scalars (custom_private) from the query Expr
 * (custom_exprs, so setrefs/copyObject handle params correctly). ---- */
static Plan *
cuvs_tbf_create_plan(PlannerInfo *root, RelOptInfo *rel,
                     CustomPath *best_path, List *tlist,
                     List *clauses, List *custom_plans)
{
    CustomScan *cscan = makeNode(CustomScan);
    List       *priv  = best_path->custom_private;

    cscan->scan.plan.targetlist = tlist;
    cscan->scan.scanrelid       = best_path->path.parent->relid;
    cscan->custom_scan_tlist    = NIL;
    cscan->methods              = &cuvs_transient_bf_scan_methods;
    cscan->custom_exprs   = list_make1(llast(priv));        /* query Expr */
    cscan->custom_private = list_truncate(list_copy(priv), 5); /* scalars + rinfos */
    return (Plan *) cscan;
}

static Node *
cuvs_tbf_create_state(CustomScan *cscan)
{
    CuvsTransientBFScanState *state = palloc0(sizeof(CuvsTransientBFScanState));
    NodeSetTag(state, T_CustomScanState);
    state->css.methods = &cuvs_transient_bf_exec_methods;
    return (Node *) state;
}

static void
cuvs_tbf_begin(CustomScanState *node, EState *estate, int eflags)
{
    CuvsTransientBFScanState *state = (CuvsTransientBFScanState *) node;
    CustomScan *cscan = (CustomScan *) node->ss.ps.plan;
    List       *priv  = cscan->custom_private;

    state->metric        = (uint32_t) intVal(linitial(priv));
    state->attno         = intVal(lsecond(priv));
    state->k             = intVal(lthird(priv));
    state->heap_oid      = (Oid) intVal(lfourth(priv));
    state->filter_rinfos = (List *) list_nth(priv, 4);
    state->query_exprstate = ExecInitExpr((Expr *) linitial(cscan->custom_exprs),
                                          &node->ss.ps);
    state->built     = false;
    state->result_tids  = NULL;
    state->result_dists = NULL;
    state->n_results = 0;
    state->cursor    = 0;

    state->heap_rel        = table_open(state->heap_oid, AccessShareLock);
    state->heap_fetch_slot = table_slot_create(state->heap_rel, NULL);
}

/* ---- build the corpus + run the transient GPU BF (first ExecCustomScan) ---- */
static void
cuvs_tbf_build(CuvsTransientBFScanState *state, EState *estate)
{
    ExprContext    *econtext = state->css.ss.ps.ps_ExprContext;
    Snapshot        snapshot = estate->es_snapshot;   /* same view for scan + fetch */
    List           *qual_exprs = NIL;
    ListCell       *lc;
    ExprState      *qual_state;
    ExprContext    *filter_ctx;
    TupleTableSlot *slot;
    TableScanDesc   scan;
    MemoryContext   corpus_cxt;
    float          *corpus = NULL;
    uint64_t       *ctids  = NULL;
    int64_t         n = 0, cap = 1024;
    int             dim = -1;
    size_t          max_bytes = (size_t) cuvs_gpu_bruteforce_max_mb * 1024 * 1024;
    bool            qisnull = false;
    Datum           qdatum;
    PgVector       *qvec;
    int             rc;
    uint32_t        latency_us = 0;
    char            errbuf[160];

    /* Bind the query vector at EXEC time (params now resolved). */
    qdatum = ExecEvalExpr(state->query_exprstate, econtext, &qisnull);
    /* #156: a NULL query vector reaching this scan. A LITERAL `<-> NULL` never
     * gets here (the operator is strict, so it const-folds and the planner
     * routes to the heap); a PARAMETERIZED NULL under a generic plan does. The
     * old empty-result return made that a silent zero-row answer — and B stands
     * in for a seqscan, so the user reads it as "every row was scanned and none
     * matched". There is no vector to search with, so fail loudly instead.
     *
     * Same call as the AM gettuple guards (#150) and the dim-mismatch ereport
     * below: a bad query vector is a user error, not an empty neighborhood. */
    if (qisnull)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("transient brute-force scan does not support a NULL query vector"),
                 errhint("Bind a non-NULL vector, or guard the query with "
                         "IS NOT NULL. See issue #156.")));
    qvec = DatumGetPgVector(qdatum);

    foreach(lc, state->filter_rinfos)
        qual_exprs = lappend(qual_exprs, ((RestrictInfo *) lfirst(lc))->clause);
    qual_state = ExecInitQual(qual_exprs, NULL);   /* NULL parent: read ecxt_scantuple dynamically */
    filter_ctx = CreateStandaloneExprContext();

    corpus_cxt = AllocSetContextCreate(estate->es_query_cxt,
                                       "cuvs transient bf corpus",
                                       ALLOCSET_DEFAULT_SIZES);
    ctids  = (uint64_t *) MemoryContextAllocHuge(corpus_cxt, (size_t) cap * sizeof(uint64_t));

    slot = table_slot_create(state->heap_rel, NULL);
    scan = cuvs_pg_table_beginscan(state->heap_rel, snapshot, 0, NULL);
    while (table_scan_getnextslot(scan, ForwardScanDirection, slot))
    {
        Datum     d;
        bool      isnull;
        PgVector *v;

        ResetExprContext(filter_ctx);            /* free last row's detoast garbage */
        filter_ctx->ecxt_scantuple = slot;
        if (!ExecQual(qual_state, filter_ctx))
            continue;

        d = slot_getattr(slot, state->attno, &isnull);
        if (isnull)
            continue;                            /* NULL vectors cannot be top-k */

        {
            MemoryContext old = MemoryContextSwitchTo(filter_ctx->ecxt_per_tuple_memory);
            v = DatumGetPgVector(d);
            MemoryContextSwitchTo(old);
        }

        if (dim < 0)
        {
            dim = v->dim;
            if (dim != qvec->dim)
            {
                table_endscan(scan);
                ereport(ERROR,
                        (errcode(ERRCODE_DATA_EXCEPTION),
                         errmsg("cuvs transient BF: query dim %d != column dim %d",
                                qvec->dim, dim)));
            }
            corpus = (float *) MemoryContextAllocHuge(corpus_cxt,
                                  (size_t) cap * (size_t) dim * sizeof(float));
        }
        else if (v->dim != dim)
        {
            table_endscan(scan);
            ereport(ERROR,
                    (errcode(ERRCODE_DATA_EXCEPTION),
                     errmsg("cuvs transient BF: non-uniform vector dim (%d vs %d)",
                            v->dim, dim)));
        }

        /* Host-side hard cap: fail closed before OOM. */
        if (((size_t) (n + 1) * (size_t) dim * sizeof(float)) > max_bytes)
        {
            table_endscan(scan);
            ereport(ERROR,
                    (errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
                     errmsg("cuvs transient BF: corpus exceeds cuvs.gpu_bruteforce_max_mb (%d MB)",
                            cuvs_gpu_bruteforce_max_mb),
                     errhint("Add a WHERE filter, lower LIMIT, or build a flat index.")));
        }

        if (n >= cap)
        {
            cap *= 2;
            ctids  = (uint64_t *) repalloc_huge(ctids,  (size_t) cap * sizeof(uint64_t));
            corpus = (float *)    repalloc_huge(corpus, (size_t) cap * (size_t) dim * sizeof(float));
        }
        memcpy(corpus + (size_t) n * (size_t) dim, v->x, (size_t) dim * sizeof(float));
        {
            ItemPointer iptr = &slot->tts_tid;
            ctids[n] = ((uint64_t) ItemPointerGetBlockNumber(iptr) << 16)
                     | (uint64_t) ItemPointerGetOffsetNumber(iptr);
        }
        n++;
    }
    table_endscan(scan);
    ExecDropSingleTupleTableSlot(slot);
    FreeExprContext(filter_ctx, true);

    state->result_tids  = palloc((size_t) state->k * sizeof(uint64_t));
    state->result_dists = palloc((size_t) state->k * sizeof(float));

    if (n == 0)
    {
        MemoryContextDelete(corpus_cxt);
        state->n_results = 0;
        state->built = true;
        state->cursor = 0;
        return;
    }

    rc = cuvs_ipc_search_bf_transient(
            cuvs_socket_path, (uint32_t) MyDatabaseId,
            corpus, ctids, n,
            qvec->x, dim, state->k, state->metric,
            state->result_tids, state->result_dists, &state->n_results,
            &latency_us, errbuf, sizeof(errbuf));
    state->last_latency_us = latency_us;

    MemoryContextDelete(corpus_cxt);   /* leak-safe even on the ereport below */

    if (rc == CUVS_STATUS_CANCELED)
        CHECK_FOR_INTERRUPTS();
    if (rc != CUVS_STATUS_OK)
    {
        cuvs_report_proto_mismatch(rc);
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("cuvs transient BF: search failed (status %d)%s%s", rc,
                        errbuf[0] ? ": " : "", errbuf),
                 cuvs_shm_error_detail()));
    }

    state->built  = true;
    state->cursor = 0;
}

/* ---- ExecCustomScan: fetch top-k heap tuples by TID, project ----
 * Mirrors the D-wedge exec: fetch into a heap-AM slot, copy attrs into the
 * virtual scan slot ps_ProjInfo was compiled against, then ExecProject. */
static TupleTableSlot *
cuvs_tbf_exec(CustomScanState *node)
{
    CuvsTransientBFScanState *state = (CuvsTransientBFScanState *) node;
    TupleTableSlot *fetch = state->heap_fetch_slot;
    TupleTableSlot *scan  = node->ss.ss_ScanTupleSlot;
    Snapshot        snapshot = node->ss.ps.state->es_snapshot;

    if (!state->built)
        cuvs_tbf_build(state, node->ss.ps.state);

    while (state->cursor < state->n_results)
    {
        uint64_t        tid_enc = state->result_tids[state->cursor++];
        uint32_t        blk;
        uint16_t        off;
        ItemPointerData iptr;
        int             i, natts;

        if (tid_enc == 0)
            continue;
        cuvs_tid_decode(tid_enc, &blk, &off);
        ItemPointerSet(&iptr, blk, off);

        ExecClearTuple(fetch);
        if (!table_tuple_fetch_row_version(state->heap_rel, &iptr, snapshot, fetch))
            continue;   /* dead / invisible under the scan snapshot */

        slot_getallattrs(fetch);
        natts = scan->tts_tupleDescriptor->natts;
        ExecClearTuple(scan);
        for (i = 0; i < natts; i++)
        {
            scan->tts_values[i] = fetch->tts_values[i];
            scan->tts_isnull[i] = fetch->tts_isnull[i];
        }
        ExecStoreVirtualTuple(scan);

        /* No CUSTOMPATH_SUPPORT_PROJECTION → the planner places a Result node
         * above us for projection and leaves ps_ProjInfo NULL (the node's output
         * type == the scan tuple). Return the populated scan slot directly; only
         * project when we own a ProjInfo (e.g. an in-node computed tlist). Calling
         * ExecProject(NULL) segfaults — it did for a bare `SELECT col` plan. */
        if (node->ss.ps.ps_ProjInfo == NULL)
            return scan;
        node->ss.ps.ps_ExprContext->ecxt_scantuple = scan;
        return ExecProject(node->ss.ps.ps_ProjInfo);
    }
    return ExecClearTuple(node->ss.ps.ps_ResultTupleSlot);
}

static void
cuvs_tbf_end(CustomScanState *node)
{
    CuvsTransientBFScanState *state = (CuvsTransientBFScanState *) node;
    if (state->heap_fetch_slot)
    {
        ExecDropSingleTupleTableSlot(state->heap_fetch_slot);
        state->heap_fetch_slot = NULL;
    }
    if (state->heap_rel)
    {
        table_close(state->heap_rel, AccessShareLock);
        state->heap_rel = NULL;
    }
    if (state->result_tids)  { pfree(state->result_tids);  state->result_tids  = NULL; }
    if (state->result_dists) { pfree(state->result_dists); state->result_dists = NULL; }
}

static void
cuvs_tbf_rescan(CustomScanState *node)
{
    CuvsTransientBFScanState *state = (CuvsTransientBFScanState *) node;
    state->built     = false;
    state->cursor    = 0;
    state->n_results = 0;
    if (state->result_tids)  { pfree(state->result_tids);  state->result_tids  = NULL; }
    if (state->result_dists) { pfree(state->result_dists); state->result_dists = NULL; }
}

static void
cuvs_tbf_explain(CustomScanState *node, List *ancestors, ExplainState *es)
{
    CuvsTransientBFScanState *state = (CuvsTransientBFScanState *) node;
    if (es->analyze && state->last_latency_us > 0)
        ExplainPropertyInteger("GPU IPC latency", "us",
                               (int64) state->last_latency_us, es);
}

/* M-65: wrap the already selected index scan, keeping it as the fallback. */
typedef struct CuvsMoreCandidate
{
    ItemPointerData tid;
    double          distance;
} CuvsMoreCandidate;

typedef struct CuvsMoreState
{
    CustomScanState    css;
    IndexScanState    *child;
    const char        *reason;
    bool               enabled_at_start;
    bool               prepared;
    bool               fallback;
    int                cursor;
    int                count;
    CuvsMoreCandidate *results;
    int                first_attempts;
    int                first_requested;
    int                first_candidates;
    int                first_visible;
    int                extra_attempts;
    int                extra_requested;
    int                extra_candidates;
    uint32             extra_budget;
    uint32             extra_scored_rows;
    uint32             extra_components;
} CuvsMoreState;

static bool
cuvs_more_query_shape(Query *q)
{
    RangeTblEntry   *rte;
    RangeTblRef     *ref;
    SortGroupClause *order;

    if (q->commandType != CMD_SELECT || q->resultRelation || q->setOperations ||
        q->hasRowSecurity || q->rowMarks || q->hasAggs || q->hasWindowFuncs ||
        q->hasTargetSRFs || q->hasSubLinks || q->hasModifyingCTE || q->cteList ||
        q->groupClause || q->groupingSets || q->havingQual || q->distinctClause ||
        q->limitOffset || !q->limitCount || q->limitOption != LIMIT_OPTION_COUNT ||
        !q->jointree || q->jointree->quals ||
        list_length(q->jointree->fromlist) != 1 || list_length(q->rtable) != 1 ||
        list_length(q->sortClause) != 1 || contain_volatile_functions((Node *) q->targetList))
        return false;

    ref = linitial(q->jointree->fromlist);
    if (!IsA(ref, RangeTblRef) || ref->rtindex != 1)
        return false;
    rte = linitial_node(RangeTblEntry, q->rtable);
    order = linitial_node(SortGroupClause, q->sortClause);
    return rte->rtekind == RTE_RELATION && rte->relkind == RELKIND_RELATION &&
        !rte->security_barrier && !rte->securityQuals && !rte->tablesample &&
        order->sortop == Float8LessOperator && !order->nulls_first;
}

static bool
cuvs_more_index_shape(IndexScan *scan, RangeTblEntry *rte, Var *column, Const *query)
{
    Relation heap;
    Relation index;
    bool     valid = false;

    heap = table_open(rte->relid, NoLock);
    index = index_open(scan->indexid, NoLock);
    if (heap->rd_rel->relkind == RELKIND_RELATION && !heap->rd_rel->relispartition &&
        heap->rd_rel->relam == HEAP_TABLE_AM_OID && !heap->rd_rel->relrowsecurity &&
        !heap->rd_rel->relhassubclass &&
        (index->rd_rel->relam == get_am_oid("cagra", true) || cuvs_index_is_ivfpq(index)) &&
        index->rd_index->indrelid == rte->relid && index->rd_index->indisvalid &&
        index->rd_index->indnatts == 1 && index->rd_index->indkey.values[0] == column->varattno &&
        RelationGetIndexExpressions(index) == NIL && RelationGetIndexPredicate(index) == NIL &&
        !cuvs_cagra_has_pages(index) && cuvs_index_metric(index) == CUVS_METRIC_L2 &&
        column->varattno <= RelationGetDescr(heap)->natts)
    {
        Form_pg_attribute attr = TupleDescAttr(RelationGetDescr(heap), column->varattno - 1);

        if (attr->attnotnull && !attr->attisdropped && attr->atttypid == column->vartype &&
            attr->atttypmod > 0 && attr->atttypmod <= (int) CUVS_EXTRA_SEARCH_MAX_DIM)
        {
            PgVector *vector = DatumGetPgVector(query->constvalue);

            valid = vector->dim == attr->atttypmod;
            if ((Pointer) vector != DatumGetPointer(query->constvalue))
                pfree(vector);
        }
    }
    index_close(index, NoLock);
    table_close(heap, NoLock);
    return valid;
}

static bool
cuvs_more_clean_source(Relation index, uint64_t *dir_dev, uint64_t *dir_ino)
{
    static const char *const dirty_suffixes[] = {"stale", "delta", "tombstone", "shards"};
    const char *dir = cuvs_resolve_index_dir_rel(index);
    Oid oid = RelationGetRelid(index);
    struct stat st;
    uint64_t device, inode;
    char name[64];
    bool clean = false;
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (fd < 0)
        return false;
    if (fstat(fd, &st) != 0 || st.st_ino == 0)
        goto done;
    device = (uint64_t) st.st_dev;
    inode = (uint64_t) st.st_ino;
    if (*dir_ino && (*dir_dev != device || *dir_ino != inode))
        goto done;
    snprintf(name, sizeof(name), "%u_%u.tids", MyDatabaseId, oid);
    if (fstatat(fd, name, &st, 0) != 0 || !S_ISREG(st.st_mode))
        goto done;
    for (int i = 0; i < lengthof(dirty_suffixes); i++)
    {
        snprintf(name, sizeof(name), "%u_%u.%s", MyDatabaseId, oid, dirty_suffixes[i]);
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT)
            goto done;
    }
    *dir_dev = device;
    *dir_ino = inode;
    clean = true;
done:
    close(fd);
    return clean;
}

static bool
cuvs_more_search_settings(void)
{
    return enable_cuvs && cuvs_search_mode == 0 && !cuvs_cpu_hnsw_fallback &&
        cuvs_shard_overfetch == 0 && cuvs_cagra_batch_wait_us == 0 &&
        cuvs_k <= (int) CUVS_EXTRA_SEARCH_MAX_K;
}

static int
cuvs_more_compare(const void *left, const void *right)
{
    const CuvsMoreCandidate *a = left;
    const CuvsMoreCandidate *b = right;
    int cmp = float8_cmp_internal(a->distance, b->distance);

    return cmp ? cmp : ItemPointerCompare((ItemPointer) &a->tid, (ItemPointer) &b->tid);
}

/* Sort by SQL distance, using the visible heap TID as the tie-breaker. A
 * visible TID always has the same distance under this statement's snapshot. */
static void
cuvs_more_sort(CuvsMoreState *state)
{
    int unique_count = 0;

    qsort(state->results, state->count, sizeof(*state->results), cuvs_more_compare);
    for (int i = 0; i < state->count; i++)
    {
        if (unique_count == 0 ||
            !ItemPointerEquals(&state->results[i].tid, &state->results[unique_count - 1].tid))
            state->results[unique_count++] = state->results[i];
    }
    state->count = unique_count;
}

static bool
cuvs_more_collect(CuvsMoreState *state, const CuvsResult *candidates, int count,
                  Datum query, AttrNumber attno, FmgrInfo *distance_fn)
{
    ScanState       *scan = &state->css.ss;
    Relation         heap = scan->ss_currentRelation;
    TupleTableSlot  *slot = scan->ss_ScanTupleSlot;
    ExprContext     *context = scan->ps.ps_ExprContext;
    Snapshot         snapshot = scan->ps.state->es_snapshot;
    BlockNumber      nblocks = RelationGetNumberOfBlocks(heap);
    int              start_count = state->count;
    bool             valid = true;
    IndexFetchTableData *fetch = cuvs_pg_table_index_fetch_begin(heap);

    for (int i = 0; i < count; i++)
    {
        uint32           block;
        uint16           offset;
        ItemPointerData  tid;
        bool             again = false;
        bool             isnull;
        Datum            vector;
        MemoryContext    old;
        double           distance;

        CHECK_FOR_INTERRUPTS();
        cuvs_tid_decode(candidates[i].tid, &block, &offset);
        if (candidates[i].tid >> 48 || block >= nblocks ||
            offset == InvalidOffsetNumber || offset > MaxHeapTuplesPerPage)
        {
            valid = false;
            break;
        }
        ItemPointerSet(&tid, block, offset);
        ExecClearTuple(slot);
        if (!table_index_fetch_tuple(fetch, &tid, snapshot, slot, &again, NULL))
            continue;
        Assert(!again);        /* heap returns at most one version under MVCC */

        old = MemoryContextSwitchTo(context->ecxt_per_tuple_memory);
        vector = slot_getattr(slot, attno, &isnull);
        if (isnull)
            elog(ERROR, "pg_cuvs: NULL CAGRA candidate in a NOT NULL vector column");
        distance = DatumGetFloat8(FunctionCall2Coll(distance_fn, InvalidOid, vector, query));
        MemoryContextSwitchTo(old);
        ResetExprContext(context);
        state->results[state->count++] = (CuvsMoreCandidate) {slot->tts_tid, distance};
    }

    ExecClearTuple(slot);
    table_index_fetch_end(fetch);
    if (!valid)
        state->count = start_count;
    return valid;
}

static const char *
cuvs_more_status_reason(int rc)
{
    switch (rc)
    {
        case CUVS_EXTRA_SEARCH_UNSUPPORTED: return "unsupported";
        case CUVS_STATUS_UNAVAILABLE: return "unavailable";
        case CUVS_EXTRA_SEARCH_GENERATION: return "generation";
        case CUVS_EXTRA_SEARCH_BUDGET: return "budget";
        case CUVS_EXTRA_SEARCH_DEADLINE: return "deadline";
        case CUVS_EXTRA_SEARCH_ANN_FAILED: return "ann_failed";
        case CUVS_STATUS_STALE: return "dirty_source";
        default: break;
    }
    return "error";
}

static void
cuvs_more_check_cancel(int rc)
{
    CHECK_FOR_INTERRUPTS();
    if (rc == CUVS_STATUS_CANCELED)
        ereport(ERROR, (errcode(ERRCODE_QUERY_CANCELED),
                        errmsg("pg_cuvs: CAGRA search canceled")));
}

/* NULL means the optional path has an answer, including a valid shortfall.
 * A non-NULL return authorizes the ordinary child only before a GPU launch
 * was possible. Once the initial list is verified, extra failures keep it. */
static const char *
cuvs_more_build(CuvsMoreState *state)
{
    CustomScan        *plan = castNode(CustomScan, state->css.ss.ps.plan);
    ScanState         *scan = &state->css.ss;
    EState            *estate = scan->ps.state;
    Relation           index = state->child->iss_RelationDesc;
    Oid                oid = RelationGetRelid(index);
    AttrNumber         attno = intVal(linitial(plan->custom_private));
    int                limit = intVal(lsecond(plan->custom_private));
    int                k = cuvs_k;
    int                extra_k;
    int                rc;
    int                count;
    uint32_t           initial_latency = 0;
    CuvsExtraSearchReply details;
    CuvsResult         candidates[CUVS_EXTRA_SEARCH_MAX_K];
    Const             *constant = linitial_node(Const, plan->custom_exprs);
    PgVector          *query;
    MemoryContext      old;
    FmgrInfo           distance_fn;
    int64_t            deadline;
    int64_t            now_plus_timeout;
    uint64_t           generation;
    uint64_t           dir_dev = 0;
    uint64_t           dir_ino = 0;

    Assert(state->first_attempts == 0);
    if (!state->enabled_at_start || !cuvs_search_more)
        return "disabled";
    if (!cuvs_more_search_settings() || k < limit ||
        !IsMVCCSnapshot(estate->es_snapshot) || estate->es_epq_active ||
        !ScanDirectionIsForward(estate->es_direction) ||
        cuvs_breaker_state(oid) == CUVS_CIRCUIT_OPEN)
        return "ineligible";
    if (cuvs_index_is_ivfpq(index))
    {
        /* Once per backend: the setting is on and an IVF-PQ index answers without it. */
        static bool noticed = false;

        if (!noticed)
        {
            noticed = true;
            ereport(NOTICE,
                    (errmsg("pg_cuvs: cuvs.search_more is not used for IVF-PQ index \"%s\"",
                            RelationGetRelationName(index)),
                     errdetail("The additional candidate search runs on an unsharded CAGRA index only; this backend "
                               "does not repeat this notice."),
                     errhint("For the additional search, create a single-GPU CAGRA index instead: "
                             "CREATE INDEX ... USING cagra (col opclass).")));
        }
        return "ivfpq";
    }
    if (cuvs_index_sharded(index))
    {
        /* Once per backend: the setting is on and a sharded index answers without it. */
        static bool noticed = false;

        if (!noticed)
        {
            noticed = true;
            ereport(NOTICE,
                    (errmsg("pg_cuvs: cuvs.search_more is not used for sharded index \"%s\"",
                            RelationGetRelationName(index)),
                     errdetail("The additional candidate search runs on an unsharded CAGRA index only; this backend "
                               "does not repeat this notice."),
                     errhint("For the additional search, rebuild the index as a single-GPU CAGRA index: "
                             "SET cuvs.shard_count = 1; REINDEX INDEX %s;",
                             quote_identifier(RelationGetRelationName(index)))));
        }
        return "sharded";
    }
    if (!cuvs_more_clean_source(index, &dir_dev, &dir_ino))
        return "dirty_source";

    old = MemoryContextSwitchTo(estate->es_query_cxt);
    query = DatumGetPgVector(constant->constvalue);
    fmgr_info((Oid) intVal(lthird(plan->custom_private)), &distance_fn);
    MemoryContextSwitchTo(old);
    extra_k = Min(k * 2, (int) CUVS_EXTRA_SEARCH_MAX_K);
    state->extra_budget = (uint32) cuvs_search_more_max_components;

    /* Match index_beginscan's SSI lock before reading the daemon index. */
    PredicateLockRelation(index, estate->es_snapshot);
    deadline = cuvs_ipc_extra_search_deadline_ms();
    CHECK_FOR_INTERRUPTS();
    state->first_attempts++;
    state->first_requested = k;
    cuvs_identity_for(oid, index);   /* the daemon answers only from the build of this relfilenode (entry_current) */
    rc = cuvs_ipc_search_extra(cuvs_socket_path, MyDatabaseId, oid, query->x, query->dim,
                               k, 0, 0, dir_dev, dir_ino, deadline, candidates, &count,
                               &details, &initial_latency);
    cuvs_more_check_cancel(rc);
    /* as an ordinary index scan of this index would: the child scan would be refused the same way */
    if (rc == CUVS_STATUS_NOT_CURRENT)
        cuvs_report_daemon_not_current(oid);
    /* IPC reserves UNSUPPORTED for pre-dispatch refusals and UNAVAILABLE
     * for connection failure. A failure after dispatch cannot authorize v6. */
    if (rc == CUVS_EXTRA_SEARCH_UNSUPPORTED || rc == CUVS_STATUS_UNAVAILABLE)
        return cuvs_more_status_reason(rc);
    if (rc != CUVS_STATUS_OK)
    {
        /* Match the v6 wrapper failure's transient breaker classification. */
        if (rc == CUVS_EXTRA_SEARCH_ANN_FAILED)
            cuvs_circuit_record_status((uint32_t) oid, cuvs_circuit_breaker_threshold,
                                       CUVS_STATUS_OOM_FALLBACK);
        cuvs_report_proto_mismatch(rc);
        ereport(ERROR,
                (errcode(rc == CUVS_EXTRA_SEARCH_DEADLINE ? ERRCODE_QUERY_CANCELED :
                         ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
                 errmsg("pg_cuvs: initial CAGRA search_more failed (%s)", cuvs_more_status_reason(rc)),
                 errdetail("IPC status %d.", rc)));
    }
    generation = details.generation;
    if (count < 0 || count > k || generation == 0)
        ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION),
                        errmsg("pg_cuvs: invalid initial CAGRA search_more reply")));
    if (!cuvs_more_clean_source(index, &dir_dev, &dir_ino))
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("pg_cuvs: sidecars changed during initial CAGRA search_more")));

    state->first_candidates = count;
    state->results = MemoryContextAlloc(estate->es_query_cxt,
                                       (k + extra_k) * sizeof(*state->results));
    if (!cuvs_more_collect(state, candidates, count, PointerGetDatum(query), attno, &distance_fn))
        ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
                        errmsg("pg_cuvs: invalid heap candidate in initial CAGRA search_more reply")));
    if (!cuvs_more_clean_source(index, &dir_dev, &dir_ino))
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("pg_cuvs: sidecars changed during initial CAGRA search_more")));
    cuvs_more_sort(state);
    state->first_visible = state->count;
    cuvs_circuit_record_success((uint32_t) oid);
    pgstat_count_index_scan(index);
    /* The last-search statistics describe the verified initial reply. */
    cuvs_last_latency_us = initial_latency;
    cuvs_last_n_results = state->first_candidates;
    cuvs_last_k_requested = k;
    cuvs_last_index_oid = oid;
    cuvs_last_metric = CUVS_METRIC_L2;

    if (state->count >= limit)
        state->reason = "enough";
    else if (state->extra_budget < (uint32) query->dim || state->extra_attempts != 0)
        state->reason = "budget";
    else if (!cuvs_more_clean_source(index, &dir_dev, &dir_ino))
        state->reason = "dirty_source";
    else if ((now_plus_timeout = cuvs_ipc_extra_search_deadline_ms()) < 0 ||
             now_plus_timeout - CUVS_EXTRA_SEARCH_TIMEOUT_MS >= deadline)
        state->reason = "deadline";
    else
    {
        CHECK_FOR_INTERRUPTS();
        state->extra_attempts++;
        state->extra_requested = extra_k;
        cuvs_identity_for(oid, index);
        rc = cuvs_ipc_search_extra(cuvs_socket_path, MyDatabaseId, oid, query->x, query->dim,
                                   extra_k, generation, state->extra_budget, dir_dev, dir_ino,
                                   deadline, candidates, &count, &details, NULL);
        cuvs_more_check_cancel(rc);
        /* the build changed since it answered the initial request: its initial list is not kept either */
        if (rc == CUVS_STATUS_NOT_CURRENT)
            cuvs_report_daemon_not_current(oid);
        if (rc != CUVS_STATUS_OK)
            state->reason = cuvs_more_status_reason(rc);
        else if (details.generation != generation)
            state->reason = "generation";
        else if (count < 0 || count > extra_k)
            state->reason = "error";
        else if (!cuvs_more_clean_source(index, &dir_dev, &dir_ino))
            state->reason = "dirty_source";
        else
        {
            state->extra_candidates = count;
            state->extra_scored_rows = details.scored_rows;
            state->extra_components = details.components;
            if (!cuvs_more_collect(state, candidates, count, PointerGetDatum(query), attno, &distance_fn))
                state->reason = "error";
            else if (!cuvs_more_clean_source(index, &dir_dev, &dir_ino))
            {
                /* Collection only appends. Discard the suffix before sorting. */
                state->count = state->first_visible;
                state->reason = "dirty_source";
            }
            else
            {
                cuvs_more_sort(state);
                state->reason = state->count >= limit ? "filled" : "shortfall";
            }
        }
    }

    state->count = Min(state->count, limit);
    return NULL;
}

static void
cuvs_more_begin(CustomScanState *node, EState *estate, int eflags)
{
    CuvsMoreState *state = (CuvsMoreState *) node;
    CustomScan    *plan = castNode(CustomScan, node->ss.ps.plan);

    state->child = castNode(IndexScanState,
                            ExecInitNode(linitial(plan->custom_plans), estate, eflags));
    node->custom_ps = list_make1(state->child);
    state->enabled_at_start = cuvs_search_more &&
        !(eflags & (EXEC_FLAG_BACKWARD | EXEC_FLAG_MARK));
}

static TupleTableSlot *
cuvs_more_exec(CustomScanState *node)
{
    CuvsMoreState  *state = (CuvsMoreState *) node;
    ScanState      *scan = &node->ss;
    TupleTableSlot *slot = scan->ss_ScanTupleSlot;
    ExprContext    *context = scan->ps.ps_ExprContext;

    if (!state->prepared)
    {
        const char *fallback_reason = cuvs_more_build(state);

        if (fallback_reason)
        {
            state->reason = fallback_reason;
            state->fallback = true;
            state->count = 0;
        }
        state->prepared = true;
    }
    if (state->fallback)
        return ExecProcNode(&state->child->ss.ps);

    ResetExprContext(context);
    ExecClearTuple(slot);
    if (state->cursor == state->count)
        return NULL;
    if (!table_tuple_fetch_row_version(scan->ss_currentRelation,
                                       &state->results[state->cursor++].tid,
                                       scan->ps.state->es_snapshot, slot))
        elog(ERROR, "pg_cuvs: visible CAGRA candidate disappeared within the statement snapshot");
    if (!scan->ps.ps_ProjInfo)
        return slot;

    context->ecxt_scantuple = slot;
    return ExecProject(scan->ps.ps_ProjInfo);
}

static void
cuvs_more_end(CustomScanState *node)
{
    CuvsMoreState *state = (CuvsMoreState *) node;

    ExecEndNode(&state->child->ss.ps);
}

static void
cuvs_more_rescan(CustomScanState *node)
{
    CuvsMoreState *state = (CuvsMoreState *) node;

    if (state->first_attempts != 0)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("pg_cuvs: cannot rescan CAGRA search_more after the initial attempt")));

    ExecScanReScan(&node->ss);
    ExecReScan(&state->child->ss.ps);
    state->prepared = false;
    state->fallback = false;
    state->reason = NULL;
    state->count = 0;
    state->cursor = 0;
    if (state->results)
    {
        pfree(state->results);
        state->results = NULL;
    }
}

static void
cuvs_more_explain(CustomScanState *node, List *ancestors, ExplainState *es)
{
    CuvsMoreState *state = (CuvsMoreState *) node;

    if (!es->analyze)
        return;
    ExplainPropertyInteger("First Attempts", NULL, state->first_attempts, es);
    ExplainPropertyInteger("First Requested", NULL, state->first_requested, es);
    ExplainPropertyInteger("First Candidates", NULL, state->first_candidates, es);
    ExplainPropertyInteger("First Visible", NULL, state->first_visible, es);
    ExplainPropertyInteger("Extra Attempts", NULL, state->extra_attempts, es);
    ExplainPropertyInteger("Extra Requested", NULL, state->extra_requested, es);
    ExplainPropertyInteger("Extra Candidates", NULL, state->extra_candidates, es);
    ExplainPropertyInteger("Extra Component Budget", NULL, state->extra_budget, es);
    ExplainPropertyInteger("Extra Scored Rows", NULL, state->extra_scored_rows, es);
    ExplainPropertyInteger("Extra Components", NULL, state->extra_components, es);
    ExplainPropertyText("Extra Reason", state->reason ? state->reason : "not_run", es);
}

static const CustomExecMethods cuvs_more_exec_methods = {
    .CustomName = "CuvsSearchMore",
    .BeginCustomScan = cuvs_more_begin,
    .ExecCustomScan = cuvs_more_exec,
    .EndCustomScan = cuvs_more_end,
    .ReScanCustomScan = cuvs_more_rescan,
    .ExplainCustomScan = cuvs_more_explain,
};

static Node *
cuvs_more_create_state(CustomScan *plan)
{
    CuvsMoreState *state = palloc0(sizeof(*state));

    NodeSetTag(state, T_CustomScanState);
    state->css.methods = &cuvs_more_exec_methods;
    state->css.slotOps = &TTSOpsBufferHeapTuple;
    return (Node *) state;
}

static const CustomScanMethods cuvs_more_scan_methods = {
    .CustomName = "CuvsSearchMore",
    .CreateCustomScanState = cuvs_more_create_state,
};

/*
 * The ordinary executor must evaluate permissions, security quals and SQL
 * predicates before we can tell whether the ANN branch has filled its LIMIT.
 * Both children run in the original EState. Buffer the ANN result until that
 * decision; the independent native plan never sees a different snapshot.
 */
typedef struct CuvsShortFillState
{
    CustomScanState css;
    PlanState      *ann;
    PlanState      *exact;
    Tuplestorestate *buffer;
    int             limit;
    bool            prepared;
    bool            selected_exact;
    bool            refill_short;
    bool            cold_exact;
} CuvsShortFillState;

static void
cuvs_short_fill_begin(CustomScanState *node, EState *estate, int eflags)
{
    CuvsShortFillState *state = (CuvsShortFillState *) node;
    CustomScan *plan = castNode(CustomScan, node->ss.ps.plan);

    state->limit = intVal(linitial(plan->custom_private));
    state->refill_short = intVal(lsecond(plan->custom_private));
    state->ann = ExecInitNode(linitial(plan->custom_plans), estate, eflags);
    state->exact = ExecInitNode(lsecond(plan->custom_plans), estate, eflags);
    node->custom_ps = list_make2(state->ann, state->exact);
}

/* Scope the opt-in to the first pull on this exact IndexScanDesc.
 * RLS policy or expression execution can invoke another SQL query. */
static TupleTableSlot *
cuvs_short_fill_first_ann(CuvsShortFillState *state, IndexScanState *scan)
{
    IndexScanState *previous_ann = cuvs_short_fill_ann_scan;
    CuvsColdRead *previous_cold = cuvs_cold_read;
    CuvsColdRead read = {.ann = scan, .use_exact = false};
    TupleTableSlot *row;

    if (state->refill_short)
        cuvs_short_fill_ann_scan = scan;
    cuvs_cold_read = &read;
    PG_TRY();
    {
        row = ExecProcNode(state->ann);
    }
    PG_FINALLY();
    {
        cuvs_short_fill_ann_scan = previous_ann;
        cuvs_cold_read = previous_cold;
    }
    PG_END_TRY();
    state->cold_exact = read.use_exact;
    return row;
}

static TupleTableSlot *
cuvs_short_fill_exec(CustomScanState *node)
{
    CuvsShortFillState *state = (CuvsShortFillState *) node;
    TupleTableSlot *output = node->ss.ss_ScanTupleSlot;

    if (!state->prepared)
    {
        IndexScanState *scan = castNode(IndexScanState, outerPlanState(state->ann));
        IndexScan *plan = castNode(IndexScan, scan->ss.ps.plan);
        int64 limit = state->limit;
        bool no_limit = false;
        int count = 0;

        state->prepared = true;
        if (!state->refill_short)
        {
            TupleTableSlot *row = cuvs_short_fill_first_ann(state, scan);

            if (!state->cold_exact)
                return row;
            state->selected_exact = true;
            cuvs_fb_record(plan->indexid, CUVS_FB_HNSW_COLD_EXACT);
            if (cuvs_debug)
                ereport(NOTICE,
                        (errmsg("pg_cuvs: cagra scan oid=%u reason=hnsw_cold source=heap_exact",
                                plan->indexid)));
            return ExecProcNode(state->exact);
        }
        if (limit == 0)
        {
            LimitState *ann_limit = castNode(LimitState, state->ann);
            Datum value;

            /* The planner admits only an external integer parameter here. The
             * original Limit nodes still enforce PostgreSQL's LIMIT semantics. */
            value = ExecEvalExprSwitchContext(ann_limit->limitCount,
                                             ann_limit->ps.ps_ExprContext, &no_limit);
            if (!no_limit)
            {
                limit = DatumGetInt64(value);
                if (limit <= 0)
                    return ExecProcNode(state->ann);
            }
        }

        /* An unbounded or over-budget request cannot be filled by one ANN scan.
         * Let the native Limit stream it, without buffering or dispatching ANN. */
        state->selected_exact = no_limit || limit > cuvs_k;
        if (!state->selected_exact)
        {
            MemoryContext old = MemoryContextSwitchTo(node->ss.ps.state->es_query_cxt);

            state->buffer = tuplestore_begin_heap(false, false, work_mem);
            MemoryContextSwitchTo(old);
            while (count < limit)
            {
                TupleTableSlot *row = count == 0 ?
                    cuvs_short_fill_first_ann(state, scan) : ExecProcNode(state->ann);

                if (TupIsNull(row))
                    break;
                tuplestore_puttupleslot(state->buffer, row);
                ++count;
            }
            state->selected_exact = count < limit;
            tuplestore_rescan(state->buffer);
        }

        if (state->selected_exact)
            cuvs_fb_record(plan->indexid, state->cold_exact ?
                           CUVS_FB_HNSW_COLD_EXACT : CUVS_FB_CAGRA_SHORT_FILL);
        if (cuvs_debug)
            ereport(NOTICE,
                    (errmsg("pg_cuvs: cagra scan oid=%u limit=%s n=%d source=%s",
                            plan->indexid,
                            no_limit ? "ALL" : psprintf(INT64_FORMAT, limit), count,
                            state->selected_exact ? "heap_exact" : "daemon_candidates")));
    }
    if (state->selected_exact)
        return ExecProcNode(state->exact);
    if (!state->buffer)
        return ExecProcNode(state->ann);
    ExecClearTuple(output);
    if (!tuplestore_gettupleslot(state->buffer, true, false, output))
        return NULL;
    return output;
}

static void
cuvs_short_fill_end(CustomScanState *node)
{
    CuvsShortFillState *state = (CuvsShortFillState *) node;

    ExecClearTuple(node->ss.ss_ScanTupleSlot);
    if (state->buffer)
        tuplestore_end(state->buffer);
    ExecEndNode(state->ann);
    ExecEndNode(state->exact);
}

static void
cuvs_short_fill_rescan(CustomScanState *node)
{
    CuvsShortFillState *state = (CuvsShortFillState *) node;

    ExecClearTuple(node->ss.ss_ScanTupleSlot);
    if (state->buffer)
        tuplestore_end(state->buffer);
    state->buffer = NULL;
    state->prepared = false;
    state->selected_exact = false;
    state->cold_exact = false;
    ExecReScan(state->ann);
    ExecReScan(state->exact);
}

static void
cuvs_short_fill_explain(CustomScanState *node, List *ancestors, ExplainState *explain)
{
    CuvsShortFillState *state = (CuvsShortFillState *) node;

    if (explain->analyze && (state->prepared))
        ExplainPropertyText("Result Source",
                            state->selected_exact ? "native exact" : "index scan",
                            explain);
}

static const CustomExecMethods cuvs_short_fill_exec_methods = {
    .CustomName = "CuvsShortFill",
    .BeginCustomScan = cuvs_short_fill_begin,
    .ExecCustomScan = cuvs_short_fill_exec,
    .EndCustomScan = cuvs_short_fill_end,
    .ReScanCustomScan = cuvs_short_fill_rescan,
    .ExplainCustomScan = cuvs_short_fill_explain,
};

static Node *
cuvs_short_fill_create(CustomScan *plan)
{
    CuvsShortFillState *state = palloc0(sizeof(*state));

    NodeSetTag(state, T_CustomScanState);
    state->css.methods = &cuvs_short_fill_exec_methods;
    state->css.slotOps = &TTSOpsMinimalTuple;
    return (Node *) state;
}

static const CustomScanMethods cuvs_short_fill_methods = {
    .CustomName = "CuvsShortFill",
    .CreateCustomScanState = cuvs_short_fill_create,
};

static bool
cuvs_short_fill_repeatable(Query *query)
{
    ListCell *lc;

    if (query->commandType != CMD_SELECT || query->hasModifyingCTE ||
        query->rowMarks || query->hasSubLinks || query->hasTargetSRFs ||
        contain_volatile_functions((Node *) query->targetList) ||
        contain_volatile_functions((Node *) query->jointree->quals))
        return false;
    foreach(lc, query->rtable)
    {
        RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);

        if (rte->tablesample ||
            contain_volatile_functions((Node *) rte->securityQuals) ||
            (rte->subquery && !cuvs_short_fill_repeatable(rte->subquery)))
            return false;
    }
    return true;
}

static bool
cuvs_short_fill_simple_plan(PlannedStmt *stmt)
{
    return !stmt->parallelModeNeeded && stmt->subplans == NIL &&
        stmt->paramExecTypes == NIL && stmt->rowMarks == NIL &&
        IsA(stmt->planTree, Limit);
}

static bool
cuvs_short_fill_external_limit(Node *expr)
{
    if (IsA(expr, FuncExpr))
    {
        FuncExpr *cast = castNode(FuncExpr, expr);

        /* Parse analysis widens smallint and integer LIMIT parameters to bigint. */
        if ((cast->funcid != F_INT8_INT2 && cast->funcid != F_INT8_INT4) ||
            list_length(cast->args) != 1)
            return false;
        expr = linitial(cast->args);
    }
    return IsA(expr, Param) &&
        castNode(Param, expr)->paramkind == PARAM_EXTERN;
}

static PlannedStmt *
cuvs_short_fill_attach(Query *original, const char *sql, int cursor_options,
                       ParamListInfo params, PlannedStmt *ann)
{
    Limit *limit;
    IndexScan *scan;
    Relation index;
    Relation heap;
    bool eligible;
    bool refill_short = false;
    int64 count = 0;
    PlannedStmt *exact;
    Plan *sort;
    CustomScan *wrapper;
    ListCell *left;
    ListCell *right;
    int next_id;
    Plan *child;

    if (!original || !cuvs_short_fill_simple_plan(ann))
        return ann;
    limit = castNode(Limit, ann->planTree);
    if (limit->limitOffset || limit->limitOption != LIMIT_OPTION_COUNT ||
        !IsA(outerPlan(limit), IndexScan))
        return ann;
    if (IsA(limit->limitCount, Const))
    {
        Const *value = castNode(Const, limit->limitCount);

        if (value->constisnull || value->consttype != INT8OID)
            return ann;
        count = DatumGetInt64(value->constvalue);
        if (count < 1 || count > cuvs_k)
            return ann;
    }
    else if (!cuvs_short_fill_external_limit(limit->limitCount))
        return ann;

    scan = castNode(IndexScan, outerPlan(limit));
    index = index_open(scan->indexid, NoLock);
    heap = table_open(IndexGetRelation(scan->indexid, false), NoLock);
    eligible = RelationGetForm(index)->relam == get_am_oid("cagra", true) &&
        scan->indexorderdir == ForwardScanDirection && list_length(scan->indexorderby) == 1;
    if (eligible && !cuvs_cagra_relation_cache(index)->page_format)
        refill_short = RelationGetForm(heap)->relrowsecurity ||
            (RelationGetIndexExpressions(index) != NIL &&
             GetUserId() != RelationGetForm(heap)->relowner) ||
            !cuvs_hnsw_exact_predicate_builtin(index);
    table_close(heap, NoLock);
    index_close(index, NoLock);
    if (!eligible || !cuvs_short_fill_repeatable(original))
        return ann;

    cursor_options &= ~CURSOR_OPT_PARALLEL_OK;
    cuvs_planning_short_fill_exact = true;
    PG_TRY();
    {
#if PG_VERSION_NUM >= 190000
        /* Pass ExplainState = NULL for this auxiliary fallback plan: the primary
         * plan in cuvs_more_planner() already received es, and exact may be
         * discarded below, so forwarding es would let planner hooks emit
         * duplicate or stale EXPLAIN properties. */
        exact = prev_planner_hook ? prev_planner_hook(original, sql, cursor_options, params, NULL) :
            standard_planner(original, sql, cursor_options, params, NULL);
#else
        exact = prev_planner_hook ? prev_planner_hook(original, sql, cursor_options, params) :
            standard_planner(original, sql, cursor_options, params);
#endif
    }
    PG_FINALLY();
    {
        cuvs_planning_short_fill_exact = false;
    }
    PG_END_TRY();

    /* Only attach a native sequential plan with the same executor range table
     * and permission checks. Do not splice plans with independent Params. */
    if (!cuvs_short_fill_simple_plan(exact) ||
        !equal(ann->rtable, exact->rtable) ||
#if PG_VERSION_NUM >= 160000
        !equal(ann->permInfos, exact->permInfos) ||
#endif
        !equal(limit->limitCount, castNode(Limit, exact->planTree)->limitCount))
        return ann;
    sort = outerPlan(exact->planTree);
    if (!IsA(sort, Sort) || !IsA(outerPlan(sort), SeqScan) ||
        castNode(SeqScan, outerPlan(sort))->scan.scanrelid != scan->scan.scanrelid ||
        list_length(ann->planTree->targetlist) != list_length(exact->planTree->targetlist))
        return ann;
    forboth(left, ann->planTree->targetlist, right, exact->planTree->targetlist)
    {
        TargetEntry *a = lfirst_node(TargetEntry, left);
        TargetEntry *b = lfirst_node(TargetEntry, right);

        if (a->resjunk != b->resjunk || exprType((Node *) a->expr) != exprType((Node *) b->expr) ||
            exprTypmod((Node *) a->expr) != exprTypmod((Node *) b->expr) ||
            exprCollation((Node *) a->expr) != exprCollation((Node *) b->expr))
            return ann;
    }

    wrapper = makeNode(CustomScan);
    wrapper->scan.plan.startup_cost = ann->planTree->startup_cost;
    wrapper->scan.plan.total_cost = ann->planTree->total_cost;
    wrapper->scan.plan.plan_rows = ann->planTree->plan_rows;
    wrapper->scan.plan.plan_width = ann->planTree->plan_width;
    next_id = Max(ann->planTree->plan_node_id, scan->scan.plan.plan_node_id) + 1;
    wrapper->scan.plan.plan_node_id = next_id++;
    for (child = exact->planTree; child; child = outerPlan(child))
        child->plan_node_id = next_id++;
    wrapper->custom_plans = list_make2(ann->planTree, exact->planTree);
    wrapper->custom_scan_tlist = copyObject(ann->planTree->targetlist);
    wrapper->scan.plan.targetlist = copyObject(ann->planTree->targetlist);
    foreach(left, wrapper->scan.plan.targetlist)
    {
        TargetEntry *tle = lfirst_node(TargetEntry, left);
        Node *expr = (Node *) tle->expr;

        tle->expr = (Expr *) makeVar(INDEX_VAR, tle->resno, exprType(expr),
                                     exprTypmod(expr), exprCollation(expr), 0);
    }
    wrapper->custom_private = list_make2(makeInteger((int) count), makeInteger(refill_short));
    wrapper->methods = &cuvs_short_fill_methods;
    ann->relationOids = list_concat_unique_oid(ann->relationOids, exact->relationOids);
    ann->invalItems = list_concat(ann->invalItems, exact->invalItems);
    ann->dependsOnRole |= exact->dependsOnRole;
    ann->transientPlan |= exact->transientPlan;
    ann->planTree = &wrapper->scan.plan;
    return ann;
}

static PlannedStmt *
cuvs_more_attach(PlannedStmt *stmt, bool eligible)
{
    Limit         *limit;
    IndexScan     *scan;
    OpExpr        *op;
    Var           *column;
    Const         *query;
    Const         *count;
    int64          k;
    Oid            vector_extension;
    CustomScan    *wrapper;

    if (!eligible || stmt->parallelModeNeeded || stmt->subplans || stmt->rowMarks ||
        !IsA(stmt->planTree, Limit))
        return stmt;
    limit = castNode(Limit, stmt->planTree);
    if (limit->limitOffset || limit->limitOption != LIMIT_OPTION_COUNT ||
        !IsA(limit->limitCount, Const) || !IsA(limit->plan.lefttree, IndexScan))
        return stmt;
    count = castNode(Const, limit->limitCount);
    if (count->constisnull || count->consttype != INT8OID)
        return stmt;
    k = DatumGetInt64(count->constvalue);
    if (k < 1 || k > cuvs_k || cuvs_k > (int) CUVS_EXTRA_SEARCH_MAX_K)
        return stmt;

    scan = castNode(IndexScan, limit->plan.lefttree);
    if (scan->scan.plan.parallel_aware || scan->scan.plan.qual || scan->indexqual ||
        scan->indexqualorig || scan->indexorderdir != ForwardScanDirection ||
        list_length(scan->indexorderbyorig) != 1 || !IsA(linitial(scan->indexorderbyorig), OpExpr))
        return stmt;
    op = castNode(OpExpr, linitial(scan->indexorderbyorig));
    if (list_length(op->args) != 2 || op->opresulttype != FLOAT8OID)
        return stmt;
    if (IsA(linitial(op->args), Var) && IsA(lsecond(op->args), Const))
    {
        column = linitial_node(Var, op->args);
        query = lsecond_node(Const, op->args);
    }
    else if (IsA(linitial(op->args), Const) && IsA(lsecond(op->args), Var))
    {
        query = linitial_node(Const, op->args);
        column = lsecond_node(Var, op->args);
    }
    else
        return stmt;

    vector_extension = get_extension_oid("vector", true);
    if (!OidIsValid(vector_extension) || column->varno != scan->scan.scanrelid ||
        column->varattno <= 0 || column->varlevelsup || query->constisnull ||
        column->vartype != query->consttype ||
        getExtensionOfObject(TypeRelationId, column->vartype) != vector_extension ||
        getExtensionOfObject(OperatorRelationId, op->opno) != vector_extension ||
        getExtensionOfObject(ProcedureRelationId, op->opfuncid) != vector_extension ||
        strcmp(get_opname(op->opno), "<->") != 0 ||
        strcmp(get_func_name(op->opfuncid), "l2_distance") != 0 ||
        !cuvs_more_index_shape(scan, rt_fetch(scan->scan.scanrelid, stmt->rtable), column, query))
        return stmt;

    /* The Limit still receives exactly the original IndexScan's target list.
     * The wrapper projects it from the same heap slot type as the IndexScan. */
    wrapper = makeNode(CustomScan);
    wrapper->scan.plan = scan->scan.plan;
    NodeSetTag(wrapper, T_CustomScan);
    wrapper->scan.plan.plan_node_id = Max(limit->plan.plan_node_id, scan->scan.plan.plan_node_id) + 1;
    wrapper->scan.plan.parallel_safe = false;
    wrapper->scan.scanrelid = scan->scan.scanrelid;
    wrapper->custom_plans = list_make1(scan);
    wrapper->custom_exprs = list_make1(copyObject(query));
    wrapper->custom_private = list_make3(makeInteger(column->varattno), makeInteger((int) k),
                                        makeInteger((int) op->opfuncid));
    wrapper->methods = &cuvs_more_scan_methods;
    limit->plan.lefttree = &wrapper->scan.plan;
    return stmt;
}

static PlannedStmt *
cuvs_more_planner(Query *parse, const char *query_string,
                  int cursor_options, ParamListInfo bound_params
#if PG_VERSION_NUM >= 190000
                  , ExplainState *es
#endif
                  )
{
    bool eligible = cuvs_search_more && cuvs_more_search_settings() && !bound_params &&
        !(cursor_options & CURSOR_OPT_SCROLL) && cuvs_more_query_shape(parse);
    Query *original = enable_cuvs && !cuvs_planning_short_fill_exact &&
        parse->commandType == CMD_SELECT && parse->limitCount && parse->sortClause &&
        !(cursor_options & CURSOR_OPT_SCROLL) ? copyObject(parse) : NULL;
#if PG_VERSION_NUM >= 190000
    PlannedStmt *stmt = prev_planner_hook ?
        prev_planner_hook(parse, query_string, cursor_options, bound_params, es) :
        standard_planner(parse, query_string, cursor_options, bound_params, es);
#else
    PlannedStmt *stmt = prev_planner_hook ?
        prev_planner_hook(parse, query_string, cursor_options, bound_params) :
        standard_planner(parse, query_string, cursor_options, bound_params);
#endif
    stmt = cuvs_more_attach(stmt, eligible);
    return cuvs_short_fill_attach(original, query_string, cursor_options, bound_params, stmt);
}

/* Register the Custom Scan methods so the executor can deserialize the node. */
void
cuvs_register_custom_scan(void)
{
    RegisterCustomScanMethods(&cuvs_filtered_scan_methods);
    RegisterCustomScanMethods(&cuvs_transient_bf_scan_methods);
    RegisterCustomScanMethods(&cuvs_more_scan_methods);
    RegisterCustomScanMethods(&cuvs_short_fill_methods);
}
