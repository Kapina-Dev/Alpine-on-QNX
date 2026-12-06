#include "linuxemu.h"
#include "guest_fd.h"
#include "guest_cred.h"
#include "guest_pid.h"
#include "linux_netlink.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define LINUX_NR_SOCKETCALL 102
#define LINUX_NR_SOCKET 281
#define LINUX_NR_BIND 282
#define LINUX_NR_CONNECT 283
#define LINUX_NR_LISTEN 284
#define LINUX_NR_ACCEPT 285
#define LINUX_NR_GETSOCKNAME 286
#define LINUX_NR_GETPEERNAME 287
#define LINUX_NR_SOCKETPAIR 288
#define LINUX_NR_SEND 289
#define LINUX_NR_SENDTO 290
#define LINUX_NR_RECV 291
#define LINUX_NR_RECVFROM 292
#define LINUX_NR_SHUTDOWN 293
#define LINUX_NR_SETSOCKOPT 294
#define LINUX_NR_GETSOCKOPT 295
#define LINUX_NR_SENDMSG 296
#define LINUX_NR_RECVMSG 297
#define LINUX_NR_RECVMMSG 365
#define LINUX_NR_ACCEPT4 366
#define LINUX_NR_SENDMMSG 374

#define LINUX_AF_UNIX 1
#define LINUX_AF_INET 2
#define LINUX_AF_INET6 10
#define LINUX_AF_NETLINK 16
#define LINUX_SOCK_TYPE_MASK 0x0fu
#define LINUX_SOCK_NONBLOCK 0x00000800u
#define LINUX_SOCK_CLOEXEC 0x00080000u
#define LINUX_SOL_SOCKET 1
#define LINUX_SOL_IP 0
#define LINUX_SOL_TCP 6
#define LINUX_SCM_RIGHTS 1
#define LINUX_SO_PEERCRED 17
#define LINUX_MSG_CMSG_CLOEXEC 0x40000000u
#define LINUX_ENOPROTOOPT 92
#define LINUX_EOPNOTSUPP 95
#define LINUX_EAFNOSUPPORT 97
#define LINUX_ECONNREFUSED 111
#define LINUX_UNIX_PATH_MAX 108

struct linux_msghdr {
    uint32_t name;
    uint32_t name_length;
    uint32_t iov;
    uint32_t iov_count;
    uint32_t control;
    uint32_t control_length;
    uint32_t flags;
};

struct linux_cmsghdr {
    uint32_t length;
    int32_t level;
    int32_t type;
};

static size_t linux_cmsg_align(size_t length)
{
    return (length + 3u) & ~3u;
}

static int32_t socket_result(ssize_t result)
{
    return result < 0 ? -(int32_t)linux_errno_number(errno) :
        (int32_t)result;
}

static int host_domain(int linux_domain)
{
    switch (linux_domain) {
    case LINUX_AF_UNIX: return AF_UNIX;
    case LINUX_AF_INET: return AF_INET;
    case LINUX_AF_INET6: return AF_INET6;
    default: return -1;
    }
}

static int linux_domain(int host)
{
    if (host == AF_UNIX) return LINUX_AF_UNIX;
    if (host == AF_INET) return LINUX_AF_INET;
    if (host == AF_INET6) return LINUX_AF_INET6;
    return -1;
}

static int socket_type(uint32_t linux_type, int *host_type, int *status_flags,
    int *descriptor_flags)
{
    uint32_t flags = linux_type & ~LINUX_SOCK_TYPE_MASK;
    int type = linux_type & LINUX_SOCK_TYPE_MASK;
    if ((flags & ~(LINUX_SOCK_NONBLOCK | LINUX_SOCK_CLOEXEC)) != 0 ||
        type < SOCK_STREAM || type > SOCK_SEQPACKET) return -1;
    *host_type = type;
    *status_flags = (flags & LINUX_SOCK_NONBLOCK) != 0 ? O_NONBLOCK : 0;
    *descriptor_flags = (flags & LINUX_SOCK_CLOEXEC) != 0 ? FD_CLOEXEC : 0;
    return 0;
}

static int configure_socket(int fd, int status_flags, int descriptor_flags)
{
    int current;
    if (status_flags != 0) {
        current = fcntl(fd, F_GETFL);
        if (current < 0 || fcntl(fd, F_SETFL, current | status_flags) != 0)
            return -1;
    }
    if (descriptor_flags != 0) {
        current = fcntl(fd, F_GETFD);
        if (current < 0 || fcntl(fd, F_SETFD,
                current | descriptor_flags) != 0) return -1;
    }
    return 0;
}

static size_t bounded_string_length(const char *text, size_t limit)
{
    size_t length = 0;
    while (length != limit && text[length] != '\0') length++;
    return length;
}

/* Linux's getsockname, getpeername, accept and recvfrom return an AF_UNIX
   name as it was given to bind ("sock", relative to the binder's cwd).
   QNX knows only the host path Linuxemu bound, which converts back to an
   absolute guest path.  So each bind records its guest spelling by host
   path, and store_address returns the spelling recorded for that path.
   A host path names at most one bound socket at a time, and the latest
   bind of a path replaces the record.  Known limits: the records live in
   this process (fork children inherit them; after an exec, or for a name
   bound by another process, the absolute guest path is returned) and only
   the last BOUND_NAMES binds are kept.

   No lock: a writer takes a slot by moving its sequence from even to odd
   with a compare-and-swap (and records nothing if another writer holds
   it), and a reader keeps a copy only when the sequence was even and
   unchanged around the copy. */
#define BOUND_NAMES 16

struct bound_name {
    volatile unsigned sequence;
    char host[sizeof(((struct sockaddr_un *)0)->sun_path) + 1];
    char guest[LINUX_UNIX_PATH_MAX + 1];
};

static struct bound_name bound_names[BOUND_NAMES];
static volatile unsigned bound_name_next;

/* A consistent copy of slot's host and guest names, or 0. */
static int bound_name_read(struct bound_name *slot, char *host, char *guest)
{
    unsigned sequence = slot->sequence;
    if (sequence == 0 || (sequence & 1u) != 0) return 0;
    __sync_synchronize();
    memcpy(host, slot->host, sizeof(slot->host));
    memcpy(guest, slot->guest, sizeof(slot->guest));
    __sync_synchronize();
    return slot->sequence == sequence;
}

static void bound_name_record(const char *host_path, const char *guest_name)
{
    char host[sizeof(bound_names[0].host)];
    char guest[sizeof(bound_names[0].guest)];
    struct bound_name *slot = 0;
    unsigned sequence;
    size_t i;

    if (strlen(host_path) >= sizeof(host) ||
        strlen(guest_name) >= sizeof(guest)) return;
    for (i = 0; i != BOUND_NAMES && slot == 0; ++i)
        if (bound_name_read(&bound_names[i], host, guest) &&
                strcmp(host, host_path) == 0)
            slot = &bound_names[i];
    if (slot == 0)
        slot = &bound_names[__sync_fetch_and_add(&bound_name_next, 1u) %
            BOUND_NAMES];
    sequence = slot->sequence;
    if ((sequence & 1u) != 0 ||
        !__sync_bool_compare_and_swap(&slot->sequence, sequence,
            sequence + 1u)) return;
    __sync_synchronize();
    strcpy(slot->host, host_path);
    strcpy(slot->guest, guest_name);
    __sync_synchronize();
    slot->sequence = sequence + 2u;
}

