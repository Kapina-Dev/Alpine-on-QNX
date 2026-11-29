/*
 * The synthetic /proc framework (Phase 5 part 1): path interception, the
 * file object, stat, access, statfs, refusal of changes, and the earlier
 * /proc/self readlink fakes (guest fixture, musl).
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(20) ends a hang):
 *   10 /proc/version reads "Linux version <uname release> ..." ending in \n
 *   11 stat: /proc/version is a 0444 regular file of size 0 on st_dev
 *      0x15; /proc is a 0555 directory; st_dev differs from /
 *   12 fstat on the open fd agrees with stat (st_ino, st_mode)
 *   13 open errors: O_WRONLY/O_RDWR EACCES, a missing file ENOENT,
 *      O_DIRECTORY on a file ENOTDIR; stat below a file ENOTDIR, below a
 *      missing directory ENOENT
 *   14 access: R_OK works, W_OK and X_OK on a file EACCES, X_OK on /proc
 *      works
 *   15 /proc/uptime is regenerated at offset 0: after 1.1 s an lseek(0) and
 *      read show at least 1.0 more, and pread at 0 after 1.1 s more again
 *   16 /proc/uptime read one byte at a time is two space-separated
 *      decimals with two fraction digits and a trailing newline
 *   17 statfs f_type: /proc 0x9fa0, /sys 0x62656572
 *   18 changes to /proc paths: creat, unlink, chmod, truncate and
 *      utimensat of /proc/version fail EACCES, rename EXDEV (Phase 5 part 2:
 *      procfs is its own mount); mkdir and symlink of a
 *      missing name fail ENOENT and create nothing; mkdir of an existing
 *      node (/proc, /proc/sys, /sys/class) fails EEXIST, so a mkdir -p
 *      walk succeeds; unlink of a missing node is ENOENT; rmdir below a
 *      file ENOTDIR
 *   19 open through a guest symlink to /proc/version reads the file
 *   20 readlink of /proc/version fails EINVAL
 *   21 3000 open/read/close cycles leak no descriptor
 *   22 mmap of a /proc fd fails ENODEV
 *   23 execve of /proc/version fails EACCES
 *   24 readlink of /proc/self/exe is still argv[0]; /proc/self/fd/0 still
 *      answers when stdin is a terminal
 *   25 fchmod on a /proc fd fails EPERM and the mode stays 0444
 *   26 fchown and fchownat(fd, "", AT_EMPTY_PATH) on a /proc fd fail EPERM
 *   27 fallocate on a /proc fd fails EBADF; the text still ends at EOF
 *   28 statvfs("/proc").f_flag has ST_RELATIME (0x1000), not ST_NOATIME
 *      (0x400)
 *   30 getdents64 of /proc holds exactly the table of names (".", "..",
 *      cpuinfo, loadavg, meminfo, mounts, net, stat, sys, uptime, version) and,
 *      since Phase 5 part 2, self, thread-self and the caller's pid; since
 *      part 3 any other entry is another visible pid (a number)
 *   31 /proc/sys lists ".", "..", kernel and vm once
 *   32 openat(dirfd, "version") reads the version text; fstatat(dirfd,
 *      "uptime") is 0444
 *   33 chdir("/proc"): getcwd "/proc", open("version") works, chdir("..")
 *      is "/"; fchdir(dirfd) gives "/proc" again
 *   34 fork: the child lseek(0)+reads the parent's /proc/uptime fd and
 *      gets fresh text
 *   36 opendir("/proc/version") fails ENOTDIR
 *   37 O_PATH (fastfetch opens each power_supply entry with
 *      O_PATH|O_DIRECTORY): /proc/sys opens as a directory on st_dev 0x15,
 *      openat through it reads kernel/pid_max; read and getdents64 on it
 *      fail EBADF.  /proc/uptime opens (O_WRONLY ignored, as Linux does),
 *      fstat works, read and pread fail EBADF.  O_PATH|O_DIRECTORY on a
 *      file is ENOTDIR, a missing file ENOENT
 *   38 sendfile64 from a /proc file at offset 0 after lseek(0) copies
 *      fresh text; from an O_PATH /proc fd EBADF; from a /proc directory
 *      EINVAL; into a /proc fd EBADF
 *   39 a writable node (Phase 5 part 2): /proc/self/oom_score_adj is a
 *      0644 regular file, access(W_OK) works; it opens O_RDWR and reads a
 *      number, and writing the same number back returns its length (also
 *      with pwrite at offset 100, which Linux ignores here); a write or
 *      pwrite on an O_RDONLY fd fails EBADF, a read on an O_WRONLY fd
 *      EBADF; F_GETFL shows each access mode; /proc/version O_WRONLY is
 *      still EACCES
 *   40 readv of /proc/self/status into three 200-byte iovecs returns more
 *      than 64 bytes, and the Name:/Pid: lines equal a read after
 *      lseek(0); readv on an O_PATH fd EBADF, on a directory EISDIR
 *   41 rewinddir of /proc/self/fd after opening a new fd shows the new fd
 *      (opendir/read all/open/rewinddir/read all)
 *   42 telldir at the third entry, read on to the end, seekdir back: the
 *      next name is the third entry's
 *   43 the same rewind on a /tmp directory after creating a file
 *   44 d_type in /proc: self DT_LNK, stat DT_REG, own pid DT_DIR
 *   45 lseek(dirfd, 0, SEEK_END) is EINVAL (procfs and /tmp directories),
 *      and a negative SEEK_SET too
 *   46 getdents64 on a /proc/self fd from one thread while another
 *      rewinds it with lseek(0) 1500 times: no crash, every call succeeds
 *      (/proc/self: each rewind of /proc itself rescans the QNX /proc)
 *   47 (Phase 6 part 1: guest ids) every number /proc lists is in
 *      2..32767, no QNX-sized pid
 *   48 readlink("/proc/self") is getpid(); readlink("/proc/thread-self")
 *      is "<pid>/task/<gettid()>", in the main thread (tid == pid) and in
 *      a second thread
 *   49 a forked child's /proc/<child>/stat field 4 (ppid) is the parent's
 *      getpid(), fields 5 and 6 (pgrp, session) its getpgrp() and
 *      getsid(0); /proc/<child>/status PPid: agrees
 *   50 /proc/<pid>/task lists exactly the gettid() values of the
 *      process's threads: the caller's own (main and two more) and a
 *      forked child's (its main thread and one more)
 *   51 not root: stat("/proc/1") and open("/proc/1/stat") fail ENOENT
 *   52 /proc/sys/kernel/pid_max reads "32768\n"
 *   35 (last, it execs) exec carry: a /proc/uptime fd without FD_CLOEXEC
 *      survives execve of this fixture, with no FD_CLOEXEC from a plain open (fstat 0444, st_dev 0x15, a later
 *      read is larger); a /proc/version fd left close-on-exec is gone
 *      (EBADF); an O_PATH /proc/uptime fd survives and still fails read
 *      with EBADF
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/sendfile.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

static void fail(int check)
{
    fprintf(stderr, "procfs-basic: check %d failed (errno %d)\n", check,
        errno);
    exit(check);
}

/* Reads fd from its current position to EOF into buffer. */
static ssize_t read_all(int fd, char *buffer, size_t size)
{
    size_t used = 0;
    for (;;) {
        ssize_t count;
        if (used + 1 >= size) return -1;
        count = read(fd, buffer + used, size - used - 1);
        if (count < 0) return -1;
        if (count == 0) break;
        used += (size_t)count;
    }
    buffer[used] = '\0';
    return (ssize_t)used;
}

