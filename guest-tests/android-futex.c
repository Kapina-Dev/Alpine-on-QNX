/*
 * Phase 6 part 2 Android gate: a bionic (Android 6.0 libc, loaded by
 * /system/bin/linker) program that shares a futex word with a fork child
 * through a MAP_SHARED file, the way the property area's readers and init
 * do, then runs bionic's system().  Built Thumb with NDK r27c by
 * scripts/build-android-gate.sh; run by scripts/run-android-gate.sh.
 *
 * The futex calls pass op 0/1 with no private flag, as Android 6's
 * __futex_wait/__futex_wake do.  The child says it is ready and waits on
 * word 0 while it reads 0; the parent lets it settle, stores 1 and wakes:
 * the wake must report 1 woken (the old per-process futex lists gave 0
 * and the child slept on).  bionic's fork() is
 * clone(CHILD_SETTID | CHILD_CLEARTID | SIGCHLD), which the core took
 * before this part only with CLONE_VM (a thread): EINVAL.  Then
 * system("exit 4"), which bionic runs as /system/bin/sh -c 'exit 4'
 * through vfork, must give 4.  Android 6's 32-bit sigaction() is the
 * legacy sigaction call 67: a handler installed through it must run, and
 * a command that makes sh fork (a nested "/system/bin/sh -c 'exit 4'")
 * must give 4.  Before the core took call 67 sh's SIGCHLD handler never
 * existed and its sigsuspend never returned (FINDINGS, 2026-11-30 Phase 6
 * part 2 gate).
 *
 * Exit codes (also printed on stderr with errno): 10 the map file, 11
 * fork, 12 the child never said it was ready, 13 the wake woke not
 * exactly 1, 14 the child did not exit 0 (its own codes: 20 a wait error;
 * killed by its SIGALRM watchdog if never woken), 15 system() was not 4,
 * 16 a sigaction() handler did not run or read back, 17 the nested
 * system() was not 4.
 * Prints android_futex=ok on success.
 */
#include <errno.h>
#include <fcntl.h>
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
#define MAP_PATH "/data/android-futex.map"

static int fail(int check, const char *what)
{
    fprintf(stderr, "android-futex: check %d failed: %s (errno %d %s)\n",
        check, what, errno, strerror(errno));
    unlink(MAP_PATH);
    return check;
}

static volatile sig_atomic_t usr1_count;

static void usr1_handler(int signal_number)
{
    (void)signal_number;
    ++usr1_count;
}

static void sleep_ms(long ms)
{
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

int main(void)
{
    volatile uint32_t *word;
    pid_t child;
    long woken;
    int fd, status, waited;

    alarm(30);
    fd = open(MAP_PATH, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return fail(10, "open");
    if (ftruncate(fd, 4096) != 0) return fail(10, "ftruncate");
    word = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (word == MAP_FAILED) return fail(10, "mmap");
    close(fd);

    child = fork();
    if (child < 0) return fail(11, "fork");
    if (child == 0) {
        alarm(10);
        word[1] = 1;
        while (word[0] == 0) {
            if (syscall(__NR_futex, &word[0], FUTEX_WAIT, 0, NULL) != 0 &&
                errno != EAGAIN && errno != EINTR)
                _exit(20);
        }
        _exit(0);
    }
    for (waited = 0; word[1] == 0 && waited < 5000; waited += 10)
        sleep_ms(10);
    if (word[1] == 0) {
        kill(child, SIGKILL);
        return fail(12, "child never ready");
    }
    sleep_ms(200);                      /* let it enter the wait */
    word[0] = 1;
    woken = syscall(__NR_futex, &word[0], FUTEX_WAKE, 1, NULL);
    if (woken != 1) {
        fprintf(stderr, "android-futex: woken %ld\n", woken);
        if (waitpid(child, &status, 0) < 0) status = -1;
        return fail(13, "wake did not wake the child");
    }
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        fprintf(stderr, "android-futex: child status 0x%x\n", status);
        return fail(14, "child");
    }
    munmap((void *)word, 4096);
    unlink(MAP_PATH);

    status = system("exit 4");
    if (status == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 4) {
        fprintf(stderr, "android-futex: system status 0x%x\n", status);
        return fail(15, "system");
    }

    {
        struct sigaction action, old_action;
        memset(&action, 0, sizeof(action));
        action.sa_handler = usr1_handler;
        sigemptyset(&action.sa_mask);
        sigaddset(&action.sa_mask, SIGUSR2);
        if (sigaction(SIGUSR1, &action, NULL) != 0)
            return fail(16, "sigaction set");
        if (raise(SIGUSR1) != 0 || usr1_count != 1)
            return fail(16, "handler did not run");
        memset(&old_action, 0, sizeof(old_action));
        if (sigaction(SIGUSR1, NULL, &old_action) != 0 ||
            old_action.sa_handler != usr1_handler ||
            !sigismember(&old_action.sa_mask, SIGUSR2))
            return fail(16, "sigaction read back");
    }

    status = system("/system/bin/sh -c 'exit 4'");
    if (status == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 4) {
        fprintf(stderr, "android-futex: nested system status 0x%x\n",
            status);
        return fail(17, "nested system");
    }
    printf("android_futex=ok\n");
    return 0;
}
