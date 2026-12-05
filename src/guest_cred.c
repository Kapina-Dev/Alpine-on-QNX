/*
 * The guest's credentials and Linux's rules for changing them (see
 * guest_cred.h).  Linux 5.15 kernel/sys.c and security/commoncap.c are
 * the reference; the capability side effects of uid changes are
 * cap_emulate_setxuid.  Standalone: no other part of the core is used.
 */
#include "guest_cred.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LINUX_EPERM 1
#define LINUX_EACCES 13
#define LINUX_EINVAL 22

#define CAP_CHOWN 0
#define CAP_DAC_OVERRIDE 1
#define CAP_DAC_READ_SEARCH 2
#define CAP_FOWNER 3
#define CAP_FSETID 4
#define CAP_SETGID 6
#define CAP_SETUID 7
#define CAP_SETPCAP 8
#define CAP_LINUX_IMMUTABLE 9
#define CAP_MAC_OVERRIDE 32
#define CAP_LAST 40

/* Capabilities Linux ties to the filesystem uid (CAP_FS_MASK). */
#define FS_MASK_LO ((1u << CAP_CHOWN) | (1u << CAP_DAC_OVERRIDE) | \
    (1u << CAP_DAC_READ_SEARCH) | (1u << CAP_FOWNER) | (1u << CAP_FSETID) | \
    (1u << CAP_LINUX_IMMUTABLE))
#define FS_MASK_HI (1u << (CAP_MAC_OVERRIDE - 32))
#define ALL_LO 0xffffffffu
#define ALL_HI 0x000001ffu

#define MODE_FMT 0170000u
#define MODE_DIR 0040000u

static struct guest_cred self_cred;
static int host_mode;

/* Plain accessor: guest_cred_initialize() runs before any guest thread. */
struct guest_cred *guest_cred_self(void)
{
    return &self_cred;
}

int guest_cred_host_mode(void)
{
    return host_mode;
}

void guest_cred_initialize(void)
{
    const char *text = getenv("LINUXEMU_GUEST_CRED");

    guest_cred_root(&self_cred);
    if (text != NULL && text[0] != '\0') {
        if (guest_cred_decode(&self_cred, text) != 0)
            guest_cred_root(&self_cred);
        return;
    }
    text = getenv("LINUXEMU_GUEST_UID");
    if (text != NULL && strcmp(text, "host") == 0) {
        host_mode = 1;
        memset(&self_cred, 0, sizeof(self_cred));
        self_cred.uid[0] = self_cred.uid[1] = self_cred.uid[2] =
            self_cred.uid[3] = (uint32_t)getuid();
        self_cred.gid[0] = self_cred.gid[1] = self_cred.gid[2] =
            self_cred.gid[3] = (uint32_t)getgid();
    }
}

void guest_cred_root(struct guest_cred *c)
{
    memset(c, 0, sizeof(*c));
    c->eff[0] = c->prm[0] = c->bnd[0] = ALL_LO;
    c->eff[1] = c->prm[1] = c->bnd[1] = ALL_HI;
}

int guest_cred_capable(const struct guest_cred *c, int cap)
{
    if (cap < 0 || cap > CAP_LAST)
        return 0;
    return (c->eff[cap >> 5] >> (cap & 31)) & 1;
}

/* a is within b, word by word. */
static int subset(const uint32_t a[2], const uint32_t b[2])
{
    return (a[0] & ~b[0]) == 0 && (a[1] & ~b[1]) == 0;
}

static int has_zero(const uint32_t id[3])
{
    return id[0] == 0 || id[1] == 0 || id[2] == 0;
}

/* Capability side effects of the uid change from old[] (r,e,s,fs). */
static void cap_setxuid(struct guest_cred *c, const uint32_t old[4])
{
    const uint32_t *n = c->uid;

    if (has_zero(old) && !has_zero(n) && !c->keepcaps) {
        c->prm[0] = c->prm[1] = 0;
        c->eff[0] = c->eff[1] = 0;
    }
    if (old[1] == 0 && n[1] != 0) {
        c->eff[0] = c->eff[1] = 0;
    } else if (old[1] != 0 && n[1] == 0) {
        c->eff[0] = c->prm[0];
        c->eff[1] = c->prm[1];
    }
}

/* cap_task_fix_setuid LSM_SETID_FS: only setfsuid applies this. */
static void cap_fix_fs(struct guest_cred *c, uint32_t old_fsuid)
{
    uint32_t n = c->uid[3];

    if (old_fsuid == 0 && n != 0) {
        c->eff[0] &= ~FS_MASK_LO;
        c->eff[1] &= ~FS_MASK_HI;
    } else if (old_fsuid != 0 && n == 0) {
        c->eff[0] |= c->prm[0] & FS_MASK_LO;
        c->eff[1] |= c->prm[1] & FS_MASK_HI;
    }
}

