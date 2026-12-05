/*
 * Native test for src/guest_owner.c (the per-rootfs owner store).
 *
 *   guest-owner-test [--root DIR] [case...]
 *   guest-owner-test [--root DIR] --storm
 *
 * No case names: every case but storm.  Each case runs in its own forked
 * child against its own scratch rootfs directory DIR/<case>-<pid>
 * (default DIR build/owner-test-root, relative to the working directory),
 * which the parent removes after the child exits.  A passing case prints
 * guest_owner_test.<case>=ok; a failing check prints
 * "guest-owner-test: <case>: <check> (line N)" on stderr and the test
 * exits 1.  Built with -DGUEST_OWNER_TESTING (scripts/build-native-probes.sh)
 * from this file, src/guest_owner.c, src/guest_cred.c and
 * src/linux_diagnostics.c.
 *
 * Cases: basic persist reset off collide crash full churn reuse resetwait
 * fallback rebuild rebuildcrash diag grow growcrash growstorm lazy forkmap
 * ownrace ownstorm shrinkmap emfile growthread orphanodd readerblock
 * ownpid hostmode openhook, and storm (4 forked
 * writers plus a reader on one
 * store).  The start-time identity is faked (fake_identity).
 */
#define _QNX_SOURCE 1
#define _LARGEFILE64_SOURCE 1
#include "guest_owner.h"
#include "guest_cred.h"
#include "linux_diagnostics.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEV 0x1234u
#define INO(k) (1000000ull + (uint64_t)(k))
#define CAPACITY 65536                 /* the "full table" cases' maximum */
#define START_CAPACITY 4096

static const char *current_case;
static char case_root[512];

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "guest-owner-test: %s: %s (line %d, errno %d)\n", \
                current_case, #cond, __LINE__, errno); \
            return 1; \
        } \
    } while (0)

static int got(uint64_t ino, uint32_t uid, uint32_t gid)
{
    uint32_t u = 0xdead, g = 0xbeef;
    guest_owner_get(DEV, ino, &u, &g);
    return u == uid && g == gid;
}

/* A process's "start time": derived from its pid while it runs. */
static uint64_t fake_identity(pid_t pid)
{
    if (pid <= 0 || kill(pid, 0) != 0) return 0;
    return (uint64_t)pid * 1000u + 7u;
}

/* A live process unrelated to the store; kill it with SIGKILL. */
static pid_t sleeper(void)
{
    pid_t child = fork();
    if (child == 0) {
        alarm(60);
        for (;;) pause();
    }
    return child;
}

static double now_seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int case_basic(void)
{
    struct stat64 root, status;

    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_enabled() == 1);
    CHECK(guest_owner_count() == 0);
    CHECK(got(INO(1), 0, 0));
    CHECK(guest_owner_set(DEV, INO(1), 10001, 10002) == 0);
    CHECK(got(INO(1), 10001, 10002));
    CHECK(guest_owner_count() == 1);
    CHECK(guest_owner_set(DEV, INO(1), 10003, 10002) == 0);   /* update */
    CHECK(got(INO(1), 10003, 10002));
    CHECK(guest_owner_count() == 1);
    CHECK(guest_owner_set(DEV, INO(1), 0, 7) == 0);           /* gid only */
    CHECK(got(INO(1), 0, 7));
    CHECK(guest_owner_set(DEV, INO(1), 0, 0) == 0);
    CHECK(got(INO(1), 0, 0));
    CHECK(guest_owner_count() == 0);
    CHECK(guest_owner_set(DEV, INO(2), 5, 5) == 0);
    guest_owner_forget(DEV, INO(2));
    CHECK(got(INO(2), 0, 0));
    CHECK(guest_owner_count() == 0);
    guest_owner_forget(DEV, INO(3));                          /* absent */
    CHECK(guest_owner_count() == 0);
    CHECK(guest_owner_test_used_slots() == 0);  /* tombstones cleaned */
    /* Same inode on another device is another key. */
    CHECK(guest_owner_set(DEV, INO(4), 1, 1) == 0);
    {
        uint32_t u = 9, g = 9;
        guest_owner_get(DEV + 1, INO(4), &u, &g);
        CHECK(u == 0 && g == 0);
    }
    guest_owner_forget(DEV, INO(4));

    /* The file is 0600 and hidden in the root directory only. */
    {
        char path[600];
        struct stat64 file;
        snprintf(path, sizeof(path), "%s/%s", case_root, GUEST_OWNER_FILE);
        CHECK(stat64(path, &file) == 0);
        CHECK((file.st_mode & 0777) == 0600);
        CHECK(file.st_size >= 64 + (off64_t)START_CAPACITY * 32);
        CHECK(file.st_size < 64 + (off64_t)START_CAPACITY * 4 * 32);
        CHECK(guest_owner_test_capacity() == START_CAPACITY);
    }
    CHECK(stat64(case_root, &root) == 0);
    CHECK(guest_owner_hidden(root.st_dev, root.st_ino, GUEST_OWNER_FILE));
    CHECK(!guest_owner_hidden(root.st_dev, root.st_ino, "etc"));
    CHECK(!guest_owner_hidden(root.st_dev, root.st_ino + 1,
        GUEST_OWNER_FILE));
    CHECK(!guest_owner_hidden(root.st_dev, root.st_ino, ".linuxemu-ownersx"));
    /* Creation temp names are the name, ".", decimal digits: only those. */
    CHECK(guest_owner_hidden(root.st_dev, root.st_ino, ".linuxemu-owners.123"));
    CHECK(!guest_owner_hidden(root.st_dev, root.st_ino, ".linuxemu-owners."));
    CHECK(!guest_owner_hidden(root.st_dev, root.st_ino,
        ".linuxemu-owners.tmp"));
    CHECK(!guest_owner_hidden(root.st_dev, root.st_ino,
        ".linuxemu-owners.12x"));
    CHECK(guest_owner_on_rootfs(root.st_dev));
    CHECK(!guest_owner_on_rootfs(root.st_dev + 1));

    /* apply: rootfs files read the store, others by the QNX owner. */
    guest_owner_test_host_uid(4242);
    memset(&status, 0, sizeof(status));
    status.st_dev = root.st_dev;
    status.st_ino = 77;
    status.st_uid = 4242;
    status.st_gid = 4243;
    guest_owner_apply(&status);
    CHECK(status.st_uid == 0 && status.st_gid == 0);
    CHECK(guest_owner_set(root.st_dev, 77, 100, 101) == 0);
    status.st_uid = 4242;
    guest_owner_apply(&status);
    CHECK(status.st_uid == 100 && status.st_gid == 101);
    guest_owner_forget(root.st_dev, 77);
    status.st_dev = root.st_dev + 1;
    status.st_uid = 4242;
    status.st_gid = 4243;
    guest_owner_apply(&status);
    CHECK(status.st_uid == 0 && status.st_gid == 0);
    status.st_uid = 3000;
    status.st_gid = 3001;
    guest_owner_apply(&status);
    CHECK(status.st_uid == 3000 && status.st_gid == 3001);
    CHECK(guest_owner_count() == 0);
    return 0;
}

static int case_persist(void)
{
    pid_t child;
    int status;

    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_set(DEV, INO(10), 501, 502) == 0);
    CHECK(guest_owner_set(DEV, INO(11), 503, 504) == 0);
    CHECK(guest_owner_open(case_root) == 0);       /* unmap, map again */
    CHECK(got(INO(10), 501, 502));
    {
        /* The core's way: the root's dev and inode already known. */
        struct stat64 root;
        CHECK(stat64(case_root, &root) == 0);
        CHECK(guest_owner_open_root(case_root, root.st_dev,
            root.st_ino) == 0);
        CHECK(guest_owner_enabled() && got(INO(11), 503, 504));
        CHECK(guest_owner_open_root(NULL, 0, 0) == -ENOENT);
        CHECK(guest_owner_open(case_root) == 0);
    }
    CHECK(got(INO(11), 503, 504));
    CHECK(guest_owner_count() == 2);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        /* A fresh mapping in another process, and a write seen back. */
        if (guest_owner_open(case_root) != 0) _exit(2);
        if (!got(INO(10), 501, 502)) _exit(3);
        if (guest_owner_set(DEV, INO(12), 505, 506) != 0) _exit(4);
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(got(INO(12), 505, 506));
    CHECK(guest_owner_count() == 3);
    return 0;
}

