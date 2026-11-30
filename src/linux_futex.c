#include "linuxemu.h"
#include "guest_futex_table.h"
#include "guest_pid.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <string.h>
#include <time.h>

#define LINUX_FUTEX_WAIT 0u
#define LINUX_FUTEX_WAKE 1u
#define LINUX_FUTEX_REQUEUE 3u
#define LINUX_FUTEX_CMP_REQUEUE 4u
#define LINUX_FUTEX_WAIT_BITSET 9u
#define LINUX_FUTEX_WAKE_BITSET 10u
#define LINUX_FUTEX_PRIVATE_FLAG 128u
#define LINUX_FUTEX_CLOCK_REALTIME 256u
#define LINUX_FUTEX_CMD_MASK 127u
#define LINUX_FUTEX_BITSET_MATCH_ANY 0xffffffffu
#define LINUX_FUTEX_WAITERS 0x80000000u
#define LINUX_FUTEX_OWNER_DIED 0x40000000u
#define LINUX_FUTEX_TID_MASK 0x3fffffffu
#define LINUX_ROBUST_LIST_LIMIT 2048
#define LINUX_ROBUST_HEAD_SIZE 12u

struct futex_waiter {
    uint32_t *address;
    uint32_t bitset;
    int woken;
    sem_t semaphore;
    struct futex_waiter *next;
};

/*
 * Routing (Linux's futex identity).  With FUTEX_PRIVATE_FLAG a futex is
 * this process's: the waiter list below, keyed by address, with no
 * lookup.  Without it the word's mapping decides (guest_memory_futex_key):
 * a word in MAP_SHARED file or shared anonymous memory goes to the
 * device-wide shared table (guest_futex_table.c), keyed by the memory
 * object, so processes meet whatever address they map it at; any other
 * word stays on the private list, as does an address the registry does
 * not know (the behaviour before shared keys).  The shared table is
 * mapped on the first shared-routed call; if it can't be, that call
 * returns -ENOMEM rather than quietly waiting where no other process can
 * wake it.
 */
static pthread_mutex_t futex_lock = PTHREAD_MUTEX_INITIALIZER;
static struct futex_waiter *futex_waiters;
static volatile int shared_table_mapped;

/* 0 once the shared table is mapped (the first call maps it), or -ENOMEM. */
static int shared_table_ready(void)
{
    if (shared_table_mapped) return 0;
    guest_futex_table_set_signal_hooks(guest_thread_futex_wait_begin,
        guest_thread_futex_wait_end);
    if (guest_futex_table_open() != 0) return -ENOMEM;
    shared_table_mapped = 1;
    return 0;
}

/* The table answers in host errno values (QNX ETIMEDOUT is 260). */
static int32_t linux_result(int32_t result)
{
    return result >= 0 ? result : -(int32_t)linux_errno_number(-result);
}

/* 1 and *key for a word in shared memory, else 0 (the private list). */
static int shared_route(const uint32_t *address, struct guest_futex_key *key)
{
    return guest_memory_futex_key((uintptr_t)address, key, 0) == 1;
}

static volatile int robust_walking;

void linux_futex_after_fork(void)
{
    pthread_mutex_t fresh_lock = PTHREAD_MUTEX_INITIALIZER;
    futex_lock = fresh_lock;
    futex_waiters = 0;
    robust_walking = 0;
}

static int load_linux_timespec(const void *guest_timeout,
    struct timespec *timeout)
{
    int32_t values[2];
    memcpy(values, guest_timeout, sizeof(values));
    if (values[0] < 0 || values[1] < 0 || values[1] >= 1000000000)
        return -1;
    timeout->tv_sec = values[0];
    timeout->tv_nsec = values[1];
    return 0;
}

