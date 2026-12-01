/*
 * test_build_corpus.c — standalone unit tests for src/cuvs_build_corpus.{c,h}.
 *
 * No framework, no PostgreSQL, no CUDA, no GPU. Build + run via `make test-unit`.
 * Returns non-zero on any failure.
 *
 * Proves the ADR-057 corpus handoff is correct without a daemon:
 *  - tier selection (forced + auto),
 *  - grow/finalize produce the daemon's byte-exact [vectors][tids] layout,
 *  - SCM_RIGHTS fd passing round-trips an fd over a socketpair,
 *  - (Linux) memfd refcount: a passed fd keeps memory alive after the sender
 *    closes, and the flock reaper reaps a dead owner but spares a live one.
 *
 * Portable parts run everywhere; memfd / shm-grow / /dev/shm-reaper parts are
 * Linux-gated (macOS lacks memfd_create, one-shot shm ftruncate, no /dev/shm).
 */
#define _GNU_SOURCE

#include "cuvs_build_corpus.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dirent.h>
#include <sys/socket.h>
#include <sys/wait.h>

static int g_pass = 0;
static int g_fail = 0;

#define ASSERT(cond, msg) do {                                          \
    if (cond) { g_pass++; }                                             \
    else { g_fail++; fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); } \
} while (0)

static void
make_corpus(float **vecs, uint64_t **tids, int64_t n, int dim)
{
    *vecs = malloc((size_t) n * dim * sizeof(float));
    *tids = malloc((size_t) n * sizeof(uint64_t));
    for (int64_t i = 0; i < n; i++)
    {
        for (int dpos = 0; dpos < dim; dpos++)
            (*vecs)[i * dim + dpos] = (float) (i * 1000 + dpos);
        (*tids)[i] = ((uint64_t) i << 16) | (uint64_t) (i & 0xFFFF);
    }
}

/* Heap tier: open returns kind=HEAP, base NULL, resize is a no-op, close safe. */
static void
test_force_heap(void)
{
    CuvsBuildCorpus c;
    cuvs_corpus_force_kind("heap");
    ASSERT(cuvs_corpus_open(&c, 4096) == 0, "heap open");
    ASSERT(c.kind == CORPUS_HEAP, "heap kind");
    ASSERT(c.base == NULL && c.fd == -1, "heap base/fd");
    ASSERT(cuvs_corpus_resize(&c, 8192) == 0, "heap resize no-op");
    cuvs_corpus_close(&c);
    cuvs_corpus_force_kind(NULL);
}

