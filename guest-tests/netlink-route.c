/*
 * AF_NETLINK / NETLINK_ROUTE links (Phase 5 part 4, task 2; guest fixture,
 * musl).  Run by scripts/run-network-smoke.sh, which compares the "if"
 * lines printed on stdout with phase5-net-probe --list (same format).
 *
 * The netlink structures are spelled out here: the fixture rootfs has no
 * linux-headers.
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(20) ends a hang):
 *   10 socket(AF_NETLINK, SOCK_RAW|SOCK_CLOEXEC, NETLINK_ROUTE) failed
 *   11 protocol 15 isn't EPROTONOSUPPORT, or SOCK_STREAM isn't
 *      ESOCKTNOSUPPORT
 *   12 getsockname before bind isn't family 16, pid 0, length 12
 *   13 bind(pid 0) failed, or getsockname's pid isn't getpid()
 *   14 a second socket's port id (after its first send) isn't negative
 *   15 bind with groups 1 isn't EOPNOTSUPP, or with another pid isn't
 *      EADDRINUSE
 *   16 sendto pid 7 isn't ECONNREFUSED
 *   17 RTM_NEWLINK isn't one NLMSG_ERROR -EPERM echoing seq and header
 *   18 a non-dump RTM_GETLINK isn't NLMSG_ERROR -EOPNOTSUPP
 *   19 an unknown type isn't -EOPNOTSUPP, or a truncated header isn't
 *      -EINVAL
 *   20 an RTM_GETLINK dump message isn't RTM_NEWLINK|NLM_F_MULTI with the
 *      request's seq and pid = the port id
 *   21 the dump doesn't end in NLMSG_DONE (payload int 0)
 *   22 indexes don't ascend, a link lacks IFLA_IFNAME, or no link has
 *      IFF_LOOPBACK
 *   23 an RTM_GETLINK dump with family AF_INET isn't NLMSG_DONE alone
 *   30 recvmsg with a 64-byte buffer doesn't return 64 with MSG_TRUNC
 *   31 recv with the MSG_TRUNC flag doesn't return the full length
 *   32 MSG_PEEK then recv don't return the same bytes
 *   33 an empty MSG_DONTWAIT recv, or one on a SOCK_NONBLOCK socket,
 *      isn't EAGAIN
 *   34 poll doesn't show POLLIN exactly while replies are queued, or
 *      POLLOUT always; select and epoll don't see the queued reply
 *   35 recvfrom's name isn't sockaddr_nl{16,0,0,0} of length 12
 *   36 socket options: SO_RCVBUF/NETLINK_EXT_ACK don't read back,
 *      NETLINK_ADD_MEMBERSHIP isn't EOPNOTSUPP, or an unknown option
 *      isn't ENOPROTOOPT
 *   37 write() of a request and read() of the reply don't work
 *   40 a fork child couldn't dump on the inherited socket
 *   41 dumps read with 4096-, 8192- and 32768-byte buffers differ, a
 *      message straddles two datagrams, a recv returns more than 4096
 *      bytes, or a dump whose aligned messages pass 4096 bytes came in
 *      fewer than ceil(total / 4096) datagrams.  (The Passport's 14 links
 *      fit one datagram, so the split itself only runs on a device with
 *      more interfaces.)
 *   42 two threads sharing a socket, 50 dumps each: a datagram didn't
 *      parse, or the NLMSG_DONE total isn't 100
 *   43 replies queued before a fork: the child's dump on the inherited
 *      socket fails or sees the parent's replies, or afterwards the parent
 *      doesn't see POLLIN or doesn't receive its own dump exactly once;
 *      in the child a dup'd number doesn't share the child's socket
 *   44 readv across three iovecs doesn't return the whole datagram
 *   45 writev of three requests (96 bytes over two iovecs) doesn't return
 *      96, or the three aren't all answered, in order
 *   50 an RTM_GETADDR dump (filter 0, 2 or 10) doesn't end in NLMSG_DONE,
 *      has a message that isn't RTM_NEWADDR|NLM_F_MULTI with the request's
 *      seq and pid, a family outside the filter (2 gives only family 2,
 *      10 only family 10), indexes that descend, IPv6 before IPv4 on one
 *      link, a family-0 dump that isn't the family-2 and family-10
 *      messages, or differs between buffer sizes; or a filter of 17 isn't
 *      NLMSG_DONE alone
 *   51 attribute order and sizes: IPv4 IFA_ADDRESS, IFA_LOCAL,
 *      [IFA_BROADCAST], IFA_LABEL; IPv6 IFA_ADDRESS, [IFA_LOCAL]; ifa_flags
 *      has IFA_F_PERMANENT, prefix <= 32 / 128
 *   52 an ifa_index matches no link of a link dump, or an IPv4 IFA_LABEL
 *      isn't that link's name
 *   53 a fe80::/10 address has non-zero bytes 2-3
 *   54 a non-dump RTM_GETADDR isn't -EOPNOTSUPP, or replies are left over
 *   60 an RTM_GETROUTE dump (filter 0, 2 or 10, request carrying an
 *      RTA_TABLE attribute) doesn't end in NLMSG_DONE, has a message that
 *      isn't RTM_NEWROUTE|NLM_F_MULTI with the request's seq and pid, a
 *      family outside the filter, or a filter of 1 isn't NLMSG_DONE alone
 *   61 an rtmsg isn't dst_len 0, table 254, protocol RTPROT_BOOT 3, scope 0,
 *      type RTN_UNICAST 1; or the attributes aren't RTA_TABLE 254,
 *      RTA_PRIORITY 0, [RTA_GATEWAY], RTA_OIF in that order
 *   62 more than one route per family, an RTA_OIF matching no link of a
 *      link dump, a gateway of the wrong size, or filter 0 isn't the
 *      family-2 and family-10 messages
 *   63 a non-dump RTM_GETROUTE isn't -EOPNOTSUPP, or replies are left over
 * The "addr" and "route" lines on stdout (phase5-net-probe --list's and
 * --routes' format, with the kernel's scope) are compared by the smoke.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif
#define NETLINK_ROUTE 0
#ifndef SOL_NETLINK
#define SOL_NETLINK 270
#endif
#define NETLINK_ADD_MEMBERSHIP 1
#define NETLINK_EXT_ACK 11

#define NLMSG_ERROR 2
#define NLMSG_DONE 3
#define RTM_NEWLINK 16
#define RTM_GETLINK 18
#define RTM_NEWADDR 20
#define RTM_GETADDR 22
#define RTM_NEWROUTE 24
#define RTM_GETROUTE 26
#define RTA_OIF 4
#define RTA_GATEWAY 5
#define RTA_PRIORITY 6
#define RTA_TABLE 15
#define IFA_ADDRESS 1
#define IFA_LOCAL 2
#define IFA_LABEL 3
#define IFA_BROADCAST 4
#define IFA_F_PERMANENT 0x80
#define NLM_F_REQUEST 1
#define NLM_F_MULTI 2
#define NLM_F_DUMP 0x300
#define IFLA_ADDRESS 1
#define IFLA_IFNAME 3
#define IFLA_MTU 4
#define IFF_LOOPBACK 0x8

#define NLA4(n) (((n) + 3u) & ~3u)

struct nl_addr {
    uint16_t family, pad;
    uint32_t pid, groups;
};

struct nl_header {
    uint32_t len;
    uint16_t type, flags;
    uint32_t seq, pid;
};

struct if_info {
    uint8_t family, pad;
    uint16_t type;
    int32_t index;
    uint32_t flags, change;
};

struct rt_attr {
    uint16_t len, type;
};

struct request {
    struct nl_header h;
    struct if_info i;
};

static const char *me = "netlink-route";

static int fail(int check)
{
    fprintf(stderr, "%s: check %d failed (errno %d)\n", me, check, errno);
    return check;
}

static int nl_socket(int flags)
{
    return socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | flags, NETLINK_ROUTE);
}

static int send_request(int fd, uint16_t type, uint16_t flags, uint32_t seq,
    uint8_t family)
{
    struct request r;
    memset(&r, 0, sizeof(r));
    r.h.len = sizeof(r);
    r.h.type = type;
    r.h.flags = flags;
    r.h.seq = seq;
    r.i.family = family;
    return send(fd, &r, sizeof(r), 0) == (ssize_t)sizeof(r) ? 0 : -1;
}

static int32_t port_of(int fd)
{
    struct nl_addr a;
    socklen_t length = sizeof(a);
    memset(&a, 0xff, sizeof(a));
    if (getsockname(fd, (struct sockaddr *)&a, &length) != 0 ||
            length != 12 || a.family != AF_NETLINK)
        return 1;
    return (int32_t)a.pid;
}

/* Every message in a datagram exactly fills it (no straddling).  Returns
   the message count, or -1. */
