/*
 * Native test for src/guest_pid.c (the device-wide guest pid table).
 *
 *   guest-pid-test [--prefix NAME] [case...]
 *
 * Each case runs in its own forked child against its own table
 * (LINUXEMU_GUEST_PID_TABLE=<prefix>-<case>, default prefix
 * /linuxemu-pids-test-guestpid-<pid>), which the parent unlinks after the
 * child exits.  A passing case prints guest_pid_test.<case>=ok; a failing
 * check prints "guest-pid-test: <case> check N failed (errno E)" on stderr
 * and the child exits 10+N.  The test exits with the first failing code.
 * The start-time identity is faked (fake_identity), with per-pid
 * overrides in shared memory so forked helpers see the same answers.
 *
 *   guest-pid-test --unrelated-peer PROCESS_ID THREAD_ID QNX_PID
 * is the posix_spawned helper of the "unrelated" case.
 */
#include "guest_pid.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define IDS (GUEST_PID_MAX - 2)
#define FAKE_START 0x5a5a0001ull

static const char *case_name = "main";
static char self_path[PATH_MAX];

#define CHECK(n, condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "guest-pid-test: %s check %d failed (errno %d)" \
            " line %d: %s\n", case_name, (n), errno, __LINE__, #condition); \
        _exit(10 + (n)); \
    } \
} while (0)

/* Shared between a case and its forked helpers. */
struct shared {
    volatile int go;
    volatile int ready;
    volatile pid_t override_pid[16];
    volatile uint64_t override_start[16];
    int32_t race_ids[4][1000];
};
static struct shared *shared;

static uint64_t fake_identity(pid_t pid)
{
    int i;
    for (i = 0; i < 16; ++i)
        if (shared->override_pid[i] == pid) return shared->override_start[i];
    return FAKE_START;
}

static void set_start(pid_t pid, uint64_t start)
{
    int i;
    for (i = 0; i < 16; ++i)
        if (shared->override_pid[i] == pid || shared->override_pid[i] == 0) {
            shared->override_start[i] = start;
            shared->override_pid[i] = pid;
            return;
        }
}

static void napus(long us)
{
    struct timespec ts;
    ts.tv_sec = us / 1000000;
    ts.tv_nsec = (us % 1000000) * 1000;
    nanosleep(&ts, NULL);
}

/* kill(pid, 0) can answer 0 for a short while after a reap: poll. */
static int wait_gone(pid_t pid)
{
    int i;
    for (i = 0; i < 2000; ++i) {
        if (kill(pid, 0) == -1 && errno == ESRCH) return 1;
        napus(500);
    }
    return 0;
}

