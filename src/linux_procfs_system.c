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
   current values. */
static __thread unsigned scope_depth, scope_generation;

void procfs_scope_enter(void)
{
    if (scope_depth++ == 0) ++scope_generation;
}

void procfs_scope_leave(void)
{
    if (scope_depth != 0) --scope_depth;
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
        fd = open(path, O_RDONLY | O_CLOEXEC);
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
    const char *image = guest_process_image();
    if (image[0] == '\0') return -ENOENT;
    return procfs_printf(b, "%s", image);
}

static int generate_link_cwd(struct procfs_buffer *b)
{
    return procfs_printf(b, "%s", guest_path_cwd());
}

const struct procfs_file procfs_files[] = {
    { "/proc/cpuinfo", generate_cpuinfo, 0, PROCFS_FILE },
    { "/proc/loadavg", generate_loadavg, 0, PROCFS_FILE },
    { "/proc/meminfo", generate_meminfo, 0, PROCFS_FILE },
    { "/proc/mounts", generate_mounts, 0, PROCFS_FILE },
    { "/proc/stat", generate_stat, 0, PROCFS_FILE },
    { "/proc/sys/kernel/pid_max", generate_pid_max, 0, PROCFS_FILE },
    { "/proc/sys/kernel/random/uuid", generate_uuid, 0, PROCFS_FILE },
    { "/proc/sys/vm/overcommit_memory", generate_overcommit, 0,
        PROCFS_FILE },
    { "/proc/uptime", generate_uptime, 0, PROCFS_FILE },
    { "/proc/version", generate_version, 0, PROCFS_FILE },
    { "/proc/self", generate_link_self, 0, PROCFS_SYMLINK },
    { "/proc/thread-self", generate_link_thread_self, 0, PROCFS_SYMLINK },
    { "/proc/%p/cwd", generate_link_cwd, 0, PROCFS_SYMLINK },
    { "/proc/%p/exe", generate_link_exe, 0, PROCFS_SYMLINK },
    { "/proc/%p/task/%t/cwd", generate_link_cwd, 0, PROCFS_SYMLINK },
    { "/proc/%p/task/%t/exe", generate_link_exe, 0, PROCFS_SYMLINK },
    { "/sys/class/power_supply/battery/capacity", generate_battery_capacity,
        battery_capacity_present, PROCFS_FILE },
    { "/sys/class/power_supply/battery/charge_full_design",
        generate_battery_charge_full_design,
        battery_charge_full_design_present, PROCFS_FILE },
    { "/sys/class/power_supply/battery/current_now",
        generate_battery_current_now, battery_current_now_present, PROCFS_FILE },
    { "/sys/class/power_supply/battery/cycle_count",
        generate_battery_cycle_count, battery_cycle_count_present, PROCFS_FILE },
    { "/sys/class/power_supply/battery/health", generate_battery_health,
        battery_health_present, PROCFS_FILE },
    { "/sys/class/power_supply/battery/present", generate_battery_present,
        battery_present_present, PROCFS_FILE },
    { "/sys/class/power_supply/battery/status", generate_battery_status,
        battery_status_present, PROCFS_FILE },
    { "/sys/class/power_supply/battery/technology",
        generate_battery_technology, battery_technology_present, PROCFS_FILE },
    { "/sys/class/power_supply/battery/temp", generate_battery_temp,
        battery_temp_present, PROCFS_FILE },
    { "/sys/class/power_supply/battery/type", generate_battery_type,
        battery_type_present, PROCFS_FILE },
    { "/sys/class/power_supply/battery/uevent", generate_battery_uevent,
        battery_uevent_present, PROCFS_FILE },
    { "/sys/class/power_supply/battery/voltage_now",
        generate_battery_voltage_now, battery_voltage_now_present, PROCFS_FILE },
    { "/sys/class/power_supply/usb/online", generate_usb_online,
        usb_online_present, PROCFS_FILE },
    { "/sys/class/power_supply/usb/type", generate_usb_type,
        usb_type_present, PROCFS_FILE },
    { "/sys/class/power_supply/usb/uevent", generate_usb_uevent,
        usb_uevent_present, PROCFS_FILE },
    { "/sys/devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq",
        generate_cpu_max_freq, cpu_speed_present, PROCFS_FILE },
    /* One cpufreq policy per CPU (Krait clocks each core on its own);
       fastfetch reads the CPU line's frequency from here. */
    { "/sys/devices/system/cpu/cpufreq/policy%u/cpuinfo_max_freq",
        generate_cpu_max_freq, cpu_speed_present, PROCFS_FILE },
    { "/sys/devices/system/cpu/online", generate_cpu_range,
        cpu_range_present, PROCFS_FILE },
    { "/sys/devices/system/cpu/possible", generate_cpu_range,
        cpu_range_present, PROCFS_FILE },
    { "/sys/devices/system/cpu/present", generate_cpu_range,
        cpu_range_present, PROCFS_FILE },
    { "/sys/firmware/devicetree/base/model", generate_model, model_present,
        PROCFS_FILE },
};

const size_t procfs_file_count = sizeof(procfs_files) / sizeof(procfs_files[0]);
