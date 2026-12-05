/*
 * The process source of the synthetic /proc (Phase 5 part 3): another QNX
 * process, read without its cooperation (linux_procfs_process.h).
 *
 * Descriptors: the cached process's as fd is hidden (at or above the
 * hidden base) and lives until the outermost procfs scope ends; the as fd
 * procfs_thread_counts opens per process is hidden too and closed before
 * it moves on.  Every
 * other host fd here (the /proc scan, QNX cmdline, exefile and vmstat, the
 * ELF a detection reads) is opened and closed inside one transient window,
 * which takes no other lock and iterates no guest fd.
 *
 * The procfs_other_* generators at the end make another process's
 * per-process files from these sources.
 *
 * Locks: the visible-pid cache's mutex only, a leaf: it is never held
 * across a syscall, an allocation or another lock.  The detection cache
 * and the cached process are thread-local.
 */
#include "linuxemu.h"
#include "guest_fd.h"
#include "guest_pid.h"
#include "linux_procfs_process.h"

#include <devctl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/syspage.h>
#include <time.h>
#include <unistd.h>

#define LINUXEMU_CORE_SECTION ".linuxemu.core"
#define LINUXEMU_CORE_MARKER "linuxemu-core-v1"
/* The highest QNX tid looked at in a process. */
#define QNX_TID_LIMIT 65535

static int host_error(void)
{
    return -(int)linux_errno_number(errno);
}

/* ---- the cached process (one per thread, one scope at a time) ---- */

enum cache_state { CACHE_EMPTY, CACHE_OPEN, CACHE_UNREADABLE };

static __thread struct procfs_process cached;
static __thread enum cache_state cached_state;

void procfs_process_release(void)
{
    if (cached_state == CACHE_OPEN) close(cached.as_fd);
    cached_state = CACHE_EMPTY;
    cached.as_fd = -1;
}

int procfs_process_get(int32_t pid, struct procfs_process **out)
{
    char path[64];
    int fd;

    if (cached_state != CACHE_EMPTY && cached.pid == pid) {
        if (cached_state != CACHE_OPEN) return -ENOENT;
        *out = &cached;
        return 0;
    }
    procfs_process_release();
    cached.pid = pid;
    cached.linuxemu = -1;
    cached_state = CACHE_UNREADABLE;
    if (pid <= 0) return -ENOENT;
    snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
    fd = guest_fd_open_hidden(path, O_RDONLY);
    if (fd < 0) return -ENOENT;
    if (devctl(fd, DCMD_PROC_INFO, &cached.info, sizeof(cached.info), 0) !=
            EOK) {
        close(fd);
        return -ENOENT;
    }
    cached.as_fd = fd;
    cached_state = CACHE_OPEN;
    *out = &cached;
    return 0;
}

uint64_t procfs_process_identity(pid_t pid)
{
    struct procfs_process *p;
    debug_process_t info;
    char path[64];
    uint64_t start = 0;
    int fd;

    if (cached_state != CACHE_EMPTY && cached.pid == pid)
        return cached_state == CACHE_OPEN ? cached.info.start_time : 0;
    /* Nobody holds an empty cache: fill it, for a get that follows. */
    if (cached_state == CACHE_EMPTY)
        return procfs_process_get(pid, &p) == 0 ? p->info.start_time : 0;
    if (pid <= 0) return 0;
    snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
    fd = guest_fd_open_hidden(path, O_RDONLY);
    if (fd < 0) return 0;
    if (devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), 0) == EOK)
        start = info.start_time;
    close(fd);
    return start;
}

uint64_t procfs_process_identity_once(pid_t pid)
{
    debug_process_t info;
    char path[64];
    uint64_t start = 0;
    int fd;

    if (pid <= 0) return 0;
    snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
    /* A transient fd (read_qnx_file's window): no hidden copy to make
       and close again, which is half of the read's cost. */
    guest_fd_transient_begin();
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), 0) == EOK)
            start = info.start_time;
        close(fd);
    }
    guest_fd_transient_end();
    return start;
}

/* ---- QNX files of a process, read inside one window ---- */

/* Appends the whole of /proc/<pid>/<leaf> to b (at most limit bytes).
   0, -ESRCH when it can't be opened (the process has gone, or is
   unreadable), -ENOMEM, or another -errno. */
static int read_qnx_file(int32_t pid, const char *leaf,
    struct procfs_buffer *b, size_t limit)
{
    char path[64], chunk[1024];
    int fd, result = 0;

    snprintf(path, sizeof(path), "/proc/%d/%s", (int)pid, leaf);
    guest_fd_transient_begin();
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        guest_fd_transient_end();
        return -ESRCH;
    }
    while (result == 0 && b->length < limit) {
        size_t want = sizeof(chunk);
        ssize_t count;
        if (want > limit - b->length) want = limit - b->length;
        count = read(fd, chunk, want);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) result = host_error();
        else if (count == 0) break;
        else result = procfs_append(b, chunk, (size_t)count);
    }
    close(fd);
    guest_fd_transient_end();
    return result;
}

/* The QNX exefile path (its trailing NUL dropped) into out.  0 / -errno. */
static int read_exefile(int32_t pid, char *out, size_t size)
{
    struct procfs_buffer b = { 0, 0, 0 };
    int result = read_qnx_file(pid, "exefile", &b, PATH_MAX);
    size_t length;

    if (result == 0) {
        length = b.length;
        while (length != 0 && b.data[length - 1] == '\0') --length;
        if (length == 0) result = -ENOENT;
        else if (length >= size) result = -ENAMETOOLONG;
        else {
            memcpy(out, b.data, length);
            out[length] = '\0';
        }
    }
    free(b.data);
    return result;
}

