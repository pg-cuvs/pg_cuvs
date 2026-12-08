/* Simulates an older backend that sends CUVS_OP_LOAD without setting
 * index_relfilenode (index_relfilenode == 0). Against a daemon whose index
 * has a *.generations directory, the daemon must fail closed with
 * CUVS_STATUS_NOT_CURRENT. */

#include <stdio.h>
#include <stdlib.h>

#include "cuvs_ipc.h"

int
main(int argc, char **argv)
{
    if (argc != 4)
    {
        fprintf(stderr, "usage: %s <socket> <db_oid> <index_oid>\n", argv[0]);
        return 2;
    }
    const char *sock = argv[1];
    uint32_t db_oid = (uint32_t) strtoul(argv[2], NULL, 10);
    uint32_t idx_oid = (uint32_t) strtoul(argv[3], NULL, 10);
    char msg[256] = {0};

    /* Do NOT call cuvs_ipc_set_identity -> index_relfilenode stays 0. */
    int rc = cuvs_ipc_manual(sock, CUVS_OP_LOAD, db_oid, idx_oid, msg, sizeof(msg));
    printf("old_client rc=%d msg=%s\n", rc, msg);
    if (rc != CUVS_STATUS_NOT_CURRENT)
    {
        fprintf(stderr, "FAIL: expected CUVS_STATUS_NOT_CURRENT (%d), got %d (%s)\n",
                CUVS_STATUS_NOT_CURRENT, rc, msg);
        return 1;
    }
    return 0;
}
