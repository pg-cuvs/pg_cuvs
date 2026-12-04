/* Check the real client command against the resident v6 baseline bytes. */
#define _GNU_SOURCE
#include "cuvs_ipc.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct ResidentWireProbe
{
    int listener;
    CuvsCmdFrame command;
    CuvsPageOverlayRequest overlay;
} ResidentWireProbe;

static void *
receive_once(void *data)
{
    ResidentWireProbe *probe = data;
    CuvsReplyHeader reply = {.status = CUVS_STATUS_NOT_FOUND};
    int fd = accept(probe->listener, NULL, NULL);

    assert(fd >= 0);
    assert(recv(fd, &probe->command, sizeof(probe->command), MSG_WAITALL) == (ssize_t)sizeof(probe->command));
    assert(recv(fd, &probe->overlay, sizeof(probe->overlay), MSG_WAITALL) == (ssize_t)sizeof(probe->overlay));
    assert(write(fd, &reply, sizeof(reply)) == (ssize_t)sizeof(reply));
    assert(close(fd) == 0);
    return NULL;
}

static CuvsCmdFrame
send_resident(const struct sockaddr_un *addr, int listener, uint32_t search_mode, uint32_t cagra_wait,
              uint32_t bf_wait)
{
    ResidentWireProbe received = {.listener = listener};
    CuvsPageOverlayRequest requested = {.boot_id = 14, .base = {
        .system_identifier = 2, .index_nonce = 3, .base_nonce = 5, .graph_nonce = 5, .n_slots = 16,
    }};
    CuvsPageResidentCursor cursor = {.fd = -1};
    CuvsPageResidentWindow window = {0};
    CuvsPageProgress progress = {0};
    CuvsPageOverlayResult base[2], pending[2];
    const float query[4] = {1.0f};
    uint32_t latency;
    pthread_t worker;

    assert(pthread_create(&worker, NULL, receive_once, &received) == 0);
    assert(cuvs_ipc_search_page_resident(addr->sun_path, 11, 12, &requested, query, 4, 2,
        CUVS_METRIC_L2, 128, 2, 0, search_mode, 0, cagra_wait, bf_wait, NULL, &cursor,
        base, 2, pending, 2, &window, &latency, &progress, false) == CUVS_STATUS_NOT_FOUND);
    assert(cursor.fd == -1 && pthread_join(worker, NULL) == 0);
    requested.base.length = sizeof(requested);
    assert(memcmp(&received.overlay, &requested, sizeof(requested)) == 0);
    assert(received.command.shm_key[0] == '/');
    memset(received.command.shm_key, 0, sizeof(received.command.shm_key)); /* nondeterministic payload name */
    return received.command;
}

int
main(void)
{
    char dir[] = "/tmp/cuvs-resident-wire-XXXXXX";
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    int listener;
    /* Exact prior initializer plus the protocol stamp from send_cmd(). */
    CuvsCmdFrame expected = {.proto_magic = CUVS_PROTO_MAGIC, .proto_version = CUVS_PROTO_VERSION,
        .op = CUVS_OP_SEARCH_PAGE_RESIDENT, .db_oid = 11, .index_oid = 12, .dim = 4, .k = 2,
        .metric = CUVS_METRIC_L2, .itopk_size = 128, .search_width = 2, .n_vecs = 1};

    alarm(10);
    assert(mkdtemp(dir));
    assert(snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/uds", dir) > 0);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(listener >= 0 && bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(listener, 1) == 0);
    CuvsCmdFrame off = send_resident(&addr, listener, 0, 0, 0);
    assert(memcmp(&off, &expected, sizeof(off)) == 0);
    CuvsCmdFrame on = send_resident(&addr, listener, 0, 731, 0);
    expected.cagra_batch_wait_us = 731;
    assert(memcmp(&on, &expected, sizeof(on)) == 0);
    CuvsCmdFrame bf = send_resident(&addr, listener, 1, 0, 1294);
    expected.search_mode = 1;
    expected.cagra_batch_wait_us = 0;
    expected.bf_batch_wait_us = 1294;
    assert(memcmp(&bf, &expected, sizeof(bf)) == 0);
    assert(close(listener) == 0 && unlink(addr.sun_path) == 0 && rmdir(dir) == 0);
    puts("PASS resident wait=0 baseline bytes and independent positive windows");
    return 0;
}
