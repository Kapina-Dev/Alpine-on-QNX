/*
 * Native test for src/guest_futex_table.c (the device-wide shared futex
 * waiter table).
 *
 *   guest-futex-test [--prefix NAME] [case...]
 *
 * No case names: every case.  Each case runs in its own forked child
 * against its own table (LINUXEMU_GUEST_FUTEX_TABLE=<prefix>-<case>,
 * default prefix /linuxemu-futex-test-unit-<pid>), which the parent
 * unlinks after the child exits.  A passing case prints
 * guest_futex_test.<case>=ok; a failing check prints
 * "guest-futex-test: <case> check N failed (errno E)" on stderr and the
 * child exits 10+N.  The test exits with the first failing code.  Futex
 * words live in a MAP_SHARED|MAP_ANON page made before forking.  The
 * start-time identity is faked (one start time for every pid), so
 * liveness is kill(pid, 0).
 *
 *   guest-futex-test --unrelated-peer
 * is the posix_spawned helper of the "unrelated" case (it finds the
 * table through the inherited LINUXEMU_GUEST_FUTEX_TABLE).
 *
 *   guest-futex-test --exec-sweep
 * is the exec'd image of the "exec-sweep" case: it sweeps the slots its
 * old image (same pid) left and exits 0 if the table is then empty.
 *
 *   guest-futex-test --audit
 * reads the table LINUXEMU_GUEST_FUTEX_TABLE names (required: it never
 * opens the user's real table) and prints
 * "guest_futex_audit used=U dead=D"; exit 0 when both are 0, 1 when not,
 * 2 when it can't read the table (scripts/run-futex-gate.sh).  Liveness
 * is kill(pid, 0) only.
 *
 * Built with -DGUEST_FUTEX_TESTING (scripts/build-native-probes.sh), so
 * the table honours GUEST_FUTEX_TEST_DIE_AFTER_MARK=1 ("waker-dies").
 */
#include "guest_futex_table.h"
#include "linux_diagnostics.h"

#include <errno.h>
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

#define ANY 0xffffffffu
#define FAKE_START 0x5a5a0001ull
#define STORM_MS 3000
#define STORM_WAITERS 8
#define STORM_WAKERS 4
#define STORM_LONG_MS 500         /* a wait this long while wakers run */
#define STORM_LONG_ALLOWED 3      /* kills mid-wake can cause a few */
#define PROMPT_ROUNDS 300
#define PROMPT_US 200000          /* a lost wake recovers only at 1 s */
#define MAX_KILLS 1024

static const char *case_name = "main";
static char self_path[PATH_MAX];

#define CHECK(n, condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "guest-futex-test: %s check %d failed (errno %d)" \
            " line %d: %s\n", case_name, (n), errno, __LINE__, #condition); \
        _exit(10 + (n)); \
    } \
} while (0)

/* Shared between a case and its forked helpers. */
struct shared {
    volatile uint32_t word[4];
    volatile int stop;
    volatile uint32_t returned_ms;
    volatile uint32_t returned_us;
    volatile int go, done;
    volatile uint32_t expect;
    volatile uint32_t waits, long_waits;
};
static struct shared *shared;

static uint64_t fake_identity(pid_t pid)
{
    (void)pid;
    return FAKE_START;
}

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)ts.tv_sec * 1000u + (uint32_t)(ts.tv_nsec / 1000000);
}

static uint32_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)ts.tv_sec * 1000000u + (uint32_t)(ts.tv_nsec / 1000);
}

static void napus(long us)
{
    struct timespec ts;
    ts.tv_sec = us / 1000000;
    ts.tv_nsec = (us % 1000000) * 1000;
    nanosleep(&ts, NULL);
}

