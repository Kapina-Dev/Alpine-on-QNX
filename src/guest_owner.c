/*
 * The owner store (Phase 6 part 3): guest file owners per rootfs.
 *
 * LAYOUT
 *
 * <root>/.linuxemu-owners, mode 0600, fixed size, mapped MAP_SHARED:
 *   header   64 bytes: magic "LXOW", version 2, the host dev and inode
 *            (lo, hi) of the rootfs directory, capacity 65536, the writer
 *            lock word, the live-entry count, the table generation, the
 *            lock holder's start time (under its own seq), the count of
 *            slots in use, reserved words.
 *   entries  65536 x 32 bytes {seq, writer_pid, dev, ino_lo, ino_hi, uid,
 *            gid, pad}, an open-addressing table with linear probing on a
 *            hash of (dev, ino).
 * An entry is EMPTY when its key (dev, ino_lo, ino_hi) is all zero (a
 * zero-filled file is an empty table), LIVE when uid or gid is nonzero,
 * and a TOMBSTONE otherwise (a key with 0:0: removed).  The file never
 * grows; an insert with no free slot is -ENOSPC.  (qnx6 is not sparse, so
 * creating the store writes about 2 MiB.)
 *
 * WRITERS serialise on header.lock: acquired by CAS 0 -> own QNX pid,
 * released by a barrier and a store of 0.  Right after the CAS the holder
 * records its start time (the identity callback, guest_owner_set_identity)
 * in start_pid/start_lo/start_hi, written between an odd and an even
 * start_seq; the release clears start_pid the same way.  A lock word
 * names a dead holder when kill(pid, 0) says ESRCH, or when a start time
 * read consistently (start_seq even and unchanged, start_pid equal to the
 * lock word) differs from what the pid's process has now: the pid was
 * reused by an unrelated live process.  A dead holder's lock is taken
 * over by CAS old -> own pid; the new holder then repairs every entry
 * left odd (only a lock holder writes entries, so an odd entry belongs to
 * the dead one): it becomes a tombstone of whatever key it holds (EMPTY
 * if the key is all zero) and its seq turns even; the counts are
 * recounted, and a rebuild the dead holder left half done (generation
 * odd) is done again.  So a process dying anywhere loses at most the
 * entry it was writing.  An exec'd image finds its own pid in the word if
 * the old image died holding it, and takes it over at guest_owner_open.
 * The holder writes one entry at a time: seq odd (writer_pid set),
 * barrier, fields, barrier, seq even again.
 *
 * Insert walks the probe chain to the first EMPTY slot to confirm the key
 * is not LIVE, remembering the first TOMBSTONE or EMPTY slot, and writes
 * the key there.  Remove turns the LIVE entry into a tombstone (so chains
 * through it stay intact); then, if the slot after it is EMPTY, it and
 * the tombstones before it turn EMPTY (no chain can pass them: a chain
 * ends at the first EMPTY).  So tombstones are reused by any key and do
 * not pile up under inode churn.
 *
 * REBUILD.  Tombstones that no EMPTY slot follows stay, and a table that
 * once filled has no EMPTY slot at all: every miss would walk all 65536
 * slots.  So, under the lock, when an insert found no EMPTY slot, when
 * tombstones outnumber live entries by more than WALK_LIMIT, or when a
 * walk (a writer's or a reader's) touched more than WALK_LIMIT slots with
 * enough tombstones about, the table is rebuilt in place: the generation
 * turns odd; each LIVE entry moves to the first non-LIVE slot of its own
 * chain (copied there first, then its old slot made a tombstone: a crash
 * between leaves two equal copies, and the later one is dropped when the
 * rebuild is done again); then every tombstone that no LIVE entry's chain
 * covers turns EMPTY; the counts are recounted and the generation turns
 * even.  Every step keeps each LIVE key reachable from its home slot.
 *
 * READERS take no lock.  A lookup is valid only between two equal even
 * generation reads; during a rebuild readers wait (bounded, about two
 * seconds, taking the lock over if its holder died).  An entry is copied
 * between two equal even seq reads (bounded retries, yielding); an entry
 * that stays odd is treated as "not this key" and the walk continues.  A
 * walk that had to skip an odd entry is retried: right away after a
 * takeover-repair when the lock holder is dead, else after a short sleep,
 * and in the end the key reads absent (0:0).  Outside a rebuild a LIVE
 * entry can only appear, change or become a tombstone in place, and a
 * slot only turns EMPTY with no LIVE chain through it, so a walk never
 * misses a key that was LIVE throughout the walk.
 *
 * IDENTITY: a header whose root dev/inode, magic, version or capacity
 * does not match is reset under the lock (every entry rewritten EMPTY,
 * then the header, magic last), with the diagnostics line
 * owner-store-reset when it was a store at all (magic set).  Creation: a
 * temp file <root>/.linuxemu-owners.<pid> (O_CREAT|O_EXCL, 0600) is
 * sized, its header written, then linked into place; a process that
 * loses the race maps the winner's.  Where link() fails otherwise, the
 * store is created in place with O_CREAT|O_EXCL (never over an existing
 * one) and its header written by the reset path, under the lock.
 */