/* ---- Linuxemu detection ---- */

/* Results by file identity, never by pid: a process that execs another
   binary is looked at afresh.  16 entries, replaced round-robin. */
struct core_identity {
    int valid;
    int linuxemu;
    dev_t dev;
    ino64_t ino;
    time_t mtime;
};

#define CORE_CACHE_SIZE 16
static __thread struct core_identity core_cache[CORE_CACHE_SIZE];
static __thread unsigned core_next;

static int read_exact(int fd, void *buffer, size_t length, off64_t offset)
{
    size_t done = 0;
    while (done != length) {
        ssize_t count = pread64(fd, (char *)buffer + done, length - done,
            offset + (off64_t)done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return -1;
        done += (size_t)count;
    }
    return 0;
}

/* The ELF at fd has a section named LINUXEMU_CORE_SECTION that starts with
   LINUXEMU_CORE_MARKER: 1, else 0. */
static int elf_has_marker(int fd)
{
    Elf32_Ehdr header;
    Elf32_Shdr *sections = 0;
    char *names = 0, marker[sizeof(LINUXEMU_CORE_MARKER) - 1];
    const size_t name_length = sizeof(LINUXEMU_CORE_SECTION);
    unsigned i;
    int found = 0;

    if (read_exact(fd, &header, sizeof(header), 0) != 0 ||
            memcmp(header.e_ident, ELFMAG, SELFMAG) != 0 ||
            header.e_ident[EI_CLASS] != ELFCLASS32 ||
            header.e_shentsize != sizeof(Elf32_Shdr) ||
            header.e_shnum == 0 || header.e_shnum > 4096 ||
            header.e_shstrndx >= header.e_shnum)
        return 0;
    sections = malloc((size_t)header.e_shnum * sizeof(*sections));
    if (sections == 0 || read_exact(fd, sections,
            (size_t)header.e_shnum * sizeof(*sections), header.e_shoff) != 0)
        goto done;
    {
        const Elf32_Shdr *strings = &sections[header.e_shstrndx];
        if (strings->sh_size == 0 || strings->sh_size > 65536) goto done;
        names = malloc(strings->sh_size);
        if (names == 0 || read_exact(fd, names, strings->sh_size,
                strings->sh_offset) != 0)
            goto done;
        for (i = 0; i != header.e_shnum && !found; ++i) {
            const Elf32_Shdr *section = &sections[i];
            if (section->sh_name >= strings->sh_size ||
                    strings->sh_size - section->sh_name < name_length ||
                    memcmp(names + section->sh_name, LINUXEMU_CORE_SECTION,
                        name_length) != 0)
                continue;
            if (section->sh_type == SHT_NOBITS ||
                    section->sh_size < sizeof(marker))
                continue;
            found = read_exact(fd, marker, sizeof(marker),
                section->sh_offset) == 0 &&
                memcmp(marker, LINUXEMU_CORE_MARKER, sizeof(marker)) == 0;
        }
    }
done:
    free(names);
    free(sections);
    return found;
}

int procfs_process_is_linuxemu(struct procfs_process *p)
{
    char path[PATH_MAX];
    struct stat64 status;
    struct core_identity *slot;
    unsigned i;
    int fd, open_error;

    if (p->linuxemu >= 0) return p->linuxemu;
    /* No exefile (the process is exiting), or a path that names nothing
       now: it can't be told, so the caller treats the process as gone.
       Treating it as native would serve a Linuxemu process's raw QNX argv
       (the core's own arguments, host paths) as its cmdline. */
    if (read_exefile(p->pid, path, sizeof(path)) != 0 ||
            stat64(path, &status) != 0)
        return -ESRCH;
    for (i = 0; i != CORE_CACHE_SIZE; ++i) {
        slot = &core_cache[i];
        if (slot->valid && slot->dev == status.st_dev &&
                slot->ino == status.st_ino &&
                slot->mtime == status.st_mtime) {
            p->linuxemu = slot->linuxemu;
            return p->linuxemu;
        }
    }
    guest_fd_transient_begin();
    fd = open(path, O_RDONLY | O_CLOEXEC);
    open_error = fd < 0 ? errno : 0;
    if (fd >= 0) {
        p->linuxemu = elf_has_marker(fd);
        close(fd);
    }
    guest_fd_transient_end();
    if (fd < 0) {
        /* A binary the reader may run but not read is no core Linuxemu
           started (the core is always readable to its user): native,
           though not cached, since it may become readable.  Any other
           failure (the file went away meanwhile) can't be told. */
        if (open_error != EACCES && open_error != EPERM) return -ESRCH;
        p->linuxemu = 0;
        return 0;
    }
    slot = &core_cache[core_next];
    core_next = (core_next + 1) % CORE_CACHE_SIZE;
    slot->valid = 1;
    slot->linuxemu = p->linuxemu;
    slot->dev = status.st_dev;
    slot->ino = status.st_ino;
    slot->mtime = status.st_mtime;
    return p->linuxemu;
}

/* ---- threads ---- */

static int helper_name(const char *name)
{
    return strncmp(name, LINUXEMU_INTERNAL_THREAD_PREFIX,
        sizeof(LINUXEMU_INTERNAL_THREAD_PREFIX) - 1) == 0;
}

/* The QNX name of thread tid (_NTO_THREAD_NAME_MAX bytes at most), ""
   when unset or unreadable (FINDINGS 2026-11-27: THREADCTL works on a
   read-only as fd). */
static void thread_name(int as_fd, int tid, char out[_NTO_THREAD_NAME_MAX + 1])
{
    procfs_threadctl control;
    struct _thread_name *name = (struct _thread_name *)control.data;

    memset(&control, 0, sizeof(control));
    control.tid = tid;
    control.cmd = _NTO_TCTL_NAME;
    name->new_name_len = -1;
    name->name_buf_len = _NTO_THREAD_NAME_MAX + 1;
    out[0] = '\0';
    if (devctl(as_fd, DCMD_PROC_THREADCTL, &control, sizeof(control), 0) !=
            EOK)
        return;
    memcpy(out, name->name_buf, _NTO_THREAD_NAME_MAX);
    out[_NTO_THREAD_NAME_MAX] = '\0';
}

/* The first live thread with QNX tid >= tid into *out: 1, or 0 when there
   is none. */
static int next_thread(int as_fd, int tid, debug_thread_t *out)
{
    memset(out, 0, sizeof(*out));
    out->tid = tid;
    if (devctl(as_fd, DCMD_PROC_TIDSTATUS, out, sizeof(*out), 0) != EOK)
        return 0;
    return out->tid >= tid;
}

int procfs_process_threads(struct procfs_process *p,
    void (*visit)(const debug_thread_t *thread, const char *name,
        void *context),
    void *context)
{
    char name[_NTO_THREAD_NAME_MAX + 1];
    debug_thread_t thread;
    int tid = 1, count = 0;

    while (tid <= QNX_TID_LIMIT && next_thread(p->as_fd, tid, &thread)) {
        thread_name(p->as_fd, thread.tid, name);
        tid = thread.tid + 1;
        if (helper_name(name)) continue;
        ++count;
        visit(&thread, name, context);
    }
    return count;
}

int procfs_process_thread(struct procfs_process *p, int qnx_tid,
    debug_thread_t *out, char name[32])
{
    char full[_NTO_THREAD_NAME_MAX + 1];

    if (qnx_tid < 1 || !next_thread(p->as_fd, qnx_tid, out) ||
            out->tid != qnx_tid)
        return -ESRCH;
    thread_name(p->as_fd, qnx_tid, full);
    if (helper_name(full)) return -ESRCH;
    memset(name, 0, 32);
    strncpy(name, full, 31);
    return 0;
}

/* ---- argv, exe and comm ---- */

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash != 0 ? slash + 1 : path;
}

