/*
 * The process's own /proc (Phase 5 part 2, Task 2): /proc/self,
 * /proc/thread-self, /proc/<pid> and its exe and cwd links, symlink
 * semantics, and the procfs refusals of bind and rename (guest fixture,
 * musl).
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
 *   22 (last, it execs) execve("/proc/self/exe", ["x", "again"]) runs this
 *      fixture again, whose /proc/self/exe is still its guest path
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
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

    /* 22 (last) */
    {
        char *arguments[] = { "x", "again", 0 };
        if (setenv(EXE_VARIABLE, argv[0], 1) != 0) fail(22);
        execv("/proc/self/exe", arguments);
        fail(22);
    }
    return 0;
}
