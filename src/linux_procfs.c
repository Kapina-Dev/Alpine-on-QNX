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

static const struct procfs_file *find_file(const char *guest_path)
{
    size_t i;
    for (i = 0; i != procfs_file_count; ++i)
        if (strcmp(procfs_files[i].path, guest_path) == 0)
            return &procfs_files[i];
    return 0;
}

/* A proper prefix of a listed file's path, ending at a '/'. */
static int directory_of_files(const char *guest_path)
{
    size_t length = strlen(guest_path), i;
    for (i = 0; i != procfs_file_count; ++i)
        if (strncmp(procfs_files[i].path, guest_path, length) == 0 &&
                procfs_files[i].path[length] == '/')
            return 1;
    return 0;
}

static enum node_kind node_kind(const char *guest_path)
{
    char prefix[PATH_MAX];
    size_t length = strlen(guest_path), cut;

    if (find_file(guest_path) != 0) return NODE_FILE;
    if (strcmp(guest_path, "/proc") == 0 || strcmp(guest_path, "/sys") == 0 ||
            directory_of_files(guest_path))
        return NODE_DIRECTORY;
    if (length >= sizeof(prefix)) return NODE_MISSING;
    /* A component below a file is ENOTDIR, as on Linux. */
    for (cut = length; cut != 0; --cut) {
        if (guest_path[cut] != '/') continue;
        memcpy(prefix, guest_path, cut);
        prefix[cut] = '\0';
        if (find_file(prefix) != 0) return NODE_UNDER_FILE;
    }
    return NODE_MISSING;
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

/* The object's data: is-directory and the guest path. */
struct procfs_data {
    int directory;
    char path[];
};

static int32_t host_error(void)
{
    return -(int32_t)linux_errno_number(errno);
}

/* Generates the file's text and replaces the shm contents with it. */
static int32_t regenerate(const struct procfs_data *data, int fd)
{
    const struct procfs_file *file = find_file(data->path);
    struct procfs_buffer buffer = { 0, 0, 0 };
    size_t written = 0;
    int32_t result;

    if (file == 0) return -LINUX_ENOENT;
    result = file->generate(&buffer);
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

    if (data->directory) return -LINUX_EISDIR;
    position = lseek(fd, 0, SEEK_CUR);
    if (position < 0) return host_error();
    if (position == 0) {
        int32_t result = regenerate(data, fd);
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

static const struct guest_fd_ops procfs_ops = {
    procfs_read, procfs_write, 0, procfs_get_status, 0, 0, 0, 0, 0
};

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
    uint32_t access_mode = linux_flags & LINUX_O_ACCMODE;
    struct guest_fd_object *object;
    struct procfs_data *data;
    size_t path_length = strlen(guest_path);
    int fd;
    int32_t result;

    (void)host_flags;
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
    object = guest_fd_object_new(GUEST_FD_PROCFS, &procfs_ops, fd,
        sizeof(struct procfs_data) + path_length + 1);
    if (object == 0) {
        result = host_error();
        close(fd);
        return result;
    }
    data = guest_fd_object_data(object);
    data->directory = kind == NODE_DIRECTORY;
    memcpy(data->path, guest_path, path_length + 1);
    result = data->directory ? 0 : regenerate(data, fd);
    if (result == 0 && lseek(fd, 0, SEEK_SET) != 0) result = host_error();
    if (result == 0 && (linux_flags & LINUX_O_CLOEXEC) != 0 &&
            fcntl(fd, F_SETFD, FD_CLOEXEC) != 0)
        result = host_error();
    if (result == 0 && guest_fd_attach(fd, object) != 0) result = host_error();
    guest_fd_put(object);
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

void linux_procfs_refresh(int fd)
{
    struct guest_fd_object *object = procfs_object(fd);
    struct procfs_data *data;
    if (object == 0) return;
    data = guest_fd_object_data(object);
    /* A failed generation leaves the previous text; the read reports
       nothing different from a read of the old contents. */
    if (!data->directory) (void)regenerate(data, fd);
    guest_fd_put(object);
}

/* Part 1 has nothing to register: procfs fds carry no restore or receive
   hook (an fd that survives exec reads its last text as a plain file). */
void linux_procfs_register(void)
{
}
