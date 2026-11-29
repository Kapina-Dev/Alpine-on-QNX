/*
 * Phase 6 part 1 probe: do the building blocks for device-wide guest pids
 * exist on QNX?
 *   phase6-pid-probe --shm [--keep]   lock-free CAS on a named /dev/shmem
 *                                     object shared by 4 pinned processes;
 *                                     --keep leaves the object (prints it)
 *   phase6-pid-probe --shm-peer NAME [IDX]
 *                                     open the object by name; with IDX run
 *                                     the CAS workload as peer IDX, without
 *                                     it just read the counter (the "opens
 *                                     after the creator exited" check)
 *   phase6-pid-probe --liveness       kill(pid,0), DCMD_PROC_INFO start_time,
 *                                     pid reuse, /proc stat tokens, orphans
 *   phase6-pid-probe --exec-identity  pid and start_time across execv
 *   phase6-pid-probe --wake           sem / pshared condvar / pulse wakes
 *   phase6-pid-probe --tids           QNX thread ids of 64 threads
 *   phase6-pid-probe --pid-layout     raw pid sequence over 6000 fork+reaps
 * Every mode prints key=value lines and verdict.<block>=ok|fail lines.
 */
#define _QNX_SOURCE 1
#include <devctl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/syspage.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define NPEERS 4
#define ITERS 1000000u
#define NSLOTS 1000u
#define SHM_SIZE (1u << 20)
#define SHM_MAGIC 0x50494453u

static char self_path[PATH_MAX];

/* CLOCK_MONOTONIC ticks at 1 ms here, so time with the cycle counter. */
static long long now_ns(void)
{
    static double ns_per_cycle;
    if (ns_per_cycle == 0)
        ns_per_cycle = 1e9 / (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    return (long long)((double)ClockCycles() * ns_per_cycle);
}

static void pin(int cpu)
{
    int r = ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << (cpu % 4)));
    if (r == -1) printf("pin_failed cpu=%d errno=%d\n", cpu, errno);
}

static void napms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static int spawn_self(pid_t *pid, char *const argv[])
{
    return posix_spawn(pid, self_path, NULL, NULL, argv, environ);
}

/* ---------------- --shm ---------------- */

struct shm_hdr {
    unsigned magic, go, ready, finished;
    unsigned pad[12];                 /* counter starts on its own line */
    unsigned counter;
    unsigned pad2[15];
    unsigned long long ns[NPEERS];
    unsigned ok[NPEERS];
    unsigned slots[NSLOTS];
};

/* The SDK's gcc (4.6) has the __sync builtins only. */
#define ld(p) (*(volatile unsigned *)(p))
#define store_u(p, v) do { __sync_synchronize(); *(volatile unsigned *)(p) = (v); \
    __sync_synchronize(); } while (0)

static void cas_inc(unsigned *p)
{
    unsigned o = ld(p);
    for (;;) {
        unsigned seen = __sync_val_compare_and_swap(p, o, o + 1);
        if (seen == o) return;
        o = seen;
    }
}

