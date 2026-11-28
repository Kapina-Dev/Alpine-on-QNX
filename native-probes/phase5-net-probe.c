/*
 * Phase 5 part 4 probe: QNX's view of its interfaces, mapped to Linux terms
 * with the pinned tables, plus raw facts the mapping rests on.
 *   phase5-net-probe --list    if/addr lines (Linux terms)
 *   phase5-net-probe --counters  one "counters name=<n> rx_bytes=.. rx_packets=..
 *                              rx_errs=.. rx_drop=.. rx_multicast=.. tx_bytes=..
 *                              tx_packets=.. tx_errs=.. collisions=.." line per
 *                              interface (the AF_LINK if_data), index order
 *   phase5-net-probe --routes  one "route family=<4|6> gateway=<text|-> ifname=<n>"
 *                              line per default route (PF_ROUTE RTM_GET; no
 *                              line when there is none, ESRCH)
 *   phase5-net-probe --facts   raw QNX facts (AF_LINK types, scope ids,
 *                              if_data, SIOCGIFMTU, PF_ROUTE RTM_GET)
 *   phase5-net-probe           both
 */
#define _QNX_SOURCE 1
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_types.h>
#include <net/route.h>
#include <netinet/in.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define MAXIF 64

struct ifent {
    char name[IFNAMSIZ];
    unsigned index;
    unsigned qflags;
    int have_link;
    int sdl_type;
    unsigned char mac[6];
    int maclen;
    struct if_data data;
};

static struct ifent ifs[MAXIF];
static int nifs;

static struct ifent *find_if(const char *name)
{
    int i;
    for (i = 0; i < nifs; i++)
        if (!strcmp(ifs[i].name, name))
            return &ifs[i];
    if (nifs == MAXIF)
        return NULL;
    memset(&ifs[nifs], 0, sizeof(ifs[nifs]));
    snprintf(ifs[nifs].name, sizeof(ifs[nifs].name), "%s", name);
    ifs[nifs].index = if_nametoindex(name);
    return &ifs[nifs++];
}

static unsigned map_flags(unsigned q)
{
    unsigned l = 0;
    if (q & IFF_UP) l |= 0x1;
    if (q & IFF_BROADCAST) l |= 0x2;
    if (q & IFF_DEBUG) l |= 0x4;
    if (q & IFF_LOOPBACK) l |= 0x8;
    if (q & IFF_POINTOPOINT) l |= 0x10;
    if (q & IFF_RUNNING) l |= 0x40 | 0x10000;
    if (q & IFF_NOARP) l |= 0x80;
    if (q & IFF_PROMISC) l |= 0x100;
    if (q & IFF_ALLMULTI) l |= 0x200;
    if (q & IFF_MULTICAST) l |= 0x1000;
    return l;
}

static int map_arphrd(int t)
{
    if (t == IFT_ETHER) return 1;
    if (t == IFT_LOOP) return 772;
    return 0xFFFE;
}

/*
 * QNX trims netmask sockaddrs to sa_len (5 for 255.0.0.0), so only the
 * bytes inside sa_len are read; the rest of the address stays zero.
 * Returns the number of mask bytes copied, 0 when the mask is missing
 * or too short to hold any address byte.
 */
static size_t mask_bytes(const struct sockaddr *m, size_t off, unsigned char *dst,
                         size_t dstlen)
{
    size_t n;
    if (!m || m->sa_len <= off)
        return 0;
    n = m->sa_len - off;
    if (n > dstlen)
        n = dstlen;
    memcpy(dst, (const unsigned char *)m + off, n);
    return n;
}

static int count_bits(const unsigned char *b, size_t len)
{
    int n = 0;
    size_t i;
    for (i = 0; i < len; i++) {
        int k;
        for (k = 7; k >= 0 && (b[i] >> k & 1); k--)
            n++;
        if (k >= 0)
            break;
    }
    return n;
}

static int bits4(const struct sockaddr *m)
{
    struct in_addr a;
    int n;
    memset(&a, 0, sizeof(a));
    if (!mask_bytes(m, offsetof(struct sockaddr_in, sin_addr), (unsigned char *)&a, sizeof(a)))
        return 32;
    n = count_bits((unsigned char *)&a, sizeof(a));
    return n ? n : 32;
}

static int bits6(const struct sockaddr *m)
{
    struct in6_addr a;
    int n;
    memset(&a, 0, sizeof(a));
    if (!mask_bytes(m, offsetof(struct sockaddr_in6, sin6_addr), (unsigned char *)&a,
                    sizeof(a)))
        return 128;
    n = count_bits(a.s6_addr, sizeof(a));
    return n ? n : 128;
}

static int cmp_if(const void *a, const void *b)
{
    const struct ifent *x = a, *y = b;
    return (x->index > y->index) - (x->index < y->index);
}

