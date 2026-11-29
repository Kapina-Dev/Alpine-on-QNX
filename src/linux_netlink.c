/*
 * AF_NETLINK / NETLINK_ROUTE (Phase 5 part 4) as a guest fd object.
 *
 * The guest's fd number is the read end of a pipe, the readiness channel
 * (as linux_eventfd.c): it holds a byte while replies are queued, so poll,
 * epoll and select see POLLIN natively, and ready_now reports the queue
 * itself (POLLOUT always).  The write end is a hidden fd.
 *
 * A send is answered at once: the requests are parsed, one interface
 * snapshot (linux_netif.c) is taken per dump, and the replies are queued
 * as datagrams of at most NETLINK_DATAGRAM_MAX bytes holding whole
 * messages.  One recv returns one datagram.  Replies that would pass
 * SO_RCVBUF are dropped and the next recv reports ENOBUFS, as Linux.
 *
 * The object's mutex is a leaf over the queue, the channel and the port
 * id; it is never held across a guest-memory copy, and a fork child gets
 * a fresh copy of it (linux_netlink_after_fork), as position_lock.
 *
 * Per-process state: the first socket that needs a port id gets the guest
 * pid, later ones count down from -4096, as Linux.  Notifications (groups) are
 * out of scope.  Known limits: the object isn't carried over exec or
 * SCM_RIGHTS (the number then is a plain pipe), fstat shows a FIFO, and a
 * fork child gets its own channel and an empty queue: replies queued
 * before the fork stay the parent's, and the child's epoll registrations
 * on an inherited netlink fd are dropped (linux_netlink_after_fork).
 */
#include "linuxemu.h"
#include "guest_fd.h"
#include "guest_pid.h"
#include "linux_netif.h"
#include "linux_netlink.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LINUX_EPERM 1
#define LINUX_EINTR 4
#define LINUX_EBADF 9
#define LINUX_EAGAIN 11
#define LINUX_ENOMEM 12
#define LINUX_EFAULT 14
#define LINUX_EINVAL 22
#define LINUX_EMSGSIZE 90
#define LINUX_ENOBUFS 105
#define LINUX_ENOPROTOOPT 92
#define LINUX_EPROTONOSUPPORT 93
#define LINUX_ESOCKTNOSUPPORT 94
#define LINUX_EOPNOTSUPP 95
#define LINUX_EADDRINUSE 98
#define LINUX_ECONNREFUSED 111

#define LINUX_AF_NETLINK 16
#define LINUX_SOCK_DGRAM 2
#define LINUX_SOCK_RAW 3
#define LINUX_SOCK_TYPE_MASK 0x0fu
#define LINUX_SOCK_NONBLOCK 0x00000800u
#define LINUX_SOCK_CLOEXEC 0x00080000u
#define LINUX_SOL_SOCKET 1
#define LINUX_SO_SNDBUF 7
#define LINUX_SO_RCVBUF 8
#define LINUX_SOL_NETLINK 270
#define LINUX_NETLINK_ADD_MEMBERSHIP 1
#define LINUX_NETLINK_EXT_ACK 11
#define LINUX_NETLINK_GET_STRICT_CHK 12
#define LINUX_MSG_PEEK 0x02u
#define LINUX_MSG_TRUNC 0x20u
#define LINUX_MSG_DONTWAIT 0x40u
#define LINUX_UIO_MAXIOV 1024u

#define NLMSG_HEADER 16u
#define NLMSG_ALIGN4(n) (((n) + 3u) & ~3u)
#define NLMSG_ERROR_TYPE 2
#define NLMSG_DONE_TYPE 3
#define NLMSG_MIN_TYPE 16
#define NLM_F_REQUEST 0x1u
#define NLM_F_MULTI 0x2u
#define NLM_F_ACK 0x4u
#define NLM_F_DUMP 0x300u
#define RTM_BASE 16
#define RTM_NEWLINK 16
#define RTM_GETLINK 18
#define RTM_NEWADDR 20
#define RTM_GETADDR 22
#define RTM_NEWROUTE 24
#define RTM_GETROUTE 26
/* Linux 5.15's last rtnetlink type (RTM_GETNEXTHOPBUCKET's group). */
#define RTM_MAX 119
#define LINUX_AF_UNSPEC 0
#define LINUX_AF_PACKET 17
#define LINUX_AF_INET 2
#define LINUX_AF_INET6 10

#define IFLA_ADDRESS 1
#define IFLA_BROADCAST 2
#define IFLA_IFNAME 3
#define IFLA_MTU 4
#define IFLA_STATS 7
#define IFLA_OPERSTATE 16
#define IF_OPER_UNKNOWN 0
#define IF_OPER_DOWN 2
#define IF_OPER_UP 6

#define IFA_ADDRESS 1
#define IFA_LOCAL 2
#define IFA_LABEL 3
#define IFA_BROADCAST 4
#define IFA_F_PERMANENT 0x80

#define RTA_OIF 4
#define RTA_GATEWAY 5
#define RTA_PRIORITY 6
#define RTA_TABLE 15
#define RT_TABLE_MAIN 254
#define RTPROT_BOOT 3
#define RTN_UNICAST 1

#define NETLINK_DATAGRAM_MAX 4096u
/* Linux's default net.core.[rw]mem_default. */
#define NETLINK_DEFAULT_BUFFER 212992
/* A blocked recv re-checks the queue this often even without a wakeup
   (a safety net; each fork child has its own channel, so no sharer takes
   the byte). */
#define NETLINK_WAIT_SLICE_MS 1000

struct netlink_datagram {
    struct netlink_datagram *next;
    size_t length;
    unsigned char bytes[];
};