static struct shm_hdr *map_named(const char *name, int create)
{
    int fd = shm_open(name, create ? O_RDWR | O_CREAT | O_EXCL : O_RDWR, 0600);
    struct shm_hdr *h;
    if (fd < 0) {
        printf("shm_open_failed name=%s errno=%d\n", name, errno);
        return NULL;
    }
    if (create && ftruncate(fd, SHM_SIZE) != 0) {
        printf("ftruncate_failed errno=%d\n", errno);
        close(fd);
        return NULL;
    }
    h = mmap(NULL, SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (h == MAP_FAILED) {
        printf("mmap_failed errno=%d\n", errno);
        return NULL;
    }
    return h;
}

/* The contended phase: ITERS increments of the counter and of the slots. */
static long long workload(struct shm_hdr *h)
{
    unsigned i;
    long long t0 = now_ns();
    for (i = 0; i < ITERS; i++) {
        cas_inc(&h->counter);
        cas_inc(&h->slots[i % NSLOTS]);
    }
    return now_ns() - t0;
}

static void uncontended(const char *who)
{
    static unsigned local, localslots[NSLOTS];
    unsigned i;
    long long t0 = now_ns(), dt;
    for (i = 0; i < ITERS; i++) {
        cas_inc(&local);
        cas_inc(&localslots[i % NSLOTS]);
    }
    dt = now_ns() - t0;
    printf("uncontended_ns_per_cas who=%s %.2f\n", who,
        (double)dt / (2.0 * ITERS));
}

static int shm_peer(const char *name, int idx)
{
    struct shm_hdr *h = map_named(name, 0);
    if (!h) return 1;
    if (idx < 0) {
        printf("peer_check name=%s magic=%s counter=%u finished=%u\n", name,
            h->magic == SHM_MAGIC ? "ok" : "BAD", h->counter, h->finished);
        return h->magic == SHM_MAGIC ? 0 : 1;
    }
    pin(idx);
    uncontended("peer");
    __sync_add_and_fetch(&h->ready, 1);
    while (!ld(&h->go)) usleep(100);
    h->ns[idx] = (unsigned long long)workload(h);
    h->ok[idx] = 1;
    __sync_add_and_fetch(&h->finished, 1);
    return 0;
}

static int mode_shm(int keep)
{
    char name[96], idxs[NPEERS][8];
    struct shm_hdr *h;
    pid_t pids[NPEERS];
    unsigned long long total = 0, expect = (unsigned long long)NPEERS * ITERS;
    unsigned bad_slots = 0, i;
    int ok = 1, st;
    long long t0;

    snprintf(name, sizeof(name), "/linuxemu-pids-probe-%d", (int)getpid());
    h = map_named(name, 1);
    if (!h) { printf("verdict.shm=fail\n"); return 1; }
    h->magic = SHM_MAGIC;
    printf("shm_name=%s fd_closed_after_mmap=yes size=%u\n", name, SHM_SIZE);
    for (i = 1; i < NPEERS; i++) {
        char *argv[5];
        snprintf(idxs[i], sizeof(idxs[i]), "%u", i);
        argv[0] = self_path; argv[1] = "--shm-peer"; argv[2] = name;
        argv[3] = idxs[i]; argv[4] = NULL;
        if (spawn_self(&pids[i], argv) != 0) {
            printf("spawn_failed errno=%d\n", errno);
            ok = 0;
            pids[i] = -1;
        }
    }
    pin(0);
    uncontended("creator");
    while (ld(&h->ready) < NPEERS - 1)
        usleep(1000);
    store_u(&h->go, 1);
    t0 = now_ns();
    h->ns[0] = (unsigned long long)workload(h);
    h->ok[0] = 1;
    for (i = 1; i < NPEERS; i++)
        if (pids[i] > 0) waitpid(pids[i], &st, 0);
    printf("wall_ms=%lld\n", (now_ns() - t0) / 1000000);
    for (i = 0; i < NPEERS; i++) {
        printf("contended_ns_per_cas peer=%u %.2f ok=%u\n", i,
            (double)h->ns[i] / (2.0 * ITERS), h->ok[i]);
        if (!h->ok[i]) ok = 0;
    }
    for (i = 0; i < NSLOTS; i++) {
        total += h->slots[i];
        if (h->slots[i] != NPEERS * (ITERS / NSLOTS)) bad_slots++;
    }
    printf("counter_expected=%llu counter_actual=%u\n", expect, h->counter);
    printf("slots_expected=%llu slots_actual=%llu bad_slots=%u\n", expect,
        total, bad_slots);
    if (h->counter != expect || total != expect || bad_slots) ok = 0;
    munmap(h, SHM_SIZE);
    if (keep) {
        printf("kept=%s (rm /dev/shmem%s when done)\n", name, name);
    } else {
        shm_unlink(name);
    }
    printf("verdict.shm=%s\n", ok ? "ok" : "fail");
    return ok ? 0 : 1;
}

/* ---------------- start time ---------------- */

static int start_time_of(pid_t pid, unsigned long long *out)
{
    char path[64];
    debug_process_t info;
    int fd, e;
    snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
    fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    e = devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), 0);
    close(fd);
    if (e != EOK) return -e;
    *out = info.start_time;
    return 0;
}

static int kill0(pid_t pid)
{
    return kill(pid, 0) == 0 ? 0 : errno;
}

struct token { unsigned long long ino, ctime, mtime; int uid, ok; };

static void take_token(pid_t pid, struct token *t)
{
    char path[64];
    struct stat sb;
    snprintf(path, sizeof(path), "/proc/%d", (int)pid);
    memset(t, 0, sizeof(*t));
    if (stat(path, &sb) != 0) return;
    t->ok = 1;
    t->ino = (unsigned long long)sb.st_ino;
    t->ctime = (unsigned long long)sb.st_ctime;
    t->mtime = (unsigned long long)sb.st_mtime;
    t->uid = (int)sb.st_uid;
}

static void print_token(const char *who, pid_t pid, const struct token *t)
{
    if (!t->ok) { printf("token who=%s pid=%d stat=failed\n", who, (int)pid); return; }
    printf("token who=%s pid=%d ino=%llu ctime=%llu mtime=%llu uid=%d\n", who,
        (int)pid, t->ino, t->ctime, t->mtime, t->uid);
}

#define NFORK 2000

static pid_t fork_pids[NFORK];
static struct token fork_tokens[NFORK];

