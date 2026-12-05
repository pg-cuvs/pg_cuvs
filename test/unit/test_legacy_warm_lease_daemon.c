/* CPU-only counterexamples for resident legacy dispatch during HNSW. */
#define _GNU_SOURCE
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main
#include <assert.h>

int
main(void)
{
    uint64_t tid = 1;
    IndexEntry registry[2] = {0};
    struct IndexEntry original = {
        .valid = 1, .db_oid = 1, .index_oid = 2,
        .index_rfn = 3, .heap_rfn = 4, .dim = 4, .metric = CUVS_METRIC_L2,
        .handle = (CuvsCagraIndex) &tid, .tids = &tid,
    };
    const CuvsCmdFrame read = {
        .op = CUVS_OP_SEARCH, .db_oid = 1, .index_oid = 2, .table_oid = 5,
        .index_relfilenode = 3, .heap_relfilenode = 4, .dim = 4,
        .metric = CUVS_METRIC_L2, .delta_search_mode = CUVS_DELTA_SEARCH_CPU,
        .n_probes = CUVS_SEARCH_HNSW_COLD_EXACT,
    };
    LegacyWarmLease lease = {0};
    CuvsCmdFrame query;
    g_indexes = registry;
    g_indexes[0] = original;
    g_n_indexes = 1;
    g_hnsw_build_active = true;
    g_hnsw_owner_db = 1;
    g_hnsw_owner_table = 6;

    pthread_mutex_lock(&g_index_mutex);
    unsetenv("CUVS_TEST_LEGACY_WARM_LEASE");
    assert(!legacy_warm_lease_locked(&read, &lease)); /* No backing proof. */
    assert(g_indexes[0].inflight == 0);
    setenv("CUVS_TEST_LEGACY_WARM_LEASE", "1", 1);

    query = read;
    query.table_oid = g_hnsw_owner_table;
    assert(!legacy_warm_lease_locked(&query, &lease));
    query = read;
    query.index_relfilenode = 99;
    assert(!legacy_warm_lease_locked(&query, &lease));
    query = read;
    query.delta_search_mode = CUVS_DELTA_SEARCH_GPU;
    assert(!legacy_warm_lease_locked(&query, &lease));
    query = read;
    query.cagra_batch_wait_us = 16;
    assert(!legacy_warm_lease_locked(&query, &lease));
    query = read;
    query.search_mode = 1;
    assert(!legacy_warm_lease_locked(&query, &lease));

    g_indexes[0].handle = NULL;
    assert(!legacy_warm_lease_locked(&read, &lease));
    g_indexes[0] = original;
    g_indexes[0].stale = 1;
    assert(!legacy_warm_lease_locked(&read, &lease));
    g_indexes[0] = original;

    assert(legacy_warm_lease_locked(&read, &lease));
    assert(g_indexes[0].inflight == 1 && lease.generation != 0);
    int peer[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, peer) == 0);
    assert(legacy_warm_launch_status_locked(&lease, &g_indexes[0], peer[0]) ==
           CUVS_STATUS_OK);
    unsetenv("CUVS_TEST_LEGACY_WARM_LEASE");
    assert(legacy_warm_launch_status_locked(&lease, &g_indexes[0], peer[0]) ==
           CUVS_STATUS_SEARCH_RETRY);
    setenv("CUVS_TEST_LEGACY_WARM_LEASE", "1", 1);
    assert(legacy_warm_launch_status_locked(&lease, NULL, peer[0]) ==
           CUVS_STATUS_SEARCH_RETRY);
    IndexEntry successor = g_indexes[0];
    successor.delta_residency++;
    assert(legacy_warm_launch_status_locked(&lease, &successor, peer[0]) ==
           CUVS_STATUS_SEARCH_RETRY);
    assert(close(peer[1]) == 0);
    assert(legacy_warm_launch_status_locked(&lease, &g_indexes[0], peer[0]) ==
           CUVS_STATUS_CANCELED);
    assert(close(peer[0]) == 0);
    assert(g_indexes[0].inflight == 1);

    /* Owner release may precede the end of the reader. All same-target
     * exclusive dispatcher paths still see the lease in that interval. */
    g_hnsw_build_active = false;
    const unsigned writes[] = {CUVS_OP_UNLOAD, CUVS_OP_DROP_INDEX, CUVS_OP_BUILD};
    for (size_t i = 0; i < sizeof(writes)/sizeof(writes[0]); ++i)
    {
        query = read;
        query.op = writes[i];
        assert(hnsw_command_needs_exclusion_locked(&query));
        assert(legacy_warm_has_lease_locked(&query));
        query.index_oid++;
        assert(!legacy_warm_has_lease_locked(&query));
    }

    /* Unrelated removal compacts entries. The lease follows the key and
     * generation, not the address of the old array slot. */
    g_indexes[1] = g_indexes[0];
    g_indexes[0] = (IndexEntry) {.valid = 1, .db_oid = 1, .index_oid = 9};
    g_n_indexes = 2;
    assert(legacy_warm_has_lease_locked(&read));
    legacy_warm_release_locked(&lease);
    assert(!legacy_warm_has_lease_locked(&read) && g_indexes[1].inflight == 0);

    g_hnsw_build_active = true;
    assert(legacy_warm_lease_locked(&read, &lease));
    g_indexes[1].delta_residency++;
    legacy_warm_release_locked(&lease);
    assert(!legacy_warm_has_lease_locked(&read) && g_indexes[1].inflight == 1);

    unsetenv("CUVS_TEST_LEGACY_WARM_LEASE");
    g_indexes[1].inflight = 0;
    g_indexes[1].n_vecs = 512;
    g_indexes[1].legacy_graph = (CuvsLegacyGraphSlot *) &tid;
    g_indexes[1].legacy_graph_generation = g_indexes[1].delta_residency;
    g_indexes[1].legacy_graph_shape =
        (CuvsLegacyGraphShape) {512, 4, 1, 0, 0, 0, CUVS_LEGACY_GRAPH_PROBE_BYTES};
    query = read;
    query.k = 1;
    assert(legacy_warm_lease_locked(&query, &lease));
    assert(lease.graph == g_indexes[1].legacy_graph && lease.generation != 0);
    LegacyWarmLease busy = {0};
    assert(!legacy_warm_lease_locked(&query, &busy));
    assert(legacy_warm_launch_status_locked(&lease, &g_indexes[1], -1) == CUVS_STATUS_OK);
    g_indexes[1].legacy_graph_generation = 0;
    assert(legacy_warm_launch_status_locked(&lease, &g_indexes[1], -1) ==
           CUVS_STATUS_SEARCH_RETRY);
    legacy_warm_release_locked(&lease);
    assert(!legacy_warm_lease_locked(&query, &lease));
    g_indexes[1].legacy_graph_generation = g_indexes[1].delta_residency;
    query.search_width = 2;
    assert(!legacy_warm_lease_locked(&query, &lease));
    query.search_width = 0;
    query.itopk_size = 64;
    assert(!legacy_warm_lease_locked(&query, &lease));
    query.itopk_size = 0;
    query.k = 2;
    assert(!legacy_warm_lease_locked(&query, &lease));
    query.k = 1;
    query.heap_relfilenode++;
    assert(!legacy_warm_lease_locked(&query, &lease));

    g_indexes[1].n_vecs = 1000000;
    g_indexes[1].dim = 768;
    g_indexes[1].legacy_graph_shape =
        (CuvsLegacyGraphShape) {1000000, 768, 10, 256, 0, 64, CUVS_LEGACY_GRAPH_WIKI_BYTES};
    query = read;
    query.dim = 768;
    query.k = 10;
    query.itopk_size = 256;
    assert(legacy_warm_lease_locked(&query, &lease));
    legacy_warm_release_locked(&lease);
    query.itopk_size = 0;
    assert(!legacy_warm_lease_locked(&query, &lease));
    query.itopk_size = 256;
    query.delta_search_mode = CUVS_DELTA_SEARCH_AUTO;
    assert(!legacy_warm_lease_locked(&query, &lease));
    assert(entry_bytes_on(&g_indexes[1], 0) == CUVS_LEGACY_GRAPH_WIKI_BYTES);
    pthread_mutex_unlock(&g_index_mutex);

    puts("PASS unproven backing, same heap, launch revocation, stale generation, disconnect, writer gate, native slot and shape guards");
    return 0;
}
