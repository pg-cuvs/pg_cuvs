/* Native legacy CAGRA graph slot. Included after the ordinary wrapper search. */
#include <rmm/device_buffer.hpp>

namespace {
class LegacyGraphScratch final : public rmm::mr::device_memory_resource {
    static constexpr size_t alignment = 256;
    rmm::device_buffer backing_;
    size_t used_ = 0;
    size_t limit_;
    size_t rejected_ = 0;

public:
    LegacyGraphScratch(size_t bytes, rmm::cuda_stream_view stream)
        : backing_(bytes, stream), limit_(bytes) {}

    size_t used() const { return used_; }
    size_t rejected() const { return rejected_; }
    void seal() { limit_ = used_; }
    void *reserve(size_t bytes, rmm::cuda_stream_view stream)
    {
        return do_allocate(bytes, stream);
    }

private:
    void *do_allocate(size_t bytes, rmm::cuda_stream_view) override
    {
        const size_t offset = rmm::align_up(used_, alignment);
        if (offset > limit_ || bytes > limit_ - offset) {
            rejected_ = bytes;
            throw rmm::out_of_memory("CAGRA graph probe workspace exhausted");
        }
        used_ = offset + bytes;
        return static_cast<unsigned char *>(backing_.data()) + offset;
    }
    // Capture can retain pointers after host-side destructors erase the plan.
    void do_deallocate(void *, size_t, rmm::cuda_stream_view) noexcept override {}
    bool do_is_equal(const rmm::mr::device_memory_resource &other) const noexcept override
    {
        return this == &other;
    }
};

struct LegacyGraphHandles {
    cudaGraph_t graph = nullptr;
    cudaGraphExec_t executable = nullptr;

    ~LegacyGraphHandles()
    {
        if (executable)
            (void) cudaGraphExecDestroy(executable);
        if (graph)
            (void) cudaGraphDestroy(graph);
    }
};

struct LegacyGraphHostIo {
    void *memory = nullptr;
    float *query = nullptr;
    uint32_t *ids = nullptr;
    float *distances = nullptr;

    void allocate(size_t dim, size_t k)
    {
        const size_t query_bytes = dim * sizeof(float);
        const size_t id_bytes = k * sizeof(uint32_t);
        RAFT_CUDA_TRY(cudaMallocHost(&memory, query_bytes + id_bytes + k * sizeof(float)));
        auto *bytes = static_cast<unsigned char *>(memory);
        query = reinterpret_cast<float *>(bytes);
        ids = reinterpret_cast<uint32_t *>(bytes + query_bytes);
        distances = reinterpret_cast<float *>(bytes + query_bytes + id_bytes);
    }

    ~LegacyGraphHostIo() { if (memory) (void) cudaFreeHost(memory); }
};

enum class LegacyGraphNodes { allowed, allocation, forbidden };

LegacyGraphNodes inspect_legacy_graph_nodes(cudaGraph_t graph)
{
    size_t count = 0;
    RAFT_CUDA_TRY(cudaGraphGetNodes(graph, nullptr, &count));
    std::vector<cudaGraphNode_t> nodes(count);
    RAFT_CUDA_TRY(cudaGraphGetNodes(graph, nodes.data(), &count));
    unsigned kernels = 0;
    bool allocation = false;
    for (cudaGraphNode_t node : nodes) {
        cudaGraphNodeType type;
        RAFT_CUDA_TRY(cudaGraphNodeGetType(node, &type));
        switch (type) {
            case cudaGraphNodeTypeKernel: ++kernels; break;
            case cudaGraphNodeTypeMemcpy:
            case cudaGraphNodeTypeMemset:
            case cudaGraphNodeTypeEmpty: break;
            case cudaGraphNodeTypeMemAlloc:
            case cudaGraphNodeTypeMemFree:
                fprintf(stderr, "[graph_probe] allocation_node=%d\n", (int)type);
                allocation = true;
                break;
            default:
                fprintf(stderr, "[graph_probe] forbidden_node=%d\n", (int)type);
                return LegacyGraphNodes::forbidden;
        }
    }
    fprintf(stderr, "[graph_probe] nodes=%zu kernels=%u\n", count, kernels);
    if (!kernels)
        return LegacyGraphNodes::forbidden;
    return allocation ? LegacyGraphNodes::allocation : LegacyGraphNodes::allowed;
}
}  // namespace