/* The guest spelling recorded for host_path (host_length bytes, not
   terminated) into guest (LINUX_UNIX_PATH_MAX + 1 bytes), or 0. */
static int bound_name_find(const char *host_path, size_t host_length,
    char *guest)
{
    char host[sizeof(bound_names[0].host)];
    size_t i;

    if (host_length >= sizeof(host)) return 0;
    for (i = 0; i != BOUND_NAMES; ++i)
        if (bound_name_read(&bound_names[i], host, guest) &&
                strlen(host) == host_length &&
                memcmp(host, host_path, host_length) == 0)
            return 1;
    return 0;
}

static int guest_address(const void *guest, uint32_t guest_length,
    int bind_address, struct sockaddr_storage *host, socklen_t *host_length)
{
    uint16_t family;
    int mapped;
    if (guest == 0 || guest_length < 2) return -EFAULT;
    memcpy(&family, guest, sizeof(family));
    mapped = host_domain(family);
    if (mapped < 0) return -LINUX_EAFNOSUPPORT;
    memset(host, 0, sizeof(*host));
    if (family == LINUX_AF_INET) {
        struct sockaddr_in *address = (struct sockaddr_in *)host;
        if (guest_length < 16) return -EINVAL;
        address->sin_len = sizeof(*address);
        address->sin_family = AF_INET;
        memcpy(&address->sin_port, (const unsigned char *)guest + 2, 14);
        *host_length = sizeof(*address);
    } else if (family == LINUX_AF_INET6) {
        struct sockaddr_in6 *address = (struct sockaddr_in6 *)host;
        if (guest_length < 28) return -EINVAL;
        address->sin6_len = sizeof(*address);
        address->sin6_family = AF_INET6;
        memcpy(&address->sin6_port, (const unsigned char *)guest + 2, 26);
        *host_length = sizeof(*address);
    } else {
        struct sockaddr_un *address = (struct sockaddr_un *)host;
        size_t path_length = guest_length - 2;
        size_t actual_length;
        char guest_path[LINUX_UNIX_PATH_MAX + 1];
        char host_path[PATH_MAX];
        if (path_length > LINUX_UNIX_PATH_MAX) return -EINVAL;
        if (path_length == 0) {
            address->sun_len = offsetof(struct sockaddr_un, sun_path);
            address->sun_family = AF_UNIX;
            *host_length = address->sun_len;
            return 0;
        }
        if (((const unsigned char *)guest)[2] == '\0')
            return -LINUX_EOPNOTSUPP;
        actual_length = bounded_string_length(
            (const char *)guest + 2, path_length);
        memcpy(guest_path, (const unsigned char *)guest + 2, actual_length);
        guest_path[actual_length] = '\0';
        {
            int synthetic;
            if (guest_path_lookup(0, guest_path, bind_address, 0, host_path,
                    sizeof(host_path), &synthetic) != 0 ||
                    (synthetic && guest_path_refuse(host_path, bind_address ?
                        GUEST_PATH_REFUSE_BIND : GUEST_PATH_REFUSE_USE) != 0))
                return -(int32_t)linux_errno_number(errno);
        }
        actual_length = strlen(host_path);
        if (actual_length >= sizeof(address->sun_path)) return -ENAMETOOLONG;
        memcpy(address->sun_path, host_path, actual_length + 1);
        address->sun_len = (uint8_t)(offsetof(struct sockaddr_un, sun_path) +
            actual_length);
        address->sun_family = AF_UNIX;
        *host_length = address->sun_len;
    }
    return 0;
}

static int store_address(void *guest, uint32_t *guest_length,
    const struct sockaddr *host, socklen_t host_length)
{
    unsigned char converted[128];
    uint32_t capacity;
    uint32_t required;
    uint16_t family;
    int mapped;
    if (guest_length == 0) return guest == 0 ? 0 : -EFAULT;
    memcpy(&capacity, guest_length, sizeof(capacity));
    mapped = linux_domain(host->sa_family);
    if (mapped < 0) return -LINUX_EAFNOSUPPORT;
    family = (uint16_t)mapped;
    if (mapped == LINUX_AF_INET) required = 16;
    else if (mapped == LINUX_AF_INET6) required = 28;
    else {
        const struct sockaddr_un *address =
            (const struct sockaddr_un *)host;
        const char *path = address->sun_path;
        const char *root = guest_path_root();
        size_t available = host_length > offsetof(struct sockaddr_un, sun_path) ?
            host_length - offsetof(struct sockaddr_un, sun_path) : 0;
        size_t path_length;
        size_t root_length = strlen(root);
        char bound[LINUX_UNIX_PATH_MAX + 1];
        if (available > sizeof(address->sun_path))
            available = sizeof(address->sun_path);
        path_length = bounded_string_length(path, available);
        if (path_length != 0 && bound_name_find(path, path_length, bound)) {
            path = bound;
            path_length = strlen(bound);
        } else if (path_length >= root_length &&
            memcmp(path, root, root_length) == 0 &&
            (path_length == root_length || path[root_length] == '/')) {
            path += root_length;
            path_length -= root_length;
            if (path_length == 0) { path = "/"; path_length = 1; }
        }
        required = (uint32_t)(2 + path_length + (path_length != 0 ? 1 : 0));
        if (required > sizeof(converted)) return -EINVAL;
        memset(converted, 0, required);
        memcpy(converted, &family, 2);
        if (path_length != 0) memcpy(converted + 2, path, path_length);
        if (guest != 0 && capacity != 0)
            memcpy(guest, converted, capacity < required ? capacity : required);
        memcpy(guest_length, &required, sizeof(required));
        return 0;
    }
    if (required > sizeof(converted)) return -EINVAL;
    memset(converted, 0, required);
    memcpy(converted, &family, 2);
    if (required > 2) memcpy(converted + 2,
        (const unsigned char *)host + 2, required - 2);
    if (guest != 0 && capacity != 0)
        memcpy(guest, converted, capacity < required ? capacity : required);
    memcpy(guest_length, &required, sizeof(required));
    return 0;
}

static int message_flags(uint32_t linux_flags, int *host_flags)
{
    uint32_t known = 0x00000001u | 0x00000002u | 0x00000004u |
        0x00000008u | 0x00000020u | 0x00000040u | 0x00000080u |
        0x00000100u | 0x00004000u | 0x00010000u |
        LINUX_MSG_CMSG_CLOEXEC;
    int result = 0;
    if ((linux_flags & ~known) != 0) return -1;
    if (linux_flags & 0x0001u) result |= MSG_OOB;
    if (linux_flags & 0x0002u) result |= MSG_PEEK;
    if (linux_flags & 0x0004u) result |= MSG_DONTROUTE;
    if (linux_flags & 0x0008u) result |= MSG_CTRUNC;
    if (linux_flags & 0x0020u) result |= MSG_TRUNC;
    if (linux_flags & 0x0040u) result |= MSG_DONTWAIT;
    if (linux_flags & 0x0080u) result |= MSG_EOR;
    if (linux_flags & 0x0100u) result |= MSG_WAITALL;
    if (linux_flags & 0x4000u) result |= MSG_NOSIGNAL;
#ifdef MSG_WAITFORONE
    if (linux_flags & 0x10000u) result |= MSG_WAITFORONE;
#else
    if (linux_flags & 0x10000u) return -1;
#endif
    *host_flags = result;
    return 0;
}

/* Linux SCM_MAX_FD: the most fds one sendmsg passes. */
#define LINUX_SCM_MAX_FD 253

