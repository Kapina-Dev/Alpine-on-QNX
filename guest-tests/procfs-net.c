/*
 * /proc/net, /proc/<pid>/net/dev and /proc/<pid>/net/if_inet6 (Phase 5
 * part 4, task 5; guest fixture, musl).  Run by scripts/run-procfs-smoke.sh
 * (no arguments: structure only) and scripts/run-network-smoke.sh, which
 * passes the file of phase5-net-probe --counters taken just before the run
 * and compares the stdout lines with phase5-net-probe --list:
 *   dev name=<n>                           one per /proc/net/dev line, in order
 *   inet6 name=<n> addr=<text> prefix=<p> scope=<rt scope>
 *                                          one per if_inet6 line, in order
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(20) ends a hang):
 *   10 readlink("/proc/net") isn't "self/net"
 *   11 /proc/net/dev can't be read, its first two lines aren't the pinned
 *      headers, or a further line doesn't parse with the pinned format
 *   12 a /proc/net/dev line's name isn't an interface of if_nameindex(), or
 *      the names aren't in index order
 *   13 a /proc/net/dev counter is below the probe's value taken just before
 *      (only with the counters file argument)
 *   14 an if_inet6 line doesn't match the pinned format, its index isn't
 *      if_nametoindex(name), or its scope/prefix are inconsistent
 *   15 /proc/<child>/net/dev differs in names from the parent's, or
 *      /proc/<child>/net/if_inet6 differs from the parent's
 *   16 /proc/net/route isn't ENOENT
 *   17 /proc/self/net doesn't list exactly dev and if_inet6
 *   18 /proc/net/dev through the /proc/net link and /proc/self/net/dev
 *      differ in names, or /proc/self/net/nothing isn't ENOENT
 *   19 a second read of /proc/net/dev from offset 0 (lseek) differs in
 *      names, or a 4-byte read doesn't return the first 4 bytes
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAXIF 64
#define TEXT 16384

static const char *me = "procfs-net";

static int fail(int check)
{
    fprintf(stderr, "%s: check %d failed (errno %d)\n", me, check, errno);
    return check;
}

static const char header1[] =
    "Inter-|   Receive                                                "
    "|  Transmit\n";
static const char header2[] =
    " face |bytes    packets errs drop fifo frame compressed multicast"
    "|bytes    packets errs drop fifo colls carrier compressed\n";

static int slurp(const char *path, char *buffer, size_t size)
{
    int fd = open(path, O_RDONLY);
    size_t length = 0;
    ssize_t got;

    if (fd < 0) return -1;
    while (length + 1 < size &&
            (got = read(fd, buffer + length, size - 1 - length)) > 0)
        length += (size_t)got;
    close(fd);
    buffer[length] = '\0';
    return (int)length;
}

struct dev { char name[IFNAMSIZ]; unsigned long long v[16]; };

/* Parses the lines after the headers; returns the count or -1. */
static int parse_dev(const char *text, struct dev *devs)
{
    size_t h1 = sizeof(header1) - 1, h2 = sizeof(header2) - 1;
    const char *cursor;
    int count = 0;

    if (strncmp(text, header1, h1) != 0 ||
            strncmp(text + h1, header2, h2) != 0)
        return -1;
    for (cursor = text + h1 + h2; *cursor != '\0'; ) {
        const char *end = strchr(cursor, '\n');
        char line[512], *colon;
        int used, k;
        size_t length;

        if (end == 0 || count == MAXIF) return -1;
        length = (size_t)(end - cursor);
        if (length >= sizeof(line)) return -1;
        memcpy(line, cursor, length);
        line[length] = '\0';
        colon = strchr(line, ':');
        if (colon == 0) return -1;
        *colon = '\0';
        /* "%6s": right-aligned in six columns, longer names unpadded. */
        for (used = 0; line[used] == ' '; ++used) {}
        if (strlen(line + used) == 0 || strlen(line) < 6 ||
                strlen(line + used) >= IFNAMSIZ)
            return -1;
        snprintf(devs[count].name, IFNAMSIZ, "%s", line + used);
        {
            const char *p = colon + 1;
            for (k = 0; k != 16; ++k) {
                char *stop;
                devs[count].v[k] = strtoull(p, &stop, 10);
                if (stop == p) return -1;
                p = stop;
            }
            if (*p != '\0') return -1;
        }
        cursor = end + 1;
        ++count;
    }
    return count;
}

