/* WBS 1.4.9: CPU daemon regression test for sharded legacy warm lease during HNSW build. */
#define _GNU_SOURCE
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main
#include <assert.h>

static int g_mock_prepare_calls = 0;
static int g_mock_prepare_fail_on = 0;
static int g_mock_free_calls = 0;
static int g_mock_replay_calls = 0;
static int g_mock_cagra_search_calls = 0;
static int g_dummy_slots[16];

size_t
__wrap_cuvs_vram_free_bytes_on(int device)
{
    assert(device >= 0 && device < CUVS_MAX_GPUS);
    return 1ULL << 30;
}

CuvsCagraResidentSearchStatus
__wrap_cuvs_legacy_graph_prepare(CuvsCagraIndex index, int device,
                                 const CuvsLegacyGraphShape *shape,
                                 int (*should_yield)(void *), void *yield_arg,
                                 CuvsLegacyGraphSlot **slot_out)
{
    (void) index;
    (void) device;
    (void) shape;
    if (should_yield && should_yield(yield_arg))
        return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
    g_mock_prepare_calls++;
    if (g_mock_prepare_fail_on > 0 && g_mock_prepare_calls == g_mock_prepare_fail_on)
    {
        *slot_out = NULL;
        return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
    }
    *slot_out = (CuvsLegacyGraphSlot *) &g_dummy_slots[g_mock_prepare_calls % 16];
    return CUVS_CAGRA_RESIDENT_SEARCH_OK;
}

bool
__wrap_cuvs_legacy_graph_free(CuvsLegacyGraphSlot *slot)
{
    if (!slot)
        return false;
    g_mock_free_calls++;
    return true;
}

CuvsCagraResidentSearchStatus
__wrap_cuvs_legacy_graph_replay(CuvsLegacyGraphSlot *slot, const float *query,
                                CuvsSearchResult *out)
{
    (void) query;
    assert(slot != NULL);
    g_mock_replay_calls++;
    out[0].item_id = 0;
    out[0].distance = (slot == (CuvsLegacyGraphSlot *) &g_dummy_slots[1]) ? 0.1f : 0.2f;
    for (int i = 1; i < 10; i++)
    {
        out[i].item_id = i;
        out[i].distance = out[0].distance + 0.01f * (float) i;
    }
    return CUVS_CAGRA_RESIDENT_SEARCH_OK;
}

int
__wrap_cuvs_cagra_search(CuvsCagraIndex index, const float *query, int dim, int k,
                         CuvsSearchResult *results, int device_id,
                         uint32_t itopk_size, uint32_t search_width)
{
    (void) index; (void) query; (void) dim; (void) k; (void) results;
    (void) device_id; (void) itopk_size; (void) search_width;
    g_mock_cagra_search_calls++;
    return 0;
}

