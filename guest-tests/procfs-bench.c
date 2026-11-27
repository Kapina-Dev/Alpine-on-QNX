/*
 * The CPU cost of reading /proc the way htop does (Phase 5 part 3; guest
 * fixture, musl).  Run by scripts/run-procfs-smoke.sh.
 *
 * A pass lists /proc and, for each listed pid, reads stat, statm, status
 * and cmdline, then lists task/ and reads every task/<tid>/stat.  A pass
 * is timed with CLOCK_PROCESS_CPUTIME_ID (the emulator runs in the guest's
 * process, so this is the whole emulated cost; the QNX process manager's
 * work answering the devctls is not charged here, as it is not charged to
 * htop either).  A file that fails with ENOENT, ESRCH or EACCES (a
 * process that exited meanwhile, or one whose file Linux shows only to a
 * ptracer) still counts as read.
 *
 * Before each pass a separately timed segment reads /proc/stat and
 * /proc/loadavg once each: htop's other per-refresh reads that count
 * processes (segment()).
 *
 * Phase 1 forks 20 children that exec /bin/sleep (fork_children), runs 10 passes and prints the
 * visible pid count with the average and worst pass in ms.  Phase 2 forks
 * 40 more (60 in all) and does the same.  The cost per visible pid of
 * phase 2 may be at most 1.5 times phase 1's, so the cost stays linear in
 * the number of processes.
 *
 * Diagnostics: PROCFS_BENCH_VERBOSE prints each pass's CPU and wall time,
 * PROCFS_BENCH_SLOW names every file read or directory open that takes
 * over 200 ms of wall time, PROCFS_BENCH_NOALARM turns the watchdog off.
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(60), re-armed per phase, ends a hang: a phase is 10 passes
 * of over a second of wall time each at 60 children, plus up to 40 forks):
 *   10 phase 1: the average pass is above 250 ms of CPU, or fewer than 20
 *      pids are visible
 *   11 phase 2's average per visible pid is above 1.5 times phase 1's, or
 *      fewer than 60 pids are visible
 *   12 phase 1's average pass plus its average segment is above 300 ms
 *      (htop's 0.3 s per refresh), or phase 2's per-pid cost of the two
 *      together is above 1.5 times phase 1's
 *   13 the watchdog fired (the children are killed first)
 *   20 a child could not be forked, its cmdline did not read "sleep"
 *      within 10 s, or its exec failed three times (each failure is
 *      logged; a failed exec is forked again)
 *   21 /proc could not be listed, or a file failed with another errno
 *   22 the CPU clock could not be read
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PASSES 10
#define MAX_CHILDREN 60

static pid_t children[MAX_CHILDREN];
static int child_count;

static void kill_children(void)
{
    int i;
    for (i = 0; i != child_count; ++i) kill(children[i], SIGKILL);
    for (i = 0; i != child_count; ++i) waitpid(children[i], 0, 0);
    child_count = 0;
}

static void fail(int check)
{
    int saved = errno;
    fprintf(stderr, "procfs-bench: check %d failed (errno %d)\n", check,
        saved);
    kill_children();
    exit(check);
}

static void fail_plain(int check)
{
    errno = 0;
    fail(check);
}

/* The watchdog: kill (and reap) the children, so no "sleep 300" is left
   in the next fixture's /proc listing, then exit 13.  kill, waitpid,
   write and _exit are async-signal-safe. */
static void on_alarm(int signal_number)
{
    static const char message[] = "procfs-bench: check 13 failed "
        "(watchdog)\n";
    int i;
    (void)signal_number;
    for (i = 0; i != child_count; ++i) kill(children[i], SIGKILL);
    for (i = 0; i != child_count; ++i) waitpid(children[i], 0, 0);
    (void)!write(2, message, sizeof(message) - 1);
    _exit(13);
}

static char buffer[65536];

static int numeric(const char *name)
{
    if (*name < '1' || *name > '9') return 0;
    for (; *name; ++name)
        if (*name < '0' || *name > '9') return 0;
    return 1;
}

static int tolerated(int error)
{
    return error == ENOENT || error == ESRCH || error == EACCES;
}

static double wall_ms(void);
static void read_file_timed(const char *path);

