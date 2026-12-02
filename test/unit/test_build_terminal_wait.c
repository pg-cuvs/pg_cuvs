/* Exercise terminal BUILD waits against shortened socket timeouts. */
#define _GNU_SOURCE 1

#include "cuvs_ipc.h"
#include "cuvs_build_corpus.h"

#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

int __real_setsockopt(int fd, int level, int name, const void *value, socklen_t size);
ssize_t __real_read(int fd, void *buf, size_t size);
ssize_t __real_send(int fd, const void *buf, size_t size, int flags);

static _Thread_local int shortened_receive;
static _Thread_local long send_timeout_sec;
static _Thread_local bool cancel_when_ready;
static atomic_bool pending_late_cancel;
static atomic_bool silent_payload_received;
static _Thread_local bool signal_on_approval;
static _Thread_local bool signal_was_blocked;
static _Thread_local bool alarm_when_ready;
static _Thread_local bool post_alarm_at_snapshot;
static volatile sig_atomic_t delivered_cancel_signal;
static volatile sig_atomic_t delivered_noncancel_alarm;

static void
mark_cancel_signal(int signum)
{
    (void) signum;
    delivered_cancel_signal = 1;
}

static void
mark_noncancel_alarm(int signum)
{
    (void) signum;
    delivered_noncancel_alarm = 1;
}

ssize_t
__wrap_send(int fd, const void *buf, size_t size, int flags)
{
    if (signal_on_approval && size == 1 &&
        *(const unsigned char *) buf == CUVS_BUILD_APPROVE_BYTE)
    {
        sigset_t pending;

        signal_on_approval = false;
        signal_was_blocked = raise(SIGINT) == 0 && !delivered_cancel_signal &&
            sigpending(&pending) == 0 && sigismember(&pending, SIGINT) == 1;
    }
    return __real_send(fd, buf, size, flags);
}

ssize_t
__wrap_read(int fd, void *buf, size_t size)
{
    ssize_t n = __real_read(fd, buf, size);

    if (n == (ssize_t) sizeof(CuvsReplyHeader) &&
        ((const CuvsReplyHeader *) buf)->status == CUVS_STATUS_BUILD_READY)
    {
        if (cancel_when_ready)
            atomic_store(&pending_late_cancel, true);
        if (alarm_when_ready)
            post_alarm_at_snapshot = true;
    }
    return n;
}

int
__wrap_setsockopt(int fd, int level, int name, const void *value, socklen_t size)
{
    if (level == SOL_SOCKET && name == SO_RCVTIMEO && size == sizeof(struct timeval))
    {
        struct timeval timeout;
        memcpy(&timeout, value, sizeof(timeout));
        if (timeout.tv_sec == 600)
        {
            int rc;

            timeout.tv_sec = 0;
            timeout.tv_usec = 100000;
            rc = __real_setsockopt(fd, level, name, &timeout, sizeof(timeout));
            shortened_receive = rc == 0;
            return rc;
        }
    }
    if (level == SOL_SOCKET && name == SO_SNDTIMEO)
    {
        int rc = __real_setsockopt(fd, level, name, value, size);
        struct timeval actual;
        socklen_t actual_size = sizeof(actual);

        if (rc == 0 && getsockopt(fd, SOL_SOCKET, name, &actual, &actual_size) == 0)
            send_timeout_sec = actual.tv_sec;
        return rc;
    }
    return __real_setsockopt(fd, level, name, value, size);
}

enum BuildOp { BUILD, BUILD_FLAT, BUILD_MULTI, BUILD_IVFPQ, BUILD_PAGES, BUILD_COUNT };
enum ReplyMode { LATE_OK, PEER_LOST, SILENT, CANCEL_AT_READY, SIGNAL_AT_APPROVAL,
                 NONCANCEL_TIMER, LATE_CANCEL, APPROVED_ERROR, UNFENCED_OK,
                 LEGACY, NEGOTIATION_LOST };