static const char *txt(const struct sockaddr *sa, char *buf, size_t n)
{
    if (!sa)
        return "-";
    if (sa->sa_family == AF_INET)
        inet_ntop(AF_INET, &((const struct sockaddr_in *)sa)->sin_addr, buf, n);
    else if (sa->sa_family == AF_INET6) {
        struct in6_addr a = ((const struct sockaddr_in6 *)sa)->sin6_addr;
        if (a.s6_addr[0] == 0xfe && (a.s6_addr[1] & 0xc0) == 0x80)
            a.s6_addr[2] = a.s6_addr[3] = 0; /* KAME scope id */
        inet_ntop(AF_INET6, &a, buf, n);
    } else
        return "-";
    return buf;
}

/* Fills ifs[] (names, flags, AF_LINK data) from the getifaddrs list. */
static void collect(struct ifaddrs *all)
{
    struct ifaddrs *p;
    for (p = all; p; p = p->ifa_next) {
        struct ifent *e;
        if (!p->ifa_name || !(e = find_if(p->ifa_name)))
            continue;
        e->qflags = p->ifa_flags;
        if (p->ifa_addr && p->ifa_addr->sa_family == AF_LINK) {
            struct sockaddr_dl *dl = (struct sockaddr_dl *)p->ifa_addr;
            if (e->have_link) continue; /* first AF_LINK entry only */
            e->have_link = 1;
            e->sdl_type = dl->sdl_type;
            e->maclen = dl->sdl_alen;
            if (dl->sdl_alen == 6)
                memcpy(e->mac, LLADDR(dl), 6);
            if (p->ifa_data)
                e->data = *(struct if_data *)p->ifa_data;
        }
    }
    qsort(ifs, nifs, sizeof(ifs[0]), cmp_if);
}

static void list_all(struct ifaddrs *all)
{
    struct ifaddrs *p;
    int i;
    char a[64], pe[64], br[64], mac[16];

    for (i = 0; i < nifs; i++) {
        struct ifent *e = &ifs[i];
        unsigned lf = map_flags(e->qflags);
        mac[0] = '-';
        mac[1] = 0;
        if (e->maclen == 6)
            snprintf(mac, sizeof(mac), "%02x%02x%02x%02x%02x%02x", e->mac[0],
                     e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5]);
        printf("if name=%s index=%u flags=%x type=%d mac=%s mtu=%lu\n", e->name,
               e->index, lf, e->have_link ? map_arphrd(e->sdl_type) : 0xFFFE, mac,
               (unsigned long)e->data.ifi_mtu);
    }
    for (i = 0; i < nifs; i++) {
        int fam;
        for (fam = 4; fam <= 6; fam += 2) {
            for (p = all; p; p = p->ifa_next) {
                int sf = p->ifa_addr ? p->ifa_addr->sa_family : 0, prefix, scope;
                const struct sockaddr *peer = NULL, *brd = NULL;
                const unsigned char *b6;
                if (strcmp(p->ifa_name, ifs[i].name) ||
                    sf != (fam == 4 ? AF_INET : AF_INET6))
                    continue;
                if (fam == 4) {
                    uint32_t v = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
                    prefix = bits4(p->ifa_netmask);
                    scope = (v >> 24) == 127 ? 254 : 0;
                } else {
                    b6 = ((struct sockaddr_in6 *)p->ifa_addr)->sin6_addr.s6_addr;
                    prefix = bits6(p->ifa_netmask);
                    if (IN6_IS_ADDR_LOOPBACK(&((struct sockaddr_in6 *)p->ifa_addr)->sin6_addr))
                        scope = 254;
                    else if (b6[0] == 0xfe && (b6[1] & 0xc0) == 0x80)
                        scope = 253;
                    else
                        scope = 0;
                }
                if (p->ifa_flags & IFF_POINTOPOINT)
                    peer = p->ifa_dstaddr;
                else if (fam == 4 && (p->ifa_flags & IFF_BROADCAST))
                    brd = p->ifa_broadaddr;
                printf("addr name=%s family=%d addr=%s prefix=%d scope=%d peer=%s brd=%s\n",
                       ifs[i].name, fam, txt(p->ifa_addr, a, sizeof(a)), prefix, scope,
                       txt(peer, pe, sizeof(pe)), txt(brd, br, sizeof(br)));
            }
        }
    }
}