/* What a send with companions must release after sendmsg: the descriptor
   map fd and the references that keep the companions open. */
struct sent_rights {
    int map_fd;
    int held_count;
    struct guest_fd_object **held;
};

static void release_sent_rights(struct sent_rights *rights)
{
    guest_fd_rights_sent(rights->map_fd, rights->held, rights->held_count);
    rights->map_fd = -1;
    rights->held_count = 0;
}

/* An inotify fd (typed, or native with /dev/fsnotify's identity). */
static int is_inotify_fd(int fd)
{
    struct guest_fd_object *object = guest_fd_acquire(fd);
    int found = object != 0 &&
        guest_fd_object_type(object) == GUEST_FD_INOTIFY;
    guest_fd_put(object);
    return found || linux_inotify_is_native(fd);
}

/* Converts the guest's SCM_RIGHTS control data.  *allocation is what the
   caller frees; host->msg_control and msg_controllen are set.  When a sent
   fd has companions (guest_fd_rights_extra), all the guest's fds go into
   one message followed by the companions and the descriptor map, built in
   room after the plain conversion inside the same allocation.  An inotify
   fd fails the call (number and arguments are the guest's sendmsg or
   sendmmsg, for the diagnostic) before anything is sent: QNX cannot pass
   one, and its receiver would fail EACCES and lose the message. */
static int send_control(const void *guest_control, uint32_t guest_length,
    void **allocation, struct msghdr *host, struct sent_rights *rights,
    uint32_t number, const uint32_t *arguments)
{
    const unsigned char *guest = guest_control;
    size_t guest_offset = 0;
    size_t required = 0;
    size_t descriptor_total = 0, merged_space, extra_capacity;
    unsigned char *converted;
    size_t host_offset = 0;
    struct cmsghdr *merged;
    int *merged_fds, extra_count, has_inotify = 0;
    while (guest_offset != guest_length) {
        struct linux_cmsghdr header;
        size_t payload_length;
        size_t space, i;
        if (guest_length - guest_offset < sizeof(header))
            return -EINVAL;
        memcpy(&header, guest + guest_offset, sizeof(header));
        if (header.length < sizeof(header) ||
            header.length > guest_length - guest_offset)
            return -EINVAL;
        if (header.level != LINUX_SOL_SOCKET ||
            header.type != LINUX_SCM_RIGHTS)
            return -LINUX_EOPNOTSUPP;
        payload_length = header.length - sizeof(header);
        if (payload_length == 0 || payload_length % sizeof(int) != 0)
            return -EINVAL;
        for (i = 0; i != payload_length / sizeof(int) && !has_inotify; ++i) {
            int fd;
            memcpy(&fd, guest + guest_offset + sizeof(header) +
                i * sizeof(int), sizeof(fd));
            has_inotify = is_inotify_fd(fd);
        }
        space = linux_cmsg_align(header.length);
        if (space > guest_length - guest_offset) {
            if (header.length != guest_length - guest_offset) return -EINVAL;
            space = header.length;
        }
        descriptor_total += payload_length / sizeof(int);
        if (descriptor_total > LINUX_SCM_MAX_FD) return -EINVAL;
        required += CMSG_SPACE(payload_length);
        guest_offset += space;
    }
    if (has_inotify)
        return linux_report_unsupported(number, LINUX_EOPNOTSUPP,
            "inotify fd in SCM_RIGHTS: QNX cannot pass it", arguments);
    /* At most 253 fds, so none of these sizes can overflow. */
    extra_capacity = descriptor_total * GUEST_FD_COMPANIONS_MAX + 1;
    merged_space = CMSG_SPACE((descriptor_total + extra_capacity) *
        sizeof(int));
    converted = calloc(1, required + merged_space +
        descriptor_total * sizeof(struct guest_fd_object *));
    if (converted == 0) return -ENOMEM;
    merged = (struct cmsghdr *)(converted + required);
    merged_fds = (int *)CMSG_DATA(merged);
    rights->held = (struct guest_fd_object **)(converted + required +
        merged_space);
    guest_offset = 0;
    while (guest_offset != guest_length) {
        struct linux_cmsghdr header;
        struct cmsghdr *host_header;
        size_t payload_length;
        size_t guest_space;
        memcpy(&header, guest + guest_offset, sizeof(header));
        payload_length = header.length - sizeof(header);
        host_header = (struct cmsghdr *)(converted + host_offset);
        host_header->cmsg_len = CMSG_LEN(payload_length);
        host_header->cmsg_level = SOL_SOCKET;
        host_header->cmsg_type = SCM_RIGHTS;
        memcpy(CMSG_DATA(host_header), guest + guest_offset + sizeof(header),
            payload_length);
        memcpy(merged_fds, CMSG_DATA(host_header), payload_length);
        merged_fds += payload_length / sizeof(int);
        host_offset += CMSG_SPACE(payload_length);
        guest_space = linux_cmsg_align(header.length);
        guest_offset += guest_space <= guest_length - guest_offset ?
            guest_space : header.length;
    }
    merged_fds = (int *)CMSG_DATA(merged);
    extra_count = guest_fd_rights_extra(merged_fds, (int)descriptor_total,
        merged_fds + descriptor_total, rights->held, &rights->held_count);
    if (extra_count < 0) {
        int saved_errno = errno;
        free(converted);
        rights->held = 0;
        return -(int32_t)linux_errno_number(saved_errno);
    }
    *allocation = converted;
    if (extra_count == 0) {
        host->msg_control = converted;
        host->msg_controllen = required;
        return 0;
    }
    rights->map_fd = merged_fds[descriptor_total + (size_t)extra_count - 1];
    merged->cmsg_len = CMSG_LEN((descriptor_total + (size_t)extra_count) *
        sizeof(int));
    merged->cmsg_level = SOL_SOCKET;
    merged->cmsg_type = SCM_RIGHTS;
    host->msg_control = merged;
    host->msg_controllen = CMSG_SPACE((descriptor_total +
        (size_t)extra_count) * sizeof(int));
    return 0;
}

