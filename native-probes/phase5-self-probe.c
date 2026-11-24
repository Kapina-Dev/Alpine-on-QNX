/*
 * Phase 5 part 2 recon: where can QNX give RSS, virtual size, per-thread
 * state and process start time for /proc/<pid>/{status,stat,statm}?
 * One key=value line per fact, for the probe's own pid and each pid given.
 *
 * usage: phase5-self-probe [<other-devuser-pid>...]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <devctl.h>
#include <sys/procfs.h>
#include <sys/states.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

#define U64(x) ((unsigned long long)(x))
#define MAXSEG 4096

static const char *state_name(int s)
{
    static const char *n[] = { "DEAD", "RUNNING", "READY", "STOPPED", "SEND",
        "RECEIVE", "REPLY", "STACK", "WAITTHREAD", "WAITPAGE", "SIGSUSPEND",
        "SIGWAITINFO", "NANOSLEEP", "MUTEX", "CONDVAR", "JOIN", "INTR", "SEM",
        "WAITCTX", "NET_SEND", "NET_REPLY" };
    return (s >= 0 && s < (int)(sizeof n / sizeof n[0])) ? n[s] : "?";
}

static void *sleeper(void *arg) { (void)arg; for (;;) sleep(1000); return 0; }

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static void *mutexer(void *arg)
{ (void)arg; pthread_mutex_lock(&mu); pthread_mutex_lock(&mu); return 0; }

static void *stopped_target(void *arg) { (void)arg; for (;;) sleep(1000); return 0; }

/* Read a small procfs text file into buf. */
static int slurp(const char *path, char *buf, size_t cap, size_t *len)
{
    int fd = open(path, O_RDONLY);
    size_t n = 0;
    ssize_t r;
    if (fd < 0) return errno;
    while (n + 1 < cap && (r = read(fd, buf + n, cap - 1 - n)) > 0) n += (size_t)r;
    close(fd);
    buf[n] = 0;
    *len = n;
    return 0;
}