static int parse_datagram(const unsigned char *buffer, size_t length)
{
    size_t offset = 0;
    int count = 0;
    while (offset < length) {
        struct nl_header h;
        if (length - offset < sizeof(h)) return -1;
        memcpy(&h, buffer + offset, sizeof(h));
        if (h.len < sizeof(h) || h.len > length - offset) return -1;
        offset += NLA4(h.len);
        ++count;
    }
    return offset == length ? count : -1;
}

/* One NLMSG_ERROR reply: its error and the echoed header. */
static int read_error(int fd, int32_t *error, struct nl_header *echo,
    struct nl_header *outer)
{
    unsigned char buffer[256];
    ssize_t n = recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
    if (n != 36) return -1;
    memcpy(outer, buffer, sizeof(*outer));
    if (outer->type != NLMSG_ERROR || outer->len != 36) return -1;
    memcpy(error, buffer + 16, 4);
    memcpy(echo, buffer + 20, sizeof(*echo));
    return 0;
}

static int expect_error(int fd, uint16_t type, uint16_t flags, uint32_t seq,
    int32_t expected)
{
    int32_t error;
    struct nl_header echo, outer;
    if (send_request(fd, type, flags, seq, 0) != 0) return -1;
    if (read_error(fd, &error, &echo, &outer) != 0) return -1;
    if (error != expected || outer.seq != seq || echo.seq != seq ||
            echo.type != type || echo.flags != flags ||
            echo.len != sizeof(struct request))
        return -1;
    if (recv(fd, &error, sizeof(error), MSG_DONTWAIT) != -1 ||
            errno != EAGAIN)
        return -1;
    return 0;
}

struct link_line {
    char text[160];
    int32_t index;
    uint32_t flags;
    int has_name;
};

#define MAX_LINKS 256

struct dump {
    struct link_line links[MAX_LINKS];
    int count;
    int done;
    /* (type, flags, len, index) per message, for comparing dumps. */
    uint32_t shape[MAX_LINKS + 1][4];
    int bad_header;
    int bad_parse;
    int datagrams;
    size_t total_bytes;
    int oversize;
};

static void describe(struct link_line *line, const unsigned char *message,
    uint32_t length)
{
    struct if_info info;
    char name[32] = "?", mac[16] = "-";
    uint32_t mtu = 0, offset = sizeof(struct nl_header) + sizeof(info);
    memcpy(&info, message + sizeof(struct nl_header), sizeof(info));
    line->index = info.index;
    line->flags = info.flags;
    line->has_name = 0;
    while (offset + sizeof(struct rt_attr) <= length) {
        struct rt_attr a;
        const unsigned char *data = message + offset + sizeof(a);
        memcpy(&a, message + offset, sizeof(a));
        if (a.len < sizeof(a) || a.len > length - offset) break;
        if (a.type == IFLA_IFNAME && a.len > sizeof(a)) {
            size_t n = a.len - sizeof(a);
            if (n >= sizeof(name)) n = sizeof(name) - 1;
            memcpy(name, data, n);
            name[n] = '\0';
            line->has_name = 1;
        } else if (a.type == IFLA_MTU && a.len == 8) {
            memcpy(&mtu, data, 4);
        } else if (a.type == IFLA_ADDRESS && a.len == 10) {
            snprintf(mac, sizeof(mac), "%02x%02x%02x%02x%02x%02x", data[0],
                data[1], data[2], data[3], data[4], data[5]);
        }
        offset += NLA4(a.len);
    }
    snprintf(line->text, sizeof(line->text),
        "if name=%s index=%d flags=%x type=%d mac=%s mtu=%lu", name,
        (int)info.index, (unsigned)info.flags, (int)info.type, mac,
        (unsigned long)mtu);
}

