/* shm_map_read and shm_map_read_passed through the actual daemon source (Linux, CPU shim): a request segment is mapped
 * only right after the owner check of the same fd, once, and never longer than the file; a passed fd is checked by its
 * own fstat. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main

#include <sys/mman.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static int
segment(size_t bytes)
{
    int fd = memfd_create("pgcuvs_map_read_test", 0);
    if (fd < 0 || ftruncate(fd, (off_t) bytes) != 0)
    {
        perror("memfd");
        exit(2);
    }
    return fd;
}

int
main(void)
{
    uid_t me = getuid();
    int a = segment(4096), b = segment(64);
    void *m;

    /* no owner check on this fd: refused */
    errno = 0;
    CHECK(shm_map_read(a, 64) == MAP_FAILED && errno == EINVAL);

    /* checked, within the file: mapped; the check is used once */
    CHECK(shm_check_peer_owner(a, me));
    m = shm_map_read(a, 4096);
    CHECK(m != MAP_FAILED);
    if (m != MAP_FAILED)
        munmap(m, 4096);
    errno = 0;
    CHECK(shm_map_read(a, 64) == MAP_FAILED && errno == EINVAL);

    /* the check of another fd does not stand for this one (its size would be judged by the other file) */
    CHECK(shm_check_peer_owner(a, me));
    errno = 0;
    CHECK(shm_map_read(b, 4096) == MAP_FAILED && errno == EINVAL);

    /* checked, longer than the file: refused (a read past its end would be a SIGBUS) */
    CHECK(shm_check_peer_owner(b, me));
    errno = 0;
    CHECK(shm_map_read(b, 4096) == MAP_FAILED && errno == EINVAL);

    /* a negative fd */
    errno = 0;
    CHECK(shm_map_read(-1, 1) == MAP_FAILED && errno == EINVAL);

    /* a passed fd: its own fstat, short refused, within mapped */
    errno = 0;
    CHECK(shm_map_read_passed(b, 4096) == MAP_FAILED && errno == EINVAL);
    m = shm_map_read_passed(a, 4096);
    CHECK(m != MAP_FAILED);
    if (m != MAP_FAILED)
        munmap(m, 4096);

    /* shm_copy_read: the same checks, and a segment shrunk after the check is refused, not read past its end */
    {
        int c = segment(8192);
        unsigned char *p;
        CHECK(shm_check_peer_owner(c, me));
        p = shm_copy_read(c, 8192);
        CHECK(p != MAP_FAILED);
        if (p != MAP_FAILED)
        {
            CHECK(p[8191] == 0);
            munmap(p, 8192);
        }
        CHECK(shm_check_peer_owner(c, me));           /* the size is checked here (8192) */
        CHECK(ftruncate(c, 64) == 0);                 /* and the segment shrinks before it is read */
        p = shm_copy_read(c, 8192);
        CHECK(p == MAP_FAILED || p[8191] == 0);       /* a mapping of the shrunk file would end this process with SIGBUS */
        CHECK(p == MAP_FAILED);
        if (p != MAP_FAILED)
            munmap(p, 8192);
        errno = 0;
        CHECK(shm_copy_read(c, 8192) == MAP_FAILED && errno == EINVAL);   /* no owner check: refused */
        close(c);
    }

    /* Pool saturation must not reuse a live query or drop the shrink check. */
    {
        SearchQuerySlot *slots[sizeof(g_query_slots) / sizeof(g_query_slots[0])];
        for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); ++i)
        {
            slots[i] = borrow_query_slot(3072);
            CHECK(slots[i] != NULL);
            for (size_t j = 0; j < i; ++j)
                CHECK(slots[j] != slots[i]);
        }
        CHECK(borrow_query_slot(3072) == NULL);
        float fallback[768];
        CHECK(shm_check_peer_owner(a, me));
        CHECK(shm_copy_read_into(a, sizeof(fallback), fallback) == fallback);
        release_query_copy(NULL, fallback, sizeof(fallback));
        CHECK(shm_check_peer_owner(a, me));
        CHECK(ftruncate(a, 4) == 0);
        CHECK(shm_copy_read_into(a, 3072, slots[0]->data) == MAP_FAILED);
        release_query_copy(slots[0], MAP_FAILED, 3072);
        CHECK(borrow_query_slot(3072) == slots[0]);
        for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); ++i)
            release_query_copy(slots[i], slots[i]->data, 3072);
    }
    close(a);
    close(b);
    if (failures)
        fprintf(stderr, "test_shm_map_read: %d failure(s)\n", failures);
    else
        printf("test_shm_map_read: PASS\n");
    return failures ? 1 : 0;
}
