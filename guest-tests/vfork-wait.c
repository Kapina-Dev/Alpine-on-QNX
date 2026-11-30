/*
 * vfork pauses the parent (guest fixture, musl; Phase 6 part 2, task 4).
 *
 * The exit code is the check number, also printed on stderr with errno; a
 * check that hangs is ended by SIGALRM with exit code 100 + the check
 * number (BerryCore timeout never fires on the device).  Run it from inside
 * the rootfs: it execs /bin/true and /bin/echo.
 *   10 vfork(); the child sleeps 300 ms and execve("/bin/true"): the parent
 *      returns >= 280 ms after the call with the child's pid, status 0
 *   11 the same, the child _exit(7)s after 300 ms: status 7
 *   12 posix_spawn of "/bin/echo ok" (clone CLONE_VM|CLONE_VFORK|SIGCHLD)
 *      prints ok, status 0; posix_spawn of /nonexistent returns ENOENT
 *   13 a SIGUSR1 handler is installed and a helper signals the parent
 *      100 ms into the wait: the handler runs, vfork still returns only
 *      after the child's exec (>= 280 ms), with the child's pid
 *   14 system("exit 3") gives status 3; popen("echo hi") reads hi
 *   15 the child is SIGKILLed by a helper before it execs: the parent
 *      returns (well before the child's own 2 s) and sees SIGKILL
 *   16 a SIGUSR1 handler calls vfork()+_exit(0) and reaps that child during
 *      check-13-style wait: its vfork returns a new pid (child code ran),
 *      the outer vfork returns its own pid, exactly two children exist
 *   17 a SIGUSR1 handler siglongjmps out of the wait; a later vfork makes a
 *      new child whose code runs (new pid, status 5), and a sigsuspend woken
 *      by SIGUSR2 returns EINTR (nothing keeps restarting syscalls)
 *   18 a SIGUSR1 handler calls sigsuspend while SIGUSR2 arrives: sigsuspend
 *      returns EINTR after the inner handler, the outer vfork still waits
 *   19 BusyBox timeout's shape: the vfork child forks a grandchild that
 *      lives 2 s, then _exits at once: the parent returns well before the
 *      grandchild ends (< 1 s; the grandchild doesn't hold the wait)
 *
 * Usage: vfork-wait            all checks, stopping at the first failure
 *        vfork-wait check N    check N alone
 */
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static volatile int current_check;
static volatile sig_atomic_t handled;

static int fail(int check, const char *what)
{
    fprintf(stderr, "vfork-wait: check %d failed: %s (errno %d %s)\n",
        check, what, errno, strerror(errno));
    return check;
}

static void timed_out(int signal_number)
{
    static const char text[] = "vfork-wait: a check timed out\n";
    (void)signal_number;
    (void)write(2, text, sizeof(text) - 1);
    _exit(100 + current_check);
}

static void on_usr1(int signal_number)
{
    (void)signal_number;
    handled = 1;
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

/* Waits for pid; the raw status, or -1. */
static int reap(pid_t pid)
{
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return status;
}

static int vfork_child(int check, int exit_code, int exec_it)
{
    uint32_t start = now_ms(), elapsed;
    pid_t child = vfork();
    int status;
    if (child == 0) {
        sleep_ms(300);
        if (exec_it) execl("/bin/true", "true", (char *)0);
        _exit(exit_code);
    }
    elapsed = now_ms() - start;
    if (child < 0) return fail(check, "vfork failed");
    if (elapsed < 280) {
        fprintf(stderr, "vfork-wait: returned after %u ms\n",
            (unsigned)elapsed);
        return fail(check, "the parent did not wait");
    }
    status = reap(child);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != exit_code)
        return fail(check, "wrong child status");
    return 0;
}

static int check_exec(void) { return vfork_child(10, 0, 1); }
static int check_exit(void) { return vfork_child(11, 7, 0); }

