/*
 * Device-wide guest pid table (Phase 6 part 1).
 *
 * LAYOUT
 *
 * One /dev/shmem object per user ("/linuxemu-pids-<uid>-v3", or
 * LINUXEMU_GUEST_PID_TABLE), zero-filled at creation, which is a valid
 * empty table:
 *   header   magic, the shared next-id cursor, the shared sequence counter
 *   slots    GUEST_PID_MAX slots indexed by id (0 and 1 unused): one
 *            control word `ctl`, the only word whose value carries state,
 *            and plain fields written only while the writer owns the slot
 *            exclusively: key (pid, tid), claimant pid, incarnation `inc`,
 *            the subject process's start time (two words), and the
 *            guest ids the process published: ruid, euid, rgid, egid and
 *            ruid last (CRED_UNSET: not published)
 *   index    BUCKETS words, the reverse index key -> id.  A key may sit in
 *            any of the WINDOW buckets from hash(key); every search scans
 *            the whole window, so emptying a bucket never cuts a chain and
 *            there are no tombstones.  A bucket holds 0 or an entry
 *            (inc tag << 15 | id), the tag being the low 17 bits of the
 *            slot's `inc` when the entry was made.
 * Every change is one __sync CAS or atomic add on one aligned 32-bit word
 * (ARMv7 ldrex/strex).  No 64-bit atomics (not lock-free on every
 * toolchain), no pthread object, nothing that a dead process leaves held.
 *
 * SLOT STATES (ctl)
 *
 *   FREE          0
 *   CLAIMING(P)   bit 31 set, low 31 bits = claimant QNX pid P.  Only P
 *                 writes the fields; no index entry exists yet.
 *   PENDING(s)    fields written; P is adding the index entry and checking
 *                 for rival entries of the same key.  Not yet visible to
 *                 lookups.  s = inc, from the shared sequence counter.
 *   LIVE(s)       the key's id.
 *   EXEC(s)       LIVE, its process is between exec_begin and exec_adopt.
 *   RELEASING(s)  being freed: entries of (id, inc) are being removed.
 * Non-CLAIMING states are (state << 28 | seq), seq 28 bits from the shared
 * counter.  The seq makes every PENDING/LIVE/EXEC/RELEASING value unique,
 * so a CAS from a value read earlier fails if the slot was freed and taken
 * again in between (no ABA).  CLAIMING(P) has no seq: it can only recur if
 * P itself claims again, and it is only ever taken from P by others once
 * P is dead.  A slot is read as a snapshot: ctl, barrier, fields, barrier,
 * ctl again, retried until both ctl reads agree; the fields belong to a
 * state's incarnation because they are written only in CLAIMING (or in
 * EXEC for the start time), and every way back into a readable state gets
 * a fresh seq.
 *
 * TRANSITIONS (CAS on ctl unless said otherwise)
 *
 *   claim       FREE -> CLAIMING(me), at the slot the cursor gives
 *               (atomic add on header.next, cyclic over 2..MAX-1).
 *   publish     me writes pid, tid, claimant=me, inc=s (new seq), start,
 *               then CLAIMING(me) -> PENDING(s).
 *   insert      CAS an empty bucket in the key's window 0 -> (tag(s)|id).
 *   resolve     scan the window; for every other entry of the same key:
 *                 LIVE/EXEC and valid  -> we lose: free ours, return it;
 *                 LIVE/EXEC and stale  -> reclaim it, go on;
 *                 PENDING, claimant dead -> reclaim it, go on;
 *                 PENDING, lower id    -> we lose: free ours, retry (the
 *                                         retry waits for it, see below);
 *                 PENDING, higher id   -> kill it: PENDING(s') ->
 *                                         RELEASING(s'), then free it; if
 *                                         that CAS fails re-read and judge
 *                                         the entry again.
 *   commit      PENDING(s) -> LIVE(s).  If it fails a rival killed us:
 *               the killer frees the slot, we retry from the top.
 *   free        PENDING/LIVE/EXEC(s) -> RELEASING(s); remove every bucket
 *               holding exactly (tag(s)|id) in the key's window (CAS each
 *               to 0); RELEASING(s) -> FREE.  Anyone who meets a
 *               RELEASING slot may finish it: each step is idempotent,
 *               and the final CAS succeeds once.
 *   exec_begin  LIVE(s) -> EXEC(s), own process slot only.
 *   exec_abort  EXEC(s) -> LIVE(s).
 *   exec_adopt  (LIVE(s) -> EXEC(s) if unmarked), write start time,
 *               EXEC(s) -> LIVE(s2) with a new seq, so a reclaimer that
 *               judged the slot by the old start time fails its CAS.
 *               First it frees claims the old image's threads left under
 *               our pid (CLAIMING(me) -> FREE, PENDING with claimant me
 *               via free): the claimant pid lives on, so nobody else
 *               would.  begin/abort/adopt act on the caller's own process
 *               slot only.
 *
 * HALF-FINISHED WORK AND RECOVERY
 *
 * Every claimant leaves its pid where others can see it: CLAIMING(P) in
 * ctl itself, PENDING with the claimant field (written before PENDING is
 * published).  Any process that meets such a slot (the allocator sweeping
 * with the cursor, a scan of the key's window) checks kill(P, 0): on
 * ESRCH it reclaims: CLAIMING(P) -> FREE directly (no entry can exist
 * yet), PENDING via free.  A claimant dead between insert and the
 * PENDING->LIVE commit leaves PENDING plus an entry: free removes the
 * entry.  A claimant dead between the slot claim and the insert leaves
 * PENDING with no entry: free finds nothing to remove.  A process dead
 * inside free leaves RELEASING, finished by the next one to meet it.  A
 * claimant killed by a rival but still running inserts its entry late or
 * finds its commit failing; its entry then carries a tag that no longer
 * matches the slot (or a slot not PENDING/LIVE/EXEC) and is garbage:
 * every scan that meets a garbage entry clears it (CAS entry -> 0).
 * A live claimant that stops (SIGSTOP) mid-claim blocks nobody: lookups
 * ignore PENDING slots, the allocator skips them, and a get-or-create of
 * the same key waits at most PENDING_WAIT_MS before killing the entry
 * (killing a PENDING entry is always safe: its commit then fails).
 *
 * LIVENESS (who may reclaim a LIVE/EXEC slot)
 *
 * The subject QNX process is gone (kill(pid, 0) == ESRCH) and, for a
 * process slot, no process group with its pid is left (kill(-pid, 0) ==
 * ESRCH: a group outlives its reaped leader and keeps the leader's id),
 * or, for a LIVE (not EXEC) slot, the identity callback gives a start
 * time for its pid that differs from the stored one (pid reused; a dead
 * leader's pid reads 0, unknown).  A start time of 0 means
 * unknown (another user's process: /proc/<pid>/as is EPERM) and never
 * counts as a mismatch, so such slots go on ESRCH only.  Thread slots
 * store their process's start time and are judged by their process (a
 * thread that exits is released explicitly).  An exited, unreaped child
 * still answers kill(pid, 0) and keeps its id.
 *
 * THE CURSOR'S SWEEP
 *
 * The allocator (claim) judges the busy slots the cursor passes on ESRCH
 * alone, never on a start-time read: a read costs a /proc/<pid>/as open
 * (1-2 ms on the Passport) for each LIVE slot with a start time it
 * passes, on every thread creation and every claim.  Skipping it is
 * sound: the liveness rule says when a slot MAY be reclaimed, and the
 * sweep only reclaims less.  A slot whose pid was reused by another
 * process (start-time mismatch, subject alive) is then reclaimed by its
 * key's own find(), which every get-or-create and lookup of that pid
 * runs first and which judges a mismatch on a fresh read, before any new
 * slot is made for the key; so the key still never gets two ids.  Until
 * that lookup, or until the new process is gone (ESRCH), the stale slot
 * only holds one id out of the allocator's reach (QNX reuses a pid only
 * after its 19-bit generation wraps, so such slots are rare).
 *
 * WHY ONE KEY NEVER HAS TWO IDS, AND ONE ID NEVER TWO KEYS
 *
 * One id is one slot holding one key per incarnation, so an id has one
 * key.  Suppose two slots i and j were LIVE with one key at once.  Both
 * inserted an entry and then scanned the whole window.  Say j's insert
 * came after i's in the CAS order.  j's scan started after j's insert,
 * hence after i's, and i's entry is only removed once i's incarnation is
 * ending (freed or killed), so j's scan met i's entry.  It saw i LIVE
 * (j loses or, if i was stale, freed i), or PENDING: a lower i made j
 * lose; a higher i was killed by CAS (then i's commit fails), and if that
 * CAS failed because i had committed, j judged i again as LIVE and lost.
 * Either way j did not commit while i was or would become LIVE.  A key
 * whose subject is dead may briefly have a LIVE slot being freed and a new
 * one, never two valid ones.
 *
 * The index window can fill (64 buckets, 4 times as many buckets as ids,
 * so practically never); that insert fails as -EAGAIN, like a full table.
 */