static void copy_comm(char comm[16], const char *name)
{
    memset(comm, 0, 16);
    strncpy(comm, name, 15);
}

int procfs_process_argv(struct procfs_process *p, struct procfs_buffer *argv,
    char *exe, size_t exe_size)
{
    struct procfs_buffer qnx = { 0, 0, 0 };
    const char *arguments[6];
    size_t offset, first = 0, start;
    unsigned count = 0;
    int before, linuxemu, result = read_qnx_file(p->pid, "cmdline", &qnx,
        (size_t)1 << 20);

    if (exe_size != 0) exe[0] = '\0';
    if (result == 0 && qnx.length != 0 && qnx.data[qnx.length - 1] != '\0')
        result = procfs_append(&qnx, "", 1);
    if (result != 0) {
        free(qnx.data);
        return result;
    }
    /* The first six arguments, enough to tell the core's two forms. */
    for (offset = 0; offset < qnx.length && count != 6; ++count) {
        arguments[count] = qnx.data + offset;
        offset += strlen(qnx.data + offset) + 1;
    }
    /* Told again now that the cmdline is in hand: a kind decided earlier
       in the scope may predate an exec (a native shell's fork execs the
       core), and parsing the core's argv as native would serve its own
       arguments (host paths) as the cmdline.  A changed kind is ESRCH, as
       for a process caught mid-exec. */
    before = p->linuxemu;
    p->linuxemu = -1;
    linuxemu = procfs_process_is_linuxemu(p);
    if (linuxemu < 0 || (before >= 0 && before != linuxemu)) {
        free(qnx.data);
        return -ESRCH;
    }
    /* Backstop: a "native" process whose argv is the core's exec form (an
       exec after the re-check, or a core the reader can't read, which
       detection calls native) is never served as it is. */
    if (linuxemu == 0 && count >= 2 &&
            strcmp(arguments[1], "--linuxemu-exec") == 0) {
        free(qnx.data);
        return -ESRCH;
    }
    if (linuxemu == 1) {
        if (count == 6 && strcmp(arguments[1], "--linuxemu-exec") == 0) {
            /* core --linuxemu-exec ROOT CWD HOSTEXE argv...: exe is
               HOSTEXE inside ROOT, as a guest path. */
            size_t root_length = strlen(arguments[2]);
            const char *host_exe = arguments[4];
            first = 5;
            if (root_length != 0 && arguments[2][root_length - 1] == '/')
                --root_length;
            if (strncmp(host_exe, arguments[2], root_length) == 0 &&
                    host_exe[root_length] == '/' &&
                    strlen(host_exe + root_length) < exe_size)
                strcpy(exe, host_exe + root_length);
        } else first = count != 0 ? 1 : 0;  /* the launcher: ROOT unknown */
    } else if (exe_size != 0 &&
            read_exefile(p->pid, exe, exe_size) != 0) {
        /* Gone between the two reads. */
        free(qnx.data);
        return -ESRCH;
    }
    start = 0;
    while (first != 0 && start < qnx.length) {
        start += strlen(qnx.data + start) + 1;
        --first;
    }
    if (start < qnx.length)
        result = procfs_append(argv, qnx.data + start, qnx.length - start);
    free(qnx.data);
    return result;
}