static int mode_liveness(void)
{
    pid_t live, unreaped, reaped, other = -1, gc;
    int st, i, j, e_self, e_live, e_unr, e_reaped, e_one, e_other = -1;
    int ok, reuse_at = -1, reuse_of = -1, pfd[2];
    unsigned long long stt = 0;
    long long t0;
    DIR *d;
    struct dirent *de;
    struct token tk;

    e_self = kill0(getpid());
    live = fork();
    if (live == 0) { alarm(30); pause(); _exit(0); }
    unreaped = fork();
    if (unreaped == 0) _exit(0);
    reaped = fork();
    if (reaped == 0) _exit(0);
    napms(300);
    {
        pid_t w = waitpid(reaped, &st, 0);
        printf("reap.waitpid_returned_reaped_pid=%d errno=%d\n", w == reaped, w < 0 ? errno : 0);
        printf("reap.kill0_right_after=%d\n", kill0(reaped));
        napms(300);
        printf("reap.kill0_300ms_later=%d\n", kill0(reaped));
    }
    e_live = kill0(live);
    e_unr = kill0(unreaped);
    e_reaped = kill0(reaped);
    e_one = kill0(1);
    printf("kill0.self=%d\n", e_self);
    printf("kill0.live_child=%d\n", e_live);
    printf("kill0.exited_unreaped_child=%d (ESRCH=%d)\n", e_unr, ESRCH);
    printf("kill0.reaped_child=%d\n", e_reaped);
    printf("kill0.pid1=%d (EPERM=%d)\n", e_one, EPERM);
    {
        unsigned long long s2;
        int r = start_time_of(unreaped, &s2);
        if (r) printf("start_time.exited_unreaped_child=unreadable errno=%d\n", -r);
        else printf("start_time.exited_unreaped_child=%llu\n", s2);
        r = start_time_of(reaped, &s2);
        if (r) printf("start_time.reaped_child=unreadable errno=%d\n", -r);
        else printf("start_time.reaped_child=%llu\n", s2);
    }
    waitpid(unreaped, &st, 0);
    kill(live, SIGKILL);
    waitpid(live, &st, 0);

    /* a pid of another user: one whose /proc/<pid>/as refuses */
    d = opendir("/proc");
    while (d && (de = readdir(d)) != NULL) {
        char path[64];
        int fd;
        pid_t p = (pid_t)atoi(de->d_name);
        if (p <= 1 || p == getpid()) continue;
        snprintf(path, sizeof(path), "/proc/%d/as", (int)p);
        fd = open(path, O_RDONLY);
        if (fd >= 0) { close(fd); continue; }
        other = p;
        printf("other_user.as_open_errno=%d (EPERM=%d EACCES=%d)\n", errno, EPERM, EACCES);
        break;
    }
    if (d) closedir(d);
    if (other > 0) {
        e_other = kill0(other);
        printf("other_user.pid=%d kill0=%d (EPERM=%d)\n", (int)other, e_other, EPERM);
        take_token(other, &tk);
        print_token("other_user", other, &tk);
    } else {
        printf("other_user.pid=none (every /proc/<pid>/as opened)\n");
    }
    take_token(1, &tk);
    print_token("pid1", 1, &tk);
    take_token(getpid(), &tk);
    print_token("self", getpid(), &tk);
    printf("self.start_time_read_ok=%d\n", start_time_of(getpid(), &stt) == 0);

    /* cost of a start-time read: open+devctl+close, and devctl alone */
    {
        char path[64];
        debug_process_t info;
        int fd, n = 2000;
        memset(&info, 0, sizeof(info));
        snprintf(path, sizeof(path), "/proc/%d/as", (int)getpid());
        t0 = now_ns();
        for (i = 0; i < n; i++) {
            fd = open(path, O_RDONLY);
            devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), 0);
            close(fd);
        }
        printf("start_time_read_us.open_devctl_close=%.2f start_time=%llu\n",
            (double)(now_ns() - t0) / 1000.0 / n,
            (unsigned long long)info.start_time);
        fd = open(path, O_RDONLY);
        t0 = now_ns();
        for (i = 0; i < n; i++)
            devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), 0);
        printf("start_time_read_us.devctl_only=%.2f\n",
            (double)(now_ns() - t0) / 1000.0 / n);
        close(fd);
    }

    /* fork and reap NFORK children; first pid reuse; token on reuse */
    t0 = now_ns();
    for (i = 0; i < NFORK; i++) {
        pid_t p = fork();
        if (p == 0) { alarm(30); pause(); _exit(0); }
        if (p < 0) { printf("fork_failed at=%d errno=%d\n", i, errno); break; }
        fork_pids[i] = p;
        take_token(p, &fork_tokens[i]);
        kill(p, SIGKILL);
        waitpid(p, &st, 0);
        if (reuse_at < 0)
            for (j = 0; j < i; j++)
                if (fork_pids[j] == p) { reuse_at = i; reuse_of = j; break; }
    }
    printf("fork_reap_total=%d ms=%lld\n", i, (now_ns() - t0) / 1000000);
    printf("pids.first=%d pids.second=%d pids.last=%d\n", (int)fork_pids[0],
        (int)fork_pids[1], (int)fork_pids[i > 0 ? i - 1 : 0]);
    if (i >= 2) {
        print_token("fork0", fork_pids[0], &fork_tokens[0]);
        print_token("fork1", fork_pids[1], &fork_tokens[1]);
    }
    if (reuse_at >= 0) {
        printf("pid_reuse.first_after_forks=%d (pid %d first used at fork %d)\n",
            reuse_at, (int)fork_pids[reuse_at], reuse_of);
        print_token("first_use", fork_pids[reuse_of], &fork_tokens[reuse_of]);
        print_token("reuse", fork_pids[reuse_at], &fork_tokens[reuse_at]);
        printf("pid_reuse.token_changed=%d\n",
            memcmp(&fork_tokens[reuse_of], &fork_tokens[reuse_at],
                sizeof(struct token)) != 0);
    } else {
        printf("pid_reuse.first_after_forks=none_in_%d\n", i);
    }

    /* how do dead and made-up pids answer kill(pid, 0)? */
    {
        int alive = 0, esrch = 0, other_err = 0;
        pid_t p = fork_pids[0];
        for (j = 0; j < i; j++) {
            int e = kill0(fork_pids[j]);
            if (e == 0) alive++;
            else if (e == ESRCH) esrch++;
            else other_err++;
        }
        printf("kill0.after_reap_of_%d_children: answer0=%d ESRCH=%d other=%d\n",
            i, alive, esrch, other_err);
        printf("kill0.fork0_pid_plus_4096=%d fork0_pid_xor_1=%d fork0_pid_plus_1=%d\n",
            kill0(p + 4096), kill0(p ^ 1), kill0(p + 1));
        printf("kill0.bogus_999999999=%d bogus_123456=%d bogus_2=%d\n",
            kill0(999999999), kill0(123456), kill0(2));
        printf("proc_stat.reaped_fork0_exists=%d as_open_errno=",
            (take_token(p, &tk), tk.ok));
        {
            char path[64];
            int fd;
            snprintf(path, sizeof(path), "/proc/%d/as", (int)p);
            fd = open(path, O_RDONLY);
            printf("%d\n", fd < 0 ? errno : 0);
            if (fd >= 0) close(fd);
        }
        /* tokens of a few live children, and of the processes /proc lists */
        for (j = 0; j < 4; j++) {
            pid_t c = fork();
            if (c == 0) { alarm(30); pause(); _exit(0); }
            take_token(c, &tk);
            print_token("live_child", c, &tk);
            kill(c, SIGKILL);
            waitpid(c, &st, 0);
            printf("  after_reap kill0=%d stat_ok=%d\n", kill0(c),
                (take_token(c, &tk), tk.ok));
        }
    }

    /* ESRCH lag: how long after waitpid() reaps does kill(pid,0) say ESRCH? */
    {
        int n, late = 0;
        long long worst = 0, sum = 0;
        for (n = 0; n < 300; n++) {
            pid_t c = fork();
            long long a, dt;
            if (c == 0) _exit(0);
            waitpid(c, &st, 0);
            a = now_ns();
            while (kill0(c) == 0 && now_ns() - a < 2000000000LL)
                ;
            dt = now_ns() - a;
            if (dt > 0 && kill0(c) == 0) dt = -1;
            if (dt > 1000) late++;
            if (dt > worst) worst = dt;
            sum += dt;
        }
        printf("esrch_lag_after_reap: samples=300 over_1us=%d mean_us=%.1f worst_us=%.1f\n",
            late, sum / 300.0 / 1000.0, worst / 1000.0);
    }

    /* an orphan: its parent exited and was reaped; what getppid() says */
    if (pipe(pfd) == 0) {
        pid_t mid = fork();
        if (mid == 0) {
            gc = fork();
            if (gc == 0) {
                int pp, k;
                for (k = 0; k < 50; k++) napms(10);
                pp = (int)getppid();
                write(pfd[1], &pp, sizeof(pp));
                _exit(0);
            }
            _exit(0);
        }
        waitpid(mid, &st, 0);
        {
            int pp = -1;
            close(pfd[1]);
            if (read(pfd[0], &pp, sizeof(pp)) == (ssize_t)sizeof(pp))
                printf("orphan.getppid=%d (expected 1 if QNX re-parents to procnto)\n", pp);
            else
                printf("orphan.getppid=unreadable\n");
            close(pfd[0]);
        }
    }

    ok = e_reaped == ESRCH && e_unr != ESRCH && e_live == 0 && e_self == 0;
    printf("verdict.liveness=%s\n", ok ? "ok" : "fail");
    return ok ? 0 : 1;
}

