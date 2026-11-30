/*
 * Futexes in shared memory, across processes (guest fixture, musl;
 * Phase 6 part 2).  Raw syscall(SYS_futex, ...) without the private flag
 * unless a check says otherwise.
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; a check that hangs is ended by SIGALRM with exit code 100 + the
 * check number, because BerryCore timeout never fires on the device):
 *   10 a MAP_SHARED|MAP_ANONYMOUS word across fork: the child FUTEX_WAITs,
 *      the parent FUTEX_WAKEs 1 -> 1, the child's wait returns 0
 *   11 a process-shared pthread mutex and condition variable ping-pong
 *      1,000 rounds across fork, in under 10 s
 *   12 sem_init(pshared=1) producer/consumer across fork, 1,000 items in
 *      order
 *   13 two unrelated processes (this fixture re-execs itself) map one
 *      /tmp file MAP_SHARED at different addresses and file offsets (the
 *      parent maps it from offset 0, the other from offset 4096): one
 *      waits, the other wakes -> 1
 *   14 property-area shape: the reader maps a file PROT_READ MAP_SHARED
 *      and waits on a serial word; the writer maps it read-write,
 *      increments the serial and wakes INT_MAX; the reader sees the new
 *      serial within 100 ms of the wake
 *   15 FUTEX_WAIT_BITSET/WAKE_BITSET and FUTEX_CMP_REQUEUE across fork
 *      (bitset: waiters on bitsets 1 and 2, a wake of bitset 2 wakes one,
 *      the other is still waiting, a wake of bitset 1 wakes it; requeue:
 *      4 waiters, CMP_REQUEUE wake 1 requeue 2 -> 3, wake word 2 -> 2,
 *      wake word 1 -> 1; a stale compare value -> EAGAIN, a matching one
 *      with no waiters -> 0)
 *   16 a shared wait times out (ETIMEDOUT at 200 ms), and a handled
 *      SIGUSR1 from the parent interrupts a child's shared wait (EINTR)
 *   17 the child waits WITH the private flag on a shared word; the parent
 *      wakes without it -> 0 woken, and the child times out at 200 ms
 *   18 process A maps file F1 and waits on a word in it; process B maps F1
 *      at X, munmaps it, maps file F2 at X and wakes X -> 0 woken; A times
 *      out at 200 ms (keys follow the object, not the address)
 *   19 of two waiters on one shared word, the first is SIGKILLed while
 *      blocked: wake 1 -> 1 and it is the live waiter that wakes; a
 *      further wake 1 -> 0 (the dead waiter is never counted)
 *   20 regression guard: 8 threads x 10,000 lock/unlock of a private
 *      mutex, then pthread_join of each
 *
 * Usage: futex-shared             all checks, stopping at the first failure
 *        futex-shared check N     check N alone
 * (and the role the fixture re-execs itself with for check 13).
 *
 * Storm roles for scripts/run-futex-gate.sh (not checks):
 *        futex-shared storm FILE N
 *   maps FILE (4096 bytes, created if missing) MAP_SHARED; role N plays
 *   side N % 2 of pair N / 2 on word N / 2: while the word's parity is its
 *   side it increments the word, wakes INT_MAX and sleeps 1 ms (so the
 *   gate's killer keeps its pace on four CPUs), else it waits on the
 *   value with a 100 ms timeout.  It stops when FILE.stop exists and
 *   prints "futex_storm role=N rounds=R timeouts=T".  Exit 30: the map;
 *   31: a wait or wake error; 130: its 120 s watchdog.
 *        futex-shared storm-drain FILE PAIRS
 *   wakes INT_MAX on each pair's word (a scan that reclaims the slots of
 *   killed waiters) and prints "futex_storm_drain rounds=SUM woken=W".
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_PRIVATE_FLAG 128

/* How long a waiter is given to enter the kernel after it says so. */
#define SETTLE_MS 150

static volatile int current_check;
static const char *self_path;

static int fail(int check, const char *what)
{
    fprintf(stderr, "futex-shared: check %d failed: %s (errno %d %s)\n",
        check, what, errno, strerror(errno));
    return check;
}

