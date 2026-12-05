/*
 * The owner store (Phase 6 part 3): guest file owners per rootfs.
 *
 * LAYOUT
 *
 * <root>/.linuxemu-owners, mode 0600, mapped MAP_SHARED:
 *   header   64 bytes: magic "LXOW", version 3, the host dev and inode
 *            (lo, hi) of the rootfs directory, the table's capacity, the
 *            writer lock word, the live-entry count, the table generation,
 *            the lock holder's start time (under its own seq), the count
 *            of slots in use, reserved words.
 *   entries  capacity x 32 bytes {seq, writer_pid, dev, ino_lo, ino_hi,
 *            uid, gid, pad}, an open-addressing table with linear probing
 *            on a hash of (dev, ino).
 * An entry is EMPTY when its key (dev, ino_lo, ino_hi) is all zero (a
 * zero-filled region is an empty table), LIVE when uid or gid is nonzero,
 * and a TOMBSTONE otherwise (a key with 0:0: removed).
 *
 * SIZE.  The table starts at 4096 entries (128 KiB) and grows x4 (16384,
 * 65536, 262144 = 8 MiB) when an insert leaves more than half of it LIVE
 * or finds no free slot; full at 262144 is -ENOSPC.  It is kept small
 * because QNX's fork() costs more for every MiB of shared mapping in the
 * process, and every guest process maps the store.  The file never
 * shrinks (a reset keeps its size; only the capacity's part is used).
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
 * recounted, and a rebuild or growth the dead holder left half done
 * (generation odd) is done again.  So a process dying anywhere loses at
 * most the entry it was writing.  A takeover judged by start time checks
 * the record again after the (slow) start-time read.  A process's threads
 * take the lock one at a time (a process-local word, proc_lock), so a
 * thread that finds its own process's pid in the word knows the holder
 * was another process with that pid: an exec'd image's old image, or a
 * dead process whose pid a fork child got (the child inherits the open
 * store).  It marks the old start record HANDED_BACK and hands the lock
 * back by CAS (pid -> 0); whoever then takes a free lock whose start_pid
 * is still set (no proper release happened) repairs.  The CASes keep it
 * and a process taking the same lock over by start time from both
 * holding it in the cases the tests drive (ownrace, ownstorm), but not in
 * every interleaving: a start-time taker descheduled between its re-check
 * of the record (holder_dead) and its CAS, while this process hands the
 * lock back and takes it again (the word holds the same pid), can still
 * win the CAS and both hold the lock.  That residual race is accepted:
 * closing it needs an epoch in the lock word, a 64-bit CAS the SDK's gcc
 * 4.6 lacks; it needs a reused pid and a stall at one instruction, and
 * costs at most the entries being written (as a crash does).  A holder that took the
 * lock over and can't repair (the table can't be mapped at its size, or a
 * reset found the header already reset) lets it go keeping start_pid set
 * (lock_drop), so the next holder repairs; and a reader that keeps
 * meeting an odd entry, or an odd generation, while the lock is free
 * takes the free lock and repairs (repair_orphans).  The
 * holder writes one entry at a time: seq odd (writer_pid set), barrier,
 * fields, barrier, seq even again.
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
 * once filled has no EMPTY slot at all.  So, under the lock, when a set
 * found no EMPTY slot (the table grows only if the rebuild still leaves
 * none), when tombstones outnumber live entries by more than
 * walk_limit(), or when a walk (a writer's or a reader's) touched more
 * than walk_limit() slots with enough tombstones about, the table is
 * rebuilt in place: the generation
 * turns odd; each LIVE entry moves to the first non-LIVE slot of its own
 * chain (copied there first, then its old slot made a tombstone: a crash
 * between leaves two equal copies, and the later one is dropped when the
 * rebuild is done again); then every tombstone that no LIVE entry's chain
 * covers turns EMPTY; the counts are recounted and the generation turns
 * even.
 *
 * GROWTH is a rebuild into a larger table, in place: with the generation
 * odd, the file is grown (ftruncate) and mapped at the new size, the new
 * region zeroed (EMPTY), then the new capacity is stored, and the rebuild
 * above moves every LIVE entry from its old slot to the first free slot
 * of its chain under the new capacity.  A crash before the capacity is
 * stored leaves the old table valid (its rebuild is redone at takeover,
 * and the next insert grows again); after it, the takeover maps the new
 * size and redoes the rebuild, which finishes the move.
 *
 * MAPPINGS.  A process maps the table at the capacity it last saw; every
 * reader and writer compares the header's capacity (the header is the
 * file's first bytes, the same in every mapping) with its mapping's and,
 * when it is larger, maps the file again at the new size.  The mapping in
 * use is one pointer (current) to one of four per-size records, set once
 * a record is filled; a header capacity below it (a growth by another
 * thread of this process not yet stored, or a reset since) is read
 * through that size's record.  The records are filled under a small
 * process-local lock holding the filler's pid (a fork child breaks one a
 * parent's thread held).  A superseded smaller mapping is never unmapped
 * while the process runs (another thread may be reading through it);
 * at most 2.6 MiB of them, only in a process that lived through growths,
 * all dropped at the next guest_owner_open (start-up and exec, single
 * threaded).
 *
 * READERS take no lock.  A lookup is valid only between two equal even
 * generation reads, with the header's capacity equal to the mapping's;
 * during a rebuild or growth readers wait (bounded, about two seconds,
 * taking the lock over if its holder died).  An entry is copied between
 * two equal even seq reads (bounded retries, yielding); an entry that
 * stays odd is treated as "not this key" and the walk continues.  A walk
 * that had to skip an odd entry is retried: right away after a
 * takeover-repair when the lock holder is dead or a repair under a free
 * lock, else after a short sleep, and in the end the key reads absent
 * (0:0).  A reader never waits for the writer lock: its rebuild of a
 * long walk (see REBUILD) is asked for without the lock first and done
 * only if the lock is free at that moment.  Outside a rebuild a LIVE
 * entry can only appear, change or become a tombstone in place, and a
 * slot only turns EMPTY with no LIVE chain through it, so a walk never
 * misses a key that was LIVE throughout the walk.
 *
 * IDENTITY: a header whose root dev/inode, magic, version or capacity
 * does not match is reset under the lock (the first 4096 entries
 * rewritten EMPTY, then the header with capacity 4096, magic last), with
 * the diagnostics line owner-store-reset when it was a store at all
 * (magic set).  Creation: a temp file <root>/.linuxemu-owners.<pid>
 * (O_CREAT|O_EXCL, 0600) is sized, its header written, then linked into
 * place; a process that loses the race maps the winner's.  Where link()
 * fails otherwise, the store is created in place with O_CREAT|O_EXCL
 * (never over an existing one) and its header written by the reset path,
 * under the lock.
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
#define OWNER_VERSION 3u
#define CAP_MIN 4096u
#define CAP_MAX 262144u
#define LEVELS 4                         /* CAP_MIN << 0, 2, 4, 6 */
#define NONE 0xffffffffu
#define READ_TRIES 100
#define WALK_TRIES 20
#define REBUILD_WAITS 2000               /* short sleeps: about 2 s */
#define MOVE_PASSES 4
/* start_pid of a lock an exec'd image handed back (see open_now). */
#define HANDED_BACK 0xffffffffu

