/*
 * System files of the synthetic /proc and /sys (Phase 5).  Every value is
 * read at run time (syspage, ClockId, statvfs, devctl, /dev/urandom), never
 * a device default: Linuxemu also runs on the Q20 Classic and the Q5.  A
 * value that can't be read is 0 or left out, and the generator fails with a
 * Linux errno only when a whole file would be made up.
 */
#include "linuxemu.h"
#include "linux_procfs.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dcmd_blk.h>
#include <sys/neutrino.h>
#include <sys/statvfs.h>
#include <sys/syspage.h>
#include <time.h>
#include <unistd.h>

static int generate_version(struct procfs_buffer *b)
{
    return procfs_printf(b, "Linux version " LINUXEMU_UTS_RELEASE
        " (linuxemu@localhost) (unknown compiler) " LINUXEMU_UTS_VERSION
        "\n");
}

/* Nanoseconds since boot from the syspage; read until two reads agree,
   since the 64-bit value can change between its two halves. */
static uint64_t boot_nanoseconds(void)
{
    volatile uint64_t *nsec = &SYSPAGE_ENTRY(qtime)->nsec;
    uint64_t first, second;
    do {
        first = *nsec;
        second = *nsec;
    } while (first != second);
    return first;
}

/* CPU k's idle time in hundredths of a second: pid 1's thread k+1 is the
   idle thread of CPU k, whose CPU time ClockId reads without permission
   (FINDINGS 2026-11-24).  0 or -errno. */
static int cpu_idle_ticks(unsigned cpu, uint64_t *ticks)
{
    struct timespec time;
    int clock = ClockId(1, (int)(cpu + 1));
    if (clock == -1 || clock_gettime(clock, &time) != 0)
        return -(int)linux_errno_number(errno);
    *ticks = (uint64_t)time.tv_sec * 100u +
        (uint64_t)time.tv_nsec / 10000000u;
    return 0;
}

/* Uptime, then the idle time summed over every CPU, both in hundredths,
   truncated, as Linux prints them. */
static int generate_uptime(struct procfs_buffer *b)
{
    uint64_t uptime = boot_nanoseconds() / 10000000u;
    uint64_t idle = 0;
    unsigned cpu, cpus = _syspage_ptr->num_cpu;

    for (cpu = 0; cpu != cpus; ++cpu) {
        uint64_t ticks;
        int result = cpu_idle_ticks(cpu, &ticks);
        if (result != 0) return result;
        idle += ticks;
    }
    return procfs_printf(b, "%llu.%02u %llu.%02u\n",
        (unsigned long long)(uptime / 100u), (unsigned)(uptime % 100u),
        (unsigned long long)(idle / 100u), (unsigned)(idle % 100u));
}

/* QNX pids use the full positive int range (documented as above Linux's
   4194304). */
static int generate_pid_max(struct procfs_buffer *b)
{
    return procfs_printf(b, "2147483647\n");
}

/* QNX commits anonymous memory when it is mapped, which is Linux's mode 2
   (never overcommit). */
static int generate_overcommit(struct procfs_buffer *b)
{
    return procfs_printf(b, "2\n");
}

/* The syspage entry of CPU k.  The entries are per CPU; if there are fewer
   than CPUs, the last one stands in.  0 when there are none. */
static const struct cpuinfo_entry *cpu_entry(unsigned cpu)
{
    const struct cpuinfo_entry *entries = SYSPAGE_ENTRY(cpuinfo);
    unsigned count = SYSPAGE_ENTRY_SIZE(cpuinfo) / sizeof(*entries);
    if (count == 0) return 0;
    return &entries[cpu < count ? cpu : count - 1];
}

/* ARMv7-A baseline plus the syspage flag bits that have an exact Linux
   counterpart in <arm/syspage.h>: NEON is "neon" and VFP_D32 is "vfpd32".
   The header has no plain-VFP bit, and its IDIV bit doesn't say whether
   the ARM or the Thumb instruction set has it (Linux has idiva and idivt),
   so vfp, vfpv3, idiva and idivt are left out. */
static void features(const struct cpuinfo_entry *entry, char *out, size_t size)
{
    uint32_t flags = entry ? entry->flags : 0;
    snprintf(out, size, "half thumb fastmult edsp%s tls%s",
        (flags & ARM_CPU_FLAG_NEON) ? " neon" : "",
        (flags & ARM_CPU_FLAG_VFP_D32) ? " vfpd32" : "");
}