static void timed_out(int signal_number)
{
    static const char text[] = "futex-shared: a check timed out\n";
    (void)signal_number;
    (void)write(2, text, sizeof(text) - 1);
    _exit(100 + current_check);
}

/* Starts the check's 20 s watchdog.  alarm() is not inherited across
   fork, so forked children call it again. */
static void arm(int check)
{
    current_check = check;
    alarm(20);
}

/* SYS_futex (240) takes the 32-bit timespec; musl's struct timespec has
   a 64-bit time_t. */
struct futex_timeout {
    int32_t tv_sec;
    int32_t tv_nsec;
};

static long futex(volatile uint32_t *word, int op, uint32_t value,
    const struct futex_timeout *timeout, volatile uint32_t *word2,
    uint32_t value3)
{
    return syscall(SYS_futex, word, op, value, timeout, word2, value3);
}

/* The wait's result as an exit code: 0 for 0, else the errno (< 100). */
static int code_of(long result)
{
    if (result == 0) return 0;
    if (result > 0) return 99;
    return errno > 0 && errno < 99 ? errno : 98;
}

static uint32_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)now.tv_sec * 1000u + (uint32_t)(now.tv_nsec / 1000000);
}

static void sleep_ms(long ms)
{
    struct timespec pause = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&pause, &pause) != 0 && errno == EINTR) { }
}

static struct futex_timeout relative(long ms)
{
    struct futex_timeout value = { ms / 1000, (ms % 1000) * 1000000L };
    return value;
}

/* A fresh shared anonymous region, zeroed. */
static void *shared_page(size_t length)
{
    void *page = mmap(0, length, PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    return page == MAP_FAILED ? 0 : page;
}

static pid_t fork_child(int check)
{
    pid_t pid = fork();
    if (pid == 0) arm(check);
    return pid;
}

/* The child's exit code, or 128 + the signal that ended it, or -1. */
static int reap(pid_t pid)
{
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

/* Its code if pid exits within ms, else -1 (still running). */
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
        sleep_ms(2);
    }
}

/* Waits until *count reaches n (each waiter adds one just before its
   futex call), then SETTLE_MS more for the last to block. */
static int settle(volatile uint32_t *count, uint32_t n)
{
    uint32_t start = now_ms();
    while (__sync_fetch_and_add(count, 0) < n) {
        if ((uint32_t)(now_ms() - start) > 10000) return 0;
        sleep_ms(1);
    }
    sleep_ms(SETTLE_MS);
    return 1;
}

static int temp_file(char *path, size_t size, const char *tag, size_t length)
{
    int fd;
    snprintf(path, size, "/tmp/futex-shared-%d-%s", (int)getpid(), tag);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)length) != 0) {
        close(fd);
        unlink(path);
        return -1;
    }
    return fd;
}

/* ---- 10 ---- */
static int check_fork_wake(void)
{
    volatile uint32_t *page = shared_page(4096);
    long woken;
    pid_t child;
    int code;
    if (page == 0) return fail(10, "mmap");
    child = fork_child(10);
    if (child < 0) return fail(10, "fork");
    if (child == 0) {
        struct futex_timeout timeout = relative(5000);
        __sync_fetch_and_add(&page[1], 1);
        _exit(code_of(futex(&page[0], FUTEX_WAIT, 0, &timeout, 0, 0)));
    }
    if (!settle(&page[1], 1)) return fail(10, "child never ready");
    page[0] = 1;
    woken = futex(&page[0], FUTEX_WAKE, 1, 0, 0, 0);
    code = reap(child);
    if (woken != 1) {
        fprintf(stderr, "futex-shared: wake returned %ld\n", woken);
        return fail(10, "wake 1 did not return 1");
    }
    if (code != 0) {
        fprintf(stderr, "futex-shared: child code %d\n", code);
        return fail(10, "child wait did not return 0");
    }
    munmap((void *)page, 4096);
    return 0;
}

/* ---- 11 ---- */
struct ping_pong {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int turn;
};

