/* Unit tests for WBS 1.3.19 shard generation descriptor, mixed-version
 * fail-closed decoding, and conservative GC lifetime rules. */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cuvs_shard_generation.h"
#include "cuvs_util.h"

static void
put_u32_le(unsigned char *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (unsigned char) (v >> (8 * i));
}

static void
touch_file(const char *path)
{
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite("x", 1, 1, f) == 1);
    assert(fclose(f) == 0);
}

static int
dir_exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void
test_manifest_roundtrip_and_mutations(void)
{
    CuvsGenManifest in = {
        .mv = 1,
        .g = 16875,
        .dl = 0x123456789abcdef0ULL,
        .kind = CUVS_KIND_SHARD,
        .shard_count = 2,
        .n_vecs = 511,
        .tids_crc = 0xaabbccddU,
        .cagra_ident = 0x11223344U,
        .flags = 0,
    };
    unsigned char buf[CUVS_MANIFEST_BYTES];
    CuvsGenManifest out = {0};

    assert(cuvs_manifest_encode(&in, buf) == 0);
    assert(cuvs_manifest_decode(buf, sizeof(buf), &out) == 0);
    assert(out.mv == in.mv && out.g == in.g && out.dl == in.dl);
    assert(out.kind == in.kind && out.shard_count == in.shard_count);
    assert(out.n_vecs == in.n_vecs && out.tids_crc == in.tids_crc);
    assert(out.cagra_ident == in.cagra_ident && out.flags == in.flags);

    /* Length mismatch */
    assert(cuvs_manifest_decode(buf, sizeof(buf) - 1, &out) == CUVS_MANIFEST_E_LEN);

    /* Bad magic */
    unsigned char bad[CUVS_MANIFEST_BYTES];
    memcpy(bad, buf, sizeof(bad));
    bad[0] ^= 1;
    assert(cuvs_manifest_decode(bad, sizeof(bad), &out) == CUVS_MANIFEST_E_MAGIC);

    /* Future format version (mixed-version fail closed even with valid CRC) */
    memcpy(bad, buf, sizeof(bad));
    put_u32_le(bad + 4, CUVS_MANIFEST_FMT + 1);
    put_u32_le(bad + 72, cuvs_crc32(bad, 72));
    assert(cuvs_manifest_decode(bad, sizeof(bad), &out) == CUVS_MANIFEST_E_FMT);

    /* Non-zero reserved pad bytes (mixed-version fail closed even with valid CRC) */
    memcpy(bad, buf, sizeof(bad));
    bad[12] = 1;
    put_u32_le(bad + 72, cuvs_crc32(bad, 72));
    assert(cuvs_manifest_decode(bad, sizeof(bad), &out) == CUVS_MANIFEST_E_SIZE);

    memcpy(bad, buf, sizeof(bad));
    bad[68] = 1;
    put_u32_le(bad + 72, cuvs_crc32(bad, 72));
    assert(cuvs_manifest_decode(bad, sizeof(bad), &out) == CUVS_MANIFEST_E_SIZE);

    /* Bad CRC */
    memcpy(bad, buf, sizeof(bad));
    bad[72] ^= 0xff;
    assert(cuvs_manifest_decode(bad, sizeof(bad), &out) == CUVS_MANIFEST_E_CRC);

    /* Invalid shard_count for CUVS_KIND_SHARD */
    memcpy(bad, buf, sizeof(bad));
    put_u32_le(bad + 44, 1);
    put_u32_le(bad + 72, cuvs_crc32(bad, 72));
    assert(cuvs_manifest_decode(bad, sizeof(bad), &out) == CUVS_MANIFEST_E_FIELDS);

    /* Unknown flags */
    memcpy(bad, buf, sizeof(bad));
    put_u32_le(bad + 64, 0x80000000U);
    put_u32_le(bad + 72, cuvs_crc32(bad, 72));
    assert(cuvs_manifest_decode(bad, sizeof(bad), &out) == CUVS_MANIFEST_E_FIELDS);

    printf("PASS test_manifest_roundtrip_and_mutations\n");
}

