/*
 * File owners kept by the owner store (Phase 6 part 3, guest fixture,
 * musl).  Runs as root; works in /tmp/owner-test (created fresh).  The
 * exit code is the failing check's number, also printed on stderr with
 * errno; alarm(60) guards against a hang.
 *   1 a new file stats 0:0
 *   2 chown(f, 10001, 10002): stat and fstat on an open fd read it back
 *   3 a hard link shares the owner; rename keeps it; unlinking one of two
 *     links keeps the other's
 *   4 chown(f, -1, 3003) keeps the uid; chown(f, 0, 0) reads 0:0
 *   5 lchown on a symlink changes the link only
 *   6 a child dropped to 10001 (gid 10002, groups {3004}) creates a file:
 *     10001:10002; chown(own, -1, 3004) works, (own, -1, 3005) and
 *     (own, 0, -1) are EPERM, (own, 10001, -1) works
 *   7 in a directory owned 10001:10002 with mode 02775, root's new file
 *     and directory read 0:10002
 *   8 unlinking the last link of a chowned file forgets it: new files
 *     created until one reuses the inode (2000 at most, else
 *     "reuse=unseen") read 0:0
 *   10 /.linuxemu-owners: stat is ENOENT, a listing of / lacks it,
 *     open(O_CREAT) is EACCES
 *   11 /dev/null stats 0:0
 *   12 access(R_OK) of a mode-0000 file is 0 for root; a dropped child's
 *     access(R_OK) of a 0600 0:0 file is EACCES, yet open(O_RDONLY) works
 *     (report only)
 *   11 also: chown of /dev/null (off the rootfs) works, still 0:0
 *   13 chown of a mode 06755 file clears setuid and setgid, chown(f, -1,
 *     -1) included
 *   14 open(O_CREAT) of an existing file in a mode 0555 directory works
 * Prints owner_store=ok.
 *
 * Check 9 (native delete heals) and 8b (unlink forgot the entry, seen
 * through a file created natively) need the harness between two runs:
 *   phase1   prints "heal <guest path> <ino>" for a chowned file the
 *            harness deletes natively, and "forget <guest dir> <ino>" for
 *            a chowned file it unlinked as the guest
 *   phase2 HEAL_INO NATIVE_NAME
 *            9: creates files as root next to the deleted one until one
 *            reuses HEAL_INO (else reuse=unseen) and reads 0:0;
 *            8b: NATIVE_NAME (a guest path, or "-") is a file the harness
 *            created natively that reuses the forgotten inode: reads 0:0
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define DIR_ "/tmp/owner-test"

static int fail(int check)
{
    fprintf(stderr, "owner-store: check %d failed (errno %d)\n", check,
        errno);
    exit(check);
}

static void want_owner(const char *path, int follow, unsigned uid,
    unsigned gid, int check)
{
    struct stat st;
    int r = follow ? stat(path, &st) : lstat(path, &st);

    if (r != 0) fail(check);
    if (st.st_uid != uid || st.st_gid != gid) {
        fprintf(stderr, "owner-store: %s is %u:%u, want %u:%u\n", path,
            (unsigned)st.st_uid, (unsigned)st.st_gid, uid, gid);
        errno = 0;
        fail(check);
    }
}

static void make_file(const char *path, mode_t mode, int check)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);

    if (fd < 0 || close(fd) != 0) fail(check);
}

static ino_t inode_of(const char *path, int check)
{
    struct stat st;

    if (lstat(path, &st) != 0) fail(check);
    return st.st_ino;
}

/* Create dir/r<n> until one has inode ino; its name, or 0 (all removed
   but the match). */
static char *create_until(const char *dir, ino_t ino, int check)
{
    static char name[256];
    char other[256];
    int n;

    for (n = 0; n < 2000; n++) {
        snprintf(name, sizeof(name), "%s/r%d", dir, n);
        make_file(name, 0644, check);
        if (inode_of(name, check) == ino) {
            int k;
            for (k = 0; k < n; k++) {
                snprintf(other, sizeof(other), "%s/r%d", dir, k);
                unlink(other);
            }
            return name;
        }
    }
    for (n = 0; n < 2000; n++) {
        snprintf(other, sizeof(other), "%s/r%d", dir, n);
        unlink(other);
    }
    return 0;
}

/* Fork a child dropped to uid 10001, gid 10002, groups {3004}; it runs
   body and exits with its result; returns that or fails check. */
static void dropped(int (*body)(void), int check)
{
    pid_t child = fork();
    int status;

    if (child < 0) fail(check);
    if (child == 0) {
        gid_t groups[1] = { 3004 };
        if (setgroups(1, groups) != 0 || setgid(10002) != 0 ||
                setuid(10001) != 0)
            _exit(90);
        _exit(body());
    }
    if (waitpid(child, &status, 0) != child) fail(check);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "owner-store: dropped child status %#x\n", status);
        errno = 0;
        fail(check);
    }
}