struct CuvsLegacyGraphSlot {
    const int device;
    const CuvsLegacyGraphShape shape;
    OwnedSearchStream stream;
    std::shared_ptr<LegacyGraphScratch> arena;
    raft::device_resources resources;
    LegacyGraphHostIo host;
    LegacyGraphHandles graph;

    CuvsLegacyGraphSlot(int dev, const CuvsLegacyGraphShape &requested)
        : device(dev), shape(requested), stream("base"),
          arena(std::make_shared<LegacyGraphScratch>(shape.backing_bytes, stream.view())),
          resources(stream.view()) {}

    cudaStream_t cuda_stream() const { return stream.view().value(); }

    bool complete() const
    {
        return cudaSetDevice(device) == cudaSuccess &&
               cudaStreamSynchronize(cuda_stream()) == cudaSuccess;
    }
};

static bool
legacy_graph_shape(CuvsCagraIndex index, int device, const CuvsLegacyGraphShape &shape)
{
    return shape.dim > 0 && shape.dim <= 768 && shape.k > 0 && shape.k <= 100 &&
           shape.backing_bytes > 0 && shape.backing_bytes <= CUVS_LEGACY_GRAPH_PROBE_BYTES &&
           cuvs_cagra_extra_search_supported(index, shape.rows, shape.dim) &&
           (!shape.degree || cuvs_cagra_graph_degree(index) == static_cast<int>(shape.degree)) &&
           !cuvs_cagra_unsearchable_degree(index, 1, shape.k, shape.itopk, device);
}

/* Test modes alter only the construction step. A slot is published only after
 * synchronized upload and a completed trial replay with the same buffers. */