/* Exact column check of one line with the pinned printf. */
static int format_ok(const char *text, const struct dev *devs, int count)
{
    char want[TEXT];
    size_t length = 0;
    int i;

    length += (size_t)snprintf(want + length, sizeof(want) - length, "%s%s",
        header1, header2);
    for (i = 0; i != count; ++i) {
        const unsigned long long *v = devs[i].v;
        length += (size_t)snprintf(want + length, sizeof(want) - length,
            "%6s:%8llu %7llu %4llu %4llu %4llu %5llu %10llu %9llu "
            "%8llu %7llu %4llu %4llu %4llu %5llu %7llu %10llu\n",
            devs[i].name, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7],
            v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15]);
    }
    return strcmp(want, text) == 0;
}

struct inet6 { char hex[33]; unsigned index, prefix, scope, flags;
               char name[IFNAMSIZ]; };

static int parse_inet6(const char *text, struct inet6 *out, int max)
{
    int count = 0;
    const char *cursor = text;

    while (*cursor != '\0') {
        const char *end = strchr(cursor, '\n');
        char line[256], rest[64];
        size_t length, k;

        if (end == 0 || count == max) return -1;
        length = (size_t)(end - cursor);
        if (length >= sizeof(line)) return -1;
        memcpy(line, cursor, length);
        line[length] = '\0';
        if (length < 32 + 4 * 3 + 1 + 1 || line[32] != ' ') return -1;
        for (k = 0; k != 32; ++k)
            if (!((line[k] >= '0' && line[k] <= '9') ||
                    (line[k] >= 'a' && line[k] <= 'f')))
                return -1;
        memcpy(out[count].hex, line, 32);
        out[count].hex[32] = '\0';
        if (sscanf(line + 33, "%2x %2x %2x %2x %63s", &out[count].index,
                &out[count].prefix, &out[count].scope, &out[count].flags,
                rest) != 5)
            return -1;
        /* The pinned shape: "XX XX XX 80 +name", fields two digits each. */
        if (line[35] != ' ' || line[38] != ' ' || line[41] != ' ' ||
                line[44] != ' ' || strncmp(line + 42, "80", 2) != 0 ||
                out[count].flags != 0x80)
            return -1;
        for (k = 44; line[k] == ' '; ++k) {}
        if (strchr(rest, ' ') != 0) return -1;
        snprintf(out[count].name, IFNAMSIZ, "%s", line + k);
        if (strcmp(out[count].name, rest) != 0) return -1;
        cursor = end + 1;
        ++count;
    }
    return count;
}

static int same_names(const struct dev *a, int na, const struct dev *b,
    int nb)
{
    int i;
    if (na != nb) return 0;
    for (i = 0; i != na; ++i)
        if (strcmp(a[i].name, b[i].name) != 0) return 0;
    return 1;
}

/* The counters file: lines of
   counters name=<n> rx_bytes=<v> rx_packets=<v> rx_errs=<v> rx_drop=<v>
   rx_multicast=<v> tx_bytes=<v> tx_packets=<v> tx_errs=<v> collisions=<v> */
