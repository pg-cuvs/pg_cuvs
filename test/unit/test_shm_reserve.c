/*
 * Shared memory segments: cuvs_shm_reserve and cuvs_shm_check_size.
 *
 * 1. check_size (anywhere): a segment shorter than the length a request names is refused before it is mapped.
 * 2. reserve (needs a small /dev/shm, as `docker run --shm-size 32m` gives; elsewhere this part reports that it cannot
 *    run and the target fails, so it is not part of test-unit): a segment larger than the free space of /dev/shm is
 *    refused with ENOSPC and a message naming both sizes. The control first writes a segment of that size the old way
 *    (ftruncate, then writes through the mapping) in a child, which must end with SIGBUS: without that the environment
 *    does not show the fault and the test proves nothing.
 * Usage: test_shm_reserve [check|reserve]   (default: both)
 */
#define _GNU_SOURCE   /* memfd_create */
#include "cuvs_util.h"
#include "cuvs_build_corpus.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_fail;
#define CHECK(label, cond) do { if (cond) printf("ok   %s\n", label); else { printf("FAIL %s\n", label); g_fail++; } } while (0)

static int
seg(const char *name)
{
    shm_unlink(name);
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    shm_unlink(name);          /* the fd keeps it */
    return fd;
}

static int g_checks;
static int
stop_after_one(void)
{
    g_checks++;
    return 1;
}

static void
check_size_part(void)
{
    char msg[200];
    int fd = seg("/pgcuvs_test_check");
    CHECK("check: a segment opens", fd >= 0);
    if (fd < 0) return;
    CHECK("check: 4096 bytes reserved", cuvs_shm_reserve(fd, 0, 4096, msg, sizeof(msg)) == 0);
    CHECK("check: as long as named", cuvs_shm_check_size(fd, 4096, msg, sizeof(msg)) == 0);
    CHECK("check: shorter than named is EINVAL", cuvs_shm_check_size(fd, 8192, msg, sizeof(msg)) == EINVAL);
    CHECK("check: the message gives both lengths", strstr(msg, "4096") && strstr(msg, "8192"));
    /* a growing segment is shrunk to its final length at the end (the build corpus): reserve must shrink too */
    CHECK("check: grown to 65536", cuvs_shm_reserve(fd, 4096, 65536, NULL, 0) == 0 && lseek(fd, 0, SEEK_END) == 65536);
    CHECK("check: shrunk to 12288", cuvs_shm_reserve(fd, 65536, 12288, NULL, 0) == 0 && lseek(fd, 0, SEEK_END) == 12288);
    CHECK("check: as long as named after the shrink", cuvs_shm_check_size(fd, 12288, NULL, 0) == 0);
    close(fd);

    /* The pages are allocated, not only the size set: with the body of cuvs_shm_reserve reverted to ftruncate, a fresh
     * 1 MiB segment holds no block and this fails (runs anywhere /dev/shm is tmpfs, as in CI). */
    struct stat st;
    fd = seg("/pgcuvs_test_blocks");
    CHECK("blocks: 1 MiB reserved", fd >= 0 && cuvs_shm_reserve(fd, 0, (size_t) 1 << 20, NULL, 0) == 0);
    CHECK("blocks: and allocated (st_blocks)", fd >= 0 && fstat(fd, &st) == 0 && (size_t) st.st_blocks * 512 >= ((size_t) 1 << 20));
    if (fd >= 0) close(fd);

    /* A large reservation goes in steps of CUVS_SHM_RESERVE_STEP with signals let through between them, and stops at the
     * first step after the interrupt check says a cancel is pending: ECANCELED, a message saying so, and no more than
     * one step allocated. memfd, so the 192 MiB do not depend on the size of /dev/shm (Linux only). */
#ifdef __linux__
    {
        int mfd = memfd_create("pgcuvs_test_steps", 0);
        size_t want = (size_t) 192 << 20;
        g_checks = 0;
        cuvs_shm_set_reserve_interrupt(stop_after_one);
        int rc = mfd >= 0 ? cuvs_shm_reserve(mfd, 0, want, msg, sizeof(msg)) : -1;
        CHECK("steps: a pending cancel stops a large reservation with ECANCELED", rc == ECANCELED);
        CHECK("steps: the message says it was interrupted", strstr(msg, "interrupted") != NULL);
        CHECK("steps: the check ran once, after the first step", g_checks == 1);
        CHECK("steps: one step allocated, not the whole",
              mfd >= 0 && fstat(mfd, &st) == 0 && (size_t) st.st_blocks * 512 >= CUVS_SHM_RESERVE_STEP
              && (size_t) st.st_blocks * 512 < want);
        cuvs_shm_set_reserve_interrupt(NULL);
        CHECK("steps: without a pending cancel the whole is reserved",
              mfd >= 0 && cuvs_shm_reserve(mfd, 0, want, NULL, 0) == 0 && fstat(mfd, &st) == 0
              && (size_t) st.st_blocks * 512 >= want);
        if (mfd >= 0) close(mfd);
    }
#endif

    /* A named build corpus holds what is written, not its capacity: 64 MiB of capacity, 1 MiB written. */
    CuvsBuildCorpus c;
    cuvs_corpus_force_kind("shm");
    int oc = cuvs_corpus_open(&c, (size_t) 64 << 20);
    cuvs_corpus_force_kind(NULL);
    CHECK("corpus: a named /dev/shm corpus opens", oc == 0 && c.kind == CORPUS_SHM);
    if (oc == 0 && c.kind == CORPUS_SHM)
    {
        CHECK("corpus: 1 MiB ensured", cuvs_corpus_ensure(&c, (size_t) 1 << 20, msg, sizeof(msg)) == 0);
        memset(c.base, 3, (size_t) 1 << 20);
        CHECK("corpus: one step reserved, not the capacity", c.reserved == CUVS_CORPUS_RESERVE_STEP
              && fstat(c.fd, &st) == 0 && (size_t) st.st_blocks * 512 < ((size_t) 32 << 20));
        CHECK("corpus: grown to 128 MiB of capacity", cuvs_corpus_resize(&c, (size_t) 128 << 20) == 0);
        CHECK("corpus: still one step reserved", c.reserved == CUVS_CORPUS_RESERVE_STEP
              && fstat(c.fd, &st) == 0 && (size_t) st.st_blocks * 512 < ((size_t) 32 << 20));
        cuvs_corpus_close(&c);
    }
}