struct netlink_data {
    /* Leaf lock over everything below. */
    pthread_mutex_t lock;
    int write_fd;               /* hidden channel write end */
    int channel_full;
    int32_t port;               /* 0 until assigned */
    int nonblock;
    int send_buffer, receive_buffer, ext_ack, strict_check;
    struct netlink_datagram *head, *tail;
    size_t queued;              /* bytes in the queue */
    int overrun;                /* replies were dropped: next recv ENOBUFS */
    /* Fork child bookkeeping (linux_netlink_after_fork): the pid this
       object was made the child's own for, and its new channel's number. */
    int32_t forked_for;
    int fork_read_fd;
};

/* The process's getpid() port is in use; the next negative port. */
static volatile int pid_port_taken;
static volatile int32_t next_negative_port = -4096;

/* ---- ports ---- */

/* Caller holds the lock. */
static void assign_port(struct netlink_data *data)
{
    if (data->port != 0) return;
    if (__sync_bool_compare_and_swap(&pid_port_taken, 0, 1))
        data->port = guest_pid_self();
    else
        data->port = __sync_fetch_and_sub(&next_negative_port, 1);
}

/* ---- the readiness channel (caller holds the lock) ---- */

static void channel_raise(struct netlink_data *data)
{
    static const char byte = 1;
    if (data->channel_full) return;
    if (write(data->write_fd, &byte, 1) == 1) data->channel_full = 1;
}

static void channel_settle(struct netlink_data *data, int read_fd)
{
    char sink[64];
    while (read(read_fd, sink, sizeof(sink)) > 0) {}
    data->channel_full = 0;
}

/* ---- replies ---- */

/* Datagrams under construction; the current one is tail.  closed: the
   next message starts a new datagram. */
struct reply {
    struct netlink_datagram *head, *tail;
    int closed;
    int failed;
};

/* Room for one message of length bytes (aligned), zeroed, in the current
   datagram or a new one; 0 after an allocation failure. */
static unsigned char *reply_message(struct reply *r, size_t length)
{
    size_t aligned = NLMSG_ALIGN4(length);
    unsigned char *at;
    if (r->failed || aligned > NETLINK_DATAGRAM_MAX) {
        r->failed = 1;
        return 0;
    }
    if (r->tail == 0 || r->closed ||
            r->tail->length + aligned > NETLINK_DATAGRAM_MAX) {
        struct netlink_datagram *d =
            malloc(sizeof(*d) + NETLINK_DATAGRAM_MAX);
        if (d == 0) {
            r->failed = 1;
            return 0;
        }
        d->next = 0;
        d->length = 0;
        if (r->tail != 0) r->tail->next = d;
        else r->head = d;
        r->tail = d;
        r->closed = 0;
    }
    at = r->tail->bytes + r->tail->length;
    memset(at, 0, aligned);
    r->tail->length += aligned;
    return at;
}

/* Ends the current datagram.  Each request's answer is its own datagram
   sequence, as Linux sends each in its own skbs. */
static void reply_close(struct reply *r)
{
    r->closed = 1;
}

static void datagrams_free(struct netlink_datagram *d)
{
    while (d != 0) {
        struct netlink_datagram *next = d->next;
        free(d);
        d = next;
    }
}

static void put_header(unsigned char *at, uint32_t length, uint16_t type,
    uint16_t flags, uint32_t seq, uint32_t port)
{
    memcpy(at, &length, 4);
    memcpy(at + 4, &type, 2);
    memcpy(at + 6, &flags, 2);
    memcpy(at + 8, &seq, 4);
    memcpy(at + 12, &port, 4);
}

/* One rtattr at at; returns its aligned size. */
static size_t put_attr(unsigned char *at, uint16_t type, const void *value,
    size_t length)
{
    uint16_t total = (uint16_t)(4 + length);
    memcpy(at, &total, 2);
    memcpy(at + 2, &type, 2);
    if (length != 0) memcpy(at + 4, value, length);
    return NLMSG_ALIGN4(4 + length);
}

static size_t attr_size(size_t length)
{
    return NLMSG_ALIGN4(4 + length);
}

/* NLMSG_ERROR: error (0 or -errno) plus the request's 16-byte header
   (what arrived of it, zero-padded). */
static void reply_error(struct reply *r, const unsigned char *request,
    size_t available, int32_t error, uint32_t seq, uint32_t port)
{
    unsigned char *at = reply_message(r, NLMSG_HEADER + 4 + NLMSG_HEADER);
    if (at == 0) return;
    put_header(at, NLMSG_HEADER + 4 + NLMSG_HEADER, NLMSG_ERROR_TYPE, 0, seq,
        port);
    memcpy(at + 16, &error, 4);
    memcpy(at + 20, request, available < NLMSG_HEADER ? available :
        NLMSG_HEADER);
    reply_close(r);
}

/* NLMSG_DONE carrying status (0, or -errno when a dump callback failed, as
   Linux's netlink_dump), in a datagram of its own. */
static void reply_done(struct reply *r, uint32_t seq, uint32_t port,
    int32_t status)
{
    unsigned char *at = reply_message(r, NLMSG_HEADER + 4);
    if (at == 0) return;
    put_header(at, NLMSG_HEADER + 4, NLMSG_DONE_TYPE, NLM_F_MULTI, seq, port);
    memcpy(at + 16, &status, 4);
    reply_close(r);
}

struct request {
    uint32_t length;
    uint16_t type, flags;
    uint32_t seq;
    const unsigned char *payload;
    size_t payload_length;
};

/* The family byte (rtgenmsg/ifinfomsg/ifaddrmsg byte 0), 0 when absent. */
static unsigned request_family(const struct request *q)
{
    return q->payload_length != 0 ? q->payload[0] : 0;
}

/* ---- RTM_GETLINK ---- */

