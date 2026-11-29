/*
 * The /proc system files (Phase 5 part 1, task 4): cpuinfo, meminfo, stat,
 * uptime, version, loadavg, mounts, the random uuid, pid_max and
 * overcommit_memory (guest fixture, musl).  Checks test formats and
 * ranges only, never the values of one device.
 *
 * Checks (the exit code is the check number; alarm(20) ends a hang):
 *   10 cpuinfo: N >= 1 processor blocks numbered 0..N-1, each with CPU
 *      implementer 0x, CPU architecture: 7, CPU part 0x and Features
 *      holding "half thumb"; one Hardware line, after the last block
 *   11 meminfo: MemTotal, MemFree, MemAvailable first, in %8llu kB;
 *      MemTotal within 1 MiB of sysinfo; SwapTotal/SwapFree 0; Buffers,
 *      Cached, Shmem, SReclaimable present
 *   12 stat: "cpu " plus 10 integers; exactly N cpuK lines; btime within
 *      2 s of time - uptime; intr, ctxt, processes, procs_running and
 *      procs_blocked present
 *   13 stat under load: with a child spinning for 1.5 s, the busy (user)
 *      delta summed over all CPUs is >= 100 ticks and the user+idle delta
 *      over all CPUs is 150*N +- 15%
 *   14 uptime: first value within 2 s of sysinfo; 0 <= second <= N*first+1
 *   15 with a sleeping child, loadavg is "0.00 0.00 0.00 R/T L\n" with
 *      1 <= R <= T, T >= 2 and at least the number of pids a /proc listing
 *      just before gave, and L one of them
 *   16 uuid: two reads, 36 chars + \n, lowercase hex 8-4-4-4-12, version 4,
 *      variant 89ab, different
 *   17 pid_max "32768\n" (Phase 6 part 1); overcommit_memory "2\n"
 *   18 mounts: first line mounts "/" with a source and a type; proc, sysfs
 *      and devpts lines; getmntent on a symlink to /proc/mounts gives the
 *      same first entry
 *   19 version equals uname
 *   20 stat: procs_running is at least 1 and at most loadavg's T
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mntent.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void fail(int check)
{
    fprintf(stderr, "procfs-system: check %d failed (errno %d)\n", check,
        errno);
    exit(check);
}

/* Failure that is not an errno. */
static void fail_plain(int check)
{
    errno = 0;
    fail(check);
}

static int slurp(const char *path, char *buffer, size_t size)
{
    int fd = open(path, O_RDONLY);
    size_t used = 0;
    if (fd < 0) return -1;
    for (;;) {
        ssize_t count;
        if (used + 1 >= size) { close(fd); errno = EFBIG; return -1; }
        count = read(fd, buffer + used, size - used - 1);
        if (count < 0) { close(fd); return -1; }
        if (count == 0) break;
        used += (size_t)count;
    }
    close(fd);
    buffer[used] = '\0';
    return (int)used;
}

/* Number of lines starting with prefix. */
static int count_lines(const char *body, const char *prefix)
{
    size_t length = strlen(prefix);
    int count = 0;
    const char *line = body;
    while (line && *line) {
        if (strncmp(line, prefix, length) == 0) ++count;
        line = strchr(line, '\n');
        if (line) ++line;
    }
    return count;
}

static int has_line(const char *body, const char *prefix)
{
    return count_lines(body, prefix) > 0;
}

struct cpu_times { unsigned long long user, idle; };

/* Sums the "cpuK" lines of a stat text; returns how many there are. */
static int sum_cpus(const char *body, struct cpu_times *total)
{
    const char *line = body;
    int cpus = 0;
    total->user = total->idle = 0;
    while (line && *line) {
        unsigned index;
        unsigned long long v[4];
        if (line[0] == 'c' && line[1] == 'p' && line[2] == 'u' &&
                line[3] >= '0' && line[3] <= '9' &&
                sscanf(line, "cpu%u %llu %llu %llu %llu", &index, &v[0], &v[1],
                &v[2], &v[3]) == 5) {
            total->user += v[0];
            total->idle += v[3];
            ++cpus;
        }
        line = strchr(line, '\n');
        if (line) ++line;
    }
    return cpus;
}

static int cpu_count;
static char body[16384];

