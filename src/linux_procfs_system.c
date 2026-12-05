/*
 * System files of the synthetic /proc and /sys (Phase 5).  Every value is
 * read at run time (syspage, ClockId, statvfs, devctl, /dev/urandom), never
 * a device default: Linuxemu also runs on the Q20 Classic and the Q5.  A
 * value that can't be read is 0 or left out (a /sys file whose source has
 * no value is absent: procfs_file.present), and the generator fails with a
 * Linux errno only when a whole file would be made up.
 */
#include "linuxemu.h"
#include "linux_procfs.h"
#include "linux_procfs_process.h"
#include "guest_fd.h"
#include "guest_cred.h"
#include "guest_pid.h"
#include "linux_netif.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dcmd_blk.h>
#include <limits.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/states.h>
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

/* Guest ids are 2..32767 (guest_pid.h), Linux's default limit. */
static int generate_pid_max(struct procfs_buffer *b)
{
    return procfs_printf(b, "%d\n", GUEST_PID_MAX);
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
   the uptime, all reported as user (QNX has no user/system split).
   procs_running is loadavg's R (procfs_thread_counts); the counters QNX
   can't give are 0, processes and procs_blocked among them. */
static int generate_stat(struct procfs_buffer *b)
{
    unsigned cpu, cpus = _syspage_ptr->num_cpu;
    uint64_t uptime = boot_nanoseconds() / 10000000u;
    uint64_t user_total = 0, idle_total = 0;
    uint64_t *user, *idle;
    unsigned running, total;
    int32_t last_pid;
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
    result = procfs_thread_counts(&running, &total, &last_pid);
    if (result != 0) return result;
    return procfs_printf(b,
        "intr 0\nctxt 0\nbtime %llu\nprocesses 0\nprocs_running %u\n"
        "procs_blocked 0\nsoftirq 0 0 0 0 0 0 0 0 0 0 0\n",
        (unsigned long long)SYSPAGE_ENTRY(qtime)->boot_time, running);
}

/* The load averages are 0: QNX has none.  R/T are the running and all
   visible threads (helpers excluded; the reader counts as running), and
   the last field is the visible pid started last. */
static int generate_loadavg(struct procfs_buffer *b)
{
    unsigned running, total;
    int32_t last_pid;
    int result = procfs_thread_counts(&running, &total, &last_pid);
    if (result != 0) return result;
    return procfs_printf(b, "0.00 0.00 0.00 %u/%u %d\n", running, total,
        (int)procfs_shown_pid(last_pid));
}

/* A version-4 random UUID from /dev/urandom. */
static int generate_uuid(struct procfs_buffer *b)
{
    unsigned char u[16];
    size_t have = 0;
    int fd = guest_fd_open_hidden("/dev/urandom", O_RDONLY);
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
    int fd = guest_fd_open_hidden(root, O_RDONLY);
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

/* ---- /sys: CPU files ---- */

/* "0-<N-1>\n", or "0\n" for one CPU. */
static int generate_cpu_range(struct procfs_buffer *b)
{
    unsigned cpus = _syspage_ptr->num_cpu;
    if (cpus > 1) return procfs_printf(b, "0-%u\n", cpus - 1);
    return procfs_printf(b, "0\n");
}

static int cpu_range_present(void)
{
    return _syspage_ptr->num_cpu != 0;
}

static int cpu_speed_present(void)
{
    const struct cpuinfo_entry *entry = cpu_entry(procfs_index());
    return entry != 0 && entry->speed != 0;
}

/* The syspage speed is in MHz; cpufreq files are in kHz. */
static int generate_cpu_max_freq(struct procfs_buffer *b)
{
    const struct cpuinfo_entry *entry = cpu_entry(procfs_index());
    if (entry == 0 || entry->speed == 0) return -ENOENT;
    return procfs_printf(b, "%llu\n", (unsigned long long)entry->speed * 1000u);
}

/* ---- /sys: PPS-backed sources ---- */

/* Scopes: inside one the snapshots below are read once and reused (a
   listing or an open asks for presence of many files); outside one, every
   request reads afresh.  Nothing outlives the outermost scope's use: the
   next scope bumps the generation, so a read at offset 0 always sees
   current values.  The cached other process (procfs_process_get) is
   closed when the outermost scope ends. */
static __thread unsigned scope_depth, scope_generation;

void procfs_scope_enter(void)
{
    if (scope_depth++ == 0 && ++scope_generation == 0) scope_generation = 1;
}

unsigned procfs_scope_generation(void)
{
    return scope_depth != 0 ? scope_generation : 0;
}

void procfs_scope_leave(void)
{
    if (scope_depth != 0 && --scope_depth == 0) procfs_process_release();
}

/* Reads a whole PPS object into a NUL-terminated heap string, in one read
   (a small buffer gives EMSGSIZE, FINDINGS 2026-11-24): 4 KiB, doubled on
   EMSGSIZE up to 64 KiB.  0, or -1. */
static int read_pps(const char *path, char **text, size_t *length)
{
    size_t capacity = 4096;
    for (;;) {
        char *buffer = malloc(capacity + 1);
        ssize_t count;
        int error, fd;
        if (buffer == 0) return -1;
        fd = guest_fd_open_hidden(path, O_RDONLY);
        if (fd < 0) {
            free(buffer);
            return -1;
        }
        do count = read(fd, buffer, capacity);
        while (count < 0 && errno == EINTR);
        error = errno;
        close(fd);
        if (count >= 0) {
            buffer[count] = '\0';
            *text = buffer;
            *length = (size_t)count;
            return 0;
        }
        free(buffer);
        if (error != EMSGSIZE || capacity >= 65536) return -1;
        capacity *= 2;
    }
}

/* The start of the line that begins with prefix (after the prefix), or 0.
   The first call ends every line of text with a NUL (text then holds the
   lines back to back, closed by an empty one); later calls rely on that. */
static char *pps_line(char *text, size_t length, const char *prefix)
{
    size_t prefix_length = strlen(prefix), at;
    for (at = 0; at != length; ++at)
        if (text[at] == '\n') text[at] = '\0';
    for (at = 0; at < length; at += strlen(text + at) + 1)
        if (strncmp(text + at, prefix, prefix_length) == 0)
            return text + at + prefix_length;
    return 0;
}

/* The text after "Key": in line, past blanks, or 0. */
static const char *json_value(const char *line, const char *key)
{
    char needle[64];
    const char *at;
    if (line == 0) return 0;
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    at = strstr(line, needle);
    if (at == 0) return 0;
    at += strlen(needle);
    while (*at == ' ') ++at;
    return at;
}

/* A numeric value; 0 (and *out untouched) if the key is missing, not a
   number, or QNX's "not available" (>= 80000000). */
static int json_number(const char *line, const char *key, long long *out)
{
    const char *at = json_value(line, key);
    char *end;
    long long value;
    if (at == 0 || *at == '"') return 0;
    value = strtoll(at, &end, 10);
    if (end == at || value >= 80000000ll) return 0;
    *out = value;
    return 1;
}

/* A quoted string value, copied (no escapes); 0 if missing. */
static int json_string(const char *line, const char *key, char *out,
    size_t size)
{
    const char *at = json_value(line, key);
    size_t length;
    if (at == 0 || *at != '"') return 0;
    ++at;
    length = strcspn(at, "\"");
    if (at[length] != '"' || length >= size) return 0;
    memcpy(out, at, length);
    out[length] = '\0';
    return 1;
}

struct power_snapshot {
    unsigned generation;
    int valid;
    char *text;
    const char *battery, *charger, *input;
};

static __thread struct power_snapshot power_cache;

static const struct power_snapshot *power(void)
{
    struct power_snapshot *cache = &power_cache;
    size_t length;
    if (scope_depth != 0 && cache->valid &&
            cache->generation == scope_generation)
        return cache;
    free(cache->text);
    memset(cache, 0, sizeof(*cache));
    if (read_pps("/pps/system/BattMgr/status", &cache->text, &length) == 0) {
        cache->battery = pps_line(cache->text, length, "BatteryInfo:json:");
        cache->charger = pps_line(cache->text, length, "ChargerInfo:json:");
        cache->input = pps_line(cache->text, length,
            "InputSourceInfo:json:");
    }
    cache->generation = scope_generation;
    cache->valid = 1;
    return cache;
}

struct supply_attribute { const char *file, *event; };

/* Writes the value of attribute index into out.  1 if the source has it,
   else 0. */
typedef int (*supply_value_fn)(unsigned index, const struct power_snapshot *p,
    char *out, size_t size);

static int charger_present(const struct power_snapshot *p)
{
    char word[16];
    return json_string(p->input, "IsPresent", word, sizeof(word)) &&
        strcmp(word, "YES") == 0;
}

enum {
    BATTERY_TYPE, BATTERY_STATUS, BATTERY_PRESENT, BATTERY_CAPACITY,
    BATTERY_HEALTH, BATTERY_VOLTAGE, BATTERY_CURRENT, BATTERY_TEMP,
    BATTERY_CYCLES, BATTERY_DESIGN, BATTERY_TECHNOLOGY, BATTERY_COUNT
};

static const struct supply_attribute battery_attributes[] = {
    { "type", "TYPE" }, { "status", "STATUS" }, { "present", "PRESENT" },
    { "capacity", "CAPACITY" }, { "health", "HEALTH" },
    { "voltage_now", "VOLTAGE_NOW" }, { "current_now", "CURRENT_NOW" },
    { "temp", "TEMP" }, { "cycle_count", "CYCLE_COUNT" },
    { "charge_full_design", "CHARGE_FULL_DESIGN" },
    { "technology", "TECHNOLOGY" },
};

static int battery_value(unsigned index, const struct power_snapshot *p,
    char *out, size_t size)
{
    char word[32];
    long long number;

    if (p->battery == 0) return 0;
    switch (index) {
    case BATTERY_TYPE:
        snprintf(out, size, "Battery");
        return 1;
    case BATTERY_STATUS: {
        int plugged = charger_present(p);
        const char *status;
        if (json_string(p->charger, "ChargerStatus", word, sizeof(word)) &&
                strcmp(word, "CHARGING") == 0)
            status = "Charging";
        else if (plugged && json_number(p->battery, "StateOfCharge",
                &number) && number == 100)
            status = "Full";
        else
            status = plugged ? "Not charging" : "Discharging";
        snprintf(out, size, "%s", status);
        return 1;
    }
    case BATTERY_PRESENT:
        if (!json_string(p->battery, "BatteryPresent", word, sizeof(word)))
            return 0;
        snprintf(out, size, "%d", strcmp(word, "YES") == 0);
        return 1;
    case BATTERY_CAPACITY:
        if (!json_number(p->battery, "StateOfCharge", &number)) return 0;
        snprintf(out, size, "%lld", number);
        return 1;
    case BATTERY_HEALTH:
        if (!json_string(p->battery, "StateOfBattery", word, sizeof(word)))
            return 0;
        snprintf(out, size, "%s", strcmp(word, "OK") == 0 ? "Good" :
            "Unknown");
        return 1;
    case BATTERY_VOLTAGE:
        if (!json_number(p->battery, "BatteryVoltage", &number)) return 0;
        snprintf(out, size, "%lld", number * 1000);
        return 1;
    case BATTERY_CURRENT:
        if (!json_number(p->battery, "AverageCurrent", &number)) return 0;
        snprintf(out, size, "%lld", number * 1000);
        return 1;
    case BATTERY_TEMP:
        if (!json_number(p->battery, "Temperature", &number)) return 0;
        snprintf(out, size, "%lld", number / 10);
        return 1;
    case BATTERY_CYCLES:
        if (!json_number(p->battery, "CycleCount", &number)) return 0;
        snprintf(out, size, "%lld", number);
        return 1;
    case BATTERY_DESIGN:
        if (!json_number(p->battery, "DesignCapacity", &number)) return 0;
        snprintf(out, size, "%lld", number * 1000);
        return 1;
    case BATTERY_TECHNOLOGY:
        snprintf(out, size, "Unknown");
        return 1;
    }
    return 0;
}

enum { USB_TYPE, USB_ONLINE, USB_COUNT };

static const struct supply_attribute usb_attributes[] = {
    { "type", "TYPE" }, { "online", "ONLINE" },
};

static int usb_value(unsigned index, const struct power_snapshot *p,
    char *out, size_t size)
{
    char word[32];
    if (index == USB_TYPE) {
        if (!json_string(p->charger, "ChargerName", word, sizeof(word)))
            return 0;
        snprintf(out, size, "%s", strcmp(word, "USB DCP") == 0 ? "USB_DCP" :
            "USB");
        return 1;
    }
    if (!json_string(p->input, "IsPresent", word, sizeof(word))) return 0;
    snprintf(out, size, "%d", strcmp(word, "YES") == 0);
    return 1;
}

static int supply_has(supply_value_fn value, unsigned index)
{
    char text[64];
    return value(index, power(), text, sizeof(text));
}

static int supply_file(supply_value_fn value, unsigned index,
    struct procfs_buffer *b)
{
    char text[64];
    if (!value(index, power(), text, sizeof(text))) return -ENOENT;
    return procfs_printf(b, "%s\n", text);
}

/* NAME, then each file's attribute that the source has. */
static int supply_uevent(const char *name, supply_value_fn value,
    const struct supply_attribute *attributes, unsigned count,
    struct procfs_buffer *b)
{
    const struct power_snapshot *p = power();
    unsigned index;
    int result = procfs_printf(b, "POWER_SUPPLY_NAME=%s\n", name);
    for (index = 0; result == 0 && index != count; ++index) {
        char text[64];
        if (value(index, p, text, sizeof(text)))
            result = procfs_printf(b, "POWER_SUPPLY_%s=%s\n",
                attributes[index].event, text);
    }
    return result;
}

static int battery_uevent_present(void)
{
    return power()->battery != 0;
}

static int generate_battery_uevent(struct procfs_buffer *b)
{
    return supply_uevent("battery", battery_value, battery_attributes,
        BATTERY_COUNT, b);
}

static int usb_uevent_present(void)
{
    return supply_has(usb_value, USB_TYPE) || supply_has(usb_value, USB_ONLINE);
}

static int generate_usb_uevent(struct procfs_buffer *b)
{
    return supply_uevent("usb", usb_value, usb_attributes, USB_COUNT, b);
}

#define SUPPLY_FILE(supply, name, index) \
    static int supply##_##name##_present(void) \
    { return supply_has(supply##_value, index); } \
    static int generate_##supply##_##name(struct procfs_buffer *b) \
    { return supply_file(supply##_value, index, b); }

SUPPLY_FILE(battery, type, BATTERY_TYPE)
SUPPLY_FILE(battery, status, BATTERY_STATUS)
SUPPLY_FILE(battery, present, BATTERY_PRESENT)
SUPPLY_FILE(battery, capacity, BATTERY_CAPACITY)
SUPPLY_FILE(battery, health, BATTERY_HEALTH)
SUPPLY_FILE(battery, voltage_now, BATTERY_VOLTAGE)
SUPPLY_FILE(battery, current_now, BATTERY_CURRENT)
SUPPLY_FILE(battery, temp, BATTERY_TEMP)
SUPPLY_FILE(battery, cycle_count, BATTERY_CYCLES)
SUPPLY_FILE(battery, charge_full_design, BATTERY_DESIGN)
SUPPLY_FILE(battery, technology, BATTERY_TECHNOLOGY)
SUPPLY_FILE(usb, type, USB_TYPE)
SUPPLY_FILE(usb, online, USB_ONLINE)

/* ---- /sys: device model ---- */

struct model_snapshot {
    unsigned generation;
    int valid, available;
    char name[128];
};

static __thread struct model_snapshot model_cache;

static const struct model_snapshot *model(void)
{
    struct model_snapshot *cache = &model_cache;
    char *text;
    size_t length;
    if (scope_depth != 0 && cache->valid &&
            cache->generation == scope_generation)
        return cache;
    memset(cache, 0, sizeof(*cache));
    if (read_pps("/pps/services/deviceproperties", &text, &length) == 0) {
        const char *at = pps_line(text, length, "modelfullname::");
        if (at != 0 && at[0] != '\0' && strlen(at) < sizeof(cache->name)) {
            strcpy(cache->name, at);
            cache->available = 1;
        }
        free(text);
    }
    cache->generation = scope_generation;
    cache->valid = 1;
    return cache;
}

static int model_present(void)
{
    return model()->available;
}

/* Devicetree strings end in a NUL byte. */
static int generate_model(struct procfs_buffer *b)
{
    const struct model_snapshot *m = model();
    if (!m->available) return -ENOENT;
    return procfs_printf(b, "%s%c", m->name, '\0');
}

/* The process's own links (Phase 5 part 2).  procfs_pid/procfs_tid are
   the numbers the path matched (linux_procfs.h). */
static int generate_link_self(struct procfs_buffer *b)
{
    return procfs_printf(b, "%d", (int)procfs_pid());
}

static int generate_link_thread_self(struct procfs_buffer *b)
{
    return procfs_printf(b, "%d/task/%d", (int)procfs_pid(),
        (int)procfs_tid());
}

/* Linux's exe names the file actually loaded (a #! script's interpreter). */
static int generate_link_exe(struct procfs_buffer *b)
{
    if (procfs_is_other()) return procfs_other_exe(b);
    const char *image = guest_process_image();
    if (image[0] == '\0') return -ENOENT;
    return procfs_printf(b, "%s", image);
}

/* An open file or directory with no name left (QNX reports st_nlink 0
   once the last one is unlinked or removed). */
static int fd_deleted(const struct stat64 *status)
{
    return (S_ISREG(status->st_mode) || S_ISDIR(status->st_mode)) &&
        status->st_nlink == 0;
}

/* fd/N: where descriptor procfs_fd_number() points (Linux proc_fd_link).
   A file or directory shows its guest path, with " (deleted)" once it has
   no name left.  A renamed one keeps the path it was opened by: Linuxemu
   can't learn the new name.  A terminal shows /dev/pts/N; the rest the
   names Linux gives anon inodes, pipes and sockets. */
static int append_fd_path(struct procfs_buffer *b, int fd, int type)
{
    char host[PATH_MAX], guest[PATH_MAX];
    struct stat64 status;
    const char *root = guest_path_root();
    size_t root_length = strlen(root);
    int deleted = 0;

    if (guest_fd_path(fd, host, sizeof(host)) != 0) return -ENOENT;
    if (type == GUEST_FD_PATH) {
        if (fstat64(fd, &status) != 0) return -ENOENT;
        deleted = fd_deleted(&status);
    }
    /* A host device first, then the path under the root. */
    if (!deleted && type == GUEST_FD_PATH &&
            guest_path_from_host(host, guest, sizeof(guest)) == 0)
        return procfs_printf(b, "%s", guest);
    /* Unlinked, renamed away, or a procfs path: the recorded path minus
       the root. */
    if (strncmp(host, root, root_length) != 0 ||
            (host[root_length] != '\0' && host[root_length] != '/'))
        return -ENOENT;
    return procfs_printf(b, "%s%s", host[root_length] == '\0' ?
        "/" : host + root_length, deleted ? " (deleted)" : "");
}

static int generate_link_fd(struct procfs_buffer *b)
{
    int fd = procfs_fd_number();
    int type;

    if (procfs_is_other()) return -EACCES;
    struct stat64 status;
    const char *terminal;

    if (fcntl(fd, F_GETFD) == -1) return -ENOENT;
    type = guest_fd_type_of(fd);
    switch (type) {
    case GUEST_FD_PATH:
    case GUEST_FD_PROCFS:
        if (type == GUEST_FD_PATH && isatty(fd)) break;
        return append_fd_path(b, fd, type);
    case GUEST_FD_EVENTFD:
    case GUEST_FD_WAKE_EVENTFD:
        return procfs_printf(b, "anon_inode:[eventfd]");
    case GUEST_FD_EPOLL:
        return procfs_printf(b, "anon_inode:[eventpoll]");
    case GUEST_FD_TIMERFD:
        return procfs_printf(b, "anon_inode:[timerfd]");
    case GUEST_FD_SIGNALFD:
        return procfs_printf(b, "anon_inode:[signalfd]");
    case GUEST_FD_INOTIFY:
        return procfs_printf(b, "anon_inode:inotify");
    case GUEST_FD_NETLINK:
        if (fstat64(fd, &status) != 0) return -ENOENT;
        return procfs_printf(b, "socket:[%llu]",
            (unsigned long long)status.st_ino);
    case 0:
        break;
    default:
        return procfs_printf(b, "anon_inode:[unknown]");
    }
    if (fstat64(fd, &status) != 0) return -ENOENT;
    if (S_ISFIFO(status.st_mode))
        return procfs_printf(b, "pipe:[%llu]",
            (unsigned long long)status.st_ino);
    if (S_ISSOCK(status.st_mode))
        return procfs_printf(b, "socket:[%llu]",
            (unsigned long long)status.st_ino);
    terminal = isatty(fd) ? ttyname(fd) : 0;
    if (terminal != 0) {
        if (strncmp(terminal, "/dev/ttyp", 9) == 0)
            return procfs_printf(b, "/dev/pts/%s", terminal + 9);
        if (strncmp(terminal, "/dev/ptyp", 9) == 0)
            return procfs_printf(b, "/dev/ptmx");
        return procfs_printf(b, "%s", terminal);
    }
    if (type == GUEST_FD_PATH) return append_fd_path(b, fd, type);
    return procfs_printf(b, "anon_inode:[unknown]");
}

/* fd was opened as /dev/ptmx (its path record is a /dev/ptypN). */
static int pty_master(int fd)
{
    char host[PATH_MAX];
    return guest_fd_path(fd, host, sizeof(host)) == 0 &&
        strncmp(host, "/dev/ptyp", 9) == 0;
}

/* Whether generate_link_fd's text leads back to the object (linux_procfs.h).
   A closed fd follows, so the walk reports ENOENT as before. */
enum procfs_fd_link linux_procfs_fd_link_class(int fd)
{
    struct stat64 status;
    int type = guest_fd_type_of(fd);

    if (type == GUEST_FD_PROCFS) return PROCFS_FD_FOLLOW;
    if (type != 0 && type != GUEST_FD_PATH) return PROCFS_FD_NXIO;
    if (fstat64(fd, &status) != 0) return PROCFS_FD_FOLLOW;
    if (S_ISSOCK(status.st_mode)) return PROCFS_FD_NXIO;
    if (isatty(fd)) {
        /* A pty slave's /dev/pts/N leads to the device (guest_path.c
           maps it after the link).  Any other terminal name has no guest
           device to lead to, so open and stat act on the fd. */
        const char *terminal = ttyname(fd);
        return terminal != 0 && strncmp(terminal, "/dev/ttyp", 9) == 0 ?
            PROCFS_FD_FOLLOW : PROCFS_FD_REOPEN;
    }
    /* A pty master (not a tty on QNX) reads /dev/ptmx, which would open a
       new pair: open and stat act on the fd instead. */
    if (type == GUEST_FD_PATH && pty_master(fd)) return PROCFS_FD_REOPEN;
    if (type == GUEST_FD_PATH && !fd_deleted(&status)) return PROCFS_FD_FOLLOW;
    return PROCFS_FD_REOPEN;
}

static int generate_link_cwd(struct procfs_buffer *b)
{
    if (procfs_is_other()) return -EACCES;   /* as Linux, no ptrace access */
    return procfs_printf(b, "%s", guest_path_cwd());
}

/* ---- The process's own files (Phase 5 part 2) ----

   Sources (FINDINGS "Phase 5 part 2 probe"), all of the whole host
   process, Linuxemu's own code and helper threads included, since that is
   the real footprint: DCMD_PROC_INFO (start time, CPU time, private_mem),
   the DCMD_PROC_MAPINFO total (VmSize), vmstat's map_size (VmRSS, the
   resident pages) and DCMD_PROC_TIDSTATUS (a thread's state, start time
   and CPU time), through the host's /proc/<pid>/as and vmstat.  Threads
   are the guest's only (guest_thread): signalfd's collector and the timerfd
   manager are not guest threads.  A value with no source is 0. */

/* The host's own /proc/<pid>/<leaf>, opened read-only. */
static int open_own(const char *leaf)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/%s", (int)getpid(), leaf);
    return guest_fd_open_hidden(path, O_RDONLY);
}

/* Appends guest memory [start, end) to b, read through the host's
   /proc/<pid>/as a page at a time, so an unmapped or protected page ends
   the copy instead of faulting the core: b gets the bytes up to the first
   one that can't be read.  0, or -ENOMEM. */
static int append_guest(struct procfs_buffer *b, int as_fd, uintptr_t start,
    uintptr_t end)
{
    uintptr_t page = (uintptr_t)runtime_page_size();
    char *chunk;
    int result = 0;

    if (page == 0) page = 4096;
    chunk = malloc(page);
    if (chunk == 0) return -ENOMEM;
    while (start < end && result == 0) {
        size_t want = (size_t)(page - (start & (page - 1)));
        ssize_t count;
        if (want > end - start) want = (size_t)(end - start);
        do count = pread64(as_fd, chunk, want, (off64_t)start);
        while (count < 0 && errno == EINTR);
        if (count <= 0) break;
        result = procfs_append(b, chunk, (size_t)count);
        start += (uintptr_t)count;
        if ((size_t)count != want) break;
    }
    free(chunk);
    return result;
}

/* /proc/<pid>/cmdline as Linux 5.15's get_mm_cmdline: [arg_start, arg_end)
   of guest memory, or, when the NUL that ends it was overwritten
   (setproctitle), the string at arg_start to its NUL (included), read at
   most a page past arg_start. */
static int generate_cmdline(struct procfs_buffer *b)
{
    uintptr_t arg_start, arg_end, env_start, env_end, start_stack;
    struct procfs_buffer last = { 0, 0, 0 };
    size_t before = b->length;
    int result, fd;

    if (procfs_is_other()) return procfs_other_cmdline(b);
    guest_process_layout(&arg_start, &arg_end, &env_start, &env_end,
        &start_stack);
    if (arg_start >= arg_end) return 0;
    fd = open_own("as");
    if (fd < 0) return -(int)linux_errno_number(errno);
    result = append_guest(&last, fd, arg_end - 1, arg_end);
    if (result == 0 && last.length == 1 && last.data[0] != '\0') {
        uintptr_t page = (uintptr_t)runtime_page_size();
        result = append_guest(b, fd, arg_start, arg_start +
            (page != 0 ? page : 4096));
        if (result == 0) {
            const char *nul = memchr(b->data + before, '\0',
                b->length - before);
            if (nul != 0) b->length = (size_t)(nul - b->data) + 1;
        }
    } else if (result == 0)
        result = append_guest(b, fd, arg_start, arg_end);
    free(last.data);
    close(fd);
    return result;
}

/* [env_start, env_end): the strings the stack was built with (no
   LINUXEMU_ variables), as the guest has them now. */
static int generate_environ(struct procfs_buffer *b)
{
    uintptr_t arg_start, arg_end, env_start, env_end, start_stack;
    int result, fd;

    if (procfs_is_other()) return -EACCES;

    guest_process_layout(&arg_start, &arg_end, &env_start, &env_end,
        &start_stack);
    if (env_start >= env_end) return 0;
    fd = open_own("as");
    if (fd < 0) return -(int)linux_errno_number(errno);
    result = append_guest(b, fd, env_start, env_end);
    close(fd);
    return result;
}

/* The guest threads, and the one a row is about (procfs_tid()). */
struct thread_scan {
    int32_t want;
    unsigned count;
    int found;
    pthread_t host;
    char name[16];
};

static void scan_visit(int32_t tid, const char *name, pthread_t host,
    void *argument)
{
    struct thread_scan *scan = argument;
    ++scan->count;
    if (tid != scan->want) return;
    scan->found = 1;
    scan->host = host;
    memset(scan->name, 0, sizeof(scan->name));
    strncpy(scan->name, name, sizeof(scan->name) - 1);
}

static void scan_threads(struct thread_scan *scan)
{
    memset(scan, 0, sizeof(*scan));
    scan->want = procfs_tid();
    guest_thread_for_each(scan_visit, scan);
}

/* Everything the status, stat and statm of procfs_tid() need. */
struct self_sample {
    struct thread_scan thread;
    char state;                 /* R S T Z */
    int have_info, have_status, thread_gone;
    debug_process_t info;       /* DCMD_PROC_INFO */
    debug_thread_t status;      /* DCMD_PROC_TIDSTATUS of the thread */
    uint64_t vm_bytes;          /* MAPINFO total, 0 if unknown */
    uint64_t resident_pages;    /* vmstat map_size, 0 if unknown */
};

/* QNX thread state to Linux's letter: running or ready is R, stopped T,
   dead Z, and every blocked state S (never D). */
char procfs_state_letter(int state)
{
    switch (state) {
    case STATE_RUNNING:
    case STATE_READY: return 'R';
    case STATE_STOPPED: return 'T';
    case STATE_DEAD: return 'Z';
    default: return 'S';
    }
}

/* Fills *s; -ESRCH when procfs_tid() isn't a guest thread now. */
static int sample_self(struct self_sample *s, int memory)
{
    int fd;

    memset(s, 0, sizeof(*s));
    scan_threads(&s->thread);
    if (!s->thread.found) return -ESRCH;
    fd = open_own("as");
    if (fd >= 0) {
        s->have_info = devctl(fd, DCMD_PROC_INFO, &s->info, sizeof(s->info),
            0) == EOK;
        s->status.tid = s->thread.host;
        if (devctl(fd, DCMD_PROC_TIDSTATUS, &s->status, sizeof(s->status),
                0) == EOK) {
            s->have_status = s->status.tid == s->thread.host;
            s->thread_gone = !s->have_status;
        }
        if (memory) s->vm_bytes = procfs_process_vm_bytes(fd);
        close(fd);
    }
    if (memory) s->resident_pages = procfs_process_resident_pages(getpid());
    /* The caller is running; QNX would show it blocked on this very
       request to procfs.  A thread TIDSTATUS skips over has ended (Z);
       if QNX gives no answer at all it is shown sleeping. */
    if (s->thread.want == guest_thread_tid()) s->state = 'R';
    else if (s->have_status) s->state = procfs_state_letter(s->status.state);
    else s->state = s->thread_gone ? 'Z' : 'S';
    return 0;
}

/* Linux's pid field of the row: the pid for the main thread, else the
   tid. */
static int32_t shown_pid(void)
{
    return procfs_tid() == guest_thread_main_tid() ? procfs_pid() :
        procfs_tid();
}

uint64_t procfs_page_bytes(void)
{
    long page = runtime_page_size();
    return page > 0 ? (uint64_t)page : 4096u;
}

/* Linux's VmExe/statm text: the code range rounded out to pages. */
static uint64_t code_pages(void)
{
    uintptr_t start, end;
    uint64_t page = procfs_page_bytes();
    guest_process_code(&start, &end);
    if (end <= start) return 0;
    return ((uint64_t)end + page - 1) / page - (uint64_t)start / page;
}

/* "<name>\n" of procfs_tid()'s thread. */
static int generate_comm(struct procfs_buffer *b)
{
    struct thread_scan scan;
    if (procfs_is_other()) return procfs_other_comm(b);
    scan_threads(&scan);
    if (!scan.found) return -ESRCH;
    return procfs_printf(b, "%s\n", scan.name);
}

/* As Linux's comm_write: the first 15 bytes become the name as written (a
   newline included), and the whole count is consumed. */
static int32_t write_comm(const char *data, size_t length)
{
    char name[16];
    memset(name, 0, sizeof(name));
    memcpy(name, data, length < sizeof(name) - 1 ? length : sizeof(name) - 1);
    if (guest_thread_name_set_tid(procfs_tid(), name) != 0) return -ESRCH;
    return (int32_t)length;
}

static int generate_oom_score_adj(struct procfs_buffer *b)
{
    if (procfs_is_other()) return procfs_other_oom_score_adj(b);
    return procfs_printf(b, "%d\n", guest_process_oom_adj());
}

/* As Linux's oom_score_adj_write: at most 12 bytes are read, blanks around
   the number are dropped, and anything but a decimal in -1000..1000 is
   EINVAL.  Lowering it below 0 takes CAP_SYS_RESOURCE, which only root
   has here (EACCES). */
static int32_t write_oom_score_adj(const char *data, size_t length)
{
    char text[13], *start, *end;
    long value;
    size_t used = length < sizeof(text) - 1 ? length : sizeof(text) - 1;

    memset(text, 0, sizeof(text));
    memcpy(text, data, used);
    start = text;
    while (*start == ' ' || (*start >= '\t' && *start <= '\r')) ++start;
    end = start + strlen(start);
    while (end > start && (end[-1] == ' ' ||
            (end[-1] >= '\t' && end[-1] <= '\r')))
        *--end = '\0';
    if (*start == '\0') return -EINVAL;
    errno = 0;
    value = strtol(start, &end, 10);
    if (errno != 0 || *end != '\0' || value < -1000 || value > 1000)
        return -EINVAL;
    if (value < 0 && (guest_cred_host_mode() ? (uint32_t)geteuid() :
            guest_cred_self()->uid[1]) != 0) return -EACCES;
    guest_process_set_oom_adj((int)value);
    return (int32_t)used;
}

static const char *state_name(char state)
{
    switch (state) {
    case 'R': return "R (running)";
    case 'T': return "T (stopped)";
    case 'Z': return "Z (zombie)";
    default: return "S (sleeping)";
    }
}

static unsigned popcount64(uint64_t value)
{
    unsigned count = 0;
    for (; value != 0; value &= value - 1) ++count;
    return count;
}

static uint64_t words64(const uint32_t words[2])
{
    return (uint64_t)words[0] | ((uint64_t)words[1] << 32);
}

/* Cpus_allowed (Linux's %*pb: 32-bit chunks, most significant first,
   comma-separated, the first as wide as its CPUs need) and
   Cpus_allowed_list (ranges), of the 8-word mask words. */
static int cpus_allowed(struct procfs_buffer *b, const uint32_t words[8])
{
    unsigned cpus = _syspage_ptr->num_cpu, chunks, i, cpu, first;
    int result = 0, any = 0;

    if (cpus > 8 * 32) cpus = 8 * 32;
    chunks = cpus == 0 ? 1 : (cpus + 31) / 32;
    result = procfs_printf(b, "Cpus_allowed:\t");
    for (i = chunks; result == 0 && i != 0; --i) {
        unsigned bits = i == chunks && cpus % 32 != 0 ? cpus % 32 : 32;
        uint32_t word = bits == 32 ? words[i - 1] :
            words[i - 1] & ((1u << bits) - 1u);
        result = procfs_printf(b, "%s%0*x", i == chunks ? "" : ",",
            (int)(i == chunks ? (bits + 3) / 4 : 8), (unsigned)word);
    }
    if (result == 0) result = procfs_printf(b, "\nCpus_allowed_list:\t");
    for (cpu = 0; result == 0 && cpu < cpus; ++cpu) {
        if ((words[cpu / 32] & (1u << (cpu % 32))) == 0) continue;
        first = cpu;
        while (cpu + 1 < cpus &&
                (words[(cpu + 1) / 32] & (1u << ((cpu + 1) % 32))) != 0)
            ++cpu;
        result = cpu == first ?
            procfs_printf(b, "%s%u", any ? "," : "", first) :
            procfs_printf(b, "%s%u-%u", any ? "," : "", first, cpu);
        any = 1;
    }
    return result == 0 ? procfs_printf(b, "\n") : result;
}

/* Linux 5.15's status, in the pinned key order, for self and others.  No
   source, so 0: Ngid, TracerPid, FDSize, VmPeak, VmLck, VmPin, VmHWM,
   RssShmem, VmData, VmStk, VmLib, VmPTE, VmSwap, the SigQ limit, CapAmb,
   the Cap sets of another process (not in its slot), Seccomp (never enabled) and the
   context switches.  The Name is escaped as proc_task_name(..., true):
   newline and backslash only. */
int procfs_write_status(struct procfs_buffer *b,
    const struct procfs_status_values *v)
{
    uint64_t file_kb = v->rss_kb > v->anon_kb ? v->rss_kb - v->anon_kb : 0;
    const char *c;
    int result, i;

    result = procfs_printf(b, "Name:\t");
    for (c = v->name; result == 0 && *c != '\0'; ++c)
        result = *c == '\n' ? procfs_printf(b, "\\n") :
            *c == '\\' ? procfs_printf(b, "\\\\") : procfs_printf(b, "%c", *c);
    if (result == 0)
        result = procfs_printf(b,
            "\nState:\t%s\nTgid:\t%d\nNgid:\t0\nPid:\t%d\nPPid:\t%d\n"
            "TracerPid:\t0\nUid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\n"
            "FDSize:\t0\nGroups:\t",
            state_name(v->state), (int)v->tgid, (int)v->pid, (int)v->ppid,
            v->uid[0], v->uid[1], v->uid[2], v->uid[3],
            v->gid[0], v->gid[1], v->gid[2], v->gid[3]);
    for (i = 0; result == 0 && i < v->group_count; ++i)
        result = procfs_printf(b, "%s%u", i == 0 ? "" : " ",
            (unsigned)v->groups[i]);
    if (result == 0)
        result = procfs_printf(b, " \n"
            "VmPeak:\t%8u kB\nVmSize:\t%8llu kB\nVmLck:\t%8u kB\n"
            "VmPin:\t%8u kB\nVmHWM:\t%8u kB\nVmRSS:\t%8llu kB\n"
            "RssAnon:\t%8llu kB\nRssFile:\t%8llu kB\nRssShmem:\t%8u kB\n"
            "VmData:\t%8u kB\nVmStk:\t%8u kB\nVmExe:\t%8llu kB\n"
            "VmLib:\t%8u kB\nVmPTE:\t%8u kB\nVmSwap:\t%8u kB\n",
            0u, (unsigned long long)v->vm_kb, 0u, 0u, 0u,
            (unsigned long long)v->rss_kb, (unsigned long long)v->anon_kb,
            (unsigned long long)file_kb, 0u, 0u, 0u,
            (unsigned long long)v->exe_kb, 0u, 0u, 0u);
    if (result == 0)
        result = procfs_printf(b,
            "Threads:\t%u\nSigQ:\t%u/0\nSigPnd:\t%016llx\nShdPnd:\t%016llx\n"
            "SigBlk:\t%016llx\nSigIgn:\t%016llx\nSigCgt:\t%016llx\n"
            "CapInh:\t%016llx\nCapPrm:\t%016llx\nCapEff:\t%016llx\n"
            "CapBnd:\t%016llx\nCapAmb:\t%016llx\nNoNewPrivs:\t%d\n"
            "Seccomp:\t0\n",
            v->threads, v->sigq, (unsigned long long)v->pending,
            (unsigned long long)v->shared, (unsigned long long)v->blocked,
            (unsigned long long)v->ignored, (unsigned long long)v->caught,
            (unsigned long long)v->cap_inh, (unsigned long long)v->cap_prm,
            (unsigned long long)v->cap_eff, (unsigned long long)v->cap_bnd,
            0ull, v->no_new_privs);
    if (result == 0) result = cpus_allowed(b, v->cpus);
    if (result == 0)
        result = procfs_printf(b, "voluntary_ctxt_switches:\t0\n"
            "nonvoluntary_ctxt_switches:\t0\n");
    return result;
}

/* The caller's own status, from its own sources. */
static int generate_status(struct procfs_buffer *b)
{
    struct self_sample s;
    struct procfs_status_values v;
    uint64_t kb = procfs_page_bytes() / 1024u;
    uint32_t pending[2] = { 0, 0 }, blocked[2] = { 0, 0 };
    uint32_t shared[2], ignored[2], caught[2], cpus[8] = { 0 };
    /* host-mode values: outside host mode every id below is overwritten
       from the guest credentials before the status is written */
    uid_t euid = geteuid();
    gid_t egid = getegid();
    gid_t groups[NGROUPS_MAX];
    const struct guest_cred *cred = guest_cred_self();
    int result, count;

    if (procfs_is_other()) return procfs_other_status(b);
    result = sample_self(&s, 1);
    if (result != 0) return result;
    (void)guest_thread_signal_words(s.thread.want, pending, blocked);
    guest_process_pending_mask(shared, 1);
    guest_signal_ignored_mask(ignored);
    guest_signal_handled_mask(caught);
    (void)linux_resource_cpus_allowed(cpus, 8);
    if (guest_cred_host_mode()) {
        count = getgroups(NGROUPS_MAX, groups);
    } else {
        for (count = 0; count < cred->group_count && count < NGROUPS_MAX;
                ++count)
            groups[count] = (gid_t)cred->groups[count];
    }

    memset(&v, 0, sizeof(v));
    v.name = s.thread.name;
    v.state = s.state;
    v.tgid = procfs_pid();
    v.pid = shown_pid();
    v.ppid = guest_pid_parent();
    v.uid[0] = (unsigned)getuid();
    v.uid[1] = v.uid[3] = (unsigned)euid;
    v.uid[2] = (unsigned)(s.have_info ? s.info.suid : euid);
    v.gid[0] = (unsigned)getgid();
    v.gid[1] = v.gid[3] = (unsigned)egid;
    v.gid[2] = (unsigned)(s.have_info ? s.info.sgid : egid);
    v.groups = groups;
    v.group_count = count > 0 ? count : 0;
    v.vm_kb = s.vm_bytes / 1024u;
    v.rss_kb = s.resident_pages * kb;
    v.anon_kb = s.have_info ? s.info.private_mem / 1024u : 0;
    v.exe_kb = code_pages() * kb;
    v.threads = s.thread.count;
    v.sigq = popcount64(words64(pending)) + popcount64(words64(shared));
    v.pending = words64(pending);
    v.shared = words64(shared);
    v.blocked = words64(blocked);
    v.ignored = words64(ignored);
    v.caught = words64(caught);
    v.no_new_privs = guest_process_no_new_privs();
    v.cpus = cpus;
    if (!guest_cred_host_mode()) {
        v.uid[0] = cred->uid[0]; v.uid[1] = cred->uid[1];
        v.uid[2] = cred->uid[2]; v.uid[3] = cred->uid[3];
        v.gid[0] = cred->gid[0]; v.gid[1] = cred->gid[1];
        v.gid[2] = cred->gid[2]; v.gid[3] = cred->gid[3];
        v.cap_inh = (uint64_t)cred->inh[1] << 32 | cred->inh[0];
        v.cap_prm = (uint64_t)cred->prm[1] << 32 | cred->prm[0];
        v.cap_eff = (uint64_t)cred->eff[1] << 32 | cred->eff[0];
        v.cap_bnd = (uint64_t)cred->bnd[1] << 32 | cred->bnd[0];
    }
    return procfs_write_status(b, &v);
}

/* Hundredths of a second, as Linux's USER_HZ clock ticks. */
unsigned long long procfs_ticks(uint64_t nanoseconds)
{
    return (unsigned long long)(nanoseconds / 10000000u);
}

/* Ticks since boot of a QNX start time (realtime nanoseconds), 0 if it
   is before the boot time. */
unsigned long long procfs_boot_ticks(uint64_t start)
{
    uint64_t boot = (uint64_t)SYSPAGE_ENTRY(qtime)->boot_time * 1000000000u;
    return start > boot ? procfs_ticks(start - boot) : 0;
}

/* Linux 5.15's 52 stat fields.  whole: the process's CPU and start time;
   otherwise (task/<tid>) the thread's, its CPU time all as utime (QNX
   gives one figure).  No source, so 0: tty_nr, tpgid, flags, the fault
   counts, cutime, cstime, itrealvalue, rsslim, kstkesp, kstkeip, the
   obsolete signal fields, wchan, nswap, cnswap, exit_signal, processor,
   rt_priority, policy, the blkio and guest times, start_data, end_data,
   start_brk and exit_code. */
static int generate_stat_of(struct procfs_buffer *b, int whole)
{
    struct self_sample s;
    uintptr_t arg_start, arg_end, env_start, env_end, start_stack;
    uintptr_t start_code, end_code;
    unsigned long long utime = 0, stime = 0, start = 0;
    int nice = guest_process_nice();
    int result = sample_self(&s, 1);

    if (result != 0) return result;
    guest_process_layout(&arg_start, &arg_end, &env_start, &env_end,
        &start_stack);
    guest_process_code(&start_code, &end_code);
    if (whole && s.have_info) {
        utime = procfs_ticks(s.info.utime);
        stime = procfs_ticks(s.info.stime);
        start = procfs_boot_ticks(s.info.start_time);
    } else if (!whole && s.have_status) {
        utime = procfs_ticks(s.status.sutime);
        start = procfs_boot_ticks(s.status.start_time);
    }
    return procfs_printf(b,
        "%d (%s) %c %d %d %d 0 0 0 0 0 0 0 %llu %llu 0 0 %d %d %u 0 %llu "
        "%llu %llu 0 %lu %lu %lu 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 "
        "%lu %lu %lu %lu 0\n",
        (int)shown_pid(), s.thread.name, s.state, (int)guest_pid_parent(),
        (int)procfs_shown_pid(getpgid(0)), (int)procfs_shown_pid(getsid(0)),
        utime, stime, 20 + nice, nice,
        s.thread.count, start, (unsigned long long)s.vm_bytes,
        (unsigned long long)s.resident_pages, (unsigned long)start_code,
        (unsigned long)end_code, (unsigned long)start_stack,
        (unsigned long)arg_start, (unsigned long)arg_end,
        (unsigned long)env_start, (unsigned long)env_end);
}

static int generate_stat_process(struct procfs_buffer *b)
{
    if (procfs_is_other()) return procfs_other_stat(b, 1);
    return generate_stat_of(b, 1);
}

static int generate_stat_task(struct procfs_buffer *b)
{
    if (procfs_is_other()) return procfs_other_stat(b, 0);
    return generate_stat_of(b, 0);
}

/* size resident shared text lib data dt, in pages: shared is RssFile;
   lib and dt are always 0 on Linux; data has no source (0). */
static int generate_statm(struct procfs_buffer *b)
{
    struct self_sample s;
    uint64_t page = procfs_page_bytes(), anon_pages, shared;
    int result;

    if (procfs_is_other()) return procfs_other_statm(b);
    result = sample_self(&s, 1);
    if (result != 0) return result;
    anon_pages = s.have_info ? s.info.private_mem / page : 0;
    shared = s.resident_pages > anon_pages ? s.resident_pages - anon_pages :
        0;
    return procfs_printf(b, "%llu %llu %llu %llu 0 0 0\n",
        (unsigned long long)(s.vm_bytes / page),
        (unsigned long long)s.resident_pages, (unsigned long long)shared,
        (unsigned long long)code_pages());
}

/* /proc/<pid>/maps, as Linux 5.15's show_map_vma prints each line: the
   header "start-end perms offset major:minor inode " and, when there is a
   name, spaces until the line is MAPS_PAD_WIDTH wide (seq_pad) and then
   one more, so the name starts in column 50.  The width is the 32-bit
   kernel's seq_setwidth(25 + sizeof(void *) * 6 - 1) = 48, as for the
   armv7l kernel uname reports; a header already that wide still gets the
   one space.  A name's newlines are escaped as \012 (seq_file_path).
   major and minor split the dev as the guest's major()/minor() split the
   st_dev that fstat gives it. */
#define MAPS_PAD_WIDTH (25 + 4 * 6 - 1)
struct maps_context { struct procfs_buffer *b; int result; };

static void maps_line(const struct guest_mapping_view *view, void *data)
{
    struct maps_context *context = data;
    struct procfs_buffer *b = context->b;
    uint64_t dev = view->dev;
    unsigned major = (unsigned)(((dev >> 32) & 0xfffff000u) |
        ((dev >> 8) & 0x00000fffu));
    unsigned minor = (unsigned)(((dev >> 12) & 0xffffff00u) |
        (dev & 0x000000ffu));
    size_t line_start = b->length;
    const char *cursor;

    if (context->result != 0) return;
    context->result = procfs_printf(b,
        "%08lx-%08lx %c%c%c%c %08llx %02x:%02x %llu ",
        (unsigned long)view->start, (unsigned long)view->end,
        (view->perms & 4u) != 0 ? 'r' : '-',
        (view->perms & 2u) != 0 ? 'w' : '-',
        (view->perms & 1u) != 0 ? 'x' : '-',
        view->shared ? 's' : 'p',
        (unsigned long long)view->offset, major, minor,
        (unsigned long long)view->inode);
    if (context->result == 0 && view->name[0] != '\0') {
        size_t width = b->length - line_start;
        while (context->result == 0 && width < MAPS_PAD_WIDTH) {
            context->result = procfs_append(b, " ", 1);
            width++;
        }
        if (context->result == 0) context->result = procfs_append(b, " ", 1);
        for (cursor = view->name; context->result == 0 && *cursor != '\0';
                ++cursor)
            context->result = *cursor == '\n' ?
                procfs_append(b, "\\012", 4) : procfs_append(b, cursor, 1);
    }
    if (context->result == 0) context->result = procfs_append(b, "\n", 1);
}

/* The registry walk holds runtime_mapping_lock alone: procfs generation
   runs with no fd-table lock held. */
static int generate_maps(struct procfs_buffer *b)
{
    if (procfs_is_other()) return -EACCES;   /* as Linux, no ptrace access */
    struct maps_context context;
    context.b = b;
    context.result = 0;
    if (guest_memory_for_each_mapping(maps_line, &context) != 0)
        return -ENOMEM;
    return context.result;
}

/* ---- /proc/net (Phase 5 part 4) ---- */

/* /proc/net is a link to self/net, as on Linux.  The host's network has
   no per-process view, so /proc/<pid>/net/ reads the same for every pid. */
static int generate_link_net(struct procfs_buffer *b)
{
    return procfs_printf(b, "self/net");
}

/* One interface per line in index order from one snapshot.  The columns
   QNX has no value for (fifo, frame, compressed, carrier, tx drops) are
   0. */
static int generate_net_dev(struct procfs_buffer *b)
{
    struct netif *list;
    size_t count, i;
    int result = netif_snapshot(&list, &count);

    if (result != 0) return result;
    result = procfs_printf(b,
        "Inter-|   Receive                                                "
        "|  Transmit\n"
        " face |bytes    packets errs drop fifo frame compressed multicast"
        "|bytes    packets errs drop fifo colls carrier compressed\n");
    for (i = 0; result == 0 && i != count; ++i) {
        const struct netif *n = &list[i];
        result = procfs_printf(b,
            "%6s:%8llu %7llu %4llu %4llu %4llu %5llu %10llu %9llu "
            "%8llu %7llu %4llu %4llu %4llu %5llu %7llu %10llu\n",
            n->name, (unsigned long long)n->rx_bytes,
            (unsigned long long)n->rx_packets,
            (unsigned long long)n->rx_errs, (unsigned long long)n->rx_drop,
            0ull, 0ull, 0ull, (unsigned long long)n->rx_multicast,
            (unsigned long long)n->tx_bytes,
            (unsigned long long)n->tx_packets,
            (unsigned long long)n->tx_errs, 0ull, 0ull,
            (unsigned long long)n->collisions, 0ull, 0ull);
    }
    netif_snapshot_free(list, count);
    return result;
}

/* One line per IPv6 address: 32 hex digits, index, prefix length, scope
   (global 0x00, host 0x10, link 0x20), flags (permanent 0x80), name. */
static int generate_net_if_inet6(struct procfs_buffer *b)
{
    struct netif *list;
    size_t count, i, k;
    int result = netif_snapshot(&list, &count);

    if (result != 0) return result;
    for (i = 0; result == 0 && i != count; ++i) {
        for (k = 0; result == 0 && k != list[i].addr_count; ++k) {
            const struct netif_addr *a = &list[i].addrs[k];
            unsigned scope6 = a->scope == 254 ? 0x10u :
                a->scope == 253 ? 0x20u : 0u;
            char hex[33];
            int j;

            if (a->family != 10) continue;
            for (j = 0; j != 16; ++j)
                snprintf(hex + 2 * j, 3, "%02x", a->addr[j]);
            result = procfs_printf(b, "%s %02x %02x %02x %02x %8s\n", hex,
                (unsigned)list[i].index, a->prefix, scope6, 0x80u,
                list[i].name);
        }
    }
    netif_snapshot_free(list, count);
    return result;
}

const struct procfs_file procfs_files[] = {
    { "/proc/cpuinfo", generate_cpuinfo, 0, PROCFS_FILE, 0, 0 },
    { "/proc/loadavg", generate_loadavg, 0, PROCFS_FILE, 0, 0 },
    { "/proc/meminfo", generate_meminfo, 0, PROCFS_FILE, 0, 0 },
    { "/proc/mounts", generate_mounts, 0, PROCFS_FILE, 0, 0 },
    { "/proc/stat", generate_stat, 0, PROCFS_FILE, 0, 0 },
    { "/proc/sys/kernel/pid_max", generate_pid_max, 0, PROCFS_FILE, 0, 0 },
    { "/proc/sys/kernel/random/uuid", generate_uuid, 0, PROCFS_FILE, 0, 0 },
    { "/proc/sys/vm/overcommit_memory", generate_overcommit, 0,
        PROCFS_FILE, 0, 0 },
    { "/proc/uptime", generate_uptime, 0, PROCFS_FILE, 0, 0 },
    { "/proc/version", generate_version, 0, PROCFS_FILE, 0, 0 },
    { "/proc/net", generate_link_net, 0, PROCFS_SYMLINK, 0, 0 },
    { "/proc/self", generate_link_self, 0, PROCFS_SYMLINK, 0, 0 },
    { "/proc/thread-self", generate_link_thread_self, 0,
        PROCFS_SYMLINK, 0, 0 },
    { "/proc/%p/cmdline", generate_cmdline, 0, PROCFS_FILE, 0, 0 },
    { "/proc/%p/comm", generate_comm, 0, PROCFS_FILE, 0644, write_comm },
    { "/proc/%p/cwd", generate_link_cwd, 0, PROCFS_SYMLINK, 0, 0 },
    { "/proc/%p/environ", generate_environ, 0, PROCFS_FILE, 0400, 0 },
    { "/proc/%p/exe", generate_link_exe, 0, PROCFS_SYMLINK, 0, 0 },
    { "/proc/%p/fd/%d", generate_link_fd, 0, PROCFS_SYMLINK, 0, 0 },
    { "/proc/%p/maps", generate_maps, 0, PROCFS_FILE, 0, 0 },
    { "/proc/%p/net/dev", generate_net_dev, 0, PROCFS_FILE, 0, 0 },
    { "/proc/%p/net/if_inet6", generate_net_if_inet6, 0, PROCFS_FILE, 0, 0 },
    { "/proc/%p/oom_score_adj", generate_oom_score_adj, 0, PROCFS_FILE, 0644,
        write_oom_score_adj },
    { "/proc/%p/stat", generate_stat_process, 0, PROCFS_FILE, 0, 0 },
    { "/proc/%p/statm", generate_statm, 0, PROCFS_FILE, 0, 0 },
    { "/proc/%p/status", generate_status, 0, PROCFS_FILE, 0, 0 },
    { "/proc/%p/task/%t/cmdline", generate_cmdline, 0, PROCFS_FILE, 0, 0 },
    { "/proc/%p/task/%t/comm", generate_comm, 0, PROCFS_FILE, 0644,
        write_comm },
    { "/proc/%p/task/%t/cwd", generate_link_cwd, 0, PROCFS_SYMLINK, 0, 0 },
    { "/proc/%p/task/%t/environ", generate_environ, 0, PROCFS_FILE, 0400,
        0 },
    { "/proc/%p/task/%t/exe", generate_link_exe, 0, PROCFS_SYMLINK, 0, 0 },
    { "/proc/%p/task/%t/fd/%d", generate_link_fd, 0, PROCFS_SYMLINK, 0, 0 },
    { "/proc/%p/task/%t/maps", generate_maps, 0, PROCFS_FILE, 0, 0 },
    { "/proc/%p/task/%t/oom_score_adj", generate_oom_score_adj, 0,
        PROCFS_FILE, 0644, write_oom_score_adj },
    { "/proc/%p/task/%t/stat", generate_stat_task, 0, PROCFS_FILE, 0, 0 },
    { "/proc/%p/task/%t/statm", generate_statm, 0, PROCFS_FILE, 0, 0 },
    { "/proc/%p/task/%t/status", generate_status, 0, PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/capacity", generate_battery_capacity,
        battery_capacity_present, PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/charge_full_design",
        generate_battery_charge_full_design,
        battery_charge_full_design_present, PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/current_now",
        generate_battery_current_now, battery_current_now_present,
        PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/cycle_count",
        generate_battery_cycle_count, battery_cycle_count_present,
        PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/health", generate_battery_health,
        battery_health_present, PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/present", generate_battery_present,
        battery_present_present, PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/status", generate_battery_status,
        battery_status_present, PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/technology",
        generate_battery_technology, battery_technology_present,
        PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/temp", generate_battery_temp,
        battery_temp_present, PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/type", generate_battery_type,
        battery_type_present, PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/uevent", generate_battery_uevent,
        battery_uevent_present, PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/battery/voltage_now",
        generate_battery_voltage_now, battery_voltage_now_present,
        PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/usb/online", generate_usb_online,
        usb_online_present, PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/usb/type", generate_usb_type,
        usb_type_present, PROCFS_FILE, 0, 0 },
    { "/sys/class/power_supply/usb/uevent", generate_usb_uevent,
        usb_uevent_present, PROCFS_FILE, 0, 0 },
    { "/sys/devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq",
        generate_cpu_max_freq, cpu_speed_present, PROCFS_FILE, 0, 0 },
    /* One cpufreq policy per CPU (Krait clocks each core on its own);
       fastfetch reads the CPU line's frequency from here. */
    { "/sys/devices/system/cpu/cpufreq/policy%u/cpuinfo_max_freq",
        generate_cpu_max_freq, cpu_speed_present, PROCFS_FILE, 0, 0 },
    { "/sys/devices/system/cpu/online", generate_cpu_range,
        cpu_range_present, PROCFS_FILE, 0, 0 },
    { "/sys/devices/system/cpu/possible", generate_cpu_range,
        cpu_range_present, PROCFS_FILE, 0, 0 },
    { "/sys/devices/system/cpu/present", generate_cpu_range,
        cpu_range_present, PROCFS_FILE, 0, 0 },
    { "/sys/firmware/devicetree/base/model", generate_model, model_present,
        PROCFS_FILE, 0, 0 },
};

const size_t procfs_file_count = sizeof(procfs_files) / sizeof(procfs_files[0]);