static int expect_errno(int result, int error)
{
    return result == -1 && errno == error;
}

static double first_value(const char *text)
{
    return strtod(text, 0);
}

/* "D.DD D.DD\n", each D one or more digits. */
static int uptime_format(const char *text)
{
    int field;
    for (field = 0; field != 2; ++field) {
        if (*text < '0' || *text > '9') return 0;
        while (*text >= '0' && *text <= '9') text++;
        if (*text++ != '.') return 0;
        if (text[0] < '0' || text[0] > '9' || text[1] < '0' || text[1] > '9')
            return 0;
        text += 2;
        if (*text++ != (field == 0 ? ' ' : '\n')) return 0;
    }
    return *text == '\0';
}

/* Check 30 expects exactly this, in any order; the last is the pid. */
static char pid_name[16];
static const char *const proc_names[] = { ".", "..", "cpuinfo", "loadavg",
    "meminfo", "mounts", "stat", "sys", "uptime", "version", "self",
    "thread-self", "net", pid_name };
static const char *const sys_names[] = { ".", "..", "kernel", "vm" };

/* A name made of decimal digits only. */
static int numeric_name(const char *name)
{
    if (*name == '\0') return 0;
    for (; *name != '\0'; ++name)
        if (*name < '0' || *name > '9') return 0;
    return 1;
}

/* Lists directory path; each name must be in names[0..count) exactly once
   and nothing else may appear but, with other_pids, numbers (other
   processes' pids).  Returns 1 when it matches. */
static int directory_matches(const char *path, const char *const *names,
    size_t count, int other_pids)
{
    DIR *directory = opendir(path);
    struct dirent *entry;
    int seen[16] = { 0 };
    size_t i, total = 0;
    if (directory == 0) return 0;
    while ((entry = readdir(directory)) != 0) {
        for (i = 0; i != count; ++i)
            if (strcmp(entry->d_name, names[i]) == 0) break;
        if (i == count && other_pids && numeric_name(entry->d_name))
            continue;
        if (i == count || seen[i]) { closedir(directory); return 0; }
        seen[i] = 1;
        ++total;
    }
    closedir(directory);
    return total == count;
}

/* Checks 47 and 50: the numeric names of directory path into ids (at most
   max), the count; -1 when it can't be listed, has another name than
   ".", ".." and numbers (only_numbers), or holds more than max. */
static int list_numbers(const char *path, long *ids, int max,
    int only_numbers)
{
    DIR *directory = opendir(path);
    struct dirent *entry;
    int count = 0;
    if (directory == 0) return -1;
    while ((entry = readdir(directory)) != 0) {
        if (!numeric_name(entry->d_name)) {
            if (only_numbers && strcmp(entry->d_name, ".") != 0 &&
                    strcmp(entry->d_name, "..") != 0) {
                closedir(directory);
                return -1;
            }
            continue;
        }
        if (count == max) {
            closedir(directory);
            return -1;
        }
        ids[count++] = strtol(entry->d_name, 0, 10);
    }
    closedir(directory);
    return count;
}

/* ids[0..count) holds exactly the want[0..wanted) values, in any order. */
static int same_ids(const long *ids, int count, const long *want, int wanted)
{
    int i, k;
    if (count != wanted) return 0;
    for (i = 0; i != wanted; ++i) {
        int found = 0;
        for (k = 0; k != count; ++k) found += ids[k] == want[i];
        if (found != 1) return 0;
    }
    return 1;
}

static long own_tid(void)
{
    return syscall(SYS_gettid);
}

/* Checks 48 and 50: a thread that records its gettid() and its
   /proc/thread-self link, then blocks until hold_pipe's write end
   closes. */
struct tid_report {
    long tid;
    char link[64];
    volatile int ready;
};
static int hold_pipe[2];

