/*
 * The process's own /proc (Phase 5 part 2, Tasks 2 and 3): /proc/self,
 * /proc/thread-self, /proc/<pid> and its exe and cwd links, symlink
 * semantics, the procfs refusals of bind and rename, and the per-process
 * files cmdline, environ, comm, status, stat, statm, oom_score_adj and
 * task/ (guest fixture, musl).
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(20) ends a hang):
 *   10 readlink("/proc/self") is getpid() as text; readlink of
 *      /proc/thread-self is "<pid>/task/<gettid>"
 *   11 lstat("/proc/self") is an S_IFLNK 0777 link of st_size the
 *      target's length; stat("/proc/self") is a 0555 directory owned by
 *      the caller's euid/egid
 *   12 /proc lists self, thread-self and <pid>, and not a second thread's
 *      tid
 *   13 the second thread's tid: stat("/proc/<tid>") and
 *      stat("/proc/<pid>/task/<tid>") are directories; in that thread,
 *      readlink("/proc/thread-self") is "<pid>/task/<tid>"
 *   14 readlink("/proc/self/exe") and readlink("/proc/<pid>/exe") are
 *      argv[0] (this fixture's guest path); stat("/proc/self/exe") is that
 *      file (same st_ino); lstat is a link of st_size strlen(argv[0])
 *   15 readlink("/proc/self/cwd") follows chdir("/tmp"); a file opens
 *      through /proc/self/cwd/<name>
 *   16 open("/proc/self/exe", O_RDONLY|O_NOFOLLOW) fails ELOOP; without
 *      O_NOFOLLOW it opens the ELF image; O_PATH|O_NOFOLLOW opens the link
 *      itself (fstat S_IFLNK)
 *   17 chdir("/proc/self"): getcwd is "/proc/<pid>", and a relative
 *      readlink("exe") is argv[0]
 *   18 bind of an AF_UNIX socket to /proc/version fails EADDRINUSE
 *   19 rename("/tmp/...", "/proc/version") fails EXDEV, and so does
 *      rename("/proc/version", "/tmp/...")
 *   20 readlink of a non-link (/proc, /proc/version, /proc/<pid>) fails
 *      EINVAL; of a missing /proc/self/nothing ENOENT
 *   21 a #!/bin/sh script running "readlink /proc/self/exe" prints the
 *      interpreter (busybox), not the script
 *   23 cmdline is argv joined by NULs; after argv[0] is overwritten in
 *      place, cmdline shows the new bytes
 *   24 comm is PR_GET_NAME plus "\n"; writing "renamed" to it makes
 *      PR_GET_NAME "renamed"
 *   25 modes: cmdline, status, stat, statm 0444, environ 0400, comm and
 *      oom_score_adj 0644 (regular, owned by euid/egid), task 0555;
 *      oom_score_adj opens O_WRONLY and comm O_RDWR, cmdline O_WRONLY fails
 *      EACCES; access(W_OK) works on comm and fails EACCES on status
 *   26 status: the keys in Linux 5.15's order (the pinned list), Name is
 *      the comm, Pid and Tgid getpid(), PPid getppid(), Uid four times
 *      getuid() (Gid getgid()), NoNewPrivs 0 and then 1 after
 *      prctl(PR_SET_NO_NEW_PRIVS)
 *   27 with 2 named threads started (blocked in read): status Threads 3
 *      (1 before), stat field 20 is 3, task/ lists exactly the 3 tids,
 *      task/<tid>/comm is each thread's own name, task/<worker>/stat is
 *      state S and the caller's own task/<tid>/stat state R
 *   28 VmRSS > 0 and grows by 3 MiB or more after mapping and touching
 *      4 MiB; statm is 7 integers whose resident * page size is VmRSS
 *      (within 512 kB)
 *   29 stat: with comm "a b) c" written through comm, stat is "(a b) c)"
 *      plus 50 more fields (52 in all); field 1 getpid(), 3 R, 4
 *      getppid(), 5 getpgrp(), 6 getsid(0) (only nonzero while
 *      Linuxemu has no getsid: ENOSYS); fields 14+15 grow after a 0.5 s
 *      busy loop; field 22 (starttime) <= uptime ticks; field 23 (vsize)
 *      >= field 24 (rss) pages, which is > 0; field 27 (endcode) > 26
 *      (startcode); 28 (startstack) nonzero; fields 48..51 (arg_start/end,
 *      env_start/end) are ordered, arg_end == env_start, and arg_start is
 *      argv[0]
 *   30 oom_score_adj reads "0\n"; writing "500" reads back "500\n";
 *      "1001" and "abc" fail EINVAL; a negative value fails EACCES when not
 *      root
 *   31 a fork child reads oom_score_adj "500\n"
 *   32 an exec'd child with a 64 KiB argv reads all of it from cmdline
 *   33 its environ holds PROCFS_SELF_MARK set before the exec and no
 *      LINUXEMU_ variable
 *   34 its oom_score_adj is still "500\n"; an O_WRONLY oom_score_adj fd
 *      carried across the exec writes "0" and fails read with EBADF
 *   35 after it unmaps a page in the middle of its argv strings, cmdline
 *      reads (no fault) exactly the bytes below the hole
 *   36 /proc/self/cmdline opened before fork and made fd 0 (as a shell
 *      redirects for an external command): a child that execs this
 *      fixture reads the parent's cmdline from its stdin
 *   37 the same fd read in a fork child (no exec) after lseek(0) gives the
 *      parent's cmdline
 *   38 a write in a fork child to the parent's oom_score_adj fd fails
 *      EACCES (since Phase 5 part 3 the binding is live, and another
 *      process's files are never written)
 *   22 (last, it execs) execve("/proc/self/exe", ["x", "again"]) runs this
 *      fixture again, whose /proc/self/exe is still its guest path
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define EXE_VARIABLE "PROCFS_SELF_EXE"

static void fail(int check)
{
    fprintf(stderr, "procfs-self: check %d failed (errno %d)\n", check,
        errno);
    exit(check);
}

static int expect_errno(int result, int error)
{
    return result == -1 && errno == error;
}

static long own_tid(void)
{
    return syscall(SYS_gettid);
}

/* readlink into text, NUL-terminated; 1 when it equals expected. */
static int link_is(const char *path, const char *expected)
{
    char text[4096];
    ssize_t length = readlink(path, text, sizeof(text) - 1);
    if (length < 0) return 0;
    text[length] = '\0';
    errno = 0;
    if (strcmp(text, expected) == 0) return 1;
    fprintf(stderr, "procfs-self: %s -> \"%s\", expected \"%s\"\n", path,
        text, expected);
    return 0;
}