static int check_counters(const char *path, const struct dev *devs, int count)
{
    FILE *f = fopen(path, "r");
    char line[512];
    int seen = 0;
    /* /proc/net/dev column of each field above. */
    static const int column[9] = { 0, 1, 2, 3, 7, 8, 9, 10, 13 };

    if (f == 0) return -1;
    while (fgets(line, sizeof(line), f) != 0) {
        char name[IFNAMSIZ];
        unsigned long long v[9];
        int i, k;

        if (sscanf(line, "counters name=%15s rx_bytes=%llu rx_packets=%llu "
                "rx_errs=%llu rx_drop=%llu rx_multicast=%llu tx_bytes=%llu "
                "tx_packets=%llu tx_errs=%llu collisions=%llu", name, &v[0],
                &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8]) != 10)
            continue;
        for (i = 0; i != count; ++i) {
            if (strcmp(devs[i].name, name) != 0) continue;
            for (k = 0; k != 9; ++k)
                if (devs[i].v[column[k]] < v[k]) {
                    fprintf(stderr, "%s: %s column %d is %llu, below %llu\n",
                        me, name, column[k], devs[i].v[column[k]], v[k]);
                    fclose(f);
                    return -1;
                }
            break;
        }
        if (i == count) {
            fprintf(stderr, "%s: %s missing from /proc/net/dev\n", me, name);
            fclose(f);
            return -1;
        }
        ++seen;
    }
    fclose(f);
    return seen > 0 ? 0 : -1;
}

