/*
 * SIOCGIF* interface ioctls (Phase 5 part 4, task 4; guest fixture, musl).
 * Run by scripts/run-network-smoke.sh, which compares the stdout lines
 * with phase5-net-probe --list:
 *   conf name=<n> addr=<ip>     one per SIOCGIFCONF entry
 *   if name=<n> index=<i> flags=<low 16 bits> type=<ARPHRD> mac=<hex|-> mtu=<m>
 *                               one per interface, found by SIOCGIFNAME 1..255
 *   ifaddr name=<n> addr=<ip> prefix=<n> peer=<ip|-> brd=<ip|->
 *                               the first IPv4 address per interface, from
 *                               SIOCGIFADDR/NETMASK/DSTADDR/BRDADDR
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(20) ends a hang):
 *   10 socket(AF_INET, SOCK_DGRAM) failed
 *   11 SIOCGIFCONF with a NULL buffer doesn't give a positive multiple of 32
 *   12 a full SIOCGIFCONF isn't that length of AF_INET entries, or a
 *      32-byte buffer doesn't give exactly one entry
 *   13 SIOCGIFNAME found no interface, or SIOCGIFINDEX of a name isn't its
 *      index
 *   14 SIOCGIFFLAGS/HWADDR/MTU failed on a listed interface
 *   15 SIOCGIFADDR/NETMASK/DSTADDR/BRDADDR failed on an interface that has an
 *      IPv4 address, or SIOCGIFADDR isn't its first SIOCGIFCONF entry
 *   16 SIOCGIFADDR on an interface without IPv4 isn't EADDRNOTAVAIL
 *      (skipped with a note when every interface has one)
 *   17 name "nosuch0" isn't ENODEV (FLAGS, INDEX, ADDR), or SIOCGIFNAME of
 *      index 9999 isn't ENODEV
 *   18 SIOCSIFFLAGS or SIOCSIFADDR isn't EPERM
 *   19 SIOCGIFFLAGS on a regular file isn't ENOTTY
 *   20 on a netlink socket SIOCGIFCONF, SIOCGIFFLAGS or SIOCGIFINDEX failed
 *      or differs from the datagram socket's
 *   21 if_nametoindex/if_indextoname don't round-trip
 *   22 SIOCGIFMETRIC, SIOCGIFTXQLEN or SIOCGIFMAP isn't 0/zeros
 *   23 SIOCGIFFLAGS on fd 999 isn't EBADF, or a NULL argument isn't EFAULT
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAXIF 256

static const char *me = "net-ioctl";

static int fail(int check)
{
    fprintf(stderr, "%s: check %d failed (errno %d)\n", me, check, errno);
    return check;
}

struct ifent { char name[IFNAMSIZ]; int index; };
static struct ifent ifs[MAXIF];
static int nifs;

static const char *ip4(const struct sockaddr *sa, char *buffer)
{
    return inet_ntop(AF_INET, &((const struct sockaddr_in *)sa)->sin_addr,
        buffer, 64);
}

static int get(int fd, unsigned long request, const char *name,
    struct ifreq *r)
{
    memset(r, 0, sizeof(*r));
    snprintf(r->ifr_name, sizeof(r->ifr_name), "%s", name);
    return ioctl(fd, request, r);
}

static unsigned popcount_mask(const struct sockaddr *sa)
{
    uint32_t v = ntohl(((const struct sockaddr_in *)sa)->sin_addr.s_addr);
    unsigned bits = 0;
    while (v & 0x80000000u) { ++bits; v <<= 1; }
    return bits;
}

static int errno_is(int result, int expected)
{
    return result < 0 && errno == expected;
}

int main(void)
{
    int fd, nl, regular, i, count, index;
    struct ifconf conf;
    struct ifreq r, *entries;
    static struct ifreq buffer[MAXIF];
    char a[64], mask[64], path[64];
    int have_without_v4 = 0;

    alarm(20);
    setvbuf(stdout, 0, _IOLBF, 0);
    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return fail(10);

    conf.ifc_len = 0;
    conf.ifc_buf = 0;
    if (ioctl(fd, SIOCGIFCONF, &conf) != 0 || conf.ifc_len <= 0 ||
            conf.ifc_len % 32 != 0)
        return fail(11);
    count = conf.ifc_len / 32;
    if (count > MAXIF) count = MAXIF;
    conf.ifc_buf = (char *)buffer;
    if (ioctl(fd, SIOCGIFCONF, &conf) != 0 || conf.ifc_len != count * 32)
        return fail(12);
    entries = buffer;
    for (i = 0; i != count; ++i) {
        if (entries[i].ifr_addr.sa_family != AF_INET) return fail(12);
        printf("conf name=%.15s addr=%s\n", entries[i].ifr_name,
            ip4(&entries[i].ifr_addr, a));
    }
    conf.ifc_len = 32;
    conf.ifc_buf = (char *)&r;
    if (ioctl(fd, SIOCGIFCONF, &conf) != 0 || conf.ifc_len != 32)
        return fail(12);

    for (index = 1; index < MAXIF; ++index) {
        memset(&r, 0, sizeof(r));
        r.ifr_ifindex = index;
        if (ioctl(fd, SIOCGIFNAME, &r) != 0) {
            if (errno != ENODEV) return fail(13);
            continue;
        }
        snprintf(ifs[nifs].name, IFNAMSIZ, "%.15s", r.ifr_name);
        ifs[nifs++].index = index;
    }
    if (nifs == 0) return fail(13);
    for (i = 0; i != nifs; ++i) {
        unsigned char *m;
        char macs[16] = "-";
        int nonzero = 0, k, flags, type, mtu;
        const struct sockaddr *first = 0;
        if (get(fd, SIOCGIFINDEX, ifs[i].name, &r) != 0 ||
                r.ifr_ifindex != ifs[i].index)
            return fail(13);
        if (get(fd, SIOCGIFFLAGS, ifs[i].name, &r) != 0) return fail(14);
        flags = (unsigned short)r.ifr_flags;
        if (get(fd, SIOCGIFHWADDR, ifs[i].name, &r) != 0) return fail(14);
        type = r.ifr_hwaddr.sa_family;
        m = (unsigned char *)r.ifr_hwaddr.sa_data;
        for (k = 0; k != 6; ++k) nonzero |= m[k];
        if (nonzero)
            snprintf(macs, sizeof(macs), "%02x%02x%02x%02x%02x%02x", m[0],
                m[1], m[2], m[3], m[4], m[5]);
        if (get(fd, SIOCGIFMTU, ifs[i].name, &r) != 0) return fail(14);
        mtu = r.ifr_mtu;
        printf("if name=%s index=%d flags=%x type=%d mac=%s mtu=%d\n",
            ifs[i].name, ifs[i].index, flags, type, macs, mtu);

        for (k = 0; k != count; ++k)
            if (strncmp(entries[k].ifr_name, ifs[i].name, IFNAMSIZ) == 0) {
                first = &entries[k].ifr_addr;
                break;
            }
        if (first == 0) {
            have_without_v4 = 1;
            if (get(fd, SIOCGIFADDR, ifs[i].name, &r) == 0 ||
                    errno != EADDRNOTAVAIL)
                return fail(16);
            continue;
        }
        {
            char d[64] = "-", b[64] = "-";
            if (get(fd, SIOCGIFADDR, ifs[i].name, &r) != 0 ||
                    memcmp(&((struct sockaddr_in *)&r.ifr_addr)->sin_addr,
                        &((const struct sockaddr_in *)first)->sin_addr, 4))
                return fail(15);
            ip4(&r.ifr_addr, a);
            if (get(fd, SIOCGIFNETMASK, ifs[i].name, &r) != 0)
                return fail(15);
            snprintf(mask, sizeof(mask), "%u", popcount_mask(&r.ifr_netmask));
            if (get(fd, SIOCGIFDSTADDR, ifs[i].name, &r) != 0)
                return fail(15);
            if (flags & IFF_POINTOPOINT) ip4(&r.ifr_dstaddr, d);
            if (get(fd, SIOCGIFBRDADDR, ifs[i].name, &r) != 0)
                return fail(15);
            if (!(flags & IFF_POINTOPOINT) && (flags & IFF_BROADCAST))
                ip4(&r.ifr_broadaddr, b);
            printf("ifaddr name=%s addr=%s prefix=%s peer=%s brd=%s\n",
                ifs[i].name, a, mask, d, b);
        }
        if (get(fd, SIOCGIFMETRIC, ifs[i].name, &r) != 0 || r.ifr_metric != 0)
            return fail(22);
        if (get(fd, SIOCGIFTXQLEN, ifs[i].name, &r) != 0 || r.ifr_qlen != 0)
            return fail(22);
        {
            struct ifreq z;
            memset(&z, 0, sizeof(z));
            if (get(fd, SIOCGIFMAP, ifs[i].name, &r) != 0 ||
                    memcmp(&r.ifr_map, &z.ifr_map, sizeof(z.ifr_map)))
                return fail(22);
        }
    }
    if (!have_without_v4)
        fprintf(stderr, "%s: note: every interface has IPv4; check 16 "
            "not exercised\n", me);

    if (!errno_is(get(fd, SIOCGIFFLAGS, "nosuch0", &r), ENODEV) ||
            !errno_is(get(fd, SIOCGIFINDEX, "nosuch0", &r), ENODEV) ||
            !errno_is(get(fd, SIOCGIFADDR, "nosuch0", &r), ENODEV))
        return fail(17);
    memset(&r, 0, sizeof(r));
    r.ifr_ifindex = 9999;
    if (!errno_is(ioctl(fd, SIOCGIFNAME, &r), ENODEV)) return fail(17);

    if (!errno_is(get(fd, SIOCSIFFLAGS, ifs[0].name, &r), EPERM) ||
            !errno_is(get(fd, SIOCSIFADDR, ifs[0].name, &r), EPERM))
        return fail(18);

    snprintf(path, sizeof(path), "/tmp/net-ioctl.%d", (int)getpid());
    regular = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (regular >= 0) unlink(path);
    if (regular < 0 ||
            !errno_is(get(regular, SIOCGIFFLAGS, ifs[0].name, &r), ENOTTY))
        return fail(19);
    close(regular);

    nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0);
    if (nl < 0) return fail(20);
    {
        static struct ifreq again[MAXIF];
        conf.ifc_len = count * 32;
        conf.ifc_buf = (char *)again;
        if (ioctl(nl, SIOCGIFCONF, &conf) != 0 || conf.ifc_len != count * 32 ||
                memcmp(again, buffer, (size_t)count * 32) != 0)
            return fail(20);
        for (i = 0; i != nifs; ++i) {
            if (get(nl, SIOCGIFFLAGS, ifs[i].name, &r) != 0) return fail(20);
            if (get(nl, SIOCGIFINDEX, ifs[i].name, &r) != 0 ||
                    r.ifr_ifindex != ifs[i].index)
                return fail(20);
        }
    }
    close(nl);

    for (i = 0; i != nifs; ++i) {
        char back[IF_NAMESIZE];
        if (if_nametoindex(ifs[i].name) != (unsigned)ifs[i].index ||
                if_indextoname(ifs[i].index, back) == 0 ||
                strcmp(back, ifs[i].name) != 0)
            return fail(21);
    }
    if (if_nametoindex("nosuch0") != 0) return fail(21);

    if (!errno_is(get(999, SIOCGIFFLAGS, ifs[0].name, &r), EBADF) ||
            !errno_is(ioctl(fd, SIOCGIFFLAGS, 0), EFAULT))
        return fail(23);
    close(fd);
    fprintf(stderr, "%s: ok\n", me);
    return 0;
}
