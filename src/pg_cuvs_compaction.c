/*
 * pg_cuvs_compaction.c — Phase 4C: background auto-compaction bgworker.
 *
 * Polls pg_stat_gpu_search every cuvs.auto_compact_check_interval seconds.
 * When extend_count / n_vecs > cuvs.auto_compact_threshold, issues
 * REINDEX INDEX CONCURRENTLY to rebuild the CAGRA graph from scratch.
 *
 * Transaction design:
 *   Phase 1 (SELECT candidates): regular SPI inside StartTransactionCommand.
 *   Phase 2 (REINDEX): SPI_connect_ext(SPI_OPT_NONATOMIC) so that
 *     REINDEX CONCURRENTLY can manage its own transactions internally
 *     (requires PROCESS_UTILITY_TOPLEVEL, which SPI NONATOMIC mode provides).
 */

#include "postgres.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "postmaster/bgworker.h"
#include "executor/spi.h"
#include "utils/snapmgr.h"
#include "utils/builtins.h"
#include "utils/memutils.h"         /* TopMemoryContext */
#include "storage/latch.h"
#include "storage/ipc.h"
#include "access/xact.h"
#include "tcop/tcopprot.h"
#include "tcop/utility.h"
#include "tcop/dest.h"
#include "tcop/pquery.h"
#include "utils/portal.h"

#include <signal.h>

/* GUC variables — defined in pg_cuvs.c; exported for use in _PG_init. */
extern bool   cuvs_auto_compact;
extern int    cuvs_auto_compact_check_interval;
extern double cuvs_auto_compact_threshold;
extern char  *cuvs_auto_compact_database;

/* Signal flag */
static volatile sig_atomic_t compaction_got_sigterm = false;

static void
compaction_sigterm(SIGNAL_ARGS)
{
    int save_errno = errno;
    compaction_got_sigterm = true;
    SetLatch(MyLatch);
    errno = save_errno;
}

/*
 * Execute one utility statement as a top-level command. SPI never passes
 * PROCESS_UTILITY_TOPLEVEL (even SPI_OPT_NONATOMIC uses
 * PROCESS_UTILITY_QUERY_NONATOMIC), so REINDEX CONCURRENTLY inside SPI fails
 * either as a non-top-level command or for lack of an outer portal. Parse and
 * wrap the utility exactly as exec_simple_query does, then run ProcessUtility
 * in the caller's transaction; REINDEX manages the intermediate commits itself.
 * Returns false after logging the error, with the transaction aborted.
 */
static bool
compaction_exec_toplevel_utility(const char *sql)
{
    List       *raw;
    RawStmt    *rawstmt;
    List       *queries;
    List       *stmts;
    PlannedStmt *stmt;
    DestReceiver *dest;
    QueryCompletion qc;
    Portal      portal;
    MemoryContext oldcontext;
    bool        ok = false;

    StartTransactionCommand();
    PG_TRY();
    {
        /* Utility execution and the transactions REINDEX CONCURRENTLY commits
         * and restarts need the parse/plan tree in portal lifetime, not in the
         * transaction that is committed underneath it. */
        portal = CreatePortal("", true, true);
        portal->visible = false;
        oldcontext = MemoryContextSwitchTo(portal->portalContext);
        raw = pg_parse_query(sql);
        if (list_length(raw) != 1)
            ereport(ERROR,
                    (errcode(ERRCODE_INTERNAL_ERROR),
                     errmsg("pg_cuvs compaction: expected one utility statement")));
        rawstmt = (RawStmt *) linitial(raw);
        queries = pg_analyze_and_rewrite_fixedparams(rawstmt, sql, NULL, 0, NULL);
        if (list_length(queries) != 1)
            ereport(ERROR,
                    (errcode(ERRCODE_INTERNAL_ERROR),
                     errmsg("pg_cuvs compaction: expected one rewritten statement")));
        stmts = pg_plan_queries(queries, sql, 0, NULL);
        stmt = (PlannedStmt *) linitial(stmts);
        if (stmt->commandType != CMD_UTILITY)
            ereport(ERROR,
                    (errcode(ERRCODE_INTERNAL_ERROR),
                     errmsg("pg_cuvs compaction: expected a utility statement")));

        MemoryContextSwitchTo(oldcontext);
        PortalDefineQuery(portal, NULL, sql, CreateCommandTag(stmt->utilityStmt),
                          stmts, NULL);
        PortalStart(portal, NULL, 0, InvalidSnapshot);
        dest = CreateDestReceiver(DestNone);
        InitializeQueryCompletion(&qc);
#if PG_VERSION_NUM >= 180000
        (void) PortalRun(portal, FETCH_ALL, true, dest, dest, &qc);
#else
        (void) PortalRun(portal, FETCH_ALL, true, true, dest, dest, &qc);
#endif
        PortalDrop(portal, false);
        ok = true;
    }
    PG_CATCH();
    {
        ErrorData *edata;

        MemoryContextSwitchTo(TopMemoryContext);
        edata = CopyErrorData();
        FlushErrorState();
        AbortCurrentTransaction();
        elog(WARNING, "pg_cuvs compaction: %s", edata->message);
        FreeErrorData(edata);
    }
    PG_END_TRY();

    if (ok)
        CommitTransactionCommand();
    return ok;
}

