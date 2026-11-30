/*
 * Robust futex lists (guest fixture, musl; Phase 6 part 2, task 3).
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; a check that hangs is ended by SIGALRM with exit code 100 + the
 * check number, because BerryCore timeout never fires on the device):
 *   10 a thread locks a private robust mutex and pthread_exits while the
 *      main thread waits in pthread_mutex_lock -> EOWNERDEAD within 1 s;
 *      pthread_mutex_consistent, then unlock and lock again work
 *   11 a process-shared robust mutex in MAP_SHARED|MAP_ANONYMOUS memory:
 *      a child locks it and _exit(0)s -> the parent's lock EOWNERDEAD
 *   12 the child locks it and calls abort() -> EOWNERDEAD
 *   13 the child locks it and writes through NULL (no handler) ->
 *      EOWNERDEAD
 *   14 a sibling thread in the child holds it; the child's main thread
 *      execve()s /bin/true -> the parent (waiting) gets EOWNERDEAD
 *   15 documented behaviour: the child locks it and is SIGKILLed -> the
 *      parent's pthread_mutex_timedlock (1 s) gives ETIMEDOUT; the same
 *      for an outside SIGTERM with no handler (the core never runs)
 *   16 set_robust_list with length 8 -> EINVAL; get_robust_list(0)
 *      returns the head musl set (an empty list: it points to itself),
 *      length 12; a thread's own head, by 0 and by its tid; a tid in
 *      another process -> EPERM; an unknown tid -> ESRCH; a fork child
 *      starts with no head (get_robust_list(0): NULL, length 12, as
 *      Linux clears it at fork) and musl registers again at its first
 *      process-shared robust lock
 *   17 a thread with a hand-built list (a word owned by the live main
 *      thread, a word it owns with FUTEX_WAITERS, and a list_op_pending
 *      word it owns) ends with SYS_exit: the main thread's word is
 *      unchanged, the other two read OWNER_DIED (WAITERS kept)
 *
 * Usage: futex-robust            all checks, stopping at the first failure
 *        futex-robust check N    check N alone
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FUTEX_WAITERS 0x80000000u
#define FUTEX_OWNER_DIED 0x40000000u

static volatile int current_check;

static int fail(int check, const char *what)
{
    fprintf(stderr, "futex-robust: check %d failed: %s (errno %d %s)\n",
        check, what, errno, strerror(errno));
    return check;
}

/* For pthread_* results, which are the error rather than -1/errno. */
static int fail_with(int check, const char *what, int error)
{
    errno = error;
    return fail(check, what);
}

static void timed_out(int signal_number)
{
    static const char text[] = "futex-robust: a check timed out\n";
    (void)signal_number;
    (void)write(2, text, sizeof(text) - 1);
    _exit(100 + current_check);
}

