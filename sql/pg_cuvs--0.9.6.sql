-- pg_cuvs--0.9.6.sql
-- Loaded by CREATE EXTENSION pg_cuvs; (requires pgvector)
\echo Use "CREATE EXTENSION pg_cuvs" to load this file. \quit


-- ----------------------------------------------------------------
-- Index Access Method handler
-- ----------------------------------------------------------------
CREATE FUNCTION cuvsamhandler(internal)
RETURNS index_am_handler
AS '$libdir/pg_cuvs', 'cuvsamhandler'
LANGUAGE C;

CREATE ACCESS METHOD cagra
TYPE INDEX
HANDLER cuvsamhandler;

COMMENT ON ACCESS METHOD cagra IS
  'GPU-accelerated CAGRA index for pgvector vector type (pg_cuvs)';

-- ----------------------------------------------------------------
-- Operator classes — reuse pgvector operators via the cagra AM
-- ----------------------------------------------------------------
CREATE OPERATOR CLASS vector_l2_ops
DEFAULT FOR TYPE vector USING cagra AS
    OPERATOR 1 <-> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 vector_l2_squared_distance(vector, vector);

CREATE OPERATOR CLASS vector_cosine_ops
FOR TYPE vector USING cagra AS
    OPERATOR 1 <=> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 cosine_distance(vector, vector);

CREATE OPERATOR CLASS vector_ip_ops
FOR TYPE vector USING cagra AS
    OPERATOR 1 <#> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 vector_negative_inner_product(vector, vector);

-- ----------------------------------------------------------------
-- pg_cuvs_hnsw access method (Phase 3K, ADR-038)
--
-- Exposes the GPU CAGRA -> pgvector-HNSW conversion as standard CREATE INDEX
-- DDL:  CREATE INDEX my_idx ON items USING pg_cuvs_hnsw (embedding vector_l2_ops)
--         WITH (source = 'my_cagra', mode = 'nsw');
-- The handler borrows pgvector hnsw's IndexAmRoutine, overrides ambuild and
-- amoptions, and wraps scans for the explicit cuvs.hnsw_exact_scan policy.
-- The default scan remains pgvector HNSW. See src/hnsw_export.c.
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_hnsw_handler(internal)
RETURNS index_am_handler
AS '$libdir/pg_cuvs', 'pg_cuvs_hnsw_handler_c1p'
LANGUAGE C;

CREATE ACCESS METHOD pg_cuvs_hnsw
TYPE INDEX
HANDLER pg_cuvs_hnsw_handler;

COMMENT ON ACCESS METHOD pg_cuvs_hnsw IS
  'GPU-built CAGRA -> pgvector HNSW index (pg_cuvs Phase 3K). '
  'CREATE INDEX ... USING pg_cuvs_hnsw (col vector_l2_ops) '
  'WITH (source = ''my_cagra'', mode = ''nsw'').';

-- Operator classes MUST mirror pgvector's hnsw opclass support functions
-- exactly, because the delegated scan resolves them via index_getprocinfo on
-- THIS opclass. Verified against pgvector 0.8.0:
--   l2     : proc 1 = vector_l2_squared_distance
--   ip     : proc 1 = vector_negative_inner_product
--   cosine : proc 1 = vector_negative_inner_product, proc 2 = vector_norm
-- (cosine proc 1 is the negative inner product, NOT cosine_distance — pgvector
--  normalizes at build time via proc 2 and ranks by inner product.)
CREATE OPERATOR CLASS vector_l2_ops
DEFAULT FOR TYPE vector USING pg_cuvs_hnsw AS
    OPERATOR 1 <-> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 vector_l2_squared_distance(vector, vector);

CREATE OPERATOR CLASS vector_ip_ops
FOR TYPE vector USING pg_cuvs_hnsw AS
    OPERATOR 1 <#> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 vector_negative_inner_product(vector, vector);

CREATE OPERATOR CLASS vector_cosine_ops
FOR TYPE vector USING pg_cuvs_hnsw AS
    OPERATOR 1 <=> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 vector_negative_inner_product(vector, vector),
    FUNCTION 2 vector_norm(vector);

-- ----------------------------------------------------------------
-- pg_cuvs_reset_circuit(index_name text)
-- Re-enables GPU routing after circuit breaker trips (FALLBACK-04).
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_reset_circuit(index_oid regclass)
RETURNS void
AS '$libdir/pg_cuvs', 'pg_cuvs_reset_circuit'
LANGUAGE C STRICT;

COMMENT ON FUNCTION pg_cuvs_reset_circuit(regclass) IS
  'Reset circuit breaker for a cagra index to re-enable GPU routing. '
  'Use after repeated GPU errors have been resolved. '
  'Example: SELECT pg_cuvs_reset_circuit(''my_schema.cagra_idx''::regclass);';

-- ----------------------------------------------------------------
-- Last-search stats (process-local). NULL if no scan in this session.
-- For EXPLAIN VERBOSE integration set cuvs.debug = on so the same
-- stats appear inline via NOTICE.
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_last_search_latency_us()
RETURNS integer
AS '$libdir/pg_cuvs', 'pg_cuvs_last_search_latency_us'
LANGUAGE C;

CREATE FUNCTION pg_cuvs_last_search_n_results()
RETURNS integer
AS '$libdir/pg_cuvs', 'pg_cuvs_last_search_n_results'
LANGUAGE C;

CREATE FUNCTION pg_cuvs_last_search_k()
RETURNS integer
AS '$libdir/pg_cuvs', 'pg_cuvs_last_search_k'
LANGUAGE C;

CREATE FUNCTION pg_cuvs_last_search_index()
RETURNS oid
AS '$libdir/pg_cuvs', 'pg_cuvs_last_search_index'
LANGUAGE C;

CREATE FUNCTION pg_cuvs_last_search_metric()
RETURNS text
AS '$libdir/pg_cuvs', 'pg_cuvs_last_search_metric'
LANGUAGE C;

COMMENT ON FUNCTION pg_cuvs_last_search_latency_us() IS
  'Daemon-reported wall-clock latency in microseconds for the most '
  'recent successful cagra index scan in this backend. NULL if none.';

-- ----------------------------------------------------------------
-- pg_stat_gpu_search — server-wide per-index GPU search statistics.
-- Source of truth is the sidecar daemon (cross-backend, but reset on
-- index rebuild/reload). Returns zero rows when the daemon is down so
-- monitoring stays queryable. Column order must match the SRF in
-- src/pg_cuvs.c (pg_cuvs_gpu_search_stats).
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_gpu_search_stats(
    OUT database_oid    oid,
    OUT index_oid       oid,
    OUT index_name      text,
    OUT dim             integer,
    OUT metric          text,
    OUT n_vecs          bigint,
    OUT vram_bytes      bigint,
    OUT resident        boolean,
    OUT search_count    bigint,
    OUT error_count     bigint,
    OUT avg_latency_us  double precision,
    OUT p50_latency_us  integer,
    OUT p95_latency_us  integer,
    OUT p99_latency_us  integer,
    OUT last_status     text,
    OUT last_error      text,
    OUT last_search_at  timestamptz,
    OUT requested_k     integer,
    OUT returned_k      integer,
    OUT stale           boolean,
    OUT stale_since     timestamptz,
    OUT delta_rows         bigint,
    OUT delta_generation   bigint,
    OUT delta_vram_bytes   bigint,
    OUT delta_merged_count bigint,
    OUT delta_search_mode  text,
    OUT warmup_state       text,
    OUT last_warmup_at     timestamptz,
    OUT warmup_duration_ms integer,
    OUT download_count     bigint,
    OUT cache_miss_count   bigint,
    OUT gpu_device_id      integer,
    OUT shard_count        integer,
    OUT search_mode        text,
    OUT bf_batch_count     bigint,
    OUT extend_count       bigint,
    OUT compact_count      bigint,
    OUT last_compact_at    timestamptz,
    OUT prefilter_fallback_count bigint,
    OUT cagra_batch_count  bigint
)
RETURNS SETOF record
AS '$libdir/pg_cuvs', 'pg_cuvs_gpu_search_stats'
LANGUAGE C;

COMMENT ON FUNCTION pg_cuvs_gpu_search_stats() IS
  'Per-index GPU search statistics from the pg_cuvs sidecar daemon for the '
  'current database. Backs the pg_stat_gpu_search view. Empty when the '
  'daemon is unavailable.';

