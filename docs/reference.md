# pg_cuvs Reference

> **Current-state reference (SSOT)** for the user-facing surface: index access methods, search
> modes, GUCs, reloptions, SQL functions, and observability views. How the pieces fit together is
> in [ARCHITECTURE.md](../ARCHITECTURE.md); the rationale behind each is in
> [design/decisions.md](../design/decisions.md). Source-checked against `src/pg_cuvs.c` and
> `sql/pg_cuvs--0.9.0.sql` at HEAD `ae818ad` (extension version 0.9.0; source review only).
> The current install script `sql/pg_cuvs--0.9.6.sql` starts with the 0.9.5 catalog and
> appends the `0.9.6` changes (identical to `sql/pg_cuvs--0.9.5--0.9.6.sql`).
> `test/sql/upgrade_path.sql` compares the upgrade chain with a fresh install.

---

## 1. Index access methods

pg_cuvs registers four index AMs. All reuse pgvector's `vector` type and operators
(`<->` L2, `<=>` cosine, `<#>` inner product) via opclasses `vector_l2_ops` (default),
`vector_cosine_ops`, `vector_ip_ops`.

| AM | Create | Tuning (reloptions) | Served by | Storage / sidecars |
|----|--------|---------------------|-----------|---------------|
| `cagra` | `CREATE INDEX i ON t USING cagra (col vector_l2_ops)` | `graph_degree`, `intermediate_graph_degree`, `build_algo`, `index_dir` | GPU daemon | `.cagra`, `.tids`, (`.vectors`, `.delta`, `.tombstone`, `.xlog`, `.pair`, `.absorbed`, `.stale`, `.shards`, `.sNNN.cagra`, `.relfilenode`) |
| `flat` | `CREATE INDEX i ON t USING flat (col vector_l2_ops) WITH (precision='float16')` | `precision`, `index_dir` | GPU daemon | `.tids`, `.vectors` (no `.cagra` graph) |
| `ivfpq` | `CREATE INDEX i ON t USING ivfpq (col vector_l2_ops)` | `n_lists`, `pq_bits`, `pq_dim`, `index_dir` | GPU daemon | `.ivfpq`, `.tids`, `.vectors`, `.relfilenode` (plus a block-zero refill policy page after `TRUNCATE`) |
| `pg_cuvs_hnsw` | `CREATE INDEX i ON t USING pg_cuvs_hnsw (col vector_l2_ops) WITH (source='my_cagra', mode='nsw')` | `source`, `mode`, `m`, `ef_construction`, `build_algo` | **pgvector** (CPU) | pgvector-format pages in this index's PostgreSQL relation; optional `.hnsw` hnswlib conversion sidecar, not the index storage |

**IVF-PQ writes.** A current IVF-PQ build rejects INSERT, COPY and any UPDATE
that adds an index entry with SQLSTATE `0A000`, including NULL vectors.
After `TRUNCATE`, these writes refill the heap. PostgreSQL ranks visible rows
exactly on the CPU until `REINDEX` replaces the index and restores the write lock.

| State | Sharded CAGRA | IVF-PQ |
|---|---|---|
| Current build, including after rolling back a TRUNCATE of that build | Reject | Reject |
| After TRUNCATE, before REINDEX | Accept, exact heap search | Accept, exact heap search |
| Current again after REINDEX | Reject | Reject |
| Empty CREATE or empty rewrite, missing or incompatible build record, or a daemon refusal without TRUNCATE | Reject | Reject |

**Refill limits.** Sharded CAGRA and IVF-PQ record a TRUNCATE in block zero of a new index
file owned by the current subtransaction (allocating a new relfilenode even when PostgreSQL
invokes an in-place truncate after `ALTER TABLE ... SET TABLESPACE`). With `pg_cuvs` in
`shared_preload_libraries`, rolling back TRUNCATE or a savepoint restores the previous
file and write policy.

**Known limit without `shared_preload_libraries`.** When `pg_cuvs` is not preloaded, the
first TRUNCATE of a new session loads the library after PostgreSQL has already decided to
empty the old index file in place. This happens when the same transaction first gave the heap
a new relfilenode (for example `ALTER TABLE ... SET TABLESPACE`, then `TRUNCATE`, then
`ROLLBACK` or `ROLLBACK TO SAVEPOINT`). pg_cuvs cannot read the old policy page before it is
erased, so the rollback is not guaranteed to restore it. Two outcomes are possible, and they
differ in safety:

- **Sharded CAGRA that was write-locked without a manifest (an empty CREATE INDEX or an
  empty REINDEX): unsafe direction.** The lock can be lost, so `INSERT`, `COPY` and
  non-HOT `UPDATE` are accepted although the rolled-back TRUNCATE never committed.
- **IVF-PQ that was in the refill state: safe direction.** The refill permission can be
  lost, so those writes fail with `0A000` until `REINDEX`.

In both cases the index stays non-current and searches rank the heap exactly. No wrong
answers result. Add `pg_cuvs` to `shared_preload_libraries` (or run `LOAD 'pg_cuvs'` at the start
of the session) to get the guaranteed behavior. PostgreSQL itself empties the indexes of
ordinary access methods in this sequence (`ALTER TABLE ... SET TABLESPACE`, `TRUNCATE`,
`ROLLBACK` in one transaction), so avoid it for any index. This limit is documented, not fixed.
The behavior is pinned by `test/truncate_write_ondemand.py` (cases `lim-*`). An empty CREATE INDEX,
an empty REINDEX, an empty CLUSTER/VACUUM FULL/ALTER TABLE rewrite, a missing build record,
or a rolled-back rebuild of an ordinary read-only index grants no permission to write. A
TRUNCATE performed by an older version has no marker. Before downgrading, run `REINDEX` on
each IVF-PQ index still in the refill state (including while the table is empty, which also
clears block zero). Sharded CAGRA also records its write lock in block zero. Before using a
library that predates these pages, replace sharded indexes with single-GPU indexes or drop
and recreate them on the target version. Older libraries can interpret a policy page as
page-format CAGRA storage (on `CUVS_PAGE_FORMAT=0` builds, both searches and `VACUUM` can
fail with `0A000` until `REINDEX`). The marker does not add MVCC
support to GPU storage. For an untyped vector column, enforce consistent dimensions
during refill or the subsequent REINDEX can fail.