/* ---------------- --exec-identity ---------------- */

static int mode_exec_identity(int after, const char *pid0, const char *st0)
{
    unsigned long long st = 0;
    int r = start_time_of(getpid(), &st);
    if (!after) {
        char pids[32], sts[32];
        char *argv[5];
        printf("before pid=%d start_time=%llu read=%d\n", (int)getpid(), st, r);
        fflush(stdout);
        snprintf(pids, sizeof(pids), "%d", (int)getpid());
        snprintf(sts, sizeof(sts), "%llu", st);
        argv[0] = self_path; argv[1] = "--exec-identity-after";
        argv[2] = pids; argv[3] = sts; argv[4] = NULL;
        execv(self_path, argv);
        printf("execv_failed errno=%d\nverdict.exec_identity=fail\n", errno);
        return 1;
    }
    {
        int same_pid = atoi(pid0) == (int)getpid();
        int same_st = strtoull(st0, NULL, 10) == st && r == 0;
        printf("after pid=%d start_time=%llu read=%d\n", (int)getpid(), st, r);
        printf("pid_unchanged=%d start_time_unchanged=%d\n", same_pid, same_st);
        printf("verdict.exec_identity=%s\n", same_pid && same_st ? "ok" : "fail");
        return same_pid && same_st ? 0 : 1;
    }
}