/* 1 when directory path lists name. */
static int lists(const char *path, const char *name)
{
    DIR *directory = opendir(path);
    struct dirent *entry;
    int found = 0;
    if (directory == 0) return -1;
    while ((entry = readdir(directory)) != 0)
        if (strcmp(entry->d_name, name) == 0) found = 1;
    closedir(directory);
    return found;
}

struct second_thread {
    int ready[2], release[2];
    long tid;
    int thread_self_ok;
};

static void *second_main(void *argument)
{
    struct second_thread *second = argument;
    char expected[64], byte = 0;
    second->tid = own_tid();
    snprintf(expected, sizeof(expected), "%d/task/%ld", (int)getpid(),
        second->tid);
    second->thread_self_ok = link_is("/proc/thread-self", expected);
    if (write(second->ready[1], &byte, 1) != 1) return 0;
    if (read(second->release[0], &byte, 1) != 1) return 0;
    return 0;
}

static void check_threads(void)
{
    struct second_thread second;
    pthread_t thread;
    char path[64], name[32];
    struct stat status;
    char byte = 0;

    memset(&second, 0, sizeof(second));
    if (pipe(second.ready) != 0 || pipe(second.release) != 0) fail(12);
    if (pthread_create(&thread, 0, second_main, &second) != 0) fail(12);
    if (read(second.ready[0], &byte, 1) != 1) fail(12);

    /* 12 */
    snprintf(name, sizeof(name), "%d", (int)getpid());
    if (lists("/proc", "self") != 1 || lists("/proc", "thread-self") != 1 ||
            lists("/proc", name) != 1)
        fail(12);
    snprintf(name, sizeof(name), "%ld", second.tid);
    errno = 0;
    if (second.tid == (long)getpid() || lists("/proc", name) != 0) fail(12);

    /* 13 */
    snprintf(path, sizeof(path), "/proc/%ld", second.tid);
    if (stat(path, &status) != 0 || !S_ISDIR(status.st_mode)) fail(13);
    snprintf(path, sizeof(path), "/proc/%d/task/%ld", (int)getpid(),
        second.tid);
    if (stat(path, &status) != 0 || !S_ISDIR(status.st_mode)) fail(13);
    errno = 0;
    if (!second.thread_self_ok) fail(13);

    if (write(second.release[1], &byte, 1) != 1) fail(13);
    pthread_join(thread, 0);
}

/* 21: the script's output must name busybox, not the script. */
static void check_script(void)
{
    static const char script[] = "/tmp/procfs-self-script.sh";
    static const char text[] = "#!/bin/sh\nreadlink /proc/self/exe\n";
    char output[256];
    size_t used = 0;
    int fd, channel[2], status;
    pid_t child;

    fd = open(script, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0 || write(fd, text, sizeof(text) - 1) !=
            (ssize_t)(sizeof(text) - 1) || close(fd) != 0)
        fail(21);
    if (pipe(channel) != 0) fail(21);
    child = fork();
    if (child < 0) fail(21);
    if (child == 0) {
        char *arguments[] = { (char *)script, 0 };
        dup2(channel[1], 1);
        close(channel[0]);
        close(channel[1]);
        execv(script, arguments);
        _exit(127);
    }
    close(channel[1]);
    for (;;) {
        ssize_t count = read(channel[0], output + used,
            sizeof(output) - 1 - used);
        if (count <= 0) break;
        used += (size_t)count;
    }
    output[used] = '\0';
    close(channel[0]);
    unlink(script);
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 0) {
        errno = 0;
        fail(21);
    }
    errno = 0;
    if (used < 9 || strcmp(output + used - 8, "busybox\n") != 0 ||
            strstr(output, "procfs-self-script") != 0) {
        fprintf(stderr, "procfs-self: script printed \"%s\"\n", output);
        fail(21);
    }
}