/* PROCFS_BENCH_SLOW: names every file read or directory open that takes
   over 200 ms of wall time. */
static int tracing(void)
{
    static int slow = -1;
    if (slow < 0) slow = getenv("PROCFS_BENCH_SLOW") != 0;
    return slow;
}

static void note_slow(const char *what, const char *path, double start)
{
    double spent = wall_ms() - start;
    if (spent > 200.0)
        fprintf(stderr, "procfs-bench: slow %s %s %.0f ms\n", what, path,
            spent);
}

static void read_file(const char *path)
{
    double start;
    if (!tracing()) {
        read_file_timed(path);
        return;
    }
    start = wall_ms();
    read_file_timed(path);
    note_slow("read", path, start);
}

static DIR *open_directory(const char *path)
{
    double start = tracing() ? wall_ms() : 0.0;
    DIR *directory = opendir(path);
    if (tracing()) note_slow("opendir", path, start);
    return directory;
}

/* Reads the whole file; a tolerated error counts as read. */
static void read_file_timed(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (tolerated(errno)) return;
        fprintf(stderr, "procfs-bench: open %s\n", path);
        fail(21);
    }
    for (;;) {
        ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            if (tolerated(errno)) break;
            fprintf(stderr, "procfs-bench: read %s\n", path);
            close(fd);
            fail(21);
        }
    }
    close(fd);
}

static void read_tasks(const char *pid)
{
    char path[600];  /* two d_name (256) plus the fixed text */
    struct dirent *entry;
    DIR *directory;

    snprintf(path, sizeof(path), "/proc/%s/task", pid);
    directory = open_directory(path);
    if (directory == 0) {
        if (tolerated(errno)) return;
        fail(21);
    }
    while ((entry = readdir(directory)) != 0) {
        if (!numeric(entry->d_name)) continue;
        snprintf(path, sizeof(path), "/proc/%s/task/%s/stat", pid,
            entry->d_name);
        read_file(path);
    }
    closedir(directory);
}

static double cpu_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &now) != 0) fail(22);
    return (double)now.tv_sec * 1e3 + (double)now.tv_nsec / 1e6;
}

static double wall_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) fail(22);
    return (double)now.tv_sec * 1e3 + (double)now.tv_nsec / 1e6;
}

/* One pass; returns the number of pids /proc listed. */
static int pass(void)
{
    static const char *const files[] = { "stat", "statm", "status",
        "cmdline" };
    char path[600];  /* two d_name (256) plus the fixed text */
    struct dirent *entry;
    DIR *directory = open_directory("/proc");
    int pids = 0;
    unsigned i;

    if (directory == 0) fail(21);
    while ((entry = readdir(directory)) != 0) {
        if (!numeric(entry->d_name)) continue;
        ++pids;
        for (i = 0; i != sizeof(files) / sizeof(files[0]); ++i) {
            snprintf(path, sizeof(path), "/proc/%s/%s", entry->d_name,
                files[i]);
            read_file(path);
        }
        read_tasks(entry->d_name);
    }
    closedir(directory);
    return pids;
}

/* Each child execs "/bin/sleep 300" (a separate Linuxemu process; the
   parent kills it, and 300 s bounds one a hung parent leaves).  A child
   that stays a fork image is not used: QNX's process manager takes
   seconds per query of a process sharing copy-on-write memory with many
   siblings (native pidin stalls the same way), which would measure QNX,
   not the emulator.  Waits up to 10 s for each child's cmdline to read
   "sleep". */
static pid_t spawn_sleep(void)
{
    pid_t child = fork();
    if (child < 0) fail(20);
    if (child == 0) {
        execl("/bin/sleep", "sleep", "300", (char *)0);
        _exit(127);
    }
    return child;
}

