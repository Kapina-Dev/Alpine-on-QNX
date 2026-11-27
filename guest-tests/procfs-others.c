/*
 * Other processes in /proc (Phase 5 part 3; guest fixture, musl).  The
 * mode is argv[1].
 *
 * Mode "names" (run by scripts/run-procfs-smoke.sh, which reads this
 * process's QNX thread names with phase5-others-probe --threads PID):
 * prints its pid, names itself "procfs-main" through prctl, starts a
 * thread named "kid-worker" and one named "linuxemu-intern" (15 bytes, a
 * guest name that merely looks like a helper), creates a signalfd and arms
 * a timerfd (which start Linuxemu's two helper threads), then waits up to
 * 10 s for stdin to close.
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(20) ends a hang):
 *   10 usage: an unknown mode
 *   11 prctl(PR_SET_NAME) failed
 *   12 a named thread could not be started or named
 *   13 signalfd or timerfd setup failed
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

static void fail(int check)
{
    fprintf(stderr, "procfs-others: check %d failed (errno %d)\n", check,
        errno);
    exit(check);
}

struct named {
    const char *name;
    int ready[2];
    int release[2];
};

static void *named_main(void *argument)
{
    struct named *named = argument;
    char byte = 'r';
    int error = pthread_setname_np(pthread_self(), named->name);
    if (error != 0) { errno = error; fail(12); }
    if (write(named->ready[1], &byte, 1) != 1) fail(12);
    (void)read(named->release[0], &byte, 1);
    return 0;
}

static void start_named(struct named *named, const char *name)
{
    pthread_t thread;
    char byte;
    named->name = name;
    if (pipe(named->ready) != 0 || pipe(named->release) != 0) fail(12);
    if (pthread_create(&thread, 0, named_main, named) != 0) fail(12);
    if (read(named->ready[0], &byte, 1) != 1) fail(12);
}

static int names_mode(void)
{
    static struct named workers[2];
    sigset_t mask;
    struct itimerspec timer;
    struct pollfd input;
    int signal_fd, timer_fd;

    printf("pid=%d\n", (int)getpid());
    fflush(stdout);
    if (prctl(PR_SET_NAME, "procfs-main", 0, 0, 0) != 0) fail(11);
    start_named(&workers[0], "kid-worker");
    start_named(&workers[1], "linuxemu-intern");
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigprocmask(SIG_BLOCK, &mask, 0);
    signal_fd = signalfd(-1, &mask, 0);
    if (signal_fd < 0) fail(13);
    timer_fd = timerfd_create(CLOCK_MONOTONIC, 0);
    if (timer_fd < 0) fail(13);
    memset(&timer, 0, sizeof(timer));
    timer.it_value.tv_sec = 3600;
    if (timerfd_settime(timer_fd, 0, &timer, 0) != 0) fail(13);
    printf("ready\n");
    fflush(stdout);
    /* Stdin closing (EOF or hangup) ends the wait; the smoke holds it open
       while the probe reads the names. */
    input.fd = 0;
    input.events = POLLIN;
    (void)poll(&input, 1, 10000);
    return 0;
}

int main(int argc, char **argv)
{
    alarm(20);
    if (argc >= 2 && strcmp(argv[1], "names") == 0) return names_mode();
    errno = EINVAL;
    fail(10);
    return 10;
}