static int copy_file(const char *from, const char *to)
{
    char buffer[65536];
    int in = open(from, O_RDONLY), out;
    ssize_t n;
    if (in < 0) return -1;
    out = open(to, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (out < 0) { close(in); return -1; }
    while ((n = read(in, buffer, sizeof(buffer))) > 0)
        if (write(out, buffer, (size_t)n) != n) n = -1;
    close(in);
    close(out);
    return n == 0 ? 0 : -1;
}

static int case_reset(void)
{
    char moved[600], from[700], to[700];

    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_set(DEV, INO(20), 601, 602) == 0);
    /* A copy of the rootfs: same file, different root directory inode. */
    snprintf(moved, sizeof(moved), "%s/copy", case_root);
    CHECK(mkdir(moved, 0755) == 0);
    snprintf(from, sizeof(from), "%s/%s", case_root, GUEST_OWNER_FILE);
    snprintf(to, sizeof(to), "%s/%s", moved, GUEST_OWNER_FILE);
    CHECK(copy_file(from, to) == 0);
    CHECK(guest_owner_open(moved) == 0);
    CHECK(guest_owner_enabled() == 1);
    CHECK(got(INO(20), 0, 0));
    CHECK(guest_owner_count() == 0);
    CHECK(guest_owner_test_used_slots() == 0);
    CHECK(guest_owner_set(DEV, INO(21), 1, 2) == 0);
    CHECK(guest_owner_open(moved) == 0);           /* no second reset */
    CHECK(got(INO(21), 1, 2));
    /* The original keeps its entries. */
    CHECK(guest_owner_open(case_root) == 0);
    CHECK(got(INO(20), 601, 602));
    CHECK(got(INO(21), 0, 0));
    return 0;
}

static int case_off(void)
{
    struct stat64 status;

    CHECK(chmod(case_root, 0555) == 0);
    CHECK(guest_owner_open(case_root) < 0);
    CHECK(guest_owner_enabled() == 0);
    CHECK(guest_owner_set(DEV, INO(30), 1, 1) == -EPERM);
    CHECK(guest_owner_set(DEV, INO(30), 0, 0) == 0);
    CHECK(got(INO(30), 0, 0));
    CHECK(guest_owner_count() == 0);
    /* Rootfs files still read 0:0. */
    CHECK(stat64(case_root, &status) == 0);
    guest_owner_test_host_uid(4242);
    status.st_uid = 4242;
    status.st_gid = 4243;
    guest_owner_apply(&status);
    CHECK(status.st_uid == 0 && status.st_gid == 0);
    chmod(case_root, 0755);
    return 0;
}

static uint32_t one_bucket(uint64_t dev, uint64_t ino)
{
    (void)dev;
    (void)ino;
    return CAPACITY - 3;               /* the region wraps the table end */
}

static int case_collide(void)
{
    int i;

    guest_owner_test_hash(one_bucket);
    CHECK(guest_owner_open(case_root) == 0);
    for (i = 0; i < 1000; i++)
        CHECK(guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 7) == 0);
    for (i = 0; i < 1000; i++)
        CHECK(got(INO(i), (uint32_t)i + 1, 7));
    CHECK(guest_owner_count() == 1000);
    for (i = 0; i < 1000; i += 2)
        guest_owner_forget(DEV, INO(i));
    for (i = 0; i < 1000; i++)
        CHECK(got(INO(i), i % 2 ? (uint32_t)i + 1 : 0, i % 2 ? 7 : 0));
    for (i = 0; i < 1000; i += 2)
        CHECK(guest_owner_set(DEV, INO(i + 5000), 9, 9) == 0);
    for (i = 0; i < 1000; i++)
        CHECK(got(INO(i), i % 2 ? (uint32_t)i + 1 : 0, i % 2 ? 7 : 0));
    for (i = 0; i < 1000; i += 2)
        CHECK(got(INO(i + 5000), 9, 9));
    CHECK(guest_owner_count() == 1000);
    CHECK(guest_owner_test_used_slots() == 1000);  /* tombstones reused */
    for (i = 0; i < 1000; i++) {
        guest_owner_forget(DEV, INO(i));
        guest_owner_forget(DEV, INO(i + 5000));
    }
    CHECK(guest_owner_count() == 0);
    CHECK(guest_owner_test_used_slots() == 0);
    guest_owner_test_hash(NULL);
    return 0;
}

/* A child dies at the given point while setting key; the parent then
   reads and writes within a second. */
static int crash_once(int point, uint64_t ino, uint32_t had_uid)
{
    pid_t child;
    int status;
    double start;

    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        guest_owner_test_die_at(point);
        guest_owner_set(DEV, ino, 4444, 4445);
        _exit(9);                      /* the hook did not fire */
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    start = now_seconds();
    {
        uint32_t u = 1, g = 1;
        guest_owner_get(DEV, ino, &u, &g);
        /* Unchanged, or lost: never the half-written pair. */
        CHECK((u == had_uid && g == had_uid) || (u == 0 && g == 0));
    }
    CHECK(now_seconds() - start < 1.0);
    start = now_seconds();
    CHECK(guest_owner_set(DEV, ino, 71, 72) == 0);
    CHECK(now_seconds() - start < 1.0);
    CHECK(got(ino, 71, 72));
    return 0;
}

static int case_crash(void)
{
    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_set(DEV, INO(40), 1, 1) == 0);
    CHECK(guest_owner_set(DEV, INO(41), 3, 3) == 0);
    CHECK(crash_once(1, INO(42), 0) == 0);     /* holds the lock */
    CHECK(crash_once(2, INO(43), 0) == 0);     /* new key left odd */
    CHECK(crash_once(2, INO(41), 3) == 0);     /* update left odd */
    CHECK(got(INO(40), 1, 1));
    /* The count was recounted after each takeover. */
    CHECK(guest_owner_count() == 4);
    /* A dead holder met again after re-opening the store. */
    {
        pid_t child = fork();
        int status;
        CHECK(child >= 0);
        if (child == 0) {
            guest_owner_test_die_at(2);
            guest_owner_set(DEV, INO(44), 5, 5);
            _exit(9);
        }
        CHECK(waitpid(child, &status, 0) == child);
        CHECK(guest_owner_open(case_root) == 0);
        CHECK(got(INO(44), 0, 0));
        CHECK(guest_owner_set(DEV, INO(44), 6, 6) == 0);
        CHECK(got(INO(44), 6, 6));
    }
    return 0;
}

static int case_full(void)
{
    int i, result;

    guest_owner_test_max_capacity(CAPACITY);
    CHECK(guest_owner_open(case_root) == 0);
    for (i = 0; i < CAPACITY; i++) {
        result = guest_owner_set(DEV, INO(i), 1, 1);
        if (result != 0)
            fprintf(stderr, "full: set %d -> %d\n", i, result);
        CHECK(result == 0);
    }
    CHECK(guest_owner_count() == CAPACITY);
    CHECK(guest_owner_set(DEV, INO(CAPACITY), 1, 1) == -ENOSPC);
    CHECK(guest_owner_set(DEV, INO(5), 2, 2) == 0);   /* update still ok */
    CHECK(got(INO(5), 2, 2));
    CHECK(got(INO(CAPACITY), 0, 0));
    CHECK(got(INO(CAPACITY - 1), 1, 1));
    guest_owner_forget(DEV, INO(5));
    CHECK(guest_owner_set(DEV, INO(CAPACITY), 1, 1) == 0); /* tombstone */
    for (i = 0; i <= CAPACITY; i++)
        guest_owner_forget(DEV, INO(i));
    CHECK(guest_owner_count() == 0);
    CHECK(guest_owner_test_used_slots() == 0);
    return 0;
}

