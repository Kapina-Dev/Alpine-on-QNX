/*
 * An X11 client handshake the way libxcb 1.17 makes it, against a fake X
 * server in a child process on loopback TCP (guest fixture, musl). Needs no
 * X server: it stands in for XSDL, where every libxcb client failed with
 * "unable to open display" (docs/FINDINGS.md, "X11 clients and poll revents").
 *
 * libxcb's _xcb_conn_wait treats any poll revents bit it didn't ask for as
 * an error and shuts the connection down, so the poll checks require exactly
 * the bits Linux reports: the ready events masked by the requested ones,
 * plus POLLERR/POLLHUP/POLLNVAL.
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(20) ends a hang with SIGALRM):
 *   10 setup failed (listen, fork, connect)
 *   11 socket(SOCK_CLOEXEC), TCP_NODELAY, SO_KEEPALIVE, getpeername gives
 *      the server's AF_INET address, F_SETFL O_NONBLOCK and F_SETFD
 *      FD_CLOEXEC read back
 *   12 poll(POLLIN|POLLOUT) on the connected socket, nothing to read:
 *      revents == POLLOUT exactly (no POLLWRNORM)
 *   13 poll(POLLWRNORM) gives POLLWRNORM exactly; poll(POLLOUT|POLLWRNORM)
 *      gives both
 *   14 writev of the 12-byte setup request writes 12
 *   15 poll(POLLIN), the reply waiting: revents == POLLIN exactly (no
 *      POLLRDNORM); poll(POLLRDNORM) gives POLLRDNORM exactly
 *   16 recvmsg with a msg_control buffer reads the whole setup reply; no
 *      MSG_TRUNC/MSG_CTRUNC, msg_controllen 0, success byte 1, protocol 11
 *   17 the server child exits 0
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define REPLY_SIZE 32

static void fail(int check, const char *what)
{
    fprintf(stderr, "x11-handshake check %d: %s (errno %d)\n", check, what,
        errno);
    exit(check);
}

/* Reads the setup request, then sends a success reply with no screens
   (the client only checks the header) and waits for the client's EOF. */
static int serve(int listener)
{
    uint8_t request[12], reply[REPLY_SIZE], junk[64];
    int client = accept(listener, 0, 0);
    size_t have = 0;
    ssize_t n;

    if (client < 0) return 1;
    while (have < sizeof(request)) {
        n = read(client, request + have, sizeof(request) - have);
        if (n <= 0) return 2;
        have += (size_t)n;
    }
    if (request[0] != 'l' || request[2] != 11) return 3;
    memset(reply, 0, sizeof(reply));
    reply[0] = 1;
    reply[2] = 11;
    reply[6] = (REPLY_SIZE - 8) / 4;
    if (write(client, reply, sizeof(reply)) != (ssize_t)sizeof(reply))
        return 4;
    while ((n = read(client, junk, sizeof(junk))) > 0) {}
    return 0;
}

static short poll_one(int fd, short events)
{
    struct pollfd entry = { fd, events, 0 };
    if (poll(&entry, 1, 5000) != 1) return -1;
    return entry.revents;
}

int main(void)
{
    struct sockaddr_in address, peer;
    socklen_t length = sizeof(address);
    uint8_t request[12] = { 'l', 0, 11, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    uint8_t reply[256];
    union { struct cmsghdr header; char buffer[CMSG_SPACE(16 * sizeof(int))]; }
        control;
    struct iovec vector[2];
    struct msghdr message;
    int listener, fd, on = 1, status;
    short revents;
    pid_t child;
    ssize_t n;

    alarm(20);
    listener = socket(AF_INET, SOCK_STREAM, 0);
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (listener < 0 ||
        bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 ||
        listen(listener, 1) != 0 ||
        getsockname(listener, (struct sockaddr *)&address, &length) != 0)
        fail(10, "listen");
    child = fork();
    if (child < 0) fail(10, "fork");
    if (child == 0) _exit(serve(listener));
    close(listener);

    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) fail(10, "socket");
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) != 0)
        fail(11, "setsockopt");
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0)
        fail(10, "connect");
    length = sizeof(peer);
    if (getpeername(fd, (struct sockaddr *)&peer, &length) != 0 ||
        length != sizeof(peer) || peer.sin_family != AF_INET ||
        peer.sin_port != address.sin_port ||
        peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
        fail(11, "getpeername");
    if (fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK) != 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 ||
        (fcntl(fd, F_GETFL, 0) & O_NONBLOCK) == 0 ||
        fcntl(fd, F_GETFD) != FD_CLOEXEC)
        fail(11, "fcntl");

    revents = poll_one(fd, POLLIN | POLLOUT);
    if (revents != POLLOUT) {
        fprintf(stderr, "revents 0x%x for POLLIN|POLLOUT\n", revents);
        fail(12, "unrequested poll bits");
    }
    revents = poll_one(fd, POLLWRNORM);
    if (revents != POLLWRNORM) {
        fprintf(stderr, "revents 0x%x for POLLWRNORM\n", revents);
        fail(13, "POLLWRNORM alone");
    }
    revents = poll_one(fd, POLLOUT | POLLWRNORM);
    if (revents != (POLLOUT | POLLWRNORM)) {
        fprintf(stderr, "revents 0x%x for POLLOUT|POLLWRNORM\n", revents);
        fail(13, "POLLOUT|POLLWRNORM");
    }

    vector[0].iov_base = request;
    vector[0].iov_len = 6;
    vector[1].iov_base = request + 6;
    vector[1].iov_len = 6;
    if (writev(fd, vector, 2) != (ssize_t)sizeof(request)) fail(14, "writev");

    revents = poll_one(fd, POLLIN);
    if (revents != POLLIN) {
        fprintf(stderr, "revents 0x%x for POLLIN\n", revents);
        fail(15, "unrequested poll bits");
    }
    revents = poll_one(fd, POLLRDNORM);
    if (revents != POLLRDNORM) {
        fprintf(stderr, "revents 0x%x for POLLRDNORM\n", revents);
        fail(15, "POLLRDNORM alone");
    }

    vector[0].iov_base = reply;
    vector[0].iov_len = sizeof(reply);
    memset(&message, 0, sizeof(message));
    message.msg_iov = vector;
    message.msg_iovlen = 1;
    message.msg_control = control.buffer;
    message.msg_controllen = sizeof(control.buffer);
    n = recvmsg(fd, &message, 0);
    if (n != REPLY_SIZE) {
        fprintf(stderr, "recvmsg returned %zd\n", n);
        fail(16, "recvmsg size");
    }
    if ((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 ||
        message.msg_controllen != 0 || reply[0] != 1 || reply[2] != 11) {
        fprintf(stderr, "flags 0x%x controllen %u byte0 %u major %u\n",
            message.msg_flags, (unsigned)message.msg_controllen, reply[0],
            reply[2]);
        fail(16, "recvmsg reply");
    }

    close(fd);
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        fprintf(stderr, "server status 0x%x\n", status);
        fail(17, "server");
    }
    printf("x11-handshake ok\n");
    return 0;
}