static void probe(const char *tag, pid_t pid)
{
    static procfs_mapinfo seg[MAXSEG];
    static char text[1 << 20];
    char path[64];
    procfs_info info;
    procfs_status st;
    int fd, nseg, n, r;
    unsigned long long vsize = 0, private_sz = 0, text_sz = 0;
    unsigned long long hw_pages = 0, pgcount = 0;
    long page = sysconf(_SC_PAGESIZE);

    snprintf(path, sizeof path, "/proc/%d/as", (int)pid);
    fd = open(path, O_RDONLY);
    if (fd < 0) { printf("%s.open_as=%s\n", tag, strerror(errno)); return; }
    memset(&info, 0, sizeof info);
    r = devctl(fd, DCMD_PROC_INFO, &info, sizeof info, 0);
    if (r != EOK) { printf("%s.proc_info=%s\n", tag, strerror(r)); close(fd); return; }
    printf("%s.pid=%d parent=%d pgrp=%d sid=%d flags=0x%x num_threads=%u\n", tag,
        (int)info.pid, (int)info.parent, (int)info.pgrp, (int)info.sid,
        (unsigned)info.flags, info.num_threads);
    printf("%s.start_time_nsec=%llu utime=%llu stime=%llu cutime=%llu cstime=%llu\n", tag,
        U64(info.start_time), U64(info.utime), U64(info.stime), U64(info.cutime),
        U64(info.cstime));
    printf("%s.base_address=0x%llx initial_stack=0x%llx priority=%u\n", tag,
        U64(info.base_address), U64(info.initial_stack), (unsigned)info.priority);
    printf("%s.private_mem=%llu (DCMD_PROC_INFO)\n", tag, U64(info.private_mem));
    printf("%s.sig_ignore=%08x%08x sig_pending=%08x%08x\n", tag,
        (unsigned)info.sig_ignore.__bits[1], (unsigned)info.sig_ignore.__bits[0],
        (unsigned)info.sig_pending.__bits[1], (unsigned)info.sig_pending.__bits[0]);

    /* Segment totals. */
    r = devctl(fd, DCMD_PROC_MAPINFO, NULL, 0, &nseg);
    if (r != EOK) printf("%s.mapinfo_count=%s\n", tag, strerror(r));
    else {
        if (nseg > MAXSEG) nseg = MAXSEG;
        r = devctl(fd, DCMD_PROC_MAPINFO, seg, sizeof seg, &n);
        if (r != EOK) printf("%s.mapinfo=%s\n", tag, strerror(r));
        else {
            if (n > MAXSEG) n = MAXSEG;
            for (int i = 0; i < n; ++i) {
                vsize += seg[i].size;
                if (seg[i].flags & MAP_PRIVATE) private_sz += seg[i].size;
                if (seg[i].flags & PROT_EXEC) text_sz += seg[i].size;
            }
            printf("%s.mapinfo.segments=%d total_size=%llu private_size=%llu exec_size=%llu\n",
                tag, n, U64(vsize), U64(private_sz), U64(text_sz));
            /* Resident pages: PAGEDATA gives one entry per page with PG_* bits. */
            for (int i = 0; i < n; ++i) {
                static procfs_mapinfo pg[1024];
                unsigned long long done = 0;
                while (done < seg[i].size) {
                    int got = 0;
                    pg[0].vaddr = seg[i].vaddr + done;
                    r = devctl(fd, DCMD_PROC_PAGEDATA, pg, sizeof pg, &got);
                    if (r != EOK || got <= 0) break;
                    for (int k = 0; k < got; ++k) {
                        pgcount += pg[k].size / (unsigned long long)page;
                        if (pg[k].flags & PG_HWMAPPED)
                            hw_pages += pg[k].size / (unsigned long long)page;
                        done += pg[k].size;
                    }
                }
                if (r != EOK && i == 0) { printf("%s.pagedata=%s\n", tag, strerror(r)); break; }
            }
            printf("%s.pagedata.pages=%llu hwmapped_pages=%llu hwmapped_kb=%llu\n", tag,
                pgcount, hw_pages, hw_pages * (unsigned long long)page / 1024);
        }
    }

    /* Thread states: TIDSTATUS takes the tid to start at and returns the next one up. */
    for (unsigned t = 1, seen = 0; t < 65536 && seen < info.num_threads + 4u; ++t) {
        memset(&st, 0, sizeof st);
        st.tid = t;
        r = devctl(fd, DCMD_PROC_TIDSTATUS, &st, sizeof st, 0);
        if (r != EOK) { if (seen == 0 && t == 1) printf("%s.tidstatus=%s\n", tag, strerror(r)); break; }
        t = st.tid;
        ++seen;
        printf("%s.thread tid=%u state=%d(%s) flags=0x%x tid_flags=0x%x pri=%u blocked_ns=%llu start_ns=%llu sutime=%llu\n",
            tag, (unsigned)st.tid, (int)st.state, state_name(st.state), (unsigned)st.flags,
            (unsigned)st.tid_flags, (unsigned)st.priority, U64(st.nsec_since_block),
            U64(st.start_time), U64(st.sutime));
    }
    close(fd);

    snprintf(path, sizeof path, "/proc/%d/vmstat", (int)pid);
    r = slurp(path, text, sizeof text, &(size_t){0});
    if (r) printf("%s.vmstat=%s\n", tag, strerror(r));
    else {
        char *line = strtok(text, "\n");
        while (line) { if (!strncmp(line, "as_stats.", 9) && (strstr(line, "map_") || strstr(line, "rss_") || strstr(line, "rlimit") || strstr(line, "anon_rsv") || strstr(line, "vm_"))) printf("%s.vmstat.%s\n", tag, line + 9); line = strtok(0, "\n"); }
    }

    /* mappings: one line per page; count pages whose mi_paddr is non-zero. */
    snprintf(path, sizeof path, "/proc/%d/mappings", (int)pid);
    {
        size_t len = 0;
        r = slurp(path, text, sizeof text, &len);
        if (r) printf("%s.mappings=%s\n", tag, strerror(r));
        else {
            unsigned long lines = 0, paddr_nz = 0, bytes = 0;
            char *p = text;
            printf("%s.mappings.bytes=%zu%s\n", tag, len, len + 1 >= sizeof text ? " (truncated at 1 MiB)" : "");
            while (p && *p) {
                char *nl = strchr(p, '\n');
                unsigned long vaddr, pgsz; unsigned long long paddr;
                if (nl) *nl = 0;
                if (strncmp(p, "mi_vaddr", 8) &&
                    sscanf(p, "%lx,%*x,%*x,%*x,%*x,%*x,%*x,%llx,%*x,%lx", &vaddr, &paddr, &pgsz) == 3) {
                    ++lines;
                    if (paddr) { ++paddr_nz; bytes += pgsz; }
                }
                p = nl ? nl + 1 : 0;
            }
            printf("%s.mappings.lines=%lu paddr_nonzero=%lu resident_kb=%lu\n", tag, lines, paddr_nz, bytes / 1024);
        }
    }
}

int main(int argc, char **argv)
{
    pthread_t t[3];
    char tag[32];
    struct timespec ts;
    volatile char *touch;

    printf("page_size=%ld\n", sysconf(_SC_PAGESIZE));
    clock_gettime(CLOCK_REALTIME, &ts);
    printf("realtime_sec=%ld monotonic_note=start_time_is_nsec_since_boot_or_epoch(compare)\n", (long)ts.tv_sec);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    printf("monotonic_nsec=%llu\n", U64(ts.tv_sec) * 1000000000ull + U64(ts.tv_nsec));
    printf("boot_time=%llu\n", U64(SYSPAGE_ENTRY(qtime)->boot_time));

    /* Self: a sleeping thread, a mutex-blocked thread, a nanosleeping one. */
    pthread_create(&t[0], 0, sleeper, 0);
    pthread_mutex_lock(&mu);
    pthread_create(&t[1], 0, mutexer, 0);
    usleep(200000);
    probe("self.before", getpid());
    /* Touch 4 MiB of fresh anonymous memory and see what grows. */
    touch = mmap(0, 4 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (touch == MAP_FAILED) { printf("mmap=%s\n", strerror(errno)); return 1; }
    printf("self.mmap_untouched=4194304\n");
    probe("self.mapped", getpid());
    for (int i = 0; i < (4 << 20); i += 4096) touch[i] = 1;
    printf("self.touched=4194304\n");
    probe("self.touched", getpid());
    (void)stopped_target;
    for (int a = 1; a < argc; ++a) {
        snprintf(tag, sizeof tag, "pid%s", argv[a]);
        probe(tag, (pid_t)atoi(argv[a]));
    }
    return 0;
}