/* Reads one dump's replies with the given buffer size.  0, or -1 when a
   recv failed. */
static int read_dump(int fd, uint32_t seq, int32_t port, size_t size,
    struct dump *d)
{
    unsigned char *buffer = malloc(size);
    memset(d, 0, sizeof(*d));
    if (buffer == 0) return -1;
    while (!d->done) {
        ssize_t n = recv(fd, buffer, size, 0);
        size_t offset = 0;
        if (n <= 0) { free(buffer); return -1; }
        d->datagrams++;
        d->total_bytes += (size_t)n;
        if (n > 4096) d->oversize = 1;
        if (parse_datagram(buffer, (size_t)n) < 0) {
            d->bad_parse = 1;
            break;
        }
        while (offset < (size_t)n) {
            struct nl_header h;
            memcpy(&h, buffer + offset, sizeof(h));
            if (h.seq != seq || h.pid != (uint32_t)port) d->bad_header = 1;
            if (h.type == NLMSG_DONE) {
                int32_t value = -1;
                if (h.len >= 20) memcpy(&value, buffer + offset + 16, 4);
                d->done = value == 0 ? 1 : -1;
                if (offset + NLA4(h.len) != (size_t)n) d->bad_parse = 1;
            } else if (h.type != RTM_NEWLINK ||
                    (h.flags & NLM_F_MULTI) == 0 ||
                    h.len < sizeof(h) + sizeof(struct if_info) ||
                    d->count == MAX_LINKS) {
                d->bad_header = 1;
            } else {
                describe(&d->links[d->count], buffer + offset, h.len);
                d->shape[d->count][3] = (uint32_t)d->links[d->count].index;
            }
            if (d->count <= MAX_LINKS) {
                d->shape[d->count][0] = h.type;
                d->shape[d->count][1] = h.flags;
                d->shape[d->count][2] = h.type == NLMSG_DONE ? h.len : 0;
            }
            if (h.type == RTM_NEWLINK) d->count++;
            offset += NLA4(h.len);
        }
    }
    free(buffer);
    return 0;
}

static int dump_links(int fd, uint32_t seq, size_t size, struct dump *d)
{
    if (send_request(fd, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, seq, 0) != 0)
        return -1;
    return read_dump(fd, seq, port_of(fd), size, d);
}

static int pending(int fd)
{
    struct pollfd p = { fd, POLLIN | POLLOUT, 0 };
    if (poll(&p, 1, 0) < 0 || (p.revents & POLLOUT) == 0) return -1;
    return (p.revents & POLLIN) != 0;
}

static int drain(int fd)
{
    unsigned char buffer[8192];
    while (recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT) > 0) {}
    return errno == EAGAIN ? 0 : -1;
}

struct shared_run {
    int fd;
    volatile int done_total;
    volatile int bad;
};

static void *dump_thread(void *argument)
{
    struct shared_run *run = argument;
    unsigned char buffer[8192];
    int i;
    for (i = 0; i < 50; ++i) {
        int seen = 0;
        if (send_request(run->fd, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP,
                1000 + i, 0) != 0) {
            run->bad = 1;
            return 0;
        }
        while (!seen) {
            ssize_t n = recv(run->fd, buffer, sizeof(buffer), 0);
            size_t offset = 0;
            if (n <= 0 || parse_datagram(buffer, (size_t)n) < 0) {
                run->bad = 1;
                return 0;
            }
            while (offset < (size_t)n) {
                struct nl_header h;
                memcpy(&h, buffer + offset, sizeof(h));
                if (h.type == NLMSG_DONE) {
                    __sync_fetch_and_add(&run->done_total, 1);
                    seen = 1;
                } else if (h.type != RTM_NEWLINK) {
                    run->bad = 1;
                }
                offset += NLA4(h.len);
            }
        }
    }
    return 0;
}

/* ---- RTM_GETADDR ---- */

struct addr_entry {
    uint8_t family, prefix, flags, scope;
    int32_t index;
    int order[6], orders;
    unsigned char address[16], local[16], broadcast[16];
    int has_local, has_broadcast, has_label, bad;
    char label[32];
};

#define MAX_ADDRS 256

struct adump {
    struct addr_entry e[MAX_ADDRS];
    int count, done, bad_header, bad_parse;
};

static void describe_addr(struct addr_entry *a, const unsigned char *message,
    uint32_t length)
{
    uint32_t offset = sizeof(struct nl_header) + 8;
    memset(a, 0, sizeof(*a));
    a->family = message[16];
    a->prefix = message[17];
    a->flags = message[18];
    a->scope = message[19];
    memcpy(&a->index, message + 20, 4);
    while (offset + sizeof(struct rt_attr) <= length) {
        struct rt_attr r;
        const unsigned char *data = message + offset + sizeof(r);
        size_t n;
        memcpy(&r, message + offset, sizeof(r));
        if (r.len < sizeof(r) || r.len > length - offset) {
            a->bad = 1;
            break;
        }
        n = r.len - sizeof(r);
        if (a->orders < 6) a->order[a->orders++] = r.type;
        if (r.type == IFA_LABEL) {
            if (n == 0 || n >= sizeof(a->label)) {
                a->bad = 1;
            } else {
                memcpy(a->label, data, n);
                a->label[n] = '\0';
                a->has_label = 1;
            }
        } else if (r.type == IFA_ADDRESS || r.type == IFA_LOCAL ||
                r.type == IFA_BROADCAST) {
            unsigned char *to = r.type == IFA_ADDRESS ? a->address :
                r.type == IFA_LOCAL ? a->local : a->broadcast;
            if (n != (a->family == AF_INET ? 4u : 16u)) a->bad = 1;
            else memcpy(to, data, n);
            if (r.type == IFA_LOCAL) a->has_local = 1;
            if (r.type == IFA_BROADCAST) a->has_broadcast = 1;
        } else {
            a->bad = 1;
        }
        offset += NLA4(r.len);
    }
}

