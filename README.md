# pg_cuvs

> **PostgreSQL decides. The GPU proposes candidates.**

[Reference](docs/reference.md) · [Architecture](ARCHITECTURE.md) · [Benchmarks](BENCHMARK.md) · [Roadmap](ROADMAP.md) · [Install](#install)

GPU-accelerated vector search for PostgreSQL via NVIDIA cuVS: a heterogeneous acceleration path that keeps Postgres as the control plane.
It is **built on** [pgvector](https://github.com/pgvector/pgvector) and [RAPIDS cuVS](https://github.com/rapidsai/cuvs).

```sql
-- No query changes required. pg_cuvs accelerates this transparently.
SELECT * FROM items ORDER BY embedding <=> $1 LIMIT 10;
```

The GPU acts as a **candidate generator**: it returns the top-K TID candidates and distances, and PostgreSQL handles heap access, visibility checks, joins, and filters as usual.

![How pg_cuvs connects PostgreSQL backends to a GPU sidecar daemon](docs/assets/pg-cuvs-overview.svg)

> **Release status.** Current extension version: **0.9.6** (in development on `main`). The latest
> release is [v0.9.4](https://github.com/pg-cuvs/pg_cuvs/releases/tag/v0.9.4). This overview is not
> re-verified against every commit: for current behavior, the code, [`docs/reference.md`](docs/reference.md)
> and [`ARCHITECTURE.md`](ARCHITECTURE.md) take precedence. Historical GPU measurements below retain
> their original versions and are not a validation run of this HEAD.

> **What a green CI badge means.** It means the **CPU-reference** suite passed. It does **not** mean
> GPU kernels or approximate recall were verified. Those are the on-demand Tier 2 run
> (see [CI / testing](#ci--testing)).

## Philosophy

pg_cuvs is **not** a replacement for pgvector. It is a GPU acceleration layer that sits on top of pgvector's interface. SQL syntax, transaction semantics, MVCC, and planner decisions remain entirely within PostgreSQL.

What pg_cuvs does not have:

- no new query language: all four index types expose pgvector's `vector <->` / `<=>` / `<#>` operator interface
- no CUDA context in every backend: a sidecar daemon shares GPU resources across sessions, so each PostgreSQL backend stays an ordinary process
- no second source of truth: the GPU returns TID candidates and distances, and PostgreSQL still owns heap access, visibility, joins, and filters

Because the GPU is only a candidate generator, the effort goes into saying plainly what happened:

- **Failure is stated, not hidden.** New plans can choose a CPU index or SeqScan when the GPU path is unavailable.
  If the daemon fails after a GPU scan has been planned, that statement raises an
  error; it does not switch executor nodes in place. Roll back a failed transaction
  before retrying. See [failure and recovery](docs/playbooks/daemon-restart-recovery.md).
- **The route is not decided by table size alone.** Query shape, filters, available
  indexes, hardware profile, and freshness gates also matter. Check `EXPLAIN` for
  the selected path. The index-scan candidate budget is `cuvs.k` (default 100),
  independent of SQL `LIMIT`; size it for the requested result count and filtering.
- **Evidence is labeled with its conditions.** Benchmark figures carry their dataset, hardware, and extension version.
  Historical GPU checks do not certify every later change, and a CPU-reference CI pass is not a GPU verification.
- **Serving can stay on the CPU.** For on-prem or private RAG systems, this is useful even when search serving stays on CPU. These deployments often already run GPU servers for embedding models, rerankers, or batch embedding jobs. pg_cuvs can reuse that nearby GPU pool for slow index build/rebuild windows, while keeping the online serving path as ordinary PostgreSQL + pgvector HNSW.

It supports two complementary modes:

- **GPU search tier**: use resident CAGRA, flat brute-force, or compressed IVF-PQ indexes as GPU candidate generators.
- **GPU build accelerator tier**: use nearby GPUs to build indexes quickly, then convert the result into a standard pgvector HNSW index (`USING pg_cuvs_hnsw`) and serve queries on CPU.

## TL;DR

Pick the path from the situation, then verify with `EXPLAIN` and your own embeddings.

| Scenario | Recommended path | Notes |
|----------|-----------------|-------|
| N < 10K, any dim | pgvector HNSW | IPC + daemon round-trip overhead exceeds GPU search benefit |
| N 100K–10M, VRAM fits index | pg_cuvs CAGRA (GPU search) | Hot tier, low latency; crossover vs pgvector appears around N≈50K (synthetic clustered data; verify with your embedding distribution) |
| Fast build/rebuild needed, CPU serving preferred | CAGRA build + `USING pg_cuvs_hnsw` | ~2× faster than pgvector native build on real embeddings (1M×1024, end-to-end); much higher on synthetic random data (1M×384, pgvector's HNSW worst case). Serves as standard pgvector HNSW afterward |
| On-prem RAG, embedding GPU pool already available | Reuse GPU for batch index build via the GPU Build Accelerator: the HNSW export path (GPU CAGRA build → pgvector-servable HNSW) | GPU pool not idle; online search stays on pgvector HNSW CPU path |
| Larger-than-VRAM / billion-scale / NVMe cold tier | pgvectorscale DiskANN or VectorChord | the pg_cuvs DiskANN path is a no-go in cuVS 26.04; revisit when demand is confirmed |
| Multi-GPU placement within one daemon | Legacy pg_cuvs CAGRA with `shard_count` | Measure recall and latency at the intended shard count; neither changes monotonically |

## Quick start

### Install

For a disposable Ubuntu GPU development VM, follow
[the bootstrap guide](infra/brev/README.md). It installs PostgreSQL, the extension,
the daemon, and a systemd unit. It changes host packages and PostgreSQL settings;
use the manual path below for an existing installation.

The following manual example assumes PG16 and its development headers,
pgvector, the selected CUDA/cuVS SDK, and compiler dependencies are already
installed, with the SDK environment active and PG16's `pg_config` on `PATH`.
New single-GPU CAGRA indexes use PostgreSQL page storage and WAL by default.
The default native build needs the fold headers that match the installed cuVS SDK.

```bash
# Install BOTH artifacts. `make install` alone does not install the daemon.
export CUVS_BETA3A_SDK_SOURCE="$(scripts/fetch-cuvs-fold-source.sh "$HOME/.cache/pg_cuvs/cuvs-fold-src")"
make
make server
sudo -E make install install-server

# Example persistent directory shared by the postgres backend and daemon.
sudo install -d -o postgres -g postgres -m 0750 /var/lib/postgresql/cuvs_indexes
```

Pass `PGCUVS_BETA3A_GPU_FOLD=0` to all build and install commands to keep
page storage without native folding. Use `CUVS_PAGE_FORMAT=0` for a legacy-only
build, including creation of sharded indexes. An existing legacy index keeps
its format until rebuilt. A legacy-only build refuses to open a page-format
index, so keep a page-capable build when rolling back a cluster that has one.

Add `pg_cuvs` to the existing `shared_preload_libraries` list in
`postgresql.conf` and set matching paths. Preserve other preload entries:

```conf
shared_preload_libraries = 'pg_cuvs'  # append to existing entries, if any
cuvs.socket_path = '/var/run/postgresql/.s.pg_cuvs'
cuvs.index_dir = '/var/lib/postgresql/cuvs_indexes'
```

Restart PostgreSQL using the installation's service manager (on the example
Debian/Ubuntu PG16 cluster: `sudo systemctl restart postgresql@16-main`).
Preload is required before loading the extension because it registers startup
settings and the compaction worker. In a separate terminal, start a daemon
under the same OS user for this example:

```bash
sudo -u postgres "$(pg_config --bindir)/pg_cuvs_server" \
    --socket /var/run/postgresql/.s.pg_cuvs \
    --index-dir /var/lib/postgresql/cuvs_indexes
```

The service environment must resolve the same SDK shared libraries used at
build time. Wait for the daemon's `listening on` message. A systemd unit is
created by the development bootstrap, not by `make install`; for a persistent
service and a separate daemon user, follow [deployment operations](design/ops-gpu-playbook.md),
including socket/directory access and `cuvs.daemon_uid`.

For page-format indexes, `--page-overlay-host-bytes N` caps the daemon's shared
host-memory budget for overlays. If omitted, startup uses one eighth of
`MemAvailable` bounded by the daemon's cgroup headroom, capped at 8 GiB.
An unavailable memory reading yields a zero budget. Explicit `0` disables
overlay allocation, and an explicit positive value sets the byte limit.
Startup does not reserve memory for this budget.

In a native A100 test, the daemon chose about 114 MiB under a 1 GiB cgroup
limit and 498 MiB under a 4 GiB limit, with a successful GPU query and no
OOM events in either case. In a two-graph pressure test, the daemon refused
the request that exceeded the shared budget. The affected SQL search used
the exact heap path, and both graphs stayed resident. See the
[daemon flag reference](docs/reference.md).

In the target database, as an extension-installing role:

```sql
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION pg_cuvs;
SELECT extversion FROM pg_extension WHERE extname = 'pg_cuvs'; -- 0.9.6
```

Existing installations use the [upgrade playbook](docs/playbooks/release-upgrade.md)
to co-deploy both binaries and run `ALTER EXTENSION pg_cuvs UPDATE`.

### Compatibility and requirements

The repository targets **Linux and PostgreSQL 16**. Its automated development
bootstrap uses Ubuntu 22.04, PG16 development headers, pgvector, Conda
`libcuvs=26.04`, and `cuda-version=12.4`; see
[the bootstrap and its assumptions](infra/brev/README.md). These are recipe
inputs, not a tested minimum-version matrix for every GPU and driver.

- Install pgvector **0.7.0 or newer**: current extension SQL creates `halfvec`
  opclasses, so the type is required even when queries only use `vector`.
- The HNSW exporter depends on pgvector's HNSW page format and opclass support
  functions. Validate upgrades against the [HNSW build contract](docs/hnsw-build-options.md).
- HNSW/ACE paths that require SDK patches use the separately pinned
  [patched cuVS recipe](infra/cuvs-patches/README.md), including patches 0001–0004, 0006 and 0007.
  That recipe requires CMake 3.30.4+, Ninja, and nvcc 12.9 or 13.1 with matching
  RAPIDS dependencies. The CUDA 12.4 development bootstrap does not install that
  patched SDK. Use the SDK's link settings.
  `CUVS_SDK_SOURCE_INCLUDE` is optional and nothing in `infra/` sets it: pass the
  `cpp/src` of the patched source tree (the one the recipe builds, or the output of
  `scripts/prepare-patched-cuvs-source.sh`) and the ACE receipt records and verifies
  the effective partition count. Without it ACE still builds on the patched SDK, the
  receipt records the requested count and says the effective count is not guaranteed,
  and `CREATE INDEX` raises a NOTICE; see [HNSW build options](docs/hnsw-build-options.md).
- Deploy the extension and daemon from the same revision: global IPC protocol
  v7 and HNSW op-23 payload v6 are separate compatibility checks.

## Use cases

### 1. GPU search with a resident index

Run this in a fresh test schema after installation. The small corpus demonstrates
syntax and result visibility; it is not a performance or GPU-routing benchmark.

```sql
CREATE TABLE items (id bigint PRIMARY KEY, embedding vector(3));
INSERT INTO items VALUES (1, '[1,0,0]'), (2, '[0,1,0]'), (3, '[0,0,1]');

CREATE INDEX items_cagra ON items USING cagra (embedding vector_l2_ops);
SELECT id FROM items ORDER BY embedding <-> '[1,0,0]'::vector LIMIT 2;
EXPLAIN SELECT id FROM items ORDER BY embedding <-> '[1,0,0]'::vector LIMIT 2;

-- Alternative index: exhaustive BF, with no graph build.
-- float16 is an optional space/precision tradeoff, not a recall=1 promise
-- against the original float32 vectors.
CREATE INDEX items_flat ON items USING flat (embedding vector_l2_ops)
    WITH (precision='float32');

-- Batch API takes the TABLE, returns candidate ctids, and needs a heap join
-- for MVCC-visible rows. Explicit k is independent of cuvs.k here.
-- The ctid join silently drops HOT-updated rows (an UPDATE that changes no
-- indexed column, such as a metadata column, and fits in the same heap page):
-- the function returns the root TID of the HOT chain, which matches no visible
-- row. VACUUM, REINDEX and pg_cuvs_compact do not bring the row back (#243).
-- On a table that receives UPDATEs, use the ORDER BY ... LIMIT form below.
SELECT b.query_idx, t.id, b.distance
FROM pg_cuvs_batch_search(
    'items'::regclass,
    ARRAY['[1,0,0]'::vector, '[0,1,0]'::vector], 2
) b
JOIN items t ON t.ctid = b.ctid
ORDER BY b.query_idx, b.distance;

-- Several queries as index scans, one per query; the executor follows HOT
-- chains. query_idx starts at 1 here (0 in pg_cuvs_batch_search), and distance
-- is the L2 of <->, not the squared L2 that pg_cuvs_batch_search returns.
-- On a small table the planner can choose a sequential scan; check EXPLAIN.
SELECT q.query_idx, r.id, r.distance
FROM unnest(ARRAY['[1,0,0]'::vector, '[0,1,0]'::vector])
     WITH ORDINALITY AS q(v, query_idx)
CROSS JOIN LATERAL (
    SELECT t.id, t.embedding <-> q.v AS distance
    FROM items t
    ORDER BY t.embedding <-> q.v
    LIMIT 2
) r
ORDER BY q.query_idx, r.distance;

SELECT index_name, search_count, avg_latency_us,
       p50_latency_us, p95_latency_us, search_mode
FROM pg_stat_gpu_search;
```

`pg_stat_gpu_search` can be empty while the daemon is unavailable. Histogram
latencies describe daemon searches, not complete SQL statement latency.
`pg_cuvs_memory_status()` and `pg_cuvs_build_status()` expose memory/admission
and in-flight build information; administrative functions require the privileges
listed in the [reference](docs/reference.md).

For GPU index scans, tune the candidate budget before a query:

```sql
SET cuvs.k = 200;
-- CPU serving via an existing CPU index or SeqScan:
SET enable_cuvs = off;
RESET enable_cuvs;
```

### 2. Build on the GPU, serve on the CPU (HNSW export)

```sql
-- The table must already contain vectors; see the runnable example in use case 1.
-- A heap build spools a private corpus, asks the daemon for a temporary HNSW
-- file, and imports it into PostgreSQL index pages. No persistent CAGRA source
-- index is created. `auto` can select a resident or ACE-disk build route.
CREATE INDEX my_hnsw ON items USING pg_cuvs_hnsw (embedding vector_l2_ops);

-- Serve queries via standard pgvector HNSW on CPU (GPU not required).
SELECT * FROM items ORDER BY embedding <-> $1 LIMIT 10;

-- To ALSO keep a CAGRA index for GPU search, build it first and reuse it as the
-- source: one GPU build then powers both indexes (no second build):
CREATE INDEX my_cagra  ON items USING cagra (embedding vector_l2_ops);
CREATE INDEX my_hnsw2  ON items USING pg_cuvs_hnsw (embedding vector_l2_ops)
    WITH (source = 'my_cagra', mode = 'nsw');

-- Inspect the stored route/settings of the heap-built index.
SELECT pg_cuvs_hnsw_build_info('my_hnsw'::regclass);
```

See [HNSW build options](docs/hnsw-build-options.md) for `build_algo`,
`ef_construction`, disk and host budgets, precision guards, and SDK requirements.

> The older `SELECT pg_cuvs_import_hnsw(cagra, hnsw)` two-step form (create an
> empty `USING hnsw` target, then import) is removed. `pg_cuvs_build_hnsw(cagra,
> mode)` still works but is deprecated in favor of the DDL above.

#### Explicit exact scans for `pg_cuvs_hnsw`

`SET cuvs.hnsw_exact_scan = on` makes ordered `pg_cuvs_hnsw` scans return exact results
over the visible heap rows, including rows the approximate graph cannot reach. It is off by
default, reads the whole heap and stops with an error instead of returning approximate rows.
See [docs/reference.md](docs/reference.md#explicit-exact-scans-for-pg_cuvs_hnsw-203).

#### Cover guarantee for `pg_cuvs_hnsw` (0.9.3)

New `pg_cuvs_hnsw` indexes keep a ledger of rows the graph may miss. A search merges the graph's answers with the ledger and ranks them
exactly, so rows the graph could not reach at the last certification, and every row inserted after it, are always candidates. A row that a later
insert cuts off from the graph is outside the guarantee until the next recertification, which runs in the background when the keys written since
the last one pass 5 percent of the rows it covered (how many rows that is depends on the graph and the data; the measured ranges are in the reference). This bounds the loss of rows in #203; it does not make the approximate graph exact, and
GPU-built indexes over existing rows are not yet verified. See [docs/reference.md](docs/reference.md#cover-guarantee-for-pg_cuvs_hnsw-203-extension-093).

### 3. On-prem RAG with a GPU pool you already have

On-prem and private RAG deployments often already run GPU servers for embedding models, rerankers, or batch embedding jobs.
Use the build accelerator in use case 2 to reuse that pool for the slow build and rebuild windows,
and keep the online serving path as ordinary PostgreSQL + pgvector HNSW. Online search stays on the pgvector HNSW CPU path.

### 4. Multi-GPU sharding

Choose sharding at CAGRA build time using the [reference](docs/reference.md); changing `cuvs.shard_count`
does not repartition an already built index. Measure recall and latency at the intended shard count; neither
changes monotonically.

### 5. Serving without the daemon

`cuvs.cpu_hnsw_fallback=on` selects a CPU **sidecar** through the running daemon
when that sidecar exists. To serve without the daemon, build a
`USING pg_cuvs_hnsw` index instead.

### 6. Memory behavior during builds

CAGRA build and compaction norm checks use the daemon's RMM allocator for GPU
reduction scratch on the request stream. See [memory accounting](docs/reference.md#rmm-quota-and-memory-accounting)
for the pool quota and allocations outside it. If compaction runs out of memory
with NN-descent or an auto builder, it retries once with IVF-PQ, using fp32
distances when required by the data bound; the daemon log and SQL NOTICE
record the retry result.

## Reference

### Index types

| Index | Storage | Use Case |
|-------|---------|----------|
| `USING cagra` | GPU VRAM | Approximate NN, low latency (~2.9 ms p50 end-to-end at 1M×1024 real; ~1.5 ms at 384-dim), hot data, fits in GPU VRAM |
| `USING flat` | GPU VRAM (`.vectors` and TID map, no graph) | Exhaustive GPU brute-force for read-heavy corpora; float16 storage can change ranking relative to float32 |
| `USING ivfpq` | GPU VRAM (compressed) | Approximate NN, 10–100x VRAM savings vs cagra via product quantization |
| `USING pg_cuvs_hnsw` (built from heap, or reuses a `USING cagra` source) | GPU build / CPU serve | Faster GPU-accelerated build (~2× vs pgvector on real embeddings, higher on synthetic), then served by pgvector HNSW on CPU |

> **DiskANN/NVMe cold tier**: spike completed, no-go for now. The cuVS PQFlash
> API is unstable in cuVS 26.04 and DiskANN at 50M×384 timed out at 2 GB cache.
> Revisit when demand for billion-scale is confirmed. See `design/spikes/3b-diskann-decision.md`.

All four AMs expose pgvector's `vector <->` / `<=>` / `<#>` operator interface;
`pg_cuvs_hnsw` also supports `halfvec`, and `pg_cuvs_build_ivfflat()` exports standard
pgvector `ivfflat` indexes for `vector`, `halfvec`, and `bit`. The planner compares available paths using
a cost model that accounts for IPC overhead, GPU kernel cost, and data transfer:

```
Cost_total = Cost_IPC + Cost_GPU_kernel + Cost_CPU_recheck
```

### Index MVCC, write support, and constraints

The table below reflects the actual behavior on `main` (`0.9.6`). Phase 1 MVCC covers single-GPU
CAGRA (page format, default since `0.9.4`) and the PostgreSQL-stored CPU-served exports
(`pg_cuvs_hnsw` and `pg_cuvs_build_ivfflat`). Sharded CAGRA and `ivfpq` reject writes rather
than silently dropping rows from search results; see [`docs/reference.md`](docs/reference.md) for
full details.

| Index type | `INSERT` / `UPDATE` / `DELETE` | `VACUUM` | Snapshot & rollback answers | Error (SQLSTATE) & HINT when locked / unsupported | Migration / alternative path |
|---|---|---|---|---|---|
| **CAGRA (page format)** *(default for new single-GPU `USING cagra`)* | Supported. Non-NULL `INSERT` and non-HOT `UPDATE` write WAL-logged pending pages folded into the GPU graph in the background; HOT `UPDATE` and `DELETE` work natively. | Supported. `ambulkdelete` records dead graph slots in WAL pages; `amvacuumcleanup` and `cuvs.compact_delete_ratio` rebuild live slots into new TID pages via one WAL record. | Full PostgreSQL WAL and MVCC. Scans merge resident graph + pending pages under the query snapshot with heap recheck; uncommitted/rolled-back writes stay hidden; rolled-back `CREATE INDEX`/`REINDEX` follows PG pages; partial recovery falls back to exact heap search when a snapshot cannot use it. | No write lock. `CREATE INDEX` with `cuvs.shard_count > 1` fails with `0A000` (`the experimental CAGRA page format is not sharded`; HINT: set `cuvs.shard_count` to `0` or `1`). Creating without preload or on a standby fails with `55000`. | Default writable MVCC path for single-GPU GPU search. |
| **CAGRA (legacy)** *(existing unsharded sidecars, or `CUVS_PAGE_FORMAT=0`)* | Supported. Non-NULL `INSERT` and non-HOT `UPDATE` flush heap WAL (`XLogFlush`), then `EXTEND` resident VRAM or append to `.delta` (marks stale if `cuvs.max_delta_rows <= 0` or cap hit); HOT `UPDATE` and `DELETE` work. | Supported. `ambulkdelete` records `.tombstone` entries and prunes dead `.delta` rows; `amvacuumcleanup` / `compact_delete_ratio` compacts the graph and removes the `.vectors` BF cache until `REINDEX`. | Heap recheck filters uncommitted/rolled-back rows (rolled-back inserts remain in `.delta`/graph until `VACUUM`). Eligible `LIMIT` scans refill shortlists on candidate loss. Transactional `REINDEX` restores prior sidecars on rollback, except savepoints / `PREPARE TRANSACTION`. Sidecars are outside PG WAL. | No normal write lock. Failed compact save/tombstone cleanup blocks extending `INSERT` with `40001`. Transactional `REINDEX` refuses savepoints and `PREPARE TRANSACTION` with `0A000`. | Run `REINDEX INDEX <name>` on a default (`CUVS_PAGE_FORMAT=1`) build to migrate to **CAGRA (page format)**. |
| **Sharded CAGRA** *(existing `.shards` legacy indexes; new creation needs `CUVS_PAGE_FORMAT=0`)* | **Write-locked (read-only for new rows).** `INSERT`, `COPY`, and non-HOT `UPDATE` fail. HOT `UPDATE`, `NULL`-vector `INSERT`, and `DELETE` work. | Records tombstones skipped on search; no in-place compaction (`NOTICE: pg_cuvs: sharded index "..." is not compacted`, HINT: `REINDEX INDEX ...`). | Heap MVCC recheck filters invisible/deleted rows across `.shards` + tombstones. Transactional `REINDEX` publishes immutable `.generations/g<relfilenode>` and restores prior shards on rollback (no savepoints / `PREPARE TRANSACTION`). Sidecars are outside PG WAL. | Write lock: **`0A000`** `pg_cuvs: sharded index "..." does not accept new rows`; **HINT**: `To write to the table, rebuild the index as a single-GPU CAGRA index: SET cuvs.shard_count = 1; REINDEX INDEX <name>;`. Also `0A000` on filtered GPU search (`cuvs_filtered_knn` with TID list / `CuvsFilteredScan`), `pg_cuvs_hnsw` `source`, and `shard_count > 1` on page-format builds. | `SET cuvs.shard_count = 1; REINDEX INDEX <name>;` for a writable single-GPU CAGRA index, or table partitioning with one single-GPU CAGRA index per partition. |
| **mg (replicated)** *(multi-GPU replicated serving)* | **Not yet in `main` (`0.9.6`).** Planned as write-locked (read-only) until multi-GPU MVCC is added. | Not yet in `main`. | Not yet in `main` (planned as derived multi-GPU replicas outside PG WAL). | Not yet in `main` (planned `0A000` with explicit DETAIL/HINT on unsupported paths, matching sharded CAGRA and `ivfpq`). | Use single-GPU **CAGRA (page format)** for writable GPU search, or **`pg_cuvs_hnsw`** / **exported IVFFlat** for CPU-served MVCC indexes. |
| **IVF-PQ (`USING ivfpq`)** | **Write-locked (read-only).** Every `INSERT`, `COPY`, and non-HOT `UPDATE` reaching the index fails, including `NULL`-vector inserts and empty indexes. HOT `UPDATE`, rows failing a partial-index predicate, and `DELETE` work. | Records tombstones; no in-place compaction (`NOTICE: pg_cuvs: IVF-PQ index "..." is not compacted`, HINT: `REINDEX INDEX ...`). A rebuild can leave an older `.tombstone` sidecar; verify search results after rebuilding. | Heap MVCC recheck filters invisible/deleted rows. Rolled-back writes modify no artifacts because `ivfpq_aminsert` aborts up front. Rolled-back `REINDEX` is not transactionally restored (build identity mismatches → scans fall back to heap until next committed `REINDEX`). Sidecars are outside PG WAL. | Write lock: **`0A000`** `pg_cuvs: IVF-PQ index "..." does not accept new rows`; **HINT**: `Use REINDEX INDEX <schema>.<name> to rebuild from existing rows. To enable writes, replace the index with a single-GPU CAGRA index, or export a writable pgvector IVFFlat index with pg_cuvs_build_ivfflat().`. Also `0A000` on `cuvs_filtered_knn` and `pg_cuvs_hnsw` `source`. | Load rows before `CREATE INDEX`; for writable GPU search replace with single-GPU **CAGRA (page format)**; for compressed writable CPU-served search use **`pg_cuvs_build_ivfflat()`** (`vector` / `halfvec` / `bit`). |
| **Flat (`USING flat`)** | Supported. Non-NULL `INSERT` and non-HOT `UPDATE` flush heap WAL (`XLogFlush`) then append to `.delta` (no `EXTEND`; marks stale if `cuvs.max_delta_rows <= 0` or cap hit); HOT `UPDATE` and `DELETE` work. | `ambulkdelete` records `.tombstone` entries and prunes dead `.delta` rows; no in-place compaction (CAGRA-only), so tombstones stay filtered on search until `REINDEX`. | Heap MVCC recheck enforces snapshot visibility across `.vectors`, `.delta`, and `.tombstone`. Rolled-back inserts remain in `.delta` until `VACUUM`; rolled-back `REINDEX` is not restored (falls back to heap until next committed `REINDEX`). `float16` storage can reorder ties vs `float32`. Sidecars are outside PG WAL. | No write lock. Unordered scans and `NULL` query vectors raise `0A000`. | Use **CAGRA (page format)** for WAL-backed GPU search, `cuvs.gpu_bruteforce = on` (`CuvsTransientBF`) for always-fresh no-index exact GPU scans, or `REINDEX INDEX` to clear `.delta`/`.tombstone`. |
| **`pg_cuvs_hnsw` (`USING pg_cuvs_hnsw`)** | Supported. GPU builds the graph and writes WAL-logged pgvector HNSW pages; subsequent `INSERT`, `UPDATE`, and `DELETE` run through pgvector HNSW plus the WAL-logged cover ledger. | Supported. `ambulkdelete` marks the cover state `LOST (vacuum)` and runs pgvector vacuum; `amvacuumcleanup` (and the background recertification worker) recertify the cover ledger. | Full PostgreSQL WAL, MVCC, and rollback (native PG pages + heap recheck). Cover merge keeps reachable and newly inserted rows as candidates; `SET cuvs.hnsw_exact_scan = on` enforces exact heap-ranked answers. | No write lock. Building from a sharded CAGRA or IVF-PQ `source` fails with `0A000` (HINT: single-GPU CAGRA source). Exact/protected plans that retain an unsafe index path fail with `0A000`. | Writable CPU-served path with GPU-accelerated builds; no GPU daemon required for serving or physical replication. |
| **Exported IVFFlat (`pg_cuvs_build_ivfflat`)** | Supported. GPU trains IVF clusters and writes a standard WAL-logged `pgvector` `ivfflat` index; all post-build `INSERT`, `UPDATE`, and `DELETE` are handled directly by `pgvector`. | Supported directly by `pgvector`'s `ivfflat` vacuum. | Full PostgreSQL WAL, MVCC, snapshot isolation, and rollback (standard `pgvector` `ivfflat` index). | No write lock. At build time, unsupported `pgvector` versions (outside `0.7.x`–`0.8.x` on `main`), unsupported opclasses, or system columns fail with `0A000`; mixed dimensions fail with `22000`. | Short-term writable migration path for **IVF-PQ** (`vector`, `halfvec`, or `bit` via `bit_hamming_ops`); serves on CPU with full PostgreSQL MVCC and replication. |

### Feature support

| Feature | Status | Verified on |
|---------|--------|-------------|
| CAGRA GPU search | Implemented; historical GPU evidence | A100 VM, MIG, multi-GPU |
| Exhaustive GPU brute-force (`USING flat`) | Implemented; historical GPU evidence | A100 VM, installcheck 31/31 at introduction, restart test (ADR-073) |
| GPU Build Accelerator (`USING pg_cuvs_hnsw`) | Implemented; route-specific validation required | Historical 1M×384 export; current [build options and SDK requirements](docs/hnsw-build-options.md) |
| Multi-GPU sharding (`shard_count`) | Implemented; historical GPU evidence | 2×A100, shard_count=1/2 |
| MIG (Multi-Instance GPU) | Historical deployment evidence | `CUDA_VISIBLE_DEVICES=MIG-uuid` |
| GCS snapshot restore | Implemented; historical round-trip evidence | [Snapshot operations](docs/playbooks/gcs-snapshot-ops.md) |
| CPU HNSW sidecar (`cuvs.cpu_hnsw_fallback`) | Implemented; requires a live daemon and sidecar | Distinct from the daemon-independent `pg_cuvs_hnsw` index |
| DiskANN / NVMe cold tier | Deferred (no-go) | cuVS 26.04 PQFlash API unstable; see `design/spikes/3b-diskann-decision.md` |

### Current status

The capabilities below are implemented. Original VM checks used GCP
(NVIDIA A100-40GB × 2, PostgreSQL 16); current release gaps are tracked in
[ROADMAP.md](ROADMAP.md), and those old checks do not certify every later change:

- [x] PostgreSQL C extension with C++ wrapper (resolves `float4` type collision between PG and CUDA headers)
- [x] CAGRA index build + GPU search via cuVS `cuvs::neighbors::cagra`
- [x] pgvector `vector` type as native input; operator classes for L2 (`<->`), Cosine (`<=>`), Inner Product (`<#>`)
- [x] Index Access Method handler (`cuvsamhandler`) registered with PostgreSQL planner
- [x] Hardware-anchored cost model (ADR-075): the daemon probes the deployment's GPU/CPU/IPC at boot and the planner costs GPU vs seqscan in real units (`κ = cpu_operator_cost·cpu_dist_tput/dim`); falls back to the legacy `startup_cost=1000` constants when unprobed or `cuvs.enable_phys_cost=off`
- [x] `enable_cuvs`, `cuvs.cpu_hnsw_fallback` GUCs for runtime GPU toggle and CPU fallback
- [x] `pg_stat_gpu_search`: per-index search/error counts, latency histograms, freshness, and mode; recall and build time require separate measurements
- [x] `CREATE INDEX ... USING pg_cuvs_hnsw`: heap builds use private disk-backed build/export files, or reuse a `USING cagra` source; the resulting PostgreSQL index serves through pgvector on CPU
- [x] Admission diagnostics and memory controls: `pg_cuvs_last_rejection()`, `pg_cuvs_memory_status()`, `pg_cuvs_build_status()`, and index load/unload/pin controls; see the [reference](docs/reference.md)
- [x] Multi-GPU sharding (`shard_count`), GCS snapshot restore
- [x] MIG verified (no code changes needed)

### Known limitations

| Limitation | Operational consequence |
|------------|-------------------------|
| GPU scans can fail after planning | Daemon loss, OOM, and stale replies raise errors; retry after rollback and verify the new plan. `enable_cuvs=off` disables the GPU planner path. |
| Stale delivery remains best-effort (#202) | A daemon outage can lose the stale marker. Delta and tombstone files share the `cuvs.max_delta_rows` limit. A normal VACUUM can hit it; increasing the limit does not clear an existing stale marker. See [write-path recovery](docs/playbooks/drop-and-write-path-diagnosis.md). |
| Sharded CAGRA indexes are read-only | INSERT, COPY and non-HOT UPDATE stop with `0A000` while a sharded index exists on the table. To write to the table, rebuild the index as a single-GPU CAGRA index (`SET cuvs.shard_count = 1; REINDEX INDEX ...`). See [sharding](docs/reference.md#sharding-multi-gpu). |
| IVF-PQ indexes are read-only | INSERT, COPY and non-HOT UPDATE that reach the index stop with `0A000` (including `NULL`-vector inserts). Load rows before creating the IVF-PQ index, replace it with a single-GPU CAGRA index for writable GPU search, or use `pg_cuvs_build_ivfflat()` for a writable CPU-served pgvector IVFFlat index. See [index MVCC, write support, and constraints](#index-mvcc-write-support-and-constraints) and [index access methods](docs/reference.md#1-index-access-methods). |
| GPU sidecars are outside PostgreSQL WAL | Validate backup/restore and physical-replica procedures; do not infer artifact replication from catalog replication. |
| Memory admission is a preflight check | RMM quota, build estimates, and physical-free checks do not reserve memory against other processes or bound every SDK allocation. See [memory accounting](docs/reference.md#rmm-quota-and-memory-accounting). |
| HNSW layout and build resources | Export must fit PostgreSQL pages; disk space, host budget, SDK patches, and the selected build route matter. See [build options](docs/hnsw-build-options.md). |
| DiskANN/NVMe cold tier | Deferred; the historical spike does not provide a shipping DiskANN AM. |
| Multi-GPU and replica coverage | Historical runs cover particular hardware and workloads; validate the intended deployment and shard count. |

### Benchmarks

Benchmark results: the canonical dataset is **wiki_all_1M (1M×768, the cuvs-bench standard
dataset)**, end-to-end SQL, measured inside NVIDIA's cuvs-bench. In the four-algorithm
build-parameter sweep (one process, one index set, one file), at matched recall≥0.95
CAGRA is **~5.7× faster** than pgvector HNSW (580.5 vs 102.1 QPS) and builds its index
**~4.9× faster**; pgvector clears no point at recall 0.99 at any `m`×`ef_construction`
tested (see [`BENCHMARK.md` §2.1c](BENCHMARK.md); raw:
[`bench/results/pg_cuvsbench_98.csv`](bench/results/pg_cuvsbench_98.csv)). The earlier
~5.4× figure is a different run on a different host
([`pg_cuvsbench_wiki1m_brev.csv`](bench/results/pg_cuvsbench_wiki1m_brev.csv), §2.1b);
absolute QPS is host-specific, so the two are not a before/after of one measurement.

The table below is the **legacy** real-embedding run: **Cohere Wikipedia 1M×1024**
(A100-40GB, ext 0.5.0; raw:
[`bench/results/pg_cuvsbench_1m_legacy.csv`](bench/results/pg_cuvsbench_1m_legacy.csv)).
Its ratios (search ~4.5×, build ~2×) remain valid as a same-run comparison; it is kept
for provenance, not as the primary citation. **Known artifact caveat:** this CSV predates
#73/#75 and reports `index_bytes=0` for CAGRA; recall/QPS/latency/build-time fields are
unaffected, and the result must be read with the
[benchmark caveat](docs/experiments/benchmark-archive.md) and
[provenance ledger](bench/results/README.md).

| Path | Build | p50 @ recall≈0.99 | QPS | vs pgvector |
|------|------:|------------------:|----:|-------------|
| pgvector HNSW (CPU, native) | 237s | 12.8ms | 74 | baseline |
| pg_cuvs CAGRA (GPU search) | 62s† | 2.9ms | 340 | **search ~4.5×** |
| CAGRA build → pgvector HNSW (GPU build, CPU serve) | 120s | served as pgvector HNSW | — | **build ~2×** |

† The 62s CAGRA build produces a *GPU* index (a different artifact from a pgvector HNSW), so it is the setup cost of the GPU-search path, **not** a build-vs-pgvector claim. The apples-to-apples build win is the ~2× row: CAGRA build + conversion = 120s vs pgvector native 237s, both producing a pgvector HNSW index.

<details><summary>Synthetic worst-case (1M×384 random): pgvector's HNSW build stresses here; NOT representative of real embeddings</summary>

| Method | Build time | p50 latency | Recall@10 |
|--------|-----------|-------------|-----------|
| pgvector HNSW (native) | 918s | — | baseline |
| CAGRA build + HNSW conversion | 66s | 1.65ms | 1.0000* |
| pg_cuvs CAGRA search | 27s build | 1.65ms | 0.978** |

\* recall=1.0000 on synthetic random data (uniform distribution).  
\*\* 0.978 on synthetic clustered data (20 clusters, sigma=0.05).  
On synthetic **random** data pgvector's native HNSW build is pathologically slow (918s), which inflates the build ratio to ~13.9× — that is pgvector's worst case, not the real-embedding figure (~2×). The measured ratio therefore describes that synthetic workload; it does not establish data-independent GPU build cost.
</details>

See [`BENCHMARK.md`](BENCHMARK.md) for the latency decomposition and the current wiki_all_1M results, [`docs/experiments/benchmark-archive.md`](docs/experiments/benchmark-archive.md) for the full Cohere 1M×1024 Pareto and the pre-#80 filtered-search selectivity sweep, and `design/benchmarks/crossover-methodology.md` for crossover methodology.

### CI / testing

Two tiers (`design/ci-strategy.md`, ADR-067):

- **Tier 1: CPU reference (every PR, hosted, free).** The single GPU boundary
  (`src/cuvs_wrapper.h`) is replaced by an exact-kNN **CPU shim** (`make
  PGCUVS_CPU_SHIM=1`, zero CUDA), and the daemon + IPC + fail-closed +
  Tier-1 correctness regression subset runs against it. This catches the bug class that
  actually bites (IPC/struct drift, `search_mode` labeling, fail-closed rejects,
  manifest contract, recall) without a GPU.
- **Tier 2: real A100 (on demand).** GPU-kernel correctness, **approximate-recall
  regression**, and real VRAM/mempool behavior, run when explicitly triggered
  (not every PR).

> A green CI badge means the **CPU-reference** suite passed. It does **not** mean
> GPU kernels or approximate recall were verified. Those are the on-demand Tier 2 run.

### Roadmap

See [ROADMAP.md](ROADMAP.md) for remaining work and the trigger-based backlog. The full per-phase
build history (now frozen) is in [design/specs/phase-record.md](design/specs/phase-record.md). Some committed test-hardening work used its own "Phase 2/3/4/5" task labels; the table below refers only to the product roadmap.

| Milestone | Goal | Status |
|-----------|------|--------|
| Proof of Mechanism | PostgreSQL pipeline + sidecar CAGRA search | Done |
| Test & Ops Hardening | DDL durability, large-data benchmarks, GPU e2e, playbooks | Done |
| Single-node feature milestone | `pg_stat_gpu_search`, candidate-k/metric, write/staleness, large-build memory, tiered cache | Historical milestone; current stale and memory limitations above |
| Scale Out | pending-delta, snapshots, replicas, multi-GPU sharding, query optimization | Done (the DiskANN path is a **no-go**; see 3b-diskann-decision.md) |
| GPU Build Accelerator: HNSW export | CAGRA build → pgvector HNSW export (~2× faster build on real embeddings 1M×1024; 13× on synthetic 1M×384) | Done (VM E2E verified, MIG tested) |
| HNSW DDL export | `CREATE INDEX ... USING pg_cuvs_hnsw`: standard DDL for the build accelerator; `source` optional (private heap-build files) + metric pre-check | Done (VM E2E, installcheck 8/8) |
| Ops Playbooks | sizing guide, when-to-use, runbooks | Implemented procedures; deployment-specific verification remains |
| Release Hardening | compat matrix, known limitations, README, upgrade path | Active; see current release-readiness evidence in ROADMAP |

## How it works

pg_cuvs uses a **tightly coupled sidecar model** (PG-Strom style), not an in-process CUDA context per backend:

```
┌─────────────────────────────────────────────┐
│  PostgreSQL                                  │
│  ┌──────────┐   UDS + shared payloads        │
│  │ Backend 1│ ──────────────────────────┐    │
│  │ Backend 2│ ──────────────────────────┤    │
│  │ Backend N│ ──────────────────────────┤    │
│  └──────────┘                           │    │
│                                         ▼    │
│  ┌──────────────────────────────────────┐    │
│  │  pg_cuvs_server (GPU Service Daemon) │    │
│  │  - Per-device CUDA resources         │    │
│  │  - CAGRA/IVF index in VRAM           │    │
│  │  - Task queue + thread pool          │    │
│  └──────────────────────────────────────┘    │
└─────────────────────────────────────────────┘
```

Each PostgreSQL backend is a separate process. The sidecar shares GPU resources
across sessions, with per-device resources for multi-GPU operation, instead of
creating a CUDA context in every backend.

The planner compares the available paths with the cost model described in [Index types](#index-types).
Full current-state architecture: [ARCHITECTURE.md](ARCHITECTURE.md). User-facing surface
(GUCs, reloptions, functions, views): [docs/reference.md](docs/reference.md). How all the docs
fit together (current vs historical): [docs/doc-map.md](docs/doc-map.md).

## Documents

- **[docs/reference.md](docs/reference.md)**: current AM, GUC, SQL function, view and search-mode surface
- **[ARCHITECTURE.md](ARCHITECTURE.md)**: current process, IPC, lifecycle and failure boundaries
- **[docs/doc-map.md](docs/doc-map.md)**: how the documents fit together, current versus historical
- **[BENCHMARK.md](BENCHMARK.md)**: measured results only
- **[ROADMAP.md](ROADMAP.md)**: remaining work and release readiness
- **[docs/hnsw-build-options.md](docs/hnsw-build-options.md)**: the HNSW build contract and SDK requirements
- **[docs/playbooks/](docs/playbooks/)**: upgrade, failure recovery, snapshot and write-path runbooks
- **[CONTRIBUTING.md](CONTRIBUTING.md)**: how to contribute

## Contributing

pg_cuvs is built by **Team pg-cuvs**, an independent open-source project. Contributions and collaboration inquiries are welcome — open an issue or pull request, or reach out at <ysys143@gmail.com>. See [CONTRIBUTING.md](CONTRIBUTING.md) to get started.

## License

PostgreSQL License. Copyright (c) 2026, JAESOL SHIN. See [LICENSE](LICENSE) for details.

## Related Work

- [pgvector](https://github.com/pgvector/pgvector): PostgreSQL vector type and CPU indexes (HNSW, IVFFlat)
- [pgvectorscale](https://github.com/timescale/pgvectorscale): DiskANN for PostgreSQL (CPU/SSD; benchmark comparison baseline)
- [RAPIDS cuVS](https://github.com/rapidsai/cuvs): GPU ANN library (CAGRA, IVF-Flat, IVF-PQ, brute force)
- [PG-Strom](https://github.com/heterodb/pg-strom): GPU-accelerated SQL for PostgreSQL (architectural inspiration)

## Acknowledgments

Thanks to the NVIDIA cuVS team for their feedback and encouragement.