static void *tid_thread(void *argument)
{
    struct tid_report *report = argument;
    ssize_t length;
    char byte;
    report->tid = own_tid();
    length = readlink("/proc/thread-self", report->link,
        sizeof(report->link) - 1);
    report->link[length > 0 ? length : 0] = '\0';
    __sync_synchronize();
    report->ready = 1;
    while (read(hold_pipe[0], &byte, 1) < 0 && errno == EINTR) {}
    return 0;
}

static int wait_ready(struct tid_report *report)
{
    int i;
    for (i = 0; i != 5000 && !report->ready; ++i) usleep(1000);
    __sync_synchronize();
    return report->ready;
}

/* Check 46: one thread rewinds a directory fd while another reads it. */
static int stress_fd;
static volatile int stress_done;

static void *rewinder(void *unused)
{
    int i;
    (void)unused;
    for (i = 0; i != 1500; ++i)
        if (lseek(stress_fd, 0, SEEK_SET) != 0) break;
    stress_done = 1;
    return (void *)(long)(i == 1500 ? 0 : 1);
}

/* The exec'd image of check 35: argv[2] is the carried /proc/uptime fd,
   argv[3] the /proc/version fd that was close-on-exec, argv[4] an O_PATH
   /proc/uptime fd. */
static int carry_main(char **argv)
{
    char text[4096];
    struct stat status;
    int fd = atoi(argv[2]), gone = atoi(argv[3]), path_only = atoi(argv[4]);
    double before, after;
    if (fstat(fd, &status) != 0) return 35;
    if ((status.st_mode & 07777) != 0444 || !S_ISREG(status.st_mode) ||
            status.st_dev != 0x15) {
        errno = 0;
        return 35;
    }
    if (lseek(fd, 0, SEEK_SET) != 0 || read_all(fd, text, sizeof(text)) <= 0)
        return 35;
    before = first_value(text);
    usleep(1100000);
    if (lseek(fd, 0, SEEK_SET) != 0 || read_all(fd, text, sizeof(text)) <= 0)
        return 35;
    after = first_value(text);
    errno = 0;
    if (after < before + 1.0) return 35;
    if (fstat(gone, &status) == 0 || errno != EBADF) return 35;
    if (fstat(path_only, &status) != 0 || !S_ISREG(status.st_mode))
        return 35;
    errno = 0;
    if (!expect_errno((int)read(path_only, text, sizeof(text)), EBADF))
        return 35;
    return 0;
}

