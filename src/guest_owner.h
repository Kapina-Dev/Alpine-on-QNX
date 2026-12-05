#ifndef GUEST_OWNER_H
#define GUEST_OWNER_H

/*
 * The owner store (Phase 6 part 3): guest file owners set by chown and
 * file creation, which QNX cannot hold (every real file belongs to the
 * one QNX user).  One file per rootfs, <root>/.linuxemu-owners, keyed by
 * the host (st_dev, st_ino) and mapped MAP_SHARED by every guest process
 * of that rootfs.  The table starts at 4096 entries and grows (x4, to
 * 262144) as it fills.  Writers serialise on one header word; readers
 * take no lock.  The protocol is described at the top of guest_owner.c.
 *
 * A rootfs file with no entry reads 0:0.  When the store can't be used
 * (root not writable, create or map failed) every rootfs file reads 0:0
 * and a set to anything but 0:0 is -EPERM.
 */

#include <stdint.h>
#include <sys/types.h>

struct stat64;

#define GUEST_OWNER_FILE ".linuxemu-owners"

/* Map <host_root>/.linuxemu-owners, creating it; reset on identity
   mismatch.  0, or -errno and the store is off (reads 0:0).  In host
   mode (LINUXEMU_GUEST_UID=host) the store stays off and this returns 0
   having only stat'ed the root (so the store's name stays hidden).  host_root NULL (no rootfs): the store is
   off, -ENOENT. */
int guest_owner_open(const char *host_root);
/* The core's open: the root directory's dev and inode already known (its
   guest_path_initialize stat), and the store itself opened only on first
   use (a lookup of a rootfs file's owner, or a set): most exec'd images
   never open it, which saves about 1 ms per exec (path lookups on QNX).
   owner-store-off or owner-store-reset is said then, once.  0, or -ENOENT
   for no rootfs (the store is off from its first use). */
int guest_owner_open_root(const char *host_root, uint64_t root_dev,
    uint64_t root_ino);
/* The start time of a QNX process, 0 when it can't be read: the core
   passes the same function the pid table uses (guest_pid_set_identity).
   It tells a lock holder that died from a live process that got its pid
   later.  Without one only kill(pid, 0) decides. */
void guest_owner_set_identity(uint64_t (*identity)(pid_t));
/* How the store's file is opened (open(2)'s arguments; mode used with
   O_CREAT): the fd, close-on-exec, or -1 with errno.  The core passes
   guest_fd_open_hidden_mode, so the fd sits above the guest's numbers and
   inside a transient window while it is made (a store opened lazily
   inside an ordinary syscall, other guest threads running: a fork must
   not inherit it, a dup2 must not land on it).  NULL (the default):
   open(path, flags | O_CLOEXEC, mode). */
void guest_owner_set_open(int (*open_fn)(const char *path, int flags,
    mode_t mode));
/* 1 when dev is the rootfs's device (the only one the store keeps owners
   for; guest_owner_apply never reads an entry of another device), and
   when no rootfs is known (the store is off: a set says -EPERM). */
int guest_owner_on_rootfs(uint64_t dev);
int guest_owner_enabled(void);
void guest_owner_get(uint64_t dev, uint64_t ino, uint32_t *uid, uint32_t *gid);
/* 0:0 removes the entry.  0, -ENOSPC when full, -EPERM when off. */
int guest_owner_set(uint64_t dev, uint64_t ino, uint32_t uid, uint32_t gid);
void guest_owner_forget(uint64_t dev, uint64_t ino);
/* Overlay st_uid/st_gid by the owner rules: a file on the rootfs device
   reads its stored pair (0:0 without an entry); a file elsewhere owned by
   the real QNX user reads 0:0; other owners are left alone.  Without a
   known rootfs (none, or its directory could not be stat'ed) every file
   takes the second rule.  Nothing in host mode. */
void guest_owner_apply(struct stat64 *status);
/* 1 for the store's own name, and its creation temp names (the name,
   ".", decimal digits), inside the root directory. */
int guest_owner_hidden(uint64_t dir_dev, uint64_t dir_ino, const char *name);
/* Live entries (0 when off). */
int guest_owner_count(void);

#ifdef GUEST_OWNER_TESTING
/* Replace the key hash (NULL restores the real one). */
void guest_owner_test_hash(uint32_t (*hash)(uint64_t dev, uint64_t ino));
/* _exit(0) inside the next set: 1 = right after taking the writer lock,
   2 = with the entry being written left odd (key half written), 3 = in a
   rebuild or growth, with an entry copied to its new slot and still in
   its old, 4 = in a growth, the file grown and mapped but the table not
   yet, 5 = in a growth, the new capacity stored and nothing moved. */
void guest_owner_test_die_at(int point);
/* The QNX uid guest_owner_apply treats as the real user. */
void guest_owner_test_host_uid(uint32_t uid);
/* Slots that are not empty (live entries plus tombstones). */
int guest_owner_test_used_slots(void);
/* Slots the last walk (a lookup, or a set's probe) touched. */
unsigned guest_owner_test_last_walk(void);
/* Rebuilds of the table this process made. */
unsigned guest_owner_test_rebuilds(void);
/* Write the mapped store's lock word and its holder's start time (pid 0:
   free), as a holder would. */
void guest_owner_test_lock(uint32_t pid, uint64_t start);
/* Faults for guest_owner_open: 1 = the store file reads as missing at the
   first open (as if another process had not created it yet), 2 = link()
   fails with EPERM. */
void guest_owner_test_faults(int faults);
/* The table's capacity (entries) as the header has it; 0 when off. */
unsigned guest_owner_test_capacity(void);
/* Lower the capacity the table may grow to (a power of 4 times 4096). */
void guest_owner_test_max_capacity(unsigned capacity);
/* Hold (1) or free (0) the process-local lock around mapping a new size,
   as a thread inside a remap would. */
void guest_owner_test_map_lock(int hold);
/* Entries left odd (a writer died mid-entry and no repair yet). */
int guest_owner_test_odd_entries(void);
/* At a test_die_at point (once): sleep ms there, then note the lock
   word, read back by guest_owner_test_pause_lock. */
void guest_owner_test_pause(int point, unsigned ms);
uint32_t guest_owner_test_pause_lock(void);
#endif

#endif
