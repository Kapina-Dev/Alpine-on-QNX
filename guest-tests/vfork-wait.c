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
 *
 * Usage: vfork-wait            all checks, stopping at the first failure
 *        vfork-wait check N    check N alone
 */
#define _GNU_SOURCE
#include <errno.h>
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

static int (*const checks[])(void) = {
    check_exec, check_exit, check_spawn, check_signal, check_system,
    check_killed,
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
