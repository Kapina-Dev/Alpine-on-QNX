/*
 * Signals, credentials, process groups and sessions with the device-wide
 * guest ids (Phase 6 part 1, Task 4; guest fixture, musl).
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; every process arms alarm(20) against a hang):
 *   10 kill(child, SIGUSR1) reaches the child; its SA_SIGINFO handler
 *      sees si_pid == getppid(), a small id
 *   11 setpgid(child, child) (both sides, as shells do): getpgid(child)
 *      == child; kill(-pgrp, SIGUSR1) reaches the child; wait4(-pgrp)
 *      reaps it and returns its id
 *   12 setsid() in a child returns its pid; getsid(0) == getpid();
 *      the parent's getsid(child) == child
 *   13 tgkill(getpid(), tid, SIGUSR2) reaches that thread (its handler
 *      runs on it); tgkill(other process, its main tid, SIGUSR2) is ESRCH
 *   14 kill(an id never handed out, 0) is ESRCH; wait4(0) reaps an exited
 *      child (same process group) and returns its id; kill(that id, 0)
 *      is then ESRCH
 *   15 SO_PEERCRED of an accepted AF_UNIX connection from a forked child
 *      reports the child's getpid() (Linux gives a socketpair's creator,
 *      so the child connects instead)
 *   16 rt_sigqueueinfo (sigqueue) from a child to the parent delivers
 *      si_pid == the child's id, with the queued value
 *   17 on a pty that is a child session's controlling terminal:
 *      TIOCSPGRP/TIOCGPGRP round-trip a small pgid (a grandchild's own
 *      group); TIOCGSID gives the session id (the child's pid)
 *   18 a group outlives its reaped leader (in a child session whose
 *      controlling terminal is a pty): leader L and member M in L's
 *      group; L exits and is reaped; then kill(-L, 0) == 0, getpgid(M)
 *      == L from the parent and from M itself, TIOCSPGRP(L) is not ESRCH
 *      (it succeeds on Linux; QNX's pty driver gives EINVAL for a group
 *      whose leader is gone; if it succeeds TIOCGPGRP gives L back), and
 *      waitpid(-L) reaps M with M's id
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int fail(int check)
{
    fprintf(stderr, "pid-signals: check %d failed (errno %d)\n", check,
        errno);
    return check;
}

static int small_id(long id)
{
    return id >= 2 && id <= 32767;
}

static long tid_now(void)
{
    return syscall(SYS_gettid);
}

static volatile sig_atomic_t got_signal;
static volatile long got_pid, got_tid, got_value;

static void record(int signal_number, siginfo_t *info, void *context)
{
    (void)context;
    got_pid = info->si_pid;
    got_value = info->si_value.sival_int;
    got_tid = tid_now();
    got_signal = signal_number;
}

static int install(int signal_number)
{
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = record;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    return sigaction(signal_number, &action, 0);
}

static void block(int signal_number)
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signal_number);
    sigprocmask(SIG_BLOCK, &set, 0);
}

/* With signal_number blocked: wait for the handler to have run. */
static void await_signal(void)
{
    sigset_t none;
    sigemptyset(&none);
    while (!got_signal) sigsuspend(&none);
}

static int child_result(pid_t child, int check)
{
    int status;
    pid_t got;
    do got = waitpid(child, &status, 0);
    while (got < 0 && errno == EINTR);
    if (got != child) return fail(check);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    errno = 0;
    return fail(check);
}

static int ready_read(int fd, int check)
{
    char byte;
    if (read(fd, &byte, 1) != 1) return fail(check);
    return 0;
}

/* Block until the other side writes or closes (no message either way). */
static void await_close(int fd)
{
    char byte;
    while (read(fd, &byte, 1) < 0 && errno == EINTR) { }
}

static void ready_write(int fd)
{
    char byte = 'r';
    (void)write(fd, &byte, 1);
}

/* A child that waits for SIGUSR1 (blocked before the fork), after setup
   (setpgid when group != 0), and checks its sender. */
