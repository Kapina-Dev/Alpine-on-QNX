/*
 * Device-wide shared futex waiter table (Phase 6 part 2).
 *
 * LAYOUT
 *
 * One /dev/shmem object per user ("/linuxemu-futex-<uid>-v1", or
 * LINUXEMU_GUEST_FUTEX_TABLE), zero-filled at creation, which is a valid
 * empty table:
 *   header   magic, the shared claim cursor, the shared sequence counter
 *   index    SLOTS pairs (ctl, hash): ctl is the only word whose value
 *            carries state; hash is the slot's key hash.  Kept dense so a
 *            wake scans 8 KiB, not every slot.
 *   slots    SLOTS waiter records: key (8 words), bitset, waiter QNX pid,
 *            the waiter's start time (two words), sem_ready, the owner
 *            token (a nonce from the shared counter, fresh per wait, so
 *            two threads of one pid differ), and a process-shared sem_t
 *            the waiter sleeps on.  Written only
 *            while the writer holds the slot (HELD), read as a snapshot.
 * Every change is one __sync CAS or atomic add on one aligned 32-bit word
 * (ARMv7 ldrex/strex).  The semaphore is not a lock: posting it and dying
 * leaves nothing held.  There are no buckets to keep consistent: a waiter
 * takes any free slot (the cursor spreads claims), and wakes and requeues
 * scan the whole index, comparing the hash first.  So a requeue rewrites
 * a slot's key in place and nothing else has to move.
 *
 * SLOT STATES (ctl)
 *
 *   FREE        0.  waiter field 0 (every way into FREE clears it).
 *   HELD(P)     bit 31 set, low 31 bits = QNX pid P, the only writer of
 *               the fields: the waiter claiming or releasing its slot, a
 *               requeuer rewriting the key, a reclaimer clearing a dead
 *               waiter's slot.  Taken from P by others only once P is dead.
 *   WAITING(s)  published, the waiter sleeps (or is about to).
 *   WOKEN(s)    a waker marked it; the waiter frees it.
 * WAITING and WOKEN are (state << 28 | seq), seq 28 bits from the shared
 * counter, fresh on every publish, so a CAS from a value read earlier
 * fails if the slot was released and taken again in between (no ABA).
 * A slot is read as a snapshot: ctl, barrier, hash and fields, barrier,
 * ctl again, retried until both ctl reads agree.
 *
 * TRANSITIONS (CAS on ctl)
 *
 *   claim     FREE -> HELD(me) at the slot the cursor gives (atomic add
 *             on header.next, cyclic over the usable slots); busy slots it
 *             passes are judged and reclaimed if dead (see LIVENESS).
 *   publish   me writes key, hash, bitset, waiter=me, start, owner=my
 *             token; initialises
 *             the semaphore once per slot lifetime (sem_ready) or drains
 *             stray posts; HELD(me) -> WAITING(s).
 *   wake      WAITING(s) of a live waiter with the key and a common bitset
 *             bit -> WOKEN(s), then sem_post.  Counted only on success.
 *   requeue   the first wake_count matches as wake; the next requeue_count
 *             WAITING(s) -> HELD(me), write the new key and hash,
 *             HELD(me) -> WAITING(s') with a new seq.  The waiter's
 *             bitset, pid and semaphore stay.
 *   release   the waiter: WAITING/WOKEN(s) -> HELD(me) (woken if it was
 *             WOKEN), clear the waiter field, HELD(me) -> FREE.  If it
 *             finds HELD(R) (a requeuer at work) it waits for R, or, if R
 *             is dead, takes the slot over and counts as woken.  Only its
 *             own slot: the owner token in a snapshot must be its own
 *             before the CAS, and is checked again once HELD(me) (a
 *             mismatch then: HELD(me) -> the ctl it saw, nothing else
 *             touched).  Its slot can have become another's when exec
 *             freed it (release_process) and the exec failed; a slot not
 *             its own is left alone (a dead requeuer's: recovered) and
 *             the release counts as not woken.
 *   reclaim   anyone, for a dead waiter's WAITING/WOKEN(s): -> HELD(me),
 *             clear, -> FREE.
 *   sweep     an exec'd image at start-up (single-threaded), for its own
 *             pid: every HELD(me) is left by the old image (a thread
 *             killed by the exec mid-claim or mid-requeue): recovered as
 *             below; every WAITING/WOKEN(s) whose waiter is me: reclaimed.
 *   recover   anyone, for HELD(X) with X dead: -> HELD(me); if the waiter
 *             field names a live process other than X (X was a requeuer)
 *             -> WOKEN(s') and post (a spurious wake: the key may be half
 *             rewritten); else (X was the claimer, releaser or a
 *             reclaimer) clear, -> FREE.
 *
 * NO LOST WAKES
 *
 * The waiter publishes WAITING (the CAS is a full barrier), then re-reads
 * the word: changed -> release, -EAGAIN (0 if a waker marked it WOKEN in
 * between).  The waker changes the word before calling wake, which starts
 * with a full barrier and then reads ctl.  Either the waiter's re-read
 * sees the new word, or the waker's scan sees WAITING: never neither.
 * A scan that sees WAITING reads the hash and fields only after a
 * barrier, so it sees the key that publish wrote.
 * A requeuer holding the slot briefly hides it from wakes of both keys;
 * that orders those wakes before the requeue (the old key) or after
 * (the new key) the requeue, which Linux also allows.
 *
 * SLICED SLEEPS (recovery for wakes that never post)
 *
 * The waiter sleeps in slices of at most SLICE_MS.  At each slice end it
 * returns 0 if its slot reads WOKEN (a waker died between its CAS and its
 * post, or a robust-list wake from signal context was skipped) or the
 * word no longer equals the expected value (a spurious-looking return
 * Linux allows), else sleeps on until the guest deadline.  A post that
 * finds the slot still WAITING (a late post meant for an earlier waiter
 * of the slot, or the signal path's) only makes it check again.
 *
 * LIVENESS
 *
 * A waiter is alive while kill(pid, 0) does not say ESRCH and, unless the
 * caller is in signal context or either start time is unknown (0), the
 * identity callback gives the start time the waiter stored (the pid
 * table's rule; a match read within HINT_MS by this thread counts, since
 * QNX doesn't hand a pid out again within a second).  The caller's own
 * pid is alive.  An exited but unreaped child still answers kill(pid, 0)
 * and keeps its slot.  Dead waiters are never counted by a wake and their
 * slots are reclaimed by whoever meets them with a matching key (wake,
 * requeue) or passes them (claim; wake and requeue scans also judge
 * every WOKEN slot).  A HELD(X) slot is judged on kill(X, 0) alone.
 *
 * TABLE FULL
 *
 * A waiter with no free slot (or no table) polls the word every POLL_MS
 * until it changes (0), the deadline passes (-ETIMEDOUT) or a signal
 * arrives (-EINTR), and records the diagnostic futex_table_full.
 */
