/*
 * Phase 5 recon: what process, CPU and mount data can the calling user read
 * on QNX?  One key=value line per fact.
 *
 * usage: phase5-proc-visibility [<path-for-statvfs-and-mount-dev> [<other-user-pid>...]]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <dlfcn.h>
#include <devctl.h>
#include <sys/procfs.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <sys/statvfs.h>

static void info_via(const char *key, const char *path)
{
    procfs_info info;
    int fd = open(path, O_RDONLY);
    if (fd < 0) { printf("%s.open=%s\n", key, strerror(errno)); return; }
    memset(&info, 0, sizeof(info));
    int r = devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), 0);
    if (r != EOK) printf("%s.open=ok %s.proc_info=%s\n", key, key, strerror(r));
    else printf("%s.open=ok %s.proc_info=ok uid=%d threads=%u utime=%llu stime=%llu\n",
        key, key, (int)info.uid, info.num_threads,
        (unsigned long long)info.utime, (unsigned long long)info.stime);
    close(fd);
}

static void thread_clock(pid_t pid, int tid)
{
    struct timespec ts;
    int id = ClockId(pid, tid);
    if (id == -1) { printf("clockid.%d.%d=%s\n", (int)pid, tid, strerror(errno)); return; }
    if (clock_gettime(id, &ts) != 0)
        printf("clockid.%d.%d=gettime:%s\n", (int)pid, tid, strerror(errno));
    else
        printf("clockid.%d.%d=%ld.%09ld\n", (int)pid, tid, (long)ts.tv_sec, ts.tv_nsec);
}

int main(int argc, char **argv)
{
    char key[64], path[64];
    struct cpuinfo_entry *c = SYSPAGE_ENTRY(cpuinfo);
    const char *strings = SYSPAGE_ENTRY(strings)->data;
    struct timespec m, r;
    struct statvfs64 v;
    int ncpu = _syspage_ptr->num_cpu;

    printf("uid=%d\nnum_cpu=%d\n", (int)getuid(), ncpu);
    info_via("self.as", "/proc/self/as");
    snprintf(path, sizeof path, "/proc/%d", (int)getpid());
    info_via("self.pid", path);
    info_via("pid1.as", "/proc/1/as");
    info_via("pid1", "/proc/1");
    for (int t = 1; t <= ncpu; ++t) thread_clock(1, t);
    for (int a = 2; a < argc; ++a) {
        snprintf(key, sizeof key, "pid%s.as", argv[a]);
        snprintf(path, sizeof path, "/proc/%s/as", argv[a]); info_via(key, path);
        snprintf(key, sizeof key, "pid%s", argv[a]);
        snprintf(path, sizeof path, "/proc/%s", argv[a]); info_via(key, path);
        thread_clock(atoi(argv[a]), 1);
    }
    for (int i = 0; i < ncpu; ++i)
        printf("cpu%d.cpu=0x%08x\ncpu%d.speed=%u\ncpu%d.flags=0x%08x\ncpu%d.name=%s\n",
            i, (unsigned)c[i].cpu, i, (unsigned)c[i].speed,
            i, (unsigned)c[i].flags, i, strings + c[i].name);
    clock_gettime(CLOCK_MONOTONIC, &m); clock_gettime(CLOCK_REALTIME, &r);
    printf("monotonic=%ld\nrealtime=%ld\nboot_time=%llu\nqtime_nsec=%llu\n",
        (long)m.tv_sec, (long)r.tv_sec,
        (unsigned long long)SYSPAGE_ENTRY(qtime)->boot_time,
        (unsigned long long)SYSPAGE_ENTRY(qtime)->nsec);
    if (argc > 1) {
        /* Not declared in the SDK headers; look it up at run time. */
        typedef char *(*mount_dev_fn)(const char *, char *);
        mount_dev_fn md = (mount_dev_fn)dlsym(RTLD_DEFAULT, "fsys_get_mount_dev");
        if (statvfs64(argv[1], &v) == 0)
            printf("basetype=%s\nbsize=%lu\nblocks=%llu\nbfree=%llu\nfsid=%lu\nflag=0x%lx\n",
                v.f_basetype, (unsigned long)v.f_bsize,
                (unsigned long long)v.f_blocks, (unsigned long long)v.f_bfree,
                (unsigned long)v.f_fsid, (unsigned long)v.f_flag);
        else
            printf("statvfs=%s\n", strerror(errno));
        if (!md) printf("mount_dev=unavailable\n");
        else {
            char buf[256] = "";
            /* The md(path, buf) signature is a guess; on the Passport dlsym
             * returns NULL, so this call never runs. */
            char *res = md(argv[1], buf);
            printf("mount_dev=%s\n", res ? res : (buf[0] ? buf : "failed"));
        }
    }
    return 0;
}