/* ---- Task 3: the per-process files ---- */

#define MARK "PROCFS_SELF_MARK=before-exec"
#define BIG_ARGUMENTS 64
#define BIG_LENGTH 1024

static char file_text[256 * 1024];

/* The whole of path (binary) into file_text, NUL-terminated after; its
   length or -1. */
static ssize_t read_file(const char *path)
{
    size_t used = 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    for (;;) {
        ssize_t count = read(fd, file_text + used,
            sizeof(file_text) - 1 - used);
        if (count < 0) {
            close(fd);
            return -1;
        }
        if (count == 0) break;
        used += (size_t)count;
        if (used == sizeof(file_text) - 1) break;
    }
    close(fd);
    file_text[used] = '\0';
    return (ssize_t)used;
}

static int write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    ssize_t count;
    if (fd < 0) return -1;
    count = write(fd, text, strlen(text));
    close(fd);
    return count == (ssize_t)strlen(text) ? 0 : -1;
}

/* 1 when file_text[0..length) is argv[0..argc) each followed by a NUL. */
static int is_argv(ssize_t length, int argc, char **argv)
{
    size_t at = 0;
    int i;
    for (i = 0; i != argc; ++i) {
        size_t size = strlen(argv[i]) + 1;
        if (at + size > (size_t)length ||
                memcmp(file_text + at, argv[i], size) != 0)
            return 0;
        at += size;
    }
    return at == (size_t)length;
}

/* The value after "key:\t" in status text, as a number; -1 if missing. */
static long status_value(const char *text, const char *key)
{
    char needle[64];
    const char *at;
    snprintf(needle, sizeof(needle), "\n%s:\t", key);
    at = strstr(text, needle);
    if (at == 0) {
        size_t length = strlen(needle) - 1;
        if (strncmp(text, needle + 1, length) != 0) return -1;
        at = text - 1;
    }
    return strtol(at + strlen(needle), 0, 10);
}

static long read_status(const char *key)
{
    if (read_file("/proc/self/status") <= 0) return -1;
    return status_value(file_text, key);
}

/* stat's fields, split: fields[0] is the pid, fields[1] the comm without
   its parentheses (cut at the last ')'), the rest each one field.  The
   count, or -1. */
static int split_stat(const char *path, char *copy, size_t size,
    char *fields[64])
{
    ssize_t length;
    char *open_paren, *close_paren, *cursor;
    int count = 0;
    length = read_file(path);
    if (length <= 0 || (size_t)length >= size) return -1;
    memcpy(copy, file_text, (size_t)length + 1);
    open_paren = strchr(copy, '(');
    close_paren = strrchr(copy, ')');
    if (open_paren == 0 || close_paren == 0 || open_paren == copy ||
            open_paren[-1] != ' ' || close_paren[1] != ' ')
        return -1;
    open_paren[-1] = '\0';
    *close_paren = '\0';
    fields[count++] = copy;
    fields[count++] = open_paren + 1;
    cursor = close_paren + 2;
    if (copy[length - 1] != '\n') return -1;
    copy[length - 1] = '\0';
    while (*cursor != '\0' && count < 64) {
        fields[count++] = cursor;
        cursor = strchr(cursor, ' ');
        if (cursor == 0) break;
        *cursor++ = '\0';
    }
    return count;
}

static unsigned long long field_number(char *fields[64], int number)
{
    return strtoull(fields[number - 1], 0, 10);
}

static void check_cmdline(int argc, char **argv)
{
    ssize_t length;
    char saved;

    /* 23 */
    length = read_file("/proc/self/cmdline");
    if (length <= 0) fail(23);
    errno = 0;
    if (!is_argv(length, argc, argv)) fail(23);
    saved = argv[0][1];
    argv[0][1] = 'Q';
    length = read_file("/proc/self/cmdline");
    argv[0][1] = saved;
    if (length <= 0) fail(23);
    errno = 0;
    if (file_text[1] != 'Q' || file_text[0] != '/') fail(23);
}

static void check_comm(void)
{
    char name[17];

    /* 24 */
    memset(name, 0, sizeof(name));
    if (prctl(PR_GET_NAME, name) != 0) fail(24);
    if (read_file("/proc/self/comm") <= 0) fail(24);
    errno = 0;
    if (strlen(file_text) != strlen(name) + 1 ||
            strncmp(file_text, name, strlen(name)) != 0 ||
            file_text[strlen(name)] != '\n')
        fail(24);
    if (write_file("/proc/self/comm", "renamed") != 0) fail(24);
    memset(name, 0, sizeof(name));
    if (prctl(PR_GET_NAME, name) != 0) fail(24);
    errno = 0;
    if (strcmp(name, "renamed") != 0) fail(24);
    if (read_file("/proc/self/comm") <= 0) fail(24);
    errno = 0;
    if (strcmp(file_text, "renamed\n") != 0) fail(24);
}

static int mode_is(const char *path, mode_t type, mode_t mode)
{
    struct stat status;
    if (stat(path, &status) != 0) return 0;
    if ((status.st_mode & S_IFMT) == type &&
            (status.st_mode & 07777) == mode &&
            status.st_uid == geteuid() && status.st_gid == getegid())
        return 1;
    fprintf(stderr, "procfs-self: %s mode 0%o\n", path,
        (unsigned)status.st_mode);
    errno = 0;
    return 0;
}

