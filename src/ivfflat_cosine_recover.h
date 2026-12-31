/*
 * ivfflat_cosine_recover.h — Shared declarations for IVFFlat cosine detection,
 * persistent audit state, build-time clean recording, planner path exclusion,
 * manual recovery, and observability.
 */
#ifndef IVFFLAT_COSINE_RECOVER_H
#define IVFFLAT_COSINE_RECOVER_H

#include "postgres.h"
#include "fmgr.h"
#include "nodes/nodes.h"
#include "port/atomics.h"
#include "storage/block.h"
#include "storage/lwlock.h"
#include "storage/relfilelocator.h"
#include "utils/relcache.h"
#include "utils/timestamp.h"

#include <sys/types.h>

#define IVF_COS_SLOTS               1024
#define IVF_COS_HASH_BUCKETS        2048
#define IVF_COS_HASH_MASK           (IVF_COS_HASH_BUCKETS - 1)
#define IVF_COS_LOCAL_SLOTS         2048
#define IVF_COS_LOCAL_MASK          (IVF_COS_LOCAL_SLOTS - 1)
#define IVF_COS_LOCKSUBID           0x5650
#define IVF_COS_MAX_ATTEMPTS        3
#define IVF_COS_DEFAULT_MAX_WORKERS 2
#define IVF_AUDIT_BATCH_PAGES       1024
#define IVF_COS_RETRY_BASE_US       (30 * USECS_PER_SEC)
#define IVF_COS_RETRY_MAX_US        (300 * USECS_PER_SEC)
#define IVF_COS_LONG_RETRY_US       ((int64) 3600 * USECS_PER_SEC)
#define IVF_COS_LEASE_US            (60 * USECS_PER_SEC)
#define IVF_COS_SLOT_BUSY_US        (5 * USECS_PER_SEC)
#define IVF_COS_VEC_EPS             1e-4
#define IVF_COS_HV_EPS              1e-2
#define IVF_COS_STATE_TABLE         "pg_cuvs_ivfflat_cosine_state"
#define IVF_COS_STATE_PK            "pg_cuvs_ivfflat_cosine_state_pkey"

#define IVF_HASH_EMPTY              (-1)
#define IVF_HASH_TOMBSTONE          (-2)

enum IvfCosState {
    IVF_COS_EMPTY = 0,
    IVF_COS_CLEAN,
    IVF_COS_UNKNOWN,
    IVF_COS_AUDITING,
    IVF_COS_CONTAMINATED,
    IVF_COS_REBUILDING,
    IVF_COS_RECOVERED,
    IVF_COS_FAILED,
    IVF_COS_SKIPPED
};

enum IvfExtState { IVF_EXT_ABSENT = 0, IVF_EXT_OLD_SQL, IVF_EXT_READY };

enum IvfAuditOutcome {
    IVF_AUDIT_CLEAN = 0,
    IVF_AUDIT_CONTAMINATED = 1,
    IVF_AUDIT_UNREADABLE = 2
};

enum IvfWorkerMode {
    IVF_WORKER_REBUILD = 0,
    IVF_WORKER_AUDIT = 1,
    IVF_WORKER_CLEANUP = 2
};

typedef struct {
    int64 pages, tuples, non_unit, zero_norm;
} IvfAuditCounts;

typedef struct {
    bool in_repack;
    bool in_ddl_rebuild;
    bool is_dropdb;
    Oid  dropdb_oid;
} IvfUtilityTrack;

typedef struct {
    Oid spcOid, dbOid, indexOid, heapOid;
    RelFileNumber relNumber;
    uint8 state;
    bool needs_audit;
    bool needs_ccnew_cleanup;
    uint32 pages_scanned;
    int32 attempts;
    pid_t worker_pid;
    uint64 excluded_plans;
    TimestampTz detected_at, rebuild_started_at, recovered_at, not_before, lease_until;
    char index_name[NAMEDATALEN * 2 + 4], last_error[192];
} IvfCosSlot;

typedef struct {
    pg_atomic_uint64 generation;
    pg_atomic_uint64 overflow_drops;
    int32 active_workers;
    uint16 used_slots;
    uint16 tombstones;
    uint16 evict_cursor;
    int16 buckets[IVF_COS_HASH_BUCKETS];
    IvfCosSlot slots[IVF_COS_SLOTS];
} IvfCosShmem;

/* Public lifecycle, utility/object-access hooks, & SQL entrypoints */
extern void  cuvs_ivfflat_cosine_recover_init(void);
extern void  cuvs_ivfflat_cosine_mark_clean(Relation index_rel);
extern void  cuvs_ivfflat_cosine_set_custom_build(bool enter);
extern void  cuvs_ivfflat_cosine_on_post_create(Oid relid);
extern void  cuvs_ivfflat_cosine_on_truncate(Oid heapoid);
extern void  cuvs_ivfflat_cosine_on_post_alter(Oid relid, bool is_internal);
extern void  cuvs_ivfflat_cosine_on_drop(Oid relid, Oid relam);
extern void  cuvs_ivfflat_cosine_before_utility(Node *parsetree, IvfUtilityTrack *track);
extern void  cuvs_ivfflat_cosine_after_utility(Node *parsetree, IvfUtilityTrack *track);
extern void  cuvs_ivfflat_cosine_cleanup_utility(IvfUtilityTrack *track);

