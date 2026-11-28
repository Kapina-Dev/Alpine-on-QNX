#ifndef LINUX_NETLINK_H
#define LINUX_NETLINK_H

/*
 * AF_NETLINK / NETLINK_ROUTE guest sockets (Phase 5 part 4) as a typed
 * guest fd object (GUEST_FD_NETLINK).  linux_socket.c routes every socket
 * call on such an fd here.  All functions return 0 or a byte count, or a
 * negative Linux errno.  Guest pointers are passed as is: nothing faults
 * with the object's lock held (guest memory is copied outside it).
 */

#include <stdint.h>
#include <sys/uio.h>

struct guest_fd_object;

/* socket(AF_NETLINK, type, protocol): the guest fd or -errno.  type
   carries SOCK_NONBLOCK/SOCK_CLOEXEC. */
int32_t linux_netlink_socket(int type, int protocol);
/* socketpair(AF_NETLINK, ...): always -EOPNOTSUPP, as Linux. */
int32_t linux_netlink_socketpair(void);

/* 1 when guest_fd carries a netlink object, else 0 (SIOCGIF* accepts
   these besides host sockets). */
int linux_netlink_is_netlink_fd(int guest_fd);
/* The referenced netlink object of guest_fd (guest_fd_put it), or 0. */
struct guest_fd_object *linux_netlink_acquire(int guest_fd);

int32_t linux_netlink_bind(struct guest_fd_object *object,
    const void *address, uint32_t length);
int32_t linux_netlink_connect(struct guest_fd_object *object,
    const void *address, uint32_t length);
/* getsockname (peer 0) or getpeername (peer 1); length is the guest's
   in/out socklen_t. */
int32_t linux_netlink_getname(struct guest_fd_object *object, int peer,
    void *address, uint32_t *length);
/* send/sendto/sendmsg/write: name may be 0. */
int32_t linux_netlink_sendmsg(struct guest_fd_object *object, int fd,
    const struct iovec *iov, uint32_t iov_count, const void *name,
    uint32_t name_length, uint32_t linux_flags);
/* recv/recvfrom/recvmsg/read: one queued datagram.  *msg_flags gets the
   Linux msg_flags (MSG_TRUNC); name/name_length may be 0. */
int32_t linux_netlink_recvmsg(struct guest_fd_object *object, int fd,
    const struct iovec *iov, uint32_t iov_count, uint32_t linux_flags,
    uint32_t *msg_flags, void *name, uint32_t *name_length);
int32_t linux_netlink_setsockopt(struct guest_fd_object *object, int level,
    int option, const void *value, uint32_t length);
int32_t linux_netlink_getsockopt(struct guest_fd_object *object, int level,
    int option, void *value, uint32_t *length);
/* listen, accept, shutdown: -EOPNOTSUPP, as Linux's netlink. */
int32_t linux_netlink_unsupported(void);

/* Fork child: fresh object locks and port bookkeeping. */
void linux_netlink_after_fork(void);

#endif
