#include "linuxemu.h"
#include "linux_procfs.h"
#include "guest_owner.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char root_path[PATH_MAX];
static char guest_cwd[PATH_MAX] = "/";
static struct stat64 root_status;

/* name, in the root directory, is the owner store's (Phase 6 part 3):
   the guest never sees it.  Cheap unless name starts with the store's. */
static int owner_store_name(const char *name)
{
    return name[0] == '.' && strncmp(name, GUEST_OWNER_FILE,
        sizeof(GUEST_OWNER_FILE) - 1) == 0 &&
        guest_owner_hidden(root_status.st_dev, root_status.st_ino, name);
}

static int normalize_guest_path(const char *path, char *output, size_t size);

static int resolve_guest_device(const char *guest_path, char *host_path,
    size_t host_path_size)
{
    /* /dev/tty is the host's: QNX gives it the process's controlling
       terminal (ENXIO without one), as Linux does; the rootfs has no
       device nodes, so without it xterm's child found no /dev/tty. */
    static const char *const devices[] = { "/dev/null", "/dev/tty" };
    size_t i;

    if (strncmp(guest_path, "/dev/pts/", 9) == 0) {
        const char *number = guest_path + 9;
        unsigned value = 0;
        int length;
        if (*number == '\0') { errno = ENOENT; return -1; }
        while (*number != '\0') {
            unsigned digit;
            if (*number < '0' || *number > '9') {
                errno = ENOENT;
                return -1;
            }
            digit = (unsigned)(*number++ - '0');
            if (value > (999u - digit) / 10u) {
                errno = ENOENT;
                return -1;
            }
            value = value * 10u + digit;
        }
        length = snprintf(host_path, host_path_size, "/dev/ttyp%u", value);
        if (length < 0 || (size_t)length >= host_path_size) {
            errno = ENAMETOOLONG;
            return -1;
        }
        return 1;
    }

    for (i = 0; i != ARRAY_COUNT(devices); ++i) {
        if (strcmp(guest_path, devices[i]) != 0) continue;
        if (strlen(devices[i]) + 1 > host_path_size) {
            errno = ENAMETOOLONG;
            return -1;
        }
        strcpy(host_path, devices[i]);
        return 1;
    }
    return 0;
}