static int case_churn(void)
{
    int i, result, peak = 0;
    double start = now_seconds();

    CHECK(guest_owner_open(case_root) == 0);
    for (i = 0; i < 200000; i++) {
        result = guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 1);
        if (result != 0)
            fprintf(stderr, "churn: set %d -> %d\n", i, result);
        CHECK(result == 0);
        if (i >= 1000) guest_owner_forget(DEV, INO(i - 1000));
        if (i % 1000 == 999) {
            int used = guest_owner_test_used_slots();
            if (used > peak) peak = used;
            CHECK(guest_owner_count() == 1000);
        }
    }
    for (i = 199000; i < 200000; i++)
        CHECK(got(INO(i), (uint32_t)i + 1, 1));
    for (i = 199000; i < 200000; i++)
        guest_owner_forget(DEV, INO(i));
    CHECK(guest_owner_count() == 0);
    CHECK(guest_owner_test_used_slots() == 0);
    printf("guest_owner_test.churn peak_used_slots=%d seconds=%.1f\n", peak,
        now_seconds() - start);
    CHECK(peak < 4000);
    return 0;
}

/* Wait up to limit seconds for child: 1 and *status when it ended. */
static int wait_for(pid_t child, double limit, int *status)
{
    double start = now_seconds();
    for (;;) {
        pid_t done = waitpid(child, status, WNOHANG);
        if (done == child) return 1;
        if (done < 0 || now_seconds() - start > limit) return 0;
        usleep(10000);
    }
}

/* The lock holder's identity: a live holder is waited for; a holder whose
   pid now names a process with another start time (pid reuse) is dead,
   and its lock is taken within a second. */
static int case_reuse(void)
{
    pid_t live, writer;
    int status;
    double start;

    CHECK(guest_owner_open(case_root) == 0);
    live = sleeper();
    CHECK(live > 0);
    guest_owner_test_lock((uint32_t)live, fake_identity(live));
    writer = fork();
    CHECK(writer >= 0);
    if (writer == 0) _exit(guest_owner_set(DEV, INO(50), 1, 1) == 0 ? 0 : 3);
    CHECK(!wait_for(writer, 0.5, &status));        /* waits for the holder */
    guest_owner_test_lock(0, 0);
    CHECK(wait_for(writer, 5.0, &status));
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(got(INO(50), 1, 1));

    guest_owner_test_lock((uint32_t)live, fake_identity(live) + 1);
    writer = fork();
    CHECK(writer >= 0);
    if (writer == 0) _exit(guest_owner_set(DEV, INO(51), 2, 2) == 0 ? 0 : 3);
    start = now_seconds();
    if (!wait_for(writer, 1.5, &status)) {
        kill(writer, SIGKILL);
        waitpid(writer, &status, 0);
        kill(live, SIGKILL);
        waitpid(live, &status, 0);
        CHECK(!"the reused pid's lock was not taken over");
    }
    printf("guest_owner_test.reuse takeover_seconds=%.3f\n",
        now_seconds() - start);
    CHECK(now_seconds() - start < 1.0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(got(INO(51), 2, 2));
    CHECK(got(INO(50), 1, 1));
    kill(live, SIGKILL);
    waitpid(live, &status, 0);
    return 0;
}

/* A store to reset (copied to another root) whose lock a live process
   holds: the reset waits for it, however long, and goes ahead once the
   holder is dead. */
static int case_resetwait(void)
{
    char moved[600], from[700], to[700];
    pid_t live, opener;
    int status;
    double start;

    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_set(DEV, INO(60), 3, 4) == 0);
    live = sleeper();
    CHECK(live > 0);
    guest_owner_test_lock((uint32_t)live, fake_identity(live));
    snprintf(moved, sizeof(moved), "%s/copy", case_root);
    CHECK(mkdir(moved, 0755) == 0);
    snprintf(from, sizeof(from), "%s/%s", case_root, GUEST_OWNER_FILE);
    snprintf(to, sizeof(to), "%s/%s", moved, GUEST_OWNER_FILE);
    CHECK(copy_file(from, to) == 0);
    guest_owner_test_lock(0, 0);
    opener = fork();
    CHECK(opener >= 0);
    if (opener == 0) {
        if (guest_owner_open(moved) != 0 || !guest_owner_enabled()) _exit(3);
        if (!got(INO(60), 0, 0) || guest_owner_count() != 0) _exit(4);
        _exit(0);
    }
    /* OWNER_RESETWAIT_SECONDS (default 5): how long the reset must keep
       waiting. */
    if (wait_for(opener, getenv("OWNER_RESETWAIT_SECONDS") != NULL ?
            atof(getenv("OWNER_RESETWAIT_SECONDS")) : 5.0, &status)) {
        fprintf(stderr, "resetwait: opener ended early, status %#x\n",
            status);
        kill(live, SIGKILL);
        waitpid(live, &status, 0);
        CHECK(!"the reset took the lock from a live holder");
    }
    kill(live, SIGKILL);
    waitpid(live, &status, 0);
    start = now_seconds();
    CHECK(wait_for(opener, 2.0, &status));
    CHECK(now_seconds() - start < 1.5);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(got(INO(60), 3, 4));                     /* the original kept */
    return 0;
}

/* Creation when link() fails: the store is made in place, and one that
   another process made meanwhile is never replaced. */
static int case_fallback(void)
{
    char fresh[600], path[700];
    struct stat64 status;

    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_set(DEV, INO(70), 7, 8) == 0);
    /* Seen as missing, then link fails: the existing store stays. */
    guest_owner_test_faults(1 | 2);
    CHECK(guest_owner_open(case_root) == 0);
    guest_owner_test_faults(0);
    CHECK(guest_owner_enabled());
    CHECK(got(INO(70), 7, 8));
    CHECK(guest_owner_count() == 1);
    snprintf(path, sizeof(path), "%s/%s.%d", case_root, GUEST_OWNER_FILE,
        (int)getpid());
    CHECK(stat64(path, &status) != 0 && errno == ENOENT); /* no temp left */
    /* A fresh root where link fails: made in place, and it persists. */
    snprintf(fresh, sizeof(fresh), "%s/fresh", case_root);
    CHECK(mkdir(fresh, 0755) == 0);
    guest_owner_test_faults(2);
    CHECK(guest_owner_open(fresh) == 0);
    guest_owner_test_faults(0);
    CHECK(guest_owner_enabled());
    CHECK(guest_owner_set(DEV, INO(71), 9, 9) == 0);
    CHECK(guest_owner_open(fresh) == 0);
    CHECK(got(INO(71), 9, 9));
    snprintf(path, sizeof(path), "%s/%s", fresh, GUEST_OWNER_FILE);
    CHECK(stat64(path, &status) == 0 && (status.st_mode & 0777) == 0600);
    return 0;
}

#define REBUILD_KEEP 100

/* Fill the table, delete all but the last REBUILD_KEEP keys (the most
   displaced ones), with a reader checking those meanwhile: then a miss
   touches fewer than 4096 slots and inserts work. */
static int case_rebuild(void)
{
    pid_t reader;
    int i, status, result;
    unsigned walk, worst = 0;
    double start = now_seconds();
    volatile int *stop;

    guest_owner_test_max_capacity(CAPACITY);
    CHECK(guest_owner_open(case_root) == 0);
    for (i = 0; i < CAPACITY; i++) {
        result = guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 5);
        if (result != 0) fprintf(stderr, "rebuild: set %d -> %d\n", i, result);
        CHECK(result == 0);
    }
    CHECK(guest_owner_count() == CAPACITY);
    stop = mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(stop != MAP_FAILED);
    *stop = 0;
    reader = fork();
    CHECK(reader >= 0);
    if (reader == 0) {
        unsigned zero = 0, reads = 0;
        alarm(300);
        while (!*stop) {
            int k = CAPACITY - REBUILD_KEEP + (int)(reads % REBUILD_KEEP);
            uint32_t u, g;
            guest_owner_get(DEV, INO(k), &u, &g);
            if (u == 0 && g == 0) zero++;
            else if (u != (uint32_t)k + 1 || g != 5) _exit(6); /* wrong */
            reads++;
        }
        printf("guest_owner_test.rebuild reader_reads=%u read_as_absent=%u\n",
            reads, zero);
        fflush(stdout);
        _exit(0);
    }
    for (i = 0; i < CAPACITY - REBUILD_KEEP; i++)
        guest_owner_forget(DEV, INO(i));
    *stop = 1;
    CHECK(waitpid(reader, &status, 0) == reader);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(guest_owner_count() == REBUILD_KEEP);
    for (i = 0; i < 2000; i++) {
        CHECK(got(INO(CAPACITY + 1000 + i), 0, 0));
        walk = guest_owner_test_last_walk();
        if (walk > worst) worst = walk;
    }
    printf("guest_owner_test.rebuild worst_miss_walk=%u rebuilds=%u "
        "used=%d seconds=%.1f\n", worst, guest_owner_test_rebuilds(),
        guest_owner_test_used_slots(), now_seconds() - start);
    CHECK(worst < 4096);
    for (i = CAPACITY - REBUILD_KEEP; i < CAPACITY; i++)
        CHECK(got(INO(i), (uint32_t)i + 1, 5));
    for (i = 0; i < 1000; i++)
        CHECK(guest_owner_set(DEV, INO(CAPACITY + i), 11, 12) == 0);
    for (i = 0; i < 1000; i++)
        CHECK(got(INO(CAPACITY + i), 11, 12));
    CHECK(guest_owner_count() == REBUILD_KEEP + 1000);
    return 0;
}