static int is_one_of(uint32_t v, uint32_t a, uint32_t b, uint32_t c)
{
    return v == a || v == b || v == c;
}

int32_t guest_cred_setresuid(struct guest_cred *c, uint32_t r, uint32_t e,
    uint32_t s)
{
    uint32_t old[4];

    if (!guest_cred_capable(c, CAP_SETUID)) {
        const uint32_t *u = c->uid;

        if ((r != GUEST_CRED_KEEP && !is_one_of(r, u[0], u[1], u[2])) ||
            (e != GUEST_CRED_KEEP && !is_one_of(e, u[0], u[1], u[2])) ||
            (s != GUEST_CRED_KEEP && !is_one_of(s, u[0], u[1], u[2])))
            return -LINUX_EPERM;
    }
    memcpy(old, c->uid, sizeof(old));
    if (r != GUEST_CRED_KEEP)
        c->uid[0] = r;
    if (e != GUEST_CRED_KEEP)
        c->uid[1] = e;
    if (s != GUEST_CRED_KEEP)
        c->uid[2] = s;
    c->uid[3] = c->uid[1];
    cap_setxuid(c, old);
    return 0;
}

int32_t guest_cred_setresgid(struct guest_cred *c, uint32_t r, uint32_t e,
    uint32_t s)
{
    if (!guest_cred_capable(c, CAP_SETGID)) {
        const uint32_t *g = c->gid;

        if ((r != GUEST_CRED_KEEP && !is_one_of(r, g[0], g[1], g[2])) ||
            (e != GUEST_CRED_KEEP && !is_one_of(e, g[0], g[1], g[2])) ||
            (s != GUEST_CRED_KEEP && !is_one_of(s, g[0], g[1], g[2])))
            return -LINUX_EPERM;
    }
    if (r != GUEST_CRED_KEEP)
        c->gid[0] = r;
    if (e != GUEST_CRED_KEEP)
        c->gid[1] = e;
    if (s != GUEST_CRED_KEEP)
        c->gid[2] = s;
    c->gid[3] = c->gid[1];
    return 0;
}

/* setreuid/setregid on one id array; priv says the caller may do anything. */
static int32_t set_re(uint32_t id[4], int priv, uint32_t r, uint32_t e)
{
    uint32_t nr = id[0], ne = id[1], ns = id[2];

    if (r != GUEST_CRED_KEEP) {
        if (!priv && r != id[0] && r != id[1])
            return -LINUX_EPERM;
        nr = r;
    }
    if (e != GUEST_CRED_KEEP) {
        if (!priv && !is_one_of(e, id[0], id[1], id[2]))
            return -LINUX_EPERM;
        ne = e;
    }
    if (r != GUEST_CRED_KEEP || (e != GUEST_CRED_KEEP && e != id[0]))
        ns = ne;
    id[0] = nr;
    id[1] = ne;
    id[2] = ns;
    id[3] = ne;
    return 0;
}

int32_t guest_cred_setreuid(struct guest_cred *c, uint32_t r, uint32_t e)
{
    uint32_t old[4];
    int32_t rc;

    memcpy(old, c->uid, sizeof(old));
    rc = set_re(c->uid, guest_cred_capable(c, CAP_SETUID), r, e);
    if (rc == 0)
        cap_setxuid(c, old);
    return rc;
}

int32_t guest_cred_setregid(struct guest_cred *c, uint32_t r, uint32_t e)
{
    return set_re(c->gid, guest_cred_capable(c, CAP_SETGID), r, e);
}

int32_t guest_cred_setuid(struct guest_cred *c, uint32_t u)
{
    uint32_t old[4];

    if (u == GUEST_CRED_KEEP)
        return -LINUX_EINVAL;
    memcpy(old, c->uid, sizeof(old));
    if (guest_cred_capable(c, CAP_SETUID)) {
        c->uid[0] = c->uid[2] = u;
    } else if (u != c->uid[0] && u != c->uid[2]) {
        return -LINUX_EPERM;
    }
    c->uid[1] = c->uid[3] = u;
    cap_setxuid(c, old);
    return 0;
}

int32_t guest_cred_setgid(struct guest_cred *c, uint32_t g)
{
    if (g == GUEST_CRED_KEEP)
        return -LINUX_EINVAL;
    if (guest_cred_capable(c, CAP_SETGID)) {
        c->gid[0] = c->gid[2] = g;
    } else if (g != c->gid[0] && g != c->gid[2]) {
        return -LINUX_EPERM;
    }
    c->gid[1] = c->gid[3] = g;
    return 0;
}