static int read_addr_dump(int fd, uint32_t seq, int32_t port, size_t size,
    struct adump *d)
{
    unsigned char *buffer = malloc(size);
    memset(d, 0, sizeof(*d));
    if (buffer == 0) return -1;
    while (!d->done) {
        ssize_t n = recv(fd, buffer, size, 0);
        size_t offset = 0;
        if (n <= 0) {
            free(buffer);
            return -1;
        }
        if (parse_datagram(buffer, (size_t)n) < 0) {
            d->bad_parse = 1;
            break;
        }
        while (offset < (size_t)n) {
            struct nl_header h;
            memcpy(&h, buffer + offset, sizeof(h));
            if (h.seq != seq || h.pid != (uint32_t)port) d->bad_header = 1;
            if (h.type == NLMSG_DONE) {
                int32_t value = -1;
                if (h.len >= 20) memcpy(&value, buffer + offset + 16, 4);
                d->done = value == 0 ? 1 : -1;
            } else if (h.type == NLMSG_ERROR) {
                d->bad_header = 1;
                d->done = -1;
            } else if (h.type != RTM_NEWADDR ||
                    (h.flags & NLM_F_MULTI) == 0 ||
                    h.len < sizeof(h) + 8 || d->count == MAX_ADDRS) {
                d->bad_header = 1;
            } else {
                describe_addr(&d->e[d->count++], buffer + offset, h.len);
            }
            offset += NLA4(h.len);
        }
    }
    free(buffer);
    return 0;
}

static int dump_addrs(int fd, uint32_t seq, uint8_t family, size_t size,
    struct adump *d)
{
    if (send_request(fd, RTM_GETADDR, NLM_F_REQUEST | NLM_F_DUMP, seq, family)
            != 0)
        return -1;
    return read_addr_dump(fd, seq, port_of(fd), size, d);
}

/* One probe-format "addr" line. */
static void print_addr_line(const struct addr_entry *a, const char *name)
{
    char x[64], y[64], z[64];
    int v4 = a->family == AF_INET;
    const unsigned char *local = a->has_local ? a->local : a->address;
    const char *peer = "-", *brd = "-";
    if (a->has_local && memcmp(a->local, a->address, v4 ? 4 : 16) != 0)
        peer = inet_ntop(a->family, a->address, y, sizeof(y));
    if (a->has_broadcast) brd = inet_ntop(a->family, a->broadcast, z, sizeof(z));
    printf("addr name=%s family=%d addr=%s prefix=%d scope=%d peer=%s "
        "brd=%s\n", name, v4 ? 4 : 6,
        inet_ntop(a->family, local, x, sizeof(x)), (int)a->prefix,
        (int)a->scope, peer, brd);
}

/* The name of the link with this index in a link dump, or 0. */
static const char *link_name(const struct dump *links, int32_t index,
    char *copy, size_t size)
{
    int k;
    for (k = 0; k < links->count; ++k)
        if (links->links[k].index == index) {
            const char *name = strstr(links->links[k].text, "name=") + 5;
            size_t n = strcspn(name, " ");
            if (n >= size) n = size - 1;
            memcpy(copy, name, n);
            copy[n] = '\0';
            return copy;
        }
    return 0;
}

static int is_link_local(const unsigned char *x)
{
    return x[0] == 0xfe && (x[1] & 0xc0) == 0x80;
}

/* The checks 50-54.  Returns 0 or the failing check. */
static int addr_check(int fd, struct dump *links)
{
    static struct adump all, v4, v6, other, again;
    int i, k, v4_next = 0, v6_next = 0, v6_seen = 0, last_index = 0;
    static const unsigned buffer_sizes[3] = { 4096, 8192, 32768 };
    const uint32_t seq = 200;

    /* the three filters */
    if (dump_addrs(fd, seq, 0, 8192, &all) != 0 ||
            dump_addrs(fd, seq + 1, 2, 8192, &v4) != 0 ||
            dump_addrs(fd, seq + 2, 10, 8192, &v6) != 0)
        return 50;
    if (all.done != 1 || v4.done != 1 || v6.done != 1 || all.bad_header ||
            v4.bad_header || v6.bad_header || all.bad_parse || v4.bad_parse ||
            v6.bad_parse || all.count != v4.count + v6.count)
        return 50;
    for (i = 0; i < v4.count; ++i)
        if (v4.e[i].family != AF_INET) return 50;
    for (i = 0; i < v6.count; ++i)
        if (v6.e[i].family != AF_INET6) return 50;
    for (i = 0; i < all.count; ++i) {
        const struct addr_entry *a = &all.e[i];
        if (a->index < last_index) return 50;
        if (a->index != last_index) {
            v6_seen = 0;
            last_index = a->index;
        }
        if (a->family == AF_INET6) {
            v6_seen = 1;
            if (v6_next >= v6.count ||
                    memcmp(a, &v6.e[v6_next++], sizeof(*a)) != 0)
                return 50;
        } else if (a->family == AF_INET && !v6_seen) {
            if (v4_next >= v4.count ||
                    memcmp(a, &v4.e[v4_next++], sizeof(*a)) != 0)
                return 50;
        } else {
            return 50;
        }
    }
    /* the same dump with each buffer size */
    for (k = 0; k < 3; ++k) {
        if (dump_addrs(fd, seq + 3 + k, 0, buffer_sizes[k], &again) != 0 ||
                again.done != 1 || again.bad_header || again.bad_parse ||
                again.count != all.count)
            return 50;
        for (i = 0; i < all.count; ++i)
            if (memcmp(&again.e[i], &all.e[i], sizeof(again.e[i])) != 0)
                return 50;
    }
    if (dump_addrs(fd, seq + 8, 17, 8192, &other) != 0 || other.done != 1 ||
            other.count != 0 || other.bad_header)
        return 50;

    /* attribute order and sizes */
    for (i = 0; i < all.count; ++i) {
        const struct addr_entry *a = &all.e[i];
        if (a->bad || (a->flags & IFA_F_PERMANENT) == 0) return 51;
        if (a->family == AF_INET) {
            int want[4] = { IFA_ADDRESS, IFA_LOCAL, 0, 0 }, n = 2;
            if (a->has_broadcast) want[n++] = IFA_BROADCAST;
            want[n++] = IFA_LABEL;
            if (!a->has_local || !a->has_label || a->orders != n ||
                    memcmp(a->order, want, n * sizeof(int)) != 0 ||
                    a->prefix > 32)
                return 51;
        } else {
            int want[2] = { IFA_ADDRESS, IFA_LOCAL };
            int n = a->has_local ? 2 : 1;
            if (a->orders != n || memcmp(a->order, want, n * sizeof(int)) != 0 ||
                    a->has_broadcast || a->has_label || a->prefix > 128)
                return 51;
        }
    }
    /* indexes, labels, scope ids */
    for (i = 0; i < all.count; ++i) {
        const struct addr_entry *a = &all.e[i];
        char name[32];
        if (link_name(links, a->index, name, sizeof(name)) == 0) return 52;
        if (a->family == AF_INET && strcmp(a->label, name) != 0) return 52;
        if (a->family == AF_INET6) {
            if (is_link_local(a->address) &&
                    (a->address[2] != 0 || a->address[3] != 0))
                return 53;
            if (a->has_local && is_link_local(a->local) &&
                    (a->local[2] != 0 || a->local[3] != 0))
                return 53;
        }
    }
    /* a non-dump request */
    {
        int32_t error;
        struct nl_header echo, outer;
        if (send_request(fd, RTM_GETADDR, NLM_F_REQUEST, 300, 0) != 0 ||
                read_error(fd, &error, &echo, &outer) != 0 ||
                error != -EOPNOTSUPP || outer.seq != 300)
            return 54;
    }
    for (i = 0; i < all.count; ++i) {
        char name[32];
        if (link_name(links, all.e[i].index, name, sizeof(name)) != 0)
            print_addr_line(&all.e[i], name);
    }
    return 0;
}

