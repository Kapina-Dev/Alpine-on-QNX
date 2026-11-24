/*
 * System files of the synthetic /proc and /sys (Phase 5).  Every value is
 * read at run time (syspage, ClockId), never a device default: Linuxemu
 * also runs on the Q20 Classic and the Q5.
 */
#include "linuxemu.h"
#include "linux_procfs.h"

#include <errno.h>
#include <stdint.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <time.h>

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

/* Uptime, then the idle time summed over every CPU: pid 1's threads
   1..num_cpu are the per-CPU idle threads, whose CPU time ClockId reads
   without permission (FINDINGS 2026-11-24).  Both in hundredths,
   truncated, as Linux prints them. */
static int generate_uptime(struct procfs_buffer *b)
{
    uint64_t uptime = boot_nanoseconds() / 10000000u;
    uint64_t idle = 0;
    unsigned cpu, cpus = _syspage_ptr->num_cpu;

    for (cpu = 1; cpu <= cpus; ++cpu) {
        struct timespec time;
        int clock = ClockId(1, (int)cpu);
        if (clock == -1 || clock_gettime(clock, &time) != 0)
            return -(int)linux_errno_number(errno);
        idle += (uint64_t)time.tv_sec * 100u +
            (uint64_t)time.tv_nsec / 10000000u;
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

const struct procfs_file procfs_files[] = {
    { "/proc/sys/kernel/pid_max", generate_pid_max },
    { "/proc/uptime", generate_uptime },
    { "/proc/version", generate_version },
};

const size_t procfs_file_count = sizeof(procfs_files) / sizeof(procfs_files[0]);
