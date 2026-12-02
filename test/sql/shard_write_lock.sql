-- shard_write_lock.sql: a sharded CAGRA index is read-only until pg_cuvs supports MVCC for it
-- (decision 2026-12-02). INSERT, COPY and an UPDATE that adds an index entry stop with SQLSTATE 0A000,
-- the message names the index, and the HINT says how to make it writable again. Before, such a row
-- went to the index's .delta sidecar only. A HOT update, DELETE and searches still work.
--
-- A page-format build refuses cuvs.shard_count > 1, so there the index is unsharded and every write
-- succeeds. Each check compares the result with what this build should answer, so both builds print
-- the same lines.
\set ON_ERROR_STOP on

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pg_cuvs;
RESET client_min_messages;

SET cuvs.index_dir = '/tmp/cuvs_indexes';
SELECT current_setting('cuvs.page_resident_search', true) IS NOT NULL AS page_build \gset

-- The SQLSTATE, message, detail and hint of a statement, or 'ok'.
CREATE FUNCTION sw_try(stmt text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    st text; msg text; det text; hnt text;
BEGIN
    EXECUTE stmt;
    RETURN 'ok';
EXCEPTION WHEN OTHERS THEN
    GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, msg = MESSAGE_TEXT, det = PG_EXCEPTION_DETAIL, hnt = PG_EXCEPTION_HINT;
    RETURN st || ' | ' || msg || ' | ' || det || ' | ' || hnt;
END $$;

-- 'as expected', or what the statement answered instead.
CREATE FUNCTION sw_expect(stmt text, expected text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    r text := sw_try(stmt);
BEGIN
    RETURN CASE WHEN r = expected THEN 'as expected' ELSE r END;
END $$;

-- What a refused write of sw_idx answers on this build.
SELECT CASE WHEN :'page_build'::boolean THEN 'ok' ELSE
    '0A000 | pg_cuvs: sharded index "sw_idx" does not accept new rows | A sharded CAGRA index is read-only until '
    'pg_cuvs supports MVCC for it: INSERT, COPY and an UPDATE that adds an index entry are refused; DELETE, VACUUM '
    'and searches work. | To write to the table, rebuild the index as a single-GPU CAGRA index: SET '
    'cuvs.shard_count = 1; REINDEX INDEX sw_idx;' END AS refused \gset

-- fillfactor 50 leaves room on every page for a HOT update.
CREATE TABLE sw (id int, embedding vector(4), note text) WITH (fillfactor = 50);
INSERT INTO sw SELECT g, format('[%s,%s,1,0]', g, g % 7)::vector, 'n' FROM generate_series(1, 200) g;
CREATE INDEX sw_id ON sw (id);
SET client_min_messages = warning;
\if :page_build
\else
SET cuvs.shard_count = 2;
\endif
CREATE INDEX sw_idx ON sw USING cagra (embedding vector_l2_ops);
RESET cuvs.shard_count;
RESET client_min_messages;
SET enable_seqscan = off;

-- Searches answer.
SELECT count(*) = 3 AS search_answers FROM (SELECT id FROM sw ORDER BY embedding <-> '[3,3,1,0]' LIMIT 3) s;

-- INSERT, multi-row INSERT ... SELECT and COPY are refused.
SELECT sw_expect($q$INSERT INTO sw VALUES (901, '[900,0,1,0]', 'n')$q$, :'refused') AS insert_refused;
SELECT sw_expect($q$INSERT INTO sw SELECT 902 + g, '[1,2,3,4]', 'n' FROM generate_series(1, 3) g$q$, :'refused')
    AS insert_select_refused;
COPY (SELECT 950, '[9,5,0,0]', 'n') TO '/tmp/pg_cuvs_shard_write_lock.copy';
SELECT sw_expect($q$COPY sw FROM '/tmp/pg_cuvs_shard_write_lock.copy'$q$, :'refused') AS copy_refused;

-- An UPDATE that changes the vector, and an UPDATE of another indexed column (not HOT), are refused.
-- (Setting the vector to the value it already has is a HOT update and adds no index entry.)
SELECT sw_expect($q$UPDATE sw SET embedding = '[55,5,1,0]' WHERE id = 5$q$, :'refused') AS update_vector_refused;
SELECT sw_expect($q$UPDATE sw SET id = 1005 WHERE id = 5$q$, :'refused') AS update_non_hot_refused;

-- A HOT update (no indexed column changes, room on the page), a row with a NULL vector (no index
-- entry) and DELETE work.
SELECT sw_try($q$UPDATE sw SET note = 'hot' WHERE id = 6$q$) AS hot_update;
SELECT sw_try($q$INSERT INTO sw VALUES (960, NULL, 'n')$q$) AS null_vector_insert;
SELECT sw_try($q$DELETE FROM sw WHERE id = 7$q$) AS delete_works;

-- Rebuilt as a single-GPU index, as the hint says, it takes new rows.
SET client_min_messages = warning;
SET cuvs.shard_count = 1;
REINDEX INDEX sw_idx;
RESET cuvs.shard_count;
RESET client_min_messages;
SELECT sw_try($q$INSERT INTO sw VALUES (970, '[970,0,1,0]', 'n')$q$) AS insert_after_reindex;

RESET enable_seqscan;
DROP TABLE sw;
DROP FUNCTION sw_expect(text, text);
DROP FUNCTION sw_try(text);
