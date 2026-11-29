/*
 * Guest process and thread ids from the device-wide pid table (Phase 6
 * part 1, Task 3; guest fixture, musl).
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; every image arms alarm(20) against a hang):
 *   10 getpid() is in 2..32767; gettid() == getpid() in the main thread
 *   11 16 live threads: each gettid() is in 2..32767, differs from the
 *      pid and from every other thread's
 *   12 fork: the child's getpid(), written to a pipe first thing, equals
 *      the parent's fork() return; the child's getppid() equals the
 *      parent's getpid()
 *   13 wait4(child) returns the child's id; wait4 on an id never handed
 *      out fails ECHILD
 *   14 execve of itself keeps getpid() (the expected id is in argv)
 *   15 execve through "env -i" (an empty environment) keeps getpid();
 *      the process smoke checks on the host that the user's real table
 *      was not touched
 *   16 an orphan (a grandchild whose parent exited and was reaped) sees
 *      getppid() == 1
 *   17 a raw clone thread with CLONE_CHILD_SETTID/CLEARTID and
 *      PARENT_SETTID: the parent word, the child word and the thread's own
 *      gettid() agree with clone's return (a small id); the exit clears the
 *      child word and wakes a futex waiter on it
 *   18 a chain of 20 execve's of itself keeps getpid() throughout; a
 *      failed execve (a missing path) leaves getpid() unchanged and a
 *      following successful one keeps it too
 *   19 run itself with LINUXEMU_GUEST_PID=<the parent's live id> in its
 *      environment: the new image still has its own id, not the parent's
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define THREADS 16
#define FUTEX_WAIT 0
#define CHAIN 20

static const char *self_path;

static int fail(int check)
{
    fprintf(stderr, "pid-virtual: check %d failed (errno %d)\n", check,
        errno);
    return check;
}

static long tid_now(void)
{
    return syscall(SYS_gettid);
}

static int small_id(long id)
{
    return id >= 2 && id <= 32767;
}

/* The exit status of a child that runs one check: 0, the check number it
   failed, or `check` if it ended any other way. */
static int child_result(pid_t child, int check)
{
    int status;
    pid_t got;
    do got = waitpid(child, &status, 0);
    while (got < 0 && errno == EINTR);
    if (got != child) return fail(check);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return fail(check);
}

/* ---- images started by execve (argv[1] names the role) ---- */

static int expect_pid(const char *text, int check)
{
    long want = strtol(text, 0, 10);
    if (!small_id(want) || getpid() != want) return fail(check);
    return 0;
}

static int run_image(int argc, char **argv)
{
    const char *role = argv[1];
    alarm(20);
    if (argc < 3) return fail(99);
    if (strcmp(role, "exec14") == 0) return expect_pid(argv[2], 14);
    if (strcmp(role, "exec15") == 0) {
        extern char **environ;
        if (environ != 0 && environ[0] != 0) {
            errno = 0;
            return fail(15);                 /* env -i didn't clear it */
        }
        return expect_pid(argv[2], 15);
    }
    if (strcmp(role, "chain") == 0 && argc >= 4) {
        int left = atoi(argv[3]);
        char next[16];
        if (expect_pid(argv[2], 18) != 0) return 18;
        if (left <= 0) return 0;
        snprintf(next, sizeof(next), "%d", left - 1);
        execl(self_path, self_path, "chain", argv[2], next, (char *)0);
        return fail(18);
    }
    if (strcmp(role, "check19") == 0 && argc >= 4) {
        long parent = strtol(argv[3], 0, 10);
        if (getpid() == parent) return fail(19);
        return expect_pid(argv[2], 19);
    }
    return fail(99);
}

/* ---- checks in the first image ---- */

static int check_10(void)
{
    pid_t pid = getpid();
    if (!small_id(pid)) return fail(10);
    if (tid_now() != pid) return fail(10);
    return 0;
}

static pthread_barrier_t barrier;
static long thread_tids[THREADS];

static void *record_tid(void *argument)
{
    long *slot = argument;
    *slot = tid_now();
    pthread_barrier_wait(&barrier);  /* all alive at once */
    pthread_barrier_wait(&barrier);  /* main has compared them */
    return 0;
}