static int relative_deadline(const void *guest_timeout,
    struct timespec *deadline)
{
    struct timespec relative;
    if (load_linux_timespec(guest_timeout, &relative) != 0) return -1;
    if (clock_gettime(CLOCK_REALTIME, deadline) != 0) return -1;
    deadline->tv_sec += relative.tv_sec;
    deadline->tv_nsec += relative.tv_nsec;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
    return 0;
}

static int absolute_deadline(const void *guest_timeout, int realtime,
    struct timespec *deadline)
{
    struct timespec guest;
    struct timespec monotonic_now;
    struct timespec realtime_now;
    time_t seconds;
    long nanoseconds;

    if (load_linux_timespec(guest_timeout, &guest) != 0) return -1;
    if (realtime) {
        *deadline = guest;
        return 0;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &monotonic_now) != 0 ||
        clock_gettime(CLOCK_REALTIME, &realtime_now) != 0) return -1;
    if (guest.tv_sec < monotonic_now.tv_sec ||
        (guest.tv_sec == monotonic_now.tv_sec &&
        guest.tv_nsec <= monotonic_now.tv_nsec)) {
        *deadline = realtime_now;
        return 0;
    }
    seconds = guest.tv_sec - monotonic_now.tv_sec;
    nanoseconds = guest.tv_nsec - monotonic_now.tv_nsec;
    if (nanoseconds < 0) { seconds--; nanoseconds += 1000000000L; }
    deadline->tv_sec = realtime_now.tv_sec + seconds;
    deadline->tv_nsec = realtime_now.tv_nsec + nanoseconds;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
    return 0;
}

static void remove_waiter(struct futex_waiter *waiter)
{
    struct futex_waiter **link = &futex_waiters;
    while (*link != 0 && *link != waiter) link = &(*link)->next;
    if (*link == waiter) *link = waiter->next;
}

static int32_t futex_wait(uint32_t *address, uint32_t expected,
    const void *guest_timeout, uint32_t bitset, int absolute_clock,
    int private_flag)
{
    struct futex_waiter waiter;
    struct timespec deadline;
    const struct timespec *deadline_pointer = 0;
    int error = 0;

    if (bitset == 0) return -EINVAL;
    if (guest_timeout != 0) {
        if (absolute_clock != 0) {
            if (absolute_deadline(guest_timeout, absolute_clock == 2,
                    &deadline) != 0)
                return -EINVAL;
        } else if (relative_deadline(guest_timeout, &deadline) != 0)
            return -EINVAL;
        deadline_pointer = &deadline;
    }
    if (!private_flag) {
        struct guest_futex_key key;
        if (shared_route(address, &key)) {
            if (shared_table_ready() != 0) return -ENOMEM;
            return linux_result(guest_futex_table_wait(&key, address,
                expected, bitset, deadline_pointer));
        }
    }
    memset(&waiter, 0, sizeof(waiter));
    waiter.address = address;
    waiter.bitset = bitset;
    if (sem_init(&waiter.semaphore, 0, 0) != 0)
        return -(int32_t)linux_errno_number(errno);
    error = pthread_mutex_lock(&futex_lock);
    if (error != 0) {
        sem_destroy(&waiter.semaphore);
        return -(int32_t)linux_errno_number(error);
    }
    __sync_synchronize();
    if (*(volatile uint32_t *)address != expected) {
        pthread_mutex_unlock(&futex_lock);
        sem_destroy(&waiter.semaphore);
        return -EAGAIN;
    }
    waiter.next = futex_waiters;
    futex_waiters = &waiter;
    guest_thread_futex_wait_begin(&waiter.semaphore);
    pthread_mutex_unlock(&futex_lock);
    error = deadline_pointer == 0 ? sem_wait(&waiter.semaphore) :
        sem_timedwait(&waiter.semaphore, deadline_pointer);
    error = error == 0 ? 0 : errno;
    if (guest_thread_futex_wait_end() && error == 0) error = EINTR;
    pthread_mutex_lock(&futex_lock);
    remove_waiter(&waiter);
    pthread_mutex_unlock(&futex_lock);
    sem_destroy(&waiter.semaphore);
    if (waiter.woken) return 0;
    if (error == ETIMEDOUT) return -110;
    return error == 0 ? 0 : -(int32_t)linux_errno_number(error);
}