static const char *const op_names[BUILD_COUNT] = {
    "BUILD", "BUILD_FLAT", "BUILD_MULTI", "BUILD_IVFPQ", "BUILD_PAGES"
};
static const uint32_t wire_ops[BUILD_COUNT] = {
    CUVS_OP_BUILD_APPROVAL, CUVS_OP_BUILD_FLAT_APPROVAL, CUVS_OP_BUILD_APPROVAL,
    CUVS_OP_BUILD_IVFPQ_APPROVAL, CUVS_OP_BUILD_PAGES_APPROVAL
};
static const uint32_t legacy_ops[BUILD_COUNT] = {
    CUVS_OP_BUILD, CUVS_OP_BUILD_FLAT, CUVS_OP_BUILD,
    CUVS_OP_BUILD_IVFPQ, CUVS_OP_BUILD_PAGES
};
static const uint64_t page_nonce = 12345;
static const uint32_t page_degree = 199;
static const char build_notice[] = "mock build notice";

#define REPLY_DELAY_MS 600        /* longer than the injected 100 ms timeout */
#define MOCK_TIMEOUT_MS 3000
#define MOCK_INDEX_RFN 77u
#define MOCK_HEAP_RFN 88u
#define PROMPT_LIMIT_MS 2000

typedef struct Mock {
    int listener;
    enum BuildOp op;
    enum ReplyMode mode;
    int ok;
    int approved;
} Mock;

static int failures;
static int cb_calls;
static int cancel_after;
static int terminal_cb_calls;
static int terminal_cb_saw_cancel;

static void
check(const char *op, const char *label, long actual, long expected)
{
    if (actual != expected)
    {
        fprintf(stderr, "FAIL %s / %s: got %ld, expected %ld\n", op, label, actual, expected);
        failures++;
    }
}

static int
wait_cb(void)
{
    cb_calls++;
    if (post_alarm_at_snapshot)
    {
        post_alarm_at_snapshot = false;
        (void) raise(SIGALRM);
    }
    return delivered_cancel_signal || atomic_load(&pending_late_cancel) ||
        (cancel_after > 0 && cb_calls >= cancel_after && atomic_load(&silent_payload_received));
}

static void
terminal_cb(void)
{
    bool pending = atomic_exchange(&pending_late_cancel, false);

    terminal_cb_calls++;
    terminal_cb_saw_cancel = pending || delivered_cancel_signal;
    delivered_cancel_signal = 0;
}

static long
mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int
read_command(int fd, enum BuildOp op, bool approval)
{
    CuvsCmdFrame cmd;
    uint32_t n_partials = op == BUILD_MULTI ? 1 : 0;

    return recv(fd, &cmd, sizeof(cmd), MSG_WAITALL) == (ssize_t) sizeof(cmd) &&
           cmd.op == (approval ? wire_ops[op] : legacy_ops[op]) &&
           cmd.n_partials == n_partials && cmd.proto_magic == CUVS_PROTO_MAGIC &&
           cmd.proto_version == CUVS_PROTO_VERSION &&
           cmd.index_relfilenode == MOCK_INDEX_RFN && cmd.heap_relfilenode == MOCK_HEAP_RFN;
}

static int
read_payload(int fd, enum BuildOp op)
{
    CuvsPageBuildRequest page;
    char index_dir[CUVS_PAGE_INDEX_DIR_SIZE];
    CuvsPartialDesc partial;

    return (op != BUILD_PAGES ||
            (recv(fd, &page, sizeof(page), MSG_WAITALL) == (ssize_t) sizeof(page) &&
             page.length == sizeof(page))) &&
           recv(fd, index_dir, sizeof(index_dir), MSG_WAITALL) == (ssize_t) sizeof(index_dir) &&
           (op != BUILD_MULTI ||
            recv(fd, &partial, sizeof(partial), MSG_WAITALL) == (ssize_t) sizeof(partial));
}

