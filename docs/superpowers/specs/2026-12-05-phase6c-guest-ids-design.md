# Phase 6 part 3: guest user and group ids, and a file owner store — design

Status: design, 2026-12-05. Parent design:
`docs/superpowers/specs/2026-11-29-phase6-process-depth-design.md` (part 3
goals). Parts 1 and 2 are merged on local master; the legacy `sigaction`
(67) fix is b4ab89d.

## Intent

Linux programs expect to have user and group ids of their own, to change
them, and to see file owners that match what they set. Linuxemu always
runs as one ordinary QNX user (devuser, 101431000), so today the guest
sees that number everywhere and can't change it.

- **Android track:** `init` starts as root; zygote gives each app its own
  uid with `setresuid`/`setresgid`/`setgroups` and drops capabilities with
  `capset`; installd `chown`s each app's data directory, and code checks
  those owners and modes. Android must *see* consistent ids and owners.
- **Alpine:** with the guest starting as root, `apk` works without
  `--no-chown`, files read as root-owned as Alpine expects, and daemons
  that drop privileges (nginx's workers, sshd's privilege separation)
  find their uid switch works and their files' owners match.

## User decisions (2026-12-05)

1. **The guest starts as root.** uid, gid, effective, saved and
   filesystem ids are 0 when Linuxemu starts a guest. A file with no
   stored owner reads as root:root (0:0).
2. **Report only, no enforcement.** `stat`, `statx`, `fstatat`, the
   `access` family and `/proc` show and answer from the stored owners and
   the guest's ids. `open`, `exec`, `unlink` and the rest are never refused
   because of them: a call succeeds whenever devuser can do it on QNX, as
   today. Enforcement could later be added on top of the same store; not
   in this part.
3. **The owner store is one file per rootfs, keyed by inode** (approach 1
   below).

## Approaches considered

1. **One owner file per rootfs, keyed by host inode — chosen.** A hash
   table in a file every guest process maps shared. Only files whose owner
   or group is not root have an entry. `rename` costs nothing (the inode
   stays); hard links share an owner as on Linux; `stat` costs one lookup.
   Weak spots: a file deleted outside Linuxemu leaves its entry, and a new
   file that reuses the inode inherits it; copying the rootfs (`cp`, `tar`)
   changes every inode.
2. **A hidden owner file per directory, keyed by name.** Survives copying
   the rootfs and can't be fooled by inode reuse, but `rename`, `link` and
   `unlink` must update one or two directory files atomically, hard links
   can disagree, every directory listing must hide it, and a crash midway
   leaves it inconsistent. Many more code paths.
3. **QNX extended attributes.** Nothing shows qnx6 offers them to an
   ordinary user (Phase 7 assumes it doesn't); would need a probe and most
   likely ends in "not available".

## What exists today

- `src/linux_syscall.c`: `getuid32`/`getgid32`/`geteuid32`/`getegid32`
  return QNX's ids; `setuid32`/`setgid32` call QNX's (only a no-op change
  succeeds for devuser). `setresuid32`, `setresgid32`, `getresuid32`,
  `getresgid32`, `setreuid32`, `setregid32`, `setgroups32`, `getgroups32`,
  `setfsuid32`, `setfsgid32` are not dispatched (`ENOSYS`).
- `linux_chown_at` / `linux_fchown` pass to QNX's `chown`: `EPERM` unless
  the new owner is devuser.
- `stat` results copy QNX's `st_uid`/`st_gid` (`src/linux_abi.c`,
  `src/linux_file_extra.c` for `statx`). `access_from_status`
  (`src/linux_syscall.c`) compares mode bits against `geteuid()`/`getegid()`.
- `src/linux_resource.c`: `capget` returns all-zero sets; `capset` accepts
  only all-zero sets (else `EPERM`, reported `capset-nonzero`).
- `/proc` (`src/linux_procfs*.c`): `status` `Uid`/`Gid` lines and the
  owner of `/proc/<pid>` come from QNX's process info; `getgroups` feeds
  `Groups`.