#include "guest_futex_table.h"
#include "linux_diagnostics.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define TABLE_MAGIC 0x4c465431u          /* "LFT1", layout v1 */
#define SLOTS 1024u
#define SEM_READY 0x53454d31u            /* "SEM1" */
#define SLICE_MS 1000
#define POLL_MS 1
#define HINT_MS 1000
#define HINTS 16
#define RETRIES 64
#define LINUX_NR_FUTEX 240u

#define CTL_HELD 0x80000000u
#define CTL_STATE_SHIFT 28
#define CTL_SEQ_MASK 0x0fffffffu
enum { ST_FREE = 0, ST_WAITING = 1, ST_WOKEN = 2, ST_HELD = 8 };

#define KEY_WORDS (sizeof(struct guest_futex_key) / sizeof(uint32_t))

struct index_entry {
    volatile uint32_t ctl;
    volatile uint32_t hash;
};

struct slot {
    volatile uint32_t key[KEY_WORDS];
    volatile uint32_t bitset;
    volatile int32_t waiter;
    volatile uint32_t start_lo;
    volatile uint32_t start_hi;
    volatile uint32_t sem_ready;
    volatile uint32_t owner;             /* the waiter's token, 0 if FREE */
    uint32_t reserved[2];
    sem_t sem;
};