int procfs_process_comm(struct procfs_process *p, char comm[16])
{
    char path[PATH_MAX], name[_NTO_THREAD_NAME_MAX + 1];
    struct procfs_buffer argv = { 0, 0, 0 };
    int result, linuxemu = procfs_process_is_linuxemu(p);

    if (linuxemu < 0) return linuxemu;
    if (linuxemu == 1) {
        /* The main thread is the lowest live non-helper tid. */
        debug_thread_t thread;
        int tid = 1;
        while (tid <= QNX_TID_LIMIT && next_thread(p->as_fd, tid, &thread)) {
            thread_name(p->as_fd, thread.tid, name);
            tid = thread.tid + 1;
            if (helper_name(name)) continue;
            if (name[0] != '\0') {
                copy_comm(comm, name);
                return 0;
            }
            break;
        }
        result = procfs_process_argv(p, &argv, path, sizeof(path));
        if (result == 0)
            copy_comm(comm, base_name(path[0] != '\0' ? path :
                argv.length != 0 ? argv.data : ""));
        free(argv.data);
        return result;
    }
    /* Native: the exefile's basename (no exefile now: it has gone). */
    if (read_exefile(p->pid, path, sizeof(path)) != 0) return -ESRCH;
    copy_comm(comm, base_name(path));
    return 0;
}

/* ---- memory ---- */

uint64_t procfs_process_vm_bytes(int as_fd)
{
    int count = 0, got = 0, i;
    procfs_mapinfo *segments;
    uint64_t total = 0;

    if (devctl(as_fd, DCMD_PROC_MAPINFO, 0, 0, &count) != EOK || count <= 0)
        return 0;
    count += 16;    /* room for mappings made meanwhile */
    segments = malloc((size_t)count * sizeof(*segments));
    if (segments == 0) return 0;
    if (devctl(as_fd, DCMD_PROC_MAPINFO, segments,
            (size_t)count * sizeof(*segments), &got) == EOK) {
        if (got > count) got = count;
        for (i = 0; i < got; ++i) total += segments[i].size;
    }
    free(segments);
    return total;
}

/* vmstat's "as_stats.map_size=0x<pages> (...)", or 0. */
uint64_t procfs_process_resident_pages(int32_t pid)
{
    static const char key[] = "as_stats.map_size=";
    struct procfs_buffer b = { 0, 0, 0 };
    uint64_t pages = 0;
    const char *at;

    if (read_qnx_file(pid, "vmstat", &b, 16384) == 0 &&
            procfs_append(&b, "", 1) == 0) {
        at = strstr(b.data, key);
        if (at != 0) pages = strtoull(at + sizeof(key) - 1, 0, 0);
    }
    free(b.data);
    return pages;
}

/* ---- visible pids ---- */

/* The last scan, process-wide.  visible_lock is a leaf: held only to
   read or swap these fields. */
static pthread_mutex_t visible_lock = PTHREAD_MUTEX_INITIALIZER;
static int32_t *visible_set;
static size_t visible_count;
static uint64_t visible_time;       /* CLOCK_MONOTONIC ns of the scan */
static unsigned visible_generation; /* bumped by every store */
static int visible_valid;

#define VISIBLE_REUSE_NS 2000000000ull

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

/* A QNX /proc entry name that is a pid: digits only, no leading zero,
   at most INT32_MAX.  0 when it isn't. */
static int32_t entry_pid(const char *name)
{
    uint32_t value = 0;
    if (name[0] < '1' || name[0] > '9') return 0;
    for (; *name != '\0'; ++name) {
        uint32_t digit = (uint32_t)(*name - '0');
        if (*name < '0' || *name > '9' ||
                value > (0x7fffffffu - digit) / 10u)
            return 0;
        value = value * 10u + digit;
    }
    return (int32_t)value;
}

struct visible_entry {
    int32_t pid;
    uint64_t start;     /* DCMD_PROC_INFO start_time, 0 if unread */
};

static int compare_entries(const void *a, const void *b)
{
    int32_t x = ((const struct visible_entry *)a)->pid;
    int32_t y = ((const struct visible_entry *)b)->pid;
    return x < y ? -1 : x > y;
}

/* One readdir of QNX /proc inside one window, then one hidden as open
   per pid (closed at once) with its start time read (Phase 6: the pid
   table's identity hint), outside the window: a devctl QNX is slow to
   answer must not hold up fork.  Self is always in the set. */
static int scan_visible(struct visible_entry **entries, size_t *count)
{
    struct visible_entry *set = 0;
    int32_t self = (int32_t)getpid();
    size_t used = 0, capacity = 0, i, kept = 0;
    int result = 0, have_self = 0;
    struct dirent *entry;
    DIR *directory;

    guest_fd_transient_begin();
    directory = opendir("/proc");
    if (directory == 0) result = host_error();
    while (result == 0 && (entry = readdir(directory)) != 0) {
        int32_t pid = entry_pid(entry->d_name);
        if (pid == 0) continue;
        if (used == capacity) {
            size_t grown_capacity = capacity == 0 ? 64 : capacity * 2;
            struct visible_entry *grown = realloc(set,
                grown_capacity * sizeof(*set));
            if (grown == 0) {
                result = -ENOMEM;
                break;
            }
            set = grown;
            capacity = grown_capacity;
        }
        set[used].pid = pid;
        set[used++].start = 0;
    }
    if (directory != 0) closedir(directory);
    guest_fd_transient_end();
    for (i = 0; result == 0 && i != used; ++i) {
        char path[64];
        debug_process_t info;
        int fd;
        snprintf(path, sizeof(path), "/proc/%d/as", (int)set[i].pid);
        fd = guest_fd_open_hidden(path, O_RDONLY);
        if (fd < 0) continue;
        set[kept].pid = set[i].pid;
        set[kept].start = devctl(fd, DCMD_PROC_INFO, &info, sizeof(info),
            0) == EOK ? info.start_time : 0;
        close(fd);
        if (set[kept].pid == self) have_self = 1;
        ++kept;
    }
    used = kept;
    if (result == 0 && !have_self) {
        struct visible_entry *grown = realloc(set, (used + 1) * sizeof(*set));
        if (grown == 0) result = -ENOMEM;
        else {
            set = grown;
            set[used].pid = self;
            set[used++].start = 0;
        }
    }
    if (result != 0) {
        free(set);
        return result;
    }
    if (set == 0) set = malloc(sizeof(*set));   /* never reached: self */
    if (set == 0) return -ENOMEM;
    qsort(set, used, sizeof(*set), compare_entries);
    *entries = set;
    *count = used;
    return 0;
}