- Signals: `si_uid` in delivered frames and signalfd records comes from
  QNX (0 for a non-zero sender, patched to `getuid()` for signalfd).
  `SO_PEERCRED` (`src/linux_socket.c`) reports QNX's credentials.
- State that must cross a guest `execve` already travels as
  `LINUXEMU_GUEST_*` environment variables, stripped from the guest's view
  (`src/guest_process.c`).
- The device-wide pid table (`/dev/shmem/linuxemu-pids-<uid>-v1`,
  `src/guest_pid.c`) holds one slot per guest process; it is keyed by the
  real QNX uid, which stays.

## Design

### 1. Per-process guest credentials

Each guest process holds: real, effective, saved and filesystem uid; the
same four gids; a supplementary group list (up to 32 entries, Linux's
`NGROUPS_MAX` is larger but Android and Alpine use a handful — builder may
size it); capability sets (effective, permitted, inheritable, bounding)
and the keep-capabilities flag.

- **Process-wide, not per-thread.** Linux keeps credentials per thread,
  but musl, glibc and bionic all apply a change to every thread (musl and
  glibc by signalling each thread to repeat the call). Keeping one copy
  per process makes those repeats idempotent. (My call.)
- **Start:** all ids 0, no supplementary groups (as Linux's init; `id`
  still prints `groups=0(root)` from the gid), all capabilities in
  effective, permitted and bounding, inheritable empty.
- **fork** copies them. **execve** carries them in one
  `LINUXEMU_GUEST_CRED=` variable (same pattern as the others), applying
  Linux's exec rules: saved ids become the effective ids; the setuid and
  setgid bits of the executable, read with the file's *stored* owner and
  group, set the effective uid/gid (so `su` and `sudo` work); capabilities
  follow Linux's root rules (euid 0 after exec → full permitted and
  effective; otherwise cleared unless keep-caps semantics apply). The
  `no_new_privs` flag (already carried) suppresses the setuid/setgid bits,
  as on Linux.
- **Rules for changing ids follow Linux**, with "has `CAP_SETUID`" /
  "has `CAP_SETGID`" taken from the guest's own effective capability set:
  a privileged process may set any value; an unprivileged one only values
  among its current real, effective and saved ids. The Linux capability
  side effects apply: dropping all of uid 0 clears permitted and effective
  capabilities unless keep-caps is set; changing euid from/to 0 clears or
  restores effective capabilities; fsuid follows euid. This matters
  because daemons test that they *can't* regain root after dropping it.
- **Calls:** `getuid32`, `geteuid32`, `getgid32`, `getegid32`,
  `getresuid32`, `getresgid32`, `setuid32`, `setgid32`, `setreuid32`,
  `setregid32`, `setresuid32`, `setresgid32`, `setfsuid32`, `setfsgid32`,
  `getgroups32`, `setgroups32`; the 16-bit forms only if a target uses
  them (bionic and musl on ARM use the 32-bit forms; builder checks).
  `capget`/`capset` store and return the guest's sets (version 3 headers,
  as today's checks); `prctl` `PR_SET_KEEPCAPS`/`PR_GET_KEEPCAPS`,
  `PR_CAPBSET_READ`/`PR_CAPBSET_DROP`. Capabilities are stored only; they
  grant nothing on QNX.
- **None of this touches the QNX process's real ids.** The pid table,
  futex table and every `/dev/shmem` name stay keyed by the real uid.

### 2. Credentials other processes see

Other guest processes need a process's guest ids for `/proc/<pid>/status`
(`Uid`, `Gid`, `Groups` for self), the owner of `/proc/<pid>` and its
files, signal `si_uid`, signalfd `ssi_uid`, and `SO_PEERCRED`.

- Each pid-table slot gains the process's real and effective guest uid
  and gid (the table's object name becomes `-v2`; old `-v1` objects are
  left alone). A process updates its slot on every id change and after
  exec.
- `si_uid`/`ssi_uid`: the sender's real guest uid, read from its slot by
  the sender's pid (QNX gives the pid). If the slot is gone, 0.
- `SO_PEERCRED`: the peer's guest uid/gid from its slot, at the time of
  the call (Linux records them at `connect`; the difference only shows
  if the peer changes ids between connect and the query — documented).