#define _QNX_SOURCE 1
#define _LARGEFILE64_SOURCE 1
#include "guest_owner.h"
#include "guest_cred.h"
#include "linux_diagnostics.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define OWNER_MAGIC 0x574f584cu          /* "LXOW" little-endian */
#define OWNER_VERSION 2u
#define OWNER_CAPACITY 65536u
#define OWNER_MASK (OWNER_CAPACITY - 1u)
#define READ_TRIES 100
#define WALK_TRIES 20
#define REBUILD_WAITS 2000               /* short sleeps: about 2 s */
#define WALK_LIMIT 4096u
#define LONG_WALK_TOMBSTONES 1024u
#define MOVE_PASSES 4

struct owner_header {
    uint32_t magic, version;
    uint32_t root_dev, root_ino_lo, root_ino_hi;
    uint32_t capacity;
    uint32_t lock;                       /* 0 or the writer's QNX pid */
    uint32_t count;                      /* LIVE entries */
    uint32_t gen;                        /* odd while rebuilding */
    uint32_t start_seq;                  /* odd while start_* change */
    uint32_t start_pid;                  /* whose start time follows */
    uint32_t start_lo, start_hi;
    uint32_t used;                       /* slots not EMPTY */
    uint32_t reserved[2];
};

struct owner_entry {
    uint32_t seq, writer_pid;
    uint32_t dev, ino_lo, ino_hi;
    uint32_t uid, gid, pad;
};

#define OWNER_SIZE (sizeof(struct owner_header) + \
    (size_t)OWNER_CAPACITY * sizeof(struct owner_entry))

typedef char owner_header_is_64[sizeof(struct owner_header) == 64 ? 1 : -1];
typedef char owner_entry_is_32[sizeof(struct owner_entry) == 32 ? 1 : -1];

static volatile struct owner_header *store_header;
static volatile struct owner_entry *store_entries;
static int store_on;
static int root_known;
static uint32_t root_dev;
static uint64_t root_ino;
static uint32_t host_uid;
static uint32_t writer_pid;              /* own pid while holding the lock */
static uint64_t (*identity_fn)(pid_t);
static pid_t own_start_pid;
static uint64_t own_start;
static unsigned last_walk;               /* slots the last walk touched */
static unsigned rebuilds;

void guest_owner_set_identity(uint64_t (*identity)(pid_t))
{
    identity_fn = identity;
    own_start_pid = 0;
}

int guest_owner_on_rootfs(uint64_t dev)
{
    return !root_known || (uint32_t)dev == root_dev;
}

#ifdef GUEST_OWNER_TESTING
static uint32_t (*test_hash)(uint64_t dev, uint64_t ino);
static int test_die_at;
static int test_faults;

void guest_owner_test_hash(uint32_t (*hash)(uint64_t dev, uint64_t ino))
{
    test_hash = hash;
}

void guest_owner_test_die_at(int point)
{
    test_die_at = point;
}

void guest_owner_test_host_uid(uint32_t uid)
{
    host_uid = uid;
}

void guest_owner_test_faults(int faults)
{
    test_faults = faults;
}

unsigned guest_owner_test_last_walk(void)
{
    return last_walk;
}

unsigned guest_owner_test_rebuilds(void)
{
    return rebuilds;
}
#define DIE_AT(point) do { if (test_die_at == (point)) _exit(0); } while (0)
#else
#define DIE_AT(point) do { } while (0)
#endif