/* The check's 20 s watchdog.  alarm() is not inherited across fork. */
static void arm(int check)
{
    current_check = check;
    alarm(20);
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

struct shared {
    pthread_mutex_t mutex;
    volatile int ready;
};

static struct shared *shared_region(void)
{
    void *memory = mmap(0, 4096, PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) return 0;
    memset(memory, 0, 4096);
    return memory;
}

/* A robust mutex (pshared as asked).  require: setrobust must succeed
   (it fails with ENOSYS on a core without get_robust_list); otherwise
   its result is ignored and the mutex may be a plain one. */
static int robust_init(pthread_mutex_t *mutex, int pshared, int require)
{
    pthread_mutexattr_t attributes;
    int error;
    pthread_mutexattr_init(&attributes);
    if (pshared)
        pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
    error = pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    if (error != 0 && require) {
        pthread_mutexattr_destroy(&attributes);
        return error;
    }
    error = pthread_mutex_init(mutex, &attributes);
    pthread_mutexattr_destroy(&attributes);
    return error;
}

static int wait_ready(volatile int *ready)
{
    uint32_t start = now_ms();
    while (!*ready) {
        if (now_ms() - start > 5000) return -1;
        sleep_ms(5);
    }
    return 0;
}

/* The next locker's view after an owner died: EOWNERDEAD within
   limit_ms of starting to wait, then consistent/unlock/lock/unlock. */
static int expect_owner_dead(int check, pthread_mutex_t *mutex,
    uint32_t limit_ms)
{
    uint32_t start = now_ms(), elapsed;
    int error = pthread_mutex_lock(mutex);
    elapsed = now_ms() - start;
    if (error != EOWNERDEAD)
        return fail_with(check, "lock is not EOWNERDEAD", error);
    if (elapsed > limit_ms) {
        fprintf(stderr, "futex-robust: EOWNERDEAD after %u ms\n",
            (unsigned)elapsed);
        return fail_with(check, "EOWNERDEAD too late", ETIMEDOUT);
    }
    if ((error = pthread_mutex_consistent(mutex)) != 0)
        return fail_with(check, "pthread_mutex_consistent", error);
    if ((error = pthread_mutex_unlock(mutex)) != 0)
        return fail_with(check, "unlock after consistent", error);
    if ((error = pthread_mutex_lock(mutex)) != 0)
        return fail_with(check, "lock after consistent", error);
    if ((error = pthread_mutex_unlock(mutex)) != 0)
        return fail_with(check, "final unlock", error);
    return 0;
}

/* ---- 10 ---- */

static pthread_mutex_t private_mutex;
static volatile int private_ready;

static void *exit_holding(void *argument)
{
    (void)argument;
    if (pthread_mutex_lock(&private_mutex) != 0) return 0;
    private_ready = 1;
    sleep_ms(200);
    pthread_exit(0);
    return 0;
}

static int check_thread_exit(void)
{
    pthread_t thread;
    int error = robust_init(&private_mutex, 0, 1), code;
    if (error != 0) return fail_with(10, "robust mutex init", error);
    private_ready = 0;
    if ((error = pthread_create(&thread, 0, exit_holding, 0)) != 0)
        return fail_with(10, "pthread_create", error);
    if (wait_ready(&private_ready) != 0) return fail(10, "thread not ready");
    code = expect_owner_dead(10, &private_mutex, 1000);
    pthread_join(thread, 0);
    return code;
}

/* ---- 11, 12, 13 ---- */

enum death { DIE_EXIT, DIE_ABORT, DIE_FAULT };

static int child_dies(int check, enum death how)
{
    struct shared *region = shared_region();
    pid_t child;
    int error, code, status;
    if (region == 0) return fail(check, "mmap");
    if ((error = robust_init(&region->mutex, 1, 1)) != 0)
        return fail_with(check, "robust mutex init", error);
    child = fork();
    if (child < 0) return fail(check, "fork");
    if (child == 0) {
        alarm(20);
        if (pthread_mutex_lock(&region->mutex) != 0) _exit(90);
        region->ready = 1;
        sleep_ms(200);
        if (how == DIE_EXIT) _exit(0);
        if (how == DIE_ABORT) abort();
        *(volatile int *)0 = 1;
        _exit(91);
    }
    if (wait_ready(&region->ready) != 0) {
        kill(child, SIGKILL);
        waitpid(child, 0, 0);
        return fail(check, "child not ready");
    }
    /* A dying process's walk may skip the wake from signal context
       (the waiter's 1 s slice recovers it): 2.5 s there. */
    code = expect_owner_dead(check, &region->mutex,
        how == DIE_EXIT ? 1000 : 2500);
    if (waitpid(child, &status, 0) != child && code == 0)
        code = fail(check, "waitpid");
    if (code == 0 && how == DIE_EXIT &&
        (!WIFEXITED(status) || WEXITSTATUS(status) != 0))
        code = fail_with(check, "child status", status);
    if (code == 0 && how == DIE_ABORT &&
        (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT))
        code = fail_with(check, "child status (not SIGABRT)", status);
    if (code == 0 && how == DIE_FAULT &&
        WIFEXITED(status) && WEXITSTATUS(status) <= 91)
        code = fail_with(check, "child status (no fault)", status);
    munmap(region, 4096);
    return code;
}

static int check_process_exit(void) { return child_dies(11, DIE_EXIT); }
static int check_process_abort(void) { return child_dies(12, DIE_ABORT); }
static int check_process_fault(void) { return child_dies(13, DIE_FAULT); }

/* ---- 14 ---- */

static struct shared *exec_region;

static void *hold_forever(void *argument)
{
    (void)argument;
    if (pthread_mutex_lock(&exec_region->mutex) != 0) _exit(92);
    exec_region->ready = 1;
    for (;;) pause();
    return 0;
}

static int check_exec(void)
{
    pid_t child;
    int error, code, status;
    exec_region = shared_region();
    if (exec_region == 0) return fail(14, "mmap");
    if ((error = robust_init(&exec_region->mutex, 1, 1)) != 0)
        return fail_with(14, "robust mutex init", error);
    child = fork();
    if (child < 0) return fail(14, "fork");
    if (child == 0) {
        pthread_t thread;
        char *const arguments[] = { "true", 0 };
        alarm(20);
        if (pthread_create(&thread, 0, hold_forever, 0) != 0) _exit(93);
        while (!exec_region->ready) sleep_ms(5);
        sleep_ms(200);
        execve("/bin/true", arguments, environ);
        _exit(94);
    }
    if (wait_ready(&exec_region->ready) != 0) {
        kill(child, SIGKILL);
        waitpid(child, 0, 0);
        return fail(14, "child not ready");
    }
    code = expect_owner_dead(14, &exec_region->mutex, 2500);
    if (waitpid(child, &status, 0) != child && code == 0)
        code = fail(14, "waitpid");
    if (code == 0 && (!WIFEXITED(status) || WEXITSTATUS(status) != 0))
        code = fail_with(14, "child status (exec of /bin/true)", status);
    munmap(exec_region, 4096);
    return code;
}

/* ---- 15 ---- */

static int killed_stays_held(int signal_number)
{
    struct shared *region = shared_region();
    struct timespec deadline;
    pid_t child;
    int error, status, code = 0;
    uint32_t start, elapsed;
    if (region == 0) return fail(15, "mmap");
    /* Robust if the core allows it: the lock stays held either way. */
    if ((error = robust_init(&region->mutex, 1, 0)) != 0)
        return fail_with(15, "mutex init", error);
    child = fork();
    if (child < 0) return fail(15, "fork");
    if (child == 0) {
        alarm(20);
        if (pthread_mutex_lock(&region->mutex) != 0) _exit(90);
        region->ready = 1;
        for (;;) pause();
    }
    if (wait_ready(&region->ready) != 0) {
        kill(child, SIGKILL);
        waitpid(child, 0, 0);
        return fail(15, "child not ready");
    }
    kill(child, signal_number);
    if (waitpid(child, &status, 0) != child) return fail(15, "waitpid");
    if (!WIFSIGNALED(status) || WTERMSIG(status) != signal_number)
        return fail_with(15, "child status (not the signal)", status);
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 1;
    start = now_ms();
    error = pthread_mutex_timedlock(&region->mutex, &deadline);
    elapsed = now_ms() - start;
    if (error != ETIMEDOUT)
        code = fail_with(15, signal_number == SIGKILL ?
            "after SIGKILL: not ETIMEDOUT" : "after SIGTERM: not ETIMEDOUT",
            error);
    else if (elapsed < 900 || elapsed > 3000)
        code = fail_with(15, "timedlock length", ETIMEDOUT);
    munmap(region, 4096);
    return code;
}

static int check_killed(void)
{
    int code = killed_stays_held(SIGKILL);
    return code != 0 ? code : killed_stays_held(SIGTERM);
}

/* ---- 16 ---- */

struct robust_head {
    void *next;
    long futex_offset;
    void *pending;
};

static struct robust_head thread_head;
static volatile int thread_tid;
static volatile int thread_result;
static volatile int thread_release;

static void *own_head(void *argument)
{
    void *head = 0;
    size_t length = 0;
    (void)argument;
    thread_head.next = &thread_head;
    thread_head.futex_offset = 0;
    thread_head.pending = 0;
    if (syscall(SYS_set_robust_list, &thread_head, sizeof(thread_head)) != 0)
        thread_result = 1;
    else if (syscall(SYS_get_robust_list, 0, &head, &length) != 0)
        thread_result = 2;
    else if (head != &thread_head || length != 12)
        thread_result = 3;
    thread_tid = (int)syscall(SYS_gettid);
    while (!thread_release) sleep_ms(5);
    return 0;
}

static int check_syscalls(void)
{
    struct robust_head scratch;
    pthread_mutex_t mutex;
    pthread_t thread;
    void *head = 0;
    size_t length = 0;
    pid_t child;
    int error, status;

    if (syscall(SYS_set_robust_list, &scratch, (size_t)8) != -1 ||
        errno != EINVAL)
        return fail(16, "set_robust_list length 8 is not EINVAL");
    /* musl registers its head with the kernel at the first lock of a
       process-shared robust mutex (private ones it handles itself). */
    if ((error = robust_init(&mutex, 1, 1)) != 0)
        return fail_with(16, "robust mutex init", error);
    if ((error = pthread_mutex_lock(&mutex)) != 0)
        return fail_with(16, "lock", error);
    pthread_mutex_unlock(&mutex);
    if (syscall(SYS_get_robust_list, 0, &head, &length) != 0)
        return fail(16, "get_robust_list(0)");
    if (head == 0 || length != 12 || *(void **)head != head) {
        fprintf(stderr, "futex-robust: head %p length %u first %p\n",
            head, (unsigned)length, head == 0 ? 0 : *(void **)head);
        return fail_with(16, "get_robust_list(0): not musl's empty head",
            EINVAL);
    }
    thread_result = 0;
    thread_tid = 0;
    thread_release = 0;
    if ((error = pthread_create(&thread, 0, own_head, 0)) != 0)
        return fail_with(16, "pthread_create", error);
    while (thread_tid == 0) sleep_ms(5);
    error = 0;
    if (thread_result != 0) error = 100 + thread_result;
    else if (syscall(SYS_get_robust_list, thread_tid, &head, &length) != 0)
        error = 110;
    else if (head != &thread_head || length != 12) error = 111;
    thread_release = 1;
    pthread_join(thread, 0);
    if (error != 0) {
        fprintf(stderr, "futex-robust: thread head step %d\n", error);
        return fail(16, "a thread's own head");
    }
    child = fork();
    if (child < 0) return fail(16, "fork");
    if (child == 0) {
        alarm(20);
        for (;;) pause();
    }
    sleep_ms(50);
    error = syscall(SYS_get_robust_list, child, &head, &length) == -1 ?
        errno : 0;
    kill(child, SIGKILL);
    waitpid(child, &status, 0);
    if (error != EPERM)
        return fail_with(16, "another process's tid is not EPERM", error);
    /* A fork child has no robust list until it registers one. */
    child = fork();
    if (child < 0) return fail(16, "fork");
    if (child == 0) {
        void *child_head = &child_head;
        size_t child_length = 0;
        alarm(20);
        if (syscall(SYS_get_robust_list, 0, &child_head, &child_length) != 0)
            _exit(1);
        if (child_head != 0 || child_length != 12) _exit(2);
        if (pthread_mutex_lock(&mutex) != 0) _exit(3);
        pthread_mutex_unlock(&mutex);
        if (syscall(SYS_get_robust_list, 0, &child_head, &child_length) != 0)
            _exit(4);
        if (child_head == 0 || *(void **)child_head != child_head) _exit(5);
        _exit(0);
    }
    if (waitpid(child, &status, 0) != child) return fail(16, "waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "futex-robust: fork child head step %d\n",
            WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
        return fail_with(16, "a fork child's head (not NULL, or no "
            "re-registration)", EINVAL);
    }
    child = fork();
    if (child < 0) return fail(16, "fork");
    if (child == 0) _exit(0);
    waitpid(child, &status, 0);
    if (syscall(SYS_get_robust_list, child, &head, &length) != -1 ||
        errno != ESRCH)
        return fail(16, "an unknown tid is not ESRCH");
    return 0;
}

/* ---- 17 ---- */

struct entry {
    void *next;
    volatile uint32_t word;
};

static struct robust_head built_head;
static struct entry other_entry, own_entry, pending_entry;
static volatile int main_tid;

static void *exit_with_list(void *argument)
{
    uint32_t tid = (uint32_t)syscall(SYS_gettid);
    (void)argument;
    other_entry.word = (uint32_t)main_tid;
    own_entry.word = tid | FUTEX_WAITERS;
    pending_entry.word = tid;
    built_head.next = &other_entry;
    other_entry.next = &own_entry;
    own_entry.next = &built_head;
    built_head.futex_offset = offsetof(struct entry, word);
    built_head.pending = &pending_entry;
    if (syscall(SYS_set_robust_list, &built_head, sizeof(built_head)) != 0)
        return (void *)1;
    syscall(SYS_exit, 0);
    return 0;
}

static int check_unrelated(void)
{
    pthread_t thread;
    uint32_t start;
    int error;
    main_tid = (int)syscall(SYS_gettid);
    if ((error = pthread_create(&thread, 0, exit_with_list, 0)) != 0)
        return fail_with(17, "pthread_create", error);
    start = now_ms();
    while ((own_entry.word & FUTEX_OWNER_DIED) == 0 &&
            now_ms() - start < 3000)
        sleep_ms(5);
    /* No pthread_join: a raw SYS_exit skips musl's pthread_exit, so
       musl never marks the thread exited.  This is the last check. */
    pthread_detach(thread);
    sleep_ms(50);
    if (other_entry.word != (uint32_t)main_tid) {
        fprintf(stderr, "futex-robust: other word %#x\n",
            (unsigned)other_entry.word);
        return fail_with(17, "a live thread's word changed", EINVAL);
    }
    if (own_entry.word != (FUTEX_WAITERS | FUTEX_OWNER_DIED) ||
        pending_entry.word != FUTEX_OWNER_DIED) {
        fprintf(stderr, "futex-robust: own %#x pending %#x\n",
            (unsigned)own_entry.word, (unsigned)pending_entry.word);
        return fail_with(17, "the exiting thread's words not marked",
            EINVAL);
    }
    return 0;
}

static int (*const checks[])(void) = {
    check_thread_exit, check_process_exit, check_process_abort,
    check_process_fault, check_exec, check_killed, check_syscalls,
    check_unrelated,
};
#define FIRST_CHECK 10
#define CHECK_COUNT ((int)(sizeof(checks) / sizeof(checks[0])))

int main(int argc, char **argv)
{
    int first = FIRST_CHECK, last = FIRST_CHECK + CHECK_COUNT - 1, n;
    signal(SIGALRM, timed_out);
    if (argc == 3 && strcmp(argv[1], "check") == 0) {
        first = last = atoi(argv[2]);
        if (first < FIRST_CHECK || first >= FIRST_CHECK + CHECK_COUNT) {
            fprintf(stderr, "futex-robust: no check %s\n", argv[2]);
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
    printf("futex-robust: all checks passed\n");
    return 0;
}