/* ---------------- --wake ---------------- */

#define NWAKE 1000
enum { K_SEM, K_COND, K_PULSE };
static const char *kind_name[] = { "sem", "cond", "pulse" };

struct wake_shm {
    sem_t sem;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    unsigned waiting, posted, ready;
    int pid, chid;
    long long t0;
    long long lat[NWAKE];
};

static void wake_init(struct wake_shm *w)
{
    pthread_mutexattr_t ma;
    pthread_condattr_t ca;
    int r;
    memset(w, 0, sizeof(*w));
    r = sem_init(&w->sem, 1, 0);
    if (r) printf("  sem_init_failed errno=%d\n", errno);
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(&w->mu, &ma);
    pthread_condattr_init(&ca);
    pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED);
    pthread_cond_init(&w->cv, &ca);
}

static void waiter(struct wake_shm *w, int kind, unsigned n)
{
    unsigned i;
    int chid = -1;
    if (kind == K_PULSE) {
        chid = ChannelCreate(0);
        w->pid = (int)getpid();
        w->chid = chid;
    }
    __sync_add_and_fetch(&w->ready, 1);
    for (i = 0; i < n; i++) {
        long long t;
        if (kind == K_SEM) {
            __sync_add_and_fetch(&w->waiting, 1);
            while (sem_wait(&w->sem) != 0 && errno == EINTR)
                ;
        } else if (kind == K_COND) {
            pthread_mutex_lock(&w->mu);
            __sync_add_and_fetch(&w->waiting, 1);
            while (!w->posted) pthread_cond_wait(&w->cv, &w->mu);
            w->posted = 0;
            pthread_mutex_unlock(&w->mu);
        } else {
            struct _pulse p;
            __sync_add_and_fetch(&w->waiting, 1);
            MsgReceive(chid, &p, sizeof(p), NULL);
        }
        t = now_ns();
        if (i < NWAKE) w->lat[i] = t - w->t0;
    }
}

/* One wake by the waker; returns 0 or an errno. */
static int wake_once(struct wake_shm *w, int kind, int coid)
{
    int r = 0;
    w->t0 = now_ns();
    if (kind == K_SEM) {
        if (sem_post(&w->sem) != 0) r = errno;
    } else if (kind == K_COND) {
        pthread_mutex_lock(&w->mu);
        w->posted = 1;
        w->t0 = now_ns();
        r = pthread_cond_signal(&w->cv);
        pthread_mutex_unlock(&w->mu);
    } else {
        if (MsgSendPulse(coid, -1, _PULSE_CODE_MINAVAIL, 0) != 0) r = errno;
    }
    return r;
}

static int cmp_ll(const void *a, const void *b)
{
    long long x = *(const long long *)a, y = *(const long long *)b;
    return x < y ? -1 : x > y;
}

static int wait_for(unsigned *p, unsigned v)
{
    int spins = 0;
    while (ld(p) < v) {
        usleep(50);
        if (++spins > 200000) return 0;
    }
    return 1;
}