static int check_11(void)
{
    pthread_t threads[THREADS];
    int i, j, result = 0;
    pid_t pid = getpid();
    if (pthread_barrier_init(&barrier, 0, THREADS + 1) != 0) return fail(11);
    for (i = 0; i < THREADS; ++i)
        if (pthread_create(&threads[i], 0, record_tid, &thread_tids[i]) != 0)
            return fail(11);
    pthread_barrier_wait(&barrier);
    for (i = 0; i < THREADS && result == 0; ++i) {
        if (!small_id(thread_tids[i]) || thread_tids[i] == pid) result = 11;
        for (j = 0; j < i; ++j)
            if (thread_tids[j] == thread_tids[i]) result = 11;
    }
    pthread_barrier_wait(&barrier);
    for (i = 0; i < THREADS; ++i) pthread_join(threads[i], 0);
    pthread_barrier_destroy(&barrier);
    if (result != 0) {
        errno = 0;
        return fail(11);
    }
    return 0;
}

static int check_12_13(void)
{
    int pipe_fds[2];
    long seen[2];
    pid_t child, got;
    int status;
    struct rusage usage;
    if (pipe(pipe_fds) != 0) return fail(12);
    child = fork();
    if (child < 0) return fail(12);
    if (child == 0) {
        long mine[2];
        mine[0] = getpid();
        mine[1] = getppid();
        if (write(pipe_fds[1], mine, sizeof(mine)) != sizeof(mine))
            _exit(12);
        _exit(0);
    }
    close(pipe_fds[1]);
    if (read(pipe_fds[0], seen, sizeof(seen)) != sizeof(seen))
        return fail(12);
    close(pipe_fds[0]);
    if (!small_id(child) || seen[0] != child || seen[1] != getpid()) {
        errno = 0;
        return fail(12);
    }
    do got = wait4(child, &status, 0, &usage);
    while (got < 0 && errno == EINTR);
    if (got != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return fail(13);
    /* Never handed out in a fresh per-run table, and not our child. */
    if (wait4(32000, &status, WNOHANG, 0) != -1 || errno != ECHILD)
        return fail(13);
    return 0;
}

static int run_exec_child(int check, const char *role, int use_env)
{
    pid_t child = fork();
    if (child < 0) return fail(check);
    if (child == 0) {
        char id[16];
        alarm(20);
        snprintf(id, sizeof(id), "%d", (int)getpid());
        if (use_env)
            execl("/usr/bin/env", "env", "-i", self_path, role, id,
                (char *)0);
        else execl(self_path, self_path, role, id, (char *)0);
        _exit(fail(check));
    }
    return child_result(child, check);
}

static int check_16(void)
{
    int go[2], answer[2];
    pid_t child;
    long seen = 0;
    char byte = 0;
    if (pipe(go) != 0 || pipe(answer) != 0) return fail(16);
    child = fork();
    if (child < 0) return fail(16);
    if (child == 0) {
        pid_t grandchild = fork();
        if (grandchild < 0) _exit(16);
        if (grandchild == 0) {
            long parent;
            alarm(20);
            close(go[1]);
            close(answer[0]);
            /* Released once our parent has exited and been reaped. */
            if (read(go[0], &byte, 1) != 1) _exit(16);
            parent = getppid();
            (void)!write(answer[1], &parent, sizeof(parent));
            _exit(0);
        }
        _exit(0);
    }
    close(go[0]);
    close(answer[1]);
    if (child_result(child, 16) != 0) return fail(16);
    if (write(go[1], &byte, 1) != 1) return fail(16);
    if (read(answer[0], &seen, sizeof(seen)) != sizeof(seen))
        return fail(16);
    close(go[1]);
    close(answer[0]);
    if (seen != 1) {
        errno = 0;
        return fail(16);
    }
    return 0;
}

static volatile int clone_parent_word;
static volatile int clone_child_word = -1;
static volatile long clone_own_tid;

/* A raw ARM clone (musl's clone() refuses CLONE_THREAD and
   CLONE_CHILD_CLEARTID).  The child, on its own stack, stores its gettid()
   through r5 and exits; it touches no libc state. */
static int raw_clone(int flags, void *stack, volatile int *ptid,
    volatile int *ctid, volatile long *own_tid)
{
    register long r0 __asm__("r0") = flags;
    register long r1 __asm__("r1") = (long)stack;
    register long r2 __asm__("r2") = (long)ptid;
    register long r3 __asm__("r3") = 0;
    register long r4 __asm__("r4") = (long)ctid;
    register long r5 __asm__("r5") = (long)own_tid;
    register long r7 __asm__("r7") = SYS_clone;
    __asm__ __volatile__(
        "svc 0\n\t"
        "cmp r0, #0\n\t"
        "bne 1f\n\t"
        "mov r7, %[gettid]\n\t"
        "svc 0\n\t"
        "str r0, [r5]\n\t"
        "mov r0, #0\n\t"
        "mov r7, %[exit]\n\t"
        "svc 0\n"
        "1:\n\t"
        : "+r"(r0)
        : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r7),
          [gettid] "I"(SYS_gettid), [exit] "I"(SYS_exit)
        : "memory", "cc");
    return (int)r0;
}