struct owner_header {
    uint32_t magic, version;
    uint32_t root_dev, root_ino_lo, root_ino_hi;
    uint32_t capacity;                   /* entries */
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

typedef char owner_header_is_64[sizeof(struct owner_header) == 64 ? 1 : -1];
typedef char owner_entry_is_32[sizeof(struct owner_entry) == 32 ? 1 : -1];

/* One mapping of the store at one capacity. */
struct owner_map {
    volatile struct owner_header *header;
    volatile struct owner_entry *entries;
    uint32_t capacity, mask;
};

static struct owner_map maps[LEVELS];
static struct owner_map *volatile current;
/* Serialises filling maps[]: 0, or the pid of the process whose thread
   holds it.  Process-local memory, so another pid there means a fork
   child inherited it from a thread that does not exist here: broken. */
static volatile pid_t map_lock;
static char store_path[PATH_MAX];
static volatile struct owner_header *store_header;
static int root_known;
static uint32_t root_dev;
static uint64_t root_ino;
static uint32_t host_uid;
static uint32_t cap_max = CAP_MAX;
static uint32_t writer_pid;              /* own pid while holding the lock */
static uint64_t (*identity_fn)(pid_t);
static pid_t own_start_pid;
static uint64_t own_start;
static unsigned last_walk;               /* slots the last walk touched */
static unsigned rebuilds;
/* The open's state (see store_ready). */
enum { STATE_CLOSED, STATE_PENDING, STATE_OPENING, STATE_ON, STATE_OFF };
static volatile int open_state;
static volatile pid_t open_pid;

static int (*open_hook)(const char *path, int flags, mode_t mode);

void guest_owner_set_open(int (*open_fn)(const char *path, int flags,
    mode_t mode))
{
    open_hook = open_fn;
}

/* Every open of the store's files (see guest_owner_set_open). */
static int store_open(const char *path, int flags, mode_t mode)
{
    if (open_hook != NULL) return open_hook(path, flags, mode);
    return open(path, flags | O_CLOEXEC, mode);
}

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

void guest_owner_test_max_capacity(unsigned capacity)
{
    cap_max = capacity;
}

void guest_owner_test_map_lock(int hold)
{
    map_lock = hold ? getpid() : 0;
    __sync_synchronize();
}

static int test_pause_at;
static unsigned test_pause_ms;
static volatile uint32_t test_pause_lock;

void guest_owner_test_pause(int point, unsigned ms)
{
    test_pause_at = point;
    test_pause_ms = ms;
    test_pause_lock = 0;
}

uint32_t guest_owner_test_pause_lock(void)
{
    return test_pause_lock;
}

/* At point: sleep, then note the lock word (whose it is after the
   sleep).  Once. */
static void test_pause(int point)
{
    struct timespec t;
    if (test_pause_at != point) return;
    test_pause_at = 0;
    t.tv_sec = test_pause_ms / 1000u;
    t.tv_nsec = (long)(test_pause_ms % 1000u) * 1000000L;
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
    test_pause_lock = store_header->lock;
}
#define DIE_AT(point) \
    do { \
        if (test_die_at == (point)) _exit(0); \
        test_pause(point); \
    } while (0)
#else
#define DIE_AT(point) do { } while (0)
#endif

static void diag(const char *detail)
{
    static const uint32_t args[6];
    linux_diag_record(0, 0, detail, args);
}

static size_t size_for(uint32_t capacity)
{
    return sizeof(struct owner_header) +
        (size_t)capacity * sizeof(struct owner_entry);
}

/* The maps[] index of a capacity, -1 if it is none of the sizes. */
static int level_of(uint32_t capacity)
{
    int k;
    for (k = 0; k < LEVELS; k++)
        if (capacity == CAP_MIN << (2 * k)) return k;
    return -1;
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

static uint32_t entry_home(const struct owner_map *m,
    volatile const struct owner_entry *e)
{
    return key_hash(e->dev, (uint64_t)e->ino_lo |
        ((uint64_t)e->ino_hi << 32)) & m->mask;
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

/* ---- mappings ---- */

/* Fill maps[k] from fd (the file at least that size).  0 or -errno. */
static int map_level_fd(int fd, int k)
{
    uint32_t capacity = CAP_MIN << (2 * k);
    void *map = mmap(NULL, size_for(capacity), PROT_READ | PROT_WRITE,
        MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) return -errno;
    maps[k].entries = (volatile struct owner_entry *)
        ((char *)map + sizeof(struct owner_header));
    maps[k].capacity = capacity;
    maps[k].mask = capacity - 1u;
    __sync_synchronize();
    maps[k].header = map;                /* last: the record is filled */
    return 0;
}

/* The map lock, broken when another pid holds it (a fork child of a
   process with a thread inside map_capacity). */
static void map_lock_take(void)
{
    pid_t me = getpid();
    for (;;) {
        pid_t holder = map_lock;
        if (holder == 0) {
            if (__sync_bool_compare_and_swap(&map_lock, 0, me)) return;
        } else if (holder != me) {       /* inherited across fork */
            if (__sync_bool_compare_and_swap(&map_lock, holder, me)) return;
        } else {
            sched_yield();
        }
    }
}

/* Map the store at capacity (once per size per process) and make it the
   current mapping if it is larger.  0 or -errno. */
static int map_capacity(uint32_t capacity)
{
    int k = level_of(capacity), result = 0;
    if (k < 0) return -EINVAL;
    map_lock_take();
    if (maps[k].header == NULL) {
        struct stat64 status;
        int fd = store_open(store_path, O_RDWR, 0);
        if (fd < 0) {
            result = -errno;
        } else {
            if (fstat64(fd, &status) != 0) result = -errno;
            else if ((uint64_t)status.st_size < (uint64_t)size_for(capacity))
                result = -EIO;
            else result = map_level_fd(fd, k);
            close(fd);
        }
    }
    if (result == 0 && current->capacity < capacity) {
        __sync_synchronize();
        current = &maps[k];
    }
    __sync_synchronize();
    map_lock = 0;
    return result;
}

/* The mapping for the header's capacity: usually the current one; else
   that size's record, mapped first if this process has not mapped it.
   The header's capacity can be below the current mapping's: a thread of
   this process is growing the table (its mapping is current before the
   capacity is stored), or the store was reset to CAP_MIN since and may
   have grown again.  NULL if the record can't be filled (the capacity is
   garbage, or the file can't be opened: EMFILE). */
static struct owner_map *current_map(void)
{
    struct owner_map *m = current;
    uint32_t capacity = store_header->capacity;
    int k;
    if (capacity == m->capacity) return m;
    k = level_of(capacity);
    if (k < 0) return NULL;
    if (maps[k].header == NULL && map_capacity(capacity) != 0) return NULL;
    __sync_synchronize();                /* the record's fields after it */
    return &maps[k];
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
   own (being written, recorded by another holder, or not recorded); *at
   the record's seq. */
static uint64_t recorded_start(uint32_t holder, uint32_t *at)
{
    volatile struct owner_header *h = store_header;
    uint32_t seq = h->start_seq, pid, lo, hi;
    *at = seq;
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
   time read costs a /proc open in the core).  A holder that died but is
   not yet reaped (a zombie: kill(pid, 0) still succeeds and its start
   time is unchanged) reads as alive: writers wait until its parent reaps
   it (readers never wait for the lock). */
static int holder_dead(uint32_t holder, int by_start)
{
    int saved = errno, dead;
    uint64_t recorded;
    uint32_t seq, seq_after;
    if ((int32_t)holder <= 0) return 1;  /* garbage: no process */
    dead = kill((pid_t)holder, 0) != 0 && errno == ESRCH;
    errno = saved;
    if (dead || !by_start || identity_fn == NULL) return dead;
    recorded = recorded_start(holder, &seq);
    if (recorded != 0) {
        uint64_t now = identity_fn((pid_t)holder);
        dead = now != 0 && now != recorded;
        /* The start time read is slow (a /proc open in the core).  Judge
           only if the record is still the one read: an exec'd image of
           the holder's pid may have handed the old image's lock back and
           taken it again meanwhile, and a takeover by its old start time
           would steal a live holder's lock. */
        if (dead && (recorded_start(holder, &seq_after) != recorded ||
                seq_after != seq))
            dead = 0;
    }
    errno = saved;
    return dead;
}

/* The mapping a lock holder works on (lock_take sets it). */
static struct owner_map *wm;

static void rebuild(void);

/* Recount the counts. */
static void recount(void)
{
    uint32_t i, live = 0, used = 0;
    for (i = 0; i < wm->capacity; i++) {
        volatile struct owner_entry *e = &wm->entries[i];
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
   rebuild or growth the holder left half done. */
static void repair(void)
{
    uint32_t i;
    for (i = 0; i < wm->capacity; i++) {
        volatile struct owner_entry *e = &wm->entries[i];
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

/* Serialises this process's threads on the writer lock: 0, or the pid of
   the process one of whose threads is taking or holding it.  Process-local
   memory, so another pid there means a fork child inherited it from a
   thread that does not exist here: broken, as map_lock is.  So a thread
   holding it that finds this process's pid in the lock word knows no
   thread of this process holds the lock: the word is a dead process's
   that had the same pid (a fork child, which inherits the open store, can
   be given one) or an old image's (execve; open_now). */
static volatile pid_t proc_lock;

static int proc_lock_try(pid_t me)
{
    pid_t holder = proc_lock;
    if (holder == 0)
        return __sync_bool_compare_and_swap(&proc_lock, 0, me);
    if (holder != me)                    /* inherited across fork */
        return __sync_bool_compare_and_swap(&proc_lock, holder, me);
    return 0;
}

static void proc_lock_take(void)
{
    pid_t me = getpid();
    unsigned spins = 0;
    while (!proc_lock_try(me)) {
        if (++spins < 64) sched_yield();
        else short_sleep();
    }
}

static void proc_lock_release(void)
{
    __sync_synchronize();
    proc_lock = 0;
}

static void lock_release(void)
{
    write_start(0, 0);
    __sync_synchronize();
    store_header->lock = 0;
    __sync_synchronize();
    proc_lock_release();
}

/* Let the lock go keeping start_pid set (no proper release): whoever takes
   it next repairs.  For a holder that took it over (or found start_pid
   set) and can't do the repair itself. */
static void lock_drop(void)
{
    __sync_synchronize();
    store_header->lock = 0;
    __sync_synchronize();
    proc_lock_release();
}

/* The lock word holds this process's pid and no thread of this process
   holds the lock (see proc_lock): an old holder with this pid died.  It is
   not simply used, since another process may be taking it over by the
   start-time rule at the same moment: the old start record is marked
   HANDED_BACK (by CAS, so a takeover's own record is never overwritten),
   then the lock handed back by CAS (pid -> 0) with start_pid left set, so
   whoever takes the free lock next repairs.  1 if the CAS freed it. */
static int hand_back(uint32_t me)
{
    uint32_t recorded = store_header->start_pid;
    if (recorded == me || recorded == 0)
        (void)__sync_bool_compare_and_swap(&store_header->start_pid,
            recorded, HANDED_BACK);
    __sync_synchronize();
    return __sync_bool_compare_and_swap(&store_header->lock, me, 0u);
}

/* The lock is held (proc_lock too): record the start time and, with fix,
   bring the mapping to the header's capacity and repair after a takeover.
   With fix: 0, or -EIO (lock not held; a takeover's repair duty is kept
   for the next holder) when the store can't be mapped at its capacity.
   Without (a reset): wm is the smallest mapping, nothing is repaired, and
   the result is took_over (the caller keeps that duty). */
static int lock_finish(uint32_t me, uint64_t start, int took_over, int fix)
{
    writer_pid = me;
    write_start(me, start);
    if (!fix) {
        wm = &maps[0];
        return took_over;
    }
    wm = current_map();
    if (wm == NULL) {
        if (took_over) lock_drop();
        else lock_release();
        return -EIO;
    }
    if (took_over) repair();
    return 0;
}

/* Take the lock, waiting for a live holder; a dead holder's is taken
   over.  See lock_finish for fix and the result. */
static int lock_take(int fix)
{
    uint32_t me = (uint32_t)getpid();
    uint64_t start = own_identity();
    unsigned spins = 0;
    int took_over = 0;

    proc_lock_take();
    for (;;) {
        uint32_t holder = store_header->lock;
        if (holder == 0) {
            if (__sync_bool_compare_and_swap(&store_header->lock, 0u, me)) {
                /* A release clears start_pid before the lock word; one
                   still set means the lock was let go without a release
                   (handed back, or dropped by a holder that could not
                   repair): its entries may be odd, repair them. */
                __sync_synchronize();
                if (store_header->start_pid != 0) took_over = 1;
                break;
            }
            continue;
        }
        if (holder == me) {              /* not ours (proc_lock): dead */
            (void)hand_back(me);
            continue;
        }
        if (holder_dead(holder, (spins & 15u) == 0)) {
            if (__sync_bool_compare_and_swap(&store_header->lock, holder,
                    me)) {
                took_over = 1;
                break;
            }
            continue;
        }
        if (++spins < 64) sched_yield();
        else short_sleep();
    }
    return lock_finish(me, start, took_over, fix);
}

static int lock_acquire(void)
{
    return lock_take(1);
}

/* The lock only if it is free right now: never waits (a reader must not
   block behind a writer, which may be stopped) and takes nothing over.
   0 (held, as lock_acquire), -EBUSY, or -EIO. */
static int lock_try(void)
{
    uint32_t me = (uint32_t)getpid();
    uint64_t start;
    int took_over = 0;

    if (store_header->lock != 0) return -EBUSY;
    start = own_identity();
    if (!proc_lock_try((pid_t)me)) return -EBUSY;
    if (!__sync_bool_compare_and_swap(&store_header->lock, 0u, me)) {
        proc_lock_release();
        return -EBUSY;
    }
    __sync_synchronize();
    if (store_header->start_pid != 0) took_over = 1;
    return lock_finish(me, start, took_over, 1);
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
    if (!is_empty(&wm->entries[(p + 1u) & wm->mask])) return;
    for (steps = 0; steps < wm->capacity; steps++) {
        volatile struct owner_entry *e = &wm->entries[p];
        if (is_empty(e) || is_live(e)) return;
        entry_write(e, 0, 0, 0, 0);
        p = (p - 1u) & wm->mask;
    }
}

/* No live entry left: every tombstone can go (a table left all
   tombstones after it filled has no EMPTY slot for the trim to start). */
static void clear_tombstones(void)
{
    uint32_t i;
    for (i = 0; i < wm->capacity; i++)
        if (!is_empty(&wm->entries[i]) && !is_live(&wm->entries[i]))
            entry_write(&wm->entries[i], 0, 0, 0, 0);
}

/* One pass moving each LIVE entry to the first non-LIVE slot of its own
   chain, looking no further than the chain's first EMPTY slot (a later
   duplicate of a key, left by a crash mid-move, becomes a tombstone: the
   first copy is the one set and get find).  The number of entries moved
   or dropped. */
static uint32_t move_pass(void)
{
    uint32_t start = 0, i, n, changed = 0;
    for (i = 0; i < wm->capacity; i++)
        if (is_empty(&wm->entries[i])) {
            start = (i + 1u) & wm->mask;
            break;
        }
    for (n = 0; n < wm->capacity; n++) {
        uint32_t j = (start + n) & wm->mask, s, free_slot = NONE;
        volatile struct owner_entry *e = &wm->entries[j];
        uint32_t dev, uid, gid;
        uint64_t ino;
        int duplicate = 0;
        if (is_empty(e) || !is_live(e)) continue;
        dev = e->dev;
        ino = (uint64_t)e->ino_lo | ((uint64_t)e->ino_hi << 32);
        uid = e->uid;
        gid = e->gid;
        for (s = entry_home(wm, e); s != j; s = (s + 1u) & wm->mask) {
            volatile struct owner_entry *t = &wm->entries[s];
            if (is_empty(t)) {
                if (free_slot == NONE) free_slot = s;
                break;
            }
            if (!is_live(t)) {
                if (free_slot == NONE) free_slot = s;
            } else if (same_key(t, dev, ino)) {
                duplicate = 1;
                break;
            }
        }
        if (duplicate) {
            entry_write(e, dev, ino, 0, 0);
            changed++;
        } else if (free_slot != NONE) {
            entry_write(&wm->entries[free_slot], dev, ino, uid, gid);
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
    for (k = 0; k < 2u * wm->capacity; k++) {
        uint32_t i = wm->mask - (k & wm->mask);
        volatile struct owner_entry *e = &wm->entries[i];
        int covered = cover > 0;
        if (cover > 0) cover--;
        if (is_empty(e)) continue;
        if (is_live(e)) {
            uint32_t reach = (i - entry_home(wm, e)) & wm->mask;
            if (reach > cover) cover = reach;
        } else if (!covered && k >= wm->capacity) {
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

/* Under the lock: the table grown x4 (see GROWTH at the top).  0, or
   -ENOSPC at the largest size, or -errno (nothing changed). */
static int grow(void)
{
    uint32_t next = wm->capacity * 4u;
    struct stat64 status;
    int fd, result = 0, k;

    if (next > cap_max || next > CAP_MAX) return -ENOSPC;
    fd = store_open(store_path, O_RDWR, 0);
    if (fd < 0) return -errno;
    if (fstat64(fd, &status) != 0) result = -errno;
    else if ((uint64_t)status.st_size < (uint64_t)size_for(next) &&
            ftruncate(fd, (off_t)size_for(next)) != 0)
        result = -errno;
    close(fd);
    if (result == 0) result = map_capacity(next);
    if (result != 0) return result;
    k = level_of(next);
    DIE_AT(4);
    store_header->gen = store_header->gen | 1u;
    __sync_synchronize();
    /* The new region: EMPTY (a file grown before, by a growth that died
       or a store reset since, may hold old entries there). */
    memset((void *)&maps[k].entries[wm->capacity], 0,
        (size_t)(next - wm->capacity) * sizeof(struct owner_entry));
    __sync_synchronize();
    store_header->capacity = next;
    __sync_synchronize();
    wm = &maps[k];
    DIE_AT(5);
    rebuild();
    return 0;
}

/* Under the lock: whether a walk of walked slots (no_empty: it met no
   EMPTY slot) calls for a rebuild. */
static uint32_t walk_limit_of(uint32_t capacity)
{
    uint32_t limit = capacity / 16u;
    return limit < 4096u ? limit : 4096u;
}

/* Also read without the lock (by a reader, as a hint) for a table of
   capacity entries. */
static int rebuild_wanted_at(uint32_t capacity, uint32_t walked,
    int no_empty)
{
    uint32_t count = store_header->count, used = store_header->used;
    uint32_t tombstones = used > count ? used - count : 0;
    uint32_t limit = walk_limit_of(capacity);
    if (count >= capacity || tombstones == 0) return 0;
    if (no_empty) return 1;
    if (tombstones > count + limit) return 1;
    return walked > limit && tombstones >= limit / 4u &&
        count <= capacity / 2u;
}

static int rebuild_wanted(uint32_t walked, int no_empty)
{
    return rebuild_wanted_at(wm->capacity, walked, no_empty);
}

static int store_ready(void);

/* The table can't be mapped at its size (no descriptor left for the
   remap: EMFILE): the owner is not recorded, and the call goes on as with
   the fixed-size store, which never needed a remap. */
static int unmapped(void)
{
    diag("owner-store-unmapped");
    return 0;
}

/* A new key and no free slot, and the growth failed otherwise than by
   reaching the largest size (the file could not be grown, opened or
   mapped at the new size): the owner is not recorded either. */
static int grow_failed(void)
{
    diag("owner-store-grow-failed");
    return 0;
}

int guest_owner_set(uint64_t dev64, uint64_t ino, uint32_t uid, uint32_t gid)
{
    uint32_t dev = (uint32_t)dev64, i, n, free_slot, found;
    int no_empty, grown = 0;

    if (!store_ready()) return (uid != 0 || gid != 0) ? -EPERM : 0;
    if (dev == 0 && ino == 0) return 0;  /* not a key (EMPTY) */
    if (lock_acquire() != 0) return unmapped();
    DIE_AT(1);
    for (;;) {
        free_slot = found = NONE;
        no_empty = 0;
        i = key_hash(dev, ino) & wm->mask;
        for (n = 0; n < wm->capacity; n++, i = (i + 1u) & wm->mask) {
            volatile struct owner_entry *e = &wm->entries[i];
            if (is_empty(e)) {
                if (free_slot == NONE) free_slot = i;
                break;
            }
            if (is_live(e)) {
                if (same_key(e, dev, ino)) {
                    found = i;
                    break;
                }
            } else if (free_slot == NONE) {
                free_slot = i;
            }
        }
        last_walk = n == wm->capacity ? n : n + 1u;
        if (n == wm->capacity) no_empty = 1;
        /* A new key with no free slot: grow first, then look again. */
        if (found == NONE && (uid != 0 || gid != 0) && free_slot == NONE &&
                (grown = grow()) == 0)
            continue;
        break;
    }
    if (found != NONE) {
        volatile struct owner_entry *e = &wm->entries[found];
        entry_write(e, dev, ino, uid, gid);
        if (uid == 0 && gid == 0) {
            store_header->count = store_header->count - 1u;
            if (store_header->count == 0) clear_tombstones();
            else trim_tombstones(found);
        }
    } else if (uid != 0 || gid != 0) {
        if (free_slot == NONE) {
            lock_release();
            if (grown != -ENOSPC) return grow_failed();
            diag("owner-store-full");
            return -ENOSPC;
        }
        entry_write(&wm->entries[free_slot], dev, ino, uid, gid);
        store_header->count = store_header->count + 1u;
        /* More than half LIVE: a larger table.  No EMPTY slot met at a
           lower load: the rebuild below makes some. */
        if (store_header->count > wm->capacity / 2u && grow() == 0)
            no_empty = 0;
    }
    if (rebuild_wanted(last_walk, no_empty)) {
        rebuild();
        /* Still no EMPTY slot (chains a few move passes could not
           untangle): a larger table, which has room. */
        if (store_header->used >= wm->capacity) (void)grow();
    }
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
static int lookup(const struct owner_map *m, uint32_t dev, uint64_t ino,
    uint32_t *uid, uint32_t *gid)
{
    uint32_t i = key_hash(dev, ino) & m->mask, n;
    int skipped = 0;
    for (n = 0; n < m->capacity; n++, i = (i + 1u) & m->mask) {
        struct owner_entry copy;
        if (!snapshot(&m->entries[i], &copy)) {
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
    last_walk = n == m->capacity ? n : n + 1u;
    return skipped ? -1 : 0;
}

/* A dead holder's lock, taken over (and the table repaired) and given
   back.  1 if the holder was dead. */
static int take_over_dead(void)
{
    uint32_t holder = store_header->lock;
    pid_t me = getpid();
    if (holder == 0) return 0;
    /* Our own pid: no thread of ours takes or holds the lock (proc_lock),
       so a dead process with this pid held it; lock_take hands it back. */
    if (holder == (uint32_t)me ? proc_lock == me : !holder_dead(holder, 1))
        return 0;
    if (lock_acquire() == 0) lock_release();
    return 1;
}

/* An odd entry, or an odd generation, while the lock is free: no writer
   is at it (only the lock holder writes, and it makes both even before it
   lets go), so a holder died and the lock was let go without the repair
   (a path that lost the duty).  Take the free lock (never waiting) and
   repair whatever is odd under it.  1 if something was repaired. */
static int repair_orphans(void)
{
    uint32_t i;
    int odd;
    if (store_header->lock != 0 || lock_try() != 0) return 0;
    odd = (store_header->gen & 1u) != 0;
    for (i = 0; !odd && i < wm->capacity; i++)
        if ((wm->entries[i].seq & 1u) != 0) odd = 1;
    if (odd) repair();
    lock_release();
    return odd;
}

void guest_owner_get(uint64_t dev64, uint64_t ino, uint32_t *uid,
    uint32_t *gid)
{
    uint32_t dev = (uint32_t)dev64;
    int tries = 0, waits = 0;

    *uid = 0;
    *gid = 0;
    if (dev == 0 && ino == 0) return;
    /* A key off the rootfs has no entry (the callers store none): no
       open for it. */
    if (open_state != STATE_ON && root_known && dev != root_dev) return;
    if (!store_ready()) return;
    while (tries < WALK_TRIES) {
        uint32_t gen = store_header->gen;
        struct owner_map *m;
        int result;
        __sync_synchronize();
        if ((gen & 1u) != 0) {           /* a rebuild: wait for it */
            if (take_over_dead()) continue;
            if (waits >= 2 && repair_orphans()) continue;
            if (++waits > REBUILD_WAITS) break;
            short_sleep();
            continue;
        }
        m = current_map();               /* grown: map the new size */
        if (m == NULL) {                 /* can't map it (EMFILE): retry */
            tries++;
            short_sleep();
            continue;
        }
        result = lookup(m, dev, ino, uid, gid);
        __sync_synchronize();
        if (store_header->gen != gen) {  /* overlapped a rebuild */
            *uid = 0;
            *gid = 0;
            if (++waits > REBUILD_WAITS) break;
            continue;
        }
        if (result >= 0) {
            /* A long walk the tombstones may cause: rebuild, once.
               Asked without the lock first, then done only if the lock
               is free: a stat never waits behind a writer for this. */
            if (last_walk > walk_limit_of(m->capacity)) {
                uint32_t walked = last_walk;
                if (rebuild_wanted_at(m->capacity, walked,
                        walked == m->capacity) && lock_try() == 0) {
                    if (store_header->gen == gen &&
                            rebuild_wanted(walked, walked == wm->capacity))
                        rebuild();
                    lock_release();
                }
                last_walk = walked;
            }
            return;
        }
        tries++;
        if (take_over_dead()) continue;
        if (tries >= 2 && repair_orphans()) continue;
        short_sleep();
    }
    *uid = 0;
    *gid = 0;
}

/* ---- open ---- */

static void unmap_store(void)
{
    int k;
    for (k = 0; k < LEVELS; k++) {
        if (maps[k].header != NULL)
            munmap((void *)maps[k].header, size_for(maps[k].capacity));
        memset(&maps[k], 0, sizeof(maps[k]));
    }
    current = NULL;
    store_header = NULL;
}

static int header_matches(volatile const struct owner_header *h)
{
    return h->magic == OWNER_MAGIC && h->version == OWNER_VERSION &&
        level_of(h->capacity) >= 0 && h->root_dev == root_dev &&
        h->root_ino_lo == (uint32_t)root_ino &&
        h->root_ino_hi == (uint32_t)(root_ino >> 32);
}

/* The header of an empty table of CAP_MIN entries (those are EMPTY
   already).  The lock and start words are left to their holder. */
static void write_header(volatile struct owner_header *h)
{
    h->magic = 0;
    __sync_synchronize();
    h->version = OWNER_VERSION;
    h->root_dev = root_dev;
    h->root_ino_lo = (uint32_t)root_ino;
    h->root_ino_hi = (uint32_t)(root_ino >> 32);
    h->capacity = CAP_MIN;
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
   repair when the table is reset, every entry used is rewritten): a
   header that still doesn't match is reset to an empty table of CAP_MIN
   entries.  1 when the header matched and a takeover's repair is still
   owed (see lock_drop). */
static int reset_store(void)
{
    uint32_t i;
    int took_over = lock_take(0);
    if (header_matches(store_header)) {
        /* Reset by another process meanwhile.  A dead holder's lock taken
           over here keeps its repair duty: let it go with start_pid set,
           for the next holder (the caller takes it at once). */
        if (took_over) {
            lock_drop();
            return 1;
        }
    } else {
        int was_store = store_header->magic != 0;
        store_header->magic = 0;
        __sync_synchronize();
        for (i = 0; i < CAP_MIN; i++) {
            volatile struct owner_entry *e = &wm->entries[i];
            if ((e->seq & 1u) != 0) e->seq = e->seq + 1u;
            if (!is_empty(e) || e->uid != 0 || e->gid != 0)
                entry_write(e, 0, 0, 0, 0);
        }
        write_header(store_header);
        if (was_store) diag("owner-store-reset");
    }
    lock_release();
    return 0;
}

/* The store created in place (its header is written by reset_store,
   under the lock), or the one another process made meanwhile: never
   replaced.  The fd, or -errno. */
static int create_in_place(const char *path)
{
    int fd = store_open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0 || errno != EEXIST) return fd >= 0 ? fd : -errno;
    fd = store_open(path, O_RDWR, 0);    /* another process won */
    return fd >= 0 ? fd : -errno;
}

/* Create the store under a temp name, then link it into place.  The fd
   of the file now at path, or -errno. */
static int create_store(const char *path)
{
    char temp[PATH_MAX];
    int fd, result, linked;
    void *map;

    if (snprintf(temp, sizeof(temp), "%s.%d", path, (int)getpid()) >=
            (int)sizeof(temp))
        return -ENAMETOOLONG;
    unlink(temp);                        /* a stale one of this pid */
    fd = store_open(temp, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -errno;
    map = MAP_FAILED;
    result = ftruncate(fd, (off_t)size_for(CAP_MIN)) == 0 ? 0 : -errno;
    if (result == 0) {
        map = mmap(NULL, size_for(CAP_MIN), PROT_READ | PROT_WRITE,
            MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) result = -errno;
    }
    if (result != 0) {
        close(fd);
        unlink(temp);
        return result;
    }
    write_header(map);
    munmap(map, size_for(CAP_MIN));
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
        fd = store_open(path, O_RDWR, 0);  /* another process won */
        return fd >= 0 ? fd : -errno;
    }
    return create_in_place(path);
}

/* The store is opened (mapped, created, reset, and its lock repaired if
   an old image of this process died holding it) on its first use, not at
   start-up: most processes (an exec'd /bin/true) never look up a rootfs
   file's owner, and the open costs about 1 ms (path lookups on QNX).
   The root's dev and inode are known from the start, so hidden(),
   on_rootfs() and apply() of a file off the rootfs open nothing.  The
   state: CLOSED (host mode, nothing to open), PENDING, OPENING (one
   thread opens; the others wait), ON, OFF (failed; owner-store-off said
   once).  A fork child inherits the state and any mapping; a child forked
   while another thread of the parent was opening finds OPENING with the
   parent's pid in open_pid and starts the open again itself. */
static int open_result;                  /* the last open's, for OFF */
static const char *pending_root;         /* NULL: no rootfs */

static int open_now(void);

/* 1 when the store is on (opened now if it was pending). */
static int store_ready(void)
{
    for (;;) {
        int state = open_state;
        if (state == STATE_ON) return 1;
        if (state == STATE_CLOSED || state == STATE_OFF) return 0;
        if (state == STATE_PENDING) {
            open_pid = getpid();
            if (__sync_bool_compare_and_swap(&open_state, STATE_PENDING,
                    STATE_OPENING)) {
                open_result = open_now();
                __sync_synchronize();
                open_state = open_result == 0 ? STATE_ON : STATE_OFF;
                __sync_synchronize();
                return open_result == 0;
            }
            continue;
        }
        if (open_pid != getpid())        /* the opener is in the parent */
            (void)__sync_bool_compare_and_swap(&open_state, STATE_OPENING,
                STATE_PENDING);
        else
            sched_yield();
    }
}

/* Forget the open store and record the rootfs (root NULL: none, or its
   stat failed) for an open on first use. */
static void open_later(const char *host_root, const struct stat64 *root)
{
    unmap_store();
    root_known = 0;
    pending_root = NULL;
    open_result = 0;
#ifndef GUEST_OWNER_TESTING
    host_uid = (uint32_t)getuid();
#endif
    if (host_root != NULL && root != NULL) {
        root_dev = (uint32_t)root->st_dev;
        root_ino = (uint64_t)root->st_ino;
        root_known = 1;
    }
    /* Host mode: the store stays closed, but a store left by an earlier
       run still has its name hidden (guest_owner_hidden needs the root). */
    if (guest_cred_host_mode()) {
        open_state = STATE_CLOSED;
        return;
    }
    if (host_root != NULL && root != NULL) {
        pending_root = host_root;
        if (snprintf(store_path, sizeof(store_path), "%s/%s", host_root,
                GUEST_OWNER_FILE) >= (int)sizeof(store_path))
            store_path[0] = '\0';
    }
    open_state = STATE_PENDING;
}

int guest_owner_open(const char *host_root)
{
    struct stat64 status;
    int stat_failed = 0;
    if (host_root != NULL && stat64(host_root, &status) != 0) {
        stat_failed = -errno;
        host_root = NULL;
    }
    open_later(host_root, host_root != NULL ? &status : NULL);
    if (open_state == STATE_CLOSED) return 0;   /* host mode */
    if (stat_failed != 0) {
        open_state = STATE_OFF;
        diag("owner-store-off");
        return stat_failed;
    }
    return store_ready() ? 0 : open_result;
}

int guest_owner_open_root(const char *host_root, uint64_t dev, uint64_t ino)
{
    struct stat64 status;
    memset(&status, 0, sizeof(status));
    status.st_dev = dev;
    status.st_ino = ino;
    open_later(host_root, host_root != NULL ? &status : NULL);
    return host_root != NULL || guest_cred_host_mode() ? 0 : -ENOENT;
}

/* The open itself (store_ready's winner).  0, or -errno after the
   owner-store-off line. */
static int open_now(void)
{
    struct stat64 status;
    int fd, result, handed_back;
    uint32_t me;

    unmap_store();                       /* an inherited half open */
    if (pending_root == NULL) {
        result = -ENOENT;
        goto off;
    }
    if (store_path[0] == '\0') {
        result = -ENAMETOOLONG;
        goto off;
    }
    fd = store_open(store_path, O_RDWR, 0);
#ifdef GUEST_OWNER_TESTING
    if ((test_faults & 1) != 0 && fd >= 0) {
        close(fd);
        fd = -1;
        errno = ENOENT;
    }
#endif
    if (fd < 0 && errno == ENOENT) fd = create_store(store_path);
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
    if ((uint64_t)status.st_size < (uint64_t)size_for(CAP_MIN) &&
            ftruncate(fd, (off_t)size_for(CAP_MIN)) != 0) {
        result = -errno;
        close(fd);
        goto off;
    }
    result = map_level_fd(fd, 0);
    close(fd);
    if (result != 0) goto off;
    store_header = maps[0].header;
    current = &maps[0];
    /* A lock word with our own pid belongs to an old image of this
       process that died holding it (execve kills the other threads; QNX
       keeps the pid; no thread of this image can hold it yet, the store
       is not open).  Another process may be taking it over at the same
       moment by the start-time rule (QNX moves the start time at
       execve), so it is not simply used: first the old image's start
       record is marked HANDED_BACK (by CAS, so a takeover's own record
       is never overwritten), so no process judges this pid by the old
       start time any more; then the lock is handed back by CAS (pid ->
       0), and start_pid stays set: whoever takes the free lock next,
       this process right below or another, sees it and repairs.  If the
       other process's CAS won, it repairs as any takeover does.  A
       takeover judged on the old record before the mark checks the
       record again after its slow start-time read (holder_dead).  Works
       with no start times (identity 0) too. */
    me = (uint32_t)getpid();
    handed_back = 0;
    if (store_header->lock == me) handed_back = hand_back(me);
    if (!header_matches(store_header) && reset_store()) handed_back = 1;
    if (current_map() == NULL) {         /* the table's size */
        result = -EIO;
        goto off;
    }
    if (handed_back && lock_take(1) == 0) lock_release();
    return 0;

off:
    unmap_store();
    diag("owner-store-off");
    return result;
}

int guest_owner_enabled(void)
{
    return store_ready();
}

int guest_owner_count(void)
{
    return store_ready() ? (int)store_header->count : 0;
}

#ifdef GUEST_OWNER_TESTING
int guest_owner_test_used_slots(void)
{
    struct owner_map *m;
    uint32_t i;
    int used = 0;
    if (open_state != STATE_ON || (m = current_map()) == NULL) return 0;
    for (i = 0; i < m->capacity; i++)
        if (!is_empty(&m->entries[i])) used++;
    return used;
}

int guest_owner_test_odd_entries(void)
{
    struct owner_map *m;
    uint32_t i;
    int odd = 0;
    if (open_state != STATE_ON || (m = current_map()) == NULL) return 0;
    for (i = 0; i < m->capacity; i++)
        if ((m->entries[i].seq & 1u) != 0) odd++;
    return odd;
}

unsigned guest_owner_test_capacity(void)
{
    return open_state == STATE_ON ? store_header->capacity : 0;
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
    (void)msync((void *)store_header, size_for(current->capacity), MS_SYNC);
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
