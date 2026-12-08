/*
 * cuvs_replay_digest.c — OpenSSL SHA-256 + optional .tids CRC-32 digest helper
 * for WBS 1.3.20 legacy REINDEX replay verification.
 *
 * Kept separate from src/cuvs_util.c so dependency-free unit/mutation harnesses
 * linking cuvs_util.c directly do not require -lcrypto.
 */
#define _POSIX_C_SOURCE 200809L
#include "cuvs_util.h"

#include <errno.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

bool
cuvs_replay_digest_fd(int fd, const CuvsReplayStamp *bound, unsigned char hash[32],
                     uint32_t *tids_crc)
{
    CuvsReplayStamp before, after;
    const size_t chunk = 128 * 1024;
    unsigned int digest_size;
    uint32_t crc = cuvs_crc32_stream_begin();
    uint64_t offset = 0;

    if (fd < 0 || cuvs_test_replay_fd_stamp(fd, &before) != 0 ||
        !cuvs_test_replay_published_matches(&before, bound) ||
        (tids_crc && before.size < sizeof(CuvsTidsHeader)))
        return false;

    unsigned char *buffer = malloc(chunk);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    bool ok = buffer && ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1;
    while (ok && offset < before.size)
    {
        size_t want = before.size - offset > chunk ? chunk : before.size - offset;
        ssize_t n = pread(fd, buffer, want, (off_t)offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
        {
            ok = false;
            break;
        }
        ok = EVP_DigestUpdate(ctx, buffer, n) == 1;
        if (tids_crc && offset + n > sizeof(CuvsTidsHeader))
        {
            size_t skip = offset < sizeof(CuvsTidsHeader) ? sizeof(CuvsTidsHeader) - offset : 0;
            crc = cuvs_crc32_stream_update(crc, buffer + skip, n - skip);
        }
        offset += n;
    }
    ok = ok && EVP_DigestFinal_ex(ctx, hash, &digest_size) == 1 && digest_size == 32 &&
        cuvs_test_replay_fd_stamp(fd, &after) == 0 && memcmp(&before, &after, sizeof(before)) == 0;
    EVP_MD_CTX_free(ctx);
    free(buffer);
    if (ok && tids_crc)
        *tids_crc = cuvs_crc32_stream_end(crc);
    return ok;
}
