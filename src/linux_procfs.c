#include "linuxemu.h"
#include "guest_fd.h"
#include "guest_cred.h"
#include "guest_pid.h"
#include "linux_procfs.h"
#include "linux_procfs_process.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syspage.h>
#include <unistd.h>

#define LINUX_O_ACCMODE 0x00000003u
#define LINUX_O_CREAT 0x00000040u
#define LINUX_O_EXCL 0x00000080u
#define LINUX_O_TRUNC 0x00000200u
#define LINUX_O_DIRECTORY 0x00004000u
#define LINUX_O_CLOEXEC 0x00080000u
#define LINUX_O_PATH 0x00200000u

#define LINUX_ENOENT 2
#define LINUX_ESRCH 3
#define LINUX_EBADF 9
#define LINUX_ENOMEM 12
#define LINUX_EACCES 13
#define LINUX_EEXIST 17
#define LINUX_ENOTDIR 20
#define LINUX_EISDIR 21
#define LINUX_EINVAL 22
#define LINUX_ENAMETOOLONG 36
#define LINUX_ELOOP 40

#define PROC_DEVICE 0x15u
#define SYS_DEVICE 0x16u
#define PROC_SUPER_MAGIC 0x9fa0u
#define SYSFS_MAGIC 0x62656572u

enum node_kind { NODE_MISSING, NODE_FILE, NODE_DIRECTORY, NODE_SYMLINK,
    NODE_UNDER_FILE };

int procfs_printf(struct procfs_buffer *b, const char *format, ...)
{
    va_list arguments;
    int length;

    for (;;) {
        size_t room = b->capacity - b->length;
        va_start(arguments, format);
        length = vsnprintf(b->data == 0 ? 0 : b->data + b->length, room,
            format, arguments);
        va_end(arguments);
        if (length < 0) return -LINUX_EINVAL;
        if ((size_t)length < room) {
            b->length += (size_t)length;
            return 0;
        }
        {
            size_t capacity = b->capacity == 0 ? 256 : b->capacity;
            char *grown;
            while (capacity - b->length <= (size_t)length) capacity *= 2;
            grown = realloc(b->data, capacity);
            if (grown == 0) return -LINUX_ENOMEM;
            b->data = grown;
            b->capacity = capacity;
        }
    }
}

int procfs_append(struct procfs_buffer *b, const void *data, size_t length)
{
    if (b->capacity - b->length < length) {
        size_t capacity = b->capacity == 0 ? 256 : b->capacity;
        char *grown;
        while (capacity - b->length < length) capacity *= 2;
        grown = realloc(b->data, capacity);
        if (grown == 0) return -LINUX_ENOMEM;
        b->data = grown;
        b->capacity = capacity;
    }
    memcpy(b->data + b->length, data, length);
    b->length += length;
    return 0;
}

/* The placeholder values (linux_procfs.h) of the row being checked or
   generated. */
struct row_context {
    unsigned index;
    int32_t pid, tid;       /* guest ids */
    pid_t qnx;              /* the QNX pid behind pid (0: unknown) */
    int qnx_tid;            /* another process's QNX tid behind tid */
    int fd;
};

static __thread struct row_context current;
/* Set while procfs_restore matches the path of a binding whose node no
   longer exists (a process or thread that has gone): %p and %t then take
   any number, so the descriptor survives exec and its reads are ESRCH. */
static __thread int any_number;

unsigned procfs_index(void)
{
    return current.index;
}

int32_t procfs_pid(void)
{
    return current.pid;
}

int32_t procfs_tid(void)
{
    return current.tid;
}

pid_t procfs_row_qnx_pid(void)
{
    return current.qnx;
}

int procfs_row_qnx_tid(void)
{
    return current.qnx_tid;
}

int procfs_fd_number(void)
{
    return current.fd;
}

/* The pid /proc shows for the caller: the number getpid gives guests,
   its guest pid (guest_pid.h). */
int32_t procfs_self_pid(void)
{
    return guest_pid_self();
}

int procfs_is_other(void)
{
    return procfs_pid() != procfs_self_pid();
}

/* What a row sees for a placeholder its path doesn't hold. */
static void context_default(struct row_context *context)
{
    context->index = 0;
    context->pid = procfs_self_pid();
    context->tid = guest_thread_tid();
    context->qnx = getpid();
    context->qnx_tid = 0;
    context->fd = -1;
}

static int placeholder(const char *pattern)
{
    return pattern[0] == '%' &&
        (pattern[1] == 'u' || pattern[1] == 'p' || pattern[1] == 't' ||
            pattern[1] == 'd');
}

/* A decimal number at *path as Linux's procfs names one: digits only, no
   leading zero but in "0", at most INT32_MAX.  Advances *path. */
static int parse_number(const char **path, uint32_t *value)
{
    const char *cursor = *path;
    uint32_t number = 0;

    if (*cursor < '0' || *cursor > '9') return 0;
    if (cursor[0] == '0' && cursor[1] >= '0' && cursor[1] <= '9') return 0;
    while (*cursor >= '0' && *cursor <= '9') {
        uint32_t digit = (uint32_t)(*cursor++ - '0');
        if (number > (0x7fffffffu - digit) / 10u) return 0;
        number = number * 10u + digit;
    }
    *path = cursor;
    *value = number;
    return 1;
}

/* Binds a looked-up number to placeholder kind ('u', 'p', 't' or 'd'): 0
   when no node has it.
     %d  an open fd below the hidden base, for the caller's own pid; for
         another process any number, bound as fd -1, so its fd/N rows
         exist and their generator answers EACCES (Linux refuses the
         lookup without ptrace access) rather than ENOENT;
     %p  the caller's pid or any of its guest tids, else the guest pid of
         a visible process (the table's QNX pid, then procfs_process_get;
         its main thread is the tid).  Another process's thread id is no
         %p (ENOENT);
     %t  for the caller one of its guest tids; for another process the
         guest tid of a live thread that isn't a helper
         (procfs_process_qnx_tid).
   Must run inside a scope: another pid's as file is opened once per
   scope.  Each id is translated (a table call) before the process is
   got. */