static int child_owner(const char *path, unsigned uid, unsigned gid)
{
    struct stat st;
    return stat(path, &st) == 0 && st.st_uid == uid && st.st_gid == gid;
}

static int check6_body(void)
{
    const char *f = DIR_ "/c6/own";

    make_file(f, 0644, 6);
    if (!child_owner(f, 10001, 10002)) return 61;
    if (chown(f, (uid_t)-1, 3004) != 0) return 62;
    if (!child_owner(f, 10001, 3004)) return 63;
    if (chown(f, (uid_t)-1, 3005) == 0 || errno != EPERM) return 64;
    if (chown(f, 0, (gid_t)-1) == 0 || errno != EPERM) return 65;
    if (!child_owner(f, 10001, 3004)) return 66;
    if (chown(f, 10001, (gid_t)-1) != 0) return 67;
    return 0;
}

static int check12_body(void)
{
    const char *f = DIR_ "/secret";
    int fd;

    if (access(f, R_OK) == 0 || errno != EACCES) return 121;
    fd = open(f, O_RDONLY);
    if (fd < 0) return 122;
    close(fd);
    return 0;
}

static void check_hidden(void)
{
    struct stat st;
    struct dirent *e;
    DIR *d;
    int fd;

    if (stat("/.linuxemu-owners", &st) == 0 || errno != ENOENT) fail(10);
    if (lstat("/.linuxemu-owners", &st) == 0 || errno != ENOENT) fail(10);
    d = opendir("/");
    if (d == NULL) fail(10);
    while ((e = readdir(d)) != NULL)
        if (strncmp(e->d_name, ".linuxemu-owners", 16) == 0) {
            fprintf(stderr, "owner-store: / lists %s\n", e->d_name);
            errno = 0;
            fail(10);
        }
    closedir(d);
    fd = open("/.linuxemu-owners", O_RDWR | O_CREAT, 0600);
    if (fd >= 0 || errno != EACCES) fail(10);
}

static void prepare(void)
{
    if (system("rm -rf " DIR_) != 0) fail(9);
    if (mkdir(DIR_, 0755) != 0) fail(9);
}

static int phase1(void)
{
    const char *heal = DIR_ "/heal/f";
    const char *forget = DIR_ "/forget/g";

    prepare();
    if (mkdir(DIR_ "/heal", 0755) != 0 || mkdir(DIR_ "/forget", 0755) != 0)
        fail(9);
    make_file(heal, 0644, 9);
    if (chown(heal, 10001, 10002) != 0) fail(9);
    want_owner(heal, 1, 10001, 10002, 9);
    make_file(forget, 0644, 8);
    if (chown(forget, 10001, 10002) != 0) fail(8);
    printf("heal %s %lu\n", heal, (unsigned long)inode_of(heal, 9));
    printf("forget %s %lu\n", DIR_ "/forget",
        (unsigned long)inode_of(forget, 8));
    if (unlink(forget) != 0) fail(8);
    return 0;
}

static int phase2(const char *heal_ino, const char *native)
{
    char *name;

    alarm(300);
    name = create_until(DIR_ "/heal", (ino_t)strtoul(heal_ino, 0, 10), 9);
    if (name == 0) printf("reuse=unseen (check 9)\n");
    else want_owner(name, 1, 0, 0, 9);
    if (strcmp(native, "-") == 0) printf("reuse=unseen (check 8b)\n");
    else want_owner(native, 1, 0, 0, 8);
    printf("owner_store_phase2=ok\n");
    return 0;
}

