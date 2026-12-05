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
 *
 *   guest-pid-test --audit NAME [--no-sweep] [--live FILE] [--expect-dead]
 * audits an existing table NAME (scripts/run-pid-gate.sh), with
 * kill(pid, 0) liveness only (no start-time callback), reading slots
 * without reclaiming them: no key may be held by two live ids; with
 * --live, every live QNX pid listed in FILE must have an id (a live
 * process whose slot was freed would be missing); unless --no-sweep, with
 * --expect-dead at least one dead slot must be there before one
 * allocation sweep (thread ids of its own pid until the table is full,
 * then freed), after which no dead slot may be left and every slot left
 * must resolve.  Prints audit_* lines; exit 10+N for failed check N.
 *
 *   guest-pid-test --storm-kill NAME SECONDS
 * kill -9s Linuxemu cores registered in table NAME for SECONDS: claimants
 * mid-claim first, else the newest fork child not yet exec'd (see
 * storm_kill).  Prints storm_kill_* counts.
 */
#include "guest_pid.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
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

/* alarm() is not inherited across fork: every helper sets its own, so a
   case that times out leaves no spinning orphans. */
static pid_t fork_child(void)
{
    pid_t pid = fork();
    if (pid == 0) alarm(20);
    return pid;
}

/* exec-race: on its first call, fake_identity runs this exec of the
   owner (begin, start time moves, adopt) before answering. */
static int32_t exec_race_id;
static uint64_t exec_race_pre, exec_race_post;
static void set_start(pid_t pid, uint64_t start);

/* exec-sweep: the callback parks two threads for good mid-claim, as
   execve stops a process's other threads.  Parking inside the callback,
   not by an async signal, keeps them out of libc: a thread frozen at a
   random point can hold a libc mutex the rest of the process then needs
   (seen on QNX).  guest_pid_id calls the identity once on entry, once
   after claiming its slot (CLAIMING), and in settle when it judges a
   rival LIVE slot against a different start time (PENDING). */
#define PARK_CLAIMING_TID 7001
#define PARK_PENDING_TID 7002
static int park_on, park_inner, park_calls_claiming, park_calls_pending;
static pthread_t park_claiming, park_pending;
static volatile int parked;

static void park(void)
{
    __sync_add_and_fetch(&parked, 1);
    for (;;) pause();
}

/* fake_identity calls per pid (the hint and fork cases count reads). */
static pid_t count_pid;
static int count_calls;