CREATE VIEW pg_stat_gpu_search AS
  SELECT * FROM pg_cuvs_gpu_search_stats();

COMMENT ON VIEW pg_stat_gpu_search IS
  'GPU CAGRA per-index search stats: counts, fallbacks/errors, and '
  'approximate p50/p95/p99 latency. Counters reset on index rebuild or '
  'daemon restart; empty while the daemon is down. prefilter_fallback_count '
  '(#133/ADR-083) counts 3O->gpu_bf_prefilter retries triggered by a short-fill '
  'collapse detection (anti-correlated filter) -- watch it against '
  'search_count to see an index "quietly went slow" on a hostile filter shape. '
  'cagra_batch_count (#160) counts legacy CAGRA micro-batch dispatches. '
  'Page-format resident CAGRA batches are recorded as [page_resident_batch] '
  'in the daemon log.';

-- ----------------------------------------------------------------
-- pg_stat_gpu_cache — daemon-global VRAM tiered-cache counters.
-- One row normally; empty while the daemon is down. Column order must match
-- the SRF in src/pg_cuvs.c (pg_cuvs_gpu_cache_stats).
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_gpu_cache_stats(
    OUT gpu_device_id    integer,
    OUT hits             bigint,
    OUT misses           bigint,
    OUT evictions        bigint,
    OUT reloads          bigint,
    OUT persist_failures bigint,
    OUT resident_count   integer,
    OUT vram_used_mb     bigint,
    OUT vram_budget_mb   bigint,
    OUT bf_vram_mb       bigint,
    OUT bf_precision     text
)
RETURNS SETOF record
AS '$libdir/pg_cuvs', 'pg_cuvs_gpu_cache_stats'
LANGUAGE C;

COMMENT ON FUNCTION pg_cuvs_gpu_cache_stats() IS
  'Daemon-global VRAM tiered-cache counters (hits/misses/evictions/reloads). '
  'Backs the pg_stat_gpu_cache view. Empty when the daemon is unavailable.';

CREATE VIEW pg_stat_gpu_cache AS
  SELECT * FROM pg_cuvs_gpu_cache_stats();

COMMENT ON VIEW pg_stat_gpu_cache IS
  'GPU VRAM cache: cumulative hit/miss/eviction/reload counters, resident '
  'index count, and VRAM used vs budget (MB). Counters are daemon-lifetime; '
  'empty while the daemon is down.';

-- ----------------------------------------------------------------
-- pg_stat_gpu_fallback — per-index CPU-fallback counters (backend shmem).
-- A GPU index "falls back" when cuvsamcostestimate gates it off at plan time
-- (the planner picks seqscan/pgvector); that decision never reaches the daemon,
-- so pg_stat_gpu_search cannot show it. Backed by the SRF in src/pg_cuvs.c.
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_gpu_fallback_stats(
    OUT index_oid        regclass,
    OUT fallback_count   bigint,
    OUT last_reason      text,
    OUT last_fallback_at timestamptz
)
RETURNS SETOF record
AS '$libdir/pg_cuvs', 'pg_cuvs_gpu_fallback_stats'
LANGUAGE C;

COMMENT ON FUNCTION pg_cuvs_gpu_fallback_stats() IS
  'Per-index CPU-fallback counters for the current database. Backs the '
  'pg_stat_gpu_fallback view. Counts are a relative pressure signal (plan-time '
  'cost estimate may run more than once per query), not exact query counts.';

CREATE VIEW pg_stat_gpu_fallback AS
  SELECT * FROM pg_cuvs_gpu_fallback_stats();

COMMENT ON VIEW pg_stat_gpu_fallback IS
  'Per-index GPU->CPU fallback: how many times the planner dropped the GPU '
  'index path and why (last_reason: disabled/circuit_breaker/stale/delete_drift/'
  'daemon_down/no_artifact/delta_unusable/tombstone_unusable). Watch the trend '
  'against pg_stat_gpu_search.search_count to detect queries silently using CPU.';

-- ----------------------------------------------------------------
-- pg_stat_gpu_shards — per-shard placement and stats for sharded CAGRA
-- indexes (Phase 3F, cuvs.shard_count >= 2). One row per shard; empty for
-- unsharded indexes or while the daemon is down. Column order must match the
-- SRF in src/pg_cuvs.c (pg_cuvs_gpu_shard_stats).
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_gpu_shard_stats(
    OUT database_oid    oid,
    OUT index_oid       oid,
    OUT index_name      text,
    OUT shard_id        integer,
    OUT gpu_device_id   integer,
    OUT n_vecs          bigint,
    OUT tid_offset      bigint,
    OUT vram_used_mb    bigint,
    OUT search_count    bigint,
    OUT error_count     bigint,
    OUT resident        boolean,
    OUT last_status     text
)
RETURNS SETOF record
AS '$libdir/pg_cuvs', 'pg_cuvs_gpu_shard_stats'
LANGUAGE C;

COMMENT ON FUNCTION pg_cuvs_gpu_shard_stats() IS
  'Per-shard placement and search stats for sharded CAGRA indexes in the '
  'current database. Backs the pg_stat_gpu_shards view. Empty for unsharded '
  'indexes or when the daemon is unavailable.';

CREATE VIEW pg_stat_gpu_shards AS
  SELECT * FROM pg_cuvs_gpu_shard_stats();

COMMENT ON VIEW pg_stat_gpu_shards IS
  'GPU CAGRA per-shard view (Phase 3F): which GPU each shard of a sharded '
  'logical index is resident on, its global TID range, VRAM, and per-shard '
  'search/error counts. Empty for unsharded indexes or while the daemon is down.';


-- ----------------------------------------------------------------
-- pg_cuvs_build_hnsw(cagra_oid, mode) — GPU-accelerated HNSW creation.
-- Creates pgvector HNSW from CAGRA WITHOUT pgvector CPU build (285s).
-- Returns: regclass OID of the newly created HNSW index.
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_build_hnsw(
    cagra_oid regclass,
    mode      text DEFAULT 'nsw'
)
RETURNS regclass
AS '$libdir/pg_cuvs', 'pg_cuvs_build_hnsw'
LANGUAGE C;

COMMENT ON FUNCTION pg_cuvs_build_hnsw(regclass, text) IS
  'Build pgvector HNSW from CAGRA index without pgvector CPU build. '
  'Uses INDEX_CREATE_SKIP_BUILD — the 285s CPU HNSW build is eliminated. '
  ''
  'Recommended modes: '
  '  ''nsw''     (default) Flat NSW via IPC. 117s, 2.4x vs native. '
  '             Empirically equal quality at ef>=40. '
  '  ''hnswlib'' from_cagra() hierarchy via /dev/shm. 139s, 2.0x. '
  '             Slight recall advantage at ef<20. '
  ''
  'Hidden modes (kept for research, not recommended): '
  '  ''hnsw''         Direct hierarchy w/ heuristic neighbor selection. '
  '                   Currently 144s with no quality gain over ''nsw''. '
  '                   Kept pending future improvement of level assignment. '
  '  ''hnswlib_file''  Disk-based sidecar. Superceded by ''hnswlib'' (shm). '
  ''
  'Returns OID of the new HNSW index (regclass). '
  'Example: SELECT pg_cuvs_build_hnsw(''my_cagra''::regclass);';


-- ----------------------------------------------------------------
-- Phase 3M (ADR-040): pg_cuvs_batch_search — Q queries in one IPC round-trip.
--
-- Sends Q query vectors to the daemon in a single request and returns up to
-- K = min(k, n_vecs) neighbors per query from one batched GPU dispatch. Honors
-- cuvs.search_mode (cagra / brute_force) and cuvs.bf_precision. Returns raw
-- ctids + the daemon distance with no internal MVCC filtering (same semantics
-- as the index scan, which sets xs_recheck) — JOIN on ctid for visible rows:
--
--   SELECT t.*, b.query_idx, b.distance
--   FROM pg_cuvs_batch_search('items', ARRAY[q1,q2]::vector[], 10) b
--   JOIN items t ON t.ctid = b.ctid
--   ORDER BY b.query_idx, b.distance;
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_batch_search(
    rel       regclass,
    queries   vector[],
    k         integer,
    OUT query_idx integer,
    OUT ctid      tid,
    OUT distance  real
)
RETURNS SETOF record
AS '$libdir/pg_cuvs', 'pg_cuvs_batch_search'
LANGUAGE C STRICT;

