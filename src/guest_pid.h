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
   "/linuxemu-pids-<uid>-v3", creating it if absent.  0 / -errno. */
int guest_pid_open(void);

/* Get-or-create the id of a QNX process (tid 0) or thread.  Idempotent:
   concurrent callers with one key get one id.  -EAGAIN when full.
   RULE: only guest threads (and a guest thread's signal handlers) may
   create entries: guest_pid_id, guest_pid_from_qnx, guest_pid_sender,
   guest_pid_parent.  A Linuxemu helper thread (the signalfd collector,
   the timerfd manager) uses guest_pid_lookup/peek only, an unknown pid
   then reading as 0.  The exec path skips sweeping half-done claims when
   no other guest thread lives (guest_process_exec), which is only sound
   while no helper thread can be mid-claim.
   RULE: never call a guest_pid_* function inside a guest_fd transient
   window or with the fd table lock held: the identity callback
   (procfs_process_start_time) opens /proc/<pid>/as under the transient
   lock, so a call there can deadlock on it. */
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

/* A slot as it is, read without judging or reclaiming it: for audits
   (guest-pid-test --audit, --storm-kill) only.  state is one of the
   GUEST_PID_SLOT_ values; pid, tid, inc and start are meaningful for
   PENDING, LIVE and EXEC; claimant for CLAIMING and PENDING.  0, or
   -EINVAL for an id outside 2..GUEST_PID_MAX-1, -ESRCH without a table. */
enum guest_pid_slot_state {
    GUEST_PID_SLOT_FREE = 0, GUEST_PID_SLOT_PENDING = 1,
    GUEST_PID_SLOT_LIVE = 2, GUEST_PID_SLOT_EXEC = 3,
    GUEST_PID_SLOT_RELEASING = 4, GUEST_PID_SLOT_CLAIMING = 8
};
struct guest_pid_slot_view {
    int state;
    pid_t pid;
    int tid;
    pid_t claimant;
    uint32_t inc;
    uint64_t start;
};
int guest_pid_inspect(int32_t id, struct guest_pid_slot_view *view);

/* Tests only: substitute the millisecond clock (modulo 2^32) the table
   times its waits and start-time hints with; NULL restores
   CLOCK_MONOTONIC. */
void guest_pid_set_clock(uint32_t (*clock)(void));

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
 * table is full).  A fork child that finds the table full waits for the
 * parent's guest_pid_forked: it takes the id the parent got, or is killed
 * by the parent, which returns EAGAIN (-EAGAIN here only if the parent is
 * gone), so a fork never succeeds with a child that then has no id.
 *
 * Between fork() and guest_pid_after_fork the child's cached ids (self,
 * parent) are still its parent's: guest_pid_self() and the self shortcuts
 * of guest_pid_to_qnx/from_qnx/sender answer for the wrong process there.
 * No code runs there that asks (the resets guest_thread_after_fork makes
 * before it call no guest_pid_ function, and no other process can send
 * a signal whose sender is the child's own pid); keep it so.
 */
int guest_pid_start(int32_t carried, int threaded);
int guest_pid_after_fork(void);

/*
 * Guest ids (Phase 6 part 3).  The slot of a Linuxemu process carries its
 * real and effective uid and gid, published by the process itself after
 * every change (guest_cred_publish), for /proc, signal si_uid and
 * SO_PEERCRED.  A native QNX process, or one in host mode
 * (LINUXEMU_GUEST_UID=host, which publishes nothing), has none.  A fork
 * child's slot gets its parent's ids when the fork claims it (either
 * side, guest_pid_forked or guest_pid_after_fork), so it never shows none
 * before its own first publish.
 * guest_pid_set_cred: the calling process's own slot; 0 / -ESRCH.
 * guest_pid_cred: ruid, euid, rgid, egid of a live guest process id;
 * -ESRCH for a dead, thread or native id (no published ids), and when
 * this process has no table mapped (a reader never opens one). */
int guest_pid_set_cred(uint32_t ruid, uint32_t euid, uint32_t rgid,
    uint32_t egid);
int guest_pid_cred(int32_t id, uint32_t out[4]);

/* Fork without start-time reads (a /proc/<pid>/as read of a newborn
   emulator process costs about 1 ms on the Passport).
   guest_pid_fork_mark, just before fork(), snapshots the table's sequence
   counter; guest_pid_forked(child, mark) is then the child's id,
   get-or-create: a slot made after the mark is the child's (QNX doesn't
   reuse a pid that soon), and one it creates stores start time 0.  The
   child, in guest_pid_after_fork, registers with the same mark (it
   inherits the forking thread's copy), again without a read.  Its slot
   gets a start time at its first execve (exec_adopt) and is judged on
   ESRCH alone until then.  An older slot of the child's pid is judged as
   everywhere: on a fresh read if it records a start time, on ESRCH alone
   if it records none.  -errno (-EAGAIN when full). */
uint32_t guest_pid_fork_mark(void);
int32_t guest_pid_forked(pid_t child, uint32_t mark);

/* The cached own pid (no table access; the main thread's tid too). */
int32_t guest_pid_self(void);

/* The parent's id: QNX getppid() translated, 1 for an orphan (reparented
   to QNX pid 1) or if the table is full.  A native parent gets an id. */
int32_t guest_pid_parent(void);

/*
 * Process, process-group and session ids (Phase 6 part 1, Task 4).  A
 * pgid or sid is a QNX pid (its leader's), so the same table maps it.
 *
 * guest_pid_to_qnx: the QNX pid behind a guest process, pgrp or session
 * id (1 for 1, getpid() for the caller's own id); -1 with errno = ESRCH
 * for an id the table doesn't know or a thread id.
 * guest_pid_from_qnx: the guest id of a QNX pid, created if the table
 * hasn't seen it (a native process), but only while a process or a
 * process group with that pid lives; -errno (-ESRCH for neither, -EINVAL
 * for qnx <= 0).
 * guest_pid_sender: a received siginfo's si_pid as a guest id.  Safe in
 * a signal handler (never calls the identity callback, so a native
 * sender's slot stores start time 0) and errno-preserving; 0 stays 0,
 * and a sender already gone, or a full table, reads as 0.
 */
pid_t guest_pid_to_qnx(int32_t id);
int32_t guest_pid_from_qnx(pid_t qnx);
/* guest_pid_from_qnx with qnx's start time already read by the caller
   (0: unknown, same as guest_pid_from_qnx).  It is the lookup's identity
   hint only: a slot whose stored start time differs is still judged on a
   fresh read, and a new entry still stores a fresh read. */
int32_t guest_pid_from_qnx_started(pid_t qnx, uint64_t start);
int32_t guest_pid_sender(pid_t qnx);
/* guest_pid_sender for a helper thread, and for pinning a sender's id
   when a signal is queued: look up only (the table, then the reaped
   ring), never create; 0 when unknown.  Async-signal-safe. */
int32_t guest_pid_sender_known(pid_t qnx);
/* wait4 reaped QNX child qnx, whose id was id: remember the pair for
   guest_pid_sender (a signal from the child read after the reap), as on
   Linux, where si_pid stays the sender's pid. */
void guest_pid_note_reaped(pid_t qnx, int32_t id);

#endif
