#ifndef LINUX_NETIF_H
#define LINUX_NETIF_H

/*
 * The host's network interfaces in Linux terms (Phase 5 part 4): one
 * snapshot of QNX getifaddrs per guest request, mapped with the pinned
 * tables (docs/superpowers/plans/2026-11-28-phase5d-netlink-local-ip.md).
 * The netlink socket, the SIOCGIF* ioctls and /proc/net read it.
 * native-probes/phase5-net-probe.c --list prints the same mapping.
 */

#include <stddef.h>
#include <stdint.h>

/* One address.  family is Linux's (2 or 10); addr, peer and brd hold 4 or
   16 bytes in network order (an fe80::/10 address has the KAME scope id
   cleared).  peer is set for a point-to-point interface with a peer, brd
   for an IPv4 address on an IFF_BROADCAST interface. */
struct netif_addr { int family; unsigned char addr[16], peer[16], brd[16];
                    int has_peer, has_brd; unsigned prefix, scope; };

/* One interface: QNX's name verbatim, if_nametoindex, Linux IFF_* flags,
   ARPHRD_* type, the MAC (6-byte AF_LINK addresses only), the MTU and the
   counters of the AF_LINK if_data.  addrs lists IPv4 before IPv6, each
   family in getifaddrs order. */
struct netif { char name[16]; int index; uint32_t flags; uint16_t type;
               unsigned char mac[6]; int has_mac; int seen_link; uint32_t mtu;
               uint64_t rx_bytes, rx_packets, rx_errs, rx_drop, rx_multicast,
                        tx_bytes, tx_packets, tx_errs, collisions;
               struct netif_addr *addrs; size_t addr_count; };

/* QNX getifaddrs inside a transient window, mapped per the pinned tables,
   sorted by index.  0 / -errno; free with netif_snapshot_free. */
int netif_snapshot(struct netif **list, size_t *count);
void netif_snapshot_free(struct netif *list, size_t count);

/* One default route (0.0.0.0/0 or ::/0) from QNX's routing socket: family
   is Linux's (2 or 10), the gateway 4 or 16 bytes in network order (absent
   when the route is direct), index the QNX interface index (the one
   netif_snapshot gives that interface). */
struct netif_route { int family; unsigned char gateway[16]; int has_gateway;
                     int index; };

/* PF_ROUTE RTM_GET for 0.0.0.0/0 and ::/0 inside a transient window.  A
   family with no default route (ESRCH) contributes nothing, so *count may
   be 0.  0 / -errno; free with free(). */
int netif_default_routes(struct netif_route **list, size_t *count);

/* The SIOCGIF and SIOCSIF requests (linux_netif_ioctl.c): owns() says whether
   linux_ioctl routes request there; the call returns 0 or -errno. */
int linux_netif_ioctl_owns(uint32_t request);
int32_t linux_netif_ioctl(int fd, uint32_t request, void *guest_argument);

/* Linux values the readers share. */
#define NETIF_IFF_UP 0x1u
#define NETIF_IFF_BROADCAST 0x2u
#define NETIF_IFF_LOOPBACK 0x8u
#define NETIF_IFF_POINTOPOINT 0x10u
#define NETIF_IFF_RUNNING 0x40u
#define NETIF_ARPHRD_ETHER 1
#define NETIF_ARPHRD_LOOPBACK 772
#define NETIF_ARPHRD_NONE 0xFFFE

#endif