static int check_spawn(void)
{
    int fds[2], status, error;
    pid_t pid;
    char buffer[16];
    ssize_t count;
    posix_spawn_file_actions_t actions;
    char *echo_argv[] = { "echo", "ok", 0 };
    char *none_argv[] = { "nonexistent", 0 };
    if (pipe(fds) != 0) return fail(12, "pipe");
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 1);
    error = posix_spawn(&pid, "/bin/echo", &actions, 0, echo_argv, environ);
    if (error != 0) { errno = error; return fail(12, "posix_spawn echo"); }
    close(fds[1]);
    count = read(fds[0], buffer, sizeof(buffer) - 1);
    if (count < 0) count = 0;
    buffer[count] = 0;
    if (strcmp(buffer, "ok\n") != 0) return fail(12, "echo output");
    status = reap(pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return fail(12, "echo status");
    close(fds[0]);
    posix_spawn_file_actions_destroy(&actions);
    error = posix_spawn(&pid, "/nonexistent", 0, 0, none_argv, environ);
    if (error != ENOENT) {
        errno = error;
        return fail(12, "posix_spawn /nonexistent is not ENOENT");
    }
    return 0;
}

static int check_signal(void)
{
    struct sigaction action;
    pid_t helper, child, parent = getpid();
    uint32_t start;
    int status;
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_usr1;
    sigaction(SIGUSR1, &action, 0);
    handled = 0;
    helper = fork();
    if (helper == 0) {
        sleep_ms(100);
        kill(parent, SIGUSR1);
        _exit(0);
    }
    start = now_ms();
    child = vfork();
    if (child == 0) {
        sleep_ms(300);
        execl("/bin/true", "true", (char *)0);
        _exit(9);
    }
    if (child < 0) return fail(13, "vfork failed");
    if (now_ms() - start < 280) return fail(13, "returned early");
    if (!handled) return fail(13, "the handler did not run");
    reap(helper);
    status = reap(child);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return fail(13, "wrong child status");
    return 0;
}

static int check_system(void)
{
    int status = system("exit 3");
    FILE *pipe_file;
    char line[16] = "";
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 3)
        return fail(14, "system status");
    pipe_file = popen("echo hi", "r");
    if (pipe_file == 0) return fail(14, "popen");
    if (fgets(line, sizeof(line), pipe_file) == 0 ||
            strcmp(line, "hi\n") != 0) {
        pclose(pipe_file);
        return fail(14, "popen output");
    }
    pclose(pipe_file);
    return 0;
}

static int check_killed(void)
{
    volatile pid_t *cell = mmap(0, 4096, PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pid_t helper, child;
    uint32_t start;
    int status;
    if (cell == (void *)MAP_FAILED) return fail(15, "mmap");
    *cell = 0;
    helper = fork();
    if (helper == 0) {
        uint32_t begin = now_ms();
        while (*cell == 0 && now_ms() - begin < 5000) sleep_ms(5);
        sleep_ms(50);
        if (*cell != 0) kill(*cell, SIGKILL);
        _exit(0);
    }
    start = now_ms();
    child = vfork();
    if (child == 0) {
        *cell = getpid();
        sleep_ms(2000);
        _exit(0);
    }
    if (child < 0) return fail(15, "vfork failed");
    if (now_ms() - start > 1500) return fail(15, "the parent kept waiting");
    status = reap(child);
    reap(helper);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL)
        return fail(15, "the child was not killed");
    return 0;
}

static volatile pid_t handler_child;
static volatile sig_atomic_t suspend_result;
static sigjmp_buf jump_env;

static void on_usr1_vfork(int signal_number)
{
    int status;
    pid_t pid = vfork();
    (void)signal_number;
    if (pid == 0) _exit(0);
    handler_child = pid;
    if (pid > 0) waitpid(pid, &status, 0);
}

static void on_usr1_jump(int signal_number)
{
    (void)signal_number;
    siglongjmp(jump_env, 1);
}

static void on_usr1_suspend(int signal_number)
{
    sigset_t empty;
    (void)signal_number;
    sigemptyset(&empty);
    if (sigsuspend(&empty) == -1 && errno == EINTR) suspend_result = 1;
}

static void install(int signal_number, void (*handler)(int))
{
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = handler;
    sigaction(signal_number, &action, 0);
}

/* A helper that sends first_signal to the parent after first_ms, and
   second_signal (when non-zero) after second_ms from the start. */
static pid_t spawn_signaller(int first_signal, long first_ms,
    int second_signal, long second_ms)
{
    pid_t parent = getpid(), helper = fork();
    if (helper == 0) {
        sleep_ms(first_ms);
        kill(parent, first_signal);
        if (second_signal != 0) {
            sleep_ms(second_ms - first_ms);
            kill(parent, second_signal);
        }
        _exit(0);
    }
    return helper;
}