/* Run one candidate: the waiter is `peer` (a pid already running waiter()). */
static void run_wakes(struct wake_shm *w, int kind, pid_t peer, const char *setting)
{
    int coid = -1, fails = 0, r, st;
    unsigned i;
    long long sorted[NWAKE];
    if (!wait_for(&w->ready, 1)) {
        printf("wake.%s.%s=waiter_never_ready\n", kind_name[kind], setting);
        return;
    }
    if (kind == K_PULSE) {
        coid = ConnectAttach(0, w->pid, w->chid, _NTO_SIDE_CHANNEL, 0);
        if (coid == -1) {
            printf("wake.%s.%s=connect_failed errno=%d\n", kind_name[kind], setting, errno);
            kill(peer, SIGKILL);
            waitpid(peer, &st, 0);
            return;
        }
    }
    for (i = 0; i < NWAKE; i++) {
        if (!wait_for(&w->waiting, i + 1)) { fails++; break; }
        usleep(100);
        r = wake_once(w, kind, coid);
        if (r) fails++;
    }
    /* the waiter runs NWAKE+1 rounds: let it finish with one more wake */
    wait_for(&w->waiting, NWAKE + 1);
    usleep(100);
    wake_once(w, kind, coid);
    waitpid(peer, &st, 0);
    for (i = 0; i < NWAKE; i++) sorted[i] = w->lat[i];
    qsort(sorted, NWAKE, sizeof(sorted[0]), cmp_ll);
    printf("wake.%s.%s=%s wake_failures=%d median_us=%.1f p99_us=%.1f worst_us=%.1f\n",
        kind_name[kind], setting, fails ? "FAILED" : "works", fails,
        sorted[NWAKE / 2] / 1000.0, sorted[NWAKE * 99 / 100] / 1000.0,
        sorted[NWAKE - 1] / 1000.0);
}

/* Waiter killed mid-wait: what does the waker see? */
static void run_waiter_death(struct wake_shm *w, int kind, pid_t peer)
{
    int coid = -1, r1, r2, st;
    if (!wait_for(&w->ready, 1)) return;
    if (kind == K_PULSE)
        coid = ConnectAttach(0, w->pid, w->chid, _NTO_SIDE_CHANNEL, 0);
    wait_for(&w->waiting, 1);
    usleep(2000);
    kill(peer, SIGKILL);
    waitpid(peer, &st, 0);
    r1 = wake_once(w, kind, coid);
    r2 = wake_once(w, kind, coid);
    printf("waiter_died.%s wake_after_death_errno=%d second=%d (0 = no error seen)\n",
        kind_name[kind], r1, r2);
    if (kind == K_PULSE) {
        int c;
        errno = 0;
        c = ConnectAttach(0, w->pid, w->chid, _NTO_SIDE_CHANNEL, 0);
        printf("waiter_died.pulse connect_again=%d errno=%d\n", c, errno);
    }
}

static int wake_peer(const char *name, int kind, unsigned n)
{
    struct wake_shm *w;
    int fd = shm_open(name, O_RDWR, 0600);
    if (fd < 0) return 1;
    w = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (w == MAP_FAILED) return 1;
    waiter(w, kind, n);
    return 0;
}

/* The SDK headers have no robust-mutex API (no PTHREAD_MUTEX_ROBUST, no
   prototypes), so look for the functions in libc itself: a weak reference
   is non-NULL only if the symbol links. */
extern int pthread_mutexattr_setrobust(pthread_mutexattr_t *, int)
    __attribute__((weak));
extern int pthread_mutexattr_setrobust_np(pthread_mutexattr_t *, int)
    __attribute__((weak));
extern int pthread_mutex_consistent(pthread_mutex_t *) __attribute__((weak));
extern int pthread_mutex_consistent_np(pthread_mutex_t *) __attribute__((weak));

static void mutex_death(int robust)
{
    struct wake_shm *w;
    pthread_mutexattr_t ma;
    pid_t c;
    int st, r, ir = 0;
    struct timespec ts;
    int have_setr = pthread_mutexattr_setrobust != NULL ||
        pthread_mutexattr_setrobust_np != NULL;
    int have_cons = pthread_mutex_consistent != NULL ||
        pthread_mutex_consistent_np != NULL;
    if (robust)
        printf("robust_symbols: setrobust=%d setrobust_np=%d consistent=%d consistent_np=%d\n",
            pthread_mutexattr_setrobust != NULL,
            pthread_mutexattr_setrobust_np != NULL,
            pthread_mutex_consistent != NULL,
            pthread_mutex_consistent_np != NULL);
    if (robust && !have_setr) {
        printf("waker_died_holding_mutex.robust=not_tested (no robust API links)\n");
        return;
    }
    w = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
    if (robust) {
        /* 1 is PTHREAD_MUTEX_ROBUST in POSIX */
        ir = pthread_mutexattr_setrobust != NULL
            ? pthread_mutexattr_setrobust(&ma, 1)
            : pthread_mutexattr_setrobust_np(&ma, 1);
    }
    pthread_mutex_init(&w->mu, &ma);
    c = fork();
    if (c == 0) {
        pthread_mutex_lock(&w->mu);
        _exit(0);
    }
    waitpid(c, &st, 0);
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 2;
    r = pthread_mutex_timedlock(&w->mu, &ts);
    printf("waker_died_holding_mutex.%s setrobust=%d timedlock_rc=%d (EOWNERDEAD=%d ETIMEDOUT=%d)\n",
        robust ? "robust" : "plain", ir, r, EOWNERDEAD, ETIMEDOUT);
    if (r == EOWNERDEAD && have_cons) {
        printf("  consistent_rc=%d\n", pthread_mutex_consistent != NULL
            ? pthread_mutex_consistent(&w->mu)
            : pthread_mutex_consistent_np(&w->mu));
        pthread_mutex_unlock(&w->mu);
    }
    munmap(w, 65536);
}