#include "guest_pid.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define TABLE_MAGIC 0x4c505433u          /* "LPT3", layout v3 */
#define IDS (GUEST_PID_MAX - 2)
#define BUCKETS (1u << 17)
#define WINDOW 64u
#define PENDING_WAIT_MS 50
#define RETRIES 10000

#define CTL_CLAIMING 0x80000000u
#define CTL_STATE_SHIFT 28
#define CTL_SEQ_MASK 0x0fffffffu
enum { ST_FREE = 0, ST_PENDING = 1, ST_LIVE = 2, ST_EXEC = 3,
       ST_RELEASING = 4, ST_CLAIMING = 8 };

#define ENTRY_ID_MASK 0x7fffu
#define ENTRY_TAG_SHIFT 15
#define ENTRY_TAG_MASK 0x1ffffu                /* 32 - 15 bits */

struct slot {
    volatile uint32_t ctl;
    volatile int32_t pid;
    volatile int32_t tid;
    volatile int32_t claimant;
    volatile uint32_t inc;
    volatile uint32_t start_lo;
    volatile uint32_t start_hi;
    /* The guest ids of a Linuxemu process (guest_pid_set_cred).  Plain
       stores by the owning process only, never part of the protocol: a
       reader may see a mix of old and new values across the four words
       for an instant, which is acceptable.  ruid is CRED_UNSET while the
       slot is CLAIMING, so a claimed slot never shows a previous
       occupant's ids, and it is stored last once the owner published
       (Linux has no uid -1).  The slot is 48 bytes: QNX fork() costs
       about 0.2 ms per touched MiB of shared memory and the ids cycle
       through every slot, so the table grows no more than it must. */
    volatile uint32_t ruid, euid, rgid, egid;
    uint32_t reserved;
};

#define CRED_UNSET 0xffffffffu

struct table {
    volatile uint32_t magic;
    volatile uint32_t next;
    volatile uint32_t seq;
    uint32_t reserved[13];
    struct slot slots[GUEST_PID_MAX];
    volatile uint32_t buckets[BUCKETS];
};

struct snap {
    uint32_t ctl;
    pid_t pid;
    int tid;
    pid_t claimant;
    uint32_t inc;
    uint64_t start;
};

static struct table *table;
static uint64_t (*identity_fn)(pid_t);

void guest_pid_set_identity(uint64_t (*identity)(pid_t))
{
    identity_fn = identity;
}

