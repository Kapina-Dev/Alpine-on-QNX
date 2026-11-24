/*
 * /proc/self/maps (Phase 5 part 2, Task 4): each line as Linux prints it
 * for the same mmap/mprotect/munmap/brk calls (guest fixture, musl).
 *
 * Checks (the exit code is the check number, also printed on stderr with
 * errno; alarm(20) ends a hang):
 *   10 maps reads and every line parses; each line is exactly the kernel
 *      format of its own fields (padded to width 48, then a space, so a
 *      name starts in column 50); lines are sorted and don't overlap; each lies in 0x10000..0x70000000; no line
 *      names a linuxemu-core path
 *   11 an anonymous read-write page (between PROT_NONE guards) is the line
 *      "<start>-<end> rw-p 00000000 00:00 0 "
 *   12 a 3-page MAP_PRIVATE PROT_READ map of a temp file at offset 4096 is
 *      one line r--p 00001000, dev major:minor and inode from fstat, and
 *      the file's path
 *   13 mprotect of its middle page to read-write: three lines with offsets
 *      1000, 2000, 3000, perms r--p rw-p r--p, the same dev, inode and path
 *   14 munmap of its first page leaves the last two lines
 *   15 a MAP_SHARED read-write map of the file is rw-s at offset 0
 *   16 after unlink, the file's lines end in "<path> (deleted)"
 *   17 after brk grows by 64 KiB, an rw-p [heap] line spans the old
 *      break (rounded up to the page) to the new one; every [heap] line is
 *      anonymous
 *   18 one [stack] line holds the address of a local variable
 *   19 an r-xp line names this fixture (readlink /proc/self/exe)
 *   20 two anonymous read-write pages made by separate mmap calls, side by
 *      side, are one line
 *   21 while a thread maps and unmaps anonymous memory 2000 times, 200
 *      reads of maps each parse, are sorted and don't overlap
 *   22 1500 adjacent pages alternating PROT_READ and PROT_READ|PROT_WRITE
 *      are 1500 lines, none missing
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define PAGE 4096ul
#define GUEST_MIN 0x00010000ul
#define GUEST_MAX 0x70000000ul

static void fail(int check)
{
    fprintf(stderr, "procfs-maps: check %d failed (errno %d)\n", check,
        errno);
    exit(check);
}

struct line {
    unsigned long start, end;
    char perms[5];
    unsigned long long offset;
    unsigned major, minor;
    unsigned long long inode;
    const char *name;   /* into the buffer, "" for none */
    const char *text;   /* the whole line, NUL-terminated */
};

struct maps {
    char *buffer;
    struct line *lines;
    size_t count;
};

static void free_maps(struct maps *maps)
{
    free(maps->buffer);
    free(maps->lines);
    memset(maps, 0, sizeof(*maps));
}

/* Reads and splits /proc/self/maps; -1 when it can't be read or a line
   doesn't parse. */
static int read_maps(struct maps *maps)
{
    size_t length = 0, capacity = 65536, lines = 0;
    char *cursor;
    int fd = open("/proc/self/maps", O_RDONLY);

    memset(maps, 0, sizeof(*maps));
    if (fd < 0) return -1;
    maps->buffer = malloc(capacity + 1);
    if (maps->buffer == 0) { close(fd); return -1; }
    for (;;) {
        ssize_t count;
        if (length == capacity) {
            char *grown = realloc(maps->buffer, 2 * capacity + 1);
            if (grown == 0) { close(fd); return -1; }
            maps->buffer = grown;
            capacity *= 2;
        }
        count = read(fd, maps->buffer + length, capacity - length);
        if (count < 0) { close(fd); return -1; }
        if (count == 0) break;
        length += (size_t)count;
    }
    close(fd);
    maps->buffer[length] = '\0';
    if (length == 0 || maps->buffer[length - 1] != '\n') {
        errno = EINVAL;
        return -1;
    }
    for (cursor = maps->buffer; *cursor != '\0'; ++cursor)
        if (*cursor == '\n') lines++;
    maps->lines = calloc(lines, sizeof(*maps->lines));
    if (maps->lines == 0) return -1;
    cursor = maps->buffer;
    while (*cursor != '\0') {
        struct line *line = &maps->lines[maps->count];
        char *newline = strchr(cursor, '\n');
        int used = -1;
        *newline = '\0';
        line->text = cursor;
        if (sscanf(cursor, "%lx-%lx %4s %llx %x:%x %llu%n", &line->start,
                &line->end, line->perms, &line->offset, &line->major,
                &line->minor, &line->inode, &used) != 7 || used < 0) {
            errno = EINVAL;
            return -1;
        }
        line->name = cursor + used;
        while (*line->name == ' ') line->name++;
        maps->count++;
        cursor = newline + 1;
    }
    return 0;
}