static int bind_lookup(char kind, uint32_t value, struct row_context *context)
{
    int32_t number = (int32_t)value;
    struct procfs_process *process;

    if (kind == 'u') {
        if (value >= _syspage_ptr->num_cpu) return 0;
        context->index = value;
        return 1;
    }
    if (kind == 'd') {
        if (context->pid != procfs_self_pid()) {
            /* Never one of the caller's own fds (magic_fd needs >= 0). */
            context->fd = -1;
            return 1;
        }
        if (value >= (uint32_t)guest_fd_hidden_base() ||
                fcntl((int)value, F_GETFD) == -1) return 0;
        context->fd = (int)value;
        return 1;
    }
    if (any_number) {
        if (kind == 'p') {
            context->pid = number;
            context->qnx = 0;
        }
        context->tid = number;
        context->qnx_tid = 0;
        return 1;
    }
    if (kind == 'p') {
        pid_t qnx;
        if (guest_thread_exists(number)) context->tid = number;
        else if (number == procfs_self_pid())
            context->tid = guest_thread_main_tid();
        else if ((qnx = procfs_process_qnx(number)) > 0 &&
                procfs_process_get(qnx, &process) == 0) {
            context->pid = number;
            context->tid = number;
            context->qnx = qnx;
            context->qnx_tid = 1;
        } else return 0;
        return 1;
    }
    if (context->pid == procfs_self_pid()) {
        if (!guest_thread_exists(number)) return 0;
    } else {
        debug_thread_t thread;
        char name[32];
        int qnx_tid = procfs_process_qnx_tid(context->qnx, context->pid,
            number);
        if (qnx_tid == 0 ||
                procfs_process_get(context->qnx, &process) != 0 ||
                procfs_process_thread(process, qnx_tid, &thread, name) != 0)
            return 0;
        context->qnx_tid = qnx_tid;
    }
    context->tid = number;
    return 1;
}

/* Matches path against a row's pattern, binding its placeholders into
   *context (from the defaults).  whole: path is the whole pattern, and the
   result points at the pattern's end.  Otherwise path must be a proper
   prefix ending before a '/' of the pattern, and the result points at that
   '/'.  0 when it doesn't match. */
static const char *pattern_match(const char *pattern, const char *path,
    int whole, struct row_context *context)
{
    context_default(context);
    while (*path != '\0') {
        if (placeholder(pattern)) {
            uint32_t value;
            if (!parse_number(&path, &value) ||
                    !bind_lookup(pattern[1], value, context))
                return 0;
            pattern += 2;
            continue;
        }
        if (*pattern != *path) return 0;
        ++pattern;
        ++path;
    }
    if (whole) return *pattern == '\0' ? pattern : 0;
    return *pattern == '/' ? pattern : 0;
}

static int row_present(const struct procfs_file *file,
    const struct row_context *context)
{
    current = *context;
    return file->present == 0 || file->present() != 0;
}

/* The row whose path is guest_path and that is present now, with the
   values it matched in *context; or 0. */
static const struct procfs_file *find_file_context(const char *guest_path,
    struct row_context *context)
{
    size_t i;
    for (i = 0; i != procfs_file_count; ++i) {
        const struct procfs_file *file = &procfs_files[i];
        if (pattern_match(file->path, guest_path, 1, context) != 0 &&
                row_present(file, context))
            return file;
    }
    return 0;
}

static const struct procfs_file *find_file(const char *guest_path)
{
    struct row_context context;
    return find_file_context(guest_path, &context);
}

/* The file row at guest_path (present now), under its own scope; or 0. */
static const struct procfs_file *file_row(const char *guest_path)
{
    const struct procfs_file *file;
    procfs_scope_enter();
    file = find_file(guest_path);
    procfs_scope_leave();
    return file != 0 && file->kind == PROCFS_FILE ? file : 0;
}

/* Expanding the rows below a directory, for a listing: each placeholder
   past the directory takes its listed values (%u each CPU, %t each guest
   tid or, for another process, each guest tid, %d each open fd of the
   caller), and visit sees each complete path whose row is present, with
   that row.  A nonzero visit result stops the expansion and is kept.  A %d
   deeper than the listed directory's children isn't enumerated: its fd/
   directory always exists, so visit sees that directory's path instead,
   with a null row.  %p is never expanded: the /proc listing takes its pids
   from one scan (linux_procfs_list), and no other listed directory has a
   %p below it. */
typedef int (*expansion_visitor)(const char *path,
    const struct procfs_file *file, void *context);

struct expansion {
    const struct procfs_file *file;
    struct row_context bound;
    expansion_visitor visit;
    void *context;
    int result;
    size_t directory_length;
    char text[PATH_MAX];
};

static void expand(struct expansion *e, size_t used, const char *rest);

static void expand_number(struct expansion *e, size_t used,
    const char *rest, uint32_t value)
{
    int length = snprintf(e->text + used, sizeof(e->text) - used, "%u",
        (unsigned)value);
    if (length < 0 || (size_t)length >= sizeof(e->text) - used) return;
    expand(e, used + (size_t)length, rest);
}

struct tid_step {
    struct expansion *e;
    size_t used;
    const char *rest;
};

static void expand_tid(int32_t tid, const char *name, pthread_t host,
    void *argument)
{
    struct tid_step *step = argument;
    (void)name;
    (void)host;
    if (step->e->result != 0) return;
    step->e->bound.tid = tid;
    expand_number(step->e, step->used, step->rest, (uint32_t)tid);
}

struct fd_step {
    struct expansion *e;
    size_t used;
    const char *rest;
};

static int expand_fd(int fd, void *argument)
{
    struct fd_step *step = argument;
    step->e->bound.fd = fd;
    expand_number(step->e, step->used, step->rest, (uint32_t)fd);
    return step->e->result;
}

/* e->text[0..used) is expanded; rest is the pattern still to expand. */
static void expand(struct expansion *e, size_t used, const char *rest)
{
    const char *mark = rest;
    size_t literal;

    while (*mark != '\0' && !placeholder(mark)) ++mark;
    literal = (size_t)(mark - rest);
    if (e->result != 0 || used + literal >= sizeof(e->text)) return;
    memcpy(e->text + used, rest, literal);
    used += literal;
    if (*mark == '\0') {
        e->text[used] = '\0';
        if (row_present(e->file, &e->bound))
            e->result = e->visit(e->text, e->file, e->context);
        return;
    }
    if (mark[1] == 'u') {
        unsigned k;
        for (k = 0; k != _syspage_ptr->num_cpu && e->result == 0; ++k) {
            e->bound.index = k;
            expand_number(e, used, mark + 2, k);
        }
    } else if (mark[1] == 'd') {
        struct fd_step step;
        /* e->text ends in "fd/".  Deeper than the listed directory's
           children, that always-present fd/ stands for the row. */
        if (used - 1 > e->directory_length) {
            e->text[used - 1] = '\0';
            e->result = e->visit(e->text, 0, e->context);
            return;
        }
        /* Another process's fds are never listed. */
        if (e->bound.pid != procfs_self_pid()) return;
        step.e = e;
        step.used = used;
        step.rest = mark + 2;
        guest_fd_for_each_open(expand_fd, &step);
    } else if (mark[1] == 't') {
        struct tid_step step;
        step.e = e;
        step.used = used;
        step.rest = mark + 2;
        if (e->bound.pid == procfs_self_pid())
            guest_thread_for_each(expand_tid, &step);
        else {
            /* The ids first (table calls), then each row. */
            int32_t *tids;
            int *qnx_tids;
            size_t count, k;
            if (procfs_process_tids(e->bound.qnx, e->bound.pid, &tids,
                    &qnx_tids, &count) != 0)
                return;
            for (k = 0; k != count && e->result == 0; ++k) {
                e->bound.tid = tids[k];
                e->bound.qnx_tid = qnx_tids[k];
                expand_number(e, used, mark + 2, (uint32_t)tids[k]);
            }
            free(tids);
            free(qnx_tids);
        }
    }
}

