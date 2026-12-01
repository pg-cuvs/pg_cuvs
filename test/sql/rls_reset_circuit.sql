-- rls_reset_circuit.sql -- pg_cuvs_reset_circuit(index) is for the owner of the index and for superusers.
--
-- The call names an index by OID, says in a NOTICE that a breaker was reset for it, and clears the breaker
-- of the calling backend; before 0.9.3 any role could call it for any index (a role with no privilege on
-- the table included). pg_monitor and pg_read_all_stats are read roles and are not owners.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP ROLE IF EXISTS rls_r_owner;
DROP ROLE IF EXISTS rls_r_alice;
DROP ROLE IF EXISTS rls_r_nogrant;
DROP ROLE IF EXISTS rls_r_admin;
DROP ROLE IF EXISTS rls_r_monitor;
DROP ROLE IF EXISTS rls_r_readall;
DROP ROLE IF EXISTS rls_r_super;
RESET client_min_messages;
CREATE ROLE rls_r_owner;
CREATE ROLE rls_r_alice;
CREATE ROLE rls_r_nogrant;
CREATE ROLE rls_r_admin BYPASSRLS;
CREATE ROLE rls_r_monitor IN ROLE pg_monitor;
CREATE ROLE rls_r_readall IN ROLE pg_read_all_stats;
CREATE ROLE rls_r_super SUPERUSER;

CREATE TABLE rls_r_t (id int, v vector(4));
INSERT INTO rls_r_t SELECT g, ARRAY[g / 100.0, 0, 0, 0]::vector FROM generate_series(1, 200) g;
CREATE INDEX rls_r_idx ON rls_r_t USING cagra (v vector_l2_ops);
ALTER TABLE rls_r_t OWNER TO rls_r_owner;
GRANT SELECT ON rls_r_t TO rls_r_alice, rls_r_admin;

CREATE TABLE rls_r_outcome (caller text, outcome text);
GRANT ALL ON rls_r_outcome TO PUBLIC;
CREATE FUNCTION rls_r_try(p_caller text) RETURNS void LANGUAGE plpgsql AS $$
BEGIN
  EXECUTE 'SET LOCAL ROLE ' || p_caller;
  BEGIN
    PERFORM pg_cuvs_reset_circuit('rls_r_idx'::regclass);
    INSERT INTO rls_r_outcome VALUES (p_caller, 'reset');
  EXCEPTION WHEN insufficient_privilege THEN
    INSERT INTO rls_r_outcome VALUES (p_caller, 'denied');
  END;
  RESET ROLE;
END $$;

SET client_min_messages = warning;
SELECT rls_r_try(r) FROM unnest(ARRAY['rls_r_owner', 'rls_r_alice', 'rls_r_nogrant', 'rls_r_admin', 'rls_r_monitor',
                                      'rls_r_readall', 'rls_r_super']) r;
RESET client_min_messages;
SELECT caller, outcome FROM rls_r_outcome ORDER BY caller;

-- An OID that is no index is an error for every caller, a superuser included (as for pg_cuvs_load, pin and
-- unload): 42P01 when no relation has it, 42809 for a table.
CREATE TABLE rls_r_bad (caller text, target text, sqlstate text);
GRANT ALL ON rls_r_bad TO PUBLIC;
CREATE FUNCTION rls_r_try_bad(p_caller text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE t text;
BEGIN
  EXECUTE 'SET LOCAL ROLE ' || p_caller;
  FOREACH t IN ARRAY ARRAY['no relation', 'a table'] LOOP
    BEGIN
      PERFORM pg_cuvs_reset_circuit(CASE t WHEN 'no relation' THEN 999999999::oid::regclass ELSE 'rls_r_t'::regclass END);
      INSERT INTO rls_r_bad VALUES (p_caller, t, 'no error');
    EXCEPTION WHEN OTHERS THEN
      INSERT INTO rls_r_bad VALUES (p_caller, t, SQLSTATE);
    END;
  END LOOP;
  RESET ROLE;
END $$;
SET client_min_messages = warning;
SELECT rls_r_try_bad(r) FROM unnest(ARRAY['rls_r_owner', 'rls_r_nogrant', 'rls_r_super']) r;
RESET client_min_messages;
SELECT caller, target, sqlstate FROM rls_r_bad ORDER BY caller, target;

-- ---- cleanup ----
SET client_min_messages = warning;
DROP TABLE rls_r_t, rls_r_outcome, rls_r_bad CASCADE;
DROP FUNCTION rls_r_try(text), rls_r_try_bad(text);
DROP ROLE rls_r_owner;
DROP ROLE rls_r_alice;
DROP ROLE rls_r_nogrant;
DROP ROLE rls_r_admin;
DROP ROLE rls_r_monitor;
DROP ROLE rls_r_readall;
DROP ROLE rls_r_super;