static void
reserve_part(void)
{
    struct statvfs vs;
    char msg[300];
    if (statvfs("/dev/shm", &vs) != 0) { printf("FAIL reserve: statvfs /dev/shm (%s)\n", strerror(errno)); g_fail++; return; }
    size_t total = (size_t) vs.f_blocks * vs.f_frsize, free_b = (size_t) vs.f_bavail * vs.f_frsize;
    if (total > ((size_t) 256 << 20))
    {
        printf("FAIL reserve: /dev/shm is %zu MiB; run this part where it is at most 256 MiB (docker --shm-size)\n", total >> 20);
        g_fail++;
        return;
    }
    size_t bytes = free_b + ((size_t) 8 << 20);

    /* control: the old way faults */
    pid_t pid = fork();
    if (pid == 0)
    {
        int fd = seg("/pgcuvs_test_sparse");
        if (fd < 0 || ftruncate(fd, (off_t) bytes) != 0) _exit(3);
        char *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) _exit(4);
        memset(p, 1, bytes);
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK("control: writing a sparse segment larger than /dev/shm ends the writer with SIGBUS",
          WIFSIGNALED(st) && WTERMSIG(st) == SIGBUS);

    int fd = seg("/pgcuvs_test_reserve");
    CHECK("reserve: a segment opens", fd >= 0);
    if (fd < 0) return;
    size_t free_before = free_b;
    int rc = cuvs_shm_reserve(fd, 0, bytes, msg, sizeof(msg));
    CHECK("reserve: larger than /dev/shm is ENOSPC, not a signal", rc == ENOSPC);
    printf("info reserve message: %s\n", msg);
    CHECK("reserve: the message names the free space of /dev/shm", strstr(msg, "MiB free") != NULL);
    close(fd);
    statvfs("/dev/shm", &vs);
    CHECK("reserve: /dev/shm has its free space back after the failure",
          (size_t) vs.f_bavail * vs.f_frsize + ((size_t) 1 << 20) >= free_before);

    fd = seg("/pgcuvs_test_reserve_ok");
    CHECK("reserve: half the free space is reserved", fd >= 0 && cuvs_shm_reserve(fd, 0, free_b / 2, NULL, 0) == 0);
    if (fd >= 0)
    {
        char *p = mmap(NULL, free_b / 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        CHECK("reserve: and written in full", p != MAP_FAILED && (memset(p, 2, free_b / 2), p[free_b / 2 - 1] == 2));
        if (p != MAP_FAILED) munmap(p, free_b / 2);
        close(fd);
    }
}

int
main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "both";
    if (strcmp(what, "reserve") != 0) check_size_part();
    if (strcmp(what, "check") != 0) reserve_part();
    printf("%s (%d failures)\n", g_fail ? "FAIL" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