static int ping_pong_side(struct ping_pong *shared, int me, int rounds)
{
    int i;
    for (i = 0; i < rounds; ++i) {
        if (pthread_mutex_lock(&shared->mutex) != 0) return 1;
        while (shared->turn != me)
            if (pthread_cond_wait(&shared->cond, &shared->mutex) != 0)
                return 2;
        shared->turn = !me;
        pthread_cond_signal(&shared->cond);
        pthread_mutex_unlock(&shared->mutex);
    }
    return 0;
}

static int check_mutex_cond(void)
{
    struct ping_pong *shared = shared_page(4096);
    pthread_mutexattr_t mutex_attr;
    pthread_condattr_t cond_attr;
    uint32_t start;
    pid_t child;
    int code, mine;
    if (shared == 0) return fail(11, "mmap");
    pthread_mutexattr_init(&mutex_attr);
    pthread_mutexattr_setpshared(&mutex_attr, PTHREAD_PROCESS_SHARED);
    pthread_condattr_init(&cond_attr);
    pthread_condattr_setpshared(&cond_attr, PTHREAD_PROCESS_SHARED);
    if (pthread_mutex_init(&shared->mutex, &mutex_attr) != 0 ||
        pthread_cond_init(&shared->cond, &cond_attr) != 0)
        return fail(11, "init");
    shared->turn = 0;
    start = now_ms();
    child = fork_child(11);
    if (child < 0) return fail(11, "fork");
    if (child == 0) _exit(ping_pong_side(shared, 1, 1000));
    mine = ping_pong_side(shared, 0, 1000);
    code = reap(child);
    if (mine != 0 || code != 0) {
        fprintf(stderr, "futex-shared: parent %d child %d\n", mine, code);
        return fail(11, "ping-pong");
    }
    if ((uint32_t)(now_ms() - start) >= 10000)
        return fail(11, "1,000 rounds took 10 s or more");
    munmap(shared, 4096);
    return 0;
}

/* ---- 12 ---- */
#define RING 4
struct ring {
    sem_t items, spaces;
    int values[RING];
};

static int check_semaphores(void)
{
    struct ring *shared = shared_page(4096);
    pid_t child;
    int i, code, bad = 0;
    if (shared == 0) return fail(12, "mmap");
    if (sem_init(&shared->items, 1, 0) != 0 ||
        sem_init(&shared->spaces, 1, RING) != 0)
        return fail(12, "sem_init");
    child = fork_child(12);
    if (child < 0) return fail(12, "fork");
    if (child == 0) {
        for (i = 0; i < 1000; ++i) {
            while (sem_wait(&shared->spaces) != 0)
                if (errno != EINTR) _exit(1);
            shared->values[i % RING] = i;
            sem_post(&shared->items);
        }
        _exit(0);
    }
    for (i = 0; i < 1000; ++i) {
        while (sem_wait(&shared->items) != 0)
            if (errno != EINTR) return fail(12, "sem_wait");
        if (shared->values[i % RING] != i) bad++;
        sem_post(&shared->spaces);
    }
    code = reap(child);
    if (code != 0 || bad != 0) {
        fprintf(stderr, "futex-shared: child %d, %d out of order\n",
            code, bad);
        return fail(12, "producer/consumer");
    }
    munmap(shared, 4096);
    return 0;
}

/* ---- 13 ---- */
/* The re-executed role: map the file from offset 4096, say ready, wait on
   the word at file offset 4096 + 16. */
static int peer_13(const char *path, const char *parent_address)
{
    volatile uint32_t *page;
    struct futex_timeout timeout = relative(5000);
    int fd = open(path, O_RDWR);
    arm(13);
    if (fd < 0) return 90;
    page = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 4096);
    close(fd);
    if (page == MAP_FAILED) return 91;
    if ((uintptr_t)page + 16 == strtoul(parent_address, 0, 16)) return 92;
    __sync_fetch_and_add(&page[0], 1);
    return code_of(futex(&page[4], FUTEX_WAIT, 0, &timeout, 0, 0));
}