static uint8_t operstate(const struct netif *n)
{
    if (n->flags & NETIF_IFF_LOOPBACK) return IF_OPER_UNKNOWN;
    if ((n->flags & (NETIF_IFF_UP | NETIF_IFF_RUNNING)) ==
            (NETIF_IFF_UP | NETIF_IFF_RUNNING))
        return IF_OPER_UP;
    return IF_OPER_DOWN;
}

static void link_message(struct reply *r, const struct netif *n,
    const struct request *q, uint32_t port)
{
    size_t name_length = strlen(n->name) + 1, length;
    unsigned char *at, *p;
    uint32_t stats[24];
    uint32_t change = 0xffffffffu;
    int32_t index = n->index;
    uint8_t state = operstate(n);

    length = NLMSG_HEADER + 16 + attr_size(name_length) + attr_size(4) +
        attr_size(1) + (n->has_mac ? 2 * attr_size(6) : 0) +
        attr_size(sizeof(stats));
    at = reply_message(r, length);
    if (at == 0) return;
    put_header(at, (uint32_t)length, RTM_NEWLINK, NLM_F_MULTI, q->seq, port);
    p = at + NLMSG_HEADER;
    /* ifinfomsg: family 0, pad, type, index, flags, change */
    memcpy(p + 2, &n->type, 2);
    memcpy(p + 4, &index, 4);
    memcpy(p + 8, &n->flags, 4);
    memcpy(p + 12, &change, 4);
    p += 16;
    p += put_attr(p, IFLA_IFNAME, n->name, name_length);
    p += put_attr(p, IFLA_MTU, &n->mtu, 4);
    p += put_attr(p, IFLA_OPERSTATE, &state, 1);
    if (n->has_mac) {
        unsigned char broadcast[6];
        memset(broadcast, (n->flags & NETIF_IFF_BROADCAST) ? 0xff : 0, 6);
        p += put_attr(p, IFLA_ADDRESS, n->mac, 6);
        p += put_attr(p, IFLA_BROADCAST, broadcast, 6);
    }
    /* rtnl_link_stats, Linux 5.15 order; the rest unmeasured (0). */
    memset(stats, 0, sizeof(stats));
    stats[0] = (uint32_t)n->rx_packets;
    stats[1] = (uint32_t)n->tx_packets;
    stats[2] = (uint32_t)n->rx_bytes;
    stats[3] = (uint32_t)n->tx_bytes;
    stats[4] = (uint32_t)n->rx_errs;
    stats[5] = (uint32_t)n->tx_errs;
    stats[6] = (uint32_t)n->rx_drop;
    stats[7] = 0;
    stats[8] = (uint32_t)n->rx_multicast;
    stats[9] = (uint32_t)n->collisions;
    p += put_attr(p, IFLA_STATS, stats, sizeof(stats));
}

/* A dump handler appends its NLM_F_MULTI messages; 0 or -errno (the
   caller sends NLMSG_DONE or the error). */
typedef int32_t (*dump_handler)(struct reply *r, const struct request *q,
    uint32_t port);

static int32_t dump_links(struct reply *r, const struct request *q,
    uint32_t port)
{
    struct netif *list;
    size_t count, i;
    unsigned family = request_family(q);
    int result;
    if (family != LINUX_AF_UNSPEC && family != LINUX_AF_PACKET) return 0;
    result = netif_snapshot(&list, &count);
    if (result != 0) return result;
    for (i = 0; i != count; ++i) link_message(r, &list[i], q, port);
    netif_snapshot_free(list, count);
    return 0;
}

/* ---- RTM_GETADDR ---- */

static void addr_message(struct reply *r, const struct netif *n,
    const struct netif_addr *a, const struct request *q, uint32_t port)
{
    size_t size = a->family == LINUX_AF_INET ? 4 : 16;
    size_t label_length = strlen(n->name) + 1;
    size_t length = NLMSG_HEADER + 8, attrs;
    const unsigned char *address = a->addr, *local = 0;
    unsigned char *at, *p;
    int32_t index = n->index;

    /* IFA_ADDRESS is the peer of a point-to-point address, else the
       address itself; IFA_LOCAL is the address (IPv6: only with a peer). */
    if (a->has_peer) {
        address = a->peer;
        local = a->addr;
    } else if (a->family == LINUX_AF_INET) {
        local = a->addr;
    }
    attrs = attr_size(size);
    if (local != 0) attrs += attr_size(size);
    if (a->family == LINUX_AF_INET) {
        if (a->has_brd) attrs += attr_size(size);
        attrs += attr_size(label_length);
    }
    at = reply_message(r, length + attrs);
    if (at == 0) return;
    put_header(at, (uint32_t)(length + attrs), RTM_NEWADDR, NLM_F_MULTI,
        q->seq, port);
    p = at + NLMSG_HEADER;
    /* ifaddrmsg: family, prefixlen, flags (IFA_F_PERMANENT), scope, index */
    p[0] = (uint8_t)a->family;
    p[1] = (uint8_t)a->prefix;
    p[2] = IFA_F_PERMANENT;
    p[3] = (uint8_t)a->scope;
    memcpy(p + 4, &index, 4);
    p += 8;
    p += put_attr(p, IFA_ADDRESS, address, size);
    if (local != 0) p += put_attr(p, IFA_LOCAL, local, size);
    if (a->family == LINUX_AF_INET) {
        if (a->has_brd) p += put_attr(p, IFA_BROADCAST, a->brd, size);
        p += put_attr(p, IFA_LABEL, n->name, label_length);
    }
}

