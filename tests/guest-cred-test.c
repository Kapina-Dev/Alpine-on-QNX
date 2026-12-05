/*
 * Native test for src/guest_cred.c (the guest's credential rules).
 *
 *   guest-cred-test [case...]
 *
 * No case names: every case.  A passing case prints <case>=ok; a failing
 * check prints "guest-cred-test: <case>: <check>" on stderr and the test
 * exits 1.  Built with -DGUEST_CRED_TESTING (scripts/build-native-probes.sh)
 * from this file and src/guest_cred.c alone.
 */
#include "guest_cred.h"

#include <stdio.h>
#include <string.h>

#define K GUEST_CRED_KEEP
#define EPERM_ (-1)
#define EINVAL_ (-22)
#define EACCES_ (-13)

static const char *current_case;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "guest-cred-test: %s: %s (line %d)\n", \
                current_case, #cond, __LINE__); \
            return 1; \
        } \
    } while (0)

static void set_ids(struct guest_cred *c, uint32_t r, uint32_t e, uint32_t s)
{
    c->uid[0] = r; c->uid[1] = e; c->uid[2] = s; c->uid[3] = e;
}

static int root_start(void)
{
    struct guest_cred c;
    int i;

    memset(&c, 0x5a, sizeof(c));
    guest_cred_root(&c);
    for (i = 0; i < 4; i++) {
        CHECK(c.uid[i] == 0);
        CHECK(c.gid[i] == 0);
    }
    CHECK(c.group_count == 0);
    CHECK(c.eff[0] == 0xffffffffu && c.eff[1] == 0x1ffu);
    CHECK(c.prm[0] == 0xffffffffu && c.prm[1] == 0x1ffu);
    CHECK(c.bnd[0] == 0xffffffffu && c.bnd[1] == 0x1ffu);
    CHECK(c.inh[0] == 0 && c.inh[1] == 0);
    CHECK(c.keepcaps == 0);
    CHECK(guest_cred_capable(&c, 7) && guest_cred_capable(&c, 40));
    CHECK(!guest_cred_capable(&c, 41));
    guest_cred_initialize();
    CHECK(guest_cred_self() == guest_cred_self());
    return 0;
}

static int drop_all_uid(void)
{
    struct guest_cred c;

    guest_cred_root(&c);
    CHECK(guest_cred_setresuid(&c, 10001, 10001, 10001) == 0);
    CHECK(c.prm[0] == 0 && c.prm[1] == 0 && c.eff[0] == 0 && c.eff[1] == 0);
    CHECK(c.uid[3] == 10001);
    CHECK(guest_cred_setuid(&c, 0) == EPERM_);
    return 0;
}

static int keepcaps_drop(void)
{
    struct guest_cred c;

    guest_cred_root(&c);
    c.keepcaps = 1;
    CHECK(guest_cred_setresuid(&c, 10001, 10001, 10001) == 0);
    CHECK(c.prm[0] == 0xffffffffu && c.prm[1] == 0x1ffu);
    CHECK(c.eff[0] == 0 && c.eff[1] == 0);
    return 0;
}

static int unpriv_swap(void)
{
    struct guest_cred c;

    guest_cred_root(&c);
    set_ids(&c, 1000, 1001, 1002);
    c.eff[0] = c.eff[1] = c.prm[0] = c.prm[1] = 0;
    CHECK(guest_cred_setresuid(&c, 1002, K, K) == 0);
    CHECK(c.uid[0] == 1002 && c.uid[1] == 1001 && c.uid[2] == 1002);
    CHECK(guest_cred_setresuid(&c, 5, K, K) == EPERM_);
    CHECK(guest_cred_setresuid(&c, K, K, 5) == EPERM_);
    CHECK(c.uid[0] == 1002);
    return 0;
}