static int check_unrelated(void)
{
    char path[128], address[32];
    volatile uint32_t *map;
    long woken;
    pid_t child;
    int fd, code;
    fd = temp_file(path, sizeof(path), "13", 8192);
    if (fd < 0) return fail(13, "temp file");
    map = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        unlink(path);
        return fail(13, "mmap");
    }
    snprintf(address, sizeof(address), "%lx",
        (unsigned long)(uintptr_t)&map[1024 + 4]);
    child = fork();
    if (child < 0) {
        unlink(path);
        return fail(13, "fork");
    }
    if (child == 0) {
        execl("/proc/self/exe", self_path, "peer13", path, address,
            (char *)0);
        execl(self_path, self_path, "peer13", path, address, (char *)0);
        _exit(97);
    }
    if (!settle(&map[1024], 1)) {
        kill(child, SIGKILL);
        reap(child);
        unlink(path);
        return fail(13, "peer never ready");
    }
    woken = futex(&map[1024 + 4], FUTEX_WAKE, 1, 0, 0, 0);
    code = reap(child);
    unlink(path);
    munmap((void *)map, 8192);
    if (woken != 1 || code != 0) {
        fprintf(stderr, "futex-shared: woken %ld peer code %d\n", woken,
            code);
        return fail(13, "unrelated wake");
    }
    return 0;
}

/* ---- 14 ---- */
static int check_property_area(void)
{
    char path[128];
    /* [0] ready, [1] wake time (ms), [2] wake time set, [3] latency */
    volatile uint32_t *flags = shared_page(4096);
    volatile uint32_t *area;
    long woken;
    pid_t child;
    int fd, code;
    if (flags == 0) return fail(14, "mmap flags");
    fd = temp_file(path, sizeof(path), "14", 4096);
    if (fd < 0) return fail(14, "temp file");
    close(fd);
    child = fork_child(14);
    if (child < 0) {
        unlink(path);
        return fail(14, "fork");
    }
    if (child == 0) {
        struct futex_timeout timeout = relative(2000);
        volatile uint32_t *serial_area;
        uint32_t serial, woke;
        int reader = open(path, O_RDONLY);
        if (reader < 0) _exit(90);
        serial_area = mmap(0, 4096, PROT_READ, MAP_SHARED, reader, 0);
        close(reader);
        if (serial_area == MAP_FAILED) _exit(91);
        serial = serial_area[2];
        __sync_fetch_and_add(&flags[0], 1);
        while (serial_area[2] == serial) {
            long rc = futex(&serial_area[2], FUTEX_WAIT, serial, &timeout,
                0, 0);
            if (rc != 0 && errno != EAGAIN && errno != EINTR) break;
        }
        woke = now_ms();
        if (serial_area[2] == serial) _exit(92);
        if (flags[2] == 0) _exit(93);
        /* Signed: the clock can read a millisecond apart across CPUs. */
        flags[3] = woke - flags[1];
        _exit((int32_t)(woke - flags[1]) < 100 ? 0 : 94);
    }
    fd = open(path, O_RDWR);
    area = fd < 0 ? MAP_FAILED :
        mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fd >= 0) close(fd);
    if (area == MAP_FAILED || !settle(&flags[0], 1)) {
        kill(child, SIGKILL);
        reap(child);
        unlink(path);
        return fail(14, "writer setup");
    }
    flags[1] = now_ms();
    __sync_synchronize();
    flags[2] = 1;
    __sync_fetch_and_add(&area[2], 1);
    woken = futex(&area[2], FUTEX_WAKE, INT_MAX, 0, 0, 0);
    code = reap(child);
    unlink(path);
    munmap((void *)area, 4096);
    if (woken != 1 || code != 0) {
        fprintf(stderr, "futex-shared: woken %ld reader code %d after %d "
            "ms\n", woken, code, (int)flags[3]);
        return fail(14, "property serial wake");
    }
    munmap((void *)flags, 4096);
    return 0;
}

/* ---- 15 ---- */
/* A forked waiter on word w with bitset; *ready counts it. */
static pid_t bitset_waiter(volatile uint32_t *word, uint32_t bitset,
    volatile uint32_t *ready)
{
    pid_t pid = fork_child(15);
    if (pid == 0) {
        uint32_t value = *word;
        __sync_fetch_and_add(ready, 1);
        _exit(code_of(futex(word, FUTEX_WAIT_BITSET, value, 0, 0, bitset)));
    }
    return pid;
}