static void usr1_child(int ready, int check, int group)
{
    alarm(20);
    if (group && setpgid(0, 0) != 0) _exit(fail(check));
    ready_write(ready);
    await_signal();
    if (got_pid != getppid() || !small_id(got_pid)) {
        errno = 0;
        _exit(fail(check));
    }
    _exit(0);
}

static int check_10(void)
{
    int fds[2];
    pid_t child;
    got_signal = 0;
    if (install(SIGUSR1) != 0 || pipe(fds) != 0) return fail(10);
    block(SIGUSR1);
    child = fork();
    if (child < 0) return fail(10);
    if (child == 0) usr1_child(fds[1], 10, 0);
    close(fds[1]);
    if (ready_read(fds[0], 10) != 0) return 10;
    close(fds[0]);
    if (!small_id(child) || kill(child, SIGUSR1) != 0) return fail(10);
    return child_result(child, 10);
}

static int check_11(void)
{
    int fds[2], status;
    pid_t child, got;
    if (pipe(fds) != 0) return fail(11);
    child = fork();
    if (child < 0) return fail(11);
    if (child == 0) usr1_child(fds[1], 11, 1);
    close(fds[1]);
    /* The child may have done it already (EACCES only after an exec). */
    if (setpgid(child, child) != 0) return fail(11);
    if (ready_read(fds[0], 11) != 0) return 11;
    close(fds[0]);
    if (getpgid(child) != child) return fail(11);
    if (kill(-child, SIGUSR1) != 0) return fail(11);
    do got = waitpid(-child, &status, 0);
    while (got < 0 && errno == EINTR);
    if (got != child) return fail(11);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        errno = 0;
        return fail(11);
    }
    return 0;
}

static int check_12(void)
{
    int fds[2], done[2];
    pid_t child;
    if (pipe(fds) != 0 || pipe(done) != 0) return fail(12);
    child = fork();
    if (child < 0) return fail(12);
    if (child == 0) {
        pid_t session;
        alarm(20);
        close(done[1]);
        session = setsid();
        if (session != getpid() || !small_id(session)) _exit(fail(12));
        if (getsid(0) != getpid()) _exit(fail(12));
        ready_write(fds[1]);
        await_close(done[0]);
        _exit(0);
    }
    close(fds[1]);
    close(done[0]);
    if (ready_read(fds[0], 12) != 0) return 12;
    if (getsid(child) != child) return fail(12);
    ready_write(done[1]);
    close(done[1]);
    close(fds[0]);
    return child_result(child, 12);
}

static volatile long thread_tid;
static volatile int thread_stop;

static void *waiting_thread(void *argument)
{
    sigset_t none;
    (void)argument;
    thread_tid = tid_now();
    sigemptyset(&none);
    while (!got_signal && !thread_stop) sigsuspend(&none);
    return 0;
}

static int check_13(void)
{
    pthread_t thread;
    pid_t child;
    int fds[2];
    got_signal = 0;
    thread_tid = 0;
    if (install(SIGUSR2) != 0) return fail(13);
    block(SIGUSR2);                         /* the thread inherits it */
    if (pthread_create(&thread, 0, waiting_thread, 0) != 0) return fail(13);
    while (thread_tid == 0) sched_yield();
    if (syscall(SYS_tgkill, getpid(), thread_tid, SIGUSR2) != 0)
        return fail(13);
    pthread_join(thread, 0);
    if (got_signal != SIGUSR2 || got_tid != thread_tid) {
        errno = 0;
        return fail(13);
    }
    /* Another process's thread: ESRCH, and nothing reaches it. */
    if (pipe(fds) != 0) return fail(13);
    child = fork();
    if (child < 0) return fail(13);
    if (child == 0) {
        alarm(20);
        close(fds[1]);
        await_close(fds[0]);                /* EOF when the parent is done */
        _exit(0);
    }
    close(fds[0]);
    errno = 0;
    if (syscall(SYS_tgkill, child, child, SIGUSR2) != -1 || errno != ESRCH) {
        int error = errno;
        kill(child, SIGKILL);
        child_result(child, 13);
        errno = error;
        return fail(13);
    }
    close(fds[1]);
    return child_result(child, 13);
}