/* The MIDR in the syspage "cpu" field gives implementer, variant, part and
   revision.  No BogoMIPS, Revision or Serial: there is no data source. */
static int generate_cpuinfo(struct procfs_buffer *b)
{
    unsigned cpu, cpus = _syspage_ptr->num_cpu;
    const char *strings = SYSPAGE_ENTRY(strings)->data;
    const struct cpuinfo_entry *last = 0;

    for (cpu = 0; cpu != cpus; ++cpu) {
        const struct cpuinfo_entry *entry = cpu_entry(cpu);
        uint32_t midr = entry ? entry->cpu : 0;
        char list[96];
        int result;
        features(entry, list, sizeof(list));
        result = procfs_printf(b,
            "processor\t: %u\n"
            "model name\t: ARMv7 Processor rev %u (v7l)\n"
            "Features\t: %s\n"
            "CPU implementer\t: 0x%02x\n"
            "CPU architecture: 7\n"
            "CPU variant\t: 0x%x\n"
            "CPU part\t: 0x%03x\n"
            "CPU revision\t: %u\n\n",
            cpu, (unsigned)(midr & 0xfu), list, (unsigned)(midr >> 24),
            (unsigned)((midr >> 20) & 0xfu),
            (unsigned)((midr >> 4) & 0xfffu), (unsigned)(midr & 0xfu));
        if (result != 0) return result;
        last = entry;
    }
    return procfs_printf(b, "Hardware\t: %s\n",
        last ? strings + last->name : "");
}

/* Sizes are in kB.  Buffers, Cached and Swap are 0 (QNX has no page cache
   figure and no swap); Shmem and SReclaimable are 0 for lack of a source.
   MemAvailable is the free typed memory, the same number as MemFree. */
static int generate_meminfo(struct procfs_buffer *b)
{
    uint64_t total, free_bytes;
    unsigned long long total_kb, free_kb;
    if (linux_resource_memory(&total, &free_bytes) != 0) return -EIO;
    total_kb = total / 1024u;
    free_kb = free_bytes / 1024u;
    return procfs_printf(b,
        "MemTotal:      %8llu kB\n"
        "MemFree:       %8llu kB\n"
        "MemAvailable:  %8llu kB\n"
        "Buffers:       %8u kB\n"
        "Cached:        %8u kB\n"
        "SwapCached:    %8u kB\n"
        "SwapTotal:     %8u kB\n"
        "SwapFree:      %8u kB\n"
        "Shmem:         %8u kB\n"
        "SReclaimable:  %8u kB\n",
        total_kb, free_kb, free_kb, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
}

/* Per-CPU idle time comes from cpu_idle_ticks, busy time is the rest of
   the uptime, all reported as user (QNX has no user/system split).  The
   counters QNX can't give are 0. */
static int generate_stat(struct procfs_buffer *b)
{
    unsigned cpu, cpus = _syspage_ptr->num_cpu;
    uint64_t uptime = boot_nanoseconds() / 10000000u;
    uint64_t user_total = 0, idle_total = 0;
    uint64_t *user, *idle;
    int result = 0;

    if (cpus == 0) return -EIO;
    user = malloc(cpus * 2 * sizeof(*user));
    if (user == 0) return -ENOMEM;
    idle = user + cpus;
    for (cpu = 0; cpu != cpus; ++cpu) {
        result = cpu_idle_ticks(cpu, &idle[cpu]);
        if (result != 0) {
            free(user);
            return result;
        }
        user[cpu] = uptime > idle[cpu] ? uptime - idle[cpu] : 0;
        user_total += user[cpu];
        idle_total += idle[cpu];
    }
    result = procfs_printf(b, "cpu  %llu 0 0 %llu 0 0 0 0 0 0\n",
        (unsigned long long)user_total, (unsigned long long)idle_total);
    for (cpu = 0; result == 0 && cpu != cpus; ++cpu)
        result = procfs_printf(b, "cpu%u %llu 0 0 %llu 0 0 0 0 0 0\n", cpu,
            (unsigned long long)user[cpu], (unsigned long long)idle[cpu]);
    free(user);
    if (result != 0) return result;
    return procfs_printf(b,
        "intr 0\nctxt 0\nbtime %llu\nprocesses 0\nprocs_running 1\n"
        "procs_blocked 0\nsoftirq 0 0 0 0 0 0 0 0 0 0 0\n",
        (unsigned long long)SYSPAGE_ENTRY(qtime)->boot_time);
}

/* The load averages are 0: QNX has none.  The 1/1 counts and the last pid
   are part 1's value; part 3 replaces them with the visible processes. */
static int generate_loadavg(struct procfs_buffer *b)
{
    return procfs_printf(b, "0.00 0.00 0.00 1/1 %d\n", (int)getpid());
}

/* A version-4 random UUID from /dev/urandom. */
static int generate_uuid(struct procfs_buffer *b)
{
    unsigned char u[16];
    size_t have = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -(int)linux_errno_number(errno);
    while (have != sizeof(u)) {
        ssize_t count = read(fd, u + have, sizeof(u) - have);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            close(fd);
            return -EIO;
        }
        have += (size_t)count;
    }
    close(fd);
    u[6] = (unsigned char)((u[6] & 0x0fu) | 0x40u);
    u[8] = (unsigned char)((u[8] & 0x3fu) | 0x80u);
    return procfs_printf(b,
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n",
        u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10],
        u[11], u[12], u[13], u[14], u[15]);
}

