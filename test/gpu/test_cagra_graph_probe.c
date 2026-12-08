#include "cuvs_ipc.h"
#include "cuvs_lw_policy.h"
#include "cuvs_wrapper.h"
#include <stdio.h>
#include <string.h>

int cuvs_cagra_graph_probe(CuvsCagraIndex, const float *, int, int, int);

int
main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    const char *modes[] = {"replay", "workspace-overflow", "allocation-node", "shape"};
    int mode = 0;
    while (mode < 4 && strcmp(argv[1], modes[mode]))
        ++mode;
    if (mode == 4)
        return 2;

    enum { rows = 512, dim = 4 };
    float vectors[rows][dim];
    for (int i = 0; i < rows; ++i) {
        vectors[i][0] = (float) (i + 1);
        vectors[i][1] = 1;
        vectors[i][2] = 2;
        vectors[i][3] = 3;
    }
    const float queries[2][dim] = {{200, 1, 2, 3}, {350, 1, 2, 3}};
    if (mode == 3 && cuvs_cagra_graph_probe(NULL, &queries[0][0], dim, 0, 0) != 3)
        return 1;
    CuvsCagraIndex index = cuvs_cagra_build(&vectors[0][0], rows, dim, CUVS_METRIC_L2,
                                           32, 64, CUVS_CAGRA_BUILD_NN_DESCENT, 0,
                                           CUVS_LW_OVERFLOW_ERROR, NULL);
    if (!index) {
        fprintf(stderr, "fixture CAGRA build failed\n");
        return 1;
    }
    int rc = mode == 3
        ? (cuvs_cagra_graph_probe(index, &queries[0][0], dim + 1, 0, 0) != 3)
        : cuvs_cagra_graph_probe(index, &queries[0][0], dim, 0, mode);
    cuvs_cagra_free(index, 0);
    fprintf(stderr, "%s %s\n", rc ? "FAIL" : "PASS", modes[mode]);
    return rc;
}