static void check_modes(void)
{
    int fd;

    /* 25 */
    if (!mode_is("/proc/self/cmdline", S_IFREG, 0444) ||
            !mode_is("/proc/self/status", S_IFREG, 0444) ||
            !mode_is("/proc/self/stat", S_IFREG, 0444) ||
            !mode_is("/proc/self/statm", S_IFREG, 0444) ||
            !mode_is("/proc/self/environ", S_IFREG, 0400) ||
            !mode_is("/proc/self/comm", S_IFREG, 0644) ||
            !mode_is("/proc/self/oom_score_adj", S_IFREG, 0644) ||
            !mode_is("/proc/self/task", S_IFDIR, 0555))
        fail(25);
    fd = open("/proc/self/oom_score_adj", O_WRONLY);
    if (fd < 0) fail(25);
    close(fd);
    fd = open("/proc/self/comm", O_RDWR);
    if (fd < 0) fail(25);
    close(fd);
    if (!expect_errno(open("/proc/self/cmdline", O_WRONLY), EACCES)) fail(25);
    if (access("/proc/self/comm", W_OK) != 0) fail(25);
    if (!expect_errno(access("/proc/self/status", W_OK), EACCES)) fail(25);
}

static const char *const status_keys[] = {
    "Name", "State", "Tgid", "Ngid", "Pid", "PPid", "TracerPid", "Uid",
    "Gid", "FDSize", "Groups", "VmPeak", "VmSize", "VmLck", "VmPin",
    "VmHWM", "VmRSS", "RssAnon", "RssFile", "RssShmem", "VmData", "VmStk",
    "VmExe", "VmLib", "VmPTE", "VmSwap", "Threads", "SigQ", "SigPnd",
    "ShdPnd", "SigBlk", "SigIgn", "SigCgt", "CapInh", "CapPrm", "CapEff",
    "CapBnd", "CapAmb", "NoNewPrivs", "Seccomp", "Cpus_allowed",
    "Cpus_allowed_list", "voluntary_ctxt_switches",
    "nonvoluntary_ctxt_switches",
};

/* 1 when "Key:\tA\tA\tA\tA\n" with A = value. */
static int four_times(const char *text, const char *key, unsigned value)
{
    char expected[128];
    snprintf(expected, sizeof(expected), "\n%s:\t%u\t%u\t%u\t%u\n", key,
        value, value, value, value);
    return strstr(text, expected) != 0;
}

static void check_status(void)
{
    const char *line;
    size_t i, count = sizeof(status_keys) / sizeof(status_keys[0]);
    char name[17], expected[64];

    /* 26 */
    if (read_file("/proc/self/status") <= 0) fail(26);
    errno = 0;
    line = file_text;
    for (i = 0; i != count; ++i) {
        size_t length = strlen(status_keys[i]);
        if (strncmp(line, status_keys[i], length) != 0 ||
                line[length] != ':' || line[length + 1] != '\t') {
            fprintf(stderr, "procfs-self: status key %zu not %s\n", i,
                status_keys[i]);
            fail(26);
        }
        line = strchr(line, '\n');
        if (line == 0) fail(26);
        ++line;
    }
    if (*line != '\0') fail(26);
    memset(name, 0, sizeof(name));
    if (prctl(PR_GET_NAME, name) != 0) fail(26);
    errno = 0;
    snprintf(expected, sizeof(expected), "Name:\t%s\n", name);
    if (strncmp(file_text, expected, strlen(expected)) != 0 ||
            status_value(file_text, "Pid") != (long)getpid() ||
            status_value(file_text, "Tgid") != (long)getpid() ||
            status_value(file_text, "PPid") != (long)getppid() ||
            !four_times(file_text, "Uid", (unsigned)getuid()) ||
            !four_times(file_text, "Gid", (unsigned)getgid()) ||
            status_value(file_text, "NoNewPrivs") != 0)
        fail(26);
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) fail(26);
    errno = 0;
    if (read_status("NoNewPrivs") != 1) fail(26);
}

struct worker {
    const char *name;
    int ready[2], release[2];
    long tid;
};

static void *worker_main(void *argument)
{
    struct worker *worker = argument;
    char byte = 0;
    worker->tid = own_tid();
    prctl(PR_SET_NAME, worker->name);
    if (write(worker->ready[1], &byte, 1) != 1) return 0;
    if (read(worker->release[0], &byte, 1) != 1) return 0;
    return 0;
}

/* 1 when stat's state (field 3) of path is state. */
static int state_is(const char *path, char state)
{
    static char copy[4096];
    char *fields[64];
    if (split_stat(path, copy, sizeof(copy), fields) != 52) return 0;
    if (fields[2][0] == state && fields[2][1] == '\0') return 1;
    fprintf(stderr, "procfs-self: %s state %s\n", path, fields[2]);
    return 0;
}