int main(int argc, char **argv)
{
    static char text[TEXT], child_text[TEXT], via_link[TEXT], again[TEXT];
    static struct dev devs[MAXIF], other[MAXIF];
    static struct inet6 v6[MAXIF], child_v6[MAXIF];
    char target[64], path[64];
    ssize_t n;
    int count, other_count, v6_count, child_v6_count, i, fd;
    struct if_nameindex *names;
    int pipefd[2], status;
    pid_t child;
    DIR *dir;
    struct dirent *entry;
    int saw_dev = 0, saw_inet6 = 0, saw_other = 0;
    char child_dev[64], child_inet6[64];

    alarm(20);
    setvbuf(stdout, 0, _IOLBF, 0);

    n = readlink("/proc/net", target, sizeof(target) - 1);
    if (n < 0) return fail(10);
    target[n] = '\0';
    if (strcmp(target, "self/net") != 0) return fail(10);

    if (slurp("/proc/net/dev", text, sizeof(text)) <= 0) return fail(11);
    count = parse_dev(text, devs);
    if (count < 1 || !format_ok(text, devs, count)) return fail(11);

    names = if_nameindex();
    if (names == 0) return fail(12);
    {
        int last = 0, listed = 0;
        for (i = 0; i != count; ++i) {
            struct if_nameindex *p;
            int found = 0;
            for (p = names; p->if_index != 0; ++p)
                if (strcmp(p->if_name, devs[i].name) == 0) {
                    found = (int)p->if_index;
                    break;
                }
            if (found == 0 || found <= last) return fail(12);
            last = found;
        }
        for (struct if_nameindex *p = names; p->if_index != 0; ++p) ++listed;
        if (listed != count) return fail(12);
    }
    if_freenameindex(names);

    if (argc > 1 && check_counters(argv[1], devs, count) != 0) return fail(13);

    if (slurp("/proc/net/if_inet6", text, sizeof(text)) < 0) return fail(14);
    v6_count = parse_inet6(text, v6, MAXIF);
    if (v6_count < 0) return fail(14);
    for (i = 0; i != v6_count; ++i) {
        unsigned char raw[16];
        char tx[64];
        int k, rt_scope;
        if ((int)if_nametoindex(v6[i].name) != (int)v6[i].index)
            return fail(14);
        if (v6[i].prefix > 128 || (v6[i].scope != 0 && v6[i].scope != 0x10 &&
                v6[i].scope != 0x20))
            return fail(14);
        for (k = 0; k != 16; ++k) {
            unsigned byte;
            sscanf(v6[i].hex + 2 * k, "%2x", &byte);
            raw[k] = (unsigned char)byte;
        }
        /* KAME scope ids must not leak: fe80::/10 has bytes 2-3 zero. */
        if (raw[0] == 0xfe && (raw[1] & 0xc0) == 0x80 &&
                (raw[2] != 0 || raw[3] != 0))
            return fail(14);
        if (inet_ntop(AF_INET6, raw, tx, sizeof(tx)) == 0) return fail(14);
        rt_scope = v6[i].scope == 0x10 ? 254 : v6[i].scope == 0x20 ? 253 : 0;
        printf("inet6 name=%s addr=%s prefix=%u scope=%d\n", v6[i].name, tx,
            v6[i].prefix, rt_scope);
    }
    for (i = 0; i != count; ++i) printf("dev name=%s\n", devs[i].name);

    /* The child reads the same names (and the same addresses). */
    if (pipe(pipefd) != 0) return fail(15);
    child = fork();
    if (child < 0) return fail(15);
    if (child == 0) {
        char message[32];
        close(pipefd[0]);
        snprintf(message, sizeof(message), "%d", (int)getpid());
        (void)!write(pipefd[1], message, strlen(message) + 1);
        pause();
        _exit(0);
    }
    close(pipefd[1]);
    {
        char message[32];
        n = read(pipefd[0], message, sizeof(message) - 1);
        if (n <= 0) { kill(child, 9); return fail(15); }
        message[n - 1] = '\0';
    }
    snprintf(child_dev, sizeof(child_dev), "/proc/%d/net/dev", (int)child);
    snprintf(child_inet6, sizeof(child_inet6), "/proc/%d/net/if_inet6",
        (int)child);
    if (slurp(child_dev, child_text, sizeof(child_text)) <= 0 ||
            (other_count = parse_dev(child_text, other)) < 0 ||
            !same_names(devs, count, other, other_count) ||
            slurp(child_inet6, child_text, sizeof(child_text)) < 0 ||
            (child_v6_count = parse_inet6(child_text, child_v6, MAXIF)) !=
                v6_count ||
            strcmp(child_text, text) != 0) {
        int saved = errno;
        kill(child, 9);
        waitpid(child, &status, 0);
        errno = saved;
        return fail(15);
    }
    kill(child, 9);
    waitpid(child, &status, 0);
    close(pipefd[0]);

    if (open("/proc/net/route", O_RDONLY) >= 0 || errno != ENOENT)
        return fail(16);

    dir = opendir("/proc/self/net");
    if (dir == 0) return fail(17);
    while ((entry = readdir(dir)) != 0) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        if (strcmp(entry->d_name, "dev") == 0) ++saw_dev;
        else if (strcmp(entry->d_name, "if_inet6") == 0) ++saw_inet6;
        else ++saw_other;
    }
    closedir(dir);
    if (saw_dev != 1 || saw_inet6 != 1 || saw_other != 0) return fail(17);

    snprintf(path, sizeof(path), "/proc/self/net/dev");
    if (slurp(path, via_link, sizeof(via_link)) <= 0 ||
            (other_count = parse_dev(via_link, other)) < 0 ||
            !same_names(devs, count, other, other_count))
        return fail(18);
    if (open("/proc/self/net/nothing", O_RDONLY) >= 0 || errno != ENOENT)
        return fail(18);

    fd = open("/proc/net/dev", O_RDONLY);
    if (fd < 0) return fail(19);
    {
        char head[4];
        if (read(fd, head, 4) != 4 || memcmp(head, header1, 4) != 0)
            return fail(19);
        if (lseek(fd, 0, SEEK_SET) != 0) return fail(19);
        n = read(fd, again, sizeof(again) - 1);
        if (n <= 0) return fail(19);
        again[n] = '\0';
        if ((other_count = parse_dev(again, other)) < 0 ||
                !same_names(devs, count, other, other_count))
            return fail(19);
    }
    close(fd);
    return 0;
}