int guest_pid_open(void)
{
    char name[256];
    const char *env = getenv("LINUXEMU_GUEST_PID_TABLE");
    struct stat st;
    struct table *map;
    uint32_t magic;
    int fd;

    if (table != NULL) return 0;
    if (env != NULL && env[0] != '\0') {
        if (strlen(env) >= sizeof(name)) return -ENAMETOOLONG;
        strcpy(name, env);
    } else {
        snprintf(name, sizeof(name), "/linuxemu-pids-%u-v3",
            (unsigned)getuid());
    }
    fd = shm_open(name, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return -errno;
    if (fstat(fd, &st) != 0) goto fail;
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

static int ctl_state(uint32_t ctl)
{
    if (ctl & CTL_CLAIMING) return ST_CLAIMING;
    return (int)(ctl >> CTL_STATE_SHIFT);
}

static uint32_t make_ctl(int state, uint32_t seq)
{
    return ((uint32_t)state << CTL_STATE_SHIFT) | (seq & CTL_SEQ_MASK);
}

static uint32_t entry_of(int32_t id, uint32_t inc)
{
    return (inc << ENTRY_TAG_SHIFT) | (uint32_t)id;
}

static uint32_t new_seq(void)
{
    return __sync_add_and_fetch(&table->seq, 1u) & CTL_SEQ_MASK;
}

static uint32_t window_of(pid_t pid, int tid)
{
    uint32_t h = (uint32_t)pid * 0x9e3779b1u ^ (uint32_t)tid * 0x85ebca77u;
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return h & (BUCKETS - 1);
}

static volatile uint32_t *bucket_at(uint32_t window, unsigned k)
{
    return &table->buckets[(window + k) & (BUCKETS - 1)];
}

static void read_slot(int32_t id, struct snap *s)
{
    struct slot *slot = &table->slots[id];
    uint32_t again;
    do {
        s->ctl = slot->ctl;
        __sync_synchronize();
        s->pid = slot->pid;
        s->tid = slot->tid;
        s->claimant = slot->claimant;
        s->inc = slot->inc;
        s->start = (uint64_t)slot->start_hi << 32 | slot->start_lo;
        __sync_synchronize();
        again = slot->ctl;
    } while (again != s->ctl);
}

static int alive(pid_t pid)
{
    return kill(pid, 0) == 0 || errno != ESRCH;
}

/* A process slot's subject lives while its process does or while a
   process group with its pid does (a pgid is its leader's pid: the
   group, and with it the id, outlives a reaped leader, as on Linux).
   A thread slot is judged by its process alone.  kill() only: safe in
   a signal handler. */
static int subject_alive(pid_t pid, int tid)
{
    if (alive(pid)) return 1;
    return tid == 0 && (kill(-pid, 0) == 0 || errno != ESRCH);
}

static uint64_t identity_of(pid_t pid)
{
    return identity_fn != NULL ? identity_fn(pid) : 0;
}

/* A LIVE or EXEC slot whose subject is gone, or (LIVE) whose pid now has
   another start time.  now: the subject's start time if the caller read
   it, else IDENTITY_UNREAD.  A cached value is only a shortcut for the
   match: it may predate the snapshot (the subject exec'd and adopted the
   slot since), so a mismatch is decided on a fresh read. */
#define IDENTITY_UNREAD (~(uint64_t)0)
/* The caller can't read identities (a signal handler: the callback opens
   a descriptor under the fd layer's lock): only ESRCH makes a slot stale,
   and a slot it creates stores start time 0 (unknown). */
#define IDENTITY_NONE (~(uint64_t)1)

/* Monotonic milliseconds, modulo 2^32 (wraps every 49.7 days of uptime):
   compare only differences, (uint32_t)(later - earlier).  A test may
   substitute the clock (guest_pid_set_clock). */
static uint32_t (*clock_fn)(void);

void guest_pid_set_clock(uint32_t (*clock)(void))
{
    clock_fn = clock;
}

static uint32_t now_ms(void)
{
    struct timespec ts;
    if (clock_fn != NULL) return clock_fn();
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)ts.tv_sec * 1000u + (uint32_t)(ts.tv_nsec / 1000000);
}

/* Start times this thread read lately (identity_of costs a /proc/<pid>/as
   open, 1-2 ms under load).  A lookup without a start time of its own
   (IDENTITY_UNREAD) takes one younger than HINT_MS as the shortcut for a
   match, like the hint guest_pid_from_qnx_started passes: /proc readers
   translate the same few parents, groups and sessions for every row, and
   a fresh read each time made htop's first screen a second late.  The
   shortcut is sound because QNX doesn't hand a pid out again within a
   second (a pid's 19-bit generation wraps only after 524,288 reuses of its
   slot, FINDINGS "Phase 6 pid layout"), so a pid whose start time matched
   that recently is still that process (or dead, which kill() tells).  A
   mismatch is still decided on a fresh read. */
#define HINTS 16
#define HINT_MS 1000
struct hint {
    pid_t pid;                         /* 0: empty */
    uint32_t at;
    uint64_t start;
};
static __thread struct hint hints[HINTS];
static __thread unsigned hint_next;

static uint64_t hint_of(pid_t pid, uint32_t at)
{
    unsigned i;
    for (i = 0; i < HINTS; ++i)
        if (hints[i].pid == pid && (uint32_t)(at - hints[i].at) < HINT_MS)
            return hints[i].start;
    return IDENTITY_UNREAD;
}

static void hint_store(pid_t pid, uint64_t start, uint32_t at)
{
    unsigned i;
    if (start == 0) return;
    for (i = 0; i < HINTS && hints[i].pid != pid; ++i)
        ;
    if (i == HINTS) i = hint_next++ % HINTS;
    hints[i].pid = pid;
    hints[i].start = start;
    hints[i].at = at;
}

static int stale(const struct snap *s, uint64_t now)
{
    uint32_t at = 0;
    int hinted = 0;
    if (!subject_alive(s->pid, s->tid)) return 1;
    if (now == IDENTITY_NONE) return 0;
    if (ctl_state(s->ctl) != ST_LIVE || s->start == 0) return 0;
    if (now == IDENTITY_UNREAD) {
        at = now_ms();
        hinted = 1;
        now = hint_of(s->pid, at);
    }
    if (now == s->start) return 0;
    now = identity_of(s->pid);
    if (hinted) hint_store(s->pid, now, at);
    return now != 0 && now != s->start;
}

/* Fork (guest_pid_forked): `mark` is the shared sequence counter read
   before fork(), so a slot whose incarnation is newer was made after the
   child's QNX pid was free, and that pid is the child's: QNX never hands a
   pid out again before its slot's 19-bit generation wraps (FINDINGS,
   "Phase 6 pid layout"), so no other process can have had it since the
   mark.  Such a slot is the child's and needs no identity read (the
   child's start time, if stored, is the child's own).  An older slot
   predates the child: it is some earlier process's, judged like any other
   (IDENTITY_UNREAD: on a fresh read if it records a start time, on ESRCH
   alone if it records none).  Without a mark, `now` as given. */
static uint64_t judge_now(const struct snap *s, uint64_t now,
    const uint32_t *mark)
{
    uint32_t age;
    if (mark == NULL) return now;
    age = (s->inc - *mark) & CTL_SEQ_MASK;
    return age != 0 && age < (CTL_SEQ_MASK >> 1) ? IDENTITY_NONE
        : IDENTITY_UNREAD;
}

/* An index entry still belongs to its slot's current incarnation. */
static int entry_current(uint32_t entry, const struct snap *s)
{
    int state = ctl_state(s->ctl);
    return (state == ST_PENDING || state == ST_LIVE || state == ST_EXEC)
        && (s->inc & ENTRY_TAG_MASK) == entry >> ENTRY_TAG_SHIFT;
}

/* RELEASING(s): drop the slot's entries, then make it FREE. */
static void finish_free(int32_t id, const struct snap *s)
{
    uint32_t window = window_of(s->pid, s->tid);
    uint32_t entry = entry_of(id, s->inc);
    unsigned k;
    for (k = 0; k < WINDOW; ++k) {
        volatile uint32_t *b = bucket_at(window, k);
        if (*b == entry) __sync_val_compare_and_swap(b, entry, 0u);
    }
    __sync_val_compare_and_swap(&table->slots[id].ctl, s->ctl, 0u);
}

/* PENDING/LIVE/EXEC -> RELEASING -> FREE.  0, or -1 if the slot changed
   under us (someone else moved it on). */
static int begin_free(int32_t id, struct snap *s)
{
    uint32_t releasing = make_ctl(ST_RELEASING, s->ctl);
    if (__sync_val_compare_and_swap(&table->slots[id].ctl, s->ctl,
            releasing) != s->ctl)
        return -1;
    s->ctl = releasing;
    finish_free(id, s);
    return 0;
}

/* Reclaim a slot left by a dead claimant, a dead subject, a reused pid or
   an unfinished free.  1 if it was reclaimable (it may now be FREE). */
static int reclaim(int32_t id, struct snap *s, uint64_t now)
{
    switch (ctl_state(s->ctl)) {
    case ST_CLAIMING:
        if (alive((pid_t)(s->ctl & ~CTL_CLAIMING))) return 0;
        __sync_val_compare_and_swap(&table->slots[id].ctl, s->ctl, 0u);
        return 1;
    case ST_PENDING:
        if (alive(s->claimant)) return 0;
        begin_free(id, s);
        return 1;
    case ST_LIVE:
    case ST_EXEC:
        if (!stale(s, now)) return 0;
        begin_free(id, s);
        return 1;
    case ST_RELEASING:
        finish_free(id, s);
        return 1;
    default:
        return 0;
    }
}

/* Claim a slot with the cursor: the id (CLAIMING(me)), or -EAGAIN.
   The sweep judges the busy slots it passes on ESRCH alone
   (IDENTITY_NONE), never on a start-time read: see "THE CURSOR'S SWEEP"
   at the top. */
static int32_t claim(pid_t me)
{
    uint32_t claiming = CTL_CLAIMING | (uint32_t)me;
    int n;
    for (n = 0; n < IDS; ++n) {
        int32_t id = 2 + (int32_t)(__sync_fetch_and_add(&table->next, 1u)
            % IDS);
        volatile uint32_t *ctl = &table->slots[id].ctl;
        struct snap s;
        if (*ctl != 0) {
            read_slot(id, &s);
            if (!reclaim(id, &s, IDENTITY_NONE)) continue;
        }
        if (__sync_val_compare_and_swap(ctl, 0u, claiming) == 0) return id;
    }
    return -EAGAIN;
}

/* Scan the key's window for its LIVE/EXEC id, clearing garbage and
   reclaiming stale slots on the way.  With create (1), wait (bounded) for
   a rival's PENDING entry of the key, then kill it.  With FIND_PEEK, take
   a LIVE/EXEC slot as it is (no reclaim).  The id, or -ESRCH. */
#define FIND_PEEK (-1)
static int32_t find(pid_t pid, int tid, uint64_t now, int create,
    const uint32_t *mark)
{
    uint32_t window = window_of(pid, tid);
    uint32_t waiting_since = 0;
    int waiting = 0;
    for (;;) {
        int pending = 0, expired = waiting &&
            (uint32_t)(now_ms() - waiting_since) > PENDING_WAIT_MS;
        unsigned k;
        for (k = 0; k < WINDOW; ++k) {
            volatile uint32_t *b = bucket_at(window, k);
            uint32_t entry = *b;
            int32_t id;
            struct snap s;
            if (entry == 0) continue;
            id = (int32_t)(entry & ENTRY_ID_MASK);
            if (id < 2) continue;
            read_slot(id, &s);
            if (!entry_current(entry, &s)) {
                __sync_val_compare_and_swap(b, entry, 0u);
                continue;
            }
            if (s.pid != pid || s.tid != tid) continue;
            if (ctl_state(s.ctl) == ST_PENDING) {
                if (create <= 0) continue;
                if (expired || !alive(s.claimant)) begin_free(id, &s);
                else pending = 1;
                continue;
            }
            if (create != FIND_PEEK
                    && reclaim(id, &s, judge_now(&s, now, mark)))
                continue;
            return id;
        }
        if (!pending) return -ESRCH;
        if (!waiting) {
            waiting = 1;
            waiting_since = now_ms();
        }
        sched_yield();
    }
}

/* Our slot lost to a rival: free it (unless a killer is already on it). */
static void give_up(int32_t id, uint32_t pending)
{
    struct snap s;
    read_slot(id, &s);
    if (s.ctl == pending) begin_free(id, &s);
    else if (s.ctl == make_ctl(ST_RELEASING, pending)) finish_free(id, &s);
}

/* Insert entry for our PENDING slot `id` and settle rivals.  The id of
   the key (ours or a rival's LIVE one), 0 to retry, or -EAGAIN. */
static int32_t settle(int32_t id, uint32_t inc, pid_t pid, int tid,
    uint64_t now, const uint32_t *mark)
{
    uint32_t window = window_of(pid, tid);
    uint32_t entry = entry_of(id, inc);
    uint32_t pending = make_ctl(ST_PENDING, inc);
    unsigned k;

    for (k = 0; k < WINDOW; ++k) {
        volatile uint32_t *b = bucket_at(window, k);
        if (*b == 0 && __sync_val_compare_and_swap(b, 0u, entry) == 0)
            break;
    }
    if (k == WINDOW) {
        give_up(id, pending);
        return -EAGAIN;
    }
    for (k = 0; k < WINDOW; ++k) {
        volatile uint32_t *b = bucket_at(window, k);
        for (;;) {
            uint32_t other = *b;
            int32_t rival;
            struct snap s;
            int state;
            if (other == 0 || other == entry) break;
            rival = (int32_t)(other & ENTRY_ID_MASK);
            if (rival < 2) break;
            read_slot(rival, &s);
            if (!entry_current(other, &s)) {
                __sync_val_compare_and_swap(b, other, 0u);
                break;
            }
            if (s.pid != pid || s.tid != tid) break;
            state = ctl_state(s.ctl);
            if (state == ST_LIVE || state == ST_EXEC) {
                if (reclaim(rival, &s, judge_now(&s, now, mark))) break;
                give_up(id, pending);
                return rival;
            }
            /* PENDING rival. */
            if (!alive(s.claimant)) {
                begin_free(rival, &s);
                break;
            }
            if (rival < id) {
                give_up(id, pending);
                return 0;
            }
            if (begin_free(rival, &s) == 0) break;
            /* It moved (committed, perhaps): judge it again. */
        }
    }
    if (__sync_val_compare_and_swap(&table->slots[id].ctl, pending,
            make_ctl(ST_LIVE, inc)) == pending)
        return id;
    give_up(id, pending);                    /* a rival killed us */
    return 0;
}

static int valid_key(pid_t pid, int tid)
{
    return pid > 0 && tid >= 0;
}

/* Get-or-create.  read_identity 0: never call the identity callback
   (IDENTITY_NONE: signal-handler safe); a slot it creates stores start
   time 0.  mark (fork, read_identity 0): judge the key's slots by their
   age (judge_now).  The cursor's sweep judges other keys' slots on ESRCH
   only, whatever read_identity says (claim). */
static int32_t get_or_create(pid_t qnx_pid, int qnx_tid, int read_identity,
    const uint32_t *mark, const uint32_t *cred)
{
    pid_t me;
    uint64_t now;
    int tries, error;

    if (!valid_key(qnx_pid, qnx_tid)) return -EINVAL;
    if (qnx_pid == 1 && qnx_tid == 0) return 1;
    if ((error = guest_pid_open()) != 0) return error;
    me = getpid();
    now = read_identity ? identity_of(qnx_pid) : IDENTITY_NONE;
    for (tries = 0; tries < RETRIES; ++tries) {
        struct slot *slot;
        uint32_t inc;
        uint64_t start = 0;
        int32_t id = find(qnx_pid, qnx_tid, now, 1, mark);
        if (id > 0) return id;
        id = claim(me);
        if (id < 0) return id;
        slot = &table->slots[id];
        inc = new_seq();
        if (read_identity)
            now = start = identity_of(qnx_pid); /* fresh: what it stores */
        slot->pid = qnx_pid;
        slot->tid = qnx_tid;
        slot->claimant = me;
        slot->inc = inc;
        slot->start_lo = (uint32_t)start;
        slot->start_hi = (uint32_t)(start >> 32);
        /* Before PENDING: no stale ids.  A fork's claim (either side)
           writes the parent's ids, the child's own at fork, so no one
           sees the child without ids before it publishes. */
        slot->ruid = CRED_UNSET;
        slot->euid = cred != NULL ? cred[1] : 0;
        slot->rgid = cred != NULL ? cred[2] : 0;
        slot->egid = cred != NULL ? cred[3] : 0;
        if (cred != NULL) {
            __sync_synchronize();
            slot->ruid = cred[0];
        }
        if (__sync_val_compare_and_swap(&slot->ctl, CTL_CLAIMING
                | (uint32_t)me, make_ctl(ST_PENDING, inc))
                != (CTL_CLAIMING | (uint32_t)me))
            continue;                 /* taken from us: cannot happen */
        id = settle(id, inc, qnx_pid, qnx_tid, now, mark);
        if (id != 0) return id;
        sched_yield();
    }
    return -EAGAIN;
}

int32_t guest_pid_id(pid_t qnx_pid, int qnx_tid)
{
    return get_or_create(qnx_pid, qnx_tid, 1, NULL, NULL);
}

int32_t guest_pid_lookup(pid_t qnx_pid, int qnx_tid)
{
    if (!valid_key(qnx_pid, qnx_tid)) return -ESRCH;
    if (qnx_pid == 1 && qnx_tid == 0) return 1;
    if (guest_pid_open() != 0) return -ESRCH;
    return find(qnx_pid, qnx_tid, IDENTITY_UNREAD, 0, NULL);
}

int32_t guest_pid_peek(pid_t qnx_pid, int qnx_tid)
{
    if (!valid_key(qnx_pid, qnx_tid)) return -ESRCH;
    if (qnx_pid == 1 && qnx_tid == 0) return 1;
    if (guest_pid_open() != 0) return -ESRCH;
    return find(qnx_pid, qnx_tid, IDENTITY_UNREAD, FIND_PEEK, NULL);
}

static int valid_id(int32_t id)
{
    return id >= 2 && id < GUEST_PID_MAX;
}

int guest_pid_resolve(int32_t id, pid_t *qnx_pid, int *qnx_tid,
                      enum guest_pid_kind *kind)
{
    struct snap s;
    int state;
    if (id == 1) {
        *qnx_pid = 1;
        *qnx_tid = 0;
        *kind = GUEST_PID_PROCESS;
        return 0;
    }
    if (!valid_id(id) || guest_pid_open() != 0) return -ESRCH;
    read_slot(id, &s);
    state = ctl_state(s.ctl);
    if (state != ST_LIVE && state != ST_EXEC) return -ESRCH;
    if (reclaim(id, &s, IDENTITY_UNREAD)) return -ESRCH;
    *qnx_pid = s.pid;
    *qnx_tid = s.tid;
    *kind = s.tid == 0 ? GUEST_PID_PROCESS : GUEST_PID_THREAD;
    return 0;
}

int guest_pid_inspect(int32_t id, struct guest_pid_slot_view *view)
{
    struct snap s;
    if (!valid_id(id)) return -EINVAL;
    if (guest_pid_open() != 0) return -ESRCH;
    read_slot(id, &s);
    view->state = ctl_state(s.ctl);
    view->pid = s.pid;
    view->tid = s.tid;
    view->claimant = view->state == ST_CLAIMING ?
        (pid_t)(s.ctl & ~CTL_CLAIMING) : s.claimant;
    view->inc = s.inc;
    view->start = s.start;
    return 0;
}

void guest_pid_release(int32_t id)
{
    struct snap s;
    int state;
    if (!valid_id(id) || guest_pid_open() != 0) return;
    do {
        read_slot(id, &s);
        state = ctl_state(s.ctl);
        if (state == ST_RELEASING) {
            finish_free(id, &s);
            return;
        }
        if (state != ST_LIVE && state != ST_EXEC) return;
    } while (begin_free(id, &s) != 0);
}

int guest_pid_exec_begin(int32_t id)
{
    struct snap s;
    if (!valid_id(id)) return -EINVAL;
    if (guest_pid_open() != 0) return -ESRCH;
    for (;;) {
        read_slot(id, &s);
        if (ctl_state(s.ctl) != ST_LIVE && ctl_state(s.ctl) != ST_EXEC)
            return -ESRCH;
        if (s.tid != 0) return -EINVAL;
        if (s.pid != getpid()) return -ESRCH;
        if (ctl_state(s.ctl) == ST_EXEC) return 0;
        if (__sync_val_compare_and_swap(&table->slots[id].ctl, s.ctl,
                make_ctl(ST_EXEC, s.ctl)) == s.ctl)
            return 0;
    }
}

void guest_pid_exec_abort(int32_t id)
{
    struct snap s;
    if (!valid_id(id) || guest_pid_open() != 0) return;
    read_slot(id, &s);
    if (ctl_state(s.ctl) == ST_EXEC && s.tid == 0 && s.pid == getpid())
        __sync_val_compare_and_swap(&table->slots[id].ctl, s.ctl,
            make_ctl(ST_LIVE, s.ctl));
}

/* The new image after execve is single-threaded: claims that the old
   image's other threads left half-done under our pid (CLAIMING(me), or
   PENDING with claimant me) can never finish, and nobody else reclaims
   them while we live.  Free them: one pass over the control words,
   snapshots only for PENDING slots. */
static void sweep_own_claims(pid_t me)
{
    uint32_t claiming = CTL_CLAIMING | (uint32_t)me;
    int32_t id;
    for (id = 2; id < GUEST_PID_MAX; ++id) {
        volatile uint32_t *ctl = &table->slots[id].ctl;
        uint32_t c = *ctl;
        struct snap s;
        if (c == claiming) {
            __sync_val_compare_and_swap(ctl, claiming, 0u);
        } else if (ctl_state(c) == ST_PENDING) {
            read_slot(id, &s);
            if (ctl_state(s.ctl) == ST_PENDING && s.claimant == me)
                begin_free(id, &s);
        }
    }
}

static int32_t exec_adopt(int32_t id, pid_t qnx_pid, int sweep)
{
    struct slot *slot;
    struct snap s;
    uint32_t exec;
    uint64_t now;
    if (!valid_id(id) || guest_pid_open() != 0) return -ESRCH;
    if (qnx_pid != getpid()) return -ESRCH;     /* own slot only */
    if (sweep) sweep_own_claims(qnx_pid);
    slot = &table->slots[id];
    read_slot(id, &s);
    if (ctl_state(s.ctl) != ST_LIVE && ctl_state(s.ctl) != ST_EXEC)
        return -ESRCH;
    if (s.pid != qnx_pid || s.tid != 0) return -ESRCH;
    exec = make_ctl(ST_EXEC, s.ctl);
    if (s.ctl != exec
            && __sync_val_compare_and_swap(&slot->ctl, s.ctl, exec) != s.ctl)
        return -ESRCH;
    /* Marked: nobody reads the start time of an EXEC slot. */
    now = identity_of(qnx_pid);
    slot->start_lo = (uint32_t)now;
    slot->start_hi = (uint32_t)(now >> 32);
    if (__sync_val_compare_and_swap(&slot->ctl, exec,
            make_ctl(ST_LIVE, new_seq())) != exec)
        return -ESRCH;
    return id;
}

int32_t guest_pid_exec_adopt(int32_t id, pid_t qnx_pid)
{
    return exec_adopt(id, qnx_pid, 1);
}

/* ---- the calling process's own ids ----
 *
 * Written only while the process is single-threaded (core start-up, a
 * fork child before it returns to the guest), read freely afterwards. */

static int32_t self_id;
static pid_t parent_qnx;
static int32_t parent_id;

int guest_pid_set_cred(uint32_t ruid, uint32_t euid, uint32_t rgid,
    uint32_t egid)
{
    struct slot *slot;
    if (table == NULL || !valid_id(self_id)) return -ESRCH;
    slot = &table->slots[self_id];
    slot->euid = euid;
    slot->rgid = rgid;
    slot->egid = egid;
    __sync_synchronize();
    slot->ruid = ruid;
    return 0;
}

int guest_pid_cred(int32_t id, uint32_t out[4])
{
    struct slot *slot;
    uint32_t ctl, again, v[4];
    int tid;
    /* A reader never opens (or creates) the table: none mapped, no ids. */
    if (!valid_id(id) || table == NULL) return -ESRCH;
    slot = &table->slots[id];
    do {
        ctl = slot->ctl;
        __sync_synchronize();
        tid = slot->tid;
        v[0] = slot->ruid;
        v[1] = slot->euid;
        v[2] = slot->rgid;
        v[3] = slot->egid;
        __sync_synchronize();
        again = slot->ctl;
    } while (again != ctl);
    if (ctl_state(ctl) != ST_LIVE && ctl_state(ctl) != ST_EXEC)
        return -ESRCH;
    if (tid != 0 || v[0] == CRED_UNSET) return -ESRCH;
    out[0] = v[0]; out[1] = v[1]; out[2] = v[2]; out[3] = v[3];
    return 0;
}

int guest_pid_start(int32_t carried, int threaded)
{
    pid_t me = getpid();
    int32_t id = -ESRCH;
    int error = guest_pid_open();
    if (error != 0) return error;
    /* Adopting also sweeps claims the old image's other threads may have
       left half-done.  Without other threads there are none, and the
       sweep (a pass over every slot, a megabyte of fresh mapping to fault
       in) would be most of an execve's table cost. */
    if (carried > 0) id = exec_adopt(carried, me, threaded);
    if (id < 0) id = guest_pid_id(me, 0);
    if (id < 0) return (int)id;
    self_id = id;
    parent_qnx = 0;
    parent_id = 0;
    return 0;
}

/* The mark of the fork this thread is making: the child (the forking
   thread, copied) finds it here. */
static __thread uint32_t fork_mark;
static __thread int fork_marked;

uint32_t guest_pid_fork_mark(void)
{
    if (guest_pid_open() != 0) return 0;
    __sync_synchronize();
    fork_mark = table->seq & CTL_SEQ_MASK;
    fork_marked = 1;
    return fork_mark;
}

/* The forking process's published ids (self_id is still the parent's
   in a fork child before guest_pid_after_fork): what a fork's claim
   writes into the child's slot.  NULL when it has none (host mode). */
static const uint32_t *fork_cred(uint32_t ids[4])
{
    return guest_pid_cred(self_id, ids) == 0 ? ids : NULL;
}

int32_t guest_pid_forked(pid_t child, uint32_t mark)
{
    uint32_t ids[4];
    fork_marked = 0;
    if (!valid_key(child, 0) || child == 1) return -EINVAL;
    return get_or_create(child, 0, 0, &mark, fork_cred(ids));
}

/* A fork child that found the table full: the parent's guest_pid_forked
   decides.  It either gets an id for us (a slot freed meanwhile), which
   we then find, or fails with -EAGAIN and kills us (linux_fork_process),
   so the guest never sees a fork succeed with a child that then exits.
   Look up only, never create: a slot we made after the parent had failed
   would be one the parent doesn't know of.  Gives up (-EAGAIN) only if
   the parent is gone (we were reparented). */
static int32_t await_parent_verdict(pid_t me, pid_t parent,
    const uint32_t *mark)
{
    struct timespec pause = { 0, 1000000 };          /* 1 ms */
    for (;;) {
        int32_t id = find(me, 0, IDENTITY_NONE, 0, mark);
        if (id > 0) return id;
        if (getppid() != parent) return -EAGAIN;
        nanosleep(&pause, NULL);
    }
}

int guest_pid_after_fork(void)
{
    int32_t parent = self_id;
    pid_t me = getpid(), parent_pid = getppid();
    int32_t id;
    /* Judged like the parent's guest_pid_forked, with the same mark: no
       start-time read here either (a fork child's own read costs about
       as much as the parent's).  The slot keeps start time 0 until an
       exec re-stamps it, so until then it is judged on ESRCH alone, like
       a native sender's (QNX doesn't reuse its pid before the slot's
       generation wraps, and the allocator reclaims a dead slot long
       before that). */
    if (fork_marked) {
        uint32_t ids[4];
        id = get_or_create(me, 0, 0, &fork_mark, fork_cred(ids));
        if (id == -EAGAIN)
            id = await_parent_verdict(me, parent_pid, &fork_mark);
    } else {
        id = guest_pid_id(me, 0);
    }
    fork_marked = 0;
    if (id < 0) return (int)id;
    self_id = id;
    parent_id = parent;
    parent_qnx = getppid();          /* 1 already if the parent has gone */
    return 0;
}

int32_t guest_pid_self(void)
{
    return self_id;
}

int32_t guest_pid_parent(void)
{
    pid_t qnx = getppid();
    int32_t id;
    if (qnx <= 1) return 1;
    /* Still the parent we forked from: a pid isn't reused while its
       child lives (the child is reparented to 1 first). */
    if (qnx == parent_qnx && parent_id > 0) return parent_id;
    id = guest_pid_lookup(qnx, 0);
    if (id < 0) id = guest_pid_id(qnx, 0);
    return id > 0 ? id : 1;
}

/* ---- QNX process, group and session ids (Phase 6 part 1, Task 4) ---- */

pid_t guest_pid_to_qnx(int32_t id)
{
    pid_t qnx;
    int tid;
    enum guest_pid_kind kind;
    if (id > 0 && id == self_id) return getpid();
    if (guest_pid_resolve(id, &qnx, &tid, &kind) != 0 ||
            kind != GUEST_PID_PROCESS) {
        errno = ESRCH;
        return -1;
    }
    return qnx;
}

int32_t guest_pid_from_qnx(pid_t qnx)
{
    int32_t id;
    if (qnx <= 0) return -EINVAL;
    if (qnx == getpid() && self_id > 0) return self_id;
    id = guest_pid_lookup(qnx, 0);
    if (id > 0) return id;
    /* Never mint an id for a pid that is neither a process nor a group. */
    if (!subject_alive(qnx, 0)) return -ESRCH;
    return guest_pid_id(qnx, 0);
}

int32_t guest_pid_from_qnx_started(pid_t qnx, uint64_t start)
{
    int32_t id;
    if (start == 0 || start >= IDENTITY_NONE) return guest_pid_from_qnx(qnx);
    if (qnx <= 0) return -EINVAL;
    if (qnx == getpid() && self_id > 0) return self_id;
    if (qnx == 1) return 1;
    if (guest_pid_open() == 0) {
        /* now = the hint: a matching slot needs no identity read. */
        id = find(qnx, 0, start, 0, NULL);
        if (id > 0) return id;
    }
    if (!subject_alive(qnx, 0)) return -ESRCH;
    return guest_pid_id(qnx, 0);
}

/* ---- children this process reaped (signal senders after the reap) ----
 *
 * On Linux a signal's si_pid stays the sender's pid after the sender is
 * reaped.  wait4 frees a reaped child's id at once, so a signal the child
 * sent (or its SIGCHLD) that is translated later (a signalfd read, a
 * handler run after another thread's wait4) would find no slot.  wait4
 * notes each child it reaps here first; guest_pid_sender looks here when
 * the table no longer knows the pid.  A ring of the last REAPED children,
 * written by guest threads, read in signal handlers: each entry has a
 * sequence word (odd while written), so a reader never takes a torn one.
 * QNX doesn't hand a pid out again soon (19-bit generations), so an entry
 * names that child for far longer than the ring keeps it.
 */
#define REAPED 32
struct reaped {
    volatile uint32_t seq;
    volatile int32_t qnx;
    volatile int32_t id;
};
static struct reaped reaped_ring[REAPED];
static volatile uint32_t reaped_next;

void guest_pid_note_reaped(pid_t qnx, int32_t id)
{
    unsigned n;
    if (qnx <= 0 || !valid_id(id)) return;
    for (n = 0; n < REAPED; ++n) {
        struct reaped *r = &reaped_ring[__sync_fetch_and_add(&reaped_next,
            1u) % REAPED];
        uint32_t seq = r->seq;
        if ((seq & 1u) != 0 ||
                __sync_val_compare_and_swap(&r->seq, seq, seq + 1) != seq)
            continue;                       /* another writer has it */
        r->qnx = qnx;
        r->id = id;
        __sync_synchronize();
        r->seq = seq + 2;
        return;
    }
}

/* The id a reaped child had, or 0.  Async-signal-safe. */
static int32_t reaped_id(pid_t qnx)
{
    unsigned i;
    for (i = 0; i < REAPED; ++i) {
        struct reaped *r = &reaped_ring[i];
        uint32_t seq = r->seq;
        int32_t found_qnx, found_id;
        if ((seq & 1u) != 0 || seq == 0) continue;
        __sync_synchronize();
        found_qnx = r->qnx;
        found_id = r->id;
        __sync_synchronize();
        if (r->seq == seq && found_qnx == qnx) return found_id;
    }
    return 0;
}

int32_t guest_pid_sender(pid_t qnx)
{
    int32_t id;
    int saved_errno = errno;
    if (qnx <= 0) return 0;
    if (qnx == getpid() && self_id > 0) return self_id;
    /* A reaped child's slot may look stale already: peek, no reclaim. */
    id = guest_pid_peek(qnx, 0);
    if (id <= 0) {
        if (!subject_alive(qnx, 0)) id = reaped_id(qnx);    /* gone */
        else id = get_or_create(qnx, 0, 0, NULL, NULL);
    }
    errno = saved_errno;
    return id > 0 ? id : 0;
}

int32_t guest_pid_sender_known(pid_t qnx)
{
    int32_t id;
    int saved_errno = errno;
    if (qnx <= 0) return 0;
    if (qnx == getpid() && self_id > 0) return self_id;
    id = guest_pid_peek(qnx, 0);
    if (id <= 0) id = reaped_id(qnx);
    errno = saved_errno;
    return id > 0 ? id : 0;
}