static int setreuid_saved(void)
{
    struct guest_cred c;

    guest_cred_root(&c);
    set_ids(&c, 1000, 0, 0);
    CHECK(guest_cred_setreuid(&c, K, 1001) == 0);
    CHECK(c.uid[0] == 1000 && c.uid[1] == 1001 && c.uid[2] == 1001);
    CHECK(c.uid[3] == 1001);
    /* gids use the same rule */
    guest_cred_root(&c);
    CHECK(guest_cred_setregid(&c, 7, 8) == 0);
    CHECK(c.gid[0] == 7 && c.gid[1] == 8 && c.gid[2] == 8 && c.gid[3] == 8);
    return 0;
}

static int setuid_unpriv(void)
{
    struct guest_cred c;

    guest_cred_root(&c);
    set_ids(&c, 1000, 1001, 1002);
    c.eff[0] = c.eff[1] = c.prm[0] = c.prm[1] = 0;
    CHECK(guest_cred_setuid(&c, 1002) == 0);
    CHECK(c.uid[0] == 1000 && c.uid[1] == 1002 && c.uid[2] == 1002);
    CHECK(guest_cred_setuid(&c, 1000) == 0);
    CHECK(c.uid[0] == 1000 && c.uid[1] == 1000 && c.uid[2] == 1002);
    CHECK(guest_cred_setuid(&c, 77) == EPERM_);
    /* privileged setgid sets all three */
    guest_cred_root(&c);
    CHECK(guest_cred_setgid(&c, 55) == 0);
    CHECK(c.gid[0] == 55 && c.gid[1] == 55 && c.gid[2] == 55);
    return 0;
}

static int fsuid(void)
{
    struct guest_cred c;

    guest_cred_root(&c);
    CHECK(guest_cred_setfsuid(&c, 10001) == 0);
    CHECK(c.uid[3] == 10001);
    CHECK((c.eff[0] & 0x21fu) == 0 && (c.eff[1] & 1u) == 0);
    CHECK(c.eff[0] & 0x40u);                 /* SETGID untouched */
    CHECK(guest_cred_setfsuid(&c, 0) == 10001);
    CHECK(c.uid[3] == 0 && c.eff[0] == 0xffffffffu && c.eff[1] == 0x1ffu);
    /* setresuid moves fsuid with the effective id */
    CHECK(guest_cred_setresuid(&c, K, 42, K) == 0);
    CHECK(c.uid[3] == 42);
    /* unprivileged, not one of the ids: unchanged, old returned */
    c.eff[0] = c.eff[1] = 0;
    CHECK(guest_cred_setfsuid(&c, 999) == 42);
    CHECK(c.uid[3] == 42);
    CHECK(guest_cred_setfsuid(&c, 0) == 42);  /* real uid is 0 */
    CHECK(c.uid[3] == 0);
    CHECK(guest_cred_setfsgid(&c, 5) == 0 && c.gid[3] == 0); /* denied */
    /* only setfsuid applies the fs mask: setresuid back to 0 keeps it off */
    guest_cred_root(&c);
    CHECK(guest_cred_setfsuid(&c, 1000) == 0);
    CHECK((c.eff[0] & 0x21fu) == 0);
    CHECK(guest_cred_setresuid(&c, 0, 0, 0) == 0);
    CHECK(c.uid[3] == 0 && (c.eff[0] & 0x21fu) == 0);
    return 0;
}

static int invalid_id(void)
{
    struct guest_cred c;

    guest_cred_root(&c);
    CHECK(guest_cred_setuid(&c, K) == EINVAL_);
    CHECK(guest_cred_setgid(&c, K) == EINVAL_);
    CHECK(c.uid[0] == 0 && c.gid[1] == 0);
    return 0;
}