/* The kernel's line for these fields: header, then the name padded to
   width 48 (a 32-bit kernel's seq_setwidth), then one space, so the name
   starts in column 50 (only that space when the header is already wider). */
static void format_line(char *out, size_t size, unsigned long start,
    unsigned long end, const char *perms, unsigned long long offset,
    unsigned major, unsigned minor, unsigned long long inode,
    const char *name)
{
    int length = snprintf(out, size, "%08lx-%08lx %s %08llx %02x:%02x %llu ",
        start, end, perms, offset, major, minor, inode);
    if (name[0] != '\0') {
        while (length < 48) out[length++] = ' ';
        snprintf(out + length, size - (size_t)length, " %s", name);
    }
}

static int sane(const struct maps *maps)
{
    size_t i;
    char expected[8192];
    for (i = 0; i < maps->count; ++i) {
        const struct line *line = &maps->lines[i];
        if (line->start >= line->end || line->start < GUEST_MIN ||
            line->end > GUEST_MAX || (line->start & (PAGE - 1)) != 0 ||
            (line->end & (PAGE - 1)) != 0) return 0;
        if (i != 0 && maps->lines[i - 1].end > line->start) return 0;
        if (strstr(line->name, "linuxemu-core") != 0) return 0;
        format_line(expected, sizeof(expected), line->start, line->end,
            line->perms, line->offset, line->major, line->minor, line->inode,
            line->name);
        if (strcmp(expected, line->text) != 0) {
            fprintf(stderr, "procfs-maps: line \"%s\"\n  expected \"%s\"\n",
                line->text, expected);
            return 0;
        }
    }
    return 1;
}

static const struct line *line_at(const struct maps *maps,
    unsigned long address)
{
    size_t i;
    for (i = 0; i < maps->count; ++i)
        if (maps->lines[i].start <= address && address < maps->lines[i].end)
            return &maps->lines[i];
    return 0;
}

/* The line starting at start must be exactly the given fields. */
static int exact(const struct maps *maps, unsigned long start,
    unsigned long end, const char *perms, unsigned long long offset,
    unsigned major, unsigned minor, unsigned long long inode,
    const char *name)
{
    char expected[8192];
    const struct line *line = line_at(maps, start);
    format_line(expected, sizeof(expected), start, end, perms, offset,
        major, minor, inode, name);
    if (line != 0 && strcmp(line->text, expected) == 0) return 1;
    fprintf(stderr, "procfs-maps: got \"%s\"\n  expected \"%s\"\n",
        line != 0 ? line->text : "(none)", expected);
    return 0;
}

static volatile int churn_done;

static void *churn(void *unused)
{
    int i;
    (void)unused;
    for (i = 0; i < 2000; ++i) {
        size_t length = PAGE * (1 + (size_t)(i % 3));
        char *p = mmap(0, length, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) break;
        p[0] = 1;
        munmap(p, length);
    }
    churn_done = 1;
    return 0;
}

