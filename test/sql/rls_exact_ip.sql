-- The exact pass of the row-level security calls, with the inner product and the cosine distance, in more than one chunk.
-- The chunks of the pass are merged by distance, and for the inner product (larger is nearer) the order of the merge is the other way round: nothing
-- tested a merge with that metric (rls_exact_metrics uses one chunk, rls_exact_pass uses L2), and a merge the wrong way round gave the farthest rows.
-- Here the caller owns the rows that are FARTHEST from the query under each metric, so every call ends in the exact pass.
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
-- These tests oracle exact rankings and are built around the 2000-row exact candidate round. Use
-- brute-force candidates: a full-length approximate CAGRA list is not an exact nearest-first prefix.
SET cuvs.search_mode = 'brute_force';
DROP ROLE IF EXISTS ri_alice;
RESET client_min_messages;
CREATE ROLE ri_alice;
CREATE TABLE ri_ip (id int, owner_name text, v vector(4));
INSERT INTO ri_ip SELECT g, CASE WHEN g <= 40 THEN 'ri_alice' ELSE 'ri_bob' END, ARRAY[g / 3000.0, 0.01 * (g % 13), 0, 0]::vector
  FROM generate_series(1, 3000) g;
CREATE TABLE ri_cos (id int, owner_name text, v vector(4));
-- the angle to the +x axis grows with the id; alice owns the largest angles
INSERT INTO ri_cos SELECT g, CASE WHEN g > 2960 THEN 'ri_alice' ELSE 'ri_bob' END, ARRAY[cos(g / 3000.0 * 1.2), sin(g / 3000.0 * 1.2), 0, 0]::vector
  FROM generate_series(1, 3000) g;
CREATE INDEX ri_ip_idx ON ri_ip USING cagra (v vector_ip_ops);
CREATE INDEX ri_cos_idx ON ri_cos USING cagra (v vector_cosine_ops);
ANALYZE ri_ip; ANALYZE ri_cos;
GRANT SELECT ON ri_ip, ri_cos TO PUBLIC;
ALTER TABLE ri_ip ENABLE ROW LEVEL SECURITY;
ALTER TABLE ri_cos ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON ri_ip USING (owner_name = current_user);
CREATE POLICY own ON ri_cos USING (owner_name = current_user);

-- the distance order of the call against the order of ORDER BY, same rows in the same order
CREATE FUNCTION ri_check(p_tbl regclass, p_op text, p_k int) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE got tid[]; want tid[];
BEGIN
  EXECUTE format('SELECT array_agg(ctid ORDER BY ord) FROM (SELECT ctid, row_number() OVER () AS ord FROM pg_cuvs_batch_search(%L::regclass, ARRAY[%L::vector], %s)) s',
                 p_tbl, '[1,0,0,0]', p_k) INTO got;
  EXECUTE format('SELECT array_agg(ctid ORDER BY d, ctid) FROM (SELECT ctid, v %s %L::vector AS d FROM %s ORDER BY v %s %L::vector, ctid LIMIT %s) s',
                 p_op, '[1,0,0,0]', p_tbl, p_op, '[1,0,0,0]', p_k) INTO want;
  RETURN got IS NOT DISTINCT FROM want;
END $$;
GRANT EXECUTE ON FUNCTION ri_check(regclass, text, int) TO PUBLIC;

-- the chunk size is a setting of the superuser: set it before the role is
SET cuvs.rls_exact_chunk_keys = 1;
SET ROLE ri_alice; SELECT 'ip chunk 1' AS what, ri_check('ri_ip', '<#>', 30) AS same_order; RESET ROLE;
SET cuvs.rls_exact_chunk_keys = 7;
SET ROLE ri_alice; SELECT 'ip chunk 7' AS what, ri_check('ri_ip', '<#>', 30) AS same_order; RESET ROLE;
SET ROLE ri_alice; SELECT 'ip chunk 7, k 5' AS what, ri_check('ri_ip', '<#>', 5) AS same_order; RESET ROLE;
SET ROLE ri_alice; SELECT 'cosine chunk 7' AS what, ri_check('ri_cos', '<=>', 30) AS same_order; RESET ROLE;
RESET cuvs.rls_exact_chunk_keys;
SET ROLE ri_alice; SELECT 'ip one chunk' AS what, ri_check('ri_ip', '<#>', 30) AS same_order; RESET ROLE;
SET ROLE ri_alice; SELECT 'cosine one chunk' AS what, ri_check('ri_cos', '<=>', 30) AS same_order; RESET ROLE;
DROP TABLE ri_ip, ri_cos;
DROP FUNCTION ri_check(regclass, text, int);
DROP ROLE ri_alice;
