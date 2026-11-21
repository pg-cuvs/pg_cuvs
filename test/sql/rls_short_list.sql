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

-- The answer is compared by the distances of its rows, not by their ids: two rows whose distances to the query are exactly equal
-- (ids 1898 and 1902 for the query [0.95,0,0,0]) are both a right answer where they cross the border of the k results, and
-- which of the two an approximate search returns differs between builds of the same index. A wrong answer (a row that is not
-- visible, a row too far, a row twice, fewer rows) has other distances.
CREATE FUNCTION rs_dists(p_ids int[], p_q text) RETURNS float8[] LANGUAGE sql AS $$
  SELECT array_agg(v <-> p_q::vector ORDER BY v <-> p_q::vector) FROM rs_t WHERE id = ANY (p_ids)
$$;
CREATE FUNCTION rs_same_as_heap(p_ids int[], p_k int, p_q text) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE want float8[];
BEGIN
  SELECT array_agg(d ORDER BY d) INTO want
    FROM (SELECT v <-> p_q::vector AS d FROM rs_t ORDER BY v <-> p_q::vector LIMIT p_k) x;
  RETURN cardinality(p_ids) = p_k AND rs_dists(p_ids, p_q) IS NOT DISTINCT FROM want;
END $$;
CREATE FUNCTION rs_check(p_k int, p_q text) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE got int[];
BEGIN
  SELECT array_agg(t.id) INTO got
    FROM pg_cuvs_batch_search('rs_t'::regclass, ARRAY[p_q::vector], p_k) b JOIN rs_t t ON t.ctid = b.ctid;
  RETURN rs_same_as_heap(got, p_k, p_q);
END $$;
GRANT EXECUTE ON FUNCTION rs_dists(int[], text), rs_same_as_heap(int[], int, text), rs_check(int, text) TO PUBLIC;

SET ROLE rs_alice;
-- nearest visible rows are far from the origin: all of the nearest 1024 are hidden
SELECT k, rs_check(k, '[0,0,0,0]') AS exact FROM (VALUES (4), (8), (10), (12)) s(k) ORDER BY k;
-- 1300: the 40 nearest are hidden, the visible rows start 200 rows away
SELECT k, rs_check(k, '[0.65,0,0,0]') AS exact FROM (VALUES (4), (8), (12)) s(k) ORDER BY k;
-- next to the visible rows: nothing special, the same answer
SELECT k, rs_check(k, '[0.95,0,0,0]') AS exact FROM (VALUES (4), (8), (12)) s(k) ORDER BY k;
-- the comparison itself: the tie partner of the border row is the same answer, a row farther away or a row twice is not
SELECT rs_same_as_heap(ARRAY[1900, 1899, 1901, 1898], 4, '[0.95,0,0,0]') AS heap_ids,
       rs_same_as_heap(ARRAY[1900, 1899, 1901, 1902], 4, '[0.95,0,0,0]') AS tie_partner,
       rs_same_as_heap(ARRAY[1900, 1899, 1901, 1903], 4, '[0.95,0,0,0]') AS farther,
       rs_same_as_heap(ARRAY[1900, 1899, 1901, 1901], 4, '[0.95,0,0,0]') AS twice,
       rs_same_as_heap(ARRAY[1900, 1899, 1901], 4, '[0.95,0,0,0]') AS fewer,
       rs_same_as_heap(ARRAY[1900, 1899, 1901, 1200], 4, '[0.95,0,0,0]') AS not_visible;
RESET ROLE;
DROP TABLE rs_t;
DROP FUNCTION rs_check(int, text);
DROP FUNCTION rs_same_as_heap(int[], int, text);
DROP FUNCTION rs_dists(int[], text);
DROP ROLE rs_alice;