static int mode_wake(void)
{
    int kind;
    struct wake_shm *w;
    char name[96];
    printf("wake: median/worst over %d wakes\n", NWAKE);
    for (kind = K_SEM; kind <= K_PULSE; kind++) {
        pid_t c;
        char kinds[8], ns[16], *argv[7];
        int fd;

        /* fork on MAP_SHARED anonymous memory */
        w = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
        if (w == MAP_FAILED) { printf("anon_mmap_failed errno=%d\n", errno); return 1; }
        wake_init(w);
        c = fork();
        if (c == 0) { waiter(w, kind, NWAKE + 1); _exit(0); }
        run_wakes(w, kind, c, "fork_anon");
        munmap(w, 65536);

        w = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
        wake_init(w);
        c = fork();
        if (c == 0) { waiter(w, kind, 1000000); _exit(0); }
        run_waiter_death(w, kind, c);
        munmap(w, 65536);

        /* processes that opened one shm object by name */
        snprintf(name, sizeof(name), "/linuxemu-pids-probe-wake-%d-%d", (int)getpid(), kind);
        fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0) { printf("shm_open_failed errno=%d\n", errno); continue; }
        ftruncate(fd, 65536);
        w = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        wake_init(w);
        snprintf(kinds, sizeof(kinds), "%d", kind);
        snprintf(ns, sizeof(ns), "%d", NWAKE + 1);
        argv[0] = self_path; argv[1] = "--wake-peer"; argv[2] = name;
        argv[3] = kinds; argv[4] = ns; argv[5] = NULL;
        if (spawn_self(&c, argv) == 0)
            run_wakes(w, kind, c, "shm_named");
        else
            printf("wake.%s.shm_named=spawn_failed\n", kind_name[kind]);
        munmap(w, 65536);
        shm_unlink(name);
    }
    mutex_death(0);
    mutex_death(1);
    return 0;
}

/* ---------------- --tids ---------------- */

#define NTHR 64
static unsigned long tids[NTHR];

static void *thr(void *arg)
{
    tids[(long)arg] = (unsigned long)pthread_self();
    usleep(20000);
    return NULL;
}

static int cmp_ul(const void *a, const void *b)
{
    unsigned long x = *(const unsigned long *)a, y = *(const unsigned long *)b;
    return x < y ? -1 : x > y;
}

static void print_tids(const char *who)
{
    pthread_t t[NTHR];
    long i;
    int made = 0;
    memset(tids, 0, sizeof(tids));
    for (i = 0; i < NTHR; i++)
        if (pthread_create(&t[i], NULL, thr, (void *)i) == 0) made++;
    for (i = 0; i < made; i++) pthread_join(t[i], NULL);
    qsort(tids, NTHR, sizeof(tids[0]), cmp_ul);
    printf("tids who=%s pid=%d main_pthread_self=%lu threads=%d\n  ", who,
        (int)getpid(), (unsigned long)pthread_self(), made);
    for (i = 0; i < NTHR; i++) printf("%lu ", tids[i]);
    printf("\n");
}

static int mode_tids(int child)
{
    if (child) { print_tids("spawned_child"); return 0; }
    print_tids("parent");
    {
        pid_t c = fork();
        int st;
        if (c == 0) { print_tids("fork_child"); fflush(stdout); _exit(0); }
        waitpid(c, &st, 0);
    }
    {
        char *argv[3];
        pid_t c;
        int st;
        argv[0] = self_path; argv[1] = "--tids-child"; argv[2] = NULL;
        if (spawn_self(&c, argv) == 0) waitpid(c, &st, 0);
    }
    return 0;
}

/* ---------------- --pid-layout ---------------- */

#define NLAYOUT 6000
static unsigned layout_pids[NLAYOUT];

/* Raw pid sequence over NLAYOUT fork+reap cycles, to see how QNX builds
   a pid (slot index in the low bits, a generation above?). */
