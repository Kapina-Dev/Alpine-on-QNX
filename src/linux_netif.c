/*
 * The interface snapshot (Phase 5 part 4).  One QNX getifaddrs per call,
 * turned into Linux terms with the pinned tables.  The mapping agrees byte
 * for byte with native-probes/phase5-net-probe.c --list, which the network
 * smoke compares the guest's view against.
 *
 * QNX facts it rests on (docs/FINDINGS.md, "Phase 5 part 4 probe"): every
 * interface appears twice as AF_LINK (the first entry carries ifa_data);
 * IPv4 netmask sockaddrs are trimmed to sa_len (5 for 255.0.0.0), so only
 * bytes inside sa_len are read; fe80:: addresses carry the KAME scope id
 * in bytes 2-3.
 */
#include "linuxemu.h"
#include "guest_fd.h"
#include "linux_netif.h"

#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_types.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

static uint32_t map_flags(unsigned q)
{
    uint32_t l = 0;
    if (q & IFF_UP) l |= 0x1u;
    if (q & IFF_BROADCAST) l |= 0x2u;
    if (q & IFF_DEBUG) l |= 0x4u;
    if (q & IFF_LOOPBACK) l |= 0x8u;
    if (q & IFF_POINTOPOINT) l |= 0x10u;
    if (q & IFF_RUNNING) l |= 0x40u | 0x10000u;
    if (q & IFF_NOARP) l |= 0x80u;
    if (q & IFF_PROMISC) l |= 0x100u;
    if (q & IFF_ALLMULTI) l |= 0x200u;
    if (q & IFF_MULTICAST) l |= 0x1000u;
    return l;
}

static uint16_t map_arphrd(int sdl_type)
{
    if (sdl_type == IFT_ETHER) return NETIF_ARPHRD_ETHER;
    if (sdl_type == IFT_LOOP) return NETIF_ARPHRD_LOOPBACK;
    return NETIF_ARPHRD_NONE;
}

/* The netmask's address bytes inside sa_len (the rest stays zero). */
static unsigned prefix_length(const struct sockaddr *mask, size_t offset,
    size_t size)
{
    unsigned char bytes[16];
    size_t n, i;
    unsigned bits = 0;
    memset(bytes, 0, sizeof(bytes));
    if (mask == 0 || mask->sa_len <= offset) return (unsigned)size * 8;
    n = mask->sa_len - offset;
    if (n > size) n = size;
    memcpy(bytes, (const unsigned char *)mask + offset, n);
    for (i = 0; i < size; ++i) {
        int k;
        for (k = 7; k >= 0 && ((bytes[i] >> k) & 1); --k) ++bits;
        if (k >= 0) break;
    }
    return bits != 0 ? bits : (unsigned)size * 8;
}

static int is_link_local6(const unsigned char *a)
{
    return a[0] == 0xfe && (a[1] & 0xc0) == 0x80;
}

/* The 4 or 16 address bytes of an AF_INET/AF_INET6 sockaddr of family
   host_family, KAME scope id cleared; 0 when it isn't one. */
static int address_bytes(const struct sockaddr *sa, int host_family,
    unsigned char *out)
{
    if (sa == 0 || sa->sa_family != host_family) return 0;
    if (host_family == AF_INET) {
        memcpy(out, &((const struct sockaddr_in *)sa)->sin_addr, 4);
        return 1;
    }
    memcpy(out, &((const struct sockaddr_in6 *)sa)->sin6_addr, 16);
    if (is_link_local6(out)) out[2] = out[3] = 0;
    return 1;
}

static struct netif *find_or_add(struct netif **list, size_t *count,
    size_t *capacity, const char *name)
{
    size_t i;
    struct netif *entry;
    for (i = 0; i != *count; ++i)
        if (strcmp((*list)[i].name, name) == 0) return &(*list)[i];
    if (strlen(name) >= sizeof((*list)[0].name)) return 0;
    if (*count == *capacity) {
        size_t grown = *capacity != 0 ? *capacity * 2 : 16;
        struct netif *bigger = realloc(*list, grown * sizeof(**list));
        if (bigger == 0) return (struct netif *)-1;
        *list = bigger;
        *capacity = grown;
    }
    entry = &(*list)[(*count)++];
    memset(entry, 0, sizeof(*entry));
    strcpy(entry->name, name);
    entry->index = (int)if_nametoindex(name);
    entry->type = NETIF_ARPHRD_NONE;
    return entry;
}