static int receive_control(const struct msghdr *host, void *guest_control,
    uint32_t guest_capacity, int close_on_exec, uint32_t *guest_length,
    uint32_t *linux_flags)
{
    struct cmsghdr *header;
    unsigned char *guest = guest_control;
    size_t guest_offset = 0;
    for (header = CMSG_FIRSTHDR(host); header != 0;
            header = CMSG_NXTHDR(host, header)) {
        struct linux_cmsghdr converted;
        size_t minimum = CMSG_LEN(0);
        size_t payload_length;
        size_t converted_length;
        size_t converted_space;
        size_t index;
        size_t fit;
        int *descriptors;
        int guest_count;
        if (header->cmsg_len < minimum) return -EINVAL;
        if (header->cmsg_level != SOL_SOCKET ||
            header->cmsg_type != SCM_RIGHTS)
            return -LINUX_EOPNOTSUPP;
        payload_length = header->cmsg_len - minimum;
        if (payload_length == 0 || payload_length % sizeof(int) != 0)
            return -EINVAL;
        descriptors = (int *)CMSG_DATA(header);
        /* Strips a Linuxemu sender's companions and descriptor map (their
           slots become -1, so close_received_rights skips them) and gives
           each fd its object.  -1: a received fd landed in the hidden
           range, so the guest is out of numbers; all are closed and
           MSG_CTRUNC reported, as Linux does when it cannot install a
           received fd. */
        guest_count = guest_fd_rights_received(descriptors,
            (int)(payload_length / sizeof(int)));
        if (guest_count < 0) {
            *linux_flags |= 0x0008u;
            continue;
        }
        payload_length = (size_t)guest_count * sizeof(int);
        /* As Linux: the fds that fit the guest's remaining buffer are
           installed, the rest closed, and MSG_CTRUNC reported.  The host
           buffer has room for the extra fds, so a short guest buffer is
           met here rather than by the host's own truncation. */
        fit = guest_capacity - guest_offset < sizeof(converted) ? 0 :
            (guest_capacity - guest_offset - sizeof(converted)) / sizeof(int);
        if (fit < (size_t)guest_count) {
            *linux_flags |= 0x0008u;
            for (index = fit; index != (size_t)guest_count; ++index) {
                guest_fd_clear(descriptors[index]);
                close(descriptors[index]);
                descriptors[index] = -1;
            }
            payload_length = fit * sizeof(int);
            if (fit == 0) continue;
        }
        if (close_on_exec)
            for (index = 0; index != payload_length / sizeof(int); ++index) {
                int flags = fcntl(descriptors[index], F_GETFD);
                if (flags < 0 || fcntl(descriptors[index], F_SETFD,
                        flags | FD_CLOEXEC) != 0)
                    return -(int32_t)linux_errno_number(errno);
            }
        converted_length = sizeof(converted) + payload_length;
        converted_space = linux_cmsg_align(converted_length);
        if (converted_space > guest_capacity - guest_offset) {
            *linux_flags |= 0x0008u;
            for (index = 0; index != payload_length / sizeof(int); ++index)
                close(descriptors[index]);
            continue;
        }
        converted.length = (uint32_t)converted_length;
        converted.level = LINUX_SOL_SOCKET;
        converted.type = LINUX_SCM_RIGHTS;
        memset(guest + guest_offset, 0, converted_space);
        memcpy(guest + guest_offset, &converted, sizeof(converted));
        memcpy(guest + guest_offset + sizeof(converted), descriptors,
            payload_length);
        guest_offset += converted_space;
    }
    *guest_length = (uint32_t)guest_offset;
    return 0;
}

static void close_received_rights(const struct msghdr *host)
{
    struct cmsghdr *header;
    for (header = CMSG_FIRSTHDR(host); header != 0;
            header = CMSG_NXTHDR(host, header)) {
        size_t minimum = CMSG_LEN(0);
        size_t payload_length;
        size_t index;
        int *descriptors;
        if (header->cmsg_len < minimum || header->cmsg_level != SOL_SOCKET ||
            header->cmsg_type != SCM_RIGHTS) continue;
        payload_length = header->cmsg_len - minimum;
        if (payload_length % sizeof(int) != 0) continue;
        descriptors = (int *)CMSG_DATA(header);
        for (index = 0; index != payload_length / sizeof(int); ++index)
            close(descriptors[index]);
    }
}

static uint32_t linux_message_flags(int host_flags)
{
    uint32_t result = 0;
    if (host_flags & MSG_OOB) result |= 0x0001u;
    if (host_flags & MSG_PEEK) result |= 0x0002u;
    if (host_flags & MSG_DONTROUTE) result |= 0x0004u;
    if (host_flags & MSG_CTRUNC) result |= 0x0008u;
    if (host_flags & MSG_TRUNC) result |= 0x0020u;
    if (host_flags & MSG_DONTWAIT) result |= 0x0040u;
    if (host_flags & MSG_EOR) result |= 0x0080u;
    if (host_flags & MSG_WAITALL) result |= 0x0100u;
    return result;
}

static int socket_option(int linux_level, int linux_option, int *host_level,
    int *host_option)
{
    if (linux_level == LINUX_SOL_SOCKET) {
        *host_level = SOL_SOCKET;
        switch (linux_option) {
        case 1: *host_option = SO_DEBUG; return 0;
        case 2: *host_option = SO_REUSEADDR; return 0;
        case 3: *host_option = SO_TYPE; return 0;
        case 4: *host_option = SO_ERROR; return 0;
        case 5: *host_option = SO_DONTROUTE; return 0;
        case 6: *host_option = SO_BROADCAST; return 0;
        case 7: *host_option = SO_SNDBUF; return 0;
        case 8: *host_option = SO_RCVBUF; return 0;
        case 9: *host_option = SO_KEEPALIVE; return 0;
        case 10: *host_option = SO_OOBINLINE; return 0;
        case 13: *host_option = SO_LINGER; return 0;
        case 15: *host_option = SO_REUSEPORT; return 0;
        case 18: *host_option = SO_RCVLOWAT; return 0;
        case 19: *host_option = SO_SNDLOWAT; return 0;
        case 20: *host_option = SO_RCVTIMEO; return 0;
        case 21: *host_option = SO_SNDTIMEO; return 0;
        case 30: *host_option = SO_ACCEPTCONN; return 0;
        default: return -1;
        }
    }
    if (linux_level == LINUX_SOL_IP) {
        *host_level = IPPROTO_IP;
        switch (linux_option) {
        case 1: *host_option = IP_TOS; return 0;
        case 2: *host_option = IP_TTL; return 0;
        case 3: *host_option = IP_HDRINCL; return 0;
        case 4: *host_option = IP_OPTIONS; return 0;
        case 32: *host_option = IP_MULTICAST_IF; return 0;
        case 33: *host_option = IP_MULTICAST_TTL; return 0;
        case 34: *host_option = IP_MULTICAST_LOOP; return 0;
        case 35: *host_option = IP_ADD_MEMBERSHIP; return 0;
        case 36: *host_option = IP_DROP_MEMBERSHIP; return 0;
        default: return -1;
        }
    }
    if (linux_level == LINUX_SOL_TCP) {
        *host_level = IPPROTO_TCP;
        switch (linux_option) {
        case 1: *host_option = TCP_NODELAY; return 0;
        case 2: *host_option = TCP_MAXSEG; return 0;
        case 4: *host_option = TCP_KEEPALIVE; return 0;
        default: return -1;
        }
    }
    return -1;
}

/* QNX's AF_UNIX stream defaults (SO_SNDBUF 7168, SO_RCVBUF 5120) let a
   sender queue more unread data than the receiver's buffer holds.  A
   descriptor-bearing message that no longer fits is then dropped, payload
   included, while sendmsg reports success; Linux never loses it.  A large
   receive buffer keeps every sender's backlog within the receiver's space.
   Accepted sockets inherit it from the listener.  Best effort: a refusal
   leaves QNX's default. */
#define UNIX_STREAM_RECEIVE_BUFFER (256 * 1024)

static void widen_unix_receive_buffer(int fd, int domain, int type)
{
    int size = UNIX_STREAM_RECEIVE_BUFFER;
    if (domain != AF_UNIX) return;
    if (type != SOCK_STREAM
#ifdef SOCK_SEQPACKET
        && type != SOCK_SEQPACKET
#endif
        ) return;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
}

static int32_t make_socket(uint32_t *arguments)
{
    int domain = host_domain((int)arguments[0]);
    int type, status_flags, descriptor_flags;
    int fd;
    if ((int)arguments[0] == LINUX_AF_NETLINK)
        return linux_netlink_socket((int)arguments[1], (int)arguments[2]);
    if (domain < 0 || socket_type(arguments[1], &type, &status_flags,
            &descriptor_flags) != 0) return -EINVAL;
    fd = guest_fd_admit(socket(domain, type, (int)arguments[2]));
    if (fd < 0) return -(int32_t)linux_errno_number(errno);
    guest_fd_clear(fd);
    widen_unix_receive_buffer(fd, domain, type);
    if (configure_socket(fd, status_flags, descriptor_flags) != 0) {
        int saved_errno = errno; close(fd); errno = saved_errno;
        return -(int32_t)linux_errno_number(errno);
    }
    return fd;
}