COMMENT ON FUNCTION pg_cuvs_batch_search(regclass, vector[], integer) IS
  'Phase 3M: batch GPU k-NN. Q queries in one IPC round-trip / GPU dispatch. '
  'Returns (query_idx, ctid, distance); JOIN on ctid for MVCC-visible rows. '
  'Honors cuvs.search_mode and cuvs.bf_precision (brute_force needs .vectors).';


-- ----------------------------------------------------------------
-- pg_cuvs_gc_orphans(do_delete) — ADR-046 orphan artifact GC.
-- Reconciles the daemon's index_dir against the catalog (the daemon is a
-- standalone sidecar with no catalog access). Reports/removes artifacts left
-- by daemon-down DROP or DROP DATABASE that would otherwise be reloaded as
-- zombies on restart. do_delete=false (default) is a dry run.
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_gc_orphans(
    do_delete       boolean DEFAULT false,
    OUT db_oid      oid,
    OUT index_oid   oid,
    OUT reason      text,
    OUT action      text
)
RETURNS SETOF record
AS '$libdir/pg_cuvs', 'pg_cuvs_gc_orphans'
LANGUAGE C;

COMMENT ON FUNCTION pg_cuvs_gc_orphans(boolean) IS
  'ADR-046: garbage-collect orphan GPU index artifacts in index_dir whose OIDs '
  'are absent from the catalog (daemon-down DROP, DROP DATABASE). reason is one '
  'of missing_in_catalog / dead_database / unverifiable_other_db (other live DB '
  '— rerun there). do_delete=false (default) reports only; do_delete=true frees '
  'VRAM + unlinks via the daemon, or unlinks files directly when it is down.';

-- D-wedge spike (ADR-063): cuvs_filtered_knn — Option B Function API.
-- Executes an exact (brute-force) GPU kNN search restricted to a caller-supplied
-- TID set.  filter_tids is a sorted bigint[] of heap TIDs encoded as (block<<16|off);
-- pass NULL to run unfiltered BF.  Returns (ctid tid, distance float4) rows.
--
-- Usage example:
--   SELECT t.*
--   FROM cuvs_filtered_knn(
--         'items_embedding_idx'::regclass,
--         '[0.1, 0.2, ...]'::vector,
--         ARRAY(SELECT (ctid::text::point)[0]::bigint * 65536
--                    + (ctid::text::point)[1]::bigint
--               FROM items WHERE tenant_id = 5
--               ORDER BY 1),
--         10
--       ) f
--   JOIN items t ON t.ctid = f.ctid
--   ORDER BY f.distance;
CREATE FUNCTION cuvs_filtered_knn(
    index_rel   regclass,
    query       vector,
    filter_tids bigint[],
    k           integer
)
RETURNS TABLE (ctid tid, distance float4)
AS '$libdir/pg_cuvs', 'cuvs_filtered_knn'
LANGUAGE C STABLE;

COMMENT ON FUNCTION cuvs_filtered_knn(regclass, vector, bigint[], integer) IS
  'ADR-063 D-wedge spike (Option B): GPU BF kNN restricted to filter_tids. '
  'filter_tids is a sorted bigint[] of heap TIDs encoded as block<<16|off; '
  'NULL degrades to unfiltered BF.  Returns (ctid, distance) pairs.';

-- Type-safe tid[] overload: accepts ctid values directly, encodes internally.
-- Usage example:
--   SELECT t.*
--   FROM cuvs_filtered_knn(
--         'items_embedding_idx'::regclass,
--         '[0.1, 0.2, ...]'::vector,
--         ARRAY(SELECT ctid FROM items WHERE tenant_id = 5),
--         10
--       ) f
--   JOIN items t ON t.ctid = f.ctid
--   ORDER BY f.distance;
CREATE FUNCTION cuvs_filtered_knn(
    index_rel   regclass,
    query       vector,
    filter_tids tid[],
    k           integer
)
RETURNS TABLE (ctid tid, distance float4)
LANGUAGE sql STABLE AS $$
    SELECT * FROM cuvs_filtered_knn(
        index_rel,
        query,
        CASE
            WHEN filter_tids IS NULL THEN NULL::bigint[]
            ELSE COALESCE(
                (SELECT array_agg(encoded ORDER BY encoded)
                 FROM (
                     SELECT (((t::text::point)[0])::bigint << 16) |
                             ((t::text::point)[1])::bigint AS encoded
                     FROM unnest(filter_tids) t
                 ) encoded_tids),
                ARRAY[]::bigint[])
        END,
        k
    );
$$;

COMMENT ON FUNCTION cuvs_filtered_knn(regclass, vector, tid[], integer) IS
  'Type-safe tid[] overload of cuvs_filtered_knn. Accepts ctid values directly; '
  'encodes as block<<16|off internally. NULL filter_tids degrades to unfiltered BF.';

-- ----------------------------------------------------------------
-- Phase 3P: IVF-PQ access method
-- ----------------------------------------------------------------
-- ----------------------------------------------------------------
-- IVF-PQ Access Method handler
-- ----------------------------------------------------------------
CREATE FUNCTION ivfpqamhandler(internal)
RETURNS index_am_handler
AS '$libdir/pg_cuvs', 'ivfpqamhandler'
LANGUAGE C;

CREATE ACCESS METHOD ivfpq
TYPE INDEX
HANDLER ivfpqamhandler;

COMMENT ON ACCESS METHOD ivfpq IS
  'GPU IVF-PQ index for pgvector. 10-100x less VRAM than cagra via Product '
  'Quantization. Tuning: WITH (n_lists=1024, pq_bits=8, pq_dim=0). '
  'Search recall: SET cuvs.ivfpq_n_probes = 64 (higher = better recall).';

-- ----------------------------------------------------------------
-- Operator classes — reuse pgvector operators via the ivfpq AM
-- ----------------------------------------------------------------
CREATE OPERATOR CLASS vector_l2_ops
DEFAULT FOR TYPE vector USING ivfpq AS
    OPERATOR 1 <-> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 vector_l2_squared_distance(vector, vector);

CREATE OPERATOR CLASS vector_cosine_ops
FOR TYPE vector USING ivfpq AS
    OPERATOR 1 <=> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 cosine_distance(vector, vector);

CREATE OPERATOR CLASS vector_ip_ops
FOR TYPE vector USING ivfpq AS
    OPERATOR 1 <#> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 vector_negative_inner_product(vector, vector);

-- ----------------------------------------------------------------
-- Phase 3Q: CAGRA streaming updates
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_compact(index_rel regclass)
RETURNS void
AS '$libdir/pg_cuvs', 'pg_cuvs_compact'
LANGUAGE C STRICT;

COMMENT ON FUNCTION pg_cuvs_compact(regclass) IS
  'Compact a CAGRA index: remove tombstoned vectors via cuvsCagraMerge, '
  'rebuild the on-disk .cagra + .tids, and delete the .tombstone sidecar. '
  'Auto-triggered during VACUUM when cuvs.compact_delete_ratio is exceeded.';

CREATE FUNCTION pg_cuvs_set_vram_budget(budget_bytes bigint)
RETURNS void
AS '$libdir/pg_cuvs', 'pg_cuvs_set_vram_budget'
LANGUAGE C VOLATILE STRICT;

COMMENT ON FUNCTION pg_cuvs_set_vram_budget(bigint) IS
  'Override the per-GPU VRAM budget (bytes) for the running daemon. '
  '0 = unlimited. Intended for testing and capacity management; '
  'does not persist across daemon restarts.';

CREATE FUNCTION pg_cuvs_eat_vram(leave_bytes bigint)
RETURNS void
AS '$libdir/pg_cuvs', 'pg_cuvs_eat_vram'
LANGUAGE C VOLATILE STRICT;

COMMENT ON FUNCTION pg_cuvs_eat_vram(bigint) IS
  'Test helper: pre-allocate GPU VRAM via cudaMalloc so that only '
  'leave_bytes remain free.  Forces physical CUDA OOM on the next '
  'large GPU operation, bypassing the VRAM budget-check path. '
  'Device 0. Release with pg_cuvs_free_vram().';

CREATE FUNCTION pg_cuvs_free_vram()
RETURNS void
AS '$libdir/pg_cuvs', 'pg_cuvs_free_vram'
LANGUAGE C VOLATILE;