int procfs_visible_pids(int32_t **pids, uint64_t **starts, size_t *count,
    int fresh)
{
    struct visible_entry *entries;
    int32_t *set, *copy, *old;
    uint64_t scanned, *times = 0;
    size_t used, i;
    int result;

    while (!fresh && starts == 0) {
        size_t cached_count;
        unsigned generation;
        uint64_t now = monotonic_ns();
        int usable;
        pthread_mutex_lock(&visible_lock);
        usable = visible_valid && now - visible_time < VISIBLE_REUSE_NS;
        cached_count = visible_count;
        generation = visible_generation;
        pthread_mutex_unlock(&visible_lock);
        if (!usable) break;
        copy = malloc((cached_count != 0 ? cached_count : 1) * sizeof(*copy));
        if (copy == 0) return -ENOMEM;
        pthread_mutex_lock(&visible_lock);
        if (visible_generation == generation) {
            memcpy(copy, visible_set, cached_count * sizeof(*copy));
            pthread_mutex_unlock(&visible_lock);
            *pids = copy;
            *count = cached_count;
            return 0;
        }
        pthread_mutex_unlock(&visible_lock);
        free(copy);   /* a newer scan was stored meanwhile: look again */
    }
    result = scan_visible(&entries, &used);
    if (result != 0) return result;
    scanned = monotonic_ns();
    set = malloc((used != 0 ? used : 1) * sizeof(*set));
    copy = malloc((used != 0 ? used : 1) * sizeof(*copy));
    if (starts != 0) times = malloc((used != 0 ? used : 1) * sizeof(*times));
    if (set == 0 || copy == 0 || (starts != 0 && times == 0)) {
        free(entries);
        free(set);
        free(copy);
        free(times);
        return -ENOMEM;
    }
    for (i = 0; i != used; ++i) {
        set[i] = copy[i] = entries[i].pid;
        if (times != 0) times[i] = entries[i].start;
    }
    free(entries);
    pthread_mutex_lock(&visible_lock);
    old = visible_set;
    visible_set = copy;
    visible_count = used;
    visible_time = scanned;
    ++visible_generation;
    visible_valid = 1;
    pthread_mutex_unlock(&visible_lock);
    free(old);
    *pids = set;
    if (starts != 0) *starts = times;
    *count = used;
    return 0;
}

/* A fork child has one thread: visible_lock may be held by a thread that
   is gone, and the inherited set describes the parent's scan.  A fresh
   copy of the initializer, not pthread_mutex_init (the object may be in
   use), as guest_fd_after_fork does. */
void linux_procfs_process_after_fork(void)
{
    pthread_mutex_t fresh_mutex = PTHREAD_MUTEX_INITIALIZER;
    visible_lock = fresh_mutex;
    free(visible_set);
    visible_set = 0;
    visible_count = 0;
    visible_valid = 0;
}

/* ---- thread counts (loadavg, /proc/stat) ---- */

/* One visible process's threads, helpers skipped: *total gets them all,
   *running those QNX runs or has ready (R), the caller's own thread
   always among them (it is running this code).  0, or -ESRCH when the
   process can't be read now (it has gone: not counted).  The as fd is
   hidden, so no transient window is held across the devctls (a process
   QNX is busy with can stall them, and a window would stall fork). */
static int count_process(int32_t pid, int32_t self, int caller_tid,
    unsigned *running, unsigned *total, uint64_t *start_time)
{
    char path[64], name[_NTO_THREAD_NAME_MAX + 1];
    debug_process_t info;
    debug_thread_t thread;
    int fd, tid = 1, result = 0;

    snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
    fd = guest_fd_open_hidden(path, O_RDONLY);
    if (fd < 0) result = -ESRCH;
    else if (devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), 0) != EOK)
        result = -ESRCH;
    else {
        *start_time = info.start_time;
        while (tid <= QNX_TID_LIMIT && next_thread(fd, tid, &thread)) {
            thread_name(fd, thread.tid, name);
            tid = thread.tid + 1;
            if (helper_name(name)) continue;
            ++*total;
            if (procfs_state_letter(thread.state) == 'R' ||
                    (pid == self && (int)thread.tid == caller_tid))
                ++*running;
        }
    }
    if (fd >= 0) close(fd);
    return result;
}

int procfs_thread_counts(unsigned *running, unsigned *total,
    int32_t *last_pid)
{
    int32_t *pids, self = (int32_t)getpid();
    int caller_tid = (int)pthread_self();
    uint64_t latest = 0;
    size_t count, i;
    int result = procfs_visible_pids(&pids, 0, &count, 0);

    if (result != 0) return result;
    *running = *total = 0;
    *last_pid = self;
    for (i = 0; i != count; ++i) {
        unsigned r = 0, t = 0;
        uint64_t start = 0;
        if (count_process(pids[i], self, caller_tid, &r, &t, &start) != 0)
            continue;
        *running += r;
        *total += t;
        if (start >= latest) {
            latest = start;
            *last_pid = pids[i];
        }
    }
    free(pids);
    /* The caller runs even when its own as can't be read. */
    if (*running == 0) *running = 1;
    if (*total < *running) *total = *running;
    return 0;
}

