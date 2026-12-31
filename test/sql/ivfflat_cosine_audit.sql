-- ivfflat_cosine_audit.sql: production Tier-1 coverage for
-- pg_cuvs_audit_ivfflat_cosine(), pg_cuvs_ivfflat_cosine_recovery_status(),
-- pg_cuvs_recover_ivfflat_cosine(), build-time clean recording, DROP cleanup,
-- pg_extension_config_dump registration, and cuvs.ivfflat_cosine_auto_recover GUC.

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;

SHOW cuvs.ivfflat_cosine_auto_recover;
SHOW cuvs.ivfflat_cosine_max_workers;

-- State table must be registered with pg_extension_config_dump for pg_upgrade.
SELECT 'pg_cuvs_ivfflat_cosine_state'::regclass::oid = ANY(extconfig) AS state_dumped_on_upgrade
FROM pg_extension
WHERE extname = 'pg_cuvs';

CREATE TABLE ivf_aud_vec (id int primary key, v vector(4));
INSERT INTO ivf_aud_vec VALUES
    (1, '[0.01, 0.001, 0, 0]'),
    (2, '[0.5, 0.1, 0, 0]'),
    (3, '[100, 100, 0, 0]'),
    (4, '[-1, 0, 0, 0]'),
    (5, '[0, 0, 0, 0]'),
    (6, NULL),
    (7, '[1e-40, 2e-40, 0, 0]');

CREATE INDEX ivf_aud_vec_nat ON ivf_aud_vec USING ivfflat (v vector_cosine_ops) WITH (lists = 2);
CREATE INDEX ivf_aud_vec_l2  ON ivf_aud_vec USING ivfflat (v vector_l2_ops) WITH (lists = 2);
SELECT pg_cuvs_build_ivfflat('ivf_aud_vec'::regclass, 'v', 'ivf_aud_vec_exp', 2, 'vector_cosine_ops') IS NOT NULL AS built_vec_exp;

CREATE TABLE ivf_aud_hv (id int primary key, h halfvec(4));
INSERT INTO ivf_aud_hv VALUES
    (1, '[0.01, 0.001, 0, 0]'),
    (2, '[0.5, 0.1, 0, 0]'),
    (3, '[100, 100, 0, 0]'),
    (4, '[-1, 0, 0, 0]'),
    (5, '[0, 0, 0, 0]'),
    (6, NULL);

CREATE INDEX ivf_aud_hv_nat ON ivf_aud_hv USING ivfflat (h halfvec_cosine_ops) WITH (lists = 2);
SELECT pg_cuvs_build_ivfflat('ivf_aud_hv'::regclass, 'h', 'ivf_aud_hv_exp', 2, 'halfvec_cosine_ops') IS NOT NULL AS built_hv_exp;

-- Build-time hooks recorded both native CREATE INDEX and pg_cuvs_build_ivfflat as clean at current relfilenode.
SELECT count(*) AS tracked_clean_rows
FROM pg_cuvs_ivfflat_cosine_state s
JOIN pg_class c ON c.oid = s.index_oid
WHERE s.index_oid IN ('ivf_aud_vec_nat'::regclass, 'ivf_aud_vec_exp'::regclass,
                      'ivf_aud_hv_nat'::regclass,  'ivf_aud_hv_exp'::regclass)
  AND s.relfilenode = c.relfilenode
  AND s.status = 'clean';

-- Native REINDEX updates relfilenode in state table to clean at new relfilenode.
REINDEX INDEX ivf_aud_vec_nat;
SELECT s.status, s.relfilenode = c.relfilenode AS relnum_matches
FROM pg_cuvs_ivfflat_cosine_state s
JOIN pg_class c ON c.oid = s.index_oid
WHERE s.index_oid = 'ivf_aud_vec_nat'::regclass;

-- Read-only audit across all cosine IVFFlat indexes: zero false positives
SELECT index_name, opclass, needs_reindex, pages_scanned > 0 AS scanned,
       tuples_scanned, non_unit_tuples, zero_norm_tuples
FROM pg_cuvs_audit_ivfflat_cosine()
WHERE index_name LIKE '%ivf_aud_%'
ORDER BY index_name;

-- Single-target audit
SELECT index_name, opclass, needs_reindex, non_unit_tuples, zero_norm_tuples
FROM pg_cuvs_audit_ivfflat_cosine('ivf_aud_vec_nat'::regclass);