/* ---- RTM_GETROUTE (checks 60-64) ---- */

struct route_entry {
    uint8_t family, dst_len, table, protocol, scope, type;
    int has_gateway, has_oif, order_ok;
    unsigned char gateway[16];
    int32_t oif;
};

struct route_dump {
    int count, done, bad_header, bad_parse;
    /* A NLMSG_DONE that is not the lone 20-byte message of the last
       datagram (Ruling 7: fastfetch reads again after the routes). */
    int bad_done;
    struct route_entry e[8];
};

struct route_request {
    struct nl_header h;
    uint8_t family, dst_len, src_len, tos, table, protocol, scope, type;
    uint32_t flags;
    struct rt_attr a;
    uint32_t table_id;
};

static int send_route_request(int fd, uint16_t flags, uint32_t seq,
    uint8_t family)
{
    struct route_request r;
    memset(&r, 0, sizeof(r));
    r.h.len = sizeof(r);
    r.h.type = RTM_GETROUTE;
    r.h.flags = flags;
    r.h.seq = seq;
    r.family = family;
    r.a.len = 8;
    r.a.type = RTA_TABLE;
    r.table_id = 254;
    return send(fd, &r, sizeof(r), 0) == (ssize_t)sizeof(r) ? 0 : -1;
}

/* Attribute order: RTA_TABLE 254, RTA_PRIORITY 0, [RTA_GATEWAY], RTA_OIF. */
static void describe_route(struct route_entry *e, const unsigned char *m,
    size_t length)
{
    size_t at = 16 + 12;
    int stage = 0;
    memset(e, 0, sizeof(*e));
    e->family = m[16];
    e->dst_len = m[17];
    e->table = m[20];
    e->protocol = m[21];
    e->scope = m[22];
    e->type = m[23];
    e->order_ok = 1;
    while (at + 4 <= length) {
        struct rt_attr a;
        uint32_t value = 0;
        size_t payload;
        memcpy(&a, m + at, 4);
        if (a.len < 4 || at + a.len > length) {
            e->order_ok = 0;
            break;
        }
        payload = a.len - 4;
        if (payload == 4) memcpy(&value, m + at + 4, 4);
        if (a.type == RTA_TABLE && stage == 0 && payload == 4 && value == 254)
            stage = 1;
        else if (a.type == RTA_PRIORITY && stage == 1 && payload == 4 &&
                value == 0)
            stage = 2;
        else if (a.type == RTA_GATEWAY && stage == 2 &&
                payload == (e->family == AF_INET ? 4u : 16u)) {
            memcpy(e->gateway, m + at + 4, payload);
            e->has_gateway = 1;
            stage = 3;
        } else if (a.type == RTA_OIF && stage >= 2 && stage <= 3 &&
                payload == 4) {
            memcpy(&e->oif, m + at + 4, 4);
            e->has_oif = 1;
            stage = 4;
        } else {
            e->order_ok = 0;
        }
        at += NLA4(a.len);
    }
    if (stage != 4) e->order_ok = 0;
}

static int read_route_dump(int fd, uint32_t seq, int32_t port,
    struct route_dump *d)
{
    static unsigned char buffer[32768];
    memset(d, 0, sizeof(*d));
    while (!d->done) {
        ssize_t n = recv(fd, buffer, sizeof(buffer), 0);
        size_t offset = 0;
        if (n <= 0) return -1;
        if (parse_datagram(buffer, (size_t)n) < 0) {
            d->bad_parse = 1;
            break;
        }
        while (offset < (size_t)n) {
            struct nl_header h;
            memcpy(&h, buffer + offset, sizeof(h));
            if (h.seq != seq || h.pid != (uint32_t)port) d->bad_header = 1;
            if (h.type == NLMSG_DONE) {
                int32_t value = -1;
                if (n != 20 || offset != 0 || h.len != 20) d->bad_done = 1;
                if (h.len >= 20) memcpy(&value, buffer + offset + 16, 4);
                d->done = value == 0 ? 1 : -1;
            } else if (h.type != RTM_NEWROUTE ||
                    (h.flags & NLM_F_MULTI) == 0 || h.len < 16 + 12 ||
                    d->count == 8) {
                d->bad_header = 1;
                d->done = -1;
            } else {
                describe_route(&d->e[d->count++], buffer + offset, h.len);
            }
            offset += NLA4(h.len);
        }
    }
    return 0;
}

