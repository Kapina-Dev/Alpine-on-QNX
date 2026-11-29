#ifndef GUEST_PID_H
#define GUEST_PID_H

/*
 * Device-wide guest pid table (Phase 6 part 1).
 *
 * One shared /dev/shmem object per user maps QNX processes and threads to
 * Linux-sized guest ids 2..GUEST_PID_MAX-1, the same id in every Linuxemu
 * process.  The table holds no locks: every change is one compare-and-swap
 * or atomic add on a 32-bit word, and a process that dies anywhere leaves
 * it usable.  The protocol is described at the top of guest_pid.c.
 */

#include <stdint.h>
#include <sys/types.h>

#define GUEST_PID_MAX 32768          /* ids are 2..GUEST_PID_MAX-1 */

enum guest_pid_kind { GUEST_PID_PROCESS = 1, GUEST_PID_THREAD = 2 };

/* Map the table named by LINUXEMU_GUEST_PID_TABLE or the default
   "/linuxemu-pids-<uid>-v1", creating it if absent.  0 / -errno. */
int guest_pid_open(void);

/* Get-or-create the id of a QNX process (tid 0) or thread.  Idempotent:
   concurrent callers with one key get one id.  -EAGAIN when full. */
int32_t guest_pid_id(pid_t qnx_pid, int qnx_tid);

/* Look up without creating: the id, or -ESRCH.  1 for QNX pid 1. */
int32_t guest_pid_lookup(pid_t qnx_pid, int qnx_tid);

/* The QNX identity behind an id: 0 / -ESRCH (kind says which). */
int guest_pid_resolve(int32_t id, pid_t *qnx_pid, int *qnx_tid,
                      enum guest_pid_kind *kind);

/* Like lookup, but never reclaims a slot whose subject is gone: the id
   of a child waitpid has just reaped (kill may already say ESRCH), or
   -ESRCH. */
int32_t guest_pid_peek(pid_t qnx_pid, int qnx_tid);

/* Free an id now (thread exit, child reaped).  Idempotent. */
void guest_pid_release(int32_t id);

/* Exec re-stamp: mark own process slot exec-in-progress (0 / -errno);
   clear the mark after a failed exec; in the new image, adopt the slot:
   verify it holds qnx_pid, store the current start time, clear the
   mark.  Adopt returns id, or -ESRCH if the slot isn't ours. */
int guest_pid_exec_begin(int32_t id);
void guest_pid_exec_abort(int32_t id);
int32_t guest_pid_exec_adopt(int32_t id, pid_t qnx_pid);

/* The start-time identity of a QNX pid, 0 when unknown (another user's
   process, or gone).  The core passes procfs_process_start_time; without
   a callback only kill(pid, 0) liveness applies. */
void guest_pid_set_identity(uint64_t (*identity)(pid_t));

/*
 * The calling process's own ids (Phase 6 part 1, Task 3).
 *
 * guest_pid_start runs once at core start-up, while the image is still
 * single-threaded (before any guest or helper thread): it maps the table
 * and, given the id an execve carried (LINUXEMU_GUEST_PID, 0 if none),
 * adopts that slot; otherwise, or if the slot isn't this process's, it
 * gets the process's own id.  threaded: the old image had other threads
 * that may have died mid-claim, so the adoption sweeps (exec_adopt).
 * guest_pid_after_fork does the same in a fork child (single-threaded
 * too) and remembers the parent's id.  Both: 0 / -errno (-EAGAIN when the
 * table is full).
 */
int guest_pid_start(int32_t carried, int threaded);
int guest_pid_after_fork(void);

/* The cached own pid (no table access; the main thread's tid too). */
int32_t guest_pid_self(void);

/* The parent's id: QNX getppid() translated, 1 for an orphan (reparented
   to QNX pid 1) or if the table is full.  A native parent gets an id. */
int32_t guest_pid_parent(void);

#endif
