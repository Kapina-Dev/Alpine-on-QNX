/*
 * Other processes in /proc (Phase 5 part 3; guest fixture, musl).  The
 * mode is argv[1]; with no argument the default mode runs.
 *
 * Default mode (run by scripts/run-procfs-smoke.sh from the native smoke
 * shell): forks a child that execs /proc/self/exe as
 * "procfs-others child 'a b' '' t<TAB>b", so it is a separate Linuxemu
 * process, and waits until /proc/<child>/comm shows the name the child
 * sets.  Then it checks the /proc listing, the per-pid owner, live
 * inherited bindings to another pid, the child's per-process files
 * (cmdline, comm, exe, task/, status, stat, statm, and EACCES for what
 * Linux shows only to a ptracer), the native parent's, a thread named like a helper, the
 * child's exec of /bin/sleep, the bindings of a process that has exited,
 * that rewinddir on /proc sees a new child, a 4 KiB argument, and reads
 * racing 50 exiting children.
 *
 * Mode "child" (exec'd by the default mode): starts a thread named
 * "kid-worker", a signalfd and an armed timerfd (Linuxemu's two helper
 * threads, which must stay hidden), names itself "kid-renamed" through
 * prctl, then acts on signals (child_act) until it is killed: SIGUSR1
 * busy-loops 0.5 s, SIGHUP starts a thread named "linuxemu-intern", and
 * SIGUSR2 execs "/bin/sleep 30".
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
 *   14 the child's exec of /bin/sleep failed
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
 * The child's files (the exec'd child; values must be exact):
 *   32 cmdline isn't "procfs-others\0child\0a b\0\0t\tb\0"
 *   33 comm isn't "kid-renamed\n"
 *   34 readlink exe isn't this fixture's /proc/self/exe
 *   35 task/ doesn't list exactly the child and one tid in child+1..+63
 *   36 no task/<tid>/comm is "kid-worker\n"
 *   37 status Threads: or stat field 20 isn't 2
 *   38 status: Pid/Tgid isn't the child, PPid isn't getpid(), Uid isn't
 *      4 x geteuid(), State isn't R S T or Z, or VmRSS isn't > 0
 *   39 stat hasn't 52 fields, its field 2 isn't "(kid-renamed)", or field
 *      4 isn't getpid()
 *   40 stat fields 14+15 don't grow after the child busy-loops 0.5 s
 *   41 stat field 22 (starttime) is past the uptime in ticks
 *   42 statm isn't 7 integers, or resident is 0
 *   43 open of maps isn't EACCES
 *   44 open of environ isn't EACCES
 *   45 opendir of fd isn't EACCES
 *   46 readlink of cwd isn't EACCES
 *   47 an O_WRONLY open of oom_score_adj or comm isn't EACCES
 *   48 a read of oom_score_adj (a Linuxemu child) isn't EACCES
 *   49 readlink or open of fd/0 isn't EACCES
 * The native parent (getppid(), the smoke's shell):
 *   50 comm is empty, has a '/', or is over 15 bytes
 *   51 stat field 2 isn't "(comm)"
 *   52 cmdline is empty
 *   53 readlink exe doesn't start with '/'
 *   54 the first task/ entry isn't the ppid
 *   55 oom_score_adj isn't "0\n"
 * More of the child:
 *   56 after SIGHUP, a thread named "linuxemu-intern" isn't in task/, or
 *      Threads: isn't 3
 *   57 after SIGUSR2 (exec of /bin/sleep 30), comm isn't "sleep\n" (5 s)
 *   58 then cmdline isn't "sleep\0" "30\0"
 *   59 a child exec'd with one 4096-byte argument: cmdline isn't exactly
 *      its argv
 *   60 a read of stat, status or task/ of a child exiting meanwhile (50
 *      forks) gave something else than a whole file, ENOENT or ESRCH
 *   61 a child forked while another thread loops on /proc/loadavg and a
 *      /proc listing didn't list /proc, read loadavg and exit 0 within 10 s
 *      (a lock held by that thread at fork must not deadlock the child)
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

static double monotonic_seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

/* What the child does on each signal.  Each action re-arms alarm(20),
   which also bounds the exec'd sleep. */
