/* cuvs_shm_reserve on a file system without fallocate (posix_fallocate wrapped to answer EOPNOTSUPP, as a libc that does
 * not emulate it would): the reservation fails and leaves the segment unsized, instead of sizing it sparsely, which would
 * bring back the SIGBUS on the first write the space cannot hold. Linked with -Wl,--wrap=posix_fallocate. */
#define _GNU_SOURCE   /* memfd_create */
#include "cuvs_util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int __wrap_posix_fallocate(int fd, off_t offset, off_t len);
int
__wrap_posix_fallocate(int fd, off_t offset, off_t len)
{
    (void) fd; (void) offset; (void) len;
    return EOPNOTSUPP;
}

static int failures;
#define CHECK(what, c) do { if (c) printf("ok   %s\n", what); else { printf("FAIL %s\n", what); failures++; } } while (0)

int
main(void)
{
    char msg[128];
    struct stat st;
    int fd = memfd_create("pgcuvs_nofallocate_test", 0);
    int rc;
    if (fd < 0)
    {
        perror("memfd_create");
        return 2;
    }
    rc = cuvs_shm_reserve(fd, 0, 65536, msg, sizeof(msg));
    CHECK("small: the reservation fails with EOPNOTSUPP", rc == EOPNOTSUPP);
    CHECK("small: the segment is not sized", fstat(fd, &st) == 0 && st.st_size == 0);
    CHECK("small: the message names the error", strstr(msg, "MiB") != NULL);
    rc = cuvs_shm_reserve(fd, 0, (size_t) 256 << 20, msg, sizeof(msg));   /* the stepped path */
    CHECK("large: the reservation fails with EOPNOTSUPP", rc == EOPNOTSUPP);
    CHECK("large: the segment is not sized", fstat(fd, &st) == 0 && st.st_size == 0);
    close(fd);
    printf("%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