static void check_cpuinfo(void)
{
    int k, blocks;
    char needle[32];
    const char *features, *hardware, *last;
    if (slurp("/proc/cpuinfo", body, sizeof(body)) < 0) fail(10);
    blocks = count_lines(body, "processor\t: ");
    if (blocks < 1) fail_plain(10);
    cpu_count = blocks;
    for (k = 0; k != blocks; ++k) {
        snprintf(needle, sizeof(needle), "processor\t: %d\n", k);
        if (strstr(body, needle) == 0) fail_plain(10);
    }
    if (count_lines(body, "CPU implementer\t: 0x") != blocks ||
            count_lines(body, "CPU architecture: 7") != blocks ||
            count_lines(body, "CPU part\t: 0x") != blocks ||
            count_lines(body, "Features\t:") != blocks ||
            count_lines(body, "Hardware\t:") != 1)
        fail_plain(10);
    features = body;
    while ((features = strstr(features, "Features\t:")) != 0) {
        const char *end = strchr(features, '\n');
        char line[256];
        size_t n = end ? (size_t)(end - features) : strlen(features);
        if (n >= sizeof(line)) n = sizeof(line) - 1;
        memcpy(line, features, n);
        line[n] = '\0';
        if (strstr(line, "half thumb") == 0) fail_plain(10);
        features += n;
    }
    hardware = strstr(body, "Hardware\t:");
    last = body;
    for (k = 0; k != blocks; ++k) {
        last = strstr(last, "processor\t: ");
        if (!last) fail_plain(10);
        ++last;
    }
    if (hardware < last) fail_plain(10);
}

static void check_meminfo(const struct sysinfo *info)
{
    unsigned long long total, free_kb, avail, swap_total = 1, swap_free = 1;
    const char *second, *third, *p, *q;
    char expect[64];
    if (slurp("/proc/meminfo", body, sizeof(body)) < 0) fail(11);
    if (sscanf(body, "MemTotal: %llu kB\n", &total) != 1) fail_plain(11);
    second = strchr(body, '\n');
    if (!second) fail_plain(11);
    ++second;
    if (sscanf(second, "MemFree: %llu kB\n", &free_kb) != 1) fail_plain(11);
    third = strchr(second, '\n');
    if (!third) fail_plain(11);
    ++third;
    if (sscanf(third, "MemAvailable: %llu kB\n", &avail) != 1) fail_plain(11);
    /* the line is "MemTotal:", padding, then the %8llu field and " kB" */
    {
        const char *line_end = strchr(body, '\n');
        size_t length;
        snprintf(expect, sizeof(expect), "%8llu kB", total);
        length = strlen(expect);
        if ((size_t)(line_end - body) < length ||
                strncmp(line_end - length, expect, length) != 0)
            fail_plain(11);
    }
    {
        unsigned long long bytes = total * 1024ull;
        unsigned long long sys = (unsigned long long)info->totalram *
            info->mem_unit;
        unsigned long long diff = bytes > sys ? bytes - sys : sys - bytes;
        if (diff > 1048576ull) fail_plain(11);
    }
    if (free_kb > total || avail > total) fail_plain(11);
    p = strstr(body, "\nSwapTotal:");
    q = strstr(body, "\nSwapFree:");
    if (!p || !q || sscanf(p, "\nSwapTotal: %llu kB", &swap_total) != 1 ||
            sscanf(q, "\nSwapFree: %llu kB", &swap_free) != 1 ||
            swap_total != 0 || swap_free != 0)
        fail_plain(11);
    if (!has_line(body, "Buffers:") || !has_line(body, "Cached:") ||
            !has_line(body, "Shmem:") || !has_line(body, "SReclaimable:"))
        fail_plain(11);
}

static void check_stat(const struct sysinfo *info)
{
    unsigned long long v[10], btime;
    long long difference;
    const char *p;
    struct cpu_times t;
    if (slurp("/proc/stat", body, sizeof(body)) < 0) fail(12);
    if (strncmp(body, "cpu ", 4) != 0 ||
            sscanf(body, "cpu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7],
                &v[8], &v[9]) != 10)
        fail_plain(12);
    if (sum_cpus(body, &t) != cpu_count) fail_plain(12);
    p = strstr(body, "\nbtime ");
    if (!p || sscanf(p, "\nbtime %llu", &btime) != 1) fail_plain(12);
    difference = (long long)btime - ((long long)time(0) - info->uptime);
    if (difference < -2 || difference > 2) fail_plain(12);
    if (!has_line(body, "intr ") || !has_line(body, "ctxt ") ||
            !has_line(body, "processes ") ||
            !has_line(body, "procs_running ") ||
            !has_line(body, "procs_blocked "))
        fail_plain(12);
}