/* A writer dies inside a rebuild, mid-move (the entry in both slots):
   readers wait, take over and redo the rebuild; nothing is lost or
   duplicated. */
static int case_rebuildcrash(void)
{
    pid_t child;
    int i, status, progress;
    volatile int *done;

    guest_owner_test_max_capacity(CAPACITY);
    CHECK(guest_owner_open(case_root) == 0);
    for (i = 0; i < CAPACITY; i++)
        CHECK(guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 5) == 0);
    done = mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(done != MAP_FAILED);
    *done = -1;
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        guest_owner_test_die_at(3);
        for (i = 0; i < CAPACITY - REBUILD_KEEP; i++) {
            *done = i;                 /* being forgotten */
            guest_owner_forget(DEV, INO(i));
        }
        _exit(9);                      /* no rebuild moved anything */
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    progress = *done;
    CHECK(progress > 0);
    for (i = 0; i < CAPACITY; i++)
        CHECK(got(INO(i), i <= progress ? 0 : (uint32_t)i + 1,
            i <= progress ? 0 : 5));
    CHECK(guest_owner_count() == CAPACITY - progress - 1);
    printf("guest_owner_test.rebuildcrash died_at_key=%d used=%d\n",
        progress, guest_owner_test_used_slots());
    for (i = progress + 1; i < CAPACITY; i++)
        guest_owner_forget(DEV, INO(i));
    CHECK(guest_owner_count() == 0);
    CHECK(guest_owner_test_used_slots() == 0);
    return 0;
}

/* The diagnostics report so far, as text (the diag case checks the
   owner-store-off and owner-store-reset lines). */
static const char *diag_text(void)
{
    static char text[16384];
    char buffer[4096];
    uint32_t cursor = 0;
    size_t n, length = 0;
    while ((n = linux_diag_format(buffer, sizeof(buffer), "owner-test",
            (int32_t)getpid(), &cursor)) != 0 &&
            length + n < sizeof(text)) {
        memcpy(text + length, buffer, n);
        length += n;
    }
    text[length] = '\0';
    return text;
}

static int diag_has(const char *detail)
{
    char want[128];
    snprintf(want, sizeof(want), "detail=%s ", detail);
    return strstr(diag_text(), want) != NULL;
}

/* The line for detail says count=n (one line per detail, counted). */
static int diag_has_count(const char *detail, int n)
{
    char want[160];
    snprintf(want, sizeof(want), "count=%d detail=%s ", n, detail);
    return strstr(diag_text(), want) != NULL;
}

static int case_diag(void)
{
    char moved[600], from[700], to[700];
    struct stat64 status;

    linux_diag_set_enabled(1);
    CHECK(!diag_has("owner-store-off") && !diag_has("owner-store-reset"));
    CHECK(chmod(case_root, 0555) == 0);
    CHECK(guest_owner_open(case_root) < 0);
    CHECK(chmod(case_root, 0755) == 0);
    CHECK(diag_has("owner-store-off"));
    linux_diag_reset();
    /* No rootfs: off, said so; the real user's files read 0:0. */
    CHECK(guest_owner_open(NULL) == -ENOENT);
    CHECK(diag_has("owner-store-off"));
    CHECK(!guest_owner_enabled());
    guest_owner_test_host_uid(4242);
    memset(&status, 0, sizeof(status));
    status.st_dev = 0x2800;
    status.st_ino = 5;
    status.st_uid = 4242;
    status.st_gid = 4243;
    guest_owner_apply(&status);
    CHECK(status.st_uid == 0 && status.st_gid == 0);
    status.st_uid = 3000;
    status.st_gid = 3001;
    guest_owner_apply(&status);
    CHECK(status.st_uid == 3000 && status.st_gid == 3001);
    CHECK(guest_owner_set(DEV, INO(80), 1, 1) == -EPERM);
    CHECK(guest_owner_on_rootfs(0x2800));          /* unknown: the store's */
    /* A copied store is reset, and says so; a fresh one does not. */
    linux_diag_reset();
    CHECK(guest_owner_open(case_root) == 0);
    CHECK(!diag_has("owner-store-reset"));
    CHECK(guest_owner_set(DEV, INO(81), 1, 1) == 0);
    snprintf(moved, sizeof(moved), "%s/copy", case_root);
    CHECK(mkdir(moved, 0755) == 0);
    snprintf(from, sizeof(from), "%s/%s", case_root, GUEST_OWNER_FILE);
    snprintf(to, sizeof(to), "%s/%s", moved, GUEST_OWNER_FILE);
    CHECK(copy_file(from, to) == 0);
    CHECK(guest_owner_open(moved) == 0);
    CHECK(diag_has("owner-store-reset"));
    CHECK(!diag_has("owner-store-off"));
    return 0;
}

/* storm: 4 writers, 5000 ops each.  Writer w owns keys w*1000..w*1000+999
   (uid random, gid = uid ^ TEAR, so a torn pair is visible) and sets the
   shared keys 9000..9199 to (its pid, its tag w+1).  A reader checks every
   pair it sees while they run. */
#define STORM_WRITERS 4
#define STORM_OPS 5000
#define TEAR 0x5a5au

struct storm_shared {
    volatile int done;
    volatile int reads;
    pid_t pids[STORM_WRITERS];
};

static void storm_writer(int w, int out)
{
    uint32_t final[1000][2];
    unsigned seed = (unsigned)getpid() * 2654435761u;
    pid_t me = getpid();
    int op;

    memset(final, 0, sizeof(final));
    for (op = 0; op < STORM_OPS; op++) {
        int r = rand_r(&seed) % 100;
        if (r < 20) {
            int k = 9000 + rand_r(&seed) % 200;
            if (guest_owner_set(DEV, INO(k), (uint32_t)me,
                    (uint32_t)w + 1) != 0)
                _exit(3);
        } else {
            int k = rand_r(&seed) % 1000;
            if (r < 70) {
                uint32_t uid = 1 + (uint32_t)(rand_r(&seed) % 60000);
                if (guest_owner_set(DEV, INO(w * 1000 + k), uid,
                        uid ^ TEAR) != 0)
                    _exit(4);
                final[k][0] = uid;
                final[k][1] = uid ^ TEAR;
            } else {
                guest_owner_forget(DEV, INO(w * 1000 + k));
                final[k][0] = final[k][1] = 0;
            }
        }
    }
    if (write(out, final, sizeof(final)) != (ssize_t)sizeof(final))
        _exit(5);
    _exit(0);
}

static void storm_reader(struct storm_shared *shared)
{
    unsigned seed = (unsigned)getpid();
    int reads = 0;

    while (!shared->done) {
        int r = rand_r(&seed) % 100, k;
        uint32_t u, g;
        if (r < 20) {
            int w, ok = 0;
            k = 9000 + rand_r(&seed) % 200;
            guest_owner_get(DEV, INO(k), &u, &g);
            if (u == 0 && g == 0) ok = 1;
            for (w = 0; w < STORM_WRITERS; w++)
                if (u == (uint32_t)shared->pids[w] && g == (uint32_t)w + 1)
                    ok = 1;
            if (!ok) _exit(6);
        } else {
            k = rand_r(&seed) % (STORM_WRITERS * 1000);
            guest_owner_get(DEV, INO(k), &u, &g);
            if (!(u == 0 && g == 0) && g != (u ^ TEAR)) _exit(7);
        }
        reads++;
    }
    shared->reads = reads;
    _exit(0);
}

