/*
 * getifaddrs and if_nameindex through musl's public API (Phase 5 part 4,
 * task 3; guest fixture).  Run by scripts/run-network-smoke.sh, which
 * compares the stdout lines with phase5-net-probe --list:
 *   addr name=<n> family=<4|6> addr=<text> prefix=<n> scope=- peer=<text|->
 *        brd=<text|->      one per getifaddrs entry with an address
 *   pkt name=<n> mac=<hex|->   one per AF_PACKET entry (sll_addr/sll_halen)
 *   if name=<n> index=<i>      one per if_nameindex entry
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(20) ends a hang):
 *   10 getifaddrs failed
 *   11 an entry has no name or an empty one
 *   12 an AF_PACKET entry has a halen that isn't 0 or 6
 *   13 if_nameindex failed, or an entry has no name, a zero index, or
 *      indexes that don't ascend
 *   14 no IFF_UP|IFF_RUNNING non-loopback interface has an IPv4 address
 *   15 getifaddrs has no IPv4 loopback entry
 *   16 an address entry lacks a netmask, or has a family other than
 *      AF_INET/AF_INET6 under the address printing
 *   17 an fe80::/10 address has non-zero bytes 2-3
 */
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const char *me = "net-getifaddrs";

static int fail(int check)
{
    fprintf(stderr, "%s: check %d failed (errno %d)\n", me, check, errno);
    return check;
}

static unsigned prefix_of(const struct sockaddr *mask)
{
    const unsigned char *b;
    unsigned bits = 0, i, size;
    if (mask->sa_family == AF_INET) {
        b = (const unsigned char *)&((const struct sockaddr_in *)mask)->sin_addr;
        size = 4;
    } else {
        b = ((const struct sockaddr_in6 *)mask)->sin6_addr.s6_addr;
        size = 16;
    }
    for (i = 0; i != size; ++i) {
        int k;
        for (k = 7; k >= 0 && ((b[i] >> k) & 1); --k) ++bits;
        if (k >= 0) break;
    }
    return bits;
}

static const char *text(const struct sockaddr *sa, char *buffer)
{
    if (sa == 0) return "-";
    if (sa->sa_family == AF_INET)
        return inet_ntop(AF_INET, &((const struct sockaddr_in *)sa)->sin_addr,
            buffer, 64);
    if (sa->sa_family == AF_INET6)
        return inet_ntop(AF_INET6,
            &((const struct sockaddr_in6 *)sa)->sin6_addr, buffer, 64);
    return 0;
}

int main(void)
{
    struct ifaddrs *all, *p;
    struct if_nameindex *names, *n;
    int running_with_v4 = 0, loopback_v4 = 0;
    unsigned last = 0;

    alarm(20);
    setvbuf(stdout, 0, _IOLBF, 0);
    if (getifaddrs(&all) != 0) return fail(10);
    for (p = all; p != 0; p = p->ifa_next) {
        char a[64], d[64], b[64];
        const unsigned char *x;
        if (p->ifa_name == 0 || p->ifa_name[0] == '\0') return fail(11);
        if (p->ifa_addr == 0) continue;
        if (p->ifa_addr->sa_family == AF_PACKET) {
            const struct sockaddr_ll *ll = (const struct sockaddr_ll *)p->ifa_addr;
            char mac[16] = "-";
            if (ll->sll_halen != 0 && ll->sll_halen != 6) return fail(12);
            if (ll->sll_halen == 6)
                snprintf(mac, sizeof(mac), "%02x%02x%02x%02x%02x%02x",
                    ll->sll_addr[0], ll->sll_addr[1], ll->sll_addr[2],
                    ll->sll_addr[3], ll->sll_addr[4], ll->sll_addr[5]);
            printf("pkt name=%s mac=%s\n", p->ifa_name, mac);
            continue;
        }
        if (p->ifa_addr->sa_family != AF_INET &&
                p->ifa_addr->sa_family != AF_INET6)
            continue;
        if (p->ifa_netmask == 0 || text(p->ifa_addr, a) == 0) return fail(16);
        if (p->ifa_addr->sa_family == AF_INET6) {
            x = ((const struct sockaddr_in6 *)p->ifa_addr)->sin6_addr.s6_addr;
            if (x[0] == 0xfe && (x[1] & 0xc0) == 0x80 &&
                    (x[2] != 0 || x[3] != 0))
                return fail(17);
        }
        if (p->ifa_addr->sa_family == AF_INET) {
            unsigned long v = ntohl(
                ((const struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
            if ((v >> 24) == 127 && (p->ifa_flags & IFF_LOOPBACK))
                loopback_v4 = 1;
            if ((p->ifa_flags & IFF_UP) && (p->ifa_flags & IFF_RUNNING) &&
                    !(p->ifa_flags & IFF_LOOPBACK))
                running_with_v4 = 1;
        }
        printf("addr name=%s family=%d addr=%s prefix=%u scope=- peer=%s "
            "brd=%s\n", p->ifa_name,
            p->ifa_addr->sa_family == AF_INET ? 4 : 6, a,
            prefix_of(p->ifa_netmask),
            (p->ifa_flags & IFF_POINTOPOINT) ? text(p->ifa_dstaddr, d) : "-",
            (!(p->ifa_flags & IFF_POINTOPOINT) &&
                p->ifa_addr->sa_family == AF_INET &&
                (p->ifa_flags & IFF_BROADCAST)) ?
                text(p->ifa_broadaddr, b) : "-");
    }
    freeifaddrs(all);
    if (!running_with_v4) return fail(14);
    if (!loopback_v4) return fail(15);

    names = if_nameindex();
    if (names == 0) return fail(13);
    for (n = names; n->if_index != 0 || n->if_name != 0; ++n) {
        if (n->if_name == 0 || n->if_name[0] == '\0' || n->if_index == 0 ||
                n->if_index <= last)
            return fail(13);
        last = n->if_index;
        printf("if name=%s index=%u\n", n->if_name, n->if_index);
    }
    if_freenameindex(names);
    fprintf(stderr, "%s: ok\n", me);
    return 0;
}
