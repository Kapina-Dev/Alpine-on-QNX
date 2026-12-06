# Linuxemu v0.1.9

Linuxemu runs 32-bit ARM Linux applications directly on a BlackBerry 10 ARM
CPU and translates their Linux system calls to QNX, alongside a running BB10:
no reboot, no root. This release makes Alpine feel like a normal Linux
system. The guest runs as root with its own user and group ids, files show
the owners `chown` gave them, and `apk add` no longer needs `--no-chown`.
Processes get small Linux-style pids that every Linux process agrees on,
process-shared locks work between processes, and the installer now works on
any network.

## Install or upgrade on the device

BerryCore by sw7ft must already be installed. As the ordinary Term49/SSH user:

```sh
wget -O /tmp/install-linuxemu.sh https://github.com/Kapina-Dev/Alpine-on-QNX/releases/download/v0.1.9/install-linuxemu.sh
sh /tmp/install-linuxemu.sh
. ~/.profile
alpinx
```

The installer builds a fresh Alpine rootfs, so packages you added are not
carried over. Your previous installation, packages included, is kept and
`linuxemu-rollback` switches back to it. Installing again replaces that
saved copy.

## Changes since v0.1.8

### The guest is root, with real user and group ids

- Linux programs start as root (uid 0, gid 0). `id` prints
  `uid=0(root) gid=0(root)` and the prompt ends in `#`.
- `setuid`, `setresuid`, `setgroups` and the rest follow Linux's rules,
  per process and across `fork` and `execve`, so daemons that drop
  privileges (nginx workers, sshd's privilege separation) work, and a
  process that dropped root can't get it back.
- Setuid and setgid programs (`su`, `sudo`) run with their owner's ids.
  Capabilities (`capget`, `capset`, `prctl`) are kept per process.
- `/proc/<pid>/status`, the owner of `/proc/<pid>`, signal senders
  (`si_uid`, signalfd) and `SO_PEERCRED` show the guest ids.
- `LINUXEMU_GUEST_UID=host` starts a guest with the real QNX ids and the
  old behaviour, for comparison.

### File owners

- `chown`, `lchown`, `fchown` and `fchownat` work. New files and
  directories belong to the user who created them, and setgid directories
  pass on their group, as on Linux.
- `stat`, `ls -l` and `access()` show and answer from these owners. They
  are reported, not enforced: every file still really belongs to the one
  QNX user, so opening a file never fails because of its Linux owner.
- The owners live in one hidden file in the rootfs, `/.linuxemu-owners`.
  Files nobody has `chown`ed read as root, as Alpine expects.
- `apk add PACKAGE` works without `--no-chown`.

### Processes (Phase 6 parts 1 and 2)

- Pids and thread ids are small Linux-style numbers, the same in every
  Linux process on the device, so `kill`, `wait`, `/proc` and job control
  agree with each other.
- Futexes work between processes on shared memory: process-shared
  mutexes, condition variables and semaphores, and Python
  `multiprocessing` locks and queues. Robust mutexes report
  `EOWNERDEAD` when their owner dies.
- `vfork` (and `posix_spawn`, `system()`, `popen`) pauses the parent until
  the child runs its program or exits, as on Linux.
- A `fork` that QNX fails because another thread is closing descriptors
  is retried.

### Installer

- The guest's DNS servers are the phone's current ones, so installing works
  on Wi-Fi, a hotspot or mobile data. `DNS_SERVER` still overrides them.

### Fixes

- The legacy `sigaction` system call works, so 32-bit bionic programs can
  install signal handlers.
- `setpriority`, raising hard limits and lowering `oom_score_adj` follow the
  guest's ids.

## Known issues

- Node.js still crashes at start-up.
- File owners are reported, never enforced (see above).
- A file deleted outside Linuxemu leaves its owner entry until a Linux
  program creates a file that reuses its inode. Copying or moving the
  rootfs directory resets all owners to root.
- `pause(2)` is not implemented (`sigsuspend` works). Python's default
  `forkserver` start method needs `SO_PROTOCOL`, which is missing.
- Default-speed `cmatrix` freezes the Term49 renderer. Use
  `cmatrix -s -u 10`.
- The other limits are in `linuxemu-compatibility-0.1.9.md`.

## Validation

The full 21-suite device regression passes with 0 failures on a Passport
(QNX 8.0.0) with this exact core binary, and so does the Android gate. Fork,
fork plus exec and a stat-heavy `ls -lR` are within 5% of v0.1.8's speed.
File owners were checked to survive a reboot of the device.

Read `linuxemu-compatibility-0.1.9.md` for the supported surface and check
`SHA256SUMS` before using the attached files.
