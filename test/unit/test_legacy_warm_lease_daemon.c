/* CPU-only counterexamples for resident legacy dispatch during HNSW. */
#define _GNU_SOURCE
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main
#include <assert.h>

size_t
cuvs_vram_free_bytes_on(int device)
{
    assert(device == 0);
    return 1U << 30;
}

bool
cuvs_legacy_graph_free(CuvsLegacyGraphSlot *slot)
{
    return slot != NULL;
}

int
main(void)
{
    uint64_t tid = 1;
    IndexEntry registry[3] = {0};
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
    assert(!legacy_warm_lease_locked(&read, -1, &lease)); /* No backing proof. */
    assert(g_indexes[0].inflight == 0);
    setenv("CUVS_TEST_LEGACY_WARM_LEASE", "1", 1);

    query = read;
    query.table_oid = g_hnsw_owner_table;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    query = read;
    query.index_relfilenode = 99;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    query = read;
    query.delta_search_mode = CUVS_DELTA_SEARCH_GPU;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    query = read;
    query.cagra_batch_wait_us = 16;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    query = read;
    query.search_mode = 1;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));

    g_indexes[0].handle = NULL;
    assert(!legacy_warm_lease_locked(&read, -1, &lease));
    g_indexes[0] = original;
    g_indexes[0].stale = 1;
    assert(!legacy_warm_lease_locked(&read, -1, &lease));
    g_indexes[0] = original;

    assert(legacy_warm_lease_locked(&read, -1, &lease));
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
        assert(legacy_warm_find_lease_locked(&query));
        query.index_oid++;
        assert(!legacy_warm_find_lease_locked(&query));
    }

    /* Unrelated removal compacts entries. The lease follows the key and
     * generation, not the address of the old array slot. */
    g_indexes[1] = g_indexes[0];
    g_indexes[0] = (IndexEntry) {.valid = 1, .db_oid = 1, .index_oid = 9};
    g_n_indexes = 2;
    assert(legacy_warm_find_lease_locked(&read));
    legacy_warm_release_locked(&lease);
    assert(!legacy_warm_find_lease_locked(&read) && g_indexes[1].inflight == 0);

    g_hnsw_build_active = true;
    assert(legacy_warm_lease_locked(&read, -1, &lease));
    g_indexes[1].delta_residency++;
    legacy_warm_release_locked(&lease);
    assert(!legacy_warm_find_lease_locked(&read) && g_indexes[1].inflight == 1);

    unsetenv("CUVS_TEST_LEGACY_WARM_LEASE");
    g_indexes[1].inflight = 0;
    g_indexes[1].n_vecs = 512;
    g_indexes[1].legacy_graph = (CuvsLegacyGraphSlot *) &tid;
    g_indexes[1].legacy_graph_identity = g_indexes[1].delta_residency;
    g_indexes[1].legacy_graph_generation = g_indexes[1].delta_residency;
    g_indexes[1].legacy_graph_shape =
        (CuvsLegacyGraphShape) {512, 4, 1, 0, 0, 0, CUVS_LEGACY_GRAPH_PROBE_BYTES};
    query = read;
    query.k = 1;
    assert(legacy_warm_lease_locked(&query, -1, &lease));
    assert(lease.graph == g_indexes[1].legacy_graph && lease.generation != 0);
    LegacyWarmLease busy = {0};
    /* Other in-flight work is not a reader-only wait. */
    ++g_indexes[1].inflight;
    assert(!legacy_warm_lease_locked(&query, -1, &busy));
    --g_indexes[1].inflight;
    assert(legacy_warm_launch_status_locked(&lease, &g_indexes[1], -1) == CUVS_STATUS_OK);
    g_indexes[1].legacy_graph_generation = 0;
    assert(legacy_warm_launch_status_locked(&lease, &g_indexes[1], -1) ==
           CUVS_STATUS_SEARCH_RETRY);
    legacy_warm_release_locked(&lease);
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    g_indexes[1].legacy_graph_generation = g_indexes[1].delta_residency;
    query.search_width = 2;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    query.search_width = 0;
    query.itopk_size = 64;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    query.itopk_size = 0;
    query.k = 2;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    query.k = 1;
    query.heap_relfilenode++;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));

    g_indexes[1].n_vecs = 1000000;
    g_indexes[1].dim = 768;
    g_indexes[1].legacy_graph_shape =
        (CuvsLegacyGraphShape) {1000000, 768, 10, 256, 0, 64, CUVS_LEGACY_GRAPH_WIKI_BYTES};
    query = read;
    query.dim = 768;
    query.k = 10;
    query.itopk_size = 256;
    assert(legacy_warm_lease_locked(&query, -1, &lease));
    legacy_warm_release_locked(&lease);
    query.itopk_size = 0;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    query.itopk_size = 256;
    query.delta_search_mode = CUVS_DELTA_SEARCH_AUTO;
    g_indexes[1].delta_idx = (CuvsBfIndex) &tid;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    setenv("CUVS_TEST_LEGACY_GRAPH_AUTO", "1", 1);
    assert(legacy_warm_lease_locked(&query, -1, &lease));
    assert(lease.graph == g_indexes[1].legacy_graph);
    legacy_warm_release_locked(&lease);
    unsetenv("CUVS_TEST_LEGACY_GRAPH_AUTO");
    g_indexes[1].delta_idx = NULL;
    assert(entry_bytes_on(&g_indexes[1], 0) == CUVS_LEGACY_GRAPH_WIKI_BYTES);

    g_hnsw_build_active = false;
    setenv("CUVS_LEGACY_GRAPH_SLOT", "1", 1);
    setenv("CUVS_LEGACY_GRAPH_PROFILE", "tenant", 1);
    g_n_indexes = 3;
    for (size_t i = 0; i < 3; ++i) {
        g_indexes[i] = original;
        g_indexes[i].index_oid += i;
        g_indexes[i].dim = 768;
        g_indexes[i].n_vecs = 2048;
    }
    LegacyGraphPreparation jobs[3];
    query = read;
    query.k = 1;
    query.dim = 768;
    assert(legacy_graph_reserve_locked(&g_indexes[0], &query, &jobs[0]));
    assert(g_indexes[0].inflight == 1 && g_legacy_graph_jobs == 1);
    assert(g_legacy_graph_reserved[0] == CUVS_LEGACY_GRAPH_WIKI_BYTES);
    assert(legacy_graph_can_publish_locked(&jobs[0], &g_indexes[0]));
    assert(!legacy_graph_preparation_blocks_locked(&query));
    query.op = CUVS_OP_UNLOAD;
    assert(legacy_graph_preparation_blocks_locked(&query));
    query.op = CUVS_OP_SEARCH;
    query.index_oid++;
    assert(legacy_graph_reserve_locked(&g_indexes[1], &query, &jobs[1]));
    query.index_oid++;
    assert(!legacy_graph_reserve_locked(&g_indexes[2], &query, &jobs[2]));
    assert(g_legacy_graph_reserved[0] == 2 * CUVS_LEGACY_GRAPH_WIKI_BYTES);

    ++g_indexes[1].delta_residency;
    assert(!legacy_graph_can_publish_locked(&jobs[1], &g_indexes[1]));
    legacy_graph_settle_locked(&jobs[1], NULL);
    assert(g_indexes[1].inflight == 0);
    legacy_graph_settle_locked(&jobs[0], (CuvsLegacyGraphSlot *)&tid);
    assert(g_legacy_graph_jobs == 0 && g_unlocked_gpu_jobs == 0 && !g_legacy_graph_reserved[0]);
    assert(g_legacy_graph_slots[0] == 1 && g_indexes[0].inflight == 0);
    assert(g_indexes[0].legacy_graph_generation == jobs[0].generation);
    uint64_t resident = g_indexes[0].delta_residency;
    uint64_t graph_generation = jobs[0].generation;
    legacy_graph_retire_mutation_locked(&g_indexes[0]);
    assert(!g_legacy_graph_slots[0]);
    ++g_indexes[0].n_vecs;
    query = read;
    query.k = 1;
    query.dim = 768;
    assert(legacy_graph_reserve_locked(&g_indexes[0], &query, &jobs[2]));
    assert(jobs[2].shape.rows == 2049 && jobs[2].generation > graph_generation);
    assert(jobs[2].residency == resident && g_indexes[0].delta_residency == resident);
    assert(!legacy_graph_can_publish_locked(&jobs[0], &g_indexes[0]));
    assert(legacy_graph_can_publish_locked(&jobs[2], &g_indexes[0]));
    legacy_graph_settle_locked(&jobs[2], NULL);
    legacy_graph_retire_mutation_locked(&g_indexes[0]);
    g_indexes[0].n_vecs = 32769;
    assert(!legacy_graph_reserve_locked(&g_indexes[0], &query, &jobs[2]));

    setenv("CUVS_LEGACY_GRAPH_PROFILE", "overlap", 1);
    g_indexes[0].n_vecs = 1000001;
    assert(legacy_graph_reserve_locked(&g_indexes[0], &query, &jobs[2]));
    assert(jobs[2].shape.rows == 1000001);
    legacy_graph_settle_locked(&jobs[2], NULL);
    legacy_graph_retire_mutation_locked(&g_indexes[0]);
    g_indexes[0].n_vecs = 1048577;
    assert(!legacy_graph_reserve_locked(&g_indexes[0], &query, &jobs[2]));

    /* No experiment settings are required by the stock clean AUTO route. */
    unsetenv("CUVS_LEGACY_GRAPH_SLOT");
    unsetenv("CUVS_LEGACY_GRAPH_PROFILE");
    char directory[] = "/tmp/cuvs-graph-eligibility.XXXXXX";
    assert(mkdtemp(directory));
    snprintf(g_index_dir, sizeof(g_index_dir), "%s", directory);
    g_indexes[0].n_vecs = 2048;
    query.delta_search_mode = CUVS_DELTA_SEARCH_AUTO;
    assert(legacy_graph_reserve_locked(&g_indexes[0], &query, &jobs[2]));
    legacy_graph_settle_locked(&jobs[2], (CuvsLegacyGraphSlot *) &tid);
    g_hnsw_build_active = true;
    assert(legacy_warm_lease_locked(&query, -1, &lease));
    legacy_warm_release_locked(&lease);
    g_indexes[0].delta_idx = (CuvsBfIndex) &tid;
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    g_indexes[0].delta_idx = NULL;
    char delta_path[512];
    delta_file_path(delta_path, sizeof(delta_path), g_index_dir, query.db_oid, query.index_oid);
    int fd = open(delta_path, O_CREAT | O_WRONLY | O_EXCL, 0600);
    assert(fd >= 0 && close(fd) == 0);
    assert(!legacy_warm_lease_locked(&query, -1, &lease));
    assert(unlink(delta_path) == 0 && rmdir(directory) == 0);
    legacy_graph_release_locked(&g_indexes[0]);
    pthread_mutex_unlock(&g_index_mutex);

    puts("PASS lease guards, two slots, post-EXTEND graph reprepare, planning bounds and unchanged delta identity");
    return 0;
}