/* The host file a converted AF_UNIX name refers to exists. */
static int unix_path_exists(const struct sockaddr_un *address)
{
    struct stat status;
    int saved_errno = errno;
    int exists = address->sun_path[0] != '\0' &&
        stat(address->sun_path, &status) == 0;
    errno = saved_errno;
    return exists;
}

/* bind, connect, getsockname, getpeername on a netlink fd. */
static int32_t netlink_address_call(struct guest_fd_object *object,
    uint32_t number, uint32_t *arguments)
{
    if (number == LINUX_NR_BIND)
        return linux_netlink_bind(object, (const void *)arguments[1],
            arguments[2]);
    if (number == LINUX_NR_CONNECT)
        return linux_netlink_connect(object, (const void *)arguments[1],
            arguments[2]);
    return linux_netlink_getname(object, number == LINUX_NR_GETPEERNAME,
        (void *)arguments[1], (uint32_t *)arguments[2]);
}

static int32_t address_call(uint32_t number, uint32_t *arguments)
{
    struct sockaddr_storage address;
    socklen_t length;
    int converted;
    struct guest_fd_object *netlink = linux_netlink_acquire((int)arguments[0]);
    if (netlink != 0) {
        int32_t result = netlink_address_call(netlink, number, arguments);
        guest_fd_put(netlink);
        return result;
    }
    if (number == LINUX_NR_BIND || number == LINUX_NR_CONNECT) {
        converted = guest_address((void *)arguments[1], arguments[2],
            number == LINUX_NR_BIND, &address, &length);
        if (converted != 0) return converted;
        if (number == LINUX_NR_BIND) {
            const char *name = (const char *)arguments[1];
            char guest_name[LINUX_UNIX_PATH_MAX + 1];
            size_t name_length;
            if (bind((int)arguments[0], (struct sockaddr *)&address,
                    length) != 0) return socket_result(-1);
            /* guest_address accepted it: a pathname name has a length of
               3 to 110 bytes. */
            if (address.ss_family == AF_UNIX && arguments[2] > 2) {
                name_length = bounded_string_length(name + 2,
                    arguments[2] - 2);
                memcpy(guest_name, name + 2, name_length);
                guest_name[name_length] = '\0';
                bound_name_record(
                    ((const struct sockaddr_un *)&address)->sun_path,
                    guest_name);
                /* The new socket node belongs to the binder. */
                linux_owner_created(
                    ((const struct sockaddr_un *)&address)->sun_path);
            }
            return 0;
        }
        if (connect((int)arguments[0], (struct sockaddr *)&address,
                length) == 0) return 0;
        /* QNX finds AF_UNIX names in io-pkt's namespace and reports any
           other file as missing; Linux refuses a path that exists but
           has no listening socket with ECONNREFUSED. */
        if (errno == ENOENT && address.ss_family == AF_UNIX &&
                unix_path_exists((const struct sockaddr_un *)&address))
            return -LINUX_ECONNREFUSED;
        return socket_result(-1);
    }
    length = sizeof(address);
    converted = number == LINUX_NR_GETSOCKNAME ?
        getsockname((int)arguments[0], (struct sockaddr *)&address, &length) :
        getpeername((int)arguments[0], (struct sockaddr *)&address, &length);
    if (converted != 0) return -(int32_t)linux_errno_number(errno);
    return store_address((void *)arguments[1], (uint32_t *)arguments[2],
        (struct sockaddr *)&address, length);
}

static int32_t accept_socket(uint32_t *arguments, int with_flags)
{
    struct sockaddr_storage address;
    socklen_t length = sizeof(address);
    int status_flags = 0, descriptor_flags = 0, ignored_type;
    int fd;
    int converted;
    struct guest_fd_object *netlink = linux_netlink_acquire((int)arguments[0]);
    if (netlink != 0) {
        guest_fd_put(netlink);
        return linux_netlink_unsupported();
    }
    /* The flags share bits with the socket type, so they are checked on
       their own: accept4(..., 1) must not pass as SOCK_STREAM. */
    if (with_flags && ((arguments[3] & ~(LINUX_SOCK_NONBLOCK |
            LINUX_SOCK_CLOEXEC)) != 0 ||
            socket_type(SOCK_STREAM | arguments[3], &ignored_type,
            &status_flags, &descriptor_flags) != 0)) return -EINVAL;
    fd = guest_fd_admit(accept((int)arguments[0], arguments[1] == 0 ? 0 :
        (struct sockaddr *)&address, arguments[1] == 0 ? 0 : &length));
    if (fd < 0) return -(int32_t)linux_errno_number(errno);
    guest_fd_clear(fd);
    if (configure_socket(fd, status_flags, descriptor_flags) != 0) {
        int saved_errno = errno; close(fd); errno = saved_errno;
        return -(int32_t)linux_errno_number(errno);
    }
    if (arguments[1] != 0) {
        converted = store_address((void *)arguments[1],
            (uint32_t *)arguments[2], (struct sockaddr *)&address, length);
        if (converted != 0) { close(fd); return converted; }
    }
    return fd;
}

static int32_t socket_pair(uint32_t *arguments)
{
    int domain = host_domain((int)arguments[0]);
    int type, status_flags, descriptor_flags;
    int descriptors[2];
    if (arguments[3] == 0) return -EFAULT;
    if ((int)arguments[0] == LINUX_AF_NETLINK)
        return linux_netlink_socketpair();
    if (domain < 0 || socket_type(arguments[1], &type, &status_flags,
            &descriptor_flags) != 0) return -EINVAL;
    if (socketpair(domain, type, (int)arguments[2], descriptors) != 0)
        return -(int32_t)linux_errno_number(errno);
    if (guest_fd_is_hidden(descriptors[0]) || guest_fd_is_hidden(descriptors[1])) {
        close(descriptors[0]);
        close(descriptors[1]);
        return -EMFILE;
    }
    guest_fd_clear(descriptors[0]);
    guest_fd_clear(descriptors[1]);
    widen_unix_receive_buffer(descriptors[0], domain, type);
    widen_unix_receive_buffer(descriptors[1], domain, type);
    if (configure_socket(descriptors[0], status_flags, descriptor_flags) != 0 ||
        configure_socket(descriptors[1], status_flags, descriptor_flags) != 0) {
        int saved_errno = errno;
        close(descriptors[0]); close(descriptors[1]); errno = saved_errno;
        return -(int32_t)linux_errno_number(errno);
    }
    memcpy((void *)arguments[3], descriptors, sizeof(descriptors));
    return 0;
}

/* send, sendto, recv, recvfrom on a netlink fd. */
static int32_t netlink_transfer(struct guest_fd_object *object,
    uint32_t number, uint32_t *arguments)
{
    struct iovec vector;
    vector.iov_base = (void *)arguments[1];
    vector.iov_len = arguments[2];
    if (number == LINUX_NR_SEND || number == LINUX_NR_SENDTO)
        return linux_netlink_sendmsg(object, (int)arguments[0], &vector, 1,
            number == LINUX_NR_SENDTO ? (const void *)arguments[4] : 0,
            number == LINUX_NR_SENDTO ? arguments[5] : 0, arguments[3]);
    if (number == LINUX_NR_RECVFROM && arguments[4] != 0 && arguments[5] == 0)
        return -EFAULT;
    return linux_netlink_recvmsg(object, (int)arguments[0], &vector, 1,
        arguments[3], 0,
        number == LINUX_NR_RECVFROM ? (void *)arguments[4] : 0,
        number == LINUX_NR_RECVFROM ? (uint32_t *)arguments[5] : 0);
}