static void child_act(int signal)
{
    static struct named intern;
    alarm(20);
    switch (signal) {
    case SIGUSR1: {
        /* Half a second of CPU time. */
        double end = monotonic_seconds() + 0.5;
        volatile unsigned long spin = 0;
        while (monotonic_seconds() < end) ++spin;
        break;
    }
    case SIGHUP:
        start_named(&intern, "linuxemu-intern");
        break;
    case SIGUSR2: {
        char *arguments[] = { "sleep", "30", 0 };
        execv("/bin/sleep", arguments);
        fail(14);
        break;
    }
    default:
        break;
    }
}

static int child_mode(void)
{
    static struct named worker;
    struct sigaction action;
    struct itimerspec timer;
    sigset_t blocked, waiting, collected;
    size_t i;
    int timer_fd;

    memset(&action, 0, sizeof(action));
    action.sa_handler = child_note;
    sigemptyset(&action.sa_mask);
    sigemptyset(&blocked);
    for (i = 0; i != CHILD_SIGNAL_COUNT; ++i) {
        sigaction(child_signals[i], &action, 0);
        sigaddset(&blocked, child_signals[i]);
    }
    /* Blocked before any thread starts, so only sigsuspend takes them. */
    sigprocmask(SIG_BLOCK, &blocked, &waiting);
    for (i = 0; i != CHILD_SIGNAL_COUNT; ++i)
        sigdelset(&waiting, child_signals[i]);
    start_named(&worker, "kid-worker");
    /* Linuxemu's signalfd collector and timerfd manager: two helper
       threads that /proc must not show. */
    sigemptyset(&collected);
    sigaddset(&collected, SIGWINCH);
    sigprocmask(SIG_BLOCK, &collected, 0);
    if (signalfd(-1, &collected, 0) < 0) fail(13);
    timer_fd = timerfd_create(CLOCK_MONOTONIC, 0);
    if (timer_fd < 0) fail(13);
    memset(&timer, 0, sizeof(timer));
    timer.it_value.tv_sec = 3600;
    if (timerfd_settime(timer_fd, 0, &timer, 0) != 0) fail(13);
    /* Last: the parent waits for this name, so all of the above is up. */
    if (prctl(PR_SET_NAME, "kid-renamed", 0, 0, 0) != 0) fail(11);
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

/* The exec'd child (this fixture in mode "child", with arguments), once
   its comm shows the name it sets. */
static pid_t start_exec_child_with(char **arguments)
{
    char path[64], text[64];
    pid_t child = fork();
    int tries;

    if (child < 0) fail(20);
    if (child == 0) {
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

static pid_t start_exec_child(void)
{
    char *arguments[] = { "procfs-others", "child", "a b", "", "t\tb", 0 };
    return start_exec_child_with(arguments);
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

/* ---- per-process files of other processes ---- */

static void proc_path(char *path, size_t size, long pid, const char *leaf)
{
    snprintf(path, size, "/proc/%ld/%s", pid, leaf);
}

/* The whole of path (at most size - 1 bytes, NUL-terminated): its length,
   or -1 with errno from the open or a read. */
static ssize_t read_all(const char *path, char *buffer, size_t size)
{
    ssize_t used = 0, count;
    int fd = open(path, O_RDONLY), error;
    if (fd < 0) return -1;
    while ((size_t)used < size - 1) {
        count = read(fd, buffer + used, size - 1 - (size_t)used);
        if (count < 0) {
            error = errno;
            close(fd);
            errno = error;
            return -1;
        }
        if (count == 0) break;
        used += count;
    }
    close(fd);
    buffer[used] = '\0';
    return used;
}

/* A stat line split as Linux prints it: field 1, the comm of field 2
   (without the parentheses), field 3 and fields 4..52 as numbers.  The
   field count (52 for a whole line), or -1 when it isn't one line of
   single-space-separated fields. */
struct stat_line {
    long pid;
    char comm[64];
    char state;
    unsigned long long field[53];
};

static int parse_stat(const char *text, struct stat_line *line)
{
    const char *open = strchr(text, '('), *close = strrchr(text, ')');
    const char *cursor;
    char *end;
    size_t length = strlen(text);
    int count = 3;

    memset(line, 0, sizeof(*line));
    if (open == 0 || close == 0 || close < open || length == 0 ||
            text[length - 1] != '\n' || (size_t)(close - open - 1) >=
            sizeof(line->comm))
        return -1;
    line->pid = strtol(text, &end, 10);
    if (end != open - 1 || *end != ' ') return -1;
    memcpy(line->comm, open + 1, (size_t)(close - open - 1));
    if (close[1] != ' ' || close[2] == '\0' || close[3] != ' ') return -1;
    line->state = close[2];
    cursor = close + 3;
    while (*cursor == ' ') {
        unsigned long long value;
        ++cursor;
        if (*cursor < '0' || *cursor > '9') return -1;
        value = strtoull(cursor, &end, 10);
        ++count;
        if (count <= 52) line->field[count] = value;
        cursor = end;
    }
    return *cursor == '\n' && cursor[1] == '\0' ? count : -1;
}

/* The value text of "Key:\t..." in a status (to its newline), or 0. */
static const char *status_value(const char *text, const char *key,
    char *out, size_t size)
{
    size_t key_length = strlen(key);
    const char *line = text;
    while (line != 0 && *line != '\0') {
        if (strncmp(line, key, key_length) == 0 && line[key_length] == ':' &&
                line[key_length + 1] == '\t') {
            const char *value = line + key_length + 2;
            size_t length = strcspn(value, "\n");
            if (length >= size) length = size - 1;
            memcpy(out, value, length);
            out[length] = '\0';
            return out;
        }
        line = strchr(line, '\n');
        if (line != 0) ++line;
    }
    return 0;
}

static long status_number(const char *text, const char *key)
{
    char value[128];
    if (status_value(text, key, value, sizeof(value)) == 0) return -1;
    return strtol(value, 0, 10);
}

/* The numeric entries of /proc/<pid>/task in listing order: the count,
   or -1 with errno. */
static int task_list(long pid, long *tids, int max)
{
    char path[64];
    struct dirent *entry;
    DIR *directory;
    int count = 0;

    snprintf(path, sizeof(path), "/proc/%ld/task", pid);
    directory = opendir(path);
    if (directory == 0) return -1;
    while ((entry = readdir(directory)) != 0) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') continue;
        if (count < max) tids[count] = strtol(entry->d_name, 0, 10);
        ++count;
    }
    closedir(directory);
    return count;
}

static int read_stat_of(long pid, struct stat_line *line)
{
    char path[64], text[2048];
    proc_path(path, sizeof(path), pid, "stat");
    if (read_all(path, text, sizeof(text)) <= 0) return -1;
    return parse_stat(text, line);
}

static void expect_errno(int result, int error, int check)
{
    if (result != -1 || errno != error) {
        if (result != -1) errno = 0;
        fail(check);
    }
}

/* An open that must fail with EACCES, or (a file generated at open)
   whose first read does. */
static void expect_open_eacces(const char *path, int flags, int check)
{
    char byte;
    int fd = open(path, flags);
    if (fd < 0) {
        if (errno != EACCES) fail(check);
        return;
    }
    if ((flags & O_ACCMODE) == O_WRONLY) {
        close(fd);
        errno = 0;
        fail(check);
    }
    errno = 0;
    if (read(fd, &byte, 1) != -1 || errno != EACCES) {
        close(fd);
        fail(check);
    }
    close(fd);
}

static void check_child_files(pid_t child)
{
    static const char expected_cmdline[] = "procfs-others\0child\0a b\0\0t\tb";
    char path[128], text[4096], self_exe[512], child_exe[512];
    long tids[8], uptime_ticks;
    struct stat_line line;
    ssize_t length;
    int count, i, worker = 0;
    long id = (long)child;
    DIR *directory;
    double uptime;

    proc_path(path, sizeof(path), id, "cmdline");
    length = read_all(path, text, sizeof(text));
    if (length != (ssize_t)sizeof(expected_cmdline) ||
            memcmp(text, expected_cmdline, sizeof(expected_cmdline)) != 0)
        fail(32);

    proc_path(path, sizeof(path), id, "comm");
    if (read_all(path, text, sizeof(text)) < 0 ||
            strcmp(text, "kid-renamed\n") != 0) fail(33);

    length = readlink("/proc/self/exe", self_exe, sizeof(self_exe) - 1);
    if (length <= 0) fail(34);
    self_exe[length] = '\0';
    proc_path(path, sizeof(path), id, "exe");
    length = readlink(path, child_exe, sizeof(child_exe) - 1);
    if (length <= 0) fail(34);
    child_exe[length] = '\0';
    if (strcmp(self_exe, child_exe) != 0) fail(34);

    count = task_list(id, tids, 8);
    if (count != 2) fail(35);
    if (!((tids[0] == id && tids[1] > id && tids[1] <= id + 63) ||
            (tids[1] == id && tids[0] > id && tids[0] <= id + 63)))
        fail(35);
    for (i = 0; i != count; ++i) {
        snprintf(path, sizeof(path), "/proc/%ld/task/%ld/comm", id, tids[i]);
        if (read_all(path, text, sizeof(text)) < 0) fail(36);
        if (strcmp(text, "kid-worker\n") == 0) worker = 1;
    }
    if (!worker) fail(36);

    proc_path(path, sizeof(path), id, "status");
    if (read_all(path, text, sizeof(text)) <= 0) fail(37);
    if (status_number(text, "Threads") != 2) fail(37);
    if (read_stat_of(id, &line) != 52 || line.field[20] != 2) fail(37);

    {
        char value[128], uid_line[128], state[8];
        unsigned euid = (unsigned)geteuid();
        if (status_number(text, "Pid") != id ||
                status_number(text, "Tgid") != id ||
                status_number(text, "PPid") != (long)getpid())
            fail(38);
        snprintf(uid_line, sizeof(uid_line), "%u\t%u\t%u\t%u", euid, euid,
            euid, euid);
        if (status_value(text, "Uid", value, sizeof(value)) == 0 ||
                strcmp(value, uid_line) != 0) fail(38);
        if (status_value(text, "State", state, sizeof(state)) == 0 ||
                strchr("RSTZ", state[0]) == 0 || state[0] == '\0' ||
                state[1] != ' ') fail(38);
        if (status_number(text, "VmRSS") <= 0) fail(38);
    }

    if (read_stat_of(id, &line) != 52 || strcmp(line.comm, "kid-renamed") ||
            line.field[4] != (unsigned long long)getpid()) fail(39);

    {
        unsigned long long before = line.field[14] + line.field[15];
        int tries, grown = 0;
        if (kill(child, SIGUSR1) != 0) fail(40);
        sleep_ms(600);
        for (tries = 0; tries != 30 && !grown; ++tries) {
            if (read_stat_of(id, &line) != 52) fail(40);
            grown = line.field[14] + line.field[15] > before;
            if (!grown) sleep_ms(100);
        }
        if (!grown) fail(40);
    }

    if (read_all("/proc/uptime", text, sizeof(text)) <= 0 ||
            sscanf(text, "%lf", &uptime) != 1) fail(41);
    uptime_ticks = (long)(uptime * 100.0) + 1;
    if (read_stat_of(id, &line) != 52 ||
            line.field[22] > (unsigned long long)uptime_ticks) fail(41);

    {
        unsigned long long value[7];
        char tail;
        proc_path(path, sizeof(path), id, "statm");
        if (read_all(path, text, sizeof(text)) <= 0 ||
                sscanf(text, "%llu %llu %llu %llu %llu %llu %llu%c",
                    &value[0], &value[1], &value[2], &value[3], &value[4],
                    &value[5], &value[6], &tail) != 8 || tail != '\n' ||
                value[1] < 1)
            fail(42);
    }

    proc_path(path, sizeof(path), id, "maps");
    expect_open_eacces(path, O_RDONLY, 43);
    proc_path(path, sizeof(path), id, "environ");
    expect_open_eacces(path, O_RDONLY, 44);
    proc_path(path, sizeof(path), id, "fd");
    errno = 0;
    directory = opendir(path);
    if (directory != 0) {
        closedir(directory);
        errno = 0;
        fail(45);
    }
    if (errno != EACCES) fail(45);
    proc_path(path, sizeof(path), id, "cwd");
    expect_errno((int)readlink(path, text, sizeof(text)), EACCES, 46);
    proc_path(path, sizeof(path), id, "oom_score_adj");
    expect_open_eacces(path, O_WRONLY, 47);
    proc_path(path, sizeof(path), id, "comm");
    expect_open_eacces(path, O_WRONLY, 47);
    proc_path(path, sizeof(path), id, "oom_score_adj");
    expect_open_eacces(path, O_RDONLY, 48);
    proc_path(path, sizeof(path), id, "fd/0");
    expect_errno((int)readlink(path, text, sizeof(text)), EACCES, 49);
    expect_open_eacces(path, O_RDONLY, 49);
}

static void check_native_parent(void)
{
    long parent = (long)getppid(), tids[4];
    char path[128], text[4096], comm[64];
    struct stat_line line;
    size_t length;

    proc_path(path, sizeof(path), parent, "comm");
    if (read_all(path, text, sizeof(text)) <= 0) fail(50);
    length = strlen(text);
    if (length < 2 || text[length - 1] != '\n' || length - 1 > 15 ||
            strchr(text, '/') != 0) {
        errno = 0;
        fail(50);
    }
    memcpy(comm, text, length - 1);
    comm[length - 1] = '\0';

    if (read_stat_of(parent, &line) != 52) fail(51);
    if (strcmp(line.comm, comm) != 0 || line.pid != parent) fail(51);

    proc_path(path, sizeof(path), parent, "cmdline");
    if (read_all(path, text, sizeof(text)) <= 0) fail(52);

    proc_path(path, sizeof(path), parent, "exe");
    if (readlink(path, text, sizeof(text) - 1) <= 0 || text[0] != '/')
        fail(53);

    if (task_list(parent, tids, 4) < 1 || tids[0] != parent) fail(54);

    proc_path(path, sizeof(path), parent, "oom_score_adj");
    if (read_all(path, text, sizeof(text)) < 0 || strcmp(text, "0\n") != 0)
        fail(55);
}

/* SIGHUP: the child starts a thread named "linuxemu-intern", a guest name
   that only looks like a helper's (15 bytes); it must be listed. */
static void check_near_prefix(pid_t child)
{
    char path[128], text[4096];
    long tids[8], id = (long)child;
    int tries, i, count, found = 0;

    if (kill(child, SIGHUP) != 0) fail(56);
    for (tries = 0; tries != 40 && !found; ++tries) {
        sleep_ms(50);
        count = task_list(id, tids, 8);
        if (count != 3) continue;
        for (i = 0; i != count && !found; ++i) {
            snprintf(path, sizeof(path), "/proc/%ld/task/%ld/comm", id,
                tids[i]);
            found = read_all(path, text, sizeof(text)) > 0 &&
                strcmp(text, "linuxemu-intern\n") == 0;
        }
    }
    if (!found) fail(56);
    proc_path(path, sizeof(path), id, "status");
    if (read_all(path, text, sizeof(text)) <= 0 ||
            status_number(text, "Threads") != 3) fail(56);
}

/* SIGUSR2: the child execs /bin/sleep 30 (busybox in the rootfs). */
static void check_exec(pid_t child)
{
    static const char expected_cmdline[] = "sleep\0" "30";
    char path[128], text[256];
    int tries, renamed = 0;

    if (kill(child, SIGUSR2) != 0) fail(57);
    proc_path(path, sizeof(path), (long)child, "comm");
    for (tries = 0; tries != 100 && !renamed; ++tries) {
        renamed = read_all(path, text, sizeof(text)) > 0 &&
            strcmp(text, "sleep\n") == 0;
        if (!renamed) sleep_ms(50);
    }
    if (!renamed) fail(57);
    proc_path(path, sizeof(path), (long)child, "cmdline");
    if (read_all(path, text, sizeof(text)) !=
            (ssize_t)sizeof(expected_cmdline) ||
            memcmp(text, expected_cmdline, sizeof(expected_cmdline)) != 0)
        fail(58);
}

/* One argument of 4096 bytes: QNX's cmdline kept it whole in the part 3
   probe, so the guest cmdline must be exact. */
static void check_long_argv(void)
{
    static char big[4097], expected[4200], text[8192];
    char *arguments[] = { "procfs-others", "child", big, 0 };
    char path[64];
    size_t i, length = 0;
    ssize_t got;
    pid_t child;

    for (i = 0; i != 4096; ++i) big[i] = (char)('a' + i % 26);
    big[4096] = '\0';
    memcpy(expected, "procfs-others\0child\0", 20);
    length = 20;
    memcpy(expected + length, big, 4097);
    length += 4097;
    child = start_exec_child_with(arguments);
    proc_path(path, sizeof(path), (long)child, "cmdline");
    got = read_all(path, text, sizeof(text));
    kill(child, SIGKILL);
    waitpid(child, 0, 0);
    if (got != (ssize_t)length || memcmp(text, expected, length) != 0)
        fail(59);
}

/* A read of a process that may be exiting: a whole file, or ENOENT or
   ESRCH.  1 when every read found it gone. */
static int racing_reads(long pid)
{
    char path[128], text[4096];
    struct dirent *entry;
    struct stat_line line;
    DIR *directory;
    ssize_t length;
    int gone = 0;

    proc_path(path, sizeof(path), pid, "stat");
    length = read_all(path, text, sizeof(text));
    if (length < 0) {
        if (errno != ENOENT && errno != ESRCH) fail(60);
        ++gone;
    } else if (parse_stat(text, &line) != 52 || line.pid != pid) {
        errno = 0;
        fail(60);
    }
    proc_path(path, sizeof(path), pid, "status");
    length = read_all(path, text, sizeof(text));
    if (length < 0) {
        if (errno != ENOENT && errno != ESRCH) fail(60);
        ++gone;
    } else {
        static const char last[] = "nonvoluntary_ctxt_switches:\t0\n";
        size_t last_length = sizeof(last) - 1;
        if (strncmp(text, "Name:\t", 6) != 0 ||
                (size_t)length < last_length ||
                strcmp(text + length - last_length, last) != 0 ||
                status_number(text, "Pid") != pid) {
            errno = 0;
            fail(60);
        }
    }
    proc_path(path, sizeof(path), pid, "task");
    directory = opendir(path);
    if (directory == 0) {
        if (errno != ENOENT && errno != ESRCH) fail(60);
        ++gone;
    } else {
        while ((entry = readdir(directory)) != 0) {
            char *end;
            if (strcmp(entry->d_name, ".") == 0 ||
                    strcmp(entry->d_name, "..") == 0)
                continue;
            if (strtol(entry->d_name, &end, 10) < pid || *end != '\0') {
                errno = 0;
                fail(60);
            }
        }
        closedir(directory);
    }
    return gone == 3;
}

static void check_exiting(void)
{
    int round, tries;
    for (round = 0; round != 50; ++round) {
        pid_t child = fork();
        if (child < 0) fail(60);
        if (child == 0) {
            /* A few milliseconds of work, a different length each round,
               so the reads meet it at different points of its exit. */
            double end = monotonic_seconds() + (double)(round % 5) / 1000.0;
            while (monotonic_seconds() < end) {}
            _exit(0);
        }
        for (tries = 0; tries != 20; ++tries)
            if (racing_reads((long)child)) break;
        if (waitpid(child, 0, 0) != child) fail(60);
        if (!racing_reads((long)child)) {
            errno = 0;
            fail(60);
        }
    }
}

static volatile int fork_readers_stop;

static void *fork_reader_main(void *argument)
{
    char text[256];
    (void)argument;
    while (!fork_readers_stop) {
        DIR *directory = opendir("/proc");
        int descriptor;
        if (directory != 0) {
            while (readdir(directory) != 0 && !fork_readers_stop) {}
            closedir(directory);
        }
        descriptor = open("/proc/loadavg", O_RDONLY);
        if (descriptor >= 0) {
            (void)read(descriptor, text, sizeof(text));
            close(descriptor);
        }
    }
    return 0;
}

/* Forks while a thread is inside procfs generation; the child must not
   inherit a held lock (visible-pid cache). */
static void check_fork_during_reads(void)
{
    pthread_t thread;
    int round;
    fork_readers_stop = 0;
    if (pthread_create(&thread, 0, fork_reader_main, 0) != 0) fail(61);
    for (round = 0; round != 20; ++round) {
        int status;
        pid_t child = fork();
        if (child < 0) fail(61);
        if (child == 0) {
            char text[256];
            DIR *directory;
            ssize_t length;
            int descriptor, listed_any = 0;
            alarm(10);
            directory = opendir("/proc");
            if (directory == 0) child_fail(61);
            while (readdir(directory) != 0) listed_any = 1;
            closedir(directory);
            descriptor = open("/proc/loadavg", O_RDONLY);
            if (descriptor < 0) child_fail(61);
            length = read(descriptor, text, sizeof(text));
            close(descriptor);
            if (!listed_any || length <= 0) child_fail(61);
            _exit(0);
        }
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
                WEXITSTATUS(status) != 0) {
            errno = 0;
            fail(61);
        }
    }
    fork_readers_stop = 1;
    pthread_join(thread, 0);
}

static int default_mode(void)
{
    pid_t child = start_exec_child();
    check_listing(child);
    check_owner(child);
    check_inherited();
    alarm(20);
    check_child_files(child);
    check_native_parent();
    check_near_prefix(child);
    check_exec(child);
    check_exit(child);
    check_rewind();
    alarm(20);
    check_long_argv();
    alarm(20);
    check_exiting();
    alarm(60);
    check_fork_during_reads();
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
