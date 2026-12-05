/*
 * Phase 6 part 3 Android gate: what Android's zygote and installd do to
 * give an app its own ids, in a bionic program (Android 6.0 libc, loaded
 * by /system/bin/linker).  The guest starts as root.  As root: mkdir
 * /data/app-10001 and chown it 10001:10001.  A forked child then drops to
 * the app's ids the way zygote does (setgroups, setresgid, setresuid) and
 * checks what it sees: getresuid/getresgid, the directory's owner through
 * stat, /proc/self/status, no effective capabilities left (capget), and
 * EPERM from setuid(0).  Built Thumb with NDK r27c by
 * scripts/build-android-gate.sh; run by scripts/run-android-gate.sh.
 *
 * Exit codes (also printed on stderr with errno): 10 mkdir, 11 chown, 12
 * fork, 13 the child's status was not 0 (its own codes: 20 setgroups, 21
 * setresgid, 22 setresuid, 23 getresuid, 24 getresgid, 25 stat, 26 the
 * Uid line of /proc/self/status, 27 capget, 28 setuid(0) did not fail
 * with EPERM).  Prints android_cred=ok on success.
 */
#include <errno.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define APP_DIR "/data/app-10001"
#define APP_ID 10001

struct cap_header { unsigned int version; int pid; };
struct cap_data { unsigned int effective, permitted, inheritable; };

static int child(void)
{
    gid_t groups[1] = { 3003 };
    uid_t ruid, euid, suid;
    gid_t rgid, egid, sgid;
    struct stat st;
    struct cap_header header = { 0x20080522, 0 };
    struct cap_data data[2];
    char line[256];
    int status_ok = 0;
    FILE *status;

    if (setgroups(1, groups) != 0) return 20;
    if (setresgid(APP_ID, APP_ID, APP_ID) != 0) return 21;
    if (setresuid(APP_ID, APP_ID, APP_ID) != 0) return 22;
    if (getresuid(&ruid, &euid, &suid) != 0 || ruid != APP_ID ||
        euid != APP_ID || suid != APP_ID) return 23;
    if (getresgid(&rgid, &egid, &sgid) != 0 || rgid != APP_ID ||
        egid != APP_ID || sgid != APP_ID) return 24;
    if (stat(APP_DIR, &st) != 0 || st.st_uid != APP_ID ||
        st.st_gid != APP_ID) return 25;
    status = fopen("/proc/self/status", "r");
    if (status != NULL) {
        while (fgets(line, sizeof line, status) != NULL) {
            unsigned int a, b, c, d;
            if (sscanf(line, "Uid: %u %u %u %u", &a, &b, &c, &d) == 4 &&
                a == APP_ID && b == APP_ID && c == APP_ID && d == APP_ID)
                status_ok = 1;
        }
        fclose(status);
    }
    if (!status_ok) return 26;
    memset(data, 0, sizeof data);
    if (syscall(SYS_capget, &header, data) != 0 || data[0].effective != 0 ||
        data[1].effective != 0) return 27;
    errno = 0;
    if (setuid(0) != -1 || errno != EPERM) return 28;
    return 0;
}

static int fail(int check, const char *what)
{
    fprintf(stderr, "android-cred: check %d failed: %s (errno %d %s)\n",
        check, what, errno, strerror(errno));
    rmdir(APP_DIR);
    return check;
}

int main(void)
{
    pid_t pid;
    int status;

    rmdir(APP_DIR);
    if (mkdir(APP_DIR, 0751) != 0) return fail(10, "mkdir");
    if (chown(APP_DIR, APP_ID, APP_ID) != 0) return fail(11, "chown");
    pid = fork();
    if (pid < 0) return fail(12, "fork");
    if (pid == 0) _exit(child());
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        fprintf(stderr, "android-cred: child status 0x%x\n", status);
        return fail(13, "child");
    }
    rmdir(APP_DIR);
    puts("android_cred=ok");
    return 0;
}