static int32_t dump_addrs(struct reply *r, const struct request *q,
    uint32_t port)
{
    struct netif *list;
    size_t count, i, j;
    unsigned family = request_family(q);
    int result;
    if (family != LINUX_AF_UNSPEC && family != LINUX_AF_INET &&
            family != LINUX_AF_INET6)
        return 0;
    result = netif_snapshot(&list, &count);
    if (result != 0) return result;
    /* Per link in index order, IPv4 before IPv6 (netif_snapshot's order). */
    for (i = 0; i != count; ++i)
        for (j = 0; j != list[i].addr_count; ++j) {
            const struct netif_addr *a = &list[i].addrs[j];
            if (family == LINUX_AF_UNSPEC || (unsigned)a->family == family)
                addr_message(r, &list[i], a, q, port);
        }
    netif_snapshot_free(list, count);
    return 0;
}

/* ---- RTM_GETROUTE: the default routes only ---- */

static void route_message(struct reply *r, const struct netif_route *route,
    const struct request *q, uint32_t port)
{
    size_t size = route->family == LINUX_AF_INET ? 4 : 16;
    size_t length = NLMSG_HEADER + 12 + 3 * attr_size(4) +
        (route->has_gateway ? attr_size(size) : 0);
    unsigned char *at, *p;
    uint32_t table = RT_TABLE_MAIN, priority = 0;
    int32_t index = route->index;

    at = reply_message(r, length);
    if (at == 0) return;
    put_header(at, (uint32_t)length, RTM_NEWROUTE, NLM_F_MULTI, q->seq, port);
    p = at + NLMSG_HEADER;
    /* rtmsg: family, dst_len 0, src_len 0, tos 0, table, protocol, scope 0,
       type, flags 0 */
    p[0] = (uint8_t)route->family;
    p[4] = RT_TABLE_MAIN;
    p[5] = RTPROT_BOOT;
    p[7] = RTN_UNICAST;
    p += 12;
    p += put_attr(p, RTA_TABLE, &table, 4);
    p += put_attr(p, RTA_PRIORITY, &priority, 4);
    if (route->has_gateway) p += put_attr(p, RTA_GATEWAY, route->gateway, size);
    p += put_attr(p, RTA_OIF, &index, 4);
}

static int32_t dump_routes(struct reply *r, const struct request *q,
    uint32_t port)
{
    struct netif_route *list;
    size_t count, i;
    unsigned family = request_family(q);
    int result;
    if (family != LINUX_AF_UNSPEC && family != LINUX_AF_INET &&
            family != LINUX_AF_INET6)
        return 0;
    result = netif_default_routes(&list, &count);
    if (result != 0) return result;
    for (i = 0; i != count; ++i)
        if (family == LINUX_AF_UNSPEC || (unsigned)list[i].family == family)
            route_message(r, &list[i], q, port);
    free(list);
    /* As the kernel's rtnetlink dumps: the routes come in a datagram of
       their own and NLMSG_DONE in the next (fastfetch reads again after
       the routes and blocks otherwise). */
    reply_close(r);
    return 0;
}

/* The GET types that answer dumps; any other GET is -EOPNOTSUPP. */
static const struct {
    uint16_t type;
    dump_handler dump;
} dump_handlers[] = {
    { RTM_GETLINK, dump_links },
    { RTM_GETADDR, dump_addrs },
    { RTM_GETROUTE, dump_routes },
};

static void answer(struct reply *r, const struct request *q,
    const unsigned char *raw, uint32_t port)
{
    int32_t error = 0;
    size_t i;
    if ((q->flags & NLM_F_REQUEST) == 0 || q->type < NLMSG_MIN_TYPE) {
        /* Not a request, or a control message: nothing to do. */
    } else if (q->type > RTM_MAX) {
        error = -LINUX_EOPNOTSUPP;
    } else if (((q->type - RTM_BASE) & 3) != 2) {
        /* RTM_NEW*, RTM_DEL*, RTM_SET*: the guest has no CAP_NET_ADMIN. */
        error = -LINUX_EPERM;
    } else if ((q->flags & NLM_F_DUMP) != NLM_F_DUMP) {
        error = -LINUX_EOPNOTSUPP;
    } else {
        dump_handler dump = 0;
        for (i = 0; i != ARRAY_COUNT(dump_handlers); ++i)
            if (dump_handlers[i].type == q->type) dump = dump_handlers[i].dump;
        if (dump == 0) {
            error = -LINUX_EOPNOTSUPP;
        } else {
            error = dump(r, q, port);
            /* A failed dump ends with NLMSG_DONE carrying -errno (Linux's
               netlink_dump), not NLMSG_ERROR: readers wait for DONE. */
            reply_done(r, q->seq, port, error);
            return;
        }
    }
    if (error != 0 || (q->flags & NLM_F_ACK) != 0)
        reply_error(r, raw, NLMSG_HEADER, error, q->seq, port);
}

/* Answers every request in buffer, in order.  A truncated or malformed
   header ends the buffer with -EINVAL. */
static void answer_all(struct reply *r, const unsigned char *buffer,
    size_t length, uint32_t port)
{
    size_t offset = 0;
    while (offset < length && !r->failed) {
        size_t remaining = length - offset;
        struct request q;
        if (remaining < NLMSG_HEADER) {
            uint32_t seq = 0;
            if (remaining >= 12) memcpy(&seq, buffer + offset + 8, 4);
            reply_error(r, buffer + offset, remaining, -LINUX_EINVAL, seq,
                port);
            return;
        }
        memcpy(&q.length, buffer + offset, 4);
        memcpy(&q.type, buffer + offset + 4, 2);
        memcpy(&q.flags, buffer + offset + 6, 2);
        memcpy(&q.seq, buffer + offset + 8, 4);
        if (q.length < NLMSG_HEADER || q.length > remaining) {
            reply_error(r, buffer + offset, NLMSG_HEADER, -LINUX_EINVAL,
                q.seq, port);
            return;
        }
        q.payload = buffer + offset + NLMSG_HEADER;
        q.payload_length = q.length - NLMSG_HEADER;
        answer(r, &q, buffer + offset, port);
        offset += NLMSG_ALIGN4(q.length);
    }
}