int32_t linux_futex_wake(uint32_t *address, int count, uint32_t bitset)
{
    struct futex_waiter *waiter;
    int woken = 0;
    int error;

    if (count < 0 || bitset == 0) return -EINVAL;
    error = pthread_mutex_lock(&futex_lock);
    if (error != 0) return -(int32_t)linux_errno_number(error);
    for (waiter = futex_waiters; waiter != 0 && woken < count;
            waiter = waiter->next) {
        if (waiter->address != address ||
            (waiter->bitset & bitset) == 0 || waiter->woken) continue;
        waiter->woken = 1;
        sem_post(&waiter->semaphore);
        woken++;
    }
    pthread_mutex_unlock(&futex_lock);
    return woken;
}

/* A wake by guest futex(2): private_flag as the guest passed it. */
static int32_t futex_wake(uint32_t *address, int count, uint32_t bitset,
    int private_flag)
{
    if (count < 0 || bitset == 0) return -EINVAL;
    if (!private_flag) {
        struct guest_futex_key key;
        if (shared_route(address, &key)) {
            if (shared_table_ready() != 0) return -ENOMEM;
            return linux_result(guest_futex_table_wake(&key, count, bitset,
                0));
        }
    }
    return linux_futex_wake(address, count, bitset);
}

int32_t linux_futex_wake_routed(uint32_t *address, int count,
    int from_signal)
{
    struct guest_futex_key key;
    int route = guest_memory_futex_key((uintptr_t)address, &key,
        from_signal);
    if (route == 1) {
        /* From a signal handler the table is not mapped here if it isn't
           yet (the wake does nothing then; sliced sleeps recover it). */
        if (!from_signal && shared_table_ready() != 0) return -ENOMEM;
        return linux_result(guest_futex_table_wake(&key, count,
            LINUX_FUTEX_BITSET_MATCH_ANY, from_signal));
    }
    /* A busy registry (-EBUSY) or a private word in a dying process. */
    if (from_signal) return 0;
    return linux_futex_wake(address, count, LINUX_FUTEX_BITSET_MATCH_ANY);
}

static int32_t futex_requeue(uint32_t *address, int wake_count,
    int requeue_count, uint32_t *second_address, int compare,
    uint32_t expected, int private_flag)
{
    struct futex_waiter *waiter;
    int affected = 0;
    int woken = 0;
    int requeued = 0;
    int error;

    if (wake_count < 0 || requeue_count < 0 || second_address == 0)
        return -EINVAL;
    if (!private_flag) {
        struct guest_futex_key key, second_key;
        int shared = shared_route(address, &key);
        /* Linux: the two words must share one futex kind. */
        if (shared_route(second_address, &second_key) != shared)
            return -EINVAL;
        if (shared) {
            if (shared_table_ready() != 0) return -ENOMEM;
            return linux_result(guest_futex_table_requeue(&key, wake_count,
                requeue_count, &second_key, compare, address, expected));
        }
    }
    error = pthread_mutex_lock(&futex_lock);
    if (error != 0) return -(int32_t)linux_errno_number(error);
    __sync_synchronize();
    if (compare && *(volatile uint32_t *)address != expected) {
        pthread_mutex_unlock(&futex_lock);
        return -EAGAIN;
    }
    for (waiter = futex_waiters; waiter != 0; waiter = waiter->next) {
        if (waiter->address != address || waiter->woken) continue;
        if (woken < wake_count) {
            waiter->woken = 1;
            sem_post(&waiter->semaphore);
            woken++;
            affected++;
        } else if (requeued < requeue_count) {
            waiter->address = second_address;
            requeued++;
            affected++;
        }
        if (woken == wake_count && requeued == requeue_count) break;
    }
    pthread_mutex_unlock(&futex_lock);
    return affected;
}

