-- pg_cuvs upgrade: 0.9.4 -> 0.9.5
\echo Use "ALTER EXTENSION pg_cuvs UPDATE TO '0.9.5'" to load this file. \quit

-- A SQL change that 0.9.5 needs is appended here and, identically, to
-- pg_cuvs--0.9.5.sql. The scripts of 0.9.4 and earlier are never edited again.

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
  'column or expression) on verified pgvector 0.7/0.8 formats. Requires table ownership.';