static int dump_routes(int fd, uint32_t seq, uint8_t family,
    struct route_dump *d)
{
    if (send_route_request(fd, NLM_F_REQUEST | NLM_F_DUMP, seq, family) != 0)
        return -1;
    return read_route_dump(fd, seq, port_of(fd), d);
}

static void print_route_line(const struct route_entry *e, const char *name)
{
    char x[64];
    printf("route family=%d gateway=%s ifname=%s\n",
        e->family == AF_INET ? 4 : 6,
        e->has_gateway ? inet_ntop(e->family, e->gateway, x, sizeof(x)) : "-",
        name);
}

/* The checks 60-64.  Returns 0 or the failing check. */
static int route_check(int fd, struct dump *links)
{
    static struct route_dump all, v4, v6, other;
    int i;
    if (dump_routes(fd, 400, 0, &all) != 0 || dump_routes(fd, 401, 2, &v4) != 0 ||
            dump_routes(fd, 402, 10, &v6) != 0 ||
            dump_routes(fd, 403, 1, &other) != 0)
        return 60;
    if (all.done != 1 || v4.done != 1 || v6.done != 1 || other.done != 1 ||
            all.bad_header || v4.bad_header || v6.bad_header ||
            other.bad_header || all.bad_parse || v4.bad_parse ||
            v6.bad_parse || other.bad_parse || other.count != 0)
        return 60;
    if (all.bad_done || v4.bad_done || v6.bad_done || other.bad_done)
        return 64;
    for (i = 0; i < v4.count; ++i) if (v4.e[i].family != AF_INET) return 60;
    for (i = 0; i < v6.count; ++i) if (v6.e[i].family != AF_INET6) return 60;
    if (all.count != v4.count + v6.count) return 62;
    for (i = 0; i < all.count; ++i) {
        const struct route_entry *e = &all.e[i];
        const struct route_entry *w = i < v4.count ? &v4.e[i] : &v6.e[i - v4.count];
        if (e->dst_len != 0 || e->table != 254 || e->protocol != 3 ||
                e->scope != 0 || e->type != 1)
            return 61;
        if (!e->order_ok) return 61;
        if (e->family != w->family || e->oif != w->oif ||
                e->has_gateway != w->has_gateway ||
                memcmp(e->gateway, w->gateway, 16) != 0)
            return 62;
    }
    if (v4.count > 1 || v6.count > 1) return 62;
    for (i = 0; i < all.count; ++i) {
        char name[32];
        if (link_name(links, all.e[i].oif, name, sizeof(name)) == 0) return 62;
        print_route_line(&all.e[i], name);
    }
    {
        int32_t error;
        struct nl_header echo, outer;
        if (send_route_request(fd, NLM_F_REQUEST, 404, 0) != 0 ||
                read_error(fd, &error, &echo, &outer) != 0 ||
                error != -EOPNOTSUPP || outer.seq != 404)
            return 63;
    }
    return 0;
}

static int same_shape(const struct dump *a, const struct dump *b)
{
    return a->count == b->count &&
        memcmp(a->shape, b->shape, sizeof(a->shape)) == 0;
}