COMMENT ON FUNCTION pg_cuvs_free_vram() IS
  'Release the VRAM held by pg_cuvs_eat_vram(). Device 0.';

CREATE FUNCTION pg_cuvs_inject_extend_oom(enable integer)
RETURNS void
AS '$libdir/pg_cuvs', 'pg_cuvs_inject_extend_oom'
LANGUAGE C VOLATILE STRICT;

COMMENT ON FUNCTION pg_cuvs_inject_extend_oom(integer) IS
  'Test-only: arm (1) or disarm (0) synthetic OOM injection in cuvs_cagra_extend. '
  'When armed, the next extend throws bad_alloc, exercising _pr.poison() → '
  'BUILD_FAILED → delta fallback. The flag self-clears on fire. '
  '#124: the production daemon rejects this call (CUVS_OP_INJECT_EXTEND_OOM '
  'is compiled in only under CUVS_TEST_HOOKS) — point cuvs.socket_path at a '
  'pg_cuvs_server_test daemon (make installcheck-fault) to use it.';

CREATE FUNCTION pg_cuvs_inject_build_oom(n_fail integer)
RETURNS void
AS '$libdir/pg_cuvs', 'pg_cuvs_inject_build_oom'
LANGUAGE C VOLATILE STRICT;

COMMENT ON FUNCTION pg_cuvs_inject_build_oom(integer) IS
  'Test-only (ADR-070 Bug #3): arm synthetic OOM for the next n_fail '
  'cuvs_cagra_build calls in the daemon (0 = disarm), to exercise the build '
  'evict-and-retry path. Each failing build decrements the counter. '
  '#124: the production daemon rejects this call (CUVS_OP_INJECT_BUILD_OOM '
  'is compiled in only under CUVS_TEST_HOOKS) — point cuvs.socket_path at a '
  'pg_cuvs_server_test daemon (make installcheck-fault) to use it.';

-- These five reach into daemon-global state (VRAM budget, a VRAM balloon, and the
-- fault-injection counters used by the OOM regression tests). PostgreSQL grants
-- EXECUTE to PUBLIC by default, which would let any role arm a build failure or
-- pin VRAM and break *other* sessions' index builds. Mirrored in the 0.4.0--0.5.0
-- upgrade script so existing installs are covered too.
REVOKE ALL ON FUNCTION pg_cuvs_set_vram_budget(bigint)     FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_cuvs_eat_vram(bigint)            FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_cuvs_free_vram()                 FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_cuvs_inject_extend_oom(integer)  FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_cuvs_inject_build_oom(integer)   FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_cuvs_gc_orphans(boolean)         FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_cuvs_compact(regclass)           FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_cuvs_build_hnsw(regclass, text)  FROM PUBLIC;


-- ----------------------------------------------------------------
-- flat Access Method handler
-- ----------------------------------------------------------------
CREATE FUNCTION flatamhandler(internal)
RETURNS index_am_handler
AS '$libdir/pg_cuvs', 'flatamhandler'
LANGUAGE C;

CREATE ACCESS METHOD flat
TYPE INDEX
HANDLER flatamhandler;

COMMENT ON ACCESS METHOD flat IS
  'GPU exact brute-force index for pgvector (FAISS IndexFlat-style). Builds a '
  'resident flat vector store (.vectors), no graph; recall=1.0. Always exact '
  'brute-force regardless of cuvs.search_mode. Tuning: WITH (precision=''float16'').';

-- ----------------------------------------------------------------
-- Operator classes — reuse pgvector operators via the flat AM
-- ----------------------------------------------------------------
CREATE OPERATOR CLASS vector_l2_ops
DEFAULT FOR TYPE vector USING flat AS
    OPERATOR 1 <-> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 vector_l2_squared_distance(vector, vector);

CREATE OPERATOR CLASS vector_cosine_ops
FOR TYPE vector USING flat AS
    OPERATOR 1 <=> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 cosine_distance(vector, vector);

CREATE OPERATOR CLASS vector_ip_ops
FOR TYPE vector USING flat AS
    OPERATOR 1 <#> (vector, vector) FOR ORDER BY float_ops,
    FUNCTION 1 vector_negative_inner_product(vector, vector);

/* ADR-075 Phase 1 (0.5.0): hardware-profile introspection.
 * Read-only; exposes the physical constants the daemon measures at boot. The
 * cost model does not consume these yet (Phase 2). */

CREATE FUNCTION pg_cuvs_hw_profile(
    OUT gpu_name                text,
    OUT n_gpus                  integer,
    OUT total_vram_bytes        bigint,
    OUT link_bw_bytes_per_us    double precision,
    OUT hbm_bw_bytes_per_us     double precision,
    OUT gpu_bf_tput             double precision,
    OUT ipc_rtt_us              double precision,
    OUT measured_at_epoch       bigint,
    OUT probe_status            integer,
    OUT source                  text,
    OUT matches_running_daemon  boolean,
    OUT cpu_dist_tput           double precision,
    OUT gpu_cagra_lat_us        double precision
)
RETURNS SETOF record
AS '$libdir/pg_cuvs', 'pg_cuvs_hw_profile'
LANGUAGE C;

COMMENT ON FUNCTION pg_cuvs_hw_profile() IS
  'Measured (or DEFAULT) hardware profile written by the pg_cuvs daemon at boot '
  '(ADR-075 Phase 1). source = measured|default; matches_running_daemon flags a '
  'stale profile vs the running daemon (GPU swap / migration). Bandwidths are '
  'bytes per microsecond; gpu_bf_tput is (vectors*dim) per microsecond. Read-only; '
  'not yet consumed by the cost model.';

-- ----------------------------------------------------------------
-- halfvec opclasses for pg_cuvs_hnsw (#162)
--
-- Mirrors pgvector's own halfvec_*_ops FOR TYPE halfvec USING hnsw exactly
-- (verified against a live pgvector 0.8.6 install), substituting only
-- `USING hnsw` -> `USING pg_cuvs_hnsw`, per the same rule that governs the
-- vector_*_ops block above: reference pgvector's own exported functions
-- directly, never reimplement them, because the delegated read-path scan
-- resolves them via index_getprocinfo on THIS opclass.
--
-- Structural note: unlike vector_*_ops above (FUNCTION 1[, 2] only), the
-- halfvec opclasses ALSO carry FUNCTION 3 (hnsw_halfvec_support) --
-- pgvector requires it for halfvec's hnsw opclasses specifically (float's
-- hnsw opclasses have no such slot upstream either). Omitting it here would
-- silently produce an opclass pgvector's own delegated AM routine cannot use.
--
--   CREATE INDEX my_idx ON items USING pg_cuvs_hnsw
--     ((embedding::halfvec(3072)) halfvec_l2_ops)
--     WITH (source = 'my_cagra', mode = 'nsw');
-- ----------------------------------------------------------------
CREATE OPERATOR CLASS halfvec_l2_ops
FOR TYPE halfvec USING pg_cuvs_hnsw AS
    OPERATOR 1 <-> (halfvec, halfvec) FOR ORDER BY float_ops,
    FUNCTION 1 halfvec_l2_squared_distance(halfvec, halfvec),
    FUNCTION 3 hnsw_halfvec_support(internal);

CREATE OPERATOR CLASS halfvec_ip_ops
FOR TYPE halfvec USING pg_cuvs_hnsw AS
    OPERATOR 1 <#> (halfvec, halfvec) FOR ORDER BY float_ops,
    FUNCTION 1 halfvec_negative_inner_product(halfvec, halfvec),
    FUNCTION 3 hnsw_halfvec_support(internal);

CREATE OPERATOR CLASS halfvec_cosine_ops
FOR TYPE halfvec USING pg_cuvs_hnsw AS
    OPERATOR 1 <=> (halfvec, halfvec) FOR ORDER BY float_ops,
    FUNCTION 1 halfvec_negative_inner_product(halfvec, halfvec),
    FUNCTION 2 l2_norm(halfvec),
    FUNCTION 3 hnsw_halfvec_support(internal);