struct table {
    volatile uint32_t magic;
    volatile uint32_t next;
    volatile uint32_t seq;
    uint32_t reserved[13];
    struct index_entry index[SLOTS];
    struct slot slots[SLOTS];
};

struct snap {
    uint32_t ctl;
    uint32_t hash;
    uint32_t key[KEY_WORDS];
    uint32_t bitset;
    pid_t waiter;
    uint64_t start;
    uint32_t owner;
};

static struct table *table;
static unsigned limit = SLOTS;
static uint64_t (*identity_fn)(pid_t);
static void (*begin_fn)(sem_t *);
static int (*end_fn)(void);

void guest_futex_table_set_identity(uint64_t (*identity)(pid_t))
{
    identity_fn = identity;
}

void guest_futex_table_set_signal_hooks(void (*begin)(sem_t *),
    int (*end)(void))
{
    begin_fn = begin;
    end_fn = end;
}

void guest_futex_table_set_limit(unsigned slots)
{
    limit = slots == 0 ? 1 : slots > SLOTS ? SLOTS : slots;
}

static int open_table(int create)
{
    char name[256];
    const char *env = getenv("LINUXEMU_GUEST_FUTEX_TABLE");
    struct stat st;
    struct table *map;
    uint32_t magic;
    int fd;

    if (table != NULL) return 0;
    if (env != NULL && env[0] != '\0') {
        if (strlen(env) >= sizeof(name)) return -ENAMETOOLONG;
        strcpy(name, env);
    } else {
        snprintf(name, sizeof(name), "/linuxemu-futex-%u-v1",
            (unsigned)getuid());
    }
    fd = shm_open(name, O_RDWR | (create ? O_CREAT : 0), 0600);
    if (fd < 0) return -errno;
    if (fstat(fd, &st) != 0) goto fail;
    if (st.st_size == 0 && !create) {
        close(fd);
        return -ENOENT;
    }
    if (st.st_size == 0 && ftruncate(fd, sizeof(struct table)) != 0)
        goto fail;
    if (st.st_size != 0 && (size_t)st.st_size < sizeof(struct table)) {
        close(fd);
        return -EPROTO;
    }
    map = mmap(NULL, sizeof(struct table), PROT_READ | PROT_WRITE,
        MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) goto fail;
    close(fd);                         /* the mapping costs no descriptor */
    magic = __sync_val_compare_and_swap(&map->magic, 0u, TABLE_MAGIC);
    if (magic != 0 && magic != TABLE_MAGIC) {
        munmap(map, sizeof(struct table));
        return -EPROTO;
    }
    if (__sync_val_compare_and_swap(&table, NULL, map) != NULL)
        munmap(map, sizeof(struct table));
    return 0;
fail:
    {
        int error = errno;
        close(fd);
        return -error;
    }
}

int guest_futex_table_open(void)
{
    return open_table(1);
}

static int ctl_state(uint32_t ctl)
{
    if (ctl & CTL_HELD) return ST_HELD;
    return (int)(ctl >> CTL_STATE_SHIFT);
}

static pid_t ctl_holder(uint32_t ctl)
{
    return (pid_t)(ctl & ~CTL_HELD);
}

static uint32_t held_by(pid_t pid)
{
    return CTL_HELD | (uint32_t)pid;
}

static uint32_t make_ctl(int state, uint32_t seq)
{
    return ((uint32_t)state << CTL_STATE_SHIFT) | (seq & CTL_SEQ_MASK);
}