static void deadline_in(struct timespec *ts, long ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static struct guest_futex_key key_of(uint64_t object)
{
    struct guest_futex_key key;
    memset(&key, 0, sizeof(key));
    key.kind = GUEST_FUTEX_KEY_ANON;
    key.a = 4242;
    key.b = 7;
    key.object = object;
    key.offset = 64;
    return key;
}

/* A wait's result as an exit code: 0 woken, 1 EAGAIN, 2 ETIMEDOUT,
   3 EINTR, 4 anything else. */
static int code_of(int32_t rc)
{
    if (rc == 0) return 0;
    if (rc == -EAGAIN) return 1;
    if (rc == -ETIMEDOUT) return 2;
    if (rc == -EINTR) return 3;
    return 4;
}

/* alarm() is not inherited across fork: every helper sets its own. */
static pid_t fork_child(void)
{
    pid_t pid = fork();
    if (pid == 0) alarm(20);
    return pid;
}

/* A forked waiter on key `object`, word slot w, expecting the word's
   current value; exits with code_of(its result). */
static pid_t waiter(uint64_t object, int w, uint32_t bitset)
{
    pid_t pid = fork_child();
    if (pid == 0) {
        struct guest_futex_key key = key_of(object);
        _exit(code_of(guest_futex_table_wait(&key, &shared->word[w],
            shared->word[w], bitset, NULL)));
    }
    return pid;
}

static int reap(pid_t pid)
{
    int status;
    if (waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/* Reap pid if it has exited within ms: its code, or -1 if still running. */
static int reap_within(pid_t pid, long ms)
{
    int status;
    uint32_t start = now_ms();
    for (;;) {
        pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid)
            return WIFEXITED(status) ? WEXITSTATUS(status)
                : 128 + WTERMSIG(status);
        if (got < 0) return -2;
        if ((long)(uint32_t)(now_ms() - start) >= ms) return -1;
        napus(1000);
    }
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

static unsigned in_use(void)
{
    unsigned used = 0, dead = 0;
    if (guest_futex_table_audit(&used, &dead) != 0) return ~0u;
    return used;
}

/* Wait until n slots are in use, then a little longer: a slot counts from
   its claim, and the waiter publishes it microseconds later. */
static int wait_in_use(unsigned n)
{
    int i;
    for (i = 0; i < 4000; ++i) {
        if (in_use() == n) {
            napus(20000);
            return 1;
        }
        napus(500);
    }
    return 0;
}

static void case_basic(void)
{
    struct guest_futex_key key = key_of(1);
    pid_t w;
    shared->word[0] = 0;
    w = waiter(1, 0, ANY);
    CHECK(1, w > 0);
    CHECK(2, wait_in_use(1));
    shared->word[0] = 1;
    CHECK(3, guest_futex_table_wake(&key, 1, ANY, 0) == 1);
    CHECK(4, reap(w) == 0);
    CHECK(5, guest_futex_table_wake(&key, 1, ANY, 0) == 0);
    CHECK(6, in_use() == 0);
}

static void case_eagain(void)
{
    struct guest_futex_key key = key_of(1);
    uint32_t start;
    shared->word[0] = 5;
    start = now_ms();
    CHECK(1, guest_futex_table_wait(&key, &shared->word[0], 4, ANY, NULL)
        == -EAGAIN);
    CHECK(2, (uint32_t)(now_ms() - start) < 50);
    CHECK(3, in_use() == 0);
}

static void case_timeout(void)
{
    struct guest_futex_key key = key_of(1);
    struct timespec deadline;
    uint32_t start, elapsed;
    shared->word[0] = 0;
    start = now_ms();
    deadline_in(&deadline, 200);
    CHECK(1, guest_futex_table_wait(&key, &shared->word[0], 0, ANY,
        &deadline) == -ETIMEDOUT);
    elapsed = now_ms() - start;
    CHECK(2, elapsed >= 190 && elapsed <= 400);
    CHECK(3, in_use() == 0);
}

static void case_bitset(void)
{
    struct guest_futex_key key = key_of(1);
    pid_t one, two;
    shared->word[0] = 0;
    one = waiter(1, 0, 1);
    two = waiter(1, 0, 2);
    CHECK(1, one > 0 && two > 0);
    CHECK(2, wait_in_use(2));
    CHECK(3, guest_futex_table_wake(&key, INT_MAX, 2, 0) == 1);
    CHECK(4, reap(two) == 0);
    CHECK(5, reap_within(one, 100) == -1);       /* still waiting */
    CHECK(6, guest_futex_table_wake(&key, INT_MAX, 1, 0) == 1);
    CHECK(7, reap(one) == 0);
    CHECK(8, in_use() == 0);
}

static void case_count(void)
{
    struct guest_futex_key key = key_of(1);
    pid_t kids[5];
    int i, status, reaped = 0;
    shared->word[0] = 0;
    for (i = 0; i < 5; ++i) {
        kids[i] = waiter(1, 0, ANY);
        CHECK(1, kids[i] > 0);
    }
    CHECK(2, wait_in_use(5));
    CHECK(3, guest_futex_table_wake(&key, 2, ANY, 0) == 2);
    for (i = 0; i < 5; ++i) {
        status = reap_within(kids[i], 200);
        if (status == -1) continue;
        CHECK(4, status == 0);
        kids[i] = 0;
        ++reaped;
    }
    CHECK(5, reaped == 2);
    CHECK(6, guest_futex_table_wake(&key, INT_MAX, ANY, 0) == 3);
    for (i = 0; i < 5; ++i)
        if (kids[i] != 0) CHECK(7, reap(kids[i]) == 0);
    CHECK(8, in_use() == 0);
}

static void case_requeue(void)
{
    struct guest_futex_key k1 = key_of(1), k2 = key_of(2);
    pid_t kids[4];
    int i;
    shared->word[0] = 0;
    for (i = 0; i < 4; ++i) {
        kids[i] = waiter(1, 0, ANY);
        CHECK(1, kids[i] > 0);
    }
    CHECK(2, wait_in_use(4));
    CHECK(3, guest_futex_table_requeue(&k1, 1, 2, &k2, 0, NULL, 0) == 3);
    CHECK(4, guest_futex_table_wake(&k2, INT_MAX, ANY, 0) == 2);
    CHECK(5, guest_futex_table_wake(&k1, INT_MAX, ANY, 0) == 1);
    for (i = 0; i < 4; ++i) CHECK(6, reap(kids[i]) == 0);
    shared->word[0] = 3;
    CHECK(7, guest_futex_table_requeue(&k1, 1, 1, &k2, 1,
        &shared->word[0], 2) == -EAGAIN);
    CHECK(8, guest_futex_table_requeue(&k1, 1, 1, &k2, 1,
        &shared->word[0], 3) == 0);
    CHECK(9, in_use() == 0);
}

static void case_unrelated(void)
{
    struct guest_futex_key key = key_of(1);
    char *argv[] = { self_path, "--unrelated-peer", NULL };
    pid_t peer;
    int i, woken = 0;
    CHECK(1, posix_spawn(&peer, self_path, NULL, NULL, argv, environ) == 0);
    CHECK(2, wait_in_use(1));
    for (i = 0; i < 100 && woken == 0; ++i) {
        woken = guest_futex_table_wake(&key, 1, ANY, 0);
        if (woken == 0) napus(10000);
    }
    CHECK(3, woken == 1);
    CHECK(4, reap(peer) == 0);
    CHECK(5, in_use() == 0);
}

static int unrelated_peer(void)
{
    struct guest_futex_key key = key_of(1);
    volatile uint32_t word = 0;
    case_name = "unrelated-peer";
    alarm(20);
    guest_futex_table_set_identity(fake_identity);
    CHECK(1, guest_futex_table_open() == 0);
    CHECK(2, guest_futex_table_wait(&key, &word, 0, ANY, NULL) == 0);
    return 0;
}

static void case_dead_waiter(void)
{
    struct guest_futex_key key = key_of(1);
    unsigned used = 9, dead = 9;
    pid_t w, live;
    shared->word[0] = 0;
    guest_futex_table_set_limit(1);   /* the live waiter reuses the slot */
    w = waiter(1, 0, ANY);
    CHECK(1, w > 0);
    CHECK(2, wait_in_use(1));
    CHECK(3, kill(w, SIGKILL) == 0);
    CHECK(4, reap(w) == 128 + SIGKILL);
    CHECK(5, wait_gone(w));
    CHECK(6, guest_futex_table_audit(&used, &dead) == 0
        && used == 1 && dead == 1);
    CHECK(7, guest_futex_table_wake(&key, 1, ANY, 0) == 0);
    CHECK(8, guest_futex_table_audit(&used, &dead) == 0
        && used == 0 && dead == 0);
    live = waiter(1, 0, ANY);
    CHECK(9, live > 0);
    CHECK(10, wait_in_use(1));
    CHECK(11, guest_futex_table_wake(&key, 1, ANY, 0) == 1);
    CHECK(12, reap(live) == 0);
}

static void case_waker_dies(void)
{
    struct guest_futex_key key = key_of(1);
    pid_t w, waker;
    uint32_t start;
    shared->word[0] = 0;
    w = waiter(1, 0, ANY);
    CHECK(1, w > 0);
    CHECK(2, wait_in_use(1));
    start = now_ms();
    waker = fork_child();
    if (waker == 0) {
        setenv("GUEST_FUTEX_TEST_DIE_AFTER_MARK", "1", 1);
        guest_futex_table_wake(&key, 1, ANY, 0);
        _exit(99);                     /* the hook kills us first */
    }
    CHECK(3, waker > 0);
    CHECK(4, reap(waker) == 128 + SIGKILL);
    CHECK(5, reap_within(w, 1100 - (long)(uint32_t)(now_ms() - start))
        == 0);
    CHECK(6, (uint32_t)(now_ms() - start) <= 1100);
    CHECK(7, in_use() == 0);
}

static int diag_mentions(const char *detail)
{
    char buffer[2048];
    uint32_t cursor = 0;
    size_t n;
    while ((n = linux_diag_format(buffer, sizeof(buffer) - 1, "test",
            (int32_t)getpid(), &cursor)) != 0) {
        buffer[n] = '\0';
        if (strstr(buffer, detail) != NULL) return 1;
    }
    return 0;
}

static void case_full(void)
{
    struct guest_futex_key key = key_of(1);
    pid_t kids[4], fifth;
    uint32_t changed;
    int i;
    shared->word[0] = 0;
    guest_futex_table_set_limit(4);           /* inherited by the kids */
    for (i = 0; i < 4; ++i) {
        kids[i] = waiter(1, 0, ANY);
        CHECK(1, kids[i] > 0);
    }
    CHECK(2, wait_in_use(4));
    fifth = fork_child();
    if (fifth == 0) {
        int32_t rc;
        linux_diag_set_enabled(1);
        rc = guest_futex_table_wait(&key, &shared->word[0], 0, ANY, NULL);
        shared->returned_ms = now_ms();
        if (rc != 0) _exit(code_of(rc));
        _exit(diag_mentions("detail=futex_table_full") ? 0 : 5);
    }
    CHECK(3, fifth > 0);
    napus(100000);
    CHECK(4, reap_within(fifth, 0) == -1);         /* polling */
    CHECK(5, in_use() == 4);
    changed = now_ms();
    shared->word[0] = 1;
    CHECK(6, reap(fifth) == 0);
    CHECK(7, (uint32_t)(shared->returned_ms - changed) <= 50);
    guest_futex_table_wake(&key, INT_MAX, ANY, 0);
    for (i = 0; i < 4; ++i) CHECK(8, reap(kids[i]) == 0);
    CHECK(9, in_use() == 0);
}

/* prompt-wake: a waiter that has just started waiting and a waker that
   changes the word and wakes once, at varying offsets around the
   waiter's publish.  The waiter must return (woken, or EAGAIN if the
   change came first) well inside one slice: a lost wake would only be
   recovered by the slice-end word check, about 1 s later. */
static void case_prompt_wake(void)
{
    struct guest_futex_key key = key_of(1);
    uint32_t woke, worst = 0;
    pid_t w;
    int round;
    shared->word[0] = 0;
    w = fork_child();
    if (w == 0) {
        for (round = 1; round <= PROMPT_ROUNDS; ++round) {
            while (shared->go != round) {}
            if (code_of(guest_futex_table_wait(&key, &shared->word[0],
                    shared->expect, ANY, NULL)) > 1)
                _exit(4);
            shared->returned_us = now_us();
            shared->done = round;
        }
        _exit(0);
    }
    CHECK(1, w > 0);
    srand((unsigned)getpid());
    for (round = 1; round <= PROMPT_ROUNDS; ++round) {
        uint32_t spin = (uint32_t)(rand() % 400), t0 = now_us();
        shared->expect = shared->word[0];
        shared->go = round;
        while ((uint32_t)(now_us() - t0) < spin) {}
        __sync_add_and_fetch(&shared->word[0], 1u);
        woke = now_us();
        CHECK(2, guest_futex_table_wake(&key, 1, ANY, 0) >= 0);
        while (shared->done != round)
            CHECK(3, (uint32_t)(now_us() - woke) < 2000000u);
        woke = shared->returned_us - woke;
        if (woke > worst) worst = woke;
    }
    CHECK(4, reap(w) == 0);
    CHECK(5, worst < PROMPT_US);
    CHECK(6, in_use() == 0);
}

/* storm: waiters loop on two keys (words 0 and 1); wakers bump a word and
   wake one, or requeue one from key 1 to key 2. */
static pid_t storm_role(int role)
{
    pid_t pid = fork_child();
    if (pid != 0) return pid;
    srand((unsigned)getpid());
    if (role < STORM_WAITERS) {
        int w = role & 1;
        struct guest_futex_key key = key_of(1 + w);
        while (!shared->stop) {
            uint32_t began = now_ms();
            int32_t rc = guest_futex_table_wait(&key, &shared->word[w],
                shared->word[w], ANY, NULL);
            if (code_of(rc) > 1) _exit(code_of(rc));
            if (shared->stop) break;
            __sync_add_and_fetch(&shared->waits, 1u);
            if ((uint32_t)(now_ms() - began) > STORM_LONG_MS)
                __sync_add_and_fetch(&shared->long_waits, 1u);
        }
    } else {
        struct guest_futex_key k1 = key_of(1), k2 = key_of(2);
        unsigned n = 0;
        while (!shared->stop) {
            int w = rand() & 1;
            int32_t rc;
            __sync_add_and_fetch(&shared->word[w], 1u);
            if (++n % 3 == 0)
                rc = guest_futex_table_requeue(&k1, 1, 1, &k2, 0, NULL, 0);
            else
                rc = guest_futex_table_wake(w ? &k2 : &k1, 1, ANY, 0);
            if (rc < 0) _exit(5);
            napus(200);
        }
    }
    _exit(0);
}

static void case_storm(void)
{
    struct guest_futex_key k1 = key_of(1), k2 = key_of(2);
    pid_t kids[STORM_WAITERS + STORM_WAKERS], killed[MAX_KILLS];
    unsigned used = 9, dead = 9, kills = 0, k;
    int i, left, n = STORM_WAITERS + STORM_WAKERS;
    uint32_t start;
    srand((unsigned)getpid());
    for (i = 0; i < n; ++i) {
        kids[i] = storm_role(i);
        CHECK(1, kids[i] > 0);
    }
    start = now_ms();
    while ((uint32_t)(now_ms() - start) < STORM_MS) {
        int status;
        napus(20000);
        i = rand() % n;
        CHECK(2, kill(kids[i], SIGKILL) == 0);
        status = reap(kids[i]);
        CHECK(3, status == 128 + SIGKILL || status == 0);
        if (kills < MAX_KILLS) killed[kills] = kids[i];
        ++kills;
        kids[i] = storm_role(i);
        CHECK(4, kids[i] > 0);
    }
    shared->stop = 1;
    left = n;
    start = now_ms();
    while (left > 0 && (uint32_t)(now_ms() - start) < 5000) {
        __sync_add_and_fetch(&shared->word[0], 1u);
        __sync_add_and_fetch(&shared->word[1], 1u);
        guest_futex_table_wake(&k1, INT_MAX, ANY, 0);
        guest_futex_table_wake(&k2, INT_MAX, ANY, 0);
        for (i = 0; i < n; ++i) {
            int status;
            if (kids[i] == 0) continue;
            status = reap_within(kids[i], 0);
            if (status == -1) continue;
            CHECK(5, status == 0);             /* every survivor exits */
            kids[i] = 0;
            --left;
        }
        napus(10000);
    }
    CHECK(6, left == 0);
    /* kill(pid, 0) can still answer 0 for a reaped pid for a while. */
    for (k = 0; k < kills && k < MAX_KILLS; ++k)
        CHECK(11, wait_gone(killed[k]));
    /* Slots the killed left behind are reclaimed by whoever scans them. */
    CHECK(7, guest_futex_table_wake(&k1, INT_MAX, ANY, 0) == 0);
    CHECK(8, guest_futex_table_wake(&k2, INT_MAX, ANY, 0) == 0);
    CHECK(9, guest_futex_table_audit(&used, &dead) == 0);
    CHECK(10, used == 0 && dead == 0);
    printf("guest_futex_test.storm_kills=%u waits=%u long_waits=%u\n",
        kills, shared->waits, shared->long_waits);
    CHECK(12, shared->waits > 0);
    CHECK(13, shared->long_waits <= STORM_LONG_ALLOWED);
}

/* A thread of this process waiting on key `object`, word w. */
struct thread_wait {
    pthread_t thread;
    uint64_t object;
    int w;
    volatile int32_t rc;
    volatile int done;
};

static void *thread_wait_main(void *argument)
{
    struct thread_wait *t = argument;
    struct guest_futex_key key = key_of(t->object);
    t->rc = guest_futex_table_wait(&key, &shared->word[t->w],
        shared->word[t->w], ANY, NULL);
    t->done = 1;
    return NULL;
}

/* release-reclaimed (finding 1): exec frees a sleeping sibling's slot
   (release_process), the exec fails, another process claims the same
   slot; the sibling's release at its slice end must leave that slot to
   its new owner, whose wake must still find it. */
static void case_release_reclaimed(void)
{
    struct guest_futex_key k2 = key_of(2);
    struct thread_wait t;
    uint32_t start;
    pid_t other;
    shared->word[0] = 0;
    shared->word[1] = 0;
    guest_futex_table_set_limit(1);   /* everyone uses slot 0 */
    memset(&t, 0, sizeof(t));
    t.object = 1;
    t.w = 0;
    CHECK(1, pthread_create(&t.thread, NULL, thread_wait_main, &t) == 0);
    CHECK(2, wait_in_use(1));
    guest_futex_table_release_process(getpid());
    CHECK(3, in_use() == 0);
    other = waiter(2, 1, ANY);
    CHECK(4, other > 0);
    CHECK(5, wait_in_use(1));
    /* the sibling sees its word change at its slice end and releases */
    shared->word[0] = 1;
    start = now_ms();
    while (!t.done) {
        CHECK(6, (uint32_t)(now_ms() - start) < 3000);
        napus(5000);
    }
    CHECK(7, pthread_join(t.thread, NULL) == 0);
    CHECK(8, t.rc == 0);
    CHECK(9, in_use() == 1);           /* the other's slot is still there */
    shared->word[1] = 1;
    CHECK(10, guest_futex_table_wake(&k2, 1, ANY, 0) == 1);
    CHECK(11, reap_within(other, 300) == 0);
    CHECK(12, in_use() == 0);
}

/* exec-sweep (finding 4): a process leaves a HELD slot (a claim the exec
   interrupted) and a WAITING one (a thread that published after
   release_process), then execs; the new image must free both. */
static void case_exec_sweep(void)
{
    pid_t kid;
    shared->word[0] = 0;
    kid = fork_child();
    if (kid == 0) {
        char *argv[] = { self_path, "--exec-sweep", NULL };
        struct thread_wait t;
        memset(&t, 0, sizeof(t));
        t.object = 1;
        t.w = 0;
        if (guest_futex_table_test_claim() < 0) _exit(20);
        if (pthread_create(&t.thread, NULL, thread_wait_main, &t) != 0)
            _exit(21);
        if (!wait_in_use(2)) _exit(22);
        execv(self_path, argv);
        _exit(23);
    }
    CHECK(1, kid > 0);
    CHECK(2, reap(kid) == 0);
    CHECK(3, in_use() == 0);
}

static int exec_sweep_image(void)
{
    unsigned used = 9, dead = 9;
    case_name = "exec-sweep-image";
    alarm(20);
    guest_futex_table_set_identity(fake_identity);
    guest_futex_table_exec_sweep();
    CHECK(1, guest_futex_table_audit(&used, &dead) == 0);
    if (used != 0)
        fprintf(stderr, "guest-futex-test: exec-sweep used=%u dead=%u\n",
            used, dead);
    CHECK(2, used == 0 && dead == 0);
    return 0;
}

struct test_case {
    const char *name;
    void (*run)(void);
};

static const struct test_case cases[] = {
    { "basic", case_basic },
    { "eagain", case_eagain },
    { "timeout", case_timeout },
    { "bitset", case_bitset },
    { "count", case_count },
    { "requeue", case_requeue },
    { "unrelated", case_unrelated },
    { "dead-waiter", case_dead_waiter },
    { "waker-dies", case_waker_dies },
    { "full", case_full },
    { "prompt-wake", case_prompt_wake },
    { "storm", case_storm },
    { "release-reclaimed", case_release_reclaimed },
    { "exec-sweep", case_exec_sweep },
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
        CHECK(0, setenv("LINUXEMU_GUEST_FUTEX_TABLE", table, 1) == 0);
        guest_futex_table_set_identity(fake_identity);
        CHECK(0, guest_futex_table_open() == 0);
        test->run();
        printf("guest_futex_test.%s=ok\n", test->name);
        fflush(stdout);
        _exit(0);
    }
    status = reap(kid);
    shm_unlink(table);
    if (status != 0)
        printf("guest_futex_test.%s=fail status=%d\n", test->name, status);
    fflush(stdout);
    return status;
}

static int audit_table(void)
{
    unsigned used = 0, dead = 0;
    const char *name = getenv("LINUXEMU_GUEST_FUTEX_TABLE");
    if (name == NULL || name[0] != '/') {
        fprintf(stderr, "guest-futex-test: --audit needs "
            "LINUXEMU_GUEST_FUTEX_TABLE\n");
        return 2;
    }
    if (guest_futex_table_open() != 0 ||
        guest_futex_table_audit(&used, &dead) != 0) {
        fprintf(stderr, "guest-futex-test: can't read %s\n", name);
        return 2;
    }
    printf("guest_futex_audit used=%u dead=%u\n", used, dead);
    return used == 0 && dead == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    char default_prefix[64];
    const char *prefix = default_prefix;
    int i, first = 1, failed = 0, ran = 0;
    size_t c;

    if (realpath(argv[0], self_path) == NULL)
        snprintf(self_path, sizeof(self_path), "%s", argv[0]);
    if (argc == 2 && strcmp(argv[1], "--unrelated-peer") == 0)
        return unrelated_peer();
    if (argc == 2 && strcmp(argv[1], "--exec-sweep") == 0)
        return exec_sweep_image();
    if (argc == 2 && strcmp(argv[1], "--audit") == 0)
        return audit_table();
    snprintf(default_prefix, sizeof(default_prefix),
        "/linuxemu-futex-test-unit-%d", (int)getpid());
    if (argc >= 3 && strcmp(argv[1], "--prefix") == 0) {
        prefix = argv[2];
        first = 3;
    }
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANON, -1, 0);
    if (shared == MAP_FAILED) {
        perror("guest-futex-test: mmap");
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
        fprintf(stderr, "guest-futex-test: no such case\n");
        return 2;
    }
    printf("guest_futex_test_failures=%s\n", failed ? "yes" : "0");
    return failed;
}
