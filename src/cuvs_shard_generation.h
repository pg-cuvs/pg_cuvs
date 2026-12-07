#ifndef CUVS_SHARD_GENERATION_H
#define CUVS_SHARD_GENERATION_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* Per-index immutable shard generations (WBS 1.3.19).
 * The PG physical identity (index relfilenode) selects a child directory
 * <root>/<db>_<idx>.generations/g<rfn>; there is no mutable daemon-wide
 * "current" pointer. Every full path must fit the legacy 512-byte path
 * buffers with room for the longest sidecar suffix. */

static inline bool
shard_gen_parent_path(const char *root, uint32_t db, uint32_t idx,
                      char parent[512])
{
    int n = snprintf(parent, 512, "%s/%u_%u.generations", root, db, idx);
    return n > 0 && n < 440;
}

static inline bool
shard_gen_paths(const char *root, uint32_t db, uint32_t idx, uint32_t rfn,
                char parent[512], char gen[512])
{
    int n;

    if (!rfn || !shard_gen_parent_path(root, db, idx, parent))
        return false;
    n = snprintf(gen, 512, "%s/g%u", parent, rfn);
    return n > 0 && n < 460;
}

#endif /* CUVS_SHARD_GENERATION_H */