static int check_bitset_requeue(void)
{
    volatile uint32_t *page = shared_page(4096);  /* [0] w1 [1] w2 [2] ready */
    pid_t one, two, kids[4];
    long rc;
    int i;
    if (page == 0) return fail(15, "mmap");
    one = bitset_waiter(&page[0], 1, &page[2]);
    two = bitset_waiter(&page[0], 2, &page[2]);
    if (one < 0 || two < 0) return fail(15, "fork");
    if (!settle(&page[2], 2)) return fail(15, "waiters never ready");
    rc = futex(&page[0], FUTEX_WAKE_BITSET, INT_MAX, 0, 0, 2);
    if (rc != 1) {
        fprintf(stderr, "futex-shared: wake bitset 2 -> %ld\n", rc);
        return fail(15, "wake bitset 2");
    }
    if (reap(two) != 0) return fail(15, "bitset 2 waiter");
    if (reap_within(one, 100) != -1) return fail(15, "bitset 1 woke early");
    rc = futex(&page[0], FUTEX_WAKE_BITSET, INT_MAX, 0, 0, 1);
    if (rc != 1) {
        fprintf(stderr, "futex-shared: wake bitset 1 -> %ld\n", rc);
        return fail(15, "wake bitset 1");
    }
    if (reap(one) != 0) return fail(15, "bitset 1 waiter");

    page[0] = 0;
    page[2] = 0;
    for (i = 0; i < 4; ++i) {
        kids[i] = fork_child(15);
        if (kids[i] < 0) return fail(15, "fork");
        if (kids[i] == 0) {
            __sync_fetch_and_add(&page[2], 1);
            _exit(code_of(futex(&page[0], FUTEX_WAIT, 0, 0, 0, 0)));
        }
    }
    if (!settle(&page[2], 4)) return fail(15, "requeue waiters never ready");
    rc = futex(&page[0], FUTEX_CMP_REQUEUE, 1, (struct futex_timeout *)2,
        &page[1], 0);
    if (rc != 3) {
        fprintf(stderr, "futex-shared: cmp_requeue -> %ld\n", rc);
        return fail(15, "cmp_requeue 1+2");
    }
    rc = futex(&page[1], FUTEX_WAKE, INT_MAX, 0, 0, 0);
    if (rc != 2) {
        fprintf(stderr, "futex-shared: wake word 2 -> %ld\n", rc);
        return fail(15, "wake requeued");
    }
    rc = futex(&page[0], FUTEX_WAKE, INT_MAX, 0, 0, 0);
    if (rc != 1) {
        fprintf(stderr, "futex-shared: wake word 1 -> %ld\n", rc);
        return fail(15, "wake the rest");
    }
    for (i = 0; i < 4; ++i)
        if (reap(kids[i]) != 0) return fail(15, "requeue waiter");
    page[0] = 3;
    errno = 0;
    if (futex(&page[0], FUTEX_CMP_REQUEUE, 1, (struct futex_timeout *)1,
            &page[1], 2) != -1 || errno != EAGAIN)
        return fail(15, "stale compare not EAGAIN");
    if (futex(&page[0], FUTEX_CMP_REQUEUE, 1, (struct futex_timeout *)1,
            &page[1], 3) != 0)
        return fail(15, "matching compare with no waiters");
    munmap((void *)page, 4096);
    return 0;
}

/* ---- 16 ---- */
static void on_usr1(int signal_number)
{
    (void)signal_number;
}

