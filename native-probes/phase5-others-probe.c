/*
 * Phase 5 part 3 recon: other processes' thread names, QNX /proc/<pid>/cmdline
 * and exefile, the cost of scanning /proc, and pidin's fds.
 *
 * usage: phase5-others-probe                 run every check, name own threads,
 *                                            then hold for a while (default 20 s)
 *        phase5-others-probe --hold SEC      same with another hold time
 *        phase5-others-probe --threads PID   one "tid=N name=<name>" line per
 *                                            QNX thread of PID
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include <devctl.h>
#include <sys/wait.h>
#include <sys/procfs.h>
#include <sys/neutrino.h>

#define NAME15 "abcdefghijklmno"
#define NAME26 "linuxemu-internal-signalfd"
#define BIGLEN 4096

static unsigned long long now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static volatile int quit;
static void *named(void *arg)
{
    pthread_setname_np(pthread_self(), (const char *)arg);
    while (!quit) usleep(100000);
    return 0;
}
static void *plain(void *arg) { (void)arg; while (!quit) usleep(100000); return 0; }

/* Read thread TID's name in process FD (an open /proc/<pid>/as) into buf. */
static int get_name(int fd, unsigned tid, char *buf, size_t cap)
{
    procfs_threadctl tc;
    struct _thread_name *tn = (struct _thread_name *)tc.data;
    int r;
    memset(&tc, 0, sizeof tc);
    tc.tid = tid;
    tc.cmd = _NTO_TCTL_NAME;
    tn->new_name_len = -1;
    tn->name_buf_len = _NTO_THREAD_NAME_MAX + 1;
    r = devctl(fd, DCMD_PROC_THREADCTL, &tc, sizeof tc, 0);
    if (r != EOK) return r;
    snprintf(buf, cap, "%s", tn->name_buf);
    return 0;
}

static int set_name(int fd, unsigned tid, const char *name)
{
    procfs_threadctl tc;
    struct _thread_name *tn = (struct _thread_name *)tc.data;
    memset(&tc, 0, sizeof tc);
    tc.tid = tid;
    tc.cmd = _NTO_TCTL_NAME;
    tn->new_name_len = (int)strlen(name);
    tn->name_buf_len = (int)strlen(name) + 1;
    strcpy(tn->name_buf, name);
    return devctl(fd, DCMD_PROC_THREADCTL, &tc, sizeof tc, 0);
}

static int list_tids(int fd, unsigned *tids, int cap)
{
    procfs_status st;
    int n = 0;
    for (unsigned t = 1; t < 65536 && n < cap; ++t) {
        memset(&st, 0, sizeof st);
        st.tid = t;
        if (devctl(fd, DCMD_PROC_TIDSTATUS, &st, sizeof st, 0) != EOK) break;
        t = st.tid;
        tids[n++] = st.tid;
    }
    return n;
}

static int threads_mode(pid_t pid)
{
    char path[64], name[256];
    unsigned tids[256];
    int fd, n, r;
    snprintf(path, sizeof path, "/proc/%d/as", (int)pid);
    fd = open(path, O_RDONLY);
    if (fd < 0) { printf("open_as=%s\n", strerror(errno)); return 1; }
    n = list_tids(fd, tids, 256);
    for (int i = 0; i < n; ++i) {
        name[0] = 0;
        r = get_name(fd, tids[i], name, sizeof name);
        if (r) printf("tid=%u name_error=%s\n", tids[i], strerror(r));
        else printf("tid=%u name=%s\n", tids[i], name);
    }
    close(fd);
    return 0;
}

static void hex(const unsigned char *p, size_t n)
{
    for (size_t i = 0; i < n; ++i) printf("%02x", p[i]);
}

static int slurp_fd(const char *path, unsigned char *buf, size_t cap, size_t *len)
{
    int fd = open(path, O_RDONLY);
    size_t n = 0;
    ssize_t r;
    if (fd < 0) return errno;
    while (n < cap && (r = read(fd, buf + n, cap - n)) > 0) n += (size_t)r;
    close(fd);
    *len = n;
    return 0;
}

static void cmdline_check(const char *self)
{
    static unsigned char buf[16384];
    static char big[BIGLEN + 1];
    char path[64];
    size_t len = 0;
    int r;
    pid_t child;
    memset(big, 'B', BIGLEN);
    big[BIGLEN] = 0;
    child = fork();
    if (child == 0) {
        char *av[] = { (char *)self, "x", "a b", "", "tab\there", big, 0 };
        execv(self, av);
        _exit(127);
    }
    usleep(500000);
    snprintf(path, sizeof path, "/proc/%d/cmdline", (int)child);
    r = slurp_fd(path, buf, sizeof buf, &len);
    if (r) printf("cmdline.read=%s\n", strerror(r));
    else {
        size_t i, start = 0;
        int args = 0;
        printf("cmdline.length=%zu expected_untruncated=%zu\n", len,
            strlen(self) + 1 + 2 + 4 + 1 + 9 + (size_t)BIGLEN + 1);
        printf("cmdline.head_hex=");
        hex(buf, len < 48 ? len : 48);
        printf("\ncmdline.tail_hex=");
        hex(buf + (len > 24 ? len - 24 : 0), len > 24 ? 24 : len);
        printf("\n");
        for (i = 0; i < len; ++i) {
            if (buf[i] == 0) {
                printf("cmdline.arg%d.len=%zu", args, i - start);
                if (i - start <= 16) { printf(" hex="); hex(buf + start, i - start); }
                printf("\n");
                ++args;
                start = i + 1;
            }
        }
        if (start < len) printf("cmdline.unterminated_tail.len=%zu\n", len - start);
        printf("cmdline.last_byte_is_nul=%d\n", len && buf[len - 1] == 0);
    }
    snprintf(path, sizeof path, "/proc/%d/exefile", (int)child);
    r = slurp_fd(path, buf, sizeof buf, &len);
    if (r) printf("exefile.read=%s\n", strerror(r));
    else {
        printf("exefile.length=%zu tail_hex=", len);
        hex(buf + (len > 8 ? len - 8 : 0), len > 8 ? 8 : len);
        printf(" text=%.*s\n", (int)len, (char *)buf);
        printf("exefile.trailing=%s\n", len == 0 ? "empty" :
            buf[len - 1] == 0 ? "NUL" : buf[len - 1] == '\n' ? "newline" : "none");
    }
    kill(child, SIGKILL);
    waitpid(child, 0, 0);
}