-- HNSW build-time route receipt (over-the-vram policy; estimates, not hard caps).
CREATE FUNCTION pg_cuvs_hnsw_build_info(regclass) RETURNS jsonb
AS 'MODULE_PATHNAME', 'pg_cuvs_hnsw_build_info'
LANGUAGE C STABLE STRICT PARALLEL RESTRICTED;
COMMENT ON FUNCTION pg_cuvs_hnsw_build_info(regclass) IS
  'Stored actual HNSW construction route/settings and estimate-based admission; not a memory upper-bound guarantee. Legacy/source/empty builds may have no receipt.';

-- 0.8.2 explicit HNSW route policy; receipt v1 bytes are never rewritten.
-- Co-deploy the 0.8.2 extension and daemon (HNSW op23 payload v3).
-- No index rewrite: v1 stored policy receipts remain historical read-only data.
COMMENT ON FUNCTION pg_cuvs_hnsw_build_info(regclass) IS
  'Stored HNSW route/settings: policy v2 writer and v1 historical reader. AUTO is tiny/resident IVF-PQ; disk requires explicit ace. Estimates are not memory upper bounds. Older 0.8.1 readers cannot read v2 receipts.';

-- 0.9.0 I3 admission/eviction set (ADR-086..088). Co-deploy the 0.9.0
-- extension and daemon (IPC version 5, ADR-081). Each set PR appends only its
-- own "-- <PR> begin" / "-- <PR> end" block below, identically in
-- pg_cuvs--0.9.0.sql and pg_cuvs--0.8.2--0.9.0.sql, in merge order
-- I3-A, I3-B, I3-C, I4. test/sql/upgrade_path.sql compares the two catalogs.

-- I3-A begin
-- Last admission rejection of this backend (UC-2): reason, SQLSTATE, every
-- reported value, up to three candidates, time, requester and shard. EXECUTE
-- stays with PUBLIC: it reports only the caller's own rejection.
CREATE FUNCTION pg_cuvs_last_rejection() RETURNS jsonb
AS 'MODULE_PATHNAME', 'pg_cuvs_last_rejection'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;
COMMENT ON FUNCTION pg_cuvs_last_rejection() IS
  'Last pg_cuvs GPU memory admission rejection in this session as jsonb (NULL if none); kept in backend memory only.';
-- I3-A end

-- I3-B begin
-- ----------------------------------------------------------------
-- I3-B: manual GPU cache control and cache/memory status (daemon ops 30..37).
-- Grants: the regclass forms keep EXECUTE for PUBLIC; the C function allows
-- only the index owner or a superuser. The (oid, oid) overloads and
-- pg_cuvs_reclaim_set are revoked from PUBLIC and superuser only (C checks
-- superuser() as well). pg_cuvs_index_status is PUBLIC and filters rows in C;
-- pg_cuvs_memory_status is for superusers and pg_monitor.
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_unload(index regclass) RETURNS text
AS 'MODULE_PATHNAME', 'pg_cuvs_unload'
LANGUAGE C VOLATILE STRICT;
COMMENT ON FUNCTION pg_cuvs_unload(regclass) IS
  'Unload the index from GPU VRAM now; its on-disk files are kept. '
  'Requires index ownership. Fails with SQLSTATE 55006 while the index is pinned or in use.';

CREATE FUNCTION pg_cuvs_load(index regclass) RETURNS text
AS 'MODULE_PATHNAME', 'pg_cuvs_load'
LANGUAGE C VOLATILE STRICT;
COMMENT ON FUNCTION pg_cuvs_load(regclass) IS
  'Load the index into GPU VRAM ahead of the first search. Requires index ownership.';

CREATE FUNCTION pg_cuvs_pin(index regclass) RETURNS text
AS 'MODULE_PATHNAME', 'pg_cuvs_pin'
LANGUAGE C VOLATILE STRICT;
COMMENT ON FUNCTION pg_cuvs_pin(regclass) IS
  'Pin the index in GPU VRAM so eviction and reclaim skip it until pg_cuvs_unpin. '
  'Requires index ownership.';

CREATE FUNCTION pg_cuvs_unpin(index regclass) RETURNS text
AS 'MODULE_PATHNAME', 'pg_cuvs_unpin'
LANGUAGE C VOLATILE STRICT;
COMMENT ON FUNCTION pg_cuvs_unpin(regclass) IS
  'Release a pg_cuvs_pin so the index becomes evictable again. Requires index ownership.';

CREATE FUNCTION pg_cuvs_unload(db_oid oid, index_oid oid) RETURNS text
AS 'MODULE_PATHNAME', 'pg_cuvs_unload_oid'
LANGUAGE C VOLATILE STRICT;
COMMENT ON FUNCTION pg_cuvs_unload(oid, oid) IS
  'Superuser only: unload a daemon cache entry by (database OID, index OID), '
  'e.g. an entry of another database or of an index that no longer resolves.';

CREATE FUNCTION pg_cuvs_unpin(db_oid oid, index_oid oid) RETURNS text
AS 'MODULE_PATHNAME', 'pg_cuvs_unpin_oid'
LANGUAGE C VOLATILE STRICT;
COMMENT ON FUNCTION pg_cuvs_unpin(oid, oid) IS
  'Superuser only: unpin a daemon cache entry by (database OID, index OID).';

CREATE FUNCTION pg_cuvs_reclaim_set(name text, value text) RETURNS text
AS 'MODULE_PATHNAME', 'pg_cuvs_reclaim_set'
LANGUAGE C VOLATILE STRICT;
COMMENT ON FUNCTION pg_cuvs_reclaim_set(text, text) IS
  'Superuser only: change one daemon reclaim parameter at runtime (name is the '
  'daemon flag spelling without "--"). '
  'An invalid name or value fails with SQLSTATE 22023.';

CREATE FUNCTION pg_cuvs_index_status()
RETURNS TABLE (
    index_name              text,
    db_oid                  oid,
    index_oid               oid,
    state                   text,
    kind                    text,
    gpu                     integer,
    vram_bytes              bigint,
    last_use                timestamptz,
    loaded_at               timestamptz,
    hits                    bigint,
    pinned                  boolean,
    in_use                  bigint,
    protect_until           timestamptz,
    eligible                boolean,
    reclaim_exempt          text,
    file_current            boolean,
    extend_count            bigint,
    warmup_state            text,
    evict_count             bigint,
    last_evict_at           timestamptz,
    last_evict_reason       text,
    last_build_self_replace boolean,
    last_build_unloaded     bigint
)
AS 'MODULE_PATHNAME', 'pg_cuvs_index_status'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_index_status() IS
  'One row per daemon cache entry. Superusers and pg_monitor see every database; '
  'other roles see only indexes they own in the current database. index_name is '
  'NULL for entries of other databases or of indexes that no longer exist. '
  'Empty when the daemon is unavailable.';

CREATE FUNCTION pg_cuvs_memory_status()
RETURNS TABLE (
    gpu                  integer,
    budget_eff           bigint,
    resident_bytes       bigint,
    pending_bytes        bigint,
    pinned_bytes         bigint,
    n_resident           bigint,
    n_pinned             bigint,
    reclaim_mode         text,
    reclaim_f_bytes      bigint,
    reclaim_f_src        text,
    last_reclaim_at      timestamptz,
    last_reclaim_trigger text,
    reclaim_runs         bigint,
    reclaim_skip_sidecar bigint,
    persist_failures     bigint,
    evict_admit_build    bigint,
    evict_reload         bigint,
    evict_soft_evict     bigint,
    evict_reclaim        bigint,
    evict_manual_unload  bigint,
    evict_slot           bigint,
    evictions            bigint,
    drops                bigint,
    history_dropped      bigint,
    peak_bytes           bigint
)
AS 'MODULE_PATHNAME', 'pg_cuvs_memory_status'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_memory_status() IS
  'Per-GPU VRAM accounting, reclaim state and eviction counters by cause. '
  'Superuser or pg_monitor only. Empty when the daemon is unavailable.';

-- unload/load/pin/unpin(regclass) stay PUBLIC: the C body allows only the
-- index owner or a superuser (coordination rule, conch 4e421f63).
REVOKE ALL ON FUNCTION pg_cuvs_unload(oid, oid)      FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_cuvs_unpin(oid, oid)       FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_cuvs_reclaim_set(text, text) FROM PUBLIC;
REVOKE ALL ON FUNCTION pg_cuvs_memory_status()       FROM PUBLIC;
GRANT EXECUTE ON FUNCTION pg_cuvs_memory_status()    TO pg_monitor;
-- Circuit breakers of the calling backend (UC-2 3; no IPC, PUBLIC).
CREATE FUNCTION pg_cuvs_circuit_status()
RETURNS TABLE (
    index_oid          oid,
    state              text,
    transient          boolean,
    opened_at          timestamptz,
    half_open_count    bigint,
    consecutive_errors integer
)
AS 'MODULE_PATHNAME', 'pg_cuvs_circuit_status'
LANGUAGE C VOLATILE STRICT PARALLEL RESTRICTED;
-- EXECUTE stays with PUBLIC (default): it reports only the caller's backend.