static int read_all(int fd, void *buffer, size_t size)
{
    char *p = buffer;
    while (size > 0) {
        ssize_t n = read(fd, p, size);
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

static int case_storm(void)
{
    struct storm_shared *shared;
    pid_t writers[STORM_WRITERS], reader;
    int pipes[STORM_WRITERS][2], w, k, status, expected = 0;
    static uint32_t finals[STORM_WRITERS][1000][2];

    CHECK(guest_owner_open(case_root) == 0);
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(shared != MAP_FAILED);
    memset(shared, 0, sizeof(*shared));
    for (w = 0; w < STORM_WRITERS; w++) {
        CHECK(pipe(pipes[w]) == 0);
        writers[w] = fork();
        CHECK(writers[w] >= 0);
        if (writers[w] == 0) {
            close(pipes[w][0]);
            storm_writer(w, pipes[w][1]);
        }
        close(pipes[w][1]);
        shared->pids[w] = writers[w];
    }
    reader = fork();
    CHECK(reader >= 0);
    if (reader == 0) storm_reader(shared);
    for (w = 0; w < STORM_WRITERS; w++) {
        CHECK(read_all(pipes[w][0], finals[w], sizeof(finals[w])) == 0);
        close(pipes[w][0]);
    }
    for (w = 0; w < STORM_WRITERS; w++) {
        CHECK(waitpid(writers[w], &status, 0) == writers[w]);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    shared->done = 1;
    CHECK(waitpid(reader, &status, 0) == reader);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    for (w = 0; w < STORM_WRITERS; w++)
        for (k = 0; k < 1000; k++) {
            CHECK(got(INO(w * 1000 + k), finals[w][k][0], finals[w][k][1]));
            if (finals[w][k][0] != 0) expected++;
        }
    for (k = 9000; k < 9200; k++) {
        uint32_t u, g;
        int ok = 0;
        guest_owner_get(DEV, INO(k), &u, &g);
        for (w = 0; w < STORM_WRITERS; w++)
            if (u == (uint32_t)writers[w] && g == (uint32_t)w + 1) ok = 1;
        CHECK(ok);
        expected++;
    }
    CHECK(guest_owner_count() == expected);
    printf("guest_owner_test.storm live=%d reader_reads=%d\n", expected,
        shared->reads);
    return 0;
}

/* grow: 10000 keys take the table from 4096 to 65536 entries; a process
   that mapped it at 4096 reads them all after the growth. */
static int case_grow(void)
{
    pid_t reader;
    int i, status, pipes[2];
    char go = 0;

    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_test_capacity() == START_CAPACITY);
    CHECK(pipe(pipes) == 0);
    reader = fork();
    CHECK(reader >= 0);
    if (reader == 0) {
        /* Mapped at 4096 (the open above, inherited, and its own). */
        if (guest_owner_open(case_root) != 0) _exit(2);
        if (guest_owner_test_capacity() != START_CAPACITY) _exit(3);
        if (read(pipes[0], &go, 1) != 1) _exit(4);
        for (i = 0; i < 10000; i++)
            if (!got(INO(i), (uint32_t)i + 1, 2)) _exit(5);
        if (guest_owner_test_capacity() != START_CAPACITY * 16) _exit(6);
        if (guest_owner_set(DEV, INO(20000), 3, 3) != 0) _exit(7);
        _exit(0);
    }
    close(pipes[0]);
    for (i = 0; i < 10000; i++)
        CHECK(guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 2) == 0);
    CHECK(guest_owner_test_capacity() == START_CAPACITY * 16);
    CHECK(guest_owner_count() == 10000);
    for (i = 0; i < 10000; i++)
        CHECK(got(INO(i), (uint32_t)i + 1, 2));
    CHECK(write(pipes[1], &go, 1) == 1);
    CHECK(waitpid(reader, &status, 0) == reader);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(got(INO(20000), 3, 3));
    {
        char path[700];
        struct stat64 file;
        snprintf(path, sizeof(path), "%s/%s", case_root, GUEST_OWNER_FILE);
        CHECK(stat64(path, &file) == 0);
        CHECK(file.st_size >= 64 + (off64_t)START_CAPACITY * 16 * 32);
    }
    /* A fresh open maps the grown table. */
    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_test_capacity() == START_CAPACITY * 16);
    CHECK(got(INO(9999), 10000, 2));
    return 0;
}

/* growcrash: a writer dies inside a growth (4: file grown and mapped, the
   table not yet; 5: the capacity stored, nothing moved; 3: an entry
   moved half way); the parent completes it on takeover. */
static int growcrash_once(int point)
{
    pid_t child;
    int i, status, progress;
    volatile int *done;

    done = mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(done != MAP_FAILED);
    *done = -1;
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        guest_owner_test_die_at(point);
        for (i = 0; i < 10000; i++) {
            *done = i;
            if (guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 6) != 0)
                _exit(8);
        }
        _exit(9);                      /* no growth died */
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    progress = *done;
    printf("guest_owner_test.growcrash point=%d died_at_key=%d\n", point,
        progress);
    CHECK(progress >= START_CAPACITY / 2);
    for (i = 0; i <= progress; i++)
        CHECK(got(INO(i), (uint32_t)i + 1, 6));
    CHECK(got(INO(progress + 1), 0, 0));
    CHECK(guest_owner_count() == progress + 1);
    for (i = progress + 1; i < 10000; i++)
        CHECK(guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 6) == 0);
    for (i = 0; i < 10000; i++)
        CHECK(got(INO(i), (uint32_t)i + 1, 6));
    CHECK(guest_owner_count() == 10000);
    CHECK(guest_owner_test_capacity() == START_CAPACITY * 16);
    for (i = 0; i < 10000; i++)
        guest_owner_forget(DEV, INO(i));
    CHECK(guest_owner_count() == 0);
    CHECK(guest_owner_test_used_slots() == 0);
    return 0;
}

static int case_growcrash(void)
{
    static const int points[] = { 4, 5, 3 };
    char root[600];
    int k;
    for (k = 0; k < 3; k++) {
        snprintf(root, sizeof(root), "%s/p%d", case_root, points[k]);
        CHECK(mkdir(root, 0755) == 0);
        CHECK(guest_owner_open(root) == 0);
        CHECK(growcrash_once(points[k]) == 0);
    }
    return 0;
}

/* growstorm: 4 writers insert 5000 keys each (20000: two growths) while
   a reader process checks every pair it sees: absent, or the key's own. */