static void scan_check(void)
{
    DIR *d;
    struct dirent *e;
    unsigned total = 0, numeric = 0, readable = 0;
    unsigned long long t0 = now_ns(), t1;
    d = opendir("/proc");
    if (!d) { printf("scan.opendir=%s\n", strerror(errno)); return; }
    while ((e = readdir(d))) {
        char path[64];
        int fd;
        ++total;
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        ++numeric;
        snprintf(path, sizeof path, "/proc/%s/as", e->d_name);
        fd = open(path, O_RDONLY);
        if (fd >= 0) { ++readable; close(fd); }
    }
    closedir(d);
    t1 = now_ns();
    printf("scan.entries=%u pids=%u readable_as=%u wall_us=%llu\n", total, numeric,
        readable, (t1 - t0) / 1000ull);
}

static void pidin_check(void)
{
    char cmd[128], line[512];
    FILE *p;
    int lines = 0;
    snprintf(cmd, sizeof cmd, "pidin -p %d fds 2>&1", (int)getpid());
    p = popen(cmd, "r");
    if (!p) { printf("pidin.popen=%s\n", strerror(errno)); return; }
    printf("pidin.cmd=%s\n", cmd);
    while (fgets(line, sizeof line, p)) { ++lines; printf("pidin.line%d=%s", lines, line); }
    printf("pidin.status=%d lines=%d\n", pclose(p), lines);
}

static void thread_check(int hold)
{
    pthread_t t15, t26, tp;
    char path[64], name[256];
    unsigned tids[64];
    int fd, n, r;
    pthread_create(&t15, 0, named, (void *)NAME15);
    pthread_create(&t26, 0, named, (void *)NAME26);
    pthread_create(&tp, 0, plain, 0);
    pthread_setname_np(pthread_self(), "mainthread");
    usleep(300000);
    printf("threads.name_max=%d (_NTO_THREAD_NAME_MAX)\n", _NTO_THREAD_NAME_MAX);
    printf("threads.debug_thread_t_has_name_field=no (SDK header: none)\n");
    printf("threads.self_pid=%d\n", (int)getpid());
    fflush(stdout);
    snprintf(path, sizeof path, "/proc/%d/as", (int)getpid());
    fd = open(path, O_RDONLY);
    if (fd < 0) { printf("threads.open_as=%s\n", strerror(errno)); return; }
    n = list_tids(fd, tids, 64);
    printf("threads.count=%d\n", n);
    for (int i = 0; i < n; ++i) {
        name[0] = 0;
        r = get_name(fd, tids[i], name, sizeof name);
        printf("threads.self_read tid=%u %s%s len=%zu\n", tids[i],
            r ? "error=" : "name=", r ? strerror(r) : name, strlen(name));
    }
    /* Name another thread of this process through THREADCTL. */
    if (n >= 2) {
        unsigned other = tids[n - 1];
        r = set_name(fd, other, "renamed-by-ctl");
        name[0] = 0;
        printf("threads.set_other_via_threadctl tid=%u r=%s", other, r ? strerror(r) : "ok");
        if (!r && !get_name(fd, other, name, sizeof name)) printf(" readback=%s", name);
        printf("\n");
    }
    /* pthread_setname_np on another pthread_t of this process. */
    r = pthread_setname_np(tp, "set-by-pthread");
    name[0] = 0;
    get_name(fd, (unsigned)tp, name, sizeof name);
    printf("threads.set_other_via_pthread_setname_np r=%s readback=%s\n",
        r ? strerror(r) : "ok", name);
    /* Too-long name. */
    r = pthread_setname_np(pthread_self(), "this-name-is-exactly-thirty-four-by");
    printf("threads.long_name_35 r=%s\n", r ? strerror(r) : "ok");
    close(fd);
    fflush(stdout);
    sleep((unsigned)hold);
    quit = 1;
    pthread_join(t15, 0); pthread_join(t26, 0); pthread_join(tp, 0);
}

int main(int argc, char **argv)
{
    int hold = 20;
    char *self;
    if (argc >= 3 && !strcmp(argv[1], "--threads")) return threads_mode((pid_t)atoi(argv[2]));
    if (argc >= 3 && !strcmp(argv[1], "--hold")) hold = atoi(argv[2]);
    if (argc >= 2 && !strcmp(argv[1], "x")) { sleep(30); return 0; } /* cmdline child */
    self = argv[0][0] == '/' ? argv[0] : realpath(argv[0], 0);
    if (!self) { printf("realpath=%s\n", strerror(errno)); return 1; }
    cmdline_check(self);
    fflush(stdout);
    scan_check();
    pidin_check();
    fflush(stdout);
    thread_check(hold);
    return 0;
}