static int check_14(void)
{
    pid_t child, got;
    int status;
    /* Never handed out in a fresh per-run table. */
    errno = 0;
    if (kill(32000, 0) != -1 || errno != ESRCH) return fail(14);
    child = fork();
    if (child < 0) return fail(14);
    if (child == 0) _exit(0);
    do got = waitpid(0, &status, 0);
    while (got < 0 && errno == EINTR);
    if (got != child || !small_id(got)) return fail(14);
    errno = 0;
    if (kill(child, 0) != -1 || errno != ESRCH) return fail(14);
    return 0;
}

static int check_15(void)
{
    struct sockaddr_un address;
    struct ucred peer;
    socklen_t length = sizeof(peer);
    int listener, connection;
    long told = 0;
    pid_t child;

    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof(address.sun_path),
        "/tmp/pid-signals-%ld.sock", (long)getpid());
    unlink(address.sun_path);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0) return fail(15);
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 ||
            listen(listener, 1) != 0)
        return fail(15);
    child = fork();
    if (child < 0) return fail(15);
    if (child == 0) {
        int s;
        long mine = getpid();
        char byte;
        alarm(20);
        s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (s < 0 || connect(s, (struct sockaddr *)&address,
                sizeof(address)) != 0)
            _exit(fail(15));
        if (write(s, &mine, sizeof(mine)) != sizeof(mine)) _exit(fail(15));
        (void)read(s, &byte, 1);               /* until the parent closes */
        _exit(0);
    }
    connection = accept(listener, 0, 0);
    unlink(address.sun_path);
    if (connection < 0) return fail(15);
    if (read(connection, &told, sizeof(told)) != sizeof(told))
        return fail(15);
    if (getsockopt(connection, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0)
        return fail(15);
    close(connection);
    close(listener);
    if (peer.pid != child || told != child) {
        errno = 0;
        child_result(child, 15);
        return fail(15);
    }
    return child_result(child, 15);
}

static int check_16(void)
{
    pid_t child;
    got_signal = 0;
    got_pid = 0;
    if (install(SIGUSR2) != 0) return fail(16);
    block(SIGUSR2);
    child = fork();
    if (child < 0) return fail(16);
    if (child == 0) {
        union sigval value;
        alarm(20);
        value.sival_int = 4242;
        if (sigqueue(getppid(), SIGUSR2, value) != 0) _exit(fail(16));
        _exit(0);
    }
    await_signal();
    if (got_pid != child || got_value != 4242) {
        fprintf(stderr, "pid-signals: si_pid %ld (child %ld) value %ld\n",
            (long)got_pid, (long)child, (long)got_value);
        errno = 0;
        child_result(child, 16);
        return fail(16);
    }
    return child_result(child, 16);
}

static int check_17(void)
{
    int master;
    pid_t child;
    char *name;
    master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return fail(17);
    if (grantpt(master) != 0 || unlockpt(master) != 0) return fail(17);
    name = ptsname(master);
    if (name == 0) return fail(17);
    child = fork();
    if (child < 0) return fail(17);
    if (child == 0) {
        int slave, value = 0, sync[2];
        pid_t grandchild;
        alarm(20);
        signal(SIGTTOU, SIG_IGN);
        if (setsid() != getpid()) _exit(fail(17));
        slave = open(name, O_RDWR);
        if (slave < 0) _exit(fail(17));
        if (ioctl(slave, TIOCSCTTY, 0) != 0) _exit(fail(17));
        if (pipe(sync) != 0) _exit(fail(17));
        grandchild = fork();
        if (grandchild < 0) _exit(fail(17));
        if (grandchild == 0) {
            alarm(20);
            close(sync[1]);
            setpgid(0, 0);
            await_close(sync[0]);              /* EOF when told to go */
            _exit(0);
        }
        close(sync[0]);
        if (setpgid(grandchild, grandchild) != 0) _exit(fail(17));
        if (ioctl(slave, TIOCSPGRP, &grandchild) != 0) _exit(fail(17));
        if (ioctl(slave, TIOCGPGRP, &value) != 0) _exit(fail(17));
        if (value != grandchild || !small_id(value)) {
            errno = 0;
            _exit(fail(17));
        }
        value = 0;
        if (ioctl(slave, TIOCGSID, &value) != 0) _exit(fail(17));
        if (value != getpid()) {
            errno = 0;
            _exit(fail(17));
        }
        close(sync[1]);
        if (child_result(grandchild, 17) != 0) _exit(17);
        _exit(0);
    }
    {
        int result = child_result(child, 17);
        close(master);
        return result;
    }
}

