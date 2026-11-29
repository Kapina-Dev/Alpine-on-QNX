#ifndef LINUX_PROCFS_H
#define LINUX_PROCFS_H

/*
 * Synthetic Linux /proc and /sys (Phase 5).  Guest paths that reach /proc
 * or /sys (guest_path_lookup) are answered here and never by the host or
 * the rootfs.  A node is a file when procfs_files[] lists its path, a
 * directory when it is /proc, /sys or a proper prefix (ending at '/') of a
 * listed path, and missing otherwise.  A PROCFS_SYMLINK row is a symlink
 * whose generator writes the target (no newline).  The lookup that reaches
 * procfs (guest_path_lookup) follows these links in every component but a
 * nofollow leaf, so the functions below see a link only as such a leaf.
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
#include <sys/types.h>

struct procfs_buffer { char *data; size_t length, capacity; };
/* Appends formatted text, growing data with realloc.  0, or -ENOMEM. */
int procfs_printf(struct procfs_buffer *b, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
/* Appends length raw bytes (NULs included).  0, or -ENOMEM. */
int procfs_append(struct procfs_buffer *b, const void *data, size_t length);
typedef int (*procfs_generate_fn)(struct procfs_buffer *b);  /* 0 / -errno */
/* A writable file's write: the bytes the guest wrote (in guest memory),
   with the row's placeholder values set.  Every write applies on its own,
   whatever the file offset, as Linux's comm and oom_score_adj do.  The
   count consumed, or a negative Linux errno. */
typedef int32_t (*procfs_write_fn)(const char *data, size_t length);
enum procfs_kind { PROCFS_FILE, PROCFS_SYMLINK };
/* path may hold placeholders, each a whole number in the path:
     %u  each CPU number below num_cpu (procfs_index());
     %p  a guest pid (guest_pid.h): the caller's, or the id of any
         visible process (one whose QNX /proc/<pid>/as the caller can
         open; others are ENOENT); a lookup also accepts any of the
         caller's guest tids (/proc/<own tid> resolves but isn't listed)
         (procfs_pid(); the QNX pid behind it is procfs_row_qnx_pid()).
         The /proc listing takes its pids from one scan
         (linux_procfs_process.h), each given its table id;
     %t  each of the caller's guest tids, or for another process the
         guest tid of each live non-helper thread: QNX tid 1 shows as the
         pid, any other its table id (procfs_tid(); the QNX tid behind
         another process's is procfs_row_qnx_tid());
     %d  each open guest fd below the hidden base, of the caller only
         (procfs_fd_number()); a lookup accepts a number only while it is
         open.
   While present or generate runs, procfs_index/pid/tid give the values
   the path matched.  Outside /proc/%p/task/%t, procfs_tid() is the tid a
   /proc/<n> path named (the main thread's for the pid), or for a row
   without %p/%t the calling thread's.  present is null for a file that
   always exists; otherwise it returns 0 when the file is absent right now
   (not listed, ENOENT).  Outside /proc/%p/task/%t, another process's
   procfs_tid() is its pid.  mode is a file's permission bits, 0 for 0444.
   write is null for a read-only file; a file with one opens O_WRONLY or
   O_RDWR (O_CREAT and O_TRUNC are accepted and do nothing, as on Linux),
   and a read-only file's open for writing is EACCES. */
struct procfs_file {
    const char *path;
    procfs_generate_fn generate;
    int (*present)(void);
    enum procfs_kind kind;
    unsigned mode;
    procfs_write_fn write;
};
/* The placeholder values of the table row being checked or generated;
   thread-local. */
unsigned procfs_index(void);
int32_t procfs_pid(void);
int32_t procfs_tid(void);
/* The QNX pid and, for another process, the QNX tid behind procfs_pid()
   and procfs_tid() (getpid() and 0 for the caller's own rows; 0 when a
   binding outlived its process). */
pid_t procfs_row_qnx_pid(void);
int procfs_row_qnx_tid(void);
int procfs_fd_number(void);
/* The pid /proc shows for the caller (what getpid gives guests). */
int32_t procfs_self_pid(void);
/* The row is about another process: procfs_pid() != procfs_self_pid(). */
int procfs_is_other(void);
/* Within a scope the PPS-backed sources are read once and reused, so a
   listing or an open doesn't re-read per entry, and another process's as
   file is opened once (procfs_process_get).  A scope never outlives one
   call, so every read at offset 0 starts fresh.  Scopes nest. */
void procfs_scope_enter(void);
void procfs_scope_leave(void);
/* The current outermost scope's number (never 0), 0 outside a scope:
   what a value remembered "for this scope" is keyed by. */
unsigned procfs_scope_generation(void);
/* Defined in linux_procfs_system.c. */
extern const struct procfs_file procfs_files[];
extern const size_t procfs_file_count;

int32_t linux_procfs_stat(const char *guest_path, struct stat64 *out);
int32_t linux_procfs_open(const char *guest_path, uint32_t linux_flags,
    int host_flags);                                   /* guest fd / -errno */
int32_t linux_procfs_access(const char *guest_path, uint32_t mode);
/* readlink: the link's target, truncated to size and not NUL-terminated,
   as Linux; a node that isn't a link is -EINVAL. */
int32_t linux_procfs_readlink(const char *guest_path, char *buffer,
    size_t size);
/* The target of the symlink at guest_path, NUL-terminated in out: its
   length, -EINVAL when the node exists and isn't a link, -ENOENT/-ENOTDIR
   when it is missing, -ENAMETOOLONG when out is too small, or the link's
   own error (exe of an image with no path: -ENOENT). */
int linux_procfs_symlink_target(const char *guest_path, char *out,
    size_t size);
int32_t linux_procfs_statfs(const char *guest_path, size_t guest_size,
    void *out);
/* fd/N is a magic link on Linux: following it reaches the open object,
   whatever its target text says.  Linuxemu follows the text where it names
   the object (a live file or directory, a terminal, a procfs node); the
   rest is reopened from the fd itself (a pipe, a deleted file, a file with
   no recorded path), and sockets and anon inodes can't be opened (ENXIO,
   as on Linux).  In linux_procfs_system.c. */
enum procfs_fd_link { PROCFS_FD_FOLLOW, PROCFS_FD_REOPEN, PROCFS_FD_NXIO };
enum procfs_fd_link linux_procfs_fd_link_class(int fd);
/* The fd number guest_path's fd/N row names when that link isn't followed
   by its text (class other than PROCFS_FD_FOLLOW), else -1.  The path
   walk stops at such a leaf; open and stat then act on the fd. */
int linux_procfs_magic_fd(const char *guest_path);
int linux_procfs_is_directory(const char *guest_path); /* 1/0 */
/* Entries of a directory: ".", "..", then each distinct child name in
   table order.  *names is one malloc'd block of NUL-separated names.
   0, or a negative Linux errno. */
int linux_procfs_list(const char *guest_path, char **names, size_t *count);
/* getdents64 support: the current entry of a procfs directory object, like
   guest_fd_object_directory_entry (1 entry, 0 at the end, -1 and errno). */
struct guest_fd_object;
int linux_procfs_directory_entry(struct guest_fd_object *object,
    uint64_t *inode, const char **name, int64_t *offset,
    unsigned char *type);
void linux_procfs_directory_advance(struct guest_fd_object *object);
/* lseek on a procfs directory object.  Entry k has d_off k + 1.  SEEK_SET
   moves the cursor (offset 0 also rebuilds the listing), SEEK_CUR with 0
   reports it, other requests are EINVAL.  0, or -1 with errno. */
int linux_procfs_directory_seek(struct guest_fd_object *object,
    int64_t offset, int whence, int64_t *result);
/* Linux d_type values of listed entries. */
#define LINUX_DT_UNKNOWN 0
#define LINUX_DT_DIR 4
#define LINUX_DT_REG 8
#define LINUX_DT_LNK 10
/* fd carries GUEST_FD_PROCFS: fills *out, returns 1; else 0. */
int linux_procfs_fstat(int fd, struct stat64 *out);
/* fd is a procfs fd whose reads fail EBADF (opened with O_PATH, or
   O_WRONLY): 1; else 0. */
int linux_procfs_path_only(int fd);
/* Before a positional read at offset 0 on a procfs fd: regenerate.  0, or
   the negative Linux errno the read must return (a binding to a process
   or thread that has gone is -ESRCH). */
int32_t linux_procfs_refresh(int fd);
void linux_procfs_register(void);   /* called from linux_syscall_register_fd_types */

#endif