static int reap(pid_t pid)
{
    int status;
    if (waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/* Allocate thread ids of pid from tid `first` on until -EAGAIN; count. */
static int fill(pid_t pid, int first, int32_t *ids)
{
    int n = 0;
    int32_t id;
    while ((id = guest_pid_id(pid, first + n)) > 0) {
        if (ids != NULL) ids[n] = id;
        ++n;
    }
    return id == -EAGAIN ? n : -1;
}

static void case_basic(void)
{
    pid_t self = getpid(), qp;
    int qt;
    enum guest_pid_kind kind;
    int32_t a = guest_pid_id(self, 0), b = guest_pid_id(self, 0);
    CHECK(1, a >= 2 && a <= GUEST_PID_MAX - 1);
    CHECK(2, b == a);
    CHECK(3, guest_pid_lookup(self, 0) == a);
    CHECK(4, guest_pid_resolve(a, &qp, &qt, &kind) == 0);
    CHECK(5, qp == self && qt == 0 && kind == GUEST_PID_PROCESS);
    CHECK(6, guest_pid_lookup(1, 0) == 1);
    CHECK(7, guest_pid_resolve(1, &qp, &qt, &kind) == 0 && qp == 1
        && qt == 0 && kind == GUEST_PID_PROCESS);
    CHECK(8, guest_pid_lookup(self, 3) == -ESRCH);
    CHECK(9, guest_pid_resolve(a == 2 ? 3 : 2, &qp, &qt, &kind) == -ESRCH);
    CHECK(10, guest_pid_resolve(0, &qp, &qt, &kind) == -ESRCH);
    CHECK(11, guest_pid_resolve(GUEST_PID_MAX, &qp, &qt, &kind) == -ESRCH);
}

static void case_thread(void)
{
    pid_t self = getpid(), qp;
    int qt;
    enum guest_pid_kind kind;
    int32_t p = guest_pid_id(self, 0), t = guest_pid_id(self, 5), t2, t3;
    CHECK(1, p > 0 && t > 0 && t != p);
    CHECK(2, guest_pid_id(self, 5) == t && guest_pid_lookup(self, 5) == t);
    CHECK(3, guest_pid_resolve(t, &qp, &qt, &kind) == 0 && qp == self
        && qt == 5 && kind == GUEST_PID_THREAD);
    guest_pid_release(t);
    guest_pid_release(t);                       /* idempotent */
    CHECK(4, guest_pid_resolve(t, &qp, &qt, &kind) == -ESRCH);
    CHECK(5, guest_pid_lookup(self, 5) == -ESRCH);
    t2 = guest_pid_id(self, 6);
    CHECK(6, t2 > 0 && t2 != t && t2 != p);
    t3 = guest_pid_id(self, 5);
    CHECK(7, t3 > 0 && t3 != t && t3 != t2 && t3 != p);
    CHECK(8, guest_pid_lookup(self, 0) == p);
}

static void case_cyclic(void)
{
    static unsigned char seen[GUEST_PID_MAX];
    pid_t self = getpid();
    int k;
    for (k = 0; k < 100; ++k) {
        int32_t id = guest_pid_id(self, 100 + k);
        CHECK(1, id >= 2 && id < GUEST_PID_MAX);
        CHECK(2, !seen[id]);
        seen[id] = 1;
        guest_pid_release(id);
    }
}

static void case_full(void)
{
    static int32_t ids[IDS];
    pid_t self = getpid();
    int32_t extra;
    int n = fill(self, 1, ids);
    CHECK(1, n == IDS);
    CHECK(2, guest_pid_id(self, 1 + IDS) == -EAGAIN);
    guest_pid_release(ids[IDS / 2]);
    extra = guest_pid_id(self, 1 + IDS);
    CHECK(3, extra == ids[IDS / 2]);
    CHECK(4, guest_pid_id(self, 2 + IDS) == -EAGAIN);
    CHECK(5, guest_pid_lookup(self, 1) == ids[0]);
}

static void case_race(void)
{
    static unsigned char seen[GUEST_PID_MAX];
    pid_t self = getpid(), kids[4];
    int c, k;
    shared->go = 0;
    shared->ready = 0;
    for (c = 0; c < 4; ++c) {
        kids[c] = fork();
        CHECK(1, kids[c] >= 0);
        if (kids[c] == 0) {
            __sync_add_and_fetch(&shared->ready, 1);
            while (!shared->go) ;
            for (k = 0; k < 1000; ++k) {
                shared->race_ids[c][k] = guest_pid_id(self, 1 + k);
                if (shared->race_ids[c][k] <= 0) _exit(1);
            }
            _exit(0);
        }
    }
    while (shared->ready != 4) napus(100);
    shared->go = 1;
    for (c = 0; c < 4; ++c) CHECK(2, reap(kids[c]) == 0);
    for (k = 0; k < 1000; ++k) {
        int32_t id = shared->race_ids[0][k];
        CHECK(3, id >= 2 && id < GUEST_PID_MAX);
        for (c = 1; c < 4; ++c) CHECK(4, shared->race_ids[c][k] == id);
        CHECK(5, !seen[id]);
        seen[id] = 1;
        CHECK(6, guest_pid_lookup(self, 1 + k) == id);
    }
    /* Exactly 1000 ids are in use: the rest of the table is allocatable. */
    CHECK(7, fill(self, 5000, NULL) == IDS - 1000);
}

static void case_claim_crash(void)
{
    static unsigned char seen[GUEST_PID_MAX];
    pid_t self = getpid(), qp, kid;
    int qt, round, live = 0, allocated;
    int32_t id;
    enum guest_pid_kind kind;
    srand((unsigned)self);
    for (round = 0; round < 100; ++round) {
        kid = fork();
        CHECK(1, kid >= 0);
        if (kid == 0) {
            int t = 1 + (round * 37) % 300;
            for (;;) {
                id = guest_pid_id(self, t);
                if (id > 0 && t % 3 != 0) guest_pid_release(id);
                /* Its own keys too: a dead subject, reclaimed by liveness. */
                if (t % 5 == 0) guest_pid_id(getpid(), t);
                t = t % 300 + 1;
            }
        }
        napus(200 + rand() % 3000);
        CHECK(2, kill(kid, SIGKILL) == 0);
        CHECK(3, reap(kid) == 128 + SIGKILL);
        CHECK(4, wait_gone(kid));
    }
    /* No key has two ids, no id two keys: every live id is one of our
       keys and the lookup of that key gives that id back. */
    for (id = 2; id < GUEST_PID_MAX; ++id) {
        if (guest_pid_resolve(id, &qp, &qt, &kind) != 0) continue;
        CHECK(5, qp == self && qt >= 1 && qt <= 300
            && kind == GUEST_PID_THREAD);
        CHECK(6, guest_pid_lookup(qp, qt) == id);
        CHECK(7, !seen[id]);
        seen[id] = 1;
        ++live;
    }
    CHECK(8, live > 0);
    /* Every slot a dead child left (claiming, pending, releasing, or live
       for its own dead pid) is reclaimed by the allocation reaching it. */
    allocated = fill(self, 1000, NULL);
    CHECK(9, allocated + live == IDS);
}

static void case_reuse_identity(void)
{
    pid_t self = getpid(), qp;
    int qt;
    enum guest_pid_kind kind;
    int32_t old, fresh;
    set_start(self, 1000);
    old = guest_pid_id(self, 0);
    CHECK(1, old > 0 && guest_pid_id(self, 0) == old);
    set_start(self, 2000);                     /* pid reused: new process */
    fresh = guest_pid_id(self, 0);
    CHECK(2, fresh > 0 && fresh != old);
    CHECK(3, guest_pid_resolve(old, &qp, &qt, &kind) == -ESRCH);
    CHECK(4, guest_pid_lookup(self, 0) == fresh);
    CHECK(5, guest_pid_resolve(fresh, &qp, &qt, &kind) == 0 && qp == self);
}

static void case_unrelated(void)
{
    pid_t self = getpid(), peer;
    int32_t p = guest_pid_id(self, 0), t = guest_pid_id(self, 7);
    char a[16], b[16], c[16];
    char *argv[] = { self_path, "--unrelated-peer", a, b, c, NULL };
    CHECK(1, p > 0 && t > 0);
    snprintf(a, sizeof(a), "%d", (int)p);
    snprintf(b, sizeof(b), "%d", (int)t);
    snprintf(c, sizeof(c), "%d", (int)self);
    CHECK(2, posix_spawn(&peer, self_path, NULL, NULL, argv, environ) == 0);
    CHECK(3, reap(peer) == 0);
}

static int unrelated_peer(char **argv)
{
    int32_t p = atoi(argv[2]), t = atoi(argv[3]);
    pid_t parent = atoi(argv[4]), qp;
    int qt;
    enum guest_pid_kind kind;
    case_name = "unrelated-peer";
    alarm(20);
    CHECK(1, guest_pid_open() == 0);
    CHECK(2, guest_pid_lookup(parent, 0) == p);
    CHECK(3, guest_pid_lookup(parent, 7) == t);
    CHECK(4, guest_pid_resolve(p, &qp, &qt, &kind) == 0 && qp == parent
        && qt == 0 && kind == GUEST_PID_PROCESS);
    CHECK(5, guest_pid_resolve(t, &qp, &qt, &kind) == 0 && qp == parent
        && qt == 7 && kind == GUEST_PID_THREAD);
    CHECK(6, guest_pid_id(parent, 7) == t);
    return 0;
}

static void case_exec_restamp(void)
{
    pid_t self = getpid(), qp, helper, marked;
    int qt, fds[2];
    enum guest_pid_kind kind;
    int32_t id, id2, id3, k = 0;
    set_start(self, 100);
    id = guest_pid_id(self, 0);
    CHECK(1, id > 0);
    CHECK(2, guest_pid_exec_begin(id) == 0);
    set_start(self, 200);                      /* execve moved start_time */
    /* Another process neither re-keys nor sweeps away the marked slot. */
    helper = fork();
    CHECK(3, helper >= 0);
    if (helper == 0) {
        static int32_t ids[IDS];
        int n, i;
        CHECK(4, guest_pid_id(self, 0) == id);
        CHECK(5, guest_pid_lookup(self, 0) == id);
        n = fill(getpid(), 1, ids);
        CHECK(6, n == IDS - 1);
        CHECK(7, guest_pid_resolve(id, &qp, &qt, &kind) == 0 && qp == self);
        for (i = 0; i < n; ++i) guest_pid_release(ids[i]);
        _exit(0);
    }
    CHECK(8, reap(helper) == 0);
    CHECK(9, guest_pid_exec_adopt(id, self) == id);
    CHECK(10, guest_pid_id(self, 0) == id);   /* new start time stored */
    /* The helper's sweeps brought the cyclic cursor a full lap round to
       id; step it on so that a reclaim shows as a new id. */
    CHECK(28, guest_pid_id(self, 50) > 0);
    set_start(self, 300);                      /* a later mismatch */
    id2 = guest_pid_id(self, 0);
    CHECK(11, id2 > 0 && id2 != id);
    CHECK(12, guest_pid_resolve(id, &qp, &qt, &kind) == -ESRCH);
    CHECK(13, guest_pid_exec_adopt(id2, self + 4096) == -ESRCH);
    CHECK(14, guest_pid_resolve(id2, &qp, &qt, &kind) == 0 && qp == self);
    CHECK(15, guest_pid_exec_begin(id2) == 0);
    guest_pid_exec_abort(id2);
    set_start(self, 400);
    id3 = guest_pid_id(self, 0);
    CHECK(16, id3 > 0 && id3 != id2);
    CHECK(17, guest_pid_resolve(id2, &qp, &qt, &kind) == -ESRCH);
    CHECK(18, guest_pid_exec_begin(guest_pid_id(self, 9)) == -EINVAL);
    /* A marked slot whose owner is SIGKILLed is reclaimed. */
    CHECK(19, pipe(fds) == 0);
    marked = fork();
    CHECK(20, marked >= 0);
    if (marked == 0) {
        int32_t mine = guest_pid_id(getpid(), 0);
        if (mine <= 0 || guest_pid_exec_begin(mine) != 0) _exit(1);
        set_start(getpid(), 999);
        if (write(fds[1], &mine, sizeof(mine)) != sizeof(mine)) _exit(2);
        for (;;) pause();
    }
    CHECK(21, read(fds[0], &k, sizeof(k)) == sizeof(k) && k > 0);
    CHECK(22, guest_pid_resolve(k, &qp, &qt, &kind) == 0 && qp == marked);
    CHECK(23, kill(marked, SIGKILL) == 0);
    CHECK(24, reap(marked) == 128 + SIGKILL);
    CHECK(25, wait_gone(marked));
    CHECK(26, guest_pid_resolve(k, &qp, &qt, &kind) == -ESRCH);
    CHECK(27, guest_pid_lookup(marked, 0) == -ESRCH);
    close(fds[0]);
    close(fds[1]);
}

struct test_case {
    const char *name;
    void (*run)(void);
};

static const struct test_case cases[] = {
    { "basic", case_basic },
    { "thread", case_thread },
    { "cyclic", case_cyclic },
    { "full", case_full },
    { "race", case_race },
    { "claim-crash", case_claim_crash },
    { "reuse-identity", case_reuse_identity },
    { "unrelated", case_unrelated },
    { "exec-restamp", case_exec_restamp },
};

static int run_case(const struct test_case *test, const char *prefix)
{
    char table[256];
    pid_t kid;
    int status;
    snprintf(table, sizeof(table), "%s-%s", prefix, test->name);
    memset(shared, 0, sizeof(*shared));
    kid = fork();
    if (kid < 0) return 2;
    if (kid == 0) {
        case_name = test->name;
        alarm(20);
        CHECK(0, setenv("LINUXEMU_GUEST_PID_TABLE", table, 1) == 0);
        guest_pid_set_identity(fake_identity);
        CHECK(0, guest_pid_open() == 0);
        test->run();
        printf("guest_pid_test.%s=ok\n", test->name);
        fflush(stdout);
        _exit(0);
    }
    status = reap(kid);
    shm_unlink(table);
    if (status != 0)
        printf("guest_pid_test.%s=fail status=%d\n", test->name, status);
    fflush(stdout);
    return status;
}

int main(int argc, char **argv)
{
    char default_prefix[64];
    const char *prefix = default_prefix;
    int i, first = 1, failed = 0, ran = 0;
    size_t c;

    if (realpath(argv[0], self_path) == NULL)
        snprintf(self_path, sizeof(self_path), "%s", argv[0]);
    if (argc == 5 && strcmp(argv[1], "--unrelated-peer") == 0)
        return unrelated_peer(argv);
    snprintf(default_prefix, sizeof(default_prefix),
        "/linuxemu-pids-test-guestpid-%d", (int)getpid());
    if (argc >= 3 && strcmp(argv[1], "--prefix") == 0) {
        prefix = argv[2];
        first = 3;
    }
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANON, -1, 0);
    if (shared == MAP_FAILED) {
        perror("guest-pid-test: mmap");
        return 2;
    }
    for (c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        int wanted = first >= argc;
        for (i = first; i < argc; ++i)
            if (strcmp(argv[i], cases[c].name) == 0) wanted = 1;
        if (!wanted) continue;
        ++ran;
        i = run_case(&cases[c], prefix);
        if (i != 0 && failed == 0) failed = i;
    }
    if (ran == 0) {
        fprintf(stderr, "guest-pid-test: no such case\n");
        return 2;
    }
    printf("guest_pid_test_failures=%s\n", failed ? "yes" : "0");
    return failed;
}
