-- pg_cuvs upgrade: 0.9.2 -> 0.9.3
\echo Use "ALTER EXTENSION pg_cuvs UPDATE TO '0.9.3'" to load this file. \quit

-- 0.9.3 creates no SQL object so far: the catalog is the one 0.9.2 creates, with the grants below.
-- A SQL change that 0.9.3 needs is appended here and, identically, to
-- pg_cuvs--0.9.3.sql. The scripts of 0.9.2 and earlier are never edited again.

-- Row-level security and the statistics views (0.9.3). The views only wrap the functions, and the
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

