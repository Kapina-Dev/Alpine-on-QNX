/*
 * Phase 6 part 3 probe: do QNX file modes keep setuid/setgid/sticky, how do
 * link counts behave, and are inode numbers reused (same-directory creates)?  Run natively
 * as the app user.  Usage: owner-probe SCRATCH_DIR (created, then removed).
 * Prints key=value lines.
 */
#define _QNX_SOURCE 1
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

/* Unlink a victim (optionally with data, optionally still open), then count
 * same-directory creates until one gets the victim's st_ino. */
static void inode_reuse(const char *dir, const char *label, size_t data,
                        int keep_open)
{
    char path[1024];
    char block[4096];
    struct stat st;
    ino_t victim;
    int fd, i;
    size_t done;

    snprintf(path, sizeof path, "%s/victim_%s", dir, label);
    fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0 || fstat(fd, &st) != 0) {
        printf("inode_reuse_creates_%s=setup-failed:%d\n", label, errno);
        return;
    }
    victim = st.st_ino;
    memset(block, 'x', sizeof block);
    for (done = 0; done < data; done += sizeof block)
        if (write(fd, block, sizeof block) != (ssize_t)sizeof block) {
            printf("inode_reuse_creates_%s=write-failed:%d\n", label, errno);
            close(fd);
            return;
        }
    if (!keep_open) {
        close(fd);
        fd = -1;
    }
    if (unlink(path) != 0) {
        printf("inode_reuse_creates_%s=unlink-failed:%d\n", label, errno);
        if (fd >= 0)
            close(fd);
        return;
    }
    for (i = 0; i < 1000; i++) {
        snprintf(path, sizeof path, "%s/r_%s_%d", dir, label, i);
        if (make_file(path) != 0 || stat(path, &st) != 0) {
            printf("inode_reuse_creates_%s=create-failed:%d\n", label, errno);
            if (fd >= 0)
                close(fd);
            return;
        }
        if (st.st_ino == victim) {
            printf("inode_reuse_creates_%s=%d\n", label, i + 1);
            if (fd >= 0)
                close(fd);
            return;
        }
    }
    printf("inode_reuse_creates_%s=none-in-1000\n", label);
    if (fd >= 0) {
        close(fd);
        snprintf(path, sizeof path, "%s/r_%s_after_close", dir, label);
        if (make_file(path) == 0 && stat(path, &st) == 0)
            printf("inode_reuse_after_close_%s=%s\n", label,
                   st.st_ino == victim ? "reused-on-next-create" : "no");
    }
}

static int copy_file(const char *from, const char *to)
{
    char buf[4096];
    ssize_t n;
    int rc = 0;
    int in = open(from, O_RDONLY);
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);

    if (in < 0 || out < 0)
        rc = -1;
    while (rc == 0 && (n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n)
            rc = -1;
    if (in >= 0)
        close(in);
    if (out >= 0)
        close(out);
    return rc;
}

/* Remove every file the probe created (all are plain files under dir or
 * dir/dir), then the directories. */
static void cleanup(const char *dir, const char *subdir)
{
    DIR *dp = opendir(dir);
    struct dirent *e;
    char path[1280];

    if (dp != NULL) {
        while ((e = readdir(dp)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            unlink(path);
        }
        closedir(dp);
    }
    rmdir(subdir);
    if (rmdir(dir) != 0)
        fprintf(stderr, "cleanup failed: %d\n", errno);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "owner-probe-scratch";
    char f[1024], d[1024], l[1024], x[1024];
    struct stat st;

    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        perror("mkdir");
        return 1;
    }
    snprintf(f, sizeof f, "%s/file", dir);
    snprintf(d, sizeof d, "%s/dir", dir);
    snprintf(l, sizeof l, "%s/link", dir);
    snprintf(x, sizeof x, "%s/exec", dir);
    if (make_file(f) != 0 || mkdir(d, 0755) != 0) {
        perror("setup");
        cleanup(dir, d);
        return 1;
    }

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

    inode_reuse(dir, "empty", 0, 0);
    inode_reuse(dir, "data64k", 65536, 0);
    inode_reuse(dir, "open", 4096, 1);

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

    cleanup(dir, d);
    return 0;
}