int main(int argc, char **argv)
{
    char text[4096], other[4096], link[4096];
    struct utsname names;
    struct stat file_status, directory_status, root_status, fd_status;
    struct statfs filesystem;
    ssize_t length;
    double before, after;
    int fd, i, first_fd;
    static const char prefix[] = "Linux version 5.15.0-linuxemu ";

    alarm(20);
    if (argc == 5 && strcmp(argv[1], "carry") == 0) return carry_main(argv);

    /* 10 */
    fd = open("/proc/version", O_RDONLY);
    if (fd < 0) fail(10);
    length = read_all(fd, text, sizeof(text));
    if (length <= 0 || uname(&names) != 0) fail(10);
    if (strncmp(text, prefix, sizeof(prefix) - 1) != 0 ||
            strncmp(text + 14, names.release, strlen(names.release)) != 0 ||
            text[14 + strlen(names.release)] != ' ' ||
            text[length - 1] != '\n') {
        errno = 0;
        fail(10);
    }

    /* 11 */
    if (stat("/proc/version", &file_status) != 0 ||
            stat("/proc", &directory_status) != 0 ||
            stat("/", &root_status) != 0) fail(11);
    errno = 0;
    if (!S_ISREG(file_status.st_mode) || (file_status.st_mode & 07777) != 0444 ||
            file_status.st_size != 0 || file_status.st_dev != 0x15 ||
            !S_ISDIR(directory_status.st_mode) ||
            (directory_status.st_mode & 07777) != 0555 ||
            directory_status.st_dev == root_status.st_dev)
        fail(11);

    /* 12 */
    if (fstat(fd, &fd_status) != 0) fail(12);
    errno = 0;
    if (fd_status.st_ino != file_status.st_ino ||
            fd_status.st_mode != file_status.st_mode)
        fail(12);
    close(fd);

    /* 13 */
    if (!expect_errno(open("/proc/version", O_WRONLY), EACCES) ||
            !expect_errno(open("/proc/version", O_RDWR), EACCES) ||
            !expect_errno(open("/proc/nonexistent", O_RDONLY), ENOENT) ||
            !expect_errno(open("/proc/version", O_RDONLY | O_DIRECTORY),
                ENOTDIR) ||
            !expect_errno(stat("/proc/version/x", &fd_status), ENOTDIR) ||
            !expect_errno(stat("/proc/nope/x", &fd_status), ENOENT))
        fail(13);

    /* 14 */
    if (access("/proc/version", R_OK) != 0 ||
            !expect_errno(access("/proc/version", W_OK), EACCES) ||
            !expect_errno(access("/proc/version", X_OK), EACCES) ||
            access("/proc", X_OK) != 0)
        fail(14);

    /* 15 */
    fd = open("/proc/uptime", O_RDONLY);
    if (fd < 0 || read_all(fd, text, sizeof(text)) <= 0) fail(15);
    before = first_value(text);
    usleep(1100000);
    if (lseek(fd, 0, SEEK_SET) != 0 || read_all(fd, text, sizeof(text)) <= 0)
        fail(15);
    after = first_value(text);
    errno = 0;
    if (after < before + 1.0) fail(15);
    usleep(1100000);
    length = pread(fd, text, sizeof(text) - 1, 0);
    if (length <= 0) fail(15);
    text[length] = '\0';
    errno = 0;
    if (first_value(text) < after + 1.0) fail(15);
    close(fd);

    /* 16 */
    fd = open("/proc/uptime", O_RDONLY);
    if (fd < 0) fail(16);
    length = 0;
    for (;;) {
        ssize_t count = read(fd, other + length, 1);
        if (count < 0) fail(16);
        if (count == 0) break;
        if (++length == (ssize_t)sizeof(other) - 1) break;
    }
    other[length] = '\0';
    close(fd);
    errno = 0;
    if (!uptime_format(other)) {
        fprintf(stderr, "procfs-basic: uptime text \"%s\"\n", other);
        fail(16);
    }

    /* 17 */
    if (statfs("/proc", &filesystem) != 0) fail(17);
    errno = 0;
    if ((unsigned long)filesystem.f_type != 0x9fa0) fail(17);
    if (statfs("/sys", &filesystem) != 0) fail(17);
    errno = 0;
    if ((unsigned long)filesystem.f_type != 0x62656572) fail(17);

    /* 18 */
    if (!expect_errno(mkdir("/proc/x", 0755), ENOENT) ||
            !expect_errno(open("/proc/newfile", O_CREAT | O_WRONLY, 0644),
                EACCES) ||
            !expect_errno(unlink("/proc/version"), EACCES) ||
            !expect_errno(rename("/proc/version", "/tmp/x"), EXDEV) ||
            !expect_errno(symlink("/tmp", "/proc/l"), ENOENT) ||
            !expect_errno(chmod("/proc/version", 0600), EACCES) ||
            !expect_errno(truncate("/proc/version", 0), EACCES) ||
            !expect_errno(utimensat(AT_FDCWD, "/proc/version", 0, 0), EACCES))
        fail(18);
    if (!expect_errno(mkdir("/proc", 0755), EEXIST) ||
            !expect_errno(mkdir("/proc/sys", 0755), EEXIST) ||
            !expect_errno(mkdir("/sys/class", 0755), EEXIST) ||
            !expect_errno(mkdir("/proc/version", 0755), EEXIST) ||
            !expect_errno(unlink("/proc/nonexistent"), ENOENT) ||
            !expect_errno(rmdir("/proc/version/x"), ENOTDIR))
        fail(18);
    /* what mkdir -p /proc/sys does: each component, EEXIST accepted */
    if ((mkdir("/proc", 0755) != 0 && errno != EEXIST) ||
            (mkdir("/proc/sys", 0755) != 0 && errno != EEXIST))
        fail(18);
    if (!expect_errno(stat("/proc/x", &fd_status), ENOENT) ||
            !expect_errno(stat("/proc/newfile", &fd_status), ENOENT))
        fail(18);

    /* 19 */
    unlink("/tmp/procfs-basic-link");
    if (symlink("/proc/version", "/tmp/procfs-basic-link") != 0) fail(19);
    fd = open("/tmp/procfs-basic-link", O_RDONLY);
    if (fd < 0 || read_all(fd, other, sizeof(other)) <= 0) {
        unlink("/tmp/procfs-basic-link");
        fail(19);
    }
    close(fd);
    unlink("/tmp/procfs-basic-link");
    errno = 0;
    if (strncmp(other, "Linux version ", 14) != 0) fail(19);

    /* 20 */
    if (!expect_errno((int)readlink("/proc/version", link, sizeof(link)),
            EINVAL))
        fail(20);

    /* 21 */
    first_fd = -1;
    for (i = 0; i != 3000; ++i) {
        fd = open("/proc/uptime", O_RDONLY);
        if (fd < 0 || read(fd, text, sizeof(text)) <= 0) fail(21);
        if (first_fd < 0) first_fd = fd;
        close(fd);
    }
    fd = open("/proc/uptime", O_RDONLY);
    errno = 0;
    if (fd != first_fd) fail(21);
    close(fd);

    /* 22 */
    fd = open("/proc/version", O_RDONLY);
    if (fd < 0) fail(22);
    if (mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0) != MAP_FAILED ||
            errno != ENODEV)
        fail(22);
    close(fd);

    /* 23 */
    {
        char *arguments[] = { "/proc/version", 0 };
        char *environment[] = { 0 };
        if (!expect_errno(execve("/proc/version", arguments, environment),
                EACCES))
            fail(23);
    }

    /* 24 */
    length = readlink("/proc/self/exe", link, sizeof(link) - 1);
    if (length < 0) fail(24);
    link[length] = '\0';
    errno = 0;
    if (strcmp(link, argv[0]) != 0) {
        fprintf(stderr, "procfs-basic: exe \"%s\", argv[0] \"%s\"\n", link,
            argv[0]);
        fail(24);
    }
    if (isatty(0)) {
        length = readlink("/proc/self/fd/0", link, sizeof(link) - 1);
        if (length <= 0) fail(24);
        link[length] = '\0';
        errno = 0;
        if (strncmp(link, "/dev/", 5) != 0) fail(24);
    }

    /* 25 */
    fd = open("/proc/version", O_RDONLY);
    if (fd < 0) fail(25);
    if (!expect_errno(fchmod(fd, 0600), EPERM)) fail(25);
    if (fstat(fd, &fd_status) != 0) fail(25);
    errno = 0;
    if ((fd_status.st_mode & 07777) != 0444) fail(25);

    /* 26 */
    if (!expect_errno(fchown(fd, getuid(), getgid()), EPERM) ||
            !expect_errno(fchownat(fd, "", getuid(), getgid(),
                AT_EMPTY_PATH), EPERM))
        fail(26);

    /* 27 */
    if (!expect_errno(fallocate(fd, 0, 0, 65536), EBADF)) fail(27);
    if (lseek(fd, 0, SEEK_SET) != 0) fail(27);
    length = read_all(fd, text, sizeof(text));
    errno = 0;
    if (length <= 0 || (size_t)length != strlen(text) ||
            text[length - 1] != '\n')
        fail(27);
    close(fd);

    /* 28 */
    {
        struct statvfs mount_status;
        if (statvfs("/proc", &mount_status) != 0) fail(28);
        errno = 0;
        if ((mount_status.f_flag & 0x1000) == 0 ||
                (mount_status.f_flag & 0x400) != 0)
            fail(28);
    }
    /* 30, 31 */
    snprintf(pid_name, sizeof(pid_name), "%d", (int)getpid());
    if (!directory_matches("/proc", proc_names,
            sizeof(proc_names) / sizeof(proc_names[0]), 1))
        fail(30);
    if (!directory_matches("/proc/sys", sys_names,
            sizeof(sys_names) / sizeof(sys_names[0]), 0))
        fail(31);

    /* 32 */
    {
        int directory = open("/proc", O_RDONLY | O_DIRECTORY);
        if (directory < 0) fail(32);
        fd = openat(directory, "version", O_RDONLY);
        if (fd < 0) fail(32);
        length = read_all(fd, text, sizeof(text));
        if (length <= 0 || strncmp(text, prefix, sizeof(prefix) - 1) != 0)
            fail(32);
        close(fd);
        if (fstatat(directory, "uptime", &file_status, 0) != 0) fail(32);
        errno = 0;
        if ((file_status.st_mode & 07777) != 0444 ||
                !S_ISREG(file_status.st_mode))
            fail(32);

        /* 33 */
        if (chdir("/") != 0 || fchdir(directory) != 0) fail(33);
        if (getcwd(link, sizeof(link)) == 0 || strcmp(link, "/proc") != 0)
            fail(33);
        if (chdir("/") != 0) fail(33);
        close(directory);
        if (chdir("/proc") != 0) fail(33);
        if (getcwd(link, sizeof(link)) == 0 || strcmp(link, "/proc") != 0)
            fail(33);
        fd = open("version", O_RDONLY);
        if (fd < 0) fail(33);
        length = read_all(fd, text, sizeof(text));
        close(fd);
        if (length <= 0) fail(33);
        if (chdir("..") != 0) fail(33);
        if (getcwd(link, sizeof(link)) == 0 || strcmp(link, "/") != 0)
            fail(33);
    }

    /* 34 */
    {
        int status;
        pid_t child;
        fd = open("/proc/uptime", O_RDONLY);
        if (fd < 0) fail(34);
        if (read_all(fd, text, sizeof(text)) <= 0) fail(34);
        before = first_value(text);
        usleep(1100000);
        child = fork();
        if (child < 0) fail(34);
        if (child == 0) {
            char fresh[4096];
            if (lseek(fd, 0, SEEK_SET) != 0 ||
                    read_all(fd, fresh, sizeof(fresh)) <= 0 ||
                    !uptime_format(fresh) || first_value(fresh) <= before)
                _exit(1);
            _exit(0);
        }
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
                WEXITSTATUS(status) != 0) {
            errno = 0;
            fail(34);
        }
        close(fd);
    }

    /* 36 */
    errno = 0;
    if (opendir("/proc/version") != 0 || errno != ENOTDIR) fail(36);

    /* 37 */
    {
        struct stat status;
        char entries[512];
        int directory = open("/proc/sys", O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (directory < 0) fail(37);
        if (fstat(directory, &status) != 0) fail(37);
        errno = 0;
        if (!S_ISDIR(status.st_mode) || status.st_dev != 0x15) fail(37);
        fd = openat(directory, "kernel/pid_max", O_RDONLY);
        if (fd < 0) fail(37);
        length = read_all(fd, text, sizeof(text));
        close(fd);
        errno = 0;
        if (length <= 0 || strcmp(text, "32768\n") != 0) fail(37);
        if (!expect_errno((int)read(directory, text, sizeof(text)), EBADF) ||
                !expect_errno((int)syscall(SYS_getdents64, directory,
                    entries, sizeof(entries)), EBADF))
            fail(37);
        close(directory);
        fd = open("/proc/uptime", O_PATH | O_WRONLY);
        if (fd < 0) fail(37);
        if (fstat(fd, &status) != 0) fail(37);
        errno = 0;
        if ((status.st_mode & 07777) != 0444 || !S_ISREG(status.st_mode))
            fail(37);
        if (!expect_errno((int)read(fd, text, sizeof(text)), EBADF) ||
                !expect_errno((int)pread(fd, text, sizeof(text), 0), EBADF))
            fail(37);
        close(fd);
        errno = 0;
        if (!expect_errno(open("/proc/uptime", O_PATH | O_DIRECTORY),
                ENOTDIR) ||
                !expect_errno(open("/proc/missing", O_PATH), ENOENT))
            fail(37);
    }

    /* 38 */
    {
        char text[256];
        char copy[256];
        int in, out, directory, path_only;
        double before, after;
        ssize_t length;
        off_t zero = 0;
        unlink("/tmp/procfs-basic-send");
        out = open("/tmp/procfs-basic-send", O_RDWR | O_CREAT | O_TRUNC, 0600);
        in = open("/proc/uptime", O_RDONLY);
        if (out < 0 || in < 0) fail(38);
        length = read(in, text, sizeof(text) - 1);
        if (length <= 0) fail(38);
        text[length] = '\0';
        before = first_value(text);
        sleep(2);
        if (lseek(in, 0, SEEK_SET) != 0) fail(38);
        length = sendfile(out, in, 0, 64);
        if (length <= 0 || lseek(out, 0, SEEK_SET) != 0) fail(38);
        length = read(out, copy, sizeof(copy) - 1);
        if (length <= 0) fail(38);
        copy[length] = '\0';
        after = first_value(copy);
        errno = 0;
        if (after < before + 1.5) fail(38);
        /* with an offset pointer at 0 as well */
        sleep(1);
        if (ftruncate(out, 0) != 0 || lseek(out, 0, SEEK_SET) != 0) fail(38);
        length = sendfile(out, in, &zero, 64);
        if (length <= 0 || lseek(out, 0, SEEK_SET) != 0) fail(38);
        length = read(out, copy, sizeof(copy) - 1);
        if (length <= 0) fail(38);
        copy[length] = '\0';
        errno = 0;
        if (first_value(copy) < after + 0.9) fail(38);
        path_only = open("/proc/uptime", O_PATH);
        directory = open("/proc/sys", O_RDONLY);
        if (path_only < 0 || directory < 0) fail(38);
        if (!expect_errno((int)sendfile(out, path_only, 0, 16), EBADF) ||
                !expect_errno((int)sendfile(out, directory, 0, 16), EINVAL))
            fail(38);
        close(in);
        close(path_only);
        close(directory);
        /* a /proc fd as the output is not open for writing */
        in = open("/tmp/procfs-basic-send", O_RDONLY);
        out = open("/proc/version", O_RDONLY);
        if (in < 0 || out < 0) fail(38);
        if (!expect_errno((int)sendfile(out, in, 0, 16), EBADF)) fail(38);
        close(in);
        close(out);
        unlink("/tmp/procfs-basic-send");
    }

    /* 39 */
    {
        char value[32];
        struct stat status;
        int writer, reader;
        if (stat("/proc/self/oom_score_adj", &status) != 0 ||
                access("/proc/self/oom_score_adj", W_OK) != 0)
            fail(39);
        errno = 0;
        if (!S_ISREG(status.st_mode) || (status.st_mode & 07777) != 0644)
            fail(39);
        fd = open("/proc/self/oom_score_adj", O_RDWR);
        if (fd < 0) fail(39);
        length = read(fd, value, sizeof(value) - 1);
        if (length < 2) fail(39);
        value[length] = '\0';
        errno = 0;
        if (value[length - 1] != '\n' || (fcntl(fd, F_GETFL) & O_ACCMODE) !=
                O_RDWR)
            fail(39);
        if (write(fd, value, (size_t)length) != length ||
                pwrite(fd, value, (size_t)length, 100) != length)
            fail(39);
        close(fd);
        reader = open("/proc/self/oom_score_adj", O_RDONLY);
        writer = open("/proc/self/oom_score_adj", O_WRONLY);
        if (reader < 0 || writer < 0) fail(39);
        if (!expect_errno((int)write(reader, value, (size_t)length), EBADF) ||
                !expect_errno((int)pwrite(reader, value, (size_t)length, 0),
                    EBADF) ||
                !expect_errno((int)read(writer, value, 1), EBADF))
            fail(39);
        errno = 0;
        if ((fcntl(reader, F_GETFL) & O_ACCMODE) != O_RDONLY ||
                (fcntl(writer, F_GETFL) & O_ACCMODE) != O_WRONLY)
            fail(39);
        close(reader);
        close(writer);
        if (!expect_errno(open("/proc/version", O_WRONLY), EACCES)) fail(39);
    }

    /* 40 */
    {
        char first[600], second[600];
        struct iovec vector[3];
        const char *keys[2] = { "Name:", "Pid:" };
        int status_fd = open("/proc/self/status", O_RDONLY), k, other_fd;
        for (k = 0; k != 3; ++k) {
            vector[k].iov_base = first + 200 * k;
            vector[k].iov_len = 200;
        }
        if (status_fd < 0) fail(40);
        length = readv(status_fd, vector, 3);
        if (length <= 64) { errno = 0; fail(40); }
        if (lseek(status_fd, 0, SEEK_SET) != 0 ||
                read(status_fd, second, 600) < 64) {
            errno = 0;
            fail(40);
        }
        /* readv fills 200 bytes per iovec; compare the key lines */
        for (k = 0; k != 2; ++k) {
            const char *a = memmem(first, 200, keys[k], strlen(keys[k]));
            const char *b = memmem(second, 200, keys[k], strlen(keys[k]));
            size_t n;
            if (a == 0 || b == 0) { errno = 0; fail(40); }
            n = strcspn(a, "\n");
            if (strncmp(a, b, n + 1) != 0) { errno = 0; fail(40); }
        }
        close(status_fd);
        other_fd = open("/proc/uptime", O_PATH);
        errno = 0;
        if (other_fd < 0 || readv(other_fd, vector, 3) != -1 ||
                errno != EBADF) fail(40);
        close(other_fd);
        other_fd = open("/proc", O_RDONLY | O_DIRECTORY);
        errno = 0;
        if (other_fd < 0 || readv(other_fd, vector, 3) != -1 ||
                errno != EISDIR) fail(40);
        close(other_fd);
    }

    /* 41 */
    {
        DIR *directory = opendir("/proc/self/fd");
        struct dirent *entry;
        int extra, found = 0;
        char wanted[16];
        if (directory == 0) fail(41);
        while (readdir(directory) != 0) {}
        extra = open("/proc/version", O_RDONLY);
        if (extra < 0) fail(41);
        snprintf(wanted, sizeof(wanted), "%d", extra);
        rewinddir(directory);
        while ((entry = readdir(directory)) != 0)
            if (strcmp(entry->d_name, wanted) == 0) found = 1;
        closedir(directory);
        close(extra);
        if (!found) { errno = 0; fail(41); }
    }

    /* 42 */
    {
        DIR *directory = opendir("/proc");
        struct dirent *entry;
        char third[256];
        long position;
        int i;
        if (directory == 0) fail(42);
        for (i = 0; i != 2; ++i)
            if (readdir(directory) == 0) fail(42);
        position = telldir(directory);
        entry = readdir(directory);
        if (entry == 0) fail(42);
        snprintf(third, sizeof(third), "%s", entry->d_name);
        while (readdir(directory) != 0) {}
        seekdir(directory, position);
        entry = readdir(directory);
        if (entry == 0 || strcmp(entry->d_name, third) != 0) {
            errno = 0;
            fail(42);
        }
        closedir(directory);
    }

    /* 43 */
    {
        DIR *directory;
        struct dirent *entry;
        int made, found = 0;
        mkdir("/tmp/procfs-basic-dir", 0700);
        directory = opendir("/tmp/procfs-basic-dir");
        if (directory == 0) fail(43);
        while (readdir(directory) != 0) {}
        made = open("/tmp/procfs-basic-dir/new", O_CREAT | O_WRONLY, 0600);
        if (made < 0) fail(43);
        close(made);
        rewinddir(directory);
        while ((entry = readdir(directory)) != 0)
            if (strcmp(entry->d_name, "new") == 0) found = 1;
        closedir(directory);
        unlink("/tmp/procfs-basic-dir/new");
        rmdir("/tmp/procfs-basic-dir");
        if (!found) { errno = 0; fail(43); }
    }

    /* 44 */
    {
        DIR *directory = opendir("/proc");
        struct dirent *entry;
        int link_ok = 0, file_ok = 0, pid_ok = 0;
        char own[16];
        if (directory == 0) fail(44);
        snprintf(own, sizeof(own), "%d", (int)getpid());
        while ((entry = readdir(directory)) != 0) {
            if (strcmp(entry->d_name, "self") == 0)
                link_ok = entry->d_type == DT_LNK;
            else if (strcmp(entry->d_name, "stat") == 0)
                file_ok = entry->d_type == DT_REG;
            else if (strcmp(entry->d_name, own) == 0)
                pid_ok = entry->d_type == DT_DIR;
        }
        closedir(directory);
        if (!link_ok || !file_ok || !pid_ok) { errno = 0; fail(44); }
    }

    /* 45 */
    {
        int proc_fd = open("/proc", O_RDONLY | O_DIRECTORY);
        int tmp_fd = open("/tmp", O_RDONLY | O_DIRECTORY);
        if (proc_fd < 0 || tmp_fd < 0) fail(45);
        errno = 0;
        if (!expect_errno((int)lseek(proc_fd, 0, SEEK_END), EINVAL))
            fail(45);
        if (!expect_errno((int)lseek(tmp_fd, 0, SEEK_END), EINVAL))
            fail(45);
        if (!expect_errno((int)lseek(proc_fd, -1, SEEK_SET), EINVAL))
            fail(45);
        close(proc_fd);
        close(tmp_fd);
    }

    /* 46 */
    {
        pthread_t thread;
        void *thread_result = (void *)1;
        char records[512];
        long count = 0;
        stress_fd = open("/proc/self", O_RDONLY | O_DIRECTORY);
        if (stress_fd < 0) fail(46);
        if (pthread_create(&thread, 0, rewinder, 0) != 0) fail(46);
        while (!stress_done) {
            count = syscall(SYS_getdents64, stress_fd, records,
                sizeof(records));
            if (count < 0) break;
        }
        stress_done = 1;
        pthread_join(thread, &thread_result);
        if (thread_result != 0) { errno = 0; fail(46); }
        if (count < 0) fail(46);
        close(stress_fd);
    }

    /* 47 */
    {
        long ids[1024];
        int count = list_numbers("/proc", ids, 1024, 0), k;
        if (count <= 0) fail(47);
        for (k = 0; k != count; ++k)
            if (ids[k] < 2 || ids[k] > 32767) {
                fprintf(stderr, "procfs-basic: /proc lists %ld\n", ids[k]);
                errno = 0;
                fail(47);
            }
    }

    /* 48, and the threads check 50 lists */
    {
        struct tid_report reports[2];
        pthread_t threads[2];
        char want[64];
        long ids[16], wanted[3];
        int k, count;
        memset(reports, 0, sizeof(reports));
        length = readlink("/proc/self", link, sizeof(link) - 1);
        if (length <= 0) fail(48);
        link[length] = '\0';
        if (strtol(link, 0, 10) != (long)getpid() || !numeric_name(link)) {
            errno = 0;
            fail(48);
        }
        if (own_tid() != (long)getpid()) { errno = 0; fail(48); }
        length = readlink("/proc/thread-self", link, sizeof(link) - 1);
        if (length <= 0) fail(48);
        link[length] = '\0';
        snprintf(want, sizeof(want), "%d/task/%ld", (int)getpid(), own_tid());
        if (strcmp(link, want) != 0) { errno = 0; fail(48); }
        if (pipe(hold_pipe) != 0) fail(48);
        for (k = 0; k != 2; ++k)
            if (pthread_create(&threads[k], 0, tid_thread, &reports[k]) != 0)
                fail(48);
        for (k = 0; k != 2; ++k) {
            if (!wait_ready(&reports[k])) { errno = 0; fail(48); }
            snprintf(want, sizeof(want), "%d/task/%ld", (int)getpid(),
                reports[k].tid);
            if (reports[k].tid == (long)getpid() ||
                    strcmp(reports[k].link, want) != 0) {
                errno = 0;
                fail(48);
            }
        }
        /* 50, the caller's own threads */
        snprintf(want, sizeof(want), "/proc/%d/task", (int)getpid());
        count = list_numbers(want, ids, 16, 1);
        wanted[0] = (long)getpid();
        wanted[1] = reports[0].tid;
        wanted[2] = reports[1].tid;
        if (!same_ids(ids, count, wanted, 3)) { errno = 0; fail(50); }
        close(hold_pipe[1]);
        for (k = 0; k != 2; ++k) pthread_join(threads[k], 0);
        close(hold_pipe[0]);
    }

    /* 49, and a forked child's threads (50) */
    {
        int report_pipe[2];
        long child_ids[2], ids[16];
        pid_t child;
        char path[64], *close_paren;
        int ppid, pgrp, session, count, status;
        char state;
        if (pipe(report_pipe) != 0 || pipe(hold_pipe) != 0) fail(49);
        child = fork();
        if (child < 0) fail(49);
        if (child == 0) {
            struct tid_report report;
            pthread_t thread;
            memset(&report, 0, sizeof(report));
            close(report_pipe[0]);
            close(hold_pipe[1]);
            child_ids[0] = (long)getpid();
            if (pthread_create(&thread, 0, tid_thread, &report) != 0 ||
                    !wait_ready(&report))
                _exit(1);
            child_ids[1] = report.tid;
            if (write(report_pipe[1], child_ids, sizeof(child_ids)) !=
                    (ssize_t)sizeof(child_ids))
                _exit(1);
            pthread_join(thread, 0);    /* until the parent closes */
            _exit(0);
        }
        close(report_pipe[1]);
        close(hold_pipe[0]);
        if (read(report_pipe[0], child_ids, sizeof(child_ids)) !=
                (ssize_t)sizeof(child_ids) || child_ids[0] != (long)child) {
            errno = 0;
            fail(49);
        }
        snprintf(path, sizeof(path), "/proc/%d/stat", (int)child);
        fd = open(path, O_RDONLY);
        if (fd < 0) fail(49);
        length = read_all(fd, text, sizeof(text));
        close(fd);
        close_paren = length > 0 ? strrchr(text, ')') : 0;
        if (close_paren == 0 || sscanf(close_paren + 1, " %c %d %d %d",
                &state, &ppid, &pgrp, &session) != 4) {
            errno = 0;
            fail(49);
        }
        if (ppid != (int)getpid() || pgrp != (int)getpgrp() ||
                session != (int)getsid(0)) {
            fprintf(stderr, "procfs-basic: child stat ppid %d pgrp %d "
                "session %d, want %d %d %d\n", ppid, pgrp, session,
                (int)getpid(), (int)getpgrp(), (int)getsid(0));
            errno = 0;
            fail(49);
        }
        snprintf(path, sizeof(path), "/proc/%d/status", (int)child);
        fd = open(path, O_RDONLY);
        if (fd < 0) fail(49);
        length = read_all(fd, text, sizeof(text));
        close(fd);
        {
            char *line = length > 0 ? strstr(text, "\nPPid:\t") : 0;
            if (line == 0 || atoi(line + 7) != (int)getpid()) {
                errno = 0;
                fail(49);
            }
        }
        /* 50, another process's threads */
        snprintf(path, sizeof(path), "/proc/%d/task", (int)child);
        count = list_numbers(path, ids, 16, 1);
        if (!same_ids(ids, count, child_ids, 2)) {
            int k;
            fprintf(stderr, "procfs-basic: child task lists %d:", count);
            for (k = 0; k < count; ++k) fprintf(stderr, " %ld", ids[k]);
            fprintf(stderr, ", want %ld %ld\n", child_ids[0], child_ids[1]);
            errno = 0;
            fail(50);
        }
        close(hold_pipe[1]);
        close(report_pipe[0]);
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
                WEXITSTATUS(status) != 0) {
            errno = 0;
            fail(49);
        }
    }

    /* 51 */
    if (geteuid() != 0) {
        if (!expect_errno(stat("/proc/1", &file_status), ENOENT)) fail(51);
        if (!expect_errno(open("/proc/1/stat", O_RDONLY), ENOENT)) fail(51);
    }

    /* 52 */
    fd = open("/proc/sys/kernel/pid_max", O_RDONLY);
    if (fd < 0) fail(52);
    length = read_all(fd, text, sizeof(text));
    close(fd);
    if (length <= 0 || strcmp(text, "32768\n") != 0) { errno = 0; fail(52); }

    /* 35: execs this fixture, so it runs last */
    {
        int carried = open("/proc/uptime", O_RDONLY);
        int closing = open("/proc/version", O_RDONLY | O_CLOEXEC);
        int path_only = open("/proc/uptime", O_PATH);
        char number[3][16];
        char *arguments[6];
        int flags;
        if (carried < 0 || closing < 0 || path_only < 0) fail(35);
        /* an fd opened without O_CLOEXEC is not close-on-exec, and one
           opened with it is */
        flags = fcntl(carried, F_GETFD);
        if (flags < 0 || (flags & FD_CLOEXEC) != 0) {
            errno = 0;
            fail(35);
        }
        flags = fcntl(closing, F_GETFD);
        if (flags < 0 || (flags & FD_CLOEXEC) == 0) {
            errno = 0;
            fail(35);
        }
        snprintf(number[0], sizeof(number[0]), "%d", carried);
        snprintf(number[1], sizeof(number[1]), "%d", closing);
        snprintf(number[2], sizeof(number[2]), "%d", path_only);
        arguments[0] = argv[0];
        arguments[1] = "carry";
        arguments[2] = number[0];
        arguments[3] = number[1];
        arguments[4] = number[2];
        arguments[5] = 0;
        execv(argv[0], arguments);
        fail(35);
    }
    return 0;
}
