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
 * succeeds; others are ENOENT everywhere.  Threads whose QNX name starts
 * with LINUXEMU_INTERNAL_THREAD_PREFIX are Linuxemu's helpers and are
 * skipped.
 *
 * Everything here works on QNX pids and tids; the guest ids /proc shows
 * (guest_pid.h) are given at the edges (Phase 6 part 1).  The cached
 * process is per thread and the pid table's identity callback reads
 * through procfs_process_identity, which never replaces a cached entry,
 * so a table call can't swap the process under a caller's pointer.  The
 * translations are still made before procfs_process_get or after the
 * process's last use.
 */

#include "linux_procfs.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/procfs.h>
#include <sys/types.h>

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
/* 1 a Linuxemu core, 0 native, -ESRCH when it can't be told (the
   exefile can't be read: the process is going), which callers treat as
   gone, never as native. */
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
/* Visible pids ascending, malloc'd.  It rescans when fresh = 1 or
   starts is non-null; only with fresh = 0 and starts null may it reuse a
   set less than 2 s old.  starts, unless null, gets each pid's QNX start
   time read in the scan (0 when unread), malloc'd too.  0 / -errno. */
int procfs_visible_pids(int32_t **pids, uint64_t **starts, size_t *count,
    int fresh);
/* Over the visible pids (procfs_visible_pids with fresh = 0: a set less
   than 2 s old is reused) and their visible threads, helpers excluded:
   *running those running or ready, the caller's thread always among
   them; *total all of them; *last_pid the visible pid started last.
   0 / -errno. */
int procfs_thread_counts(unsigned *running, unsigned *total,
    int32_t *last_pid);
/* The guest tids of qnx's live visible threads, in QNX tid order, into
   *tids (malloc'd) with their QNX tids in *qnx_tids: QNX tid 1 is shown
   as pid (the process's guest id), any other as its table id, looked up
   for a Linuxemu process (its core gives its threads theirs) and created
   for a native one.  A thread without an id is left out.  Inside a
   scope; 0 / -errno (-ENOENT when qnx can't be read). */
int procfs_process_tids(pid_t qnx, int32_t pid, int32_t **tids,
    int **qnx_tids, size_t *count);
/* The QNX pid behind a guest process id (guest_pid_to_qnx), -1 for
   none; inside a scope the answer is remembered for the scope. */
pid_t procfs_process_qnx(int32_t id);
/* The QNX tid behind guest tid of the process qnx whose guest id is pid:
   1 for pid itself, a thread id's own QNX tid, else 0 (remembered for
   the scope too). */
int procfs_process_qnx_tid(pid_t qnx, int32_t pid, int32_t tid);
/* A QNX pid as /proc shows it: its guest id (created for a live process
   or group the table hasn't seen), 0 when it has none. */
int32_t procfs_shown_pid(pid_t qnx);
/* The same with qnx's start time already read (0: unknown), handed to
   the table as its identity hint (guest_pid_from_qnx_started). */
int32_t procfs_shown_pid_started(pid_t qnx, uint64_t start);

/* The per-process files of another process (procfs_is_other()), for the
   row procfs_pid()/procfs_tid() name.  0 or -errno: -ESRCH once the
   process has gone, -EACCES for what Linux shows only to a ptracer.
   whole: /proc/<pid>/stat (the process's figures), else task/<tid>/stat. */
int procfs_other_cmdline(struct procfs_buffer *b);
int procfs_other_comm(struct procfs_buffer *b);
int procfs_other_exe(struct procfs_buffer *b);
int procfs_other_oom_score_adj(struct procfs_buffer *b);
int procfs_other_stat(struct procfs_buffer *b, int whole);
int procfs_other_status(struct procfs_buffer *b);
int procfs_other_statm(struct procfs_buffer *b);
/* The process's QNX start time (DCMD_PROC_INFO), for a binding to check
   that its pid still names the same process; 0 when it can't be read.
   Inside a scope only. */
uint64_t procfs_process_start_time(int32_t pid);
/* The same for the pid table's identity callback: the cached process's
   when it is pid, read through the cache when that is empty, else read
   on its own (a hidden fd opened and closed) so the cached process a
   caller may hold is never replaced. */
uint64_t procfs_process_identity(pid_t pid);
/* The same start time, read through a transient descriptor and never
   cached: for a caller outside any procfs scope, with no get to follow. */
uint64_t procfs_process_identity_once(pid_t pid);
/* The QNX process group (session 0) or session (1) of pid, read from
   DCMD_PROC_INFO in its own scope; -1 when it can't be read.  For
   getsid/getpgid across sessions, which QNX refuses (EPERM) and Linux
   allows. */
pid_t procfs_process_group(int32_t pid, int session);

/* Shared with the caller's own files; defined in linux_procfs_system.c. */
char procfs_state_letter(int qnx_state);                 /* R S T Z */
unsigned long long procfs_ticks(uint64_t nanoseconds);   /* USER_HZ */
unsigned long long procfs_boot_ticks(uint64_t start);    /* since boot */
uint64_t procfs_page_bytes(void);
/* Linux 5.15's status in the pinned key order, one writer for self and
   others.  RssFile is rss - anon (0 when anon is larger); cpus is the
   8-word allowed-CPU mask. */
struct procfs_status_values {
    const char *name;           /* escaped as proc_task_name(..., true) */
    char state;                 /* R S T Z */
    int32_t tgid, pid, ppid;
    unsigned uid[4], gid[4];    /* real, effective, saved, filesystem */
    const gid_t *groups;
    int group_count;
    uint64_t vm_kb, rss_kb, anon_kb, exe_kb;
    unsigned threads, sigq;
    uint64_t pending, shared, blocked, ignored, caught;
    int no_new_privs;
    const uint32_t *cpus;
    uint64_t cap_inh, cap_prm, cap_eff, cap_bnd;   /* CapAmb is 0 */
};
int procfs_write_status(struct procfs_buffer *b,
    const struct procfs_status_values *v);

#endif