static uint32_t new_seq(void)
{
    return __sync_add_and_fetch(&table->seq, 1u) & CTL_SEQ_MASK;
}

static int cas(volatile uint32_t *word, uint32_t from, uint32_t to)
{
    return __sync_bool_compare_and_swap(word, from, to);
}

static uint32_t hash_of(const uint32_t *key)
{
    uint32_t h = 0x811c9dc5u;
    unsigned i;
    for (i = 0; i < KEY_WORDS; ++i) {
        h ^= key[i];
        h *= 0x9e3779b1u;
        h ^= h >> 15;
    }
    return h;
}

static void key_words(const struct guest_futex_key *key, uint32_t *words)
{
    memcpy(words, key, sizeof(*key));
}

static void read_slot(unsigned i, struct snap *s)
{
    struct slot *slot = &table->slots[i];
    unsigned k;
    uint32_t again;
    do {
        s->ctl = table->index[i].ctl;
        __sync_synchronize();
        s->hash = table->index[i].hash;
        for (k = 0; k < KEY_WORDS; ++k) s->key[k] = slot->key[k];
        s->bitset = slot->bitset;
        s->waiter = slot->waiter;
        s->start = (uint64_t)slot->start_hi << 32 | slot->start_lo;
        s->owner = slot->owner;
        __sync_synchronize();
        again = table->index[i].ctl;
    } while (again != s->ctl);
}

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)ts.tv_sec * 1000u + (uint32_t)(ts.tv_nsec / 1000000);
}

static void napus(long us)
{
    struct timespec ts;
    ts.tv_sec = us / 1000000;
    ts.tv_nsec = (us % 1000000) * 1000;
    nanosleep(&ts, NULL);
}

/* kill() only: safe in a signal handler. */
static int pid_alive(pid_t pid, pid_t self)
{
    if (pid == self) return 1;
    return kill(pid, 0) == 0 || errno != ESRCH;
}

/* Start times this thread matched lately (identity_fn costs a
   /proc/<pid>/as open, 1-2 ms): a match younger than HINT_MS stands in
   for a fresh read, as in guest_pid.c; a mismatch is decided fresh. */
struct hint {
    pid_t pid;                         /* 0: empty */
    uint32_t at;
    uint64_t start;
};
static __thread struct hint hints[HINTS];
static __thread unsigned hint_next;

static int waiter_alive(pid_t waiter, uint64_t start, pid_t self,
    int from_signal)
{
    uint64_t now;
    uint32_t at;
    unsigned i;
    if (waiter <= 0) return 0;
    if (!pid_alive(waiter, self)) return 0;
    if (waiter == self || from_signal || identity_fn == NULL || start == 0)
        return 1;
    at = now_ms();
    for (i = 0; i < HINTS; ++i)
        if (hints[i].pid == waiter && (uint32_t)(at - hints[i].at) < HINT_MS
            && hints[i].start == start)
            return 1;
    now = identity_fn(waiter);
    if (now == 0) return 1;            /* unknown: kill() alone decides */
    if (now != start) return 0;
    hints[hint_next].pid = waiter;
    hints[hint_next].at = at;
    hints[hint_next].start = now;
    hint_next = (hint_next + 1) % HINTS;
    return 1;
}

/* With the slot HELD by self: clear it and free it. */
static void free_held(unsigned i, pid_t self)
{
    table->slots[i].waiter = 0;
    table->slots[i].owner = 0;
    table->index[i].hash = 0;
    __sync_synchronize();
    cas(&table->index[i].ctl, held_by(self), 0u);
}

/* A dead waiter's WAITING/WOKEN slot seen as ctl. */
static void reclaim(unsigned i, uint32_t ctl, pid_t self)
{
    if (cas(&table->index[i].ctl, ctl, held_by(self))) free_held(i, self);
}

/* HELD(X) seen as ctl, X dead: free it, or, if X was a requeuer of a live
   waiter, mark it woken and post (a spurious wake). */