COMMENT ON FUNCTION pg_cuvs_circuit_status() IS
  'Circuit breakers tracked by this backend, one row per index (no IPC). '
  'state: closed/open/half_open, evaluated with cuvs.circuit_breaker_transient_ttl_s. '
  'transient: reason class of the last open (transient reasons half-open after the TTL; '
  'permanent ones need pg_cuvs_reset_circuit). opened_at: NULL if never opened. '
  'half_open_count: OPEN->HALF_OPEN transitions.';
-- I3-B end

-- I3-E begin
-- ----------------------------------------------------------------
-- I3-E: C8 observation fields that no earlier set PR carried (append-only).
-- The daemon appends columns to the I3-B text rows (ops 34 and 35), so the
-- two status functions are redefined here with the joined column list and
-- keep the I3-B grants: pg_cuvs_memory_status is for superusers and
-- pg_monitor; pg_cuvs_index_status is PUBLIC and filters rows in C.
-- pg_cuvs_build_status reads builds[] of the pool status v2 reply; EXECUTE
-- stays with PUBLIC and the C function filters rows as index_status does.
-- ----------------------------------------------------------------
DROP FUNCTION pg_cuvs_index_status();
CREATE FUNCTION pg_cuvs_index_status()
RETURNS TABLE (
    index_name              text,
    db_oid                  oid,
    index_oid               oid,
    state                   text,
    kind                    text,
    gpu                     integer,
    vram_bytes              bigint,
    last_use                timestamptz,
    loaded_at               timestamptz,
    hits                    bigint,
    pinned                  boolean,
    in_use                  bigint,
    protect_until           timestamptz,
    eligible                boolean,
    reclaim_exempt          text,
    file_current            boolean,
    extend_count            bigint,
    warmup_state            text,
    evict_count             bigint,
    last_evict_at           timestamptz,
    last_evict_reason       text,
    last_build_self_replace boolean,
    last_build_unloaded     bigint,
    dataset_attached        boolean
)
AS 'MODULE_PATHNAME', 'pg_cuvs_index_status'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_index_status() IS
  'One row per daemon cache entry. Superusers and pg_monitor see every database; '
  'other roles see only indexes they own in the current database. index_name is '
  'NULL for entries of other databases or of indexes that no longer exist. '
  'dataset_attached is NULL in this release. Empty when the daemon is unavailable.';

DROP FUNCTION pg_cuvs_memory_status();
CREATE FUNCTION pg_cuvs_memory_status()
RETURNS TABLE (
    gpu                     integer,
    budget_eff              bigint,
    resident_bytes          bigint,
    pending_bytes           bigint,
    pinned_bytes            bigint,
    n_resident              bigint,
    n_pinned                bigint,
    reclaim_mode            text,
    reclaim_f_bytes         bigint,
    reclaim_f_src           text,
    last_reclaim_at         timestamptz,
    last_reclaim_trigger    text,
    reclaim_runs            bigint,
    reclaim_skip_sidecar    bigint,
    persist_failures        bigint,
    evict_admit_build       bigint,
    evict_reload            bigint,
    evict_soft_evict        bigint,
    evict_reclaim           bigint,
    evict_manual_unload     bigint,
    evict_slot              bigint,
    evictions               bigint,
    drops                   bigint,
    history_dropped         bigint,
    peak_bytes              bigint,
    budget_bytes            bigint,
    quota_bytes             bigint,
    pool_used               bigint,
    pool_reserved           bigint,
    pending_rmm             bigint,
    lw_pending              bigint,
    builds_active           bigint,
    rejects_ar0             bigint,
    rejects_ar1             bigint,
    rejects_ar2             bigint,
    rejects_ar3             bigint,
    rejects_ar4             bigint,
    rejects_ar5             bigint,
    rejects_ar6             bigint,
    rejects_ar7             bigint,
    rejects_ar8             bigint,
    last_reject_reason      text,
    last_reject_at          timestamptz,
    managed_spill_builds    bigint,
    managed_spill_bytes_max bigint
)
AS 'MODULE_PATHNAME', 'pg_cuvs_memory_status'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_memory_status() IS
  'Per-GPU VRAM accounting, pending build reservations, reclaim state, eviction '
  'counters by cause and admission rejections by reason (cumulative since daemon '
  'start). Superuser or pg_monitor only. Empty when the daemon is unavailable.';
REVOKE ALL ON FUNCTION pg_cuvs_memory_status()       FROM PUBLIC;
GRANT EXECUTE ON FUNCTION pg_cuvs_memory_status()    TO pg_monitor;

CREATE FUNCTION pg_cuvs_build_status()
RETURNS TABLE (
    index_name text,
    gpu        integer,
    db_oid     oid,
    index_oid  oid,
    algo       text,
    path       text,
    started_at timestamptz,
    n          bigint,
    dim        integer,
    final      bigint,
    scratch    bigint,
    reserved_n bigint,
    policy     text,
    lw_ub      bigint,
    lw_ub_src  text,
    phase      text
)
AS 'MODULE_PATHNAME', 'pg_cuvs_build_status'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_build_status() IS
  'In-flight CAGRA builds that run outside the daemon lock (single and multi '
  'path), one row per build. Superusers and pg_monitor see every build; other '
  'roles see only builds of indexes they own in the current database. Sharded '
  'and IVF-PQ builds are not listed. Empty when the daemon is unavailable.';
-- I3-E end

-- CONN203 begin
-- #203: immutable build observation, not a live graph-integrity assertion.
CREATE FUNCTION pg_cuvs_hnsw_connectivity_status(index regclass) RETURNS jsonb
LANGUAGE SQL STABLE STRICT AS $$
 SELECT COALESCE(pg_cuvs_hnsw_build_info($1)->'connectivity',
                 '{"status":"not_recorded","scope":"build_snapshot"}'::jsonb)
$$;
COMMENT ON FUNCTION pg_cuvs_hnsw_connectivity_status(regclass) IS
 'Last build structural connectivity snapshot; does not track INSERT/DELETE/VACUUM and does not guarantee finite-ef recall. The check runs only when cuvs.hnsw_connectivity_check was on for the build: status is disabled when it was off and not_recorded for indexes built before the snapshot existed. A check that needs more than maintenance_work_mem continues in file-backed scratch, and is unavailable under a finite temp_file_limit.';
-- CONN203 end

-- mode='nsw' before 0.9.3 wrote every element of a pg_cuvs_hnsw index at level 0. pgvector's insert then gives the upper
-- layers to inserted rows only, and a search that descends through them can miss the built rows. REINDEX rebuilds the index
-- with upper layers. pg_cuvs_hnsw_layer_counts() reads one index (every page); pg_cuvs_hnsw_layer_status() judges each one.
CREATE FUNCTION pg_cuvs_hnsw_layer_counts(
    index regclass,
    OUT elements bigint,
    OUT upper_elements bigint,
    OUT m integer,
    OUT entry_level integer,
    OUT built_hierarchy integer,
    OUT level1_unlinked bigint)
RETURNS record
AS 'MODULE_PATHNAME', 'pg_cuvs_hnsw_layer_counts'
LANGUAGE C STRICT VOLATILE;
COMMENT ON FUNCTION pg_cuvs_hnsw_layer_counts(regclass) IS
    'Elements of a pg_cuvs_hnsw index (not marked deleted), how many are above level 0, the metapage m and entry level, the hierarchy flag the heap build recorded (NULL if none), and how many elements above level 0 have no level-1 link (0 when the upper layer is connected). Reads every page; needs SELECT on the table.';