/* Appends s with the characters a mounts line can't hold written as octal
   escapes, as Linux does. */
static int mounts_escaped(struct procfs_buffer *b, const char *s)
{
    for (; *s; ++s) {
        int result;
        if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\\')
            result = procfs_printf(b, "\\%03o", (unsigned)(unsigned char)*s);
        else
            result = procfs_printf(b, "%c", *s);
        if (result != 0) return result;
    }
    return 0;
}

/* The rootfs line.  Its source is the device QNX reports the rootfs is
   mounted on (devctl DCMD_FSYS_MOUNTED_ON on the rootfs directory, which
   is what QNX df prints), or "none" if that fails.  The type is the
   statvfs base type, and the mode is "ro" when ST_RDONLY. */
static int generate_mounts(struct procfs_buffer *b)
{
    char device[256] = "none";
    char type[64] = "none";
    int read_only = 0;
    struct statvfs64 status;
    const char *root = guest_path_root();
    int fd = open(root, O_RDONLY | O_CLOEXEC);
    int result;

    if (fd >= 0) {
        char buffer[256];
        memset(buffer, 0, sizeof(buffer));
        if (devctl(fd, DCMD_FSYS_MOUNTED_ON, buffer, sizeof(buffer), 0) == 0 &&
                buffer[0] != '\0') {
            buffer[sizeof(buffer) - 1] = '\0';
            strcpy(device, buffer);
        }
        close(fd);
    }
    if (statvfs64(root, &status) == 0) {
        if (status.f_basetype[0] != '\0') {
            strncpy(type, status.f_basetype, sizeof(type) - 1);
            type[sizeof(type) - 1] = '\0';
        }
        read_only = (status.f_flag & ST_RDONLY) != 0;
    }
    result = mounts_escaped(b, device);
    if (result == 0) result = procfs_printf(b, " / ");
    if (result == 0) result = mounts_escaped(b, type);
    if (result == 0)
        result = procfs_printf(b, " %s,relatime 0 0\n",
            read_only ? "ro" : "rw");
    if (result != 0) return result;
    return procfs_printf(b,
        "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
        "sysfs /sys sysfs rw,nosuid,nodev,noexec,relatime 0 0\n"
        "devpts /dev/pts devpts rw,nosuid,noexec,relatime 0 0\n");
}

const struct procfs_file procfs_files[] = {
    { "/proc/cpuinfo", generate_cpuinfo },
    { "/proc/loadavg", generate_loadavg },
    { "/proc/meminfo", generate_meminfo },
    { "/proc/mounts", generate_mounts },
    { "/proc/stat", generate_stat },
    { "/proc/sys/kernel/pid_max", generate_pid_max },
    { "/proc/sys/kernel/random/uuid", generate_uuid },
    { "/proc/sys/vm/overcommit_memory", generate_overcommit },
    { "/proc/uptime", generate_uptime },
    { "/proc/version", generate_version },
};

const size_t procfs_file_count = sizeof(procfs_files) / sizeof(procfs_files[0]);