int main(int argc, char **argv)
{
    const char *f = DIR_ "/f";
    struct stat st;
    char *name;
    ino_t ino;
    int fd;

    alarm(60);
    if (argc > 1 && strcmp(argv[1], "phase1") == 0) return phase1();
    if (argc > 3 && strcmp(argv[1], "phase2") == 0)
        return phase2(argv[2], argv[3]);
    if (getuid() != 0) fail(1);
    prepare();

    /* 1 */
    make_file(f, 0644, 1);
    want_owner(f, 1, 0, 0, 1);

    /* 2 */
    if (chown(f, 10001, 10002) != 0) fail(2);
    want_owner(f, 1, 10001, 10002, 2);
    fd = open(f, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) != 0) fail(2);
    close(fd);
    if (st.st_uid != 10001 || st.st_gid != 10002) {
        errno = 0;
        fail(2);
    }

    /* 3 */
    if (link(f, DIR_ "/hard") != 0) fail(3);
    want_owner(DIR_ "/hard", 1, 10001, 10002, 3);
    if (rename(DIR_ "/hard", DIR_ "/hard2") != 0) fail(3);
    want_owner(DIR_ "/hard2", 1, 10001, 10002, 3);
    if (unlink(DIR_ "/hard2") != 0) fail(3);
    want_owner(f, 1, 10001, 10002, 3);
    if (rename(f, DIR_ "/f2") != 0 || rename(DIR_ "/f2", f) != 0) fail(3);
    want_owner(f, 1, 10001, 10002, 3);

    /* 4 */
    if (chown(f, (uid_t)-1, 3003) != 0) fail(4);
    want_owner(f, 1, 10001, 3003, 4);
    if (chown(f, 0, 0) != 0) fail(4);
    want_owner(f, 1, 0, 0, 4);

    /* 5 */
    if (symlink("f", DIR_ "/link") != 0) fail(5);
    if (lchown(DIR_ "/link", 10003, 10004) != 0) fail(5);
    want_owner(DIR_ "/link", 0, 10003, 10004, 5);
    want_owner(f, 1, 0, 0, 5);
    want_owner(DIR_ "/link", 1, 0, 0, 5);

    /* 6 */
    if (mkdir(DIR_ "/c6", 0777) != 0 || chmod(DIR_ "/c6", 0777) != 0)
        fail(6);
    dropped(check6_body, 6);
    want_owner(DIR_ "/c6/own", 1, 10001, 3004, 6);

    /* 7 */
    if (mkdir(DIR_ "/sg", 0775) != 0) fail(7);
    if (chown(DIR_ "/sg", 10001, 10002) != 0) fail(7);
    if (chmod(DIR_ "/sg", 02775) != 0) fail(7);
    if (stat(DIR_ "/sg", &st) != 0 || (st.st_mode & 02000) == 0) {
        printf("setgid-dir=unsupported (check 7 skipped)\n");
    } else {
        make_file(DIR_ "/sg/new", 0644, 7);
        want_owner(DIR_ "/sg/new", 1, 0, 10002, 7);
        if (mkdir(DIR_ "/sg/sub", 0755) != 0) fail(7);
        want_owner(DIR_ "/sg/sub", 1, 0, 10002, 7);
    }

    /* 8 */
    if (mkdir(DIR_ "/c8", 0755) != 0) fail(8);
    make_file(DIR_ "/c8/x", 0644, 8);
    if (chown(DIR_ "/c8/x", 10001, 10002) != 0) fail(8);
    ino = inode_of(DIR_ "/c8/x", 8);
    if (unlink(DIR_ "/c8/x") != 0) fail(8);
    name = create_until(DIR_ "/c8", ino, 8);
    if (name == 0) printf("reuse=unseen (check 8)\n");
    else want_owner(name, 1, 0, 0, 8);

    /* 10 */
    check_hidden();

    /* 11 */
    want_owner("/dev/null", 1, 0, 0, 11);
    /* Off the rootfs: chown succeeds, stores nothing, still reads 0:0. */
    if (chown("/dev/null", 10001, 10002) != 0) fail(11);
    want_owner("/dev/null", 1, 0, 0, 11);

    /* 12 */
    make_file(DIR_ "/zero", 0000, 12);
    if (chmod(DIR_ "/zero", 0) != 0 || access(DIR_ "/zero", R_OK) != 0)
        fail(12);
    make_file(DIR_ "/secret", 0600, 12);
    if (chmod(DIR_ "/secret", 0600) != 0) fail(12);
    dropped(check12_body, 12);

    /* 13 */
    make_file(DIR_ "/suid", 0755, 13);
    if (chmod(DIR_ "/suid", 06755) != 0 || stat(DIR_ "/suid", &st) != 0)
        fail(13);
    if ((st.st_mode & 06000) != 06000) {
        printf("suid-bits=unsupported (check 13 skipped)\n");
    } else {
        /* chown(-1, -1) clears them too (Linux 5.15 chown_common). */
        if (chown(DIR_ "/suid", (uid_t)-1, (gid_t)-1) != 0) fail(13);
        if (stat(DIR_ "/suid", &st) != 0) fail(13);
        if ((st.st_mode & 06000) != 0) {
            fprintf(stderr, "owner-store: mode %o after chown(-1, -1)\n",
                (unsigned)st.st_mode);
            errno = 0;
            fail(13);
        }
        if (chmod(DIR_ "/suid", 06755) != 0) fail(13);
        if (chown(DIR_ "/suid", 10001, (gid_t)-1) != 0) fail(13);
        if (stat(DIR_ "/suid", &st) != 0) fail(13);
        if ((st.st_mode & 06000) != 0) {
            fprintf(stderr, "owner-store: mode %o after chown\n",
                (unsigned)st.st_mode);
            errno = 0;
            fail(13);
        }
    }

    /* 14: open(O_CREAT) of an existing file in a directory QNX won't let
       the QNX user create in: opened (the O_EXCL probe's error, EEXIST
       or not, never decides). */
    if (mkdir(DIR_ "/ro", 0755) != 0) fail(14);
    make_file(DIR_ "/ro/f", 0644, 14);
    if (chmod(DIR_ "/ro", 0555) != 0) fail(14);
    {
        int fd = open(DIR_ "/ro/f", O_RDWR | O_CREAT, 0644);
        if (fd < 0) fail(14);
        close(fd);
    }
    if (chmod(DIR_ "/ro", 0755) != 0) fail(14);

    if (system("rm -rf " DIR_) != 0) fail(9);
    printf("owner_store=ok\n");
    return 0;
}