uint32_t guest_cred_setfsuid(struct guest_cred *c, uint32_t u)
{
    uint32_t prev = c->uid[3];
    const uint32_t *id = c->uid;

    if (u == GUEST_CRED_KEEP)
        return prev;
    if (guest_cred_capable(c, CAP_SETUID) ||
        is_one_of(u, id[0], id[1], id[2]) || u == id[3]) {
        c->uid[3] = u;
        cap_fix_fs(c, prev);
    }
    return prev;
}

uint32_t guest_cred_setfsgid(struct guest_cred *c, uint32_t g)
{
    uint32_t prev = c->gid[3];
    const uint32_t *id = c->gid;

    if (g == GUEST_CRED_KEEP)
        return prev;
    if (guest_cred_capable(c, CAP_SETGID) ||
        is_one_of(g, id[0], id[1], id[2]) || g == id[3])
        c->gid[3] = g;
    return prev;
}

int32_t guest_cred_setgroups(struct guest_cred *c, int count,
    const uint32_t *groups)
{
    if (!guest_cred_capable(c, CAP_SETGID))
        return -LINUX_EPERM;
    if (count < 0 || count > GUEST_CRED_GROUPS_MAX)
        return -LINUX_EINVAL;
    if (count > 0)
        memcpy(c->groups, groups, (size_t)count * sizeof(uint32_t));
    c->group_count = count;
    return 0;
}

int32_t guest_cred_getgroups(const struct guest_cred *c, int capacity,
    uint32_t *out)
{
    if (capacity < 0)
        return -LINUX_EINVAL;
    if (capacity == 0)
        return c->group_count;
    if (capacity < c->group_count)
        return -LINUX_EINVAL;
    memcpy(out, c->groups, (size_t)c->group_count * sizeof(uint32_t));
    return c->group_count;
}

static int in_supplementary(const struct guest_cred *c, uint32_t gid)
{
    int i;

    for (i = 0; i < c->group_count; i++)
        if (c->groups[i] == gid)
            return 1;
    return 0;
}

int guest_cred_in_group(const struct guest_cred *c, uint32_t gid)
{
    return gid == c->gid[3] || in_supplementary(c, gid);
}

int32_t guest_cred_capset(struct guest_cred *c, const uint32_t eff[2],
    const uint32_t prm[2], const uint32_t inh[2])
{
    uint32_t allowed[2], capped[2], e[2], p[2], h[2];

    /* Bits above CAP_LAST are dropped, as Linux masks the last word
       (CAP_LAST_U32_VALID_MASK) before its checks. */
    e[0] = eff[0]; e[1] = eff[1] & ALL_HI;
    p[0] = prm[0]; p[1] = prm[1] & ALL_HI;
    h[0] = inh[0]; h[1] = inh[1] & ALL_HI;
    eff = e;
    prm = p;
    inh = h;
    allowed[0] = c->inh[0] | c->prm[0];
    allowed[1] = c->inh[1] | c->prm[1];
    capped[0] = c->inh[0] | c->bnd[0];
    capped[1] = c->inh[1] | c->bnd[1];
    if (!subset(prm, c->prm) || !subset(eff, prm) ||
        !subset(inh, allowed) || !subset(inh, capped))
        return -LINUX_EPERM;
    memcpy(c->eff, eff, sizeof(c->eff));
    memcpy(c->prm, prm, sizeof(c->prm));
    memcpy(c->inh, inh, sizeof(c->inh));
    return 0;
}

int32_t guest_cred_capbset_drop(struct guest_cred *c, int cap)
{
    if (cap < 0 || cap > CAP_LAST)
        return -LINUX_EINVAL;
    if (!guest_cred_capable(c, CAP_SETPCAP))
        return -LINUX_EPERM;
    c->bnd[cap >> 5] &= ~(1u << (cap & 31));
    return 0;
}

void guest_cred_exec(struct guest_cred *c, uint32_t file_mode,
    uint32_t file_uid, uint32_t file_gid, int no_new_privs)
{
    if (!no_new_privs) {
        if (file_mode & 04000)
            c->uid[1] = file_uid;
        if ((file_mode & 02000) && (file_mode & 0010))
            c->gid[1] = file_gid;
    }
    c->uid[2] = c->uid[3] = c->uid[1];
    c->gid[2] = c->gid[3] = c->gid[1];
    if (c->uid[0] == 0 || c->uid[1] == 0) {
        c->prm[0] = c->inh[0] | c->bnd[0];
        c->prm[1] = c->inh[1] | c->bnd[1];
        if (c->uid[1] == 0) {
            c->eff[0] = c->prm[0];
            c->eff[1] = c->prm[1];
        } else {
            c->eff[0] = c->eff[1] = 0;
        }
    } else {
        c->prm[0] = c->prm[1] = 0;
        c->eff[0] = c->eff[1] = 0;
    }
    c->keepcaps = 0;
}