static void fork_children(int want)
{
    int first = child_count, i, tries, respawns;
    char path[64], text[16];

    while (child_count < want) children[child_count++] = spawn_sleep();
    for (i = first; i != child_count; ++i) {
        respawns = 0;
        for (tries = 0; ; ++tries) {
            int fd, status;
            ssize_t count = -1;
            struct timespec pause_time = { 0, 50000000L };
            snprintf(path, sizeof(path), "/proc/%d/cmdline",
                (int)children[i]);
            fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                count = read(fd, text, sizeof(text));
                close(fd);
            }
            if (count >= 6 && memcmp(text, "sleep", 6) == 0) break;
            /* An exec that failed (the child exited): logged and forked
               again, at most twice per child. */
            if (waitpid(children[i], &status, WNOHANG) == children[i]) {
                fprintf(stderr, "procfs-bench: child %d exited (status "
                    "0x%x) before its exec showed; forking again\n",
                    (int)children[i], status);
                if (++respawns > 2) fail_plain(20);
                children[i] = spawn_sleep();
                tries = 0;
                continue;
            }
            if (tries == 200) fail_plain(20);
            nanosleep(&pause_time, 0);
        }
    }
}

/* htop's other per-refresh reads that count processes: /proc/stat (its
   procs_running) and /proc/loadavg, once each.  stat comes first, as in
   htop's refresh, where the last listing may be over 2 s old; loadavg
   then reuses the set that read stored. */
static void segment(void)
{
    read_file("/proc/stat");
    read_file("/proc/loadavg");
}

/* Runs PASSES passes with want children; *pids is the fewest pids a pass
   listed and *segment_average the average segment() in ms.  Returns the
   average pass in ms. */
static double phase(int want, int *pids, double *worst,
    double *segment_average)
{
    double total = 0.0, segment_total = 0.0;
    int i;

    alarm(getenv("PROCFS_BENCH_NOALARM") != 0 ? 0 : 60);
    fork_children(want);
    *pids = -1;
    *worst = 0.0;
    for (i = 0; i != PASSES; ++i) {
        double start = cpu_ms(), wall, spent, segment_spent;
        int listed;
        segment();
        segment_spent = cpu_ms() - start;
        segment_total += segment_spent;
        start = cpu_ms();
        wall = wall_ms();
        listed = pass();
        spent = cpu_ms() - start;
        wall = wall_ms() - wall;
        total += spent;
        if (spent > *worst) *worst = spent;
        if (*pids < 0 || listed < *pids) *pids = listed;
        if (getenv("PROCFS_BENCH_VERBOSE") != 0)
            fprintf(stderr, "procfs-bench: children=%d pass=%d pids=%d "
                "cpu_ms=%.1f wall_ms=%.1f segment_ms=%.1f\n", want, i,
                listed, spent, wall, segment_spent);
    }
    *segment_average = segment_total / PASSES;
    return total / PASSES;
}

int main(void)
{
    double average20, worst20, average60, worst60, per20, per60;
    double segment20, segment60, all20, all60;
    int pids20, pids60;

    signal(SIGALRM, on_alarm);
    average20 = phase(20, &pids20, &worst20, &segment20);
    per20 = average20 / (pids20 > 0 ? pids20 : 1);
    all20 = (average20 + segment20) / (pids20 > 0 ? pids20 : 1);
    printf("procfs-bench: children=20 pids=%d avg_ms=%.1f worst_ms=%.1f "
        "per_pid_ms=%.2f segment_ms=%.1f refresh_ms=%.1f\n", pids20,
        average20, worst20, per20, segment20, average20 + segment20);
    fflush(stdout);
    average60 = phase(60, &pids60, &worst60, &segment60);
    per60 = average60 / (pids60 > 0 ? pids60 : 1);
    all60 = (average60 + segment60) / (pids60 > 0 ? pids60 : 1);
    printf("procfs-bench: children=60 pids=%d avg_ms=%.1f worst_ms=%.1f "
        "per_pid_ms=%.2f ratio=%.2f segment_ms=%.1f refresh_ms=%.1f "
        "refresh_ratio=%.2f\n", pids60, average60, worst60, per60,
        per20 > 0.0 ? per60 / per20 : 0.0, segment60,
        average60 + segment60, all20 > 0.0 ? all60 / all20 : 0.0);
    fflush(stdout);
    if (average20 > 250.0 || pids20 < 20) fail_plain(10);
    if (pids60 < 60 || per60 > 1.5 * per20) fail_plain(11);
    if (average20 + segment20 > 300.0 || all60 > 1.5 * all20)
        fail_plain(12);
    kill_children();
    return 0;
}
