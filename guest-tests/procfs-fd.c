/*
 * /proc/self/fd (Phase 5 part 2, Task 5).
 *
 * Exit codes (also printed on stderr as "procfs-fd: check N failed"):
 *   10  the listing is exactly the fds the fixture holds, below the limit
 *   11  each fd/N link names its object (path, /dev/null, pipe, socket,
 *       anon inodes, procfs path)
 *   12  open(/proc/self/fd/N) opens the same file
 *   13  a closed fd leaves the listing and its link is ENOENT
 *   14  task/<tid>/fd and thread-self/fd are the same table
 *   15  fd/ is dr-x------, a link is lrwxrwxrwx sized by its target
 *   16  an unlinked file or removed directory ends in " (deleted)"; a
 *       renamed one keeps the path it was opened by, with no suffix
 *   17  a link for a number that is not open is ENOENT
 *   18  a second thread opening and closing files never breaks a listing
 *   19  open(fd/N) reaches the object: a pipe's read end reads the pipe
 *       (also through a rootfs link to fd/, and /dev/fd/N when the rootfs
 *       has it), stat gives the pipe,
 *       a deleted file reopens with its own offset, and a socket or an
 *       eventfd is ENXIO
 *   20  fd/N of /dev/null and of a pty slave reaches the device: stat is
 *       the character device, access, open + write (read back on the
 *       master) and an O_CREAT open work and create nothing; fd/N of
 *       the pty master reads /dev/ptmx and stats and opens as the master
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define MAX_FDS 4096

static void fail(int check)
{
    fprintf(stderr, "procfs-fd: check %d failed (errno %d)\n", check, errno);
    exit(check);
}

static int expect_errno(long result, int error)
{
    return result == -1 && errno == error;
}

/* Reads directory into set[] (1 per fd), leaving out the directory's own
   descriptor.  The number of entries, or -1 when a name isn't a number
   (or anything else is wrong). */
static int list_fds(const char *directory, unsigned char *set)
{
    DIR *stream = opendir(directory);
    struct dirent *entry;
    int count = 0, own;
    if (stream == 0) return -1;
    own = dirfd(stream);
    memset(set, 0, MAX_FDS);
    while ((entry = readdir(stream)) != 0) {
        char *end;
        long number;
        if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0) continue;
        errno = 0;
        number = strtol(entry->d_name, &end, 10);
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9' ||
                *end != '\0' || number < 0 || number >= MAX_FDS ||
                set[number]) {
            closedir(stream);
            return -1;
        }
        if (number == own) continue;
        set[number] = 1;
        ++count;
    }
    closedir(stream);
    return count;
}

static int link_is(int fd, const char *expected)
{
    char path[64], text[4096];
    ssize_t length;
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    length = readlink(path, text, sizeof(text) - 1);
    if (length < 0) {
        fprintf(stderr, "procfs-fd: readlink %s failed\n", path);
        return 0;
    }
    text[length] = '\0';
    if (strcmp(text, expected) == 0) return 1;
    fprintf(stderr, "procfs-fd: %s -> \"%s\", expected \"%s\"\n", path,
        text, expected);
    return 0;
}

static int link_is_format(int fd, const char *format, unsigned long long n)
{
    char expected[128];
    snprintf(expected, sizeof(expected), format, n);
    return link_is(fd, expected);
}

static unsigned long long inode_of(int fd)
{
    struct stat status;
    if (fstat(fd, &status) != 0) return 0;
    return (unsigned long long)status.st_ino;
}

struct worker {
    volatile int stop, done;
    volatile unsigned long cycles;
};

/* Check 20 for one device fd: its link names device, and stat, access,
   open + write and an O_CREAT open through the link all reach the device
   (a character device with fd's inode), never a file in the rootfs.  With
   a pty master (else -1), what the link's write sent reads back there. */
static int same_device(int fd, const char *device, int master)
{
    struct stat want, got;
    char path[64], byte;
    const char *step = "fstat/readlink";
    int copy, ok = 0;

    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    if (fstat(fd, &want) != 0 || !S_ISCHR(want.st_mode) ||
            !link_is(fd, device)) goto done;
    step = "stat";
    if (stat(path, &got) != 0 || !S_ISCHR(got.st_mode) ||
            got.st_ino != want.st_ino || got.st_rdev != want.st_rdev)
        goto done;
    step = "access";
    if (access(path, W_OK) != 0) goto done;
    step = "open/write";
    copy = open(path, O_WRONLY | O_NOCTTY);
    if (copy < 0) goto done;
    ok = write(copy, "z\n", 2) == 2 && fstat(copy, &got) == 0 &&
        S_ISCHR(got.st_mode) && got.st_ino == want.st_ino;
    close(copy);
    if (!ok) goto done;
    ok = 0;
    step = "read back on the master";
    if (master >= 0 && (read(master, &byte, 1) != 1 || byte != 'z'))
        goto done;
    step = "O_CREAT open";
    copy = open(path, O_WRONLY | O_CREAT | O_NOCTTY, 0644);
    if (copy < 0) goto done;
    ok = fstat(copy, &got) == 0 && S_ISCHR(got.st_mode) &&
        got.st_ino == want.st_ino;
    close(copy);
done:
    if (!ok)
        fprintf(stderr, "procfs-fd: %s (%s) via %s failed (errno %d)\n",
            device, step, path, errno);
    return ok;
}