/* Visits each present path below directory (a normalised path), over all
   rows in table order; the first nonzero visit result, or 0. */
static int for_each_below(const char *directory, expansion_visitor visit,
    void *context)
{
    struct expansion e;
    size_t i, length = strlen(directory);

    if (length >= sizeof(e.text)) return 0;
    e.visit = visit;
    e.context = context;
    e.result = 0;
    e.directory_length = length;
    for (i = 0; i != procfs_file_count && e.result == 0; ++i) {
        const char *rest;
        e.file = &procfs_files[i];
        rest = pattern_match(e.file->path, directory, 0, &e.bound);
        if (rest == 0) continue;
        memcpy(e.text, directory, length);
        expand(&e, length, rest);
    }
    return e.result;
}

/* Directories that exist whatever the PPS data says (power_supply is
   empty without it); each is listed in its parent. */
static const char *const always_directories[] = {
    "/sys/class", "/sys/class/power_supply",
};
#define ALWAYS_COUNT (sizeof(always_directories) / sizeof(always_directories[0]))

static int always_directory(const char *guest_path)
{
    size_t i;
    for (i = 0; i != ALWAYS_COUNT; ++i)
        if (strcmp(always_directories[i], guest_path) == 0) return 1;
    return 0;
}

static int found_visit(const char *path, const struct procfs_file *file,
    void *context)
{
    (void)path;
    (void)file;
    (void)context;
    return 1;
}

/* Per-process directories that exist with nothing below them: fd/ with
   no open fd, as on Linux.  The listing shows them through their %d rows
   (expand). */
static const char *const always_patterns[] = {
    "/proc/%p/fd", "/proc/%p/task/%t/fd",
};

static int always_pattern(const char *guest_path)
{
    struct row_context context;
    size_t i;
    for (i = 0; i != sizeof(always_patterns) / sizeof(always_patterns[0]);
            ++i)
        if (pattern_match(always_patterns[i], guest_path, 1, &context) != 0)
            return 1;
    return 0;
}

/* A proper prefix, ending at a '/', of the path of a node that exists now,
   or an always-present directory. */
static int directory_of_files(const char *guest_path)
{
    if (always_directory(guest_path) || always_pattern(guest_path)) return 1;
    return for_each_below(guest_path, found_visit, 0);
}

static enum node_kind node_kind(const char *guest_path)
{
    char prefix[PATH_MAX];
    size_t length = strlen(guest_path), cut;
    enum node_kind kind = NODE_MISSING;
    const struct procfs_file *file;

    procfs_scope_enter();
    file = find_file(guest_path);
    if (file != 0)
        kind = file->kind == PROCFS_SYMLINK ? NODE_SYMLINK : NODE_FILE;
    else if (strcmp(guest_path, "/proc") == 0 ||
            strcmp(guest_path, "/sys") == 0 || directory_of_files(guest_path))
        kind = NODE_DIRECTORY;
    else if (length < sizeof(prefix)) {
        /* A component below a file is ENOTDIR, as on Linux. */
        for (cut = length; cut != 0; --cut) {
            if (guest_path[cut] != '/') continue;
            memcpy(prefix, guest_path, cut);
            prefix[cut] = '\0';
            if (find_file(prefix) != 0) {
                kind = NODE_UNDER_FILE;
                break;
            }
        }
    }
    procfs_scope_leave();
    return kind;
}

static int32_t node_error(enum node_kind kind)
{
    return kind == NODE_UNDER_FILE ? -LINUX_ENOTDIR : -LINUX_ENOENT;
}

static int in_sys(const char *guest_path)
{
    return strncmp(guest_path, "/sys", 4) == 0;
}

/* 64-bit FNV-1a with bit 0 forced to 1, so it is never 0. */
static uint64_t path_inode(const char *guest_path)
{
    uint64_t hash = 0xcbf29ce484222325ull;
    const unsigned char *cursor = (const unsigned char *)guest_path;
    while (*cursor != '\0') {
        hash ^= *cursor++;
        hash *= 0x100000001b3ull;
    }
    return hash | 1u;
}

/* The generated text of the row at guest_path (a file's contents, a link's
   target) appended to *buffer, which the caller frees; 0 or a negative
   Linux errno.  One scope covers the presence check and the generator (one
   PPS read). */
static int32_t generate_node(const char *guest_path,
    struct procfs_buffer *buffer)
{
    const struct procfs_file *file;
    struct row_context context;
    int32_t result;

    procfs_scope_enter();
    file = find_file_context(guest_path, &context);
    if (file == 0) result = -LINUX_ENOENT;
    else {
        current = context;
        result = file->generate(buffer);
    }
    procfs_scope_leave();
    return result;
}

int linux_procfs_symlink_target(const char *guest_path, char *out,
    size_t size)
{
    struct procfs_buffer buffer = { 0, 0, 0 };
    enum node_kind kind = node_kind(guest_path);
    int32_t result;

    if (kind != NODE_SYMLINK)
        return kind == NODE_MISSING || kind == NODE_UNDER_FILE ?
            (int)node_error(kind) : -LINUX_EINVAL;
    result = generate_node(guest_path, &buffer);
    if (result == 0 && buffer.length >= size) result = -LINUX_ENAMETOOLONG;
    if (result == 0) {
        memcpy(out, buffer.data, buffer.length);
        out[buffer.length] = '\0';
        result = (int32_t)buffer.length;
    }
    free(buffer.data);
    return (int)result;
}

int linux_procfs_magic_fd(const char *guest_path)
{
    struct row_context context;
    const struct procfs_file *file;
    int fd = -1;

    procfs_scope_enter();
    file = find_file_context(guest_path, &context);
    if (file != 0 && file->kind == PROCFS_SYMLINK && context.fd >= 0 &&
            linux_procfs_fd_link_class(context.fd) != PROCFS_FD_FOLLOW)
        fd = context.fd;
    procfs_scope_leave();
    return fd;
}