int32_t linux_futex(uint32_t *address, uint32_t operation, uint32_t value,
    const void *guest_timeout, uint32_t *second_address, uint32_t bitset)
{
    uint32_t command = operation & LINUX_FUTEX_CMD_MASK;
    uint32_t flags = operation & ~LINUX_FUTEX_CMD_MASK;
    int private_flag = (operation & LINUX_FUTEX_PRIVATE_FLAG) != 0;

    if ((flags & ~(LINUX_FUTEX_PRIVATE_FLAG |
            LINUX_FUTEX_CLOCK_REALTIME)) != 0) return -EINVAL;
    if ((operation & LINUX_FUTEX_CLOCK_REALTIME) != 0 &&
        command != LINUX_FUTEX_WAIT_BITSET) return -38;
    switch (command) {
    case LINUX_FUTEX_WAIT:
        return futex_wait(address, value, guest_timeout,
            LINUX_FUTEX_BITSET_MATCH_ANY, 0, private_flag);
    case LINUX_FUTEX_WAKE:
        if (value > INT_MAX) return -EINVAL;
        return futex_wake(address, (int)value,
            LINUX_FUTEX_BITSET_MATCH_ANY, private_flag);
    case LINUX_FUTEX_REQUEUE:
        if (value > INT_MAX || (uintptr_t)guest_timeout > INT_MAX)
            return -EINVAL;
        return futex_requeue(address, (int)value,
            (int)(uintptr_t)guest_timeout, second_address, 0, 0,
            private_flag);
    case LINUX_FUTEX_CMP_REQUEUE:
        if (value > INT_MAX || (uintptr_t)guest_timeout > INT_MAX)
            return -EINVAL;
        return futex_requeue(address, (int)value,
            (int)(uintptr_t)guest_timeout, second_address, 1, bitset,
            private_flag);
    case LINUX_FUTEX_WAIT_BITSET:
        return futex_wait(address, value, guest_timeout, bitset,
            (operation & LINUX_FUTEX_CLOCK_REALTIME) != 0 ? 2 : 1,
            private_flag);
    case LINUX_FUTEX_WAKE_BITSET:
        if (value > INT_MAX) return -EINVAL;
        return futex_wake(address, (int)value, bitset, private_flag);
    default:
        return -38;
    }
}

/*
 * Robust futex lists (set_robust_list), walked the way Linux's
 * exit_robust_list does when a thread dies: struct robust_list_head is
 * { next, futex_offset, list_op_pending }, each entry's first word is the
 * next pointer (bit 0 the PI flag), and an entry's futex word is at
 * entry + futex_offset.  A word whose tid bits name the dying thread
 * becomes OWNER_DIED, keeping WAITERS, and with WAITERS one waiter is
 * woken (a wake routed by memory, as Linux's shared-form wake).  At most
 * 2048 entries; list_op_pending last.  Guest memory is checked against
 * the mapping registry before every access (it must be mapped read-write
 * or the CAS would fault the core): a failed check ends the walk
 * silently, as a fault does on Linux.
 */
int32_t linux_set_robust_list(uint32_t head, uint32_t length)
{
    if (length != LINUX_ROBUST_HEAD_SIZE) return -EINVAL;
    guest_thread_robust_set(head, length);
    return 0;
}