static void check_tasks(void)
{
    static const char *const names[2] = { "worker-one", "worker-two" };
    struct worker workers[2];
    pthread_t threads[2];
    char path[96], expected[32], copy[4096], *fields[64];
    long tids[3];
    int i, seen[3] = { 0, 0, 0 }, total = 0;
    DIR *directory;
    struct dirent *entry;
    char byte = 0;

    /* 27 */
    if (read_status("Threads") != 1) fail(27);
    for (i = 0; i != 2; ++i) {
        workers[i].name = names[i];
        if (pipe(workers[i].ready) != 0 || pipe(workers[i].release) != 0 ||
                pthread_create(&threads[i], 0, worker_main,
                    &workers[i]) != 0 ||
                read(workers[i].ready[0], &byte, 1) != 1)
            fail(27);
    }
    usleep(100000);
    tids[0] = own_tid();
    tids[1] = workers[0].tid;
    tids[2] = workers[1].tid;
    errno = 0;
    if (read_status("Threads") != 3) fail(27);
    if (split_stat("/proc/self/stat", copy, sizeof(copy), fields) != 52 ||
            field_number(fields, 20) != 3)
        fail(27);
    directory = opendir("/proc/self/task");
    if (directory == 0) fail(27);
    while ((entry = readdir(directory)) != 0) {
        if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0)
            continue;
        ++total;
        for (i = 0; i != 3; ++i)
            if (strtol(entry->d_name, 0, 10) == tids[i]) ++seen[i];
    }
    closedir(directory);
    errno = 0;
    if (total != 3 || seen[0] != 1 || seen[1] != 1 || seen[2] != 1) {
        fprintf(stderr, "procfs-self: task/ lists %d entries\n", total);
        fail(27);
    }
    for (i = 0; i != 2; ++i) {
        snprintf(path, sizeof(path), "/proc/self/task/%ld/comm", tids[i + 1]);
        snprintf(expected, sizeof(expected), "%s\n", names[i]);
        if (read_file(path) <= 0) fail(27);
        errno = 0;
        if (strcmp(file_text, expected) != 0) fail(27);
        snprintf(path, sizeof(path), "/proc/self/task/%ld/stat", tids[i + 1]);
        if (!state_is(path, 'S')) fail(27);
    }
    snprintf(path, sizeof(path), "/proc/self/task/%ld/comm", tids[0]);
    if (read_file(path) <= 0) fail(27);
    errno = 0;
    if (strcmp(file_text, "renamed\n") != 0) fail(27);
    snprintf(path, sizeof(path), "/proc/self/task/%ld/stat", tids[0]);
    if (!state_is(path, 'R')) fail(27);
    for (i = 0; i != 2; ++i) {
        if (write(workers[i].release[1], &byte, 1) != 1) fail(27);
        pthread_join(threads[i], 0);
    }
}

static void check_memory(void)
{
    long before, after, page = sysconf(_SC_PAGESIZE);
    unsigned long values[7];
    char *memory;
    size_t i;
    int count;

    /* 28 */
    before = read_status("VmRSS");
    errno = 0;
    if (before <= 0) fail(28);
    memory = mmap(0, 4u << 20, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) fail(28);
    for (i = 0; i < (4u << 20); i += (size_t)page) memory[i] = 1;
    after = read_status("VmRSS");
    errno = 0;
    if (after < before + 3 * 1024) {
        fprintf(stderr, "procfs-self: VmRSS %ld -> %ld kB\n", before, after);
        fail(28);
    }
    if (read_file("/proc/self/statm") <= 0) fail(28);
    errno = 0;
    count = sscanf(file_text, "%lu %lu %lu %lu %lu %lu %lu", &values[0],
        &values[1], &values[2], &values[3], &values[4], &values[5],
        &values[6]);
    if (count != 7 || file_text[strlen(file_text) - 1] != '\n') fail(28);
    after = read_status("VmRSS");
    errno = 0;
    if (labs((long)(values[1] * (unsigned long)page / 1024) - after) > 512) {
        fprintf(stderr, "procfs-self: statm resident %lu, VmRSS %ld kB\n",
            values[1], after);
        fail(28);
    }
    munmap(memory, 4u << 20);
}

