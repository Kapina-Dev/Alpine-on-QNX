#ifndef GUEST_FUTEX_TABLE_H
#define GUEST_FUTEX_TABLE_H

/*
 * Device-wide shared futex waiter table (Phase 6 part 2).
 *
 * One shared /dev/shmem object per user holds the waiters of futex words
 * that live in shared memory, keyed by the memory object rather than the
 * address, so two processes reaching one word through different mappings
 * meet.  Like the pid table it holds no locks: every change is one
 * compare-and-swap or atomic add on a 32-bit word, and a process that
 * dies anywhere leaves it usable.  The protocol is described at the top
 * of guest_futex_table.c.
 *
 * Return values are host errno values (QNX ETIMEDOUT is 260, not Linux's
 * 110): the caller converts them with linux_errno_number.
 *
 * RULE (as for guest_pid_*): never call these inside a guest_fd transient
 * window or with the fd table lock held: the identity callback opens
 * /proc/<pid>/as under the transient lock.  from_signal wakes never call
 * it.
 */

#include <semaphore.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

struct guest_futex_key {        /* compared bytewise; zero-pad */
    uint32_t kind;              /* GUEST_FUTEX_KEY_FILE / _ANON */
    uint32_t a, b;              /* FILE: dev, 0.   ANON: creator QNX pid, creator start (low 32) */
    uint64_t object;            /* FILE: inode.    ANON: serial */
    uint64_t offset;            /* FILE: file offset of the word.  ANON: offset in mapping */
};
#define GUEST_FUTEX_KEY_FILE 1u
#define GUEST_FUTEX_KEY_ANON 2u

/* Map LINUXEMU_GUEST_FUTEX_TABLE or "/linuxemu-futex-<uid>-v1"
   (creating it); idempotent, 0 / -errno.  Called lazily. */
int guest_futex_table_open(void);

/* FUTEX_WAIT on a shared key.  deadline: absolute CLOCK_REALTIME or
   NULL.  0 woken (or word changed), -EAGAIN, -ETIMEDOUT, -EINTR.
   -EINVAL for bitset 0.  With no free slot (or no table) it polls the
   word every 1 ms and records the diagnostic futex_table_full. */
int32_t guest_futex_table_wait(const struct guest_futex_key *key,
    volatile uint32_t *word, uint32_t expected, uint32_t bitset,
    const struct timespec *deadline);

/* Wake up to count live waiters matching key and bitset: the number
   woken.  from_signal: no blocking calls (Task 3): atomics, kill(pid, 0)
   and sem_post only, no identity reads, nothing done if this process
   has not mapped the table yet (sliced sleeps recover a skipped wake). */
int32_t guest_futex_table_wake(const struct guest_futex_key *key,
    int count, uint32_t bitset, int from_signal);

/* Wake up to wake_count, move up to requeue_count to key2: the total
   affected.  compare: -EAGAIN unless *word == expected. */
int32_t guest_futex_table_requeue(const struct guest_futex_key *key,
    int wake_count, int requeue_count,
    const struct guest_futex_key *key2, int compare,
    volatile uint32_t *word, uint32_t expected);

/* Frees the WAITING and WOKEN slots whose waiter is pid, as a reclaim
   does (one CAS each).  For execve (Task 3): QNX keeps the pid, so slots
   of the old image's sleeping threads would read as live to the new
   image and, until a start-time check, to others.  Nothing if this
   process hasn't mapped the table.  If the host execve then fails, the
   old image's waiters have no slot: a wake misses them, and each returns
   at the first slice end after its word changed.  If its old slot was
   claimed again meanwhile it leaves it to the new owner (the owner token,
   see the protocol comment); at most a post meant for that owner wakes
   it instead, and the owner returns at its slice end.  Accepted with the
   other exec-failure residue (decision 5). */
void guest_futex_table_release_process(pid_t pid);

/* For an exec'd image at start-up, while it is single-threaded: frees
   the slots the old image (same QNX pid) left behind after
   release_process ran, a thread killed by the exec mid-claim (HELD by
   this pid) or one that published after the release (WAITING/WOKEN with
   this pid as waiter).  Maps the table only if it already exists. */
void guest_futex_table_exec_sweep(void);

#ifdef GUEST_FUTEX_TESTING
/* Tests only: claim a slot and leave it HELD by this pid; its index or
   -1. */
int guest_futex_table_test_claim(void);
#endif

/* Tests and audits: slots in use / slots held by dead waiters (or dead
   holders).  Reads only, reclaims nothing.  0 / -errno. */
int guest_futex_table_audit(unsigned *in_use, unsigned *dead);

/* Tests only: shrink the usable slot count (exercise "full"). */
void guest_futex_table_set_limit(unsigned slots);

/* The start-time identity of a QNX pid, 0 when unknown: the same
   function the core hands guest_pid_set_identity.  Without one only
   kill(pid, 0) liveness applies. */
void guest_futex_table_set_identity(uint64_t (*identity)(pid_t));

/* Signal interruption: begin(sem) before sleeping on a slot's semaphore,
   end() after (non-zero: a guest signal interrupted the wait).  The core
   passes guest_thread_futex_wait_begin/_end; unset, waits are not
   interruptible. */
void guest_futex_table_set_signal_hooks(void (*begin)(sem_t *),
    int (*end)(void));

#endif
