-- The candidate rounds of the row-level-security calls must not take a short candidate list for "the index has nothing more"
-- (review of 56b31f71, S-2). A CAGRA search is approximate: it can return fewer results than asked although the index holds
-- more. Here the rows the caller can see lie beyond the nearest 20 and beyond the nearest 40 of the query, so a daemon that
-- cuts its candidate lists to 20 (make installcheck-shortlist: CUVS_SHIM_CAGRA_RETURN_AT_MOST) returns no visible row in the
-- first round; the call must go on to the next round or the exact pass and give the exact answer, as it does with a daemon
-- that returns whole lists. The expected output is the same for both.
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP ROLE IF EXISTS rs_alice;
RESET client_min_messages;
CREATE ROLE rs_alice;
CREATE TABLE rs_t (id int, owner_name text, v vector(4));
-- rows 1..1500 belong to someone else; alice sees 1501..2000, the farthest from the origin
INSERT INTO rs_t SELECT g, CASE WHEN g > 1500 THEN 'rs_alice' ELSE 'rs_other' END, ARRAY[g / 2000.0, 0, 0, 0]::vector
  FROM generate_series(1, 2000) g;
CREATE INDEX rs_idx ON rs_t USING cagra (v vector_l2_ops);
ANALYZE rs_t;
GRANT SELECT ON rs_t TO PUBLIC;
ALTER TABLE rs_t ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON rs_t USING (owner_name = current_user);

CREATE FUNCTION rs_check(p_k int, p_q text) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE got int[]; want int[];
BEGIN
  SELECT array_agg(t.id ORDER BY b.distance, t.id) INTO got
    FROM pg_cuvs_batch_search('rs_t'::regclass, ARRAY[p_q::vector], p_k) b JOIN rs_t t ON t.ctid = b.ctid;
  SELECT array_agg(id ORDER BY d, id) INTO want
    FROM (SELECT id, v <-> p_q::vector AS d FROM rs_t ORDER BY v <-> p_q::vector, id LIMIT p_k) x;
  RETURN got IS NOT DISTINCT FROM want;
END $$;
GRANT EXECUTE ON FUNCTION rs_check(int, text) TO PUBLIC;

SET ROLE rs_alice;
-- nearest visible rows are far from the origin: all of the nearest 1024 are hidden
SELECT k, rs_check(k, '[0,0,0,0]') AS exact FROM (VALUES (4), (8), (10), (12)) s(k) ORDER BY k;
-- 1300: the 40 nearest are hidden, the visible rows start 200 rows away
SELECT k, rs_check(k, '[0.65,0,0,0]') AS exact FROM (VALUES (4), (8), (12)) s(k) ORDER BY k;
-- next to the visible rows: nothing special, the same answer
SELECT k, rs_check(k, '[0.95,0,0,0]') AS exact FROM (VALUES (4), (8), (12)) s(k) ORDER BY k;
RESET ROLE;
DROP TABLE rs_t;
DROP FUNCTION rs_check(int, text);
DROP ROLE rs_alice;