static double seconds_now(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static void check_stat(char **argv)
{
    static char copy[4096];
    char *fields[64];
    unsigned long long cpu_before, cpu_after;
    double start, uptime;
    volatile unsigned long spin = 0;
    long page = sysconf(_SC_PAGESIZE);

    /* 29 */
    if (write_file("/proc/self/comm", "a b) c") != 0) fail(29);
    if (split_stat("/proc/self/stat", copy, sizeof(copy), fields) != 52) {
        fprintf(stderr, "procfs-self: stat \"%s\"\n", file_text);
        fail(29);
    }
    if (write_file("/proc/self/comm", "renamed") != 0) fail(29);
    errno = 0;
    if (strcmp(fields[1], "a b) c") != 0 ||
            field_number(fields, 1) != (unsigned long long)getpid() ||
            strcmp(fields[2], "R") != 0 ||
            field_number(fields, 4) != (unsigned long long)getppid() ||
            field_number(fields, 5) != (unsigned long long)getpgrp() ||
            (getsid(0) >= 0 ?
                field_number(fields, 6) != (unsigned long long)getsid(0) :
                field_number(fields, 6) == 0)) {
        fprintf(stderr, "procfs-self: stat \"%s\", pid %d ppid %d pgrp %d "
            "sid %d\n", file_text, (int)getpid(), (int)getppid(),
            (int)getpgrp(), (int)getsid(0));
        fail(29);
    }
    if (split_stat("/proc/self/stat", copy, sizeof(copy), fields) != 52)
        fail(29);
    errno = 0;
    if (field_number(fields, 24) == 0 || field_number(fields, 23) <
            field_number(fields, 24) * (unsigned long long)page ||
            field_number(fields, 48) != (uintptr_t)argv[0] ||
            field_number(fields, 49) <= field_number(fields, 48) ||
            field_number(fields, 50) != field_number(fields, 49) ||
            field_number(fields, 51) <= field_number(fields, 50) ||
            field_number(fields, 28) == 0 ||
            field_number(fields, 27) <= field_number(fields, 26)) {
        fprintf(stderr, "procfs-self: stat \"%s\"\n", file_text);
        fail(29);
    }
    cpu_before = field_number(fields, 14) + field_number(fields, 15);
    start = seconds_now();
    while (seconds_now() - start < 0.5) ++spin;
    if (split_stat("/proc/self/stat", copy, sizeof(copy), fields) != 52)
        fail(29);
    cpu_after = field_number(fields, 14) + field_number(fields, 15);
    if (read_file("/proc/uptime") <= 0) fail(29);
    uptime = strtod(file_text, 0);
    errno = 0;
    if (cpu_after < cpu_before + 10 ||
            (double)field_number(fields, 22) > uptime * 100.0 + 1.0) {
        fprintf(stderr, "procfs-self: cpu %llu -> %llu, starttime %llu, "
            "uptime %.2f\n", cpu_before, cpu_after, field_number(fields, 22),
            uptime);
        fail(29);
    }
}

static void check_oom(void)
{
    int status;
    pid_t child;

    /* 30 */
    if (read_file("/proc/self/oom_score_adj") <= 0) fail(30);
    errno = 0;
    if (strcmp(file_text, "0\n") != 0) fail(30);
    if (write_file("/proc/self/oom_score_adj", "500") != 0) fail(30);
    if (read_file("/proc/self/oom_score_adj") <= 0) fail(30);
    errno = 0;
    if (strcmp(file_text, "500\n") != 0) fail(30);
    if (!expect_errno(write_file("/proc/self/oom_score_adj", "1001"),
                EINVAL) ||
            !expect_errno(write_file("/proc/self/oom_score_adj", "abc"),
                EINVAL))
        fail(30);
    if (geteuid() != 0 &&
            !expect_errno(write_file("/proc/self/oom_score_adj", "-5"),
                EACCES))
        fail(30);
    if (read_file("/proc/self/oom_score_adj") <= 0) fail(30);
    errno = 0;
    if (strcmp(file_text, "500\n") != 0) fail(30);

    /* 31 */
    child = fork();
    if (child < 0) fail(31);
    if (child == 0) {
        if (read_file("/proc/self/oom_score_adj") <= 0 ||
                strcmp(file_text, "500\n") != 0)
            _exit(31);
        _exit(0);
    }
    if (waitpid(child, &status, 0) != child) fail(31);
    errno = 0;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail(31);
}

/* The exec'd child of checks 32-34: argv[2] is an O_WRONLY oom_score_adj
   fd, then BIG_ARGUMENTS arguments of BIG_LENGTH - 1 bytes. */
static int child_main(int argc, char **argv)
{
    ssize_t length;
    size_t at;
    int fd = atoi(argv[2]);
    char byte;

    /* 32 */
    length = read_file("/proc/self/cmdline");
    if (argc != 3 + BIG_ARGUMENTS || length < BIG_ARGUMENTS * BIG_LENGTH ||
            !is_argv(length, argc, argv)) {
        fprintf(stderr, "procfs-self: child cmdline %zd bytes\n", length);
        return 32;
    }

    /* 33 */
    length = read_file("/proc/self/environ");
    if (length <= 0) return 33;
    {
        int marked = 0;
        for (at = 0; at < (size_t)length; at += strlen(file_text + at) + 1) {
            if (strcmp(file_text + at, MARK) == 0) marked = 1;
            if (strncmp(file_text + at, "LINUXEMU_", 9) == 0) return 33;
        }
        if (!marked || file_text[length - 1] != '\0') return 33;
    }

    /* 34 */
    if (read_file("/proc/self/oom_score_adj") <= 0 ||
            strcmp(file_text, "500\n") != 0) {
        fprintf(stderr, "procfs-self: child oom_score_adj \"%s\"\n",
            file_text);
        return 34;
    }
    if (write(fd, "0", 1) != 1 ||
            !expect_errno((int)read(fd, &byte, 1), EBADF)) {
        fprintf(stderr, "procfs-self: carried fd %d (errno %d)\n", fd,
            errno);
        return 34;
    }
    if (read_file("/proc/self/oom_score_adj") <= 0 ||
            strcmp(file_text, "0\n") != 0)
        return 34;

    /* 35 */
    {
        uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
        uintptr_t hole = ((uintptr_t)argv[3 + 10] + page - 1) & ~(page - 1);
        size_t below = (size_t)(hole - (uintptr_t)argv[0]);
        if (hole + page > (uintptr_t)argv[3 + 20]) return 35;
        if (munmap((void *)hole, (size_t)page) != 0) return 35;
        length = read_file("/proc/self/cmdline");
        if (length != (ssize_t)below ||
                memcmp(file_text, argv[0], below) != 0) {
            fprintf(stderr, "procfs-self: cmdline over a hole %zd bytes, "
                "expected %zu\n", length, below);
            return 35;
        }
    }
    return 0;
}

/* The exec'd child of check 36: stdin is the parent's /proc/<pid>/cmdline,
   which held argv[2] alone. */
static int stdin_main(char **argv)
{
    char text[4096];
    size_t used = 0, size = strlen(argv[2]) + 1;
    for (;;) {
        ssize_t count = read(0, text + used, sizeof(text) - used);
        if (count < 0) {
            fprintf(stderr, "procfs-self: stdin read (errno %d)\n", errno);
            return 36;
        }
        if (count == 0) break;
        used += (size_t)count;
        if (used == sizeof(text)) return 36;
    }
    if (used != size || memcmp(text, argv[2], size) != 0) {
        fprintf(stderr, "procfs-self: stdin held %zu bytes\n", used);
        return 36;
    }
    return 0;
}

/* 36 - 38: descriptors of the parent's /proc/<pid> in a child. */
static void check_inherited(int argc, char **argv)
{
    char text[4096];
    ssize_t length;
    int fd, saved, status;
    pid_t child;

    /* 36 */
    if (argc != 1) fail(36);
    fd = open("/proc/self/cmdline", O_RDONLY);
    saved = dup(0);
    if (fd < 0 || saved < 0 || dup2(fd, 0) != 0) fail(36);
    child = fork();
    if (child < 0) fail(36);
    if (child == 0) {
        char *arguments[] = { argv[0], "stdin-cmdline", argv[0], 0 };
        execv(argv[0], arguments);
        _exit(36);
    }
    if (dup2(saved, 0) != 0) fail(36);
    close(saved);
    if (waitpid(child, &status, 0) != child) fail(36);
    errno = 0;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail(36);

    /* 37 */
    child = fork();
    if (child < 0) fail(37);
    if (child == 0) {
        if (lseek(fd, 0, SEEK_SET) != 0) _exit(37);
        length = read(fd, text, sizeof(text));
        if (length != (ssize_t)strlen(argv[0]) + 1 ||
                memcmp(text, argv[0], (size_t)length) != 0)
            _exit(37);
        _exit(0);
    }
    close(fd);
    if (waitpid(child, &status, 0) != child) fail(37);
    errno = 0;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail(37);

    /* 38 */
    fd = open("/proc/self/oom_score_adj", O_WRONLY);
    if (fd < 0) fail(38);
    child = fork();
    if (child < 0) fail(38);
    if (child == 0) {
        if (!expect_errno((int)write(fd, "0", 1), EACCES)) _exit(38);
        _exit(0);
    }
    close(fd);
    if (waitpid(child, &status, 0) != child) fail(38);
    errno = 0;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail(38);
}

static void check_exec_child(char **argv)
{
    static char big[BIG_ARGUMENTS][BIG_LENGTH];
    char *arguments[3 + BIG_ARGUMENTS + 1], number[16];
    int i, fd, status;
    pid_t child;

    arguments[0] = argv[0];
    arguments[1] = "child";
    arguments[2] = number;
    for (i = 0; i != BIG_ARGUMENTS; ++i) {
        memset(big[i], 'a' + i % 26, BIG_LENGTH - 1);
        big[i][BIG_LENGTH - 1] = '\0';
        arguments[3 + i] = big[i];
    }
    arguments[3 + BIG_ARGUMENTS] = 0;
    child = fork();
    if (child < 0) fail(32);
    if (child == 0) {
        fd = open("/proc/self/oom_score_adj", O_WRONLY);
        if (fd < 0) _exit(34);
        snprintf(number, sizeof(number), "%d", fd);
        if (putenv(MARK) != 0) _exit(33);
        execv(argv[0], arguments);
        _exit(32);
    }
    if (waitpid(child, &status, 0) != child) fail(32);
    errno = 0;
    if (!WIFEXITED(status)) fail(32);
    if (WEXITSTATUS(status) != 0) fail(WEXITSTATUS(status));
}

static int again_main(void)
{
    const char *expected = getenv(EXE_VARIABLE);
    if (expected == 0 || !link_is("/proc/self/exe", expected)) return 22;
    return 0;
}

int main(int argc, char **argv)
{
    char text[4096], path[128], cwd[4096], expected[64];
    struct stat status, image;
    struct sockaddr_un address;
    ssize_t length;
    int fd;

    alarm(20);
    if (argc == 2 && strcmp(argv[1], "again") == 0) return again_main();
    if (argc == 3 && strcmp(argv[1], "stdin-cmdline") == 0)
        return stdin_main(argv);
    if (argc >= 3 && strcmp(argv[1], "child") == 0)
        return child_main(argc, argv);
    if (argv[0][0] != '/') {
        fprintf(stderr, "procfs-self: run with an absolute argv[0]\n");
        return 2;
    }

    /* 10 */
    snprintf(expected, sizeof(expected), "%d", (int)getpid());
    if (!link_is("/proc/self", expected)) fail(10);
    snprintf(expected, sizeof(expected), "%d/task/%ld", (int)getpid(),
        own_tid());
    if (!link_is("/proc/thread-self", expected)) fail(10);

    /* 11 */
    snprintf(expected, sizeof(expected), "%d", (int)getpid());
    if (lstat("/proc/self", &status) != 0) fail(11);
    errno = 0;
    if (!S_ISLNK(status.st_mode) || (status.st_mode & 07777) != 0777 ||
            status.st_size != (off_t)strlen(expected))
        fail(11);
    if (stat("/proc/self", &status) != 0) fail(11);
    errno = 0;
    if (!S_ISDIR(status.st_mode) || (status.st_mode & 07777) != 0555 ||
            status.st_uid != geteuid() || status.st_gid != getegid())
        fail(11);

    /* 12, 13 */
    check_threads();

    /* 14 */
    if (!link_is("/proc/self/exe", argv[0])) fail(14);
    snprintf(path, sizeof(path), "/proc/%d/exe", (int)getpid());
    if (!link_is(path, argv[0])) fail(14);
    if (stat("/proc/self/exe", &status) != 0 || stat(argv[0], &image) != 0)
        fail(14);
    errno = 0;
    if (status.st_ino != image.st_ino || !S_ISREG(status.st_mode)) fail(14);
    if (lstat("/proc/self/exe", &status) != 0) fail(14);
    errno = 0;
    if (!S_ISLNK(status.st_mode) ||
            status.st_size != (off_t)strlen(argv[0]))
        fail(14);

    /* 15 */
    if (chdir("/tmp") != 0) fail(15);
    if (!link_is("/proc/self/cwd", "/tmp")) fail(15);
    fd = open("/tmp/procfs-self-cwd", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || close(fd) != 0) fail(15);
    fd = open("/proc/self/cwd/procfs-self-cwd", O_RDONLY);
    if (fd < 0) fail(15);
    close(fd);
    unlink("/tmp/procfs-self-cwd");
    if (chdir("/") != 0 || !link_is("/proc/self/cwd", "/")) fail(15);

    /* 16 */
    if (!expect_errno(open("/proc/self/exe", O_RDONLY | O_NOFOLLOW), ELOOP))
        fail(16);
    fd = open("/proc/self/exe", O_RDONLY);
    if (fd < 0 || read(fd, text, 4) != 4) fail(16);
    close(fd);
    errno = 0;
    if (memcmp(text, "\177ELF", 4) != 0) fail(16);
    fd = open("/proc/self/exe", O_PATH | O_NOFOLLOW);
    if (fd < 0 || fstat(fd, &status) != 0) fail(16);
    close(fd);
    errno = 0;
    if (!S_ISLNK(status.st_mode)) fail(16);

    /* 17 */
    if (chdir("/proc/self") != 0 || getcwd(cwd, sizeof(cwd)) == 0) fail(17);
    snprintf(path, sizeof(path), "/proc/%d", (int)getpid());
    errno = 0;
    if (strcmp(cwd, path) != 0) {
        fprintf(stderr, "procfs-self: getcwd \"%s\"\n", cwd);
        fail(17);
    }
    if (!link_is("exe", argv[0])) fail(17);
    if (chdir("/") != 0) fail(17);

    /* 18 */
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) fail(18);
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, "/proc/version");
    if (!expect_errno(bind(fd, (struct sockaddr *)&address,
            sizeof(address)), EADDRINUSE))
        fail(18);
    close(fd);

    /* 19 */
    fd = open("/tmp/procfs-self-rename", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || close(fd) != 0) fail(19);
    if (!expect_errno(rename("/tmp/procfs-self-rename", "/proc/version"),
                EXDEV) ||
            !expect_errno(rename("/proc/version", "/tmp/procfs-self-rename"),
                EXDEV))
        fail(19);
    if (unlink("/tmp/procfs-self-rename") != 0) fail(19);

    /* 20 */
    snprintf(path, sizeof(path), "/proc/%d", (int)getpid());
    if (!expect_errno((int)readlink("/proc", text, sizeof(text)), EINVAL) ||
            !expect_errno((int)readlink("/proc/version", text,
                sizeof(text)), EINVAL) ||
            !expect_errno((int)readlink(path, text, sizeof(text)), EINVAL) ||
            !expect_errno((int)readlink("/proc/self/nothing", text,
                sizeof(text)), ENOENT))
        fail(20);
    length = readlink("/proc/self", text, 1);
    errno = 0;
    if (length != 1 || text[0] != expected[0]) fail(20);

    /* 21 */
    check_script();

    /* 23 - 34 */
    check_cmdline(argc, argv);
    check_comm();
    check_modes();
    check_status();
    check_tasks();
    check_memory();
    check_stat(argv);
    check_oom();
    check_exec_child(argv);
    check_inherited(argc, argv);

    /* 22 (last) */
    {
        char *arguments[] = { "x", "again", 0 };
        if (setenv(EXE_VARIABLE, argv[0], 1) != 0) fail(22);
        execv("/proc/self/exe", arguments);
        fail(22);
    }
    return 0;
}