static void take_link(struct netif *entry, const struct ifaddrs *p)
{
    const struct sockaddr_dl *dl = (const struct sockaddr_dl *)p->ifa_addr;
    entry->type = map_arphrd(dl->sdl_type);
    entry->has_mac = dl->sdl_alen == 6;
    if (entry->has_mac) memcpy(entry->mac, LLADDR(dl), 6);
    if (p->ifa_data != 0) {
        const struct if_data *d = p->ifa_data;
        entry->mtu = (uint32_t)d->ifi_mtu;
        entry->rx_bytes = d->ifi_ibytes;
        entry->rx_packets = d->ifi_ipackets;
        entry->rx_errs = d->ifi_ierrors;
        entry->rx_drop = d->ifi_iqdrops;
        entry->rx_multicast = d->ifi_imcasts;
        entry->tx_bytes = d->ifi_obytes;
        entry->tx_packets = d->ifi_opackets;
        entry->tx_errs = d->ifi_oerrors;
        entry->collisions = d->ifi_collisions;
    }
}

/* Appends p (an AF_INET or AF_INET6 entry) to entry's addresses. */
static int take_address(struct netif *entry, const struct ifaddrs *p)
{
    int host_family = p->ifa_addr->sa_family;
    struct netif_addr *grown, *a;
    grown = realloc(entry->addrs, (entry->addr_count + 1) * sizeof(*grown));
    if (grown == 0) return -1;
    entry->addrs = grown;
    a = &grown[entry->addr_count++];
    memset(a, 0, sizeof(*a));
    (void)address_bytes(p->ifa_addr, host_family, a->addr);
    if (host_family == AF_INET) {
        a->family = 2;
        a->prefix = prefix_length(p->ifa_netmask,
            offsetof(struct sockaddr_in, sin_addr), 4);
        a->scope = a->addr[0] == 127 ? 254 : 0;
    } else {
        static const unsigned char loopback[16] = { [15] = 1 };
        a->family = 10;
        a->prefix = prefix_length(p->ifa_netmask,
            offsetof(struct sockaddr_in6, sin6_addr), 16);
        if (memcmp(a->addr, loopback, 16) == 0) a->scope = 254;
        else if (is_link_local6(a->addr)) a->scope = 253;
        else a->scope = 0;
    }
    if (p->ifa_flags & IFF_POINTOPOINT)
        a->has_peer = address_bytes(p->ifa_dstaddr, host_family, a->peer);
    else if (host_family == AF_INET && (p->ifa_flags & IFF_BROADCAST))
        a->has_brd = address_bytes(p->ifa_broadaddr, host_family, a->brd);
    return 0;
}

/* IPv4 before IPv6, each family in getifaddrs order (a stable pass). */
static void order_addresses(struct netif *entry)
{
    size_t i, j;
    for (i = 1; i < entry->addr_count; ++i) {
        struct netif_addr moving = entry->addrs[i];
        if (moving.family != 2) continue;
        for (j = i; j > 0 && entry->addrs[j - 1].family != 2; --j)
            entry->addrs[j] = entry->addrs[j - 1];
        entry->addrs[j] = moving;
    }
}

static int by_index(const void *a, const void *b)
{
    const struct netif *x = a, *y = b;
    return (x->index > y->index) - (x->index < y->index);
}

/* The mapping of one getifaddrs list.  0, or -1 (ENOMEM). */
static int map_list(struct ifaddrs *all, struct netif **list, size_t *count)
{
    struct ifaddrs *p;
    size_t capacity = 0;
    for (p = all; p != 0; p = p->ifa_next) {
        struct netif *entry;
        int family;
        if (p->ifa_name == 0) continue;
        entry = find_or_add(list, count, &capacity, p->ifa_name);
        if (entry == (struct netif *)-1) return -1;
        if (entry == 0) continue;
        entry->flags = map_flags(p->ifa_flags);
        family = p->ifa_addr != 0 ? p->ifa_addr->sa_family : AF_UNSPEC;
        if (family == AF_LINK) take_link(entry, p);
        else if ((family == AF_INET || family == AF_INET6) &&
                take_address(entry, p) != 0)
            return -1;
    }
    return 0;
}

int netif_snapshot(struct netif **list, size_t *count)
{
    struct ifaddrs *all = 0;
    struct netif *result = 0;
    size_t used = 0, i;
    int failed = 0, saved_errno = 0;

    /* getifaddrs and if_nametoindex may open host sockets for a moment. */
    guest_fd_transient_begin();
    if (getifaddrs(&all) != 0) {
        failed = 1;
        saved_errno = errno;
    } else {
        if (map_list(all, &result, &used) != 0) {
            failed = 1;
            saved_errno = ENOMEM;
        }
        freeifaddrs(all);
    }
    guest_fd_transient_end();
    if (failed) {
        netif_snapshot_free(result, used);
        return -(int)linux_errno_number(saved_errno);
    }
    for (i = 0; i != used; ++i) order_addresses(&result[i]);
    if (used > 1) qsort(result, used, sizeof(*result), by_index);
    *list = result;
    *count = used;
    return 0;
}

void netif_snapshot_free(struct netif *list, size_t count)
{
    size_t i;
    if (list == 0) return;
    for (i = 0; i != count; ++i) free(list[i].addrs);
    free(list);
}