static void check_stat_load(void)
{
    struct cpu_times a, b;
    struct timespec pause = { 1, 500000000L };
    struct timespec brief = { 0, 100000000L };
    pid_t child = fork();
    unsigned long long busy, total;
    if (child < 0) fail(13);
    if (child == 0) {
        alarm(10);
        for (;;) { }
    }
    nanosleep(&brief, 0);
    if (slurp("/proc/stat", body, sizeof(body)) < 0) fail(13);
    if (sum_cpus(body, &a) != cpu_count) fail_plain(13);
    nanosleep(&pause, 0);
    if (slurp("/proc/stat", body, sizeof(body)) < 0) fail(13);
    kill(child, SIGKILL);
    waitpid(child, 0, 0);
    if (sum_cpus(body, &b) != cpu_count) fail_plain(13);
    if (b.user < a.user || b.idle < a.idle) fail_plain(13);
    busy = b.user - a.user;
    total = busy + (b.idle - a.idle);
    fprintf(stderr, "procfs-system: busy=%llu total=%llu cpus=%d\n", busy,
        total, cpu_count);
    if (busy < 100) fail_plain(13);
    if ((double)total < 150.0 * cpu_count * 0.85 ||
            (double)total > 150.0 * cpu_count * 1.15)
        fail_plain(13);
}

static void check_uptime(struct sysinfo *info)
{
    double first, second;
    if (slurp("/proc/uptime", body, sizeof(body)) < 0) fail(14);
    if (sysinfo(info) != 0) fail(14);
    if (sscanf(body, "%lf %lf\n", &first, &second) != 2) fail_plain(14);
    if (first < (double)info->uptime - 2.0 ||
            first > (double)info->uptime + 2.0 || second < 0.0 ||
            second > cpu_count * first + 1.0)
        fail_plain(14);
}

/* A run of digits at *p (advanced past it) into *value: 1, or 0 when
   there is none. */
static int digits(const char **p, unsigned long *value)
{
    const char *s = *p;
    *value = 0;
    if (*s < '0' || *s > '9') return 0;
    while (*s >= '0' && *s <= '9')
        *value = *value * 10 + (unsigned long)(*s++ - '0');
    *p = s;
    return 1;
}

static unsigned long listed_pids[4096];

static void check_loadavg(void)
{
    unsigned long running, total, last, procs = 0, value;
    size_t listed = 0, i;
    int found = 0;
    const char *p;
    struct dirent *entry;
    DIR *directory;
    /* A sleeping child: another visible process, so T is at least 2. */
    pid_t child = fork();

    if (child < 0) fail(15);
    if (child == 0) {
        alarm(20);
        for (;;) pause();
    }
    /* The listing stores the visible set; loadavg reuses it (< 2 s). */
    directory = opendir("/proc");
    if (directory == 0) fail(15);
    while ((entry = readdir(directory)) != 0) {
        p = entry->d_name;
        if (*p == '0' || !digits(&p, &value) || *p != '\0') continue;
        if (listed == sizeof(listed_pids) / sizeof(listed_pids[0]))
            fail_plain(15);
        listed_pids[listed++] = value;
    }
    closedir(directory);
    if (slurp("/proc/loadavg", body, sizeof(body)) < 0) fail(15);
    p = body + 15;
    if (strncmp(body, "0.00 0.00 0.00 ", 15) != 0 ||
            !digits(&p, &running) || *p++ != '/' ||
            !digits(&p, &total) || *p++ != ' ' ||
            !digits(&p, &last) || *p++ != '\n' || *p != '\0')
        fail_plain(15);
    for (i = 0; i != listed; ++i)
        if (listed_pids[i] == last) found = 1;
    fprintf(stderr, "procfs-system: loadavg %lu/%lu %lu, %zu listed\n",
        running, total, last, listed);
    if (running < 1 || running > total || total < listed || total < 2 ||
            !found)
        fail_plain(15);
    /* procs_running is the same R: at least the reader, at most T. */
    if (slurp("/proc/stat", body, sizeof(body)) < 0) fail(20);
    p = strstr(body, "\nprocs_running ");
    if (p == 0) fail_plain(20);
    p += 15;
    if (!digits(&p, &procs) || *p != '\n' || procs < 1 || procs > total)
        fail_plain(20);
    kill(child, SIGKILL);
    waitpid(child, 0, 0);
}