#define GS_KEYS 5000
static int case_growstorm(void)
{
    pid_t writers[STORM_WRITERS], reader;
    int w, k, status;
    volatile int *stop;

    CHECK(guest_owner_open(case_root) == 0);
    stop = mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(stop != MAP_FAILED);
    *stop = 0;
    reader = fork();
    CHECK(reader >= 0);
    if (reader == 0) {
        unsigned seed = (unsigned)getpid(), reads = 0, seen = 0;
        alarm(300);
        if (guest_owner_open(case_root) != 0) _exit(2);
        while (!*stop) {
            int key = rand_r(&seed) % (STORM_WRITERS * GS_KEYS);
            uint32_t u, g;
            guest_owner_get(DEV, INO(key), &u, &g);
            if (u != 0 || g != 0) {
                if (u != (uint32_t)key + 1 || g != (u ^ TEAR)) _exit(6);
                seen++;
            }
            reads++;
        }
        printf("guest_owner_test.growstorm reader_reads=%u present=%u "
            "capacity=%u\n", reads, seen, guest_owner_test_capacity());
        fflush(stdout);
        _exit(0);
    }
    for (w = 0; w < STORM_WRITERS; w++) {
        writers[w] = fork();
        CHECK(writers[w] >= 0);
        if (writers[w] == 0) {
            alarm(300);
            for (k = 0; k < GS_KEYS; k++) {
                int key = w * GS_KEYS + k;
                if (guest_owner_set(DEV, INO(key), (uint32_t)key + 1,
                        ((uint32_t)key + 1) ^ TEAR) != 0)
                    _exit(3);
            }
            _exit(0);
        }
    }
    for (w = 0; w < STORM_WRITERS; w++) {
        CHECK(waitpid(writers[w], &status, 0) == writers[w]);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    *stop = 1;
    CHECK(waitpid(reader, &status, 0) == reader);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    for (k = 0; k < STORM_WRITERS * GS_KEYS; k++)
        CHECK(got(INO(k), (uint32_t)k + 1, ((uint32_t)k + 1) ^ TEAR));
    CHECK(guest_owner_count() == STORM_WRITERS * GS_KEYS);
    CHECK(guest_owner_test_capacity() == START_CAPACITY * 16);
    return 0;
}

static uint64_t lazy_dev;               /* the case root's st_dev */

static void *lazy_thread(void *arg)
{
    uint32_t u = 0, g = 0;
    guest_owner_get(lazy_dev, INO(90), &u, &g);
    *(int *)arg = u == 9 && g == 9;
    return NULL;
}

/* lazy: guest_owner_open_root opens nothing; hidden(), on_rootfs() and an
   off-rootfs apply() still don't; the first lookup of a rootfs file or a
   set does, once, from any thread; a fork child of a process that never
   opened opens on its own; a lock word left with our own pid and an old
   start time (an image that died in execve) is taken over then. */
static int case_lazy(void)
{
    char path[700], ro[600];
    struct stat64 root, status, file;
    pthread_t threads[4];
    int ok[4], i, child_status;
    pid_t child;

    CHECK(stat64(case_root, &root) == 0);
    lazy_dev = root.st_dev;
    snprintf(path, sizeof(path), "%s/%s", case_root, GUEST_OWNER_FILE);
    linux_diag_set_enabled(1);
    CHECK(guest_owner_open_root(case_root, root.st_dev, root.st_ino) == 0);
    CHECK(guest_owner_hidden(root.st_dev, root.st_ino, GUEST_OWNER_FILE));
    CHECK(guest_owner_on_rootfs(root.st_dev));
    guest_owner_test_host_uid(4242);
    memset(&status, 0, sizeof(status));
    status.st_dev = root.st_dev + 1;
    status.st_uid = 4242;
    guest_owner_apply(&status);
    CHECK(status.st_uid == 0);
    CHECK(stat64(path, &file) != 0 && errno == ENOENT);  /* not opened */
    /* A fork child of a process that never opened: its own first use. */
    child = fork();
    CHECK(child >= 0);
    if (child == 0)
        _exit(guest_owner_set(lazy_dev, INO(90), 9, 9) == 0 ? 0 : 3);
    CHECK(waitpid(child, &child_status, 0) == child);
    CHECK(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);
    CHECK(stat64(path, &file) == 0);
    CHECK(guest_owner_test_capacity() == 0);           /* still not here */
    /* First use from four threads at once. */
    for (i = 0; i < 4; i++)
        CHECK(pthread_create(&threads[i], NULL, lazy_thread, &ok[i]) == 0);
    for (i = 0; i < 4; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
        CHECK(ok[i]);
    }
    CHECK(guest_owner_test_capacity() == START_CAPACITY);
    CHECK(!diag_has("owner-store-off") && !diag_has("owner-store-reset"));

    /* Our own pid in the lock word with another start time (an image
       that died in execve), over an entry a writer left odd. */
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        guest_owner_test_die_at(2);
        guest_owner_set(DEV, INO(93), 7, 7);
        _exit(9);
    }
    CHECK(waitpid(child, &child_status, 0) == child);
    CHECK(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);
    CHECK(guest_owner_test_odd_entries() == 1);
    guest_owner_test_lock((uint32_t)getpid(), fake_identity(getpid()) + 5);
    CHECK(guest_owner_open_root(case_root, root.st_dev, root.st_ino) == 0);
    {
        double start = now_seconds();
        CHECK(guest_owner_set(DEV, INO(91), 4, 4) == 0);
        CHECK(now_seconds() - start < 1.0);
    }
    CHECK(got(INO(91), 4, 4) && got(INO(93), 0, 0));
    {
        uint32_t u = 0, g = 0;
        guest_owner_get(lazy_dev, INO(90), &u, &g);
        CHECK(u == 9 && g == 9);
        /* An off-rootfs key never opens a pending store. */
        CHECK(guest_owner_open_root(case_root, root.st_dev,
            root.st_ino) == 0);
        guest_owner_get(lazy_dev + 1, INO(90), &u, &g);
        CHECK(u == 0 && g == 0 && guest_owner_test_capacity() == 0);
    }
    CHECK(guest_owner_test_odd_entries() == 0);       /* repaired */

    /* Off on first use, said once. */
    snprintf(ro, sizeof(ro), "%s/ro", case_root);
    CHECK(mkdir(ro, 0555) == 0);
    CHECK(stat64(ro, &root) == 0);
    linux_diag_reset();
    CHECK(guest_owner_open_root(ro, root.st_dev, root.st_ino) == 0);
    CHECK(!diag_has("owner-store-off"));
    status = root;
    status.st_uid = 4242;
    guest_owner_apply(&status);                 /* a rootfs file: opens */
    CHECK(status.st_uid == 0 && status.st_gid == 0);
    CHECK(diag_has("owner-store-off"));
    CHECK(guest_owner_set(DEV, INO(92), 1, 1) == -EPERM);
    CHECK(!guest_owner_enabled());
    guest_owner_apply(&status);
    CHECK(diag_has_count("owner-store-off", 1));      /* said once */
    chmod(ro, 0755);
    return 0;
}

/* forkmap: a fork child of a process with a thread inside a remap (the
   process-local map lock held) maps new sizes fine. */
static int case_forkmap(void)
{
    pid_t child;
    int status;

    CHECK(guest_owner_open(case_root) == 0);
    guest_owner_test_map_lock(1);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        int i;
        alarm(20);
        for (i = 0; i < 3000; i++)    /* grows: a remap */
            if (guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 1) != 0)
                _exit(3);
        if (guest_owner_test_capacity() != START_CAPACITY * 4) _exit(4);
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child);
    guest_owner_test_map_lock(0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(got(INO(2999), 3000, 1));               /* the parent remaps */
    return 0;
}

