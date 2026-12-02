/*
 * --gpu-devices at daemon startup (CPU shim, which reports one GPU with id 0).
 *
 * The daemon used to read each id with atoi(): "0-7" became GPU 0 alone, "-1"
 * passed the range check, and a repeated id was dropped without a word. Now a
 * malformed or repeated list stops startup in the flag loop, before any GPU work,
 * and an id this host does not have stops it right after GPU detection. Each case
 * checks the exit status and the message on stderr.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>

#define main pg_cuvs_server_program_main
#include "../../src/pg_cuvs_server.c"
#undef main

#include <sys/wait.h>

static int g_fail;
static int g_pass;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

/* Run the daemon's main with `--gpu-devices value` (value NULL: flag without a
 * value) in a child; return its exit status and what it wrote to stderr. */
static int
run_main(const char *value, char *out, size_t outlen)
{
    int fd[2];
    if (pipe(fd) != 0)
        return -2;
    pid_t pid = fork();
    if (pid == 0)
    {
        char *argv[3] = {(char *) "pg_cuvs_server", (char *) "--gpu-devices", (char *) value};
        close(fd[0]);
        dup2(fd[1], 2);
        dup2(fd[1], 1);
        alarm(10);
        _exit(pg_cuvs_server_program_main(value ? 3 : 2, argv) == 1 ? 1 : 0);
    }
    close(fd[1]);
    size_t  got = 0;
    ssize_t r;
    while (got < outlen - 1 && (r = read(fd[0], out + got, outlen - 1 - got)) > 0)
        got += (size_t) r;
    out[got] = '\0';
    close(fd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int
main(void)
{
    static const struct { const char *v; const char *msg; } refused[] = {
        {"0-7",  "--gpu-devices: \"0-7\" is not a device id"},
        {"-1",   "--gpu-devices: \"-1\" is not a device id"},
        {"",     "--gpu-devices: the device list is empty"},
        {"0,0",  "--gpu-devices: device 0 is listed more than once"},
        {"0,",   "--gpu-devices: the device list ends with a comma"},
        {"16",   "--gpu-devices: device id 16 is above the largest supported id 15"},
        {NULL,   "--gpu-devices: a comma-separated list of device ids is required"},
        /* well-formed, but the shim host has only GPU 0 */
        {"1",    "--gpu-devices references GPU 1 but only 1 detected"},
        {"0,1",  "--gpu-devices references GPU 1 but only 1 detected"},
    };
    char out[8192];

    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++)
    {
        int rc = run_main(refused[i].v, out, sizeof out);
        int has = strstr(out, refused[i].msg) != NULL;
        if (rc != 1 || !has)
            fprintf(stderr, "  --gpu-devices %s: rc=%d, want message \"%s\"; output:\n%s\n",
                    refused[i].v ? refused[i].v : "(no value)", rc, refused[i].msg, out);
        CHECK(rc == 1 && has);
    }
    if (g_fail)
    {
        fprintf(stderr, "test_gpu_devices_daemon: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("PASS gpu-devices startup: %d refusals (malformed, repeated, empty, out of range, missing value, not on this host)\n", g_pass);
    return 0;
}