static void *
mock_daemon(void *arg)
{
    Mock *mock = arg;
    struct pollfd listener = {.fd = mock->listener, .events = POLLIN};
    struct timeval timeout = {.tv_sec = MOCK_TIMEOUT_MS / 1000};
    CuvsReplyHeader reply = {.status = CUVS_STATUS_OK};
    CuvsReplyHeader accepted = {.status = CUVS_STATUS_BUILD_ACCEPTED};
    int fd;

    if (poll(&listener, 1, MOCK_TIMEOUT_MS) <= 0)
        return NULL;
    fd = accept(mock->listener, NULL, NULL);
    if (fd < 0)
        return NULL;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        !read_command(fd, mock->op, true))
        goto done;

    if (mock->mode == NEGOTIATION_LOST)
    {
        close(fd);
        mock->ok = poll(&listener, 1, 150) == 0;
        return NULL;
    }
    if (mock->mode == LEGACY)
    {
        CuvsReplyHeader rejected = {.status = CUVS_STATUS_ERROR, .error = "unknown op"};

        if (write(fd, &rejected, sizeof(rejected)) != (ssize_t) sizeof(rejected))
            goto done;
        close(fd);
        if (poll(&listener, 1, MOCK_TIMEOUT_MS) <= 0)
            return NULL;
        fd = accept(mock->listener, NULL, NULL);
        if (fd < 0)
            return NULL;
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
            !read_command(fd, mock->op, false))
            goto done;
    }
    else if (write(fd, &accepted, sizeof(accepted)) != (ssize_t) sizeof(accepted))
        goto done;
    if (!read_payload(fd, mock->op))
        goto done;

    if (mock->mode == LATE_OK)
        usleep(REPLY_DELAY_MS * 1000);

    if (mock->mode == SILENT)
    {
        struct pollfd client = {.fd = fd, .events = POLLIN};
        unsigned char unexpected;
        /* Stay connected without a reply until the cancelled client closes. */
        atomic_store(&silent_payload_received, true);
        if (poll(&client, 1, MOCK_TIMEOUT_MS) <= 0 || read(fd, &unexpected, 1) != 0)
            goto done;
        mock->ok = 1;
        goto done;
    }
    if (mock->mode == PEER_LOST)
    {
        mock->ok = 1;
        goto done;
    }

    if (mock->mode != UNFENCED_OK && mock->mode != LEGACY)
    {
        CuvsReplyHeader ready = {.status = CUVS_STATUS_BUILD_READY};
        unsigned char approval;

        if (write(fd, &ready, sizeof(ready)) != (ssize_t) sizeof(ready))
            goto done;
        ssize_t received = read(fd, &approval, sizeof(approval));
        if (mock->mode == CANCEL_AT_READY)
        {
            mock->ok = received == 0;
            goto done;
        }
        if (received != (ssize_t) sizeof(approval) || approval != CUVS_BUILD_APPROVE_BYTE)
            goto done;
        mock->approved = 1;
    }

    if (mock->op == BUILD_PAGES && mock->mode != LEGACY)
        reply.delta_merged = page_degree;
    bool delayed_nonce = mock->mode == LATE_CANCEL && mock->op == BUILD_PAGES;
    if ((mock->mode == LATE_CANCEL && !delayed_nonce) || mock->mode == APPROVED_ERROR)
    {
        atomic_store(&pending_late_cancel, true);
        usleep(REPLY_DELAY_MS * 1000);
    }
    if (mock->mode == APPROVED_ERROR)
        reply.status = CUVS_STATUS_PERSIST_FAILED;
    memcpy(reply.notice_out, build_notice, sizeof(build_notice));
    if (write(fd, &reply, sizeof(reply)) != (ssize_t) sizeof(reply))
        goto done;
    if (delayed_nonce)
    {
        atomic_store(&pending_late_cancel, true);
        usleep(REPLY_DELAY_MS * 1000);
    }
    if ((mock->approved || mock->mode == LEGACY) &&
        reply.status == CUVS_STATUS_OK && mock->op == BUILD_PAGES &&
        write(fd, &page_nonce, sizeof(page_nonce)) != (ssize_t) sizeof(page_nonce))
        goto done;

    mock->ok = 1;
done:
    close(fd);
    return NULL;
}