static int groups(void)
{
    struct guest_cred c;
    uint32_t g[GUEST_CRED_GROUPS_MAX + 1], out[4];
    int i;

    for (i = 0; i <= GUEST_CRED_GROUPS_MAX; i++)
        g[i] = 100 + i;
    guest_cred_root(&c);
    CHECK(guest_cred_setgroups(&c, 65, g) == EINVAL_);
    CHECK(guest_cred_setgroups(&c, -1, g) == EINVAL_);
    CHECK(guest_cred_setgroups(&c, 64, g) == 0 && c.group_count == 64);
    CHECK(guest_cred_setgroups(&c, 3, g) == 0);
    CHECK(guest_cred_getgroups(&c, 0, NULL) == 3);
    CHECK(guest_cred_getgroups(&c, 2, out) == EINVAL_);
    CHECK(guest_cred_getgroups(&c, 4, out) == 3);
    CHECK(out[0] == 100 && out[2] == 102);
    CHECK(guest_cred_in_group(&c, 101) && !guest_cred_in_group(&c, 9));
    CHECK(guest_cred_setresuid(&c, 10001, 10001, 10001) == 0);
    CHECK(guest_cred_setgroups(&c, 1, g) == EPERM_);
    return 0;
}

static int capset_subset(void)
{
    struct guest_cred c;
    uint32_t eff[2], prm[2], inh[2];

    guest_cred_root(&c);
    prm[0] = 0x1ff; prm[1] = 0; eff[0] = 0x10f; eff[1] = 0; inh[0] = inh[1] = 0;
    CHECK(guest_cred_capset(&c, eff, prm, inh) == 0);
    CHECK(c.prm[0] == 0x1ff && c.eff[0] == 0x10f);
    prm[0] = 0x3ff;                          /* grow prm */
    CHECK(guest_cred_capset(&c, eff, prm, inh) == EPERM_);
    prm[0] = 0x1ff; eff[0] = 0x200;          /* eff not within prm */
    CHECK(guest_cred_capset(&c, eff, prm, inh) == EPERM_);
    eff[0] = 0x10f; inh[0] = 0x1;              /* inh within old prm: ok */
    CHECK(guest_cred_capset(&c, eff, prm, inh) == 0 && c.inh[0] == 1);
    CHECK(c.prm[0] == 0x1ff);
    CHECK(guest_cred_capbset_drop(&c, 41) == EINVAL_);
    CHECK(guest_cred_capbset_drop(&c, 3) == 0);
    CHECK((c.bnd[0] & 8u) == 0 && (c.bnd[0] & 4u));
    CHECK(guest_cred_capbset_drop(&c, 40) == 0 && (c.bnd[1] & 0x100u) == 0);
    c.eff[0] = 0;
    CHECK(guest_cred_capbset_drop(&c, 4) == EPERM_);
    return 0;
}

static int exec_root(void)
{
    struct guest_cred c;

    guest_cred_root(&c);
    c.bnd[0] = 0x1234; c.bnd[1] = 1; c.inh[0] = 0x4000;
    c.eff[0] = c.prm[0] = 0; c.eff[1] = c.prm[1] = 0;
    c.keepcaps = 1;
    guest_cred_exec(&c, 0100755, 0, 0, 0);
    CHECK(c.prm[0] == (0x1234u | 0x4000u) && c.prm[1] == 1);
    CHECK(c.eff[0] == c.prm[0] && c.eff[1] == c.prm[1]);
    CHECK(c.inh[0] == 0x4000 && c.keepcaps == 0);
    CHECK(c.uid[2] == 0 && c.uid[3] == 0);
    return 0;
}

static int exec_setuid(void)
{
    struct guest_cred c;

    guest_cred_root(&c);
    CHECK(guest_cred_setresuid(&c, 10001, 10001, 10001) == 0);
    guest_cred_exec(&c, 0104755, 0, 0, 0);
    CHECK(c.uid[0] == 10001 && c.uid[1] == 0 && c.uid[2] == 0 && c.uid[3] == 0);
    CHECK(c.eff[0] == 0xffffffffu && c.eff[1] == 0x1ffu);
    CHECK(c.prm[0] == 0xffffffffu && c.prm[1] == 0x1ffu);
    return 0;
}

static int exec_nnp(void)
{
    struct guest_cred c;

    guest_cred_root(&c);
    CHECK(guest_cred_setresuid(&c, 10001, 10001, 10001) == 0);
    guest_cred_exec(&c, 0104755, 0, 0, 1);
    CHECK(c.uid[1] == 10001 && c.uid[2] == 10001);
    CHECK(c.eff[0] == 0 && c.prm[0] == 0);
    return 0;
}