static int check_17(void)
{
    const size_t size = 64 * 1024;
    char *stack = malloc(size);
    int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
        CLONE_THREAD | CLONE_SYSVSEM | CLONE_PARENT_SETTID |
        CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    int tid, word;
    if (stack == 0) return fail(17);
    tid = raw_clone(flags, stack + size, &clone_parent_word,
        &clone_child_word, &clone_own_tid);
    if (tid < 0) {
        errno = -tid;
        return fail(17);
    }
    while ((word = clone_child_word) != 0)
        syscall(SYS_futex, &clone_child_word, FUTEX_WAIT, word, 0, 0, 0);
    /* The stack is not reused: the thread may still be leaving it. */
    if (!small_id(tid) || tid == getpid() || clone_parent_word != tid ||
            clone_own_tid != tid) {
        errno = 0;
        return fail(17);
    }
    return 0;
}

static int check_18(void)
{
    pid_t child = fork();
    if (child < 0) return fail(18);
    if (child == 0) {
        char id[16], count[16];
        pid_t before = getpid();
        alarm(20);
        execl("/nonexistent/pid-virtual", "pid-virtual", (char *)0);
        if (errno != ENOENT || getpid() != before) _exit(fail(18));
        snprintf(id, sizeof(id), "%d", (int)getpid());
        snprintf(count, sizeof(count), "%d", CHAIN);
        execl(self_path, self_path, "chain", id, count, (char *)0);
        _exit(fail(18));
    }
    return child_result(child, 18);
}

static int check_19(void)
{
    pid_t child;
    char parent[16];
    snprintf(parent, sizeof(parent), "%d", (int)getpid());
    child = fork();
    if (child < 0) return fail(19);
    if (child == 0) {
        char id[16];
        alarm(20);
        snprintf(id, sizeof(id), "%d", (int)getpid());
        if (setenv("LINUXEMU_GUEST_PID", parent, 1) != 0) _exit(fail(19));
        execl(self_path, self_path, "check19", id, parent, (char *)0);
        _exit(fail(19));
    }
    return child_result(child, 19);
}

int main(int argc, char **argv)
{
    int result;
    self_path = argv[0];
    if (argc > 1) return run_image(argc, argv);
    if (self_path[0] != '/') {
        errno = EINVAL;
        return fail(99);
    }
    alarm(20);
    if ((result = check_10()) != 0) return result;
    alarm(20);
    if ((result = check_11()) != 0) return result;
    alarm(20);
    if ((result = check_12_13()) != 0) return result;
    alarm(20);
    if ((result = run_exec_child(14, "exec14", 0)) != 0) return result;
    alarm(20);
    if ((result = run_exec_child(15, "exec15", 1)) != 0) return result;
    alarm(20);
    if ((result = check_16()) != 0) return result;
    alarm(20);
    if ((result = check_17()) != 0) return result;
    alarm(20);
    if ((result = check_18()) != 0) return result;
    alarm(20);
    if ((result = check_19()) != 0) return result;
    printf("pid-virtual: ok\n");
    return 0;
}
