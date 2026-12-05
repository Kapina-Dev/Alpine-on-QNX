/*
 * The guest's credentials and Linux's rules for changing and using them.
 *
 * Pure functions over struct guest_cred: ids (real, effective, saved, fs),
 * supplementary groups, capability sets, keep-caps.  No syscalls and no
 * dependency on the rest of the core, so tests/guest-cred-test.c can
 * exercise every rule natively.  Linux 5.15 kernel/sys.c and
 * security/commoncap.c are the reference.
 *
 * Calls return 0 or a negative Linux errno.
 */
#ifndef LINUXEMU_GUEST_CRED_H
#define LINUXEMU_GUEST_CRED_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define GUEST_CRED_GROUPS_MAX 64
#define GUEST_CRED_KEEP 0xffffffffu        /* "-1": leave unchanged */
/* Worst-case guest_cred_encode output incl. NUL: "1", then 4+4+1+64+8+1
   words of up to ",ffffffff" (9 chars). */
#define GUEST_CRED_ENCODED_MAX (2 + 82 * 9 + 8)

struct guest_cred {
    uint32_t uid[4], gid[4];               /* real, effective, saved, fs */
    uint32_t groups[GUEST_CRED_GROUPS_MAX];
    int group_count;
    uint32_t eff[2], prm[2], inh[2], bnd[2]; /* capability words lo, hi */
    int keepcaps;
};

void guest_cred_initialize(void);          /* once, before any guest thread */
int guest_cred_host_mode(void);            /* 1: ids are the real QNX ids */
struct guest_cred *guest_cred_self(void);  /* this process's copy */
/* Core only (guest_process.c; the pure rules above do not need it). */
void guest_cred_publish(void);             /* own ids -> the pid slot */
uint32_t guest_cred_sender_uid(pid_t qnx_pid);
void guest_cred_root(struct guest_cred *c);         /* the start state */
int32_t guest_cred_setresuid(struct guest_cred *c, uint32_t r, uint32_t e,
    uint32_t s);
int32_t guest_cred_setresgid(struct guest_cred *c, uint32_t r, uint32_t e,
    uint32_t s);
int32_t guest_cred_setreuid(struct guest_cred *c, uint32_t r, uint32_t e);
int32_t guest_cred_setregid(struct guest_cred *c, uint32_t r, uint32_t e);
int32_t guest_cred_setuid(struct guest_cred *c, uint32_t u);
int32_t guest_cred_setgid(struct guest_cred *c, uint32_t g);
uint32_t guest_cred_setfsuid(struct guest_cred *c, uint32_t u); /* old fsuid */
uint32_t guest_cred_setfsgid(struct guest_cred *c, uint32_t g);
int32_t guest_cred_setgroups(struct guest_cred *c, int count,
    const uint32_t *groups);
int32_t guest_cred_getgroups(const struct guest_cred *c, int capacity,
    uint32_t *out);
int guest_cred_capable(const struct guest_cred *c, int cap);
int guest_cred_in_group(const struct guest_cred *c, uint32_t gid);
int32_t guest_cred_capset(struct guest_cred *c, const uint32_t eff[2],
    const uint32_t prm[2], const uint32_t inh[2]);
int32_t guest_cred_capbset_drop(struct guest_cred *c, int cap);
/* Linux's exec transform; mode/uid/gid are the executable's (stored owner). */
void guest_cred_exec(struct guest_cred *c, uint32_t file_mode,
    uint32_t file_uid, uint32_t file_gid, int no_new_privs);
/* One printable token without spaces (the LINUXEMU_GUEST_CRED value). */
int guest_cred_encode(const struct guest_cred *c, char *out, size_t size);
int guest_cred_decode(struct guest_cred *c, const char *text); /* 0/-1 */
/* Linux's permission decision (report only: used for access()). mode is
   R_OK|W_OK|X_OK bits; use_effective picks fsuid/fsgid over real ids. */
int32_t guest_cred_access(const struct guest_cred *c, uint32_t st_mode,
    uint32_t st_uid, uint32_t st_gid, int mode, int use_effective);

#endif