static void diag(const char *detail)
{
    static const uint32_t args[6];
    linux_diag_record(0, 0, detail, args);
}

static uint32_t mix32(uint32_t h)
{
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return h;
}

static uint32_t key_hash(uint32_t dev, uint64_t ino)
{
#ifdef GUEST_OWNER_TESTING
    if (test_hash != NULL) return test_hash(dev, ino);
#endif
    return mix32(mix32((uint32_t)ino) ^ (dev * 0x9e3779b9u) ^
        mix32((uint32_t)(ino >> 32) + 0x85ebca6bu));
}

static uint32_t entry_home(volatile const struct owner_entry *e)
{
    return key_hash(e->dev, (uint64_t)e->ino_lo |
        ((uint64_t)e->ino_hi << 32)) & OWNER_MASK;
}

static int is_empty(volatile const struct owner_entry *e)
{
    return e->dev == 0 && e->ino_lo == 0 && e->ino_hi == 0;
}

static int is_live(volatile const struct owner_entry *e)
{
    return e->uid != 0 || e->gid != 0;
}

static int same_key(volatile const struct owner_entry *e, uint32_t dev,
    uint64_t ino)
{
    return e->dev == dev && e->ino_lo == (uint32_t)ino &&
        e->ino_hi == (uint32_t)(ino >> 32);
}

/* A sleep that a signal may cut short; nothing depends on its length. */
static void short_sleep(void)
{
    struct timespec t = { 0, 1000000 };
    nanosleep(&t, NULL);
}

/* ---- the writer lock ---- */

static uint64_t own_identity(void)
{
    pid_t me = getpid();
    if (identity_fn == NULL) return 0;
    if (own_start_pid != me) {
        own_start = identity_fn(me);
        own_start_pid = me;
    }
    return own_start;
}

/* The lock holder's start fields, by their seq (holders write them one at
   a time, so a plain seqlock). */
static void write_start(uint32_t pid, uint64_t start)
{
    volatile struct owner_header *h = store_header;
    h->start_seq = h->start_seq | 1u;
    __sync_synchronize();
    h->start_pid = pid;
    h->start_lo = (uint32_t)start;
    h->start_hi = (uint32_t)(start >> 32);
    __sync_synchronize();
    h->start_seq = h->start_seq + 1u;
    __sync_synchronize();
}

/* The start time recorded for holder, or 0 when none can be read as its
   own (being written, recorded by another holder, or not recorded). */