static void recover(unsigned i, uint32_t ctl, pid_t self, int from_signal)
{
    struct slot *slot = &table->slots[i];
    pid_t waiter;
    if (!cas(&table->index[i].ctl, ctl, held_by(self))) return;
    waiter = slot->waiter;
    if (waiter != 0 && waiter != ctl_holder(ctl) &&
        waiter_alive(waiter,
            (uint64_t)slot->start_hi << 32 | slot->start_lo, self,
            from_signal)) {
        cas(&table->index[i].ctl, held_by(self),
            make_ctl(ST_WOKEN, new_seq()));
        sem_post(&slot->sem);
        return;
    }
    free_held(i, self);
}

/* Claim a usable slot for self: its index, or -1 when full. */
static int claim(pid_t self)
{
    unsigned n = limit, k, i;
    uint32_t start = __sync_fetch_and_add(&table->next, 1u);
    for (k = 0; k < n; ++k) {
        uint32_t ctl;
        i = (start + k) % n;
        ctl = table->index[i].ctl;
        if (ctl == 0) {
            if (cas(&table->index[i].ctl, 0u, held_by(self))) return (int)i;
            continue;
        }
        if (ctl_state(ctl) == ST_HELD) {
            pid_t holder = ctl_holder(ctl);
            if (holder != self && !pid_alive(holder, self))
                recover(i, ctl, self, 0);
        } else {
            struct snap s;
            read_slot(i, &s);
            /* kill() alone: a claim never pays for start-time reads */
            if (s.ctl == ctl && !waiter_alive(s.waiter, s.start, self, 1))
                reclaim(i, ctl, self);
        }
        if (table->index[i].ctl == 0 &&
            cas(&table->index[i].ctl, 0u, held_by(self)))
            return (int)i;
    }
    return -1;
}

static int deadline_passed(const struct timespec *deadline)
{
    struct timespec now;
    if (deadline == NULL) return 0;
    clock_gettime(CLOCK_REALTIME, &now);
    return now.tv_sec > deadline->tv_sec ||
        (now.tv_sec == deadline->tv_sec && now.tv_nsec >= deadline->tv_nsec);
}

/* now + ms on CLOCK_REALTIME, capped at deadline. */
static void slice_end(struct timespec *end, long ms,
    const struct timespec *deadline)
{
    clock_gettime(CLOCK_REALTIME, end);
    end->tv_nsec += ms * 1000000L;
    while (end->tv_nsec >= 1000000000L) {
        end->tv_sec++;
        end->tv_nsec -= 1000000000L;
    }
    if (deadline != NULL && (deadline->tv_sec < end->tv_sec ||
        (deadline->tv_sec == end->tv_sec &&
         deadline->tv_nsec < end->tv_nsec)))
        *end = *deadline;
}

/* No slot: poll the word.  A private semaphore lets the signal path
   interrupt the sleep through the same hooks. */
static int32_t poll_wait(volatile uint32_t *word, uint32_t expected,
    const struct timespec *deadline)
{
    static const uint32_t args[6];
    struct timespec until;
    sem_t sem;
    int32_t result;
    linux_diag_record(LINUX_NR_FUTEX, 0, "futex_table_full", args);
    if (sem_init(&sem, 0, 0) != 0) return -errno;
    if (begin_fn != NULL) begin_fn(&sem);
    for (;;) {
        __sync_synchronize();
        if (*word != expected) { result = 0; break; }
        if (deadline_passed(deadline)) { result = -ETIMEDOUT; break; }
        slice_end(&until, POLL_MS, deadline);
        if (sem_timedwait(&sem, &until) == 0 || errno == EINTR) {
            if (end_fn != NULL && end_fn()) {
                sem_destroy(&sem);
                return -EINTR;
            }
            if (begin_fn != NULL) begin_fn(&sem);
        }
    }
    if (end_fn != NULL) end_fn();
    sem_destroy(&sem);
    return result;
}

