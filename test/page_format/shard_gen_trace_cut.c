/* LD_PRELOAD helper for WBS 1.3.19 durability ordering trace and hard
 * crash-cut (SIGKILL) tests on Linux CPU shim.
 *
 * Environment variables:
 *   TRACE_ROOT : index_dir prefix to watch
 *   TRACE_LOG  : append-only log of mkdir / rename / fsync events
 *   CRASH_CUT  : optional cut point to raise(SIGKILL):
 *                  after_mkdir_gen
 *                  after_tids_rename
 *                  after_manifest_fsync
 *                  after_shards_rename_before_dir_fsync
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
log_event(const char *op, const char *p1, const char *p2)
{
    const char *log_path = getenv("TRACE_LOG");
    const char *root = getenv("TRACE_ROOT");
    if (!log_path || !log_path[0])
        return;
    if (root && root[0])
    {
        size_t rlen = strlen(root);
        int match = (p1 && strncmp(p1, root, rlen) == 0) ||
                    (p2 && strncmp(p2, root, rlen) == 0);
        if (!match)
            return;
    }
    int saved = errno;
    int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0)
    {
        char buf[1200];
        int n;
        if (p2)
            n = snprintf(buf, sizeof(buf), "%s %s -> %s\n", op, p1 ? p1 : "", p2);
        else
            n = snprintf(buf, sizeof(buf), "%s %s\n", op, p1 ? p1 : "");
        if (n > 0)
            (void) write(fd, buf, (size_t) n);
        close(fd);
    }
    errno = saved;
}

static int
ends_with(const char *s, const char *suf)
{
    size_t sl = strlen(s), sufl = strlen(suf);
    return sl >= sufl && strcmp(s + sl - sufl, suf) == 0;
}

static int
in_generations(const char *p)
{
    return p && strstr(p, ".generations/g") != NULL;
}

static int g_armed_dir_fsync_cut = 0;

int
mkdir(const char *pathname, mode_t mode)
{
    static int (*real_mkdir)(const char *, mode_t);
    if (!real_mkdir)
        real_mkdir = dlsym(RTLD_NEXT, "mkdir");
    int rc = real_mkdir(pathname, mode);
    if (rc == 0)
    {
        log_event("MKDIR", pathname, NULL);
        const char *cut = getenv("CRASH_CUT");
        if (cut && strcmp(cut, "after_mkdir_gen") == 0 && in_generations(pathname))
            raise(SIGKILL);
    }
    return rc;
}

int
rename(const char *oldpath, const char *newpath)
{
    static int (*real_rename)(const char *, const char *);
    if (!real_rename)
        real_rename = dlsym(RTLD_NEXT, "rename");
    const char *cut = getenv("CRASH_CUT");
    /* Simulate power cut losing the un-fsynced .shards rename: kill BEFORE
     * persisting the dir entry, or kill immediately after rename before dir fsync. */
    int rc = real_rename(oldpath, newpath);
    if (rc == 0)
    {
        log_event("RENAME", oldpath, newpath);
        if (cut && in_generations(newpath))
        {
            if (strcmp(cut, "after_tids_rename") == 0 && ends_with(newpath, ".tids"))
                raise(SIGKILL);
            if (strcmp(cut, "after_shards_rename_before_dir_fsync") == 0 &&
                ends_with(newpath, ".shards"))
                g_armed_dir_fsync_cut = 1;
        }
    }
    return rc;
}

int
fsync(int fd)
{
    static int (*real_fsync)(int);
    if (!real_fsync)
        real_fsync = dlsym(RTLD_NEXT, "fsync");
    char linkp[64], target[1024];
    snprintf(linkp, sizeof(linkp), "/proc/self/fd/%d", fd);
    ssize_t len = readlink(linkp, target, sizeof(target) - 1);
    if (len >= 0)
        target[len] = '\0';
    else
        target[0] = '\0';

    const char *cut = getenv("CRASH_CUT");
    if (g_armed_dir_fsync_cut && cut &&
        strcmp(cut, "after_shards_rename_before_dir_fsync") == 0 &&
        in_generations(target))
    {
        /* Crash before the publication barrier fsync(gen) completes. */
        raise(SIGKILL);
    }

    int rc = real_fsync(fd);
    if (rc == 0 && target[0])
    {
        log_event("FSYNC", target, NULL);
        if (cut && strcmp(cut, "after_manifest_fsync") == 0 &&
            in_generations(target) && ends_with(target, ".manifest"))
            raise(SIGKILL);
    }
    return rc;
}
