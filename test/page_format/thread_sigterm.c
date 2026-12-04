/* Send SIGTERM to one selected thread of the test daemon on Linux. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    if (syscall(SYS_tgkill, (pid_t) atoi(argv[1]), (pid_t) atoi(argv[2]), SIGTERM) == -1)
    {
        perror("tgkill");
        return 1;
    }
    return 0;
}