static uint64_t recorded_start(uint32_t holder)
{
    volatile struct owner_header *h = store_header;
    uint32_t seq = h->start_seq, pid, lo, hi;
    if ((seq & 1u) != 0) return 0;
    __sync_synchronize();
    pid = h->start_pid;
    lo = h->start_lo;
    hi = h->start_hi;
    __sync_synchronize();
    if (h->start_seq != seq || pid != holder || h->lock != holder) return 0;
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

/* 1 when holder's process is gone: no such process, or its pid now names
   a process that started at another time than the one that took the
   lock (pid reuse); with by_start 0 only the first is checked (the start
   time read costs a /proc open in the core). */
static int holder_dead(uint32_t holder, int by_start)
{
    int saved = errno, dead;
    uint64_t recorded;
    if ((int32_t)holder <= 0) return 1;  /* garbage: no process */
    dead = kill((pid_t)holder, 0) != 0 && errno == ESRCH;
    errno = saved;
    if (dead || !by_start || identity_fn == NULL) return dead;
    recorded = recorded_start(holder);
    if (recorded != 0) {
        uint64_t now = identity_fn((pid_t)holder);
        dead = now != 0 && now != recorded;
    }
    errno = saved;
    return dead;
}

static void rebuild(void);

/* Recount the counts; finish a rebuild left half done. */
static void recount(void)
{
    uint32_t i, live = 0, used = 0;
    for (i = 0; i < OWNER_CAPACITY; i++) {
        volatile struct owner_entry *e = &store_entries[i];
        if (is_empty(e)) continue;
        used++;
        if (is_live(e)) live++;
    }
    store_header->count = live;
    store_header->used = used;
    __sync_synchronize();
}

/* Under the lock, after taking it from a dead holder: make every odd
   entry even (a tombstone of its key, or EMPTY), recount, and redo a
   rebuild the holder left half done. */
static void repair(void)
{
    uint32_t i;
    for (i = 0; i < OWNER_CAPACITY; i++) {
        volatile struct owner_entry *e = &store_entries[i];
        if (e->seq & 1u) {
            e->uid = 0;
            e->gid = 0;
            __sync_synchronize();
            e->seq = e->seq + 1u;
        }
    }
    recount();
    if ((store_header->gen & 1u) != 0) rebuild();
}

/* Take the lock; a dead holder's is taken over (and, with fix, the
   entries it may have left odd repaired). */
static void lock_take(int fix)
{
    uint32_t me = (uint32_t)getpid();
    uint64_t start = own_identity();
    unsigned spins = 0;

    for (;;) {
        uint32_t holder = store_header->lock;
        if (holder == 0) {
            if (__sync_bool_compare_and_swap(&store_header->lock, 0u, me)) {
                writer_pid = me;
                write_start(me, start);
                return;
            }
            continue;
        }
        if (holder != me && holder_dead(holder, (spins & 15u) == 0)) {
            if (__sync_bool_compare_and_swap(&store_header->lock, holder,
                    me)) {
                writer_pid = me;
                write_start(me, start);
                if (fix) repair();
                return;
            }
            continue;
        }
        if (holder == me && !fix) {      /* the old image of this pid */
            writer_pid = me;
            write_start(me, start);
            return;
        }
        if (++spins < 64) sched_yield();
        else short_sleep();
    }
}

static void lock_acquire(void)
{
    lock_take(1);
}

static void lock_release(void)
{
    write_start(0, 0);
    __sync_synchronize();
    store_header->lock = 0;
    __sync_synchronize();
}

/* ---- entries (writer side: the lock is held) ---- */

static void entry_write(volatile struct owner_entry *e, uint32_t dev,
    uint64_t ino, uint32_t uid, uint32_t gid)
{
    uint32_t seq = e->seq;
    int was_empty = is_empty(e);
    e->writer_pid = writer_pid;
    e->seq = seq + 1u;
    __sync_synchronize();
    e->dev = dev;
    DIE_AT(2);
    e->ino_lo = (uint32_t)ino;
    e->ino_hi = (uint32_t)(ino >> 32);
    e->uid = uid;
    e->gid = gid;
    __sync_synchronize();
    e->seq = seq + 2u;
    if (was_empty && !is_empty(e))
        store_header->used = store_header->used + 1u;
    else if (!was_empty && is_empty(e))
        store_header->used = store_header->used - 1u;
}

/* p just became a tombstone: free it and the tombstones before it when
   nothing follows. */
static void trim_tombstones(uint32_t p)
{
    uint32_t steps;
    if (!is_empty(&store_entries[(p + 1u) & OWNER_MASK])) return;
    for (steps = 0; steps < OWNER_CAPACITY; steps++) {
        volatile struct owner_entry *e = &store_entries[p];
        if (is_empty(e) || is_live(e)) return;
        entry_write(e, 0, 0, 0, 0);
        p = (p - 1u) & OWNER_MASK;
    }
}

/* No live entry left: every tombstone can go (a table left all
   tombstones after it filled has no EMPTY slot for the trim to start). */
static void clear_tombstones(void)
{
    uint32_t i;
    for (i = 0; i < OWNER_CAPACITY; i++)
        if (!is_empty(&store_entries[i]))
            entry_write(&store_entries[i], 0, 0, 0, 0);
}

/* One pass moving each LIVE entry to the first non-LIVE slot of its own
   chain (a later duplicate of a key, left by a crash mid-move, becomes a
   tombstone: the first copy is the one set and get find).  The number of
   entries moved or dropped. */
static uint32_t move_pass(void)
{
    uint32_t start = 0, i, n, changed = 0;
    for (i = 0; i < OWNER_CAPACITY; i++)
        if (is_empty(&store_entries[i])) {
            start = (i + 1u) & OWNER_MASK;
            break;
        }
    for (n = 0; n < OWNER_CAPACITY; n++) {
        uint32_t j = (start + n) & OWNER_MASK, s, free_slot = OWNER_CAPACITY;
        volatile struct owner_entry *e = &store_entries[j];
        uint32_t dev, uid, gid;
        uint64_t ino;
        int duplicate = 0;
        if (is_empty(e) || !is_live(e)) continue;
        dev = e->dev;
        ino = (uint64_t)e->ino_lo | ((uint64_t)e->ino_hi << 32);
        uid = e->uid;
        gid = e->gid;
        for (s = entry_home(e); s != j; s = (s + 1u) & OWNER_MASK) {
            volatile struct owner_entry *t = &store_entries[s];
            if (is_empty(t) || !is_live(t)) {
                if (free_slot == OWNER_CAPACITY) free_slot = s;
            } else if (same_key(t, dev, ino)) {
                duplicate = 1;
                break;
            }
        }
        if (duplicate) {
            entry_write(e, dev, ino, 0, 0);
            changed++;
        } else if (free_slot != OWNER_CAPACITY) {
            entry_write(&store_entries[free_slot], dev, ino, uid, gid);
            DIE_AT(3);
            entry_write(e, dev, ino, 0, 0);
            changed++;
        }
    }
    return changed;
}

/* Every tombstone no LIVE entry's chain covers turns EMPTY.  Walking down
   the table (twice round, acting on the second), cover is how many slots
   below the current one some LIVE entry above reaches back over. */
static void sweep_tombstones(void)
{
    uint32_t k, cover = 0;
    for (k = 0; k < 2u * OWNER_CAPACITY; k++) {
        uint32_t i = OWNER_MASK - (k & OWNER_MASK);
        volatile struct owner_entry *e = &store_entries[i];
        int covered = cover > 0;
        if (cover > 0) cover--;
        if (is_empty(e)) continue;
        if (is_live(e)) {
            uint32_t reach = (i - entry_home(e)) & OWNER_MASK;
            if (reach > cover) cover = reach;
        } else if (!covered && k >= OWNER_CAPACITY) {
            entry_write(e, 0, 0, 0, 0);
        }
    }
}

/* Under the lock, with no odd entry: the table rebuilt in place (see
   REBUILD at the top).  Readers wait while the generation is odd. */
static void rebuild(void)
{
    int pass;
    store_header->gen = store_header->gen | 1u;
    __sync_synchronize();
    for (pass = 0; pass < MOVE_PASSES; pass++)
        if (move_pass() == 0) break;
    sweep_tombstones();
    recount();
    store_header->gen = store_header->gen + 1u;
    __sync_synchronize();
    rebuilds++;
}

/* Under the lock: whether a walk of walked slots (no_empty: it met no
   EMPTY slot) calls for a rebuild. */
static int rebuild_wanted(uint32_t walked, int no_empty)
{
    uint32_t count = store_header->count, used = store_header->used;
    uint32_t tombstones = used > count ? used - count : 0;
    if (count >= OWNER_CAPACITY || tombstones == 0) return 0;
    if (no_empty) return 1;
    if (tombstones > count + WALK_LIMIT) return 1;
    return walked > WALK_LIMIT && tombstones >= LONG_WALK_TOMBSTONES &&
        count <= OWNER_CAPACITY / 2u;
}

int guest_owner_set(uint64_t dev64, uint64_t ino, uint32_t uid, uint32_t gid)
{
    uint32_t dev = (uint32_t)dev64, i, n, free_slot = OWNER_CAPACITY;
    uint32_t found = OWNER_CAPACITY;
    int no_empty = 0;

    if (!store_on) return (uid != 0 || gid != 0) ? -EPERM : 0;
    if (dev == 0 && ino == 0) return 0;  /* not a key (EMPTY) */
    lock_acquire();
    DIE_AT(1);
    i = key_hash(dev, ino) & OWNER_MASK;
    for (n = 0; n < OWNER_CAPACITY; n++, i = (i + 1u) & OWNER_MASK) {
        volatile struct owner_entry *e = &store_entries[i];
        if (is_empty(e)) {
            if (free_slot == OWNER_CAPACITY) free_slot = i;
            break;
        }
        if (is_live(e)) {
            if (same_key(e, dev, ino)) {
                found = i;
                break;
            }
        } else if (free_slot == OWNER_CAPACITY) {
            free_slot = i;
        }
    }
    last_walk = n == OWNER_CAPACITY ? n : n + 1u;
    if (n == OWNER_CAPACITY) no_empty = 1;
    if (found != OWNER_CAPACITY) {
        volatile struct owner_entry *e = &store_entries[found];
        entry_write(e, dev, ino, uid, gid);
        if (uid == 0 && gid == 0) {
            store_header->count = store_header->count - 1u;
            if (store_header->count == 0) clear_tombstones();
            else trim_tombstones(found);
        }
    } else if (uid != 0 || gid != 0) {
        if (free_slot == OWNER_CAPACITY) {
            lock_release();
            diag("owner-store-full");
            return -ENOSPC;
        }
        entry_write(&store_entries[free_slot], dev, ino, uid, gid);
        store_header->count = store_header->count + 1u;
    }
    if (rebuild_wanted(last_walk, no_empty)) rebuild();
    lock_release();
    return 0;
}

void guest_owner_forget(uint64_t dev, uint64_t ino)
{
    (void)guest_owner_set(dev, ino, 0, 0);
}

/* ---- readers ---- */

/* Copy e between two equal even seq reads.  0 if it stayed odd. */
static int snapshot(volatile const struct owner_entry *e,
    struct owner_entry *out)
{
    int tries;
    for (tries = 0; tries < READ_TRIES; tries++) {
        uint32_t seq = e->seq;
        if ((seq & 1u) == 0) {
            __sync_synchronize();
            out->dev = e->dev;
            out->ino_lo = e->ino_lo;
            out->ino_hi = e->ino_hi;
            out->uid = e->uid;
            out->gid = e->gid;
            __sync_synchronize();
            if (e->seq == seq) return 1;
        }
        if (tries >= 4) sched_yield();
    }
    return 0;
}

/* 1 found, 0 absent, -1 absent but an odd entry was skipped. */
static int lookup(uint32_t dev, uint64_t ino, uint32_t *uid, uint32_t *gid)
{
    uint32_t i = key_hash(dev, ino) & OWNER_MASK, n;
    int skipped = 0;
    for (n = 0; n < OWNER_CAPACITY; n++, i = (i + 1u) & OWNER_MASK) {
        struct owner_entry copy;
        if (!snapshot(&store_entries[i], &copy)) {
            skipped = 1;
            continue;
        }
        if (copy.dev == 0 && copy.ino_lo == 0 && copy.ino_hi == 0) break;
        if ((copy.uid != 0 || copy.gid != 0) && copy.dev == dev &&
                copy.ino_lo == (uint32_t)ino &&
                copy.ino_hi == (uint32_t)(ino >> 32)) {
            *uid = copy.uid;
            *gid = copy.gid;
            last_walk = n + 1u;
            return 1;
        }
    }
    last_walk = n == OWNER_CAPACITY ? n : n + 1u;
    return skipped ? -1 : 0;
}

/* A dead holder's lock, taken over (and the table repaired) and given
   back.  1 if the holder was dead. */
static int take_over_dead(void)
{
    uint32_t holder = store_header->lock;
    if (holder == 0 || holder == (uint32_t)getpid() ||
            !holder_dead(holder, 1))
        return 0;
    lock_acquire();
    lock_release();
    return 1;
}

void guest_owner_get(uint64_t dev64, uint64_t ino, uint32_t *uid,
    uint32_t *gid)
{
    uint32_t dev = (uint32_t)dev64;
    int tries = 0, waits = 0;

    *uid = 0;
    *gid = 0;
    if (!store_on || (dev == 0 && ino == 0)) return;
    while (tries < WALK_TRIES) {
        uint32_t gen = store_header->gen;
        int result;
        __sync_synchronize();
        if ((gen & 1u) != 0) {           /* a rebuild: wait for it */
            if (take_over_dead()) continue;
            if (++waits > REBUILD_WAITS) break;
            short_sleep();
            continue;
        }
        result = lookup(dev, ino, uid, gid);
        __sync_synchronize();
        if (store_header->gen != gen) {  /* overlapped a rebuild */
            *uid = 0;
            *gid = 0;
            if (++waits > REBUILD_WAITS) break;
            continue;
        }
        if (result >= 0) {
            /* A long walk the tombstones may cause: rebuild, once. */
            if (last_walk > WALK_LIMIT) {
                uint32_t walked = last_walk;
                lock_acquire();
                if (store_header->gen == gen &&
                        rebuild_wanted(walked, walked == OWNER_CAPACITY))
                    rebuild();
                lock_release();
                last_walk = walked;
            }
            return;
        }
        tries++;
        if (!take_over_dead()) short_sleep();
    }
    *uid = 0;
    *gid = 0;
}

/* ---- open ---- */

static void unmap_store(void)
{
    if (store_header != NULL)
        munmap((void *)store_header, OWNER_SIZE);
    store_header = NULL;
    store_entries = NULL;
    store_on = 0;
}

static int header_matches(volatile const struct owner_header *h)
{
    return h->magic == OWNER_MAGIC && h->version == OWNER_VERSION &&
        h->capacity == OWNER_CAPACITY && h->root_dev == root_dev &&
        h->root_ino_lo == (uint32_t)root_ino &&
        h->root_ino_hi == (uint32_t)(root_ino >> 32);
}

/* The header of an empty table (the entries are EMPTY already).  The
   lock and start words are left to their holder. */
static void write_header(volatile struct owner_header *h)
{
    h->magic = 0;
    __sync_synchronize();
    h->version = OWNER_VERSION;
    h->root_dev = root_dev;
    h->root_ino_lo = (uint32_t)root_ino;
    h->root_ino_hi = (uint32_t)(root_ino >> 32);
    h->capacity = OWNER_CAPACITY;
    h->count = 0;
    h->used = 0;
    h->gen = (h->gen | 1u) + 1u;         /* even, and not the old value */
    h->reserved[0] = h->reserved[1] = 0;
    __sync_synchronize();
    h->magic = OWNER_MAGIC;
    __sync_synchronize();
}

/* Under the lock (taken as any writer takes it: a live holder is waited
   for however long, a dead one's taken over; its odd entries need no
   repair, every entry is rewritten): a header that still doesn't match
   is reset. */
static void reset_store(void)
{
    uint32_t i;
    lock_take(0);
    if (!header_matches(store_header)) {
        int was_store = store_header->magic != 0;
        store_header->magic = 0;
        __sync_synchronize();
        for (i = 0; i < OWNER_CAPACITY; i++) {
            volatile struct owner_entry *e = &store_entries[i];
            if ((e->seq & 1u) != 0) e->seq = e->seq + 1u;
            if (!is_empty(e) || e->uid != 0 || e->gid != 0)
                entry_write(e, 0, 0, 0, 0);
        }
        write_header(store_header);
        if (was_store) diag("owner-store-reset");
    }
    lock_release();
}

static int map_fd(int fd)
{
    void *map = mmap(NULL, OWNER_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
        fd, 0);
    if (map == MAP_FAILED) return -errno;
    store_header = map;
    store_entries = (volatile struct owner_entry *)
        ((char *)map + sizeof(struct owner_header));
    return 0;
}

/* The store created in place (its header is written by reset_store,
   under the lock), or the one another process made meanwhile: never
   replaced.  The fd, or -errno. */
static int create_in_place(const char *path)
{
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0 || errno != EEXIST) return fd >= 0 ? fd : -errno;
    fd = open(path, O_RDWR);             /* another process won */
    return fd >= 0 ? fd : -errno;
}

