#ifndef LINUX_PROCFS_H
#define LINUX_PROCFS_H

/*
 * Synthetic Linux /proc and /sys (Phase 5).  Guest paths that reach /proc
 * or /sys (guest_path_lookup) are answered here and never by the host or
 * the rootfs.  A node is a file when procfs_files[] lists its path, a
 * directory when it is /proc, /sys or a proper prefix (ending at '/') of a
 * listed path, and missing otherwise.
 *
 * An open file is a GUEST_FD_PROCFS object on a fresh unnamed shm fd that
 * holds the generated text.  A read at offset 0 regenerates it first, so
 * lseek(fd, 0, SEEK_SET) and a re-read (or pread at 0) see fresh values,
 * while a read that continues past 0 sees the same text throughout.
 *
 * Every function taking a guest path expects a normalised one (as
 * guest_path_synthetic returns it).  int32_t results are 0 (or a count, or
 * a guest fd) or a negative Linux errno.
 */

#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

struct procfs_buffer { char *data; size_t length, capacity; };
/* Appends formatted text, growing data with realloc.  0, or -ENOMEM. */
int procfs_printf(struct procfs_buffer *b, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
typedef int (*procfs_generate_fn)(struct procfs_buffer *b);  /* 0 / -errno */
/* path may hold one "%u", which stands for each CPU number below num_cpu
   (procfs_index() is that number while present or generate runs).  present
   is null for a file that always exists; otherwise it returns 0 when the
   file is absent right now (not listed, ENOENT). */
struct procfs_file {
    const char *path;
    procfs_generate_fn generate;
    int (*present)(void);
};
/* The "%u" value of the table row being checked or generated; thread-local. */
unsigned procfs_index(void);
/* Within a scope the PPS-backed sources are read once and reused, so a
   listing or an open doesn't re-read per entry.  A scope never outlives one
   call, so every read at offset 0 starts fresh.  Scopes nest. */
void procfs_scope_enter(void);
void procfs_scope_leave(void);
/* Defined in linux_procfs_system.c. */
extern const struct procfs_file procfs_files[];
extern const size_t procfs_file_count;

int32_t linux_procfs_stat(const char *guest_path, struct stat64 *out);
int32_t linux_procfs_open(const char *guest_path, uint32_t linux_flags,
    int host_flags);                                   /* guest fd / -errno */
int32_t linux_procfs_access(const char *guest_path, uint32_t mode);
int32_t linux_procfs_readlink(const char *guest_path, char *buffer,
    size_t size);                                      /* part 1: -EINVAL/-ENOENT */
int32_t linux_procfs_statfs(const char *guest_path, size_t guest_size,
    void *out);
int linux_procfs_is_directory(const char *guest_path); /* 1/0 */
/* Entries of a directory: ".", "..", then each distinct child name in
   table order.  *names is one malloc'd block of NUL-separated names.
   0, or a negative Linux errno. */
int linux_procfs_list(const char *guest_path, char **names, size_t *count);
/* getdents64 support: the current entry of a procfs directory object, like
   guest_fd_object_directory_entry (1 entry, 0 at the end, -1 and errno). */
struct guest_fd_object;
int linux_procfs_directory_entry(struct guest_fd_object *object,
    uint64_t *inode, const char **name, int64_t *offset);
void linux_procfs_directory_advance(struct guest_fd_object *object);
/* fd carries GUEST_FD_PROCFS: fills *out, returns 1; else 0. */
int linux_procfs_fstat(int fd, struct stat64 *out);
/* fd is a procfs fd opened with O_PATH (reads fail EBADF): 1; else 0. */
int linux_procfs_path_only(int fd);
/* Before a positional read at offset 0 on a procfs fd: regenerate. */
void linux_procfs_refresh(int fd);
void linux_procfs_register(void);   /* called from linux_syscall_register_fd_types */

#endif