CREATE FUNCTION pg_cuvs_hnsw_layer_status()
RETURNS TABLE (index regclass, access_method name, current boolean, reason text)
LANGUAGE sql STABLE
AS $$
SELECT c.oid::regclass, a.amname,
       CASE WHEN k.level1_unlinked > 0 AND k.upper_elements > 1 THEN false
            WHEN k.built_hierarchy IS NOT NULL THEN k.built_hierarchy = 1
            WHEN k.m IS NULL OR k.elements < 16 * k.m THEN NULL
            ELSE k.upper_elements * k.m * 4 >= k.elements END,
       CASE WHEN k.level1_unlinked > 0 AND k.upper_elements > 1
                THEN 'elements above level 0 without a level-1 link among two or more such elements: searches can miss rows; REINDEX INDEX'
            WHEN k.built_hierarchy = 0
                THEN 'built without upper layers (mode nsw before 0.9.3): rows inserted since can hide the built rows; REINDEX INDEX'
            WHEN k.built_hierarchy = 1 THEN NULL
            WHEN k.m IS NULL OR k.elements < 16 * k.m
                THEN 'too few elements to tell from the layers (fewer than 16 x m)'
            WHEN k.upper_elements * k.m * 4 < k.elements
                THEN 'built without upper layers (mode nsw before 0.9.3; judged from the share of elements above level 0): rows inserted since can hide the built rows; REINDEX INDEX'
       END
FROM pg_class c
JOIN pg_am a ON a.oid = c.relam
JOIN pg_index i ON i.indexrelid = c.oid
CROSS JOIN LATERAL pg_cuvs_hnsw_layer_counts(c.oid::regclass) k
WHERE a.amname = 'pg_cuvs_hnsw' AND i.indisready AND has_table_privilege(i.indrelid, 'SELECT')
ORDER BY c.oid
$$;
COMMENT ON FUNCTION pg_cuvs_hnsw_layer_status() IS
    'Every pg_cuvs_hnsw index the caller can read that is ready (one a concurrent build is writing is left out): whether it has the upper layers mode nsw lacked before 0.9.3, and why not. A heap build answers from its recorded hierarchy flag; a CAGRA-source build from the share of elements above level 0 (expected about 1/m; fewer than a quarter of that means no upper layers). Reads every page of every such index.';

