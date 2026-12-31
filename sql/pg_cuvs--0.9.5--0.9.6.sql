-- pg_cuvs upgrade: 0.9.5 -> 0.9.6
\echo Use "ALTER EXTENSION pg_cuvs UPDATE TO '0.9.6'" to load this file. \quit

-- A SQL change that 0.9.6 needs is appended here and, identically, to
-- pg_cuvs--0.9.6.sql. The scripts of 0.9.5 and earlier are never edited again.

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

COMMENT ON FUNCTION pg_cuvs_build_ivfflat(regclass, text, text, integer, text) IS
  'Build a standard pgvector ivfflat index using GPU IVF-Flat training. '
  'Supports vector (l2/ip/cosine), halfvec (l2/ip/cosine), and bit (hamming, '
  'column or expression) on verified pgvector 0.7/0.8/1.0 formats. Requires table ownership.';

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
