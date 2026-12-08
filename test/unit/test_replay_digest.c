/*
 * test_replay_digest.c — Verify cuvs_replay_digest_fd produces exact SHA-256
 * digests and .tids body CRC-32 values after extraction to cuvs_replay_digest.c.
 */
#define _POSIX_C_SOURCE 200809L
#include "cuvs_util.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int
make_temp_with_bytes(const void *data, size_t len)
{
    char tmpl[] = "/tmp/cuvs-replay-digest-XXXXXX";
    int fd = mkstemp(tmpl);
    assert(fd >= 0);
    assert(unlink(tmpl) == 0);
    if (len > 0)
    {
        ssize_t w = write(fd, data, len);
        assert(w == (ssize_t) len);
    }
    return fd;
}

int
main(void)
{
    /* 1. Empty file -> SHA-256("") = e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855 */
    {
        const unsigned char want[32] = {
            0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14,
            0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
            0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c,
            0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55,
        };
        int fd = make_temp_with_bytes("", 0);
        CuvsReplayStamp stamp;
        unsigned char got[32] = {0};
        assert(cuvs_test_replay_fd_stamp(fd, &stamp) == 0);
        assert(cuvs_replay_digest_fd(fd, &stamp, got, NULL));
        assert(memcmp(got, want, 32) == 0);
        close(fd);
    }

    /* 2. "abc" -> SHA-256("abc") = ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad */
    {
        const unsigned char want[32] = {
            0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
            0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
            0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
            0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
        };
        int fd = make_temp_with_bytes("abc", 3);
        CuvsReplayStamp stamp;
        unsigned char got[32] = {0};
        assert(cuvs_test_replay_fd_stamp(fd, &stamp) == 0);
        assert(cuvs_replay_digest_fd(fd, &stamp, got, NULL));
        assert(memcmp(got, want, 32) == 0);

        /* Mismatched bound stamp must be rejected. */
        CuvsReplayStamp bad = stamp;
        bad.size += 1;
        assert(!cuvs_replay_digest_fd(fd, &bad, got, NULL));
        close(fd);
    }

    /* 3. .tids header + body -> body CRC-32 matches cuvs_crc32(body) and deterministic SHA-256 */
    {
        unsigned char buf[sizeof(CuvsTidsHeader) + 32];
        memset(buf, 0x5a, sizeof(CuvsTidsHeader));
        for (size_t i = 0; i < 32; i++)
            buf[sizeof(CuvsTidsHeader) + i] = (unsigned char) (i * 7 + 3);

        int fd = make_temp_with_bytes(buf, sizeof(buf));
        CuvsReplayStamp stamp;
        unsigned char h1[32] = {0}, h2[32] = {0};
        uint32_t crc1 = 0, crc2 = 0;
        assert(cuvs_test_replay_fd_stamp(fd, &stamp) == 0);
        assert(cuvs_replay_digest_fd(fd, &stamp, h1, &crc1));
        assert(cuvs_replay_digest_fd(fd, &stamp, h2, &crc2));
        assert(memcmp(h1, h2, 32) == 0);
        assert(crc1 == crc2);
        assert(crc1 == cuvs_crc32(buf + sizeof(CuvsTidsHeader), 32));
        close(fd);
    }

    printf("PASS test_replay_digest\n");
    return 0;
}