-- which cagra, flat and ivfpq indexes answer from the table until REINDEX, and why.
CREATE FUNCTION pg_cuvs_build_identity_status(
    OUT index regclass, OUT access_method name, OUT current boolean, OUT reason text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'pg_cuvs_build_identity_status'
LANGUAGE C STRICT VOLATILE;
COMMENT ON FUNCTION pg_cuvs_build_identity_status() IS
  'Every cagra, flat and ivfpq index of this database: whether its GPU build is the one for the index as the catalog has it now (current), and the reason when it is not. Such an index answers from the table until REINDEX INDEX.';

-- ----------------------------------------------------------------
-- pg_cuvs_cover_invalidate_all(): take every guarantee mark off the pg_cuvs_hnsw indexes of
-- this database. Run by the 0.9.4 -> 0.9.3 downgrade script; also safe to run by hand before
-- replacing the library with an older one. Returns the number of indexes examined; raises an
-- error if an index cannot be taken off its guarantee. Superuser only.
-- ----------------------------------------------------------------
CREATE FUNCTION pg_cuvs_cover_invalidate_all()
RETURNS bigint
AS '$libdir/pg_cuvs', 'pg_cuvs_cover_invalidate_all'
LANGUAGE C;

REVOKE ALL ON FUNCTION pg_cuvs_cover_invalidate_all() FROM PUBLIC;

-- pg_cuvs_hnsw_cover_status(index): how the cover descriptor of a pg_cuvs_hnsw index reads (class, writable, ...).
CREATE FUNCTION pg_cuvs_hnsw_cover_status(index regclass)
RETURNS jsonb
AS '$libdir/pg_cuvs', 'pg_cuvs_hnsw_cover_status'
LANGUAGE C STABLE STRICT;

-- pg_cuvs_cover_recertify(index): recertify a pg_cuvs_hnsw index now (owner of the table). Returns what happened.
CREATE FUNCTION pg_cuvs_cover_recertify(index regclass)
RETURNS jsonb
AS '$libdir/pg_cuvs', 'pg_cuvs_cover_recertify'
LANGUAGE C STRICT;

-- pg_cuvs_cover_breakglass(): the one emergency action when the package has to go back to the older library before the
-- database could be brought back to 0.9.3 by ALTER EXTENSION UPDATE (the older library cannot run that script). It is plain SQL,
-- so it runs with either library installed. It points the access method handler back at the older C symbol, so that the
-- older library can open the indexes again, and leaves a marker: while pg_cuvs_cover_breakglass_marker() exists the new
-- library reads every CERTIFIED index as lost, because the older library inserts and vacuums without recording anything. The
-- marker is dropped only by the update script to 0.9.4 (pg_cuvs--0.9.3--0.9.4.sql), after the new library has taken every
-- guarantee off: ALTER EXTENSION UPDATE TO '0.9.3' and then TO '0.9.4', with the new library installed. Pointing the handler
-- back by hand (CREATE OR REPLACE FUNCTION) leaves no marker and is not supported.
CREATE FUNCTION pg_cuvs_cover_breakglass()
RETURNS void
LANGUAGE plpgsql
AS $breakglass$
DECLARE
	ns text;
BEGIN
	SELECT quote_ident(n.nspname) INTO ns
	FROM pg_extension e JOIN pg_namespace n ON n.oid = e.extnamespace
	WHERE e.extname = 'pg_cuvs';
	IF to_regprocedure(ns || '.pg_cuvs_cover_breakglass_marker()') IS NULL THEN
		EXECUTE 'CREATE FUNCTION ' || ns || '.pg_cuvs_cover_breakglass_marker() RETURNS void LANGUAGE sql AS ''SELECT 1''';
		EXECUTE 'ALTER EXTENSION pg_cuvs ADD FUNCTION ' || ns || '.pg_cuvs_cover_breakglass_marker()';
	END IF;
	EXECUTE 'CREATE OR REPLACE FUNCTION ' || ns || '.pg_cuvs_hnsw_handler(internal) RETURNS index_am_handler '
		|| 'AS ''$libdir/pg_cuvs'', ''pg_cuvs_hnsw_handler'' LANGUAGE C';
	RAISE NOTICE 'pg_cuvs: the access method handler names the older C symbol and the break-glass marker exists; install the new package again, restart, then ALTER EXTENSION pg_cuvs UPDATE TO ''0.9.3'' and TO ''0.9.4''';
END
$breakglass$;

REVOKE ALL ON FUNCTION pg_cuvs_cover_breakglass() FROM PUBLIC;

-- Row-level security and the statistics views. The views only wrap the functions, and the
-- functions decide what a caller sees: a superuser and a member of pg_monitor or pg_read_all_stats see
-- every row; any other role sees the rows of indexes whose table it can SELECT and to which the table's
-- row-level security policy does not apply; daemon-wide totals (pg_stat_gpu_cache) are shown to the
-- first group only. The views were readable by their owner and superusers only; they are now
-- readable by every role (an ALTER EXTENSION UPDATE from any earlier version grants them as well).
GRANT SELECT ON pg_stat_gpu_search, pg_stat_gpu_cache, pg_stat_gpu_fallback, pg_stat_gpu_shards TO PUBLIC;

-- Daemon-wide totals are shown to a superuser and to members of pg_monitor or pg_read_all_stats and to nobody
-- else: the function returns no row (not an error) to any other role, as pg_cuvs_gpu_cache_stats does. EXECUTE
-- was granted to pg_monitor only, so a pg_read_all_stats member got "permission denied".
GRANT EXECUTE ON FUNCTION pg_cuvs_memory_status() TO PUBLIC;

-- D-07a (WBS 2.1): GPU-accelerated IVF-Flat training exported directly into a
-- standard pgvector ivfflat index. EXECUTE stays with PUBLIC; the C function
-- enforces table ownership (object_ownercheck) before touching any catalog or
-- daemon state.
CREATE FUNCTION pg_cuvs_build_ivfflat(
    table_oid   regclass,
    col_or_expr text,
    index_name  text,
    lists       integer DEFAULT 100,
    opclass     text DEFAULT 'vector_l2_ops'
)
RETURNS oid
AS 'MODULE_PATHNAME', 'pg_cuvs_build_ivfflat'
LANGUAGE C VOLATILE STRICT;

COMMENT ON FUNCTION pg_cuvs_build_ivfflat(regclass, text, text, integer, text) IS
  'Build a standard pgvector ivfflat index using GPU IVF-Flat training. '
  'Supports vector (l2/ip/cosine), halfvec (l2/ip/cosine), and bit (hamming, '
  'column or expression) on verified pgvector 0.7/0.8/1.0 formats. Requires table ownership.';

-- IVF-PQ exact rerank observability columns on pg_cuvs_index_status()
-- (append-only after the I3-E column list; EXECUTE stays with PUBLIC and C filters rows).
DROP FUNCTION pg_cuvs_index_status();
CREATE FUNCTION pg_cuvs_index_status()
RETURNS TABLE (
    index_name              text,
    db_oid                  oid,
    index_oid               oid,
    state                   text,
    kind                    text,
    gpu                     integer,
    vram_bytes              bigint,
    last_use                timestamptz,
    loaded_at               timestamptz,
    hits                    bigint,
    pinned                  boolean,
    in_use                  bigint,
    protect_until           timestamptz,
    eligible                boolean,
    reclaim_exempt          text,
    file_current            boolean,
    extend_count            bigint,
    warmup_state            text,
    evict_count             bigint,
    last_evict_at           timestamptz,
    last_evict_reason       text,
    last_build_self_replace boolean,
    last_build_unloaded     bigint,
    dataset_attached            boolean,
    exact_rerank_available      boolean,
    exact_rerank_count          bigint,
    exact_rerank_fallback_count bigint,
    last_rerank_fallback_reason text
)
AS 'MODULE_PATHNAME', 'pg_cuvs_index_status'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_index_status() IS
  'One row per daemon cache entry. Superusers and pg_monitor see every database; '
  'other roles see only indexes they own in the current database. index_name is '
  'NULL for entries of other databases or of indexes that no longer exist. '
  'dataset_attached is NULL in this release. exact_rerank_available, '
  'exact_rerank_count, exact_rerank_fallback_count, and '
  'last_rerank_fallback_reason report IVF-PQ .vectors exact rerank availability, '
  'rerank/fallback counters, and the latest fallback reason (NULL for non-ivfpq '
  'kinds; counters and reason are NULL when not resident). Empty when the daemon '
  'is unavailable.';

-- Cluster-wide occupancy and cumulative LRU eviction counter for the
-- shared-memory table backing pg_stat_gpu_fallback (EXECUTE stays with PUBLIC;
-- C returns one row to superusers/pg_monitor/pg_read_all_stats and zero rows otherwise).
CREATE FUNCTION pg_cuvs_gpu_fallback_table_stats()
RETURNS TABLE (
    used_slots     integer,
    max_slots      integer,
    eviction_count bigint
)
AS 'MODULE_PATHNAME', 'pg_cuvs_gpu_fallback_table_stats'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_gpu_fallback_table_stats() IS
  'Cluster-wide occupancy and cumulative LRU eviction count for the shared-memory '
  'table backing pg_stat_gpu_fallback. Returns one row to superusers and members '
  'of pg_monitor or pg_read_all_stats, and zero rows to other roles (or when '
  'pg_cuvs is not in shared_preload_libraries).';

-- Persistent audit state for IVFFlat cosine indexes (zero index page reads in planner).
CREATE TABLE pg_cuvs_ivfflat_cosine_state (
    index_oid oid PRIMARY KEY, relfilenode oid NOT NULL,
    status text NOT NULL CHECK (status IN ('clean', 'contaminated', 'recovered')),
    audited_at timestamptz NOT NULL DEFAULT now(),
    rebuild_in_progress boolean NOT NULL DEFAULT false,
    pre_invalid_oids oid[] NOT NULL DEFAULT '{}'::oid[]
);
COMMENT ON TABLE pg_cuvs_ivfflat_cosine_state IS
  'Persistent per-index audit state for pgvector IVFFlat vector_cosine_ops and '
  'halfvec_cosine_ops indexes, registered with pg_extension_config_dump so '
  'pg_upgrade preserves audit state across upgrades.';
REVOKE ALL ON TABLE pg_cuvs_ivfflat_cosine_state FROM PUBLIC;
GRANT SELECT ON TABLE pg_cuvs_ivfflat_cosine_state TO pg_monitor;
SELECT pg_catalog.pg_extension_config_dump('pg_cuvs_ivfflat_cosine_state', '');

CREATE FUNCTION pg_cuvs_init_ivfflat_cosine_audit()
RETURNS void
AS 'MODULE_PATHNAME', 'pg_cuvs_init_ivfflat_cosine_audit'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_init_ivfflat_cosine_audit() IS
  'Superuser-only complete entry-page audit of existing IVFFlat cosine indexes '
  'in the current database, recording results in pg_cuvs_ivfflat_cosine_state. '
  'Invoked automatically by CREATE EXTENSION and ALTER EXTENSION UPDATE.';
REVOKE ALL ON FUNCTION pg_cuvs_init_ivfflat_cosine_audit() FROM PUBLIC;

-- Read-only audit of IVFFlat cosine indexes (detects unnormalized / zero-norm entries).
CREATE FUNCTION pg_cuvs_audit_ivfflat_cosine(target regclass DEFAULT NULL)
RETURNS TABLE (
    index_oid oid, index_name text, opclass text, relfilenode oid,
    needs_reindex boolean, pages_scanned bigint, tuples_scanned bigint,
    non_unit_tuples bigint, zero_norm_tuples bigint
)
AS 'MODULE_PATHNAME', 'pg_cuvs_audit_ivfflat_cosine'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_audit_ivfflat_cosine(regclass) IS
  'Read-only audit of pgvector IVFFlat vector_cosine_ops and halfvec_cosine_ops '
  'indexes in the current database (or one specified index). Scans all entry '
  'pages and flags indexes storing unnormalized or zero-norm vectors. Never '
  'modifies index pages or triggers rebuilds.';

-- Observability for IVFFlat cosine state, planner path exclusion, and recovery.
CREATE FUNCTION pg_cuvs_ivfflat_cosine_recovery_status()
RETURNS TABLE (
    db_oid oid, index_oid oid, index_name text, relfilenode oid,
    state text, excluded_plans bigint, pages_scanned bigint, attempts integer,
    detected_at timestamptz, rebuild_started_at timestamptz,
    recovered_at timestamptz, last_error text
)
AS 'MODULE_PATHNAME', 'pg_cuvs_ivfflat_cosine_recovery_status'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_ivfflat_cosine_recovery_status() IS
  'Per-relfilenode status of IVFFlat cosine normalization verification, planner '
  'path exclusion, and recovery. Superusers and pg_monitor see every database; '
  'other roles see only indexes they own or can SELECT in the current database.';

-- Manual synchronous audit and REINDEX INDEX recovery for unverified or contaminated indexes.
CREATE FUNCTION pg_cuvs_recover_ivfflat_cosine(target regclass DEFAULT NULL)
RETURNS TABLE (
    index_oid oid, index_name text, action text, detail text
)
AS 'MODULE_PATHNAME', 'pg_cuvs_recover_ivfflat_cosine'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_recover_ivfflat_cosine(regclass) IS
  'Audit and synchronously rebuild unverified or contaminated IVFFlat cosine '
  'indexes via REINDEX INDEX, recording the resulting relfilenode as clean. '
  'Superusers may pass NULL to recover all indexes in the current database; '
  'index owners may pass a specific index.';

-- Reset retry backoff/attempts on failed/contaminated/unknown indexes and spawn background recovery.
CREATE FUNCTION pg_cuvs_retry_ivfflat_cosine_recovery(target regclass DEFAULT NULL)
RETURNS TABLE (
    index_oid oid, index_name text, previous_state text, new_state text
)
AS 'MODULE_PATHNAME', 'pg_cuvs_retry_ivfflat_cosine_recovery'
LANGUAGE C VOLATILE;
COMMENT ON FUNCTION pg_cuvs_retry_ivfflat_cosine_recovery(regclass) IS
  'Reset retry backoff and attempt counters for failed, contaminated, or unknown '
  'IVFFlat cosine indexes and immediately spawn background audit or REINDEX '
  'INDEX CONCURRENTLY without restarting PostgreSQL (requires '
  'shared_preload_libraries = ''pg_cuvs''). Superusers may pass NULL to retry '
  'all eligible indexes in the current database; index owners may pass a target.';

SELECT pg_cuvs_init_ivfflat_cosine_audit();
