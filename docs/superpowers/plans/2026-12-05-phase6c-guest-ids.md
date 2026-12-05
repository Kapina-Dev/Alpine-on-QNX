# Phase 6, part 3: guest user and group ids, file owner store — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** The guest starts as root, keeps Linux-consistent user and group
ids and capabilities per process across fork and exec, and sees file
owners that follow `chown` and file creation — reported, never enforced.

**Architecture:**
- **`src/guest_cred.c` (Tasks 2–3):** one `struct guest_cred` per process
  with Linux's rules for changing ids and capabilities as pure functions
  over that struct (host-testable), wired to the id syscalls, `capget`/
  `capset`/`prctl`, and carried across exec in `LINUXEMU_GUEST_CRED=`.
- **Shared view (Task 4):** pid-table slots (object name `-v2`) gain
  each process's guest ids for `/proc`, `si_uid`, `ssi_uid`, `SO_PEERCRED`.
- **`src/guest_owner.c` (Tasks 5–6):** the owner store, a fixed-size
  lock-free hash file `<root>/.linuxemu-owners` keyed by host
  `(st_dev, st_ino)`, overlaid on every host `stat` result, written by
  `chown` and file creation, cleared on last-link removal, hidden from
  the guest.
- **Gate (Task 7):** Android zygote-style drop, `apk` without
  `--no-chown`, full regression (tier 2), speed, docs.

**Tech Stack:** C (gnu99), BB10 SDK gcc 4.6 on the Passport (`__sync`
builtins only); ARM assembly guest tests; musl C fixtures
(`scripts/build-guest-fixture.sh`); NDK r27c for the Android fixture;
POSIX sh device scripts.

**Spec:** `docs/superpowers/specs/2026-12-05-phase6c-guest-ids-design.md`
(approved 2026-12-05), decisions 1–3. Parent:
`docs/superpowers/specs/2026-11-29-phase6-process-depth-design.md`.

**Working method:** edit on the laptop; copy changed files to the
device dev tree `/accounts/1000/shared/misc/linuxemu-dev` with
`tar -cf - <files> | ssh -o HostName=<passport-ip> bb10 'cd <tree> && tar -xf -'`;
build there with `sh scripts/build-native-probes.sh` (builds the core,
host unit tests and ARM guest tests). Check `sensors` before long runs.
Keep the pre-part core as `build/linuxemu-pre-phase6c`.

## Global Constraints

- **Start state:** all guest uids and gids 0 (real, effective, saved,
  fs), no supplementary groups, capabilities effective = permitted =
  bounding = all of 0..40 (`lo 0xffffffff`, `hi 0x000001ff`), inheritable
  empty, keep-caps off.
- **Report only:** no file call may newly fail with `EACCES`/`EPERM`
  because of stored owners or guest ids. Only the id calls, `chown`
  family, `capset` and `setgroups` return Linux's `EPERM`.
- **Never** change the QNX process's real ids. `/dev/shmem` names and
  every `$(id -u)` in device scripts stay keyed by the real QNX uid.
- **`LINUXEMU_GUEST_UID=host`:** guest ids are the real QNX ids, the
  owner store is off (`stat` shows QNX owners, `chown` goes to QNX), all
  behaviour exactly as before this part. Carried across exec.