/* ---- guest ids (Phase 6 part 1) ---- */

int32_t procfs_shown_pid(pid_t qnx)
{
    return procfs_shown_pid_started(qnx, 0);
}

int32_t procfs_shown_pid_started(pid_t qnx, uint64_t start)
{
    int32_t id;
    if (qnx <= 0) return 0;
    id = guest_pid_from_qnx_started(qnx, start);
    return id > 0 ? id : 0;
}

struct tid_collection {
    int *qnx_tids;
    size_t count, capacity;
    int failed;
};

static void collect_tid(const debug_thread_t *thread, const char *name,
    void *context)
{
    struct tid_collection *c = context;
    (void)name;
    if (c->failed) return;
    if (c->count == c->capacity) {
        size_t capacity = c->capacity == 0 ? 16 : c->capacity * 2;
        int *grown = realloc(c->qnx_tids, capacity * sizeof(*grown));
        if (grown == 0) {
            c->failed = 1;
            return;
        }
        c->qnx_tids = grown;
        c->capacity = capacity;
    }
    c->qnx_tids[c->count++] = (int)thread->tid;
}

int procfs_process_tids(pid_t qnx, int32_t pid, int32_t **tids,
    int **qnx_tids, size_t *count)
{
    struct tid_collection c = { 0, 0, 0, 0 };
    struct procfs_process *p;
    int32_t *ids;
    size_t i, used = 0;
    int linuxemu;

    /* First the QNX side, with the cached process... */
    if (procfs_process_get(qnx, &p) != 0) return -ENOENT;
    linuxemu = procfs_process_is_linuxemu(p);
    if (linuxemu < 0) return -ENOENT;
    (void)procfs_process_threads(p, collect_tid, &c);
    if (c.failed) {
        free(c.qnx_tids);
        return -ENOMEM;
    }
    /* ...then, p no longer used, the table. */
    ids = malloc((c.count != 0 ? c.count : 1) * sizeof(*ids));
    if (ids == 0) {
        free(c.qnx_tids);
        return -ENOMEM;
    }
    for (i = 0; i != c.count; ++i) {
        int32_t id = c.qnx_tids[i] == 1 ? pid : linuxemu ?
            guest_pid_lookup(qnx, c.qnx_tids[i]) :
            guest_pid_id(qnx, c.qnx_tids[i]);
        if (id <= 0) continue;
        ids[used] = id;
        c.qnx_tids[used++] = c.qnx_tids[i];
    }
    *tids = ids;
    *qnx_tids = c.qnx_tids;
    *count = used;
    return 0;
}

/* Translations remembered for the current scope (procfs_scope_
   generation): one open or listing matches a path against many rows, and
   each %p or %t row binds its number again; a table lookup per bind
   (kill() and a start-time check) would be most of a per-pid file's
   cost.  A scope never outlives one call, so nothing stale is served. */
#define ID_MEMO_SIZE 4
struct id_memo {
    unsigned generation;
    pid_t qnx;          /* the process (for a tid: its owner) */
    int32_t id;
    int answer;         /* the QNX pid, or the QNX tid; -1 / 0 none */
};
static __thread struct id_memo pid_memo[ID_MEMO_SIZE], tid_memo[ID_MEMO_SIZE];
static __thread unsigned pid_memo_next, tid_memo_next;

static struct id_memo *memo_find(struct id_memo *memo, unsigned generation,
    pid_t qnx, int32_t id)
{
    unsigned i;
    if (generation == 0) return 0;
    for (i = 0; i != ID_MEMO_SIZE; ++i)
        if (memo[i].generation == generation && memo[i].id == id &&
                memo[i].qnx == qnx)
            return &memo[i];
    return 0;
}

static void memo_store(struct id_memo *memo, unsigned *next,
    unsigned generation, pid_t qnx, int32_t id, int answer)
{
    struct id_memo *slot = &memo[*next];
    if (generation == 0) return;
    *next = (*next + 1) % ID_MEMO_SIZE;
    slot->generation = generation;
    slot->qnx = qnx;
    slot->id = id;
    slot->answer = answer;
}

pid_t procfs_process_qnx(int32_t id)
{
    unsigned generation = procfs_scope_generation();
    struct id_memo *found = memo_find(pid_memo, generation, 0, id);
    pid_t qnx;
    if (found != 0) return found->answer;
    qnx = guest_pid_to_qnx(id);
    if (qnx <= 0) qnx = -1;
    memo_store(pid_memo, &pid_memo_next, generation, 0, id, qnx);
    return qnx;
}

int procfs_process_qnx_tid(pid_t qnx, int32_t pid, int32_t tid)
{
    unsigned generation = procfs_scope_generation();
    struct id_memo *found;
    enum guest_pid_kind kind;
    pid_t owner;
    int qnx_tid;

    if (tid == pid) return 1;
    found = memo_find(tid_memo, generation, qnx, tid);
    if (found != 0) return found->answer;
    if (guest_pid_resolve(tid, &owner, &qnx_tid, &kind) != 0 ||
            kind != GUEST_PID_THREAD || owner != qnx || qnx_tid < 2 ||
            qnx_tid > QNX_TID_LIMIT)
        qnx_tid = 0;
    memo_store(tid_memo, &tid_memo_next, generation, qnx, tid, qnx_tid);
    return qnx_tid;
}

