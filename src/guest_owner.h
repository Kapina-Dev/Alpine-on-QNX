#ifndef GUEST_OWNER_H
#define GUEST_OWNER_H

/*
 * The owner store (Phase 6 part 3): guest file owners set by chown and
 * file creation, which QNX cannot hold (every real file belongs to the
 * one QNX user).  One file per rootfs, <root>/.linuxemu-owners, keyed by
 * the host (st_dev, st_ino) and mapped MAP_SHARED by every guest process
 * of that rootfs.  Writers serialise on one header word; readers take no
 * lock.  The protocol is described at the top of guest_owner.c.
 *
 * A rootfs file with no entry reads 0:0.  When the store can't be used
 * (root not writable, create or map failed) every rootfs file reads 0:0
 * and a set to anything but 0:0 is -EPERM.
 */

#include <stdint.h>

struct stat64;

#define GUEST_OWNER_FILE ".linuxemu-owners"

/* Map <host_root>/.linuxemu-owners, creating it; reset on identity
   mismatch.  0, or -errno and the store is off (reads 0:0).  In host
   mode (LINUXEMU_GUEST_UID=host) the store stays off and this returns 0
   without touching the rootfs. */
int guest_owner_open(const char *host_root);
int guest_owner_enabled(void);
void guest_owner_get(uint64_t dev, uint64_t ino, uint32_t *uid, uint32_t *gid);
/* 0:0 removes the entry.  0, -ENOSPC when full, -EPERM when off. */
int guest_owner_set(uint64_t dev, uint64_t ino, uint32_t uid, uint32_t gid);
void guest_owner_forget(uint64_t dev, uint64_t ino);
/* Overlay st_uid/st_gid by the owner rules: a file on the rootfs device
   reads its stored pair (0:0 without an entry); a file elsewhere owned by
   the real QNX user reads 0:0; other owners are left alone.  Nothing in
   host mode. */
void guest_owner_apply(struct stat64 *status);
/* 1 for the store's own name (and its creation temp names) inside the
   root directory. */
int guest_owner_hidden(uint64_t dir_dev, uint64_t dir_ino, const char *name);
/* Live entries (0 when off). */
int guest_owner_count(void);

#ifdef GUEST_OWNER_TESTING
/* Replace the key hash (NULL restores the real one). */
void guest_owner_test_hash(uint32_t (*hash)(uint64_t dev, uint64_t ino));
/* _exit(0) inside the next set: 1 = right after taking the writer lock,
   2 = with the entry being written left odd (key half written). */
void guest_owner_test_die_at(int point);
/* The QNX uid guest_owner_apply treats as the real user. */
void guest_owner_test_host_uid(uint32_t uid);
/* Slots that are not empty (live entries plus tombstones). */
int guest_owner_test_used_slots(void);
#endif

#endif
