/*
 * Other processes in /proc (Phase 5 part 3; guest fixture, musl).  The
 * mode is argv[1]; with no argument the default mode runs.
 *
 * Default mode (run by scripts/run-procfs-smoke.sh from the native smoke
 * shell): forks a child that execs /proc/self/exe as
 * "procfs-others child 'a b' ''", so it is a separate Linuxemu process,
 * and waits until /proc/<child>/comm shows the name the child sets.  Then
 * it checks the /proc listing, the per-pid owner, live inherited
 * bindings to another pid, the bindings of a process that has exited, and
 * that rewinddir on /proc sees a new child.
 *
 * Mode "child" (exec'd by the default mode): names itself "kid-renamed"
 * through prctl and waits for signals (child_act) until it is killed.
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
 *   20 the exec'd child could not be started, or its comm never became
 *      "kid-renamed\n" (10 s)
 *   21 /proc doesn't list self, the child and getppid(), or a listed
 *      number's d_type isn't DT_DIR
 *   22 a listed number doesn't stat as a directory (only a process that
 *      exited meanwhile may be ENOENT; self, the child and the parent may
 *      not)
 *   23 not root, and /proc lists 1 or stat("/proc/1") isn't ENOENT
 *   24 stat("/proc/<child>") st_uid isn't geteuid()
 *   25 stat("/proc/<child>/fd") isn't S_IFDIR|0500
 *   26 a forked child's read at offset 0 of an inherited fd on
 *      /proc/<parent>/stat failed, or its field 1 isn't the parent's pid
 *   27 the forked child's chdir("/proc/<parent>") failed
 *   28 the forked child's write on an inherited O_WRONLY fd on the
 *      parent's oom_score_adj wasn't EACCES
 *   29 after kill+waitpid of the exec'd child, stat("/proc/<child>") isn't
 *      ENOENT
 *   30 after that, a read at offset 0 of an fd on /proc/<child>/stat
 *      opened earlier isn't ESRCH
 *   31 rewinddir on an open /proc stream doesn't list a child forked after
 *      the first pass
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void fail(int check)
{
    fprintf(stderr, "procfs-others: check %d failed (errno %d)\n", check,
        errno);
    exit(check);
}

/* In a forked child: report and _exit, so the parent's atexit state and
   stdio buffers are left alone. */