/* ---- the per-process files of another process ----

   Each generator works on the row's process (procfs_row_qnx_pid(), shown
   as procfs_pid()) and, below task/, its thread (procfs_row_qnx_tid(),
   shown as procfs_tid()).  A process that ends or execs between the
   listing and the read gives a whole file or ESRCH: everything is read
   from sources taken in this call, and a source that has gone is ESRCH,
   never a short or default line. */

uint64_t procfs_process_start_time(int32_t pid)
{
    struct procfs_process *p;
    return procfs_process_get(pid, &p) == 0 ? p->info.start_time : 0;
}

pid_t procfs_process_group(int32_t pid, int session)
{
    struct procfs_process *p;
    pid_t result = -1;
    procfs_scope_enter();
    if (procfs_process_get(pid, &p) == 0)
        result = session ? (pid_t)p->info.sid : (pid_t)p->info.pgrp;
    procfs_scope_leave();
    return result;
}

/* The row's process, told Linuxemu or native: 0, or -ESRCH (gone, or
   its kind can't be told). */
static int row_process(struct procfs_process **p, int *linuxemu)
{
    int kind;
    if (procfs_process_get(procfs_row_qnx_pid(), p) != 0) return -ESRCH;
    kind = procfs_process_is_linuxemu(*p);
    if (kind < 0) return -ESRCH;
    if (linuxemu != 0) *linuxemu = kind;
    return 0;
}

/* The visible threads: their count, the main thread (the first, the
   lowest QNX tid) and the one a task/<tid> row names (want, a QNX tid). */
struct other_threads {
    int want;
    unsigned count;
    int have_main, have_wanted;
    debug_thread_t main, wanted;
    char wanted_name[_NTO_THREAD_NAME_MAX + 1];
};

static void other_thread_visit(const debug_thread_t *thread,
    const char *name, void *context)
{
    struct other_threads *o = context;
    ++o->count;
    if (!o->have_main) {
        o->main = *thread;
        o->have_main = 1;
    }
    if (o->want != 0 && (int)thread->tid == o->want) {
        o->wanted = *thread;
        o->have_wanted = 1;
        strncpy(o->wanted_name, name, sizeof(o->wanted_name) - 1);
        o->wanted_name[sizeof(o->wanted_name) - 1] = '\0';
    }
}

/* What stat and status show for a row.  whole: the process, through its
   main thread; otherwise the row's thread (task/<tid>). */
struct other_sample {
    struct procfs_process *p;
    struct other_threads threads;
    const debug_thread_t *thread;
    char comm[16];
};

/* The row's comm: the process comm for the main thread (tid == pid; the
   two rows can't be told apart), else the thread's QNX name cut to 15
   bytes, or the process comm when that is empty. */
static int row_comm(struct procfs_process *p, const char *thread_name,
    char comm[16])
{
    if (procfs_tid() != procfs_pid() && thread_name[0] != '\0') {
        copy_comm(comm, thread_name);
        return 0;
    }
    return procfs_process_comm(p, comm);   /* -ESRCH when gone */
}

static int other_sample(struct other_sample *s, int whole)
{
    int result;

    memset(s, 0, sizeof(*s));
    result = row_process(&s->p, 0);
    if (result != 0) return result;
    s->threads.want = whole ? 0 : procfs_row_qnx_tid();
    if (!whole && s->threads.want == 0) return -ESRCH;
    (void)procfs_process_threads(s->p, other_thread_visit, &s->threads);
    /* No visible thread left (a zombie), or not the row's thread. */
    if (!s->threads.have_main || (!whole && !s->threads.have_wanted))
        return -ESRCH;
    s->thread = whole ? &s->threads.main : &s->threads.wanted;
    return row_comm(s->p, whole ? "" : s->threads.wanted_name, s->comm);
}

/* The guest argv (a Linuxemu process) or the QNX argv (native). */
int procfs_other_cmdline(struct procfs_buffer *b)
{
    struct procfs_process *p;
    char exe[PATH_MAX];
    int result = row_process(&p, 0);
    return result != 0 ? result : procfs_process_argv(p, b, exe, sizeof(exe));
}

int procfs_other_comm(struct procfs_buffer *b)
{
    struct procfs_process *p;
    debug_thread_t thread;
    char name[32], comm[16];
    int result = row_process(&p, 0);

    if (result != 0) return result;
    name[0] = '\0';
    if (procfs_tid() != procfs_pid()) {
        result = procfs_process_thread(p, procfs_row_qnx_tid(), &thread,
            name);
        if (result != 0) return result;
    }
    result = row_comm(p, name, comm);
    return result != 0 ? result : procfs_printf(b, "%s\n", comm);
}

/* A Linuxemu process: its guest path (ENOENT for the launcher form, whose
   rootfs isn't known).  Native: the QNX exefile path as it is, a host
   path (docs/compatibility.md). */
int procfs_other_exe(struct procfs_buffer *b)
{
    struct procfs_buffer argv = { 0, 0, 0 };
    struct procfs_process *p;
    char exe[PATH_MAX];
    int result = row_process(&p, 0);

    if (result != 0) return result;
    result = procfs_process_argv(p, &argv, exe, sizeof(exe));
    free(argv.data);
    if (result != 0) return result;
    if (exe[0] == '\0') return -ENOENT;
    return procfs_printf(b, "%s", exe);
}

/* A native process has no Linux OOM adjustment: 0, as Linux's default.
   A Linuxemu process keeps its own, which only it can read here. */
int procfs_other_oom_score_adj(struct procfs_buffer *b)
{
    struct procfs_process *p;
    int linuxemu = 0, result = row_process(&p, &linuxemu);
    if (result != 0) return result;
    return linuxemu ? -EACCES : procfs_printf(b, "0\n");
}