/* /proc/<n> and below: the caller's own nodes. */
static int per_process(const char *guest_path)
{
    return strncmp(guest_path, "/proc/", 6) == 0 &&
        guest_path[6] >= '0' && guest_path[6] <= '9';
}

/* The pid a /proc/<n> path names: n when it is another process, else
   (the caller's pid or one of its guest tids, or not a per-process path)
   the caller's pid. */
static int32_t path_pid(const char *guest_path)
{
    const char *cursor = guest_path + 6;
    uint32_t value;
    if (!per_process(guest_path) || !parse_number(&cursor, &value) ||
            (*cursor != '\0' && *cursor != '/') ||
            guest_thread_exists((int32_t)value))
        return procfs_self_pid();
    return (int32_t)value;
}

/* Another process's fd/ directory (/proc/<n>/fd or task/<t>/fd): it
   stats as S_IFDIR|0500, but opening it is EACCES, as Linux without
   ptrace access.  As on Linux the check is at open only: a descriptor
   already open on it (a fork child's inherited fd on its parent's fd/)
   still lists, with no entries (expand never lists another process's
   fds). */
static int other_fd_directory(const char *guest_path)
{
    size_t length = strlen(guest_path);
    return per_process(guest_path) && length >= 3 &&
        strcmp(guest_path + length - 3, "/fd") == 0 &&
        path_pid(guest_path) != procfs_self_pid();
}

static void fill_stat(const char *guest_path, enum node_kind kind,
    struct stat64 *out)
{
    int sys = in_sys(guest_path);
    int directory = kind == NODE_DIRECTORY;
    time_t boot = (time_t)SYSPAGE_ENTRY(qtime)->boot_time;

    memset(out, 0, sizeof(*out));
    out->st_dev = sys ? SYS_DEVICE : PROC_DEVICE;
    out->st_ino = path_inode(guest_path);
    out->st_mode = directory ? (S_IFDIR | 0555) : (S_IFREG | 0444);
    if (directory && per_process(guest_path)) {
        size_t length = strlen(guest_path);
        /* fd/ is private to the owner, as on Linux. */
        if (length >= 3 && strcmp(guest_path + length - 3, "/fd") == 0)
            out->st_mode = S_IFDIR | 0500;
    }
    out->st_nlink = directory ? 2 : 1;
    /* Per-process nodes belong to the process's effective ids, as on
       Linux; the caller's own are its ids. */
    if (per_process(guest_path)) {
        int32_t pid = path_pid(guest_path);
        struct procfs_process *process;
        pid_t qnx;
        uint32_t guest[4];
        if (pid == procfs_self_pid()) {
            if (guest_cred_host_mode()) {
                out->st_uid = geteuid();
                out->st_gid = getegid();
            } else {
                out->st_uid = guest_cred_self()->uid[1];
                out->st_gid = guest_cred_self()->gid[1];
            }
        } else if (guest_pid_cred(pid, guest) == 0) {
            out->st_uid = guest[1];
            out->st_gid = guest[3];
        } else if ((qnx = procfs_process_qnx(pid)) > 0 &&
                procfs_process_get(qnx, &process) == 0) {
            out->st_uid = process->info.euid;
            out->st_gid = process->info.egid;
        }
    }
    out->st_size = !directory && sys ? 4096 : 0;
    out->st_blksize = sys ? 4096 : 1024;
    out->st_atime = boot;
    out->st_mtime = boot;
    out->st_ctime = boot;
    if (kind == NODE_FILE) {
        const struct procfs_file *file = file_row(guest_path);
        if (file != 0 && file->mode != 0)
            out->st_mode = S_IFREG | (file->mode & 07777u);
    }
    if (kind == NODE_SYMLINK) {
        char target[PATH_MAX];
        int length = linux_procfs_symlink_target(guest_path, target,
            sizeof(target));
        out->st_mode = S_IFLNK | 0777;
        /* A link whose target is unavailable (exe with no image path) is
           still a link, of size 0. */
        out->st_size = length > 0 ? length : 0;
    }
}

/* One scope: another pid's as file is opened once for the whole call. */
int32_t linux_procfs_stat(const char *guest_path, struct stat64 *out)
{
    enum node_kind kind;
    int32_t result = 0;

    procfs_scope_enter();
    kind = node_kind(guest_path);
    if (kind == NODE_MISSING || kind == NODE_UNDER_FILE)
        result = node_error(kind);
    else fill_stat(guest_path, kind, out);
    procfs_scope_leave();
    return result;
}

int linux_procfs_is_directory(const char *guest_path)
{
    return node_kind(guest_path) == NODE_DIRECTORY;
}

int32_t linux_procfs_access(const char *guest_path, uint32_t mode)
{
    enum node_kind kind = node_kind(guest_path);
    if (kind == NODE_MISSING || kind == NODE_UNDER_FILE)
        return node_error(kind);
    if ((mode & 2u) != 0) {
        const struct procfs_file *file = kind == NODE_FILE ?
            file_row(guest_path) : 0;
        if (file == 0 || file->write == 0 ||
                path_pid(guest_path) != procfs_self_pid())
            return -LINUX_EACCES;
    }
    if ((mode & 1u) != 0 && kind != NODE_DIRECTORY) return -LINUX_EACCES;
    return 0;
}

int32_t linux_procfs_readlink(const char *guest_path, char *buffer,
    size_t size)
{
    char target[PATH_MAX];
    int length = linux_procfs_symlink_target(guest_path, target,
        sizeof(target));
    if (length < 0) return length;
    if ((size_t)length > size) length = (int)size;
    memcpy(buffer, target, (size_t)length);
    return length;
}

static void put_u32(unsigned char *buffer, size_t offset, uint32_t value)
{
    memcpy(buffer + offset, &value, sizeof(value));
}

int32_t linux_procfs_statfs(const char *guest_path, size_t guest_size,
    void *out)
{
    unsigned char buffer[88];
    enum node_kind kind;

    if (guest_size != 84 && guest_size != 88) return -LINUX_EINVAL;
    kind = node_kind(guest_path);
    if (kind == NODE_MISSING || kind == NODE_UNDER_FILE)
        return node_error(kind);
    /* struct statfs64: f_type, f_bsize, then the 64-bit counts (all 0),
       f_fsid (0), f_namelen, f_frsize, f_flags. */
    memset(buffer, 0, sizeof(buffer));
    put_u32(buffer, 0, in_sys(guest_path) ? SYSFS_MAGIC : PROC_SUPER_MAGIC);
    put_u32(buffer, 4, 4096u);
    put_u32(buffer, 56, 255u);
    put_u32(buffer, 60, 4096u);
    /* ST_NOSUID | ST_NODEV | ST_NOEXEC | ST_RELATIME (0x1000; 0x400 is
       ST_NOATIME): the mount options Linux gives proc and sysfs. */
    put_u32(buffer, 64, 0x2u | 0x4u | 0x8u | 0x1000u);
    memcpy(out, buffer, guest_size);
    return 0;
}