extern Datum pg_cuvs_init_ivfflat_cosine_audit(PG_FUNCTION_ARGS);
extern Datum pg_cuvs_audit_ivfflat_cosine(PG_FUNCTION_ARGS);
extern Datum pg_cuvs_ivfflat_cosine_recovery_status(PG_FUNCTION_ARGS);
extern Datum pg_cuvs_recover_ivfflat_cosine(PG_FUNCTION_ARGS);
extern Datum pg_cuvs_retry_ivfflat_cosine_recovery(PG_FUNCTION_ARGS);

/* Background audit & recovery worker entrypoints (ivfflat_cosine_worker.c) */
extern void  cuvs_ivfflat_cosine_worker_init_gucs(void);
extern uint8 ivf_cos_worker_check_existing_slot(Oid idxoid, const RelFileLocator *loc,
                                                char persistence, TimestampTz now,
                                                bool *need_spawn, uint8 *spawn_mode);
extern uint8 ivf_cos_worker_on_new_nonclean(IvfCosSlot *sl, uint8 initial_state,
                                            char persistence, TimestampTz now,
                                            bool *need_spawn, uint8 *spawn_mode);
extern void  ivf_cos_spawn_worker(Oid idxoid, const RelFileLocator *loc, uint8 mode);
extern void  ivf_cos_worker_signal_db_exit(Oid target_db);
extern PGDLLEXPORT void cuvs_ivfflat_cosine_recover_worker_main(Datum main_arg);

/* Shared helpers exported by ivfflat_cosine_audit.c */
extern IvfCosShmem *ivf_cos_shm(void);
extern void         ivf_cos_shm_lock(LWLockMode mode);
extern void         ivf_cos_shm_unlock(void);
extern IvfCosSlot  *ivf_cos_shm_find_locked(const RelFileLocator *loc, bool create, bool is_clean_hint);
extern void         ivf_cos_shm_set_state_locked(IvfCosSlot *sl, uint8 new_state);
extern void         ivf_cos_shm_free_slot_locked(IvfCosSlot *sl);
extern void         ivf_cos_shm_set_meta(IvfCosSlot *sl, Oid idxoid, Oid heapoid, const char *qname);
extern const char  *ivf_cos_state_name(uint8 state);
extern void         ivf_cos_refresh_opclass_cache(void);
extern Oid          ivf_cos_ivf_am(void);
extern bool         ivf_cos_is_cosine_opfamily(Oid opf, bool *is_hv);
extern char        *ivf_cos_rel_qname(Relation r);
extern bool         ivf_cos_caller_can_see(Oid idxoid, Oid heapoid);
extern enum IvfExtState ivf_cos_state_table_oids(Oid *state_relid, Oid *pk_oid);
extern bool         ivf_cos_state_table_read(Oid state_relid, Oid pk_oid, Oid idxoid,
                                             RelFileNumber *relnum_out, char *status_out, size_t status_sz,
                                             bool *rebuild_in_prog_out, Oid **pre_invalids_out, int *n_pre_out);
extern void         ivf_cos_state_table_upsert(Oid state_relid, Oid pk_oid, Oid idxoid,
                                               RelFileNumber relnum, const char *status,
                                               bool rebuild_in_prog, const Oid *pre_invalids, int n_pre);
extern void         ivf_cos_state_table_delete(Oid state_relid, Oid pk_oid, Oid idxoid);
extern enum IvfAuditOutcome ivf_cos_scan_entry_pages_seq(Relation idxrel, bool is_hv, bool stop_on_first,
                                                         BlockNumber start_blk, BlockNumber max_entry_pages,
                                                         BlockNumber *next_blk_out, IvfAuditCounts *out);

#ifdef CUVS_TEST_HOOKS
extern bool cuvs_test_ivfflat_skip_cosine_norm;
extern bool cuvs_test_ivfflat_hook_inject_error;
extern bool cuvs_test_ivfflat_post_hook_inject_error;
extern int  cuvs_test_ivfflat_fake_meta_version;
extern bool cuvs_test_ivfflat_worker_fail_after_ccnew;
extern int  cuvs_test_ivfflat_recover_retry_ms;
extern int  cuvs_test_ivfflat_recover_lease_ms;
extern int  cuvs_test_ivfflat_recover_long_retry_ms;
extern int  cuvs_test_ivfflat_audit_delay_ms;
#endif

#endif /* IVFFLAT_COSINE_RECOVER_H */
