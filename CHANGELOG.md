# Changelog

All notable changes to pg_cuvs are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/). Version numbers and the
release procedure are described in [CONTRIBUTING.md](CONTRIBUTING.md#branches-and-releases).

This file starts after commit `2afe8b2b`, the source baseline of the 0.9.0
documentation. Earlier changes are in the git history. No tag or GitHub release
exists for 0.9.0.

## [Unreleased]

### Added

- **Daemon-side exact distance rerank for `ivfpq` indexes (`cuvs.ivfpq_exact_rerank`, default `on`)**:
  - `CREATE INDEX ... USING ivfpq` and `REINDEX` now persist a raw float32 `.vectors` sidecar plus a per-row CRC32 sidecar `.vcrc` (`4 B/row`) alongside `.ivfpq` and `.tids` (disk overhead `N × dim × 4 + N × 4` B, 0 extra GPU VRAM). Sidecar writes and `fsync` run outside the daemon's global index mutex. **Behavior change:** failing to write `.vectors` or `.vcrc` now fails the `ivfpq` build with `PERSIST_FAILED` instead of silently leaving an index without exact rerank.
  - On search, when `cuvs.ivfpq_exact_rerank` is `on` and `.vectors`/`.vcrc` pass generation, `.ivfpq` content-tag, and per-row CRC32 verification (completely outside the global index mutex), the daemon reads the `cuvs.k` candidate vectors via `pread()`, recomputes exact double-precision distances (L2, cosine, and inner product), and sorts the shortlist. In the PostgreSQL AM (`ivfpq_gettuple`), candidates whose Higham/Cauchy-Schwarz float32 error intervals overlap (or any query flagged by the daemon for IP cancellation or float32 range overflow) are lazily resolved in place using the query's actual SQL distance operator (`<->`, `<#>`, `<=>`) under the scan snapshot — guaranteeing strict SQL distance order without colliding with runtime continuation past `cuvs.k`, with 0 extra heap reads on well-separated results.
  - Added `exact_rerank_available` (`boolean`), `exact_rerank_count` (`bigint`), `exact_rerank_fallback_count` (`bigint`), and `last_rerank_fallback_reason` (`text`) columns to `pg_cuvs_index_status()` (`sql/pg_cuvs--0.9.5--0.9.6.sql` and `sql/pg_cuvs--0.9.6.sql`), plus rate-limited daemon `WARN` logs distinguishing legacy `missing_vectors` from `header_mismatch`, `body_corrupt`, and `io_error` (suppressing spurious corruption warnings when a concurrent `REINDEX` replaces the generation). Prevented `not_resident` `ivfpq` indexes with `.vectors` from being duplicated as `flat`, and ensured `DROP` and kind-switch builds remove stale `.vectors`/`.vcrc`.
  - **Legacy and corrupted `.vectors` heap rerank (`REINDEX` advised)**: Existing `ivfpq` indexes built before this release lack `.vectors`/`.vcrc`, and damaged sidecars fail CRC/header verification. While `cuvs.ivfpq_exact_rerank` is `on`, the backend reranks all `cuvs.k` candidates from the heap using the SQL distance operator under the scan snapshot (preserving MVCC visibility, HOT chains, TOAST, and RLS) and emits a once-per-backend `WARNING` advising `REINDEX INDEX` (distinguishing missing `.vectors` from corrupted `.vectors`). **Upgrade note:** queries against existing pre-upgrade `ivfpq` indexes with high-dimensional TOASTed vectors can become slower and add `shared_buffers` pressure from reading up to `cuvs.k` TOAST values per query until `REINDEX INDEX` creates `.vectors`/`.vcrc` (or set `cuvs.ivfpq_exact_rerank = off` to disable both daemon and heap rerank and restore raw approximate PQ order).
  - **Expression-index leakproof restriction under RLS or non-owner callers**: Plain column indexes, `pgvector` distance operators, and expression indexes whose functions are all `LEAKPROOF` always use SQL tie-resolution and heap rerank. If an expression index calls any non-`LEAKPROOF` function and either RLS is enabled on the table or the caller is not the table owner, the backend does not evaluate the index expression before RLS: queries with valid `.vectors`/`.vcrc` use daemon-side exact double-precision order (which can differ from `pgvector` float32 only within floating-point rounding near ~1e-5), while indexes without usable `.vectors` (or tables not using the heap access method) return approximate PQ order with a once-per-backend `WARNING` explaining the reason.
- **pgvector 1.0.x support**: HNSW export (`pg_cuvs_build_hnsw` / `pg_cuvs_import_cagra`), source-less HNSW conversion (`CREATE INDEX ... USING pg_cuvs_hnsw`), and IVFFlat export (`pg_cuvs_build_ivfflat`) now accept pgvector `1.0.x` alongside `0.5.x–0.8.x` (HNSW) and `0.7.x–0.8.x` (IVFFlat) after verifying that pgvector 1.0.0 retains the `HNSW_VERSION=1` and `IVFFLAT_VERSION=1` on-disk page, tuple, and vector layouts unchanged.
- **CI coverage for pgvector 0.8.x and 1.0.x**: Tier-1 CPU-shim `installcheck` and `page-format` CI jobs now test both `postgresql-16-pgvector=0.8.*` and `postgresql-16-pgvector=1.0.*`.

### Changed

- **Bounded wait and distinct error reporting for page-format `pg_cuvs_load()` / `pg_cuvs_pin()` during recovery, GPU builds, and table lock contention**:
  - When another page recovery, GPU build, or table `ShareUpdateExclusiveLock` (such as background spooling, `VACUUM`, or a concurrent load) is active while GPU capacity is otherwise sufficient, foreground `pg_cuvs_load()` and `pg_cuvs_pin()` now wait in bounded, interruptible steps instead of failing immediately with `55000` or reporting false OOM.
  - The daemon waits up to 15 s per RPC without holding the per-index storage gate, host overlay budget, or corpus mapping, and the backend retries up to 4 attempts (100 ms backoff) under a 60 s foreground retry budget (~60.3 s for GPU busy alone; heap-lock waits use PostgreSQL's lock manager with the index `AccessShareLock` released during waits, share the 60 s budget, and honor lower `lock_timeout`; worst case up to ~75 s when a near-60 s heap-lock wait precedes one 15 s daemon RPC). Transient head changes while waiting (folds, `REINDEX`) restart up to 3 times within the same budget, and `statement_timeout` / `pg_cancel_backend()` cancel promptly with `57014`.
  - Distinguishes error classes in SQLSTATE, daemon logs (`[page_recovery_wait]` / `[page_recovery_defer] reason=`), and non-resident `pg_stat_gpu_search` rows: transient GPU or table-lock busy timeout returns **`55P03`** (`lock_not_available`, `last_status = 'page_recovery_busy'`), genuine VRAM/slot exhaustion fails fast with **`53200`** (`out_of_memory`, `last_status = 'oom_fallback'`), and daemon unavailability returns **`08006`** (`connection_failure`). The `55P03` message and DETAIL name the lock that was not obtained (table or index). An exhausted page-overlay host budget returns `53200` with a host-budget message instead of `55000`. Waits go through PostgreSQL's lock manager, so a deadlock with a transaction that already holds the index lock is reported as `40P01` within `deadlock_timeout`.

- Known limit: without `pg_cuvs` in `shared_preload_libraries`, a new session's first `TRUNCATE` cannot save the old policy page of a sharded CAGRA or IVF-PQ index when the same transaction gave the heap a new relfilenode (`ALTER TABLE ... SET TABLESPACE`, `TRUNCATE`, `ROLLBACK`). A write-locked sharded index can then accept writes (unsafe direction), and an IVF-PQ refill can end in `0A000` (safe direction). Searches stay exact. Preload the library to avoid it. See [refill limits](docs/reference.md#1-index-access-methods).

- Sharded CAGRA now refuses new index entries with `0A000` even when a build record is missing, inconsistent or rejected by the daemon. An empty sharded build is also read-only. Only `TRUNCATE` enables a heap refill. Single-GPU CAGRA keeps its existing write behavior. See the [downgrade precautions](docs/reference.md#1-index-access-methods) for the new index pages.

- After `TRUNCATE`, IVF-PQ now accepts `INSERT`, `COPY` and non-HOT `UPDATE`, matching sharded CAGRA. Distance queries rank visible heap rows exactly on CPU until `REINDEX`. A current build still rejects new index entries with `0A000`. Creating an empty IVF-PQ index does not enable writes.

- **Exact ordering when a distance query is planned to read all rows**:
  - When PostgreSQL plans to read all rows (`root->tuple_fraction <= 0`), it excludes `cagra` (page-format, legacy, or sharded), `flat`, `ivfpq`, and `CuvsFilteredScan`, even with `enable_seqscan = off`. PostgreSQL ranks the visible rows before returning the first row. `WITH TIES` also uses exact ordering to determine the tie boundary. An outer `LIMIT` above a materialized CTE can still require a full sort inside it.
  - When only the executor discovers it needs more than the initial `cuvs.k` shortlist, index scans continue over the remaining visible rows, including unindexed NULL vectors, without returning emitted rows again. This covers generic `LIMIT NULL`, a hashed `NOT IN` subplan that drains an index scan, `MOVE ALL` or `FETCH ALL` on a fast-start cursor, reuse of a cached bounded plan, and `LIMIT > cuvs.k`. The emitted prefix is retained. Rows in the continuation are ranked exactly among themselves, so a closer row can appear after a farther row at the shortlist boundary.
  - Ordinary positive `LIMIT <= cuvs.k` queries retain their existing plans. When snapshot visibility removes shortlist candidates and fewer visible rows remain than the query asks for, the scan now continues exactly over the remaining visible rows instead of returning a short result; this applies to page-format CAGRA too, which previously returned fewer rows than `LIMIT`. `CuvsFilteredScan` remains eligible for supported bounded top-k shapes and can use its collected filtered rows if `cuvs.k` is lowered after planning. Neither plan-time exclusion nor continuing after the shortlist increments `pg_stat_gpu_fallback`.
- Updated the `ivfpq` write-rejection `HINT` (`SQLSTATE 0A000`) to instruct building a replacement `pgvector` IVFFlat index with `pg_cuvs_build_ivfflat(...)` and then running `DROP INDEX` on the existing `ivfpq` index (alongside replacing it with a single-GPU CAGRA index), pointing to `docs/reference.md` for signature and prerequisites.
- **Pre-write concurrent source reconciliation for `CREATE INDEX CONCURRENTLY ... WITH (source = ...)`**: concurrent CAGRA-to-HNSW builds now reconcile exported heap TIDs, partial-index predicates, and vectors against the build snapshot in memory before writing PostgreSQL HNSW pages across all three conversion paths (`EXPORT_HNSW_UPPER`, `EXPORT_ADJACENCY`, and `hnswlib`/`hnswlib_file`). Dead nodes are excluded before page emission, dead neighbor references are repaired with live 2-hop neighbors, dead entrypoints are replaced, and a top-down pass across levels `max_level..1` preserves upper-layer reachability from the entrypoint when temp space (upper-node lists/offsets, BFS scratch, and patch array) fits within `maintenance_work_mem`; otherwise the top-down reachability pass is skipped or stops early (so disconnected upper-layer components may remain unreachable via upper-layer edges alone), while dead nodes are still excluded, no dead neighbor references remain, dead entrypoints are still replaced, and every upper-level node with peers retains at least one live outgoing link — avoiding post-write dead placeholders and `validate_index()` `RepairGraphElement()` churn.
- **In-memory `HnswLocationTable` within `maintenance_work_mem`**: the shared disk-stream HNSW importer (`hnsw_import_build_result()`, used by both CAGRA source conversion and direct heap `pg_cuvs_hnsw` builds) now keeps the node-location table in memory when the combined working set (location table, concurrent dead-node repair tables, and connectivity workspace) fits within `maintenance_work_mem`, spilling to `BufFile` when over budget or on allocation failure and eliminating random `BufFile` seeks during page writes.

- **pgvector 1.0 default search behavior**: on pgvector 1.0.x, `pg_cuvs_hnsw` delegated user scans (`LEGACY`, `OFF`, or `CERTIFIED` with `ledger_keys = 0`) inherit pgvector's new default `hnsw.iterative_scan = strict_order`, and `pg_cuvs_build_ivfflat` indexes (native `ivfflat` AM, no `pg_cuvs` scan hook) inherit `ivfflat.probes = -1` (`round(sqrt(lists))`, e.g., 32 lists for `lists = 1000`, which scans more lists and generally shifts recall and latency depending on the workload when `ivfflat.probes` is unset). Users needing 0.8.x defaults can set `hnsw.iterative_scan = off` and `ivfflat.probes = 1` via `SET` or `ALTER DATABASE ... SET`. Only `pg_cuvs`'s internal cover merge and insert verification pin `hnsw.iterative_scan = off`; as a documented limitation, low-selectivity filtered `LIMIT` queries on a `pg_cuvs_hnsw` index with a non-empty cover ledger (`ledger_keys >= 1`) can under-fill compared to native pgvector 1.0 until `ledger_keys = 0` is confirmed via `pg_cuvs_hnsw_cover_status()` — a successful `pg_cuvs_cover_recertify()` still retains keys for live rows unreachable from the entry point or inserted during the walk (see `docs/reference.md` and `docs/playbooks/release-upgrade.md` §8).

### Fixed

- **Page-format CAGRA `pg_cuvs_batch_search` above 1024 queries and fallback observability**:
  - Removed the hardcoded `nq > 1024` rejection in `page_search_sql()` that silently rerouted page-format CAGRA `pg_cuvs_batch_search` calls with more than 1024 queries (permitted by `cuvs.max_batch_queries` up to 4096) to single-threaded CPU exact heap search (`cuvs_cagra_sql_exact()`).
  - Kept the 1024-query per-RPC wire cap (`CUVS_PAGE_SEARCH_MAX_QUERIES`) on page-search IPC opcodes to bound inline UDS reply memory, backend/daemon allocations, and daemon mutex hold duration while preserving IPC protocol v6 compatibility; `page_search_sql()` now splits larger batches up to `cuvs.max_batch_queries` into balanced GPU IPC chunks of at most 1024 queries each (`513 + 512` for 1025, `1000 + 1000` for 2000, `4 × 1024` for 4096), preserving global `query_idx` (`0..Q-1`) and per-query distance ordering.
  - Preserved exact CPU heap search for correctness conditions (`SERIALIZABLE` isolation, non-heap table AM, active RLS, incompatible snapshot/catalog visibility, unfolded pending rows, shortlists with fewer than `k` visible rows) and made every page-format SQL fallback in `pg_cuvs_batch_search` and `cuvs_filtered_knn` observable in `pg_stat_gpu_fallback` (`page_serializable`, `page_non_heap_am`, `page_rls`, `page_snapshot`, `page_pending_rows`, `page_no_bf_vectors`, `page_short_fill`, `page_gpu_error`, `page_sql_exact`, alongside reused `disabled`, `no_artifact`, `daemon_down`, `page_not_loaded`, and `graph_degree`). If any chunk fails in a multi-chunk batch, earlier chunk results are discarded and the full batch falls back to exact CPU heap search with one recorded fallback entry.
  - **Observability change (`pg_stat_gpu_search`)**: `handle_page_search()` now replies with `CUVS_STATUS_GRAPH_DEGREE` instead of `CUVS_STATUS_OOM_FALLBACK` when a page-format graph exceeds the GPU search kernel width, changing `pg_stat_gpu_search.last_status` from `oom_fallback` to `graph_degree` and `last_error` from `page search failed on the GPU` to `page graph_degree above GPU search width`.
  - **Shared-memory fallback table capacity and reclamation (`pg_stat_gpu_fallback`)**: Replaced the fixed 128-slot spinlock-scanned shared-memory array with a 1024-slot LWLock-protected hash + LRU table (~45 KiB shared memory) for O(1) fallback recording and concurrent shared-lock snapshot reads. Slots are reclaimed on committed `DROP INDEX`, `DROP TABLE`, `DROP SCHEMA`, `DROP INDEX CONCURRENTLY`, and `DROP DATABASE` (rolled-back drops preserve their slots); because `REINDEX CONCURRENTLY` creates a new index OID and drops the old one on completion, its fallback counter now resets to 0 (non-concurrent `REINDEX` and `TRUNCATE` preserve the OID and counter). When more than 1024 distinct `(db_oid, index_oid)` entries are active cluster-wide, the least-recently-updated entry is evicted instead of silently dropping new fallback records, and `pg_cuvs_gpu_fallback_table_stats()` exposes cluster-wide `used_slots`, `max_slots`, and cumulative `eviction_count` to superusers / `pg_monitor` / `pg_read_all_stats`.
- **Cover merge and insert verification isolation on pgvector 1.0.x**: `pg_cuvs_hnsw`'s internal cover merge drain (`cover_build_merge`) and insert reachability verification (`cuvs_cover_insert_searchable`) now temporarily pin `hnsw.iterative_scan = off` via a nested GUC frame (`GUC_ACTION_SAVE` + `AtEOXact_GUC`), restoring the caller's session GUC unconditionally. This prevents pgvector 1.0's default `strict_order` from expanding cover merge drains up to `hnsw.max_scan_tuples` (20,000) or expanding verification searches past `hnsw.ef_search`.
- Background reclaim (and make-room or manual unload) no longer blocks searches on other indexes while it saves a dirty victim. The save previously took the daemon's global mutex exclusively whenever any search was active, stalling unrelated searches for up to about two seconds; it now runs without that lock when every active command is an independent read of a different index. Searches on the victim itself, and any write or exclusive command, still keep the lock.
- **Rollback recovery for `SAVEPOINT` `REINDEX` + `ROLLBACK TO` and deferred-recovery retries (`legacy` CAGRA, `flat`, `ivfpq`)**:
  - Tracked `SubTransactionId` and `GetCurrentFullTransactionId()` in `CuvsPendingLegacyReindex`, wired `SUBXACT_EVENT_ABORT_SUB` / `SUBXACT_EVENT_COMMIT_SUB`, and recognized aborted subtransactions in `cuvs_legacy_xid_status()` (`TransactionIdDidAbort`) while the outer transaction is still open. Standalone and sequential `SAVEPOINT` `REINDEX` + `ROLLBACK TO` now recover the prior GPU generation instead of leaving the index stuck in heap fallback: `flat` and `ivfpq` restore the prior GPU generation and PG-owned sidecars immediately in the subtransaction abort callback at `ROLLBACK TO` (with separate PostgreSQL and daemon OS users, PostgreSQL restores its sidecars at abort and the daemon completes recovery on next access), whereas legacy CAGRA restores the prior generation on first subsequent use (before that first use completes recovery, `pg_cuvs_build_identity_status()` reports `current = f` and queries answer via the exact heap path). Only a nested or second active `REINDEX` of the same index in one transaction remains refused with `0A000`.
  - Fixed remaining deferred-recovery retry gaps: expression legacy CAGRA indexes (`indkey == 0`) now replay cleanly in `cuvs_test_replay_heap()` (including live `EXTEND` and `pending.delta` rows via `FormIndexDatum` under `SECURITY_RESTRICTED_OPERATION`), `REINDEX` inside a `SAVEPOINT` settles a prior deferred recovery intent before preparing, and `cuvs_aminsert()` on legacy CAGRA no longer raises `55000` on `TRUNCATE` + `INSERT` while deferred recovery is pending (and settles split-UID deferred sharded rollbacks before applying the standard write lock).
- A concurrent HNSW build with a CAGRA `source` now writes the target under
  PostgreSQL's concurrent-build lock (`RowExclusiveLock`) and reconciles the
  imported heap TIDs and vectors against the build snapshot so PostgreSQL can
  validate missing entries before making the target usable.
- Connected `flat` and `ivfpq` builds to the shared transactional legacy `REINDEX` recovery path (`cuvs_prepare_legacy_build` / `CUVS_OP_LEGACY_REINDEX`) so top-level rollbacks of `REINDEX` and crash-interrupted rebuilds on the same heap automatically restore the prior GPU generation and its PG-owned `.delta`/`.tombstone` sidecars instead of falling back to heap scans until the next committed `REINDEX` (matching legacy CAGRA's duplicate-`REINDEX`, savepoint, and `PREPARE TRANSACTION` contract). With separate PostgreSQL and daemon OS users, the next access can complete recovery and remove the journal.
- Serialized recovery of PostgreSQL-owned `.delta`/`.tombstone` sidecars after a rolled-back legacy, `flat` or `ivfpq` `REINDEX` (restore lock and manifest), so two sessions recovering at once can no longer delete a restored `.delta`. Also fixed recovery wedges: a crashed and rolled-back heap rewrite (`TRUNCATE` + `REINDEX`, `CLUSTER`) no longer leaves the index permanently unusable, the `delete_drift`/`no_artifact` planner gates no longer block automatic recovery, `VACUUM` after a `TRUNCATE` committed while the daemon was stopped no longer fails with `55000`, a damaged manifest no longer blocks `REINDEX INDEX`, and `DROP INDEX` or `pg_cuvs_gc_orphans(true)` while the daemon is stopped no longer leaks recovery journals.
- Unlinked obsolete `.tombstone` sidecars on non-empty `ivfpq` rebuilds (`ivfpq_ambuild`), preventing stale tombstones from blocking GPU scans after committed `REINDEX`.
- **`CuvsFilteredScan` `SIGSEGV` on legacy CAGRA (`CUVS_PAGE_FORMAT=0`) when `ps_ProjInfo` is `NULL`**: `cuvs_cs_exec` now returns the populated virtual scan slot directly whenever `ps_ProjInfo == NULL` on both page-format and legacy CAGRA indexes (matching `cuvs_tbf_exec` and `cuvs_more_exec`), preventing a backend crash when PostgreSQL places a `Result` node above `CuvsFilteredScan`.
- **`pg_cuvs_build_ivfflat` cosine opclass vector normalization, zero-norm exclusion, update audit, fail-closed planner exclusion, and background recovery (`src/ivfflat_export.c`, `src/ivfflat_cosine_audit.c`, `src/ivfflat_cosine_worker.c`)**: `vector_cosine_ops` and `halfvec_cosine_ops` exports now store L2-normalized vectors in `ivfflat` entry tuples (dividing by `double` norm to match `pgvector` and avoid subnormal overflow), skip zero-norm rows, and free the detoasted copy before allocating the normalized datum so build memory stays bounded to at most two copies per row (`st->vecs` plus one datum). **Pre-fix cosine audit and automatic recovery (requires `shared_preload_libraries = 'pg_cuvs'`):** `ALTER EXTENSION pg_cuvs UPDATE` runs a complete sequential `BAS_BULKREAD` entry-page audit of all existing cosine IVFFlat indexes in the update transaction (no sampling; early exit on first violation; unrecognized metapage formats fail closed as `unknown`; skips other sessions' temporary indexes; large cosine indexes extend update duration) and persists results in `pg_cuvs_ivfflat_cosine_state` (registered with `pg_extension_config_dump`; emits a `WARNING` listing contaminated indexes if `pg_cuvs` is not preloaded; cleans up state rows on `DROP INDEX`). An index is treated as clean only when its current `relfilenode` is audited clean or directly observed being built by `CREATE INDEX [CONCURRENTLY]`, `REINDEX [CONCURRENTLY]` (recorded at Tx 1 commit with zero exclusion during `WaitForLockers` and zero pre-hook locks on unrelated indexes), `VACUUM FULL`, `CLUSTER`, PostgreSQL 19+ `REPACK [CONCURRENTLY]`, `TRUNCATE [CASCADE]`, table-rewriting `ALTER TABLE`, or fixed `pg_cuvs_build_ivfflat()` (post-DDL recording errors are isolated in a subtransaction so user DDL never fails). Remaining paths that leave an index `unknown` or inherit `contaminated` (such as `ALTER INDEX ... SET TABLESPACE`, DDL run without `pg_cuvs` loaded, lost state rows, unrecognized metapage format, or long-lived pre-fix `.so` backends) are excluded for exact sequential scans (zero index page reads in the planner; LWLock-protected O(1) 1024-slot shmem hash table, 2048-slot O(1) local hash cache, and subtransaction error isolation; old-SQL/new-`.so` excludes all cosine IVFFlat indexes with a `WARNING`) and queued for a background worker capped by `cuvs.ivfflat_cosine_max_workers` (`PGC_SIGHUP`, default `2`, range `1..8`): `unknown` indexes are audited in snapshot-free 1024-page batches (never holding a long snapshot against `VACUUM`, returning clean ones to index scans or rebuilding contaminated ones; unrecognized metapages fail closed), and `contaminated` indexes are rebuilt via OID-pinned `REINDEX INDEX CONCURRENTLY` with bounded lock acquisition, liveness/lease monitoring, exact cleanup of only its own failed `_ccnew` leftovers, automatic worker exit on `DROP DATABASE` / `CREATE DATABASE ... TEMPLATE`, 3-attempt exponential backoff, automatic 1-hour post-exhaustion retry, and manual retry without restart (`skipped` if dropped/replaced; excluded without rebuild on hot standbys and temporary indexes). Added `PGC_SUSET` `cuvs.ivfflat_cosine_auto_recover` GUC (default `on`), `PGC_SIGHUP` `cuvs.ivfflat_cosine_max_workers` GUC (default `2`), read-only `pg_cuvs_audit_ivfflat_cosine(target regclass DEFAULT NULL)`, observability `pg_cuvs_ivfflat_cosine_recovery_status()` (also surfaces non-clean/unknown indexes in the current database for pooled connections and unpreloaded servers), manual synchronous `pg_cuvs_recover_ivfflat_cosine(target regclass DEFAULT NULL)`, and manual background retry `pg_cuvs_retry_ivfflat_cosine_recovery(target regclass DEFAULT NULL)`. Non-cosine (`l2`, `ip`, `hamming`) exported indexes are unaffected.

### Documentation

- Added an index MVCC, write support, and constraints matrix to `README.md` covering CAGRA (page format and legacy, including actual format selection rules), sharded CAGRA, `mg` (replicated, not in `main`), `ivfpq`, `flat`, `pg_cuvs_hnsw`, and exported IVFFlat (`pg_cuvs_build_ivfflat`), with verified `0A000`/`25006`/`40001`/`55000` and build-time SQLSTATEs, runtime `HINT`s, `SAVEPOINT`/2PC semantics, and migration paths.
- Documented `pg_cuvs_build_ivfflat(...)` signature, opclasses, prerequisites, SQLSTATEs, WAL semantics, and the create-then-`DROP INDEX` migration order in `docs/reference.md` (§ 1 and § 5), and qualified sharded write-lock / page-format shard-count notes in § 3.

## [0.9.5] - 2026-12-08

Shared-GPU maintenance continuity, transactional legacy REINDEX recovery with immutable shard generations, opt-in fold prefix headroom, separate page checkpoint worker threads, and GPU-trained IVF-Flat export.

### Upgrade notes

- Standard patch upgrade from `0.9.4`: install the updated library and daemon, restart `pg_cuvs_server` and PostgreSQL, and run `ALTER EXTENSION pg_cuvs UPDATE TO '0.9.5';`. No `REINDEX` is required for existing legacy, sharded, or page-format indexes.
- `sql/pg_cuvs--0.9.4--0.9.5.sql` adds `pg_cuvs_build_ivfflat`. No existing SQL objects, GUCs, or defaults are removed or renamed.
- Existing fixed-name sharded legacy CAGRA indexes (`<db>_<idx>.shards`) remain readable in place; subsequent `REINDEX` operations publish immutable per-`relfilenode` generations under `<db>_<idx>.generations/g<relfilenode>`.
- `CUVS_PAGE_FOLD_HEADROOM_PERCENT` defaults to `0` (unchanged default behavior). Write-heavy page-format workloads can opt in to `CUVS_PAGE_FOLD_HEADROOM_PERCENT=10` in the daemon environment and `REINDEX` existing graphs.

### Added

- **GPU-trained IVF-Flat export (`pg_cuvs_build_ivfflat`)**: builds standard `pgvector` `ivfflat` indexes using GPU IVF-Flat training for `vector`, `halfvec`, and `bit` columns/expressions on verified pgvector 0.7/0.8 formats (#381).
- **Opt-in fold prefix headroom (`CUVS_PAGE_FOLD_HEADROOM_PERCENT`, default `0`)**: setting `CUVS_PAGE_FOLD_HEADROOM_PERCENT=10` reserves extra row capacity at `CREATE INDEX` / `REINDEX` (e.g., 307,200,000 B / ~293 MiB for 1M × 768 FP32) so append-only page folds reuse the prefix without growing the RMM pool. Logs capacity and usage under `[fold_prefix]`.
- **Immutable shard generations for sharded legacy CAGRA `REINDEX`**: preserves the active fixed-name sharded index during `REINDEX` and publishes each replacement into `<db>_<idx>.generations/g<relfilenode>` with strict `fsync` ordering, mixed-version fail-closed manifest checks, `SAVEPOINT` / `PREPARE TRANSACTION` / `cuvs.shard_count=0` auto-sharding safety, and `DROP INDEX` / GC cleanup (`docs/shard-generation-lifecycle.md`).
- **Daemon flag `--legacy-reader-priority high|normal` (default `high`)**: selects CUDA stream priority for resident legacy CAGRA graph replay and its public BF prefix.

### Changed

- **Shared-GPU maintenance continuity**:
  - Resident page-format and eligible legacy CAGRA searches continue serving during unrelated HNSW file builds, dirty legacy eviction saves, background reclaim victim sets, logical-budget multi-victim evictions, and shutdown dirty saves.
  - Cold legacy CAGRA `SELECT`s during unrelated HNSW builds can fall back to exact sequential scan + sort (`hnsw_cold_exact`) instead of blocking behind the HNSW owner.
  - Legacy CAGRA scans refill shortlists after snapshot or filter candidate loss (including partial/expression indexes, RLS, views, and generic prepared `LIMIT` plans) and expose per-scan source diagnostics in `cuvs.debug`.
- **Transactional legacy CAGRA `REINDEX` rollback recovery (same-UID and split-UID)**: preserves and automatically restores prior legacy single-graph and sharded CAGRA artifacts on `ROLLBACK` or crash, including deployments where PostgreSQL and `pg_cuvs_server` run under different OS UIDs.
- **Separate page checkpoint worker thread (`page_checkpoint_thread`)**: decouples periodic `[page_checkpoint]` serialization/fsync from `page_fold_thread` so background folding continues without stalling during checkpoints, while preserving per-index `scope->gate` serialization with `DROP`/`REINDEX`/recovery, `saved_head` lineage advancement, `fold_pins` lifetime, and `graceful_shutdown` join ordering.
  - Measured on NVIDIA A100 80GB PCIe (PostgreSQL 16.16, Wiki 1M × 768, 889 QPS open-loop reader + ~1,005 TPS writer, `CUVS_PAGE_FOLD_HEADROOM_PERCENT=10` + `REINDEX`): `[page_checkpoint]` fold stall dropped from `10,243 ms` to `72.6 ms`, eliminating reader queue saturation (`p99 = 230.01 ms`, `saturated = False`, `errors = 0`, 128-QID active recall `0.9867` = `1,263/1,280`, 0 RMM OOM).
- **Partial page recovery search resumption**: searches recheck a partially recovered page-format CAGRA graph against their PostgreSQL snapshot and fall back to exact search when the snapshot cannot use it (#382).

### Known limitations

- **Page-format search gap during concurrent HNSW build (~515 ms)**: in A100 80GB PCIe acceptance (Wiki 1M × 768, 2 resident page-format tenants + concurrent 1M HNSW build, 6 pairs), resident page searches remained 100% exact but observed max completion gaps of `514.13–516.66 ms` (attributed to default CUDA stream synchronization and per-query `map_page_shm` `mmap` contention; a fix is planned for a future release).
- **Page-format 1M hot reload latency (~2.97 s)**: in A100 80GB PCIe acceptance (Wiki 1M × 768, 5 pairs), hot `pg_cuvs_load` median was `2.9691 s` for page-format (comparable to `0.9.4` baseline `2.9537 s`, above the `2.100 s` target; legacy 1M hot reload passed at `1.9837 s`).
- **Fold RMM pool fragmentation at default `CUVS_PAGE_FOLD_HEADROOM_PERCENT=0`**: under sustained writes (~1,005 TPS) with long-lived snapshots holding older graph generations, the default `0%` setting can hit `CAGRA fold cannot grow the RMM pool backing` (`std::bad_alloc: out_of_memory`) and trigger `statement_timeout` (`57014`). Use `CUVS_PAGE_FOLD_HEADROOM_PERCENT=10` for write-heavy workloads.
- **Prefix headroom applies only to `CREATE INDEX` / `REINDEX` graphs**: after a daemon restart, eviction reload, or compaction rebuild, a page-format index loads into ordinary storage without prefix headroom (behaving like `0%`) until the next `REINDEX`.
- **Transient `pg_cuvs_load` failure during post-restart recovery**: an explicit `pg_cuvs_load` issued immediately after a daemon restart while background page recovery is still in flight can fail transiently until recovery completes (a fix is planned for a future release).
- **GPU CI workflow not run**: the `gpu.yml` workflow was not run on this release. GPU behavior was checked in separate acceptance runs on NVIDIA A100 80GB PCIe, whose numbers are given above with their conditions.

## [0.9.4] - 2026-12-03

CAGRA defaults to PostgreSQL page storage, with exact recovery for incomplete legacy searches.

### Upgrade notes

- Existing legacy CAGRA indexes, including sharded indexes, retain their storage
  format and remain readable. New single-GPU CAGRA indexes use PostgreSQL page
  storage by default. Creating a new sharded CAGRA index requires a legacy-only
  build (`CUVS_PAGE_FORMAT=0`); that build cannot open page-format indexes.
- A binary downgrade alone does not make page-format indexes readable by a
  legacy-only build. Keep a page-capable build available for recovery and plan
  the downgrade before creating page-format indexes.

### Changed

- New single-GPU CAGRA indexes use page storage and PostgreSQL WAL by default.
  Native builds use the fold headers for the installed cuVS SDK and enable
  resident search and background supply at startup. Existing legacy indexes
  keep their format until rebuilt. A legacy-only build (`CUVS_PAGE_FORMAT=0`)
  still supports legacy sharded builds and refuses to open a page-format index.
  `PGCUVS_BETA3A_GPU_FOLD=0` keeps page storage with native folding disabled.
  `pg_stat_gpu_search.cagra_batch_count` tracks legacy batches. Page-format
  resident batch dispatches appear as `[page_resident_batch]` in the daemon log.

- A sharded CAGRA index is read-only until pg_cuvs supports MVCC for it. INSERT, COPY
  and an UPDATE that adds an index entry (any non-HOT update) stop with SQLSTATE 0A000,
  `pg_cuvs: sharded index "..." does not accept new rows`. The HINT gives
  `SET cuvs.shard_count = 1; REINDEX INDEX ...` to rebuild the index as a single-GPU index.
  Before, the row went to the index's `.delta` sidecar only: outside the WAL and the
  visibility rules of the single-GPU path, and marked stale once `cuvs.max_delta_rows`
  was reached. A HOT update, a row with a NULL vector, DELETE, VACUUM and searches are
  unchanged.
- IVF-PQ indexes reject INSERT, COPY, and updates that add an index entry
  with SQLSTATE `0A000`. Previously a newly inserted row could be visible
  in the heap and missing from IVF-PQ search results. Load rows before
  creating an IVF-PQ index, or replace it with a single-GPU CAGRA index to
  keep writing.

- The daemon admits a CAGRA build on bounds measured per kNN graph algorithm instead
  of `final + ceil(final × ρ / 1000)` alone (ADR-091). That term asked about 10.6
  times the final size of a large build, and it under-reserved small explicit
  `ivf_pq` builds: a 100k x 128 build used 2.75 GB of scratch against 0.74 GB
  reserved. Now `ivf_pq` takes `min(cap, max(that term, final + 1 GiB + n × 64 KiB))`
  with `cap = final + ceil(final × 200 / 1000) + 12 GiB` (new daemon flags
  `--rmm-scratch-cap-permille` and `--rmm-scratch-cap-mb`), `nn_descent` takes the
  smaller of that term and `final + ceil(n × (2 × ld + 512) × 1.35) + 1 GiB`, and
  `auto` the smaller of that term and the larger cap. Small `auto` and `nn_descent`
  builds keep the value they had; small explicit `ivf_pq` builds now reserve more.
  Measured conditions: the RMM pool peak of 53 single builds on one A100 80GB PCIe with
  stock cuVS 26.04.00 under `--cagra-build-overflow managed` (10k to 15M rows; 128,
  384, 768 and 1536 dimensions; `graph_degree` 32 to 128; `intermediate_graph_degree`
  32 to 1024) and 7 per-shard peaks from an 8x A100 80GB PCIe host under `error`.
  Every measured peak is at most 86.8% of the new value; under the old value 11 of
  the 60 peaks were above it. `test/unit/admission_measured_peaks.inc` holds the
  points and a unit test checks them. Other GPUs and SDK versions were not measured.
- A sharded CAGRA build no longer writes the `.vectors` copy of the whole corpus.
  Each `.sNNN.cagra` shard file already holds its rows (`cagra::serialize` with the
  dataset), and `cuvs.search_mode = 'brute_force'` on a sharded index now builds each
  shard's brute-force index from the rows of its own file (`cuvs_cagra_file_rows`
  checks the file's header bytes against the cuVS layout first). The copy was the
  size of the corpus on disk and an estimated 150 s of a 590 s 30M x 768 build with 8
  shards on an 8x A100 host (2026-12-01). A sharded index built before keeps its
  `.vectors` and is served from it; REINDEX removes it. A shard file the daemon
  cannot read rows from leaves brute force unavailable (`NO_VECTORS`), as a missing
  `.vectors` did.
- The default RMM pool quota (`--rmm-pool-max-percent`) is 90% of each GPU's memory
  instead of 50%, the same as the default logical budget (ADR-091). With both changes,
  an A100 80GB admits a `graph_degree` 64 CAGRA build of up to about 13.4M rows at
  768 dimensions by default (calculated; under `managed`, AR7 may refuse earlier on a
  host with little free RAM). A 10M x 768 build, refused before with SQLSTATE 54000
  (AR0), now builds. An installed `pg-cuvs-server` unit written by an earlier
  `infra/brev/bootstrap.sh` passes `--rmm-pool-max-percent 50` and keeps the old quota
  until the unit is rewritten.
- A CAGRA `auto` build whose NN-descent footprint (final size, NN-descent scratch and
  the sort workspace) would not fit the largest admission limit of any usable GPU is
  built with IVF-PQ instead, using the parameters cuVS itself falls back to. The
  admission log shows `algo=auto>ivf_pq`. cuVS picks NN-descent for `auto` as soon as
  its first buffers allocate: on one A100 80GB a 10M x 768 `auto` build filled the GPU
  and was still running after 25 minutes, where IVF-PQ built the same rows in 73 s.
  Explicit `build_algo = nn_descent` is not changed.
- `cuvs.rmm_pool_status` reports `scratch_cap_permille` and `scratch_cap_mb`, and its
  `version` is 4.
- A path that a sharded CAGRA index does not support now says so. A filtered search
  (`cuvs_filtered_knn` with a TID list, the filtered custom scan) and a `pg_cuvs_hnsw`
  index with a sharded `source` stop with SQLSTATE 0A000, a message that names the path
  and the index, and a HINT that rebuilds the index with `cuvs.shard_count = 1`; before,
  they ended as XX000 "search failed (status 1)" and an XX000 export failure.
  `pg_cuvs_compact` and VACUUM's compaction, which skip a sharded index, raise a NOTICE
  with `REINDEX` as the HINT, and `cuvs.search_more` raises a NOTICE once per backend and
  reports `Extra Reason: sharded` instead of `dirty_source`. The page-format refusal of
  `cuvs.shard_count > 1` gains a DETAIL and a HINT.
- A sharded CAGRA build runs its shards in parallel, one thread per GPU, instead of one
  after another on one thread. Shards are built in rounds of at most one per GPU: each
  round's shards are admitted in shard order as before, then built, serialized, fsynced
  and checksummed at the same time. With more shards than GPUs a GPU starts its next
  shard after the round ends. On an 8x A100 host a 30M x 768 index with 8 shards spent
  331 s building shards sequentially and 90 s building them in parallel (one run
  per build on 2026-12-02). A shard that fails to build now lets the other shards of its round finish
  before the index fails, and a shard refused admission ends the build before its
  round's shards are built; either way no shard file is kept, as before.
- Unsupported paths on an `ivfpq` index now report clear SQLSTATEs and guidance matching the
  sharded CAGRA convention: `cuvs_filtered_knn` and `pg_cuvs_hnsw` (`source` / `pg_cuvs_build_hnsw`)
  stop with SQLSTATE `0A000`, DETAIL and HINT; `pg_cuvs_compact` and VACUUM's compaction raise a
  NOTICE once per call or VACUUM with a `REINDEX` HINT; `cuvs.search_more` raises a NOTICE once
  per backend and reports `Extra Reason: ivfpq`; and IVF-PQ reload failures during search now
  distinguish VRAM exhaustion (`53200` with admission details), missing/unloaded artifacts (`55000`
  with `REINDEX` HINT), and daemon unavailability (`08006`) instead of reporting `XX000` `NOT_FOUND`.
  Also fixed a planner reloption aliasing bug where `cuvsamcostestimate` read `CuvsIvfPqOptions.n_lists`
  as `CuvsCagraOptions.graph_degree` and blocked GPU scans whenever `n_lists > 224`.

### Fixed

- Legacy CAGRA search falls back to exact search when the ANN path returns
  fewer usable candidates than the index can supply. Normal padding for small
  indexes does not trigger this fallback. Other queries in a batch retain
  their GPU results, and sharded diagnostics are bounded.

- A GPU search that failed for a reason other than GPU memory was reported as SQLSTATE 53200
  "GPU VRAM exhausted" with the hint to REINDEX or lower `cuvs.k`, which does not help: the daemon
  replied `OOM_FALLBACK` to every failed CAGRA, brute-force or shard search. On an 8x A100 host a
  4-shard index failed every search with a CUDA kernel launch error (`search_multi_cta.cuh:241`,
  invalid argument) while its build had used 44.5 GiB of a 75.3 GiB limit. The daemon now returns
  `GPU_SEARCH_FAILED` for such a failure, and the backend raises SQLSTATE 38000 with the failed search
  and its reason in DETAIL. An out-of-memory search failure is still 53200; the breaker treats both
  alike. Covered by `make installcheck-search-fail` (CPU shim, `CUVS_SHIM_SEARCH_FAIL`).
- `pg_cuvs_batch_search` and `cuvs_filtered_knn` now apply row-level security to the rows they return. A caller subject to a policy receives only rows visible to that caller, with exact ranking used when the GPU candidate list cannot prove the result; calls that must read the table do not evaluate index expressions or predicates as the table owner. The experimental filtered and transient brute-force CustomScans are not offered when row-level security applies. The exact-pass chunk size is controlled by `cuvs.rls_exact_chunk_keys` (SUSET, default 1048576).
- The GPU statistics functions and views now filter per-index rows by table SELECT privilege and row-level security visibility. Daemon-wide cache/memory statistics are visible to superusers and members of `pg_monitor` or `pg_read_all_stats`; the four statistics views are granted to PUBLIC while the functions enforce the row filter.
- `pg_cuvs_reset_circuit` now requires ownership of the index or superuser privileges instead of being callable by every role.
- A request for more results than one CAGRA search can return is answered exactly from brute-force data when possible instead of allowing the daemon search call to fail fatally; when the required data is unavailable the caller receives an ordinary error.
- `pg_cuvs_server --gpu-devices` reads its list strictly. Each id was read with `atoi()`, so
  `0-7` meant GPU 0 alone, `-1` passed the range check, and an id listed twice was dropped
  without a word. A malformed id, a repeated id, an empty list or a missing value now stops
  startup with a message naming the problem, as an id the host does not have already did.
- The managed large_workspace estimate of a CAGRA build whose kNN graph is built with
  IVF-PQ (`build_algo = ivf_pq`, or `auto` resolved to IVF-PQ) is now
  `n × (5 × intermediate_graph_degree + 4)` bytes instead of also counting the
  NN-descent sort term `4 × n × (ld + intermediate_graph_degree)` (ADR-092). Measured
  on one A100 80GB PCIe with cuVS 26.04.00: the large_workspace peak of all 40 IVF-PQ
  builds equalled the first value, 644 bytes per row at 768 dimensions and
  `intermediate_graph_degree` 128, against an estimate of 3,942. Under the default
  `managed` policy the overestimate made AR7 refuse large IVF-PQ builds, depending on
  host memory: on a host with 117 GB of RAM, a 13.5M x 768 build was refused before
  the GPU memory limit was reached. `nn_descent` and unresolved `auto` builds keep the
  old estimate.
- Experimental CAGRA page format: a compaction rebuild whose worker was cancelled (for example
  an autovacuum cancelled for a lock request) or stopped waiting for the daemon after 600
  seconds left the new, unpublished graph in daemon VRAM until the daemon restarted, and later
  rebuilds and folds on that GPU could defer for lack of memory. The worker never learns the new
  graph's identity, so it cannot discard it. The daemon now checks, before it registers the
  graph, whether the worker is still connected, and frees the graph when it is not or when the
  reply cannot be delivered. A worker cancelled after the reply reached its socket but before it
  read the reply still leaves the graph until the daemon restarts.
- A partial index (`CREATE INDEX ... WHERE`) on `cagra`, `flat` or `pg_cuvs_hnsw` could be
  refused before its heap scan because the checks estimated its size from the whole
  table's row count (`reltuples`), not from the rows its predicate accepts. These
  checks now skip partial indexes; the build memory limit is enforced on the rows the
  scan reads, so a partial build that does not fit is refused after scanning past the
  limit rather than before the scan.

- Rows that `INSERT` added to a default-format `cagra` index through EXTEND lived only in the daemon's
  memory until the next save (an eviction, a compaction or a `SIGTERM`). When the daemon
  ended any other way (`SIGKILL`, a crash), index scans no longer returned them until a
  REINDEX. The daemon now keeps an extend journal, `<db>_<idx>.xlog` in its index
  directory: EXTEND answers OK only after the rows are in the journal and the journal is
  flushed with `fdatasync`, and the next load replays the journal onto the saved graph.
  A save removes the journal. Steady-state EXTEND issues one `fdatasync` outside the
  daemon's global lock and publishes the synced row count under the journal's own lock.
  Opening, reading and appending to the journal still takes the global lock. Creating
  the journal also syncs the new header and its directory under that lock. A slow device
  can delay searches of other indexes during that work. Issue #295 tracks insert latency.
  There is no configurable journal size limit: it grows by about `28 + 4 * dim` bytes per row
  until the next save, and an index that is neither evicted nor compacted is not saved.
  The replay reads the whole journal into memory and runs under the daemon's global
  lock, so other indexes wait while a large journal is replayed; VACUUM also reads the
  whole file, vectors included. When the journal cannot be written or flushed, EXTEND
  fails and the row goes to `.delta` as when the daemon is down; such a row can be both
  in the graph and in `.delta`, and the merge of the two now returns it once. A failure
  in the current journal generation sends further EXTENDs to `.delta` until the next save, and that
  save changes the `.tids` the `.delta` was written for, so the index then plans on the
  CPU until a REINDEX. Damage to a journal record with evidence of a completed sync,
  a journal with matching TIDs that names an earlier saved graph, or three consecutive
  replay failures mark the index stale. Searches can error while replay is failing and
  before the stale marker is written. Replay can discard a damaged tail without any
  surviving evidence that it was synced. An older version ignores the journal and
  cannot find its rows through the graph. If it saves or rebuilds the graph, a later
  upgrade sees the changed pair and routes queries to the CPU until REINDEX. If the old
  version changes heap visibility without updating the saved files, the new version
  cannot identify that downgrade from those files alone. Opt-in page-format indexes
  continue to recover through PostgreSQL pages, pending rows and page checkpoints.
- The compaction that VACUUM runs on a `cagra` index removed live rows from the graph: it
  deleted by heap TID, so a row that EXTEND had added in the reused slot of a dead row went
  with it, and index scans no longer returned that row until a REINDEX. VACUUM also did not
  see rows that EXTEND had added since the last save, so their dead entries stayed in the
  graph and could be returned for the next row in their slot. For an index in the
  daemon's index directory, VACUUM now reads the TIDs of the journal after those of the
  `.tids` file. A tombstone bounds compaction by the confirmed durable prefix.
  If VACUUM cannot read the journal or finds a dead row in the unconfirmed tail,
  it errors before PostgreSQL can reuse an unchecked slot. Compaction keeps the
  established save-retry guard if
  publication fails (#241). A tombstone written by an
  older version is applied by TID as before. An index with its own `index_dir` is still
  compacted by TID and can still lose a new row this way, and VACUUM does not see its
  rows that EXTEND added after the daemon first saved it into its own directory. Rows that
  an earlier compaction already removed come back with a REINDEX. Until the compaction, a
  new row in a reused slot is still hidden (#242). If a save changes the `.tids` while
  unabsorbed tombstones remain, new plans use the CPU. A running scan that detects that
  mismatch raises an error so it cannot return candidates without the filter.
- A compaction that saved its graph and then ended before it removed its tombstone (a
  crash, `SIGKILL`) left the tombstone behind, and the next compaction applied its
  records again: a new row in the dead row's slot was removed from the graph. Before the
  save a compaction now writes `<db>_<idx>.absorbed` beside the index files (the
  checksum of the `.tids` it is about to save; tmp, fsync, rename, directory fsync), and
  after the save it removes the tombstone and then that file. The tombstone itself is
  not written by the daemon (it belongs to the backend, which may run as another user),
  and its format is unchanged. A tombstone is already absorbed when the `.absorbed`
  names the `.tids` on disk and no journal row continues that `.tids`: it is dropped by
  the next load, VACUUM or compaction, together with the `.absorbed`, and filters
  nothing at search. A `.absorbed` that cannot be read is no mark. VACUUM removes a
  `.absorbed` it finds without a tombstone before it starts a new one; DROP, a build
  and `pg_cuvs_gc_orphans` remove it too. An older version ignores the `.absorbed`
  file: after an end of the daemon between the save and the unlinks it applies the
  tombstone left behind again, as before this change.
- A save or a build renames the `.tids` and then the `.cagra`. When the daemon ended
  between the two renames, or a `.cagra` was put back from another copy (for example the
  one from before a REINDEX that read the heap in another order), the daemon loaded files
  that do not belong together: the graph's item ids named other rows, index scans
  returned wrong rows or missed rows, and the index was not marked stale (#235). After
  both renames a save and a build now write `<db>_<idx>.pair` (the row count and
  checksum of the `.tids`, and the size, mtime and inode of the `.cagra`), and the load
  refuses a `cagra` index whose files do not match it: the index is marked stale and
  plans on the CPU until a REINDEX. The first save or REINDEX of an upgraded index
  without a `.pair` can still leave a mixed pair if the daemon dies between the two
  renames, as in earlier versions. The marker is written last, so a crash after the
  renames and before its update can mark a correct pair stale. Copying or restoring
  the files to new inodes can also require a REINDEX. Sharded, IVF-PQ and flat indexes
  have no `.pair`.
- The `pg-cuvs-server` unit written by `infra/brev/bootstrap.sh` no longer passes
  `--gpu-devices 0`, so the daemon uses every visible GPU, its documented default. Before,
  a multi-GPU host placed every shard of a sharded index on GPU 0. `GPU_DEVICES=0,1`
  during bootstrap restricts the list; a malformed list stops the bootstrap. An existing
  unit keeps `--gpu-devices 0` until it is rewritten.

## [0.9.3] - 2026-12-01

Correctness and durability fixes for CAGRA, flat, IVF-PQ and pg_cuvs_hnsw indexes; the CAGRA page format stays experimental and opt-in

The GPU regression workflow (`gpu.yml`) was not run on this release. The release
candidate `8c45ef90` was checked on one GPU host (1x A100 80GB PCIe, PostgreSQL
16.16, pgvector 0.8.7, cuVS 26.04) with the default build: `installcheck` 63 of 63
and the isolation suite 10 of 10, `installcheck-isolation-gpu`, `make
test-page-format`, `make test-unit`, `make test-source-checks`, `make
docs-contract-check` and `infra/scripts/tests/ivfpq-reload.sh` passed.
`infra/scripts/tests/integration-test.sh`, run against a scratch cluster, failed 7
of 82 checks in three scenarios whose expectations predate 0.9.2 (a 64-index
registry, a build inside a 4 MiB budget, a daemon log line); the same 7 fail on
0.9.2. An upgrade from 0.9.2 with `cagra`, `flat`, `ivfpq` and `pg_cuvs_hnsw`
indexes gave the table's top 10 rows for five probes before and after `ALTER
EXTENSION ... UPDATE`, after INSERT and after DELETE and VACUUM, and for the
`cagra`, `flat` and `ivfpq` indexes after REINDEX, except that an `ivfpq` index
answers approximately in both versions until the upgrade sends it to the table (see
Upgrading). Entries under "Experimental CAGRA page format (opt-in)" apply only to a
build with `CUVS_PAGE_FORMAT=1`.

### Added

- `pg_cuvs_hnsw_layer_counts(regclass)` and `pg_cuvs_hnsw_layer_status()`: the elements of
  a `pg_cuvs_hnsw` index above level 0, and whether each index has the upper layers that
  `mode = 'nsw'` did not build before 0.9.3 (such an index needs `REINDEX INDEX`) and links
  every upper element on level 1.
- `scripts/check-sdk-patch-path.sh` checks the patched cuVS SDK build path without CUDA:
  the patch set applies to the pinned cuVS source with the manifest hashes, the planner
  source verifies, and the Makefile passes the planner's compile and link flags. The
  Unit tests (CPU) CI job runs it. Development tooling only.
- A pull request template (`.github/pull_request_template.md`) with the checks to make
  before opening a pull request; [CONTRIBUTING.md](CONTRIBUTING.md#development) lists them.
- `cuvs.hnsw_exact_scan` (bool, default `off`, USERSET): with `on`, an ordered scan of a
  `pg_cuvs_hnsw` index computes exact SQL distances over the MVCC-visible heap rows
  instead of reading the HNSW graph, so rows the graph cannot reach (#203) are returned
  and the result matches Seq Scan + Sort. With the default `off` the scan is unchanged
  and #203 stays open: nothing recovers unreachable rows without the setting. A scan runs
  exactly or stops with SQLSTATE `0A000`; it never continues approximately. Statements
  with row-level security, a security barrier, an index expression or a partial index are
  planned as Seq Scan + Sort instead, so that security quals run before any distance
  function; a statement whose final plan would keep a `pg_cuvs_hnsw` scan that cannot run
  exactly is planned a second time, and planning side effects such as the `NOTICE` of an
  `IMMUTABLE` function on constants then happen twice. Cost: the whole heap is read even
  with a small `LIMIT`; the best candidates that fit in `work_mem` (16 bytes each) are
  kept, and a caller that reads more makes a second pass through temporary files. On one
  CPU container (PostgreSQL 16.15, pgvector 0.8.7), `LIMIT 10`, warm: 11 ms over
  100,000 x 96 (Seq Scan + top-N Sort 11 ms) and 284 ms over 1,000,000 x 96 (143 ms).
  Tested on PostgreSQL 16 CPU only, not on GPU builds, other pgvector versions or in
  GitHub Actions at the time of writing.
- A cover guarantee for `pg_cuvs_hnsw` indexes, a partial answer to #203 that does not
  resolve it. A new index carries a cover descriptor in the metapage and a ledger of keys
  on extra pages. A scan of a certified index merges the graph answers with every ledger
  key and ranks them exactly. An insert writes a ledger key before the pgvector insert.
  `VACUUM` takes a certified index off before it changes the graph and recertifies it
  after. A background worker recertifies an index when the keys written since the last
  certification pass 5 percent of the rows it covered; it needs `pg_cuvs` in
  `shared_preload_libraries`. Settings: `cuvs.cover_auto_recertify` (on),
  `cuvs.cover_recertify_threshold_percent` (5), `cuvs.cover_recertify_min_interval`
  (10 s), `cuvs.cover_recertify_max_workers` (2) and `cuvs.cover_recertify_max_age` (5 min, checked every 30 s: a certified index with any key written since its certification is also recertified once the certification is that old, so that rows cut off by a few inserts do not stay outside the ledger indefinitely). New SQL functions:
  `pg_cuvs_hnsw_cover_status(regclass)`, `pg_cuvs_cover_recertify(regclass)` and
  `pg_cuvs_cover_breakglass()`. The upgrade script is `sql/pg_cuvs--0.9.3--0.9.4.sql` and
  the downgrade script is `sql/pg_cuvs--0.9.4--0.9.3.sql`; the order of the steps, including
  the restart, is in [docs/playbooks/release-upgrade.md](docs/playbooks/release-upgrade.md)
  and [docs/playbooks/rollback-and-cleanup.md](docs/playbooks/rollback-and-cleanup.md).
  What is guaranteed: the rows the graph could not reach at the last certification, and
  every row inserted since, are always candidates of a scan of a certified index. What is
  not: rows that later inserts cut off from the graph are outside the guarantee until the
  next recertification (on one strongly clustered test table shape, twelve runs from two measurements: 0 to 1.4 percent of the original rows after about 15,000 inserts, against 0 to 0.7 percent for pgvector alone in twelve runs; the measurements do not tell the two kinds apart, and reference.md has the conditions and the runs). Not covered or not verified: GPU-built indexes over existing rows, performance
  at large scale. An index with a descriptor on a table with row-level security, behind a security barrier, or with an expression or predicate is
  answered, never refused: see reference.md for what answers each shape.

#### Experimental CAGRA page format (opt-in)

- Experimental page-format CAGRA builds with native folding compact like
  legacy indexes. After folding, `pg_cuvs_compact` rebuilds the graph from its
  live slots when VACUUM has marked slots dead or `graph_degree` changed, and
  publishes it as a new base with no dead slots. VACUUM triggers the same
  rebuild under the legacy rules, the legacy width `NOTICE` and `WARNING`
  apply, and the metapage counts rebuilds in `compact_count`. Recovery
  restores the rebuilt base from its own checkpoint and never from one of the
  replaced base.
- Native experimental page-format CAGRA folding accepts
  `CUVS_PAGE_FOLD_BATCH_ROWS` to cap each fold and allow small pending
  prefixes. A positive limit enables the optimized fold implementation
  and the default is `0`. `CUVS_PAGE_FOLD_PROFILE=1` logs per-phase fold
  timings.
- Experimental page-format CAGRA builds with native folding save GPU graph
  checkpoints and recover committed indexes after daemon or PostgreSQL restart.
  Searches can use exact heap results while the GPU graph is unavailable.
- An experimental page-format CAGRA index can be the source of a `pg_cuvs_hnsw`
  index (`WITH (source = ...)`, every mode) and of `pg_cuvs_build_hnsw()`.
  The daemon exports the GPU graph of the index's
  published head with new IPC opcodes 76–79, and PostgreSQL supplies the heap
  TIDs of its slots. Install the daemon with the extension: an older daemon
  answers `unknown op`, and the conversion fails with
  `pg_cuvs_server could not export source CAGRA index "..." (status 1)` and a
  hint to restart it. A page-format source is refused with SQLSTATE `55000`
  when it has pending inserts (`has pending inserts`; with native folding the
  hint names `pg_cuvs_compact`), slots that VACUUM removed
  (`has rows removed by VACUUM`; only a `REINDEX` of the source removes them),
  no GPU graph (`has no GPU graph`), or when the daemon does not hold the graph
  of that head (`is not resident in pg_cuvs_server`, `was restored without all
  of its rows`). These messages differ from the legacy `.delta`, `.tombstone`
  and `.stale` messages. `mode = 'hnswlib_file'` imports the hnswlib file
  that a build with `cuvs.cpu_hnsw_fallback = on` wrote and recorded with its
  CRC-32, also after a daemon restart on builds with native folding; a head
  with folded rows, a build without the setting or of fewer than 16 rows, or
  a file that no longer matches its record fails with the legacy
  `hnswlib_file sidecar has no matching CAGRA generation binding`.
  REINDEX and table maintenance of an existing target rebuild it from the
  heap, as for a legacy source, when PostgreSQL finds the problem before the
  export (pending inserts, removed slots, no GPU graph, a new heap
  generation) or the head has no hnswlib file. Errors that the daemon
  reports (`is not resident in pg_cuvs_server`, `was rebuilt with placeholder
  rows`, an unavailable or older daemon, an unreadable hnswlib file) fail
  that command, as for a legacy source whose daemon cannot export it.
- A page-format source whose GPU graph the daemon restored from a checkpoint
  older than its published head converts: the daemon exports the graph rows that
  checkpoint had, and PostgreSQL inserts the slots folded after it from the
  heap with pgvector's insert (a NOTICE reports `inserted N rows from the heap
  after the M graph rows`). Such a source was refused with
  `was restored without all of its rows`, which a daemon older than the
  extension still answers; restart it after installing. A graph whose rows
  recovery rebuilt from the heap with placeholders for deleted rows is now
  refused with `was rebuilt with placeholder rows` (SQLSTATE `55000`). That
  refusal is a daemon error, so a REINDEX or table maintenance of an existing
  target fails with it too. The daemon answers it with new status 31 when the
  extension sets the new export flag in the command's `n_vecs`, and with
  status 32 to an older extension.
- Experimental page-format CAGRA scans can reuse the daemon's pending rows
  with `cuvs.page_resident_search=on`. `cuvs.resident_supply=on` enables
  background supply on builds with native page-format folding. Both settings
  default to `off`.
- `cuvs.search_more` (experimental, default `off`) and `cuvs.search_more_max_components`
  (default 8,388,608): when the first candidates of an eligible CAGRA L2 query do not fill
  the requested `LIMIT`, one additional bounded GPU pass scores up to 32,768 rows of the
  resident dataset under the same statement snapshot and graph generation, and the rows
  are sorted by SQL distance before they are returned. Eligible queries are forward L2
  scans of a clean, resident, unsharded legacy CAGRA index in the daemon's default index
  directory, on a single heap table with a constant query vector and a constant
  `LIMIT <= cuvs.k <= 512`; other plans keep their route. See `docs/reference.md`.
  Measured once on an A100 80GB (PostgreSQL 16.16, 10,000 rows, 100 deleted, one insert,
  `LIMIT 100`): 1 row with the option off and 100 with it on, all matching a sequential
  scan; median total execution time over 24 `EXPLAIN ANALYZE` samples 0.575 ms off and
  5.572 ms on (#284).

### Changed

- A CAGRA build that the daemon receives in several partials does less work while it
  holds the daemon's index lock after the GPU build. A helper thread writes the
  `.vectors` sidecar and the dataset body of the `.cagra` file while the GPU builds;
  after the build the daemon writes only the file head, the graph and the remaining
  header bytes, instead of copying the dataset back from the GPU and serializing it with
  cuVS. The `.cagra` file is meant to be byte for byte the file cuVS 26.04
  `cagra::serialize` writes (its layout follows the cuVS source); when the built index
  does not have the expected shape, or any step of the direct write fails, the daemon
  serializes with cuVS as before. Two daemon environment variables control it:
  `PG_CUVS_DIRECT_CAGRA=0` turns the direct write off (default on), and
  `PG_CUVS_DIRECT_CAGRA_VERIFY=1` (default off) also serializes each direct file with
  cuVS, compares the two and commits the cuVS file instead when they differ or cannot be
  compared. When they differ, the check runs the cuVS serialize twice while the daemon
  holds the index lock (once for the comparison, once for the committed file), so it is
  meant for testing a cuVS upgrade, not for routine builds. The `.vectors` temp file
  and the directly written `.cagra` temp file of such a build are named
  `<file>.<pid>.<epoch>.<seq>.tmp`; a daemon that dies during the build leaves these two
  behind, and nothing removes them yet. The `.tids` temp file and the `.cagra` temp file
  that cuVS serializes keep the fixed name `<file>.tmp`, which the next build of the
  same index overwrites; with the check on, a daemon that dies while comparing also
  leaves `<.cagra temp file>.ref`. When the GPU build fails, the daemon still waits for
  the helper thread to finish writing and syncing its temp files before it deletes
  them, releases the build's GPU memory reservation and replies with the error.
  Single-corpus builds are unchanged.
- pg_cuvs's CRC-32 (the checksum of `.vectors`, `.tids` and other files) is computed
  eight bytes per step, and the daemon verifies a `.vectors` body with several threads
  when it loads one for the brute-force cache. The CRC values and the file formats are
  unchanged.
- A cagra index whose `graph_degree` is above 224 is built at the requested width instead
  of refused or narrowed. The build warns that 224 is the largest graph width a CAGRA index
  scan can search on the GPU: that search keeps 32 + graph_degree candidates in a buffer of
  256 when it runs the multi-CTA kernel. A search of such a graph that would run that kernel
  (an index scan; a sharded or small batch; a batch whose itopk is above 512) is searched
  exactly on the CPU instead of refused. Large unsharded batches that cuVS can search with the
  single-CTA kernel, and `cuvs.search_mode = 'brute_force'`, still use the GPU. Rebuilds and
  restores follow the same rule: the requested width is preserved. Use
  `ALTER INDEX ... SET (graph_degree = 224)` and `REINDEX` when GPU index scans are wanted.
- A pg_cuvs built without `CUVS_SDK_SOURCE_INCLUDE` no longer refuses ACE
  (`build_algo='ace'`, and `auto` when it spills to ACE). It hands the requested
  partition count to the patched cuVS SDK and records it in the HNSW receipt as
  requested only: `pg_cuvs_hnsw_build_info()` reports `ace_partitions_origin` as
  `requested_effective_not_guaranteed`, `ace_local_nn_descent_iterations` as
  `not_guaranteed` for two requested partitions from 1e6 rows, and `CREATE INDEX`
  raises a NOTICE that says how to turn the guarantee on; a GPU build prints one
  line about it when it compiles `src/cuvs_wrapper.cu` without the variable. A pg_cuvs built with
  `CUVS_SDK_SOURCE_INCLUDE` is unchanged: the effective count is computed twice,
  an unstable plan refuses the build, and the origin stays
  `same_SDK_stable_explicit_plan`. The patched `libcuvs.so` is required either way;
  a plain one is still refused before the build. The mark is a bit of the receipt's
  `route_flags` (receipt size and version unchanged, no SQL change); an earlier
  version's `pg_cuvs_hnsw_build_info()` rejects an index carrying it as an invalid
  receipt.

#### Experimental CAGRA page format (opt-in)

- With experimental native page-format folding, `pg_cuvs_compact` folds the
  pending rows present when the call starts, instead of supplying one batch or
  publishing one fold per call. It stops without a message before the first
  pending row its snapshot cannot see, such as a row of an open transaction.
  Like the legacy format, a call that finishes reports nothing; each step is
  logged at `DEBUG1`. A call that neither supplies rows nor folds for 30
  seconds returns with a `NOTICE` that pending rows remain. Refusals such as
  an unavailable daemon are still reported as a `NOTICE`. The call asks the
  daemon to fold the rows it supplies at once, without the default policy's
  100-position minimum and 300-second wait; until they are folded, rows the
  background supplier adds to the same graph fold with them. An older daemon
  ignores the request.
- With experimental page-format CAGRA indexes, `pg_cuvs_batch_search` and
  `cuvs_filtered_knn` return the row's `ctid` in the caller's snapshot,
  including after a HOT update. The daemon prepares per-precision GPU
  brute-force copies on demand for resident page graphs. The exact heap path
  serves search requests while the copy is unavailable.
- With experimental page-format CAGRA indexes, `brute_force` searches return
  the current rows after an INSERT and, in a native fold build
  (`PGCUVS_BETA3A_GPU_FOLD=1`), after a fold or a compaction rebuild. A
  legacy index reports that its `.vectors` sidecar is missing or stale until
  `REINDEX`. While the index has any pending row, `pg_cuvs_batch_search` and
  `cuvs_filtered_knn` run the whole search as an exact heap search. A fold or
  rebuild frees the brute-force copies of the graph it replaces, except that a
  replaced graph still serving older snapshots after a fold keeps its copies
  until the daemon releases it. The first request on the new graph uses exact
  heap search, and the daemon then builds a copy of the new graph when it has
  GPU capacity.

### Fixed

- An index scan, `pg_cuvs_batch_search` or `cuvs_filtered_knn` on a `cagra`, `flat` or
  `ivfpq` index could return wrong rows without an error after the index was rebuilt
  under the same OID while the daemon kept another build: after `TRUNCATE` (and after
  any rebuild that found no rows: `REINDEX`, `VACUUM FULL`, `CLUSTER` or a rewriting
  `ALTER TABLE` of a table with no live rows), the rebuild returned without telling the
  daemon; after a rolled-back `REINDEX` of a refilled table, or one inside a rolled-back
  savepoint, the daemon kept the rolled-back build; and an index with a per-index
  `index_dir` kept its old files after `TRUNCATE` (on `main` it answered with them: in
  one run the ids `1200,1199,1003,1002,1001` where the table gives
  `1200,1199,1198,1197,1196`). Reproduced on `main` and on 0.9.2 for all three access
  methods. A build is now used only for the index relfilenode it was built for: the
  build records it, the planner takes the index only while the record matches the
  catalog, and the daemon refuses requests that carry another value. An index that is
  not current answers from the heap (`pg_stat_gpu_fallback.last_reason = not_current`)
  until `REINDEX INDEX`; the functions fail with 55000. A rebuild with no rows writes no
  record and drops the old build from the daemon at commit. A `cagra` source whose build
  is not current is handled like a stale source: `CREATE INDEX ... USING pg_cuvs_hnsw
  WITH (source = ...)` and `pg_cuvs_build_hnsw` fail with 55000, and a rebuild of an
  existing `pg_cuvs_hnsw` index builds it from the table with pgvector, with a NOTICE.
- The same rule sends three cases to the heap until `REINDEX INDEX` although the build
  would still be right: a rolled-back `REINDEX` of an unchanged table, `ALTER INDEX ...
  SET TABLESPACE`, and the index of an `UNLOGGED` table after any restart of PostgreSQL
  (a crash resets it without a new relfilenode).
- `DROP INDEX CONCURRENTLY` on a `cagra`, `flat` or `ivfpq` index notified the daemon at
  its first internal commit, while it still waited for older transactions that could be
  scanning the index: the daemon had already dropped the entry and the files. The notice
  now goes at the commit that removes the index from the catalog. If the command fails
  after its first internal commit, the entry, its VRAM and its files stay until a later
  `DROP INDEX` of the index. `cuvs_filtered_knn`, `pg_cuvs_build_hnsw` and a `pg_cuvs_hnsw`
  `source` refuse an index that `DROP INDEX CONCURRENTLY` has stopped maintaining, rather
  than answer from an entry that no longer receives writes.
- Documentation: `docs/reference.md` now says that CAGRA compaction rebuilds the graph
  with cuVS's automatic builder choice whatever the index's `build_algo` is, why (it runs
  inside VACUUM and falls back to another builder when memory is short), the recall@10
  difference measured against a `REINDEX` with the same `build_algo`, and that `REINDEX`
  rebuilds the graph with `build_algo`. Behaviour is unchanged.
- A compaction that keeps a legacy CAGRA index's graph width because its
  reloptions have `intermediate_graph_degree` below `graph_degree` (possible
  after `ALTER INDEX ... SET`) now raises a WARNING naming the index, the two
  settings and the kept width, with a hint; it used to be silent. A compaction
  that moves the graph to `graph_degree` (after `ALTER INDEX ... SET
  (graph_degree = ...)`, or for a graph an earlier version compacted to width
  64) raises a NOTICE with the new and old width, since the graph's GPU memory
  changes with it. One message per compaction and index; VACUUM does not fail.
  Follow-up to #261.
- Compaction of a legacy CAGRA index (VACUUM after deletions, or `pg_cuvs_compact()`)
  rebuilds the kept rows with the index's `graph_degree` and `intermediate_graph_degree`
  reloptions (#261). It used to rebuild them with cuVS's defaults, 64 and 128, while
  `pg_class.reloptions` kept the values given at `CREATE INDEX`; nothing reported the
  change. A `graph_degree = 32` or `128` index had a graph of width 64 after its first
  compaction. An index that an earlier version compacted to width 64 gets its
  `graph_degree` back at its next compaction, also after a daemon restart. The graph of
  that index then takes `rows x graph_degree x 4` bytes again instead of `rows x 64 x 4`,
  so its GPU memory grows or shrinks with the width, and the compaction itself may take a
  different time (not measured). Measured once on an A100 (100,000 random 64-dimension
  rows, `graph_degree = 128`, 20% deleted, 200 queries): recall@10 after compaction was
  0.9430 with the width-64 graph and 0.9945 with the width-128 graph. `build_algo` is
  unchanged: compaction still lets cuVS choose the graph builder (`auto`). The daemon logs
  `[cuvs_cagra_compact] rebuild graph_degree=... intermediate_graph_degree=...`.
- The daemon no longer dies with SIGSEGV when it frees an index after a failed request. A
  failed request discarded its pooled resource slot together with the slot's dedicated
  CUDA stream (`--rmm-dedicated-stream`, on by default), while device buffers that an
  earlier request on that slot had allocated, such as the graph of an index built there,
  still referred to the stream; RMM's pool looked the destroyed stream up when the index
  was dropped or compacted. Any failed request poisons its slot, including host-side
  failures such as a missing HNSW sidecar. The slot's handles are still discarded, but the
  stream is now kept and reused once `cudaStreamQuery` reports it idle, and a kept stream
  is never destroyed.
- `pg_cuvs_hnsw` applies `ef_construction` to the applicable SDK settings for
  direct heap builds and records the configured value in the index metapage.
  Conversions from legacy CAGRA indexes use the option only for the target
  metapage value during the build. For later inserts, pgvector reads EF from
  the index reloption. Heap builds cap the intermediate graph width at the
  SDK limit of 1024 and emit a NOTICE when a higher request yields that width.
  The build receipt reports the serialized hnswlib EF separately.
  An existing explicit `ef_construction` setting now takes effect on the next
  direct heap build or `REINDEX`, which can change build time and the resulting
  graph.
- Reject CAGRA sources with a stale marker and sources with pending inserts or deletes
  before converting them to HNSW. Source-based DDL checks the index key and
  predicate, and `pg_cuvs_build_hnsw()` preserves both. The existing
  vector-to-halfvec conversion on the same key is supported.
- An explicit conversion rejects duplicate heap TIDs that hold different
  vectors. When the duplicates hold the same vector, pgvector builds the
  target from the current heap. Rebuilds of existing indexes can use a
  heap build in both cases.
- `hnswlib_file` could previously import an older graph after the CAGRA source
  changed. It now rejects a missing or invalid build-time binding between
  `.hnsw` and `.tids` with SQLSTATE `55000`. Files written by earlier versions
  have no binding, so a conversion that used to proceed from them now fails
  until the files are regenerated. For a clean resident source, use
  `mode = 'nsw'` or regenerate the files by enabling
  `cuvs.cpu_hnsw_fallback` and running `REINDEX` on the source. If a failed
  `CREATE INDEX CONCURRENTLY` leaves an invalid target index, drop it before
  retrying. A failed rebuild preserves the binding when it restores the same
  graph and TID files with unchanged contents.
- A `cagra`, `flat` or `ivfpq` build or rebuild left out every row whose vector
  dimension differed from the first indexed row, without an error, so searches missed
  those rows. The build now fails with SQLSTATE 22000 and names the table, the index, both
  dimensions and the index TID. Only an extension built with the experimental page format
  (`CUVS_PAGE_FORMAT`) already failed, for page-format and expression `cagra` indexes. An
  insert into an untyped `vector` column must match the dimension of the index's current
  build. Indexes built by earlier releases may have omitted rows. On such a table, after
  upgrading, `REINDEX`, `VACUUM FULL` and `CLUSTER` fail with 22000, and so do an insert
  and an update that adds an index entry for a row of the other dimension, until the data
  is corrected: audit the column with `vector_dims`, correct the data and rebuild the
  affected indexes; see [Vector dimensions](docs/reference.md#1-index-access-methods) for
  the audit query and recovery after a failed concurrent rebuild.
- `CREATE INDEX CONCURRENTLY ... USING pg_cuvs_hnsw` and `REINDEX INDEX CONCURRENTLY` of a `pg_cuvs_hnsw` index
  built from the heap (without `source`) no longer make the table's queries wait for a lock. The build opened the
  index it writes with `AccessExclusiveLock`, while a concurrent build holds `RowExclusiveLock` on it. Every write
  statement on the table opens the not-yet-ready index with `RowExclusiveLock`, and the planner opens it with the
  query's lock (`AccessShareLock` for a `SELECT`) and keeps it to the end of the transaction. So the build waited
  for the running statements and for every open transaction that had updated or deleted rows, and every query that
  started after it queued behind it until the pages were written: 15.5 s of no committed write during a 22.5 s
  build of 300,000 rows on one A100. The build now writes under the lock its command holds. Measured on the same
  host with 200 writes/s (INSERT, UPDATE and DELETE from three clients): no write waited for a lock and none took
  over 1 s during either command. The 99th percentile write latency rose from 0.99 ms to 18.4 ms during the
  concurrent build and to 27.0 ms during the concurrent reindex; pgvector's own `hnsw` index measured 9.8 ms and
  13.6 ms in the same run. `pg_cuvs_hnsw_layer_counts()`, `pg_cuvs_hnsw_build_info()` and
  `pg_cuvs_hnsw_connectivity_status()` refuse an index that is not ready (SQLSTATE `55000`), and
  `pg_cuvs_hnsw_layer_status()` leaves it out, since no lock keeps them away from pages being written.
  Not changed: the concurrent build and `REINDEX ... CONCURRENTLY` of a `pg_cuvs_hnsw` index with `source = ...`
  still ask for `AccessExclusiveLock` on the index while they convert, so the table's reads and writes wait for
  them, as they did before.
- `pg_cuvs_hnsw` heap builds now use `m` for neighbor capacity, with default
  32. When an input has 1–64 rows, a default build now stores M 32 and reserves
  slots accordingly even though the graph width is smaller, so such an index
  can grow slightly after `REINDEX` (16 KB to 24 KB for a 15-row sample) while
  returning the same search results. An explicit `m` already recorded by an
  earlier release takes effect on the next rebuild or restore, which can change
  the index size, build time and search quality. Use the [catalog query](docs/reference.md#pg_cuvs_hnsw) to find indexes
  where the configured and built values differ. Source builds inherit the
  converted M and warn once when an explicit `m` differs; that `m` still
  applies when maintenance rebuilds the index from the heap. When maintenance
  rebuilds a source-based index from the heap through pgvector, an index
  without an explicit `m` now gets M 32 instead of 16. `ALTER INDEX ...
  SET (m = ...)` applies on the next rebuild.
- `cuvs.delta_search = 'cpu'` returned every row of a pending `.delta` twice, pushing
  correct rows out of the top k: the daemon merged its GPU delta cache whatever the mode
  was and the backend merged `.delta` again. The SEARCH request now carries the mode, and
  in `cpu` the daemon neither refreshes nor searches that cache. `delta_search_mode` in
  `pg_stat_gpu_search` can now read `cpu`. `auto` and `gpu` are unchanged. The IPC protocol
  version changes (6): install the extension and the daemon together.
- `pg_cuvs_hnsw` with `mode = 'nsw'` (the default) built every element at level 0, so the
  upper layers came to hold only the rows inserted after the build, and when those lay
  elsewhere a search no longer found the built rows (recall@10 of the built rows 0.0 on
  the test data; on 100,000 wiki rows of 768 dimensions after 2,000 rows of another
  distribution, 0.979 for a heap build and 0.929 for a conversion from CAGRA, against
  0.996 for pgvector's own HNSW). Every mode now builds the upper layers: a heap build
  through the cuVS GPU hierarchy, a conversion from CAGRA (`WITH (source = ...)`) by the
  daemon on the host over a copy of the graph taken as before, with no GPU memory, one
  conversion at a time, stopped when the client goes. After the same inserts: 0.999 (heap
  build), 0.997 (CAGRA source), 0.997 (pgvector). A pair too large for one page is split
  as pgvector's build splits it, so the dimension ceiling is each tuple fitting a page.
  Indexes built by earlier versions keep their level-0-only graph: `REINDEX INDEX` them.
  With `source`, modes `nsw` and `hnsw` now give the same graph, and a pgvector version
  outside the supported range is an error, as for a heap build.
- A brute_force search on an unsharded index whose `.vectors` sidecar cannot serve it
  (row count or `.tids` generation mismatch, as after an extend that the daemon saved at
  shutdown, or defective content) read the whole sidecar and checked its body crc under
  the daemon's index lock on every search, so every other search and extend of that
  daemon waited (#238). The daemon now remembers what that read found: defective content
  (magic, version, range, reserved field, body crc, or a file shorter than its header
  says), or the header's row count, dimension, metric and `.tids` generation, together
  with the file's inode, size and nanosecond mtime. While the file is the same, a search decides from that record against
  the index's current row count, dimension, metric and `.tids` crc without reading the
  file, so INSERTs (extend) no longer cause a re-read; a new sidecar (REINDEX) is read
  again. The record does not depend on `cuvs.bf_precision`. `cuvs_vectors_read` now
  reports a truncated sidecar (shorter than its header's row count times dimension) as
  defective content, so it is remembered too. Allocation failures, a short header and
  read errors are not remembered, so the next search retries as before. When the cache
  cannot fit in VRAM, the search now fails before reading the file (not remembered).
  The result of each search (`NO_VECTORS` or a brute_force answer) is the same as before.
  Not changed: the sharded brute_force path (`refresh_shard_bf_caches`) still reads the
  whole sidecar on every search in these states; a missing `.tids` with no earlier record
  still reads the sidecar on every search; and the first failing search after a daemon
  start or a reload after eviction still reads the whole file under the lock (moving the
  read out of the lock is not part of this change).
- A row appended to `.delta` in the second in which the daemon built its delta cache was
  missing from `cagra` searches with `cuvs.delta_search` `auto` (the default) or `gpu`
  until a write in a later second or a REINDEX: the cache compared the file's mtime in
  whole seconds. It now compares file identity, size and nanosecond timestamps for the
  delta and its TID sidecar. It takes a shared file lock to read the latest complete
  append and releases it before it waits for the index registry, so an INSERT does not
  wait for another index's load or compaction. While a backend holds the file's lock
  through an append and its fsync, a search does not wait: it reads the rows the
  header already counts (that append's row is not committed yet); it reports a retryable error in GPU-only
  mode if repeated file or cache changes prevent validation. After an append the daemon
  reads the new rows and computes their CPU distances outside the shared index lock, after
  it has recorded the search's statistics, so a search does not wait for that lock again;
  the latency statistics leave out that CPU work. It rebuilds the GPU index of the delta
  when more than 32 rows plus 1/128 of the indexed ones are waiting, when they have not
  changed for a second, or when they would cost a micro-batch too much; while an index
  covers part of the rows, it rebuilds it at most once a second and scores the rows read
  since on the CPU, and a delta with no index is built at once. The new index is built
  beside the old one, so a rebuild that fails keeps the old index serving. With no VRAM
  for both, it keeps the index it has while no more than twice that many rows wait; past
  that it frees the old index first, or drops the cache when there is no room for the new
  one either. A rebuild after the old index was freed, or for a file that was replaced or
  shrank, drops the cache when it fails, and the next search reads the file again. A
  failed build is not tried again for a second.
- A rebuild (`REINDEX`, or a `CREATE INDEX` that reuses an OID) left parts of the old build in
  the daemon. The unsharded CAGRA rebuild kept the old resident brute-force cache, and freed the
  old delta and IVF-PQ caches with the new GPU's device number; the sharded rebuild dropped the
  pointer to the old brute-force cache without freeing it and kept the old reverse TID map (used
  by TID-filtered exact searches, which could then read positions of the old build), the CPU
  HNSW structure and an IVF-PQ handle; the flat rebuild dropped the pointer to old shards
  without freeing them; the IVF-PQ rebuild left shards on the entry. All four now take the old
  build off the entry as one unit and free it with the function eviction and `DROP` use, on the
  devices it lives on. The brute-force cache is built again the next time a search needs it; the
  sharded rebuild no longer keeps a reverse map, as a new sharded build has none.
- A rebuild of one index kind left the artifacts of other kinds for the same OID: an IVF-PQ
  build left `.shards` (the next load tried the sharded path first and failed), a sharded build
  left `.ivfpq` and `.hnsw`, a flat build left the shard graphs, and no build removed an old
  `.hnsw` (a CAGRA build replaces it only when it writes a new one), which a `cpu_hnsw` search
  would load for the new index. Each build now removes the other kinds' artifacts from one
  table. For legacy index formats, `DROP` removes files in the daemon's `index_dir` whose names
  start with `<db>_<index>.`.
- `pg_cuvs_memory_status().resident_bytes`, eviction and admission did not count the delta cache
  of a sharded index (it lives on the first shard's GPU). Builds, loads and the brute-force and
  delta cache checks on that GPU now count it, so they can refuse or evict where they did not
  before.
- A CAGRA rebuild removes the old `.hnsw` and its source binding. If the rebuild does not
  request `cuvs.cpu_hnsw_fallback`, no graph remains for `mode='hnswlib_file'` to import.
- The CAGRA search of an index whose graph is wider than 224, where it would run the
  multi-CTA kernel (an index scan; `pg_cuvs_batch_search` of fewer queries than twice the
  GPU's SMs, of a sharded index, or with an itopk above 512; a coalesced group smaller
  than twice the SMs), now answers exactly on the CPU instead of failing with
  `GPU VRAM exhausted` or `batch search failed (status 2)`. The daemon reports the kernel
  boundary with the new IPC status 15, and the backend records the CPU fallback as
  `pg_stat_gpu_fallback.last_reason = graph_degree`.
- Documentation: the README batch example, `docs/reference.md` and ADR-040 said that
  joining the results of `pg_cuvs_batch_search` and `cuvs_filtered_knn` on `ctid` gives
  the visible rows. That join silently drops HOT-updated rows, because the functions
  return the root TID of the HOT chain (#243); the documents now say so and show the
  `CROSS JOIN LATERAL ... ORDER BY ... LIMIT` form, which follows HOT chains.
  `docs/reference.md` also notes the brute_force cache defects #237 and #239. The
  functions are unchanged.
- `DROP INDEX`, `DROP TABLE` and the dropped old index of `REINDEX CONCURRENTLY` on an
  `ivfpq` index did not release what the daemon held for it. The backend notified the
  daemon of the drop of `cagra` and `flat` indexes only, so the entry of an `ivfpq`
  index stayed in `pg_cuvs_index_status()` with its IVF-PQ handle, and
  `pg_cuvs_memory_status().resident_bytes` grew with every index created and dropped.
  The notice is now sent for `ivfpq` indexes too. The daemon frees the IVF-PQ handle and
  the CPU HNSW structure of the dropped index, which the drop did not free for any index
  type, and removes its `.ivfpq` and `.hnsw` files from the daemon's `index_dir` (files
  written to a per-index `index_dir` reloption stay for legacy index formats).
- A GPU build without `CUVS_SDK_SOURCE_INCLUDE` failed to link with
  `ld: .../librapids_logger.so: error adding symbols: DSO missing from command line`.
  The wrapper expands `RMM_LOG_*`, which call `rapids_logger::logger::log`, and
  `libcuvs.so` and `librmm.so` need `librapids_logger.so` only indirectly, which `ld`
  does not follow; the Makefile named `-lrapids_logger` only inside the
  `CUVS_SDK_SOURCE_INCLUDE` branch. It is now a separate `CUVS_LOGGER_LINK` on the
  extension and daemon link lines of every GPU build (not the CPU shim), and a
  hand-written `CUVS_SO_LINK` / `CUVS_SERVER_LINK` keeps it. Seen on a GPU host on
  2026-11-15 with the planner off; the same link succeeded once the library was named.
- Building with the patched cuVS SDK planner (`CUVS_SDK_SOURCE_INCLUDE` set, as the
  HNSW/ACE paths require) failed to compile `src/cuvs_wrapper.cu`: the planner pulls in
  the patched `cagra_build.cuh`, whose RAFT `map_offset` kernel calls a constexpr host
  function from device code, and nvcc rejects that without `--expt-relaxed-constexpr`.
  The planner flags now pass it, as the SDK's own build does. Builds without the
  planner are unchanged. 0.9.1 and 0.9.2 have the same defect.

#### Experimental CAGRA page format (opt-in)

- `pg_stat_gpu_search` reported `compact_count` 0 and `last_compact_at` NULL
  for every experimental page-format CAGRA index, although VACUUM and
  `pg_cuvs_compact` rebuild page graphs. It now reports the rebuilds the
  metapage counts and the time of the last one. An index rebuilt before this
  release reports NULL until its next rebuild. `DROP INDEX` of a page-format
  index now counts in `pg_cuvs_memory_status().drops`, as a legacy index does.
- A vector of the wrong dimension in an experimental page-format CAGRA index
  raised an error without the detail a legacy index gives. `CREATE INDEX` now
  raises the legacy error, `pg_cuvs: expected N dimensions, not M`, whose
  detail names the index, its table and the row's index TID. An insert keeps
  its message and now names the index, its table and the dimension the index
  recorded.
- With experimental page-format CAGRA builds with native folding, the recovery
  worker, which checks each CAGRA index with the daemon and which the launcher
  started again in each database as soon as the previous sweep ended, held a
  snapshot for the whole check. A VACUUM that overlapped it could not remove rows
  deleted just before, in any table of that database, and a page-format index kept
  such rows as live graph slots, so a scan whose top `cuvs.k` candidates were those
  rows could return fewer rows than its `LIMIT`. The check no longer holds a
  snapshot during the daemon round trip, and recovery takes one only while it
  reads the heap. Listing and opening the indexes still take a catalog snapshot
  for a moment, so this happens less often but can still happen. A recovery that
  rebuilds a graph from the heap also holds a transaction ID, which holds back
  VACUUM the same way, until the daemon has installed the graph.
- With experimental page-format CAGRA builds with native folding, the recovery
  launcher now asks the daemon before it starts a sweep of a database. A database
  in which the last sweep found nothing to recover is swept again after 60
  seconds, instead of as soon as the previous sweep ended, and at once after a
  daemon or PostgreSQL restart, after the daemon evicts a graph, discards a fold
  or cannot apply a committed one, and after a recovery check finds a graph
  missing; a scan that names an index whose graph the daemon lacks asks for a
  sweep at most once a minute per database. Checkpoint reconciliation, a fold offered to PostgreSQL and a new
  build's first reconciliation wait for the next sweep, at most 60 seconds. An
  index that a sweep could not see when the daemon restarted (a build not yet
  committed, or not yet validated by `CREATE INDEX CONCURRENTLY`) is recovered by
  the first sweep about 60 seconds after the last one, and answers from the heap
  until then. A database with nothing to recover is swept, and takes a catalog
  snapshot, once a minute instead of continuously; a sweep that cannot settle a
  database (an index it cannot lock or check, a recovery that fails) still sends
  the launcher back to it on the next pass. With an older daemon, which
  does not answer the question, the launcher keeps sweeping every database as
  before.
- With experimental page-format CAGRA indexes and `cuvs.search_mode='brute_force'`,
  an Index Scan after a fold, with pending rows, or with
  `cuvs.page_resident_search=on` never prepared the brute-force copy it
  needed and used exact heap search for every query. Only
  `pg_cuvs_batch_search` or `cuvs_filtered_knn` prepared the copy, and they
  cannot while the index has pending rows. These scans now prepare the copy
  themselves. The first scan per precision on each graph still uses the heap
  (a fold registers a new graph without a copy), as do scans while the daemon
  cannot reserve the copy; later scans use the GPU copy once it is ready.
- With the experimental CAGRA page format enabled, VACUUM skips indexes with an
  unrecognized format or damaged pages, warns once per affected index with a
  REINDEX hint, and continues cleaning the table. The REINDEX flag is logged
  before heap TIDs can be reused. An unreadable common metapage prefix is
  replaced with a minimal marker in a full-page WAL record.
- `pg_stat_gpu_cache.bf_vram_mb` now counts the brute-force copies of
  experimental page-format CAGRA graphs, including those of a replaced graph
  that still serves older snapshots. `vram_used_mb` already included them.
  Copies of a replaced graph that only waits for its last search are left out.
- Experimental page-format CAGRA scans now raise the same errors as legacy
  storage: a parameterized NULL query vector fails with SQLSTATE 0A000 instead
  of returning rows from an exact scan, and a query of the wrong dimension
  reports `pg_cuvs: query vector dimension N does not match the cagra index
  dimension`. Page-format builds also emit the TOAST storage NOTICE and the
  `index_dir` inside the data directory WARNING.
- Experimental page-format CAGRA indexes report VRAM admission refusals as legacy
  indexes do. A refused `CREATE INDEX` or `REINDEX` raises the admission SQLSTATE
  (`54000` when the build exceeds the GPU limit, `53200` or `53400` when memory or
  workspace is short) with the admission message, detail and hint and updates
  `pg_cuvs_last_rejection()`; it used to raise `55000` "page-format CAGRA build failed". The pre-scan AR0 check from table
  statistics now also runs for page-format builds.
- Experimental page-format CAGRA indexes record plan-time fallbacks in
  `pg_stat_gpu_fallback`: `disabled` with `enable_cuvs = off` and `daemon_down` when
  the daemon socket is missing, the two plan-time checks that send their scans to the
  exact heap search.
- The planner now costs experimental page-format CAGRA indexes as it costs legacy
  ones. With `enable_cuvs = off` or a missing daemon socket a page-format index costs
  1e15, so the planner uses another index on the same column (pgvector `hnsw`,
  `pg_cuvs_hnsw`) or Seq Scan + Sort. Before, it kept the page-format index, whose
  scan then read every heap row for an exact answer, even when an HNSW index on the
  column could serve the query. Otherwise a page-format index gets the legacy cost
  model (the measured hardware profile, or the legacy constants with startup cost
  1000) instead of a fixed startup cost of 100 and a total of 100 plus the table's
  row count. Without a measured hardware profile a page-format index can therefore
  lose to Seq Scan + Sort on tables where it used to be chosen, as a legacy index
  does. The circuit breaker and the sidecar gates still do not apply to page storage.
- Experimental page-format CAGRA indexes now have a row in `pg_stat_gpu_search`;
  the view used to omit them. The daemon counts searches of the page graph and
  keeps the counts when a fold replaces the graph. `n_vecs` is the graph's live
  slots, `extend_count` the slots folded since the base graph, and
  `compact_count` 0. A legacy daemon entry under the same OID (deferred legacy
  files, the old graph of a rolled-back `REINDEX`) is not shown. The
  `CuvsIndexStats` reply keeps its size: the new page marker uses an alignment
  gap, so older daemons and extensions still read it. With an older daemon a
  page-format index still has no row. The auto-compaction worker now also sees
  page-format indexes.

### Upgrading

- Upgrade the extension and daemon together and restart the daemon before
  using the paired `hnswlib` export.
- When rebuilding an existing source-based HNSW index during PostgreSQL table
  maintenance, an unusable CAGRA source falls back to a pgvector heap build.
  Explicit conversions require matching definitions and the current heap
  generation. The deprecated conversion function blocks table writes through
  transaction end.
- The extension and the daemon must be upgraded together: the IPC protocol is 7
  (requests carry the index's and its table's relfilenodes). With a mixed pair every request to the
  daemon fails with a protocol-mismatch error, index scans included, until both are the
  same version.
- Most `cagra` and `flat` indexes are used as before: their build record of an earlier
  version is accepted when it still matches the table (its contents are not rewritten, so
  standbys and read-only index directories recover the same way). `ivfpq` indexes (no record) and
  indexes of `UNLOGGED` tables answer from the heap until `REINDEX INDEX`, and
  `pg_cuvs_batch_search` and `cuvs_filtered_knn` fail with SQLSTATE 55000 on them; `SELECT
  * FROM pg_cuvs_build_identity_status() WHERE NOT current` lists them, and the first
  backend that plans one says so once. Rebuild also an index that may have gone through a
  state an earlier record cannot reveal (docs/reference.md): rebuilt with no rows while its
  table kept its relfilenode (a `TRUNCATE` that emptied the table in place, a `REINDEX`
  committed while no row had a vector), or a `REINDEX` rolled back inside a savepoint after
  a committed `TRUNCATE`.

### Known limitations

- The CAGRA page format is experimental and off by default. It needs a build with
  `CUVS_PAGE_FORMAT=1` (and `PGCUVS_BETA3A_GPU_FOLD=1` for native folding), and on
  such a build some regression tests that assume the default format still fail.
  Indexes of the default build are unaffected.

## [0.9.2] - 2026-11-15

Micro-batched index scans no longer fail with 64 or more concurrent clients

The GPU regression workflow (`gpu.yml`) was not run on `release/v0.9.2`. The fix
below was run on one GPU host: 1x A100-SXM4-80GB, 24 vCPU, PostgreSQL 16.15, cuVS
26.04 built with SDK patches 0001-0004, 0006 and 0007, 999,000 x 768 float32
vectors, L2, `LIMIT 10`, pgbench in prepared mode, 30 s per run, one run per client
count unless noted. With a `cagra` index, `cuvs.k = 100` and
`cuvs.cagra_batch_wait_us = 200`, the source of 0.9.1 plus the version bump
(`dfdce616`) aborted 14 and 11 of 64 clients (two runs) and 461 of 512; the source
of this release aborted none at 64, 128, 256 and 2048 clients. With a `flat` index,
`cuvs.k = 10` and `cuvs.bf_batch_wait_us = 200`, `dfdce616` aborted 4 of 64 clients
and this release none at 64 and 256.

### Fixed

- With a CAGRA or brute-force micro-batch window (`cuvs.cagra_batch_wait_us` or
  `cuvs.bf_batch_wait_us` > 0) and 64 pgbench clients, some statements failed with
  `GPU daemon unavailable after planning` while the daemon was running. A batch
  releases all its waiters at once, every request opens a new connection, and the
  daemon's listen backlog of 32 filled up. A backend whose `connect()` waited for a
  slot and received a signal failed with `EINTR`, because the socket's send timeout
  keeps the kernel from restarting the call. PostgreSQL 15 and later backends can receive
  `SIGALRM` while busy: the idle stats-flush timeout (10 s) is armed when a backend
  goes idle and is not disarmed when the next query starts (`postgres.c`, "we don't
  disable the timeout below"). Every `connect()` now waits in 250 ms slices and
  retries after a signal or an expired slice within the call's timeout (30 s for a
  search), and checks for a pending cancel or termination after each attempt.
  `cuvs_ipc_search`, which CAGRA and flat index scans use, then reports a canceled
  query; the other calls (filtered, streaming, transient brute-force, IVF-PQ and
  batch search, builds) end the connect as before with their connect-failure status.
  A connect that finally fails is logged with its `errno` (`[cuvs_ipc] connect to
  ... failed`; a missing or stale socket stays at debug level). The daemon listens
  with a backlog of 1024, which shortens the wait but is not the fix; the kernel caps
  it at `net.core.somaxconn`, and the daemon logs a warning at startup when that cap
  is below one batch (256). The scan errors no longer say that the breaker is open
  (`retry will use CPU while breaker is open`): the per-backend breaker opens only
  after `cuvs.circuit_breaker_threshold` consecutive failures, and the errors now say
  so. The UNAVAILABLE error reads `GPU daemon unavailable after planning; connecting
  to the daemon socket failed`, and its HINT no longer says that the daemon crashed.
  The protocol-mismatch error, which non-scan paths raise too, drops the breaker
  clause. When `make_shm_key` fails, the plain, batch, filtered, streaming
  brute-force and IVF-PQ search calls no longer pass an uninitialized name to
  `shm_unlink`. The retry is covered by a Linux unit test against a full
  backlog. (#224)

### Upgrading

- Build the release from its tag, install the extension and the daemon together
  (`make install` and `make install-server`), restart PostgreSQL and then the
  daemon, and run `ALTER EXTENSION pg_cuvs UPDATE TO '0.9.2';` in each database
  (`SELECT extversion FROM pg_extension WHERE extname = 'pg_cuvs'` shows `0.9.2`
  afterwards). The upgrade script changes no SQL object, and the IPC protocol is
  the one of 0.9.1. The connect retry is in the extension and the larger listen
  backlog is in the daemon. The steps and the restart order are in
  `docs/playbooks/release-upgrade.md`.

## [0.9.1] - 2026-11-15

Faster HNSW import, resident NN-descent builds, a WAL fix and two CAGRA SDK patches

The GPU regression workflow (`gpu.yml`) was not run on `release/v0.9.1`; the GPU
measurements below are the ones named in each entry.

### Added

- `pg_cuvs_hnsw_connectivity_status(regclass)` and a `connectivity` object in
  `pg_cuvs_hnsw_build_info()`: a snapshot, taken when an HNSW index is built, of
  structural reachability from the entry point, level-0 reachability and the number
  of weakly connected components. It is opt-in: `SET cuvs.hnsw_connectivity_check =
  on` (bool, default `off`, USERSET) before `CREATE INDEX` or `REINDEX`. A build with
  the setting off records `{"status":"disabled",...}`, which differs from
  `not_recorded` of an index built before the snapshot existed. It is a build
  snapshot, not live graph integrity: INSERT, DELETE, VACUUM and entry-point changes
  do not update it, structural reachability does not guarantee recall at a finite
  `ef_search`, and rows that the check finds unreachable are not recovered by search
  (#203 stays open for that). The check changes no edge, seed or search result, and a
  check that cannot finish does not fail the build. One that needs more than
  `maintenance_work_mem` continues in an unlinked file under `base/pgsql_tmp` and is
  unavailable under a finite `temp_file_limit`. Cost on one A100-SXM4-80GB over a
  999,000 x 768 fp32 heap with `build_algo='ivf_pq'`: `CREATE INDEX` took 25.41 to
  25.95 s with the setting off (five runs, median 25.60 s) and 27.45 to 27.74 s with
  it on (four runs, mean 27.59 s, of which the check is 2.26 to 2.28 s); the
  unchanged `main` took 25.60 to 25.70 s (four runs). recall@10 at `ef_search` 40 and
  160 was 0.9667 and 0.9948 off and 0.9675 and 0.9947 on; two builds of the same
  index differ from each other, so this is not a claim of identical results. With
  `build_algo='nn_descent'` the same setting applies: 34.46 s off, 36.56 s on, 34.32 s
  on unchanged `main`, one run each, recall not measured. A graph file larger than the
  page cache was not measured. Native GPU runs on four inputs of 1.0 to 2.2 million
  rows passed, made with the check always on before the setting existed, and were not
  repeated on the final code. (#208)
- `build_algo='nn_descent'` for `CREATE INDEX ... USING pg_cuvs_hnsw` builds a
  resident NN-descent base graph and never falls back to another builder. It rejects
  fewer than 16 rows, an effective intermediate degree above 1024, non-finite input
  and input whose conservative FP32 distance bound overflows. The base dtype is FP32
  when the dimension is 16 or less, an element exceeds the half range, or the
  resident IVF-PQ norm bound reaches 65504, and FP16 otherwise. L2 builds feed
  NN-descent a column-centered copy (mean accumulated in float64) so that a common
  offset does not destroy the neighbour order; stored vectors and search distances use
  the original rows. The build receipt is policy v3 with an NN tail, and the HNSW
  op 23 payload is v6: deploy the extension and the daemon together. GPU check, made
  after the merge message was written, on one A100 80GB PCIe VM: `CREATE INDEX ...
  USING pg_cuvs_hnsw (embedding vector_l2_ops) WITH (build_algo='nn_descent',
  ef_construction=64, mode='hnsw')` over a 999000 x 768 fp32 heap took 40.8 s (one
  run) and gave recall@10 0.7905, 0.9850 and 0.9953 at `ef_search` 10, 80 and 160;
  with `ef_construction=128` (one run, a profiler attached) 49.4 s and 0.7584,
  0.9812 and 0.9949, a lower recall at small `ef_search` than at 64 that is not
  explained yet (#209). The binary was built from commit `09de6aef` with a cuVS SDK
  of patches 0001 to 0007 (`libcuvs.so` SHA-256 `ceda5af3...`). That commit has the
  source files of the merged code (the head of the merged branch has the tree of the
  merge commit and differs from `09de6aef` in tests and documentation only); the
  merged commit itself was not rebuilt. (#211)
- SDK patch 0005 (resident NN-descent upper levels) is tracked in
  `infra/cuvs-patches`. The runtime marker that the daemon requires now ends in the
  SHA-256 of the three patched files, so for `build_algo='nn_descent'` with a GPU
  hierarchy an SDK build with the old marker is rejected and must be rebuilt. The
  recipe builds against a copy of the installed RAFT patched by `raft/0001` and with
  `BUILD_MG_ALGOS=ON` (`infra/cuvs-patches/prepare-raft-prefix.sh`,
  `scripts/prepare-patched-cuvs-source.sh`). (#211)
- The Tier 1 CI job runs `make test-hnsw-converter` (fixtures of the HNSW page
  writers, the node-location table and the source-less import). No workflow ran it
  before. (#210)
- The Tier 1 CI job runs `make test-k3-digest`: `CREATE INDEX` on a live backend
  against a scripted fake daemon (daemon failure, daemon `CANCELED`, success, a
  held RPC with `statement_timeout`, a client lost during the RPC), checking the
  digest LOG line count, the digest against SHA-256 of the inserted rows and the
  build error. The unit-test step has a 20 minute limit and the digest step 10. (#214)
- Unit tests: `test-hnsw-digest` (in `test-unit`); the read windows of the
  source-less import against direct reads under injected EIO, EINTR and short
  reads; idle-work cases in `test-hnsw-build-ipc` that are ordered by flags instead
  of sleeps and fail after 10 s with a named condition instead of hanging.
  (#214, #215)
- The CPU CI job runs `make test-source-checks`: the HNSW route source checks and
  their mutation scripts, which no workflow ran before. Two of the checks had gone
  stale on `main` (one expected an order of calls that a later change had renamed,
  one read a commit that a depth-1 checkout does not have) and were repaired, each
  with a planted defect that must turn it red. (#218)
- Release process: `CHANGELOG.md`; the "Branches and releases" rules in
  `CONTRIBUTING.md`; CI runs on `release/**` branches; the `Release draft` workflow
  creates a draft GitHub release from a `vX.Y.Z` tag and refuses a tag that is not
  on `release/vX.Y.Z` or whose version files or changelog section do not match
  (`scripts/release-check.sh`, `scripts/release-notes.sh`, tested by
  `test/release/test_release_scripts.sh`).
- CI refuses a pull request that edits, renames or deletes an SQL script of a
  version below `default_version`, and any SQL script change into a release branch
  (`scripts/check-sql-frozen.sh`, tested by `test/release/test_sql_frozen.sh`).

### Changed

- Extension version 0.9.1. `sql/pg_cuvs--0.9.1.sql` is the 0.9.0 install script plus
  `pg_cuvs_hnsw_connectivity_status()`, which `sql/pg_cuvs--0.9.0--0.9.1.sql` adds
  too and which is the only SQL object it changes; the two 0.9.0 scripts are
  frozen. Object-store manifests are stamped with the
  new `PG_CUVS_VERSION`; a manifest with another pg_cuvs version logs a version
  drift warning and loads, and only a cuVS version mismatch rejects an artifact.
  `make docs-contract-check` reads the version from `pg_cuvs.control` and checks
  that every `sql/pg_cuvs--*.sql` is in the Makefile `DATA` list. (#219)
- Source-less HNSW import (`CREATE INDEX ... USING pg_cuvs_hnsw`), four changes
  that leave pages, page order and WAL records as they were. Timings are from one
  A100-SXM4-80GB VM (24 vCPU, 113 GiB RAM) with `build_algo='ivf_pq'`,
  `ef_construction=128`, `shared_buffers` 32GB, `maintenance_work_mem` 8GB and 11
  parallel maintenance workers, over a 999000 x 768 fp32 heap, with cuVS 26.04
  patches 0001 to 0004, 0006 and an earlier form of 0007 held fixed (the absolute
  times need that SDK). Medians of three runs with min to max in parentheses,
  except where one run is stated; the daemon and PostgreSQL were started fresh for
  every run. On the 10,000 official queries recall@10 stayed in the run-to-run range
  (0.966 to 0.968 at `ef_search` 40, 0.994 to 0.995 at 160).
  - (#210) Node locations that follow the regular page layout are computed instead of read
    back through a four-page cache. Replaying the access order of the import gave
    64,935,002 lookups with 56,497,735 cache misses, about 462 GB of 8 KB read
    requests against a table of about 8 MB. One run on a diagnostic build: import
    of the data pages 48.57 s to 11.25 s, `CREATE INDEX` 81.67 s to 44.27 s, the same
    3,588,907,769 bytes of WAL. Any row that does not match the layout turns the
    computation off for that table and the old path serves it; for graphs with
    hierarchy the computation switched off, so they take the old path and gain
    nothing from this change.
  - (#213) Data pages are added to the relation in groups of up to 32 buffers
    (`ExtendBufferedRelBy()`, PostgreSQL 16 and later) instead of one block per
    call. `CREATE INDEX` 33.150 s (32.77 to 33.36) to 30.004 s (29.94 to 30.08); the
    import after the daemon reply 14.105 s to 11.130 s. A batch holds up to 32 extra
    buffer pins. Not run on a PostgreSQL build with assertions, not through crash
    recovery.
  - (#214) The input digest (the SHA-256 LOG line that binds a build to its input) is
    computed from the vectors spool file while the backend waits for the daemon,
    not inside the heap scan. Against the code before the read windows below:
    `CREATE INDEX` 30.145 s (29.99 to 30.77) to 28.145 s (27.99 to 28.70); heap scan,
    spool and preflight 8.982 s to 6.882 s; the daemon job did not change. The
    value and the text of the LOG line are unchanged, but it is now printed after
    the daemon reply, an interrupt or an error before the RPC no longer prints it,
    and if rereading the spool fails after a successful daemon build `CREATE INDEX`
    aborts and the GPU build time is lost. The gain depends on the CPU (about 2 s
    here, on a VM with SHA instructions).
  - (#215) Level-0 fields, upper-level records and TIDs are read through fixed 1 MiB
    windows instead of one `pread` each. Against the same baseline: `CREATE INDEX`
    27.739 s (27.58 to 27.94), together with the digest change 25.608 s (25.58 to
    25.74); `pread` calls of the backend 9,991,134 to 7,537; bytes read by the backend
    3.64 GB to 6.73 GB (9.80 GB with the digest change).
- SDK patch 0007 (CAGRA prune, #216): at row degree 256 with 32-bit IDs the rank scan of
  `kern_prune` is replaced by a binary search on a sorted index in shared memory;
  every other degree keeps the old kernel. On the A100-SXM4-80GB, standalone
  `cagra::build` of a 999000 x 768 corpus, median of three interleaved runs: 15.60 s
  without the prune change, 8.92 s with this patch (9.15 s with an earlier form).
  Byte equality of the detour counts with the unpatched kernel in 52 cases and
  `compute-sanitizer` on a small suite were checked. An end-to-end `CREATE INDEX`
  with exactly this patch and an nsys trace of the new kernel were not.
- Project skills for coding agents moved from `.claude/skills` to `.agents/skills`;
  `.claude/skills/<name>` are relative symlinks. Development tooling only. (#217)

### Fixed

- The connectivity check of #208 answers PostgreSQL's ordinary interrupts (such as a
  memory-context log request) with `CHECK_FOR_INTERRUPTS()` instead of treating any
  pending interrupt as a cancel, which had discarded a valid observation as
  `unavailable`; a real cancel, timeout or backend termination returns PostgreSQL's
  error. `posix_fallocate` of its file workspace retries on `EINTR` with the backend's
  signals blocked, and the workspace is released on error paths. The earlier
  behaviour was in the revision of that change before it merged, not in a release.
  (#208)
- On macOS the backend closed its copy of the HNSW build owner descriptor right
  after sending it with `SCM_RIGHTS`; while the message was in flight the daemon
  could read EOF and treat a live build as cancelled (`test-hnsw-build-ipc` failed
  in about 5% of runs at that commit and 23% at `ae818ad0`; none in Linux 6.8 arm64
  runs). The backend now keeps the descriptor until the reply. (#211)
- The HNSW page writers (#212; `write_elem_page()`, `write_elem_pages_packed()`, both
  metapage writers and the source-less publisher) changed a shared buffer, called
  `MarkBufferDirty()` and wrote the WAL record outside one critical section, which
  PostgreSQL requires, and built page contents that can `ereport` directly in the
  locked buffer. Pages are now built in private memory and published through one
  helper that runs the copy, `MarkBufferDirty()` and `log_newpage_buffer()` inside
  `START_CRIT_SECTION()`/`END_CRIT_SECTION()`; the unit fixtures assert it. No
  corruption or crash caused by this was observed. The change was not run on a
  PostgreSQL build with assertions, and replaying the WAL it writes was not tested.
- SDK patch 0006 (#216): with refinement disabled, the CAGRA kNN-graph builder passed IVF-PQ
  search rows to the graph writer and the pruning step, which read each position as
  the neighbour's rank, but the select returns a different order on its warp-select
  path (K up to 256) than on its radix path (K above 256). A build with intermediate
  degree 256 (K = 257) consumed unordered rows. The patch sorts each row; the
  recipe also applies the RAFT `select_k` key bit width patch that the validated
  binaries used. On a 999000 x 768 fp32 corpus with intermediate degree 256,
  recall@10 at `ef_search` 10 over 10,000 queries went from 0.53653 to 0.84139 in
  one build configuration and from 0.62018 to 0.93995 in another.

### Upgrading

- Build the release from its tag, install the extension and the daemon together
  (`make install` and `make install-server`), restart PostgreSQL and then the
  daemon, and run `ALTER EXTENSION pg_cuvs UPDATE TO '0.9.1';` in each database
  (`SELECT extversion FROM pg_extension WHERE extname = 'pg_cuvs'` shows `0.9.1`
  afterwards). The upgrade script adds one function, `pg_cuvs_hnsw_connectivity_status(regclass)`. The steps and the
  restart order are in `docs/playbooks/release-upgrade.md`. The HNSW op 23 payload
  is v6, so an extension and a daemon of different builds do not work together.
- 0.9.0 was never tagged and its scripts changed in place until this release. A
  database that got `pg_cuvs` 0.9.0 from a development build may hold a catalog
  that differs from the final 0.9.0 scripts, and `ALTER EXTENSION ... UPDATE`
  does not repair it: a database installed from the first 0.9.0 commit
  (`4e5d25f3`) and updated to 0.9.1 still lacked 12 of the 35 `pg_cuvs*` functions
  that a fresh 0.9.1 database has. For such a database, note the definitions of its
  pg_cuvs indexes (`SELECT indexdef FROM pg_indexes WHERE indexdef ~ 'USING (cagra|flat|ivfpq|pg_cuvs_hnsw)'`),
  run `DROP EXTENSION pg_cuvs CASCADE` (it drops those indexes), `CREATE EXTENSION
  pg_cuvs`, and run the noted `CREATE INDEX` statements again, instead of updating
  in place. The same sequence on that database gave a function list equal to the
  fresh database's and a `cagra` index that the planner used (checked on the CPU
  reference build, PostgreSQL 16.15).
- The cuVS SDK is built from `infra/cuvs-patches`. With `build_algo='nn_descent'`
  and a GPU hierarchy (`mode='hnsw'`) the daemon refuses the build unless the
  library exports the marker of patch 0005 (`src/cuvs_wrapper.cu`, the
  `hnsw_sdk_marker_verified("pgcuvs_hnsw_resident_nn_upper_patch_id", ...)` check).
  Patch 0005 itself refuses an upper level only when it does not fit the base FP16
  precision (the dimension is 16 or less, or a value is non-finite or beyond the half
  range: `RAFT_EXPECTS(dim > 16 && !nn_input_needs_fp32(...))` in
  `infra/cuvs-patches/0005-hnsw-resident-nn-upper.patch`) or, for L2, when non-finite
  values prevent centering. Other build algorithms are unchanged. To get the CAGRA
  row-order fix (0006) and the faster prune (0007), rebuild the SDK with
  `infra/cuvs-patches/build-patched-cuvs.sh`.
