#include "linuxemu.h"
#include "guest_fd.h"
#include "linux_procfs.h"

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
#define LINUX_O_TRUNC 0x00000200u
#define LINUX_O_DIRECTORY 0x00004000u
#define LINUX_O_CLOEXEC 0x00080000u
#define LINUX_O_PATH 0x00200000u

#define LINUX_ENOENT 2
#define LINUX_EBADF 9
#define LINUX_ENOMEM 12
#define LINUX_EACCES 13
#define LINUX_ENOTDIR 20
#define LINUX_EISDIR 21
#define LINUX_EINVAL 22
#define LINUX_ENAMETOOLONG 36

#define PROC_DEVICE 0x15u
#define SYS_DEVICE 0x16u
#define PROC_SUPER_MAGIC 0x9fa0u
#define SYSFS_MAGIC 0x62656572u

enum node_kind { NODE_MISSING, NODE_FILE, NODE_DIRECTORY, NODE_UNDER_FILE };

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

static __thread unsigned current_index;

unsigned procfs_index(void)
{
    return current_index;
}

/* A table row's path for CPU k: the "%u" row expands for k < num_cpu, any
   other row is its own single path. */
typedef int (*path_visitor)(const struct procfs_file *file, unsigned k,
    const char *path, void *context);

static int for_each_path(path_visitor visit, void *context)
{
    size_t i;
    for (i = 0; i != procfs_file_count; ++i) {
        const struct procfs_file *file = &procfs_files[i];
        const char *mark = strstr(file->path, "%u");
        unsigned k, count = mark ? _syspage_ptr->num_cpu : 1;
        for (k = 0; k != count; ++k) {
            char expanded[PATH_MAX];
            const char *path = file->path;
            int result;
            if (mark) {
                snprintf(expanded, sizeof(expanded), "%.*s%u%s",
                    (int)(mark - file->path), file->path, k, mark + 2);
                path = expanded;
            }
            result = visit(file, k, path, context);
            if (result != 0) return result;
        }
    }
    return 0;
}

static int row_present(const struct procfs_file *file, unsigned k)
{
    current_index = k;
    return file->present == 0 || file->present() != 0;
}

struct find_context {
    const char *wanted;
    const struct procfs_file *file;
    unsigned index;
};

static int find_visit(const struct procfs_file *file, unsigned k,
    const char *path, void *context)
{
    struct find_context *find = context;
    if (strcmp(path, find->wanted) != 0 || !row_present(file, k)) return 0;
    find->file = file;
    find->index = k;
    return 1;
}

static const struct procfs_file *find_file_index(const char *guest_path,
    unsigned *index)
{
    struct find_context find = { guest_path, 0, 0 };
    for_each_path(find_visit, &find);
    if (index != 0) *index = find.index;
    return find.file;
}

