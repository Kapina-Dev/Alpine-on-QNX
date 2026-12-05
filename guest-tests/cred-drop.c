/*
 * Dropping root and keeping the result (Phase 6 part 3, guest fixture,
 * musl).  Checks (the exit code is the check number, also printed on
 * stderr with errno; alarm(60) guards against a hang):
 *   1 the start state: getuid() == 0, getgroups() has no entries
 *   2 a second thread exists; main runs setgroups(0), setgid(10002),
 *     setuid(10001) (musl repeats them in every thread); both threads
 *     read uid 10001 and gid 10002
 *   3 setuid(0) fails with EPERM
 *   4 PR_GET_KEEPCAPS is 0 and capget reports an empty effective set
 *   5 execv("/proc/self/exe", "--after-exec"): the new image checks
 *     uid 10001, gid 10002, no groups, empty capabilities, setuid(0)
 *     EPERM, and exits 0
 *   6 (before the drop, as root) a child that has dropped to uid 10001
 *     execs a setuid-root copy of this fixture (mode 04755, owner 0:0)
 *     as "--print-ids": it reports euid 0 and ruid 10001.  (BusyBox is no
 *     use here: its "id" drops a setuid binary's privileges first.)
 *   7 (as root) a child dropped to 10001 runs a mode 04755 "#!" script
 *     whose interpreter is a plain copy of this fixture: no elevation
 *     (it reports 10001:10001)
 * Prints cred_drop=ok.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define SUID_COPY "/tmp/cred-suid"
#define INTERP_COPY "/tmp/cred-interp"
#define SCRIPT "/tmp/cred-suid-script"

static int fail(int check)
{
    fprintf(stderr, "cred-drop: check %d failed (errno %d)\n", check, errno);
    exit(check);
}

struct cap_header { unsigned version; int pid; };
struct cap_data { unsigned effective, permitted, inheritable; };

/* Number of non-zero words in the (two-element, v3) capability sets. */
static int capability_words(void)
{
    struct cap_header header = { 0x20080522u, 0 };
    struct cap_data data[2];
    unsigned *w = (unsigned *)data;
    int i, n = 0;

    memset(data, 0x55, sizeof(data));
    if (syscall(SYS_capget, &header, data) != 0)
        return -1;
    for (i = 0; i < 6; i++)
        if (w[i] != 0)
            n++;
    return n;
}

static int copy_file(const char *from, const char *to)
{
    char buffer[8192];
    ssize_t n;
    int in = open(from, O_RDONLY), out;

    if (in < 0)
        return -1;
    out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out < 0) {
        close(in);
        return -1;
    }
    while ((n = read(in, buffer, sizeof(buffer))) > 0)
        if (write(out, buffer, (size_t)n) != n)
            return -1;
    close(in);
    return close(out) == 0 && n == 0 ? 0 : -1;
}

static int after_exec(void)
{
    gid_t none[1];

    alarm(60);
    if (getuid() != 10001 || geteuid() != 10001) return 5;
    if (getgid() != 10002 || getegid() != 10002) return 5;
    if (getgroups(0, none) != 0) return 5;
    if (capability_words() != 0) return 5;
    if (setuid(0) == 0 || errno != EPERM) return 5;
    return 0;
}

static volatile int dropped;
static volatile unsigned thread_uid = 1, thread_gid = 1;
static volatile int thread_ready;

static void *watcher(void *unused)
{
    (void)unused;
    thread_ready = 1;
    while (!dropped)
        usleep(1000);
    thread_uid = getuid();
    thread_gid = getgid();
    return 0;
}

/* Fork; the child (still root) drops to 10001 and execs path; the parent
   returns the child's output, which must equal expected. */
static void run_dropped(const char *path, char *const argv[],
    const char *expected, int check)
{
    int fds[2];
    pid_t child;
    char out[32];
    ssize_t n, total = 0;
    int status;

    if (pipe(fds) != 0) fail(check);
    child = fork();
    if (child < 0) fail(check);
    if (child == 0) {
        close(fds[0]);
        if (dup2(fds[1], 1) < 0) _exit(90);
        if (setgid(10002) != 0 || setuid(10001) != 0) _exit(91);
        execv(path, argv);
        _exit(92);
    }
    close(fds[1]);
    while ((n = read(fds[0], out + total, sizeof(out) - 1 - (size_t)total)) > 0)
        total += n;
    out[total] = '\0';
    waitpid(child, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        strcmp(out, expected) != 0) {
        fprintf(stderr, "cred-drop: %s: status %d output '%s' want '%s'\n",
            path, status, out, expected);
        errno = 0;
        fail(check);
    }
}

/* Check 6: a setuid-root copy of this fixture elevates.  Check 7: a
   setuid-root #! script does not (Linux ignores the script's bits; the
   interpreter, a plain copy, reports 10001). */
static void check_setuid_exec(void)
{
    char *suid_argv[] = { SUID_COPY, "--print-ids", NULL };
    char *script_argv[] = { SCRIPT, NULL };
    FILE *f;

    if (copy_file("/proc/self/exe", SUID_COPY) != 0) fail(6);
    if (chmod(SUID_COPY, 04755) != 0) fail(6);
    run_dropped(SUID_COPY, suid_argv, "0:10001\n", 6);
    unlink(SUID_COPY);

    if (copy_file("/proc/self/exe", INTERP_COPY) != 0) fail(7);
    f = fopen(SCRIPT, "w");
    if (f == NULL) fail(7);
    fprintf(f, "#!%s --print-ids\n", INTERP_COPY);
    if (fclose(f) != 0) fail(7);
    if (chmod(SCRIPT, 04755) != 0) fail(7);
    run_dropped(SCRIPT, script_argv, "10001:10001\n", 7);
    unlink(SCRIPT);
    unlink(INTERP_COPY);
}

int main(int argc, char **argv)
{
    pthread_t thread;
    gid_t none[1];

    if (argc > 1 && strcmp(argv[1], "--print-ids") == 0) {
        printf("%u:%u\n", (unsigned)geteuid(), (unsigned)getuid());
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--after-exec") == 0) {
        int status = after_exec();

        if (status == 0)
            printf("cred_drop=ok\n");
        return status;
    }
    alarm(60);
    if (getuid() != 0 || geteuid() != 0) fail(1);
    if (getgroups(0, none) != 0) fail(1);

    check_setuid_exec();

    if (pthread_create(&thread, 0, watcher, 0) != 0) fail(2);
    while (!thread_ready)
        usleep(1000);
    if (setgroups(0, 0) != 0) fail(2);
    if (setgid(10002) != 0) fail(2);
    if (setuid(10001) != 0) fail(2);
    dropped = 1;
    pthread_join(thread, 0);
    if (getuid() != 10001 || getgid() != 10002) fail(2);
    if (thread_uid != 10001 || thread_gid != 10002) fail(2);

    if (setuid(0) == 0 || errno != EPERM) fail(3);

    if (prctl(PR_GET_KEEPCAPS) != 0) fail(4);
    if (capability_words() != 0) fail(4);

    {
        char *args[] = { argv[0], "--after-exec", NULL };

        execv("/proc/self/exe", args);
    }
    fail(5);
    return 0;
}