/* The waiter (token) gives its slot back: 1 if it had been woken (or its
   slot recovered from a dead requeuer, a spurious wake), else 0.  A slot
   that is no longer its own (freed by release_process at an exec that
   then failed, and maybe claimed again) is left to its new owner: 0. */
static int release(unsigned i, pid_t self, uint32_t token)
{
    for (;;) {
        uint32_t ctl = table->index[i].ctl;
        int state = ctl_state(ctl);
        if (state == ST_WAITING || state == ST_WOKEN) {
            struct snap s;
            read_slot(i, &s);
            if (s.ctl != ctl) continue;
            if (s.owner != token) return 0;
            if (cas(&table->index[i].ctl, ctl, held_by(self))) {
                /* ctl carries a fresh seq per publish, so the snapshot
                   was this slot's; check again for a seq that wrapped */
                if (table->slots[i].owner != token) {
                    cas(&table->index[i].ctl, held_by(self), ctl);
                    return 0;
                }
                free_held(i, self);
                return state == ST_WOKEN;
            }
        } else if (state == ST_HELD) {
            pid_t holder = ctl_holder(ctl);
            if (holder != self && !pid_alive(holder, self)) {
                /* a dead holder's fields stay put */
                if (table->slots[i].owner != token) {
                    recover(i, ctl, self, 0);
                    return 0;
                }
                if (cas(&table->index[i].ctl, ctl, held_by(self))) {
                    free_held(i, self);
                    return 1;
                }
                continue;
            }
            napus(100);                /* a requeuer, or a new claimer */
        } else {
            return 0;                  /* freed by release_process */
        }
    }
}

int32_t guest_futex_table_wait(const struct guest_futex_key *key,
    volatile uint32_t *word, uint32_t expected, uint32_t bitset,
    const struct timespec *deadline)
{
    struct slot *slot;
    struct timespec until;
    uint32_t words[KEY_WORDS];
    uint64_t start;
    pid_t self = getpid();
    int32_t result;
    uint32_t token;
    unsigned k;
    int i, ended = 0;

    if (bitset == 0) return -EINVAL;
    if (guest_futex_table_open() != 0 || (i = claim(self)) < 0)
        return poll_wait(word, expected, deadline);
    slot = &table->slots[i];
    key_words(key, words);
    start = identity_fn != NULL ? identity_fn(self) : 0;
    for (k = 0; k < KEY_WORDS; ++k) slot->key[k] = words[k];
    slot->bitset = bitset;
    slot->waiter = self;
    slot->start_lo = (uint32_t)start;
    slot->start_hi = (uint32_t)(start >> 32);
    do token = __sync_add_and_fetch(&table->seq, 1u); while (token == 0);
    slot->owner = token;
    table->index[i].hash = hash_of(words);
    if (slot->sem_ready != SEM_READY) {
        if (sem_init(&slot->sem, 1, 0) != 0) {
            free_held((unsigned)i, self);
            return poll_wait(word, expected, deadline);
        }
        slot->sem_ready = SEM_READY;
    } else {
        while (sem_trywait(&slot->sem) == 0) {}
    }
    cas(&table->index[i].ctl, held_by(self), make_ctl(ST_WAITING, new_seq()));
    __sync_synchronize();
    if (*word != expected)
        return release((unsigned)i, self, token) ? 0 : -EAGAIN;

    if (begin_fn != NULL) begin_fn(&slot->sem);
    for (;;) {
        uint32_t ctl;
        int rc;
        slice_end(&until, SLICE_MS, deadline);
        rc = sem_timedwait(&slot->sem, &until) == 0 ? 0 : errno;
        ctl = table->index[i].ctl;
        if (ctl_state(ctl) == ST_WOKEN) { result = 0; break; }
        if (ctl_state(ctl) == ST_HELD && ctl_holder(ctl) != self &&
            !pid_alive(ctl_holder(ctl), self)) {
            result = 0;                /* a requeuer died: spurious */
            break;
        }
        if (rc == 0 || rc == EINTR) {
            /* a stray post, or a signal */
            if (end_fn != NULL && end_fn()) {
                ended = 1;
                result = -EINTR;
                break;
            }
            if (begin_fn != NULL) begin_fn(&slot->sem);
            continue;
        }
        if (rc != ETIMEDOUT) napus(POLL_MS * 1000);
        __sync_synchronize();
        if (*word != expected) { result = 0; break; }
        if (deadline_passed(deadline)) { result = -ETIMEDOUT; break; }
    }
    if (!ended && end_fn != NULL) end_fn();
    return release((unsigned)i, self, token) ? 0 : result;
}