static void
test_record_and_gc_lifetime(void)
{
    char tmpl[] = "/tmp/test-shard-gen-XXXXXX";
    char *root = mkdtemp(tmpl);
    assert(root != NULL);

    char parent[512], g1[512], g2[512], g3[512], g4[512], fpath[600];
    assert(shard_gen_paths(root, 5, 16854, 100, parent, g1));
    assert(shard_gen_paths(root, 5, 16854, 200, parent, g2));
    assert(shard_gen_paths(root, 5, 16854, 300, parent, g3));
    assert(shard_gen_paths(root, 5, 16854, 400, parent, g4));
    assert(mkdir(parent, 0755) == 0);
    assert(mkdir(g1, 0755) == 0);
    assert(mkdir(g2, 0755) == 0);
    assert(mkdir(g3, 0755) == 0);
    assert(mkdir(g4, 0755) == 0);

    CuvsGenManifest m = {
        .mv = 1, .g = 200, .dl = 42, .kind = CUVS_KIND_SHARD,
        .shard_count = 2, .n_vecs = 511, .tids_crc = 7, .cagra_ident = 9
    };
    assert(shard_generation_record(g2, 5, 16854, 200, &m, 1) == 0);
    /* Second create must fail (O_EXCL / wbx immutability) */
    assert(shard_generation_record(g2, 5, 16854, 200, &m, 1) != 0);

    CuvsGenManifest got = {0};
    assert(shard_generation_record(g2, 5, 16854, 200, &got, 0) == 0);
    assert(got.g == 200 && got.n_vecs == 511);
    /* Wrong rfn fails closed */
    assert(shard_generation_record(g2, 5, 16854, 201, &got, 0) != 0);

    /* Populate obsolete g1 and quarantined incomplete g4 */
    snprintf(fpath, sizeof(fpath), "%s/5_16854.tids", g1);
    touch_file(fpath);
    snprintf(fpath, sizeof(fpath), "%s/5_16854.shard0.cagra.tmp", g4);
    touch_file(fpath);

    /* GC refuses if keep_rfn == 0, inflight > 0, or pinned != 0 */
    int pruned = 99;
    assert(cuvs_gc_shard_generations_at(root, 5, 16854, 0, 200, 0, 0, &pruned) != 0 && pruned == 0);
    assert(cuvs_gc_shard_generations_at(root, 5, 16854, 300, 200, 1, 0, &pruned) != 0 && pruned == 0);
    assert(cuvs_gc_shard_generations_at(root, 5, 16854, 300, 200, 0, 1, &pruned) != 0 && pruned == 0);
    assert(dir_exists(g1) && dir_exists(g2) && dir_exists(g3) && dir_exists(g4));

    /* Safe GC: keep_rfn=300 (committed) and resident_rfn=200 (still resident)
     * -> must preserve g2 & g3, prune obsolete g1 and quarantined g4 */
    assert(cuvs_gc_shard_generations_at(root, 5, 16854, 300, 200, 0, 0, &pruned) == 0);
    assert(pruned == 2);
    assert(!dir_exists(g1) && dir_exists(g2) && dir_exists(g3) && !dir_exists(g4));

    /* Once resident moves to 300, g2 can also be pruned */
    assert(cuvs_gc_shard_generations_at(root, 5, 16854, 300, 300, 0, 0, &pruned) == 0);
    assert(pruned == 1);
    assert(!dir_exists(g2) && dir_exists(g3));

    /* Cleanup */
    assert(cuvs_gc_shard_generations_at(root, 5, 16854, 999, 0, 0, 0, &pruned) == 0);
    assert(pruned == 1 && !dir_exists(g3));
    assert(rmdir(parent) == 0);
    assert(rmdir(root) == 0);

    printf("PASS test_record_and_gc_lifetime\n");
}

int
main(void)
{
    test_manifest_roundtrip_and_mutations();
    test_record_and_gc_lifetime();
    return 0;
}
