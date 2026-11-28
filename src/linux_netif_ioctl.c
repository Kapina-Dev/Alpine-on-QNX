/*
 * SIOCGIF* interface ioctls (Phase 5 part 4), answered from one
 * netif_snapshot() per request.  Valid on host sockets and on netlink
 * objects; anything else is ENOTTY.  Pinned values: docs/superpowers/plans/
 * 2026-11-28-phase5d-netlink-local-ip.md.  SIOCSIF* is EPERM (the guest is
 * never root over the host's interfaces).  Unmeasurable values (metric,
 * txqlen, map) are 0.
 */
#include "linuxemu.h"
#include "guest_fd.h"
#include "linux_netif.h"
#include "linux_netlink.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#define LINUX_AF_INET 2
#define LINUX_ENODEV 19
#define LINUX_EADDRNOTAVAIL 99
#define IFREQ_SIZE 32u
#define IFNAMSIZ_LINUX 16u

#define SIOCGIFNAME_ 0x8910u
#define SIOCGIFCONF_ 0x8912u
#define SIOCGIFFLAGS_ 0x8913u
#define SIOCGIFADDR_ 0x8915u
#define SIOCGIFDSTADDR_ 0x8917u
#define SIOCGIFBRDADDR_ 0x8919u
#define SIOCGIFNETMASK_ 0x891bu
#define SIOCGIFMETRIC_ 0x891du
#define SIOCGIFMTU_ 0x8921u
#define SIOCGIFHWADDR_ 0x8927u
#define SIOCGIFINDEX_ 0x8933u
#define SIOCGIFTXQLEN_ 0x8942u
#define SIOCGIFMAP_ 0x8970u

static int is_set_request(uint32_t request)
{
    static const uint32_t sets[] = { 0x8911, 0x8914, 0x8916, 0x8918, 0x891a,
        0x891c, 0x891e, 0x8922, 0x8924, 0x8934, 0x8943, 0x8971 };
    unsigned i;
    for (i = 0; i != ARRAY_COUNT(sets); ++i)
        if (request == sets[i]) return 1;
    return 0;
}

static int is_get_request(uint32_t request)
{
    switch (request) {
    case SIOCGIFNAME_: case SIOCGIFCONF_: case SIOCGIFFLAGS_:
    case SIOCGIFADDR_: case SIOCGIFDSTADDR_: case SIOCGIFBRDADDR_:
    case SIOCGIFNETMASK_: case SIOCGIFMETRIC_: case SIOCGIFMTU_:
    case SIOCGIFHWADDR_: case SIOCGIFINDEX_: case SIOCGIFTXQLEN_:
    case SIOCGIFMAP_: return 1;
    default: return 0;
    }
}

int linux_netif_ioctl_owns(uint32_t request)
{
    return is_get_request(request) || is_set_request(request);
}

/* A sockaddr_in in the ifreq union: family, port 0, address, zeros. */
static void put_sockaddr_in(unsigned char *slot, const unsigned char *addr)
{
    memset(slot, 0, 16);
    slot[0] = LINUX_AF_INET;
    if (addr != 0) memcpy(slot + 4, addr, 4);
}

static void netmask_bytes(unsigned prefix, unsigned char *mask)
{
    unsigned i;
    for (i = 0; i != 4; ++i) {
        unsigned bits = prefix >= 8 * (i + 1) ? 8 :
            prefix > 8 * i ? prefix - 8 * i : 0;
        mask[i] = (unsigned char)(0xffu << (8 - bits));
    }
}

static const struct netif_addr *first_ipv4(const struct netif *entry)
{
    size_t i;
    for (i = 0; i != entry->addr_count; ++i)
        if (entry->addrs[i].family == LINUX_AF_INET) return &entry->addrs[i];
    return 0;
}

static int32_t conf_request(const struct netif *list, size_t count,
    void *argument)
{
    unsigned char *conf = argument;
    int32_t length;
    unsigned char *buffer;
    uint32_t pointer, capacity, used = 0, total = 0;
    size_t i, k;
    memcpy(&length, conf, 4);
    memcpy(&pointer, conf + 4, 4);
    buffer = (unsigned char *)(uintptr_t)pointer;
    capacity = length > 0 ? (uint32_t)length / IFREQ_SIZE : 0;
    for (i = 0; i != count; ++i)
        for (k = 0; k != list[i].addr_count; ++k) {
            unsigned char entry[IFREQ_SIZE];
            if (list[i].addrs[k].family != LINUX_AF_INET) continue;
            ++total;
            if (buffer == 0 || used >= capacity) continue;
            memset(entry, 0, sizeof(entry));
            memcpy(entry, list[i].name, IFNAMSIZ_LINUX - 1);
            put_sockaddr_in(entry + IFNAMSIZ_LINUX, list[i].addrs[k].addr);
            memcpy(buffer + (size_t)used * IFREQ_SIZE, entry, IFREQ_SIZE);
            ++used;
        }
    length = (int32_t)((buffer == 0 ? total : used) * IFREQ_SIZE);
    memcpy(conf, &length, 4);
    return 0;
}