/*
 * Encoding: "1" then comma-separated lower-case hex words: uid[4], gid[4],
 * group_count, the groups, eff[2], prm[2], inh[2], bnd[2], keepcaps.
 */
int guest_cred_encode(const struct guest_cred *c, char *out, size_t size)
{
    size_t used = 0;
    int i, n;
    uint32_t w[16];

    if (c->group_count < 0 || c->group_count > GUEST_CRED_GROUPS_MAX)
        return -1;
    n = snprintf(out, size, "1");
    if (n < 0 || (size_t)n >= size)
        return -1;
    used = (size_t)n;
#define PUT(v) \
    do { \
        n = snprintf(out + used, size - used, ",%x", (unsigned)(v)); \
        if (n < 0 || (size_t)n >= size - used) \
            return -1; \
        used += (size_t)n; \
    } while (0)
    for (i = 0; i < 4; i++)
        PUT(c->uid[i]);
    for (i = 0; i < 4; i++)
        PUT(c->gid[i]);
    PUT(c->group_count);
    for (i = 0; i < c->group_count; i++)
        PUT(c->groups[i]);
    memcpy(w, c->eff, 8);
    memcpy(w + 2, c->prm, 8);
    memcpy(w + 4, c->inh, 8);
    memcpy(w + 6, c->bnd, 8);
    for (i = 0; i < 8; i++)
        PUT(w[i]);
    PUT(c->keepcaps ? 1 : 0);
#undef PUT
    return (int)used;
}

/* Parse one hex word (1..8 digits) at *p, then a ',' or the end. */
static int next_word(const char **p, uint32_t *v, int last)
{
    uint32_t x = 0;
    int digits = 0;

    for (;; (*p)++, digits++) {
        char ch = **p;
        int d;

        if (ch >= '0' && ch <= '9')
            d = ch - '0';
        else if (ch >= 'a' && ch <= 'f')
            d = ch - 'a' + 10;
        else
            break;
        if (digits == 8)
            return -1;
        x = (x << 4) | (uint32_t)d;
    }
    if (digits == 0)
        return -1;
    if (last ? **p != '\0' : **p != ',')
        return -1;
    if (!last)
        (*p)++;
    *v = x;
    return 0;
}

int guest_cred_decode(struct guest_cred *c, const char *text)
{
    struct guest_cred t;
    const char *p = text;
    uint32_t v, w[8];
    int i;

    if (p[0] != '1' || p[1] != ',')
        return -1;
    p += 2;
    guest_cred_root(&t);
    for (i = 0; i < 4; i++)
        if (next_word(&p, &t.uid[i], 0) != 0)
            return -1;
    for (i = 0; i < 4; i++)
        if (next_word(&p, &t.gid[i], 0) != 0)
            return -1;
    if (next_word(&p, &v, 0) != 0 || v > GUEST_CRED_GROUPS_MAX)
        return -1;
    t.group_count = (int)v;
    for (i = 0; i < t.group_count; i++)
        if (next_word(&p, &t.groups[i], 0) != 0)
            return -1;
    for (i = 0; i < 8; i++)
        if (next_word(&p, &w[i], 0) != 0)
            return -1;
    if (next_word(&p, &v, 1) != 0 || v > 1)
        return -1;
    memcpy(t.eff, w, 8);
    memcpy(t.prm, w + 2, 8);
    memcpy(t.inh, w + 4, 8);
    memcpy(t.bnd, w + 6, 8);
    t.keepcaps = (int)v;
    *c = t;
    return 0;
}

int32_t guest_cred_access(const struct guest_cred *c, uint32_t st_mode,
    uint32_t st_uid, uint32_t st_gid, int mode, int use_effective)
{
    uint32_t uid = use_effective ? c->uid[3] : c->uid[0];
    uint32_t gid = use_effective ? c->gid[3] : c->gid[0];
    uint32_t bits;

    mode &= 7;
    if (uid == 0) {
        if ((mode & 1) && !(st_mode & 0111) &&
            (st_mode & MODE_FMT) != MODE_DIR)
            return -LINUX_EACCES;
        return 0;
    }
    if (uid == st_uid)
        bits = (st_mode >> 6) & 7;
    else if (gid == st_gid || in_supplementary(c, st_gid))
        bits = (st_mode >> 3) & 7;
    else
        bits = st_mode & 7;
    return ((uint32_t)mode & ~bits) ? -LINUX_EACCES : 0;
}