/*
 * cuvs_compaction_worker_main
 *
 * Entry point registered with RegisterBackgroundWorker in _PG_init.
 * Must be a global symbol so the dynamic loader can find it after restart.
 */
PGDLLEXPORT void cuvs_compaction_worker_main(Datum main_arg);

void
cuvs_compaction_worker_main(Datum main_arg)
{
    pqsignal(SIGTERM, compaction_sigterm);
    BackgroundWorkerUnblockSignals();

    /* No database configured → exit immediately; harmless on non-GPU hosts. */
    if (!cuvs_auto_compact_database || cuvs_auto_compact_database[0] == '\0')
        proc_exit(0);

    BackgroundWorkerInitializeConnection(cuvs_auto_compact_database, NULL, 0);

    elog(LOG, "pg_cuvs compaction worker started for database \"%s\"",
         cuvs_auto_compact_database);

    while (!compaction_got_sigterm)
    {
        /* Declare all locals at top of block (C90). */
        int             rc;
        char          **cands;
        int             ncands;
        char            select_sql[512];
        int             i;

        rc = WaitLatch(MyLatch,
                       WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
                       (long) cuvs_auto_compact_check_interval * 1000L,
                       0);
        ResetLatch(MyLatch);

        if (rc & WL_EXIT_ON_PM_DEATH)
            break;

        if (!cuvs_auto_compact)
            continue;

        cands  = NULL;
        ncands = 0;

        /* ---- Phase 1: collect candidates via regular SPI ---- */
        snprintf(select_sql, sizeof(select_sql),
                 "SELECT quote_ident(nspname) || '.' || quote_ident(relname)"
                 " FROM pg_stat_gpu_search gs"
                 " JOIN pg_class c ON c.oid = gs.index_oid"
                 " JOIN pg_namespace n ON n.oid = c.relnamespace"
                 " WHERE gs.n_vecs > 0"
                 "   AND gs.extend_count::float8 / gs.n_vecs > %.9g",
                 cuvs_auto_compact_threshold);

        SetCurrentStatementStartTimestamp();
        StartTransactionCommand();
        SPI_connect();
        PushActiveSnapshot(GetTransactionSnapshot());

        rc = SPI_execute(select_sql, true, 0);
        if (rc == SPI_OK_SELECT && SPI_processed > 0)
        {
            MemoryContext old;
            uint64        j;

            old    = MemoryContextSwitchTo(TopMemoryContext);
            ncands = (int) SPI_processed;
            cands  = palloc(ncands * sizeof(char *));
            for (j = 0; j < (uint64) ncands; j++)
                cands[j] = pstrdup(
                    SPI_getvalue(SPI_tuptable->vals[j],
                                 SPI_tuptable->tupdesc, 1));
            MemoryContextSwitchTo(old);
        }

        PopActiveSnapshot();
        SPI_finish();
        CommitTransactionCommand();

        /* ---- Phase 2: REINDEX each candidate ---- */
        for (i = 0; i < ncands && !compaction_got_sigterm; i++)
        {
            char reindex_sql[512];
            int  ret;

            snprintf(reindex_sql, sizeof(reindex_sql),
                     "REINDEX INDEX CONCURRENTLY %s", cands[i]);

            elog(LOG, "pg_cuvs compaction: reindexing %s", cands[i]);

            SetCurrentStatementStartTimestamp();
            ret = compaction_exec_toplevel_utility(reindex_sql);

            if (ret)
                elog(LOG, "pg_cuvs compaction: reindex of %s complete",
                     cands[i]);

            pfree(cands[i]);
        }
        if (cands)
            pfree(cands);
    }

    proc_exit(0);
}