static void check_uuid(void)
{
    char first[64], second[64];
    int n, i;
    n = slurp("/proc/sys/kernel/random/uuid", first, sizeof(first));
    if (n != 37) { if (n < 0) fail(16); fail_plain(16); }
    if (slurp("/proc/sys/kernel/random/uuid", second, sizeof(second)) != 37)
        fail_plain(16);
    for (i = 0; i != 36; ++i) {
        char c = first[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') fail_plain(16);
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            fail_plain(16);
        }
    }
    if (first[36] != '\n' || first[14] != '4' ||
            strchr("89ab", first[19]) == 0 || second[14] != '4' ||
            strchr("89ab", second[19]) == 0 ||
            memcmp(first, second, 36) == 0)
        fail_plain(16);
}

static void check_constants(void)
{
    if (slurp("/proc/sys/kernel/pid_max", body, sizeof(body)) < 0 ||
            strcmp(body, "32768\n") != 0)
        fail_plain(17);
    if (slurp("/proc/sys/vm/overcommit_memory", body, sizeof(body)) < 0 ||
            strcmp(body, "2\n") != 0)
        fail_plain(17);
}

static void check_mounts(void)
{
    char source[256], type[64], mount[256];
    char first_dir[256], first_fsname[256], first_type[64];
    struct mntent *entry;
    FILE *table;
    if (slurp("/proc/mounts", body, sizeof(body)) < 0) fail(18);
    if (sscanf(body, "%255s %255s %63s ", source, mount, type) != 3 ||
            strcmp(mount, "/") != 0)
        fail_plain(18);
    if (!has_line(body, "proc /proc proc ") ||
            !has_line(body, "sysfs /sys sysfs ") ||
            !has_line(body, "devpts /dev/pts devpts "))
        fail_plain(18);
    /* The installed rootfs's /etc/mtab links to /proc/mounts; the
       fixture's may not, so a link of our own stands in. */
    unlink("/tmp/procfs-system-mtab");
    if (symlink("/proc/mounts", "/tmp/procfs-system-mtab") != 0) fail(18);
    table = setmntent("/tmp/procfs-system-mtab", "r");
    if (table == 0) {
        int saved = errno;
        unlink("/tmp/procfs-system-mtab");
        errno = saved;
        fail(18);
    }
    entry = getmntent(table);
    if (entry == 0) {
        unlink("/tmp/procfs-system-mtab");
        fail_plain(18);
    }
    snprintf(first_dir, sizeof(first_dir), "%s", entry->mnt_dir);
    snprintf(first_fsname, sizeof(first_fsname), "%s", entry->mnt_fsname);
    snprintf(first_type, sizeof(first_type), "%s", entry->mnt_type);
    endmntent(table);
    unlink("/tmp/procfs-system-mtab");
    if (strcmp(first_dir, mount) != 0 || strcmp(first_fsname, source) != 0 ||
            strcmp(first_type, type) != 0)
        fail_plain(18);
}

static void check_version(void)
{
    struct utsname name;
    char expect[512];
    if (uname(&name) != 0) fail(19);
    snprintf(expect, sizeof(expect), "Linux version %s (", name.release);
    if (slurp("/proc/version", body, sizeof(body)) < 0) fail(19);
    if (strncmp(body, expect, strlen(expect)) != 0 ||
            strstr(body, name.version) == 0 ||
            body[strlen(body) - 1] != '\n')
        fail_plain(19);
}

int main(void)
{
    struct sysinfo info;
    alarm(20);
    if (sysinfo(&info) != 0) fail(10);
    check_cpuinfo();
    check_meminfo(&info);
    check_stat(&info);
    check_stat_load();
    check_uptime(&info);
    check_loadavg();
    check_uuid();
    check_constants();
    check_mounts();
    check_version();
    return 0;
}