static int exec_plain_drop(void)
{
    struct guest_cred c;

    guest_cred_root(&c);
    CHECK(guest_cred_setresuid(&c, 10001, 10001, 10001) == 0);
    c.eff[0] = c.prm[0] = 0x80;              /* pretend something was left */
    guest_cred_exec(&c, 0100755, 0, 0, 0);
    CHECK(c.eff[0] == 0 && c.eff[1] == 0 && c.prm[0] == 0 && c.prm[1] == 0);
    CHECK(c.uid[1] == 10001);
    /* setgid with group-execute takes the file's group */
    guest_cred_exec(&c, 0102755, 0, 3003, 0);
    CHECK(c.gid[1] == 3003 && c.gid[2] == 3003 && c.gid[3] == 3003);
    CHECK(c.gid[0] == 0);
    return 0;
}

static int encode_round_trip(void)
{
    struct guest_cred c, d;
    char text[1024], small[8];
    int i, n;

    guest_cred_root(&c);
    for (i = 0; i < 64; i++)
        c.groups[i] = 0xdead0000u + (uint32_t)i;
    c.group_count = 64;
    set_ids(&c, 1, 2, 3);
    c.gid[0] = 4; c.gid[1] = 5; c.gid[2] = 6; c.gid[3] = 7;
    c.inh[0] = 0x11; c.inh[1] = 0x1; c.eff[0] = 5; c.prm[1] = 0x100;
    c.keepcaps = 1;
    n = guest_cred_encode(&c, text, sizeof(text));
    CHECK(n > 0 && (size_t)n == strlen(text));
    CHECK((size_t)n + 1 <= GUEST_CRED_ENCODED_MAX);
    CHECK(strpbrk(text, " =\t\n") == NULL);
    memset(&d, 0, sizeof(d));
    CHECK(guest_cred_decode(&d, text) == 0);
    CHECK(memcmp(&c, &d, offsetof(struct guest_cred, group_count)) == 0);
    CHECK(d.group_count == 64 && memcmp(c.groups, d.groups, sizeof(c.groups)) == 0);
    CHECK(memcmp(c.eff, d.eff, sizeof(c.eff)) == 0 && d.keepcaps == 1);
    CHECK(memcmp(c.inh, d.inh, sizeof(c.inh)) == 0);
    CHECK(memcmp(c.bnd, d.bnd, sizeof(c.bnd)) == 0);
    CHECK(memcmp(c.prm, d.prm, sizeof(c.prm)) == 0);
    guest_cred_root(&c);
    n = guest_cred_encode(&c, text, sizeof(text));
    CHECK(n > 0 && guest_cred_decode(&d, text) == 0);
    CHECK(d.group_count == 0 && d.uid[1] == 0);
    CHECK(guest_cred_encode(&c, small, sizeof(small)) == -1);
    CHECK(guest_cred_decode(&d, "") == -1);
    CHECK(guest_cred_decode(&d, "junk") == -1);
    CHECK(guest_cred_decode(&d, "1,zz") == -1);
    CHECK(guest_cred_decode(&d, "1,0,0,0,0,0,0,0,0,41") == -1);
    CHECK(guest_cred_encode(&c, text, sizeof(text)) > 0);
    strcat(text, ",0");                      /* trailing garbage */
    CHECK(guest_cred_decode(&d, text) == -1);
    /* group_count 65: change the count field of a valid token */
    guest_cred_root(&c);
    guest_cred_encode(&c, text, sizeof(text));
    {
        char *p = text;
        int commas = 0;
        char bad[1024];

        while (*p && commas < 9)
            if (*p++ == ',')
                commas++;
        /* p now at the group count field: replace with 41 (65) */
        snprintf(bad, sizeof(bad), "%.*s41%s", (int)(p - text), text,
            strchr(p, ',') ? strchr(p, ',') : "");
        CHECK(guest_cred_decode(&d, bad) == -1);
    }
    return 0;
}