static void child_fail(int check)
{
    fprintf(stderr, "procfs-others: check %d failed (errno %d)\n", check,
        errno);
    _exit(check);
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

/* ---- mode "child": the exec'd child ---- */

/* The signals the child acts on (child_act), delivered only inside
   sigsuspend so an action never interrupts another. */
static const int child_signals[] = { SIGUSR1, SIGUSR2, SIGHUP };
#define CHILD_SIGNAL_COUNT (sizeof(child_signals) / sizeof(child_signals[0]))
static volatile sig_atomic_t child_pending;

static void child_note(int signal)
{
    child_pending = signal;
}

/* What the child does on each signal; none has an action yet, so a
   signal only wakes it. */
static void child_act(int signal)
{
    switch (signal) {
    default:
        break;
    }
}

static int child_mode(void)
{
    struct sigaction action;
    sigset_t blocked, waiting;
    size_t i;

    if (prctl(PR_SET_NAME, "kid-renamed", 0, 0, 0) != 0) fail(11);
    memset(&action, 0, sizeof(action));
    action.sa_handler = child_note;
    sigemptyset(&action.sa_mask);
    sigemptyset(&blocked);
    for (i = 0; i != CHILD_SIGNAL_COUNT; ++i) {
        sigaction(child_signals[i], &action, 0);
        sigaddset(&blocked, child_signals[i]);
    }
    sigprocmask(SIG_BLOCK, &blocked, &waiting);
    for (i = 0; i != CHILD_SIGNAL_COUNT; ++i)
        sigdelset(&waiting, child_signals[i]);
    /* Until killed (or alarm(20) ends it). */
    for (;;) {
        int signal;
        sigsuspend(&waiting);
        signal = child_pending;
        child_pending = 0;
        child_act(signal);
    }
    return 0;
}

/* ---- default mode ---- */

/* Up to size - 1 bytes of path, NUL-terminated: the length, or -1. */
static ssize_t read_text(const char *path, char *buffer, size_t size)
{
    ssize_t used = 0, count;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    while ((size_t)used < size - 1 &&
            (count = read(fd, buffer + used, size - 1 - (size_t)used)) > 0)
        used += count;
    close(fd);
    buffer[used] = '\0';
    return used;
}

static void sleep_ms(long milliseconds)
{
    struct timespec pause_time;
    pause_time.tv_sec = milliseconds / 1000;
    pause_time.tv_nsec = (milliseconds % 1000) * 1000000L;
    nanosleep(&pause_time, 0);
}

/* The exec'd child, once its comm shows the name it sets. */
static pid_t start_exec_child(void)
{
    char path[64], text[64];
    pid_t child = fork();
    int tries;

    if (child < 0) fail(20);
    if (child == 0) {
        char *arguments[] = { "procfs-others", "child", "a b", "", 0 };
        execv("/proc/self/exe", arguments);
        child_fail(20);
    }
    snprintf(path, sizeof(path), "/proc/%d/comm", (int)child);
    for (tries = 0; tries != 200; ++tries) {
        if (read_text(path, text, sizeof(text)) > 0 &&
                strcmp(text, "kid-renamed\n") == 0)
            return child;
        sleep_ms(50);
    }
    kill(child, SIGKILL);
    waitpid(child, 0, 0);
    fail(20);
    return -1;
}

/* A forked child that only waits to be killed. */
static pid_t start_sleeper(void)
{
    pid_t child = fork();
    if (child == 0) {
        alarm(20);
        for (;;) pause();
    }
    return child;
}

/* The numbers /proc lists through the open stream, read to its end. */
struct pid_list { long *pids; size_t count, capacity; };

static void read_listing(DIR *directory, struct pid_list *list, int check)
{
    struct dirent *entry;
    list->count = 0;
    errno = 0;
    while ((entry = readdir(directory)) != 0) {
        char *end;
        long pid;
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') continue;
        pid = strtol(entry->d_name, &end, 10);
        if (*end != '\0') continue;
        if (entry->d_type != DT_DIR) fail(check);
        if (list->count == list->capacity) {
            size_t capacity = list->capacity == 0 ? 64 : list->capacity * 2;
            long *grown = realloc(list->pids, capacity * sizeof(*grown));
            if (grown == 0) fail(check);
            list->pids = grown;
            list->capacity = capacity;
        }
        list->pids[list->count++] = pid;
        errno = 0;
    }
    if (errno != 0) fail(check);
}

static int listed(const struct pid_list *list, long pid)
{
    size_t i;
    for (i = 0; i != list->count; ++i)
        if (list->pids[i] == pid) return 1;
    return 0;
}

static void check_directory(long pid, int may_vanish)
{
    char path[64];
    struct stat status;
    snprintf(path, sizeof(path), "/proc/%ld", pid);
    if (stat(path, &status) != 0) {
        if (may_vanish && errno == ENOENT) return;
        fail(22);
    }
    if (!S_ISDIR(status.st_mode)) fail(22);
}

static void check_listing(pid_t child)
{
    struct pid_list list = { 0, 0, 0 };
    long self = (long)getpid(), parent = (long)getppid();
    DIR *directory = opendir("/proc");
    struct stat status;
    size_t i;

    if (directory == 0) fail(21);
    read_listing(directory, &list, 21);
    closedir(directory);
    if (!listed(&list, self) || !listed(&list, (long)child) ||
            !listed(&list, parent))
        fail(21);
    for (i = 0; i != list.count; ++i)
        check_directory(list.pids[i], list.pids[i] != self &&
            list.pids[i] != (long)child && list.pids[i] != parent);
    if (geteuid() != 0) {
        if (listed(&list, 1)) fail(23);
        errno = 0;
        if (stat("/proc/1", &status) == 0 || errno != ENOENT) fail(23);
    }
    free(list.pids);
}

static void check_owner(pid_t child)
{
    char path[64];
    struct stat status;
    snprintf(path, sizeof(path), "/proc/%d", (int)child);
    if (stat(path, &status) != 0 || status.st_uid != geteuid()) fail(24);
    snprintf(path, sizeof(path), "/proc/%d/fd", (int)child);
    if (stat(path, &status) != 0 ||
            status.st_mode != (S_IFDIR | 0500)) fail(25);
}

/* Bindings inherited across fork name the parent's pid, another process
   to the child: reads regenerate, chdir works, writes are EACCES. */
static void check_inherited(void)
{
    char path[64];
    pid_t self = getpid(), child;
    int stat_fd, oom_fd, status;

    snprintf(path, sizeof(path), "/proc/%d/stat", (int)self);
    stat_fd = open(path, O_RDONLY);
    if (stat_fd < 0) fail(26);
    snprintf(path, sizeof(path), "/proc/%d/oom_score_adj", (int)self);
    oom_fd = open(path, O_WRONLY);
    if (oom_fd < 0) fail(28);
    child = fork();
    if (child < 0) fail(26);
    if (child == 0) {
        char text[1024];
        ssize_t count;
        if (lseek(stat_fd, 0, SEEK_SET) != 0) child_fail(26);
        count = read(stat_fd, text, sizeof(text) - 1);
        if (count <= 0) child_fail(26);
        text[count] = '\0';
        if (strtol(text, 0, 10) != (long)self) child_fail(26);
        snprintf(path, sizeof(path), "/proc/%d", (int)self);
        if (chdir(path) != 0) child_fail(27);
        errno = 0;
        if (write(oom_fd, "0\n", 2) != -1 || errno != EACCES) child_fail(28);
        _exit(0);
    }
    if (waitpid(child, &status, 0) != child) fail(26);
    if (!WIFEXITED(status)) fail(26);
    if (WEXITSTATUS(status) != 0) {
        errno = 0;
        fail(WEXITSTATUS(status));
    }
    close(stat_fd);
    close(oom_fd);
}

static void check_exit(pid_t child)
{
    char path[64], text[512];
    struct stat status;
    int stat_fd;

    snprintf(path, sizeof(path), "/proc/%d/stat", (int)child);
    stat_fd = open(path, O_RDONLY);
    if (stat_fd < 0) fail(30);
    if (kill(child, SIGKILL) != 0 || waitpid(child, 0, 0) != child) fail(29);
    snprintf(path, sizeof(path), "/proc/%d", (int)child);
    errno = 0;
    if (stat(path, &status) == 0 || errno != ENOENT) fail(29);
    if (lseek(stat_fd, 0, SEEK_SET) != 0) fail(30);
    errno = 0;
    if (read(stat_fd, text, sizeof(text)) != -1 || errno != ESRCH) fail(30);
    close(stat_fd);
}

static void check_rewind(void)
{
    struct pid_list list = { 0, 0, 0 };
    DIR *directory = opendir("/proc");
    pid_t child;

    if (directory == 0) fail(31);
    read_listing(directory, &list, 31);
    child = start_sleeper();
    if (child < 0) fail(31);
    rewinddir(directory);
    read_listing(directory, &list, 31);
    closedir(directory);
    kill(child, SIGKILL);
    waitpid(child, 0, 0);
    if (!listed(&list, (long)child)) fail(31);
    free(list.pids);
}

static int default_mode(void)
{
    pid_t child = start_exec_child();
    check_listing(child);
    check_owner(child);
    check_inherited();
    check_exit(child);
    check_rewind();
    return 0;
}

int main(int argc, char **argv)
{
    alarm(20);
    if (argc < 2) return default_mode();
    if (strcmp(argv[1], "names") == 0) return names_mode();
    if (strcmp(argv[1], "child") == 0) return child_mode();
    errno = EINVAL;
    fail(10);
    return 10;
}