/* The object's data: is-directory, is-symlink (always with path_only),
   opened with O_PATH (no reads, no listing), the Linux access mode it was
   opened with (0 read, 1 write, 2 both), the directory listing (names is
   one block of records, a d_type byte then the NUL-terminated name, built
   at open) with its read position (name_offset is where the cursor's
   record starts), the inode of ".." and the guest path.  A node of another
   process also keeps that process's QNX start time from when it was
   bound (bound_start, else 0) and its QNX pid (bound_qnx), so a read
   after the process has gone and its pid (guest or QNX) has been reused
   is ESRCH instead of the new process's text.  A binding whose process
   was already gone (an exec restore) gets BOUND_GONE: always ESRCH. */
#define BOUND_GONE (~(uint64_t)0)
struct procfs_data {
    int directory;
    int symlink;
    int path_only;
    int access;
    char *names;
    size_t count, cursor, name_offset;
    uint64_t parent_inode;
    int32_t bound_pid;
    pid_t bound_qnx;
    uint64_t bound_start;
    char path[];
};

struct list_context {
    const char *directory;
    size_t prefix_length;
    char *block;
    size_t used, capacity, total;
    int failed;
};

/* Adds the first component of path below the listed directory, unless
   it is already there.  path must start with directory and a '/'. */
static void list_add(struct list_context *list, const char *path,
    unsigned char type)
{
    const char *child = path + list->prefix_length + 1, *cursor;
    size_t length = strcspn(child, "/"), seen;

    if (list->failed) return;
    if (child[length] == '/') type = LINUX_DT_DIR;
    for (cursor = list->block, seen = 0; seen != list->total; ++seen) {
        if (strlen(cursor + 1) == length &&
                strncmp(cursor + 1, child, length) == 0)
            return;
        cursor += strlen(cursor + 1) + 2;
    }
    if (list->capacity - list->used < length + 2) {
        size_t capacity = list->capacity * 2 + length + 2;
        char *grown = realloc(list->block, capacity);
        if (grown == 0) {
            list->failed = 1;
            return;
        }
        list->block = grown;
        list->capacity = capacity;
    }
    list->block[list->used] = (char)type;
    memcpy(list->block + list->used + 1, child, length);
    list->block[list->used + 1 + length] = '\0';
    list->used += length + 2;
    ++list->total;
}

static int under_directory(const struct list_context *list, const char *path)
{
    return strncmp(path, list->directory, list->prefix_length) == 0 &&
        path[list->prefix_length] == '/';
}

/* A row's d_type comes from the row the expansion matched (a null row is
   an fd/ directory); list_add makes a deeper path's child a directory. */
static int list_visit(const char *path, const struct procfs_file *file,
    void *context)
{
    list_add(context, path, file == 0 ? LINUX_DT_DIR :
        file->kind == PROCFS_SYMLINK ? LINUX_DT_LNK : LINUX_DT_REG);
    return 0;
}

static int compare_ids(const void *a, const void *b)
{
    int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
    return x < y ? -1 : x > y;
}

/* Appends one record (DT_DIR, the decimal pid) without list_add's
   duplicate check: the scan's pids are distinct and no static entry is a
   number. */
static void list_add_pid(struct list_context *list, int32_t pid)
{
    char name[16];
    int length = snprintf(name, sizeof(name), "%d", (int)pid);

    if (list->failed || length <= 0) return;
    if (list->capacity - list->used < (size_t)length + 2) {
        size_t capacity = list->capacity * 2 + (size_t)length + 2;
        char *grown = realloc(list->block, capacity);
        if (grown == 0) {
            list->failed = 1;
            return;
        }
        list->block = grown;
        list->capacity = capacity;
    }
    list->block[list->used] = (char)LINUX_DT_DIR;
    memcpy(list->block + list->used + 1, name, (size_t)length + 1);
    list->used += (size_t)length + 2;
    ++list->total;
}

/* Entries of a directory: ".", "..", then each distinct child name in
   table order (each with its d_type byte), and for /proc one entry per
   visible process, its guest pid (created on first sight for a native
   one; one gone meanwhile is left out), ascending, from one fresh scan.  The whole call is one
   scope, so presence is checked once per row and another pid's as file is
   opened once. */
int linux_procfs_list(const char *guest_path, char **names, size_t *count)
{
    enum node_kind kind;
    size_t i;
    struct list_context list;
    int result = 0;

    procfs_scope_enter();
    kind = node_kind(guest_path);
    if (kind != NODE_DIRECTORY) {
        procfs_scope_leave();
        return kind == NODE_MISSING || kind == NODE_UNDER_FILE ?
            (int)node_error(kind) : -LINUX_ENOTDIR;
    }
    list.capacity = 256;
    list.block = malloc(list.capacity);
    if (list.block == 0) {
        procfs_scope_leave();
        return -LINUX_ENOMEM;
    }
    memcpy(list.block, "\x04.\0\x04..\0", 7);
    list.directory = guest_path;
    list.prefix_length = strlen(guest_path);
    list.used = 7;
    list.total = 2;
    list.failed = 0;
    for_each_below(guest_path, list_visit, &list);
    for (i = 0; i != ALWAYS_COUNT; ++i)
        if (under_directory(&list, always_directories[i]))
            list_add(&list, always_directories[i], LINUX_DT_DIR);
    if (strcmp(guest_path, "/proc") == 0) {
        int32_t *pids;
        uint64_t *starts;
        size_t pid_count;
        result = procfs_visible_pids(&pids, &starts, &pid_count, 1);
        if (result == 0) {
            size_t shown = 0;
            /* No cached process is in use here: table calls are safe.
               The scan's start times spare the table a read per pid. */
            for (i = 0; i != pid_count; ++i) {
                int32_t id = procfs_shown_pid_started(pids[i], starts[i]);
                if (id > 0) pids[shown++] = id;
            }
            qsort(pids, shown, sizeof(*pids), compare_ids);
            for (i = 0; i != shown; ++i) list_add_pid(&list, pids[i]);
            free(pids);
            free(starts);
        }
    }
    procfs_scope_leave();
    if (result == 0 && list.failed) result = -LINUX_ENOMEM;
    if (result != 0) {
        free(list.block);
        return result;
    }
    *names = list.block;
    *count = list.total;
    return 0;
}