static void *worker_main(void *argument)
{
    struct worker *worker = argument;
    unsigned long count;
    /* ~200 cycles/s against back-to-back listings on the Passport. */
    for (count = 0; count != 1000 && !worker->stop; ++count) {
        int a = open("/dev/null", O_RDONLY);
        int b = open("/", O_RDONLY | O_DIRECTORY);
        int pair[2];
        if (pipe(pair) == 0) {
            close(pair[0]);
            close(pair[1]);
        }
        if (a >= 0) close(a);
        if (b >= 0) close(b);
        worker->cycles = count + 1;
    }
    worker->done = 1;
    return 0;
}

int main(void)
{
    static unsigned char base[MAX_FDS], now[MAX_FDS], task[MAX_FDS];
    unsigned char expected[MAX_FDS];
    char path[256], target[256], text[256], dir_path[] = "/tmp/procfs-fd-dir";
    char file_path[] = "/tmp/procfs-fd-file", moved[] = "/tmp/procfs-fd-moved";
    const char *devfd_link = "/tmp/procfs-fd-devfd";
    int file, directory, pipe_fds[2], pair[2], event, epoll, timer, signals;
    int notify, proc, null, copy, count, i, overlapped, master, slave;
    char pty_name[64];
    const char *name;
    struct stat status, again;
    struct rlimit limit;
    sigset_t mask;
    pthread_t thread;
    struct worker worker;
    long tid;

    alarm(20);

    /* 10 */
    count = list_fds("/proc/self/fd", base);
    if (count < 3 || !base[0] || !base[1] || !base[2]) fail(10);
    getrlimit(RLIMIT_NOFILE, &limit);
    for (i = 0; i != MAX_FDS; ++i)
        if (base[i] && (rlim_t)i >= limit.rlim_cur) fail(10);

    rmdir(dir_path);
    unlink(file_path);
    unlink(moved);
    if (mkdir(dir_path, 0755) != 0) fail(10);
    file = open(file_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    directory = open(dir_path, O_RDONLY | O_DIRECTORY);
    event = eventfd(0, 0);
    epoll = epoll_create1(0);
    timer = timerfd_create(CLOCK_MONOTONIC, 0);
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    signals = signalfd(-1, &mask, 0);
    notify = inotify_init();
    proc = open("/proc/version", O_RDONLY);
    null = open("/dev/null", O_RDWR);
    if (null < 0 || file < 0 || directory < 0 || pipe(pipe_fds) != 0 ||
            socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0 || event < 0 ||
            epoll < 0 || timer < 0 || signals < 0 || notify < 0 ||
            proc < 0)
        fail(10);
    memcpy(expected, base, sizeof(expected));
    expected[file] = expected[directory] = expected[pipe_fds[0]] =
        expected[pipe_fds[1]] = expected[pair[0]] = expected[pair[1]] =
        expected[event] = expected[epoll] = expected[timer] =
        expected[signals] = expected[notify] = expected[proc] =
        expected[null] = 1;
    if (list_fds("/proc/self/fd", now) < 0 ||
            memcmp(now, expected, sizeof(now)) != 0)
        fail(10);

    /* 11 */
    if (!link_is(file, file_path) || !link_is(directory, dir_path) ||
            !link_is(null, "/dev/null") ||
            !link_is_format(pipe_fds[0], "pipe:[%llu]",
                inode_of(pipe_fds[0])) ||
            !link_is_format(pipe_fds[1], "pipe:[%llu]",
                inode_of(pipe_fds[1])) ||
            !link_is_format(pair[0], "socket:[%llu]", inode_of(pair[0])) ||
            !link_is_format(pair[1], "socket:[%llu]", inode_of(pair[1])) ||
            !link_is(event, "anon_inode:[eventfd]") ||
            !link_is(epoll, "anon_inode:[eventpoll]") ||
            !link_is(timer, "anon_inode:[timerfd]") ||
            !link_is(signals, "anon_inode:[signalfd]") ||
            !link_is(notify, "anon_inode:inotify") ||
            !link_is(proc, "/proc/version"))
        fail(11);

    /* 12 */
    snprintf(path, sizeof(path), "/proc/self/fd/%d", file);
    copy = open(path, O_RDONLY);
    if (copy < 0 || fstat(file, &status) != 0 || fstat(copy, &again) != 0 ||
            status.st_ino != again.st_ino || status.st_dev != again.st_dev)
        fail(12);
    close(copy);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", directory);
    copy = open(path, O_RDONLY | O_DIRECTORY);
    if (copy < 0 || fstat(directory, &status) != 0 ||
            fstat(copy, &again) != 0 || status.st_ino != again.st_ino)
        fail(12);
    close(copy);

    /* 13 */
    close(notify);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", notify);
    if (!expect_errno(readlink(path, text, sizeof(text)), ENOENT))
        fail(13);
    expected[notify] = 0;
    if (list_fds("/proc/self/fd", now) < 0 ||
            memcmp(now, expected, sizeof(now)) != 0)
        fail(13);

    /* 14 */
    tid = syscall(SYS_gettid);
    snprintf(path, sizeof(path), "/proc/self/task/%ld/fd", tid);
    if (list_fds(path, task) < 0 || memcmp(task, expected, sizeof(task)) != 0)
        fail(14);
    if (list_fds("/proc/thread-self/fd", task) < 0 ||
            memcmp(task, expected, sizeof(task)) != 0)
        fail(14);
    snprintf(path, sizeof(path), "/proc/self/task/%ld/fd/%d", tid, file);
    {
        ssize_t length = readlink(path, target, sizeof(target) - 1);
        if (length != (ssize_t)strlen(file_path)) fail(14);
        target[length] = '\0';
        if (strcmp(target, file_path) != 0) fail(14);
    }

    /* 15 */
    if (lstat("/proc/self/fd", &status) != 0 ||
            status.st_mode != (S_IFDIR | 0500))
        fail(15);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", file);
    if (lstat(path, &status) != 0 || status.st_mode != (S_IFLNK | 0777) ||
            status.st_size != (off_t)strlen(file_path))
        fail(15);
    if (!expect_errno(open(path, O_RDONLY | O_NOFOLLOW), ELOOP)) fail(15);

    /* 16 */
    if (unlink(file_path) != 0) fail(16);
    snprintf(text, sizeof(text), "%s (deleted)", file_path);
    if (!link_is(file, text)) fail(16);
    if (rename(dir_path, moved) != 0) fail(16);
    if (!link_is(directory, dir_path)) fail(16);
    if (rmdir(moved) != 0) fail(16);
    snprintf(text, sizeof(text), "%s (deleted)", dir_path);
    if (!link_is(directory, text)) fail(16);

    /* 17 */
    if (!expect_errno(readlink("/proc/self/fd/4000", text, sizeof(text)),
                ENOENT) ||
            !expect_errno(readlink("/proc/self/fd/x", text, sizeof(text)),
                ENOENT) ||
            !expect_errno(readlink("/proc/self/fd/01", text, sizeof(text)),
                ENOENT) ||
            !expect_errno(readlink("/proc/self/fd/-1", text, sizeof(text)),
                ENOENT))
        fail(17);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", (int)limit.rlim_cur);
    if (!expect_errno(readlink(path, text, sizeof(text)), ENOENT)) fail(17);

    /* 18 */
    {
        struct timespec begin, end;
        clock_gettime(CLOCK_MONOTONIC, &begin);
        for (i = 0; i != 50; ++i)
            if (list_fds("/proc/self/fd", now) < 0) fail(18);
        clock_gettime(CLOCK_MONOTONIC, &end);
        fprintf(stderr, "procfs-fd: idle listing %.2f ms\n",
            ((end.tv_sec - begin.tv_sec) * 1e3 +
             (end.tv_nsec - begin.tv_nsec) / 1e6) / 50);
        snprintf(path, sizeof(path), "/proc/self/fd/%d", proc);
        clock_gettime(CLOCK_MONOTONIC, &begin);
        for (i = 0; i != 200; ++i)
            if (readlink(path, text, sizeof(text)) < 0) fail(18);
        clock_gettime(CLOCK_MONOTONIC, &end);
        fprintf(stderr, "procfs-fd: readlink %.3f ms\n",
            ((end.tv_sec - begin.tv_sec) * 1e3 +
             (end.tv_nsec - begin.tv_nsec) / 1e6) / 200);
    }
    worker.stop = worker.done = 0;
    worker.cycles = 0;
    if (pthread_create(&thread, 0, worker_main, &worker) != 0) fail(18);
    overlapped = 0;
    for (i = 0; i < 200 || !worker.done; ++i) {
        int n, j;
        n = list_fds("/proc/self/fd", now);
        if (n < 0) fail(18);
        for (j = 0; j != MAX_FDS; ++j) {
            if (expected[j] && !now[j]) fail(18);
            if (now[j] && (rlim_t)j >= limit.rlim_cur) fail(18);
        }
        if (worker.cycles != 0 && !worker.done)
            ++overlapped;
    }
    fprintf(stderr, "procfs-fd: %d listings, %lu worker cycles\n", i,
        worker.cycles);
    worker.stop = 1;
    pthread_join(thread, 0);
    if (overlapped == 0) fail(18);
    if (list_fds("/proc/self/fd", now) < 0 ||
            memcmp(now, expected, sizeof(now)) != 0)
        fail(18);

    /* 19 */
    if (write(pipe_fds[1], "hi", 2) != 2) fail(19);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", pipe_fds[0]);
    copy = open(path, O_RDONLY);
    if (copy < 0 || copy == pipe_fds[0] || read(copy, text, 2) != 2 ||
            memcmp(text, "hi", 2) != 0)
        fail(19);
    close(copy);
    if (stat(path, &status) != 0 || !S_ISFIFO(status.st_mode) ||
            (unsigned long long)status.st_ino != inode_of(pipe_fds[0]))
        fail(19);
    /* Through a rootfs link to fd/, as /dev/fd is; and /dev/fd itself
       when the rootfs has it. */
    unlink(devfd_link);
    if (symlink("/proc/self/fd", devfd_link) != 0) fail(19);
    for (i = 0; i != 2; ++i) {
        const char *base = i == 0 ? devfd_link : "/dev/fd";
        if (i == 1 && stat("/dev/fd", &again) != 0) {
            fprintf(stderr, "procfs-fd: no /dev/fd in this rootfs\n");
            break;
        }
        if (write(pipe_fds[1], "yo", 2) != 2) fail(19);
        snprintf(path, sizeof(path), "%s/%d", base, pipe_fds[0]);
        copy = open(path, O_RDONLY);
        if (copy < 0 || read(copy, text, 2) != 2 ||
                memcmp(text, "yo", 2) != 0)
            fail(19);
        close(copy);
    }
    unlink(devfd_link);
    if (pwrite(file, "abcdef", 6, 0) != 6 || lseek(file, 6, SEEK_SET) != 6)
        fail(19);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", file);
    copy = open(path, O_RDONLY);
    if (copy < 0 || read(copy, text, 3) != 3 || memcmp(text, "abc", 3) != 0 ||
            lseek(file, 0, SEEK_CUR) != 6 || fstat(copy, &status) != 0 ||
            fstat(file, &again) != 0 || status.st_ino != again.st_ino)
        fail(19);
    snprintf(text, sizeof(text), "%s (deleted)", file_path);
    if (!link_is(copy, text)) fail(19);
    close(copy);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", pair[0]);
    if (!expect_errno(open(path, O_RDWR), ENXIO)) fail(19);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", event);
    if (!expect_errno(open(path, O_RDWR), ENXIO)) fail(19);

    /* 20 */
    if (!same_device(null, "/dev/null", -1)) fail(20);
    master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0 ||
            (name = ptsname(master)) == 0 ||
            strncmp(name, "/dev/pts/", 9) != 0) {
        fprintf(stderr, "procfs-fd: no pty pair (master %d)\n", master);
        fail(20);
    }
    snprintf(pty_name, sizeof(pty_name), "%s", name);
    slave = open(pty_name, O_RDWR | O_NOCTTY);
    if (slave < 0)
        fprintf(stderr, "procfs-fd: open %s failed\n", pty_name);
    if (slave < 0 || !same_device(slave, pty_name, master)) fail(20);
    /* The master's link is /dev/ptmx: stat and open act on the fd. */
    snprintf(path, sizeof(path), "/proc/self/fd/%d", master);
    i = (int)readlink(path, text, sizeof(text) - 1);
    text[i < 0 ? 0 : i] = '\0';
    copy = -1;
    if (strcmp(text, "/dev/ptmx") != 0 ||
            stat(path, &status) != 0 || !S_ISCHR(status.st_mode) ||
            (copy = open(path, O_RDWR | O_NOCTTY)) < 0 ||
            fstat(copy, &status) != 0 || !S_ISCHR(status.st_mode)) {
        fprintf(stderr, "procfs-fd: the pty master %s (-> %s) failed\n",
            path, text);
        fail(20);
    }
    close(copy);
    close(slave);
    close(master);
    return 0;
}
