/*
 * GPU check of the CAGRA graph-degree guard against the real cuVS wrapper (needs a CUDA device; not part of make
 * test-unit). An index whose graph_degree is above 224 (built at the requested width: index scans of it use the CPU)
 * cannot be searched by the multi-CTA kernel, which cuVS runs for fewer queries than twice the SMs: the wrapper
 * refuses such a search (CUVS_SEARCH_FAILED_GRAPH_DEGREE) before it reaches the GPU, and searches the index with a batch large enough for the
 * single-CTA kernel. 224 searches everywhere.
 * Usage: test_cagra_graph_degree
 */
#include "cuvs_wrapper.h"
#include "cuvs_lw_policy.h"
#include "cuvs_ipc.h"
#include "cuvs_util.h"   /* CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;
#define CHECK(label, cond)                                                  \
    do {                                                                    \
        if (!(cond)) { fprintf(stderr, "FAIL %s\n", (label)); g_failures++; } \
        else printf("ok   %s\n", (label));                                  \
    } while (0)

enum { N = 3000, DIM = 8, K = 5 };

static float *
make_vecs(void)
{
    float *v = malloc((size_t) N * DIM * sizeof(float));
    unsigned s = 12345u;
    for (int i = 0; i < N * DIM; i++) {
        s = s * 1103515245u + 12345u;
        v[i] = (float) ((s >> 8) & 0xffff) / 65536.0f;
    }
    return v;
}

/* every query i (row i of v) finds row i first */
static int
self_found(const CuvsSearchResult *r, int q, int k)
{
    for (int i = 0; i < q; i++)
        if (r[(size_t) i * k].item_id != i || fabsf(r[(size_t) i * k].distance) > 1e-3f)
            return 0;
    return 1;
}

static void
check_degree(const float *v, int degree, int sm)
{
    char label[128];
    int wide = degree > CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE;
    int many = 2 * sm;
    CuvsCagraIndex h = cuvs_cagra_build(v, N, DIM, CUVS_METRIC_L2, degree, degree, CUVS_CAGRA_BUILD_NN_DESCENT, 0,
                                        CUVS_LW_OVERFLOW_ERROR, NULL);
    snprintf(label, sizeof(label), "degree %d: build", degree);
    CHECK(label, h != NULL);
    if (!h)
        return;
    CuvsSearchResult *r = calloc((size_t) many * K, sizeof(CuvsSearchResult));

    snprintf(label, sizeof(label), "degree %d: one query is %s", degree, wide ? "refused (GRAPH_DEGREE)" : "searched");
    int rc = cuvs_cagra_search(h, v, DIM, K, r, 0, 0, 0);
    CHECK(label, rc == (wide ? CUVS_SEARCH_FAILED_GRAPH_DEGREE : 0) && (wide || self_found(r, 1, K)));
    snprintf(label, sizeof(label), "degree %d: unsearchable_degree(1 query) = %d", degree, wide ? degree : 0);
    CHECK(label, cuvs_cagra_unsearchable_degree(h, 1, K, 0, 0) == (wide ? degree : 0));

    uint32_t words[(N + 31) / 32];
    memset(words, 0, sizeof(words));   /* nothing excluded */
    snprintf(label, sizeof(label), "degree %d: a filtered query is %s", degree, wide ? "refused (GRAPH_DEGREE)" : "searched");
    rc = cuvs_cagra_search_filtered(h, v, DIM, K, words, N, r, 0, 0, 0);
    CHECK(label, rc == (wide ? CUVS_SEARCH_FAILED_GRAPH_DEGREE : 0) && (wide || self_found(r, 1, K)));

    snprintf(label, sizeof(label), "degree %d: a batch of %d queries is %s", degree, many - 1, wide ? "refused (GRAPH_DEGREE)" : "searched");
    rc = cuvs_cagra_search_batch(h, v, many - 1, DIM, K, r, 0, 0, 0);
    CHECK(label, rc == (wide ? CUVS_SEARCH_FAILED_GRAPH_DEGREE : 0) && (wide || self_found(r, many - 1, K)));

    snprintf(label, sizeof(label), "degree %d: a batch of %d queries (single-CTA) is searched", degree, many);
    memset(r, 0, (size_t) many * K * sizeof(CuvsSearchResult));
    rc = cuvs_cagra_search_batch(h, v, many, DIM, K, r, 0, 0, 0);
    CHECK(label, rc == 0 && self_found(r, many, K) && cuvs_cagra_unsearchable_degree(h, (uint32_t) many, K, 0, 0) == 0);

    snprintf(label, sizeof(label), "degree %d: the same batch with itopk 544 (multi-CTA) is %s", degree, wide ? "refused (GRAPH_DEGREE)" : "searched");
    rc = cuvs_cagra_search_batch(h, v, many, DIM, K, r, 0, 544, 0);
    CHECK(label, rc == (wide ? CUVS_SEARCH_FAILED_GRAPH_DEGREE : 0));

    snprintf(label, sizeof(label), "degree %d: one query after the batches is still %s", degree, wide ? "refused (GRAPH_DEGREE)" : "searched");
    rc = cuvs_cagra_search(h, v, DIM, K, r, 0, 0, 0);
    CHECK(label, rc == (wide ? CUVS_SEARCH_FAILED_GRAPH_DEGREE : 0));
    free(r);
    cuvs_cagra_free(h, 0);
}

int
main(void)
{
    int sm = cuvs_gpu_available() ? cuvs_gpu_sm_count(0) : 0;
    if (sm <= 0) {
        fprintf(stderr, "no CUDA device\n");
        return 2;
    }
    printf("info sm=%d\n", sm);
    float *v = make_vecs();
    check_degree(v, 224, sm);
    check_degree(v, 225, sm);
    check_degree(v, 256, sm);
    free(v);
    printf("%s (%d failures)\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