static uint64_t fake_identity(pid_t pid)
{
    int i;
    if (pid == count_pid) ++count_calls;
    if (park_on && !park_inner) {
        if (pthread_equal(pthread_self(), park_claiming)) {
            if (++park_calls_claiming == 2) park();    /* slot CLAIMING */
            return FAKE_START + 1;
        }
        if (pthread_equal(pthread_self(), park_pending)) {
            if (++park_calls_pending == 2) {
                /* Before our slot is published, make a LIVE rival of the
                   same key with another start time: settle will ask. */
                park_inner = 1;
                if (guest_pid_id(getpid(), PARK_PENDING_TID) <= 0) _exit(7);
                park_inner = 0;
            } else if (park_calls_pending == 3) {
                park();                                /* slot PENDING */
            }
            return FAKE_START + 1;
        }
    }
    if (exec_race_id != 0) {
        int32_t id = exec_race_id;
        exec_race_id = 0;
        if (guest_pid_exec_begin(id) != 0) _exit(8);
        set_start(getpid(), exec_race_post);
        if (guest_pid_exec_adopt(id, getpid()) != id) _exit(9);
        return exec_race_pre;            /* read "before" the exec */
    }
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

static void case_cred(void)
{
    uint32_t ids[4];
    int32_t id, t;
    CHECK(1, guest_pid_start(0, 0) == 0);
    id = guest_pid_self();
    CHECK(2, id >= 2 && guest_pid_cred(id, ids) == -ESRCH);
    CHECK(3, guest_pid_set_cred(10001, 10003, 10002, 10004) == 0);
    CHECK(4, guest_pid_cred(id, ids) == 0 && ids[0] == 10001 &&
        ids[1] == 10003 && ids[2] == 10002 && ids[3] == 10004);
    CHECK(5, guest_pid_set_cred(0, 0, 0, 0) == 0 &&
        guest_pid_cred(id, ids) == 0 && ids[0] == 0 && ids[3] == 0);
    t = guest_pid_id(getpid(), 9);
    CHECK(6, t > 0 && guest_pid_cred(t, ids) == -ESRCH);
    CHECK(7, guest_pid_cred(0, ids) == -ESRCH &&
        guest_pid_cred(GUEST_PID_MAX, ids) == -ESRCH);
    /* A released slot reads as gone; re-claimed by another process (the
       table full but for it, so the next claim takes it) its old ids
       never show: it has none until it publishes. */
    CHECK(8, guest_pid_set_cred(7, 7, 7, 7) == 0);
    CHECK(9, fill(getpid(), 100, NULL) == IDS - 2);
    guest_pid_release(id);
    CHECK(10, guest_pid_cred(id, ids) == -ESRCH);
    t = guest_pid_id(getppid(), 0);
    CHECK(11, t == id);
    CHECK(12, guest_pid_cred(t, ids) == -ESRCH);
}

/* cred-noopen: a reader with no table mapped gets -ESRCH and creates
   none. */
static void case_cred_noopen(void)
{
    uint32_t ids[4];
    const char *name = getenv("LINUXEMU_GUEST_PID_TABLE");
    int fd;
    CHECK(1, name != NULL && name[0] != '\0');
    CHECK(2, guest_pid_cred(5, ids) == -ESRCH);
    fd = shm_open(name, O_RDONLY, 0);
    CHECK(3, fd < 0 && errno == ENOENT);
}

/* fork-cred: whichever side of a fork claims the child's slot writes the
   parent's ids into it, so the child shows them before it publishes. */
static void case_fork_cred(void)
{
    uint32_t ids[4], mark;
    pid_t kid;
    int32_t id;
    CHECK(1, guest_pid_start(0, 0) == 0);
    CHECK(2, guest_pid_set_cred(10001, 10003, 10002, 10004) == 0);
    /* The parent claims first. */
    shared->go = 0;
    mark = guest_pid_fork_mark();
    kid = fork_child();
    CHECK(3, kid >= 0);
    if (kid == 0) {
        while (!shared->go) napus(1000);
        if (guest_pid_after_fork() != 0) _exit(2);
        _exit(0);
    }
    id = guest_pid_forked(kid, mark);
    CHECK(4, id > 0 && guest_pid_cred(id, ids) == 0 && ids[0] == 10001 &&
        ids[1] == 10003 && ids[2] == 10002 && ids[3] == 10004);
    shared->go = 1;
    CHECK(5, reap(kid) == 0);
    guest_pid_release(id);
    /* The child claims first. */
    shared->go = 0;
    shared->race_ids[0][0] = 0;
    CHECK(6, guest_pid_set_cred(20001, 20003, 20002, 20004) == 0);
    mark = guest_pid_fork_mark();
    kid = fork_child();
    CHECK(7, kid >= 0);
    if (kid == 0) {
        if (guest_pid_after_fork() != 0) _exit(2);
        shared->race_ids[0][0] = guest_pid_self();
        while (!shared->go) napus(1000);
        _exit(0);
    }
    while (shared->race_ids[0][0] == 0) napus(1000);
    id = shared->race_ids[0][0];
    CHECK(8, guest_pid_cred(id, ids) == 0 && ids[0] == 20001 &&
        ids[1] == 20003 && ids[2] == 20002 && ids[3] == 20004);
    CHECK(9, guest_pid_forked(kid, mark) == id);
    shared->go = 1;
    CHECK(10, reap(kid) == 0);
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
        kids[c] = fork_child();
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
        kid = fork_child();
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
    helper = fork_child();
    CHECK(3, helper >= 0);
    if (helper == 0) {
        static int32_t ids[IDS];
        int n, i;
        /* Not its slot: begin and adopt refuse, abort leaves the mark (a
           cleared mark would let the start-time mismatch reclaim it). */
        CHECK(30, guest_pid_exec_begin(id) == -ESRCH);
        CHECK(31, guest_pid_exec_adopt(id, self) == -ESRCH);
        guest_pid_exec_abort(id);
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
    /* lookup never creates: it finds id only if adopt stored the new
       start time (200), else the mismatch reclaims it. */
    CHECK(29, guest_pid_lookup(self, 0) == id);
    CHECK(10, guest_pid_id(self, 0) == id);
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
    marked = fork_child();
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

/* A get-or-create that read the start time before the owner exec'd and
   adopted the slot must not reclaim it on that stale reading. */
static void case_exec_race(void)
{
    pid_t self = getpid(), qp;
    int qt;
    enum guest_pid_kind kind;
    int32_t id;
    set_start(self, 500);
    id = guest_pid_id(self, 0);
    CHECK(1, id > 0);
    exec_race_pre = 500;
    exec_race_post = 600;
    exec_race_id = id;              /* fires on guest_pid_id's first read */
    CHECK(2, guest_pid_id(self, 0) == id);
    CHECK(3, exec_race_id == 0);
    CHECK(4, guest_pid_lookup(self, 0) == id);
    CHECK(5, guest_pid_resolve(id, &qp, &qt, &kind) == 0 && qp == self
        && qt == 0);
}

/* exec-sweep: threads looping get-or-create/release, each frozen at a
   random point by a signal whose handler never returns (as execve stops
   them), leaving claims half-done under our own, still live, pid. */
static void *claim_thread(void *arg)
{
    if (arg == NULL) park_claiming = pthread_self();
    else park_pending = pthread_self();
    guest_pid_id(getpid(), arg == NULL ? PARK_CLAIMING_TID
        : PARK_PENDING_TID);
    return NULL;                    /* never: the callback parks it */
}

/* Live ids, and how many free-able slots the allocator cannot reach. */
static int count_live(void)
{
    pid_t qp;
    int qt, live = 0;
    enum guest_pid_kind kind;
    int32_t id;
    for (id = 2; id < GUEST_PID_MAX; ++id)
        if (guest_pid_resolve(id, &qp, &qt, &kind) == 0) ++live;
    return live;
}

static int count_stranded(void)
{
    static int32_t ids[IDS];
    int live = count_live(), n = fill(getpid(), 100000, ids), i;
    for (i = 0; i < n; ++i) guest_pid_release(ids[i]);
    return n < 0 ? -1 : IDS - live - n;
}

static void case_exec_sweep(void)
{
    pid_t self = getpid();
    pthread_t thread;
    int32_t id, rival;
    id = guest_pid_id(self, 0);
    CHECK(1, id > 0);
    park_on = 1;
    CHECK(2, pthread_create(&thread, NULL, claim_thread, NULL) == 0);
    while (parked < 1) napus(100);
    CHECK(3, pthread_create(&thread, NULL, claim_thread, &park_pending) == 0);
    while (parked < 2) napus(100);
    /* One slot CLAIMING(us), one PENDING (claimant us) with an index
       entry, both under our live pid: the allocator can reach neither. */
    rival = guest_pid_lookup(self, PARK_PENDING_TID);
    CHECK(4, rival > 0 && rival != id);
    CHECK(5, guest_pid_lookup(self, PARK_CLAIMING_TID) == -ESRCH);
    CHECK(6, count_stranded() == 2);
    /* "execve" (the old image's threads are gone): the new image adopts
       its slot, which frees both. */
    CHECK(7, guest_pid_exec_begin(id) == 0);
    CHECK(8, guest_pid_exec_adopt(id, self) == id);
    CHECK(9, count_stranded() == 0);
    CHECK(10, guest_pid_lookup(self, 0) == id);
    CHECK(11, guest_pid_lookup(self, PARK_PENDING_TID) == rival);
    CHECK(12, guest_pid_lookup(self, PARK_CLAIMING_TID) == -ESRCH);
}

/* A process slot outlives its process while a group with its pid lives
   (a reaped leader with a live member), and is reclaimed once the group
   is empty.  The member is the leader's child, orphaned when it exits. */
static void case_group_alive(void)
{
    pid_t leader, qp;
    int qt, i;
    int32_t id;
    enum guest_pid_kind kind;
    leader = fork_child();
    CHECK(1, leader >= 0);
    if (leader == 0) {
        pid_t member;
        if (setpgid(0, 0) != 0) _exit(2);
        member = fork_child();
        if (member < 0) _exit(3);
        if (member == 0) {
            while (!shared->go) napus(1000);     /* stays in the group */
            _exit(0);
        }
        shared->ready = 1;
        _exit(0);
    }
    while (!shared->ready) napus(1000);
    id = guest_pid_id(leader, 0);
    CHECK(2, id > 0);
    CHECK(3, reap(leader) == 0);
    CHECK(4, wait_gone(leader));
    CHECK(5, kill(-leader, 0) == 0);
    /* The process is gone, its group lives: not reclaimed. */
    CHECK(6, guest_pid_lookup(leader, 0) == id);
    CHECK(7, guest_pid_resolve(id, &qp, &qt, &kind) == 0 && qp == leader);
    CHECK(8, guest_pid_id(leader, 0) == id);
    /* A thread slot of the dead process is judged by the process. */
    CHECK(9, guest_pid_id(leader, 7) > 0);
    CHECK(10, guest_pid_lookup(leader, 7) == -ESRCH);
    shared->go = 1;                             /* the member exits */
    for (i = 0; i < 4000 && !(kill(-leader, 0) == -1 && errno == ESRCH);
            ++i)
        napus(500);
    CHECK(11, kill(-leader, 0) == -1 && errno == ESRCH);
    CHECK(12, guest_pid_lookup(leader, 0) == -ESRCH);
    CHECK(13, guest_pid_resolve(id, &qp, &qt, &kind) == -ESRCH);
}

/* --audit: the table read as it is (guest_pid_inspect: no slot is judged
   or reclaimed by reading it). */
struct audit_key { pid_t pid; int tid; int32_t id; };

static int audit_key_cmp(const void *a, const void *b)
{
    const struct audit_key *x = a, *y = b;
    if (x->pid != y->pid) return x->pid < y->pid ? -1 : 1;
    if (x->tid != y->tid) return x->tid < y->tid ? -1 : 1;
    return 0;
}

/* The table's own liveness: the process, or for a process slot a
   process group with its pid. */
static int audit_alive(pid_t pid, int tid)
{
    if (kill(pid, 0) == 0 || errno != ESRCH) return 1;
    return tid == 0 && (kill(-pid, 0) == 0 || errno != ESRCH);
}

struct audit_count {
    int live;            /* LIVE or EXEC slots */
    int dead;            /* ...whose subject is gone */
    int busy;            /* slots not FREE */
    int duplicates;      /* live keys held by two ids */
};

/* Reads every slot without reclaiming; keys receives the live ones. */
static void audit_scan(struct audit_key *keys, struct audit_count *c,
    int verbose)
{
    struct guest_pid_slot_view v;
    int n = 0, i;
    int32_t id;
    memset(c, 0, sizeof(*c));
    for (id = 2; id < GUEST_PID_MAX; ++id) {
        if (guest_pid_inspect(id, &v) != 0) continue;
        if (v.state != GUEST_PID_SLOT_FREE) ++c->busy;
        if (v.state != GUEST_PID_SLOT_LIVE && v.state != GUEST_PID_SLOT_EXEC)
            continue;
        ++c->live;
        if (!audit_alive(v.pid, v.tid)) {
            if (verbose)
                fprintf(stderr, "audit: id %d holds dead qnx pid %d tid %d\n",
                    (int)id, (int)v.pid, v.tid);
            ++c->dead;
            continue;
        }
        keys[n].pid = v.pid;
        keys[n].tid = v.tid;
        keys[n].id = id;
        ++n;
    }
    qsort(keys, n, sizeof(keys[0]), audit_key_cmp);
    for (i = 1; i < n; ++i)
        if (audit_key_cmp(&keys[i - 1], &keys[i]) == 0) {
            fprintf(stderr, "audit: qnx pid %d tid %d has ids %d and %d\n",
                (int)keys[i].pid, keys[i].tid, (int)keys[i - 1].id,
                (int)keys[i].id);
            ++c->duplicates;
        }
}

/* Every live process in the file (one QNX pid per line) has an id: a
   live process whose slot was freed (and its id reissued) would be
   missing.  A newborn may not have registered yet: retry for 2 s.
   Prints audit_live_checked/_gone; returns the number missing. */
static int audit_live_pids(const char *path)
{
    FILE *f = fopen(path, "r");
    long value;
    int checked = 0, gone = 0, missing = 0, k;
    if (f == NULL) return -1;
    while (fscanf(f, "%ld", &value) == 1) {
        pid_t pid = (pid_t)value;
        int32_t id = -ESRCH;
        if (pid <= 1) continue;
        for (k = 0; k < 200; ++k) {
            id = guest_pid_peek(pid, 0);
            if (id > 0 || (kill(pid, 0) == -1 && errno == ESRCH)) break;
            napus(10000);
        }
        if (id > 0) ++checked;
        else if (kill(pid, 0) == -1 && errno == ESRCH) ++gone;
        else {
            fprintf(stderr, "audit: live qnx pid %d has no id\n", (int)pid);
            ++missing;
        }
    }
    fclose(f);
    printf("audit_live_checked=%d\naudit_live_gone=%d\naudit_live_missing=%d\n",
        checked, gone, missing);
    return missing;
}

/* --audit NAME [--no-sweep] [--live FILE] [--expect-dead]
   1. a scan: live slots, dead ones, keys on two ids (must be none);
   2. --live: every live pid in FILE has an id;
   3. unless --no-sweep (the table must be idle): --expect-dead requires a
      dead slot before the sweep (so the sweep has work); one allocation
      sweep (thread ids of our pid until the table is full, then freed),
      which must reclaim every dead slot: afterwards every slot left is
      live, resolves, and the busy count is what the sweep could not take.
*/
static int audit(int argc, char **argv)
{
    static struct audit_key keys[IDS];
    static int32_t ids[IDS];
    struct audit_count before, after;
    const char *name = argv[2], *live_file = NULL;
    int sweep = 1, expect_dead = 0, filled, resolving, i;
    int32_t id;
    case_name = "audit";
    alarm(60);
    for (i = 3; i < argc; ++i) {
        if (strcmp(argv[i], "--no-sweep") == 0) sweep = 0;
        else if (strcmp(argv[i], "--expect-dead") == 0) expect_dead = 1;
        else if (strcmp(argv[i], "--live") == 0 && i + 1 < argc)
            live_file = argv[++i];
        else CHECK(0, 0);
    }
    CHECK(0, setenv("LINUXEMU_GUEST_PID_TABLE", name, 1) == 0);
    CHECK(0, guest_pid_open() == 0);
    audit_scan(keys, &before, !sweep ? 0 : 1);
    printf("audit_live_before=%d\naudit_dead_before=%d\n"
        "audit_duplicates_before=%d\n", before.live, before.dead,
        before.duplicates);
    CHECK(1, before.duplicates == 0);
    if (live_file != NULL) CHECK(2, audit_live_pids(live_file) == 0);
    if (sweep) {
        CHECK(3, !expect_dead || before.dead > 0);
        filled = fill(getpid(), 1000000, ids);
        CHECK(4, filled >= 0);
        for (i = 0; i < filled; ++i) guest_pid_release(ids[i]);
        audit_scan(keys, &after, 1);
        resolving = 0;
        for (id = 2; id < GUEST_PID_MAX; ++id) {
            pid_t qp;
            int qt;
            enum guest_pid_kind kind;
            if (guest_pid_resolve(id, &qp, &qt, &kind) == 0) ++resolving;
        }
        printf("audit_sweep_free=%d\naudit_sweep_kept=%d\n"
            "audit_live_after=%d\naudit_dead_after=%d\n"
            "audit_resolving_after=%d\naudit_duplicates_after=%d\n",
            filled, IDS - filled, after.live, after.dead, resolving,
            after.duplicates);
        CHECK(5, after.dead == 0);                 /* the sweep got them */
        CHECK(6, after.busy == IDS - filled);
        CHECK(7, resolving == after.live && after.live == after.busy);
        CHECK(8, after.duplicates == 0);
    }
    printf("audit=ok\n");
    fflush(stdout);
    return 0;
}

/* --storm-kill NAME SECONDS: kill -9 storm processes where the table is
   most fragile, for SECONDS: a claimant mid-claim (CLAIMING or PENDING),
   or else a fork child not yet exec'd (a LIVE process slot with start
   time 0, among the newest).  Only Linuxemu cores are killed
   (/proc/<pid>/exefile names linuxemu): a native process holding an id in
   the table is never touched.  Prints storm_kill_* counts. */
static int is_core(pid_t pid)
{
    char path[64], exe[512];
    FILE *f;
    size_t n;
    snprintf(path, sizeof(path), "/proc/%d/exefile", (int)pid);
    f = fopen(path, "r");
    if (f == NULL) return 0;
    n = fread(exe, 1, sizeof(exe) - 1, f);
    fclose(f);
    exe[n] = '\0';
    return strstr(exe, "linuxemu") != NULL;
}

static int storm_kill(const char *name, int seconds)
{
    struct guest_pid_slot_view v;
    time_t end = time(NULL) + seconds;
    unsigned seed = (unsigned)getpid();
    int claiming = 0, pending = 0, forked = 0, scans = 0;
    case_name = "storm-kill";
    CHECK(0, setenv("LINUXEMU_GUEST_PID_TABLE", name, 1) == 0);
    CHECK(0, guest_pid_open() == 0);
    while (time(NULL) < end) {
        pid_t target = 0, newest = 0;
        uint32_t newest_inc = 0;
        int kind = 0;
        int32_t id;
        ++scans;
        for (id = 2; id < GUEST_PID_MAX && target == 0; ++id) {
            if (guest_pid_inspect(id, &v) != 0) continue;
            if (v.state == GUEST_PID_SLOT_CLAIMING && v.claimant > 1) {
                target = v.claimant;
                kind = 1;
            } else if (v.state == GUEST_PID_SLOT_PENDING && v.claimant > 1) {
                target = v.claimant;
                kind = 2;
            } else if (v.state == GUEST_PID_SLOT_LIVE && v.tid == 0 &&
                    v.start == 0 && v.pid > 1 &&
                    (newest == 0 || (int32_t)(v.inc - newest_inc) > 0)) {
                newest = v.pid;
                newest_inc = v.inc;
            }
        }
        if (target == 0 && newest != 0) {
            target = newest;
            kind = 3;
        }
        if (target != 0 && target != getpid() && is_core(target) &&
                kill(target, SIGKILL) == 0) {
            if (kind == 1) ++claiming;
            else if (kind == 2) ++pending;
            else ++forked;
        }
        seed = seed * 1103515245u + 12345u;
        napus(20000 + (long)(seed >> 16) % 80000);  /* 20-100 ms */
    }
    printf("storm_kill_scans=%d\nstorm_kill_claiming=%d\n"
        "storm_kill_pending=%d\nstorm_kill_fork_children=%d\n"
        "storm_kill_total=%d\n", scans, claiming, pending, forked,
        claiming + pending + forked);
    fflush(stdout);
    return 0;
}

/* fork-mark: the parent gets a fork child's id without reading the
   child's start time, and the child, registering itself with the mark
   it inherits, gets the same id without reading its own; a slot older
   than the mark is judged on a read. */
static void case_fork_mark(void)
{
    pid_t kid, qp;
    int qt;
    enum guest_pid_kind kind;
    uint32_t mark;
    int32_t id;
    shared->race_ids[0][0] = 0;
    mark = guest_pid_fork_mark();
    kid = fork_child();
    CHECK(1, kid >= 0);
    if (kid == 0) {
        count_pid = getpid();
        count_calls = 0;
        if (guest_pid_after_fork() != 0) _exit(2);
        if (count_calls != 0) _exit(3);      /* the child reads none */
        shared->race_ids[0][0] = guest_pid_self();
        while (!shared->go) napus(1000);
        _exit(0);
    }
    count_pid = kid;
    count_calls = 0;
    id = guest_pid_forked(kid, mark);
    CHECK(2, id > 0);
    CHECK(3, count_calls == 0);                 /* no start-time read */
    while (shared->race_ids[0][0] == 0) napus(1000);
    CHECK(4, shared->race_ids[0][0] == id);
    CHECK(4, guest_pid_resolve(id, &qp, &qt, &kind) == 0 && qp == kid
        && qt == 0);
    CHECK(5, guest_pid_forked(kid, mark) == id);  /* idempotent */
    CHECK(6, guest_pid_lookup(kid, 0) == id);
    shared->go = 1;
    CHECK(7, reap(kid) == 0);
    guest_pid_release(id);
    /* A slot older than the mark is judged on a start-time read: a stale
       one (another start time) is reclaimed, never handed out. */
    set_start(getpid(), 7000);
    id = guest_pid_id(getpid(), 0);
    CHECK(8, id > 0);
    mark = guest_pid_fork_mark();
    set_start(getpid(), 7001);                 /* "reused" after the mark */
    count_pid = getpid();
    count_calls = 0;
    CHECK(9, guest_pid_forked(getpid(), mark) != id);
    CHECK(10, count_calls > 0);
}

/* fork-full: a fork child that finds the table full waits for the
   parent's verdict instead of exiting: it takes the id the parent got
   when a slot freed meanwhile, and stays (to be killed by the parent,
   linux_fork_process) when the parent's guest_pid_forked fails too, so a
   fork never succeeds with a child that then exits. */
static void case_fork_full(void)
{
    static int32_t ids[IDS];
    pid_t kid;
    uint32_t mark;
    int32_t id;
    int status;
    CHECK(1, fill(getpid(), 1, ids) == IDS);
    /* The parent succeeds after the child failed. */
    shared->race_ids[0][0] = 0;
    mark = guest_pid_fork_mark();
    kid = fork_child();
    CHECK(2, kid >= 0);
    if (kid == 0) {
        if (guest_pid_after_fork() != 0) _exit(2);
        shared->race_ids[0][0] = guest_pid_self();
        while (!shared->go) napus(1000);
        _exit(0);
    }
    napus(2000 * 1000);                  /* the child has found it full */
    CHECK(3, waitpid(kid, &status, WNOHANG) == 0);
    guest_pid_release(ids[IDS / 2]);
    id = guest_pid_forked(kid, mark);
    CHECK(4, id == ids[IDS / 2]);
    while (shared->race_ids[0][0] == 0 && waitpid(kid, &status, WNOHANG)
            == 0)
        napus(1000);
    CHECK(5, shared->race_ids[0][0] == id);
    shared->go = 1;
    CHECK(6, reap(kid) == 0);
    guest_pid_release(id);                     /* as wait4 does: full again */
    CHECK(6, guest_pid_id(getpid(), 1 + IDS) == id);
    /* The parent fails too: the child is still there to be killed. */
    mark = guest_pid_fork_mark();
    kid = fork_child();
    CHECK(7, kid >= 0);
    if (kid == 0) {
        if (guest_pid_after_fork() != 0) _exit(2);
        _exit(3);
    }
    CHECK(8, guest_pid_forked(kid, mark) == -EAGAIN);
    napus(500 * 1000);
    CHECK(9, waitpid(kid, &status, WNOHANG) == 0);
    kill(kid, SIGKILL);
    CHECK(10, reap(kid) == 128 + SIGKILL);
}

/* sweep-no-read: the allocator's sweep judges the slots it passes on
   ESRCH alone, never reading a start time; a start-time mismatch is
   still found by the key's own lookup, on a fresh read. */
static void case_sweep_no_read(void)
{
    pid_t kid = fork_child();
    int32_t id;
    CHECK(1, kid >= 0);
    if (kid == 0) {
        while (!shared->go) napus(1000);
        _exit(0);
    }
    set_start(kid, 5000);
    id = guest_pid_id(kid, 0);
    CHECK(2, id > 0);
    count_pid = kid;
    count_calls = 0;
    /* The last, failing allocation sweeps every slot, kid's included. */
    CHECK(3, fill(getpid(), 1, NULL) == IDS - 1);
    CHECK(4, count_calls == 0);
    /* No hint of kid's start time was taken (no read): the lookup reads. */
    set_start(kid, 6000);                      /* as if the pid were reused */
    CHECK(5, guest_pid_lookup(kid, 0) == -ESRCH && count_calls == 1);
    shared->go = 1;
    CHECK(6, reap(kid) == 0);
}

/* reaped-sender: a sender's id stays readable after wait4 reaped and
   released it (guest_pid_note_reaped), as si_pid does on Linux. */
static void case_reaped_sender(void)
{
    pid_t kid = fork_child(), gone;
    int32_t id;
    CHECK(1, kid >= 0);
    if (kid == 0) _exit(0);
    id = guest_pid_id(kid, 0);
    CHECK(2, id > 0);
    CHECK(3, guest_pid_sender(kid) == id);
    CHECK(4, reap(kid) == 0);
    CHECK(5, wait_gone(kid));
    guest_pid_note_reaped(kid, id);
    guest_pid_release(id);
    CHECK(6, guest_pid_lookup(kid, 0) == -ESRCH);
    CHECK(7, guest_pid_sender(kid) == id);
    CHECK(8, guest_pid_sender_known(kid) == id);
    /* Not noted: a gone sender reads 0. */
    gone = fork_child();
    CHECK(9, gone >= 0);
    if (gone == 0) _exit(0);
    CHECK(10, reap(gone) == 0 && wait_gone(gone));
    CHECK(11, guest_pid_sender(gone) == 0);
    CHECK(12, guest_pid_sender_known(gone) == 0);
}

/* lookup-hint: lookups of one live process within a second read its
   start time once; a mismatch is still decided on a fresh read. */
static void case_lookup_hint(void)
{
    pid_t kid = fork_child();
    int32_t id;
    int k;
    CHECK(1, kid >= 0);
    if (kid == 0) {
        while (!shared->go) napus(1000);
        _exit(0);
    }
    set_start(kid, 5000);
    id = guest_pid_id(kid, 0);
    CHECK(2, id > 0);
    count_pid = kid;
    count_calls = 0;
    for (k = 0; k < 20; ++k) CHECK(3, guest_pid_lookup(kid, 0) == id);
    CHECK(4, count_calls == 1);
    /* The slot says 5000, the hint 5000, the process now 6000 (as if its
       pid were reused): the hint stands for a second (QNX can't reuse a
       pid that fast), then a fresh read finds the mismatch. */
    set_start(kid, 6000);
    napus(1100 * 1000);
    CHECK(5, guest_pid_lookup(kid, 0) == -ESRCH);
    shared->go = 1;
    CHECK(6, reap(kid) == 0);
}

/* clock-wrap: the start-time hint's age is taken modulo 2^32 ms, so it
   holds across the clock's wrap (every 49.7 days of uptime) and expires
   after a second on either side of it. */
static volatile uint32_t fake_ms;
static uint32_t fake_clock(void)
{
    return fake_ms;
}

static void case_clock_wrap(void)
{
    pid_t kid = fork_child();
    int32_t id;
    CHECK(1, kid >= 0);
    if (kid == 0) {
        while (!shared->go) napus(1000);
        _exit(0);
    }
    guest_pid_set_clock(fake_clock);
    set_start(kid, 5000);
    id = guest_pid_id(kid, 0);
    CHECK(2, id > 0);
    count_pid = kid;
    count_calls = 0;
    fake_ms = 0xfffffe00u;                 /* 512 ms before the wrap */
    CHECK(3, guest_pid_lookup(kid, 0) == id && count_calls == 1);
    fake_ms = 0x100u;                      /* 768 ms later, wrapped */
    CHECK(4, guest_pid_lookup(kid, 0) == id && count_calls == 1);
    fake_ms = 0x100u + 400u;               /* 1168 ms after the read */
    CHECK(5, guest_pid_lookup(kid, 0) == id && count_calls == 2);
    guest_pid_set_clock(NULL);
    shared->go = 1;
    CHECK(6, reap(kid) == 0);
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
    { "cred", case_cred },
    { "cred-noopen", case_cred_noopen },
    { "fork-cred", case_fork_cred },
    { "unrelated", case_unrelated },
    { "exec-restamp", case_exec_restamp },
    { "exec-race", case_exec_race },
    { "exec-sweep", case_exec_sweep },
    { "group-alive", case_group_alive },
    { "fork-mark", case_fork_mark },
    { "reaped-sender", case_reaped_sender },
    { "lookup-hint", case_lookup_hint },
    { "clock-wrap", case_clock_wrap },
    { "fork-full", case_fork_full },
    { "sweep-no-read", case_sweep_no_read },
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
        if (strcmp(test->name, "cred-noopen") != 0)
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
    if (argc >= 3 && strcmp(argv[1], "--audit") == 0)
        return audit(argc, argv);
    if (argc == 4 && strcmp(argv[1], "--storm-kill") == 0)
        return storm_kill(argv[2], atoi(argv[3]));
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