static int32_t transfer(uint32_t number, uint32_t *arguments)
{
    int flags;
    struct sockaddr_storage address;
    socklen_t length;
    int converted;
    ssize_t result;
    struct guest_fd_object *netlink = linux_netlink_acquire((int)arguments[0]);
    if (netlink != 0) {
        int32_t routed = netlink_transfer(netlink, number, arguments);
        guest_fd_put(netlink);
        return routed;
    }
    if (message_flags(arguments[3], &flags) != 0) return -EINVAL;
    if (number == LINUX_NR_SEND)
        result = send((int)arguments[0], (void *)arguments[1], arguments[2],
            flags);
    else if (number == LINUX_NR_RECV)
        result = recv((int)arguments[0], (void *)arguments[1], arguments[2],
            flags);
    else if (number == LINUX_NR_SENDTO) {
        if (arguments[4] == 0 && arguments[5] == 0)
            result = send((int)arguments[0], (void *)arguments[1],
                arguments[2], flags);
        else {
            converted = guest_address((void *)arguments[4], arguments[5], 0,
                &address, &length);
            if (converted != 0) return converted;
            result = sendto((int)arguments[0], (void *)arguments[1],
                arguments[2], flags, (struct sockaddr *)&address, length);
        }
    } else {
        length = sizeof(address);
        result = recvfrom((int)arguments[0], (void *)arguments[1], arguments[2],
            flags, arguments[4] == 0 ? 0 : (struct sockaddr *)&address,
            arguments[4] == 0 ? 0 : &length);
        if (result >= 0 && arguments[4] != 0) {
            converted = store_address((void *)arguments[4],
                (uint32_t *)arguments[5], (struct sockaddr *)&address, length);
            if (converted != 0) return converted;
        }
    }
    return socket_result(result);
}

#define LINUX_TCP_KEEPINTVL 5
#define LINUX_TCP_KEEPCNT 6

/* TCP_KEEPINTVL and TCP_KEEPCNT: QNX's stack has only the idle time per
   socket (TCP_KEEPALIVE, Linux's TCP_KEEPIDLE); the probe interval and count
   are system-wide (net.inet.tcp.keepintvl in half-second ticks, keepcnt).
   A valid value is accepted but not applied, and a read returns the
   system's value (docs/compatibility.md). libuv sets both whenever Node
   enables keepalive, and fails the call on an error. */
static int32_t tcp_keepalive_tuning(uint32_t number, uint32_t *arguments)
{
    int fd = (int)arguments[0];
    int interval = (int)arguments[2] == LINUX_TCP_KEEPINTVL;
    int idle;
    socklen_t idle_length = sizeof(idle);
    int value;

    /* Only a TCP socket has TCP_KEEPALIVE; anything else gets the host's
       error for it (EBADF, ENOTSOCK, ENOPROTOOPT). */
    if (getsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, &idle_length) != 0)
        return -(int32_t)linux_errno_number(errno);
    if (number == LINUX_NR_SETSOCKOPT) {
        if (arguments[4] < sizeof(int)) return -EINVAL;
        if (arguments[3] == 0) return -EFAULT;
        memcpy(&value, (const void *)arguments[3], sizeof(value));
        if (value < 1 || value > (interval ? 32767 : 127)) return -EINVAL;
        return 0;
    } else {
        int system_value;
        size_t system_length = sizeof(system_value);
        uint32_t capacity;
        uint32_t written;
        if (arguments[4] == 0) return -EFAULT;
        memcpy(&capacity, (const void *)arguments[4], sizeof(capacity));
        if ((int32_t)capacity < 0) return -EINVAL;
        if (sysctlbyname(interval ? "net.inet.tcp.keepintvl" :
                "net.inet.tcp.keepcnt", &system_value, &system_length,
                0, 0) != 0)
            return -(int32_t)linux_errno_number(errno);
        value = interval ? system_value / 2 : system_value;
        written = capacity < sizeof(value) ? capacity : sizeof(value);
        if (written != 0) {
            if (arguments[3] == 0) return -EFAULT;
            memcpy((void *)arguments[3], &value, written);
        }
        memcpy((void *)arguments[4], &written, sizeof(written));
        return 0;
    }
}

static int32_t socket_option_call(uint32_t number, uint32_t *arguments)
{
    int level, option;
    socklen_t length;
    int result;
    struct guest_fd_object *netlink = linux_netlink_acquire((int)arguments[0]);
    if (netlink != 0) {
        int32_t routed = number == LINUX_NR_SETSOCKOPT ?
            linux_netlink_setsockopt(netlink, (int)arguments[1],
                (int)arguments[2], (const void *)arguments[3], arguments[4]) :
            linux_netlink_getsockopt(netlink, (int)arguments[1],
                (int)arguments[2], (void *)arguments[3],
                (uint32_t *)arguments[4]);
        guest_fd_put(netlink);
        return routed;
    }
    if (number == LINUX_NR_GETSOCKOPT &&
        (int)arguments[1] == LINUX_SOL_SOCKET &&
        (int)arguments[2] == LINUX_SO_PEERCRED) {
        struct unpcbid host_peer;
        uint32_t capacity;
        uint32_t required = 12;
        int32_t linux_pid;
        uint32_t linux_uid;
        uint32_t linux_gid;
        unsigned char linux_peer[12];
        if (arguments[3] == 0 || arguments[4] == 0) return -EFAULT;
        memcpy(&capacity, (void *)arguments[4], sizeof(capacity));
        length = sizeof(host_peer);
        if (getsockopt((int)arguments[0], 0, LOCAL_PEEREID,
                &host_peer, &length) != 0)
            return -(int32_t)linux_errno_number(errno);
        /* The peer as a guest id (a native peer gets one); 0 if the
           table is full or the peer has exited (Linux keeps the pid it
           recorded at connect; docs/compatibility.md). */
        linux_pid = host_peer.unp_pid > 0 ?
            guest_pid_from_qnx(host_peer.unp_pid) : 0;
        if (linux_pid < 0) linux_pid = 0;
        linux_uid = (uint32_t)host_peer.unp_euid;
        linux_gid = (uint32_t)host_peer.unp_egid;
        /* A guest peer's ids at the time of asking, from its slot (Linux
           records them at connect); a native peer keeps QNX's.  Guest id
           1 is skipped: it is QNX's pid 1 (procnto), never a guest slot. */
        if (!guest_cred_host_mode() && linux_pid > 1) {
            uint32_t ids[4];
            if (guest_pid_cred(linux_pid, ids) == 0) {
                linux_uid = ids[1];
                linux_gid = ids[3];
            }
        }
        memset(linux_peer, 0, sizeof(linux_peer));
        memcpy(linux_peer, &linux_pid, 4);
        memcpy(linux_peer + 4, &linux_uid, 4);
        memcpy(linux_peer + 8, &linux_gid, 4);
        if (capacity != 0)
            memcpy((void *)arguments[3], linux_peer,
                capacity < required ? capacity : required);
        memcpy((void *)arguments[4], &required, sizeof(required));
        return 0;
    }
    if ((int)arguments[1] == LINUX_SOL_TCP &&
        ((int)arguments[2] == LINUX_TCP_KEEPINTVL ||
         (int)arguments[2] == LINUX_TCP_KEEPCNT))
        return tcp_keepalive_tuning(number, arguments);
    if (socket_option((int)arguments[1], (int)arguments[2], &level, &option) != 0)
        return -LINUX_ENOPROTOOPT;
    if (number == LINUX_NR_SETSOCKOPT)
        result = setsockopt((int)arguments[0], level, option,
            (void *)arguments[3], arguments[4]);
    else {
        if (arguments[4] == 0) return -EFAULT;
        memcpy(&length, (void *)arguments[4], sizeof(length));
        result = getsockopt((int)arguments[0], level, option,
            (void *)arguments[3], &length);
        if (result == 0 && (int)arguments[1] == LINUX_SOL_SOCKET &&
            (int)arguments[2] == 4 && arguments[3] != 0 &&
            length >= sizeof(int)) {
            int host_error;
            int linux_error;
            memcpy(&host_error, (void *)arguments[3], sizeof(host_error));
            linux_error = linux_errno_number(host_error);
            memcpy((void *)arguments[3], &linux_error, sizeof(linux_error));
        }
        if (result == 0) memcpy((void *)arguments[4], &length, sizeof(length));
    }
    return result == 0 ? 0 : -(int32_t)linux_errno_number(errno);
}