static CuvsCagraResidentSearchStatus
legacy_graph_prepare(CuvsCagraIndex index, int device, const CuvsLegacyGraphShape &shape,
                     const float *initial_query, int mode, CuvsExtraSearchStop should_yield,
                     void *arg, CuvsLegacyGraphSlot **out)
{
    *out = nullptr;
    auto yielding = [&] { return should_yield && should_yield(arg); };
    if (!legacy_graph_shape(index, device, shape))
        return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;

    std::unique_ptr<CuvsLegacyGraphSlot> slot;
    try {
        if (yielding())
            return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
        RAFT_CUDA_TRY(cudaSetDevice(device));
        slot = std::make_unique<CuvsLegacyGraphSlot>(device, shape);
        const auto s = slot->cuda_stream();
        const auto stream = slot->stream.view();
        auto &arena = *slot->arena;
        auto &res = slot->resources;
        raft::resource::set_workspace_resource(res,
            std::shared_ptr<rmm::mr::device_memory_resource>(slot->arena), shape.backing_bytes);
        const size_t query_bytes = shape.dim * sizeof(float);
        const size_t id_bytes = shape.k * sizeof(uint32_t);
        const size_t distance_bytes = shape.k * sizeof(float);
        const auto query = raft::make_device_matrix_view<float, int64_t>(
            static_cast<float *>(arena.reserve(query_bytes, stream)), 1, shape.dim);
        const auto ids = raft::make_device_matrix_view<uint32_t, int64_t>(
            static_cast<uint32_t *>(arena.reserve(id_bytes, stream)), 1, shape.k);
        const auto distances = raft::make_device_matrix_view<float, int64_t>(
            static_cast<float *>(arena.reserve(distance_bytes, stream)), 1, shape.k);

        auto &host = slot->host;
        host.allocate(shape.dim, shape.k);
        const auto &idx = static_cast<CuvsCagraIndexImpl *>(index)->idx;
        if (initial_query)
            std::memcpy(host.query, initial_query, query_bytes);
        else {
            RAFT_CUDA_TRY(cudaMemcpyAsync(host.query, idx.dataset().data_handle(), query_bytes,
                                        cudaMemcpyDeviceToHost, s));
            RAFT_CUDA_TRY(cudaStreamSynchronize(s));
        }
        if (yielding())
            return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
        cuvs::neighbors::cagra::search_params params;
        params.algo = cuvs::neighbors::cagra::search_algo::MULTI_CTA;
        params.itopk_size = cuvs_cagra_itopk_size(shape.itopk, shape.k);
        if (shape.width)
            params.search_width = shape.width;
        auto enqueue = [&] {
            RAFT_CUDA_TRY(cudaMemcpyAsync(query.data_handle(), host.query, query_bytes,
                                        cudaMemcpyHostToDevice, s));
            cuvs::neighbors::cagra::search(res, params, idx, raft::make_const_mdspan(query),
                                          ids, distances);
            RAFT_CUDA_TRY(cudaMemcpyAsync(host.ids, ids.data_handle(), id_bytes,
                                        cudaMemcpyDeviceToHost, s));
            RAFT_CUDA_TRY(cudaMemcpyAsync(host.distances, distances.data_handle(), distance_bytes,
                                        cudaMemcpyDeviceToHost, s));
        };

        enqueue();
        RAFT_CUDA_TRY(cudaStreamSynchronize(s));
        if (yielding())
            return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
        const std::vector<uint32_t> warm_ids(host.ids, host.ids + shape.k);
        const std::vector<float> warm_distances(host.distances, host.distances + shape.k);
        const size_t prewarm_used = arena.used();
        if (mode == 1)
            arena.seal();
        RAFT_CUDA_TRY(cudaStreamBeginCapture(s, cudaStreamCaptureModeThreadLocal));
        try {
            if (mode == 2) {
                void *p = nullptr;
                RAFT_CUDA_TRY(cudaMallocAsync(&p, 64, s));
                RAFT_CUDA_TRY(cudaFreeAsync(p, s));
            }
            enqueue();
        } catch (...) {
            cudaError_t end = cudaStreamEndCapture(s, &slot->graph.graph);
            fprintf(stderr, "[graph_probe] end_failed_capture=%s\n", cudaGetErrorName(end));
            if (mode != 1 || !arena.rejected())
                throw;
            fprintf(stderr, "[graph_probe] workspace_rejected=%zu no_replay\n", arena.rejected());
            if (!slot->complete()) {
                (void) slot.release();
                return CUVS_CAGRA_RESIDENT_SEARCH_CUDA_UNCONFIRMED;
            }
            return CUVS_CAGRA_RESIDENT_SEARCH_OK;
        }
        RAFT_CUDA_TRY(cudaStreamEndCapture(s, &slot->graph.graph));
        if (yielding())
            return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
        const auto nodes = inspect_legacy_graph_nodes(slot->graph.graph);
        if (mode == 2 && nodes == LegacyGraphNodes::allocation)
            return CUVS_CAGRA_RESIDENT_SEARCH_OK;
        if (mode != 0 || nodes != LegacyGraphNodes::allowed || arena.used() == prewarm_used)
            return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;

        RAFT_CUDA_TRY(cudaGraphInstantiate(&slot->graph.executable, slot->graph.graph, 0));
        if (yielding())
            return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
        RAFT_CUDA_TRY(cudaGraphUpload(slot->graph.executable, s));
        RAFT_CUDA_TRY(cudaStreamSynchronize(s));
        if (yielding())
            return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
        RAFT_CUDA_TRY(cudaGraphLaunch(slot->graph.executable, s));
        RAFT_CUDA_TRY(cudaStreamSynchronize(s));
        if (yielding())
            return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
        if (!std::equal(warm_ids.begin(), warm_ids.end(), host.ids) ||
            !std::equal(warm_distances.begin(), warm_distances.end(), host.distances))
            return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;

        fprintf(stderr, "[legacy_graph] prepared input_bytes=%zu output_bytes=%zu"
                        " prewarm_backing=%zu capture_scratch=%zu total=%zu backing=%zu\n",
                query_bytes, id_bytes + distance_bytes, prewarm_used,
                arena.used() - prewarm_used, arena.used(), shape.backing_bytes);
        *out = slot.release();
        return CUVS_CAGRA_RESIDENT_SEARCH_OK;
    } catch (const std::exception &error) {
        set_search_error("legacy_graph_prepare", error.what());
    } catch (...) {
        set_search_error("legacy_graph_prepare", "unknown exception");
    }
    if (slot && slot->arena->rejected())
        fprintf(stderr, "[legacy_graph] scratch_bound_refused used=%zu request=%zu cap=%zu\n",
                slot->arena->used(), slot->arena->rejected(), shape.backing_bytes);
    if (slot && !slot->complete()) {
        (void) slot.release();
        return CUVS_CAGRA_RESIDENT_SEARCH_CUDA_UNCONFIRMED;
    }
    return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
}