int main(void)
{
    struct maps maps;
    struct stat status;
    char path[64], deleted[96], exe[512];
    char *guard, *file_map, *shared_map, *pair;
    int fd, i;
    unsigned major_number, minor_number;
    unsigned long long inode;
    unsigned long old_break, new_break, local_address;
    static char data[5 * PAGE];

    alarm(20);

    /* 10 */
    if (read_maps(&maps) != 0) fail(10);
    if (maps.count == 0 || !sane(&maps)) fail(10);
    free_maps(&maps);

    /* 11 */
    guard = mmap(0, 3 * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (guard == MAP_FAILED ||
        mmap(guard + PAGE, PAGE, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != guard + PAGE)
        fail(11);
    if (read_maps(&maps) != 0 || !sane(&maps) ||
        !exact(&maps, (unsigned long)guard + PAGE,
            (unsigned long)guard + 2 * PAGE, "rw-p", 0, 0, 0, 0, ""))
        fail(11);
    free_maps(&maps);

    /* 12 */
    snprintf(path, sizeof(path), "/tmp/procfs-maps-%d", (int)getpid());
    for (i = 0; i < (int)sizeof(data); ++i) data[i] = (char)i;
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || write(fd, data, sizeof(data)) != (ssize_t)sizeof(data) ||
        fstat(fd, &status) != 0) fail(12);
    major_number = major(status.st_dev);
    minor_number = minor(status.st_dev);
    inode = (unsigned long long)status.st_ino;
    file_map = mmap(0, 3 * PAGE, PROT_READ, MAP_PRIVATE, fd, PAGE);
    if (file_map == MAP_FAILED || file_map[0] != (char)(PAGE & 0xff))
        fail(12);
    if (read_maps(&maps) != 0 || !sane(&maps) ||
        !exact(&maps, (unsigned long)file_map,
            (unsigned long)file_map + 3 * PAGE, "r--p", PAGE, major_number,
            minor_number, inode, path)) fail(12);
    free_maps(&maps);

    /* 13 */
    if (mprotect(file_map + PAGE, PAGE, PROT_READ | PROT_WRITE) != 0)
        fail(13);
    if (read_maps(&maps) != 0 || !sane(&maps) ||
        !exact(&maps, (unsigned long)file_map,
            (unsigned long)file_map + PAGE, "r--p", PAGE, major_number,
            minor_number, inode, path) ||
        !exact(&maps, (unsigned long)file_map + PAGE,
            (unsigned long)file_map + 2 * PAGE, "rw-p", 2 * PAGE,
            major_number, minor_number, inode, path) ||
        !exact(&maps, (unsigned long)file_map + 2 * PAGE,
            (unsigned long)file_map + 3 * PAGE, "r--p", 3 * PAGE,
            major_number, minor_number, inode, path)) fail(13);
    free_maps(&maps);

    /* 14 */
    if (munmap(file_map, PAGE) != 0) fail(14);
    if (read_maps(&maps) != 0 || !sane(&maps) ||
        line_at(&maps, (unsigned long)file_map) != 0 ||
        !exact(&maps, (unsigned long)file_map + PAGE,
            (unsigned long)file_map + 2 * PAGE, "rw-p", 2 * PAGE,
            major_number, minor_number, inode, path) ||
        !exact(&maps, (unsigned long)file_map + 2 * PAGE,
            (unsigned long)file_map + 3 * PAGE, "r--p", 3 * PAGE,
            major_number, minor_number, inode, path)) fail(14);
    free_maps(&maps);

    /* 15 */
    shared_map = mmap(0, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (shared_map == MAP_FAILED) fail(15);
    if (read_maps(&maps) != 0 || !sane(&maps) ||
        !exact(&maps, (unsigned long)shared_map,
            (unsigned long)shared_map + PAGE, "rw-s", 0, major_number,
            minor_number, inode, path)) fail(15);
    free_maps(&maps);

    /* 16 */
    if (unlink(path) != 0) fail(16);
    snprintf(deleted, sizeof(deleted), "%s (deleted)", path);
    if (read_maps(&maps) != 0 || !sane(&maps) ||
        !exact(&maps, (unsigned long)shared_map,
            (unsigned long)shared_map + PAGE, "rw-s", 0, major_number,
            minor_number, inode, deleted) ||
        !exact(&maps, (unsigned long)file_map + 2 * PAGE,
            (unsigned long)file_map + 3 * PAGE, "r--p", 3 * PAGE,
            major_number, minor_number, inode, deleted)) fail(16);
    free_maps(&maps);
    close(fd);

    /* 17: musl's sbrk only answers sbrk(0), so brk itself. */
    old_break = (unsigned long)syscall(SYS_brk, 0);
    new_break = (unsigned long)syscall(SYS_brk, old_break + 65536);
    if (new_break != old_break + 65536) fail(17);
    if (read_maps(&maps) != 0 || !sane(&maps)) fail(17);
    {
        /* musl's malloc may have put a PROT_NONE guard page at the start
           of the brk area; Linux labels it [heap] too. */
        unsigned long first = (old_break + PAGE - 1) & ~(PAGE - 1);
        size_t k;
        int found = 0;
        for (k = 0; k < maps.count; ++k) {
            const struct line *heap = &maps.lines[k];
            if (strcmp(heap->name, "[heap]") != 0) continue;
            if (heap->offset != 0 || heap->inode != 0) found = -1;
            else if (found == 0 && heap->start <= first &&
                heap->end >= new_break && strcmp(heap->perms, "rw-p") == 0)
                found = 1;
        }
        if (found != 1) {
            errno = 0;
            fail(17);
        }
    }
    free_maps(&maps);

    /* 18 */
    local_address = (unsigned long)&maps;
    if (read_maps(&maps) != 0 || !sane(&maps)) fail(18);
    {
        size_t stacks = 0, k;
        const struct line *stack = 0;
        for (k = 0; k < maps.count; ++k)
            if (strcmp(maps.lines[k].name, "[stack]") == 0) {
                stacks++;
                stack = &maps.lines[k];
            }
        if (stacks != 1 || stack->start > local_address ||
            stack->end <= local_address || stack->inode != 0) {
            errno = 0;
            fail(18);
        }
    }
    free_maps(&maps);

    /* 19 */
    {
        ssize_t count = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        size_t k;
        int found = 0;
        if (count <= 0) fail(19);
        exe[count] = '\0';
        if (read_maps(&maps) != 0 || !sane(&maps)) fail(19);
        for (k = 0; k < maps.count; ++k)
            if (strcmp(maps.lines[k].perms, "r-xp") == 0 &&
                strcmp(maps.lines[k].name, exe) == 0 &&
                maps.lines[k].inode != 0) found = 1;
        if (!found) { errno = 0; fail(19); }
        free_maps(&maps);
    }

    /* 20 */
    pair = mmap(0, 4 * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pair == MAP_FAILED ||
        mmap(pair + PAGE, PAGE, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != pair + PAGE ||
        mmap(pair + 2 * PAGE, PAGE, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) !=
            pair + 2 * PAGE) fail(20);
    if (read_maps(&maps) != 0 || !sane(&maps) ||
        !exact(&maps, (unsigned long)pair + PAGE,
            (unsigned long)pair + 3 * PAGE, "rw-p", 0, 0, 0, 0, ""))
        fail(20);
    free_maps(&maps);

    /* 21 */
    {
        pthread_t thread;
        int reads;
        if (pthread_create(&thread, 0, churn, 0) != 0) fail(21);
        for (reads = 0; reads < 200; ++reads) {
            if (read_maps(&maps) != 0 || !sane(&maps)) fail(21);
            free_maps(&maps);
        }
        if (pthread_join(thread, 0) != 0 || !churn_done) fail(21);
    }

    /* 22 */
    {
        char *base = mmap(0, 1500 * PAGE, PROT_NONE,
            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        size_t k;
        if (base == MAP_FAILED) fail(22);
        for (k = 0; k < 1500; ++k)
            if (mmap(base + k * PAGE, PAGE,
                    (k & 1) != 0 ? PROT_READ | PROT_WRITE : PROT_READ,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) !=
                    base + k * PAGE) fail(22);
        if (read_maps(&maps) != 0 || !sane(&maps)) fail(22);
        for (k = 0; k < 1500; ++k)
            if (!exact(&maps, (unsigned long)base + k * PAGE,
                    (unsigned long)base + (k + 1) * PAGE,
                    (k & 1) != 0 ? "rw-p" : "r--p", 0, 0, 0, 0, "")) {
                errno = 0;
                fail(22);
            }
        free_maps(&maps);
        if (munmap(base, 1500 * PAGE) != 0) fail(22);
    }
    return 0;
}