/* One sendmsg or recvmsg on a guest msghdr copy.  Shared by sendmsg,
   recvmsg, sendmmsg and recvmmsg.  On a successful receive *guest holds the
   updated header and the caller stores it back. */
static int32_t message_one(int fd, int receiving, struct linux_msghdr *header,
    uint32_t linux_flags, uint32_t number, const uint32_t *arguments)
{
    struct linux_msghdr guest = *header;
    struct msghdr host;
    struct sockaddr_storage address;
    socklen_t address_length;
    void *control = 0;
    size_t control_length = 0;
    size_t payload_length = 0;
    struct sent_rights rights = { -1, 0, 0 };
    int flags;
    int converted;
    ssize_t result;
    uint32_t iov_index;
    struct guest_fd_object *netlink = linux_netlink_acquire(fd);
    if (netlink != 0) {
        /* No control messages: a received header reports none. */
        if (!receiving)
            result = linux_netlink_sendmsg(netlink, fd,
                (const struct iovec *)guest.iov, guest.iov_count,
                (const void *)guest.name, guest.name_length, linux_flags);
        else {
            uint32_t name_length = guest.name_length;
            result = linux_netlink_recvmsg(netlink, fd,
                (const struct iovec *)guest.iov, guest.iov_count,
                linux_flags, &guest.flags,
                guest.name != 0 ? (void *)guest.name : 0,
                guest.name != 0 ? &name_length : 0);
            if (result >= 0) {
                guest.name_length = guest.name != 0 ? name_length : 0;
                guest.control_length = 0;
                *header = guest;
            }
        }
        guest_fd_put(netlink);
        return (int32_t)result;
    }
    if (message_flags(linux_flags, &flags) != 0) return -EINVAL;
    memset(&host, 0, sizeof(host));
    host.msg_iov = (struct iovec *)guest.iov;
    host.msg_iovlen = guest.iov_count;
    for (iov_index = 0; iov_index != guest.iov_count; ++iov_index) {
        if (host.msg_iov[iov_index].iov_len > SIZE_MAX - payload_length)
            return -EINVAL;
        payload_length += host.msg_iov[iov_index].iov_len;
    }
    if (!receiving && guest.control_length != 0) {
        if (guest.control == 0) return -EFAULT;
        converted = send_control((void *)guest.control, guest.control_length,
            &control, &host, &rights, number, arguments);
        if (converted != 0) return converted;
    } else if (receiving && guest.control_length != 0) {
        /* Room for the companions and descriptor map a Linuxemu sender
           adds after the guest's fds (stripped again before the guest
           sees them): up to GUEST_FD_COMPANIONS_MAX per fd that fits the
           guest's buffer, plus the map. */
        size_t fd_room = guest.control_length;
        if (fd_room > CMSG_SPACE(LINUX_SCM_MAX_FD * sizeof(int)))
            fd_room = CMSG_SPACE(LINUX_SCM_MAX_FD * sizeof(int));
        control_length = (size_t)guest.control_length +
            fd_room * GUEST_FD_COMPANIONS_MAX + CMSG_SPACE(sizeof(int));
        if (guest.control == 0) return -EFAULT;
        control = calloc(1, control_length);
        if (control == 0) return -ENOMEM;
        host.msg_control = control;
        host.msg_controllen = control_length;
    }
    if (!receiving && guest.name != 0) {
        converted = guest_address((void *)guest.name, guest.name_length, 0,
            &address, &address_length);
        if (converted != 0) {
            release_sent_rights(&rights);
            free(control);
            return converted;
        }
        host.msg_name = &address;
        host.msg_namelen = address_length;
    } else if (receiving && guest.name != 0) {
        host.msg_name = &address;
        host.msg_namelen = sizeof(address);
    }
    result = !receiving ?
        sendmsg(fd, &host, flags) :
        recvmsg(fd, &host, flags);
    if (!receiving) release_sent_rights(&rights);
    if (result < 0) {
        int saved_errno = errno;
        free(control);
        return -(int32_t)linux_errno_number(saved_errno);
    }
    if (receiving) {
        guest.flags = linux_message_flags(host.msg_flags);
        if (guest.name != 0) {
            uint32_t capacity = guest.name_length;
            converted = store_address((void *)guest.name, &capacity,
                (struct sockaddr *)&address, host.msg_namelen);
            if (converted != 0) {
                close_received_rights(&host);
                free(control);
                return converted;
            }
            guest.name_length = capacity;
        }
        if (guest.control_length != 0) {
            uint32_t received_length = 0;
            converted = receive_control(&host, (void *)guest.control,
                guest.control_length,
                (linux_flags & LINUX_MSG_CMSG_CLOEXEC) != 0,
                &received_length, &guest.flags);
            if (converted != 0) {
                close_received_rights(&host);
                free(control);
                return converted;
            }
            guest.control_length = received_length;
        }
        *header = guest;
    }
    free(control);
    return (int32_t)result;
}

static int32_t message_call(uint32_t number, uint32_t *arguments)
{
    struct linux_msghdr guest;
    int32_t result;
    if (arguments[1] == 0) return -EFAULT;
    if (guest_fd_is_hidden((int)arguments[0])) return -EBADF;
    memcpy(&guest, (void *)arguments[1], sizeof(guest));
    result = message_one((int)arguments[0], number == LINUX_NR_RECVMSG,
        &guest, arguments[2], number, arguments);
    if (result >= 0 && number == LINUX_NR_RECVMSG)
        memcpy((void *)arguments[1], &guest, sizeof(guest));
    return result;
}

/* struct mmsghdr on ARM: a msghdr and the byte count of that message. */
struct linux_mmsghdr {
    struct linux_msghdr header;
    uint32_t length;
};

struct linux_timespec32 {
    int32_t seconds;
    int32_t nanoseconds;
};

#define LINUX_UIO_MAXIOV 1024u
#define LINUX_MSG_DONTWAIT 0x00000040u
#define LINUX_MSG_WAITFORONE 0x00010000u