#ifdef GUEST_FUTEX_TESTING
static void test_die_after_mark(void)
{
    const char *env = getenv("GUEST_FUTEX_TEST_DIE_AFTER_MARK");
    if (env != NULL && strcmp(env, "1") == 0) kill(getpid(), SIGKILL);
}
#endif

/* Mark slot i (seen WAITING as ctl) woken and post it: 1 on success. */
static int wake_slot(unsigned i, uint32_t ctl)
{
    if (!cas(&table->index[i].ctl, ctl,
            make_ctl(ST_WOKEN, ctl & CTL_SEQ_MASK)))
        return 0;
#ifdef GUEST_FUTEX_TESTING
    test_die_after_mark();
#endif
    sem_post(&table->slots[i].sem);
    return 1;
}

/* Move slot i (seen WAITING as ctl) to the key `words`: 1 on success. */
static int move_slot(unsigned i, uint32_t ctl, const uint32_t *words,
    uint32_t hash, pid_t self)
{
    struct slot *slot = &table->slots[i];
    unsigned k;
    if (!cas(&table->index[i].ctl, ctl, held_by(self))) return 0;
    for (k = 0; k < KEY_WORDS; ++k) slot->key[k] = words[k];
    table->index[i].hash = hash;
    cas(&table->index[i].ctl, held_by(self), make_ctl(ST_WAITING, new_seq()));
    return 1;
}

/* The scan wake and requeue share.  Wakes up to wake_count live WAITING
   waiters of `key` whose bitset meets `bitset`, then moves up to
   move_count more to `to`.  Reclaims dead slots of the key and recovers
   HELD slots of dead holders on the way.  The number affected. */
static int32_t scan(const struct guest_futex_key *key, uint32_t bitset,
    int wake_count, int move_count, const struct guest_futex_key *to,
    int from_signal)
{
    uint32_t words[KEY_WORDS], to_words[KEY_WORDS], hash, to_hash = 0;
    pid_t self = getpid();
    int woken = 0, moved = 0;
    unsigned i;

    key_words(key, words);
    hash = hash_of(words);
    if (to != NULL) {
        key_words(to, to_words);
        to_hash = hash_of(to_words);
    }
    __sync_synchronize();              /* the word change before the scan */
    for (i = 0; i < SLOTS; ++i) {
        int tries;
        if (woken >= wake_count && moved >= move_count) break;
        for (tries = 0; tries < RETRIES; ++tries) {
            uint32_t ctl = table->index[i].ctl;
            struct snap s;
            int state = ctl_state(ctl);
            if (ctl == 0) break;
            if (state == ST_HELD) {
                pid_t holder = ctl_holder(ctl);
                if (holder != self && !pid_alive(holder, self))
                    recover(i, ctl, self, from_signal);
                break;
            }
            /* Order the hash load after the ctl load (ARMv7 reorders
               loads): a waker that sees WAITING must see that publish's
               hash, or it could skip a live waiter and lose the wake. */
            __sync_synchronize();
            if (table->index[i].hash != hash) {
                /* A WOKEN slot is short-lived, so judging it costs little;
                   one recovered from a dead requeuer may carry a half-
                   rewritten key no wake would match. */
                if (state == ST_WOKEN) {
                    read_slot(i, &s);
                    if (s.ctl == ctl &&
                        !waiter_alive(s.waiter, s.start, self, 1))
                        reclaim(i, ctl, self);
                }
                break;
            }
            read_slot(i, &s);
            if (s.ctl != ctl) continue;
            if (s.hash != hash || memcmp(s.key, words, sizeof(words)) != 0)
                break;
            if (!waiter_alive(s.waiter, s.start, self, from_signal)) {
                reclaim(i, ctl, self);
                break;
            }
            if (state != ST_WAITING) break;
            if (woken < wake_count) {
                if ((s.bitset & bitset) == 0) break;
                if (wake_slot(i, ctl)) { ++woken; break; }
                continue;
            }
            if (move_slot(i, ctl, to_words, to_hash, self)) {
                ++moved;
                break;
            }
        }
    }
    return woken + moved;
}

