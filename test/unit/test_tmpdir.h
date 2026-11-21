#ifndef TEST_TMPDIR_H
#define TEST_TMPDIR_H

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

/*
 * The name of a temporary file or directory template (ending in XXXXXX) under $TMPDIR, else /tmp.
 *
 * Use it for a file the test needs on a regular disk with execute permission: cuvs_hnsw_regular_disk
 * refuses tmpfs and ramfs, and on a host whose /tmp is a noexec tmpfs the test points TMPDIR at a disk
 * directory (the Python tests that build and run a binary already follow TMPDIR through tempfile).
 */
static inline void
test_tmp_path(char *buf, size_t size, const char *name)
{
    const char *dir = getenv("TMPDIR");

    snprintf(buf, size, "%s/%s", (dir != NULL && dir[0] != '\0') ? dir : "/tmp", name);
}

#endif
