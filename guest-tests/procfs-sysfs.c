/*
 * The /sys files of the synthetic sysfs (Phase 5 part 1, task 5): CPU
 * count and max frequency, battery and USB charger, device model (guest
 * fixture, musl).  Checks test formats and ranges only, never the values
 * of one device.  A source a device genuinely lacks (no battery entry, no
 * model file) skips the check, with a line on stderr.
 *
 * Checks (the exit code is the check number; alarm(20) ends a hang):
 *   10 cpu/possible, present, online are equal, "0-<N-1>\n" or "0\n", and
 *      N matches the processor count of /proc/cpuinfo
 *   11 cpu0/cpufreq/cpuinfo_max_freq is an integer > 0, and cpu<N> has none
 *   19 cpufreq lists policy0..policy<N-1> (fastfetch's frequency source),
 *      each policy<K>/cpuinfo_max_freq equals cpu<K>'s, policy<N> is ENOENT
 *   12 power_supply lists battery, and battery/type is "Battery\n"
 *   13 capacity 0..100; status is one of Charging, Full, Not charging,
 *      Discharging; uevent has POWER_SUPPLY_NAME=battery and
 *      POWER_SUPPLY_CAPACITY=<same value>; a file is listed iff it opens
 *   14 voltage_now in 3000000..4500000; temp in -200..700
 *   15 usb/online is "0\n" or "1\n"
 *   16 devicetree model is nonempty and ends with exactly one NUL byte
 *   17 stat of a /sys file gives st_size 4096 and st_dev 0x16
 *   18 whatever the battery data: /sys lists class, /sys/class lists
 *      power_supply, and stat succeeds on /sys/class and
 *      /sys/class/power_supply (so walking from / agrees with direct access)
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void fail(int check)
{
    fprintf(stderr, "procfs-sysfs: check %d failed (errno %d)\n", check,
        errno);
    exit(check);
}

static void fail_plain(int check)
{
    errno = 0;
    fail(check);
}

static void skip(int check, const char *why)
{
    fprintf(stderr, "procfs-sysfs: check %d skipped: %s\n", check, why);
}

/* Whole file into buffer (NUL-terminated); returns the length, -1 with
   errno on failure. */
static int slurp(const char *path, char *buffer, size_t size)
{
    int fd = open(path, O_RDONLY);
    size_t used = 0;
    if (fd < 0) return -1;
    for (;;) {
        ssize_t count;
        if (used + 1 >= size) { close(fd); errno = EFBIG; return -1; }
        count = read(fd, buffer + used, size - used - 1);
        if (count < 0) { close(fd); return -1; }
        if (count == 0) break;
        used += (size_t)count;
    }
    close(fd);
    buffer[used] = '\0';
    return (int)used;
}

static int listed(const char *directory, const char *name)
{
    DIR *dir = opendir(directory);
    struct dirent *entry;
    int found = 0;
    if (dir == 0) return -1;
    while ((entry = readdir(dir)) != 0)
        if (strcmp(entry->d_name, name) == 0) found = 1;
    closedir(dir);
    return found;
}

/* Reads a file that may be absent: 1 read, 0 absent (ENOENT, and then not
   listed in its directory either), else fails the check. */
static int optional(int check, const char *directory, const char *name,
    char *buffer, size_t size)
{
    char path[256];
    int length, is_listed;
    snprintf(path, sizeof(path), "%s/%s", directory, name);
    length = slurp(path, buffer, size);
    is_listed = listed(directory, name);
    if (length >= 0) {
        if (is_listed != 1) fail_plain(check);
        return 1;
    }
    if (errno != ENOENT || is_listed != 0) fail(check);
    return 0;
}

static int cpu_count;

static void check_cpu(void)
{
    char possible[64], present[64], online[64], text[16384], freq[64];
    char expect[64], path[128];
    int k, blocks = 0;
    const char *line;
    char *end;
    long value;

    if (slurp("/sys/devices/system/cpu/possible", possible,
            sizeof(possible)) < 0 ||
            slurp("/sys/devices/system/cpu/present", present,
            sizeof(present)) < 0 ||
            slurp("/sys/devices/system/cpu/online", online,
            sizeof(online)) < 0)
        fail(10);
    if (strcmp(possible, present) != 0 || strcmp(possible, online) != 0)
        fail_plain(10);
    if (slurp("/proc/cpuinfo", text, sizeof(text)) < 0) fail(10);
    for (line = text; line && *line; line = (line = strchr(line, '\n')) ?
            line + 1 : 0)
        if (strncmp(line, "processor\t: ", 12) == 0) ++blocks;
    if (blocks < 1) fail_plain(10);
    cpu_count = blocks;
    if (blocks == 1) snprintf(expect, sizeof(expect), "0\n");
    else snprintf(expect, sizeof(expect), "0-%d\n", blocks - 1);
    if (strcmp(possible, expect) != 0) fail_plain(10);

    if (slurp("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", freq,
            sizeof(freq)) < 0)
        fail(11);
    value = strtol(freq, &end, 10);
    if (end == freq || strcmp(end, "\n") != 0 || value <= 0) fail_plain(11);
    for (k = 0; k != blocks; ++k) {
        snprintf(path, sizeof(path),
            "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", k);
        if (slurp(path, freq, sizeof(freq)) < 0) fail(11);
    }
    snprintf(path, sizeof(path),
        "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", blocks);
    if (slurp(path, freq, sizeof(freq)) >= 0 || errno != ENOENT) fail(11);

    for (k = 0; k != blocks; ++k) {
        char policy[64], name[32];
        snprintf(name, sizeof(name), "policy%d", k);
        if (listed("/sys/devices/system/cpu/cpufreq", name) != 1) fail(19);
        snprintf(path, sizeof(path),
            "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", k);
        if (slurp(path, freq, sizeof(freq)) < 0) fail(19);
        snprintf(path, sizeof(path),
            "/sys/devices/system/cpu/cpufreq/policy%d/cpuinfo_max_freq", k);
        if (slurp(path, policy, sizeof(policy)) < 0) fail(19);
        if (strcmp(policy, freq) != 0) fail_plain(19);
    }
    snprintf(path, sizeof(path),
        "/sys/devices/system/cpu/cpufreq/policy%d/cpuinfo_max_freq", blocks);
    if (slurp(path, freq, sizeof(freq)) >= 0 || errno != ENOENT) fail(19);
}

