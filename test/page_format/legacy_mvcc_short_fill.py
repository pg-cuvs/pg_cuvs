#!/usr/bin/env python3
"""Exercise legacy CAGRA IndexScan underfill on a private PG and daemon."""

import argparse
from pathlib import Path
import tempfile

from resident_overlay import session
from run import Cluster


def probe(client, table, index, expr, where, k, limit, expected):
    client.sql(f"SET LOCAL cuvs.k={k}; SET LOCAL enable_seqscan=off; "
               "SET LOCAL enable_indexscan=on; SET LOCAL cuvs.search_more=off")
    snapshot = client.sql("SELECT pg_current_snapshot()")
    distance = f"{expr} <-> '[0,0,0,0]'::vector"
    base = f"SELECT id, note, {distance} AS distance FROM {table} WHERE {where}"
    query = f"{base} ORDER BY {distance} LIMIT {limit}"
    plan = client.sql("EXPLAIN (COSTS OFF) " + query)
    assert f"Index Scan using {index} on {table}" in plan, plan
    actual = client.sql(query)
    assert client.sql(f"SELECT pg_cuvs_last_search_index() = '{index}'::regclass "
                      f"AND pg_cuvs_last_search_k() = {k}") == "t"
    stats = client.sql(f"SELECT coalesce(sum(fallback_count), 0) "
                       f"FROM pg_stat_gpu_fallback WHERE index_oid = '{index}'::regclass "
                       "AND last_reason = 'cagra_short_fill'")
    client.sql("SET LOCAL enable_seqscan=on; SET LOCAL enable_indexscan=off; "
               "SET LOCAL enable_indexonlyscan=off; SET LOCAL enable_bitmapscan=off")
    oracle = f"{base} ORDER BY ({distance}) + 0::float8, id LIMIT {limit}"
    assert "Seq Scan" in client.sql("EXPLAIN (COSTS OFF) " + oracle)
    heap = client.sql(oracle)
    assert client.sql("SELECT pg_current_snapshot()") == snapshot
    print(f"{index} k={k} limit={limit} refill_count={stats}: "
          f"index={actual.splitlines()} heap={heap.splitlines()}", flush=True)
    assert actual.splitlines() == heap.splitlines() == expected
    return int(stats)


def check(pg):
    with session(pg, "legacy-writer") as writer, session(pg, "legacy-reader") as reader:
        writer.sql("CREATE EXTENSION vector; CREATE EXTENSION pg_cuvs; "
                   "CREATE TABLE candidate(id int, v vector(4), active bool, note text) "
                   "WITH (fillfactor=70); "
                   "ALTER TABLE candidate ALTER v SET STORAGE PLAIN; "
                   "INSERT INTO candidate SELECT g, ARRAY[g + 2,0,0,0]::vector(4), "
                   "true, 'base' FROM generate_series(1,64) g; "
                   "INSERT INTO candidate VALUES (90, '[0,0,0,0]', false, 'excluded'); "
                   "CREATE INDEX candidate_idx ON candidate USING cagra "
                   "(v vector_l2_ops) WHERE active; "
                   "ANALYZE candidate; "
                   "CREATE ROLE legacy_reader; GRANT SELECT ON candidate TO legacy_reader")
        assert writer.sql("SELECT pg_relation_size('candidate_idx')") == "0"
        hot_before = writer.sql("SELECT ctid FROM candidate WHERE id=1")
        writer.sql("UPDATE candidate SET note='hot' WHERE id=1")
        hot_after = writer.sql("SELECT ctid FROM candidate WHERE id=1")
        assert hot_before != hot_after
        assert hot_before.split(",")[0] == hot_after.split(",")[0]
        print(f"HOT fixture: {hot_before} -> {hot_after}", flush=True)
        writer.sql("SELECT pg_stat_force_next_flush()")
        assert int(reader.sql("SELECT n_tup_hot_upd FROM pg_stat_user_tables "
                              "WHERE relname='candidate'")) == 1

        reader.sql("BEGIN ISOLATION LEVEL REPEATABLE READ; SET LOCAL ROLE legacy_reader")
        initial = probe(reader, "candidate", "candidate_idx", "v", "active",
                        3, 2, ["1|hot|3", "2|base|4"])
        assert initial == 0
        writer.sql("BEGIN; INSERT INTO candidate VALUES (91, '[1,0,0,0]', true, 'pending')")
        recovered = probe(reader, "candidate", "candidate_idx", "v", "active",
                          3, 3, ["1|hot|3", "2|base|4", "3|base|5"])
        assert recovered == initial + 1
        writer.sql("COMMIT")
        recovered = probe(reader, "candidate", "candidate_idx", "v", "active",
                          3, 3, ["1|hot|3", "2|base|4", "3|base|5"])
        assert recovered == initial + 2
        limited = probe(reader, "candidate", "candidate_idx", "v", "active",
                        3, 2, ["1|hot|3", "2|base|4"])
        assert limited == recovered + 1
        reader.sql("COMMIT")

        reader.sql("BEGIN ISOLATION LEVEL REPEATABLE READ; SET LOCAL ROLE legacy_reader")
        fresh = probe(reader, "candidate", "candidate_idx", "v", "active",
                      3, 2, ["91|pending|1", "1|hot|3"])
        assert fresh == limited
        reader.sql("COMMIT")

        expr = "(v + '[0,0,0,0]'::vector)::vector(4)"
        writer.sql("CREATE TABLE computed AS SELECT * FROM candidate WHERE id <= 64; "
                   f"CREATE INDEX computed_idx ON computed USING cagra (({expr}) vector_l2_ops); "
                   "ANALYZE computed")
        assert writer.sql("SELECT indexprs IS NOT NULL FROM pg_index "
                          "WHERE indexrelid='computed_idx'::regclass") == "t"
        reader.sql("BEGIN ISOLATION LEVEL REPEATABLE READ")
        initial = probe(reader, "computed", "computed_idx", expr, "true",
                        1, 1, ["1|hot|3"])
        assert initial == 0
        writer.sql("BEGIN; INSERT INTO computed VALUES (92, '[0,0,0,0]', true, 'pending')")
        assert probe(reader, "computed", "computed_idx", expr, "true",
                     1, 1, ["1|hot|3"]) == initial + 1
        writer.sql("ROLLBACK")
        reader.sql("COMMIT")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("logs", type=Path)
    args = parser.parse_args()
    args.logs.mkdir()
    with tempfile.TemporaryDirectory(prefix="legacy-mvcc-short-fill-") as scratch:
        pg = Cluster(Path(scratch) / "pg", args.bindir.resolve(), args.logs.resolve())
        with pg.daemon(args.daemon.resolve(), "legacy-mvcc-short-fill"):
            pg.start()
            try:
                check(pg)
            finally:
                pg.stop()


if __name__ == "__main__":
    main()
