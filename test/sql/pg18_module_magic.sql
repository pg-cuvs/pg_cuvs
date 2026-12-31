-- pg18_module_magic.sql: verify PG_MODULE_MAGIC_EXT metadata via
-- pg_get_loaded_modules() on PostgreSQL 18+, and check that the compiled
-- PG_CUVS_VERSION matches pg_extension.extversion and pg_cuvs.control's
-- default_version (version-neutral on PG 16-17).

\set ON_ERROR_STOP on
SET client_min_messages = warning;

CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;

CREATE FUNCTION pg_temp._mm_check() RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
    is_pg18   boolean := current_setting('server_version_num')::int >= 180000;
    m_name    text;
    m_ver     text;
    ext_ver   text;
    ctrl_ver  text;
    row_count int;
BEGIN
    IF NOT is_pg18 THEN
        RETURN true;
    END IF;

    SELECT extversion INTO ext_ver
    FROM pg_extension
    WHERE extname = 'pg_cuvs';

    SELECT default_version INTO ctrl_ver
    FROM pg_available_extensions
    WHERE name = 'pg_cuvs';

    SELECT count(*), min(module_name), min(version)
    INTO row_count, m_name, m_ver
    FROM pg_get_loaded_modules()
    WHERE file_name LIKE 'pg_cuvs%';

    IF row_count <> 1 THEN
        RAISE EXCEPTION 'expected 1 pg_cuvs entry in pg_get_loaded_modules(), got %', row_count;
    END IF;
    IF m_name IS DISTINCT FROM 'pg_cuvs' THEN
        RAISE EXCEPTION 'expected PG_MODULE_MAGIC_EXT module_name = pg_cuvs, got %', m_name;
    END IF;
    IF m_ver IS DISTINCT FROM ext_ver OR m_ver IS DISTINCT FROM ctrl_ver THEN
        RAISE EXCEPTION 'PG_MODULE_MAGIC_EXT version (%) mismatches extversion (%) or control default (%)',
            m_ver, ext_ver, ctrl_ver;
    END IF;
    RETURN true;
END $$;

SELECT pg_temp._mm_check() AS pg18_module_magic_ok;
