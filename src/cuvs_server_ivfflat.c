/*
 * cuvs_server_ivfflat.c — Daemon handler for CUVS_OP_TRAIN_IVF_FLAT (D-07a).
 *
 * Trains IVF-Flat centroids and per-row list assignments via cuvs_ivfflat_train()
 * and returns [float centers[n_lists * dim]][uint32_t labels[n_vecs]] over an
 * unlinked /dev/shm file descriptor (SCM_RIGHTS).
 */
#include "cuvs_ipc.h"
#include "cuvs_wrapper.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static void
send_train_error(int client_fd, uint32_t status, const char *msg)
{
    CuvsReplyHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.status = status;
    if (msg)
        snprintf(hdr.error, sizeof(hdr.error), "%s", msg);
    (void) cuvs_fd_send(client_fd, -1, &hdr, sizeof(hdr));
}

static void
handle_train_ivfflat(int client_fd, const CuvsCmdFrame *cmd)
{
    int64_t  n_vecs = cmd->n_vecs;
    int      dim = (int) cmd->dim;
    uint32_t n_lists = cmd->n_lists;
    uint32_t metric = cmd->metric;
    int      binary_mode = (cmd->search_width != 0) ? 1 : 0;

    if (n_vecs <= 0 || dim <= 0 || n_lists == 0 || (int64_t) n_lists > n_vecs) {
        send_train_error(client_fd, CUVS_STATUS_ERROR,
                         "invalid ivfflat train dimensions or list count");
        return;
    }
    if ((size_t) n_vecs > SIZE_MAX / ((size_t) dim * sizeof(float))) {
        send_train_error(client_fd, CUVS_STATUS_ERROR, "vector buffer overflow");
        return;
    }

    size_t vec_bytes = (size_t) n_vecs * (size_t) dim * sizeof(float);
    size_t centers_bytes = (size_t) n_lists * (size_t) dim * sizeof(float);
    size_t labels_bytes = (size_t) n_vecs * sizeof(uint32_t);
    size_t reply_bytes = centers_bytes + labels_bytes;

    uint8_t fd_tag = 0;
    int in_fd = -1;
    if (cuvs_fd_recv(client_fd, &fd_tag, sizeof(fd_tag), &in_fd) < 0 || in_fd < 0) {
        send_train_error(client_fd, CUVS_STATUS_ERROR, "receive input shm fd failed");
        return;
    }
    struct stat st;
    if (fstat(in_fd, &st) != 0 || (size_t) st.st_size < vec_bytes) {
        close(in_fd);
        send_train_error(client_fd, CUVS_STATUS_ERROR, "input shm smaller than expected");
        return;
    }
    const float *vecs = mmap(NULL, vec_bytes, PROT_READ, MAP_SHARED, in_fd, 0);
    close(in_fd);
    if (vecs == MAP_FAILED) {
        send_train_error(client_fd, CUVS_STATUS_ERROR, "mmap input failed");
        return;
    }

    char out_key[64];
    static uint32_t seq = 0;
    uint32_t s = __atomic_fetch_add(&seq, 1, __ATOMIC_RELAXED);
    snprintf(out_key, sizeof(out_key), "/cuvs_ivf_tr_%d_%u", (int) getpid(), s);

    int rw_fd = shm_open(out_key, O_CREAT | O_EXCL | O_RDWR, 0600);
    int ro_fd = -1;
    void *out_ptr = MAP_FAILED;
    if (rw_fd >= 0) {
        ro_fd = shm_open(out_key, O_RDONLY, 0);
        shm_unlink(out_key);
    }
    if (rw_fd < 0 || ro_fd < 0 || ftruncate(rw_fd, (off_t) reply_bytes) != 0) {
        if (rw_fd >= 0) close(rw_fd);
        if (ro_fd >= 0) close(ro_fd);
        munmap((void *) vecs, vec_bytes);
        send_train_error(client_fd, CUVS_STATUS_ERROR, "output shm allocation failed");
        return;
    }
    out_ptr = mmap(NULL, reply_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, rw_fd, 0);
    close(rw_fd);
    if (out_ptr == MAP_FAILED) {
        close(ro_fd);
        munmap((void *) vecs, vec_bytes);
        send_train_error(client_fd, CUVS_STATUS_ERROR, "mmap output failed");
        return;
    }

    float    *centers_out = (float *) out_ptr;
    uint32_t *labels_out  = (uint32_t *) ((char *) out_ptr + centers_bytes);

    int trc = cuvs_ivfflat_train(vecs, n_vecs, dim, metric, n_lists, binary_mode,
                                 0, centers_out, labels_out);

    munmap((void *) vecs, vec_bytes);
    munmap(out_ptr, reply_bytes);

    if (trc != 0) {
        close(ro_fd);
        send_train_error(client_fd, CUVS_STATUS_ERROR, "cuvs_ivfflat_train failed");
        return;
    }

    CuvsReplyHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.status = CUVS_STATUS_OK;
    hdr.n_results = n_lists;
    (void) cuvs_fd_send(client_fd, ro_fd, &hdr, sizeof(hdr));
    close(ro_fd);
}