/* ---- the object ---- */

struct guest_fd_object *linux_netlink_acquire(int guest_fd)
{
    struct guest_fd_object *object;
    if (!guest_fd_is_typed(guest_fd)) return 0;
    object = guest_fd_acquire(guest_fd);
    if (object != 0 && guest_fd_object_type(object) != GUEST_FD_NETLINK) {
        guest_fd_put(object);
        object = 0;
    }
    return object;
}

int linux_netlink_is_netlink_fd(int guest_fd)
{
    struct guest_fd_object *object = linux_netlink_acquire(guest_fd);
    guest_fd_put(object);
    return object != 0;
}

/* After a wait the number may name another file now (closed by another
   thread): the channel is read through it, so stop. */
static int still_attached(struct guest_fd_object *object, int fd)
{
    struct guest_fd_object *current = guest_fd_acquire(fd);
    int same = current == object;
    guest_fd_put(current);
    return same;
}

/* Sleeps until the channel is readable, a guest signal arrives (-EINTR)
   or the slice ends (0: re-check). */
static int32_t wait_readable(int fd)
{
    struct pollfd entries[2];
    int signal_wait_fd = guest_thread_signal_wait_begin(), result;
    if (signal_wait_fd < 0) return -(int32_t)linux_errno_number(errno);
    guest_thread_signal_wait_arm();
    entries[0].fd = fd;
    entries[0].events = POLLIN;
    entries[0].revents = 0;
    entries[1].fd = signal_wait_fd;
    entries[1].events = POLLIN;
    entries[1].revents = 0;
    result = poll(entries, 2, NETLINK_WAIT_SLICE_MS);
    if ((result < 0 && errno == EINTR) ||
            (result > 0 && entries[1].revents != 0))
        result = -LINUX_EINTR;
    else if (result < 0) result = -(int32_t)linux_errno_number(errno);
    else result = 0;
    guest_thread_signal_wait_end();
    return result;
}

int32_t linux_netlink_recvmsg(struct guest_fd_object *object, int fd,
    const struct iovec *iov, uint32_t iov_count, uint32_t linux_flags,
    uint32_t *msg_flags, void *name, uint32_t *name_length)
{
    struct netlink_data *data = guest_fd_object_data(object);
    struct netlink_datagram *d = 0;
    size_t copied = 0, i;
    if (iov_count > LINUX_UIO_MAXIOV) return -LINUX_EINVAL;
    if (iov_count != 0 && iov == 0) return -LINUX_EFAULT;
    for (;;) {
        int nonblock;
        int32_t waited;
        pthread_mutex_lock(&data->lock);
        if (data->overrun) {
            /* As Linux: a full receive queue dropped replies. */
            data->overrun = 0;
            pthread_mutex_unlock(&data->lock);
            return -LINUX_ENOBUFS;
        }
        if (data->head != 0) {
            if ((linux_flags & LINUX_MSG_PEEK) != 0) {
                d = malloc(sizeof(*d) + data->head->length);
                if (d != 0) {
                    d->length = data->head->length;
                    memcpy(d->bytes, data->head->bytes, d->length);
                }
            } else {
                d = data->head;
                data->head = d->next;
                data->queued -= d->length;
                if (data->head == 0) {
                    data->tail = 0;
                    channel_settle(data, fd);
                }
            }
            pthread_mutex_unlock(&data->lock);
            if (d == 0) return -LINUX_ENOMEM;
            break;
        }
        /* Empty: a byte left by a fork child sharing the channel goes. */
        channel_settle(data, fd);
        nonblock = data->nonblock;
        pthread_mutex_unlock(&data->lock);
        if (nonblock || (linux_flags & LINUX_MSG_DONTWAIT) != 0)
            return -LINUX_EAGAIN;
        waited = wait_readable(fd);
        if (waited == 0 && !still_attached(object, fd))
            waited = -LINUX_EBADF;
        if (waited != 0) return waited;
    }
    /* Guest memory from here on: no lock held. */
    for (i = 0; i != iov_count && copied < d->length; ++i) {
        size_t n = iov[i].iov_len;
        if (n > d->length - copied) n = d->length - copied;
        if (n != 0) memcpy(iov[i].iov_base, d->bytes + copied, n);
        copied += n;
    }
    if (msg_flags != 0) *msg_flags = copied < d->length ? LINUX_MSG_TRUNC : 0;
    if (name != 0 && name_length != 0) {
        unsigned char address[12];
        uint32_t capacity = *name_length;
        uint16_t family = LINUX_AF_NETLINK;
        memset(address, 0, sizeof(address));
        memcpy(address, &family, 2);
        memcpy(name, address, capacity < 12 ? capacity : 12);
        *name_length = 12;
    }
    {
        size_t whole = d->length;
        free(d);
        return (int32_t)((linux_flags & LINUX_MSG_TRUNC) != 0 ? whole :
            copied);
    }
}

/* A sockaddr_nl from the guest: 0, or -errno. */
static int32_t read_address(const void *address, uint32_t length,
    uint32_t *pid, uint32_t *groups)
{
    unsigned char copy[12];
    uint16_t family;
    if (address == 0) return -LINUX_EFAULT;
    if (length < 12) return -LINUX_EINVAL;
    memcpy(copy, address, sizeof(copy));
    memcpy(&family, copy, 2);
    if (family != LINUX_AF_NETLINK) return -LINUX_EINVAL;
    memcpy(pid, copy + 4, 4);
    memcpy(groups, copy + 8, 4);
    return 0;
}