/* In the session leader S of check 18: 0, or 18. */
static int group_after_leader(const char *name)
{
    int slave, value = 0, go_l[2], go_m[2], status;
    pid_t leader, member, got;
    signal(SIGTTOU, SIG_IGN);
    if (setsid() != getpid()) return fail(18);
    slave = open(name, O_RDWR);
    if (slave < 0) return fail(18);
    if (ioctl(slave, TIOCSCTTY, 0) != 0) return fail(18);
    if (pipe(go_l) != 0 || pipe(go_m) != 0) return fail(18);
    leader = fork();
    if (leader < 0) return fail(18);
    if (leader == 0) {
        alarm(20);
        close(go_l[1]);
        close(go_m[0]);
        close(go_m[1]);
        setpgid(0, 0);
        await_close(go_l[0]);                   /* exit when told */
        _exit(0);
    }
    close(go_l[0]);
    if (setpgid(leader, leader) != 0) return fail(18);
    member = fork();
    if (member < 0) return fail(18);
    if (member == 0) {
        alarm(20);
        close(go_m[1]);
        close(go_l[1]);
        setpgid(0, leader);
        await_close(go_m[0]);                   /* the leader is gone */
        if (getpgid(0) != leader) _exit(fail(18));
        _exit(0);
    }
    close(go_m[0]);
    if (setpgid(member, leader) != 0) return fail(18);
    close(go_l[1]);                             /* the leader exits */
    do got = waitpid(leader, &status, 0);
    while (got < 0 && errno == EINTR);
    if (got != leader) return fail(18);
    if (kill(-leader, 0) != 0) return fail(18);
    if (getpgid(member) != leader) {
        errno = 0;
        return fail(18);
    }
    /* Linux sets it.  QNX's pty driver refuses a group whose leader is
       gone with EINVAL, natively too (Task 4 fix round 1 probe), so the
       translation is checked: never ESRCH; if it is set, it reads back. */
    if (ioctl(slave, TIOCSPGRP, &leader) == 0) {
        if (ioctl(slave, TIOCGPGRP, &value) != 0) return fail(18);
        if (value != leader) {
            errno = 0;
            return fail(18);
        }
    } else if (errno != EINVAL) {
        return fail(18);
    }
    close(go_m[1]);                             /* the member checks */
    do got = waitpid(-leader, &status, 0);
    while (got < 0 && errno == EINTR);
    if (got != member) return fail(18);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        errno = 0;
        return fail(18);
    }
    return 0;
}

static int check_18(void)
{
    int master;
    pid_t child;
    char *name;
    master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return fail(18);
    if (grantpt(master) != 0 || unlockpt(master) != 0) return fail(18);
    name = ptsname(master);
    if (name == 0) return fail(18);
    child = fork();
    if (child < 0) return fail(18);
    if (child == 0) {
        alarm(20);
        _exit(group_after_leader(name));
    }
    {
        int result = child_result(child, 18);
        close(master);
        return result;
    }
}

int main(void)
{
    int result;
    alarm(20);
    if ((result = check_10()) != 0) return result;
    alarm(20);
    if ((result = check_11()) != 0) return result;
    alarm(20);
    if ((result = check_12()) != 0) return result;
    alarm(20);
    if ((result = check_13()) != 0) return result;
    alarm(20);
    if ((result = check_14()) != 0) return result;
    alarm(20);
    if ((result = check_15()) != 0) return result;
    alarm(20);
    if ((result = check_16()) != 0) return result;
    alarm(20);
    if ((result = check_17()) != 0) return result;
    alarm(20);
    if ((result = check_18()) != 0) return result;
    printf("pid-signals: ok\n");
    return 0;
}