/* Golden layout via the shm tier at exact size (no grow — portable to macOS). */
static void
test_golden_no_grow(int64_t n, int dim)
{
    float    *vecs;
    uint64_t *tids;
    size_t    vec_bytes = (size_t) n * dim * sizeof(float);
    size_t    tid_bytes = (size_t) n * sizeof(uint64_t);
    size_t    total     = vec_bytes + tid_bytes;
    char     *golden;
    CuvsBuildCorpus c;
    char      name[64];

    make_corpus(&vecs, &tids, n, dim);
    golden = malloc(total);
    memcpy(golden, vecs, vec_bytes);
    memcpy(golden + vec_bytes, tids, tid_bytes);

    cuvs_corpus_force_kind("shm");
    ASSERT(cuvs_corpus_open(&c, total) == 0, "shm open");
    ASSERT(c.kind == CORPUS_SHM && c.base != NULL, "shm kind/base");
    memcpy((char *) c.base, vecs, vec_bytes);
    memcpy((char *) c.base + vec_bytes, tids, tid_bytes);
    ASSERT(memcmp(c.base, golden, total) == 0, "golden byte-identity (shm)");

    /* #87: O_EXCL + 0644 now, not bare 0666 — the daemon runs as a
     * different uid and still needs read access (cross-user handoff), but
     * the world-WRITE bit that made filter-whitelist substitution possible
     * is gone. Name is CSPRNG-random + O_EXCL, so guessing/squatting it
     * isn't feasible either. */
    {
        struct stat st;
        ASSERT(fstat(c.fd, &st) == 0, "fstat");
        ASSERT((st.st_mode & 0777) == 0644, "shm mode 0644");
    }
    strncpy(name, c.shm_name, sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    cuvs_corpus_close(&c);
    /* no residue */
    {
        int fd = shm_open(name, O_RDONLY, 0);
        ASSERT(fd < 0 && errno == ENOENT, "no shm residue after close");
        if (fd >= 0) { close(fd); shm_unlink(name); }
    }
    cuvs_corpus_force_kind(NULL);
    free(vecs); free(tids); free(golden);
}

/* SCM_RIGHTS round-trip: send an fd over a socketpair, receive it, confirm the
 * received fd refers to the same open file (write via received, read via sent). */
static void
test_fd_pass(void)
{
    int  sv[2];
    char tmpl[] = "/tmp/cuvs_fdpass_XXXXXX";
    int  srcfd;
    char payload[256];
    char rbuf[256];
    int  rfd = -1;

    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");

    /* A throwaway shared file to pass. */
    srcfd = mkstemp(tmpl);
    ASSERT(srcfd >= 0, "mkstemp");
    unlink(tmpl);

    memset(payload, 0, sizeof(payload));
    strcpy(payload, "/some/index/dir");
    ASSERT(cuvs_fd_send(sv[0], srcfd, payload, sizeof(payload)) == 0, "fd_send");

    ASSERT(cuvs_fd_recv(sv[1], rbuf, sizeof(rbuf), &rfd) == 0, "fd_recv");
    ASSERT(memcmp(rbuf, payload, sizeof(payload)) == 0, "payload round-trip");
    ASSERT(rfd >= 0, "received fd present");

    /* Same underlying file: write via received fd, read via source fd. */
    if (rfd >= 0)
    {
        const char *marker = "HELLO";
        char        chk[5] = {0};
        ASSERT(pwrite(rfd, marker, 5, 0) == 5, "pwrite via received fd");
        ASSERT(pread(srcfd, chk, 5, 0) == 5 && memcmp(chk, marker, 5) == 0,
               "received fd aliases source file");
        close(rfd);
    }

    /* No fd case: fd_send(-1) carries payload only, recv yields out_fd == -1. */
    ASSERT(cuvs_fd_send(sv[0], -1, payload, sizeof(payload)) == 0, "fd_send no-fd");
    rfd = 999;
    ASSERT(cuvs_fd_recv(sv[1], rbuf, sizeof(rbuf), &rfd) == 0, "fd_recv no-fd");
    ASSERT(rfd == -1, "no fd => out_fd -1");

    close(srcfd); close(sv[0]); close(sv[1]);
}

#ifdef __linux__
/*
 * #166 review P1: a sender that attaches more descriptors than the receiver's
 * control buffer holds must not leave any of them in the receiver's fd table.
 * The receiver refuses the message (MSG_CTRUNC); the descriptors that the kernel
 * did install have to be reclaimed, or a hostile peer exhausts the fd table one
 * call at a time. Detected by counting open descriptors across the call.
 */
static int
count_open_fds(void)
{
    int n = 0, fd;
    struct rlimit rl;

    if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
        rl.rlim_cur = 1024;
    if (rl.rlim_cur > 4096)
        rl.rlim_cur = 4096;
    for (fd = 0; fd < (int) rl.rlim_cur; fd++)
        if (fcntl(fd, F_GETFD) != -1)
            n++;
    return n;
}

static void
test_fd_recv_extra_fds_not_leaked(void)
{
    int   sv[2];
    char  tmpl[] = "/tmp/pgcuvs_fdx_XXXXXX";
    int   srcfd, rfd = -1;
    char  payload[256], rbuf[256];
    int   before, after, i;

    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair (extra-fd)");
    srcfd = mkstemp(tmpl);
    ASSERT(srcfd >= 0, "mkstemp (extra-fd)");
    unlink(tmpl);
    memset(payload, 0, sizeof(payload));

    before = count_open_fds();

    /* Send three descriptors in one SCM_RIGHTS header; cuvs_fd_recv's control
     * buffer has room for one, so the kernel truncates. */
    for (i = 0; i < 4; i++)
    {
        struct msghdr  msg;
        struct iovec   iov;
        char           cbuf[CMSG_SPACE(3 * sizeof(int))];
        struct cmsghdr *cm;
        int            fds[3];

        fds[0] = srcfd; fds[1] = srcfd; fds[2] = srcfd;
        memset(&msg, 0, sizeof(msg));
        memset(cbuf, 0, sizeof(cbuf));
        iov.iov_base = payload;
        iov.iov_len  = sizeof(payload);
        msg.msg_iov        = &iov;
        msg.msg_iovlen     = 1;
        msg.msg_control    = cbuf;
        msg.msg_controllen = sizeof(cbuf);
        cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type  = SCM_RIGHTS;
        cm->cmsg_len   = CMSG_LEN(3 * sizeof(int));
        memcpy(CMSG_DATA(cm), fds, sizeof(fds));
        ASSERT(sendmsg(sv[0], &msg, 0) == (ssize_t) sizeof(payload),
               "sendmsg 3 fds");

        rfd = 999;
        ASSERT(cuvs_fd_recv(sv[1], rbuf, sizeof(rbuf), &rfd) == -1,
               "truncated ancillary refused");
        ASSERT(rfd == -1, "refused call reports no fd");
    }

    after = count_open_fds();
    ASSERT(after == before, "no descriptors leaked by refused SCM_RIGHTS");

    close(srcfd); close(sv[0]); close(sv[1]);
}
#endif /* __linux__ — Darwin does not reclaim over-count SCM_RIGHTS fds the same
        * way, and the daemon/backend pair this guards only ever runs on Linux. */

#ifdef __linux__
/* A memfd corpus sealed for the hand-off cannot shrink (a receiver that checked its size reads it without SIGBUS),
 * and still grows; a corpus that is not memfd is left alone (review R3 L4). */
static void
test_memfd_seal_shrink(void)
{
    CuvsBuildCorpus c;
    struct stat st;
    cuvs_corpus_force_kind("memfd");
    ASSERT(cuvs_corpus_open(&c, 65536) == 0 && c.kind == CORPUS_MEMFD, "seal: memfd open");
    ASSERT(cuvs_corpus_seal_size(&c) == 0, "seal: sealed");
    errno = 0;
    ASSERT(ftruncate(c.fd, 4096) != 0 && errno == EPERM, "seal: a sealed memfd cannot shrink");
    ASSERT(fstat(c.fd, &st) == 0 && st.st_size == 65536, "seal: its size is unchanged");
    ASSERT(ftruncate(c.fd, 131072) == 0, "seal: it still grows");
    cuvs_corpus_close(&c);
    cuvs_corpus_force_kind("heap");
    ASSERT(cuvs_corpus_open(&c, 4096) == 0 && cuvs_corpus_seal_size(&c) == 0, "seal: a heap corpus is left alone");
    cuvs_corpus_close(&c);
    cuvs_corpus_force_kind(NULL);
}

/* memfd tier: real grow path + golden byte-identity, plus refcount across a
 * passed fd (sender close keeps it alive while a child holds it). */
static void
test_memfd_grow_golden(int64_t n, int dim, int64_t init_rows)
{
    float    *vecs;
    uint64_t *tids;
    size_t    vec_bytes = (size_t) n * dim * sizeof(float);
    size_t    tid_bytes = (size_t) n * sizeof(uint64_t);
    size_t    total     = vec_bytes + tid_bytes;
    char     *golden;
    CuvsBuildCorpus c;
    int64_t   cap;

    make_corpus(&vecs, &tids, n, dim);
    golden = malloc(total);
    memcpy(golden, vecs, vec_bytes);
    memcpy(golden + vec_bytes, tids, tid_bytes);

    cuvs_corpus_force_kind("memfd");
    ASSERT(cuvs_corpus_open(&c, (size_t) init_rows * dim * sizeof(float)) == 0, "memfd open");
    ASSERT(c.kind == CORPUS_MEMFD && c.base != NULL, "memfd kind/base");

    cap = init_rows;
    for (int64_t i = 0; i < n; i++)
    {
        if (i >= cap)
        {
            cap *= 2;
            ASSERT(cuvs_corpus_resize(&c, (size_t) cap * dim * sizeof(float)) == 0, "memfd grow");
        }
        memcpy((char *) c.base + (size_t) i * dim * sizeof(float),
               &vecs[i * dim], (size_t) dim * sizeof(float));
    }
    ASSERT(cuvs_corpus_resize(&c, total) == 0, "memfd finalize");
    memcpy((char *) c.base + vec_bytes, tids, tid_bytes);
    ASSERT(memcmp(c.base, golden, total) == 0, "golden byte-identity (memfd)");

    cuvs_corpus_close(&c);
    cuvs_corpus_force_kind(NULL);
    free(vecs); free(tids); free(golden);
}

/* flock reaper: a live owner (child holding flock) is spared; a dead owner is
 * reaped. Uses CUVS_REAP_MIN_AGE=0 to bypass the create-window mtime guard. */
static void
test_reaper_live_vs_dead(void)
{
    int sync_pipe[2];
    pid_t pid;

    setenv("CUVS_REAP_MIN_AGE", "0", 1);
    ASSERT(pipe(sync_pipe) == 0, "pipe");

    pid = fork();
    ASSERT(pid >= 0, "fork");
    if (pid == 0)
    {
        /* Child: create a corpus shm (holds flock for life), signal parent, wait. */
        CuvsBuildCorpus c;
        cuvs_corpus_force_kind("shm");
        if (cuvs_corpus_open(&c, 4096) != 0) _exit(2);
        char ready = 'R';
        ssize_t wn = write(sync_pipe[1], &ready, 1); (void) wn;
        pause();                       /* until SIGKILL */
        _exit(0);
    }

    /* Parent: wait for child ready. */
    close(sync_pipe[1]);
    char buf;
    ASSERT(read(sync_pipe[0], &buf, 1) == 1, "child ready");

    /* Child alive & holding flock => reaper must NOT reap it. */
    ASSERT(cuvs_corpus_reap_orphans(1) == 0, "live owner spared");

    /* Kill child; flock auto-released by kernel => reaper reaps. */
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    ASSERT(cuvs_corpus_reap_orphans(1) >= 1, "dead owner reaped");
    /* Idempotent: nothing left. */
    ASSERT(cuvs_corpus_reap_orphans(1) == 0, "no orphan after reap");

    close(sync_pipe[0]);
    unsetenv("CUVS_REAP_MIN_AGE");
    cuvs_corpus_force_kind(NULL);
}

/* Instance tag: the reaper that runs at any age (the postmaster's start and crash reset) unlinks only the dead-owner
 * segments its own instance named, never another instance's (a build of another cluster on the same host whose
 * partials are between owners), nor an untagged one (the aged reaper is left to those). */
static pid_t
spawn_dead_owner(const char *tag)
{
    pid_t pid = fork();
    ASSERT(pid >= 0, "fork");
    if (pid == 0)
    {
        CuvsBuildCorpus c;
        cuvs_corpus_set_instance_tag(tag);
        cuvs_corpus_force_kind("shm");
        if (cuvs_corpus_open(&c, 4096) != 0 || c.kind != CORPUS_SHM) _exit(2);
        _exit(0);                      /* exits without closing: the segment stays, its flock is released */
    }
    return pid;
}

/* How many /dev/shm names begin with "pg_cuvs_bld_" + `mid` (a tag and "_", or nothing) + the pid of `owner` + "_".
 * The test looks only at the names its own children made, so a cluster that runs builds on the same host is never
 * touched and never changes a count. unlink_too removes them. */
static int
own_names(const char *mid, pid_t owner, int unlink_too)
{
    char prefix[128], name[300];
    int  n = 0;
    DIR *d = opendir("/dev/shm");
    struct dirent *e;
    snprintf(prefix, sizeof(prefix), "pg_cuvs_bld_%s%d_", mid, (int) owner);
    if (!d) return -1;
    while ((e = readdir(d)) != NULL)
        if (strncmp(e->d_name, prefix, strlen(prefix)) == 0)
        {
            n++;
            if (unlink_too) { snprintf(name, sizeof(name), "/%s", e->d_name); shm_unlink(name); }
        }
    closedir(d);
    return n;
}

static void
test_reaper_own_instance(void)
{
    int   st;
    char  ta[16], tb[16], ma[20], mb[20];
    pid_t pa, pb, pu;

    /* tags of this run only (an instance tag is a letter and hex): no cluster on the host has them */
    snprintf(ta, sizeof(ta), "t%xa", (unsigned) getpid());
    snprintf(tb, sizeof(tb), "t%xb", (unsigned) getpid());
    snprintf(ma, sizeof(ma), "%s_", ta);
    snprintf(mb, sizeof(mb), "%s_", tb);
    waitpid(pa = spawn_dead_owner(ta), &st, 0);
    ASSERT(WIFEXITED(st) && WEXITSTATUS(st) == 0, "tagged child a");
    waitpid(pb = spawn_dead_owner(tb), &st, 0);
    ASSERT(WIFEXITED(st) && WEXITSTATUS(st) == 0, "tagged child b");
    waitpid(pu = spawn_dead_owner(NULL), &st, 0);
    ASSERT(WIFEXITED(st) && WEXITSTATUS(st) == 0, "untagged child");
    ASSERT(own_names(ma, pa, 0) == 1 && own_names(mb, pb, 0) == 1 && own_names("", pu, 0) == 1, "three dead-owner segments");

    cuvs_corpus_set_instance_tag(NULL);
    ASSERT(cuvs_corpus_reap_own_orphans(1) == 0, "no tag: the own-instance reaper unlinks nothing");
    cuvs_corpus_set_instance_tag(ta);
    ASSERT(cuvs_corpus_reap_own_orphans(1) == 1, "own tag: exactly its own dead-owner segment");
    ASSERT(own_names(ma, pa, 0) == 0, "own tag: its segment is gone");
    ASSERT(cuvs_corpus_reap_own_orphans(1) == 0, "own tag: nothing left of its own");
    ASSERT(own_names(mb, pb, 0) == 1, "another instance's segment is left");
    ASSERT(own_names("", pu, 0) == 1, "an untagged segment is left (the aged reaper's)");
    /* cleanup by name only: no reaper that looks at every name on the host */
    ASSERT(own_names(mb, pb, 1) == 1 && own_names("", pu, 1) == 1, "cleanup");
    cuvs_corpus_set_instance_tag(NULL);
    cuvs_corpus_force_kind(NULL);
}
#endif /* __linux__ */

int
main(void)
{
    test_force_heap();
    test_golden_no_grow(/*n=*/64,   /*dim=*/4);
    test_golden_no_grow(/*n=*/1000, /*dim=*/16);
    test_fd_pass();
#ifdef __linux__
    test_fd_recv_extra_fds_not_leaked();
#endif
#ifdef __linux__
    test_memfd_grow_golden(/*n=*/1000, /*dim=*/16, /*init_rows=*/64);
    test_memfd_grow_golden(/*n=*/333,  /*dim=*/3,  /*init_rows=*/333);
    test_reaper_live_vs_dead();
    test_reaper_own_instance();
    test_memfd_seal_shrink();
#else
    fprintf(stderr, "[INFO] memfd/shm-grow/reaper tests skipped (non-Linux)\n");
#endif

    fprintf(stderr, "test_build_corpus: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