static int check_handler_vfork(void)
{
    pid_t helper, child;
    uint32_t start;
    int status;
    install(SIGUSR1, on_usr1_vfork);
    handler_child = 0;
    helper = spawn_signaller(SIGUSR1, 100, 0, 0);
    start = now_ms();
    child = vfork();
    if (child == 0) {
        sleep_ms(300);
        execl("/bin/true", "true", (char *)0);
        _exit(9);
    }
    if (child < 0) return fail(16, "vfork failed");
    if (now_ms() - start < 280) return fail(16, "returned early");
    if (handler_child <= 0) return fail(16, "the handler's vfork failed");
    if (handler_child == child) return fail(16, "same pid in handler");
    status = reap(child);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return fail(16, "wrong child status");
    reap(helper);
    if (waitpid(-1, &status, WNOHANG) != -1 || errno != ECHILD)
        return fail(16, "an extra child exists");
    return 0;
}

static int check_longjmp(void)
{
    pid_t helper, child, old = 0, fresh;
    int status;
    install(SIGUSR1, on_usr1_jump);
    install(SIGUSR2, on_usr1);
    helper = spawn_signaller(SIGUSR1, 100, 0, 0);
    if (sigsetjmp(jump_env, 1) == 0) {
        child = vfork();
        if (child == 0) {
            sleep_ms(300);
            execl("/bin/true", "true", (char *)0);
            _exit(9);
        }
        return fail(17, "the handler did not jump out");
    }
    reap(helper);
    /* the first child is still running and unreaped, so no pid is reused */
    child = vfork();
    if (child == 0) _exit(5);
    if (child < 0) return fail(17, "second vfork failed");
    fresh = reap(child);
    if (!WIFEXITED(fresh) || WEXITSTATUS(fresh) != 5)
        return fail(17, "the second child's code did not run");
    old = wait(&status);
    if (old <= 0 || old == child) return fail(17, "the first child is gone");
    handled = 0;
    helper = spawn_signaller(SIGUSR2, 100, 0, 0);
    {
        sigset_t empty;
        sigemptyset(&empty);
        /* the core has no pause(2); sigsuspend is the same wait */
        if (sigsuspend(&empty) != -1 || errno != EINTR)
            return fail(17, "sigsuspend after the jump");
    }
    reap(helper);
    return handled ? 0 : fail(17, "usr2 handler");
}

static int check_suspend(void)
{
    pid_t helper, child;
    uint32_t start;
    int status;
    install(SIGUSR1, on_usr1_suspend);
    install(SIGUSR2, on_usr1);
    handled = 0;
    suspend_result = 0;
    helper = spawn_signaller(SIGUSR1, 100, SIGUSR2, 200);
    start = now_ms();
    child = vfork();
    if (child == 0) {
        sleep_ms(300);
        execl("/bin/true", "true", (char *)0);
        _exit(9);
    }
    if (child < 0) return fail(18, "vfork failed");
    if (now_ms() - start < 280) return fail(18, "returned early");
    if (!suspend_result) return fail(18, "sigsuspend did not return EINTR");
    status = reap(child);
    reap(helper);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return fail(18, "wrong child status");
    return 0;
}

static int check_grandchild(void)
{
    uint32_t start = now_ms(), elapsed;
    pid_t child = vfork();
    int status;
    if (child == 0) {
        if (fork() == 0) {
            sleep_ms(2000);
            _exit(0);
        }
        _exit(0);
    }
    elapsed = now_ms() - start;
    if (child < 0) return fail(19, "vfork failed");
    if (elapsed >= 1000) {
        fprintf(stderr, "vfork-wait: returned after %u ms\n",
            (unsigned)elapsed);
        return fail(19, "the grandchild held the parent");
    }
    status = reap(child);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return fail(19, "wrong child status");
    return 0;
}

static int (*const checks[])(void) = {
    check_exec, check_exit, check_spawn, check_signal, check_system,
    check_killed, check_handler_vfork, check_longjmp, check_suspend,
    check_grandchild,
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
            fprintf(stderr, "vfork-wait: no check %s\n", argv[2]);
            return 2;
        }
    }
    for (n = first; n <= last; ++n) {
        int code;
        current_check = n;
        alarm(20);
        code = checks[n - FIRST_CHECK]();
        alarm(0);
        if (code != 0) return code;
    }
    printf("vfork-wait: all checks passed\n");
    return 0;
}