static const struct procfs_file *find_file(const char *guest_path)
{
    return find_file_index(guest_path, 0);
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

struct prefix_context {
    const char *directory;
    size_t length;
};

static int prefix_visit(const struct procfs_file *file, unsigned k,
    const char *path, void *context)
{
    struct prefix_context *prefix = context;
    if (strncmp(path, prefix->directory, prefix->length) != 0 ||
            path[prefix->length] != '/')
        return 0;
    return row_present(file, k);
}

/* A proper prefix of the path of a file that exists now, ending at a '/',
   or an always-present directory. */
static int directory_of_files(const char *guest_path)
{
    struct prefix_context prefix = { guest_path, strlen(guest_path) };
    if (always_directory(guest_path)) return 1;
    return for_each_path(prefix_visit, &prefix);
}

static enum node_kind node_kind(const char *guest_path)
{
    char prefix[PATH_MAX];
    size_t length = strlen(guest_path), cut;
    enum node_kind kind = NODE_MISSING;

    procfs_scope_enter();
    if (find_file(guest_path) != 0) kind = NODE_FILE;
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

static void fill_stat(const char *guest_path, int directory,
    struct stat64 *out)
{
    int sys = in_sys(guest_path);
    time_t boot = (time_t)SYSPAGE_ENTRY(qtime)->boot_time;

    memset(out, 0, sizeof(*out));
    out->st_dev = sys ? SYS_DEVICE : PROC_DEVICE;
    out->st_ino = path_inode(guest_path);
    out->st_mode = directory ? (S_IFDIR | 0555) : (S_IFREG | 0444);
    out->st_nlink = directory ? 2 : 1;
    out->st_uid = 0;
    out->st_gid = 0;
    out->st_size = !directory && sys ? 4096 : 0;
    out->st_blksize = sys ? 4096 : 1024;
    out->st_atime = boot;
    out->st_mtime = boot;
    out->st_ctime = boot;
}

int32_t linux_procfs_stat(const char *guest_path, struct stat64 *out)
{
    enum node_kind kind = node_kind(guest_path);
    if (kind != NODE_FILE && kind != NODE_DIRECTORY) return node_error(kind);
    fill_stat(guest_path, kind == NODE_DIRECTORY, out);
    return 0;
}

int linux_procfs_is_directory(const char *guest_path)
{
    return node_kind(guest_path) == NODE_DIRECTORY;
}

int32_t linux_procfs_access(const char *guest_path, uint32_t mode)
{
    enum node_kind kind = node_kind(guest_path);
    if (kind != NODE_FILE && kind != NODE_DIRECTORY) return node_error(kind);
    if ((mode & 2u) != 0) return -LINUX_EACCES;
    if ((mode & 1u) != 0 && kind == NODE_FILE) return -LINUX_EACCES;
    return 0;
}

int32_t linux_procfs_readlink(const char *guest_path, char *buffer,
    size_t size)
{
    enum node_kind kind = node_kind(guest_path);
    (void)buffer;
    (void)size;
    if (kind != NODE_FILE && kind != NODE_DIRECTORY) return node_error(kind);
    return -LINUX_EINVAL;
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
    if (kind != NODE_FILE && kind != NODE_DIRECTORY) return node_error(kind);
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

/* The object's data: is-directory, opened with O_PATH (no reads, no
   listing), the directory listing (names is one block of NUL-separated
   names, built at open) with its read position, the inode of ".." and the
   guest path. */
struct procfs_data {
    int directory;
    int path_only;
    char *names;
    size_t count, cursor;
    uint64_t parent_inode;
    char path[];
};

struct list_context {
    const char *directory;
    size_t prefix_length;
    char *block;
    size_t used, total;
};

/* Adds the first component of path below the listed directory, unless
   it is already there.  path must start with directory and a '/'. */
static void list_add(struct list_context *list, const char *path)
{
    const char *child = path + list->prefix_length + 1, *cursor;
    size_t length = strcspn(child, "/"), seen;

    for (cursor = list->block, seen = 0; seen != list->total; ++seen) {
        if (strlen(cursor) == length && strncmp(cursor, child, length) == 0)
            return;
        cursor += strlen(cursor) + 1;
    }
    memcpy(list->block + list->used, child, length);
    list->block[list->used + length] = '\0';
    list->used += length + 1;
    ++list->total;
}

static int under_directory(const struct list_context *list, const char *path)
{
    return strncmp(path, list->directory, list->prefix_length) == 0 &&
        path[list->prefix_length] == '/';
}

static int list_visit(const struct procfs_file *file, unsigned k,
    const char *path, void *context)
{
    struct list_context *list = context;
    if (under_directory(list, path) && row_present(file, k))
        list_add(list, path);
    return 0;
}

/* Entries of a directory: ".", "..", then each distinct child name in
   table order.  Presence is checked once per row under one scope. */
int linux_procfs_list(const char *guest_path, char **names, size_t *count)
{
    enum node_kind kind = node_kind(guest_path);
    size_t i, capacity = 5;
    struct list_context list;

    if (kind != NODE_DIRECTORY)
        return kind == NODE_FILE ? -LINUX_ENOTDIR : (int)node_error(kind);
    for (i = 0; i != procfs_file_count; ++i)
        capacity += (strlen(procfs_files[i].path) + 12) *
            (strstr(procfs_files[i].path, "%u") ?
                _syspage_ptr->num_cpu : 1u);
    for (i = 0; i != ALWAYS_COUNT; ++i)
        capacity += strlen(always_directories[i]) + 1;
    list.block = malloc(capacity);
    if (list.block == 0) return -LINUX_ENOMEM;
    memcpy(list.block, ".\0..\0", 5);
    list.directory = guest_path;
    list.prefix_length = strlen(guest_path);
    list.used = 5;
    list.total = 2;
    procfs_scope_enter();
    for_each_path(list_visit, &list);
    procfs_scope_leave();
    for (i = 0; i != ALWAYS_COUNT; ++i)
        if (under_directory(&list, always_directories[i]))
            list_add(&list, always_directories[i]);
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
    const struct procfs_file *file;
    struct procfs_buffer buffer = { 0, 0, 0 };
    size_t written = 0;
    unsigned index;
    int32_t result;

    /* One scope for the presence check and the generator: one PPS read. */
    procfs_scope_enter();
    file = find_file_index(path, &index);
    if (file == 0) {
        procfs_scope_leave();
        return -LINUX_ENOENT;
    }
    current_index = index;
    result = file->generate(&buffer);
    procfs_scope_leave();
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

static int32_t procfs_read(struct guest_fd_object *object, int fd,
    void *buffer, size_t length)
{
    struct procfs_data *data = guest_fd_object_data(object);
    off_t position;
    ssize_t count;

    if (data->path_only) return -LINUX_EBADF;
    if (data->directory) return -LINUX_EISDIR;
    position = lseek(fd, 0, SEEK_CUR);
    if (position < 0) return host_error();
    if (position == 0) {
        int32_t result = regenerate(data->path, fd);
        if (result != 0) return result;
    }
    count = read(fd, buffer, length);
    return count < 0 ? host_error() : (int32_t)count;
}

/* Opened for reading only, as Linux opens procfs files. */
static int32_t procfs_write(struct guest_fd_object *object, int fd,
    const void *buffer, size_t length)
{
    (void)object;
    (void)fd;
    (void)buffer;
    (void)length;
    return -LINUX_EBADF;
}

static int procfs_get_status(struct guest_fd_object *object, int fd)
{
    int flags = fcntl(fd, F_GETFL);
    (void)object;
    return flags < 0 ? flags : (flags & ~O_ACCMODE) | O_RDONLY;
}

static void procfs_release(struct guest_fd_object *object)
{
    struct procfs_data *data = guest_fd_object_data(object);
    free(data->names);
}

/* Exec record body, like a path's: no hidden fd, then the hex guest path.
   An O_PATH object's path is preceded by PATH_ONLY_MARK (a guest procfs
   path always starts with '/').  The shm fd itself survives exec;
   procfs_restore re-attaches the object. */
#define PATH_ONLY_MARK '\001'

static int procfs_serialize(struct guest_fd_object *object, int fd,
    char *buffer, size_t size)
{
    static const char digits[] = "0123456789abcdef";
    struct procfs_data *data = guest_fd_object_data(object);
    size_t mark = data->path_only ? 1 : 0;
    size_t length = mark + strlen(data->path), i;
    (void)fd;
    if (size < 3 + 2 * length + 1) return -1;
    memcpy(buffer, "-1:", 3);
    for (i = 0; i != length; ++i) {
        unsigned char byte = i < mark ? (unsigned char)PATH_ONLY_MARK :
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
   at guest_path, building a directory's listing unless path_only.  0, or a
   negative Linux errno with fd left to the caller. */
static int32_t attach_object(int fd, const char *guest_path, int directory,
    int path_only)
{
    size_t path_length = strlen(guest_path);
    struct guest_fd_object *object = guest_fd_object_new(GUEST_FD_PROCFS,
        &procfs_ops, fd, sizeof(struct procfs_data) + path_length + 1);
    struct procfs_data *data;
    int32_t result = 0;

    if (object == 0) return host_error();
    data = guest_fd_object_data(object);
    data->directory = directory;
    data->path_only = path_only;
    memcpy(data->path, guest_path, path_length + 1);
    if (directory && !path_only) {
        result = linux_procfs_list(guest_path, &data->names, &data->count);
        data->parent_inode = parent_inode(guest_path);
    }
    if (result == 0 && guest_fd_attach(fd, object) != 0) result = host_error();
    guest_fd_put(object);
    return result;
}

/* Exec restore: the shm fd survived with its text; the record gives the
   guest path.  A file keeps its last text until a read at offset 0. */
static int procfs_restore(int fd, int hidden_fd, int second_hidden_fd,
    const char *guest_path)
{
    int path_only = guest_path[0] == PATH_ONLY_MARK;
    enum node_kind kind = node_kind(guest_path + path_only);
    (void)hidden_fd;
    (void)second_hidden_fd;
    if (kind != NODE_FILE && kind != NODE_DIRECTORY) return -1;
    return attach_object(fd, guest_path + path_only, kind == NODE_DIRECTORY,
        path_only) == 0 ? 0 : -1;
}

int linux_procfs_directory_entry(struct guest_fd_object *object,
    uint64_t *inode, const char **name, int64_t *offset)
{
    struct procfs_data *data = guest_fd_object_data(object);
    const char *cursor = data->names;
    char child[PATH_MAX];
    size_t i;

    if (data->path_only) {
        errno = EBADF;
        return -1;
    }
    if (!data->directory) {
        errno = ENOTDIR;
        return -1;
    }
    if (data->cursor >= data->count) return 0;
    for (i = 0; i != data->cursor; ++i) cursor += strlen(cursor) + 1;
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
    if (data->cursor < data->count) ++data->cursor;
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

int32_t linux_procfs_open(const char *guest_path, uint32_t linux_flags,
    int host_flags)
{
    enum node_kind kind = node_kind(guest_path);
    int path_only = (linux_flags & LINUX_O_PATH) != 0;
    uint32_t access_mode;
    int fd;
    int32_t result;

    (void)host_flags;
    /* O_PATH, as Linux: every flag but O_CLOEXEC and O_DIRECTORY is
       ignored (O_NOFOLLOW was applied by the lookup). */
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
    if (kind == NODE_DIRECTORY) {
        if (access_mode != 0 || (linux_flags & LINUX_O_CREAT) != 0)
            return -LINUX_EISDIR;
    } else {
        if (access_mode != 0 ||
                (linux_flags & (LINUX_O_CREAT | LINUX_O_TRUNC)) != 0)
            return -LINUX_EACCES;
        if ((linux_flags & LINUX_O_DIRECTORY) != 0) return -LINUX_ENOTDIR;
    }
    fd = guest_fd_admit(guest_fd_unnamed_shm("/linuxemu-procfs-", 0));
    if (fd < 0) return host_error();
    result = kind == NODE_DIRECTORY || path_only ? 0 :
        regenerate(guest_path, fd);
    if (result == 0)
        result = attach_object(fd, guest_path, kind == NODE_DIRECTORY,
            path_only);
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
    fill_stat(data->path, data->directory, out);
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
    path_only = data->path_only;
    guest_fd_put(object);
    return path_only;
}

void linux_procfs_refresh(int fd)
{
    struct guest_fd_object *object = procfs_object(fd);
    struct procfs_data *data;
    if (object == 0) return;
    data = guest_fd_object_data(object);
    /* A failed generation leaves the previous text; the read reports
       nothing different from a read of the old contents. */
    if (!data->directory && !data->path_only)
        (void)regenerate(data->path, fd);
    guest_fd_put(object);
}

/* A procfs fd that survives exec is restored by procfs_restore. */
void linux_procfs_register(void)
{
    guest_fd_register_restore(GUEST_FD_PROCFS, procfs_restore);
}
