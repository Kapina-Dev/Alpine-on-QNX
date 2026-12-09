/*
 * /dev/tty and the controlling terminal, the way xterm's child sets up its
 * pty (guest fixture, musl). xterm opens the pty slave as a new session's
 * leader and then requires open("/dev/tty") to succeed; when /dev/tty was
 * missing from the guest every attempt failed with "open ttydev: No such
 * file or directory" (docs/FINDINGS.md, "X11 clients and poll revents").
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(20) ends a hang with SIGALRM):
 *   10 setup failed (posix_openpt, grantpt, unlockpt, ptsname, fork)
 *   11 stat("/dev/tty") gives a character device
 *   12 after setsid, with no controlling terminal: open("/dev/tty") fails
 *      ENXIO
 *   13 the session leader opens the slave (no O_NOCTTY): open("/dev/tty")
 *      succeeds and a line written to it is read from the master
 *   14 the child exits 0
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void fail(int check, const char *what)
{
    fprintf(stderr, "pty-ctty check %d: %s (errno %d)\n", check, what, errno);
    _exit(check);
}

static int child(const char *slave_name)
{
    struct stat status;
    int slave, tty;

    if (stat("/dev/tty", &status) != 0 || !S_ISCHR(status.st_mode))
        fail(11, "stat /dev/tty");
    if (setsid() < 0) fail(10, "setsid");
    errno = 0;
    tty = open("/dev/tty", O_RDWR);
    if (tty >= 0 || errno != ENXIO) fail(12, "/dev/tty without a terminal");
    slave = open(slave_name, O_RDWR);
    if (slave < 0) fail(10, "open slave");
    tty = open("/dev/tty", O_RDWR);
    if (tty < 0) fail(13, "/dev/tty after opening the slave");
    if (write(tty, "via-dev-tty\n", 12) != 12) fail(13, "write /dev/tty");
    return 0;
}

int main(void)
{
    char slave_name[64], buffer[256] = "";
    struct pollfd entry;
    size_t have = 0;
    int master, status;
    pid_t pid;

    alarm(20);
    master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0 ||
        ptsname_r(master, slave_name, sizeof(slave_name)) != 0)
        fail(10, "pty");
    pid = fork();
    if (pid < 0) fail(10, "fork");
    if (pid == 0) _exit(child(slave_name));

    entry.fd = master;
    entry.events = POLLIN;
    while (have < sizeof(buffer) - 1 && strstr(buffer, "via-dev-tty") == 0) {
        ssize_t n;
        buffer[have] = '\0';
        if (poll(&entry, 1, 5000) != 1) break;
        n = read(master, buffer + have, sizeof(buffer) - 1 - have);
        if (n <= 0) break;
        have += (size_t)n;
        buffer[have] = '\0';
    }
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        fprintf(stderr, "child status 0x%x\n", status);
        exit(WIFEXITED(status) ? WEXITSTATUS(status) : 14);
    }
    if (strstr(buffer, "via-dev-tty") == 0) fail(13, "master read");
    printf("pty-ctty ok\n");
    return 0;
}