static int check_timeout_eintr(void)
{
    volatile uint32_t *page = shared_page(4096);
    struct futex_timeout timeout = relative(200);
    struct sigaction action;
    uint32_t start, elapsed;
    pid_t child;
    long rc;
    int code;
    if (page == 0) return fail(16, "mmap");
    start = now_ms();
    errno = 0;
    rc = futex(&page[0], FUTEX_WAIT, 0, &timeout, 0, 0);
    elapsed = now_ms() - start;
    if (rc != -1 || errno != ETIMEDOUT) return fail(16, "not ETIMEDOUT");
    if (elapsed < 190 || elapsed > 600) {
        fprintf(stderr, "futex-shared: timed out after %u ms\n", elapsed);
        return fail(16, "timeout length");
    }
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_usr1;          /* no SA_RESTART */
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, 0) != 0) return fail(16, "sigaction");
    child = fork_child(16);
    if (child < 0) return fail(16, "fork");
    if (child == 0) {
        struct futex_timeout long_timeout = relative(5000);
        uint32_t began;
        __sync_fetch_and_add(&page[1], 1);
        began = now_ms();
        errno = 0;
        rc = futex(&page[0], FUTEX_WAIT, 0, &long_timeout, 0, 0);
        if (rc != -1 || errno != EINTR) _exit(rc == 0 ? 99 : code_of(rc));
        _exit((uint32_t)(now_ms() - began) < 3000 ? 0 : 95);
    }
    if (!settle(&page[1], 1)) return fail(16, "child never ready");
    kill(child, SIGUSR1);
    code = reap(child);
    signal(SIGUSR1, SIG_DFL);
    if (code != 0) {
        fprintf(stderr, "futex-shared: EINTR child code %d\n", code);
        return fail(16, "shared wait not interrupted with EINTR");
    }
    munmap((void *)page, 4096);
    return 0;
}

/* ---- 17 ---- */
static int check_private_flag(void)
{
    volatile uint32_t *page = shared_page(4096);
    long woken;
    pid_t child;
    int code;
    if (page == 0) return fail(17, "mmap");
    child = fork_child(17);
    if (child < 0) return fail(17, "fork");
    if (child == 0) {
        struct futex_timeout timeout = relative(200);
        uint32_t began;
        __sync_fetch_and_add(&page[1], 1);
        began = now_ms();
        errno = 0;
        if (futex(&page[0], FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, &timeout,
                0, 0) != -1 || errno != ETIMEDOUT) _exit(90);
        _exit((uint32_t)(now_ms() - began) >= 190 ? 0 : 91);
    }
    /* Inside the child's 200 ms: settle less than that. */
    {
        uint32_t start = now_ms();
        while (__sync_fetch_and_add(&page[1], 0) < 1 &&
            (uint32_t)(now_ms() - start) < 10000) sleep_ms(1);
        sleep_ms(50);
    }
    woken = futex(&page[0], FUTEX_WAKE, 1, 0, 0, 0);
    code = reap(child);
    if (woken != 0 || code != 0) {
        fprintf(stderr, "futex-shared: woken %ld child code %d\n", woken,
            code);
        return fail(17, "private waiter met a shared wake");
    }
    munmap((void *)page, 4096);
    return 0;
}

/* ---- 18 ---- */
static int check_object_keys(void)
{
    char path1[128], path2[128];
    volatile uint32_t *flags = shared_page(4096);
    void *x, *again;
    long woken;
    pid_t child;
    int fd1, fd2, code;
    if (flags == 0) return fail(18, "mmap flags");
    fd1 = temp_file(path1, sizeof(path1), "18a", 4096);
    fd2 = temp_file(path2, sizeof(path2), "18b", 4096);
    if (fd1 < 0 || fd2 < 0) return fail(18, "temp files");
    child = fork_child(18);
    if (child < 0) return fail(18, "fork");
    if (child == 0) {
        struct futex_timeout timeout = relative(200);
        volatile uint32_t *mine;
        uint32_t began;
        int fd = open(path1, O_RDWR);
        if (fd < 0) _exit(90);
        mine = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (mine == MAP_FAILED) _exit(91);
        __sync_fetch_and_add(&flags[0], 1);
        began = now_ms();
        errno = 0;
        if (futex(&mine[0], FUTEX_WAIT, 0, &timeout, 0, 0) != -1 ||
            errno != ETIMEDOUT) _exit(92);
        _exit((uint32_t)(now_ms() - began) >= 190 ? 0 : 93);
    }
    {
        uint32_t start = now_ms();
        while (__sync_fetch_and_add(&flags[0], 0) < 1 &&
            (uint32_t)(now_ms() - start) < 10000) sleep_ms(1);
        sleep_ms(50);
    }
    x = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd1, 0);
    if (x == MAP_FAILED) return fail(18, "map F1");
    munmap(x, 4096);
    again = mmap(x, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, 0);
    if (again != x) {
        /* The hint was not honoured: replace F1 at X in one step instead
           (MAP_FIXED unmaps what was there, as munmap did). */
        if (again != MAP_FAILED) munmap(again, 4096);
        x = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd1, 0);
        if (x == MAP_FAILED) return fail(18, "map F1 again");
        again = mmap(x, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
            fd2, 0);
        if (again != x) return fail(18, "map F2 at X");
    }
    woken = futex((volatile uint32_t *)x, FUTEX_WAKE, 1, 0, 0, 0);
    code = reap(child);
    close(fd1);
    close(fd2);
    unlink(path1);
    unlink(path2);
    munmap(x, 4096);
    munmap((void *)flags, 4096);
    if (woken != 0 || code != 0) {
        fprintf(stderr, "futex-shared: woken %ld child code %d\n", woken,
            code);
        return fail(18, "a wake reached the old object");
    }
    return 0;
}