/* sendmmsg (receiving 0) and recvmmsg (receiving 1) as a loop over
   message_one.  An error on the first message is returned; one after at
   least one message returns the count so far.  The recvmmsg timeout is
   checked only between messages. */
static int32_t multi_message_call(int receiving, uint32_t *arguments)
{
    struct linux_mmsghdr *vector = (struct linux_mmsghdr *)arguments[1];
    uint32_t count = arguments[2];
    uint32_t flags = arguments[3];
    struct timespec deadline;
    struct timespec now;
    int has_timeout = 0;
    uint32_t done = 0;
    if (guest_fd_is_hidden((int)arguments[0])) return -EBADF;
    if (count > LINUX_UIO_MAXIOV) count = LINUX_UIO_MAXIOV;
    if (receiving && arguments[4] != 0) {
        struct linux_timespec32 timeout;
        memcpy(&timeout, (void *)arguments[4], sizeof(timeout));
        if (timeout.seconds < 0 || timeout.nanoseconds < 0 ||
            timeout.nanoseconds >= 1000000000)
            return -EINVAL;
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += timeout.seconds;
        deadline.tv_nsec += timeout.nanoseconds;
        if (deadline.tv_nsec >= 1000000000) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000;
        }
        has_timeout = 1;
    }
    if (count == 0) return 0;
    if (vector == 0) return -EFAULT;
    while (done != count) {
        struct linux_msghdr header;
        int32_t result;
        uint32_t length;
        memcpy(&header, &vector[done].header, sizeof(header));
        result = message_one((int)arguments[0], receiving, &header,
            receiving ? flags & ~LINUX_MSG_WAITFORONE : flags,
            receiving ? LINUX_NR_RECVMMSG : LINUX_NR_SENDMMSG, arguments);
        if (result < 0) return done != 0 ? (int32_t)done : result;
        if (receiving) memcpy(&vector[done].header, &header, sizeof(header));
        length = (uint32_t)result;
        memcpy(&vector[done].length, &length, sizeof(length));
        ++done;
        if (receiving) {
            if ((flags & LINUX_MSG_WAITFORONE) != 0)
                flags |= LINUX_MSG_DONTWAIT;
            if (has_timeout) {
                clock_gettime(CLOCK_MONOTONIC, &now);
                if (now.tv_sec > deadline.tv_sec ||
                    (now.tv_sec == deadline.tv_sec &&
                        now.tv_nsec >= deadline.tv_nsec))
                    break;
            }
        }
    }
    return (int32_t)done;
}

/* Socket async I/O (FIOASYNC, O_ASYNC, F_SETOWN): 1 only for a host
   AF_UNIX socket, stream or datagram, with no typed object (docs/FINDINGS.md,
   "QNX socket async I/O").  Pipes and ptys accept FIOASYNC on QNX but never
   send SIGIO.  AF_INET is refused although QNX signals for it: after a TCP
   socket has had async I/O, io-pkt later sends SIGIO to unrelated processes
   doing TCP, even when async was cleared before close, which kills them
   ("QNX io-pkt SIGIO leak after TCP async"); UDP was not cleared of it.
   Other families were not measured.  errno is left as it was. */
int linux_socket_async_capable(int fd)
{
    int saved_errno = errno;
    int capable = 0;
    struct stat64 status;
    struct guest_fd_object *object;
    struct sockaddr_storage address;
    socklen_t address_length = sizeof(address);
    int type = 0;
    socklen_t type_length = sizeof(type);

    if (guest_fd_is_hidden(fd) || fstat64(fd, &status) != 0 ||
            !S_ISSOCK(status.st_mode))
        goto out;
    object = guest_fd_acquire(fd);
    if (object != 0) {
        guest_fd_put(object);
        goto out;
    }
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_length) != 0 ||
            (type != SOCK_STREAM && type != SOCK_DGRAM))
        goto out;
    memset(&address, 0, sizeof(address));
    if (getsockname(fd, (struct sockaddr *)&address, &address_length) != 0 ||
            address_length < offsetof(struct sockaddr, sa_family) +
                sizeof(address.ss_family))
        goto out;
    capable = address.ss_family == AF_UNIX;
out:
    errno = saved_errno;
    return capable;
}

static uint32_t socketcall_number(uint32_t call)
{
    static const uint16_t calls[] = { 0, LINUX_NR_SOCKET, LINUX_NR_BIND,
        LINUX_NR_CONNECT, LINUX_NR_LISTEN, LINUX_NR_ACCEPT,
        LINUX_NR_GETSOCKNAME, LINUX_NR_GETPEERNAME, LINUX_NR_SOCKETPAIR,
        LINUX_NR_SEND, LINUX_NR_RECV, LINUX_NR_SENDTO, LINUX_NR_RECVFROM,
        LINUX_NR_SHUTDOWN, LINUX_NR_SETSOCKOPT, LINUX_NR_GETSOCKOPT,
        LINUX_NR_SENDMSG, LINUX_NR_RECVMSG, LINUX_NR_ACCEPT4,
        LINUX_NR_RECVMMSG, LINUX_NR_SENDMMSG };
    return call < ARRAY_COUNT(calls) ? calls[call] : 0;
}

int32_t linux_socket_syscall(uint32_t number, uint32_t arguments[6])
{
    uint32_t socket_arguments[6];
    if (number == LINUX_NR_SOCKETCALL) {
        number = socketcall_number(arguments[0]);
        if (number == 0 || arguments[1] == 0) return -EINVAL;
        memcpy(socket_arguments, (void *)arguments[1], sizeof(socket_arguments));
        arguments = socket_arguments;
    }
    switch (number) {
    case LINUX_NR_SOCKET: return make_socket(arguments);
    case LINUX_NR_BIND:
    case LINUX_NR_CONNECT:
    case LINUX_NR_GETSOCKNAME:
    case LINUX_NR_GETPEERNAME: return address_call(number, arguments);
    case LINUX_NR_LISTEN:
        if (linux_netlink_is_netlink_fd((int)arguments[0]))
            return linux_netlink_unsupported();
        return socket_result(listen((int)arguments[0], (int)arguments[1]));
    case LINUX_NR_SOCKETPAIR: return socket_pair(arguments);
    case LINUX_NR_SHUTDOWN:
        if (linux_netlink_is_netlink_fd((int)arguments[0]))
            return linux_netlink_unsupported();
        return socket_result(shutdown((int)arguments[0], (int)arguments[1]));
    case LINUX_NR_SETSOCKOPT:
    case LINUX_NR_GETSOCKOPT: return socket_option_call(number, arguments);
    default: break;
    }
    /* The I/O calls: an EPOLLET item on the fd re-arms afterwards. */
    {
        int32_t result;
        switch (number) {
        case LINUX_NR_ACCEPT: result = accept_socket(arguments, 0); break;
        case LINUX_NR_ACCEPT4: result = accept_socket(arguments, 1); break;
        case LINUX_NR_SEND:
        case LINUX_NR_SENDTO:
        case LINUX_NR_RECV:
        case LINUX_NR_RECVFROM: result = transfer(number, arguments); break;
        case LINUX_NR_SENDMSG:
        case LINUX_NR_RECVMSG: result = message_call(number, arguments); break;
        case LINUX_NR_SENDMMSG: result = multi_message_call(0, arguments); break;
        case LINUX_NR_RECVMMSG: result = multi_message_call(1, arguments); break;
        default: return -ENOSYS;
        }
        linux_epoll_note_io((int)arguments[0]);
        return result;
    }
}
