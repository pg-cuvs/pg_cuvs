-- A caller a row-level security policy applies to gets no hidden row from a call for more results than a CAGRA search returns
-- (review of 5174851d, M-1). Such a call skips the candidate rounds and ends in the exact pass; nothing else guarded that path, and a
-- build that applied the policy to k <= 1024 only returned every hidden row for k = 1100 and 2000. The answer must also be the rows an
-- ORDER BY query of the caller returns.
-- REQUIRES: pg_cuvs_server running (the CPU shim is enough); cuvs.index_dir writable.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
DROP ROLE IF EXISTS rb_alice;
RESET client_min_messages;
CREATE ROLE rb_alice;
CREATE TABLE rb_t (id int, owner_name text, v vector(4));
-- 6000 rows; alice owns every other one (3000), the rest belongs to someone else and is interleaved with hers
INSERT INTO rb_t SELECT g, CASE WHEN g % 2 = 0 THEN 'rb_alice' ELSE 'rb_other' END,
                        ARRAY[g / 6000.0, (g % 7) / 7.0, (g % 11) / 11.0, 0]::vector
  FROM generate_series(1, 6000) g;
CREATE INDEX rb_idx ON rb_t USING cagra (v vector_l2_ops);
ANALYZE rb_t;
GRANT SELECT ON rb_t TO PUBLIC;
ALTER TABLE rb_t ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON rb_t USING (owner_name = current_user);
-- every key of the table, whoever asks (a whitelist that names hidden rows)
CREATE FUNCTION rb_all_keys() RETURNS bigint[] LANGUAGE sql SECURITY DEFINER SET row_security = off AS
$$ SELECT array_agg((((ctid::text::point)[0])::bigint << 16) | ((ctid::text::point)[1])::bigint) FROM rb_t $$;
GRANT EXECUTE ON FUNCTION rb_all_keys() TO PUBLIC;

SET ROLE rb_alice;
-- batch function, CAGRA mode: k above 1024
SELECT k, count(*) AS rows,
       count(*) FILTER (WHERE ctid NOT IN (SELECT ctid FROM rb_t)) AS hidden,
       count(*) FILTER (WHERE ctid IN (SELECT ctid FROM rb_t ORDER BY v <-> '[0.5,0.2,0.3,0]', id LIMIT 2000)) AS in_the_nearest_2000
  FROM (VALUES (1100), (2000)) s(k),
       LATERAL pg_cuvs_batch_search('rb_t'::regclass, ARRAY['[0.5,0.2,0.3,0]'::vector], k)
 GROUP BY k ORDER BY k;
WITH got AS (SELECT ctid FROM pg_cuvs_batch_search('rb_t'::regclass, ARRAY['[0.5,0.2,0.3,0]'::vector], 1100)),
     want AS (SELECT ctid FROM rb_t ORDER BY v <-> '[0.5,0.2,0.3,0]', id LIMIT 1100)
SELECT (SELECT count(*) FROM got WHERE ctid IN (SELECT ctid FROM want)) AS same_as_order_by;
-- cuvs_filtered_knn without a whitelist and with one that names hidden rows
SELECT k, count(*) AS rows, count(*) FILTER (WHERE ctid NOT IN (SELECT ctid FROM rb_t)) AS hidden
  FROM (VALUES (1100), (2000)) s(k),
       LATERAL cuvs_filtered_knn('rb_idx'::regclass, '[0.5,0.2,0.3,0]'::vector, NULL::bigint[], k)
 GROUP BY k ORDER BY k;
SELECT k, count(*) AS rows, count(*) FILTER (WHERE ctid NOT IN (SELECT ctid FROM rb_t)) AS hidden
  FROM (VALUES (1100), (2000)) s(k),
       LATERAL cuvs_filtered_knn('rb_idx'::regclass, '[0.5,0.2,0.3,0]'::vector, rb_all_keys(), k)
 GROUP BY k ORDER BY k;
-- more than the caller can see: it gets what it can see
SELECT count(*) AS rows, count(*) FILTER (WHERE ctid NOT IN (SELECT ctid FROM rb_t)) AS hidden
  FROM pg_cuvs_batch_search('rb_t'::regclass, ARRAY['[0.5,0.2,0.3,0]'::vector], 2000);
RESET ROLE;
-- the same table after a row was added to the graph (the exact pass reads the table)
INSERT INTO rb_t VALUES (7000, 'rb_other', '[0.5,0.2,0.3,0]');
SET ROLE rb_alice;
SELECT count(*) AS rows, count(*) FILTER (WHERE ctid NOT IN (SELECT ctid FROM rb_t)) AS hidden
  FROM pg_cuvs_batch_search('rb_t'::regclass, ARRAY['[0.5,0.2,0.3,0]'::vector], 1500);
RESET ROLE;
DROP TABLE rb_t;
DROP FUNCTION rb_all_keys();
DROP ROLE rb_alice;