/* ---- 19 ---- */
static int check_dead_waiter(void)
{
    volatile uint32_t *page = shared_page(4096);  /* [0] word [1] ready */
    pid_t doomed, live;
    long woken;
    int code, i;
    if (page == 0) return fail(19, "mmap");
    doomed = fork_child(19);
    if (doomed < 0) return fail(19, "fork");
    if (doomed == 0) {
        __sync_fetch_and_add(&page[1], 1);
        futex(&page[0], FUTEX_WAIT, 0, 0, 0, 0);
        _exit(90);
    }
    if (!settle(&page[1], 1)) return fail(19, "doomed never ready");
    live = fork_child(19);
    if (live < 0) return fail(19, "fork");
    if (live == 0) {
        struct futex_timeout timeout = relative(5000);
        __sync_fetch_and_add(&page[1], 1);
        _exit(code_of(futex(&page[0], FUTEX_WAIT, 0, &timeout, 0, 0)));
    }
    if (!settle(&page[1], 2)) return fail(19, "live never ready");
    kill(doomed, SIGKILL);
    if (reap(doomed) != 128 + SIGKILL) return fail(19, "doomed not killed");
    /* Its host process can outlive the reap by a moment. */
    for (i = 0; i < 200 && (kill(doomed, 0) == 0 || errno != ESRCH); ++i)
        sleep_ms(5);
    sleep_ms(300);
    woken = futex(&page[0], FUTEX_WAKE, 1, 0, 0, 0);
    code = reap_within(live, 1000);
    if (woken != 1 || code != 0) {
        fprintf(stderr, "futex-shared: woken %ld live code %d\n", woken,
            code);
        if (code == -1) {
            kill(live, SIGKILL);
            reap(live);
        }
        return fail(19, "the dead waiter took the wake");
    }
    woken = futex(&page[0], FUTEX_WAKE, 1, 0, 0, 0);
    if (woken != 0) {
        fprintf(stderr, "futex-shared: second wake %ld\n", woken);
        return fail(19, "a dead waiter was counted");
    }
    munmap((void *)page, 4096);
    return 0;
}

/* ---- 20 ---- */
static pthread_mutex_t private_mutex = PTHREAD_MUTEX_INITIALIZER;
static long private_counter;

static void *locker(void *argument)
{
    int i;
    (void)argument;
    for (i = 0; i < 10000; ++i) {
        pthread_mutex_lock(&private_mutex);
        private_counter++;
        pthread_mutex_unlock(&private_mutex);
    }
    return 0;
}

static int check_private_threads(void)
{
    pthread_t threads[8];
    int i;
    for (i = 0; i < 8; ++i)
        if (pthread_create(&threads[i], 0, locker, 0) != 0)
            return fail(20, "pthread_create");
    for (i = 0; i < 8; ++i)
        if (pthread_join(threads[i], 0) != 0)
            return fail(20, "pthread_join");
    if (private_counter != 80000) {
        fprintf(stderr, "futex-shared: counter %ld\n", private_counter);
        return fail(20, "lost updates");
    }
    return 0;
}