static int32_t host_error(void)
{
    return -(int32_t)linux_errno_number(errno);
}

/* Generates the file's text and replaces the shm contents with it. */
static int32_t regenerate(const char *path, int fd)
{
    struct procfs_buffer buffer = { 0, 0, 0 };
    size_t written = 0;
    int32_t result = generate_node(path, &buffer);

    if (result == 0 && ftruncate(fd, 0) != 0) result = host_error();
    while (result == 0 && written != buffer.length) {
        ssize_t count = pwrite(fd, buffer.data + written,
            buffer.length - written, (off_t)written);
        if (count < 0) {
            if (errno == EINTR) continue;
            result = host_error();
        } else written += (size_t)count;
    }
    free(buffer.data);
    return result;
}

/* regenerate for a read of a bound descriptor (a read at offset 0):
   bindings are live, so a /proc/<n> node that no longer exists (its
   process or thread has gone), or whose pid now names another process
   (its start time differs), is ESRCH, as Linux's reads of a dead task's
   files.  One scope: the pid's as file is opened once. */
static int32_t regenerate_binding(const struct procfs_data *data, int fd)
{
    int32_t result;
    procfs_scope_enter();
    if (data->bound_start != 0 &&
            (data->bound_start == BOUND_GONE ||
                procfs_process_start_time(data->bound_qnx) !=
                    data->bound_start))
        result = -LINUX_ESRCH;
    else {
        result = regenerate(data->path, fd);
        if (result == -LINUX_ENOENT && per_process(data->path))
            result = -LINUX_ESRCH;
    }
    procfs_scope_leave();
    return result;
}

static int32_t procfs_read(struct guest_fd_object *object, int fd,
    void *buffer, size_t length)
{
    struct procfs_data *data = guest_fd_object_data(object);
    off_t position;
    ssize_t count;

    if (data->path_only || data->access == 1) return -LINUX_EBADF;
    if (data->directory) return -LINUX_EISDIR;
    position = lseek(fd, 0, SEEK_CUR);
    if (position < 0) return host_error();
    if (position == 0) {
        int32_t result = regenerate_binding(data, fd);
        if (result != 0) return result;
    }
    count = read(fd, buffer, length);
    return count < 0 ? host_error() : (int32_t)count;
}

/* Only a writable row's file opens for writing; the write goes to its
   row, with the values its path matched.  Another process's files are
   never written (EACCES, as Linux without ptrace access); a node that has
   gone is ESRCH. */
static int32_t procfs_write(struct guest_fd_object *object, int fd,
    const void *buffer, size_t length)
{
    struct procfs_data *data = guest_fd_object_data(object);
    const struct procfs_file *file;
    struct row_context context;
    int32_t result;

    (void)fd;
    if (data->path_only || data->directory || data->access == 0)
        return -LINUX_EBADF;
    procfs_scope_enter();
    file = find_file_context(data->path, &context);
    if (file == 0)
        result = per_process(data->path) ? -LINUX_ESRCH : -LINUX_ENOENT;
    else if (context.pid != procfs_self_pid()) result = -LINUX_EACCES;
    else if (file->write == 0) result = -LINUX_EBADF;
    else {
        current = context;
        result = file->write(buffer, length);
    }
    procfs_scope_leave();
    return result;
}

static int procfs_get_status(struct guest_fd_object *object, int fd)
{
    struct procfs_data *data = guest_fd_object_data(object);
    int flags = fcntl(fd, F_GETFL);
    int access = data->access == 2 ? O_RDWR :
        data->access == 1 ? O_WRONLY : O_RDONLY;
    return flags < 0 ? flags : (flags & ~O_ACCMODE) | access;
}

static void procfs_release(struct guest_fd_object *object)
{
    struct procfs_data *data = guest_fd_object_data(object);
    free(data->names);
}

/* Exec record body, like a path's: no hidden fd, then the hex guest path.
   An O_PATH object's path is preceded by PATH_ONLY_MARK, one opened for
   writing by WRITE_ONLY_MARK or READ_WRITE_MARK (a guest procfs path
   always starts with '/').  The shm fd itself survives exec;
   procfs_restore re-attaches the object. */
#define PATH_ONLY_MARK '\001'
#define WRITE_ONLY_MARK '\002'
#define READ_WRITE_MARK '\003'

static int procfs_serialize(struct guest_fd_object *object, int fd,
    char *buffer, size_t size)
{
    static const char digits[] = "0123456789abcdef";
    struct procfs_data *data = guest_fd_object_data(object);
    char mark_byte = data->path_only ? PATH_ONLY_MARK :
        data->access == 1 ? WRITE_ONLY_MARK :
        data->access == 2 ? READ_WRITE_MARK : '\0';
    size_t mark = mark_byte != '\0' ? 1 : 0;
    size_t length = mark + strlen(data->path), i;
    (void)fd;
    if (size < 3 + 2 * length + 1) return -1;
    memcpy(buffer, "-1:", 3);
    for (i = 0; i != length; ++i) {
        unsigned char byte = i < mark ? (unsigned char)mark_byte :
            (unsigned char)data->path[i - mark];
        buffer[3 + 2 * i] = digits[byte >> 4];
        buffer[3 + 2 * i + 1] = digits[byte & 15];
    }
    buffer[3 + 2 * length] = '\0';
    return (int)(3 + 2 * length);
}

static const struct guest_fd_ops procfs_ops = {
    procfs_read, procfs_write, 0, procfs_get_status, 0, procfs_release,
    procfs_serialize, 0, 0
};

/* The inode a directory's ".." reports: a synthetic parent's own, or for
   /proc and /sys the rootfs "/", through the resolver. */
static uint64_t parent_inode(const char *guest_path)
{
    char parent[PATH_MAX], host_path[PATH_MAX];
    const char *slash = strrchr(guest_path, '/');
    size_t length = (size_t)(slash - guest_path);
    struct stat64 status;

    if (length != 0) {
        memcpy(parent, guest_path, length);
        parent[length] = '\0';
        return path_inode(parent);
    }
    if (guest_path_resolve("/", 0, host_path, sizeof(host_path)) == 0 &&
            stat64(host_path, &status) == 0)
        return (uint64_t)status.st_ino;
    return path_inode("/");
}

/* Wraps fd (the shm backing, already admitted) in an object for the node
   (of kind NODE_FILE, NODE_DIRECTORY or NODE_SYMLINK) at guest_path,
   building a directory's listing unless path_only.  0, or a negative Linux
   errno with fd left to the caller. */