/* The pinned stat: pid, (comm), state, ppid, pgrp, session, utime,
   stime, priority 20, nice 0, num_threads (visible threads), starttime,
   vsize, rss; every other field is 0, the address fields included (Linux
   zeroes them for a process the reader can't ptrace).  whole: the
   process's state (its main thread's), CPU and start time; otherwise
   (task/<tid>) the thread's, its CPU time all as utime.  ppid, pgrp and
   session are QNX pids, shown as guest ids: translated after the cached
   process's last use. */
int procfs_other_stat(struct procfs_buffer *b, int whole)
{
    struct other_sample s;
    unsigned long long utime, stime = 0, start, vsize;
    pid_t parent, group, session;
    int32_t shown_parent, shown_group, shown_session;
    int result = other_sample(&s, whole), i;

    if (result != 0) return result;
    if (whole) {
        utime = procfs_ticks(s.p->info.utime);
        stime = procfs_ticks(s.p->info.stime);
        start = procfs_boot_ticks(s.p->info.start_time);
    } else {
        utime = procfs_ticks(s.thread->sutime);
        start = procfs_boot_ticks(s.thread->start_time);
    }
    vsize = (unsigned long long)procfs_process_vm_bytes(s.p->as_fd);
    parent = (pid_t)s.p->info.parent;
    group = (pid_t)s.p->info.pgrp;
    session = (pid_t)s.p->info.sid;
    s.p = 0;
    /* Each distinct QNX pid translated once (a table lookup reads the
       subject's start time; a group is often its session too). */
    shown_parent = procfs_shown_pid(parent);
    shown_group = group == parent ? shown_parent : procfs_shown_pid(group);
    shown_session = session == group ? shown_group :
        session == parent ? shown_parent : procfs_shown_pid(session);
    result = procfs_printf(b,
        "%d (%s) %c %d %d %d 0 0 0 0 0 0 0 %llu %llu 0 0 20 0 %u 0 %llu "
        "%llu %llu",
        (int)procfs_tid(), s.comm, procfs_state_letter(s.thread->state),
        (int)shown_parent, (int)shown_group, (int)shown_session,
        utime, stime, s.threads.count, start, vsize,
        (unsigned long long)procfs_process_resident_pages(
            procfs_row_qnx_pid()));
    /* Fields 25 to 52. */
    for (i = 25; result == 0 && i <= 52; ++i) result = procfs_append(b, " 0", 2);
    if (result == 0) result = procfs_append(b, "\n", 1);
    return result;
}

/* Part 2's status from the process's own sources.  Not readable without
   ptrace access, so 0 or empty: Groups, every Sig* mask and the SigQ
   count, NoNewPrivs and VmExe (no code range); Cpus_allowed is every CPU
   (QNX gives no other process's runmask). */
int procfs_other_status(struct procfs_buffer *b)
{
    struct other_sample s;
    struct procfs_status_values v;
    uint32_t cpus[8] = { 0 }, guest[4];
    uint64_t kb = procfs_page_bytes() / 1024u;
    unsigned cpu, cpu_count = _syspage_ptr->num_cpu;
    int result = other_sample(&s, procfs_tid() == procfs_pid());

    if (result != 0) return result;
    for (cpu = 0; cpu < cpu_count && cpu < 8 * 32; ++cpu)
        cpus[cpu / 32] |= 1u << (cpu % 32);
    memset(&v, 0, sizeof(v));
    v.name = s.comm;
    v.state = procfs_state_letter(s.thread->state);
    v.tgid = procfs_pid();
    v.pid = procfs_tid();
    v.uid[0] = (unsigned)s.p->info.uid;
    v.uid[1] = v.uid[3] = (unsigned)s.p->info.euid;
    v.uid[2] = (unsigned)s.p->info.suid;
    v.gid[0] = (unsigned)s.p->info.gid;
    v.gid[1] = v.gid[3] = (unsigned)s.p->info.egid;
    v.gid[2] = (unsigned)s.p->info.sgid;
    /* A guest process publishes its ids to its pid slot (real, effective;
       the saved and filesystem ids are not published, so they read as the
       effective id); a native process keeps its QNX ids. */
    if (guest_pid_cred(procfs_pid(), guest) == 0) {
        v.uid[0] = guest[0];
        v.uid[1] = v.uid[2] = v.uid[3] = guest[1];
        v.gid[0] = guest[2];
        v.gid[1] = v.gid[2] = v.gid[3] = guest[3];
    }
    v.vm_kb = procfs_process_vm_bytes(s.p->as_fd) / 1024u;
    v.rss_kb = procfs_process_resident_pages(procfs_row_qnx_pid()) * kb;
    v.anon_kb = s.p->info.private_mem / 1024u;
    v.threads = s.threads.count;
    v.cpus = cpus;
    /* The table last, the cached process no longer used. */
    v.ppid = procfs_shown_pid((pid_t)s.p->info.parent);
    return procfs_write_status(b, &v);
}

/* As part 2's statm, from the process's sources: size resident shared
   text lib data dt in pages; text has no source here (0). */
int procfs_other_statm(struct procfs_buffer *b)
{
    struct procfs_process *p;
    uint64_t page = procfs_page_bytes(), resident, anon_pages, shared;
    int result = row_process(&p, 0);

    if (result != 0) return result;
    resident = procfs_process_resident_pages(procfs_row_qnx_pid());
    anon_pages = p->info.private_mem / page;
    shared = resident > anon_pages ? resident - anon_pages : 0;
    return procfs_printf(b, "%llu %llu %llu 0 0 0 0\n",
        (unsigned long long)(procfs_process_vm_bytes(p->as_fd) / page),
        (unsigned long long)resident, (unsigned long long)shared);
}