static int (*const checks[])(void) = {
    check_fork_wake, check_mutex_cond, check_semaphores, check_unrelated,
    check_property_area, check_bitset_requeue, check_timeout_eintr,
    check_private_flag, check_object_keys, check_dead_waiter,
    check_private_threads,
};
#define FIRST_CHECK 10
#define CHECK_COUNT ((int)(sizeof(checks) / sizeof(checks[0])))

/* The storm roles (see the top). */
static volatile uint32_t *storm_map(const char *path)
{
    void *page;
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return NULL;
    if (ftruncate(fd, 4096) != 0) { close(fd); return NULL; }
    page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return page == MAP_FAILED ? NULL : page;
}

static int storm_role(const char *path, int role)
{
    char stop[PATH_MAX];
    volatile uint32_t *word = storm_map(path);
    uint32_t side = (uint32_t)role & 1u, rounds = 0, timeouts = 0, n = 0;
    current_check = 30;
    alarm(120);
    if (word == NULL || role < 0 || role >= 64) {
        fprintf(stderr, "futex-shared: storm role %d: map (errno %d %s)\n",
            role, errno, strerror(errno));
        return 30;
    }
    word += role / 2;
    snprintf(stop, sizeof(stop), "%s.stop", path);
    for (;;) {
        uint32_t value = *word;
        if ((value & 1u) == side) {
            if (__sync_bool_compare_and_swap(word, value, value + 1u)) {
                ++rounds;
                if (futex(word, FUTEX_WAKE, INT_MAX, NULL, NULL, 0) < 0)
                    return fail(31, "storm wake");
                sleep_ms(1);    /* leave the killer some CPU */
            }
        } else {
            struct futex_timeout timeout = relative(100);
            if (futex(word, FUTEX_WAIT, value, &timeout, NULL, 0) != 0) {
                if (errno == ETIMEDOUT) ++timeouts;
                else if (errno != EAGAIN && errno != EINTR)
                    return fail(31, "storm wait");
            }
        }
        if ((++n & 63u) == 0 && access(stop, F_OK) == 0) break;
    }
    printf("futex_storm role=%d rounds=%u timeouts=%u\n", role, rounds,
        timeouts);
    return 0;
}

static int storm_drain(const char *path, int pairs)
{
    volatile uint32_t *word = storm_map(path);
    unsigned long sum = 0;
    long woken = 0, w;
    int i;
    if (word == NULL || pairs < 1 || pairs > 32) return fail(32, "drain map");
    for (i = 0; i < pairs; ++i) {
        sum += word[i];
        w = futex(&word[i], FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
        if (w < 0) return fail(32, "drain wake");
        woken += w;
    }
    printf("futex_storm_drain rounds=%lu woken=%ld\n", sum, woken);
    return 0;
}

int main(int argc, char **argv)
{
    int first = FIRST_CHECK, last = FIRST_CHECK + CHECK_COUNT - 1, n;
    self_path = argv[0];
    signal(SIGALRM, timed_out);
    if (argc == 4 && strcmp(argv[1], "peer13") == 0)
        return peer_13(argv[2], argv[3]);
    if (argc == 4 && strcmp(argv[1], "storm") == 0)
        return storm_role(argv[2], atoi(argv[3]));
    if (argc == 4 && strcmp(argv[1], "storm-drain") == 0)
        return storm_drain(argv[2], atoi(argv[3]));
    if (argc == 3 && strcmp(argv[1], "check") == 0) {
        first = last = atoi(argv[2]);
        if (first < FIRST_CHECK || first >= FIRST_CHECK + CHECK_COUNT) {
            fprintf(stderr, "futex-shared: no check %s\n", argv[2]);
            return 2;
        }
    }
    for (n = first; n <= last; ++n) {
        int code;
        arm(n);
        code = checks[n - FIRST_CHECK]();
        alarm(0);
        if (code != 0) return code;
    }
    printf("futex-shared: all checks passed\n");
    return 0;
}