int32_t linux_get_robust_list(int32_t tid, uint32_t *head_out,
    uint32_t *length_out)
{
    uint32_t head, length;
    if (tid < 0) return -ESRCH;
    if (guest_thread_robust_get(tid, &head, &length) != 0) {
        /* Not ours: another process's (whose core keeps it) or none. */
        pid_t qnx_pid;
        int qnx_tid;
        enum guest_pid_kind kind;
        return guest_pid_resolve(tid, &qnx_pid, &qnx_tid, &kind) == 0 ?
            -EPERM : -ESRCH;
    }
    if (guest_memory_range_writable((uintptr_t)head_out, 4, 0) != 1 ||
        guest_memory_range_writable((uintptr_t)length_out, 4, 0) != 1)
        return -EFAULT;
    *head_out = head;
    *length_out = LINUX_ROBUST_HEAD_SIZE;   /* Linux: sizeof(*head) */
    return 0;
}

/* One aligned guest word, checked first: 0, or -1 (end the walk). */
static int robust_read(uint32_t address, uint32_t *value, int from_signal)
{
    if ((address & 3u) != 0 ||
        guest_memory_range_writable(address, 4, from_signal) != 1)
        return -1;
    *value = *(volatile uint32_t *)(uintptr_t)address;
    return 0;
}

/* Linux's handle_futex_death. */
static void robust_owner_died(uint32_t address, int32_t tid, int pi,
    int from_signal)
{
    volatile uint32_t *word = (volatile uint32_t *)(uintptr_t)address;
    uint32_t old;
    if ((address & 3u) != 0 ||
        guest_memory_range_writable(address, 4, from_signal) != 1)
        return;
    for (;;) {
        old = *word;
        if ((old & LINUX_FUTEX_TID_MASK) != (uint32_t)tid) return;
        if (__sync_bool_compare_and_swap(word, old,
                (old & LINUX_FUTEX_WAITERS) | LINUX_FUTEX_OWNER_DIED))
            break;
    }
    if (!pi && (old & LINUX_FUTEX_WAITERS) != 0)
        (void)linux_futex_wake_routed((uint32_t *)(uintptr_t)address, 1,
            from_signal);
}

void linux_futex_robust_exit(uint32_t head, int32_t guest_tid,
    int from_signal)
{
    uint32_t entry, next = 0, offset, pending;
    int entry_pi, next_pi, pending_pi, limit = LINUX_ROBUST_LIST_LIMIT;
    if (head == 0 || guest_tid <= 0) return;
    if (robust_read(head, &entry, from_signal) != 0 ||
        robust_read(head + 4u, &offset, from_signal) != 0 ||
        robust_read(head + 8u, &pending, from_signal) != 0)
        return;
    entry_pi = (int)(entry & 1u);
    entry &= ~1u;
    pending_pi = (int)(pending & 1u);
    pending &= ~1u;
    while (entry != head) {
        /* Fetch the next entry before the word is changed: once it is,
           another thread may free the entry. */
        int failed = robust_read(entry, &next, from_signal);
        next_pi = (int)(next & 1u);
        next &= ~1u;
        if (entry != pending)
            robust_owner_died(entry + offset, guest_tid, entry_pi,
                from_signal);
        if (failed) return;
        entry = next;
        entry_pi = next_pi;
        if (--limit == 0) break;
    }
    if (pending != 0)
        robust_owner_died(pending + offset, guest_tid, pending_pi,
            from_signal);
}

static void robust_visit(uint32_t head, int32_t tid, int from_signal)
{
    linux_futex_robust_exit(head, tid, from_signal);
}

/*
 * Every guest thread's list, for a whole-process end (exit_group, a fatal
 * signal) or execve.  Linux stops the other threads first; this walks
 * their lists while they may still run (a thread could take or release a
 * lock during the walk).  That race is accepted: the process is ending,
 * and stopping its threads would cost a round trip per thread.  One walk
 * at a time: a fault in a walk re-enters through the trap handler's
 * fatal path, which then finds the flag set and goes on to exit.
 */
void linux_futex_robust_exit_all(int from_signal)
{
    if (__sync_lock_test_and_set(&robust_walking, 1) != 0) return;
    guest_thread_robust_for_each(robust_visit, from_signal);
    __sync_lock_release(&robust_walking);
}
