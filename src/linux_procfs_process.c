/*
 * The process source of the synthetic /proc (Phase 5 part 3): another QNX
 * process, read without its cooperation (linux_procfs_process.h).
 *
 * Descriptors: the cached process's as fd is hidden (at or above the
 * hidden base) and lives until the outermost procfs scope ends.  Every
 * other host fd here (the /proc scan, QNX cmdline, exefile and vmstat, the
 * ELF a detection reads) is opened and closed inside one transient window,
 * which takes no other lock and iterates no guest fd.
 *
 * Locks: the visible-pid cache's mutex only, a leaf: it is never held
 * across a syscall, an allocation or another lock.  The detection cache
 * and the cached process are thread-local.
 */
#include "linuxemu.h"
#include "guest_fd.h"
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
#include <time.h>
#include <unistd.h>

#define LINUXEMU_CORE_SECTION ".linuxemu.core"
#define LINUXEMU_CORE_MARKER "linuxemu-core-v1"
/* QNX tids a shown tid can name: pid + n - 1 for n in 1..QNX_TID_LIMIT. */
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
    int fd;

    if (p->linuxemu >= 0) return p->linuxemu;
    if (read_exefile(p->pid, path, sizeof(path)) != 0 ||
            stat64(path, &status) != 0) {
        /* Unknown: not a Linuxemu core as far as anyone can tell. */
        p->linuxemu = 0;
        return 0;
    }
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
    p->linuxemu = fd >= 0 ? elf_has_marker(fd) : 0;
    if (fd >= 0) close(fd);
    guest_fd_transient_end();
    if (fd < 0) return p->linuxemu;   /* not cached: may be readable later */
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
    int result = read_qnx_file(p->pid, "cmdline", &qnx, (size_t)1 << 20);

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
    if (procfs_process_is_linuxemu(p) == 1) {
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
            read_exefile(p->pid, exe, exe_size) != 0)
        exe[0] = '\0';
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
    int result;

    if (procfs_process_is_linuxemu(p) == 1) {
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
    if (read_exefile(p->pid, path, sizeof(path)) == 0) {
        copy_comm(comm, base_name(path));
        return 0;
    }
    /* No exefile (it can't be read): argv[0]'s basename. */
    result = procfs_process_argv(p, &argv, path, sizeof(path));
    if (result == 0)
        copy_comm(comm, base_name(argv.length != 0 ? argv.data : ""));
    free(argv.data);
    return result;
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

static int compare_pids(const void *a, const void *b)
{
    int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
    return x < y ? -1 : x > y;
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

/* One readdir of QNX /proc and one as open attempt per pid, inside one
   window; readable fds are closed at once.  Self is always in the set. */
static int scan_visible(int32_t **pids, size_t *count)
{
    int32_t *set = 0, self = (int32_t)getpid();
    size_t used = 0, capacity = 0, i;
    int result = 0, have_self = 0;
    struct dirent *entry;
    DIR *directory;

    guest_fd_transient_begin();
    directory = opendir("/proc");
    if (directory == 0) result = host_error();
    while (result == 0 && (entry = readdir(directory)) != 0) {
        char path[64];
        int32_t pid = entry_pid(entry->d_name);
        int fd;
        if (pid == 0) continue;
        snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        close(fd);
        if (used == capacity) {
            size_t grown_capacity = capacity == 0 ? 64 : capacity * 2;
            int32_t *grown = realloc(set, grown_capacity * sizeof(*set));
            if (grown == 0) {
                result = -ENOMEM;
                break;
            }
            set = grown;
            capacity = grown_capacity;
        }
        set[used++] = pid;
    }
    if (directory != 0) closedir(directory);
    guest_fd_transient_end();
    for (i = 0; result == 0 && i != used; ++i)
        if (set[i] == self) have_self = 1;
    if (result == 0 && !have_self) {
        int32_t *grown = realloc(set, (used + 1) * sizeof(*set));
        if (grown == 0) result = -ENOMEM;
        else {
            set = grown;
            set[used++] = self;
        }
    }
    if (result != 0) {
        free(set);
        return result;
    }
    if (set == 0) set = malloc(sizeof(*set));   /* never reached: self */
    if (set == 0) return -ENOMEM;
    qsort(set, used, sizeof(*set), compare_pids);
    *pids = set;
    *count = used;
    return 0;
}

int procfs_visible_pids(int32_t **pids, size_t *count, int fresh)
{
    int32_t *set, *copy, *old;
    uint64_t scanned;
    size_t used;
    int result;

    while (!fresh) {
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
    result = scan_visible(&set, &used);
    if (result != 0) return result;
    scanned = monotonic_ns();
    copy = malloc(used * sizeof(*copy));
    if (copy == 0) {
        free(set);
        return -ENOMEM;
    }
    memcpy(copy, set, used * sizeof(*copy));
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
    *count = used;
    return 0;
}

/* ---- thread ids ---- */

int32_t procfs_shown_tid(int32_t pid, int qnx_tid)
{
    if (qnx_tid < 1 || pid > 0x7fffffff - (qnx_tid - 1)) return 0;
    return pid + (qnx_tid - 1);
}

int procfs_qnx_tid(int32_t pid, int32_t shown)
{
    if (shown < pid || shown - pid >= QNX_TID_LIMIT) return 0;
    return (int)(shown - pid) + 1;
}