int32_t linux_netlink_sendmsg(struct guest_fd_object *object, int fd,
    const struct iovec *iov, uint32_t iov_count, const void *name,
    uint32_t name_length, uint32_t linux_flags)
{
    struct netlink_data *data = guest_fd_object_data(object);
    struct reply r = { 0, 0, 0, 0 };
    unsigned char *buffer;
    size_t total = 0, offset = 0, i;
    int send_buffer;
    uint32_t port;
    (void)fd;
    (void)linux_flags;
    if (iov_count > LINUX_UIO_MAXIOV) return -LINUX_EINVAL;
    if (iov_count != 0 && iov == 0) return -LINUX_EFAULT;
    /* A zero-length name is no name (Linux ignores msg_name then). */
    if (name != 0 && name_length != 0) {
        uint32_t pid, groups;
        int32_t checked = read_address(name, name_length, &pid, &groups);
        if (checked != 0) return checked;
        if (pid != 0) return -LINUX_ECONNREFUSED;
        if (groups != 0) return -LINUX_EPERM;
    }
    for (i = 0; i != iov_count; ++i) {
        if (iov[i].iov_len > (size_t)0x7fffffff - total) return -LINUX_EINVAL;
        total += iov[i].iov_len;
    }
    pthread_mutex_lock(&data->lock);
    send_buffer = data->send_buffer;
    assign_port(data);
    port = (uint32_t)data->port;
    pthread_mutex_unlock(&data->lock);
    if (total > (size_t)send_buffer - 32) return -LINUX_EMSGSIZE;
    if (total == 0) return 0;
    buffer = malloc(total);
    if (buffer == 0) return -LINUX_ENOMEM;
    for (i = 0; i != iov_count; ++i) {
        if (iov[i].iov_len != 0)
            memcpy(buffer + offset, iov[i].iov_base, iov[i].iov_len);
        offset += iov[i].iov_len;
    }
    answer_all(&r, buffer, total, port);
    free(buffer);
    if (r.failed) {
        datagrams_free(r.head);
        return -LINUX_ENOMEM;
    }
    if (r.head != 0) {
        struct netlink_datagram *d;
        size_t bytes = 0;
        for (d = r.head; d != 0; d = d->next) bytes += d->length;
        pthread_mutex_lock(&data->lock);
        if (data->head != 0 &&
                data->queued + bytes > (size_t)data->receive_buffer) {
            /* The receive queue is full: the replies are lost, and the
               next recv reports ENOBUFS, as Linux. */
            data->overrun = 1;
            pthread_mutex_unlock(&data->lock);
            datagrams_free(r.head);
            return (int32_t)total;
        }
        if (data->tail != 0) data->tail->next = r.head;
        else data->head = r.head;
        data->tail = r.tail;
        data->queued += bytes;
        channel_raise(data);
        pthread_mutex_unlock(&data->lock);
    }
    return (int32_t)total;
}

int32_t linux_netlink_bind(struct guest_fd_object *object,
    const void *address, uint32_t length)
{
    struct netlink_data *data = guest_fd_object_data(object);
    uint32_t pid, groups;
    int32_t result = read_address(address, length, &pid, &groups);
    if (result != 0) return result;
    if (groups != 0) return -LINUX_EOPNOTSUPP;
    pthread_mutex_lock(&data->lock);
    if (pid == 0) {
        assign_port(data);
    } else if (data->port != 0) {
        if ((int32_t)pid != data->port) result = -LINUX_EADDRINUSE;
    } else if ((int32_t)pid == guest_pid_self() &&
            __sync_bool_compare_and_swap(&pid_port_taken, 0, 1)) {
        data->port = (int32_t)pid;
    } else {
        result = -LINUX_EADDRINUSE;
    }
    pthread_mutex_unlock(&data->lock);
    return result;
}

/* Only the kernel (pid 0) is a destination. */
int32_t linux_netlink_connect(struct guest_fd_object *object,
    const void *address, uint32_t length)
{
    struct netlink_data *data = guest_fd_object_data(object);
    uint32_t pid, groups;
    int32_t result = read_address(address, length, &pid, &groups);
    if (result != 0) return result;
    if (groups != 0) return -LINUX_EOPNOTSUPP;
    if (pid != 0) return -LINUX_ECONNREFUSED;
    pthread_mutex_lock(&data->lock);
    assign_port(data);
    pthread_mutex_unlock(&data->lock);
    return 0;
}

int32_t linux_netlink_getname(struct guest_fd_object *object, int peer,
    void *address, uint32_t *length)
{
    struct netlink_data *data = guest_fd_object_data(object);
    unsigned char name[12];
    uint16_t family = LINUX_AF_NETLINK;
    int32_t port = 0;
    uint32_t capacity;
    if (address == 0 || length == 0) return -LINUX_EFAULT;
    memcpy(&capacity, length, sizeof(capacity));
    if ((int32_t)capacity < 0) return -LINUX_EINVAL;
    if (!peer) {
        pthread_mutex_lock(&data->lock);
        port = data->port;
        pthread_mutex_unlock(&data->lock);
    }
    memset(name, 0, sizeof(name));
    memcpy(name, &family, 2);
    memcpy(name + 4, &port, 4);
    memcpy(address, name, capacity < 12 ? capacity : 12);
    capacity = 12;
    memcpy(length, &capacity, sizeof(capacity));
    return 0;
}

