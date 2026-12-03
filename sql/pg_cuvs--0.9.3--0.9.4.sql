-- pg_cuvs upgrade: 0.9.3 -> 0.9.4
\echo Use "ALTER EXTENSION pg_cuvs UPDATE TO '0.9.4'" to load this file. \quit

-- A SQL change that 0.9.4 needs is appended here and, identically, to
-- pg_cuvs--0.9.4.sql. The scripts of 0.9.3 and earlier are never edited again.

-- The handler now names the C symbol pg_cuvs_hnsw_handler_c1p (see pg_cuvs--0.9.4.sql).
CREATE OR REPLACE FUNCTION pg_cuvs_hnsw_handler(internal)
RETURNS index_am_handler
AS '$libdir/pg_cuvs', 'pg_cuvs_hnsw_handler_c1p'
LANGUAGE C;

CREATE FUNCTION pg_cuvs_cover_invalidate_all()
RETURNS bigint
AS '$libdir/pg_cuvs', 'pg_cuvs_cover_invalidate_all'
LANGUAGE C;

REVOKE ALL ON FUNCTION pg_cuvs_cover_invalidate_all() FROM PUBLIC;

-- This update is the way out of an emergency rollback too (pg_cuvs_cover_breakglass()): whatever carries a guarantee mark is
-- taken off first, and only then does the marker go. An index built before this update has no mark, so for a plain update
-- this changes nothing.
SELECT pg_cuvs_cover_invalidate_all();
DROP FUNCTION IF EXISTS pg_cuvs_cover_breakglass_marker();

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
