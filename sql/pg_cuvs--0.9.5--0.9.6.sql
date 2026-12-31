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