int32_t linux_netlink_setsockopt(struct guest_fd_object *object, int level,
    int option, const void *value, uint32_t length)
{
    struct netlink_data *data = guest_fd_object_data(object);
    int v;
    if (level == LINUX_SOL_NETLINK && option == LINUX_NETLINK_ADD_MEMBERSHIP)
        return -LINUX_EOPNOTSUPP;
    if (!((level == LINUX_SOL_SOCKET &&
            (option == LINUX_SO_SNDBUF || option == LINUX_SO_RCVBUF)) ||
            (level == LINUX_SOL_NETLINK &&
            (option == LINUX_NETLINK_EXT_ACK ||
             option == LINUX_NETLINK_GET_STRICT_CHK))))
        return -LINUX_ENOPROTOOPT;
    if (length < sizeof(v)) return -LINUX_EINVAL;
    if (value == 0) return -LINUX_EFAULT;
    memcpy(&v, value, sizeof(v));
    if (level == LINUX_SOL_NETLINK && v != 0 && v != 1) return -LINUX_EINVAL;
    if (level == LINUX_SOL_SOCKET && v < 0) return -LINUX_EINVAL;
    pthread_mutex_lock(&data->lock);
    if (level == LINUX_SOL_SOCKET && option == LINUX_SO_SNDBUF)
        data->send_buffer = v;
    else if (level == LINUX_SOL_SOCKET)
        data->receive_buffer = v;
    else if (option == LINUX_NETLINK_EXT_ACK)
        data->ext_ack = v;
    else
        data->strict_check = v;
    pthread_mutex_unlock(&data->lock);
    return 0;
}

int32_t linux_netlink_getsockopt(struct guest_fd_object *object, int level,
    int option, void *value, uint32_t *length)
{
    struct netlink_data *data = guest_fd_object_data(object);
    int v;
    uint32_t capacity;
    if (!((level == LINUX_SOL_SOCKET &&
            (option == LINUX_SO_SNDBUF || option == LINUX_SO_RCVBUF)) ||
            (level == LINUX_SOL_NETLINK &&
            (option == LINUX_NETLINK_EXT_ACK ||
             option == LINUX_NETLINK_GET_STRICT_CHK))))
        return -LINUX_ENOPROTOOPT;
    if (length == 0) return -LINUX_EFAULT;
    memcpy(&capacity, length, sizeof(capacity));
    if (capacity < sizeof(v)) return -LINUX_EINVAL;
    if (value == 0) return -LINUX_EFAULT;
    pthread_mutex_lock(&data->lock);
    if (level == LINUX_SOL_SOCKET && option == LINUX_SO_SNDBUF)
        v = data->send_buffer;
    else if (level == LINUX_SOL_SOCKET)
        v = data->receive_buffer;
    else if (option == LINUX_NETLINK_EXT_ACK)
        v = data->ext_ack;
    else
        v = data->strict_check;
    pthread_mutex_unlock(&data->lock);
    memcpy(value, &v, sizeof(v));
    capacity = sizeof(v);
    memcpy(length, &capacity, sizeof(capacity));
    return 0;
}

int32_t linux_netlink_unsupported(void)
{
    return -LINUX_EOPNOTSUPP;
}

int32_t linux_netlink_socketpair(void)
{
    return -LINUX_EOPNOTSUPP;
}

/* ---- ops ---- */

static int32_t netlink_read(struct guest_fd_object *object, int fd,
    void *buffer, size_t length)
{
    struct iovec v;
    v.iov_base = buffer;
    v.iov_len = length;
    return linux_netlink_recvmsg(object, fd, &v, 1, 0, 0, 0, 0);
}

static int32_t netlink_write(struct guest_fd_object *object, int fd,
    const void *buffer, size_t length)
{
    struct iovec v;
    v.iov_base = (void *)buffer;
    v.iov_len = length;
    return linux_netlink_sendmsg(object, fd, &v, 1, 0, 0, 0);
}

static int netlink_poll_fd(struct guest_fd_object *object, int fd)
{
    (void)object;
    return fd;
}

/* The native read end stays nonblocking; the guest's O_NONBLOCK lives in
   the object. */
static int netlink_get_status(struct guest_fd_object *object, int fd)
{
    struct netlink_data *data = guest_fd_object_data(object);
    (void)fd;
    return O_RDWR | (data->nonblock ? O_NONBLOCK : 0);
}

static int netlink_set_status(struct guest_fd_object *object, int fd,
    int host_flags)
{
    struct netlink_data *data = guest_fd_object_data(object);
    (void)fd;
    pthread_mutex_lock(&data->lock);
    data->nonblock = (host_flags & O_NONBLOCK) != 0;
    pthread_mutex_unlock(&data->lock);
    return 0;
}

static void netlink_release(struct guest_fd_object *object)
{
    struct netlink_data *data = guest_fd_object_data(object);
    datagrams_free(data->head);
    data->head = data->tail = 0;
    data->queued = 0;
    if (data->write_fd >= 0) close(data->write_fd);
    /* The pid port is free again (a fork child's inherited socket holds
       its parent's pid, not this process's). */
    if (data->port != 0 && data->port == guest_pid_self())
        (void)__sync_bool_compare_and_swap(&pid_port_taken, 1, 0);
    pthread_mutex_destroy(&data->lock);
}

/* POLLOUT always; POLLRDNORM (Linux POLLIN) while replies are queued. */
static short netlink_ready_now(struct guest_fd_object *object, int fd)
{
    struct netlink_data *data = guest_fd_object_data(object);
    short ready = POLLOUT;
    (void)fd;
    pthread_mutex_lock(&data->lock);
    if (data->head != 0) ready |= POLLRDNORM;
    pthread_mutex_unlock(&data->lock);
    return ready;
}

