/*
 * cuvs_pg_compat.h — PostgreSQL 16–19 server API compatibility wrappers.
 *
 * Keeps PostgreSQL 16 behavior unchanged while adapting to API removals and
 * signature changes introduced in PostgreSQL 17, 18, and 19.
 */
#ifndef CUVS_PG_COMPAT_H
#define CUVS_PG_COMPAT_H

#include "postgres.h"

#if PG_VERSION_NUM >= 170000
#include "storage/procnumber.h"
#else
#include "storage/backendid.h"
#endif

/* PG 18 removed pg_attribute_noreturn() in favor of leading pg_noreturn. */
#if PG_VERSION_NUM >= 180000
#define CUVS_PG_NORETURN_PREFIX pg_noreturn
#define CUVS_PG_NORETURN_SUFFIX
#else
#define CUVS_PG_NORETURN_PREFIX
#define CUVS_PG_NORETURN_SUFFIX pg_attribute_noreturn()
#endif

/* PG 17 replaced IsBackgroundWorker / IsAutoVacuumWorkerProcess with Am* helpers. */
#if PG_VERSION_NUM >= 170000
#define cuvs_pg_is_bgworker() AmBackgroundWorkerProcess()
#define cuvs_pg_is_autovacuum_worker() AmAutoVacuumWorkerProcess()
#else
#define cuvs_pg_is_bgworker() (IsBackgroundWorker)
#define cuvs_pg_is_autovacuum_worker() IsAutoVacuumWorkerProcess()
#endif

/* PG 17 replaced BackendId / PGPROC.backendId / PGPROC.lxid with ProcNumber / vxid. */
#if PG_VERSION_NUM >= 170000
typedef ProcNumber cuvs_pg_proc_number_t;
#define CUVS_PG_INVALID_PROC_NUMBER INVALID_PROC_NUMBER
#define cuvs_pg_proc_number(proc) ((proc)->vxid.procNumber)
#define cuvs_pg_proc_lxid(proc) ((proc)->vxid.lxid)
#else
typedef BackendId cuvs_pg_proc_number_t;
#define CUVS_PG_INVALID_PROC_NUMBER InvalidBackendId
#define cuvs_pg_proc_number(proc) ((proc)->backendId)
#define cuvs_pg_proc_lxid(proc) ((proc)->lxid)
#endif

/* PG 18 added bool is_analyze to vacuum_delay_point(). */
#if PG_VERSION_NUM >= 180000
#define cuvs_pg_vacuum_delay_point() vacuum_delay_point(false)
#else
#define cuvs_pg_vacuum_delay_point() vacuum_delay_point()
#endif

/* PG 19 added uint32 flags (SO_NONE) to table scan/fetch entry points. */
#if PG_VERSION_NUM >= 190000
#define cuvs_pg_table_index_fetch_begin(rel) table_index_fetch_begin((rel), SO_NONE)
#define cuvs_pg_table_beginscan(rel, snap, nkeys, keys) \
	table_beginscan((rel), (snap), (nkeys), (keys), SO_NONE)
#define cuvs_pg_table_beginscan_parallel(rel, pscan) \
	table_beginscan_parallel((rel), (pscan), SO_NONE)
#else
#define cuvs_pg_table_index_fetch_begin(rel) table_index_fetch_begin((rel))
#define cuvs_pg_table_beginscan(rel, snap, nkeys, keys) \
	table_beginscan((rel), (snap), (nkeys), (keys))
#define cuvs_pg_table_beginscan_parallel(rel, pscan) \
	table_beginscan_parallel((rel), (pscan))
#endif

/* PG 19 removed the Item typedef and takes const void * in PageAddItem*. */
#if PG_VERSION_NUM >= 190000
#define cuvs_pg_page_add_item(page, item, size, offno, overwrite, is_heap) \
	PageAddItem((page), (item), (size), (offno), (overwrite), (is_heap))
#else
#define cuvs_pg_page_add_item(page, item, size, offno, overwrite, is_heap) \
	PageAddItem((page), (Item) (item), (size), (offno), (overwrite), (is_heap))
#endif

/* PG 19 unified CLUSTER / VACUUM FULL progress reporting under PROGRESS_COMMAND_REPACK. */
#if PG_VERSION_NUM >= 190000
#define CUVS_PG_PROGRESS_COMMAND_CLUSTER PROGRESS_COMMAND_REPACK
#else
#define CUVS_PG_PROGRESS_COMMAND_CLUSTER PROGRESS_COMMAND_CLUSTER
#endif

/* PG 19 requires TupleDescFinalize() after populating a template TupleDesc. */
#if PG_VERSION_NUM >= 190000
#define cuvs_pg_tupledesc_finalize(desc) TupleDescFinalize(desc)
#else
#define cuvs_pg_tupledesc_finalize(desc) ((void) (desc))
#endif

/* PG 18 compares Path.disabled_nodes before cost, so setting cost=1e15 alone
 * no longer loses to a disabled SeqScan (enable_seqscan=off -> disabled_nodes=1). */
#if PG_VERSION_NUM >= 180000
#define cuvs_pg_disable_index_path(path) ((path)->path.disabled_nodes += 2)
#else
#define cuvs_pg_disable_index_path(path) ((void) (path))
#endif

#endif /* CUVS_PG_COMPAT_H */