/* Create the store under a temp name, then link it into place.  The fd
   of the file now at path, or -errno. */
static int create_store(const char *path)
{
    char temp[PATH_MAX];
    int fd, result, linked;

    if (snprintf(temp, sizeof(temp), "%s.%d", path, (int)getpid()) >=
            (int)sizeof(temp))
        return -ENAMETOOLONG;
    unlink(temp);                        /* a stale one of this pid */
    fd = open(temp, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -errno;
    result = ftruncate(fd, (off_t)OWNER_SIZE) == 0 ? map_fd(fd) : -errno;
    if (result != 0) {
        close(fd);
        unlink(temp);
        return result;
    }
    write_header(store_header);
    munmap((void *)store_header, OWNER_SIZE);
    store_header = NULL;
    store_entries = NULL;
    linked = link(temp, path) == 0;
#ifdef GUEST_OWNER_TESTING
    if ((test_faults & 2) != 0) {
        if (linked) unlink(path);
        linked = 0;
        errno = EPERM;
    }
#endif
    result = linked ? 0 : errno;
    unlink(temp);
    if (linked) return fd;
    close(fd);
    if (result == EEXIST) {
        fd = open(path, O_RDWR);         /* another process won */
        return fd >= 0 ? fd : -errno;
    }
    return create_in_place(path);
}

int guest_owner_open(const char *host_root)
{
    char path[PATH_MAX];
    struct stat64 status;
    int fd, result;
    uint32_t me;

    unmap_store();
    root_known = 0;
#ifndef GUEST_OWNER_TESTING
    host_uid = (uint32_t)getuid();
#endif
    if (guest_cred_host_mode()) return 0;
    if (host_root == NULL) {
        result = -ENOENT;
        goto off;
    }
    if (stat64(host_root, &status) != 0) {
        result = -errno;
        goto off;
    }
    root_dev = (uint32_t)status.st_dev;
    root_ino = (uint64_t)status.st_ino;
    root_known = 1;
    if (snprintf(path, sizeof(path), "%s/%s", host_root, GUEST_OWNER_FILE) >=
            (int)sizeof(path)) {
        result = -ENAMETOOLONG;
        goto off;
    }
    fd = open(path, O_RDWR);
#ifdef GUEST_OWNER_TESTING
    if ((test_faults & 1) != 0 && fd >= 0) {
        close(fd);
        fd = -1;
        errno = ENOENT;
    }
#endif
    if (fd < 0 && errno == ENOENT) fd = create_store(path);
    else if (fd < 0) fd = -errno;
    if (fd < 0) {
        result = fd;
        goto off;
    }
    if (fstat64(fd, &status) != 0) {
        result = -errno;
        close(fd);
        goto off;
    }
    if ((uint64_t)status.st_size < (uint64_t)OWNER_SIZE &&
            ftruncate(fd, (off_t)OWNER_SIZE) != 0) {
        result = -errno;
        close(fd);
        goto off;
    }
    result = map_fd(fd);
    close(fd);
    if (result != 0) goto off;
    if (!header_matches(store_header)) reset_store();
    /* The old image of this process died holding the lock (exec). */
    me = (uint32_t)getpid();
    if (store_header->lock == me) {
        writer_pid = me;
        write_start(me, own_identity());
        repair();
        lock_release();
    }
    store_on = 1;
    return 0;

off:
    unmap_store();
    diag("owner-store-off");
    return result;
}

int guest_owner_enabled(void)
{
    return store_on;
}

int guest_owner_count(void)
{
    return store_on ? (int)store_header->count : 0;
}

#ifdef GUEST_OWNER_TESTING
int guest_owner_test_used_slots(void)
{
    uint32_t i;
    int used = 0;
    if (!store_on) return 0;
    for (i = 0; i < OWNER_CAPACITY; i++)
        if (!is_empty(&store_entries[i])) used++;
    return used;
}

void guest_owner_test_lock(uint32_t pid, uint64_t start)
{
    if (store_header == NULL) return;
    if (pid == 0) {
        write_start(0, 0);
        store_header->lock = 0;
    } else {
        store_header->lock = pid;
        write_start(pid, start);
    }
    __sync_synchronize();
    /* So a read() of the file (a copy) sees it too. */
    (void)msync((void *)store_header, OWNER_SIZE, MS_SYNC);
}
#endif

void guest_owner_apply(struct stat64 *status)
{
    if (guest_cred_host_mode()) return;
    if (root_known && (uint32_t)status->st_dev == root_dev) {
        uint32_t uid = 0, gid = 0;
        guest_owner_get(status->st_dev, status->st_ino, &uid, &gid);
        status->st_uid = uid;
        status->st_gid = gid;
        return;
    }
    /* Off the rootfs, or no rootfs known: the guest never sees the real
       QNX user's ids while it runs as root. */
    if ((uint32_t)status->st_uid == host_uid) {
        status->st_uid = 0;
        status->st_gid = 0;
    }
}

int guest_owner_hidden(uint64_t dir_dev, uint64_t dir_ino, const char *name)
{
    size_t length = sizeof(GUEST_OWNER_FILE) - 1;
    const char *p;
    if (!root_known || (uint32_t)dir_dev != root_dev || dir_ino != root_ino)
        return 0;
    if (strncmp(name, GUEST_OWNER_FILE, length) != 0) return 0;
    if (name[length] == '\0') return 1;
    /* A creation temp name: ".<pid>", decimal digits only. */
    if (name[length] != '.' || name[length + 1] == '\0') return 0;
    for (p = name + length + 1; *p != '\0'; p++)
        if (*p < '0' || *p > '9') return 0;
    return 1;
}