static void sleep_ms(unsigned ms)
{
    struct timespec t;
    t.tv_sec = ms / 1000u;
    t.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

/* The start time of slow_pid is read slowly, once (a /proc open that took
   long). */
static pid_t slow_pid;
static uint64_t slow_identity(pid_t pid)
{
    static int slowed;
    if (pid == slow_pid && !slowed) {
        slowed = 1;
        sleep_ms(300);
    }
    return fake_identity(pid);
}

/* ownrace: an old image of this pid died holding the lock.  Another
   process judges it dead by its start time, and its read of the start
   time is slow; meanwhile this image opens the store (taking the lock
   back) and holds the lock for a set.  The other process must not take
   the lock over from this live holder (its judgement is stale). */
static int case_ownrace(void)
{
    struct stat64 root;
    pid_t other;
    int status;

    CHECK(stat64(case_root, &root) == 0);
    CHECK(guest_owner_open(case_root) == 0);
    guest_owner_test_lock((uint32_t)getpid(), fake_identity(getpid()) + 5);
    other = fork();
    CHECK(other >= 0);
    if (other == 0) {
        alarm(20);
        slow_pid = getppid();
        guest_owner_set_identity(slow_identity);
        _exit(guest_owner_set(DEV, INO(1), 3, 3) == 0 ? 0 : 3);
    }
    sleep_ms(100);                       /* the other is judging */
    CHECK(guest_owner_open_root(case_root, root.st_dev, root.st_ino) == 0);
    guest_owner_test_pause(1, 600);      /* hold the lock past its read */
    CHECK(guest_owner_set(DEV, INO(2), 4, 4) == 0);
    CHECK(guest_owner_test_pause_lock() == (uint32_t)getpid());
    CHECK(waitpid(other, &status, 0) == other);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(got(INO(1), 3, 3) && got(INO(2), 4, 4));
    CHECK(guest_owner_count() == 2);
    CHECK(guest_owner_test_odd_entries() == 0);
    return 0;
}

/* ownstorm: the same race left to chance, 30 rounds: an image finds its
   own pid in the lock word while another process takes the same lock
   over by the start-time rule: one holder at a time, every write kept,
   nothing left odd, the lock free after. */
#define OWNRACE_ROUNDS 30
static int case_ownstorm(void)
{
    struct stat64 root;
    int round, status;

    CHECK(stat64(case_root, &root) == 0);
    for (round = 0; round < OWNRACE_ROUNDS; round++) {
        pid_t other;
        int k;
        CHECK(guest_owner_open(case_root) == 0);
        guest_owner_test_lock((uint32_t)getpid(),
            fake_identity(getpid()) + 5);
        other = fork();
        CHECK(other >= 0);
        if (other == 0) {
            alarm(20);
            for (k = 0; k < 20; k++)
                if (guest_owner_set(DEV, INO(100000 + round * 100 + k),
                        3, 3) != 0)
                    _exit(3);
            _exit(0);
        }
        CHECK(guest_owner_open_root(case_root, root.st_dev,
            root.st_ino) == 0);
        for (k = 0; k < 20; k++)
            CHECK(guest_owner_set(DEV, INO(200000 + round * 100 + k),
                4, 4) == 0);
        CHECK(waitpid(other, &status, 0) == other);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        for (k = 0; k < 20; k++) {
            CHECK(got(INO(100000 + round * 100 + k), 3, 3));
            CHECK(got(INO(200000 + round * 100 + k), 4, 4));
        }
        CHECK(guest_owner_count() == (round + 1) * 40);
        CHECK(guest_owner_test_odd_entries() == 0);
    }
    /* The lock is free: a fresh process writes at once. */
    {
        double start = now_seconds();
        pid_t child = fork();
        CHECK(child >= 0);
        if (child == 0) _exit(guest_owner_set(DEV, INO(1), 1, 1) == 0 ? 0 : 3);
        CHECK(waitpid(child, &status, 0) == child);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(now_seconds() - start < 1.0);
    }
    return 0;
}

/* shrinkmap: the store reset to 4096 entries and grown to 16384 by
   others while this process maps it at 65536 (and never mapped 16384):
   reads and writes go on. */
static int case_shrinkmap(void)
{
    struct stat64 root;
    pid_t child;
    int i, status;

    CHECK(stat64(case_root, &root) == 0);
    CHECK(guest_owner_open(case_root) == 0);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        alarm(60);
        for (i = 0; i < 10000; i++)
            if (guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 1) != 0)
                _exit(3);
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(got(INO(9999), 10000, 1));
    CHECK(guest_owner_test_capacity() == START_CAPACITY * 16);
    /* Another rootfs identity: its first use resets the store. */
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        alarm(60);
        if (guest_owner_open_root(case_root, root.st_dev,
                root.st_ino + 1) != 0)
            _exit(2);
        for (i = 0; i < 3000; i++)
            if (guest_owner_set(DEV, INO(i), (uint32_t)i + 7, 1) != 0)
                _exit(3);
        _exit(guest_owner_test_capacity() == START_CAPACITY * 4 ? 0 : 4);
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(guest_owner_test_capacity() == START_CAPACITY * 4);
    CHECK(got(INO(2999), 3006, 1) && got(INO(5000), 0, 0));
    CHECK(guest_owner_set(DEV, INO(50000), 5, 5) == 0);
    CHECK(got(INO(50000), 5, 5));
    return 0;
}

/* emfile: the table grew in another process and this one has no
   descriptor left to map the new size: a set still succeeds (the owner
   is not recorded, owner-store-unmapped), a lookup reads 0:0 at once;
   with descriptors back, both work. */
static int case_emfile(void)
{
    static int fds[4096];
    struct rlimit saved, low;
    pid_t child;
    int i, n = 0, status, result;
    double start;

    linux_diag_set_enabled(1);
    CHECK(guest_owner_open(case_root) == 0);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        alarm(60);
        for (i = 0; i < 3000; i++)
            if (guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 1) != 0)
                _exit(3);
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(getrlimit(RLIMIT_NOFILE, &saved) == 0);
    low = saved;
    low.rlim_cur = 64;
    CHECK(setrlimit(RLIMIT_NOFILE, &low) == 0);
    while (n < 4096 && (fds[n] = dup(0)) >= 0) n++;
    result = guest_owner_set(DEV, INO(7000), 5, 5);
    start = now_seconds();
    {
        uint32_t u = 9, g = 9;
        guest_owner_get(DEV, INO(5), &u, &g);
        for (i = 0; i < n; i++) close(fds[i]);
        CHECK(setrlimit(RLIMIT_NOFILE, &saved) == 0);
        CHECK(u == 0 && g == 0);
    }
    CHECK(now_seconds() - start < 0.5);
    CHECK(n > 0 && n < 4096);            /* descriptors ran out */
    CHECK(result == 0);
    CHECK(diag_has("owner-store-unmapped"));
    CHECK(got(INO(2999), 3000, 1));
    CHECK(guest_owner_set(DEV, INO(7000), 5, 5) == 0);
    CHECK(got(INO(7000), 5, 5));
    return 0;
}

/* growthread: a thread of this process grows the table; while its new
   mapping is current and the capacity not yet stored (a pause there),
   another thread still reads a live key. */
static volatile int growthread_done;
static volatile int growthread_reads, growthread_misses;

static void *growthread_reader(void *arg)
{
    (void)arg;
    while (!growthread_done) {
        uint32_t u = 0, g = 0;
        guest_owner_get(DEV, INO(0), &u, &g);
        if (u != 1 || g != 1) growthread_misses++;
        growthread_reads++;
        sched_yield();
    }
    return NULL;
}

static int case_growthread(void)
{
    pthread_t reader;
    int i;

    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_set(DEV, INO(0), 1, 1) == 0);
    CHECK(pthread_create(&reader, NULL, growthread_reader, NULL) == 0);
    guest_owner_test_pause(4, 300);     /* mapped, capacity not stored */
    for (i = 1; i < 2100; i++)
        CHECK(guest_owner_set(DEV, INO(i), 2, 2) == 0);
    growthread_done = 1;
    CHECK(pthread_join(reader, NULL) == 0);
    CHECK(guest_owner_test_capacity() == START_CAPACITY * 4);
    CHECK(growthread_reads > 0);
    if (growthread_misses != 0)
        fprintf(stderr, "guest-owner-test: growthread: %d of %d reads "
            "missed\n", growthread_misses, growthread_reads);
    CHECK(growthread_misses == 0);
    return 0;
}

/* ---- final-review cases ---- */

static uint32_t bucket_100(uint64_t dev, uint64_t ino)
{
    (void)dev;
    (void)ino;
    return 100;
}

/* orphanodd: an entry left odd with the lock free and no start record
   (a path that dropped the lock without its repair duty): a lookup
   crossing it takes the lock and repairs, and reads right within 1 s. */
static int case_orphanodd(void)
{
    pid_t child;
    int status;
    double start;
    uint32_t u = 1, g = 1;

    guest_owner_test_hash(bucket_100);
    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_set(DEV, INO(1), 11, 11) == 0);
    CHECK(guest_owner_set(DEV, INO(2), 22, 22) == 0);
    CHECK(guest_owner_set(DEV, INO(3), 33, 33) == 0);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        guest_owner_test_die_at(2);
        guest_owner_set(DEV, INO(2), 44, 44);
        _exit(9);
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(guest_owner_test_odd_entries() == 1);
    guest_owner_test_lock(0, 0);         /* free, start_pid 0 */
    start = now_seconds();
    guest_owner_get(DEV, INO(2), &u, &g);
    CHECK(now_seconds() - start < 1.0);
    CHECK(u == 0 && g == 0);             /* the entry being written: lost */
    CHECK(guest_owner_test_odd_entries() == 0);
    CHECK(got(INO(1), 11, 11) && got(INO(3), 33, 33));
    CHECK(guest_owner_count() == 2);
    CHECK(guest_owner_set(DEV, INO(4), 5, 5) == 0 && got(INO(4), 5, 5));
    guest_owner_test_hash(NULL);
    return 0;
}