- **Owner default:** a rootfs file with no store entry reads 0:0. A file
  off the rootfs device (`st_dev` ≠ the root directory's) whose QNX owner
  is devuser reads as 0 (uid) / 0 (gid); other off-rootfs owners are
  shown unchanged. (Plan call: `/dev/null`, ptys read root-owned as on
  Linux.)
- **Store unusable** (root not writable, create/map fails): reads 0:0,
  `chown` to non-0:0 → `-EPERM`, one diagnostics line `owner-store-off`.
- **Copied/moved rootfs:** header root dev/inode mismatch → store reset
  empty, one diagnostics line `owner-store-reset`.
- **Crash safety:** a process dying at any instruction leaves the store
  usable; at worst the entry it was writing is lost or unchanged.
- **Speed (tier 2):** `stat`-heavy work, fork, exec each within 5% of
  `build/linuxemu-pre-phase6c` (medians, alternated cores, as parts 1–2).
- **Linux constants:** syscalls getuid32 199, getgid32 200, geteuid32
  201, getegid32 202, setreuid32 203, setregid32 204, getgroups32 205,
  setgroups32 206, setresuid32 208, getresuid32 209, setresgid32 210,
  getresgid32 211, setuid32 213, setgid32 214, setfsuid32 215,
  setfsgid32 216. Caps: CHOWN 0, DAC_OVERRIDE 1, DAC_READ_SEARCH 2,
  FOWNER 3, FSETID 4, SETGID 6, SETUID 7, LINUX_IMMUTABLE 9,
  MAC_OVERRIDE 32; fs mask `lo 0x0000021f hi 0x00000001`. prctl
  PR_CAPBSET_READ 23, PR_CAPBSET_DROP 24, PR_GET_KEEPCAPS 7,
  PR_SET_KEEPCAPS 8. `NGROUPS` cap here: 64 (`GUEST_CRED_GROUPS_MAX`).
- 16-bit id calls are not added; an unknown call still reports through
  diagnostics as today.

## Review Focus

1. **A dropped-root process execs an ordinary binary** — ids stay, caps
   are empty, it still can't `setuid(0)`. Test: Task 3, `cred-drop` check 5.
2. **Root creates a file in a setgid directory owned by 10001:10002** —
   the new file's group is 10002, owner 0. Test: Task 6, `owner-store`
   check 7.
3. **Inode reused after a native (non-guest) delete** — a root guest
   creating a file on that inode heals the stale owner to 0:0. Test:
   Task 6, `owner-store` check 9.
4. **Two processes chown many files at once with hash collisions** —
   every entry reads back right, no lost updates. Test: Task 5,
   `guest-owner-test --storm`.
5. **`/dev/null` and a pty** read root-owned to a root guest; a
   `/proc/<pid>` of a dropped child reads its new uid. Tests: Task 6
   check 11, Task 4 `cred-view` check 3.

---

### Task 1: Probe QNX mode bits, link counts, inode reuse

**Files:**
- Create: `native-probes/owner-probe.c`
- Modify: `scripts/build-native-probes.sh` (add it to the native list)

**Interfaces:** Produces facts recorded in `docs/FINDINGS.md`
(2026-12-xx "Phase 6 part 3 probe"); Task 6 relies on them.

- [ ] **Step 1: Write the probe.** As devuser in a scratch directory
  under `build/`, print one `key=value` line each:
  `chmod_setuid_file`, `chmod_setgid_file`, `chmod_setgid_dir`,
  `chmod_sticky_dir` (each `kept`/`dropped`/`refused:<errno>` after
  `chmod` then `stat`); `nlink_after_link` / `nlink_after_unlink` (2, 1);
  `inode_reuse_ms` (unlink a file, create files until one gets the same
  `st_ino`, report the delay or `none-in-1000`); `exec_setuid_kept`
  (chmod 4755 on a copy of `/bin/true`, check `stat` again after `cp`
  over it keeps or drops the bit).
- [ ] **Step 2: Build and run on the device; record every line in
  FINDINGS.** If any of setuid/setgid/sticky is `dropped` or `refused`,
  stop and report to the user: the spec says modes then need a store
  field (design change).
- [ ] **Step 3: Commit** (`native-probes/owner-probe.c`,
  `scripts/build-native-probes.sh`, `docs/FINDINGS.md`).

### Task 2: The credential rules (`guest_cred`), host-tested

**Files:**
- Create: `src/guest_cred.h`, `src/guest_cred.c`, `tests/guest-cred-test.c`
- Modify: `scripts/build-native-probes.sh` (build `build/guest-cred-test`
  from the test and `src/guest_cred.c` with `-DGUEST_CRED_TESTING=1`,
  like `guest-futex-test`)

**Interfaces — Produces** (`src/guest_cred.h`):

```c
#define GUEST_CRED_GROUPS_MAX 64
#define GUEST_CRED_KEEP 0xffffffffu        /* "-1": leave unchanged */
struct guest_cred {
    uint32_t uid[4], gid[4];               /* real, effective, saved, fs */
    uint32_t groups[GUEST_CRED_GROUPS_MAX];
    int group_count;
    uint32_t eff[2], prm[2], inh[2], bnd[2]; /* capability words lo, hi */
    int keepcaps;
};
struct guest_cred *guest_cred_self(void);  /* this process's copy */
void guest_cred_root(struct guest_cred *c);         /* the start state */
int32_t guest_cred_setresuid(struct guest_cred *c, uint32_t r, uint32_t e, uint32_t s);
int32_t guest_cred_setresgid(struct guest_cred *c, uint32_t r, uint32_t e, uint32_t s);
int32_t guest_cred_setreuid(struct guest_cred *c, uint32_t r, uint32_t e);
int32_t guest_cred_setregid(struct guest_cred *c, uint32_t r, uint32_t e);
int32_t guest_cred_setuid(struct guest_cred *c, uint32_t u);
int32_t guest_cred_setgid(struct guest_cred *c, uint32_t g);
uint32_t guest_cred_setfsuid(struct guest_cred *c, uint32_t u); /* old fsuid */
uint32_t guest_cred_setfsgid(struct guest_cred *c, uint32_t g);
int32_t guest_cred_setgroups(struct guest_cred *c, int count, const uint32_t *groups);
int32_t guest_cred_getgroups(const struct guest_cred *c, int capacity, uint32_t *out);
int guest_cred_capable(const struct guest_cred *c, int cap);
int guest_cred_in_group(const struct guest_cred *c, uint32_t gid);
int32_t guest_cred_capset(struct guest_cred *c, const uint32_t eff[2],
    const uint32_t prm[2], const uint32_t inh[2]);
int32_t guest_cred_capbset_drop(struct guest_cred *c, int cap);
/* Linux's exec transform; mode/uid/gid are the executable's (stored owner). */
void guest_cred_exec(struct guest_cred *c, uint32_t file_mode,
    uint32_t file_uid, uint32_t file_gid, int no_new_privs);
int guest_cred_encode(const struct guest_cred *c, char *out, size_t size);
int guest_cred_decode(struct guest_cred *c, const char *text); /* 0/-1 */
/* Linux's permission decision (report only: used for access()). mode is
   R_OK|W_OK|X_OK bits; use_effective picks fsuid/fsgid over real ids. */
int32_t guest_cred_access(const struct guest_cred *c, uint32_t st_mode,
    uint32_t st_uid, uint32_t st_gid, int mode, int use_effective);
```

Return values are `0` or a negative Linux errno (`-LINUX_EPERM`,
`-LINUX_EINVAL`, `-LINUX_EACCES`).

**Rules** (Linux 5.15, `kernel/sys.c`, `security/commoncap.c`):
- Unprivileged (no `CAP_SETUID` in `eff`) `setresuid`: each non-KEEP
  value must equal current real, effective or saved, else `EPERM`.
  `setreuid`: r ∈ {real, effective}; e ∈ {real, effective, saved}; if r
  is set or (e set and e ≠ old real), saved = new effective. `setuid(u)`:
  privileged → all three = u; else u ∈ {real, saved} → effective = u;
  else `EPERM`. Every change sets fsuid = effective. Same for gids with
  `CAP_SETGID`, no capability side effects.
- `setfsuid(u)`: returns old fsuid; changes it only if privileged or u ∈
  {real, effective, saved, fsuid}.
- Capability side effects after a uid change (`cap_emulate_setxuid`):
  old {r,e,s} had a 0 and new has none, and keepcaps off → clear `prm`
  and `eff`. Old euid 0 → new ≠ 0: clear `eff`. Old euid ≠ 0 → new 0:
  `eff = prm`. fsuid 0 → ≠0: `eff &= ~fsmask`; ≠0 → 0: `eff |= prm & fsmask`.
- `setgroups`: needs `CAP_SETGID`; count > 64 or < 0 → `EINVAL`.
  `getgroups(0)` → count; capacity < count → `EINVAL`.
- `capset`: new `prm` ⊆ old `prm`, new `eff` ⊆ new `prm`, new `inh` ⊆
  old `inh` | old `prm` (and ⊆ `inh` | `bnd`), else `EPERM`.
- `capbset_drop`: needs `CAP_SETPCAP` (8) in `eff`, else `EPERM`; cap >
  40 → `EINVAL`.
- Exec: setuid bit (and not no_new_privs) → euid = file_uid; setgid bit
  with group-execute → egid = file_gid. Saved = effective, fs =
  effective. If new real or effective uid is 0: `prm = inh | bnd`, `eff =
  euid==0 ? prm : 0`; else `prm = eff = 0`. keepcaps = 0. `inh` kept.
- Access: fsuid (or real uid if !use_effective) 0 → R/W always granted,
  X granted if any of 0111 set or it is a directory. Else owner bits if
  uid matches, group bits if gid matches the (fs or real) gid or a
  supplementary group, else other bits. `-LINUX_EACCES` if denied.

- [ ] **Step 1: Write `tests/guest-cred-test.c`** — one function per
  rule, each printing `<name>=ok` or exiting non-zero with the check:
  `root_start` (start state values above); `drop_all_uid` (setresuid
  10001×3 from root → prm=eff=0, then setuid(0) → EPERM);
  `keepcaps_drop` (keepcaps=1, setresuid 10001×3 → prm kept, eff 0);
  `unpriv_swap` (r=1000,e=1001,s=1002 non-privileged: setresuid(1002,
  KEEP,KEEP)=0, setresuid(5,KEEP,KEEP)=EPERM); `setreuid_saved`
  (setreuid(KEEP,1001) from r=1000,e=0,s=0 privileged → saved 1001);
  `setuid_unpriv` (u ∈ {real,saved} sets only effective); `fsuid`
  (returns old, fs follows setresuid, fsmask effect); `groups`
  (setgroups 65 → EINVAL, unprivileged → EPERM, getgroups small →
  EINVAL); `capset_subset` (grow prm → EPERM); `exec_root` (euid 0
  exec → eff=prm=bnd); `exec_setuid` (uid 10001 execs mode 04755 owner 0
  → euid 0, saved 0, eff full); `exec_nnp` (same with no_new_privs →
  euid stays 10001); `exec_plain_drop` (uid 10001 exec 0755 → eff=prm=0);
  `encode_round_trip` (encode, decode, memcmp equal; decode of junk → -1);
  `access_rules` (root reads 0000 file, can't X a 0644 file, can X a dir;
  10001 in supplementary group 3003 reads a 0640 file 0:3003).
- [ ] **Step 2: Build on the device; run `build/guest-cred-test`.**
  Expected: link fails (no `guest_cred.c` yet) — the failing state.
- [ ] **Step 3: Implement `src/guest_cred.c`** to the rules above;
  `guest_cred_self()` returns a static, initialised by
  `guest_cred_root` until Task 3 adds the startup read.
- [ ] **Step 4: Run `build/guest-cred-test`.** Expected: every line
  `=ok`, exit 0. Build warning-free (`-Wall -Wextra`).
- [ ] **Step 5: Commit.**

### Task 3: Wire credentials to syscalls, capabilities and exec

**Files:**
- Modify: `src/linux_syscall.c` (defines + dispatch for the 16 id calls),
  `src/linux_resource.c` (`linux_capget`/`linux_capset` use
  `guest_cred_self()`; prctl 7/8/23/24), `src/guest_process.c`
  (startup read; exec: stat the executable's host path, stored owner via
  `guest_owner_get` once Task 6 lands — until then 0:0 — apply
  `guest_cred_exec` to a copy and pass `LINUXEMU_GUEST_CRED=`),
  `src/linuxemu.c` (call `guest_cred_initialize()` early),
  `src/guest_cred.c` (add `void guest_cred_initialize(void)` and
  `int guest_cred_host_mode(void)`).
- Create: `guest-tests/cred-syscalls.S` (in the ARM list of
  `scripts/build-native-probes.sh`), `guest-tests/cred-drop.c` (musl
  fixture), `scripts/run-cred-smoke.sh`; add `run-cred-smoke` to
  `scripts/run-full-regression.sh` after `run-signal-smoke`.

**Interfaces:**
- Consumes: Task 2's header.
- Produces: `void guest_cred_initialize(void)` — reads
  `LINUXEMU_GUEST_CRED` (decode; on failure root), else
  `LINUXEMU_GUEST_UID=host` (host mode: real QNX ids in all four slots,
  caps all zero, as today's `capget`), else root.
  `int guest_cred_host_mode(void)` — 1 in host mode. In host mode the
  `set*` calls keep today's behaviour (QNX `setuid`/`setgid`; the rest
  `ENOSYS` as now). `LINUXEMU_GUEST_UID` is carried across exec like
  `LINUXEMU_PATCH_ANONYMOUS`.

- [ ] **Step 1: Write `guest-tests/cred-syscalls.S`** (exit code = failed
  check): 10 getuid32/geteuid32/getgid32/getegid32 all 0; 11 getresuid32
  writes 0,0,0; 12 setgroups32(2,{3003,3004}) = 0, getgroups32(0,0) = 2,
  getgroups32(1,buf) = -22; 13 setresgid32(10002,10002,10002) = 0 then
  getegid32 = 10002; 14 setresuid32(10001,10001,10001) = 0, getuid32 =
  10001; 15 setuid32(0) = -1 (EPERM); 16 setfsuid32(0) returns 10001 and
  fsuid stays 10001 (second call returns 10001); 17 capget v3 (header
  `0x20080522`, pid 0) → all six words 0.
- [ ] **Step 2: Write `guest-tests/cred-drop.c`** (musl, pthreads):
  check 1 `id` semantics: `getuid()==0`, `getgroups` = 0 entries; check 2
  a second thread exists, main calls `setgroups(0)`, `setgid(10002)`,
  `setuid(10001)` (musl repeats in every thread) → both threads read
  uid 10001, gid 10002; check 3 `setuid(0)` → -1 EPERM; check 4
  `prctl(PR_GET_KEEPCAPS)` 0, `capget` eff 0; check 5 re-exec itself
  (`execv("/proc/self/exe", {argv0, "--after-exec"})`); in that mode it
  checks uid 10001, gid 10002, 0 groups, `capget` all 0, `setuid(0)`
  EPERM, and exits 0;
  check 6 (as root, before the drop, in a forked child) exec a copy of
  `/bin/busybox` at `/tmp/cred-suid` with mode 04755 from a child that
  has dropped to 10001 running `id -u` → output `0` (setuid-root works;
  owner 0:0 by default). Print `cred_drop=ok`.
- [ ] **Step 3: `scripts/run-cred-smoke.sh`:** runs `cred-syscalls`
  (expect 0) and the fixture through `--linuxemu-exec "$alpine_root" /`
  (as `run-signal-smoke.sh` does pid-signals), plus
  `LINUXEMU_GUEST_UID=host` running `/usr/bin/id -u` in the rootfs →
  prints the real QNX uid (compare with native `id -u`), and plain → `0`.
- [ ] **Step 4: Build; run the smoke on the pre-part core
  (`LINUXEMU=…pre-phase6c` or swap the binary).** Expected: fails at
  `cred-syscalls` check 10 (uid 101431000).
- [ ] **Step 5: Implement the wiring.** Dispatch each id call to the
  `guest_cred_*` function on `guest_cred_self()`; get-calls write through
  guest pointers with `memcpy` as neighbouring code does. `capget`
  returns `eff/prm/inh` per v3 layout (element 0 low words, element 1
  high words); `capset` calls `guest_cred_capset` and drops the old
  `capset-nonzero` report. In `guest_process_exec`, the setuid/setgid
  decision uses the executable's host `stat64` mode.
- [ ] **Step 6: Run `scripts/run-cred-smoke.sh` and
  `scripts/run-signal-smoke.sh`, `scripts/run-process-smoke.sh`,
  `scripts/run-android-gate.sh` (tier 1).** Expected: all exit 0.
- [ ] **Step 7: Commit** (fixture built with
  `sh scripts/build-guest-fixture.sh cred-drop`, committed under
  `guest-tests/fixtures/`).

### Task 4: Guest ids other processes see

**Files:**
- Modify: `src/guest_pid.h`, `src/guest_pid.c` (slot gains `ruid, euid,
  rgid, egid`; object `/linuxemu-pids-<uid>-v2`; magic bumped),
  `src/guest_cred.c` (publish to the slot after every change, at startup
  and after exec adoption), `src/linux_procfs_process.c:1201` and
  `src/linux_procfs_system.c:1286` (status `Uid`/`Gid`/`Groups`, and
  `CapInh/CapPrm/CapEff/CapBnd` for self from `guest_cred_self()`),
  `src/linux_procfs.c:698-703` (`/proc/<pid>` owner = slot euid/egid for
  guest processes), `src/guest_signal.c:209,220,723,750` (`si_uid`/
  `ssi_uid` = sender slot's real uid, 0 if none), `src/linux_socket.c`
  (`SO_PEERCRED` uid/gid from the peer's slot; native peer keeps QNX
  values), `scripts/run-process-smoke.sh:109`, `scripts/run-pid-gate.sh:43`
  (`-v1` → `-v2`), `tests/guest-pid-test.c` (slot layout).
- Create: `guest-tests/cred-view.c` (musl fixture), run from
  `scripts/run-cred-smoke.sh`.

**Interfaces:**
- Produces in `src/guest_pid.h`:
  `int guest_pid_set_cred(uint32_t ruid, uint32_t euid, uint32_t rgid, uint32_t egid);`
  (own process slot; 0/-errno) and
  `int guest_pid_cred(int32_t id, uint32_t out[4]);` (ruid, euid, rgid,
  egid of a live guest process; 0/-ESRCH). The exec re-stamp keeps the
  fields; the new image republishes anyway.
- Produces in `src/guest_cred.h`: `uint32_t guest_cred_sender_uid(pid_t qnx_pid);`

- [ ] **Step 1: Write `guest-tests/cred-view.c`:** check 1 parent (root)
  forks a child that drops to 10001:10002 and signals ready; parent reads
  `/proc/<child>/status` → `Uid:\t10001\t10001\t10001\t10001`, `Gid`
  likewise; check 2 the child sends `SIGUSR1` to the parent with an
  `SA_SIGINFO` handler → `si_uid == 10001`; check 3 `stat("/proc/<child>")`
  → `st_uid 10001`; check 4 a socketpair made before fork: parent's
  `SO_PEERCRED` → uid 10001 gid 10002; check 5 own `/proc/self/status`
  `CapEff:\t000001ffffffffff`; check 6 a signalfd in the parent reads the
  child's `SIGUSR2` with `ssi_uid 10001`. Print `cred_view=ok`.
- [ ] **Step 2: Run on the Task 3 core.** Expected: check 1 fails
  (status shows QNX ids).
- [ ] **Step 3: Implement** the slot fields, publishing and the readers.
- [ ] **Step 4: Run `build/guest-pid-test` (all modes the pid gate uses),
  `scripts/run-cred-smoke.sh`, `scripts/run-procfs-smoke.sh`,
  `scripts/run-pid-gate.sh`, `scripts/run-signal-smoke.sh`.** Expected: 0
  failures; the pid gate's audit clean on `-v2`.
- [ ] **Step 5: Commit.**

### Task 5: The owner store (`guest_owner`), host-tested

**Files:**
- Create: `src/guest_owner.h`, `src/guest_owner.c`, `tests/guest-owner-test.c`
- Modify: `scripts/build-native-probes.sh` (build `build/guest-owner-test`)

**Interfaces — Produces** (`src/guest_owner.h`):

```c
/* Map <host_root>/.linuxemu-owners, creating it; reset on identity
   mismatch.  0, or -errno and the store is off (reads 0:0). */
int guest_owner_open(const char *host_root);
int guest_owner_enabled(void);
void guest_owner_get(uint64_t dev, uint64_t ino, uint32_t *uid, uint32_t *gid);
/* 0:0 removes the entry.  0, -ENOSPC when full, -EPERM when off. */
int guest_owner_set(uint64_t dev, uint64_t ino, uint32_t uid, uint32_t gid);
void guest_owner_forget(uint64_t dev, uint64_t ino);
/* Overlay st_uid/st_gid by the Global Constraints' owner rules. */
void guest_owner_apply(struct stat64 *status);
/* 1 for the store's own name inside the root directory. */
int guest_owner_hidden(uint64_t dir_dev, uint64_t dir_ino, const char *name);
#define GUEST_OWNER_FILE ".linuxemu-owners"
```

**Layout (plan call):** header `{magic "LXOW", version 1, root_dev,
root_ino_lo, root_ino_hi, capacity 65536, reserved}` then 65536 entries
of 32 bytes `{seq, writer_pid, dev, ino_lo, ino_hi, uid, gid, pad}`;
file size fixed (≈2 MiB; qnx6 is not sparse — acceptable), no growth;
full → `-ENOSPC` and diagnostics `owner-store-full`. Linear probing on a
hash of `(dev, ino)`; deletion leaves a tombstone key (dev/ino kept, uid=
gid=0 marks "removed") reused by a later insert of the same key.
**Concurrency:** no lock. `seq` even = stable, odd = being written.
A writer CASes `seq` even→odd with its QNX pid in `writer_pid`, writes,
then sets `seq` +1. A reader copies the entry between two equal even
`seq` reads (retry ≤ 100, then treats the entry as absent). An entry odd
whose `writer_pid` is dead (`kill(pid,0)` → ESRCH) may be taken over by
CAS odd→odd+2 (the half-written entry is then rewritten or emptied).
Claiming an empty slot for a new key = CAS on `seq` from 0.

- [ ] **Step 1: Write `tests/guest-owner-test.c`** (scratch root under
  `build/owner-test-root`): `basic` (get on unknown → 0:0; set
  10001:10002 → get same; set 0:0 → get 0:0 and entry count back to 0);
  `persist` (set, unmap, `guest_owner_open` again → still there);
  `reset` (rename the root dir to a new one with the file copied → open
  resets: get → 0:0); `off` (root dir mode 0555 → open fails, enabled
  0, set → -EPERM); `collide` (1000 keys forced into one bucket region by
  a test hook `GUEST_OWNER_TESTING` hash override → all read back);
  `--storm` (4 forked writers × 5000 random set/forget on 2000 keys,
  writer w owns keys `w*1000 .. w*1000+999` and also writes 200 shared
  keys `9000..9199` with uid = its own pid; after join each owned key
  equals that writer's last value (each writer reports its final map
  through a pipe) and each shared key's uid is one of the 4 pids with
  gid equal to the same writer's tag); `crash` (a child takes an entry odd and `_exit`s;
  parent's get on that key returns within 1 s, a set succeeds);
  `full` (65536+1 distinct keys → last set -ENOSPC). Each prints `=ok`.
- [ ] **Step 2: Build; run.** Expected: link fails — the failing state.
- [ ] **Step 3: Implement `src/guest_owner.c`.** `guest_owner_apply`
  needs the root dev/ino and the real QNX uid (`getuid()`), and does
  nothing in host mode (`guest_cred_host_mode()`).
- [ ] **Step 4: Run every mode of `build/guest-owner-test`.** Expected:
  all `=ok`; `--storm` 3 runs in a row.
- [ ] **Step 5: Commit.**

### Task 6: Wire the store into the file calls

**Files:**
- Modify: `src/linuxemu.c` (open the store for the root after
  `guest_path_initialize`, unless host mode),
  `src/linux_syscall.c` — `linux_host_stat_at` host branches and the
  `fstat64` host branch call `guest_owner_apply`; `linux_chown_at` /
  `linux_fchown` (stat the target, Linux chown rules via
  `guest_cred_capable(CAP_CHOWN)` / owner match / `guest_cred_in_group`,
  KEEP values, `guest_owner_set`, clear setuid/setgid by QNX `chmod`
  when not `CAP_FSETID`; host mode → today's code); creation sites
  `linux_open_at` (`O_CREAT`: try `O_EXCL` first; created → owner),
  `linux_mkdirat`, `linux_mknod_at`, `symlinkat`; removal sites
  `linux_unlinkat`, `linux_renameat` (target replaced) — `lstat64` before,
  `st_nlink == 1` (or a directory for `rmdir`) → `guest_owner_forget`
  after success; `access_from_status` and `linux_faccessat*` decide with
  `guest_cred_access` on the overlaid stat (keep host `EROFS`/`ETXTBSY`
  for `W_OK`/`X_OK`); `linux_getdents64` skips `GUEST_OWNER_FILE` when
  `guest_owner_hidden` says so;
  `src/linux_file_extra.c` (statx overlay); `src/guest_path.c`
  (`guest_path_lookup`: the store name in the root directory → `ENOENT`;
  creating it → `EACCES`); `src/linux_socket.c` (AF_UNIX `bind` sets
  the new socket node's owner); `src/guest_process.c` (exec uses
  `guest_owner_get` for the executable).
- Create: `guest-tests/owner-store.c` (musl fixture), run from a new
  `scripts/run-owner-smoke.sh`, added to `run-full-regression.sh` after
  `run-filesystem-smoke`.

**Interfaces:** Consumes Tasks 2–5. New-file owner = (fsuid, fsgid), or
the parent directory's stored gid when the directory has `S_ISGID`;
0:0 → `guest_owner_forget` (heals reuse).

- [ ] **Step 1: Write `guest-tests/owner-store.c`** (runs as root in
  `/tmp/owner-test`): 1 a new file `stat` → 0:0; 2 `chown(f,10001,10002)`
  → stat 10001:10002, `ls -ln`-style `fstat` on an open fd same; 3 hard
  link shares it; `rename` keeps it; 4 `chown(f,-1,3003)` keeps uid;
  `chown(f,0,0)` → 0:0; 5 `lchown` on a symlink changes the link only;
  6 a child dropped to 10001 creates a file → 10001:10002 (its gids);
  it can `chown(own,-1,3004)` only if 3004 is in its groups (else EPERM)
  and `chown(own,0,-1)` → EPERM; 7 dir 10001:10002 mode 02775, root
  creates a file inside → 0:10002; 8 unlink the last link of a chowned
  file → creating new files (until one reuses the inode, ≤ 2000 tries,
  else skip with `reuse=unseen`) reads 0:0; 9 native delete: the test
  asks the harness (argv path) to have the script `rm` a chowned file
  natively between two phases, then creates files as root until inode
  reuse → 0:0 (healed); 10 `/.linuxemu-owners`: `stat` → ENOENT,
  `opendir("/")` listing lacks it, `open(O_CREAT)` → EACCES; 11
  `stat("/dev/null")` → 0:0; 12 `access(f, R_OK)` on a mode-0000 file →
  0 (root); a dropped child: `access` on a 0600 0:0 file → -1 EACCES, yet
  `open(O_RDONLY)` succeeds (report only). Print `owner_store=ok`.
- [ ] **Step 2: Run on the Task 4 core.** Expected: check 2 fails (`chown`
  EPERM from QNX).
- [ ] **Step 3: Implement the wiring.**
- [ ] **Step 4: Run `scripts/run-owner-smoke.sh`,
  `run-filesystem-smoke.sh`, `run-package-smoke.sh`,
  `run-procfs-smoke.sh`, `run-cred-smoke.sh`, `run-git-smoke.sh`.**
  Expected: 0 failures.
- [ ] **Step 5: Commit.**

### Task 7: Gate, regression, speed, docs

**Files:**
- Create: `guest-tests/android-cred.c`; add it to
  `scripts/build-android-gate.sh` and `scripts/run-android-gate.sh`
  (expects `android_cred=ok`).
- Modify: `scripts/run-package-smoke.sh` (`apk add` without
  `--no-chown`; then `apk del`; check the package's non-root-owned file,
  if any, read its owner), `install-linuxemu.sh` /
  `scripts/render-release-installer.sh` and docs (drop `--no-chown`;
  installer keeps `.linuxemu-owners` when it keeps a rootfs),
  `docs/compatibility.md`, `docs/capability-roadmap.md`,
  `docs/FINDINGS.md`; any existing test that hard-codes uid 101431000
  (re-run the full regression to find them).

- [ ] **Step 1: Write `guest-tests/android-cred.c`** (bionic): as root
  `mkdir /data/app-10001`, `chown` it 10001:10001; fork; child:
  `setgroups(1,{3003})`, `setresgid(10001×3)`, `setresuid(10001×3)` (no
  `capset` needed after: check `capget` eff 0); check `getresuid` =
  10001×3, `stat` of the dir 10001:10001, `/proc/self/status` `Uid:`
  10001; `setuid(0)` → EPERM; exit 0. Parent waits, exit 0 →
  `android_cred=ok`.
- [ ] **Step 2: Run the Android gate on the Task 6 core.** Expected:
  `android_gate_failures=0`, `android_cred=ok`.
- [ ] **Step 3: Full regression (tier 2, part merge).** Expected:
  `linuxemu_full_regression_failures=0`; fix any test expecting the old
  uid. Also the corpus (`scripts/run-corpus.sh`): 10 of 11 as before.
- [ ] **Step 4: Speed:** cores alternated, 5 rounds: `find / -xdev
  > /dev/null` and `ls -lR /usr > /dev/null` in the test rootfs, 200 ×
  fork+exec `/bin/true`, 1000 × bare fork. Expected: medians within 5%
  of `build/linuxemu-pre-phase6c`; record the table in FINDINGS.
- [ ] **Step 5: Docs:** compatibility (guest ids, root start,
  report-only owners, store file, limits: native deletes + inode reuse,
  copied rootfs resets, `SO_PEERCRED` read at query time, capabilities
  stored only, 64 groups, `LINUXEMU_GUEST_UID=host`); roadmap part 3
  status; FINDINGS entry with probe, gate, regression, speed.
- [ ] **Step 6: Commit.**