static void counters_all(void)
{
    int i;
    for (i = 0; i < nifs; i++) {
        const struct if_data *d = &ifs[i].data;
        printf("counters name=%s rx_bytes=%llu rx_packets=%llu rx_errs=%llu "
               "rx_drop=%llu rx_multicast=%llu tx_bytes=%llu tx_packets=%llu "
               "tx_errs=%llu collisions=%llu\n", ifs[i].name,
               (unsigned long long)d->ifi_ibytes, (unsigned long long)d->ifi_ipackets,
               (unsigned long long)d->ifi_ierrors, (unsigned long long)d->ifi_iqdrops,
               (unsigned long long)d->ifi_imcasts, (unsigned long long)d->ifi_obytes,
               (unsigned long long)d->ifi_opackets, (unsigned long long)d->ifi_oerrors,
               (unsigned long long)d->ifi_collisions);
    }
}

static int route_lines;  /* --routes: the guest-comparable lines */

static void route_get(int i)
{
    struct {
        struct rt_msghdr h;
        char buf[256];
    } m;
    struct sockaddr_in d4, k4;
    struct sockaddr_in6 d6, k6;
    char *cp = m.buf;
    const char *lab = i ? "::/0" : "0.0.0.0/0";
    int rs = socket(PF_ROUTE, SOCK_RAW, 0);

    if (rs < 0) {
        if (route_lines) printf("route family=%d errno=%d\n", i ? 6 : 4, errno);
        else printf("route %s socket errno=%d\n", lab, errno);
        return;
    }
    memset(&m, 0, sizeof(m));
    memset(&d4, 0, sizeof(d4));
    memset(&k4, 0, sizeof(k4));
    memset(&d6, 0, sizeof(d6));
    memset(&k6, 0, sizeof(k6));
    m.h.rtm_version = RTM_VERSION;
    m.h.rtm_type = RTM_GET;
    m.h.rtm_addrs = RTA_DST | RTA_NETMASK;
    m.h.rtm_seq = 1;
    m.h.rtm_pid = getpid();
    if (!i) {
        d4.sin_family = k4.sin_family = AF_INET;
        d4.sin_len = k4.sin_len = sizeof(d4);
        memcpy(cp, &d4, sizeof(d4));
        cp += sizeof(d4);
        memcpy(cp, &k4, sizeof(k4));
        cp += sizeof(k4);
    } else {
        d6.sin6_family = k6.sin6_family = AF_INET6;
        d6.sin6_len = k6.sin6_len = sizeof(d6);
        memcpy(cp, &d6, sizeof(d6));
        cp += sizeof(d6);
        memcpy(cp, &k6, sizeof(k6));
        cp += sizeof(k6);
    }
    m.h.rtm_msglen = cp - (char *)&m;
    if (write(rs, &m, m.h.rtm_msglen) < 0) {
        if (route_lines) {
            if (errno != ESRCH)
                printf("route family=%d errno=%d\n", i ? 6 : 4, errno);
        } else printf("route %s write errno=%d\n", lab, errno);
    } else {
        char rb[1024];
        for (;;) {
            struct rt_msghdr *h = (struct rt_msghdr *)rb;
            int n = read(rs, rb, sizeof(rb));
            if (n < (int)sizeof(struct rt_msghdr)) {
                if (route_lines)
                    printf("route family=%d errno=%d\n", i ? 6 : 4, errno);
                else printf("route %s read n=%d errno=%d\n", lab, n, errno);
                break;
            }
            if (h->rtm_pid != getpid() || h->rtm_seq != 1)
                continue;
            if (route_lines) {
                char nm[IF_NAMESIZE];
                char *q = rb + sizeof(*h);
                char gw[64] = "-";
                int bit;
                if (h->rtm_errno) {
                    printf("route family=%d errno=%d\n", i ? 6 : 4, h->rtm_errno);
                    break;
                }
                for (bit = 0; bit < 8; bit++) {
                    struct sockaddr *sa;
                    if (!(h->rtm_addrs & (1 << bit)))
                        continue;
                    sa = (struct sockaddr *)q;
                    if (bit == 1 && (sa->sa_family == AF_INET || sa->sa_family == AF_INET6))
                        txt(sa, gw, sizeof(gw));
                    q += sa->sa_len ? ((sa->sa_len + 3) & ~3) : 4;
                }
                printf("route family=%d gateway=%s ifname=%s\n", i ? 6 : 4, gw,
                       if_indextoname(h->rtm_index, nm) ? nm : "?");
                break;
            }
            printf("route %s reply errno=%d addrs=0x%x flags=0x%x index=%d", lab,
                   h->rtm_errno, h->rtm_addrs, h->rtm_flags, h->rtm_index);
            if (!h->rtm_errno) {
                char *q = rb + sizeof(*h);
                char nm[IF_NAMESIZE];
                int bit;
                for (bit = 0; bit < 8; bit++) {
                    struct sockaddr *sa;
                    if (!(h->rtm_addrs & (1 << bit)))
                        continue;
                    sa = (struct sockaddr *)q;
                    if (bit == 1 && (sa->sa_family == AF_INET || sa->sa_family == AF_INET6)) {
                        char b[64];
                        printf(" gateway=%s", txt(sa, b, sizeof(b)));
                    }
                    q += sa->sa_len ? ((sa->sa_len + 3) & ~3) : 4;
                }
                if (if_indextoname(h->rtm_index, nm))
                    printf(" ifname=%s", nm);
            }
            printf("\n");
            break;
        }
    }
    close(rs);
}