static int access_rules(void)
{
    struct guest_cred c;
    uint32_t g = 3003;

    guest_cred_root(&c);
    CHECK(guest_cred_access(&c, 0100000, 5, 5, 4, 1) == 0);
    CHECK(guest_cred_access(&c, 0100000, 5, 5, 6, 1) == 0);
    CHECK(guest_cred_access(&c, 0100644, 5, 5, 1, 1) == EACCES_);
    CHECK(guest_cred_access(&c, 0100744, 5, 5, 1, 1) == 0);
    CHECK(guest_cred_access(&c, 040644, 5, 5, 1, 1) == 0);
    CHECK(guest_cred_setgroups(&c, 1, &g) == 0);
    CHECK(guest_cred_setresuid(&c, 10001, 10001, 10001) == 0);
    CHECK(guest_cred_access(&c, 0100640, 0, 3003, 4, 1) == 0);
    CHECK(guest_cred_access(&c, 0100640, 0, 3003, 2, 1) == EACCES_);
    CHECK(guest_cred_access(&c, 0100640, 0, 3004, 4, 1) == EACCES_);
    CHECK(guest_cred_access(&c, 0100604, 0, 3004, 4, 1) == 0);
    CHECK(guest_cred_access(&c, 0100600, 10001, 3004, 6, 1) == 0);
    CHECK(guest_cred_access(&c, 0100400, 10001, 3004, 6, 1) == EACCES_);
    /* real ids when !use_effective: real uid 0 */
    guest_cred_root(&c);
    c.uid[3] = 10001;
    CHECK(guest_cred_access(&c, 0100000, 5, 5, 4, 1) == EACCES_);
    CHECK(guest_cred_access(&c, 0100000, 5, 5, 4, 0) == 0);
    return 0;
}

/* Bits above CAP_LAST in the high words are masked, as Linux masks them
   (CAP_LAST_U32_VALID_MASK), not refused. */
static int capset_high_bits(void)
{
    struct guest_cred c;
    uint32_t eff[2], prm[2], inh[2];

    guest_cred_root(&c);
    eff[0] = prm[0] = 0xffffffffu;
    eff[1] = prm[1] = 0xffffffffu;
    inh[0] = 0; inh[1] = 0xfffffe00u;
    CHECK(guest_cred_capset(&c, eff, prm, inh) == 0);
    CHECK(c.eff[1] == 0x1ffu && c.prm[1] == 0x1ffu && c.inh[1] == 0);
    prm[1] = 0xfffffe00u; eff[1] = 0;        /* drops 32..40 */
    CHECK(guest_cred_capset(&c, eff, prm, inh) == 0);
    CHECK(c.prm[1] == 0 && c.eff[1] == 0);
    return 0;
}

struct test_case {
    const char *name;
    int (*fn)(void);
};

static const struct test_case cases[] = {
    {"root_start", root_start}, {"drop_all_uid", drop_all_uid},
    {"keepcaps_drop", keepcaps_drop}, {"unpriv_swap", unpriv_swap},
    {"setreuid_saved", setreuid_saved}, {"setuid_unpriv", setuid_unpriv},
    {"fsuid", fsuid}, {"invalid_id", invalid_id}, {"groups", groups}, {"capset_subset", capset_subset},
    {"capset_high_bits", capset_high_bits},
    {"exec_root", exec_root}, {"exec_setuid", exec_setuid},
    {"exec_nnp", exec_nnp}, {"exec_plain_drop", exec_plain_drop},
    {"encode_round_trip", encode_round_trip},
    {"access_rules", access_rules},
};

int main(int argc, char **argv)
{
    size_t i;
    int a, status = 0;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int wanted = argc < 2;

        for (a = 1; a < argc; a++)
            if (strcmp(argv[a], cases[i].name) == 0)
                wanted = 1;
        if (!wanted)
            continue;
        current_case = cases[i].name;
        if (cases[i].fn() != 0) {
            status = 1;
            continue;
        }
        printf("%s=ok\n", cases[i].name);
    }
    return status;
}