static int mode_pid_layout(void)
{
    int i, n = 0, monotonic = 1, reuse = 0, j, st;
    long long delta_hist[8] = { 0 };    /* 1, 2..15, 16..255, 256..4095, 4096, 4097..65535, 65536.., other */
    unsigned low_min = ~0u, low_max = 0, hi_first, hi_last;
    DIR *d;
    struct dirent *de;
    unsigned pmin = ~0u, pmax = 0;
    int nproc = 0;
    for (i = 0; i < NLAYOUT; i++) {
        pid_t c = fork();
        if (c == 0) _exit(0);
        if (c < 0) break;
        layout_pids[n++] = (unsigned)c;
        waitpid(c, &st, 0);
    }
    printf("layout.forks=%d\n", n);
    printf("layout.first32_hex:");
    for (i = 0; i < 32 && i < n; i++) printf(" %x", layout_pids[i]);
    printf("\nlayout.last8_hex:");
    for (i = n > 8 ? n - 8 : 0; i < n; i++) printf(" %x", layout_pids[i]);
    printf("\n");
    for (i = 0; i < n; i++) {
        unsigned low = layout_pids[i] & 0xfffu;
        if (low < low_min) low_min = low;
        if (low > low_max) low_max = low;
        for (j = 0; j < i && !reuse; j++)
            if (layout_pids[j] == layout_pids[i]) reuse = 1;
        if (i) {
            long long dl = (long long)layout_pids[i] - (long long)layout_pids[i - 1];
            if (dl < 0) monotonic = 0;
            if (dl == 1) delta_hist[0]++;
            else if (dl >= 2 && dl <= 15) delta_hist[1]++;
            else if (dl >= 16 && dl <= 255) delta_hist[2]++;
            else if (dl >= 256 && dl <= 4095) delta_hist[3]++;
            else if (dl == 4096) delta_hist[4]++;
            else if (dl >= 4097 && dl <= 65535) delta_hist[5]++;
            else if (dl >= 65536) delta_hist[6]++;
            else delta_hist[7]++;
        }
    }
    hi_first = n ? layout_pids[0] >> 12 : 0;
    hi_last = n ? layout_pids[n - 1] >> 12 : 0;
    printf("layout.monotonic_increasing=%d reuse_seen=%d\n", monotonic, reuse);
    printf("layout.delta_hist: =1:%lld 2..15:%lld 16..255:%lld 256..4095:%lld =4096:%lld 4097..65535:%lld >=65536:%lld other:%lld\n",
        delta_hist[0], delta_hist[1], delta_hist[2], delta_hist[3],
        delta_hist[4], delta_hist[5], delta_hist[6], delta_hist[7]);
    printf("layout.low12_min=%u low12_max=%u pid_shr12_first=%u pid_shr12_last=%u total_advance=%u\n",
        low_min, low_max, hi_first, hi_last,
        n ? layout_pids[n - 1] - layout_pids[0] : 0);
    d = opendir("/proc");
    while (d && (de = readdir(d)) != NULL) {
        unsigned p = (unsigned)atoi(de->d_name);
        if (!p) continue;
        nproc++;
        if (p < pmin) pmin = p;
        if (p > pmax) pmax = p;
    }
    if (d) closedir(d);
    printf("layout.live_pids_in_proc=%d min_hex=%x max_hex=%x\n", nproc, pmin, pmax);
    return 0;
}

int main(int argc, char **argv)
{
    const char *m = argc > 1 ? argv[1] : "";
    alarm(240);
    if (!realpath(argv[0], self_path)) snprintf(self_path, sizeof(self_path), "%s", argv[0]);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!strcmp(m, "--shm")) return mode_shm(argc > 2 && !strcmp(argv[2], "--keep"));
    if (!strcmp(m, "--shm-peer") && argc > 2)
        return shm_peer(argv[2], argc > 3 ? atoi(argv[3]) : -1);
    if (!strcmp(m, "--liveness")) return mode_liveness();
    if (!strcmp(m, "--exec-identity")) return mode_exec_identity(0, NULL, NULL);
    if (!strcmp(m, "--exec-identity-after") && argc > 3)
        return mode_exec_identity(1, argv[2], argv[3]);
    if (!strcmp(m, "--wake")) return mode_wake();
    if (!strcmp(m, "--wake-peer") && argc > 4)
        return wake_peer(argv[2], atoi(argv[3]), (unsigned)atoi(argv[4]));
    if (!strcmp(m, "--pid-layout")) return mode_pid_layout();
    if (!strcmp(m, "--tids")) return mode_tids(0);
    if (!strcmp(m, "--tids-child")) return mode_tids(1);
    fprintf(stderr, "usage: %s --shm [--keep] | --shm-peer NAME [IDX] | --liveness | --exec-identity | --wake | --tids | --pid-layout\n", argv[0]);
    return 2;
}