static int32_t attach_object(int fd, const char *guest_path,
    enum node_kind kind, int path_only, int access)
{
    int directory = kind == NODE_DIRECTORY;
    size_t path_length = strlen(guest_path);
    struct guest_fd_object *object = guest_fd_object_new(GUEST_FD_PROCFS,
        &procfs_ops, fd, sizeof(struct procfs_data) + path_length + 1);
    struct procfs_data *data;
    int32_t result = 0;

    if (object == 0) return host_error();
    data = guest_fd_object_data(object);
    data->directory = directory;
    data->symlink = kind == NODE_SYMLINK;
    data->path_only = path_only;
    data->access = access;
    memcpy(data->path, guest_path, path_length + 1);
    data->bound_pid = path_pid(guest_path);
    data->bound_qnx = getpid();
    data->bound_start = 0;
    if (data->bound_pid != procfs_self_pid()) {
        /* One scope: the id translated first (its start-time read fills
           the empty cache), then the process got from that cache. */
        procfs_scope_enter();
        data->bound_qnx = procfs_process_qnx(data->bound_pid);
        if (data->bound_qnx > 0)
            data->bound_start = procfs_process_start_time(data->bound_qnx);
        procfs_scope_leave();
        if (data->bound_start == 0) data->bound_start = BOUND_GONE;
    }
    if (directory && !path_only) {
        result = linux_procfs_list(guest_path, &data->names, &data->count);
        /* A per-process directory that has gone (an exec restore of a
           binding to a process or thread that ended) lists only "." and
           "..". */
        if ((result == -LINUX_ENOENT || result == -LINUX_ENOTDIR) &&
                per_process(guest_path)) {
            data->names = malloc(7);
            if (data->names == 0) result = -LINUX_ENOMEM;
            else {
                memcpy(data->names, "\x04.\0\x04..\0", 7);
                data->count = 2;
                result = 0;
            }
        }
        data->parent_inode = parent_inode(guest_path);
    }
    if (result == 0 && guest_fd_attach(fd, object) != 0) result = host_error();
    guest_fd_put(object);
    return result;
}

/* Exec restore: the shm fd survived with its text; the record gives the
   guest path.  A file keeps its last text until a read at offset 0.  A
   per-process node that no longer exists (its process or thread has gone)
   is re-attached by matching %p and %t as any number: the binding
   survives, and its reads are ESRCH. */
static int procfs_restore(int fd, int hidden_fd, int second_hidden_fd,
    const char *guest_path)
{
    int path_only = guest_path[0] == PATH_ONLY_MARK;
    int access = guest_path[0] == WRITE_ONLY_MARK ? 1 :
        guest_path[0] == READ_WRITE_MARK ? 2 : 0;
    const char *path = guest_path + (path_only || access != 0 ? 1 : 0);
    enum node_kind kind = node_kind(path);
    int vanished = kind == NODE_MISSING && per_process(path);
    const struct procfs_file *file = 0;
    (void)hidden_fd;
    (void)second_hidden_fd;
    if (vanished) {
        any_number = 1;
        kind = node_kind(path);
    }
    if (access != 0 && kind == NODE_FILE) file = file_row(path);
    any_number = 0;
    if (kind == NODE_MISSING || kind == NODE_UNDER_FILE ||
            (kind == NODE_SYMLINK && !path_only)) return -1;
    if (access != 0 && (file == 0 || file->write == 0)) return -1;
    return attach_object(fd, path, kind, path_only, access) == 0 ? 0 : -1;
}