int main(void)
{
    struct nl_addr address;
    socklen_t length;
    struct dump *d = calloc(3, sizeof(struct dump));
    int fd, second, i, loopback = 0;
    int32_t port;

    alarm(20);
    setvbuf(stdout, 0, _IOLBF, 0);
    if (d == 0) return fail(10);

    /* socket, bind, getsockname */
    fd = nl_socket(0);
    if (fd < 0) return fail(10);
    if (socket(AF_NETLINK, SOCK_RAW, 15) != -1 || errno != EPROTONOSUPPORT)
        return fail(11);
    if (socket(AF_NETLINK, SOCK_STREAM, NETLINK_ROUTE) != -1 ||
            errno != ESOCKTNOSUPPORT)
        return fail(11);
    memset(&address, 0xff, sizeof(address));
    length = sizeof(address);
    if (getsockname(fd, (struct sockaddr *)&address, &length) != 0 ||
            length != 12 || address.family != AF_NETLINK || address.pid != 0)
        return fail(12);
    memset(&address, 0, sizeof(address));
    address.family = AF_NETLINK;
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0)
        return fail(13);
    port = port_of(fd);
    if (port != (int32_t)getpid()) return fail(13);
    second = nl_socket(0);
    if (second < 0 || port_of(second) != 0) return fail(14);
    if (send_request(second, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 1, 0)
            != 0 || port_of(second) >= 0)
        return fail(14);
    if (drain(second) != 0) return fail(14);
    address.groups = 1;
    if (bind(second, (struct sockaddr *)&address, sizeof(address)) != -1 ||
            errno != EOPNOTSUPP)
        return fail(15);
    address.groups = 0;
    address.pid = 12345;
    if (bind(second, (struct sockaddr *)&address, sizeof(address)) != -1 ||
            errno != EADDRINUSE)
        return fail(15);

    /* pinned errors */
    {
        struct request r;
        memset(&r, 0, sizeof(r));
        r.h.len = sizeof(r);
        r.h.type = RTM_GETLINK;
        r.h.flags = NLM_F_REQUEST | NLM_F_DUMP;
        address.pid = 7;
        if (sendto(fd, &r, sizeof(r), 0, (struct sockaddr *)&address,
                sizeof(address)) != -1 || errno != ECONNREFUSED)
            return fail(16);
        address.pid = 0;
    }
    if (expect_error(fd, RTM_NEWLINK, NLM_F_REQUEST, 77, -EPERM) != 0)
        return fail(17);
    if (expect_error(fd, RTM_GETLINK, NLM_F_REQUEST, 78, -EOPNOTSUPP) != 0)
        return fail(18);
    if (expect_error(fd, 200, NLM_F_REQUEST | NLM_F_DUMP, 79, -EOPNOTSUPP)
            != 0)
        return fail(19);
    {
        struct nl_header h = { 8, RTM_GETLINK, NLM_F_REQUEST, 80, 0 };
        int32_t error;
        struct nl_header echo, outer;
        if (send(fd, &h, sizeof(h), 0) != (ssize_t)sizeof(h) ||
                read_error(fd, &error, &echo, &outer) != 0 ||
                error != -EINVAL)
            return fail(19);
    }

    /* the dump */
    if (dump_links(fd, 42, 8192, &d[0]) != 0) return fail(20);
    if (d[0].bad_header || d[0].bad_parse) return fail(20);
    if (d[0].done != 1) return fail(21);
    for (i = 0; i < d[0].count; ++i) {
        if (!d[0].links[i].has_name ||
                (i > 0 && d[0].links[i].index <= d[0].links[i - 1].index))
            return fail(22);
        if (d[0].links[i].flags & IFF_LOOPBACK) loopback = 1;
    }
    if (d[0].count == 0 || !loopback) return fail(22);
    for (i = 0; i < d[0].count; ++i) printf("%s\n", d[0].links[i].text);
    if (send_request(fd, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 43, 2) != 0 ||
            read_dump(fd, 43, port, 8192, &d[1]) != 0 || d[1].count != 0 ||
            d[1].done != 1 || d[1].bad_header || d[1].bad_parse)
        return fail(23);

    /* datagrams */
    {
        unsigned char small[64], peek[8192], full[8192];
        struct iovec v = { small, sizeof(small) };
        struct msghdr m;
        ssize_t n, whole;
        if (send_request(fd, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 50, 0)
                != 0)
            return fail(30);
        memset(&m, 0, sizeof(m));
        m.msg_iov = &v;
        m.msg_iovlen = 1;
        n = recvmsg(fd, &m, 0);
        if (n != 64 || (m.msg_flags & MSG_TRUNC) == 0) return fail(30);
        if (drain(fd) != 0) return fail(30);

        if (send_request(fd, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 51, 0)
                != 0)
            return fail(31);
        whole = recv(fd, peek, sizeof(peek), MSG_PEEK);
        n = recv(fd, small, sizeof(small), MSG_TRUNC);
        if (whole <= 64 || n != whole) return fail(31);
        if (drain(fd) != 0) return fail(31);

        if (send_request(fd, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 52, 0)
                != 0)
            return fail(32);
        whole = recv(fd, peek, sizeof(peek), MSG_PEEK);
        n = recv(fd, full, sizeof(full), 0);
        if (whole <= 0 || n != whole || memcmp(peek, full, (size_t)n) != 0)
            return fail(32);
        if (drain(fd) != 0) return fail(32);

        if (recv(fd, full, sizeof(full), MSG_DONTWAIT) != -1 ||
                errno != EAGAIN)
            return fail(33);
        {
            int nb = nl_socket(SOCK_NONBLOCK);
            if (nb < 0 || recv(nb, full, sizeof(full), 0) != -1 ||
                    errno != EAGAIN)
                return fail(33);
            close(nb);
        }

        if (pending(fd) != 0) return fail(34);
        if (send_request(fd, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 53, 0)
                != 0 || pending(fd) != 1)
            return fail(34);
        {
            fd_set readable;
            struct timeval zero = { 0, 0 };
            struct epoll_event event, got;
            int ep = epoll_create1(EPOLL_CLOEXEC);
            FD_ZERO(&readable);
            FD_SET(fd, &readable);
            if (select(fd + 1, &readable, 0, 0, &zero) != 1 ||
                    !FD_ISSET(fd, &readable))
                return fail(34);
            memset(&event, 0, sizeof(event));
            event.events = EPOLLIN;
            event.data.fd = fd;
            if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event) != 0 ||
                    epoll_wait(ep, &got, 1, 0) != 1 ||
                    (got.events & EPOLLIN) == 0)
                return fail(34);
            if (drain(fd) != 0 || pending(fd) != 0 ||
                    epoll_wait(ep, &got, 1, 0) != 0)
                return fail(34);
            close(ep);
        }

        {
            struct nl_addr from;
            socklen_t from_length = sizeof(from) + 4;
            memset(&from, 0xff, sizeof(from));
            if (send_request(fd, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 54,
                    0) != 0 ||
                    recvfrom(fd, full, sizeof(full), 0,
                        (struct sockaddr *)&from, &from_length) <= 0 ||
                    from_length != 12 || from.family != AF_NETLINK ||
                    from.pad != 0 || from.pid != 0 || from.groups != 0)
                return fail(35);
            if (drain(fd) != 0) return fail(35);
        }
    }

    /* socket options */
    {
        int value = 65536, out = 0, one = 1;
        socklen_t out_length = sizeof(out);
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &value, sizeof(value)) != 0 ||
                getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &out, &out_length) != 0 ||
                out != value || out_length != sizeof(out))
            return fail(36);
        out = 0;
        if (setsockopt(fd, SOL_NETLINK, NETLINK_EXT_ACK, &one, sizeof(one))
                != 0 ||
                getsockopt(fd, SOL_NETLINK, NETLINK_EXT_ACK, &out,
                    &out_length) != 0 || out != 1)
            return fail(36);
        if (setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &one,
                sizeof(one)) != -1 || errno != EOPNOTSUPP)
            return fail(36);
        if (setsockopt(fd, SOL_NETLINK, 99, &one, sizeof(one)) != -1 ||
                errno != ENOPROTOOPT)
            return fail(36);
    }

    /* write / read */
    {
        struct request r;
        unsigned char buffer[8192];
        struct nl_header h;
        ssize_t n;
        memset(&r, 0, sizeof(r));
        r.h.len = sizeof(r);
        r.h.type = RTM_GETLINK;
        r.h.flags = NLM_F_REQUEST | NLM_F_DUMP;
        r.h.seq = 60;
        if (write(fd, &r, sizeof(r)) != (ssize_t)sizeof(r)) return fail(37);
        n = read(fd, buffer, sizeof(buffer));
        if (n < (ssize_t)sizeof(h)) return fail(37);
        memcpy(&h, buffer, sizeof(h));
        if (h.seq != 60 || h.type != RTM_NEWLINK) return fail(37);
        if (drain(fd) != 0) return fail(37);
    }

    /* fork */
    {
        pid_t child = fork();
        int status;
        if (child < 0) return fail(40);
        if (child == 0) {
            struct dump *c = &d[2];
            if (dump_links(fd, 70, 8192, c) != 0 || c->done != 1 ||
                    c->bad_parse || c->count != d[0].count)
                _exit(1);
            _exit(0);
        }
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
                WEXITSTATUS(status) != 0)
            return fail(40);
    }

    /* buffer sizes */
    {
        static const size_t sizes[3] = { 4096, 8192, 32768 };
        for (i = 0; i < 3; ++i)
            if (dump_links(fd, 90, sizes[i], &d[i]) != 0 || d[i].done != 1 ||
                    d[i].bad_parse || d[i].bad_header || d[i].oversize ||
                    (size_t)d[i].datagrams < (d[i].total_bytes + 4095) / 4096)
                return fail(41);
        if (!same_shape(&d[0], &d[1]) || !same_shape(&d[0], &d[2]))
            return fail(41);
    }

    /* two threads */
    {
        struct shared_run run = { fd, 0, 0 };
        pthread_t a, b;
        if (pthread_create(&a, 0, dump_thread, &run) != 0 ||
                pthread_create(&b, 0, dump_thread, &run) != 0)
            return fail(42);
        pthread_join(a, 0);
        pthread_join(b, 0);
        if (run.bad || run.done_total != 100 || pending(fd) != 0)
            return fail(42);
    }

    /* replies queued across a fork */
    {
        pid_t child;
        int status, twin = dup(fd);
        unsigned char spare[8192];
        if (twin < 0 ||
                send_request(fd, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 100, 0)
                != 0 || pending(fd) != 1 || pending(twin) != 1)
            return fail(43);
        child = fork();
        if (child < 0) return fail(43);
        if (child == 0) {
            struct dump *c = &d[2];
            if (pending(fd) != 0 || dump_links(fd, 101, 8192, c) != 0 ||
                    c->done != 1 || c->bad_parse || c->bad_header ||
                    c->count != d[0].count || pending(fd) != 0)
                _exit(1);
            /* A dup'd number shares the child's socket. */
            if (send_request(twin, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP,
                    103, 0) != 0 || pending(fd) != 1 ||
                    read_dump(fd, 103, port, 8192, c) != 0 || c->done != 1 ||
                    pending(twin) != 0)
                _exit(2);
            _exit(0);
        }
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
                WEXITSTATUS(status) != 0)
            return fail(43);
        if (pending(fd) != 1 || read_dump(fd, 100, port, 8192, &d[1]) != 0 ||
                d[1].done != 1 || d[1].bad_header || d[1].bad_parse ||
                d[1].count != d[0].count || pending(fd) != 0 ||
                recv(fd, spare, sizeof(spare), MSG_DONTWAIT) != -1 ||
                errno != EAGAIN)
            return fail(43);
        close(twin);
        /* The channel still works after the fork. */
        if (send_request(fd, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 102, 0)
                != 0 || pending(fd) != 1 || drain(fd) != 0 || pending(fd) != 0)
            return fail(43);
    }

    /* readv */
    {
        unsigned char peek[8192], a[100], b[100], c[8000];
        struct iovec v[3] = { { a, sizeof(a) }, { b, sizeof(b) },
            { c, sizeof(c) } };
        ssize_t whole, n;
        if (send_request(fd, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 110, 0)
                != 0)
            return fail(44);
        whole = recv(fd, peek, sizeof(peek), MSG_PEEK);
        n = readv(fd, v, 3);
        if (whole <= 200 || n != whole || memcmp(peek, a, 100) != 0 ||
                memcmp(peek + 100, b, 100) != 0 ||
                memcmp(peek + 200, c, (size_t)whole - 200) != 0)
            return fail(44);
        if (drain(fd) != 0) return fail(44);
    }

    /* writev */
    {
        struct request r[3];
        struct iovec v[2];
        memset(r, 0, sizeof(r));
        for (i = 0; i < 3; ++i) {
            r[i].h.len = sizeof(r[i]);
            r[i].h.type = RTM_GETLINK;
            r[i].h.flags = NLM_F_REQUEST | NLM_F_DUMP;
            r[i].h.seq = 120 + i;
        }
        v[0].iov_base = r;
        v[0].iov_len = 20;
        v[1].iov_base = (unsigned char *)r + 20;
        v[1].iov_len = sizeof(r) - 20;
        if (writev(fd, v, 2) != (ssize_t)sizeof(r)) return fail(45);
        if (read_dump(fd, 120, port, 8192, &d[1]) != 0 || d[1].done != 1 ||
                d[1].bad_header || d[1].count != d[0].count)
            return fail(45);
        if (read_dump(fd, 121, port, 8192, &d[1]) != 0 || d[1].done != 1 ||
                d[1].bad_header || d[1].count != d[0].count)
            return fail(45);
        if (pending(fd) != 1 || read_dump(fd, 122, port, 8192, &d[1]) != 0 ||
                d[1].done != 1 || d[1].bad_header || d[1].count != d[0].count ||
                pending(fd) != 0)
            return fail(45);
    }

    /* RTM_GETADDR */
    {
        int check = addr_check(fd, &d[0]);
        if (check != 0) return fail(check);
        if (pending(fd) != 0) return fail(54);
    }

    /* RTM_GETROUTE */
    {
        int check = route_check(fd, &d[0]);
        if (check != 0) return fail(check);
        if (pending(fd) != 0) return fail(63);
    }

    close(second);
    close(fd);
    fprintf(stderr, "%s: ok (%d links)\n", me, d[0].count);
    return 0;
}