- `/proc/<pid>` of a native QNX process: its real QNX ids, as today.

### 3. The owner store

**Location and hiding.** One file inside the rootfs at
`/.linuxemu-owners` (host path `<root>/.linuxemu-owners`). The guest must
never see or touch it: path lookup of that name in the root directory is
`ENOENT`, it is skipped in `getdents64` of the root directory, and
creating it is refused (`EACCES`). Native QNX tools still see it, which
is how the installer can save it. (My call: keeping it inside the rootfs
keeps one rootfs one directory.)

**Format.** A fixed header (magic, version, the host device and inode of
the rootfs's own directory, entry count, capacity) followed by an
open-addressing hash table of entries `{host dev, host inode, uid, gid}`,
mapped `MAP_SHARED` by every guest process of that rootfs. Updates take a
lock that works across processes (part 2 found QNX process-shared
semaphores and condvars work); readers may read without it if the builder
makes entries tear-free (an entry's key and value written so a reader
never sees a half-written one). Growth: the builder picks a starting size
(the Alpine test rootfs has a few thousand files, nearly all root's) and
a way to grow, e.g. rebuilding into a larger file and renaming it in.

**When the store can't be used** (the rootfs directory isn't writable,
or the file can't be created or mapped): reads fall back to 0:0 for
every file, a chown to anything but 0:0 fails `EPERM`, and the core
writes one diagnostics line. (My call.)

**Several rootfs trees** (the Alpine test rootfs, the Android gate
rootfs) each have their own store; a process uses its own root's.

**Identity check.** If the header's root dev/inode doesn't match the
rootfs directory, the rootfs was copied or moved: every inode is
different, so the table is discarded and started empty (all files read
as root), and the core writes one diagnostics line saying so.

**Semantics.**

- **Read:** every `stat`-family result and the `access` family replace
  QNX's `st_uid`/`st_gid` with the stored pair, or 0:0 when there's no
  entry. Applies to files inside the rootfs; `/proc` keeps its own rules
  (section 2), `/dev` nodes the core synthesizes keep theirs.
- **chown/fchown/lchown/fchownat:** never passed to QNX. Linux's rules
  for *who* may chown are checked against the guest's credentials
  (`CAP_CHOWN` changes anything; otherwise only the owner, and only the
  group to one of its groups) — the checks only decide the result code,
  they protect nothing. `-1` keeps a value. A chown to 0:0 removes the
  entry. As on Linux, a chown by an unprivileged process clears the
  setuid/setgid mode bits (on QNX, through `chmod`, which devuser may do).
  The file must still exist on QNX (`ENOENT` etc. come from a real
  lookup).
- **New files:** a file, directory, symlink, fifo or socket that a guest
  call creates gets the creator's fsuid and fsgid — or the directory's
  stored gid if the directory has the setgid bit, as on Linux. If that
  pair is 0:0, any existing entry for the new inode is removed (this is
  what heals an inode reused after a native delete). Calls: `open`/
  `openat` with `O_CREAT` that created the file, `mkdir*`, `mknod*`,
  `symlink*`, `link*` (no change: same inode), and AF_UNIX `bind`.
  Telling "created" from "opened" under `O_CREAT` is left to the builder
  (e.g. try `O_EXCL` first).
- **Removal:** when a guest `unlink`/`unlinkat`/`rmdir`/`rename`-over
  removes the last link (QNX `st_nlink` read before the call is 1), the
  entry is removed.
- **Modes stay on QNX.** `chmod` keeps going to QNX as today. If QNX
  refuses or silently drops a mode bit for devuser (setuid, setgid,
  sticky — unknown today), the probe task finds out and the design gains
  a mode field then; until the probe says so, modes are not stored.

**Access checks.** `access_from_status` and the `access`/`faccessat`/
`faccessat2` paths decide from the stored owner, the guest's fsuid/fsgid
and supplementary groups, as Linux does (root: read/write always, execute
if any execute bit or a directory). Today's caveat (supplementary groups
ignored) goes away.

### 4. Installer and other tools

- The installer currently wipes the rootfs on reinstall (Phase 3 part 4
  notes). It saves `/.linuxemu-owners` before and restores it after only
  when it keeps the old rootfs; a fresh rootfs starts without one.
- An opt-out for comparisons and debugging: `LINUXEMU_GUEST_UID=host`
  starts the guest with the real QNX ids (today's view) instead of root,
  and turns the owner store off: `stat` shows QNX's owners and `chown`
  goes to QNX, exactly as today. It is carried across exec. (My call;
  cheap and lets a regression be compared against today.)
- `apk add --no-chown` stops being needed; the docs and installer
  instructions drop it once `run-package-smoke.sh` passes without it.

## Tasks (in order)

1. **Probe** (native, `native-probes/`): which mode bits QNX lets devuser
   set and keep with `chmod` (setuid, setgid on files and directories,
   sticky); whether `st_nlink` is reliable for the last-link test; QNX
   inode reuse after unlink (already seen in part 1 — confirm the delay).
2. **Credentials** (section 1): the id and group calls, capabilities,
   exec carry and setuid-bit rule, fork. Tests: a direct ARM test of the
   change rules (privileged and unprivileged cases, keep-caps, fsuid),
   a musl test that drops root in a two-threaded process and can't regain
   it, exec across a setuid-root executable.
3. **Shared view** (section 2): pid table v2, `/proc`, `si_uid`,
   `ssi_uid`, `SO_PEERCRED`.
4. **Owner store** (section 3): file, hiding, chown, creation, removal,
   stat and access. Tests: chown round trips, hard links, rename, last-link
   removal and inode reuse, setgid directories, copied rootfs discarded,
   two processes changing owners at once.
5. **Gate and docs:** Android gate — a bionic program that, as root,
   `chown`s a directory to 10001:10001, forks a child that
   `setgroups`/`setresgid`/`setresuid`s to 10001 and checks `getresuid`,
   `stat` of the directory and `/proc/self/status`; Alpine — `apk add`
   without `--no-chown` in `run-package-smoke.sh`, and `id` printing
   `uid=0(root)`. Full regression (this is a part merge: tier 2).
   `docs/compatibility.md`, roadmap, FINDINGS.

Existing tests that expect the guest to see devuser's uid (101431000)
change to expect 0: at least `guest-tests/procfs-basic.c`,
`procfs-self.c`, `procfs-others.c`, `procfs-python.py`,
`signalfd-basic.c`, and the htop gate's USER column (now `root`). The
scripts that name the real pid table (`run-process-smoke.sh`,
`run-pid-gate.sh`: `linuxemu-pids-$(id -u)-v1`) move to `-v2`; `id -u`
there runs natively, so it stays the QNX uid.

## Goals, non-goals, anti-goals

- **Goals:** consistent guest ids across fork, exec, threads and every
  place another process can see them; file owners that follow `chown`
  and creation; Linux's rules for changing ids; `apk` without
  `--no-chown`; what Android's zygote, init and installd call works.
- **Non-goals:** enforcing permissions; storing modes (unless the probe
  forces it); device numbers for `mknod` (stays as today); extended
  attributes (Phase 7); user namespaces; owners outside the rootfs.
- **Anti-goals:** anything that makes a call fail that works today
  because of ownership (report only means no new `EACCES`/`EPERM` on file
  use); touching the QNX process's real ids or any `/dev/shmem` name keyed
  by them; a measurable slowdown of `stat`-heavy work (the store lookup
  must stay cheap — budget below).

## Constraints

- Ordinary QNX user only (root policy, roadmap).
- SDK gcc 4.6: `__sync` builtins only, no C11 atomics.
- Speed budget (tier 2 measurement against the pre-part core, same method
  as parts 1 and 2): `stat`-heavy work (e.g. `find` over the rootfs,
  `ls -lR`) within 5%; fork and exec within 5%.
- The store must survive a crash of any guest process mid-update without
  corrupting other entries (worst case: that one entry is lost or left as
  it was).

## Left to the builder

Table sizing and growth; the cross-process lock and tear-free entry
layout; how `O_CREAT` creation is detected; group list size; whether the
16-bit id calls are needed; exact test file names and how tests are split
across suites.