int linux_procfs_directory_entry(struct guest_fd_object *object,
    uint64_t *inode, const char **name, int64_t *offset,
    unsigned char *type)
{
    struct procfs_data *data = guest_fd_object_data(object);
    const char *cursor;
    char child[PATH_MAX];

    if (data->path_only) {
        errno = EBADF;
        return -1;
    }
    if (!data->directory) {
        errno = ENOTDIR;
        return -1;
    }
    if (data->cursor >= data->count) return 0;
    cursor = data->names + data->name_offset;
    *type = (unsigned char)cursor[0];
    ++cursor;
    if (data->cursor == 0) *inode = path_inode(data->path);
    else if (data->cursor == 1) *inode = data->parent_inode;
    else {
        if ((size_t)snprintf(child, sizeof(child), "%s/%s", data->path,
                cursor) >= sizeof(child)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        *inode = path_inode(child);
    }
    *name = cursor;
    *offset = (int64_t)data->cursor + 1;
    return 1;
}

void linux_procfs_directory_advance(struct guest_fd_object *object)
{
    struct procfs_data *data = guest_fd_object_data(object);
    if (data->cursor >= data->count) return;
    data->name_offset += strlen(data->names + data->name_offset + 1) + 2;
    ++data->cursor;
}

/* lseek on a directory: SEEK_SET moves the cursor to entry offset (past
   the end is the end), offset 0 also rebuilds the listing; SEEK_CUR 0
   reports the cursor; anything else is EINVAL. */
int linux_procfs_directory_seek(struct guest_fd_object *object,
    int64_t offset, int whence, int64_t *result)
{
    struct procfs_data *data = guest_fd_object_data(object);
    size_t target, i, position = 0, fresh_count = 0;
    char *fresh = 0, *old = 0;
    int32_t status;

    if (data->path_only) {
        errno = EBADF;
        return -1;
    }
    if (!data->directory) {
        errno = ENOTDIR;
        return -1;
    }
    if (whence == SEEK_CUR && offset == 0) {
        guest_fd_object_position_lock(object);
        *result = (int64_t)data->cursor;
        guest_fd_object_position_unlock(object);
        return 0;
    }
    if (whence != SEEK_SET || offset < 0) {
        errno = EINVAL;
        return -1;
    }
    /* The new listing is built before the position lock is taken, so no
       other lock is held with it. */
    if (offset == 0) {
        status = linux_procfs_list(data->path, &fresh, &fresh_count);
        if (status != 0) {
            errno = status == -LINUX_ENOMEM ? ENOMEM : ENOENT;
            return -1;
        }
    }
    guest_fd_object_position_lock(object);
    if (fresh != 0) {
        old = data->names;
        data->names = fresh;
        data->count = fresh_count;
    }
    target = (uint64_t)offset > data->count ? data->count : (size_t)offset;
    for (i = 0; i != target; ++i)
        position += strlen(data->names + position + 1) + 2;
    data->cursor = target;
    data->name_offset = position;
    guest_fd_object_position_unlock(object);
    free(old);
    *result = (int64_t)target;
    return 0;
}

int linux_procfs_object_host_path(struct guest_fd_object *object,
    char *host_path, size_t size)
{
    struct procfs_data *data = guest_fd_object_data(object);
    int length = snprintf(host_path, size, "%s%s", guest_path_root(),
        data->path);
    if (length < 0 || (size_t)length >= size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

static int32_t open_in_scope(const char *guest_path, uint32_t linux_flags,
    int host_flags);

/* One scope: another pid's as file is opened once for the whole call. */
int32_t linux_procfs_open(const char *guest_path, uint32_t linux_flags,
    int host_flags)
{
    int32_t result;
    procfs_scope_enter();
    result = open_in_scope(guest_path, linux_flags, host_flags);
    procfs_scope_leave();
    return result;
}

static int32_t open_in_scope(const char *guest_path, uint32_t linux_flags,
    int host_flags)
{
    enum node_kind kind = node_kind(guest_path);
    int path_only = (linux_flags & LINUX_O_PATH) != 0;
    uint32_t access_mode;
    int fd, access = 0;
    int32_t result;

    (void)host_flags;
    /* O_PATH, as Linux: every flag but O_CLOEXEC and O_DIRECTORY is
       ignored.  O_NOFOLLOW was applied by the lookup: a link reaches here
       only as a leaf it didn't follow. */
    if (path_only) linux_flags &= LINUX_O_PATH | LINUX_O_CLOEXEC |
        LINUX_O_DIRECTORY;
    access_mode = linux_flags & LINUX_O_ACCMODE;
    if (kind == NODE_MISSING || kind == NODE_UNDER_FILE) {
        /* Creating in a procfs directory is refused; a missing parent is
           still ENOENT. */
        if (kind == NODE_MISSING && (linux_flags & LINUX_O_CREAT) != 0) {
            const char *slash = strrchr(guest_path, '/');
            char parent[PATH_MAX];
            size_t parent_length = (size_t)(slash - guest_path);
            if (parent_length < sizeof(parent)) {
                memcpy(parent, guest_path, parent_length);
                parent[parent_length] = '\0';
                if (node_kind(parent) == NODE_DIRECTORY)
                    return -LINUX_EACCES;
            }
        }
        return node_error(kind);
    }
    if (kind == NODE_SYMLINK) {
        /* O_PATH|O_NOFOLLOW opens the link itself, as Linux does. */
        if ((linux_flags & LINUX_O_DIRECTORY) != 0) return -LINUX_ENOTDIR;
        if (!path_only)
            return (linux_flags & LINUX_O_CREAT) != 0 ? -LINUX_EEXIST :
                -LINUX_ELOOP;
    } else if (kind == NODE_DIRECTORY) {
        if (access_mode != 0 || (linux_flags & LINUX_O_CREAT) != 0)
            return -LINUX_EISDIR;
        if (!path_only && other_fd_directory(guest_path))
            return -LINUX_EACCES;
    } else if (!path_only) {
        const struct procfs_file *file = file_row(guest_path);
        /* Another process's writable files are read-only to the caller
           (EACCES on a write open, as Linux without ptrace access). */
        if (file != 0 && file->write != 0 && path_pid(guest_path) ==
                procfs_self_pid()) {
            /* A writable file exists: O_CREAT|O_EXCL is EEXIST, and plain
               O_CREAT or O_TRUNC (a shell's "> file") change nothing. */
            if ((linux_flags & (LINUX_O_CREAT | LINUX_O_EXCL)) ==
                    (LINUX_O_CREAT | LINUX_O_EXCL))
                return -LINUX_EEXIST;
            access = access_mode == 1 ? 1 : access_mode == 0 ? 0 : 2;
        } else if (access_mode != 0 ||
                (linux_flags & (LINUX_O_CREAT | LINUX_O_TRUNC)) != 0)
            return -LINUX_EACCES;
        if ((linux_flags & LINUX_O_DIRECTORY) != 0) return -LINUX_ENOTDIR;
    } else if ((linux_flags & LINUX_O_DIRECTORY) != 0)
        return -LINUX_ENOTDIR;
    fd = guest_fd_admit(guest_fd_unnamed_shm("/linuxemu-procfs-", 0));
    if (fd < 0) return host_error();
    result = kind == NODE_DIRECTORY || path_only || access == 1 ? 0 :
        regenerate(guest_path, fd);
    if (result == 0)
        result = attach_object(fd, guest_path, kind, path_only, access);
    if (result == 0 && lseek(fd, 0, SEEK_SET) != 0) result = host_error();
    /* shm_open leaves FD_CLOEXEC set (and QNX's F_SETFD returns the old
       flags, not 0), so set or clear it as the guest asked. */
    if (result == 0 && fcntl(fd, F_SETFD,
            (linux_flags & LINUX_O_CLOEXEC) != 0 ? FD_CLOEXEC : 0) < 0)
        result = host_error();
    if (result != 0) {
        guest_fd_clear(fd);
        close(fd);
        return result;
    }
    return fd;
}

/* The referenced procfs object on fd, or 0. */
static struct guest_fd_object *procfs_object(int fd)
{
    struct guest_fd_object *object;
    if (!guest_fd_is_typed(fd)) return 0;
    object = guest_fd_acquire(fd);
    if (object != 0 && guest_fd_object_type(object) != GUEST_FD_PROCFS) {
        guest_fd_put(object);
        object = 0;
    }
    return object;
}

int linux_procfs_fstat(int fd, struct stat64 *out)
{
    struct guest_fd_object *object = procfs_object(fd);
    struct procfs_data *data;
    if (object == 0) return 0;
    data = guest_fd_object_data(object);
    procfs_scope_enter();
    fill_stat(data->path, data->directory ? NODE_DIRECTORY :
        data->symlink ? NODE_SYMLINK : NODE_FILE, out);
    procfs_scope_leave();
    guest_fd_put(object);
    return 1;
}

int linux_procfs_path_only(int fd)
{
    struct guest_fd_object *object = procfs_object(fd);
    struct procfs_data *data;
    int path_only;
    if (object == 0) return 0;
    data = guest_fd_object_data(object);
    path_only = data->path_only || data->access == 1;
    guest_fd_put(object);
    return path_only;
}

int32_t linux_procfs_refresh(int fd)
{
    struct guest_fd_object *object = procfs_object(fd);
    struct procfs_data *data;
    int32_t result = 0;
    if (object == 0) return 0;
    data = guest_fd_object_data(object);
    if (!data->directory && !data->path_only && data->access != 1)
        result = regenerate_binding(data, fd);
    guest_fd_put(object);
    return result;
}

/* A procfs fd that survives exec is restored by procfs_restore. */
void linux_procfs_register(void)
{
    guest_fd_register_restore(GUEST_FD_PROCFS, procfs_restore);
}
