/*
 * Phase 6 part 3 probe: do QNX file modes keep setuid/setgid/sticky, how do
 * link counts behave, and how fast are inode numbers reused?  Run natively
 * as the app user.  Usage: owner-probe SCRATCH_DIR (created, then removed).
 * Prints key=value lines.
 */
#define _QNX_SOURCE 1
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static void report_bit(const char *key, const char *path, mode_t bit,
                       mode_t mode)
{
    struct stat st;

    if (chmod(path, mode) != 0) {
        printf("%s=refused:%d\n", key, errno);
        return;
    }
    if (stat(path, &st) != 0) {
        printf("%s=stat-failed:%d\n", key, errno);
        return;
    }
    printf("%s=%s (mode=%04o)\n", key, (st.st_mode & bit) ? "kept" : "dropped",
           (unsigned)(st.st_mode & 07777));
}

static int make_file(const char *path)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    close(fd);
    return 0;
}

static long now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1000L + tv.tv_usec / 1000L;
}

static void inode_reuse(const char *dir, int round)
{
    char path[1024];
    struct stat st;
    ino_t victim;
    long t0;
    int i;

    snprintf(path, sizeof path, "%s/victim%d", dir, round);
    if (make_file(path) != 0 || stat(path, &st) != 0) {
        printf("inode_reuse_ms[%d]=setup-failed:%d\n", round, errno);
        return;
    }
    victim = st.st_ino;
    unlink(path);
    t0 = now_ms();
    for (i = 0; i < 1000; i++) {
        snprintf(path, sizeof path, "%s/r%d_%d", dir, round, i);
        if (make_file(path) != 0 || stat(path, &st) != 0) {
            printf("inode_reuse_ms[%d]=create-failed:%d\n", round, errno);
            return;
        }
        if (st.st_ino == victim) {
            printf("inode_reuse_ms[%d]=%ld (after %d creates)\n", round,
                   now_ms() - t0, i + 1);
            return;
        }
    }
    printf("inode_reuse_ms[%d]=none-in-1000\n", round);
}

static int copy_file(const char *from, const char *to)
{
    char buf[4096];
    ssize_t n;
    int in = open(from, O_RDONLY);
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);

    if (in < 0 || out < 0)
        return -1;
    while ((n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n)
            return -1;
    close(in);
    close(out);
    return 0;
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "owner-probe-scratch";
    char f[1024], d[1024], l[1024], x[1024], cmd[2200];
    struct stat st;
    int round;

    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        perror("mkdir");
        return 1;
    }
    snprintf(f, sizeof f, "%s/file", dir);
    snprintf(d, sizeof d, "%s/dir", dir);
    snprintf(l, sizeof l, "%s/link", dir);
    snprintf(x, sizeof x, "%s/exec", dir);
    make_file(f);
    mkdir(d, 0755);

    report_bit("chmod_setuid_file", f, S_ISUID, 04755);
    report_bit("chmod_setgid_file", f, S_ISGID, 02755);
    report_bit("chmod_setgid_dir", d, S_ISGID, 02755);
    report_bit("chmod_sticky_dir", d, S_ISVTX, 01777);

    if (link(f, l) != 0 || stat(f, &st) != 0)
        printf("nlink_after_link=failed:%d\n", errno);
    else
        printf("nlink_after_link=%lu\n", (unsigned long)st.st_nlink);
    unlink(l);
    if (stat(f, &st) != 0)
        printf("nlink_after_unlink=failed:%d\n", errno);
    else
        printf("nlink_after_unlink=%lu\n", (unsigned long)st.st_nlink);

    for (round = 0; round < 3; round++)
        inode_reuse(dir, round);

    if (copy_file("/bin/true", x) != 0 && copy_file("/bin/ls", x) != 0) {
        printf("exec_setuid_kept=setup-failed:%d\n", errno);
    } else {
        report_bit("exec_setuid_kept", x, S_ISUID, 04755);
        if (copy_file("/bin/true", x) != 0)
            copy_file("/bin/ls", x);
        if (stat(x, &st) != 0)
            printf("exec_setuid_after_overwrite=stat-failed:%d\n", errno);
        else
            printf("exec_setuid_after_overwrite=%s (mode=%04o)\n",
                   (st.st_mode & S_ISUID) ? "kept" : "dropped",
                   (unsigned)(st.st_mode & 07777));
    }

    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "cleanup failed\n");
    return 0;
}