/* readerblock: a long walk over tombstones (a reader-triggered rebuild
   is wanted) while a live process holds the writer lock (stopped, say):
   the reader skips the rebuild and returns at once. */
static int case_readerblock(void)
{
    pid_t holder, child;
    int i, status;
    double start;

    guest_owner_test_hash(bucket_100);
    CHECK(guest_owner_open(case_root) == 0);
    for (i = 0; i < 300; i++)
        CHECK(guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 1) == 0);
    for (i = 0; i < 100; i++)
        guest_owner_forget(DEV, INO(i));
    holder = sleeper();
    CHECK(holder > 0);
    guest_owner_test_lock((uint32_t)holder, fake_identity(holder));
    start = now_seconds();
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        alarm(5);
        _exit(got(INO(299), 300, 1) && got(INO(150), 151, 1) ? 0 : 3);
    }
    CHECK(waitpid(child, &status, 0) == child);
    kill(holder, SIGKILL);
    waitpid(holder, NULL, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(now_seconds() - start < 2.0);
    guest_owner_test_lock(0, 0);
    guest_owner_test_hash(NULL);
    return 0;
}

/* ownpid: a fork child (the store open, inherited) whose pid is the one
   in the lock word, recorded by a dead process with another start time:
   it does not wait for itself; it takes the lock back and repairs. */
static int case_ownpid(void)
{
    pid_t child;
    int status;

    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_set(DEV, INO(1), 1, 1) == 0);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        guest_owner_test_die_at(2);
        guest_owner_set(DEV, INO(2), 7, 7);
        _exit(9);
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(guest_owner_test_odd_entries() == 1);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        alarm(5);
        guest_owner_test_lock((uint32_t)getpid(),
            fake_identity(getpid()) + 5);
        if (guest_owner_set(DEV, INO(3), 3, 3) != 0) _exit(3);
        if (!got(INO(3), 3, 3) || !got(INO(1), 1, 1)) _exit(4);
        if (guest_owner_test_odd_entries() != 0) _exit(5);
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(got(INO(3), 3, 3));
    return 0;
}

/* hostmode: LINUXEMU_GUEST_UID=host keeps the store off and never
   creates it, but its name in the root directory is still hidden. */
static int case_hostmode(void)
{
    char path[700];
    struct stat64 root, file;

    CHECK(stat64(case_root, &root) == 0);
    snprintf(path, sizeof(path), "%s/%s", case_root, GUEST_OWNER_FILE);
    CHECK(setenv("LINUXEMU_GUEST_UID", "host", 1) == 0);
    guest_cred_initialize();
    CHECK(guest_cred_host_mode());
    CHECK(guest_owner_open_root(case_root, root.st_dev, root.st_ino) == 0);
    CHECK(guest_owner_hidden(root.st_dev, root.st_ino, GUEST_OWNER_FILE));
    CHECK(!guest_owner_hidden(root.st_dev, root.st_ino, "etc"));
    CHECK(!guest_owner_enabled());
    CHECK(guest_owner_open(case_root) == 0);
    CHECK(guest_owner_hidden(root.st_dev, root.st_ino, GUEST_OWNER_FILE));
    CHECK(stat64(path, &file) != 0 && errno == ENOENT);
    return 0;
}

/* openhook: every open of the store's file goes through the open the
   core sets (a creating open with mode 0600), the first one and the
   growth's; NULL restores the plain one. */
static int openhook_calls, openhook_bad;
static int openhook_open(const char *path, int flags, mode_t mode)
{
    openhook_calls++;
    if ((flags & O_CREAT) != 0 && mode != 0600) openhook_bad++;
    return open(path, flags | O_CLOEXEC, mode);
}

static int case_openhook(void)
{
    int i, first;

    guest_owner_set_open(openhook_open);
    CHECK(guest_owner_open(case_root) == 0);
    first = openhook_calls;
    CHECK(first >= 1);
    for (i = 0; i < 3000; i++)           /* grows: an open */
        CHECK(guest_owner_set(DEV, INO(i), (uint32_t)i + 1, 1) == 0);
    CHECK(guest_owner_test_capacity() == START_CAPACITY * 4);
    CHECK(openhook_calls > first);
    CHECK(openhook_bad == 0);
    guest_owner_set_open(NULL);
    first = openhook_calls;
    CHECK(guest_owner_open(case_root) == 0);
    CHECK(got(INO(2999), 3000, 1));
    CHECK(openhook_calls == first);
    return 0;
}

struct test_case {
    const char *name;
    int (*run)(void);
};

static const struct test_case cases[] = {
    { "basic", case_basic },
    { "persist", case_persist },
    { "reset", case_reset },
    { "off", case_off },
    { "collide", case_collide },
    { "crash", case_crash },
    { "full", case_full },
    { "churn", case_churn },
    { "reuse", case_reuse },
    { "resetwait", case_resetwait },
    { "fallback", case_fallback },
    { "rebuild", case_rebuild },
    { "rebuildcrash", case_rebuildcrash },
    { "diag", case_diag },
    { "grow", case_grow },
    { "growcrash", case_growcrash },
    { "growstorm", case_growstorm },
    { "lazy", case_lazy },
    { "forkmap", case_forkmap },
    { "ownrace", case_ownrace },
    { "ownstorm", case_ownstorm },
    { "shrinkmap", case_shrinkmap },
    { "emfile", case_emfile },
    { "growthread", case_growthread },
    { "orphanodd", case_orphanodd },
    { "readerblock", case_readerblock },
    { "ownpid", case_ownpid },
    { "hostmode", case_hostmode },
    { "openhook", case_openhook },
    { "storm", case_storm },
};
#define CASE_COUNT ((int)(sizeof(cases) / sizeof(cases[0])))

static int run_case(const char *base, const struct test_case *c)
{
    char command[700];
    pid_t child;
    int status, result;

    snprintf(case_root, sizeof(case_root), "%s/%s-%d", base, c->name,
        (int)getpid());
    snprintf(command, sizeof(command), "chmod -R u+w '%s' 2>/dev/null; "
        "rm -rf '%s'", case_root, case_root);
    if (system(command) == -1) return 1;
    if (mkdir(base, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "guest-owner-test: mkdir %s: errno %d\n", base,
            errno);
        return 1;
    }
    if (mkdir(case_root, 0755) != 0) {
        fprintf(stderr, "guest-owner-test: mkdir %s: errno %d\n", case_root,
            errno);
        return 1;
    }
    fflush(stdout);
    child = fork();
    if (child < 0) return 1;
    if (child == 0) {
        current_case = c->name;
        guest_owner_set_identity(fake_identity);
        result = c->run();
        fflush(stdout);
        _exit(result);
    }
    if (waitpid(child, &status, 0) != child) return 1;
    result = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    if (result == 0) {
        printf("guest_owner_test.%s=ok\n", c->name);
        if (system(command) == -1) return 1;
    } else {
        fprintf(stderr, "guest-owner-test: %s failed (status %#x), "
            "scratch kept in %s\n", c->name, status, case_root);
    }
    fflush(stdout);
    return result;
}

int main(int argc, char **argv)
{
    const char *base = "build/owner-test-root";
    int i, j, failed = 0, named = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            base = argv[++i];
            argv[i - 1] = argv[i] = NULL;
        }
    }
    for (i = 1; i < argc; i++) {
        const char *name = argv[i];
        if (name == NULL) continue;
        if (strcmp(name, "--storm") == 0) name = "storm";
        named = 1;
        for (j = 0; j < CASE_COUNT; j++)
            if (strcmp(name, cases[j].name) == 0) break;
        if (j == CASE_COUNT) {
            fprintf(stderr, "guest-owner-test: unknown case %s\n", name);
            return 2;
        }
        if (run_case(base, &cases[j]) != 0) failed = 1;
    }
    if (!named)
        for (j = 0; j < CASE_COUNT; j++)
            if (strcmp(cases[j].name, "storm") != 0 &&
                    run_case(base, &cases[j]) != 0)
                failed = 1;
    return failed;
}