int32_t guest_futex_table_wake(const struct guest_futex_key *key,
    int count, uint32_t bitset, int from_signal)
{
    int saved = errno;
    int32_t woken;
    if (count <= 0 || bitset == 0) return 0;
    if (table == NULL && (from_signal || guest_futex_table_open() != 0))
        return 0;
    woken = scan(key, bitset, count, 0, NULL, from_signal);
    errno = saved;
    return woken;
}

int32_t guest_futex_table_requeue(const struct guest_futex_key *key,
    int wake_count, int requeue_count,
    const struct guest_futex_key *key2, int compare,
    volatile uint32_t *word, uint32_t expected)
{
    if (wake_count < 0 || requeue_count < 0 || key2 == NULL) return -EINVAL;
    __sync_synchronize();
    if (compare && *word != expected) return -EAGAIN;
    if (wake_count == 0 && requeue_count == 0) return 0;
    if (guest_futex_table_open() != 0) return 0;
    return scan(key, 0xffffffffu, wake_count, requeue_count, key2, 0);
}

void guest_futex_table_release_process(pid_t pid)
{
    pid_t self = getpid();
    unsigned i;
    if (table == NULL) return;
    for (i = 0; i < SLOTS; ++i) {
        uint32_t ctl = table->index[i].ctl;
        struct snap s;
        int state = ctl_state(ctl);
        if (state != ST_WAITING && state != ST_WOKEN) continue;
        read_slot(i, &s);
        if (s.ctl == ctl && s.waiter == pid) reclaim(i, ctl, self);
    }
}

void guest_futex_table_exec_sweep(void)
{
    pid_t self = getpid();
    unsigned i;
    if (open_table(0) != 0) return;    /* no table: nothing left behind */
    for (i = 0; i < SLOTS; ++i) {
        uint32_t ctl = table->index[i].ctl;
        int state = ctl_state(ctl);
        if (ctl == 0) continue;
        if (state == ST_HELD) {
            /* nothing of this image holds a slot yet: the old image's */
            if (ctl_holder(ctl) == self) recover(i, ctl, self, 0);
        } else {
            struct snap s;
            read_slot(i, &s);
            if (s.ctl == ctl && s.waiter == self) reclaim(i, ctl, self);
        }
    }
}

#ifdef GUEST_FUTEX_TESTING
int guest_futex_table_test_claim(void)
{
    if (guest_futex_table_open() != 0) return -1;
    return claim(getpid());
}
#endif

int guest_futex_table_audit(unsigned *in_use, unsigned *dead)
{
    pid_t self = getpid();
    unsigned i, used = 0, gone = 0;
    int error = guest_futex_table_open();
    if (error != 0) return error;
    for (i = 0; i < SLOTS; ++i) {
        struct snap s;
        read_slot(i, &s);
        if (s.ctl == 0) continue;
        ++used;
        if (ctl_state(s.ctl) == ST_HELD) {
            if (!pid_alive(ctl_holder(s.ctl), self)) ++gone;
        } else if (!waiter_alive(s.waiter, s.start, self, 0)) {
            ++gone;
        }
    }
    *in_use = used;
    *dead = gone;
    return 0;
}