int
main(void)
{
    uint64_t tids[8] = {101, 102, 103, 104, 201, 202, 203, 204};
    IndexEntry registry[3] = {0};
    ShardEntry shards[2] = {
        {
            .shard_id = 0, .handle = (CuvsCagraIndex) &tids[0],
            .tid_offset = 0, .n_vecs = 50000, .gpu_device_id = 0,
            .vram_bytes = 160ULL << 20, .valid = 1,
        },
        {
            .shard_id = 1, .handle = (CuvsCagraIndex) &tids[4],
            .tid_offset = 50000, .n_vecs = 50000, .gpu_device_id = 0,
            .vram_bytes = 160ULL << 20, .valid = 1,
        },
    };
    IndexEntry base = {
        .valid = 1, .db_oid = 5, .index_oid = 616903,
        .index_rfn = 1001, .heap_rfn = 2002, .dim = 768,
        .metric = CUVS_METRIC_L2, .n_vecs = 100000, .tids = tids,
        .shard_count = 2, .shards = shards, .gpu_device_id = 0xFFFFFFFFu,
        .delta_residency = 7,
    };
    const CuvsCmdFrame read = {
        .op = CUVS_OP_SEARCH, .db_oid = 5, .index_oid = 616903, .table_oid = 50,
        .index_relfilenode = 1001, .heap_relfilenode = 2002,
        .dim = 768, .k = 10, .itopk_size = 128, .search_width = 0,
        .metric = CUVS_METRIC_L2, .delta_search_mode = CUVS_DELTA_SEARCH_CPU,
        .n_probes = CUVS_SEARCH_HNSW_COLD_EXACT,
    };

    g_indexes = registry;
    g_indexes[0] = base;
    g_n_indexes = 1;
    g_hnsw_owner_db = 5;
    g_hnsw_owner_table = 99; /* different table */
    snprintf(g_index_dir, sizeof(g_index_dir), "/tmp/nonexistent-wbs149-dir");

    /* ----------------------------------------------------------------
     * Contract 1: Atomic sharded graph preparation (both shards on GPU 0)
     * and rollback on shard 1 failure.
     * ---------------------------------------------------------------- */
    pthread_mutex_lock(&g_index_mutex);
    unsetenv("CUVS_TEST_LEGACY_WARM_LEASE");
    unsetenv("CUVS_LEGACY_GRAPH_SLOT");
    g_hnsw_build_active = false;

    /* Rollback case: shard 0 succeeds, shard 1 fails -> zero leaked slots/bytes. */
    g_mock_prepare_calls = 0;
    g_mock_prepare_fail_on = 2;
    g_mock_free_calls = 0;
    LegacyGraphPreparation job = {0};
    assert(legacy_graph_reserve_locked(&g_indexes[0], &read, &job));
    assert(job.shard_count == 2 && job.shards != NULL);
    assert(g_legacy_graph_slots[0] == 2);
    assert(g_legacy_graph_reserved[0] == 2 * CUVS_LEGACY_GRAPH_WIKI_BYTES);
    assert(g_indexes[0].inflight == 1 && g_indexes[0].legacy_graph_preparing);
    pthread_mutex_unlock(&g_index_mutex);

    legacy_graph_capture(&job);
    free(job.shards);

    pthread_mutex_lock(&g_index_mutex);
    assert(g_mock_free_calls == 1); /* shard 0 slot freed on rollback */
    assert(g_indexes[0].shards[0].legacy_graph == NULL);
    assert(g_indexes[0].shards[1].legacy_graph == NULL);
    assert(g_indexes[0].legacy_graph_generation == 0);
    assert(!g_indexes[0].legacy_graph_preparing);
    assert(g_indexes[0].inflight == 0);
    assert(g_legacy_graph_slots[0] == 0);
    assert(g_legacy_graph_reserved[0] == 0);
    assert(g_unlocked_gpu_jobs == 0 && g_legacy_graph_jobs == 0);

    /* Success case: reset attempt generation and capture both shards cleanly. */
    g_indexes[0].legacy_graph_attempt_generation = 0;
    g_mock_prepare_calls = 0;
    g_mock_prepare_fail_on = 0;
    g_mock_free_calls = 0;
    job = (LegacyGraphPreparation) {0};
    assert(legacy_graph_reserve_locked(&g_indexes[0], &read, &job));
    pthread_mutex_unlock(&g_index_mutex);

    legacy_graph_capture(&job);
    free(job.shards);

    pthread_mutex_lock(&g_index_mutex);
    assert(g_mock_prepare_calls == 2);
    assert(g_indexes[0].shards[0].legacy_graph != NULL);
    assert(g_indexes[0].shards[1].legacy_graph != NULL);
    assert(g_indexes[0].legacy_graph_generation == g_indexes[0].legacy_graph_identity);
    assert(g_legacy_graph_slots[0] == 2);
    assert(g_legacy_graph_reserved[0] == 0);
    assert(g_indexes[0].inflight == 0);
    /* VRAM accounting includes both shard graph slots */
    size_t expected_vram = (320ULL << 20) + 2 * CUVS_LEGACY_GRAPH_WIKI_BYTES;
    assert(total_vram_used(0) == expected_vram);
    assert(entry_bytes_on(&g_indexes[0], 0) == expected_vram);

    /* ----------------------------------------------------------------
     * Contract 2: Sharded warm lease succeeds during g_hnsw_build_active
     * (CPU and clean AUTO), fails closed on partial residency/graph/shape.
     * ---------------------------------------------------------------- */
    g_hnsw_build_active = true;
    LegacyWarmLease lease = {0};
    assert(legacy_warm_lease_locked(&read, -1, &lease));
    assert(lease.sharded && lease.graph_generation == g_indexes[0].legacy_graph_generation);
    assert(g_indexes[0].inflight == 1);
    assert(legacy_warm_launch_status_locked(&lease, &g_indexes[0], -1) == CUVS_STATUS_OK);

    /* Lease blocks same-index writers (UNLOAD/DROP/BUILD) even after HNSW finishes */
    g_hnsw_build_active = false;
    const unsigned writes[] = {CUVS_OP_UNLOAD, CUVS_OP_DROP_INDEX, CUVS_OP_BUILD};
    for (size_t i = 0; i < sizeof(writes) / sizeof(writes[0]); ++i)
    {
        CuvsCmdFrame w = read;
        w.op = writes[i];
        assert(hnsw_command_needs_exclusion_locked(&w));
        assert(legacy_warm_find_lease_locked(&w));
        w.index_oid++;
        assert(!legacy_warm_find_lease_locked(&w));
    }

    /* Survives registry compaction (slot shift) and releases cleanly */
    g_indexes[1] = g_indexes[0];
    g_indexes[0] = (IndexEntry) {.valid = 1, .db_oid = 5, .index_oid = 999};
    g_n_indexes = 2;
    assert(legacy_warm_find_lease_locked(&read));
    legacy_warm_release_locked(&lease);
    assert(!legacy_warm_find_lease_locked(&read) && g_indexes[1].inflight == 0);

    /* Clean AUTO delta mode also acquires sharded warm lease */
    g_hnsw_build_active = true;
    CuvsCmdFrame q = read;
    q.delta_search_mode = CUVS_DELTA_SEARCH_AUTO;
    lease = (LegacyWarmLease) {0};
    assert(legacy_warm_lease_locked(&q, -1, &lease));
    assert(lease.sharded && lease.graph_generation != 0);
    legacy_warm_release_locked(&lease);

    /* Fail-closed: partially resident shard (shard 1 handle NULL) */
    CuvsCagraIndex saved_h1 = g_indexes[1].shards[1].handle;
    g_indexes[1].shards[1].handle = NULL;
    assert(!legacy_warm_lease_locked(&read, -1, &lease));
    assert(g_indexes[1].inflight == 0);
    g_indexes[1].shards[1].handle = saved_h1;

    /* Fail-closed: shard 1 graph missing */
    CuvsLegacyGraphSlot *saved_g1 = g_indexes[1].shards[1].legacy_graph;
    g_indexes[1].shards[1].legacy_graph = NULL;
    assert(!legacy_warm_lease_locked(&read, -1, &lease));
    g_indexes[1].shards[1].legacy_graph = saved_g1;

    /* Fail-closed: query parameter mismatch (itopk / width / k) */
    q = read; q.itopk_size = 256;
    assert(!legacy_warm_lease_locked(&q, -1, &lease));
    q = read; q.search_width = 2;
    assert(!legacy_warm_lease_locked(&q, -1, &lease));
    q = read; q.k = 5;
    assert(!legacy_warm_lease_locked(&q, -1, &lease));

    /* ----------------------------------------------------------------
     * Contract 3: Unchanged paths remain excluded (BF, overfetch overflow,
     * GPU delta, filtered, same table, stale, REINDEX new relfilenode).
     * ---------------------------------------------------------------- */
    q = read; q.search_mode = 1; /* BF */
    assert(!legacy_warm_lease_locked(&q, -1, &lease));
    q = read; q.shard_overfetch = CUVS_CAGRA_MAX_K; /* eff_k > MAX_K */
    assert(!legacy_warm_lease_locked(&q, -1, &lease));
    q = read; q.delta_search_mode = CUVS_DELTA_SEARCH_GPU;
    assert(!legacy_warm_lease_locked(&q, -1, &lease));
    q = read; q.n_filter_tids = 1;
    assert(!legacy_warm_lease_locked(&q, -1, &lease));
    q = read; q.table_oid = g_hnsw_owner_table;
    assert(!legacy_warm_lease_locked(&q, -1, &lease));
    q = read; q.cagra_batch_wait_us = 10;
    assert(!legacy_warm_lease_locked(&q, -1, &lease));
    q = read; q.use_cpu_hnsw = 1;
    assert(!legacy_warm_lease_locked(&q, -1, &lease));
    q = read; q.index_relfilenode = 9999; /* 1.3.19 REINDEX new generation */
    assert(!legacy_warm_lease_locked(&q, -1, &lease));
    g_indexes[1].stale = 1;
    assert(!legacy_warm_lease_locked(&read, -1, &lease));
    g_indexes[1].stale = 0;

    /* ----------------------------------------------------------------
     * Contract 4: End-to-end handle_search over socketpair + shm_open
     * under g_hnsw_build_active=true replays via cuvs_legacy_graph_replay
     * without calling cuvs_cagra_search (catches handle_search wiring break M2).
     * ---------------------------------------------------------------- */
    {
        /* Allocate full 100K TID array so shard 1 tid_offset=50000 maps valid TIDs */
        uint64_t *big_tids = calloc(100000, sizeof(uint64_t));
        assert(big_tids != NULL);
        for (int i = 0; i < 10; i++)
        {
            big_tids[i] = (uint64_t) (1000 + i);
            big_tids[50000 + i] = (uint64_t) (2000 + i);
        }
        uint64_t *orig_tids = g_indexes[1].tids;
        g_indexes[1].tids = big_tids;

        char shm_name[64];
        snprintf(shm_name, sizeof(shm_name), "/pgcuvs_wbs149_q_%d", (int) getpid());
        shm_unlink(shm_name);
        int sfd = shm_open(shm_name, O_CREAT | O_RDWR, 0600);
        assert(sfd >= 0);
        size_t qbytes = 768 * sizeof(float);
        assert(ftruncate(sfd, (off_t) qbytes) == 0);
        float *qmap = mmap(NULL, qbytes, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
        assert(qmap != MAP_FAILED);
        qmap[0] = 1.0f;
        munmap(qmap, qbytes);
        close(sfd);

        g_peer_uid = geteuid();
        g_hnsw_build_active = true;
        CuvsCmdFrame scmd = read;
        strncpy(scmd.shm_key, shm_name, sizeof(scmd.shm_key) - 1);
        lease = (LegacyWarmLease) {0};
        assert(legacy_warm_lease_locked(&scmd, -1, &lease));
        assert(lease.sharded && lease.graph_generation != 0);
        t_legacy_warm_lease = &lease;
        pthread_mutex_unlock(&g_index_mutex);

        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        g_mock_replay_calls = 0;
        g_mock_cagra_search_calls = 0;
        handle_search(sv[0], &scmd);

        CuvsReplyHeader hdr = {0};
        assert(recv_all(sv[1], &hdr, sizeof(hdr)) == 0);
        assert(hdr.status == CUVS_STATUS_OK);
        assert(hdr.n_results == 10);
        CuvsResult res[10];
        assert(recv_all(sv[1], res, sizeof(res)) == 0);
        assert(res[0].tid == 1000); /* shard 0 closest (0.1f) */
        assert(g_mock_replay_calls == 2 && g_mock_cagra_search_calls == 0);

        close(sv[0]);
        close(sv[1]);
        shm_unlink(shm_name);

        pthread_mutex_lock(&g_index_mutex);
        t_legacy_warm_lease = NULL;
        legacy_warm_release_locked(&lease);
        assert(g_indexes[1].inflight == 0);
        g_indexes[1].tids = orig_tids;
        free(big_tids);
    }

    /* ----------------------------------------------------------------
     * Contract 5: Non-L2 metric (COSINE) is refused by both
     * entry_sharded_graphs_ready and legacy_warm_lease_locked (catches M3).
     * ---------------------------------------------------------------- */
    {
        uint32_t orig_metric = g_indexes[1].metric;
        g_indexes[1].metric = CUVS_METRIC_COSINE;
        CuvsCmdFrame q_cos = read;
        q_cos.metric = CUVS_METRIC_COSINE;
        assert(!entry_sharded_graphs_ready(&g_indexes[1], &q_cos));
        assert(!legacy_warm_lease_locked(&q_cos, -1, &lease));
        g_indexes[1].metric = orig_metric;
    }

    /* Release cleans both shard slots and returns g_legacy_graph_slots[0] to 0 */
    g_mock_free_calls = 0;
    legacy_graph_release_locked(&g_indexes[1]);
    assert(g_mock_free_calls == 2);
    assert(g_legacy_graph_slots[0] == 0);
    assert(g_indexes[1].shards[0].legacy_graph == NULL);
    assert(g_indexes[1].shards[1].legacy_graph == NULL);
    assert(g_indexes[1].legacy_graph_generation == 0);

    /* ----------------------------------------------------------------
     * Contract 6: Unsharded 1.3.15 invariance (sharded-only profiles never
     * match unsharded entries; unsharded probe keeps slots=1) + multi-GPU
     * sharded slot/VRAM accounting.
     * ---------------------------------------------------------------- */
    g_hnsw_build_active = false;
    {
        IndexEntry single = {
            .valid = 1, .db_oid = 5, .index_oid = 700001,
            .index_rfn = 3001, .heap_rfn = 4001, .dim = 768,
            .metric = CUVS_METRIC_L2, .n_vecs = 4096,
            .handle = (CuvsCagraIndex) &tids[0], .tids = tids,
            .shard_count = 0, .gpu_device_id = 0, .delta_residency = 11,
        };
        CuvsCmdFrame sq = read;
        sq.index_oid = 700001; sq.index_relfilenode = 3001; sq.heap_relfilenode = 4001;
        sq.k = 10; sq.itopk_size = 128;
        LegacyGraphPreparation sjob = {0};
        assert(!legacy_graph_reserve_locked(&single, &sq, &sjob)); /* top10-128 sharded-only */
        sq.itopk_size = 0;
        assert(!legacy_graph_reserve_locked(&single, &sq, &sjob)); /* top10-shard sharded-only */

        /* Unsharded probe keeps slots=1 (2nd slot refused) */
        IndexEntry p1 = {
            .valid = 1, .db_oid = 5, .index_oid = 700002,
            .index_rfn = 3002, .heap_rfn = 4002, .dim = 4,
            .metric = CUVS_METRIC_L2, .n_vecs = 512,
            .handle = (CuvsCagraIndex) &tids[0], .tids = tids,
            .shard_count = 0, .gpu_device_id = 0, .delta_residency = 12,
        };
        IndexEntry p2 = p1; p2.index_oid = 700003; p2.index_rfn = 3003;
        setenv("CUVS_LEGACY_GRAPH_SLOT", "1", 1);
        setenv("CUVS_LEGACY_GRAPH_PROFILE", "probe", 1);
        LegacyGraphPreparation pj1 = {0}, pj2 = {0};
        assert(legacy_graph_reserve_locked(&p1, NULL, &pj1));
        assert(g_legacy_graph_slots[0] == 1);
        assert(!legacy_graph_reserve_locked(&p2, NULL, &pj2)); /* slots=1 enforced */
        g_indexes[2] = p1; g_n_indexes = 3;
        legacy_graph_settle_locked(&pj1, NULL);
        g_n_indexes = 2;
        assert(g_legacy_graph_slots[0] == 0);
        unsetenv("CUVS_LEGACY_GRAPH_SLOT");
        unsetenv("CUVS_LEGACY_GRAPH_PROFILE");
    }

    /* Multi-GPU sharded accounting: shard 0 on GPU 0, shard 1 on GPU 1 */
    {
        g_indexes[1].shards[0].gpu_device_id = 0;
        g_indexes[1].shards[1].gpu_device_id = 1;
        g_indexes[1].legacy_graph_attempt_generation = 0;
        g_mock_prepare_calls = 0;
        g_mock_prepare_fail_on = 0;
        LegacyGraphPreparation mjob = {0};
        assert(legacy_graph_reserve_locked(&g_indexes[1], &read, &mjob));
        assert(g_legacy_graph_slots[0] == 1 && g_legacy_graph_slots[1] == 1);
        pthread_mutex_unlock(&g_index_mutex);
        legacy_graph_capture(&mjob);
        free(mjob.shards);
        pthread_mutex_lock(&g_index_mutex);
        assert(g_legacy_graph_slots[0] == 1 && g_legacy_graph_slots[1] == 1);
        assert(total_vram_used(0) == (160ULL << 20) + CUVS_LEGACY_GRAPH_WIKI_BYTES);
        assert(total_vram_used(1) == (160ULL << 20) + CUVS_LEGACY_GRAPH_WIKI_BYTES);
        legacy_graph_release_locked(&g_indexes[1]);
        assert(g_legacy_graph_slots[0] == 0 && g_legacy_graph_slots[1] == 0);
    }
    pthread_mutex_unlock(&g_index_mutex);

    printf("PASS test_sharded_legacy_warm_lease_daemon (6/6 contracts)\n");
    return 0;
}
