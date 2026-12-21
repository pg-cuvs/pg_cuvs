# AccessExclusiveLock serializes a refill with the transaction changing the index.
setup
{
  CREATE EXTENSION IF NOT EXISTS vector;
  CREATE EXTENSION IF NOT EXISTS pg_cuvs;
  SET cuvs.index_dir = '/tmp/cuvs_indexes';
  CREATE TABLE tw_lock (id int, v vector(4));
  INSERT INTO tw_lock SELECT g, ARRAY[g,0,0,0]::real[]::vector FROM generate_series(1,512) g;
  CREATE INDEX tw_lock_i ON tw_lock USING ivfpq (v vector_l2_ops) WITH (n_lists=4,pq_bits=8,pq_dim=2);
}
teardown { DROP TABLE tw_lock; }

session ddl
setup { SET cuvs.index_dir = '/tmp/cuvs_indexes'; }
step empty_table { BEGIN; TRUNCATE tw_lock; }
step publish { COMMIT; }
step restore { ROLLBACK; }

session writer
setup { SET cuvs.index_dir = '/tmp/cuvs_indexes'; SET client_min_messages = warning; }
step refill { INSERT INTO tw_lock VALUES (900, '[0,0,0,0]'); }
step nearest { SELECT id FROM tw_lock ORDER BY v <-> '[0,0,0,0]' LIMIT 1; }

permutation empty_table refill publish nearest
permutation empty_table refill restore