static int resolve_guest_symlinks(const char *normalized, int allow_missing_leaf,
    char *resolved, size_t resolved_size)
{
    char current[PATH_MAX];
    char parent[PATH_MAX];
    char component[PATH_MAX];
    char host_candidate[PATH_MAX];
    char target[PATH_MAX];
    char combined[PATH_MAX * 2];
    unsigned link_count = 0;

    if (strlen(normalized) + 1 > sizeof(current)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(current, normalized);
restart:
    parent[0] = '\0';
    {
        const char *cursor = current + 1;
        while (*cursor != '\0') {
            const char *end = strchr(cursor, '/');
            size_t component_length = end == 0 ? strlen(cursor) :
                (size_t)(end - cursor);
            int last = end == 0;
            struct stat64 status;
            int length;

            if (component_length + 1 > sizeof(component)) {
                errno = ENAMETOOLONG;
                return -1;
            }
            memcpy(component, cursor, component_length);
            component[component_length] = '\0';
            /* /proc and /sys are Linuxemu's (linux_procfs.c): the walk
               stops there and the rootfs is never consulted for them.  A
               symlink restart comes back here, so links into the tree
               stop too. */
            if (parent[0] == '\0' && (strcmp(component, "proc") == 0 ||
                    strcmp(component, "sys") == 0)) break;
            /* The owner store's file is missing to the guest (a name to
               create; guest_path_lookup refuses the creation). */
            if (parent[0] == '\0' && owner_store_name(component)) {
                if (allow_missing_leaf && last) break;
                errno = ENOENT;
                return -1;
            }
            length = snprintf(host_candidate, sizeof(host_candidate), "%s%s/%s",
                root_path, parent, component);
            if (length < 0 || (size_t)length >= sizeof(host_candidate)) {
                errno = ENAMETOOLONG;
                return -1;
            }
            if (lstat64(host_candidate, &status) != 0) {
                if (allow_missing_leaf && last && errno == ENOENT) break;
                return -1;
            }
            if (S_ISLNK(status.st_mode)) {
                ssize_t target_length = readlink(host_candidate, target,
                    sizeof(target) - 1);
                if (target_length < 0) return -1;
                target[target_length] = '\0';
                if (++link_count > 40) {
                    errno = ELOOP;
                    return -1;
                }
                if (target[0] == '/')
                    length = snprintf(combined, sizeof(combined), "%s%s%s",
                        target, last ? "" : "/", last ? "" : end + 1);
                else
                    length = snprintf(combined, sizeof(combined), "%s/%s%s%s",
                        parent[0] == '\0' ? "/" : parent, target,
                        last ? "" : "/", last ? "" : end + 1);
                if (length < 0 || (size_t)length >= sizeof(combined) ||
                    normalize_guest_path(combined, current, sizeof(current)) != 0)
                    return -1;
                goto restart;
            }
            {
                size_t parent_length = strlen(parent);
                length = snprintf(parent + parent_length,
                    sizeof(parent) - parent_length, "/%s", component);
                if (length < 0 ||
                    (size_t)length >= sizeof(parent) - parent_length) {
                    errno = ENAMETOOLONG;
                    return -1;
                }
            }
            if (last) break;
            cursor = end + 1;
        }
    }
    if (strlen(current) + 1 > resolved_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(resolved, current);
    return 0;
}

static int normalize_guest_path(const char *path, char *output, size_t size)
{
    char combined[PATH_MAX * 2];
    char *components[PATH_MAX / 2];
    char *cursor;
    size_t count = 0;
    size_t position = 0;
    size_t index;
    int length;

    if (path == 0 || path[0] == '\0') {
        errno = ENOENT;
        return -1;
    }
    length = path[0] == '/' ? snprintf(combined, sizeof(combined), "%s", path) :
        snprintf(combined, sizeof(combined), "%s/%s", guest_cwd, path);
    if (length < 0 || (size_t)length >= sizeof(combined)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    cursor = combined;
    while (*cursor != '\0') {
        char *start;
        while (*cursor == '/') cursor++;
        if (*cursor == '\0') break;
        start = cursor;
        while (*cursor != '\0' && *cursor != '/') cursor++;
        if (*cursor != '\0') *cursor++ = '\0';
        if (strcmp(start, ".") == 0) continue;
        if (strcmp(start, "..") == 0) {
            if (count != 0) count--;
            continue;
        }
        components[count++] = start;
    }
    if (size < 2) {
        errno = ERANGE;
        return -1;
    }
    output[position++] = '/';
    for (index = 0; index < count; ++index) {
        size_t component_length = strlen(components[index]);
        if (position + component_length + (index + 1 < count ? 1 : 0) >= size) {
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(output + position, components[index], component_length);
        position += component_length;
        if (index + 1 < count) output[position++] = '/';
    }
    output[position] = '\0';
    return 0;
}

/* /proc, /sys, or a path below either. */
static int synthetic_guest_path(const char *guest)
{
    return (strncmp(guest, "/proc", 5) == 0 &&
            (guest[5] == '\0' || guest[5] == '/')) ||
        (strncmp(guest, "/sys", 4) == 0 &&
            (guest[4] == '\0' || guest[4] == '/'));
}

#define LINUX_ENOENT 2
#define LINUX_ENOTDIR 20
#define LINUX_EINVAL 22
#define LINUX_ENAMETOOLONG 36

/* The host errno for a procfs error: the procfs numbers have the same
   value on QNX but ENAMETOOLONG. */
static int procfs_host_errno(int linux_error)
{
    return linux_error == LINUX_ENAMETOOLONG ? ENAMETOOLONG : linux_error;
}

/* Follows the first procfs symlink among the components of resolved (a
   normalised path into /proc or /sys).  1: a link was taken and next holds
   the normalised path to walk again (target, then the rest); 0: resolved
   has no link in it, stops at a missing node (whose procfs call then
   reports it), or ends at an fd/N link open reopens from the fd; -1 with errno for a link that can't be followed (exe of an
   image with no path). */
static int follow_procfs_link(const char *resolved, char *next, size_t size)
{
    char prefix[PATH_MAX];
    char target[PATH_MAX];
    char combined[PATH_MAX * 2];
    const char *end = resolved;
    int result = 0;

    if (strlen(resolved) >= sizeof(prefix)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    /* One scope: the PPS-backed presence checks are read once per walk. */
    procfs_scope_enter();
    for (;;) {
        int length;
        end = strchr(end + 1, '/');
        length = end == 0 ? (int)strlen(resolved) : (int)(end - resolved);
        memcpy(prefix, resolved, (size_t)length);
        prefix[length] = '\0';
        length = linux_procfs_symlink_target(prefix, target, sizeof(target));
        if (length >= 0) {
            const char *slash = strrchr(prefix, '/');
            /* A last fd/N whose target text doesn't lead back to its
               object (a pipe, a deleted file, a socket) stays the leaf:
               open and stat act on the fd (linux_procfs_magic_fd). */
            if (end == 0 && linux_procfs_magic_fd(prefix) >= 0) break;
            /* A relative target is relative to the link's directory. */
            if (target[0] == '/')
                length = snprintf(combined, sizeof(combined), "%s%s",
                    target, end == 0 ? "" : end);
            else
                length = snprintf(combined, sizeof(combined), "%.*s/%s%s",
                    (int)(slash - prefix), prefix, target,
                    end == 0 ? "" : end);
            if (length < 0 || (size_t)length >= sizeof(combined)) {
                errno = ENAMETOOLONG;
                result = -1;
            } else result = normalize_guest_path(combined, next, size) == 0 ?
                1 : -1;
            break;
        }
        if (length != -LINUX_EINVAL) {
            struct stat64 status;
            /* A missing node is the procfs call's to report; a link that
               exists but has no target fails here. */
            if ((length == -LINUX_ENOENT || length == -LINUX_ENOTDIR) &&
                    linux_procfs_stat(prefix, &status) != 0) break;
            errno = procfs_host_errno(-length);
            result = -1;
            break;
        }
        if (end == 0) break;
    }
    procfs_scope_leave();
    return result;
}

/* resolve_guest_symlinks, then the procfs links of a path that reaches
   /proc or /sys, again until no link is left (40 at most, as Linux).
   resolved is a guest path, except when a procfs link leads to a device
   resolve_guest_device maps (fd/N of a terminal or of /dev/null): then
   *device is set and resolved is that host device path, so the rootfs's
   /dev is never consulted. */
static int resolve_all_symlinks(const char *normalized, int allow_missing_leaf,
    char *resolved, size_t resolved_size, int *device)
{
    char current[PATH_MAX];
    unsigned link_count = 0;

    *device = 0;
    if (strlen(normalized) + 1 > sizeof(current)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(current, normalized);
    for (;;) {
        int result;
        if (resolve_guest_symlinks(current, allow_missing_leaf, resolved,
                resolved_size) != 0) return -1;
        if (!synthetic_guest_path(resolved)) return 0;
        result = follow_procfs_link(resolved, current, sizeof(current));
        if (result <= 0) return result;
        if (++link_count > 40) {
            errno = ELOOP;
            return -1;
        }
        result = resolve_guest_device(current, resolved, resolved_size);
        if (result != 0) {
            if (result < 0) return -1;
            *device = 1;
            return 0;
        }
    }
}

int guest_path_initialize(const char *root)
{
    if (root == 0 || root[0] == '\0') {
        errno = ENOENT;
        return -1;
    }
    if (realpath(root, root_path) == 0) return -1;
    if (stat64(root_path, &root_status) != 0) return -1;
    return 0;
}

int guest_path_lookup(const char *host_directory, const char *path,
    int allow_missing_leaf, int nofollow, char *host_path,
    size_t host_path_size, int *synthetic)
{
    char combined[PATH_MAX * 2];
    char guest_path[PATH_MAX];
    char resolved[PATH_MAX];
    char leaf[PATH_MAX];
    int length;
    int store_leaf = 0;

    *synthetic = 0;
    if (path == 0 || path[0] == '\0') {
        errno = ENOENT;
        return -1;
    }
    if (root_path[0] == '\0') {
        errno = ENOENT;
        return -1;
    }
    if (path[0] != '/' && host_directory != 0) {
        const char *guest_directory;
        size_t root_length = strlen(root_path);
        if (strncmp(host_directory, root_path, root_length) != 0 ||
            (host_directory[root_length] != '\0' &&
                host_directory[root_length] != '/')) {
            errno = EACCES;
            return -1;
        }
        guest_directory = host_directory + root_length;
        if (guest_directory[0] == '\0') guest_directory = "/";
        length = snprintf(combined, sizeof(combined), "%s/%s",
            guest_directory, path);
        if (length < 0 || (size_t)length >= sizeof(combined)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        path = combined;
    }
    if (normalize_guest_path(path, guest_path, sizeof(guest_path)) != 0)
        return -1;
    length = resolve_guest_device(guest_path, host_path, host_path_size);
    if (length != 0) return length > 0 ? 0 : -1;
    if (!nofollow) {
        int device;
        if (resolve_all_symlinks(guest_path, allow_missing_leaf,
                resolved, sizeof(resolved), &device) != 0) return -1;
        *synthetic = !device && synthetic_guest_path(resolved);
        store_leaf = !device && resolved[0] == '/' &&
            strchr(resolved + 1, '/') == 0 && owner_store_name(resolved + 1);
        length = snprintf(host_path, host_path_size, "%s%s",
            device ? "" : root_path, resolved);
    } else if (strcmp(guest_path, "/") == 0) {
        length = snprintf(host_path, host_path_size, "%s", root_path);
    } else {
        /* The leaf itself is not followed: only its parent is walked. */
        char *slash = strrchr(guest_path, '/');
        strcpy(leaf, slash + 1);
        if (slash == guest_path) strcpy(guest_path, "/");
        else *slash = '\0';
        int device;
        if (resolve_all_symlinks(guest_path, 0, resolved,
                sizeof(resolved), &device) != 0) return -1;
        if (device) {   /* a directory component that is a device */
            errno = ENOTDIR;
            return -1;
        }
        *synthetic = synthetic_guest_path(resolved) ||
            (strcmp(resolved, "/") == 0 && (strcmp(leaf, "proc") == 0 ||
                strcmp(leaf, "sys") == 0));
        store_leaf = strcmp(resolved, "/") == 0 && owner_store_name(leaf);
        length = snprintf(host_path, host_path_size, "%s%s%s%s", root_path,
            resolved, strcmp(resolved, "/") == 0 ? "" : "/", leaf);
    }
    if (length < 0 || (size_t)length >= host_path_size) {
        *synthetic = 0;
        errno = ENAMETOOLONG;
        return -1;
    }
    /* The owner store's own file: missing, and creating it is refused. */
    if (store_leaf) {
        *synthetic = 0;
        errno = allow_missing_leaf ? EACCES : ENOENT;
        return -1;
    }
    return 0;
}

int guest_path_synthetic(const char *host_path, char *guest, size_t size)
{
    size_t root_length = strlen(root_path);
    const char *rest;

    if (root_path[0] == '\0' || host_path == 0 ||
        strncmp(host_path, root_path, root_length) != 0) return 0;
    rest = host_path + root_length;
    if (!synthetic_guest_path(rest)) return 0;
    if (strlen(rest) + 1 > size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(guest, rest);
    return 1;
}

/* The one refusal of a procfs-unaware call on a synthetic path, as Linux
   answers it (use: GUEST_PATH_REFUSE_*).  Always -1, with errno:
   - RENAME (either name of a rename): EXDEV, procfs being its own mount,
     once the parent directory exists;
   - BIND (an AF_UNIX socket's name): EADDRINUSE for an existing node;
   - CREATE (the new name of mkdir, mknod, symlink, link): EEXIST for an
     existing node;
   - otherwise a missing node (or a component under a file) gets the procfs
     lookup's ENOENT or ENOTDIR, and anything else EACCES. */
int guest_path_refuse(const char *host_path, int use)
{
    char guest[PATH_MAX];
    char parent[PATH_MAX];
    struct stat64 status;
    int32_t found;

    errno = EACCES;
    if (guest_path_synthetic(host_path, guest, sizeof(guest)) != 1) return -1;
    if (use == GUEST_PATH_REFUSE_RENAME) {
        char *slash;
        strcpy(parent, guest);
        slash = strrchr(parent, '/');
        if (slash == parent) {
            errno = EXDEV;  /* /proc or /sys itself: its parent is "/" */
            return -1;
        }
        *slash = '\0';
        found = linux_procfs_stat(parent, &status);
        if (found == 0) errno = S_ISDIR(status.st_mode) ? EXDEV : ENOTDIR;
        else errno = procfs_host_errno(-found);
        return -1;
    }
    found = linux_procfs_stat(guest, &status);
    if (found == -LINUX_ENOENT) errno = ENOENT;
    else if (found == -LINUX_ENOTDIR) errno = ENOTDIR;
    else if (found == 0 && use == GUEST_PATH_REFUSE_BIND) errno = EADDRINUSE;
    else if (found == 0 && use == GUEST_PATH_REFUSE_CREATE) errno = EEXIST;
    return -1;
}

/* The resolve forms are for call sites that would hand the host path to a
   host call: a path into the synthetic tree has no host file, so they
   refuse it as Linux refuses changes to procfs. */
static int refuse_synthetic(int result, int synthetic, const char *host_path,
    int creating)
{
    if (result == 0 && synthetic) return guest_path_refuse(host_path, creating);
    return result;
}

int guest_path_resolve(const char *path, int allow_missing_leaf,
    char *host_path, size_t host_path_size)
{
    int synthetic;
    int result = guest_path_lookup(0, path, allow_missing_leaf, 0,
        host_path, host_path_size, &synthetic);
    return refuse_synthetic(result, synthetic, host_path,
        allow_missing_leaf);
}

int guest_path_resolve_nofollow(const char *path, char *host_path,
    size_t host_path_size)
{
    int synthetic;
    int result = guest_path_lookup(0, path, 0, 1, host_path, host_path_size,
        &synthetic);
    return refuse_synthetic(result, synthetic, host_path, 0);
}

int guest_path_resolve_at(const char *host_directory, const char *path,
    int allow_missing_leaf, int nofollow, char *host_path,
    size_t host_path_size)
{
    int synthetic;
    int result;

    if (path == 0 || path[0] == '\0') {
        errno = ENOENT;
        return -1;
    }
    if (path[0] != '/' && (host_directory == 0 || root_path[0] == '\0')) {
        errno = EBADF;
        return -1;
    }
    result = guest_path_lookup(host_directory, path, allow_missing_leaf,
        nofollow, host_path, host_path_size, &synthetic);
    return refuse_synthetic(result, synthetic, host_path, allow_missing_leaf);
}

/* The inverse of resolve_guest_device: the guest name of a host device
   path it maps (/dev/null, /dev/tty, /dev/ttypN as /dev/pts/N), and /dev/ptmx for a
   pty master /dev/ptypN (what linux_open_path opens for /dev/ptmx).  1
   with output written, 0 for any other path, -1 with errno. */
static int guest_device_from_host(const char *host_path, char *output,
    size_t size)
{
    char probe[32];
    const char *guest = 0;
    int length;

    if (strcmp(host_path, "/dev/null") == 0) guest = "/dev/null";
    else if (strcmp(host_path, "/dev/tty") == 0) guest = "/dev/tty";
    else if ((strncmp(host_path, "/dev/ttyp", 9) == 0 ||
                strncmp(host_path, "/dev/ptyp", 9) == 0) &&
            snprintf(probe, sizeof(probe), "/dev/pts/%s", host_path + 9) <
                (int)sizeof(probe)) {
        char check[PATH_MAX];
        /* Only a number resolve_guest_device maps back to this pty. */
        if (resolve_guest_device(probe, check, sizeof(check)) == 1 &&
                strcmp(check + 9, host_path + 9) == 0)
            guest = host_path[5] == 't' ? probe : "/dev/ptmx";
    }
    if (guest == 0) return 0;
    length = snprintf(output, size, "%s", guest);
    if (length < 0 || (size_t)length >= size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 1;
}

int guest_path_from_host(const char *host_path, char *output, size_t size)
{
    char resolved[PATH_MAX];
    const char *guest;
    size_t root_length = strlen(root_path);
    int device = guest_device_from_host(host_path, output, size);

    if (device != 0) return device > 0 ? 0 : -1;
    if (root_path[0] == '\0') {
        errno = ENOENT;
        return -1;
    }
    if (realpath(host_path, resolved) == 0) return -1;
    if (strncmp(resolved, root_path, root_length) != 0 ||
        (resolved[root_length] != '\0' && resolved[root_length] != '/')) {
        errno = ENOENT;
        return -1;
    }
    guest = resolved[root_length] == '\0' ? "/" : resolved + root_length;
    if (strlen(guest) + 1 > size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(output, guest);
    return 0;
}

int guest_path_getcwd(char *buffer, size_t size)
{
    size_t length = strlen(guest_cwd) + 1;
    if (length > size) {
        errno = ERANGE;
        return -1;
    }
    memcpy(buffer, guest_cwd, length);
    return (int)length;
}

int guest_path_readlink(const char *path, char *buffer, size_t size)
{
    char normalized[PATH_MAX];
    char candidate[PATH_MAX];
    ssize_t count;
    int synthetic;

    if (normalize_guest_path(path, normalized, sizeof(normalized)) != 0)
        return -1;

    if (guest_path_lookup(0, path, 0, 1, candidate, sizeof(candidate),
            &synthetic) != 0)
        return -1;
    if (synthetic) {
        int32_t result;
        if (guest_path_synthetic(candidate, normalized,
                sizeof(normalized)) != 1) return -1;
        result = linux_procfs_readlink(normalized, buffer, size);
        if (result < 0) {
            errno = procfs_host_errno((int)-result);
            return -1;
        }
        return (int)result;
    }
    count = readlink(candidate, buffer, size);
    return count < 0 ? -1 : (int)count;
}

int guest_path_chdir(const char *path)
{
    char normalized[PATH_MAX];
    char resolved[PATH_MAX];
    char host_path[PATH_MAX];
    struct stat64 status;
    int length;
    int device;

    if (normalize_guest_path(path, normalized, sizeof(normalized)) != 0 ||
        resolve_all_symlinks(normalized, 0, resolved, sizeof(resolved),
            &device) != 0)
        return -1;
    if (device) {
        errno = ENOTDIR;
        return -1;
    }
    if (synthetic_guest_path(resolved)) {
        int32_t result = linux_procfs_stat(resolved, &status);
        if (result != 0) {
            errno = procfs_host_errno((int)-result);
            return -1;
        }
        if (!linux_procfs_is_directory(resolved)) {
            errno = ENOTDIR;
            return -1;
        }
        strcpy(guest_cwd, resolved);
        return 0;
    }
    length = snprintf(host_path, sizeof(host_path), "%s%s", root_path,
        resolved);
    if (length < 0 || (size_t)length >= sizeof(host_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (stat64(host_path, &status) != 0) return -1;
    if (!S_ISDIR(status.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    strcpy(guest_cwd, resolved);
    return 0;
}

int guest_path_fchdir(const char *host_path)
{
    size_t root_length;

    if (host_path == 0 || root_path[0] == '\0') {
        errno = EBADF;
        return -1;
    }
    root_length = strlen(root_path);
    if (strncmp(host_path, root_path, root_length) != 0 ||
        (host_path[root_length] != '\0' && host_path[root_length] != '/')) {
        errno = EACCES;
        return -1;
    }
    return guest_path_chdir(host_path[root_length] == '\0' ? "/" :
        host_path + root_length);
}

const char *guest_path_root(void)
{
    return root_path;
}

const struct stat64 *guest_path_root_status(void)
{
    return &root_status;
}

const char *guest_path_cwd(void)
{
    return guest_cwd;
}
