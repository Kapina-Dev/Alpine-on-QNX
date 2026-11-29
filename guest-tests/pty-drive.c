/*
 * Drive an interactive program in a pty (guest fixture, musl; used by
 * scripts/run-terminal-time-smoke.sh for the job-control step).
 *
 * usage: pty-drive PROGRAM [ARG...] < script
 *
 * Runs PROGRAM on a new pty (forkpty: its own session, the pty its
 * controlling terminal), then sends the script's lines one at a time.
 * After each line it copies the program's output to stdout until the
 * pty has been quiet for QUIET_MS, so asynchronous output (a shell's job
 * notifications) lands before the next line.  After the last line it
 * copies output until the program closes the pty, then exits with the
 * program's exit status (128 + signal if it was killed).  alarm(20)
 * guards against a hang (exit by SIGALRM).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define QUIET_MS 600

static int copy_output(int master, int quiet_ms)
{
    char buffer[1024];
    for (;;) {
        struct pollfd p = { master, POLLIN, 0 };
        ssize_t got;
        int ready = poll(&p, 1, quiet_ms);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) return 0;              /* quiet */
        got = read(master, buffer, sizeof(buffer));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;               /* closed (EIO or EOF) */
        fwrite(buffer, 1, (size_t)got, stdout);
        fflush(stdout);
    }
}

int main(int argc, char **argv)
{
    char line[512];
    int master, status;
    pid_t child;

    alarm(20);
    if (argc < 2) {
        fprintf(stderr, "usage: pty-drive PROGRAM [ARG...] < script\n");
        return 2;
    }
    child = forkpty(&master, 0, 0, 0);
    if (child < 0) {
        perror("pty-drive: forkpty");
        return 2;
    }
    if (child == 0) {
        execv(argv[1], argv + 1);
        perror("pty-drive: execv");
        _exit(127);
    }
    copy_output(master, QUIET_MS);
    while (fgets(line, sizeof(line), stdin) != 0) {
        size_t length = strlen(line);
        if (write(master, line, length) != (ssize_t)length) break;
        if (copy_output(master, QUIET_MS) < 0) break;
    }
    if (copy_output(master, 5000) == 0) {
        fprintf(stderr, "pty-drive: the program did not finish\n");
        kill(child, SIGKILL);
    }
    close(master);
    if (waitpid(child, &status, 0) != child) {
        perror("pty-drive: waitpid");
        return 2;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128 + WTERMSIG(status);
}
