#ifndef LINUX_PROCFS_PROCESS_H
#define LINUX_PROCFS_PROCESS_H

/*
 * Other processes in the synthetic /proc (Phase 5 part 3).  Another QNX
 * process is read through a hidden /proc/<pid>/as fd plus devctl, and
 * through its QNX cmdline, exefile and vmstat files, each opened and
 * closed inside one transient window (guest_fd.h).  None of that is ever
 * served as it is: it is input to the generators.
 *
 * A pid is visible exactly when open("/proc/<pid>/as", O_RDONLY)
 * succeeds; others are ENOENT everywhere.  QNX tid n of pid p is shown as
 * p + n - 1.  Threads whose QNX name starts with
 * LINUXEMU_INTERNAL_THREAD_PREFIX are Linuxemu's helpers and are skipped.
 */

#include "linux_procfs.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/procfs.h>

struct procfs_process {
    int32_t pid;
    int as_fd;              /* hidden (guest_fd_open_hidden) */
    int linuxemu;           /* -1 not yet known, 0, 1 */
    debug_process_t info;   /* DCMD_PROC_INFO at get time */
};

/* Inside a scope only: the cached process for pid, opened on first use
   (one entry; another pid replaces it).  0, -ENOENT (unreadable or gone).
   An unreadable pid is remembered too, so a scope tries its as file once. */
int procfs_process_get(int32_t pid, struct procfs_process **out);
/* Closes the cached process; procfs_scope_leave calls it when the
   outermost scope ends. */
void procfs_process_release(void);
int procfs_process_is_linuxemu(struct procfs_process *p);
/* Live threads in QNX tid order, helpers skipped; name "" if unset.
   Returns the count visited, or -errno. */
int procfs_process_threads(struct procfs_process *p,
    void (*visit)(const debug_thread_t *thread, const char *name,
        void *context),
    void *context);
/* One thread by QNX tid (helpers count as absent): 0 or -ESRCH. */
int procfs_process_thread(struct procfs_process *p, int qnx_tid,
    debug_thread_t *out, char name[32]);
/* Guest (Linuxemu) or QNX (native) argv, NUL-separated, into argv;
   exe gets the pinned exe text, "" when it is ENOENT.  0 / -errno. */
int procfs_process_argv(struct procfs_process *p, struct procfs_buffer *argv,
    char *exe, size_t exe_size);
int procfs_process_comm(struct procfs_process *p, char comm[16]);
uint64_t procfs_process_vm_bytes(int as_fd);        /* MAPINFO total, 0 */
uint64_t procfs_process_resident_pages(int32_t pid); /* vmstat map_size, 0 */
/* Visible pids ascending, malloc'd; fresh = 1 always rescans.  0 / -errno. */
int procfs_visible_pids(int32_t **pids, size_t *count, int fresh);
int32_t procfs_shown_tid(int32_t pid, int qnx_tid);   /* pid + n - 1 */
int procfs_qnx_tid(int32_t pid, int32_t shown);      /* n, or 0 if out of range */

#endif