static int32_t interface_request(const struct netif *list, size_t count,
    uint32_t request, unsigned char *ifreq)
{
    const struct netif *entry = 0;
    const struct netif_addr *address;
    unsigned char *slot = ifreq + IFNAMSIZ_LINUX;
    char name[IFNAMSIZ_LINUX];
    size_t i;
    int32_t value;
    unsigned char mask[4];

    if (request == SIOCGIFNAME_) {
        memcpy(&value, slot, 4);
        for (i = 0; i != count; ++i)
            if (list[i].index == value) entry = &list[i];
        if (entry == 0) return -LINUX_ENODEV;
        memset(ifreq, 0, IFNAMSIZ_LINUX);
        memcpy(ifreq, entry->name, IFNAMSIZ_LINUX - 1);
        return 0;
    }
    memcpy(name, ifreq, IFNAMSIZ_LINUX);
    name[IFNAMSIZ_LINUX - 1] = '\0';
    for (i = 0; i != count; ++i)
        if (strcmp(list[i].name, name) == 0) entry = &list[i];
    if (entry == 0) return -LINUX_ENODEV;
    address = first_ipv4(entry);
    switch (request) {
    case SIOCGIFFLAGS_:
        memset(slot, 0, 16);
        { uint16_t flags = (uint16_t)entry->flags; memcpy(slot, &flags, 2); }
        return 0;
    case SIOCGIFMTU_:
        memset(slot, 0, 16);
        value = (int32_t)entry->mtu;
        memcpy(slot, &value, 4);
        return 0;
    case SIOCGIFINDEX_:
        memset(slot, 0, 16);
        value = entry->index;
        memcpy(slot, &value, 4);
        return 0;
    case SIOCGIFMETRIC_: case SIOCGIFTXQLEN_: case SIOCGIFMAP_:
        memset(slot, 0, 16);
        return 0;
    case SIOCGIFHWADDR_:
        memset(slot, 0, 16);
        memcpy(slot, &entry->type, 2);
        if (entry->has_mac) memcpy(slot + 2, entry->mac, 6);
        return 0;
    default: break;
    }
    if (address == 0) return -LINUX_EADDRNOTAVAIL;
    switch (request) {
    case SIOCGIFADDR_: put_sockaddr_in(slot, address->addr); return 0;
    case SIOCGIFDSTADDR_:
        put_sockaddr_in(slot, address->has_peer ? address->peer :
            address->addr);
        return 0;
    case SIOCGIFBRDADDR_:
        put_sockaddr_in(slot, address->has_brd ? address->brd : 0);
        return 0;
    case SIOCGIFNETMASK_:
        netmask_bytes(address->prefix, mask);
        put_sockaddr_in(slot, mask);
        return 0;
    default: return -ENOTTY;
    }
}

int32_t linux_netif_ioctl(int fd, uint32_t request, void *guest_argument)
{
    struct stat64 status;
    struct netif *list = 0;
    size_t count = 0;
    unsigned char ifreq[IFREQ_SIZE];
    int32_t result;

    if (guest_fd_is_hidden(fd)) return -EBADF;
    if (!linux_netlink_is_netlink_fd(fd)) {
        if (fstat64(fd, &status) != 0)
            return -(int32_t)linux_errno_number(errno);
        if (!S_ISSOCK(status.st_mode)) return -ENOTTY;
    }
    if (is_set_request(request)) return -EPERM;
    if (guest_argument == 0) return -EFAULT;
    if (request != SIOCGIFCONF_) memcpy(ifreq, guest_argument, IFREQ_SIZE);
    result = netif_snapshot(&list, &count);
    if (result != 0) return result;
    if (request == SIOCGIFCONF_) {
        result = conf_request(list, count, guest_argument);
    } else {
        result = interface_request(list, count, request, ifreq);
        if (result == 0) memcpy(guest_argument, ifreq, IFREQ_SIZE);
    }
    netif_snapshot_free(list, count);
    return result;
}