static void facts(struct ifaddrs *all)
{
    struct ifaddrs *p;
    int s, i;

    printf("== facts: getifaddrs entries (raw)\n");
    for (p = all; p; p = p->ifa_next) {
        int sf = p->ifa_addr ? p->ifa_addr->sa_family : -1;
        printf("ent name=%s fam=%d qflags=0x%x", p->ifa_name, sf, p->ifa_flags);
        if (sf == AF_LINK) {
            struct sockaddr_dl *dl = (struct sockaddr_dl *)p->ifa_addr;
            printf(" sdl_type=%d sdl_alen=%d sdl_index=%d", dl->sdl_type, dl->sdl_alen,
                   dl->sdl_index);
            if (p->ifa_data) {
                struct if_data *d = p->ifa_data;
                printf(" ifi_type=%d mtu=%lu ipk=%lu ierr=%lu ibytes=%lu opk=%lu oerr=%lu"
                       " obytes=%lu imcast=%lu iqdrops=%lu coll=%lu",
                       d->ifi_type, (unsigned long)d->ifi_mtu, (unsigned long)d->ifi_ipackets,
                       (unsigned long)d->ifi_ierrors, (unsigned long)d->ifi_ibytes,
                       (unsigned long)d->ifi_opackets, (unsigned long)d->ifi_oerrors,
                       (unsigned long)d->ifi_obytes, (unsigned long)d->ifi_imcasts,
                       (unsigned long)d->ifi_iqdrops, (unsigned long)d->ifi_collisions);
            }
        } else if (sf == AF_INET6) {
            const unsigned char *b = ((struct sockaddr_in6 *)p->ifa_addr)->sin6_addr.s6_addr;
            char buf[64];
            inet_ntop(AF_INET6, b, buf, sizeof(buf));
            printf(" raw=%s", buf);
            if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80)
                printf(" kame_scope_bytes=%02x%02x sin6_scope_id=%u", b[2], b[3],
                       (unsigned)((struct sockaddr_in6 *)p->ifa_addr)->sin6_scope_id);
        } else if (sf == AF_INET) {
            char buf[64];
            printf(" addr=%s", txt(p->ifa_addr, buf, sizeof(buf)));
        }
        if ((sf == AF_INET || sf == AF_INET6) && p->ifa_netmask) {
            char nb[64];
            inet_ntop(sf, sf == AF_INET ? (void *)&((struct sockaddr_in *)p->ifa_netmask)->sin_addr
                                        : (void *)&((struct sockaddr_in6 *)p->ifa_netmask)->sin6_addr,
                      nb, sizeof(nb));
            printf(" netmask=%s nmlen=%d", nb, p->ifa_netmask->sa_len);
        }
        printf("\n");
    }

    printf("== facts: SIOCGIFMTU\n");
    s = socket(AF_INET, SOCK_DGRAM, 0);
    for (i = 0; i < nifs && s >= 0; i++) {
        struct ifreq r;
        memset(&r, 0, sizeof(r));
        snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", ifs[i].name);
        if (ioctl(s, SIOCGIFMTU, &r) == 0)
            printf("mtu name=%s mtu=%d\n", ifs[i].name, r.ifr_mtu);
        else
            printf("mtu name=%s errno=%d\n", ifs[i].name, errno);
    }
    if (s >= 0)
        close(s);

    printf("== facts: PF_ROUTE RTM_GET\n");
    route_get(0);
    route_get(1);
}

int main(int argc, char **argv)
{
    struct ifaddrs *all;
    int do_list = 1, do_facts = 1, do_counters = 0;

    alarm(30);
    if (argc > 1 && !strcmp(argv[1], "--counters")) {
        do_list = do_facts = 0;
        do_counters = 1;
    } else if (argc > 1 && !strcmp(argv[1], "--routes")) {
        route_lines = 1;
        route_get(0);
        route_get(1);
        return 0;
    } else if (argc > 1 && !strcmp(argv[1], "--list"))
        do_facts = 0;
    else if (argc > 1 && !strcmp(argv[1], "--facts"))
        do_list = 0;
    if (getifaddrs(&all) < 0) {
        printf("getifaddrs errno=%d\n", errno);
        return 1;
    }
    collect(all);
    if (do_counters)
        counters_all();
    if (do_list)
        list_all(all);
    if (do_facts)
        facts(all);
    return 0;
}