static int
call_op(enum BuildOp op, const char *path, uint64_t *nonce_out, uint32_t *degree_out)
{
    CuvsBuildCorpus corpus = {.kind = CORPUS_SHM, .fd = -1, .shm_name = "/pgcuvs-mock"};
    CuvsPartialDesc partial = {.shm_name = "/pgcuvs-mock-p0", .n_vecs = 2};
    CuvsPageBuildRequest page = {.length = sizeof(page)};
    const float vecs[4] = {1, 2, 3, 4};
    const uint64_t tids[2] = {1, 2};

    /* every call names index 2; each frame, the resent legacy one included, carries this identity. */
    cuvs_ipc_set_index_identity(2, MOCK_INDEX_RFN, MOCK_HEAP_RFN);
    switch (op)
    {
        case BUILD:
        case BUILD_PAGES:
            return cuvs_ipc_build(path, 1, 2, &corpus, NULL, NULL, 2, 2, 0, "/tmp",
                                  3, 4, 1, 0, 0, 0, 0,
                                  op == BUILD_PAGES ? &page : NULL, nonce_out, NULL, degree_out);
        case BUILD_FLAT:
            return cuvs_ipc_build_flat(path, 1, 2, &corpus, NULL, NULL, 2, 2, 0, "/tmp", 3, 4);
        case BUILD_MULTI:
            return cuvs_ipc_build_multi(path, 1, 2, &partial, 1, 2, 2, 0, "/tmp",
                                        3, 4, 0, 0, 0, 0, 0);
        case BUILD_IVFPQ:
            return cuvs_ipc_build_ivfpq(path, 1, 2, vecs, tids, 2, 2, 0, "/tmp", 3, 4, 0, 0, 0);
        default:
            abort();
    }
}

static void
run_case(enum BuildOp op, const char *path, enum ReplyMode mode)
{
    Mock mock = {.listener = socket(AF_UNIX, SOCK_STREAM, 0), .op = op, .mode = mode};
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    pthread_t thread;
    uint64_t nonce = 0;
    uint32_t degree = UINT32_MAX;
    long start, elapsed;
    int rc;

    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (mock.listener < 0 || bind(mock.listener, (struct sockaddr *) &addr, sizeof(addr)) != 0 ||
        listen(mock.listener, 1) != 0 || pthread_create(&thread, NULL, mock_daemon, &mock) != 0)
    {
        fprintf(stderr, "FAIL %s / mock daemon setup\n", op_names[op]);
        exit(EXIT_FAILURE);
    }

    cb_calls = 0;
    cancel_after = mode == SILENT ? 2 : 0;
    cancel_when_ready = mode == CANCEL_AT_READY;
    signal_on_approval = mode == SIGNAL_AT_APPROVAL;
    alarm_when_ready = mode == NONCANCEL_TIMER;
    post_alarm_at_snapshot = false;
    signal_was_blocked = false;
    delivered_cancel_signal = 0;
    delivered_noncancel_alarm = 0;
    atomic_store(&pending_late_cancel, false);
    atomic_store(&silent_payload_received, false);
    terminal_cb_calls = terminal_cb_saw_cancel = 0;
    shortened_receive = 0;
    send_timeout_sec = -1;
    start = mono_ms();
    rc = call_op(op, path, &nonce, &degree);
    elapsed = mono_ms() - start;
    pthread_join(thread, NULL);
    close(mock.listener);
    unlink(path);

    check(op_names[op], "mock daemon read request and completed its script", mock.ok, 1);
    check(op_names[op], "600-second receive timeout was shortened by the fixture", shortened_receive, 1);
    check(op_names[op], "send timeout after connect", send_timeout_sec, 600);
    bool expect_approval = mode == LATE_OK || mode == LATE_CANCEL ||
        mode == APPROVED_ERROR || mode == SIGNAL_AT_APPROVAL || mode == NONCANCEL_TIMER;
    check(op_names[op], "approval byte", mock.approved, expect_approval);
    check(op_names[op], "terminal callback count", terminal_cb_calls, expect_approval);
    if (op == BUILD_PAGES)
        check(op_names[op], "page degree from terminal reply", degree,
              rc == CUVS_STATUS_OK && mode != LEGACY ? page_degree : 0);
    switch (mode)
    {
        case LATE_OK:
            check(op_names[op], "wait callback was polled before the late reply", cb_calls > 0, 1);
            check(op_names[op], "late reply status", rc, CUVS_STATUS_OK);
            check(op_names[op], "daemon notice", strcmp(cuvs_ipc_last_notice_out(), build_notice), 0);
            if (op == BUILD_PAGES)
                check(op_names[op], "graph nonce", (long) nonce, (long) page_nonce);
            break;
        case PEER_LOST:
            check(op_names[op], "peer loss status", rc, CUVS_STATUS_ERROR);
            check(op_names[op], "peer loss completed promptly", elapsed < PROMPT_LIMIT_MS, 1);
            break;
        case SILENT:
            check(op_names[op], "silent daemon status", rc, CUVS_STATUS_CANCELED);
            check(op_names[op], "silent daemon cancel was prompt", elapsed < PROMPT_LIMIT_MS, 1);
            check(op_names[op], "silent daemon cancel callback", cb_calls >= cancel_after, 1);
            break;
        case CANCEL_AT_READY:
            check(op_names[op], "cancel after READY and before approval", rc, CUVS_STATUS_CANCELED);
            break;
        case SIGNAL_AT_APPROVAL:
            check(op_names[op], "SIGINT remains blocked during the approval write", signal_was_blocked, 1);
            check(op_names[op], "approved BUILD with a signal in the decision window", rc, CUVS_STATUS_OK);
            check(op_names[op], "terminal callback consumed late SIGINT", terminal_cb_saw_cancel, 1);
            break;
        case NONCANCEL_TIMER:
            check(op_names[op], "non-cancel timer permits approval", rc, CUVS_STATUS_OK);
            check(op_names[op], "non-cancel timer was delivered after masking", delivered_noncancel_alarm, 1);
            check(op_names[op], "terminal callback saw no query cancel", terminal_cb_saw_cancel, 0);
            break;
        case LATE_CANCEL:
            check(op_names[op], "approved BUILD status despite late cancel", rc, CUVS_STATUS_OK);
            check(op_names[op], "terminal callback consumed late cancel", terminal_cb_saw_cancel, 1);
            if (op == BUILD_PAGES)
                check(op_names[op], "page nonce arrived despite late cancel", (long) nonce, (long) page_nonce);
            break;
        case APPROVED_ERROR:
            check(op_names[op], "approved BUILD error despite late cancel", rc, CUVS_STATUS_PERSIST_FAILED);
            check(op_names[op], "terminal callback consumed late cancel", terminal_cb_saw_cancel, 1);
            break;
        case UNFENCED_OK:
            check(op_names[op], "success without approval is rejected", rc, CUVS_STATUS_PROTO_MISMATCH);
            break;
        case LEGACY:
            check(op_names[op], "legacy status after explicit rejection", rc, CUVS_STATUS_OK);
            if (op == BUILD_PAGES)
                check(op_names[op], "legacy graph nonce", (long) nonce, (long) page_nonce);
            break;
        case NEGOTIATION_LOST:
            check(op_names[op], "negotiation loss is an error", rc, CUVS_STATUS_ERROR);
            break;
    }
}

