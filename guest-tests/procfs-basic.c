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
 *   18 mkdir, creat, unlink, rename, symlink, chmod, truncate and
 *      utimensat on /proc paths fail EACCES and create nothing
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
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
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

    (void)argc;
    alarm(20);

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
    if (!expect_errno(mkdir("/proc/x", 0755), EACCES) ||
            !expect_errno(open("/proc/newfile", O_CREAT | O_WRONLY, 0644),
                EACCES) ||
            !expect_errno(unlink("/proc/version"), EACCES) ||
            !expect_errno(rename("/proc/version", "/tmp/x"), EACCES) ||
            !expect_errno(symlink("/tmp", "/proc/l"), EACCES) ||
            !expect_errno(chmod("/proc/version", 0600), EACCES) ||
            !expect_errno(truncate("/proc/version", 0), EACCES) ||
            !expect_errno(utimensat(AT_FDCWD, "/proc/version", 0, 0), EACCES))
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
    return 0;
}