static const struct guest_fd_ops netlink_ops = {
    netlink_read, netlink_write, netlink_poll_fd, netlink_get_status,
    netlink_set_status, netlink_release, 0, netlink_ready_now, 0
};

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int32_t linux_netlink_socket(int type, int protocol)
{
    uint32_t flags = (uint32_t)type & ~LINUX_SOCK_TYPE_MASK;
    int base = (int)((uint32_t)type & LINUX_SOCK_TYPE_MASK);
    int channel[2] = { -1, -1 }, saved_errno, hidden;
    struct guest_fd_object *object;
    struct netlink_data *data;

    if ((flags & ~(LINUX_SOCK_NONBLOCK | LINUX_SOCK_CLOEXEC)) != 0)
        return -LINUX_EINVAL;
    if (base != LINUX_SOCK_RAW && base != LINUX_SOCK_DGRAM)
        return -LINUX_ESOCKTNOSUPPORT;
    if (protocol != 0) return -LINUX_EPROTONOSUPPORT;

    /* The write end is below the hidden base only inside the window. */
    guest_fd_transient_begin();
    if (pipe(channel) != 0) {
        saved_errno = errno;
        guest_fd_transient_end();
        return -(int32_t)linux_errno_number(saved_errno);
    }
    hidden = guest_fd_hide(channel[1]);
    if (hidden < 0) {
        saved_errno = errno == EINVAL ? EMFILE : errno;
        close(channel[0]);
        close(channel[1]);
        guest_fd_transient_end();
        return -(int32_t)linux_errno_number(saved_errno);
    }
    channel[1] = hidden;
    guest_fd_transient_end();
    if (guest_fd_admit(channel[0]) < 0) {
        saved_errno = errno;
        close(channel[1]);
        return -(int32_t)linux_errno_number(saved_errno);
    }
    if (set_nonblocking(channel[0]) != 0 || set_nonblocking(channel[1]) != 0 ||
            ((flags & LINUX_SOCK_CLOEXEC) != 0 &&
             fcntl(channel[0], F_SETFD, FD_CLOEXEC) != 0))
        goto fail;
    object = guest_fd_object_new(GUEST_FD_NETLINK, &netlink_ops, channel[0],
        sizeof(struct netlink_data));
    if (object == 0) goto fail;
    data = guest_fd_object_data(object);
    pthread_mutex_init(&data->lock, 0);
    data->write_fd = channel[1];
    data->nonblock = (flags & LINUX_SOCK_NONBLOCK) != 0;
    data->send_buffer = NETLINK_DEFAULT_BUFFER;
    data->receive_buffer = NETLINK_DEFAULT_BUFFER;
    if (guest_fd_attach(channel[0], object) != 0) {
        saved_errno = errno;
        data->write_fd = -1;
        guest_fd_put(object);
        errno = saved_errno;
        goto fail;
    }
    guest_fd_put(object);
    return channel[0];
fail:
    saved_errno = errno;
    close(channel[0]);
    close(channel[1]);
    return -(int32_t)linux_errno_number(saved_errno);
}

/* Fork child: references to the inherited netlink objects by number,
   taken before any number's backing changes.  Static, because the child
   path allocates nothing (another parent thread may have held the
   allocator's lock at fork). */
static struct guest_fd_object *fork_held[GUEST_FD_SLOTS];

/* A fresh channel for an inherited socket in the fork child: a new pipe
   whose read end replaces guest number fd, a new hidden write end, and
   the object's identity moved to it.  0, or -1 (the old channel stays). */
static int fork_channel(struct guest_fd_object *object,
    struct netlink_data *data, int fd)
{
    int channel[2], hidden, descriptor_flags = fcntl(fd, F_GETFD);
    if (descriptor_flags < 0 || pipe(channel) != 0) return -1;
    hidden = guest_fd_hide(channel[1]);
    if (hidden < 0) {
        close(channel[0]);
        close(channel[1]);
        return -1;
    }
    if (set_nonblocking(channel[0]) != 0 || set_nonblocking(hidden) != 0) {
        close(channel[0]);
        close(hidden);
        return -1;
    }
    guest_fd_retire(fd);
    if (dup2(channel[0], fd) != fd) {
        close(channel[0]);
        close(hidden);
        return -1;
    }
    close(channel[0]);
    (void)fcntl(fd, F_SETFD, descriptor_flags);
    if (data->write_fd >= 0) close(data->write_fd);
    data->write_fd = hidden;
    return guest_fd_object_rebind(object, fd);
}

/* The child is single-threaded: an object lock a parent thread held at
   fork has no owner here (a fresh copy, never pthread_mutex_init, as
   position_lock).  The child's getpid() port is free.
   Each inherited socket becomes the child's own, in place: same object,
   port id and settings, an empty queue, and a fresh channel dup2'd onto
   every number that holds it (dup'd numbers keep sharing one socket).
   The parent keeps its channel and its queued replies, so each reply is
   delivered once; the child's copies of those replies are dropped (their
   memory is left behind: nothing is freed or allocated here). */
void linux_netlink_after_fork(void)
{
    pthread_mutex_t fresh_mutex = PTHREAD_MUTEX_INITIALIZER;
    int32_t self = (int32_t)getpid();
    int fd;
    pid_port_taken = 0;
    for (fd = 0; fd < GUEST_FD_SLOTS; ++fd)
        fork_held[fd] = linux_netlink_acquire(fd);
    for (fd = 0; fd < GUEST_FD_SLOTS; ++fd) {
        struct guest_fd_object *object = fork_held[fd];
        struct netlink_data *data;
        if (object == 0) continue;
        data = guest_fd_object_data(object);
        if (data->forked_for != self) {
            data->forked_for = self;
            data->lock = fresh_mutex;
            data->head = data->tail = 0;
            data->queued = 0;
            data->overrun = 0;
            data->channel_full = 0;
            data->fork_read_fd = fork_channel(object, data, fd) == 0 ? fd : -1;
        } else if (data->fork_read_fd >= 0) {
            int descriptor_flags = fcntl(fd, F_GETFD);
            guest_fd_retire(fd);
            if (dup2(data->fork_read_fd, fd) == fd && descriptor_flags >= 0)
                (void)fcntl(fd, F_SETFD, descriptor_flags);
        }
    }
    /* The slots still hold every object: these puts free nothing. */
    for (fd = 0; fd < GUEST_FD_SLOTS; ++fd) {
        guest_fd_put(fork_held[fd]);
        fork_held[fd] = 0;
    }
}