extern "C" CuvsCagraResidentSearchStatus
cuvs_legacy_graph_prepare(CuvsCagraIndex index, int device, const CuvsLegacyGraphShape *shape,
                          CuvsExtraSearchStop should_yield, void *arg, CuvsLegacyGraphSlot **out)
{
    return legacy_graph_prepare(index, device, *shape, nullptr, 0, should_yield, arg, out);
}

extern "C" CuvsCagraResidentSearchStatus
cuvs_legacy_graph_replay(CuvsLegacyGraphSlot *slot, const float *query, CuvsSearchResult *out)
{
    g_last_search_error[0] = '\0';
    const auto device_status = cudaSetDevice(slot->device);
    if (device_status != cudaSuccess) {
        set_search_error("legacy_graph_replay", cudaGetErrorString(device_status));
        return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
    }
    auto &host = slot->host;
    std::memcpy(host.query, query, slot->shape.dim * sizeof(float));
    const auto stream = slot->cuda_stream();
    const auto launch = cudaGraphLaunch(slot->graph.executable, stream);
    if (cudaStreamSynchronize(stream) != cudaSuccess)
        return CUVS_CAGRA_RESIDENT_SEARCH_CUDA_UNCONFIRMED;
    if (launch != cudaSuccess) {
        set_search_error("legacy_graph_replay", cudaGetErrorString(launch));
        return CUVS_CAGRA_RESIDENT_SEARCH_FAILED;
    }
    for (uint32_t i = 0; i < slot->shape.k; ++i) {
        out[i].item_id = host.ids[i];
        out[i].distance = host.distances[i];
    }
    return CUVS_CAGRA_RESIDENT_SEARCH_OK;
}

extern "C" bool
cuvs_legacy_graph_free(CuvsLegacyGraphSlot *slot)
{
    if (!slot->complete())
        return false;
    delete slot;
    return true;
}

#ifdef PGCUVS_CAGRA_GRAPH_PROBE
extern "C" int
cuvs_cagra_graph_probe(CuvsCagraIndex index, const float *queries, int dim,
                      int device, int mode)
{
    const CuvsLegacyGraphShape shape{512, 4, 1, 0, 0, 0, CUVS_LEGACY_GRAPH_PROBE_BYTES};
    if (dim != static_cast<int>(shape.dim) || !legacy_graph_shape(index, device, shape))
        return 3;
    CuvsLegacyGraphSlot *slot = nullptr;
    const auto prepared = legacy_graph_prepare(index, device, shape, queries, mode, nullptr, nullptr, &slot);
    if (prepared == CUVS_CAGRA_RESIDENT_SEARCH_CUDA_UNCONFIRMED)
        std::_Exit(EXIT_FAILURE);
    if (prepared != CUVS_CAGRA_RESIDENT_SEARCH_OK || !slot)
        return prepared != CUVS_CAGRA_RESIDENT_SEARCH_OK || mode == 0;

    constexpr int64_t expected[] = {199, 349, 199};
    bool ok = true;
    for (size_t i = 0; i < 3; ++i) {
        CuvsSearchResult result;
        const auto status = cuvs_legacy_graph_replay(slot, queries + (i == 1 ? dim : 0), &result);
        if (status == CUVS_CAGRA_RESIDENT_SEARCH_CUDA_UNCONFIRMED)
            std::_Exit(EXIT_FAILURE);
        if (status != CUVS_CAGRA_RESIDENT_SEARCH_OK || result.item_id != expected[i] ||
            !std::isfinite(result.distance) || std::abs(result.distance) > 1e-5f) {
            ok = false;
            break;
        }
        fprintf(stderr, "[graph_probe] replay=%zu id=%lld distance=%g\n", i,
                (long long)result.item_id, result.distance);
    }
    if (!cuvs_legacy_graph_free(slot))
        std::_Exit(EXIT_FAILURE);
    return ok ? 0 : 1;
}
#endif