#define BATTERY "/sys/class/power_supply/battery"

static void check_battery(void)
{
    char text[512], uevent[2048], needle[64];
    int found = listed("/sys/class/power_supply", "battery");
    long capacity = -1, value;
    char *end;
    static const char *const words[] = {
        "Charging\n", "Full\n", "Not charging\n", "Discharging\n" };
    size_t i;

    if (found < 0) fail(12);
    if (found == 0) {
        skip(12, "no battery in /sys/class/power_supply");
        skip(13, "no battery");
        skip(14, "no battery");
        return;
    }
    if (slurp(BATTERY "/type", text, sizeof(text)) < 0) fail(12);
    if (strcmp(text, "Battery\n") != 0) fail_plain(12);

    if (optional(13, BATTERY, "capacity", text, sizeof(text))) {
        capacity = strtol(text, &end, 10);
        if (end == text || strcmp(end, "\n") != 0 || capacity < 0 ||
                capacity > 100)
            fail_plain(13);
    } else skip(13, "no capacity file");
    if (optional(13, BATTERY, "status", text, sizeof(text))) {
        for (i = 0; i != 4; ++i)
            if (strcmp(text, words[i]) == 0) break;
        if (i == 4) fail_plain(13);
    } else skip(13, "no status file");
    if (slurp(BATTERY "/uevent", uevent, sizeof(uevent)) < 0) fail(13);
    if (strstr(uevent, "POWER_SUPPLY_NAME=battery\n") == 0) fail_plain(13);
    if (capacity >= 0) {
        snprintf(needle, sizeof(needle), "POWER_SUPPLY_CAPACITY=%ld\n",
            capacity);
        if (strstr(uevent, needle) == 0) fail_plain(13);
    }

    if (optional(14, BATTERY, "voltage_now", text, sizeof(text))) {
        value = strtol(text, &end, 10);
        if (end == text || strcmp(end, "\n") != 0 || value < 3000000 ||
                value > 4500000)
            fail_plain(14);
    } else skip(14, "no voltage_now file");
    if (optional(14, BATTERY, "temp", text, sizeof(text))) {
        value = strtol(text, &end, 10);
        if (end == text || strcmp(end, "\n") != 0 || value < -200 ||
                value > 700)
            fail_plain(14);
    } else skip(14, "no temp file");
}

static void check_usb(void)
{
    char text[64];
    int found = listed("/sys/class/power_supply", "usb");
    if (found < 0) fail(15);
    if (found == 0) {
        skip(15, "no usb in /sys/class/power_supply");
        return;
    }
    if (!optional(15, "/sys/class/power_supply/usb", "online", text,
            sizeof(text))) {
        skip(15, "no usb/online file");
        return;
    }
    if (strcmp(text, "0\n") != 0 && strcmp(text, "1\n") != 0) fail_plain(15);
}

static void check_model(void)
{
    char text[256];
    int length;
    if (!optional(16, "/sys/firmware/devicetree/base", "model", text,
            sizeof(text))) {
        skip(16, "no devicetree model");
        return;
    }
    length = slurp("/sys/firmware/devicetree/base/model", text, sizeof(text));
    if (length < 2) fail_plain(16);
    if (text[length - 1] != '\0' || text[length - 2] == '\0' ||
            strlen(text) != (size_t)length - 1)
        fail_plain(16);
}

static void check_stat(void)
{
    struct stat status;
    if (stat("/sys/devices/system/cpu/possible", &status) != 0) fail(17);
    if (status.st_size != 4096 || status.st_dev != 0x16) fail_plain(17);
}

static void check_walk(void)
{
    struct stat status;
    if (listed("/sys", "class") != 1) fail_plain(18);
    if (listed("/sys/class", "power_supply") != 1) fail_plain(18);
    if (stat("/sys/class", &status) != 0 || !S_ISDIR(status.st_mode))
        fail(18);
    if (stat("/sys/class/power_supply", &status) != 0 ||
            !S_ISDIR(status.st_mode))
        fail(18);
}

int main(void)
{
    alarm(20);
    check_cpu();
    check_battery();
    check_usb();
    check_model();
    check_stat();
    check_walk();
    return 0;
}