-- Manual recovery and background retry SRFs on an already-clean index report already_clean / clean
SELECT index_name, action
FROM pg_cuvs_recover_ivfflat_cosine('ivf_aud_vec_nat'::regclass);
SELECT index_name, previous_state, new_state
FROM pg_cuvs_retry_ivfflat_cosine_recovery('ivf_aud_vec_nat'::regclass);

-- Non-cosine / non-index rejection
\set ON_ERROR_STOP off
SELECT * FROM pg_cuvs_audit_ivfflat_cosine('ivf_aud_vec_l2'::regclass);
SELECT * FROM pg_cuvs_audit_ivfflat_cosine('ivf_aud_vec'::regclass);
SELECT * FROM pg_cuvs_recover_ivfflat_cosine('ivf_aud_vec_l2'::regclass);
SELECT * FROM pg_cuvs_retry_ivfflat_cosine_recovery('ivf_aud_vec_l2'::regclass);
\set ON_ERROR_STOP on

-- Querying clean native & exported indexes uses Index Scan with 0 exclusions / 0 rebuild attempts
SET enable_seqscan = off;
SET ivfflat.probes = 2;
SELECT count(*) AS vec_rows FROM (
    SELECT id FROM ivf_aud_vec ORDER BY v <=> '[1,0,0,0]'::vector(4) LIMIT 10
) s;
SELECT count(*) AS hv_rows FROM (
    SELECT id FROM ivf_aud_hv ORDER BY h <=> '[1,0,0,0]'::halfvec(4) LIMIT 10
) s;

SELECT index_name, state, excluded_plans, attempts,
       detected_at IS NULL AS no_detect,
       rebuild_started_at IS NULL AS no_rebuild,
       last_error IS NULL AS no_error
FROM pg_cuvs_ivfflat_cosine_recovery_status()
WHERE db_oid = (SELECT oid FROM pg_database WHERE datname = current_database())
  AND index_name LIKE '%ivf_aud_%'
ORDER BY index_name;

-- Non-owner without SELECT privilege cannot inspect private indexes, toggle PGC_SUSET GUC,
-- read internal state table, call superuser init audit, or recover others' indexes
CREATE ROLE ivf_aud_unpriv LOGIN;
REVOKE ALL ON TABLE ivf_aud_vec, ivf_aud_hv FROM PUBLIC;
SET ROLE ivf_aud_unpriv;
SELECT count(*) AS unpriv_audit_rows
FROM pg_cuvs_audit_ivfflat_cosine()
WHERE index_name LIKE '%ivf_aud_%';
SELECT count(*) AS unpriv_status_rows
FROM pg_cuvs_ivfflat_cosine_recovery_status()
WHERE index_name LIKE '%ivf_aud_%';
\set ON_ERROR_STOP off
SELECT * FROM pg_cuvs_audit_ivfflat_cosine('ivf_aud_vec_nat'::regclass);
SELECT * FROM pg_cuvs_recover_ivfflat_cosine('ivf_aud_vec_nat'::regclass);
SELECT * FROM pg_cuvs_recover_ivfflat_cosine();
SELECT * FROM pg_cuvs_retry_ivfflat_cosine_recovery('ivf_aud_vec_nat'::regclass);
SELECT * FROM pg_cuvs_retry_ivfflat_cosine_recovery();
SET cuvs.ivfflat_cosine_auto_recover = off;
SELECT pg_cuvs_init_ivfflat_cosine_audit();
SELECT count(*) FROM pg_cuvs_ivfflat_cosine_state;
\set ON_ERROR_STOP on
RESET ROLE;

-- Superuser GUC toggle
SET cuvs.ivfflat_cosine_auto_recover = off;
SHOW cuvs.ivfflat_cosine_auto_recover;
RESET cuvs.ivfflat_cosine_auto_recover;

-- Cleanup: DROP removes state rows via OAT_DROP hook
RESET ivfflat.probes;
RESET enable_seqscan;
DROP TABLE ivf_aud_vec, ivf_aud_hv;
SELECT count(*) AS orphan_state_rows
FROM pg_cuvs_ivfflat_cosine_state s
LEFT JOIN pg_class c ON c.oid = s.index_oid
WHERE c.oid IS NULL;
DROP ROLE ivf_aud_unpriv;
