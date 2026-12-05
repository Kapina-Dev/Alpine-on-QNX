/*
 * The ids other processes see (Phase 6 part 3, guest fixture, musl).
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(60) guards against a hang).  The parent stays root; the
 * child drops to uid 10001, gid 10002:
 *   1 /proc/<child>/status shows Uid and Gid 10001/10002 (all four)
 *   2 the child's kill(SIGUSR1) reaches the parent's SA_SIGINFO handler
 *     with si_uid 10001
 *   3 stat("/proc/<child>") is owned by 10001:10002
 *   4 the parent listens on an AF_UNIX path before the fork, the child
 *     connects after dropping: the accepted connection's SO_PEERCRED says
 *     uid 10001 gid 10002 (QNX has no peer ids for a socketpair, which
 *     fails with EINVAL, so a connected pair is used instead)
 *   5 the parent's own /proc/self/status has CapEff 000001ffffffffff
 *   6 a signalfd in the parent reads the child's SIGUSR2 with ssi_uid
 *     10001
 * Prints cred_view=ok.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define UID 10001
#define GID 10002
#define SOCK_PATH "/tmp/cred-view.sock"

static volatile sig_atomic_t got1;
static volatile sig_atomic_t got1_uid = -1;

static void fail(int check)
{
    fprintf(stderr, "cred-view check %d failed (errno %d)\n", check, errno);
    _exit(check);
}

static void on_usr1(int sig, siginfo_t *info, void *context)
{
    (void)sig; (void)context;
    got1_uid = (sig_atomic_t)info->si_uid;
    got1 = 1;
}

static int status_has(const char *path, const char *line)
{
    char buffer[4096];
    int fd = open(path, O_RDONLY);
    ssize_t n;
    if (fd < 0) return 0;
    n = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (n <= 0) return 0;
    buffer[n] = '\0';
    return strstr(buffer, line) != NULL;
}

int main(void)
{
    int ready[2], go[2], listener, conn;
    struct sockaddr_un address;
    char path[64], byte = 'r';
    struct sigaction action;
    struct stat st;
    sigset_t mask;
    int sfd, child, i;
    struct signalfd_siginfo info;
    struct { int pid; unsigned uid, gid; } peer;
    socklen_t length = sizeof(peer);

    alarm(60);
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = on_usr1;
    action.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &action, NULL);
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR2);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    sfd = signalfd(-1, &mask, 0);
    if (sfd < 0) fail(6);
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, SOCK_PATH);
    unlink(SOCK_PATH);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (pipe(ready) != 0 || pipe(go) != 0 || listener < 0 ||
            bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 ||
            listen(listener, 1) != 0)
        fail(1);
    child = fork();
    if (child < 0) fail(1);
    if (child == 0) {
        close(go[1]);                 /* so the parent's close is EOF */
        sigprocmask(SIG_UNBLOCK, &mask, NULL);
        if (setgroups(0, NULL) != 0 || setgid(GID) != 0 ||
                setuid(UID) != 0)
            _exit(90);
        conn = socket(AF_UNIX, SOCK_STREAM, 0);
        if (conn < 0 || connect(conn, (struct sockaddr *)&address,
                sizeof(address)) != 0)
            _exit(91);
        if (write(ready[1], &byte, 1) != 1) _exit(92);
        if (read(go[0], &byte, 1) != 1) _exit(93);
        if (kill(getppid(), SIGUSR1) != 0) _exit(94);
        if (kill(getppid(), SIGUSR2) != 0) _exit(95);
        if (read(go[0], &byte, 1) != 1) _exit(0);
        _exit(0);
    }
    if (read(ready[0], &byte, 1) != 1) fail(1);
    conn = accept(listener, NULL, NULL);
    if (conn < 0) fail(4);
    snprintf(path, sizeof(path), "/proc/%d/status", child);
    if (!status_has(path, "Uid:\t10001\t10001\t10001\t10001\n") ||
            !status_has(path, "Gid:\t10002\t10002\t10002\t10002\n"))
        fail(1);
    write(go[1], &byte, 1);
    for (i = 0; i < 500 && !got1; ++i) usleep(10000);
    if (!got1 || got1_uid != UID) fail(2);
    snprintf(path, sizeof(path), "/proc/%d", child);
    if (stat(path, &st) != 0 || st.st_uid != UID || st.st_gid != GID)
        fail(3);
    if (getsockopt(conn, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0 ||
            peer.uid != UID || peer.gid != GID)
        fail(4);
    if (!status_has("/proc/self/status", "CapEff:\t000001ffffffffff\n"))
        fail(5);
    if (read(sfd, &info, sizeof(info)) != sizeof(info) ||
            info.ssi_signo != SIGUSR2 || info.ssi_uid != UID)
        fail(6);
    close(go[1]);
    unlink(SOCK_PATH);
    waitpid(child, NULL, 0);
    printf("cred_view=ok\n");
    return 0;
}