int
main(void)
{
    char dir[] = "/tmp/pgcuvs-bw-XXXXXX";
    char path[sizeof(dir) + sizeof("/mock.sock")];

    if (mkdtemp(dir) == NULL)
    {
        perror("mkdtemp");
        return EXIT_FAILURE;
    }
    snprintf(path, sizeof(path), "%s/mock.sock", dir);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, mark_cancel_signal);
    signal(SIGALRM, mark_noncancel_alarm);
    alarm(90);
    cuvs_ipc_set_wait_callback(wait_cb);
    cuvs_ipc_set_build_terminal_callback(terminal_cb);

    for (enum BuildOp op = BUILD; op < BUILD_COUNT; op++)
    {
        run_case(op, path, LATE_OK);
        run_case(op, path, PEER_LOST);
        run_case(op, path, SILENT);
        run_case(op, path, CANCEL_AT_READY);
        run_case(op, path, SIGNAL_AT_APPROVAL);
        run_case(op, path, NONCANCEL_TIMER);
        run_case(op, path, LATE_CANCEL);
        run_case(op, path, APPROVED_ERROR);
        run_case(op, path, UNFENCED_OK);
        run_case(op, path, LEGACY);
        run_case(op, path, NEGOTIATION_LOST);
    }
    alarm(0);
    rmdir(dir);

    if (failures)
    {
        fprintf(stderr, "test_build_terminal_wait: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    puts("test_build_terminal_wait: all checks passed");
    return EXIT_SUCCESS;
}