HOT updates, DELETE, VACUUM, and searches work. Rows that fail a
partial index's predicate do not reach the index. Load rows before creating an
IVF-PQ index. `REINDEX INDEX` rebuilds it from existing rows. For ongoing writes,
either replace the `ivfpq` index with a single-GPU CAGRA index, or build a
replacement CPU-served pgvector `ivfflat` index with
[`pg_cuvs_build_ivfflat(...)`](#5-sql-functions) and then `DROP INDEX` the
existing `ivfpq` index. Calling `pg_cuvs_build_ivfflat(...)` creates an
additional `ivfflat` index (storing the input type's original datum, not PQ
compression) and does **not** drop the `ivfpq` index; the current IVF-PQ build still
rejects writes with `0A000`. Concurrent CREATE INDEX or REINDEX
can fail with the same SQLSTATE if PostgreSQL needs to add a tuple while
validating the new index. A committed non-empty `REINDEX INDEX` removes
any obsolete `.tombstone` sidecar. Rolling back `REINDEX INDEX` on the same
heap — at top level or via `ROLLBACK TO SAVEPOINT` — restores the prior IVF-PQ
generation and its `.tombstone` sidecar immediately in the transaction or
subtransaction abort callback (when PostgreSQL and the daemon run as different
OS users, PostgreSQL restores `.tombstone` at abort and the daemon completes
recovery on next access; a second active `REINDEX` of the same index in one
transaction raises `0A000`).

**IVF-PQ unsupported and fallback paths.** Operations that require a single-GPU
CAGRA graph report why an `ivfpq` index cannot take that path:

| Path | Behavior on an `ivfpq` index | Message / SQLSTATE |
|---|---|---|
| `cuvs_filtered_knn` | ERROR `0A000` | `pg_cuvs: filtered search is not supported for IVF-PQ index "..."`; the HINT recommends `USING cagra` |
| Filtered `WHERE ... ORDER BY ... LIMIT`, RLS | Ordinary index scan with PostgreSQL heap recheck/post-filter (or Seq Scan); the filtered and transient brute-force CustomScans are not offered | Answers through the table or ordinary index scan; if post-filtering exhausts the initial `cuvs.k` GPU shortlist, runtime continuation ranks the remaining visible rows exactly, after the already emitted shortlist |
| `pg_cuvs_hnsw` `WITH (source = '...')` or `pg_cuvs_build_hnsw` | ERROR `0A000` | `pg_cuvs_hnsw: source "..." is an IVF-PQ index, not a cagra index` (or `pg_cuvs_build_hnsw: ...`); the DETAIL explains that IVF-PQ has no CAGRA graph |
| `pg_cuvs_compact`, and VACUUM's compaction | NOTICE, once per call or VACUUM; not compacted in place | `pg_cuvs: IVF-PQ index "..." is not compacted`; the HINT is `REINDEX INDEX ...` |
| `cuvs.search_more` | Normal IVF-PQ search answers; `EXPLAIN ANALYZE` shows `Extra Reason: ivfpq`; NOTICE once per backend | `pg_cuvs: cuvs.search_more is not used for IVF-PQ index "..."` |
| `pg_cuvs_load`, `pg_cuvs_unload`, `pg_cuvs_pin`, `pg_cuvs_unpin` | Supported via the legacy daemon sidecar path (`.ivfpq`, `.tids`, `.vectors`, `.vcrc`); unaffected by `CUVS_PAGE_FORMAT=1` builds | Returns `"loaded"`, `"unloaded"`, `"pinned"`, `"unpinned"` |
| Reload failure during search (VRAM admission rejection, missing/corrupt `.ivfpq`, daemon unavailable) | ERROR `53200` with admission DETAIL/HINT on VRAM rejection, `55000` with `REINDEX` HINT when not loaded/missing, `08006` when daemon is unavailable | Matches the CAGRA runtime failure SQLSTATEs instead of reporting `XX000` `NOT_FOUND` |

**IVF-PQ exact rerank (`.vectors` + `.vcrc` sidecars).** Building an `ivfpq`
index writes a raw float32 `.vectors` sidecar (same checksummed header format as
`flat`/`cagra`) and a per-row CRC32 sidecar `.vcrc` (`4` bytes/row) alongside
`.ivfpq` and `.tids` (disk overhead `N × dim × 4 + N × 4` bytes, zero extra GPU
VRAM). Failure to write `.vectors` or `.vcrc` fails the build with
`PERSIST_FAILED` rather than silently leaving the index without exact rerank.
At search time, when `cuvs.ivfpq_exact_rerank` is `on` (default) and
`.vectors`/`.vcrc` pass generation, `.ivfpq` content-tag, and per-row CRC32
verification, the daemon
reads the `cuvs.k` candidate rows with `pread()`, recomputes exact
double-precision distances (L2, cosine, and inner product), and sorts the
shortlist. Because daemon double accumulation and `pgvector` SIMD float32
accumulation can differ by floating-point rounding on near-ties (or under inner
product cancellation), the PostgreSQL AM lazily re-sorts only adjacent
candidates whose Higham/Cauchy-Schwarz error intervals overlap (or the full
shortlist when the daemon flags cancellation/range overflow) using the query's
actual SQL distance operator (`<->`, `<#>`, `<=>`) under the scan snapshot —
guaranteeing strict SQL distance order with zero extra heap reads when distances
are well-separated and without triggering runtime continuation past `cuvs.k` on
`LIMIT <= cuvs.k`. Plain column indexes, `pgvector` distance operators, and
expression indexes using only `LEAKPROOF` functions always run this SQL
tie-resolution and heap rerank; if an expression index invokes any
non-`LEAKPROOF` function while RLS is enabled on the table or the caller is not
the table owner, the backend skips expression evaluation (returning daemon
`.vectors` exact order when valid, or approximate PQ order with a `WARNING`
when `.vectors` is missing/corrupted; the same approximate-order `WARNING`
applies to non-heap table access methods without usable `.vectors`). Set `cuvs.ivfpq_exact_rerank = off` to skip both daemon-side and heap-side rerank and return raw PQ approximate distances and order. Existing `ivfpq` indexes built before this change lack `.vectors`/`.vcrc`, and damaged sidecars fail header/CRC verification; while `cuvs.ivfpq_exact_rerank = on`, the PostgreSQL backend automatically reranks all `cuvs.k` candidates from the heap under the scan snapshot using the SQL distance operator so answers stay in exact SQL distance order. On the first such query per backend, PostgreSQL emits a `WARNING` advising `REINDEX INDEX` (distinguishing missing `.vectors` from corrupted/unreadable `.vectors`), the daemon logs a rate-limited `WARN`, and `pg_cuvs_index_status()` reports `exact_rerank_available = false`, incremented `exact_rerank_fallback_count`, and `last_rerank_fallback_reason` (`'missing_vectors'`, `'header_mismatch'`, `'body_corrupt'`, or `'io_error'`; `not_resident` enumeration scans only the daemon's `--index-dir` for all index kinds, while resident `ivfpq` entries check their own `index_dir`). Note that heap-reranking high-dimensional TOASTed vectors (such as 768-dim embeddings) reads up to `cuvs.k` heap/TOAST tuples per query and can increase latency and `shared_buffers` pressure after an upgrade until `REINDEX INDEX` creates `.vectors`/`.vcrc`.

**Vector dimensions.** For a column declared as `vector` with no dimension,
`cagra`, `flat`, and `ivfpq` infer the dimension from the first live,
non-NULL vector visited during the index build. For a partial index, only
rows satisfying its predicate participate. A different dimension aborts
`CREATE INDEX` or `REINDEX` with SQLSTATE 22000. The error names the table
and index, both dimensions, and the index TID (which can be the root of a
HOT update chain). In an extension built with the experimental page format,
page-format and expression `cagra` builds report a mixed dimension with
their own error. For `cagra` and `flat`, inserts into the index and updates that insert a new index
entry, must match the dimension of its current build. When the index has no
current build (after `TRUNCATE`, a build with no eligible vectors, a rolled-back
heap-rewriting `REINDEX`, or any other state `pg_cuvs_build_identity_status()`
reports as not current), inserts are not checked and searches use the heap
until the next nonempty `REINDEX`. Use `vector(n)` to enforce a fixed
dimension at the table boundary.

Earlier releases could build an index over mixed dimensions and silently
omit rows. Upgrading does not repair those indexes. For example, audit an
untyped column named `embedding` as follows, adding the index predicate to
the `WHERE` clause for a partial index:

```sql
SELECT vector_dims(embedding), count(*)
FROM items
WHERE embedding IS NOT NULL
GROUP BY 1;
```

Review and correct rows with the unintended dimension. Where the entire
column uses a single dimension, consider declaring it as `vector(n)`. Run
`REINDEX INDEX` to rebuild the affected index after correcting the data.
A manual or automatic concurrent rebuild of a mixed-dimension index can
fail with 22000 until the data is corrected. If auto-compaction retries the
build, pause it while repairing the data. Inspect `pg_index.indisvalid` and
remove any invalid temporary `_ccnew` indexes left by the failed attempt
before retrying.

`flat` is the first-class exact GPU brute-force AM (ADR-073, extension v0.4.0). It builds only a
`.tids` + `.vectors` store — no CAGRA graph — so the build is O(N) copy rather than graph
construction. The AM forces brute-force search over the stored corpus regardless of `cuvs.search_mode`. With `float16`, corpus and query quantization can change float32 top-k ordering; see the precision reloption below. Freshness uses the same delta/tombstone mechanism as `cagra`
(INSERTs append to `.delta`, merged at search time). The planner picks `flat` via its own cost
function: when the hardware profile is fully probed and `cuvs.enable_phys_cost` is on, cost is the
ADR-075 physical model (§ Cost model & hardware profile); otherwise it falls back to the legacy
constants (`CUVS_FLAT_STARTUP_COST=50`, vs `CUVS_STARTUP_COST=1000` for cagra). These are cost inputs, not a guarantee that small tables use `flat`; compare candidates with `EXPLAIN` for the target query and statistics. DROP removes `.tids` + `.vectors` and releases VRAM. The index is
restart-durable: `.vectors` is reloaded on daemon restart. Use `flat` for read-heavy, stable
corpora that require exhaustive search; use `cagra`/`ivfpq` for approximate search at large N.

> **Deprecated:** `SET cuvs.search_mode = 'brute_force'` on a `cagra` index was the previous way
> to get GPU exact BF. It still works (ADR-039) but is deprecated. `USING flat` is the
> first-class replacement: independent AM, honest build semantics, dedicated cost routing. The GUC
> path couples an exact-BF workload to an unnecessary graph build and cannot be independently cost-
> calibrated by the planner.

> For an unsharded legacy `cagra` index, an INSERT that extends the graph or a VACUUM
> that compacts it invalidates the resident brute-force cache (#237, #239). Before
> saving the changed graph, the daemon removes its old `.vectors` sidecar. Searches
> that require that sidecar report an error until it is rebuilt. This
> includes index scans and `pg_cuvs_batch_search` in `brute_force` mode, and
> `cuvs_filtered_knn` with a NULL filter. Use `REINDEX` to rebuild the sidecar.
> An experimental page-format CAGRA index has no `.vectors` sidecar and returns
> results instead of this error after an INSERT and, with native fold
> (`PGCUVS_BETA3A_GPU_FOLD=1`), after a fold or a compaction; see the
> page-format note under the SQL functions.

> If a legacy CAGRA compaction fails to save or remove its tombstones, an
> INSERT that would extend that resident index reports SQLSTATE `40001`.
> Complete compaction, then retry the transaction.
> If the tombstones disappear before their rows are removed, or the daemon
> shuts down with those rows still in the resident graph, the index is marked
> stale. Use `REINDEX` to restore GPU searches and writes to the graph.

**NULL query vector.** A `cagra` / `flat` / `ivfpq` index scan cannot answer
`ORDER BY col <-> NULL` — there is no vector to search with — so it raises
`ERROR 0A000 (feature_not_supported)` rather than returning zero rows. A literal
`<-> NULL::vector` never reaches the scan (the operator is strict, so it const-folds
and the query is answered by the heap); a NULL bound to a parameter under a generic
plan does, and is where the error surfaces (#150).

### Transient no-index GPU brute-force (`cuvs.gpu_bruteforce`)

When `cuvs.gpu_bruteforce = on`, the planner routes a no-index single-table
`ORDER BY veccol <-> q LIMIT k` query to a transient GPU exact brute-force Custom Scan node named
`CuvsTransientBF` — no index required. This is the W1 counterpart to `USING flat` (W2 resident
index): use it when write velocity or always-fresh semantics make maintaining a flat index
impractical.

Key properties:
- **Exact** (recall@k = 1.0) and **always fresh** — scans the live heap under the query snapshot
  every call; no delta or tombstone logic needed.
- **Filter-first**: WHERE clauses are applied before the GPU handoff, not post-filtered.
- **Exec-time parameter binding**: `ORDER BY col <-> $1 LIMIT k` parametrized queries are NOT
  downgraded to approximate search. A NULL bound to that parameter raises
  `ERROR 0A000 (feature_not_supported)` rather than returning zero rows — there is no vector to
  search with, and B stands in for a seqscan, so a silent empty result would read as "every row
  was scanned and none matched" (#156). Same contract as the index scans above (#150).
- **Fires only for the bounded shape**: single base relation (no join), no OFFSET, no GROUP
  BY/DISTINCT/HAVING/window, a plan-time Const LIMIT in 1..100000, single distance ORDER BY key.
  Any other shape falls back to seqscan. The planner keeps `Limit → Sort → CustomScan` (no
  pathkeys claimed).
- **Host cap** (`cuvs.gpu_bruteforce_max_mb`, default 2048): if the per-query corpus materialized
  on the host exceeds this limit, the query fails closed with a clear ERROR rather than silently
  falling back.
- **Non-evicting VRAM admission**: the daemon never evicts a resident `flat` or `cagra` index to
  make room for a transient corpus. If the corpus exceeds the VRAM budget the daemon returns
  `OOM_FALLBACK` and the backend raises an ERROR; no crash.
- **Write cost zero** (no index to maintain). Read cost is paid per query: heap scan + detoast +
  H2D transfer every call. For read-heavy stable corpora, `USING flat` (W2) is more efficient.

Mental model: "flat index present → use it (A1/W2); no index + `gpu_bruteforce=on` → B (W1)."

Verified Tier-2 on A100/PG16 (2026-06-14): `make installcheck` 32/32 GREEN + isolation 3/3 GREEN.

```sql
SET cuvs.gpu_bruteforce = on;
-- No index needed; a plain ORDER BY query uses CuvsTransientBF:
SELECT ctid, embedding <-> '[1,2,3]' AS dist
FROM items
ORDER BY embedding <-> '[1,2,3]'
LIMIT 10;
```

`ivfpq` trades recall for 10–100× lower VRAM via product quantization. `pg_cuvs_hnsw` is the GPU
*build accelerator*: it builds a pgvector HNSW from a CAGRA graph without pgvector's CPU build,
then serves entirely through pgvector (its query path is pgvector's). See also
the deprecated function form `pg_cuvs_build_hnsw()` in §5.

> Cosine opclass note: for `pg_cuvs_hnsw` the cosine opclass mirrors pgvector exactly — proc 1 is
> the negative inner product and proc 2 is `vector_norm` (pgvector normalizes at build and ranks by
> inner product), not `cosine_distance`.

### Cost model & hardware profile (ADR-075)

The planner decides between a GPU index (`cagra`/`flat`) and a CPU seqscan by **cost**. Two regimes:

- **Physical (default, when probed)** — the daemon measures the deployment's hardware at boot
  (CPU↔GPU `link_bw`, `hbm_bw`, GPU brute-force throughput, IPC round-trip, CPU distance
  throughput, CAGRA per-query latency) and writes a CRC'd profile sidecar. The planner reads it
  cheaply (no CUDA/IPC) and costs GPU paths in real PG cost-units via the anchor
  `κ = cpu_operator_cost · cpu_dist_tput / dim`: `cagra ≈ κ·(ipc_rtt + cagra_latency)`,
  `flat ≈ κ·ipc_rtt + κ·(N·dim·4 / hbm_bw)`. The GPU-vs-seqscan crossover is therefore located by
  the deployment's hardware and the query's dimension, not a baked constant.
- **Legacy fallback (byte-identical to pre-0.5.0)** — when `cuvs.enable_phys_cost = off`, the
  profile is missing/partial/corrupt, or the build is the Tier-1 CPU shim (which leaves the GPU
  coefficients unprobed — only the host-side `ipc_rtt`/`cpu_dist` bits get set, so the required GPU
  probe bits are never satisfied), the planner uses the legacy heuristic constants (`CUVS_STARTUP_COST=1000`, `CUVS_FLAT_STARTUP_COST=50`,
  k-dominant). Routing is unchanged from prior versions in this regime.

Before either regime, plan-time gates cost an index at 1e15, above PostgreSQL's `disable_cost`, so
the planner uses another index on the column or Seq Scan even under `enable_seqscan = off`. A
legacy `cagra` or `flat` index has ten: `enable_cuvs = off`, a graph wider than the multi-CTA kernel
unless `cuvs.search_mode = 'brute_force'`, an open circuit breaker, the
`.stale` sidecar, delete drift, a missing daemon socket, a missing `.tids` artifact, a build
record that is not for the index's current relfilenode, and an unusable `.delta` or
`.tombstone`. `pg_stat_gpu_fallback` (§6) records which one closed. A
page-format `cagra` index has three: `enable_cuvs = off`,
the wide-graph gate, and a missing daemon socket. The other eight read sidecar files, the
build record or circuit breaker state that page-format scans do not use. With the gates open, a page-format index is costed by the same
regimes as a legacy one.

Inspect the active profile with `pg_cuvs_hw_profile()` (§5): `source = measured` confirms the
physical regime; `probe_status` shows which coefficients were measured; `matches_running_daemon`
flags a stale profile after a GPU swap / migration. The transient-BF (`auto`) path is **not** yet
cost-driven — `cuvs.gpu_bruteforce = auto` stays off-behavior pending unified-memory hardware
(ADR-075 Phase 3).

---

## 2. Search modes

`cagra` indexes choose an execution path at query time. Set the desired path with
`cuvs.search_mode` / related GUCs; the path actually taken is reported as the **string** in
`pg_stat_gpu_search.search_mode`. The integer below is the internal mode code — no SQL function
returns it, but it appears in daemon logs and test assertions, so this table doubles as the
decoder.

| `pg_stat_gpu_search.search_mode` | Code | Meaning |
|---|---|---|
| `gpu_cagra` | 0 | GPU CAGRA approximate NN (default) |
| `cpu_hnsw` | 1 | CPU HNSW fallback via `.hnsw` sidecar (`cuvs.cpu_hnsw_fallback`) |
| `cpu_fallback` | 2 | Generic CPU path (seqscan / pgvector) after a daemon-side gate |
| `brute_force` | 3 | GPU exact BF over the `.vectors` sidecar (`cuvs.search_mode='brute_force'` on a `cagra` index); a sharded index has no sidecar and each shard's BF reads the rows of its own `.sNNN.cagra` file. **Deprecated** — use `USING flat` instead (ADR-073) |
| `cagra_prefilter` | 4 | CAGRA with GPU BITSET prefilter (3O filtered search) |
| `ivfpq` | 5 | GPU IVF-PQ (`ivfpq` AM) |
| `stream_bf` | 6 | Out-of-core filtered BF streamed from `.vectors` (ADR-064) |

> **Cancellation / timeouts:** an in-flight GPU search is interruptible — `statement_timeout` or a
> query cancel aborts the daemon round-trip within ~0.5s instead of blocking indefinitely (ADR-053,
> `recv_all_interruptible`). The daemon ignores SIGPIPE so it survives a client mid-reply disconnect.

An `OOM_FALLBACK` returned during an already planned CAGRA or flat scan raises SQLSTATE `53200` for that statement; it does not replay the statement on CPU. A later attempt can choose a CPU plan after the breaker opens, subject to the planner gate and threshold.

A GPU search that fails for a reason other than GPU memory (for example a CUDA kernel launch error in one shard)
returns `GPU_SEARCH_FAILED` instead and raises SQLSTATE `38000`: `pg_cuvs: GPU search failed, not for lack of GPU
memory`, with a DETAIL naming the search and its reason, e.g. `pg_cuvs_server: CAGRA search on shard 2 of 4 (GPU 2,
1 failed): cudaErrorInvalidValue:invalid argument at search_multi_cta.cuh:241`. Freeing GPU memory, REINDEX or a lower
`cuvs.k` does not help; the daemon log has the full error. The breaker counts it as it counts `OOM_FALLBACK`. Before
this status every failed CAGRA, brute-force or shard search was reported as `53200` "GPU VRAM exhausted". The batch,
filtered and page-format search paths still report their failures as before.

### Observing searches during index maintenance

When two sessions share a GPU, record the maintenance interval in the first
session and query send and completion times in the second. Include a quiet
control using the same queries. A query sent during a build can return after
the build has finished. Count completions inside the maintenance interval
separately from those crossing its end.

For a CAGRA index, sample the following counters before and after the interval
in the database containing the index (replace the example index name):

```sql
SELECT index_oid::regclass, resident, search_count, error_count, p99_latency_us
FROM pg_stat_gpu_search
WHERE index_oid = 'public.items_cagra_idx'::regclass;
```

The view reports per-index daemon statistics. A daemon restart or index rebuild
resets the counters, and the view is empty while the daemon is down. Measure SQL
latency at the client to include waiting before the daemon executes a search.
To measure explicit reload latency, time the owner's
`SELECT pg_cuvs_load('public.items_cagra_idx'::regclass)` call separately
from the first search. Record whether the filesystem cache was warm or cold.

After partial recovery of a page-format CAGRA index, a search rechecks
the recovered graph against its PostgreSQL snapshot. If the snapshot cannot
use that graph or too few candidates remain visible after the retry, the
backend uses exact search for that snapshot.

During an HNSW file build on a different table, an eligible CAGRA SELECT can
use its native exact plan when the target graph is cold. PostgreSQL must be
able to prepare a sequential scan and sort with the same permissions and
statement snapshot. The dispatcher returns a cold-search response before
waiting for the HNSW owner. Resident searches retain their GPU path. Explicit
`pg_cuvs_load` still performs a real load. The fallback is recorded as
`hnsw_cold_exact`; it does not establish GPU reload or GPU search progress.

On a CUDA daemon, a successful ordinary legacy CAGRA scan can prepare a
reusable search on its current resident graph. During a file build on an
unrelated heap, a compatible single-query scan can replay the prepared search
and return candidates through the usual SQL visibility checks. The daemon
uses the actual wire candidate count, including any tombstone overfetch.

| Legacy CAGRA configuration | Supported request settings |
|---|---|
| Plain L2, dimension 768, graph degree 64, 2,048–32,768 rows | k=1, itopk=0, width=0 |
| Plain L2, dimension 768, graph degree 64, 1,000,000–1,048,576 rows | k=1 or 10 with itopk=0, or k=10 with itopk=256. Width=0 |

The supported requests use CPU delta or AUTO when the delta sidecar is absent
and there is no resident delta cache. AUTO with pending or cached delta, GPU
delta, same-heap work, filters, batching, and requests outside the table use
the existing admission path. An active owner can also delay a request when
its prepared search is missing, busy, or tied to an older graph generation.
EXTEND and other graph replacements discard the old preparation, and a
compatible ordinary scan can prepare the replacement. The device budget
includes each 128 KiB search arena. CUDA runtime metadata and other device
allocations have their own costs.

An HNSW request prevents new optional search preparations from starting.
An in-flight preparation can yield after the CUDA work already submitted
has finished. The build uses its normal cancellable admission wait and
the preparation retains its buffers until CUDA completion.

A legacy CAGRA scan can refill a shortlist when some of its candidates are
invisible to the statement snapshot. PostgreSQL can also refill after applying
the query filters when the plan uses a single legacy Index Scan, one distance
ordering, and an eligible LIMIT. This includes eligible
queries on partial and expression indexes and tables with row-level security,
including queries through views. When enough filtered candidates remain, the
executor returns them. When too few remain, it can use a sequential scan and
sort planned with the same permissions and executed in the same snapshot.
It makes that choice before returning the first row.

Both a positive constant LIMIT up to `cuvs.k` and a generic prepared plan
with an integer LIMIT parameter can qualify. For example, use
`ORDER BY embedding <-> $1 LIMIT $2`. The executor reads the bound LIMIT on
each execution. A positive value up to `cuvs.k` tries ANN first. A NULL or
larger value uses the native plan directly. Zero returns no rows and a
negative LIMIT raises the PostgreSQL error. OFFSET, WITH TIES, row locking,
and volatile expressions fall outside this executor fallback.

To identify the return path of a diagnostic execution, enable `cuvs.debug` in
the same session and inspect the CAGRA scan NOTICE. The values `source=heap_exact`
and `source=daemon_candidates` identify exact ranking and the candidate path,
respectively. Either can follow a daemon request. Count the returned rows in the
SQL result. When the source field is absent, the return path is unknown.

---

## 3. GUC reference

Defaults and ranges are from source. "Set by" is the minimum role/scope: `USERSET` (any session),
`SUSET` (superuser), `SIGHUP` (config reload), `POSTMASTER` (server start).

### Core

| GUC | Type | Default | Range | Set by | Purpose |
|-----|------|---------|-------|--------|---------|
| `enable_cuvs` | bool | `on` | — | USERSET | Master switch for the GPU path; off routes everything to CPU. The planner costs `cagra` indexes (legacy and page-format) and `flat` indexes at 1e15, so it uses another index on the column (for example pgvector `hnsw` or `pg_cuvs_hnsw`) or Seq Scan + Sort. See § Cost model & hardware profile |
| `cuvs.enable_phys_cost` | bool | `on` | — | USERSET | Use the ADR-075 physical (hardware-anchored) cost model for `cagra`/`flat` when the profile is fully probed. Off (or unprobed/Tier-1) → legacy heuristic constants, byte-identical routing. See § Cost model & hardware profile |
| `cuvs.debug` | bool | `off` | — | USERSET | Emit a per-search NOTICE with daemon latency + metric (for EXPLAIN VERBOSE) |
| `cuvs.socket_path` | string | `/tmp/.s.pg_cuvs` | — | SUSET | UDS path to the daemon |
| `cuvs.daemon_uid` | int | `-1` | -1– | SUSET | Expected owner uid of `cuvs.socket_path`; backend refuses to connect if the socket is owned by a different uid. `-1` disables the check. See playbooks/daemon-restart-recovery.md § Security / hardening |
| `cuvs.index_dir` | string | `$PGDATA/cuvs_indexes` | — | SUSET | Artifact directory (empty = resolved at runtime) |
| `cuvs.k` | int | `100` | 1–2000 | USERSET | Initial GPU shortlist size for each `cagra`/`flat`/`ivfpq` index scan. The executor applies SQL `LIMIT`. Set this large enough for the desired LIMIT and recall. A single CAGRA GPU search returns at most 1024 candidates. Above that the daemon uses the index's exact brute-force data, or reports an error if that data is missing or stale. See the ordering contract below. |
| `cuvs.search_more` | bool | `off` | — | USERSET | Experimental. For eligible CAGRA L2 queries, try one additional candidate search before returning the first row when the first results have too few visible rows |
| `cuvs.search_more_max_components` | int | `8388608` | 0–8388608 | USERSET | Maximum row-by-dimension evaluations in the additional GPU pass. Zero permits only the initial CAGRA search |
| `cuvs.rmm_pool_mb` | int/status | daemon value | 0–INT_MAX, or `unavailable` | read-only (INTERNAL) | Applied initial RMM pool reservation per GPU, queried from the daemon. `0` = disabled; `unavailable` = no compatible daemon reply. Set using the daemon CLI and restart, not SQL SET. Record with each benchmark run |
| `cuvs.rmm_pool_max_percent` | int/status | daemon value | 0–100, or `unavailable` | read-only (INTERNAL) | Applied upstream pool quota as a percentage of total CUDA memory on each GPU. `0` when the pool is disabled |
| `cuvs.rmm_pool_status` | string/status | daemon value | JSON, or `unavailable` | read-only (INTERNAL) | Applied initial MiB, quota percentage, per-device maximum/reserved/used pool bytes, and `hnsw_auto_overflow` (`ace` or `error`, from `--hnsw-auto-overflow`). Counters cover RMM pool allocations; they are live snapshots, not process-wide GPU memory |
| `cuvs.circuit_breaker_threshold` | int | `3` | 1–100 | USERSET | Consecutive GPU errors before the (per-backend) breaker trips |
| `cuvs.circuit_breaker_transient_ttl_s` | int | `30` | 0–3600 | USERSET | Seconds before a breaker opened by a transient reason half-opens and allows one GPU attempt. `0` = half-open immediately. Breakers opened by a permanent reason ignore it. See § 5 `pg_cuvs_reset_circuit` |

**Full-result ordering.** When PostgreSQL knows at planning time it must read
all rows (`root->tuple_fraction <= 0`), it leaves `cagra` (page-format, legacy,
and sharded), `flat`, `ivfpq`, and `CuvsFilteredScan` out of the plan, even
when `enable_seqscan = off`. PostgreSQL sorts the visible rows by SQL
distance before returning any row. `WITH TIES` also uses exact sorting to
determine the tie boundary. Native sorts can spill to disk under `work_mem`.

If an index plan goes past its initial shortlist at execution time, it
continues with the remaining visible rows. Examples include a generic
prepared plan with `LIMIT NULL` (including reuse of a cached plan first run
with a non-NULL limit), a hashed `NOT IN` subplan that drains an index scan,
`MOVE ALL` or `FETCH ALL` on a fast-start cursor, and `LIMIT > cuvs.k`. The
continuation ranks its rows exactly among themselves and keeps the already
emitted prefix. A closer row can therefore follow a farther row at the
boundary. The same continuation runs when snapshot visibility removes
shortlist candidates and a query with a positive `LIMIT` still needs rows:
page-format, legacy and sharded CAGRA, `flat` and `ivfpq` return the next
visible rows in exact distance order instead of a short result.
Continuation can raise a feature-not-supported error when it
cannot safely evaluate an index expression or predicate under the current
security context. The planner exclusion and the continuation do not increment
`pg_stat_gpu_fallback`.

`cuvs.search_more` applies to a forward L2 scan of a clean, resident, unsharded
legacy CAGRA index in the daemon's default index directory. Use a single heap
table, a non-null vector column, a constant query vector and a positive constant
`LIMIT <= cuvs.k <= 512`. Plans with filters, joins, or parallel scans keep their
existing route. Both passes use the same statement snapshot and compare the
daemon's graph and TID generation. The extra pass scores only a bounded prefix
of the resident dataset, up to 32,768 rows. The daemon scores at most 1,024
rows and 262,144 vector components per submission, releases the registry lock
between submissions and checks for cancellation before each new submission.
A submitted chunk can finish after a backend cancellation. The configured
limit counts scored vector components in the extra pass. The initial ANN,
GPU time and the number of visible rows found are separate.
`EXPLAIN (ANALYZE)` reports candidate counts,
additional requests, scored rows and the reason the node stopped.

**Known limitations.** Replacing the configured index directory after the
final BUILD identity check, while auxiliary sidecars are being published, can
leave the new files in the previous directory. A subsequent reload from the
configured path can find missing or older artifacts.

In the [#284 A100 trial](https://github.com/pg-cuvs/pg_cuvs/pull/284), the
additional search raised median total execution time from 0.575 ms with the
option off to 5.572 ms with it on. This was a single PostgreSQL 16.16 fixture on
an A100 80GB with 10,000 seed rows, 768 dimensions, 100 deletions, one additional
insert and `LIMIT 100`, using 24 `EXPLAIN (ANALYZE)` samples per mode.

Unlocked CAGRA builds reserve estimated RMM quota separately from logical index
residency under the registry mutex. Admission subtracts all in-flight reservations
from pool headroom and releases them on build success or failure. Since allocator
counters can already include part of a reservation, this is conservative and may
reject a concurrent build until the earlier build returns. Pending-quota pressure
never makes a build evict resident indexes; a search-side reload that is short
because of another build's reservation evicts cold (then, with
`--load-soft-evict on`, protected) indexes to proceed (see § 8). This remains estimate-based admission;
workspace allocations can still produce a genuine allocation failure.

### Build

| GUC | Type | Default | Range | Set by | Purpose |
|-----|------|---------|-------|--------|---------|
| `cuvs.max_build_mem_mb` | int | `0` (auto) | 0–INT_MAX | USERSET | Backend memory cap for accumulating a build corpus; 0 = auto: `safety_ratio × min(MemAvailable, memory.max − (memory.current − reclaimable) of the backend's cgroup v2 group and each ancestor)` for a CAGRA, flat or IVF-PQ corpus (reclaimable: `active_file + inactive_file + slab_reclaimable − file_dirty − file_writeback` from `memory.stat`); `safety_ratio × MemAvailable` for the HNSW route budget (the daemon bounds its own memory) and when the cgroup limit cannot be read (cgroup v1, an unreadable file: logged once per backend). Read once when the build starts: concurrent builds are not added up, and the daemon's own host memory during a build is left to the ratio's margin. A parallel build's participants share the cap. `memory.high`, swap and a pod limit outside the container's cgroup namespace are not looked at |
| `cuvs.build_mem_safety_ratio` | real | `0.5` | 0.01–0.95 | USERSET | Fraction of the memory left (see `cuvs.max_build_mem_mb`) usable when `max_build_mem_mb=0` |

### Search / recall / write-path routing

| GUC | Type | Default | Range | Set by | Purpose |
|-----|------|---------|-------|--------|---------|
| `cuvs.search_mode` | enum | `cagra` | `cagra`, `brute_force` | USERSET | CAGRA ANN vs GPU exact BF on a `cagra` index. `brute_force` value is **deprecated** — use `USING flat` AM instead. A `flat` index always forces exact BF regardless of this GUC |
| `cuvs.gpu_bruteforce` | enum | `off` | `off`, `auto`, `on` | USERSET | **EXPERIMENTAL, hardware-dependent (ADR-074).** Route a no-index single-table vector top-k query to the transient GPU BF CustomScan (`CuvsTransientBF`). On a **PCIe-attached GPU it does NOT beat CPU pgvector** (memory-bound + per-query H2D) — not recommended; use `USING flat` (read-heavy) or plain pgvector no-index (write-heavy). It becomes a first-class W1 path only on **unified-memory hardware** (Grace Hopper / MI300A) where the H2D penalty collapses. `auto` behaves as `off` (reserved until hardware-portable cost auto-enables it where it wins); `on` forces the path for qualifying single-table top-k shapes (ADR-073/ADR-074) |
| `cuvs.gpu_bruteforce_max_mb` | int | `2048` | 1–INT_MAX | USERSET | Host-side hard cap (MiB) on the per-query corpus materialized before the GPU handoff. Queries whose corpus exceeds this limit fail closed with an ERROR |
| `cuvs.bf_precision` | enum | `float32` | `float32`, `float16` | USERSET | BF precision fallback; float16 halves corpus VRAM but quantizes vectors and queries |
| `cuvs.bf_batch_wait_us` | int | `0` (off) | 0–10000 | USERSET | Daemon BF micro-batch coalescing window (µs) |
| `cuvs.cagra_batch_wait_us` | int | `0` (off) | 0–10000 | USERSET | Daemon CAGRA micro-batch coalescing window (µs), including compatible initial resident GPU CAGRA searches |
| `cuvs.itopk_size` | int | `0` (auto) | 0–2147483616, multiples of 32 | USERSET | CAGRA intermediate search buffer floor. Auto preserves `max(64, ceil(actual_k/32)*32)`; an explicit value is raised to cover actual k, including shard/tombstone overfetch. Does not change the number of returned candidates |
| `cuvs.search_width` | int | `0` (SDK default) | 0–INT_MAX | USERSET | CAGRA vertices expanded per iteration. Applies to single, filtered, sharded and batched CAGRA search; ignored by exact BF |
| `cuvs.cpu_hnsw_fallback` | bool | `off` | — | USERSET | Serve from the `.hnsw` sidecar instead of GPU CAGRA |
| `cuvs.hnsw_connectivity_check` | bool | `off` | — | USERSET | After a `pg_cuvs_hnsw` build, run the structural connectivity check and record it in `pg_cuvs_hnsw_build_info(index)->'connectivity'` (see § Build connectivity snapshot). Off skips the check, its scratch allocation and its NOTICE and records `disabled`. Read per index build |
| `cuvs.hnsw_build_disk_check` | bool | `on` | — | USERSET | After the heap scan of a source-less `pg_cuvs_hnsw` build, fail with SQLSTATE 53100 before any GPU work when PostgreSQL's checked disk estimates exceed the free space (see the local disk check in § `pg_cuvs_hnsw`). Off skips only that refusal: the build proceeds, and if the space really runs out it fails with an out-of-space error while writing. On a compressing filesystem (for example ZFS with lz4 or btrfs with compression) the index can take less space than the estimate, which counts full 8 KiB pages against the physical free space |
| `cuvs.hnsw_exact_scan` | bool | `off` | — | USERSET | When `on`, ordered scans of a `pg_cuvs_hnsw` index compute exact SQL distances over the MVCC-visible heap rows instead of reading the HNSW graph (see § Explicit exact scans for pg_cuvs_hnsw). A scan runs exactly or stops with an error; it never falls back to approximate results. Changing the value invalidates the saved plans and cached expressions of the current backend. Read at scan start and rescan. Does not recover unreachable rows in the default configuration (#203 stays open) |
| `cuvs.max_stale_fraction` | real | `0.10` | 0.0–1.0 | USERSET | Delete-drift fraction above which a CAGRA index reroutes to CPU; 1.0 disables |
| `cuvs.max_delta_rows` | int | `10000` | 0–INT_MAX | USERSET | Pending-insert rows merged before CPU reroute; 0 disables delta |
| `cuvs.delta_search` | enum | `auto` | `auto`, `cpu`, `gpu` | USERSET | Delta merge mode: GPU-with-CPU-fallback / always CPU (the daemon then neither refreshes nor searches its delta cache) / GPU-only. The `delta_search_mode` column of `pg_stat_gpu_search` is per index, not per session: `cpu` when the last CAGRA search of the index asked for `cpu`, otherwise `gpu` while a delta cache is resident, otherwise `none` |

The CAGRA tuning defaults preserve the previous search parameters. Micro-batches
only combine CAGRA requests with identical tuning, so concurrent sessions can
use different settings. The command frame changed to protocol version 4;
co-deploy the extension and daemon (`make install && make install-server`).

### Filtered search (3O / D-wedge)

| GUC | Type | Default | Range | Set by | Purpose |
|-----|------|---------|-------|--------|---------|
| `cuvs.filter_auto_threshold` | real | `0.0` | 0.0–1.0 | USERSET | Selectivity below which filtered BF uses the **approximate** GPU BITSET prefilter (3O) instead of the exact D-wedge post-filter. Defaults to off: 3O recall collapses on selective filters (0.28 at 1e-4, ADR-082) and the exact paths are faster there. **Selectivity does not predict the worst case (ADR-083, #133): the collapse point depends on filter *shape* (query correlation), not selectivity.** An anti-correlated filter measured recall 0.0 across the entire 0.0001–0.5 selectivity range — no threshold value here filters it out. The daemon mitigates by detecting a materially short fill and retrying on the GPU exact BF prefilter (`gpu_bf_prefilter`; **not** the D-wedge post-filter above — different cost model, see `pg_stat_gpu_search.prefilter_fallback_count`); this is a mitigation, not a guarantee for every filter shape |
| `cuvs.stream_bf_selectivity_threshold` | real | `0.004` | 0.0–1.0 | USERSET | Selectivity below which filtered BF streams out-of-core from `.vectors`; `0.004` is the canonical-host operational baseline, not a portable crossover. A second host measured the crossover below `0.002`; recalibrate for the deployment ([report](reports/2026-08-04-item2b-second-host-replication.md), ADR-064/082) |
| `cuvs.stream_bf_chunk_vectors` | int | `262144` | 1–INT_MAX | USERSET | Vectors per GPU chunk in streaming BF (footprint only; result is exact for any chunking) |
| `cuvs.filtered_knn_hook` | bool | `off` | — | USERSET | Enable the D-wedge Custom Scan hook (ADR-063 spike) |
| `cuvs.max_batch_queries` | int | `1024` | 1–4096 | USERSET | Max query vectors accepted per `pg_cuvs_batch_search` call (calls above this setting raise SQLSTATE `54000`). Legacy indexes send the whole batch in one IPC round-trip; page-format CAGRA indexes split calls larger than 1024 queries into balanced GPU IPC chunks of at most 1024 queries each |
| `cuvs.rls_exact_chunk_keys` | int | `1048576` | 1–67108864 | SUSET | TIDs per chunk of the exact pass of a caller a row-level security policy applies to (8 bytes each; the pass needs memory for one chunk whatever the size of the table). The result does not depend on the value; see [Row-level security and the GPU paths](#row-level-security-and-the-gpu-paths) |

### Sharding (multi-GPU)

| GUC | Type | Default | Range | Set by | Purpose |
|-----|------|---------|-------|--------|---------|
| `cuvs.shard_count` | int | `0` (auto) | 0–256 | USERSET | 0 = auto from VRAM budget, 1 = unsharded, ≥2 = force N shards (set at build) |
| `cuvs.shard_overfetch` | int | `0` | 0–4096 | USERSET | Extra candidates per shard before the global top-k merge |
| `cuvs.parallel_fanout` | bool | `on` | — | USERSET | Dispatch per-shard searches concurrently (off = sequential) |

A sharded build places shard *i* on usable GPU *i* mod *N* (on another GPU when that one refuses the
shard's memory) and builds in rounds of at most one shard per GPU: the shards of a round are admitted
one after another, then built, serialized and checksummed in parallel, one thread per GPU. With more
shards than GPUs, a GPU builds its next shard after the round ends. A shard that fails to build fails
the index after the rest of its round finishes; a shard refused admission ends the build before its
round is built. Either way no shard file is kept.

**A sharded index is read-only except during a TRUNCATE refill.** INSERT,
COPY and an UPDATE that adds an index entry stop with SQLSTATE `0A000` and
the message `pg_cuvs: sharded index "..." does not accept new rows`.
After TRUNCATE, these writes succeed and PostgreSQL ranks the heap exactly
on CPU until REINDEX. A missing record, a failed identity check, and an
empty rewrite grant no permission to write. Creating an empty legacy index
with `cuvs.shard_count > 1` records the lock even though there is no graph
or shard manifest yet. Changing that setting in a writer session does not
change the policy. For ongoing writes, rebuild a populated index as
single-GPU CAGRA with `SET cuvs.shard_count = 1; REINDEX INDEX ...`. The
following still work while current: a HOT update, a row whose vector is NULL (it adds no index
entry), DELETE, VACUUM and searches. Rows that an earlier version kept in a sharded index's `.delta`
sidecar are still searched until the next REINDEX.

**What else a sharded index does not support.** Each refusal has SQLSTATE `0A000`, a message that
names the path and the index, the cause in `DETAIL`, and the way out in `HINT`. A path that keeps
working without the feature says so with a NOTICE.

| Path | What happens | Message |
|---|---|---|
| Filtered search: `cuvs_filtered_knn` with a TID list, and the filtered custom scan (`cuvs.filtered_knn_hook`) | ERROR `0A000` when the search reaches the daemon's filtered search. Below `cuvs.stream_bf_selectivity_threshold` the streaming brute-force path is tried first, as before | `pg_cuvs: filtered search is not supported on sharded index "..."`; the HINT rebuilds it with `cuvs.shard_count = 1`. A caller that a row-level security policy applies to is still answered from the table |
| `CREATE INDEX ... USING pg_cuvs_hnsw ... WITH (source = ...)`, `pg_cuvs_build_hnsw` | ERROR `0A000` | `pg_cuvs_hnsw: source index "..." is sharded`; the HINT rebuilds the source with `cuvs.shard_count = 1`. REINDEX of an existing HNSW index whose source became sharded builds it from the heap, with the reason in its NOTICE |
| `pg_cuvs_compact`, and VACUUM's compaction | NOTICE, once per call or VACUUM; the deleted rows stay as tombstones, which searches skip | `pg_cuvs: sharded index "..." is not compacted`; the HINT is `REINDEX INDEX ...` |
| `cuvs.search_more` | the normal search answers; `EXPLAIN ANALYZE` shows `Extra Reason: sharded`; NOTICE once per backend | `pg_cuvs: cuvs.search_more is not used for sharded index "..."` |
| `cuvs.shard_count > 1` on a page-format build path (plain vector columns and page-eligible typed expressions on `CUVS_PAGE_FORMAT=1`; non-page-eligible expressions use the legacy build path) | ERROR `0A000` | `the experimental CAGRA page format is not sharded`; the DETAIL gives the setting, the HINT says to set it to 0 or 1 |

Before, a filtered search ended as `XX000` `search failed (status 1)`, a sharded `source` as an
`XX000` export failure, and compaction and `cuvs.search_more` did nothing without a word.

### IVF-PQ / streaming updates

| GUC | Type | Default | Range | Set by | Purpose |
|-----|------|---------|-------|--------|---------|
| `cuvs.ivfpq_n_probes` | int | `64` | 1–4096 | USERSET | IVF clusters probed per query (≤ `n_lists`); higher = better recall |
| `cuvs.ivfpq_exact_rerank` | bool | `on` | on/off | USERSET | Recompute exact distances from `.vectors`/`.vcrc` in the daemon (or from the heap when `.vectors` is missing/corrupted) and lazily tie-break overlapping error intervals with the SQL operator (`off` disables both paths and returns raw PQ approximate distances/order) |
| `cuvs.ivfflat_cosine_auto_recover` | bool | `on` | on/off | SUSET | Fail-closed exclusion and automatic background recovery of unverified or contaminated pre-fix `pg_cuvs_build_ivfflat` cosine indexes (`vector_cosine_ops` / `halfvec_cosine_ops`; requires `shared_preload_libraries = 'pg_cuvs'`). With zero index page reads in the planner, only `relfilenode`s audited clean or directly observed being built (`CREATE INDEX [CONCURRENTLY]`, `REINDEX [CONCURRENTLY]`, `VACUUM FULL`, `CLUSTER`, PG 19+ `REPACK [CONCURRENTLY]`, `TRUNCATE [CASCADE]`, table-rewriting `ALTER TABLE`, or fixed `pg_cuvs_build_ivfflat`) use the index path; `unknown` indexes are excluded while a background worker audits them in snapshot-free 1024-page batches (~1–2 s per 1M × 768 index, returning clean ones to index scans or rebuilding contaminated ones), `contaminated` indexes are excluded while rebuilt via OID-pinned background `REINDEX INDEX CONCURRENTLY` using the server's `maintenance_work_mem` (3 retries with exponential backoff, exact own-`_ccnew` cleanup, automatic 1-hour retry, or immediate retry via `pg_cuvs_retry_ivfflat_cosine_recovery()` / synchronous `pg_cuvs_recover_ivfflat_cosine()`), and old-SQL/new-`.so` indexes are excluded with a `WARNING`. Setting `off` (superusers only) disables the planner hook |
| `cuvs.ivfflat_cosine_max_workers` | int | `2` | 1–8 | SIGHUP | Maximum concurrent background IVFFlat cosine audit/recovery workers; caps concurrent dynamic background workers so recovery does not exhaust `max_worker_processes` or I/O |
| `cuvs.extend_chunk_size` | int | `0` (auto) | 0–65536 | USERSET | CAGRA `extend` max chunk size (Phase 3Q) |
| `cuvs.compact_delete_ratio` | real | `0.10` | 0.0–1.0 | USERSET | Deleted-vector fraction that triggers auto-compact after VACUUM |

### GCS snapshot / warmup (multi-node)

These backend GUCs are registered but are not read by the backend build/search path or forwarded to the daemon. Configure the separate daemon flags below for active snapshot and warmup behavior.

| GUC | Type | Default | Range | Set by | Purpose |
|-----|------|---------|-------|--------|---------|
| `cuvs.snapshot_uri` | string | `` (off) | — | SUSET | Registered backend setting only; does not configure daemon GCS snapshots |
| `cuvs.cluster_id` | string | `` | — | SUSET | Registered backend setting only; does not configure daemon cluster ID |
| `cuvs.gcs_key_file` | string | `` | — | SUSET | Registered backend setting only; does not configure daemon credentials |
| `cuvs.warmup_threads` | int | `2` | 1–8 | SUSET | Registered backend setting only; does not configure daemon warmup threads |

CAGRA compaction (`pg_cuvs_compact` and VACUUM) rebuilds the kept rows with the
index's `graph_degree` and `intermediate_graph_degree` reloptions (before #261 it
used cuVS's defaults, 64 and 128) and logs
`[cuvs_cagra_compact] rebuild graph_degree=... intermediate_graph_degree=...`.
An index compacted to width 64 by an earlier version gets its `graph_degree`
back at its next compaction. The values are read at each compaction, so a value
set by `ALTER INDEX ... SET` applies from the next compaction, before any
`REINDEX`, and the session that ran the compaction gets a NOTICE
`pg_cuvs: compaction rebuilt index "..." at graph width N (was M)` when the width
moved to `graph_degree` (a graph that cuVS narrows because the index has
fewer rows than the degree gets no NOTICE). If the reloptions have `intermediate_graph_degree` below
`graph_degree`, which `CREATE INDEX` rejects, compaction keeps the current
graph width and raises a WARNING (`pg_cuvs: compaction of index "..." kept graph width
N: intermediate_graph_degree (...) is below graph_degree (...)`, with a hint)
instead of an error. Each message appears once per compaction and index, and
not when there was nothing to compact. Under autovacuum the WARNING goes to
the server log (the NOTICE does so only if `log_min_messages` is `notice` or
lower).

Compaction rebuilds the graph with cuVS's automatic builder choice whatever
the index's `build_algo` is; only `graph_degree` and
`intermediate_graph_degree` are taken from the index. Compaction runs inside
VACUUM, usually with nobody watching, so it uses the choice that falls back
to another builder when memory is short: on fp16-safe data cuVS takes
NN-descent when the device has enough memory for it and IVF-PQ otherwise
(on fp16-unsafe data the daemon makes the same choice before the merge and
uses fp32 IVF-PQ distances), and a memory failure leads to the explicit IVF-PQ
retry described below. Measured on one A100 (100,000 rows of 768-dimension
wiki embeddings, 20% deleted, then compacted; recall@10 over 500 queries; three
runs per setting): an index built with `build_algo = 'ivf_pq'` had a
recall@10 0.0002 to 0.0010 lower after compaction than after a `REINDEX` with
`ivf_pq` (`graph_degree` 64 and 128), and an index built with `nn_descent`
was within the run-to-run variation. All these values are 0.997 or higher; a
lower search budget was not measured. To get a graph built with the
index's `build_algo`, run `REINDEX`, which builds it with that method.
Compaction initially preserves the auto
builder choice. A memory failure from NN-descent or an unresolved auto choice
triggers one IVF-PQ merge retry after the first merge's allocations unwind.
The retry caps the IVF-PQ internal search batch at 4096 rows (the ordinary
IVF-PQ default, versus the CAGRA preset of 131072) to reduce scratch use.
It also reduces the training fraction to target at most max(65536, 32 ×
coarse-list count) rows without increasing the preset fraction. The SDK
rounds its integer sampling, so the actual training count may be higher.
This changes only the recovery graph builder and can affect recall and build
time; it does not change the fp16/fp32 distance rule.
It recomputes the row-norm bound: LUT, internal and coarse distances
are fp32 if the fp16 bound is reached; otherwise fp16 defaults remain.
An already pinned IVF-PQ failure, a non-memory exception, or a failed request
stream/host-free fence is not retried. This also recognizes the pinned SDK's
`Filtered merge isn't available on cpu memory` translation of `bad_alloc`.
The retry may still fail if even the merge's dataset copies do not fit.

The daemon logs `[cuvs_cagra_compact] retry=1 to=ivf_pq reason=oom begin`,
`[cuvs_cagra_compact_retry] knn precision` (including dtype),
`retry=1 ivfpq_max_internal_batch_size=4096`,
`retry=1 ivfpq_training_rows_target=... kmeans_trainset_fraction=...`, and
`retry=1 to=ivf_pq outcome=succeeded|failed`. Manual compaction and VACUUM
also receive a NOTICE with the retry dtype and result once the retry params
are selected. The handle swap increments `compact_count`; successful persistence removes
the tombstone file. A failed merge keeps the original index and tombstones.

### Auto-compaction (Phase 4C bgworker)

| GUC | Type | Default | Range | Set by | Purpose |
|-----|------|---------|-------|--------|---------|
| `cuvs.auto_compact` | bool | `off` | — | SIGHUP | Auto-`REINDEX CONCURRENTLY` when delta growth crosses the threshold |
| `cuvs.auto_compact_check_interval` | int | `60` | 10–3600 | SIGHUP | Seconds between checks |
| `cuvs.auto_compact_threshold` | real | `0.10` | 0.01–1.0 | SIGHUP | Trigger when `extend_count / n_vecs` exceeds this |
| `cuvs.auto_compact_database` | string | `` | — | POSTMASTER | Database the bgworker monitors; empty = disabled |

### Daemon CLI flags (not GUCs)

`pg_cuvs_server` flags (set in the systemd unit `ExecStart`). Most mirror a `cuvs.*` GUC; the
daemon-only ones have no session equivalent.

| Flag | GUC equivalent | Default | Purpose |
|------|----------------|---------|---------|
| `--socket PATH` | `cuvs.socket_path` | `/tmp/.s.pg_cuvs` | UDS path |
| `--index-dir DIR` | `cuvs.index_dir` | — | Artifact dir the daemon serves from; must match the backend's `index_dir` or searches fall back to seqscan |
| `--max-vram-mb N` | — (daemon-only) | 90% of total VRAM | Logical index-residency budget, enforced by self-accounting (ADR-065). Excludes unused pool reservation and temporary workspace; it is separate from the RMM quota |
| `--legacy-reader-priority high\|normal` | — (daemon-only) | `high` | Use the highest supported CUDA priority for resident legacy CAGRA graph replay and its public BF prefix. Select `normal` for priority zero. Startup logs the policy and stream creation logs the effective priority. |
| `--rmm-pool-mb N` | `cuvs.rmm_pool_mb` (read-only status) | `512` MiB | Initial RMM pool reservation per allowed GPU, installed before probes/load/warmup. Explicit `0` disables the pool and keeps the legacy allocator. CPU shim builds default to `0`. Init failure aborts startup |
| `--rmm-pool-max-percent N` | `cuvs.rmm_pool_max_percent` (read-only status) | `90` (ADR-091; `50` before) | Hard upstream quota: total CUDA memory × N%, rounded down to 256 bytes, on each allowed GPU. Range 1–100; initial reservation must fit. Preserves the pool's doubling/backoff growth policy |
| `--rmm-scratch-permille N` | — (daemon-only, `scratch_permille` in `cuvs.rmm_pool_status`) | `9593` (Q1 qualification on one NVIDIA A100-SXM4-80GB host with `--cagra-build-overflow managed`; recalibrate for other GPUs or overflow policies) | CAGRA build scratch coefficient ρ. Admission, reservation and GPU choice use `N = final + min(ceil(final × ρ / 1000), cap)`, where `cap` is the measured per-algorithm cap below (ADR-091); residency accounting keeps `final`. `0` makes `N = final`. Range 0–100000. Restart to change |
| `--rmm-scratch-cap-permille N` | — (daemon-only, `scratch_cap_permille` in `cuvs.rmm_pool_status`) | `200` (A100 80GB PCIe, cuVS 26.04, 10k–15M rows; ADR-091) | Proportional part of the IVF-PQ cap: `ceil(final × N / 1000)` plus `--rmm-scratch-cap-mb`. Range 0–100000. Restart to change |
| `--rmm-scratch-cap-mb N` | — (daemon-only, `scratch_cap_mb` in `cuvs.rmm_pool_status`) | `12288` (same measurement) | Fixed part of the IVF-PQ cap, MiB. Range 0–1048576. Restart to change |
| `--max-indexes N` | — (daemon-only) | `1024` | **Soft** LRU working-set cap (ADR-068), not a hard wall (was 64). At the cap, a reload or `pg_cuvs_load` frees a slot under the § 8 rules (cold first, then soft eviction; reason `slot`); a build over the cap does not evict (with the default `--build-evict-scope none`): its files are saved and the first query reloads it |
| `--page-overlay-host-bytes N` | — (daemon-only) | One eighth of startup host memory available to the daemon, capped at 8 GiB | Shared host budget for page-overlay chunks during receive, residency and active searches, plus fold staging, mirrors and retained host graph buffers when folding is enabled. The default uses `MemAvailable` bounded by cgroup headroom and is zero if the memory reading fails. Explicit zero disables chunk allocation, and a positive value overrides the default in bytes. Startup allocates no memory for this budget. Overlay IPC returns `PAGE_OVERLAY_HOST_FULL` on exhaustion, so SQL can use the exact heap path. The per-index row limit also applies. |
| `--build-evict-scope …` and the other cache flags | — (daemon-only) | see § 8 | Cache, eviction and reclaim knobs (§ 8.2) |
| `--hnsw-auto-overflow ace\|error` | `hnsw_auto_overflow` in `cuvs.rmm_pool_status` (read-only) | `ace` | What `pg_cuvs_hnsw` `build_algo=auto` does over the resident budget: `ace` spills to ACE-disk with a NOTICE, `error` refuses with SQLSTATE 54000. The same value decides an auto build whose resident IVF-PQ kNN graph cuVS rejects: `ace` rebuilds on ACE-disk with a NOTICE (receipt `graph_fallback`), `error` fails. Startup-only; logged at startup. Explicit `ivf_pq`/`ace` ignore it |
| `--hnsw-ace-build-quality auto\|Q` | — (daemon-only, restart) | `auto` | ACE partition build quality handed to cuVS (`ace_params.ef_construction` = A; the SDK uses q = A/16, NN-descent runs 5 + q iterations per partition under 1e6 rows). `auto`: q = (the SDK's default NN-descent iterations, 20) − 5 at `ef_construction` 64, i.e. A 240, scaled by `ef_construction`/64. `Q` (0–4095): A = 16·Q for every ACE build, ignoring `ef_construction`. Logged at startup; recorded per index in `pg_cuvs_hnsw_build_info` (`ace_build_quality_source`, `ace_build_quality`). Resident builds ignore it |
| `--cagra-build-overflow error\|managed` | — (daemon-only, restart) | `managed` | Where a CAGRA build's large_workspace lives (ADR-088). `managed`: a build-only managed-memory resource outside the RMM pool and quota that can spill to host RAM (slower, see below). `error`: inside the pool, as before. Applies to `cagra` single and parallel (multi-partial) builds only; sharded builds, startup warmup and `pg_cuvs_hnsw` always use `error` |
| `--managed-overcommit on\|off` | — (daemon-only, restart) | `on` | Policy `managed` only. `off`: refuse (SQLSTATE 53400, reason AR6) a build whose large_workspace estimate would not fit in physical GPU free memory. `on`: allow spill up to the host memory guard, refuse beyond it (53200, AR7) |
| `--managed-lw-margin-permille N` | — (daemon-only, restart) | see `SHOW cuvs.rmm_pool_status` (`lw_margin_permille`) | Policy `managed` only. Safety factor on the large_workspace estimate `L_shape`. Range 1000–100000; out of range refuses startup |
| `--rmm-build-headroom-permille N` | — (daemon-only, restart) | `150` | AR8 headroom for a CAGRA single or parallel build (ADR-089): when `pending + pool_used + N + headroom` exceeds the pool quota, the build eviction scope may evict for the shortfall, otherwise the build is refused (AR5 or AR8, see RMM quota and memory accounting), with `headroom = max(256 MiB, ceil(N × value / 1000))`. `0` removes the headroom but keeps the capacity check; it does not refuse the Q6 shape (see ADR-089). Range 0–100000; out of range refuses startup. The value is on the `CAGRA build pool headroom` startup log line |
| `--oom-score-adj N` | — (daemon-only, restart) | `500` | Written once to `/proc/self/oom_score_adj` at startup so the kernel OOM killer prefers the daemon over PostgreSQL under host RAM pressure. Range 0–1000; `0` leaves the file untouched; a higher current value is kept (never lowered); a write failure is logged, not fatal |
| `--gpu-devices LIST` | — (daemon-only) | all visible | CUDA devices the daemon uses (else honors `CUDA_VISIBLE_DEVICES`): decimal ids separated by commas, e.g. `0,1,2,3`. A malformed id (`0-7`, `-1`), an id listed twice, an empty list or an id this host does not have stops startup with a message naming the problem. The last `--gpu-devices` applies |
| `--snapshot-uri URI` | separate daemon flag; backend GUC is not forwarded | `` | GCS snapshot root |
| `--cluster-id ID` | separate daemon flag; backend GUC is not forwarded | `` | Cluster id in the GCS artifact path |
| `--gcs-key-file PATH` | separate daemon flag; backend GUC is not forwarded | `` | Service-account JSON path |
| `--warmup-threads N` | separate daemon flag; backend GUC is not forwarded | `2` | Background GCS warmup pool size |

### GPU search host staging

The daemon reads `CUVS_PIN_STAGE_MAX_BYTES` at startup. It limits the total
CUDA pinned search staging capacity **per GPU** to 64 MiB by default. The
setting is rounded down to a host page and `0` disables pinned staging.
`CUVS_PIN_STAGE_PREWARM` requests up to 32 two-MiB regions per GPU by default
(range 0–1024, with 0 disabling prewarm). Prewarm draws from the same budget
as search.

The budget includes active, idle and quarantined regions, and the full size
of any allocation in progress. An idle region may be freed to make room for
a larger request. Its charge remains until CUDA confirms the free. If CUDA
reports a failed free, or a stream wait fails with a staging copy outstanding,
the affected region stays charged and the pool keeps it out of circulation
until process exit.

When pinned staging cannot fit or allocate a region, search uses pageable
scratch. Under normal operation the host allocator determines whether the
scratch can be allocated. This applies to large results, large filters,
concurrent requests and pinned-off mode.

If a submitted pageable copy cannot be confirmed complete, the wrapper
quarantines only the affected scratch and attempts to record a CUDA event on
the borrowing stream before the slot is returned. Later pageable requests
on that GPU can query one pending event without synchronizing. A successful
query releases the corresponding addresses. If event recording fails or
the query returns an error other than not-ready, the addresses stay
quarantined until process exit. Other requests continue to use the host
allocator normally. A CPU allocation failure returns a search error before
GPU search work starts and returns the healthy resource slot to its pool.
Errors after GPU work starts follow the existing resource error path.

`make test-search-staging` covers pinned budget contention, large and
concurrent pageable requests, allocation and free failures, and pageable
event recovery with fake CUDA operations. Tier 2 runs
`make test-gpu-search-staging` against native CUDA. That target checks path
diagnostics and compares exact results and CAGRA self-match IDs and
distances across pinned, off and over-cap modes. It checks each CAGRA
distance against the returned corpus row and prints the full CAGRA and
IVF-PQ results for diagnosis.

### RMM quota and memory accounting

The current device resource is installed before hardware probes, index reload,
warmup and worker threads, so the pool covers retained index data and builds as
well as search workspace. The quota is imposed by the upstream limiting resource;
the pool constructor's maximum is left unset to retain its doubling/backoff policy.
The initial reservation is not the maximum, and it does not shrink after a build.

Admission uses **unused pool bytes + min(reclaimable physical memory, remaining
upstream quota)**. An index estimate larger than an empty pool's quota is rejected
before evicting resident indexes. The logical index budget still applies separately.

A CAGRA build (single, parallel, per shard, or a page-format graph rebuild) is
admitted on a value `N` that depends on the kNN graph algorithm (ADR-091). With
`final = n × (4 × ld + 4 × graph_degree)`, `ld` the dimension rounded up to a multiple
of 4, ρ `--rmm-scratch-permille`, `C3 = final + ceil(final × ρ / 1000)` and
`cap_ivf = final + ceil(final × cap_permille / 1000) + cap_mb`
(`--rmm-scratch-cap-permille`, `--rmm-scratch-cap-mb`):

| `build_algo` | `N` |
|---|---|
| `ivf_pq` | `min(cap_ivf, max(C3, final + 1 GiB + n × 64 KiB))` |
| `nn_descent` | `min(C3, final + ceil(n × (2 × ld + 512) × 1.35) + 1 GiB)` |
| `auto` | `min(C3, max(cap_ivf, the nn_descent bound))` |

The bounds come from the RMM pool peak of single builds on one A100 80GB with cuVS
26.04 (10k–15M rows, 128–1536 dimensions, `intermediate_graph_degree` 32–1024). IVF-PQ
scratch grows per row up to about 250k rows (3.4 GB for 100k × 768; 2.75 GB for
100k × 128, where C3 reserved 0.74 GB), then stays at a 6–12.5 GB workspace that no
longer follows `final`, so C3 alone under-reserved small IVF-PQ builds and
over-reserved every large one. NN-descent scratch grows per row (1,944 bytes per row
at 768 dimensions under `auto`). Small `auto` and `nn_descent` builds keep C3. ρ = 0
makes `N = final`. With the defaults, an A100 80GB (81,155 MiB of CUDA memory)
admits an IVF-PQ (or resolved `auto`) build with `graph_degree` 64 of up to about
13.4M rows at 768 dimensions and 7.0M rows at 1536 dimensions; AR8 refuses larger
ones. Under the default `managed` policy an `nn_descent` or unresolved `auto` build
can also be refused by AR7 first, depending on host memory, because its
large_workspace estimate includes the sort term (see Managed large_workspace).

`auto` hands the choice to cuVS, which picks NN-descent whenever NN-descent's first
buffers allocate, before the rest of its footprint is known. The daemon therefore
resolves `auto` to IVF-PQ (the parameters cuVS itself falls back to) when `final`, the
NN-descent cap and the sort workspace estimate together exceed the largest admission
limit of any usable GPU. The admission log then shows `algo=auto>ivf_pq`. On one A100
80GB a 10M × 768 `auto` build without this filled the GPU and was still running after
25 minutes, where IVF-PQ built the same rows in 73 s. An explicit `nn_descent` is not
resolved: a large one is admitted on its cap and, under the default `managed` policy
with `--managed-overcommit on`, its sort workspace can spill to host memory and run
that slowly.

The registry records `final`. A build that still runs out of GPU memory after
admission fails with SQLSTATE 53200 and evicts no resident index (there is no
evict-and-retry); raise `--rmm-scratch-cap-mb` (or `--rmm-scratch-permille` for
builds that keep C3) to reserve more. IVF-PQ index builds and index reloads
keep their own estimates.

While a request holds a GPU stream, host buffers that cuVS frees are released only
after that stream's queued work has completed, including when a failed build unwinds.
If waiting for the stream reports a CUDA error, the buffer is kept allocated
instead of freed, because work still queued may write into it. The daemon then logs
`[host_free_fence] stream wait failed: err=... stream=... device=...` with the bytes
kept and discards that request's GPU resources instead of reusing them. An index
build, extend, load or save that hit such a failure is reported as failed. The kept
memory is not reused until the daemon restarts.

A CAGRA single or parallel build must also fit the pool next to what is already
there (ADR-089): `pending + pool_used + N + headroom ≤ quota`. `pool_used` is the
pool's used bytes before eviction (resident indexes), `pending` is what builds already
admitted on that GPU hold (their `N` plus their `lw_ub`), and `headroom = max(256 MiB,
ceil(N × --rmm-build-headroom-permille / 1000))`, or 0 when the flag is 0. This build's
own `lw_ub` is not a term: the managed large_workspace is not pool memory. When the pool
is short, the shortfall goes to the build's eviction scope (`--build-evict-scope`,
§ 8) together with the logical-budget and physical shortfalls, after the AR6/AR7
large_workspace check: the residents the scope allows are evicted and the build is
admitted; if the scope allows too few but evicting idle unpinned indexes would make
room, the build is refused with AR5 and nothing is evicted (the default scope `none`
always lands here). AR8 refuses when no eviction could free the pool shortfall (it
exceeds the resident pool use or every evictable index), with nothing evicted, or when
the pool, read again after an eviction, is still short. AR8 also refuses with nothing
evicted while another build or lock-free GPU job (a sharded search, an HNSW export) is
using the same GPU's pool: that work can grow the pool during the eviction, so the
eviction might free nothing usable. Nothing is reserved on a
refusal. A REINDEX whose pool is short does not unload its own old copy (§ 8.5
self-replace applies only when the pool fits), and an AR5 decided by the pool
shortfall carries no "wait for reclaim" hint. Without a pool quota AR8 never applies. Sharded builds, reloads and manual
loads do not run it.

`pg_stat_gpu_search.vram_bytes` estimates retained dataset/graph memory; it does
not include unused pool reservation or transient workspace. Pool-backed frees
become reusable without returning their physical allocation to other CUDA users.
The maximum row-norm reduction used for CAGRA build/compaction uses RAFT's
RMM Thrust policy on the request stream, so its temporary device storage is
included in the current device resource's pool usage and quota when enabled.
cuVS may also allocate outside the current RMM resource (for example managed or
CUDA async scratch); the pool quota does not bound those allocations, CUDA context
memory, or total `nvidia-smi memory.used`. Record both pool status and physical GPU
usage when assessing memory pressure:

```sql
SHOW cuvs.rmm_pool_mb;
SHOW cuvs.rmm_pool_max_percent;
SHOW cuvs.rmm_pool_status;
```

The JSON has `initial_mb`, `maximum_percent`, and a `devices` array containing
`device_id`, `maximum_bytes`, `reserved_bytes`, and `used_bytes`, followed by
`version` (4), `scratch_permille`, `scratch_cap_permille` and `scratch_cap_mb`. New keys are only appended after these. A disabled pool
reports initial/percentage zero and an empty device array. An absent or incompatible
daemon reports `unavailable`, not a fabricated zero. These are read-only settings;
changing them with SQL SET cannot replace a live allocator. See ADR-085 for the
measured default rule and its single-GPU scope.

### Managed large_workspace for CAGRA builds (ADR-088)

Under `--cagra-build-overflow managed` (default) a `cagra` build's large_workspace
comes from a build-only CUDA managed-memory resource that is installed after the
build borrows its resources and restored before they return to the pool, on every
exit path. It is outside the RMM pool, the quota and the logical budget, so
`SHOW cuvs.rmm_pool_status` pool usage and `nvidia-smi` can disagree during such a
build. If GPU memory runs short, large_workspace pages can move to host RAM.
This does not guarantee progress when physical GPU memory is exhausted (see the
physical backing guard below). A spill can slow the build (not measured), and
the requester receives:

```
NOTICE:  pg_cuvs: build used managed memory spill (large_workspace peak <MiB>, physical free <MiB>); the build may be slower than usual
```

Only the large_workspace part can spill. The in-pool part of the build is still
admitted against the pool and can still fail with an out-of-memory error after
admission. Before a managed build starts, the daemon estimates
`lw_ub = ceil(L_shape × lw_margin_permille / 1000)` with
`L_shape = n·(5·igd + 4)` bytes for an IVF-PQ build (`ivf_pq`, or `auto` resolved to
`auto>ivf_pq`) and `L_shape = max(4·n·ld + 4·n·igd, n·(5·igd + 4))` for `nn_descent`
and `auto` (`ld` = dim rounded up to a multiple of 4, `igd` =
intermediate_graph_degree; ADR-092: the measured large_workspace peak of every
IVF-PQ build was the second term, of every NN-descent build the first) and refuses
the build when
`max(0, N_m − (reserved − used)) + lw_ub + lw_pending` exceeds physical free GPU
memory (overcommit `off`: AR6, 53400) or exceeds it by more than the host guard
`min(MemAvailable/2, cgroup remaining/2)`, where a cgroup's remaining is `memory.max − (memory.current − reclaimable page cache and slab)` (overcommit `on`: AR7, 53200; an
unreadable cgroup or cgroup v1 gives a guard of 0). `lw_pending` is the sum of
`lw_ub` over managed builds already admitted on the same GPU. The estimate is not
an upper bound.

**Physical backing guard.** Before CAGRA single, parallel or shard builds,
direct IVF-PQ builds, HNSW file builds and CAGRA compaction enter cuVS, the daemon
checks raw `cudaMemGetInfo` free memory on the selected GPU. Below **32 MiB**
(33,554,432 bytes), or if the query fails, it defers the operation with
SQLSTATE **53200**, reason `PHYS`, and a NOTICE naming physical memory pressure.
Retry after other GPU users release memory; a daemon restart is not needed for
this rejection. Idle RMM pool bytes and cached CUDA async allocations do not
count: they cannot back the SDK's HMM access to pageable host metadata or its
direct managed allocations. The default overflow policies remain `managed` and
overcommit `on`; ordinary builds keep their existing algorithm and allocator.

This is an exhaustion mitigation, **not a memory reservation or a bound on a
build's peak**. The 32 MiB floor leaves margin above the observed sub-MiB failure,
but does not prove that all shapes fit. Another process, a concurrent build or
later SDK allocations can consume the sampled free memory before an HMM fault.
Sticky CUDA errors and daemon abort remain possible in that race. Use GPU
isolation or coordinate physical memory use when that risk is unacceptable.
The guard does not change the SDK's host memset or direct managed allocations.

`SHOW cuvs.rmm_pool_status` includes `build_physical_floor_bytes` and
`physical_build_guard`, an array of `device_id`, `rejects`, and
`last_reject_free_bytes` (0 before any rejection; check `rejects`). Counters reset
on daemon restart and stay separate from `rejects_ar0` through `rejects_ar8`.
The requester can also inspect `pg_cuvs_last_rejection()` (`reason=PHYS`,
`need_mib=32`, `phys_free_mib`). Logs use `[physical_build_guard]` with the
operation, GPU, database/index OIDs, raw free bytes, floor and `retryable=1`.
The text payload adds `PHYS n=32 u=<MiB>` without changing the IPC frame size;
deploy the extension and daemon together so both recognize the new reason.

Status keys appended to `SHOW cuvs.rmm_pool_status`: `cagra_build_overflow`,
`managed_overcommit`, `lw_margin_permille`, `oom_score_adj`,
`oom_score_adj_effective` (-1 when not read), `oom_score_adj_result` (the startup
line), and `managed_lw`, an array of `device_id`, `lw_pending_bytes`,
`managed_spill_builds`, `managed_spill_bytes_max`. The daemon logs one
`[managed_lw]` line per cagra build (`policy`, `lw_ub`, `lw_peak`, `spill`,
`free_at_peak`, `lw_pending_after`, `applied`, `restored`, `live_end`).

**Host protection.** Spill uses host RAM, so the host OOM killer can still end the
daemon; the guard and the settings below lower that risk but do not remove it, and
their effect depends on kernel settings. In the daemon's systemd unit, raise
`OOMScoreAdjust=` (for example `500`, matching `--oom-score-adj`) so the kernel
kills the daemon before PostgreSQL, and set `MemoryMax=` to bound the daemon's host
memory. The startup log line reports `oom_score_adj=<n> applied`,
`oom_score_adj kept current <n>`, or `oom_score_adj not applied: <reason>`
(`value 0`, `permission denied`, `not Linux`).

---

## 4. Reloptions

### `flat`

| Reloption | Type | Default | Range / values | Notes |
|-----------|------|---------|----------------|-------|
| `precision` | enum | `float32` | `float32`, `float16` | Resident BF index precision. `float16` halves corpus VRAM (N·dim·2 B vs ·4 B) but quantizes corpus and query, so float32 top-k identity/recall is not guaranteed; falls back to `cuvs.bf_precision` GUC if not set |
| `index_dir` | string | (uses `cuvs.index_dir`) | path | Per-index artifact directory; same semantics as `cagra` (ADR-045) |

VRAM sizing: `float32` requires N·dim·4 bytes resident (e.g. 1M×1024 ≈ 4 GB); `float16` halves
it. If the corpus does not fit in free VRAM at build time the daemon returns a dedicated
no-fit error ("corpus N·dim·4B exceeds free VRAM; try precision=float16, shard, or use
cagra/ivfpq") rather than silently failing.

### `cagra`

| Reloption | Type | Default | Range / values | Notes |
|-----------|------|---------|----------------|-------|
| `graph_degree` | int | `64` | 8–512 | CAGRA output graph degree. A build above 224 raises a WARNING and keeps the requested width; it is not narrowed or refused. 224 is the largest width a CAGRA index scan can search on the GPU because the multi-CTA kernel keeps 32 + graph_degree candidates in a buffer of 256. The planner reads the built width from the page metapage or the legacy graph artifact. Older page indexes with no recorded width are checked at search time. A legacy index falls back to the reloption when its artifact cannot be read. A wider graph uses exact CPU search. An index scan, a sharded or small batch, and a batch whose itopk is above 512 use the CPU; a large unsharded batch that cuVS can search with the single-CTA kernel, and `cuvs.search_mode = 'brute_force'`, still use the GPU. `cuvs_filtered_knn` searches by brute force and is not affected. Rebuilds and restores preserve the requested width and warn the same way. CPU exact search latency is the heap scan cost of the table, not the graph size: measured warm on one CPU container, `LIMIT 10` took 11 ms over 100,000 x 96 and 284 ms over 1,000,000 x 96. Use `ALTER INDEX ... SET (graph_degree = 224)` and `REINDEX` when GPU index scans are wanted. Compaction rebuilds the graph at this degree |
| `intermediate_graph_degree` | int | `128` | 8–1024 | Must be ≥ `graph_degree` (fail-closed) |
| `build_algo` | enum | `auto` | `auto`, `ivf_pq`, `nn_descent` | CAGRA build algorithm. The IVF-PQ kNN search (`ivf_pq`, or `auto` when cuVS picks IVF-PQ) uses fp32 LUT, internal and coarse distances when 4 x max\|x\|^2 of the corpus (max\|x\|^2 for inner product and cosine) reaches 65504, the fp16 maximum; otherwise cuVS's fp16 defaults stay. The daemon logs `[cuvs_cagra_build_multi] knn precision` with the bound and the choice. Compaction (`pg_cuvs_compact`, VACUUM) rebuilds the kept rows with cuVS's `auto` choice under the same rule, whatever this option is, and logs `[cuvs_cagra_compact] knn precision`; `REINDEX` rebuilds with this option |
| `index_dir` | string | (uses `cuvs.index_dir`) | path | Per-index artifact directory (ADR-045); self-describes in `reloptions` so no-GUC sessions still find it |

**Page format (default).** An expression CAGRA index
uses page storage only when its result type declares `vector(n)` with
`1 ≤ n ≤ 2030`; an expression without a declared dimension or above that limit
uses legacy storage, regardless of table contents, TRUNCATE, or REINDEX. Pending
page records hold the vector evaluated by PostgreSQL. Folded records use TID
slots. Rebuilding the graph from those slots requires reevaluating the expression.

With `cuvs.search_mode='brute_force'`, a page-format Index Scan searches a
brute-force copy of the daemon's graph for the `cuvs.bf_precision` in use and
merges any pending rows. When that copy is missing, the scan uses exact heap
search and the daemon prepares the copy after replying, as it does for
`pg_cuvs_batch_search` and `cuvs_filtered_knn`. This holds after a fold, with
pending rows and with `cuvs.page_resident_search=on`. Later scans use the copy
once it is ready. The daemon prepares no copy for a fold candidate that awaits
PostgreSQL's acknowledgment, a graph retained for older snapshots, or a graph
recovered with placeholder rows or slots outside the GPU graph. Scans of those
graphs keep using exact heap search.

**Resident pending search.** With matching page-format builds of PostgreSQL's
extension and its daemon, `cuvs.page_resident_search` defaults to `on`. Change
it in `postgresql.conf` and restart the preloaded primary. A regular CAGRA Index Scan can reuse the daemon's committed pending
prefix and send at most 4,096 remaining positions. PostgreSQL scores larger
unsupplied ranges in 4,096-position chunks. The search admits up to 200,000
pending positions relative to the selected graph and verifies each returned
candidate against the scan snapshot. Retained graphs for old snapshots count
toward the daemon's VRAM budget.

With native page-format fold support, `cuvs.resident_supply` defaults to `on`
and starts a background supplier that visits page-format CAGRA indexes and
releases expired graph history. Change this setting at restart. The worker uses
the daemon's `--page-overlay-host-bytes` budget.

Native page-format daemons can opt into GPU scoring for the resident prefix
with `--page-overlay-gpu-min-rows`. The default `0` keeps CPU scoring.
`--page-overlay-gpu-cache-mb` caps the mirrors and scoring workspace per GPU
(default `1024` MiB). GPU scoring requires an RMM pool. New allocations use
existing pool backing and defer while a fold is active. A fold that needs
backing can suspend GPU scoring and reclaim the device allocations and the
workspace. When a fold cannot reserve host staging, the daemon can reclaim
workspaces across all devices for its next attempt. If enough rows cannot use
the GPU, the daemon scores the prefix on the CPU.

Each cached device mirror follows its immutable host chunk. It is released
when the last graph or cursor releases that chunk. The host budget charges
packed vectors and mirror metadata together at chunk allocation, and charges
the pinned scoring workspace separately. The GPU cap and
daemon VRAM admission also account for the device allocations. Nonstandard
host floating-point modes use the CPU. The selected
device returns scores through pinned memory. The daemon resolves uncertain
scores with its existing ordered CPU calculation and passes all finite scores
to the resident cursor's visibility checks.

**Native page-format fold (default).** Build both the extension and daemon
with the same settings and use the
matching cuVS `cpp/src` tree as `CUVS_BETA3A_SDK_SOURCE`. The fold reads only
unpatched v26.04.00 headers: `scripts/fetch-cuvs-fold-source.sh DIR` places them
and prints the path, and `infra/brev/bootstrap.sh` and the GPU workflows set the
variable this way. Set `PGCUVS_BETA3A_GPU_FOLD=0` to keep page storage without
native folding. On a preloaded primary, `SELECT pg_cuvs_compact('index_name');` folds
the pending rows of the specified page-format CAGRA index into its GPU graph.
Each step either supplies up to 4,096 committed pending positions to the
daemon or publishes one fold the daemon has prepared. The call repeats these
steps until the graph includes every pending row present when the call
started, polling every 100 ms while the daemon prepares a fold. A call that
finishes is silent and logs each step at `DEBUG1`. Supply stops before the
first pending row the step's snapshot cannot see, such as a row of an open
transaction or a deleted row that VACUUM has not processed. Once the rows
before it are folded, the call returns without a message. If no step
supplies rows or folds for 30 seconds, the call returns with a `NOTICE` that
pending rows remain. Supplying rows appended after the call started also
counts as progress, so while the daemon defers folds and rows keep arriving,
the call keeps running until the overlay is full or the call is cancelled. Call it again to continue. `statement_timeout` and query cancellation
interrupt the call during or between steps. An unavailable daemon or graph, a
missing base GPU graph, a full overlay host budget and a shortage of shared
memory or worker slots end the call with a `NOTICE`. The call's supply
requests make the rows they cover eligible for a fold at once, so the default
`CUVS_PAGE_FOLD_BATCH_ROWS` policy's 100-position minimum and 300-second wait
do not apply to them. Until those rows are folded, the exemption covers every
row supplied to that graph, including rows the background supplier supplies
meanwhile; after that, rows supplied later keep the normal policy. A daemon without this request support
ignores it and applies the normal policy. The function uses the existing
index-owner check. Use a writable statement outside a transaction block or
subtransaction: each step publishes in its own background-worker
transaction, which the caller cannot roll back. Folding requires an existing
base GPU graph.

After the pending rows are folded, `pg_cuvs_compact` compacts the page-format
graph with legacy semantics. When VACUUM has marked graph slots dead, or the
index's `graph_degree` differs from the graph's width (for example after
`ALTER INDEX ... SET (graph_degree = ...)`), the daemon rebuilds the graph
from the live slots of its resident copy at the index's `graph_degree` and
`intermediate_graph_degree`, with the same builder and fp16 rule as legacy
compaction. PostgreSQL then writes new TID pages and publishes the rebuilt
graph as a new base; one WAL record switches the metapage and the fold log
to it: the slot count becomes the live row count, the dead-slot count
becomes 0, and rows that arrived during the call stay pending. The messages are the legacy ones: a `NOTICE`
`pg_cuvs: compaction rebuilt index "..." at graph width N (was M)` when the
width moved to `graph_degree`, a `WARNING` `... kept graph width N: ...` when
`intermediate_graph_degree` is below `graph_degree`, and nothing when there is
nothing to compact or the width is unchanged. The daemon decides that only
with the index's graph resident; without it, the call reports an unavailable
graph as below even when there is nothing to compact. A rebuild uses the fold
admission rule: it never evicts another index, and it needs VRAM for the new
graph while the old graph stays resident. If VACUUM, a fold or another
rebuild changes the index while the daemon builds, the result is discarded
and the rebuild is retried once. When the rebuild worker is cancelled, or stops
waiting for the daemon (600 seconds), before the daemon's reply reaches it,
the daemon frees the new graph instead of keeping it unpublished. A worker
cancelled after the reply reached its socket but before it read the reply
still leaves that graph in daemon VRAM until the daemon restarts. In `pg_cuvs_compact`, a `NOTICE` reports a
rebuild that could not run (busy index, changed index, GPU memory,
unavailable graph, worker slots); call `pg_cuvs_compact` again or let the next
VACUUM compact the index. VACUUM logs these at `DEBUG1`, as it ignores a
failed legacy compaction.
VACUUM compacts page-format indexes as it does legacy indexes:
`amvacuumcleanup` rebuilds when the index has dead slots, and `ambulkdelete`
rebuilds when the graph rows it removed (not pending rows) reach
`cuvs.compact_delete_ratio` of the graph's slots. VACUUM waits for the
rebuild as it waits for a legacy compaction. The rebuild worker waits for
the index's short page locks held by scans, folds and VACUUM instead of
giving up, and writes the new TID pages without blocking them; only the
final check and publication exclude them briefly. A graph that recovery
rebuilt with placeholder rows, or that still has proxy rows, is not compacted
until a later recovery replaces it. Scans whose snapshot predates the rebuild
use exact heap results. The rebuild runs in one background-worker
transaction that holds a transaction ID, a snapshot and a `RowExclusiveLock`
on the index while the daemon builds, for up to 600 seconds per attempt and
at most two attempts. Like any long transaction, it holds back the cleanup
horizon of VACUUM for the tables of its database, and `DROP INDEX`, `REINDEX` and other
DDL that needs an `AccessExclusiveLock` on the index wait for it. The
transaction ID marks the new base's checkpoint as in progress, so checkpoint
reconciliation cannot remove it before PostgreSQL publishes the base. The
metapage counts published rebuilds in `compact_count` and records the last
one's time, which `pg_stat_gpu_search` reports as `compact_count` and
`last_compact_at`. The old base's TID extents become free for later
folds and rebuilds of the index once every snapshot taken before the
rebuild has ended, except those written by `CREATE INDEX`, which `REINDEX`
reclaims. A rebuild reuses the pending list, so existing pending pages are
not reclaimed either.
On a preloaded primary, a background worker recovers WAL-logged page-format
CAGRA indexes after a daemon or PostgreSQL restart. It checks a saved GPU graph
against the committed page history and reads any missing rows from PostgreSQL.
It asks the daemon before it visits a database. A database in which the last
visit found nothing to recover is visited again after 60 seconds, which also
runs the routine checkpoint reconciliation, and at once when the daemon has lost
a graph there, when a recovery check found one missing, or when a scan named an
index the daemon holds no graph of (at most once a minute for each database). A committed index
the daemon has no record of, such as one built in a transaction that was still
open when the daemon restarted, is recovered within those 60 seconds.
The daemon stores checkpoints and their manifests in the index's storage
directory, honoring its `index_dir` option.
A compaction rebuild checkpoints the new base before PostgreSQL publishes it.
Recovery uses only checkpoints of the base the metapage names; checkpoint
reconciliation removes those of a replaced base, or of a rebuild that was
never published, once their builder transaction has ended.
When a suitable checkpoint is unavailable, the worker can rebuild the GPU
graph from PostgreSQL. Searches can use exact heap results while the GPU graph
is unavailable.

The daemon reads these environment variables at startup. Restart it to apply
a change.

| Variable | Default | Effect |
|----------|---------|--------|
| `CUVS_PAGE_FOLD_BATCH_ROWS` | `0` (or unset) | Uses the existing GPU fold algorithm, with up to 16,384 pending positions per fold. A graph becomes eligible at 100 pending positions or after 300 seconds with pending positions. An integer from `1` to `16384` enables optimized folding, caps the number of positions at that value and makes the graph eligible from the first pending position. Other values log a warning and use the default policy. |
| `CUVS_PAGE_FOLD_PROFILE` | `0` (or unset) | `1` enables diagnostic `[page_fold_phases]` lines in either fold mode. The lines report `staging_us`, `input_us`, `dataset_us`, `graph_setup_us`, `incoming_us`, `search_us`, `rank_us`, `reverse_us`, `scatter_us`, `final_graph_us` and `host_graph_cache_hit`. Timing can add GPU synchronization. Other values log a warning and leave profiling off. |

Set `--page-overlay-host-bytes` to cover the supplied overlay, packed fold
input and host mirrors of the expanded output. The existing path mirrors the
graph and dataset. Optimized folds can copy the dataset directly between GPU
buffers when the dataset row stride equals the vector dimension. That path
only needs a host graph mirror. Each fold producer can retain one host graph
buffer for the next fold of the same graph chain, with its allocated capacity
charged to the same budget. The producer frees it when switching chains,
after 30 seconds without a successful update, or on thread exit. The fold
can use an SDK-owned host graph when the cache allocation cannot fit.
Supply and fold requests under host-budget pressure reclaim idle buffers
across devices. Producers release borrowed buffers when their current fold
finishes if a request reported pressure in the meantime.

The daemon environment variable `CUVS_PAGE_FOLD_HEADROOM_PERCENT` accepts
an integer from 0 to 100 and defaults to 0. With the default, RMM pool
fragmentation can defer folds during sustained writes. For write-heavy
workloads, set `CUVS_PAGE_FOLD_HEADROOM_PERCENT=10` in the daemon service
environment and restart the daemon. Optimized append-only CAGRA page folds
can then reuse space reserved for extra rows at BUILD. Promotion uses the
existing BUILD reservation and the existing RMM pool backing. If the reservation
cannot hold the original and replacement during the copy, or the pool cannot
supply the replacement without growing, the index uses ordinary storage.
Checkpoint recovery uses ordinary storage. Prefix sharing applies only to
graphs created by `CREATE INDEX` or `REINDEX`. After a daemon restart, a
reload following eviction, or a compaction rebuild, the index loads into
ordinary storage without prefix headroom and behaves like 0% for prefix
sharing until the next `REINDEX`. While running without prefix headroom (or
after the reserved rows are exhausted), a long-lived snapshot holding older
graph generations can fragment the RMM pool and stall subsequent folds.
If CUDA cannot confirm that a promotion copy has finished, the daemon fails
that build, retains the full build reservation as a quarantined charge (which
can exceed the 10% prefix headroom), and disables further prefix promotion
on the affected device until restart.

Current and older graph generations can share the immutable rows of that
dataset. The daemon charges the full capacity once and logs used rows,
capacity and unused bytes in `[fold_prefix]`. At 10%, the reservation can
reduce another tenant’s admission headroom near the limit by up to 10% of
the original dataset per index, rounded up to a whole row. For one million
768-dimensional FP32 vectors, the extra reservation is 307,200,000 bytes
(about 293 MiB). A request near the device limit can be deferred or rejected.
Once the reserved rows are used, a subsequent fold may need a new dataset
allocation.

With the RMM pool enabled, a fold reuses the pool's existing backing and can
defer when that backing cannot satisfy its allocations. A fold cannot grow the
pool's backing, which could stay resident after the fold yields to a build.

The daemon preserves the parent and candidate under memory pressure once it
has selected a `FOLD_READY` reply for transmission. The graphs stay protected
until the matching `FOLD_COMMITTED` or a PostgreSQL lifetime change. A lost
reply or acknowledgment can therefore leave two graphs resident. Competing
builds in that interval can receive existing admission rejections, including
`AR8` when the RMM pool cannot provide the required capacity. The foreground
zero-new-rejections gate covers requests without memory pressure during the
GPU fold before READY. Zero new rejections under pressure, including the
READY-to-COMMITTED interval, will be revalidated in γ.

Known admission limits of the experimental flag (sizes in MiB):

- BUILD placement can choose a GPU without accounting for the RMM headroom
  that the actual admission check requires. For two GPUs with budget and
  quota 2,048 each, a BUILD needing 1,280 and headroom 256, GPU 0 can admit
  the build by evicting an eligible LRU of 1,280 out of its 1,536 used. GPU 1
  uses 1,537, including an unoffered candidate of 641 and eligible LRU of
  256. Together they cover the placement shortfall of 769. They cannot
  cover the actual pool shortfall of 1,025, so placement on GPU 1 can still
  return `AR8`.
- A legacy EXTEND can wait for a fold on GPU 0 while UNLOAD then LOAD moves
  its index to GPU 1. With 1,537 used on GPU 1, a 600 increase and a 2,048
  cap, the request is short by 89. An unoffered candidate of 513 on GPU 1
  stays in place because the request waited on GPU 0, so EXTEND returns the
  existing status 5 (`not enough VRAM for extend`).
- With RMM, discarding an unoffered candidate of at least 16 can reduce the
  live ledger while the pool keeps its backing. If raw free memory remains
  16 after the discard, the unchanged 32 MiB floor can still reject the
  build with `PHYS`.

Sustained inserts can still drive search p99 into seconds when pending rows
force exact heap search.

### `ivfpq`

| Reloption | Type | Default | Range | Notes |
|-----------|------|---------|-------|-------|
| `n_lists` | int | `1024` | 1–65536 | IVF cluster count |
| `pq_bits` | int | `8` | 4–8 | Bits per PQ code |
| `pq_dim` | int | `0` (auto → ~dim/2) | 0–65536 | PQ subspace count |
| `index_dir` | string | (uses `cuvs.index_dir`) | path | Per-index artifact directory; same semantics as `cagra` (ADR-045) |

### `pg_cuvs_hnsw`

| Reloption | Type | Default | Values | Notes |
|-----------|------|---------|--------|-------|
| `source` | string | `` | a `cagra` index name on the same table, legacy or experimental page format | empty = private direct HNSW file build from the heap (op23), without a persistent CAGRA index |
| `mode` | string | `nsw` | `nsw`, `hnswlib`, `hnsw`, `hnswlib_file` | `nsw` and `hnswlib` are recommended. With `source`, `nsw` and `hnsw` give the same graph: level 0 from the CAGRA graph and upper layers built by the daemon on the host. Since 0.9.3 this path checks the pgvector version as the heap build does (outside the supported range is an error, not a warning) |
| `m` | int | `32` | 2–100 | Heap builds use `m` as the HNSW neighbor capacity, including the pgvector maintenance fallback of a source index. With `source`, the converted graph supplies M. A differing explicit value produces a warning. |
| `ef_construction` | int | `64` | 4–1000 | Sets construction effort for direct heap builds. The build records the configured value in the index metapage. A conversion from a legacy CAGRA index uses the option only for that metapage value during the build. pgvector maintenance fallback uses at least `2 * m`. |
| `build_algo` | enum | `auto` | `auto`, `ivf_pq`, `nn_descent`, `ace` | Direct heap build only; cannot be combined with explicit `source` |

A heap build reserves `m` neighbors per upper layer and 2 × `m` at level 0. The metapage records
`m`, which later inserts use. The GPU requests degree 2 × `m` and reduces it for small inputs.
`pg_cuvs_hnsw_build_info()` reports the constructed graph width as `graph_degree` and adds
`graph_degree_limited_by: "input_rows"` when that width was reduced. Tiny graphs may include
padding in their serialized width. The daemon removes that padding from the serialized neighbor counts before import.
Choose `m` above 3 for general use. Values 2 and 3 substantially lowered recall in a 5,000-row
test (128 dimensions), and quality depends on the data.

In source modes `nsw` and `hnsw`, the converter caps the CAGRA degree at 64 and rounds it down
to an even number, then divides by two. Modes `hnswlib` and `hnswlib_file` read M from the SDK
or file header. Omit `m` to inherit that value, including an existing header with M above 32.
A differing explicit `m` produces one warning per build and the build uses the graph's M.
The explicit value still applies when maintenance rebuilds the index from the heap through
pgvector, so the index then has that M.
Use `(pg_cuvs_hnsw_layer_counts('index_name')).m` to see the built value.
`ALTER INDEX ... SET (m = ...)` changes the stored option without rebuilding the index. The new
setting applies on the next `REINDEX` or other rebuild.
Use `ALTER INDEX ... RESET (m)` to restore the default for a future heap build or inherit M on the
next source conversion.

An `m` stored on an existing heap-built index by an earlier release starts
affecting its graph on the next rebuild, including a restore. A heap build without
an explicit `m` on a table with 1–64 rows now stores M 32 and reserves slots
for it. The graph itself can still use its smaller width from the row count.

The query below finds valid heap-built indexes whose explicit option differs
from the M they currently store. It reads index pages through
`pg_cuvs_hnsw_layer_counts` and requires SELECT on those tables.

```sql
WITH heap_indexes AS MATERIALIZED (
    SELECT c.oid::regclass AS index_name, opt.option_value::integer AS configured_m
    FROM pg_class c
    JOIN pg_am a ON a.oid = c.relam
    JOIN pg_index i ON i.indexrelid = c.oid
    CROSS JOIN LATERAL pg_options_to_table(c.reloptions) opt
    WHERE a.amname = 'pg_cuvs_hnsw' AND c.relkind = 'i' AND i.indisvalid AND i.indisready
      AND opt.option_name = 'm'
      AND NOT EXISTS (
          SELECT FROM pg_options_to_table(c.reloptions) src
          WHERE src.option_name = 'source' AND src.option_value <> ''
      )
), sizes AS MATERIALIZED (
    SELECT index_name, configured_m, (pg_cuvs_hnsw_layer_counts(index_name)).m AS built_m
    FROM heap_indexes
)
SELECT * FROM sizes WHERE configured_m IS DISTINCT FROM built_m;
```

For later inserts, pgvector reads `ef_construction` from the index reloption.
`ALTER INDEX … SET (ef_construction = …)` changes that option for subsequent
inserts. The value recorded in the metapage is refreshed by `REINDEX`.

A CAGRA source must be valid and free of pending inserts and deletes. A stale
source or pending sidecar records cause the conversion to fail with a hint to
rebuild the source or build the HNSW index from the heap. The target must use
the same index key and predicate as the source. A cast of the same vector key
to `halfvec` is supported. The deprecated `pg_cuvs_build_hnsw()` function creates
its target with the source key and predicate.

During a regular `REINDEX` or table maintenance that rebuilds an existing
index, pgvector builds the target from the current heap if the CAGRA source
has pending changes, belongs to a previous heap generation, or cannot supply
a matching file export. The stored `source` option is preserved. Explicit
source conversions still require a verified source. The deprecated function
holds a table lock that blocks writes until its transaction ends.

The heap build can take longer and uses `maintenance_work_mem`. Its graph
may differ from the source graph. It uses the stored `m` and raises
`ef_construction` to at least `2 * m` for the build if needed. When it raises
that value, the build runs serially and leaves the catalog options unchanged.

**Page-format sources.** A page-format
CAGRA index can be a source in every mode and for `pg_cuvs_build_hnsw()`.
The conversion reads the index's published head and the heap TIDs of its
slots, and the daemon exports the GPU graph of exactly that head (IPC opcodes
76–79). A source is refused with SQLSTATE `55000` and
a hint when it

- has pending inserts (`has pending inserts`). With native page-format
  folding the hint names `pg_cuvs_compact`: repeat it until the pending rows
  are folded, or `REINDEX` the source.
- has slots that VACUUM removed (`has rows removed by VACUUM`). Page format
  has no compaction, so only a `REINDEX` of the source removes them.
- has no GPU graph (`has no GPU graph`), which a build of fewer than two rows
  leaves.
- is not resident in the daemon with that head (`is not resident in
  pg_cuvs_server`), for example while the daemon restores it after a restart.

When recovery restored the head's graph from an older checkpoint, the graph
holds only the slots that checkpoint had, and the daemon keeps the slots
folded after it as proxy rows. The conversion imports the graph rows and
inserts the other slots from the heap with pgvector's insert, as rows
inserted after a conversion are, and a NOTICE reports how many
(`inserted N rows from the heap after the M graph rows`). As a heap build
does, it inserts every row that some transaction can still see and skips
rows that no transaction can see any longer; the NOTICE detail counts them.

Without a usable checkpoint, recovery rebuilds the graph from the heap and
gives each row it finds deleted a copy of another row's vector. Graph rows
with such placeholders, in that graph or in a graph restored or folded from
it, are refused with `was rebuilt with placeholder rows` (SQLSTATE `55000`).
The daemon reports this refusal, so a `REINDEX` of an existing target fails
with it too (see below). `REINDEX` the source first. Placeholders among proxy
rows do not matter, because the conversion reads those slots from the heap.
After a fold of such a restored graph they are graph rows too, and the folded
graph is refused the same way.

These messages differ from the legacy messages about `.delta`, `.tombstone`
and `.stale` files. Without a running daemon the conversion fails with
`pg_cuvs_server is unavailable`. A daemon older than the extension answers
the new opcodes with `unknown op`; the error reports status 1 and the hint
asks to restart `pg_cuvs_server` after installing the extension. A daemon
that has the opcodes but predates the conversion of a graph restored from an
older checkpoint refuses that graph with `was restored without all of its
rows`, and the hint also asks to restart it.
For `mode = 'hnswlib_file'` the daemon passes the hnswlib file that a build
with `cuvs.cpu_hnsw_fallback = on` wrote into the index's storage directory.
The build syncs the file and records its size and CRC-32 in
`index.hnsw.crc` before it returns, and each export checks the file's
identity and the CRC-32 of the copy it sends. On builds with native folding
the file is also used after a daemon restart, when recovery restores that
build's graph from its checkpoint. Only the head that build published has
that file. A head with folded rows, a build without the setting, a build of
fewer than 16 rows (which serializes no hnswlib file even with the setting)
or a file that no longer matches its record fails as a legacy source without
a binding does (`hnswlib_file sidecar has no matching CAGRA generation
binding`, SQLSTATE `55000`). `REINDEX` the source with the setting on to write
a new file, except below 16 rows, where only modes `nsw` and `hnsw` or a heap
build apply: mode `hnswlib` serializes no stream there either and fails with
the not-resident error. A failure to read the file reports
`could not read the hnswlib file` (SQLSTATE `58030`).
During a regular `REINDEX` or table maintenance of an existing target, the
conditions that PostgreSQL finds in the index and heap before it asks the
daemon (pending inserts, slots removed by VACUUM, no GPU graph, a different
heap generation, an unreadable index page) rebuild the target from the heap
as for a legacy source, and so does a `hnswlib_file` head without its file.
`VACUUM FULL` and `CLUSTER` also rebuild it from the heap while the source
still waits for its own rebuild. Errors that the daemon reports (`is not
resident in pg_cuvs_server`, `was rebuilt with placeholder rows`, `was
restored without all of its rows` from an older daemon, `pg_cuvs_server is
unavailable`, `unknown op`, `could not read the hnswlib file`) fail the `REINDEX` or maintenance command, as a legacy source fails
when its daemon cannot export it. Retry once the daemon holds the head,
`REINDEX` the source first, or drop and recreate the target without a
source.

Source-based `CREATE INDEX CONCURRENTLY` and `REINDEX INDEX CONCURRENTLY`
require a source without pending changes at the start of the build. The build
snapshot checks the imported heap TID and vector pairs, and PostgreSQL
validates the target and fills missing rows before it becomes valid. Rebuild a
source with pending changes before retrying, or use an ordinary rebuild of the
existing HNSW index. A heap tablespace move changes the heap generation and
requires a new source build for explicit conversion.

For a legacy source, the `hnswlib_file` mode opens files in the source index
directory and requires a build-time binding between the HNSW graph and the source CAGRA's
TID file. The binding records each file's device, inode, size and SHA-256.
Verification reads both files to compute their digests.
A failed CAGRA rebuild preserves the binding when it restores the same files
with unchanged contents. Earlier versions could import an older graph after the source
changed. A missing or invalid binding now causes conversion to fail with
SQLSTATE `55000`. Files written by earlier versions have no binding, so their
conversion fails until the files are regenerated. Choose `mode = 'nsw'` for a clean resident source, or set
`cuvs.cpu_hnsw_fallback = on` and run `REINDEX` on the source to regenerate
its files. If a failed `CREATE INDEX CONCURRENTLY` leaves its target in
`pg_index` with `indisvalid = false`, run `DROP INDEX` on that invalid
target before retrying.

The in-memory `hnswlib` mode exports the graph and TIDs together. Restart the
daemon after upgrading the extension so both support paired export. When an
export repeats a TID with the same vector, the target is built from the heap
using pgvector. An explicit conversion rejects repeated TIDs that carry
different vectors. Maintenance can rebuild the target from the heap in either
case.

For direct heap construction, `auto` uses tiny exact GPU construction below 16 rows and
otherwise the resident IVF-PQ route while its estimate fits the host and GPU budgets.
Over the budget, `auto` spills to ACE on disk by default and says so with a NOTICE
(`pg_cuvs: build_algo=auto exceeded the resident budget (need X, budget Y); building
with ACE on disk`, DETAIL with the disk requirement and directory) and, after the
build, the completion NOTICE `auto selected ACE-disk (<P> partitions)`; the receipt
records `requested_algo=auto`, `route=ace_disk`, `auto_overflow=true`. To refuse
instead (SQLSTATE 54000 with a `build_algo=ace` hint), start the daemon with
`--hnsw-auto-overflow error`. Below 256 rows an over-budget `auto` is refused either way.
ACE indexes can differ from resident IVF-PQ in recall and latency. Because the route
depends on the budgets at build time, a restore or `REINDEX` on a smaller host can
rebuild an `auto` index as ACE (or, with `error`, fail); set `build_algo` explicitly to
pin the route. Explicit `ivf_pq` and `ace` never read the flag.

When the table has statistics (`pg_class.reltuples` > 0, i.e. after `ANALYZE`), the
route and the disk precheck are decided from `reltuples` and the declared dimension
BEFORE the heap scan, so a refusal or the ACE NOTICE comes before any row is spooled;
the build re-decides from the spooled row count. Without statistics the decision comes
after the scan. The receipt field `route_decided` says which
(`before_scan_from_statistics`, `after_scan_no_statistics`, or
`after_scan_preflight_unavailable` when statistics existed but the pre-scan forecast could not be
obtained from the daemon). Stale statistics can
mislead the early decision; run `ANALYZE` first. The `cagra` AM likewise refuses a
certain AR0 (estimated final size over the per-GPU limit, unsharded) before its scan
when statistics exist.
A partial index (`CREATE INDEX ... WHERE`) holds only the rows its predicate accepts,
which `reltuples` does not tell, so none of these checks runs before its scan: the
`pg_cuvs_hnsw` route is decided after the scan (the receipt says
`after_scan_preflight_unavailable`), and `cagra` and `flat` skip both the AR0 refusal
and the `cuvs.max_build_mem_mb` estimate. The build memory limit is then enforced on
the rows actually read, so a partial build that does not fit is refused only after
it has scanned enough rows to exceed the limit, not before the scan.
Explicit `ace` consumes the matching patched SDK/planner and a private disk workdir.
`nn_descent` requests a resident NN-descent base graph and never falls back to another
builder. It rejects fewer than 16 rows, nonfinite inputs and inputs whose conservative
FP32 distance bound overflows. The build applies the SDK's intermediate width limit of
1024 and the row-count adjustment before the NN-descent capacity check. Its base dtype is FP32 when dim <= 16, any element exceeds half range, or the resident
IVF-PQ norm bound reaches 65504 (4 x max\|x\|^2 for L2, max\|x\|^2 for inner product and
cosine), because the SDK's FP16 path mixes FP32 norms with half dot products; otherwise FP16.
Because the SDK computes L2 as ||a||^2 + ||b||^2 - 2a.b in float32 on both paths, L2 builds
feed NN-descent a column-centered copy (mean accumulated in float64); since every mode of
the heap build builds the upper layers, the SDK patch 0005 does the same for each upper
level's point set (its own mean). L2 is
translation invariant; stored vectors and search distances use the original rows. The base
copy is counted in the host estimate (n x dim x 4, L2 only) and freed before serialization;
each upper-level copy is counted in that level's NN-descent host workspace check. IP and
cosine are not centered. Centering removes a common offset only: well-separated tight
clusters can still lose order to the float32 expansion (not detected; GPU validation pending).
Its admission estimate uses FP32 dataset storage even when the selected base dtype is FP16;
the estimate is not an allocator or RSS upper bound. GPU hierarchy requires the matching
resident-NN upper-precision SDK patch and receives the base dtype and budgets. Existing
receipts do not identify the upper precision contract, so configured upper dtype is null;
per-level observed dtype is logged, not stored.

An over-budget refusal (SQLSTATE 54000, naming the resident IVF-PQ or NN-descent
estimate) has the DETAIL `he=<MiB> hb=<MiB> ge=<MiB> gb=<MiB> rp=<MiB> rl=<MiB>`:
the host estimate and budget, the GPU estimate and budget, the RMM pool's used bytes
(0 without a pool) and the daemon's logical GPU use (`rl`; a reloaded index counts a
graph_degree-64 estimate, so it can differ from `rp`), each in MiB rounded down. The
exact bytes are on the daemon's `[hnsw_route]` line. Every route, resident ones
included, needs regular disk under the daemon's `--index-dir` for its private workdir,
about `4 × raw vector bytes + n × (graph_degree × 8 + 64)` bytes. Short of that, or on
tmpfs, the build fails before any GPU work with SQLSTATE XX000 and the message
`HNSW needs regular disk capacity: need=<bytes> avail=<bytes> fs=<tmpfs|regular>
route=<route>`; its HINT names the filesystem and adds that the PostgreSQL temporary
tablespace needs a further `n × dim × 4` bytes for the input spool. The `[hnsw_route]`
line then has `status=5` and still names the decided route (`route=none` only when no
route was decided, such as an over-budget refusal).

The backend checks additional PostgreSQL disk needs after the heap scan and before
sending the build request. It uses a fresh successful route forecast for the number of
vectors actually spooled. An empty spool skips this check. The earlier route forecast
and daemon workdir admission still use `reltuples` when statistics are available.

The vector and TID spools already occupy space when the backend probes capacity. It
credits the vector spool's allocated blocks to the index-write phase on the spool's
filesystem, since it closes that file before writing pages. It checks the additional
node-location spill and index pages, grouping probed PostgreSQL paths by filesystem.
The spill contributes to the check if the configured temporary tablespaces and the
database default resolve to one filesystem. The page estimate uses the level-0 layout,
including split pairs. Actual upper levels can require more pages. Insufficient space
for the checked estimates fails with SQLSTATE 53100 and reports the path and phase.
The estimate counts full 8 KiB pages against the filesystem's physical free space, so on
a compressing filesystem (for example ZFS with lz4 or btrfs with compression) a build
that would fit after compression is refused. `SET cuvs.hnsw_build_disk_check = off`
skips this refusal; the build then proceeds, and a real shortfall fails with an
out-of-space error while writing.

An ACE forecast reports the estimated peak additional disk and item breakdown. The
daemon workdir and surviving graph file are advisory items because the forecast's
directory string does not establish a shared mount, even when the path is absolute.
The daemon enforces its own workdir check. Separate checks can miss a shortfall when
the daemon and PostgreSQL share a filesystem and their combined needs exceed its space.
An unavailable post-scan forecast leaves the build request to the daemon's existing
admission checks. Capacity may change after the probe.

The advisory WAL amount uses the level-0 page estimate for the heap writer's page
logging, including new permanent indexes at `wal_level=minimal`. The writer skips
this page WAL for UNLOGGED indexes. Actual WAL usage and retained space depend on
record overhead, compression, checkpoints and retention settings.

Direct `ef_construction` scales the planned intermediate width from 4 × `m` before the
row-count adjustment and the hnswlib serialization EF from 200 at the default 64.
The tiny route uses its own graph width. The
`hierarchy_ef_construction` receipt field reports the value read from that serialized
file. The GPU upper-graph builder takes its neighbors and budgets through the SDK.
Heap builds cap the intermediate width at the SDK limit of 1024. With the default `m = 32`,
a build that reaches that ceiling with a higher requested width issues a NOTICE.
Under `--hnsw-ace-build-quality auto`,
the ACE effort scales from 240 at the default 64 (20 NN-descent iterations per small partition with
cuVS 26.04). ACE indexes also record a partition-builder
readback computed from the pinned SDK policy (`ace_build_quality`, `ace_local_intermediate_degree` = 3 × (graph_degree / 2),
`ace_local_nn_descent_iterations`); the receipt's `intermediate_degree` is the resident width
and the ACE memory-plan input, not the width ACE partitions build and optimize with.
The readback reports a configured iteration limit. The SDK logs describe individual partitions.
`ace_partitions` is the effective partition count (`ace_partitions_origin` =
`same_SDK_stable_explicit_plan`) when pg_cuvs was built with `CUVS_SDK_SOURCE_INCLUDE`. Built
without it, an ACE build still runs on the patched SDK but records the requested count:
`ace_partitions_origin` is `requested_effective_not_guaranteed`, and
`ace_local_nn_descent_iterations` is `not_guaranteed` for two requested partitions from 1e6
rows; `CREATE INDEX` raises a NOTICE. Reusing a source CAGRA graph does not
rebuild it according to these options. See [HNSW build options](hnsw-build-options.md)
for limits, compatibility and estimate-vs-upper-bound caveats.

**Concurrent builds.** Use `CREATE INDEX CONCURRENTLY` or `REINDEX INDEX CONCURRENTLY`
to allow table writes during a heap build or conversion from a legacy CAGRA
source. These commands write the target under PostgreSQL's `RowExclusiveLock`.
Regular `CREATE INDEX` and the deprecated `pg_cuvs_build_hnsw()` use a table
`ShareLock` that blocks writes until the transaction ends.

---

## 5. SQL functions

| Function | Returns | Purpose |
|----------|---------|---------|
| `pg_cuvs_reset_circuit(index regclass)` | void | Close this backend's circuit breaker for the index. Breakers are per backend and per index: `cuvs.circuit_breaker_threshold` consecutive GPU errors open one. A breaker opened by a transient reason (admission AR1–AR5, post-admission OOM, ATT, or `OOM_FALLBACK` with no reason code) half-opens after `cuvs.circuit_breaker_transient_ttl_s`: the plan-time gate restores the GPU path and one GPU attempt decides. Success closes it, a transient failure re-opens it with a fresh TTL, and a permanent failure re-opens it as permanent. A breaker opened by a permanent reason (AR0, protocol mismatch, any other counted status) closes only through this function. When a scan executes against an open breaker (for example a cached plan), it raises SQLSTATE `53200` with a HINT to retry during an index build or run this function, then re-run the statement to replan. Only the owner of the index and a superuser may call it (before 0.9.4 any role could, and the NOTICE names the index OID). |
| `pg_cuvs_circuit_status()` | SETOF (index_oid oid, state text, transient bool, opened_at timestamptz, half_open_count bigint, consecutive_errors int) | (0.9.0) This backend's breakers, one row per tracked index. No IPC. `state` = `closed` \| `open` \| `half_open`, evaluated with the current TTL. `transient` is the reason class of the last open. `opened_at` is NULL if the breaker never opened. `half_open_count` counts OPEN→HALF_OPEN transitions |
| `pg_cuvs_last_rejection()` | jsonb | This session's last GPU memory admission rejection (NULL if none); see [Admission rejections](#admission-rejections-and-recovery). Backend memory only, cleared at session end; callable by everyone |
| `pg_cuvs_unload(index regclass)` / `pg_cuvs_load(index regclass)` / `pg_cuvs_pin(index regclass)` / `pg_cuvs_unpin(index regclass)` | text | (0.9.0) Manual cache control; index owner or superuser. See § 8.4 |
| `pg_cuvs_unload(db_oid oid, index_oid oid)` / `pg_cuvs_unpin(db_oid oid, index_oid oid)` | text | (0.9.0) Superuser only; any database's index. See § 8.4 |
| `pg_cuvs_reclaim_set(name text, value text)` | text | (0.9.0) Superuser only; change a reclaim parameter at runtime. See § 8.2 |
| `pg_cuvs_index_status()` | SETOF record | (0.9.0) Per-index residency, protection, sidecar, pin and eviction history; rows filtered by privilege. See § 8.4 |
| `pg_cuvs_memory_status()` | SETOF record | (0.9.0) Per-GPU accounting, reclaim state and eviction counters: rows for a superuser and for members of `pg_monitor` or `pg_read_all_stats`, an empty result (not an error) for every other role. See § 8.4 |
| `pg_cuvs_build_status()` | SETOF record | (0.9.0) In-flight CAGRA builds and their reservations; rows filtered by privilege. See § 8.4 |
| `pg_cuvs_hnsw_build_info(index regclass)` | jsonb | Read the stored construction route/settings and estimate-based admission. Version2 writer with historical version1 reader; absent legacy/source/empty receipts are not reconstructed from current GUCs. For ACE, `ace_partitions_origin` says whether `ace_partitions` is the effective count or only the requested one. Refuses an index that is not ready (`indisready` false: a concurrent build or reindex has not finished writing it, failed while writing it, or the index is being dropped concurrently; SQLSTATE 55000). A concurrent build that failed after it wrote the index leaves an index that is ready but not valid; that one is read. Requires SELECT on the source table; estimates are not memory upper-bound guarantees |
| `pg_cuvs_hnsw_layer_counts(index regclass)` | record (elements bigint, upper_elements bigint, m integer, entry_level integer, built_hierarchy integer, level1_unlinked bigint) | One `pg_cuvs_hnsw` index that is ready (`indisready`; an index a concurrent build or reindex has not finished writing, failed while writing, or that is being dropped concurrently is refused with SQLSTATE 55000): elements not marked deleted, how many are above level 0, the metapage `m` and entry level, the hierarchy flag its heap build recorded (NULL when none, e.g. a CAGRA-source build), and how many elements above level 0 have no level-1 link (0 when the upper layer is connected; a search descending through level 1 stops at such an element). Reads every page; requires SELECT on the table |
| `pg_cuvs_hnsw_layer_status()` | SETOF (index regclass, access_method name, current boolean, reason text) | Every `pg_cuvs_hnsw` index the caller can read that is ready (`indisready`; one a concurrent build or reindex is still writing is left out): whether it has upper layers, and why not. `mode='nsw'` before 0.9.3 wrote level 0 only, so rows inserted afterwards held the upper layers alone and searches could miss the built rows; such an index needs `REINDEX INDEX`. A heap build is judged from its recorded hierarchy flag; a CAGRA-source build from the share of elements above level 0 (about 1/m expected, under a quarter of that means none), and NULL below 16 × m elements. With two or more elements above level 0, any of them without a level-1 link makes an index not current, whatever built it (a single upper element, the entry point, has nobody to link to) |
| `pg_cuvs_build_hnsw(cagra regclass, mode text DEFAULT 'nsw')` | regclass | Build a pgvector HNSW from a CAGRA index without pgvector's CPU build. Holds a `ShareLock` on the table until the transaction ends, as `CREATE INDEX` does (writes to the table wait). **Deprecated** in favor of `CREATE INDEX ... USING pg_cuvs_hnsw`; the older two-step `pg_cuvs_import_hnsw` form (empty `USING hnsw` target + import) is removed |
| `pg_cuvs_build_ivfflat(table_oid regclass, col_or_expr text, index_name text, lists int DEFAULT 100, opclass text DEFAULT 'vector_l2_ops')` | oid | (0.9.5) Train IVF clusters on the GPU daemon and write a **new** standard CPU-served `pgvector` `ivfflat` index on `table_oid` (storing each row's original input datum for L2/IP/Hamming, and L2-normalized vectors while skipping zero-norm rows for cosine opclasses, not PQ compression; WAL-logged when `RelationNeedsWAL(index_rel)` holds, skipped on unlogged tables). Holds `ShareLock` on `table_oid` until transaction end. Does **not** drop an existing `ivfpq` index: to unlock writes on a table with an `ivfpq` index, run `pg_cuvs_build_ivfflat(...)` and then `DROP INDEX` the `ivfpq` index. Supported opclasses & max dimensions: `vector_l2_ops` / `vector_ip_ops` / `vector_cosine_ops` (≤ 2000), `halfvec_l2_ops` / `halfvec_ip_ops` / `halfvec_cosine_ops` (≤ 4000), `bit_hamming_ops` (≤ 64000); pass the opclass matching the column/expression type (`halfvec` or `bit` reduces storage size relative to `vector`, while search recall depends on `lists` and `ivfflat.probes`). Prerequisites & SQLSTATEs: table owner (`42501`); `vector` extension installed (`42704`) at verified version `0.7.x`, `0.8.x`, or `1.0.x` (`0A000`); allowlisted opclass (`0A000`) visible in `search_path` (`42704`); key type matches opclass (`42804`); non-system column (`0A000`) and immutable expression (`42P17`); `lists` in `1..32768` (`22023`); uniform vector dimension (`22000`) within type limit and page capacity (`54000`); configured and reachable `cuvs.socket_path` daemon when the table has live non-NULL rows (`08006`; daemon training failure `XX000`; empty typed tables build without calling the daemon). Fixed cosine builds record their `relfilenode` as `clean` in `pg_cuvs_ivfflat_cosine_state`; pre-fix cosine indexes are audited during `ALTER EXTENSION pg_cuvs UPDATE` and excluded from plans while `shared_preload_libraries = 'pg_cuvs'` and `cuvs.ivfflat_cosine_auto_recover = on`. |
| `pg_cuvs_audit_ivfflat_cosine(target regclass DEFAULT NULL)` | SETOF (index_oid oid, index_name text, opclass text, relfilenode oid, needs_reindex bool, pages_scanned bigint, tuples_scanned bigint, non_unit_tuples bigint, zero_norm_tuples bigint) | (0.9.6) Read-only full sequential `BAS_BULKREAD` entry-page audit of `ivfflat` `vector_cosine_ops` and `halfvec_cosine_ops` indexes in the current database (or one specified index; skips other sessions' temporary indexes due to PostgreSQL temp-buffer isolation). Flags any unnormalized (`\|‖v‖² - 1\| > ε`, `ε = 1e-4` for `vector`, `1e-2` for `halfvec`), zero-norm stored tuple, or unrecognized metapage format (fail-closed `needs_reindex = true` with `WARNING`) without modifying pages or triggering rebuilds; safe on hot standbys. Superusers and `pg_monitor` see all indexes; other roles see only indexes they own or can `SELECT`. |
| `pg_cuvs_ivfflat_cosine_recovery_status()` | SETOF (db_oid oid, index_oid oid, index_name text, relfilenode oid, state text, excluded_plans bigint, pages_scanned bigint, attempts int, detected_at timestamptz, rebuild_started_at timestamptz, recovered_at timestamptz, last_error text) | (0.9.6) Per-`relfilenode` status of IVFFlat cosine verification, planner path exclusion, and recovery (`state`: `clean`, `unknown`, `unaudited`, `auditing`, `contaminated`, `rebuilding`, `recovered`, `failed`, `skipped`). Reports shared-memory slots (when `pg_cuvs` is in `shared_preload_libraries`) plus any current-database non-clean/unknown/unaudited cosine IVFFlat indexes (or all current-database cosine indexes when not preloaded), so pooled connections and operators can inspect exclusions directly without relying on per-backend `WARNING`s. Superusers and `pg_monitor` see all databases; other roles see only indexes they own or can `SELECT` in the current database. |
| `pg_cuvs_recover_ivfflat_cosine(target regclass DEFAULT NULL)` | SETOF (index_oid oid, index_name text, action text, detail text) | (0.9.6) Manual synchronous audit and recovery for unverified (`unknown`) or `contaminated` IVFFlat cosine indexes. Audits `unknown` indexes via full sequential `BAS_BULKREAD` scan (~1–2 s per 1M × 768 index; marking clean indexes `audited_clean` without rebuilding; leaving unrecognized metapage formats `skipped`/excluded) and rebuilds contaminated indexes synchronously via `REINDEX INDEX` (using the session's `maintenance_work_mem` and taking `ShareLock` on the table / `AccessExclusiveLock` on the index; for non-blocking rebuilds use background recovery, `pg_cuvs_retry_ivfflat_cosine_recovery()`, or `REINDEX INDEX CONCURRENTLY`). Superusers may pass `NULL` to recover all cosine IVFFlat indexes in the current database; index owners may pass a specific index. Refused on hot standbys (`25006`). |
| `pg_cuvs_retry_ivfflat_cosine_recovery(target regclass DEFAULT NULL)` | SETOF (index_oid oid, index_name text, previous_state text, new_state text) | (0.9.6) Reset retry backoff and attempt counters for `failed`, `contaminated`, or `unknown` IVFFlat cosine indexes and immediately spawn a background audit or `REINDEX INDEX CONCURRENTLY` worker without restarting PostgreSQL (requires `shared_preload_libraries = 'pg_cuvs'`; respects `cuvs.ivfflat_cosine_max_workers`; uses the server's `maintenance_work_mem`). Superusers may pass `NULL` to retry all eligible indexes in the current database; index owners may pass a specific non-temporary index. Refused on hot standbys (`25006`). |
| `pg_cuvs_compact(index regclass)` | void | Remove tombstoned vectors via `cuvsCagraMerge`, rebuild `.cagra`/`.tids` at the index's `graph_degree` and `intermediate_graph_degree`, drop `.tombstone`. The rebuild uses fp32 IVF-PQ kNN distances under the `build_algo` fp16 rule. If the initial NN-descent or auto merge runs out of memory, retry once with explicit IVF-PQ under that same rule. A pinned IVF-PQ failure is not retried |
| `pg_cuvs_batch_search(rel regclass, queries vector[], k int)` | SETOF (query_idx int, ctid tid, distance real) | Up to `cuvs.max_batch_queries` (default 1024, max 4096) queries in GPU batch search (one IPC/GPU dispatch on legacy indexes; balanced GPU IPC chunks of at most 1024 queries on page-format CAGRA indexes, preserving global `query_idx` `0..Q-1` and per-query distance order); JOIN on `ctid` for visible rows, which drops HOT-updated rows on legacy indexes (see the note below the table); honors `search_mode`/`bf_precision`. `k` is 1–2000; a CAGRA search returns at most 1024, so a legacy call for more is answered exactly from the brute-force data of the index (an error that names the limit if that data is missing or stale) |
| `cuvs_filtered_knn(index regclass, query vector, filter_tids bigint[], k int)` | TABLE (ctid tid, distance float4) | Exact GPU BF restricted to a sorted TID set (`block<<16\|off`); NULL = unfiltered. Locks the index's table (`AccessShareLock`) until the transaction ends, as a scan of it does. A `ctid` join drops HOT-updated rows (see the note below the table) |
| `cuvs_filtered_knn(index regclass, query vector, filter_tids tid[], k int)` | TABLE (ctid tid, distance float4) | Type-safe `tid[]` overload (accepts `ctid` directly; a HOT-updated row's current `ctid` does not match, see the note below the table) |
| `pg_cuvs_gc_orphans(do_delete bool DEFAULT false)` | SETOF (db_oid oid, index_oid oid, reason text, action text) | Reconcile `index_dir` vs catalog; dry-run by default (ADR-046) |
| `pg_cuvs_build_identity_status()` | SETOF (index regclass, access_method name, current boolean, reason text) | Every `cagra`, `flat` and `ivfpq` index of the database: whether its GPU build is the one for the index as the catalog has it now, and why not (no build record, a record of an earlier version that does not match the table, built for another relfilenode, emptied in place, unlogged index built before the last restart, the daemon refused its build in this session). An index whose table moved with `ALTER TABLE ... SET TABLESPACE` is current, with that said in its reason. An index that is not current answers from the table until `REINDEX INDEX`; the first backend that plans it says so once (NOTICE) |
| `pg_cuvs_last_search_latency_us()` / `_n_results()` / `_k()` / `_index()` / `_metric()` | int / int / int / oid / text | Process-local stats for the most recent scan in this backend; NULL if none |
| `pg_cuvs_hw_profile()` | SETOF (gpu_name text, n_gpus int, total_vram_bytes bigint, link_bw_bytes_per_us float8, hbm_bw_bytes_per_us float8, gpu_bf_tput float8, ipc_rtt_us float8, measured_at_epoch bigint, probe_status int, source text, matches_running_daemon bool, cpu_dist_tput float8, gpu_cagra_lat_us float8) | The measured (or DEFAULT) hardware profile the daemon wrote at boot, consumed by the ADR-075 cost model. `source` = `measured` \| `default`; `probe_status` is a bitmask of which coefficients were measured; `matches_running_daemon` = false flags a stale profile (GPU swap / migration). Read-only, no CUDA/IPC |

> With experimental page-format CAGRA indexes, both functions return the
> `ctid` visible in the caller's snapshot. A `filter_tids` array matches those
> visible `ctid` values. The GPU path checks candidates in heap block order.
> For `pg_cuvs_batch_search`, `cuvs.max_batch_queries` (default `1024`, up to
> `4096`) is the single query-count limit: calls above `cuvs.max_batch_queries`
> raise SQLSTATE `54000`, while accepted calls larger than 1024 queries stay on
> the GPU by splitting into balanced IPC chunks of at most 1024 queries each
> (incrementing `pg_stat_gpu_search.search_count` and
> `pg_cuvs_index_status().hits` once per chunk while preserving global
> `query_idx` `0..Q-1` and per-query distance order).
>
> Both functions fall back to single-threaded exact CPU heap search when the
> GPU page path cannot answer directly, and record every fallback in
> `pg_stat_gpu_fallback` with its `last_reason`:
> `disabled` (`enable_cuvs = off`), `page_serializable` (`SERIALIZABLE`
> isolation, so the executor acquires heap predicate locks), `page_non_heap_am`
> (non-heap table access method), `page_rls` (row-level security applies to the
> caller), `page_snapshot` (snapshot cannot use the current graph, such as an
> older snapshot predating a `REINDEX` or fold, a non-MVCC snapshot, or standby
> recovery), `page_pending_rows` (unfolded pending rows on a non-partial index
> or exceeding the overlay cap on a partial index), `no_artifact` (empty
> index), `daemon_down` (daemon unreachable), `page_not_loaded` (graph not
> resident on the daemon), `page_no_bf_vectors` (resident graph lacks a
> brute-force dataset for the requested precision), `graph_degree` (graph wider
> than the GPU search kernel supports for the batch), `page_gpu_error` (daemon
> GPU/IPC search failure, including VRAM exhaustion / `OOM_FALLBACK`, CAGRA
> requests exceeding the 1024-result kernel limit where `search_k > 1024`, or
> an unexpected reply count), `page_short_fill` (the GPU shortlist contained
> fewer than `k` visible rows under the caller's snapshot), or `page_sql_exact`
> (other internal guards: extension not preloaded via
> `shared_preload_libraries` — in which case `pg_stat_gpu_fallback` shared
> memory is also unavailable — unreadable metapage or tail metadata,
> `tail < folded`, slot-filter build failure, invalid slot number, or a
> concurrent fold/rebuild boundary change during partial pending merge). When a
> multi-chunk `pg_cuvs_batch_search` fails on any chunk (for example, a later
> chunk hits a GPU/IPC error, an eviction or fold nonce mismatch, or
> `page_short_fill`), results from earlier chunks are discarded and the entire
> batch of `Q` queries is answered by single-threaded exact CPU heap search,
> recording one entry in `pg_stat_gpu_fallback` for the failing chunk's reason;
> on large tables and large `Q`, that whole-batch CPU fallback carries the full
> exact-scan cost. When a resident page graph lacks a brute-force dataset for
> the requested precision, the first
> request uses exact heap search (`page_no_bf_vectors`). The daemon can prepare
> the GPU copy after replying. Later requests can use the ready copy, and
> searches continue to use the heap while GPU capacity is unavailable or a copy
> is being built.
>
> A copy belongs to one page graph. In a native fold build
> (`PGCUVS_BETA3A_GPU_FOLD=1`), a fold or a compaction rebuild (VACUUM or
> `pg_cuvs_compact`) replaces the graph. The daemon frees the copies of the
> replaced graph with it and discards a copy that was still being built. A
> replaced graph that still serves an older snapshot after a fold keeps its
> copies until the daemon releases it. The first `brute_force` request on the
> new graph uses exact heap search. The daemon then builds a copy of the new
> graph when it has capacity: it skips the copy while any other GPU job runs on
> any device, while a build or a fold holds this device, within one second of
> its previous attempt for that graph, or when the GPU budget or free memory
> cannot hold it, and a later request asks again. While a non-partial index has
> any pending row (inserted but not yet folded), or a partial index has more
> than 200,000 pending rows, these functions run the whole search as an exact
> heap search (`page_pending_rows`), even when the graph has a copy (a partial
> index with up to 200,000 pending rows searches its folded graph on the GPU
> and merges the pending rows). So in `brute_force` mode they return the current
> rows after an INSERT and, in a native fold build, after a fold or a
> compaction, where a legacy index reports that its `.vectors` sidecar is
> missing or stale until `REINDEX`. Without native fold, VACUUM only marks
> slots dead; the graph keeps its copies, and searches skip the dead slots.
>
> In the `pg_cuvs_batch_search` visibility benchmark on an A100 80 GB PCIe,
> an FP32 brute-force test fixture held 100,000 vectors of 128 dimensions.
> For Q=32 and k=100, checking visibility by heap block raised p50 from
> 1.82 ms to 2.40 ms and from 1.74 ms to 2.36 ms in two repetitions. The
> prototype measured 2.02 ms to 2.69 ms under the same workload. These comparisons
> used a read-only workload with no HOT updates.
>
For a legacy CAGRA index, missing candidates within the width the index can
supply can trigger an exact search of the visible rows for the affected
`pg_cuvs_batch_search` query or ordinary index scan. The index scan uses
`cuvs.k` as its target. A small index can supply its whole candidate list
without reaching that target. The exact search applies the index predicate
and existing permissions on index expressions. Other queries in a batch keep
their GPU candidate lists. `pg_stat_gpu_fallback` reports `cagra_short_fill`
when this fallback runs. The daemon logs one bounded sample of invalid raw
IDs per dispatch with a short merged result.

> With legacy CAGRA indexes (#243), both functions return the TID the index
> holds. For a row updated by HOT (an UPDATE that changes no indexed
> column and fits in the same heap page), that TID is the root of the HOT chain, not the
> current row version, so `JOIN ... ON t.ctid = b.ctid` finds no row: the row is silently
> missing and a query can return fewer than `k` rows. A `tid[]` or `bigint[]` filter built
> from current `ctid` values does not match the row either, and the next-ranked row in the
> filter takes its place. VACUUM, REINDEX and `pg_cuvs_compact` do not bring the row back;
> VACUUM FULL did in testing. An index scan (`ORDER BY embedding <-> q LIMIT k`, one per
> query, for example through `CROSS JOIN LATERAL` as in the README) follows HOT chains and is
> not affected. For `vector_l2_ops`, the `distance` these functions return is squared L2;
> `<->` returns L2.

### Row-level security and the GPU paths

A caller a table's row-level security policy applies to (PostgreSQL's own rule: not a superuser, not a
role with `BYPASSRLS`, and not the table owner unless the table has `FORCE ROW LEVEL SECURITY`) gets
only the rows the policy shows it, through every path.

- `pg_cuvs_batch_search` returns `(query_idx, ctid, distance)` and `cuvs_filtered_knn` returns
  `(ctid, distance)`, in both cases for the rows visible to the caller only. PostgreSQL decides what is
  visible: the function asks it, as the calling role and under the statement's snapshot, about the
  candidates the GPU returns. The GPU is asked for `k * 4` candidates per query, then for more; the request
  is at most 2000 for the brute-force data (the single-query function, `cuvs.search_mode = brute_force`) and
  at most 1024 for a CAGRA search, which cannot return more (a call for more than that skips the rounds).
  A query whose candidate list is full and leaves fewer than `k` visible rows is asked again; a list that
  is neither as long as the request nor every row of the index (an approximate search stopped short) is not
  used at all. A query that is still short is ranked exactly over the rows the caller can see (the exact pass below). Such a caller
  therefore gets `k` rows wherever it can see that many, and fewer only when it can see fewer. No state
  of the index and no size of the table makes the call fail for this reason, with or without a
  `filter_tids` argument.
  **Which way a call ends can differ between two calls of the same query.** A CAGRA search is randomised and can return
  fewer results than asked; such a list is not used, and the call goes to the exact pass. A query whose nearest rows are
  mostly hidden, so that its visible rows lie far down the ranking, can therefore be answered exactly by one call and from
  the candidates of a CAGRA search by the next. The second answer is as approximate as a plain CAGRA search of the same depth
  (1024 results) is for that query: on 250,000 x 768 vectors, with half of the rows hidden in a pattern that hides the nearest
  ones, the recall of such calls was recorded between 0.5 and 1.0, and none was more than 0.10 below that of the plain search.
- **Index expressions and predicates.** The expressions and the predicate of an index are functions of the table owner. A call of
  `pg_cuvs_batch_search` or `cuvs_filtered_knn` names no expression of its own, so it does not evaluate them, with the rights of the caller or
  with any other: the vectors the index stores answer (the daemon's brute-force data and the pending delta rows). When they cannot, and the
  table itself must be read (a row the graph holds but the brute-force data does not, no usable `.vectors` file, a sharded index), an
  index on a plain column is read from the column of the rows the caller sees, and **an index with an expression or a predicate ends the
  call with `ERROR: pg_cuvs: index "..." has an expression or a predicate, and the vectors it stores cannot answer this call now`** (SQLSTATE
  0A000). `REINDEX` the index so that its stored vectors are usable, or query the table with `ORDER BY <index expression> <-> <vector> LIMIT k`,
  whose expression the executor evaluates with the caller's rights. Which rows are visible is still decided by the caller's own query.
- **The exact pass** streams the visible TIDs of the table through PostgreSQL once, in chunks of
  `cuvs.rls_exact_chunk_keys` (1 Mi TIDs, 8 MiB); each chunk is the whitelist of one filtered brute-force
  search per query that is still short, and the best `k` of the chunks are merged. It reads the same data
  as a call the policy does not apply to: the daemon's brute-force data, the tombstones (rows a committed
  delete removed) and the pending delta rows. Memory is one chunk and `k` slots per query whatever the
  size of the table. The cost is one scan of the table, one filtered search per chunk and query, and a
  round trip to the daemon that cannot be interrupted, so cancel and `statement_timeout` take effect
  between daemon requests (a 300 ms timeout was measured to end a call after about 590 ms). The pass
  that reads the table involves no daemon request and checks for interrupts every 1,024 rows, so cancel
  and `statement_timeout` take effect at once there.
- **When the daemon cannot answer** the pass reads the table instead: every visible row is streamed once
  through PostgreSQL and ranked on the CPU. The result is the same exact ranking, never an error; the cost
  is a scan of the visible rows plus one distance per visible row and short query, on the CPU (see the
  numbers below). The states are: rows added to the GPU index since the build (their vectors are in the
  index graph but not in the `.vectors` sidecar the brute-force data comes from, which the daemon keeps
  serving without them), no usable `.vectors` sidecar, a pending-delta file that cannot be used, and a
  sharded index (the daemon refuses a filtered search of one; the CPU shim cannot build one, so this state
  is checked by reading the code only). `REINDEX`, or a compaction, returns the
  index to the GPU pass. The call raises no warning for this, so a notice cannot tell a caller how many
  hidden rows lie near its query; `extend_count` of `pg_stat_gpu_search` (a privileged role) shows an
  operator that rows were added to the GPU index since its build.
- The single-query function without a whitelist searches the brute-force data only, and the batched
  function's `cuvs.search_mode = brute_force` does too. For a caller the policy applies to, the delta rows
  are merged in, and **an index with rows added since the build is answered from the table for every
  call of such a caller, whether or not the policy hides any of the nearest rows**, until `REINDEX` or a
  compaction that removes deleted rows (both bring `extend_count` back to 0). The reason is that those
  rows are in the index graph but not in the brute-force data, which the daemon either keeps serving
  without them or refuses to rebuild, so the daemon cannot give the exact ranking, and nothing the
  backend can see tells the rows added since the build apart from the others without reading the table.
  The cost is the table pass below. Measured on a 1.1 M-row table (4 dimensions, CPU shim) a call took
  0.23-0.35 s, against 0.22-0.30 s for the daemon's pass on the shim; on a GPU the daemon's pass is
  expected to be much shorter, so for a caller of this kind one INSERT turns every call into a scan of
  the table until the index is rebuilt. On an NVIDIA A100 (250,000 rows of 768 dimensions, each value measured once) such a
  call took 352 ms and 657 ms in two runs before an INSERT and 872 ms and 866 ms after it, against about 2 ms for a caller
  no policy applies to. `cuvs.auto_compact` (background
  `REINDEX` when `extend_count / n_vecs` passes `cuvs.auto_compact_threshold`) bounds how long that
  lasts. A caller the policy does not apply to is unchanged: it gets the daemon's answer as before.
- A `filter_tids` argument is reduced to the keys of visible rows first: a key of a row the policy hides
  gives the same answer as no key at all, and a filter of hidden keys alone gives an empty answer. The
  filtered search is then asked of the daemon, with the tombstones applied before the delta rows are
  merged in. In a state in which the daemon cannot answer it (rows added since the build, no usable
  brute-force data, an unusable delta file, a sharded index), the rows named by the visible keys are read
  from the table and ranked on the CPU, so the call returns the exact ranking instead of
  `search failed (status 10)`. A caller the policy does not apply to still gets that error, as before.
- Such a caller gets only rows that exist for its snapshot; a caller without a policy still gets the raw
  index candidates, as before (these functions do not check heap visibility).
- With `row_security = off` a caller the policy applies to gets SQLSTATE `42501`, as for an ordinary query.
- The filtered and the transient brute-force CustomScans (`cuvs.filtered_knn_hook`,
  `cuvs.gpu_bruteforce`) are not offered to the planner for a caller the policy applies to; the plan is
  an ordinary one that applies the policy first. Callers the policy does not apply to are unchanged.
- The decision whether the policy applies is made after the table is locked (`AccessShareLock`, held to
  the end of the transaction as for a query), so a concurrent `ALTER TABLE ... ENABLE ROW LEVEL SECURITY`
  waits for the call instead of taking effect in the middle of it.
- **Statistics.** The per-index statistics (`pg_cuvs_gpu_search_stats()`, `pg_cuvs_gpu_fallback_stats()`,
  `pg_cuvs_gpu_shard_stats()` and the views `pg_stat_gpu_search`, `pg_stat_gpu_fallback`,
  `pg_stat_gpu_shards` over them) show a row to a superuser and to a member of `pg_monitor` or
  `pg_read_all_stats`, and to any other role only for an index whose table it can `SELECT` and to which
  the table's policy does not apply. A row carries counters that move with every search (and the row
  count of the index), and the number of searches a call makes depends on how many of the nearest rows
  the policy hides; PostgreSQL withholds the statistics of a table from a role its policy applies to in the
  same way (`pg_stats`). `pg_cuvs_gpu_cache_stats()` and `pg_stat_gpu_cache` add up the searches of every
  index and database, so no row belongs to an index a caller may see: they return rows to the first
  group only (an empty result to others, not an error), because a caller the policy applies to could otherwise use daemon-wide counter movements as a side signal. The four views are readable by every role. Changes from earlier
  versions: before, a role with no grant could execute the functions and read every index of the database,
  including the daemon-wide counters, but could not read any view (the views had no `GRANT`, so only the
  owner and superusers could); now `ALTER EXTENSION pg_cuvs UPDATE` grants the views to every role, also on
  a database installed with 0.1.0, and the functions return the rows above. `pg_cuvs_index_status()` and
  `pg_cuvs_build_status()` show the rows of the indexes a caller owns, except when the policy of the
  table applies to it (the owner of a table with `FORCE ROW LEVEL SECURITY`: its own index's `hits` and
  `extend_count` would otherwise move with the rounds of a call), and every row to a superuser and to
  `pg_monitor` and `pg_read_all_stats` members. `pg_cuvs_memory_status()` and
  `pg_cuvs_gpu_fallback_table_stats()` return daemon-wide or cluster-wide totals and so
  follow `pg_cuvs_gpu_cache_stats()`: rows to the same group, an empty result to every other role (before,
  `pg_read_all_stats` members and every other role got `permission denied` on `pg_cuvs_memory_status()`).

**What a caller the policy applies to can still learn.** Residual side signals remain: call timing can vary with how much exact work is needed, and for an index with an expression or a predicate the batch/CAGRA path can reach its 0A000 error only after the candidate rounds decide that the table pass is required. Those signals can indicate whether many nearby rows are hidden, but they do not expose row contents or exact counts; the per-index counters that would make the rounds directly visible are filtered as described above.

**Cost of the exact pass.** A caller that owns fewer than `k` rows, or whose 2,000 nearest candidates are
all hidden, reaches the exact pass on every call, and the pass reads the table with the policy as a filter:
one serial scan through PostgreSQL, because a cursor cannot use a parallel plan. Measured on a 1.1 M-row
table (8 dimensions, CPU shim), a role that owns 100 rows: 250–380 ms per call, whether or not there is
an index on the policy column (PostgreSQL chooses a sequential scan for `owner_name = current_user` as
it does for the role's own query, whose parallel scan took 67–81 ms). A role that owns 549,900 rows: the
exact pass on the daemon took 0.75 s for one query and 1.9 s for four; the same index answered from the
table (after an insert) took 0.27 s and 0.52 s. The cost follows the size of the table, not `k`.
A role whose 2,000 nearest candidates are not hidden does not reach the pass; one round costs about 1 ms.

### Internal / unsupported

The extension also defines fault-injection and test-harness functions (GPU VRAM pre-allocation, OOM
injection, and a non-persistent daemon budget override). They exist for the test suite only, are
**not a supported API**, and can OOM or crash the daemon — do not call them in production. The
supported way to cap VRAM is the daemon's `--max-vram-mb` flag.

### Admission rejections and recovery

When the daemon refuses GPU memory for a CAGRA, IVF-PQ or sharded build, or for
reloading an index on a query, the error names the reason and the numbers instead of
`BUILD failed (status 2)`. The SQLSTATE tells permanent from transient:

| Reason | SQLSTATE | Meaning | What to do |
|---|---|---|---|
| AR0 | 54000 | The build needs more than one build may ever get (pool quota, or the logical VRAM budget when the pool is disabled) | Use `pg_cuvs_hnsw` with `build_algo='auto'` or `'ace'`; lower `graph_degree`; operators review `--rmm-pool-max-percent`, `--max-vram-mb`, `--rmm-scratch-permille`, `--rmm-scratch-cap-permille`, `--rmm-scratch-cap-mb`. Retrying does not help |
| AR1, AR2 | 53200 | Another CREATE INDEX holds GPU memory | Retry after it finishes |
| PHYS | 53200 | Raw physical GPU free memory is below the 32 MiB backing floor, or the query failed; the build/compaction was deferred before cuVS | Retry after other GPU users release physical memory; inspect the NOTICE and `SHOW cuvs.rmm_pool_status` |
| AR3, AR4 | 53200 | Not enough even after evicting what may be evicted | Unload an idle index (HINT names one), then retry |
| AR8 | 53200 | A CAGRA build does not fit the GPU memory pool with headroom: `pending + pool_used + N + headroom` exceeds the pool quota (DETAIL `need … MiB + headroom … MiB > pool quota … MiB (pending … MiB, pool used … MiB)`) and no permitted eviction frees enough; nothing was reserved, and nothing was evicted unless the pool was still short after an eviction (`pool used` is then the value read after it) | Lower the index size or `graph_degree` (`ALTER INDEX … SET (graph_degree = …)` and `REINDEX`); an operator can raise `--rmm-pool-max-percent`. A retry helps when `pending` or the resident pool use goes down |
| OOM (after admission) | 53200 | The build ran out of GPU memory although admitted; nothing was evicted | Raise `--rmm-scratch-cap-mb` (or `--rmm-scratch-permille` for small builds), or retry when memory is free |
| reload (AR0–AR5 on a query) | 53200 | `GPU memory is unavailable to load index "<name>"` | As the HINT says; a query retried later may load |

AR5–AR7 and ATT are reserved for the eviction-scope, managed large_workspace and
dataset-attach checks. IVF-PQ admission rejections changed from XX000 to 54000/53200;
IVF-PQ failures after admission and non-admission failures stay XX000.

DETAIL lists `need`, `free`, the resident total and count, pinned amounts, and up to
three idle candidates, oldest first: `Idle candidates: public.idx_a 2048 MiB idle 60 min; (db 16385) oid 24576 512 MiB idle never`.
An index of the current database is named (`quote_qualified_identifier`); one of
another database appears only as `(db <oid>) oid <oid>`. Values at 99,999,999 MiB
print as `99999999+`. Shard rejections start with `shard <i>: `.

The HINT depends on what the caller may do: if the caller owns (or as superuser may
unload) a candidate, it gives `SELECT pg_cuvs_unload('<index>'); then retry CREATE INDEX.`
(superuser and another database: `SELECT pg_cuvs_unload(<db_oid>, <index_oid>); ...`),
otherwise `Ask a superuser to unload an idle index (see pg_cuvs_index_status()).`
With no candidates it says either that pinned indexes hold the space
(`pg_cuvs_unpin`) or that every resident index is in use. Unloading is not permanent:
the unloaded index reloads on its next query.

`pg_cuvs_last_rejection()` returns the same rejection for scripts:

```json
{"reason": "AR3", "sqlstate": "53200", "requester": "BUILD", "index_oid": 24601,
 "at": "2026-11-03 15:40:00+09", "shard": null,
 "fields": {"need_mib": 3049, "free_mib": 512, "resident_mib": 6000,
            "resident_count": 3, "evictable_mib": 0, "evictable_count": 0,
            "pinned_mib": 0, "pinned_count": 0, "reclaim_can_help": 0},
 "candidates": [{"db_oid": 16384, "index_oid": 24576, "mib": 2048, "idle_s": 3600}]}
```

`requester` is `BUILD`, `LOAD` or `SHARD`; `fields` holds only the values the daemon
reported for that reason (AR8: `need_mib` = N, `quota_mib`, `pending_mib`,
`headroom_mib`, `pool_used_mib`); `idle_s` is -1 for an index never searched. Daemon logs
carry one `[admit]` line per admission decision (ending with `pool_need`
(= `needed`), `headroom`, `pool_quota` and `pending`, the AR8 inputs, 0 when AR8 was not
evaluated; the AR8 `pool_used` is the line's existing `pool_used` field), `[release]` when a reservation is
returned and `[build_oom] ... action=fail_no_evict` for an out-of-memory build.
The eight-field `[build_oom]` record ends with `failed_bytes`: the final failing
pool-upstream growth request observed around the RMM limiter, which can differ
from the caller's logical suballocation and from `needed`. Unobserved sizes
(including synthetic OOM and failures outside this boundary) are `-1`, not zero.
A build that defers to reload because the GPU index registry is full now prints a
NOTICE instead of finishing silently.

---

## 6. Observability views

Four views back onto SRFs. They are readable by every role; the functions decide which rows a role sees
(see "Row-level security and the GPU paths", Statistics). All are **empty when the daemon is down** (except `pg_stat_gpu_fallback`,
which is backend-shmem sourced), so monitoring stays queryable. Counters reset on index
rebuild/reload or daemon restart.

### `pg_stat_gpu_search` — per-index search stats (daemon-sourced)

`database_oid, index_oid, index_name, dim, metric, n_vecs, vram_bytes, resident, search_count,
error_count, avg_latency_us, p50_latency_us, p95_latency_us, p99_latency_us, last_status, last_error,
last_search_at, requested_k, returned_k, stale, stale_since, delta_rows, delta_generation,
delta_vram_bytes, delta_merged_count, delta_search_mode, warmup_state, last_warmup_at,
warmup_duration_ms, download_count, cache_miss_count, gpu_device_id, shard_count, search_mode,
bf_batch_count, extend_count, compact_count, last_compact_at, prefilter_fallback_count,
cagra_batch_count`

The single most useful row for "is this index healthy": `resident`, `search_mode` (did it stay on
GPU?), `error_count`, p50/p95/p99 latency, `stale`, `delta_rows`.

A page-format CAGRA index has one row for its resident page
graph, and the view leaves out any legacy daemon entry under the same OID. Its search counters and
latency describe the logical index: they continue when a fold replaces the graph and start again
after a `REINDEX`, a daemon restart, a recovery rebuild, or an eviction after which the daemon
loads the graph again. `n_vecs` is the metapage's slot count minus its dead slots, `extend_count` the slots folded since the base graph, and `vram_bytes` the
graph plus its brute-force copies. `compact_count` and `last_compact_at` come from the metapage's published compaction rebuilds. The numeric `delta_*` columns are 0,
`delta_search_mode` is `none`, `stale` is false and `warmup_state` is `hot`. A daemon older than this extension reports no page-format rows.

`prefilter_fallback_count` (ADR-083, #133) counts searches where the 3O CAGRA prefilter
(`cagra_prefilter`) returned a materially short fill — a signal the traversal collapsed on an
anti-correlated filter — and were retried on the GPU exact BF prefilter (`gpu_bf_prefilter`,
mode 3) within the same query. This is a different code path from the D-wedge Custom Scan hook
above — its cost scales with corpus size (N), not with `1/selectivity` like D-wedge. Watch
`prefilter_fallback_count` against `search_count`: a nonzero, growing value means an index is
quietly paying `gpu_bf_prefilter` latency on some filter shapes even though
`cuvs.filter_auto_threshold` routes it to 3O.

`cagra_batch_count` (#160) counts legacy CAGRA micro-batch dispatches. For resident page
searches, each `[page_resident_batch]` daemon record reports the dispatch size and graph
generation. A compatible resident batch shares the initial unfiltered GPU CAGRA call.
Each cursor independently checks visibility and ranks pending rows and continuations.
Batch dispatch can change ANN candidates. Validate recall for the chosen window.

### `pg_stat_gpu_cache` — per-GPU VRAM cache counters (daemon-sourced)

`gpu_device_id, hits, misses, evictions, reloads, persist_failures, resident_count, vram_used_mb,
vram_budget_mb, bf_vram_mb, bf_precision`

Watch `vram_used_mb` vs `vram_budget_mb` for headroom, and `evictions`/`reloads` for thrashing.
**`persist_failures > 0` is serious** — eviction could not serialize an index to disk.

`bf_vram_mb` counts the brute-force indexes resident on the GPU: legacy caches built from
`.vectors` and the per-precision copies of experimental page-format CAGRA graphs. `vram_used_mb`
includes them. The page-format count includes the copies of a replaced graph that still serves older
snapshots after a fold, and leaves out those of a replaced graph that only waits for its last
search to finish, which `vram_used_mb` still counts. When several are resident, `bf_precision`
reports the precision of one of them.

### `pg_stat_gpu_fallback` — per-index CPU fallback (backend-shmem sourced)

`index_oid, fallback_count, last_reason, last_fallback_at`

Surfaces plan-time CPU routing and execution-time CPU exact-search fallbacks.
`last_reason` ∈ `disabled / circuit_breaker / stale / delete_drift / daemon_down /
no_artifact / not_current / delta_unusable / tombstone_unusable / graph_degree /
cagra_short_fill / hnsw_cold_exact / page_overlay_host_budget / page_not_loaded /
page_serializable / page_non_heap_am / page_rls / page_snapshot /
page_pending_rows / page_no_bf_vectors / page_short_fill / page_gpu_error /
page_sql_exact`. The `page_*` SQL reasons (plus `disabled`, `no_artifact`,
`daemon_down`, `page_not_loaded`, and `graph_degree`) are recorded at execution
whenever page-format `pg_cuvs_batch_search` or `cuvs_filtered_knn` falls back to
exact CPU heap search; `page_not_loaded` is also recorded during ordinary page
index scans when the daemon holds no graph of a page-format index (after
`pg_cuvs_unload`, an eviction, or a restart, until the recovery sweep loads it
again) and the scan answers exactly from the heap. While page recovery is waiting for another active recovery
or GPU build to release the device, the daemon logs `[page_recovery_wait] db=<d> index=<i> reason=recovery_busy|build_busy needed=<bytes>`
(bounded to 15 s per RPC; wakes immediately on release, shutdown, or client disconnect) and surfaces a non-resident
row in `pg_stat_gpu_search` (`resident = f`, `warmup_state = 'loading'`, `last_status = 'page_recovery_busy'`,
`last_error = 'page_recovery_wait: recovery_busy|build_busy'`). If recovery defers after the wait expires or because
VRAM/slots are genuinely exhausted, the daemon logs `[page_recovery_defer] db=<d> index=<i> no_capacity=0|1 recovery_busy=0|1 build_busy=0|1 reason=no_capacity|recovery_busy|build_busy needed=<bytes>`
and records `pg_stat_gpu_search` with `resident = f`, `warmup_state = 'failed'`, and `last_status = 'page_recovery_busy'`
(`last_error = 'page_recovery_defer: recovery_busy|build_busy'`) vs `last_status = 'oom_fallback'`
(`last_error = 'page_recovery_defer: no_capacity'`). Watch the
trend against `pg_stat_gpu_search.search_count` to catch queries silently dropping to CPU. Counts
are a relative pressure signal (the cost hook can run more than once per query), not exact query
counts.

`pg_stat_gpu_fallback` (and `pg_cuvs_gpu_fallback_stats()`) returns only rows
belonging to the **current database** (filtered by caller privileges and RLS).
Its backing shared-memory table is **cluster-wide** with a **1,024 active
`(database, index)` slot cap** and **LRU eviction** when full. Entries are
reclaimed on committed `DROP INDEX`, `DROP TABLE`, `DROP SCHEMA`,
`DROP INDEX CONCURRENTLY`, and `DROP DATABASE` (rolled-back drops preserve their
counters). Because `REINDEX CONCURRENTLY` replaces the index with a new OID and
drops the old OID on completion, it resets that index's fallback counter
(non-concurrent `REINDEX` and `TRUNCATE` keep the OID and counter). If more than
1,024 distinct indexes record fallbacks simultaneously across the cluster, the
least-recently-updated entry is evicted so recent fallbacks stay visible.
Call `pg_cuvs_gpu_fallback_table_stats()` (`used_slots, max_slots,
eviction_count`) to inspect cluster-wide table occupancy and cumulative LRU
evictions; like `pg_cuvs_gpu_cache_stats()` and `pg_cuvs_memory_status()`, it
returns one row to superusers and members of `pg_monitor` or
`pg_read_all_stats`, and zero rows to other roles (or when `pg_cuvs` is not in
`shared_preload_libraries`).

### `pg_stat_gpu_shards` — per-shard placement (daemon-sourced, sharded indexes only)

`database_oid, index_oid, index_name, shard_id, gpu_device_id, n_vecs, tid_offset, vram_used_mb,
search_count, error_count, resident, last_status`

One row per shard; empty for unsharded indexes.

### `pg_stat_progress_create_index` — `pg_cuvs_hnsw` heap builds

A `pg_cuvs_hnsw` build without `source` reports its stage in PostgreSQL's own progress
view as `phase = 'building index: <stage>'`:

| Stage | Counters |
|---|---|
| `initializing` | — |
| `spooling heap rows` | `blocks_done` / `blocks_total` of the heap scan |
| `building graph in the GPU daemon` | none; the backend waits for the daemon's reply |
| `checking graph files` | none; validates the returned graph and spills node locations |
| `writing index pages` | `tuples_done` / `tuples_total` counts graph nodes after both their element and neighbor pages are published |

`tuples_done` is updated after each data page is published. A build that reuses a
`source` CAGRA graph stays at `initializing`. A build that pg_cuvs hands to pgvector's
CPU build (for example a `REINDEX` that rebuilds from the heap because the source
graph cannot be used) shows pgvector's stages, such as `loading tuples`. The daemon
stage covers the backend's wait for the graph, including ACE partition work, and the
input digest that the backend finishes after the reply.

---

## 7. On-disk artifacts

The sidecar file suffixes (`.cagra`, `.tids`, `.vectors`, `.delta`, `.tombstone`, `.xlog`, `.pair`, `.absorbed`, `.stale`,
`.shards`, `.sNNN.cagra`, `.relfilenode`, `.hnsw`) and their formats/lifecycle are documented in
[ARCHITECTURE.md §5](../ARCHITECTURE.md#5-index-lifecycle-and-on-disk-artifacts). The `.hnsw` file is an optional hnswlib conversion/fallback artifact; `pg_cuvs_hnsw` stores its searchable pgvector pages in the PostgreSQL index relation.

A journaled, unsharded CAGRA index replays acknowledged EXTEND rows on restart.
If a downgrade saves the graph and leaves a mismatched `.pair`, upgrading again
routes queries to the CPU until `REINDEX`. Backups restored with new file inodes
can require the same rebuild. The first save without a `.pair` still has a crash
window between publishing the TIDs and the graph. [Issue #295](https://github.com/pg-cuvs/pg_cuvs/issues/295)
tracks journal-related insert latency.

---

## 8. GPU memory operations

In this chapter, *sidecar* means only the `.delta` and `.tombstone` files of an index
(not `.cagra`, `.tids` or `.vectors`).

### 8.1 Model: a shared cache and work memory

Resident indexes are a shared cache (like `shared_buffers`); build scratch is work
memory (like `maintenance_work_mem`). The files in `index_dir` are the source of truth: an index
that leaves the GPU is reloaded by its next query.

**When an index is evicted.** Only these paths unload a resident index:

| Path | Who may be evicted | Log `reason` |
|------|-------------------|--------------|
| A query reloads a non-resident index, or `pg_cuvs_load` / `pg_cuvs_pin` | Cold (eligible) indexes, oldest first. If they are not enough, protected indexes too (soft eviction, `--load-soft-evict on`); never pinned or in-use ones. Also applies when another build's reservation is what makes the reload short | `reload`, `soft_evict` |
| Background reclaim (§ 8.3) | Cold indexes only, oldest first | `reclaim` |
| `pg_cuvs_unload` | The named index (refused if pinned or in use) | `manual_unload` |
| Registry slot cap (`--max-indexes`) for a reload | Same rule as the reload row | `slot` |
| `REINDEX` of a resident index when only its old copy makes room | That index's own previous copy (§ 8.5) | `admit_build` (`self_replace=1`) |
| A build with `--build-evict-scope idle:<min>` or `lru` | Cold indexes idle that long, or any unpinned idle-or-not index | `admit_build` |

**When nothing is evicted.** A build (CREATE INDEX, REINDEX, sharded or IVF-PQ build)
with the default `--build-evict-scope none`, including a build that hits an
out-of-memory error after admission; daemon startup (indexes that do not fit stay
not resident); snapshot warmup never evicts protected indexes; pinned indexes and
indexes in use are never evicted by any path. Background reclaim does not unload a
CAGRA index that has a delta or tombstone file and received INSERTs since it was
last saved (`file_current = false`): saving it would invalidate those files (see
"Queries got slower"). The insert-durability track handles this (in design); no
release is promised here.

**Cold, protected, eligible.** An index is *eligible* when it is not pinned, not in
use, and `now - last_use >= protect_s`, where
`protect_s = --evict-min-idle-s + min(hits, --evict-hit-cap) x --evict-hit-bonus-s`
(defaults 600 s, 20, 30 s: 600-1,200 s). `last_use` is the last search; a freshly
built or loaded index that has never been searched has no `last_use` and is
eligible. Victims are taken in ascending `max(last_use, loaded_at)` order, so a new
index is not evicted ahead of one that has been cold for longer. Only searches
update `last_use`; INSERT (EXTEND) and compaction do not.

### 8.2 Knobs

Daemon flags are read at startup. The *change path* column separates accounting
knobs (restart) from reclaim parameters (changed at runtime with
`pg_cuvs_reclaim_set(name, value)`, superuser only; the new value applies from the
next reclaim tick). SIGHUP re-reading of these values is **not implemented**:
`pg_cuvs_reclaim_set` is the only runtime path, and a restart returns to the flags.

| Flag | Values | Default | Change path | Effect |
|------|--------|---------|-------------|--------|
| `--build-evict-scope` | `none` / `idle:<minutes>` / `lru` | `none` | restart | Which residents a build may evict (`idle:0` = eligible ones) |
| `--evict-min-idle-s` | 0-86400 | `600` | `pg_cuvs_reclaim_set` | Minimum protection after the last search |
| `--evict-hit-bonus-s` | 0-3600 | `30` | `pg_cuvs_reclaim_set` | Extra protection per search since load |
| `--evict-hit-cap` | 0-1000 | `20` | `pg_cuvs_reclaim_set` | Searches counted for the bonus |
| `--reclaim-mode` | `off` / `usage` / `headroom` | `headroom` | `pg_cuvs_reclaim_set` | Background reclaim mode (§ 8.3) |
| `--reclaim-free-bytes` | bytes, 0 = automatic | `0` | `pg_cuvs_reclaim_set` | Fixed free target F (still capped and floored) |
| `--reclaim-high-pct` | 1-100 (100 = usage lines off) | `85` | `pg_cuvs_reclaim_set` | Usage line: reclaim starts above this share of `budget_eff` |
| `--reclaim-low-pct` | 1-high | `75` | `pg_cuvs_reclaim_set` | Usage line: reclaim stops at this share |
| `--reclaim-tick-s` | 1-3600 | `10` | `pg_cuvs_reclaim_set` | Reclaim thread period (also the usage stats file period) |
| `--reclaim-free-max-pct` | 1-100 | `50` | restart | F cap, share of `budget_eff` |
| `--reclaim-free-window-min` | 1-1440 | `30` | restart | Rejected builds older than this stop driving F |
| `--reclaim-floor-pct` | 0-100 | `10` | restart | F reclaim never takes residency below this share of `budget_eff` |
| `--pin-max-pct` | 0-100 | `50` | restart | Pinned bytes per GPU, share of `budget_eff` |
| `--load-soft-evict` | `on` / `off` | `on` | restart | `off`: a reload that cold indexes cannot cover is refused instead of evicting protected ones |
| `--reindex-self-replace` | `on` / `off` | `on` | restart | `off`: REINDEX never unloads the old copy (§ 8.5) |
| `--usage-stats-file` | `on` / `off` | `on` | restart | `off`: no usage stats file; startup loads in OID order |
| `--rmm-peak-meter` | `on` / `off` | `on` | restart | Lock-free RMM pool peak (`peak_bytes` in memory status and in `SHOW cuvs.rmm_pool_status` devices, with `solo` = at most one build in flight). `off` (diagnostics) stops updating the peak; live bytes are still counted |

`budget_eff` is `min(--max-vram-mb budget, RMM pool quota)` per GPU. Out-of-range,
empty, negative or contradictory values (`--reclaim-low-pct` above
`--reclaim-high-pct`) refuse startup; at runtime they are refused and the old value
stays. `pg_cuvs_reclaim_set` accepts only the seven runtime names above plus
`reclaim-mode`; accounting knobs are refused. The startup log prints every effective
value on one `cache policy` line, and `SHOW cuvs.rmm_pool_status` shows them live.

Configuration layers:

| Layer | Examples | Takes effect |
|-------|----------|--------------|
| Daemon flag | `--max-vram-mb`, `--reclaim-free-max-pct`, `--build-evict-scope` | Daemon restart (reloads indexes, recreates the pool, fails in-flight requests) |
| Daemon runtime parameter | `--reclaim-mode`, `--evict-min-idle-s`, ... | `pg_cuvs_reclaim_set`, next reclaim tick |
| `PGC_USERSET` GUC | `cuvs.circuit_breaker_transient_ttl_s`, `cuvs.k` | `SET` in the session |
| `PGC_SUSET` / `PGC_SIGHUP` / `PGC_POSTMASTER` GUC | `cuvs.socket_path`, `cuvs.index_dir` | Superuser `SET`, reload, or server restart respectively |
| `PGC_INTERNAL` status | `cuvs.rmm_pool_status` | Read-only; each `SHOW` asks the daemon, so another session's change is visible at once |

### 8.3 Background reclaim

A daemon thread runs every `--reclaim-tick-s` per GPU:

- **`off`**: no reclaim (the usage stats file is still written).
- **`usage`**: when resident bytes exceed `--reclaim-high-pct` of `budget_eff`,
  unload eligible indexes oldest first until at or below `--reclaim-low-pct`.
- **`headroom`** (default): the usage lines, plus a free target **F** for the next
  build. When `budget_eff - resident < F`, unload eligible indexes oldest first
  until `budget_eff - resident >= F`. F is the largest size requested by a build
  that was rejected for room in the last `--reclaim-free-window-min` minutes on that
  GPU, capped at `--reclaim-free-max-pct` of `budget_eff`. Rejections that no
  amount of free VRAM can fix (larger than `budget_eff`, or the host RAM guard) do
  not count. A rejected build drops out of F once the same index is admitted, when
  the window passes, or when the index is dropped. F reclaim never takes residency
  below `--reclaim-floor-pct` of `budget_eff` (the usage lines have no floor). A
  `CREATE INDEX` retried after a rejection gets a new OID, so the old rejection
  keeps F at that level until the window passes (F is the maximum, not a sum).

Reclaim makes room for the *next* attempt: it cannot prevent the first rejection,
and it frees nothing when no index is eligible. Resident bytes exclude build
reservations, so an in-flight build never triggers reclaim by itself.

### 8.4 Manual control and observability

| Function | Who | Effect |
|----------|-----|--------|
| `pg_cuvs_unload(index regclass)` | index owner or superuser | Unload now. Refused if pinned (`pinned: run pg_cuvs_unpin first`, SQLSTATE 55006) or in use. Returns `unloaded`, `not resident`, or `unloaded; warning: delta or tombstone file present, GPU path switches to CPU replan until REINDEX` |
| `pg_cuvs_load(index regclass)` | index owner or superuser | Load now under the reload rules (`loaded`, `already resident`) |
| `pg_cuvs_pin(index regclass)` / `pg_cuvs_unpin(index regclass)` | index owner or superuser | Pin (loads first if needed) / unpin. A pin protects from every eviction path, lasts until the daemon restarts (it is recorded but not restored), survives `REINDEX` of the same index, and is not inherited by `REINDEX CONCURRENTLY` (new OID). Pinned bytes per GPU are capped by `--pin-max-pct` |
| `pg_cuvs_unload(db_oid oid, index_oid oid)` / `pg_cuvs_unpin(db_oid oid, index_oid oid)` | superuser | Same for an index of another database (it may need unpin first) |
| `pg_cuvs_reclaim_set(name text, value text)` | superuser | Change a reclaim parameter at runtime (§ 8.2) |
| `pg_cuvs_index_status()` | everyone (rows filtered) | One row per resident, cold (snapshot warmup) or not-resident index: `index_name` (NULL for another database), `state`, `kind`, `gpu`, `vram_bytes`, `last_use`, `loaded_at`, `hits`, `pinned`, `in_use`, `protect_until`, `eligible`, `reclaim_exempt` (sidecar kind: `none`/`delta`/`tombstone`/`both`, read from the daemon's `index_dir`; an index with its own `index_dir` reloption shows `none`), `file_current`, `extend_count`, `warmup_state`, `evict_count`, `last_evict_at`, `last_evict_reason`, `last_build_self_replace`, `last_build_unloaded`. Non-privileged callers see only indexes of the current database that they own and to which the policy of the table does not apply (the owner of a table with `FORCE ROW LEVEL SECURITY` is a caller the policy applies to and gets no row of its own index, as in the statistics functions); superusers and members of `pg_monitor` or `pg_read_all_stats` see the whole daemon |
| `pg_cuvs_memory_status()` | superuser, `pg_monitor`, `pg_read_all_stats` (an empty result for others) | Per GPU: `budget_eff`, `resident_bytes`, `pending_bytes`, `pinned_bytes`, counts, `reclaim_mode`, `reclaim_f_bytes` and `reclaim_f_src` (`fixed`, `build:<db>:<idx>` or `none`), `last_reclaim_at`, `last_reclaim_trigger`, `reclaim_runs`, `reclaim_skip_sidecar`, `persist_failures`, evictions by reason and in total, `drops`, `history_dropped`, `peak_bytes` (pool peak) |

| `pg_cuvs_build_status()` | everyone (rows filtered) | One row per in-flight CAGRA build that runs outside the daemon lock: `index_name`, `gpu`, `db_oid`, `index_oid`, `algo`, `path` (`single` or `multi`), `started_at` (wall clock when the build was admitted and reserved), `n`, `dim`, `final` (resident footprint), `scratch` (`reserved_n - final`), `reserved_n` (the N held in `pending_bytes` until the build ends), `policy` (`--cagra-build-overflow` passed to this build), `lw_ub` (the large_workspace upper bound this build added to `lw_pending`), `lw_ub_src` (`admission`: the value of this build's admission check; `none`: no admission check ran, `lw_ub` is NULL), `phase` (`building`). Same row filter as `pg_cuvs_index_status()`. A `CREATE INDEX` build's index is not visible to other sessions until commit, so only superusers and members of `pg_monitor` or `pg_read_all_stats` see it; a `REINDEX` build is visible to the owner (except the owner of a table with `FORCE ROW LEVEL SECURITY`, to whom the policy applies). Sharded CAGRA builds and IVF-PQ builds hold the daemon lock for the whole build and never appear; a status call made during one waits until it ends |

Page-format CAGRA can load and pin committed, WAL-logged graphs on a primary.
With folding disabled, LOAD reconstructs the committed base from PostgreSQL
slots. While another page recovery, GPU build, or table `ShareUpdateExclusiveLock`
(such as background spooling, autovacuum/VACUUM, or a concurrent `pg_cuvs_load()`)
is transiently active and GPU capacity is otherwise sufficient, foreground
`pg_cuvs_load()` and `pg_cuvs_pin()` wait in bounded, interruptible steps instead
of failing immediately: the daemon waits up to **15 seconds** per RPC (without
holding the per-index storage gate, host overlay budget, or corpus mapping) and
the backend retries up to **4 attempts** with 100 ms backoff under a **60 second**
foreground retry budget (approx. 60.3 s for daemon GPU busy alone; heap-lock waits
use PostgreSQL's lock manager with the index `AccessShareLock` released during
both heap-lock and daemon waits so concurrent `DROP INDEX`/`REINDEX`/`VACUUM FULL`/`CLUSTER`
are not blocked behind the loader; the loader takes locks in heap-then-index order and
every wait goes through PostgreSQL's lock manager, so a deadlock with a transaction that
already holds the index lock is detected and reported as `40P01` within `deadlock_timeout`
instead of hiding in a poll loop. The waits share the 60 s
budget and honoring PostgreSQL `lock_timeout` when lower; worst case is up to
**~75 seconds** if a near-60 s heap-lock wait or a retry started just before the
60 s budget boundary is followed by one 15 s daemon RPC, connection wait separate).
Transient metapage head advances while waiting (for example a concurrent fold or
`REINDEX`) restart up to 3 times within the same foreground budget, and
`statement_timeout` / `pg_cancel_backend()` cancel promptly with SQLSTATE `57014`.
If contention lasts past the wait ceiling (or `lock_timeout`), `pg_cuvs_load()` /
`pg_cuvs_pin()` fails with SQLSTATE **`55P03`** (`lock_not_available`), `errmsg`
reporting busy recovery/build, the table lock, or the index lock (the latter when a concurrent
`DROP INDEX`/`REINDEX` holds it at the moment the loader re-takes it after the daemon authorizes
recovery; a retry succeeds), a `HINT` to retry,
`[page_recovery_defer] ... no_capacity=0 ... reason=recovery_busy|build_busy`
in the daemon log (for GPU contention), and `pg_stat_gpu_search.last_status = 'page_recovery_busy'`.
Genuine VRAM/slot exhaustion fails fast without waiting, returning SQLSTATE **`53200`**
(`out_of_memory`), `errmsg` reporting insufficient GPU capacity, `[page_recovery_defer] ... no_capacity=1 ... reason=no_capacity`,
and `pg_stat_gpu_search.last_status = 'oom_fallback'`.
An exhausted daemon page-overlay host budget (`--page-overlay-host-bytes`) also returns `53200`,
with an `errmsg` reporting the host memory budget.
The per-GPU pin budget covers both legacy and page-format graphs.
For page format, an ordinary same-OID REINDEX transfers the pin at commit
and leaves the previous pin intact on rollback. The rebuild must fit the
pin budget before it can commit.

`pg_cuvs_memory_status()` also has these columns per GPU: `budget_bytes`
(`--max-vram-mb`, 0 = unlimited), `quota_bytes` (the RMM pool quota, 0 = none),
`pool_used` and `pool_reserved` (RMM pool bytes; NULL when the GPU has no quota or
the pool cannot be read), `pending_rmm` (build reservations counted against the
quota), `lw_pending` (sum of `lw_ub` of admitted builds, § 3 managed
large_workspace), `builds_active` (builds holding a reservation), `rejects_ar0` …
`rejects_ar8` (admission rejections by reason, one per `[admit] verdict=reject`
line), `last_reject_reason` and `last_reject_at` (NULL before the first rejection),
`managed_spill_builds` and `managed_spill_bytes_max`. A rejection that found no GPU
(AR0 against every budget) has no GPU row; it is counted in
`rejects_no_gpu` of `SHOW cuvs.rmm_pool_status`. `pg_cuvs_index_status()` also has
`dataset_attached`, NULL in this release (no wrapper call reports it for a loaded
index yet; the `[build_result]` line carries it per build), plus
`exact_rerank_available` (`boolean`: whether an `ivfpq` index has valid
`.vectors`/`.vcrc` sidecars for exact rerank; `NULL` for other kinds),
`exact_rerank_count` (`bigint`: reranked searches served by a resident `ivfpq`
index; `NULL` when not resident or for other kinds),
`exact_rerank_fallback_count` (`bigint`: resident `ivfpq` searches that fell
back from daemon `.vectors` rerank to backend heap rerank while
`cuvs.ivfpq_exact_rerank` was `on`; `NULL`
when not resident or for other kinds), and `last_rerank_fallback_reason` (`text`:
`'missing_vectors'`, `'header_mismatch'`, `'body_corrupt'`, or `'io_error'`, or
`NULL` before any fallback or for other kinds). While a build is in
flight, `builds_active` equals its row count in `pg_cuvs_build_status()`,
`pending_bytes` the sum of `reserved_n` and `lw_pending` the sum of `lw_ub` on
that GPU.

`SHOW cuvs.rmm_pool_status` appends these keys to its JSON: `build_evict_scope`,
`pin_max_pct`, `reclaim_free_max_pct`, `reclaim_free_window_min`,
`reclaim_floor_pct`, `load_soft_evict`, `reindex_self_replace`, `usage_stats_file`,
and `reclaim_params`, an object with `value`, `source` (`default`, `flag` or
`function`) and `changed_at` (epoch seconds or null) for each runtime parameter.
It then appends `builds_unlisted` (builds not listed because the table of
32 in-flight builds was full), `rejects_no_gpu` (`ar0` … `ar8`) and `builds`: for superusers and `pg_monitor`
members, every `pg_cuvs_build_status()` row (`started_at_us` in epoch
microseconds); for other roles, null.

Counters are cumulative and are not reset when read; only a daemon restart resets
them. Eviction history (`evict_count`, `last_evict_*`) outlives the resident entry,
is removed by `DROP INDEX`, and keeps at most 65,536 indexes (oldest dropped first,
counted in `history_dropped`). `DROP INDEX` cleanup counts as `drops`, not as an
eviction. The daemon hears of a drop of a `cagra`, `ivfpq` or `flat` index when the
dropping transaction commits (`DROP INDEX CONCURRENTLY`: at the commit that ends the command, when
the index leaves the catalog, so the entry and files stay while it waits for older transactions;
if it fails after its first internal commit, the index stays in the catalog, invalid, and its
entry, VRAM and files stay until a later `DROP INDEX` of it; `pg_cuvs_gc_orphans` does not remove
them, since the index still exists. Once it has stopped maintaining the index (`indislive` is
false), `cuvs_filtered_knn`, `pg_cuvs_build_hnsw` and a `pg_cuvs_hnsw` `source` refuse it; the two conversions also refuse a
source that is not valid, such as one left by a failed `DROP INDEX CONCURRENTLY` or `CREATE INDEX CONCURRENTLY`);
a drop inside a transaction that is prepared with `PREPARE TRANSACTION` is not passed
on, even after `COMMIT PREPARED`: its daemon entry and files stay. Every eviction writes one `[evict]` line (`op gpu db idx reason
requester_idx idle_s protect_s hits vram_bytes saved_ms mono_us self_replace`;
`idle_s = -1` for a never-searched index) and every reclaim pass that acts writes
one `[reclaim]` line (`op gpu tick resident_before resident_after hi_bytes lo_bytes
evicted skip_sidecar trigger f_bytes f_src mono_us`).

### 8.5 Procedures

**A build is rejected for lack of room.** Builds no longer evict resident indexes.
Check `pg_cuvs_index_status()` for cold indexes (`eligible`) and unload one, or wait:
in `headroom` mode the reclaim thread unloads cold indexes for a build of that size
within the next tick, if cold indexes exist. A superuser sees every database's
indexes and can use `pg_cuvs_unload(db_oid, index_oid)` (after
`pg_cuvs_unpin(db_oid, index_oid)` if pinned). Other users can unload only their own
indexes; ask the daemon administrator when the idle candidates belong to someone
else. The usage lines alone do not resolve a rejected build: they run only above
`--reclaim-high-pct`.

**Bulk creation or restore (pg_restore, REINDEX DATABASE).** Each build needs room
without evicting, so a series of builds can be rejected once enough indexes are
resident. Before the restore, unload cold indexes, or restart the daemon with
`--build-evict-scope idle:0` (new, never-searched indexes are eligible) or `lru`
and restore the default afterwards.

**Large index creation or REINDEX while serving.** REINDEX may unload the existing
copy of that index for a while, and queries on it may be slower meanwhile; to avoid
this, pin it with `pg_cuvs_pin` or keep enough free room for both copies. A pinned
index's REINDEX is refused when both copies do not fit. When the old copy is
unloaded, `pg_cuvs_index_status()` shows `last_build_self_replace = true` and
`last_build_unloaded`, and the daemon log has a `[self_replace]` line with the
NOTICE text (`previous resident copy of <index> unloaded from GPU to make room for
the rebuild`); in the 0.9.0 release the REINDEX session also receives that text as
a NOTICE. If the build then fails, the next query reloads the old copy. `REINDEX CONCURRENTLY` builds a new
OID beside the serving index: do not unload the old index for it; unload another
cold index instead.

Build and explicit load replies carry up to three NOTICE/DETAIL pairs in a
1024-byte reply field. Names of evicted indexes are resolved in the requester's
database; entries of another database retain their database and index OIDs.
When the field or pair limit is exceeded, `(+N more)` points to the full messages
in the daemon journal. The admission-error field remains 512 bytes. Co-deploy
the extension and daemon built from the same reply header.

**Queries got slower.** Causes: the index was evicted and is reloaded (see
`last_evict_reason`); an open circuit breaker (`pg_cuvs_circuit_status()`); or a
delta/tombstone invalidation. The last one: if the index has a delta or tombstone
file (`pg_cuvs_index_status().reclaim_exempt` is not `none`) and received INSERTs
since it was last loaded (in that database, `SELECT extend_count FROM
pg_cuvs_gpu_search_stats() WHERE index_oid = ...` is above 0; this function shows
only the current database and at most 64 rows), then saving it rewrites `.tids` and
its GPU path switches to CPU replan until REINDEX. That save happens when another
index needs the room, when a build makes room (non-default build scope), on manual
`pg_cuvs_unload`, and when the daemon stops. A query already running on the GPU plan
first fails with SQLSTATE 55000 (`delta sidecar unusable mid-scan`); re-running it
plans the CPU path. Compaction is separate: compacting a resident index that has a
tombstone file rewrites `.tids` even without INSERTs and invalidates its delta file;
a tombstone-only invalidation can clear at the next VACUUM compaction. Background
reclaim never saves such an index. When choosing what to unload, prefer indexes with
`reclaim_exempt = none`.

**After a daemon restart.** Startup never evicts. It loads `.cagra`, then
`.shards`, then `.vectors` indexes; within each pass the hottest indexes of the
previous run come first (last use, then searches), read from the usage stats file
`index_dir/.pg_cuvs_usage_stats` that the reclaim thread rewrites atomically every
tick (whatever the reclaim mode). Without the file, or if it is unreadable or
corrupt, the order is `(database OID, index OID)`; the startup log names the reason.
Indexes that do not fit stay not resident until their first query. Pins are not
restored.

### STALE response and retry contract (#202 interim fix)

A STALE daemon response raises SQLSTATE `55000`
(`object_not_in_prerequisite_state`) in CAGRA, flat, batch search,
and filtered index searches. IVF-PQ raises the same error from the backend's
pre-search marker check (`ivfpq_gettuple`); its daemon handler currently has no
stale gate. The error identifies the index and recommends
`REINDEX INDEX`. A genuine empty filter result remains an empty result.

A refusal by the build identity check below is a separate daemon status
(`not_current`), not STALE, and has its own message: "index ... was rebuilt,
truncated or rolled back since this statement was planned" when this session also
finds the build not current, or "the GPU daemon could not match the build of index
..." when only the daemon does (it cannot read the build record). Either way the
statement fails with SQLSTATE `55000` and the next plan answers from the table: the
plans cached on the table, generic plans included, are invalidated at once.

A `cagra`, `flat` or `ivfpq` build is used only for the index it was built for. Each
build with rows writes a record `<db>_<index>.relfilenode` beside its files with the
index's relfilenode and its table's, and the daemon keeps the same values with the
build. (An experimental page-format `cagra` index keeps its build in its own pages and
has no such record; this rule applies to the other storage only.) The planner takes the index only while the record names its current relfilenode,
and the daemon answers a search (the `cuvs.search_more` requests included), `EXTEND` or
`COMPACT` only when the request carries the value its build was made for. The table's
relfilenode is compared only when a build is
exported as the source of a `pg_cuvs_hnsw` index: while a table is rewritten its indexes
are rebuilt one at a time, and an index not rebuilt yet still has its own relfilenode
with the new heap; such a rebuild of a `pg_cuvs_hnsw` index builds it from the table
with pgvector and a NOTICE, as for a stale source, and an explicit `CREATE INDEX ...
WITH (source = ...)` from it fails with 55000. `ALTER TABLE ... SET TABLESPACE` gives the table a new relfilenode with the
same rows and TIDs and leaves its indexes alone, so their builds stay in use for
searches and inserts; such a build is not exported as a source any more (a `REINDEX` of
a `pg_cuvs_hnsw` index on it builds from the table, and `pg_cuvs_build_hnsw` refuses
with 55000) until the `cagra` index is rebuilt. The catalog gives the index a new
relfilenode when its contents are rebuilt by `REINDEX`, `TRUNCATE`, `CLUSTER`, `VACUUM
FULL` or a rewriting `ALTER TABLE`, and gives the old one back when that rolls back, so
a build of another heap or of a rolled-back state is not used. Two rebuilds keep the
relfilenode: a `TRUNCATE` of a table created, or already given a new relfilenode, in the
same transaction (PostgreSQL empties it in place), and `ON COMMIT DELETE ROWS` of a
temporary table; there the rebuild with no rows rewrites the record as an empty build. A
crash reset of an `UNLOGGED` table also keeps it (see below). An index that is not
current answers from the heap and
`pg_stat_gpu_fallback.last_reason` is `not_current` until `REINDEX INDEX`. A rebuild
with no rows writes no record, so after a `TRUNCATE` that commits the index answers from
the heap until `REINDEX INDEX` with rows, and the old build is dropped from the daemon
at commit; a `TRUNCATE` that rolls back changes nothing. `pg_cuvs_batch_search`,
`cuvs_filtered_knn` and the filtered custom scan have no exact path: on an index that is
not current they fail with SQLSTATE 55000 and a `REINDEX` hint. Three cases answer from
the heap although the build would still be right (known limits): `ALTER INDEX ... SET TABLESPACE` (a new relfilenode without a
build), an `UNLOGGED` table's index after any restart of PostgreSQL (its contents are
reset after a crash without a new relfilenode, so the record also keeps the postmaster
start time), and a transaction that runs `ALTER TABLE ... SET TABLESPACE` and then
`TRUNCATE` and rolls back on a single-GPU legacy CAGRA or `flat` index (the `TRUNCATE`
empties the index in place and rewrites the record as empty; the rollback does not bring
the record back; sharded CAGRA and IVF-PQ allocate a new index file on that path so
rollback preserves both the build and the write lock). On the same heap, rolling back a
`REINDEX` at top level or inside a `SAVEPOINT` (`ROLLBACK TO`) recovers the prior
generation: `flat` and `ivfpq` restore immediately in the transaction or subtransaction
abort callback (when PostgreSQL and the daemon run as different OS users, PostgreSQL
restores its sidecars at abort and the daemon completes recovery on next access),
whereas legacy `cagra` restores on first subsequent use (before that first use completes
recovery, `pg_cuvs_build_identity_status()` reports `current = f` and queries answer via
the exact heap path). A nested or second active `REINDEX` of the same index in one
transaction is refused with `0A000`; after `ROLLBACK TO`, a sequential retry settles and
proceeds. A record of an earlier
version (heap relfilenode and table oid) is accepted when both still match the table;
its contents are not rewritten, so this also holds on a standby or with a read-only
`index_dir`: requests carry the table's relfilenode and the daemon accepts a build
loaded with such a record for the same heap. The backend makes such a record readable
(mode 0644) for a daemon running as another user; where that cannot be done and the
daemon cannot read the record, the first statement on the index fails with SQLSTATE
55000 and the next ones in that session answer from the heap, prepared statements and
generic plans included (their plans are invalidated at once). The refusal is that
session's only: other sessions ask the daemon themselves. That session asks the daemon
again once the index gets a new relfilenode or the record changes (its mode, owner, group
or modification time, as after an operator's `chmod` or `chown`; it looks at the record
at most every 60 seconds). A row that session inserts while the refusal holds marks the
index stale, so every session answers from the heap until `REINDEX INDEX` and no answer
comes from a build without that row once the refusal is released (if the daemon cannot
be reached to write the marker, the row is kept in the delta like any other insert).
A record of an earlier version knows only the table's relfilenode, so after
an `ALTER TABLE ... SET TABLESPACE` such an index answers from the heap until `REINDEX
INDEX`; a session that judged it before the move gets one 55000 on its next statement,
and then the heap. A rebuild with no rows in this version rewrites such a record as an
emptied build, so the old build is not used again until `REINDEX INDEX` even when its
reclaim at commit does not reach the daemon (daemon down, `PREPARE TRANSACTION`) or the
rebuild is rolled back. Known limit (not run): an expression or a partial-index predicate
that queries the same table while a rewrite rebuilds the indexes (a function that breaks
IMMUTABLE) may use an index not rebuilt yet. An `ivfpq` index of an earlier version has
no record, and an `UNLOGGED` index's earlier record is not accepted, so those answer
from the heap until `REINDEX INDEX`. States of an earlier version that cannot be told
apart from a good one keep answering as they did in 0.9.2, which answered wrongly in
them: an index rebuilt with no rows while the table kept its relfilenode, that is a
`TRUNCATE` that emptied the table in place (in the transaction that created it, or after
another `TRUNCATE` or rewrite in that transaction) and a `REINDEX` committed while no
row had a vector (all rows deleted without `TRUNCATE`, or the column NULL in every row);
and a `REINDEX` rolled back inside a savepoint after a committed `TRUNCATE`. Run with a
0.9.2 build and then this version (CPU shim), an index emptied in place by `TRUNCATE` answered
with the same wrong rows after the upgrade, unless the plan-time delete-drift gate
(`cuvs.max_stale_fraction`) sent it to the heap because its build held more rows than the
table; that gate, not the build record, is what told those apart. Rebuild an
index that may have gone through one of them. `pg_cuvs_build_identity_status()` lists
the indexes that are not current, with the reason; it only reads, and an index locked by
another session (a `REINDEX`, a `DROP`) is listed as not judged instead of waited for. A
build that is not used is not reclaimed either: the daemon keeps it in GPU memory and in
its registry, with its files, until the next `REINDEX` or `DROP` of the index; for an
`ivfpq` index a `DROP` does not free its GPU memory yet either (a separate fix,
#251), so there only a daemon restart does. That holds for a
rolled-back build (also when a `TRUNCATE` commits while a rebuild with rows rolls back
inside a savepoint), the build of an index moved with `SET TABLESPACE`, the build of an
index of an earlier version, and the build of an `UNLOGGED` index after a restart.

Marking an index stale immediately invalidates cached plans for its parent
table, including when the writing transaction later rolls back. When marker IPC
succeeds, the marker also remains after rollback and new plans can choose CPU.
If marker IPC fails, notification still occurs but the marker may be absent;
the socket-file gate determines the next plan. If the socket file is absent,
new plans choose CPU. If a crash leaves the socket file behind, a new plan can
choose GPU and fail with UNAVAILABLE. Invalidation does not replace an executor
already running:
such a scan can fail with `55000`. Roll back the failed transaction (or recover
to an application-managed savepoint), then retry with a fresh plan. There is no
automatic replay of the SQL statement. REINDEX normally restores GPU eligibility,
including for `flat` and `ivfpq`. On the same heap, rolling back `REINDEX` at top
level or inside a `SAVEPOINT` (`ROLLBACK TO`) recovers the prior generation:
`flat` and `ivfpq` restore immediately in the transaction or subtransaction abort
callback, whereas legacy `cagra` (including expression legacy CAGRA indexes) restores
on first subsequent use — before that first use completes recovery,
`pg_cuvs_build_identity_status()` reports `current = f` and queries answer via the
exact heap path. An immediate retry `REINDEX` (top-level or inside a `SAVEPOINT`)
settles any deferred recovery first before building. When PostgreSQL and the daemon run
as different OS users, PostgreSQL restores its sidecars at abort and the
daemon can leave the journal in place until the next access triggers recovery.
The planner still applies `cuvs.max_stale_fraction`. If the rebuild left an
outdated row estimate, `ANALYZE` refreshes it.

This is an interim correction. Marker IPC remains best-effort; if the daemon is
down when the marker is sent, its absence can still cause missing rows after
restart. Durable stale publication, the shared insertion/deletion cap, and insertion durability
recovery are separate unfinished work. Do not treat this change as fixing those
paths.

### Build connectivity snapshot (#203)

The check is opt-in. `cuvs.hnsw_connectivity_check` (bool, default `off`,
USERSET) is read when an index build imports its graph; set it with
`SET cuvs.hnsw_connectivity_check = on` before `CREATE INDEX` or `REINDEX`.
With it off the build allocates no scratch, maps no graph file, traverses
nothing and emits no NOTICE, and the build snapshot records
`{"status":"disabled","scope":"build_snapshot","setting":"cuvs.hnsw_connectivity_check"}`.
With it on, new `pg_cuvs_hnsw` imports record a CPU structural check in
`pg_cuvs_hnsw_build_info(index)->'connectivity'`, and a NOTICE reports the
observation. `pg_cuvs_hnsw_connectivity_status(index)` exposes the same object
in both cases (it reads `pg_cuvs_hnsw_build_info`, so it refuses an index that is not ready with SQLSTATE 55000). `status` is `measured`, `unavailable` (host memory/mapping/check
failure), `disabled` (the build ran with the setting off) or `not_recorded`
(historical metadata, built before this snapshot existed). An unavailable check
does not reject a build or change search policy. Anonymous workspace is bounded
by `maintenance_work_mem`; larger checks, or a failed heap allocation,
automatically use preallocated, unlinked file-backed scratch. `spilled` records
that path.

Why it is off by default: the check only reads the finished graph and changes
neither edges, seeds, search results nor search policy, but it costs time at
scale. Measured on one A100-SXM4-80GB host (PostgreSQL 16.15, `build_algo='ivf_pq'`, resident route): on 999,000 rows x 768 dimensions the check took 2.26-2.31 s (graph file 3.34 GB, page cache warm), about +2 s on a 25.6 s `CREATE INDEX` (mean of five builds with the check off; mean of four builds with it on: 27.6 s); on 100,000 rows it took 0.13-0.16 s. The explicit `build_algo='nn_descent'` route follows the same setting (999,000 rows: check 2.40 s, 34.4 s off, 36.6 s on). The time grows with the graph file size; a graph file larger than the page cache has not been measured.
The file uses `DataDir/base/pgsql_tmp` (the default PostgreSQL temp directory);
custom `temp_tablespaces` routing is not implemented for this diagnostic.
Because this mapping is not charged to PostgreSQL VFD temp-file accounting, a
finite `temp_file_limit` disables the file-backed path (the observation becomes
unavailable if heap scratch cannot be used); an explicit operator limit is
never bypassed. File-backed allocation does not imply measured physical disk I/O.
Failure to reserve or map scratch records unavailable, not an ANN build error.
Routine PostgreSQL interrupts (including memory-context logging requests) are
serviced without abandoning the observation. Actual cancellation, statement
timeout and backend termination retain PostgreSQL's normal error semantics;
the adapters release their heap/file scratch and input mappings on error.
File reservation temporarily blocks backend signals and retries `EINTR`, as
PostgreSQL does for shared-memory allocation. This prevents repeated SIGUSR1
from starving `posix_fallocate`; pending requests are serviced after reservation,
so cancellation can wait for that operating-system operation to finish.

`unreachable` follows same-level directed edges and downward transitions from
the actual entrypoint. It is structural possible-path reachability, not the
path a particular query's greedy descent will choose. `unreachable_l0` uses
only level zero. `wcc_l0` and `wcc_all` count **weak** components, not SCCs.
One WCC does not imply every node is reachable. Zero unreachable nodes does
not guarantee finite-ef recall. No repair, seed change, or error policy is
selected by this diagnostic.

The object has `scope='build_snapshot'`: INSERT, DELETE, VACUUM and entrypoint
updates do not refresh it. Rebuild to obtain a new observation; do not use it
as a live graph-integrity status. New receipts live outside the metapage WAL
free-space hole; pgvector's prefix and existing policy/ACE receipt bytes stay
unchanged. Existing binaries can search these pages without interpreting this
snapshot. The status convenience function was added in 0.9.1: `sql/pg_cuvs--0.9.1.sql` and every
later install script create it, `sql/pg_cuvs--0.9.0--0.9.1.sql` adds it on
`ALTER EXTENSION pg_cuvs UPDATE` from 0.9.0 (and from 0.8.2 through 0.9.0);
the two 0.9.0 scripts do not contain it. A database whose extension is already
at 0.9.1 from before this function existed can continue using the existing
`pg_cuvs_hnsw_build_info` JSON surface; registering the alias can be done by the
extension owner with `scripts/install-connectivity-status.sql` after loading the
new binary. The script adds extension membership and is idempotent;
release-version selection is separate.

### Explicit exact scans for pg_cuvs_hnsw (#203)

**Status: current; CPU PostgreSQL 16 with pgvector 0.8.7 only.** `cuvs.hnsw_exact_scan` defaults to `off`. Setting it to `on` makes ordered
`pg_cuvs_hnsw` scans use exact SQL distances over MVCC-visible heap rows; the
approximate graph is not read.

```sql
SET cuvs.hnsw_exact_scan = on;
SELECT * FROM items ORDER BY embedding <-> $1 LIMIT 10;
SET cuvs.hnsw_exact_scan = off;
```

With the setting on, a scan runs exactly or stops with an error; it never falls back to
approximate results. Changing the setting invalidates all saved plans and cached
expressions in the current backend, so prepared statements are replanned.

**Row-level security, security barriers, index expressions and partial indexes.** For
these shapes PostgreSQL plans its own filtering and sorting path (Seq Scan + Sort) using
the original quals, so security quals run before any distance function. Row-level security
on a partition or inheritance child counts: when the statement names a table with such
children the whole statement is planned without `pg_cuvs_hnsw` paths. A table with
row-level security that only appears while planning (inside an inlined SQL function, a
view, or a partitioned parent read through a function) loses its `pg_cuvs_hnsw` paths
where the planner can see it. After planning, the final plan is checked once with the same
three facts the scan uses (row-level security or a security barrier on the statement,
row-level security on the scan's table, an index expression or predicate). If the plan still
holds a `pg_cuvs_hnsw` scan that could not run exactly, for example an unprotected table
that shares a statement with such a function, the statement is planned a second time
without any `pg_cuvs_hnsw` path and runs as Seq Scan + Sort. Planning side effects, such as
the `NOTICE` of an `IMMUTABLE` function evaluated on constants, then happen twice in that
case only.

**Where an unsupported shape stops** (all with SQLSTATE `0A000`, feature not supported):

| When | Shape | Message |
|---|---|---|
| Planning | a `pg_cuvs_hnsw` path that could not run exactly survived the second planning (another planner hook added it) | `an exact query retained an unsupported HNSW index path` |
| Scan (re)start | the setting was turned on, or row-level security was enabled, after the statement was planned, and this scan is protected (security barrier, row-level security) | `cuvs.hnsw_exact_scan is on, but this scan cannot run exactly`, with the reason in `DETAIL`; run the statement again |
| Reading further | more rows were fetched than one pass keeps, and a STABLE ordering function returned different values in between (for example after `SET LOCAL` between two `FETCH`es) | `the ordering function returned different results during one exact scan` |
| Scan start (default setting) | a plan kept an expression or partial index that the exact module serves on a statement with row-level security or a security barrier | `pg_cuvs: index "..." cannot answer this statement`, with the cause in `DETAIL`; run the statement again or set `cuvs.hnsw_exact_scan = on` |
| First fetch | a direct caller of the exact scan on a table with row-level security enabled (the scan of an index with a descriptor is not a direct caller: it ranks a plain-column index on such a table, see below) | `RLS exact scans require the PostgreSQL executor path` |
| First fetch | the scan is not a heap MVCC scan with one ordering operator, or the ordering function is not a strict scalar `float8` | `HNSW exact routing requires ...` |

Turning the setting off while a statement runs returns to the delegate access method at
the next rescan.

**Rows the graph never holds.** Exact mode returns rows whose vector is NULL and, for
cosine, zero vectors, last, in the same position as `ORDER BY ... <=> ...` over a Seq Scan
(NULL distance last, NaN after numbers). An ordinary index scan omits them, so the row set
can differ.

**Cost.** Exact mode reads the whole heap even with a small `LIMIT`, evaluates one distance
per visible row, and keeps the best candidates that fit in `work_mem` (16 bytes each, 262,144 at the default 4MB). A `LIMIT` within
that needs no temporary file. A caller that reads more makes a second pass over the heap,
which goes through PostgreSQL temporary files (`temp_file_limit` applies) and reads the heap
and evaluates every distance a second time. On 100,000 x 96 at `work_mem = 64kB` (one pass
keeps 4,096 answers), `LIMIT 4000` took 14 to 16 ms and `LIMIT 5000` took 50 to 84 ms, about
what Seq Scan + top-N Sort took for `LIMIT 5000` (47 to 79 ms). On one CPU container, `LIMIT 10`, warm, 100,000 x 96 took
11 ms against 11 ms for Seq Scan + top-N Sort, and 1,000,000 x 96 took 284 ms against
143 ms; the graph scan took about 2 ms at 100,000. It uses the current role's function
privileges; evaluating an index expression or partial predicate can require EXECUTE even
when an index path did not call that function. Standard vector distance operators return
strict scalar `float8`.

**pgvector coupling.** `pg_cuvs_hnsw` wraps pgvector's scan callbacks and relies on its
`amrescan` copying the ordering operators into the scan descriptor and on its not using
`scan->opaque` or `xs_orderbyvals` outside its own state. This was checked against
pgvector 0.8.7 on PostgreSQL 16 only. If a pgvector version does not copy the ordering
operators, the exact scan stops with the first-fetch error above instead of returning
rows.

CPU PostgreSQL 16 regressions cover this explicit mode (`make test-hnsw-exact-pg`). The automatic
recovery described in the next section is a separate mechanism that works without this setting.

### Cover guarantee for pg_cuvs_hnsw (#203, extension 0.9.3)

**Status: current for CPU PostgreSQL 16 with pgvector 0.8.7 (regressions `test/unit/test_cover_*_pg.py`, see
"Not verified" below). This does not close #203: it bounds which rows a search can lose, it does not make an approximate
graph exact.**

A `pg_cuvs_hnsw` graph can contain rows that no path from the entry point reaches (#203: a clustered table can lose
recall almost entirely). An index created under 0.9.3 therefore carries a *cover descriptor* in its metapage and a *ledger*
of heap TIDs on pages outside the graph chain. A search of a certified index combines the graph's answers with every ledger
key and ranks the merged set by exact distance over MVCC-visible heap rows.

**What is guaranteed.** Rows the graph could not reach at the last certification are always candidates of a search of that
index. An inserted row is searched for with its own vector right after pgvector inserts it (`cuvs.cover_verify_inserts`, on by
default): a row the search finds was reachable at that moment and gets no ledger key; a row it does not find gets a key and is
always a candidate. A row that was reachable, at the last certification or when its insert was verified, and that a later insert
or the graph repair of a `VACUUM` cuts off from the graph is outside the guarantee until the next recertification, as a row of a
plain pgvector index is (which has no ledger that would still return it). With `cuvs.cover_verify_inserts = off` every row
inserted after the certification gets a key and is always a candidate, at the cost described below. How many rows that is depends on the graph's degree and on the data (measured below:
none to 1.4 percent of the original rows on a strongly clustered test table); a plain pgvector index loses rows to its inserts in the same way, and has no ledger that would still return them. The next recertification is made by the
cleanup step of a `VACUUM` (once the keys since the certification pass 5 percent of the rows it covered, and after a `VACUUM` that removed rows took the index off), by `pg_cuvs_cover_recertify()`, or by `REINDEX`.
"Last certification" means the moment the recertification *started* (the instant it holds the cover lock exclusively and
no insert is in flight). The walk is not a snapshot: it reads the pages one after the other while inserts go on. Inserts that run while it walks the graph count as
later inserts, and a row such an insert cuts off from the graph, after the walk counted it as reached, is
outside the guarantee until the next recertification. `certified_at` in the status function is that instant.

**What the guarantee assumes.** A search reaches what pgvector's search reaches: it descends through the upper layers and walks level 0
from where the descent ends. An index built with `mode = 'nsw'` before 0.9.3 has no upper layers, and rows inserted into it afterwards can
hide the rows the build wrote while the index stays `certified`: on 100,000 wiki_all rows built that way, after 2,000 rows of another
distribution were inserted, 59 of 60 sampled queries missed all ten of their nearest rows with the status `certified` (one A100 host,
PGDATA on a virtual disk). On a build with upper layers the same inserts left none of the 60 queries with a miss (0 of 600
nearest rows), also with the status `certified`. `pg_cuvs_hnsw_layer_status()` names the indexes without upper layers, and
`REINDEX INDEX` rebuilds them with upper layers. The regression `cover_insert_shift` (GPU) checks it.

**What this costs while no recertification runs.** With `cuvs.cover_verify_inserts = off` every insert adds one key to the ledger; with the
default only an insert that the search for its own vector does not find adds one. Every search of a certified index reads the whole ledger and
ranks its rows exactly, so the time of a search grows with the number of inserts since the last certification. Measured (100,000 rows of 96 dimensions, warm cache, the
ledger at 0.03, 0.3 and 3 percent of the rows): the 95th percentile of a search is 1.03, 1.04 and 1.47 times that of an index with no ledger keys. `keys_since_certification`
and `recertify_recommended` (set once the keys pass 5 percent of the rows the certification covered) in the status function show it.
How often inserts cut a row off depends on the graph's degree m: a stress graph with m = 4 lost 1 to 85 rows per round of a few thousand inserts; graphs with m of 8 or more lost none in
89,282 inserts (an independent review, CPU-built graphs); and a 300,000-row table of random 96-dimensional vectors with m = 32 (the m of a graph converted from a CAGRA graph of degree 64) lost 8 rows (0.0027 percent)
when inserts doubled it, against 6 for the same table built and filled by pgvector alone. Random vectors are not clustered. On a strongly clustered table (20,000 rows of 8 dimensions in 50 clusters, noise 0.05, m = 32,
ef_construction = 64, four sessions inserting, counted from the state right after the build, without a recertification in between), the product (pgvector's bulk build, the index
switched to `pg_cuvs_hnsw`, the inserts made through it) and pgvector alone were each run six times with this repository's tool (`test/unit/measure_insert_disconnect.py --case
clusters:20000x8/50/0.05 --m 32 --ef-construction 64 --writers 4 --switch`, different seeds) and six times by an independent review with its own script (the same table shape and counting, noise from
`random()`). Twelve runs of each kind: the product cut off 0 to 278 of the 20,000 original rows (0 to 1.4 percent) in about 15,000 inserts and 0 to 278 in about 44,000; pgvector alone cut off 0 to 136 and 0 to 296.
The tool's six runs gave the product 0, 173, 0, 278, 0, 0 and 22, 173, 24, 278, 62, 0, and pgvector alone 2 to 136 and 14 to 296; the review's six gave the product 0 to 11 and 0 to 50, and pgvector alone 0 to 62 and 0 to 62
(0 in four of its six runs at 15,000 inserts, the tool's runs in none). The two measurements put the runs in different places of these ranges and why is not established, so no end of a range is a bound. In both, the ranges of
the two kinds overlap, and the measurements do not tell the two kinds apart: they neither show that the product cuts off as few rows as pgvector alone nor that it cuts off more. An independent review counted per recertification window on the product, same table shape and m, and found 14 cut-off rows in 15,443 inserts and 47 in 44,123 (about 0.1 percent of the inserted rows).

**Graphs built on the GPU, what the ledger costs, and strongly clustered tables (measured 2026-11-20; one A100-SXM4-80GB, the patched SDK 0008
with `build_algo` left on `auto`, which took the `resident_ivf_pq` route; PostgreSQL 16.16, pgvector 0.8.7; one client, simple protocol, three
runs of 8 s, median; "pgvector scan" is pgvector's own scan over the same index pages, with the access method switched for the measurement).**

| Table (768 dimensions) | Rows the graph did not reach at the build (`base_unreached`) | Single search of the certified index | pgvector scan | recall@10 (certified search; the pgvector scan where given) |
|---|---|---|---|---|
| wiki_all, 100,000 rows | 0 (one weak component) | 1.478 ms | 1.491 ms | 1.0 |
| wiki_all, 999,000 rows (`ef_construction` 64 and 128) | 0 | 2.241 and 2.214 ms | 2.171 and 2.166 ms | 1.0 |
| 100,000 random vectors | 0 | 3.059 ms | 3.068 ms | 0.335 (an approximate graph over random 768-dimensional vectors) |
| 100,000 vectors in 50 tight clusters | 98,000 (50 weak components) | 275.8 ms | 1.08 ms | 1.0 (pgvector scan 0.033) |

On the natural and the random table the graph the GPU builds reaches every row, the ledger is empty, and the certified search equals the pgvector scan
within the measurement limit (3 percent). On the clustered table the converted graph falls into one component per cluster and a search from the entry
point sees only its own cluster: the pgvector scan returns 3.3 percent of the true top ten, the certified search returns all of them because the ledger
holds the 98,000 unreached rows, and pays for that with 2.8 microseconds per key. No setting of `pg_cuvs_hnsw` lowers `base_unreached` today:
`guarantee_connectivity` of the SDK's CAGRA build (the MST optimization) ended the daemon in `cudaErrorIllegalAddress` on every table listed here.

The cost of a key is the same wherever it comes from. For 768-dimensional vectors, which are stored out of line, ranking one key means a heap page, the TOAST
chunk and the TOAST index (4.3 buffers per key): 2.5 to 2.9 microseconds, so a certified search takes about `pgvector time + 2.9 microseconds x ledger_keys`.
Measured on the 100,000-row wiki_all index after inserts that were not recertified: 100 inserted rows 1.87 ms (pgvector 1.41), 1,000 rows 4.25 ms (1.39),
5,000 rows 15.1 ms (1.32); on the 999,000-row index 1,000 rows 4.95 ms (1.98) and 10,000 rows 32.0 ms (1.93). A recertification empties the ledger of the
rows that are reachable (after 10,000 inserted rows the keys were 0 and the search equalled the pgvector scan again) and costs 0.18 to 0.21 s at 100,000 rows
and 1.96 to 1.99 s at 999,000 rows, almost all of it the walk, with the cover lock held exclusively for 6 to 620 microseconds in each of two short phases (the longer ones with 9,000 or more keys to carry over).

To see where an index stands: `pg_cuvs_hnsw_cover_status(index)` gives `base_unreached` (the rows the graph did not reach when the guarantee was last
established), `ledger_keys` and `keys_since_certification`, and with `cuvs.hnsw_connectivity_check = on` during the build
`pg_cuvs_hnsw_connectivity_status(index)` records `unreachable` and the number of weak components (`wcc_l0`). `base_unreached` divided by the row count is the share of rows
that a search of this index has to rank exactly every time. The new rows of a table (rows the table did not hold before, 100,001 to 200,000 of
wiki_all inserted into the 100,000-row index) were all reachable after the inserts (a recertification counted 0 unreached rows at 110,000, 120,000 and 200,000 rows).
Copies of existing rows are not a measurement of that: pgvector attaches the heap TID of an exact duplicate to the existing element and builds no new one.

Not measured: other data shapes, a GPU graph that was built with a different `graph_degree` or `m`, inserts from several sessions at once.

**What is not guaranteed.** Recall of the rows the graph does reach is still that of the finite-ef approximate search
(the merged candidates are ranked exactly, but the graph supplies only part of them). "Reached" means that a path of neighbour slots of any layer leads to the
row from the entry point, which is what pgvector's search does: it descends through the upper layers and starts layer 0 where the descent ends. Counting layer 0's slots alone would
list most of a clustered graph as unreachable (measured on 20,000 rows of 16 dimensions: 14,500 of them at m = 16, and an ordered scan by the row's own vector found all 200 sampled). The cost of the
wider definition: a row that only an upper-layer slot leads to is not in the ledger, and a search finds it only when its descent ends on it. Graphs of m = 8 or more built from random
vectors had no such row; at m = 4 there were 30 in 20,000 and an ordered scan by their own vectors found one of them (`test/unit/measure_upper_layer_reach.py`). Indexes built before 0.9.3 (class
`legacy`) keep the old behavior. Indexes whose recertification failed, that a VACUUM changed since, or whose ledger does
not read are answered from the heap (see the table), not from the graph. The one exception is the time a VACUUM really runs on an index
whose guarantee it took off: then the graph's answers and the ledger are merged as for a certified index (a user decision; see `lost` below).

**Row-level security, security barriers, index expressions and partial indexes, for an index with a descriptor** (the setting
`cuvs.hnsw_exact_scan` off). By default no such statement ends in an error because of the index. What answers depends on the shape,
and the answer is as exact as the state of the index allows:

| Index | Statement without row-level security | Statement with row-level security or a security barrier |
|---|---|---|
| plain column | the merge (certified, or lost while its VACUUM runs) or the heap ranking (lost otherwise), as above | the same: the ranking applies the operator class's own distance function to a stored vector, as an index scan does for the rows that are hidden, and the executor applies the policy to the rows that come out, so a hidden row never comes back |
| expression or partial | the same; the expression and the predicate are evaluated by the scan as the role that reads (no change of user) | the planner does not choose the index, and PostgreSQL's Seq Scan + Sort answers (slower, exact) |

How many rows come back when the policy hides some depends on the state. The heap ranking (a lost index whose VACUUM does not run, or an untrusted one) ranks every
visible row, so `LIMIT` is filled from the rows the policy shows. The merge of a certified index ranks the graph's own answers
(about `hnsw.ef_search` of them, as with pgvector alone) and the ledger keys, and the policy is applied to that set afterwards: when it
hides part of the set, fewer than `LIMIT` rows come back, exactly as with pgvector alone. The guarantee of the merge is the one in the
table above (rows that the graph cannot reach and rows inserted since are always candidates), not that the candidates are
sufficient for a given `LIMIT` once rows are hidden. A table where the policy shows half of 4,000 rows, a certified index and
`LIMIT 100` returned fewer than 100 rows in `test/unit/test_cover_scan_pg.py` (S9).

An index that has no descriptor, or an OFF one, is answered as before in every row of this table.

What runs on the rows. The expression of an index runs only when the statement wrote that expression: the planner makes an ordered
index path only when the statement's `ORDER BY` expression equals the index expression (`equal()` on the simplified forms, the same
simplification of both: a SQL-language wrapper function is replaced by its body in both), so the scan evaluates what the statement
already contains, with the function privileges of the reading role. A predicate is different: the planner chooses a partial index when the
statement's conditions imply the predicate, which does not make the predicate part of the statement (`id > 7` implies `id > 5 OR f(id)`).
The scan therefore evaluates a predicate only when every function, operator and type in it is one that the system created (OID below
`FirstNormalObjectId`; a domain, a user-defined type, a function or operator of an extension, `pgvector` included, and a node kind that is
not on the list of simple nodes do not count), because a built-in function can still run user code through the type it works on. A
partial index with a descriptor whose predicate is not built in only is never chosen by planning, whatever its state, and PostgreSQL's
Seq Scan + Sort answers. The merge of a certified index evaluates a built-in predicate as a check; the candidates are index entries
and satisfied it when they were inserted.

What still ends in an error (SQLSTATE `0A000`, "index ... cannot answer this statement", with the cause in `DETAIL` and the action in
`HINT`): a plan that kept an index of the cases above although planning removes it (another planner hook added the path again, a plan
cache entry made before the index definition changed), and a scan that is asked to evaluate an expression or a predicate while no
statement is known for it. The scan finds the statement through the executor hooks: `ExecutorStart` (an index scan that has no runtime
keys starts there), `ExecutorRun` and `ExecutorFinish` (a data-modifying CTE that the main query does not read runs there). A nested
statement (a function, SPI, a trigger, a cursor) replaces the remembered statement while it runs; a parallel worker has its own. The scan
recognizes a protected statement by the statement's marker (a security barrier or a plan that depends on the role), by row-level security on
its own table, or by row-level security on any table of the statement's range table, which includes a partitioned or inheritance parent
whose policy reaches its children. `test/unit/test_cover_scan_pg.py` (S5 to S5d, S8, S12, S14) found no statement under the default
settings that reaches the error without a second planner hook. A security barrier cannot enter a statement through an inlined scalar
function: PostgreSQL inlines a scalar SQL function only when its body has no FROM or WHERE (`inline_function` in `clauses.c`,
REL_16_STABLE), so it cannot read a table.

When the index is not used, and how to see it. Planning leaves an index with a descriptor out of a statement, and PostgreSQL's Seq Scan +
Sort answers (exactly, and slower), in two cases only:
1. the index has an expression or a predicate, and the statement reads a table with row-level security enabled or through a security barrier.
   The test is the table's flag, not whether a policy applies to the role or implies the predicate: the owner and a role that bypasses
   row-level security are included, and so is a policy that implies the index predicate. An index without an expression and without a
   predicate is never left out for this reason;
2. the index has a predicate that is not built in only (a user function, a user-defined operator or type, a domain, an enum, a type of an
   extension such as `vector`), whatever the statement.
An index without a descriptor (built before 0.9.3 and not rebuilt) or an OFF one is not left out in either case. There is no notice and no
counter for it: `EXPLAIN` shows the Seq Scan, and `pg_cuvs_hnsw_cover_status(index)` shows the state of the index but not that a statement left
it out. `REINDEX` does not change this; a predicate of built-in functions only, or a statement without row-level security, does.

Planning cost: every statement gets its index paths filtered as they are made. A statement that names a table with an index of the
access method that has an expression or a predicate, a table that has partitions or inheritance children, or a SQL-language function in `FROM`
(which may be inlined) is also checked after planning and planned again from a copy, which costs what the setting costs.
Functions of other languages (`generate_series`, `unnest`) do not. A table with row-level security loses these paths for the owner and
for a role that bypasses row-level security as well, because the check looks at the table's flag and not at the role.

**Index classes** (`pg_cuvs_hnsw_cover_status(index)->>'class'`) and what a scan does:

| Class | Meaning | Scan |
|---|---|---|
| `certified` | the descriptor is valid and its ledger reads | graph answers merged with all ledger keys, ranked exactly; a ledger with no key is scanned as the plain graph |
| `lost` | the guarantee was withdrawn (reason in `pending`: built without certification, a VACUUM changed the graph, rows inserted by an older library, a recertification gave up, a damaged ledger page, a downgrade, an emergency rollback) | exact ranking over the heap, with a NOTICE that names the reason and what certifies it again. While the VACUUM that took the guarantee off still runs (its transaction, recorded by `ambulkdelete` in the sweeper's shared memory; the leader of a parallel VACUUM), the graph's answers and the ledger are merged as for `certified`, with no NOTICE: rows that the VACUUM's repair cuts off are outside until its recertification at the end. A VACUUM that was cancelled or crashed, or ended with that recertification deferred, skipped or abandoned, leaves the heap ranking. Without `pg_cuvs` in `shared_preload_libraries` nothing is recorded and a VACUUM's lost index is ranked from the heap. A standby cannot see the primary's VACUUM: its scans merge while the reason is `vacuum`, until the WAL of the primary's recertification reaches it (the end of that VACUUM, or the primary's next sweep after a deferred one: about `cuvs.cover_recertify_max_age / 10` plus the recertification) |
| `untrusted` | the descriptor does not read, or was written by a newer pg_cuvs whose ledger this library cannot judge | exact ranking over the heap |
| `off`, `legacy` | the descriptor says off, or the index was built before 0.9.3 and has none | as before 0.9.3 (approximate, no NOTICE) |
| `not_built` | the index has no pages (what a failed `CREATE INDEX CONCURRENTLY` leaves) | not used; `DROP INDEX` or `REINDEX INDEX` it |

**Writes.** An insert takes the index's cover lock in share mode, writes its ledger key (WAL-logged before the pgvector
insert), runs the pgvector insert, and releases the lock. `VACUUM` takes a certified index to `lost` (reason vacuum) before
pgvector changes the graph and recertifies it in the cleanup step. `CREATE INDEX` on an empty table starts `certified`; a build over
rows certifies at its end, and a certification that cannot be made at the end of a build does not fail the build (the
index stays `lost` with a NOTICE). `CREATE INDEX CONCURRENTLY` and `REINDEX INDEX CONCURRENTLY` on an empty table leave the index certified (tested on empty tables only).

**Recertification.** `SELECT pg_cuvs_cover_recertify('idx')` (owner of the table) walks the graph without blocking
inserts, writes a new ledger (rows the walk could not reach, then the keys of inserts that ran meanwhile) and publishes it
with one WAL record. It waits for the cover lock in the lock manager's queue for at most `min(lock_timeout, 2 s)` and
answers `deferred` if it cannot get the table and index locks without waiting. VACUUM does the same work; a ledger that
does not read is rebuilt by it too. The walk's memory limit is taken from `maintenance_work_mem`; beyond it the walk may use an unlinked spill file (at most half of the
free disk space, none under a finite `temp_file_limit`). A walk that does not fit leaves a `last_recertification_failure` in the
status, and VACUUM does not retry it at the same relation size and limit. A recertification that is abandoned, deferred or cancelled after it wrote its new ledger pages leaves them as free pages for the next one (`reclaimed_pages` in its answer): repeated attempts do not grow the index. The answer of `pg_cuvs_cover_recertify` also has `reused_pages`, the phase times and the memory it used.

**Settings** (`SIGHUP` unless the table says otherwise):

| GUC | Default | Meaning |
|---|---|---|
| `cuvs.cover_auto_recertify` | `on` | recertify in the background (through the sweeper below) an index that is past the threshold, past `cuvs.cover_recertify_max_age`, or `lost`. Needs `pg_cuvs` in `shared_preload_libraries` (the request and candidate tables live in shared memory); without it nothing runs by itself and VACUUM and the function remain |
| `cuvs.cover_recertify_threshold_percent` | `5` | keys written since the last certification, as a percent of the rows it covered, or pages added to the index since then, as a percent of the pages it had, beyond which VACUUM, the sweeper and the status function recommend a recertification (no minimum number of keys or pages) |
| `cuvs.cover_recertify_min_interval` | `10 s` | after a background worker that certified nothing (or failed), the next one for the same index starts no sooner than this |
| `cuvs.cover_recertify_max_workers` | `2` | recertification workers running at once in the whole server; an index never has two |
| `cuvs.cover_verify_inserts` | `on` | `SUSET`, unlike the others. Search for each inserted row with its own vector right after the insert and write a ledger key only for a row the search does not find. Off writes a key for every row inserted after the certification (the 0.9.3 development default). Measured on one 900,000-row wiki_all index built on the GPU, the settings alternated on the same index (one A100 host, PGDATA on a virtual disk, not NVMe, 8 cores, `perf` not profiled): insert latency p50 4.3 to 4.7 ms on, 4.6 to 4.7 off and 4.7 to 5.6 with pgvector's own insert for one client, 8.9 to 13.5 ms for all three with eight clients; the three were not told apart |
| `cuvs.cover_recertify_max_age` | `5min` | a certified index with at least one key written or one page added since its certification, however few, is recertified in the background once the certification began this long ago. It also sets the sweep period (a tenth of it). `0` turns this time rule off: the sweep (every 30 s then) still takes an index past the threshold or `lost`. Without the time rule an index that is inserted into below the threshold and then left alone would keep the rows those inserts cut off outside the ledger for good |

No insert starts a worker: the sweeper (below) is the only thing that requests a background recertification. A request starts a worker
when none runs for the index, its `cuvs.cover_recertify_min_interval` is over and the server runs fewer than
`cuvs.cover_recertify_max_workers`; the worker recertifies, looks again while requests keep coming, waits up to one second for another
and ends. It holds no table lock, snapshot or transaction between looks. An index past the threshold therefore waits for the next sweep
(30 s with the default settings); `recertify_recommended`, `pending` and `recertify_scheduled_at` in the status say so.

A worker is a session of its database. `DROP DATABASE`, `ALTER DATABASE ... SET TABLESPACE` and `CREATE DATABASE ... TEMPLATE` wait up to 5 s for
the other sessions of the database to end and then fail ("is being accessed by other users"); PostgreSQL ends only autovacuum workers for
them. A recertification worker steps aside instead: while such a command holds its lock on the database object, the worker leaves its walk and
ends (it looks every 256 pages of the walk and in each of its waits, at most every 100 ms), the command goes on, and a later sweep starts the
recertification again; the log says "stepped aside". A worker that cannot look in time still makes the command fail as before: one waiting
for the cover lock in the lock manager (at most `min(lock_timeout, 2 s)`), or one held in a single read that takes several seconds. Another
command that takes a conflicting lock on the database object (`ALTER DATABASE ... RENAME`) makes the worker step aside as well.

**Time bound.** Even if an insert cuts a row off from the graph, the row appears in searches again within at most 5 minutes (`cuvs.cover_recertify_max_age`, counted from `certified_at`) plus the check
period (a tenth of that, 30 s) plus the time of the recertification; `cuvs.cover_recertify_max_age = 0` turns the time bound off. It holds when the background workers can run (`pg_cuvs` in `shared_preload_libraries`,
`cuvs.cover_auto_recertify` on, the primary server, a free `max_worker_processes` slot) and the recertification is not deferred or failing (a conflicting lock, a memory limit): a deferred one is tried
again after `cuvs.cover_recertify_min_interval`, a failed one is not tried again at the same relation size and limit. Indexes that are due together share
`cuvs.cover_recertify_max_workers` (2) workers: an index that waits for one adds the recertification times of the indexes served before it to its bound. The recertification time depends on the size of the index: 0.09 s at 100,000 rows and
0.71 s at 500,000 rows of 96 dimensions (CPU container, idle); nothing larger was measured.

**The sweeper.** A permanent worker (the *sweeper*, started with the server, not run on a standby) wakes every `cuvs.cover_recertify_max_age / 10`
(at least 10 s, at most 5 min; 30 s when it is `0`) and sweeps while `cuvs.cover_auto_recertify` is on. It does not look at every database. It
keeps a table of candidates in shared memory (1,024 entries): an index is written there by the first insert after its certification (which also
marks the descriptor, see below; once per certification, not once per page or insert), and when a VACUUM or the growth monitor takes its guarantee
off. A sweep keeps a candidate while a key, a page or that mark is there since its certification. At each sweep a short-lived
worker of each database that has a candidate looks at its candidates; a database without one is not connected to. Once after the server starts, and once after
the table overflowed, the sweep looks instead at every connectable database and every index of the access method (found through its operator classes). An
index is taken when its guarantee was withdrawn (`lost`), when the keys or the pages added since its certification are past the threshold, or when at least
one key, one page or one insert was added since its certification and the certification began `cuvs.cover_recertify_max_age` ago (not when it is `0`). An
insert the verification found reachable writes no key and may add no page: the first insert after a certification marks the descriptor instead (one WAL
record per certification, `inserted_since_certification` in the status), which also survives a restart, so the full sweep after it walks only indexes with a key,
a page or that mark since their certification. The status shows
`recertify_scheduled_at` for it. A candidate with nothing added since its certification is taken off the table and never walked. The requests go through
the same slots, the same server-wide worker limit and the same hand-over between workers; a recertification that fails (for example over its memory limit) is
not retried at the same relation size and limit, and a worker that ends with an error waits `cuvs.cover_recertify_max_age` (300 s when it is `0`) or until a sweep finds the index grown. The sweep reads the descriptor and the last ledger page of each candidate; the walk of a recertification costs
about 0.09 s at 100,000 rows. Workers use `max_worker_processes` slots; with none free the request is dropped and the next sweep asks again.

**Functions.** `pg_cuvs_hnsw_cover_status(index regclass) -> jsonb` (needs SELECT on the table): `class`, `writable`,
`guarantee_in_force`, `guarantee` (only while in force), `certified_at`, `published_at`, `generation`, `base_rows`, `base_unreached`,
`ledger_keys`, `ledger_ok`, `ledger_problem`, `keys_since_certification`, `pages_since_certification`, `inserted_since_certification`, `recertify_recommended`, `pending`,
`recertify_scheduled_at`, `last_recertification_failure`, `background_recertification`, `handler_symbol`, `stored_reason`, `breakglass_marker`. `pg_cuvs_cover_recertify(index regclass) -> jsonb`:
`result` is `done`, `not_applicable`, `deferred`, `failed`, `skipped` or `abandoned`, with `detail`. `pg_cuvs_cover_breakglass()`
is the emergency action when the package has to go back to the older library while the SQL stays at 0.9.3 (superuser; see
[rollback-and-cleanup](playbooks/rollback-and-cleanup.md)). `pg_cuvs_cover_invalidate_all()` is called by the
`0.9.3--0.9.4` and `0.9.4--0.9.3` scripts and is not for direct use.

**Measured cost** (CPU container, PostgreSQL 16.15, pgvector 0.8.7; one sample per cell unless stated):

| What | Value |
|---|---|
| Read latency, 100,000 x 96, warm, 200 queries x 7 repeats, same index file merged vs ANN alone, p95 ratio | 1.03 at 30 ledger keys (0.03%), 1.04 at 300 (0.3%), 1.47 at 3,000 (3%, +1.87 ms); an independent run on a loaded host gave 1.11 to 1.42 |
| One recertification (idle, `pg_cuvs_cover_recertify`) | 0.09 s at 100,000 rows; 0.71 s at 500,000 x 96, m = 32 (the walk is 0.70 s of it; the index file is 434 MiB) |
| Exclusive cover lock of one recertification, 500,000 x 96 (`phase1_lock_us`, `phase3_lock_us` in the answer) | phase 1 0.14 ms, phase 3 0.01 ms; with a ledger of 25,099 keys (5 percent) 0.89 ms and 0.57 ms, because phase 1 reads the whole chain under the lock; with two sessions inserting in a loop 0.03 and 0.05 ms, and the longest insert statement of that time was 186.6 ms against a median of 174.1 ms before it |
| Insert, 100,000 x 96, server CPU per row | within measurement noise of the plain pgvector index (ratio 0.97 to 1.00) |
| Rows cut off by later inserts (not covered until the next recertification), random vectors, 300,000 x 96, product graph (metapage m = 32), +100% inserted | 8 rows (0.0027%); the same size with stock m = 16 on 100,000 rows gave 0.24 to 0.29% |
| The same on a strongly clustered table (20,000 x 8, 50 clusters, noise 0.05, m = 32, ef_construction = 64, four inserting sessions, six runs of each kind), +75% and +220% inserted | twelve runs of each kind, two measurements (the repository's tool and the review): product 0 to 278 and 0 to 278 rows of the 20,000 (0 to 1.4%); pgvector alone 0 to 136 and 0 to 296; the two kinds are not told apart |

The metapage `m` of a pg_cuvs_hnsw index is 32 (CAGRA `graph_degree` 64 gives `M0` 64); the `m` reloption is informational.
Inserts prune neighbors with that `m` and with the `ef_construction` reloption (pgvector 0.8.7 `hnswinsert.c`).

### pgvector 1.0 default search behavior (HNSW and IVFFlat exports)

`pg_cuvs` inherits pgvector 1.0's default search settings for user queries rather than overriding them with `pg_cuvs`-specific GUCs or index options:

| Index / State | pgvector 0.8.x default | pgvector 1.0.x default (`pg_cuvs` behavior) | Restore 0.8.x behavior |
|---|---|---|---|
| `pg_cuvs_hnsw` user scan (`LEGACY`, `OFF`, or `CERTIFIED` with empty ledger) | `hnsw.iterative_scan = off` (stops after `hnsw.ef_search`) | Delegates to pgvector (`src/cuvs_hnsw_scan.c:249-253`); inherits `hnsw.iterative_scan = strict_order` (resumes scan up to `hnsw.max_scan_tuples`, default 20,000, for filtered `LIMIT` queries) | `SET hnsw.iterative_scan = off;` or `ALTER DATABASE <db> SET hnsw.iterative_scan = off;` |
| `pg_cuvs_hnsw` internal scans (`cover_build_merge`, `cover_rescan` in merge mode, `cuvs_cover_insert_searchable`) | `hnsw.iterative_scan = off` | Temporarily pins `hnsw.iterative_scan = off` inside a nested GUC frame (`GUC_ACTION_SAVE` + `AtEOXact_GUC`, `src/cuvs_hnsw_scan.c:21-47,297,311,371,379`, `src/cuvs_cover_verify.c:51,72`), unconditionally restoring the caller's session GUC | Internal isolation only; caller session GUC is never modified |
| `pg_cuvs_hnsw` user scan (`CERTIFIED` or `LOST(vacuum)` with **non-empty ledger**, `ledger_keys >= 1`) | May under-fill filtered `LIMIT` queries | **Known limitation:** `merge_mode` drains the HNSW graph with internal `hnsw.iterative_scan = off` before merging ledger keys, so low-selectivity filtered `LIMIT` queries can return fewer rows than native pgvector 1.0 `strict_order` while `ledger_keys >= 1` | Run `SELECT pg_cuvs_cover_recertify('idx');` or `REINDEX INDEX idx;` and verify `pg_cuvs_hnsw_cover_status('idx')->>'ledger_keys' = '0'` (recertification can still retain keys for live rows unreachable from the entry point or inserted while it runs) |
| `pg_cuvs_build_ivfflat` exported index (`pg_am.amname = 'ivfflat'`) | `ivfflat.probes = 1` | Standard native pgvector `ivfflat` index (`src/ivfflat_export.c:586-916`, no `pg_cuvs` scan hook); inherits `ivfflat.probes = -1`, which probes `round(sqrt(lists))` lists (for example, `lists = 1000` probes 32 lists instead of 1) | `SET ivfflat.probes = 1;` (or desired explicit count) or `ALTER DATABASE <db> SET ivfflat.probes = 1;` |

- **IVFFlat recall and latency impact on pgvector 1.0**: because `ivfflat.probes` defaults to `-1` (`round(sqrt(lists))`) instead of `1`, queries that do not explicitly set `ivfflat.probes` probe more inverted lists (for `lists = 1000`, 32 lists instead of 1), which generally increases recall and scan latency depending on the workload and data distribution, and may switch small tables to `Seq Scan` due to pgvector 1.0's higher startup cost estimate. Workloads that already set `ivfflat.probes` explicitly are unaffected.
- **Cover merge filter under-fill**: on a `CERTIFIED` `pg_cuvs_hnsw` index, low-selectivity filtered `LIMIT` queries fill via pgvector 1.0 `strict_order` only when `ledger_keys = 0` (`pg_cuvs_hnsw_cover_status(index)->>'ledger_keys'`), and can under-fill while `ledger_keys >= 1` because `cover_build_merge` pins `hnsw.iterative_scan = off` to avoid draining up to 20,000 tuples on every unfiltered query. A successful `pg_cuvs_cover_recertify('idx')` does not guarantee an empty ledger — it retains keys for live rows unreachable from the graph entry point and for rows inserted while the walk runs (`src/cuvs_cover_recert.c:4-16,1055-1078`). Delegated `strict_order` scanning resumes only after verifying `ledger_keys = 0` (for example after `pg_cuvs_cover_recertify('idx')` with no unreachable or concurrent rows, or after `REINDEX INDEX idx`).

**Not verified.** GPU-built indexes over existing rows (the CPU environment has no CAGRA daemon), including
`certify_after_build` failing and `CREATE/REINDEX INDEX CONCURRENTLY` over rows; read latency at 1M rows and above, at 768
dimensions and with a cold cache; the exposure to cut-off rows on strongly clustered data of other shapes than the one table measured, and on graphs converted from a CAGRA graph; several databases requesting recertification at once; a server shutdown while a worker runs; `SIGTERM` during a
walk (the worker looks at it between looks); one backend `SIGBUS` seen once on a table of identical vectors that three
attempts could not reproduce; a slow start of the server seen now and then under load (not reproduced, cause not established); recertification time above 500,000 rows (a 1,000,000-row build in the 5.9 GB test VM ended
when the server was shut down immediately during the index build, cause not established, so the walk time at that size is not measured; 0.11 s at 100,000 and 0.70 s at 500,000 rows says it grows about with the row count, which is a trend and not a measurement).
