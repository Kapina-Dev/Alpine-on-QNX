# Phase 5, part 2: the process's own /proc — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A guest sees its own process through `/proc/self` (and
`/proc/<own pid>`, `/proc/thread-self`): an exact `maps`, an `fd/` that
agrees with the guest descriptor table, and `cmdline`, `environ`, `comm`,
`status`, `stat`, `statm`, `exe`, `cwd`, `task/` and a writable
`oom_score_adj`. Python self-inspection works.

**Architecture:**
- **Dynamic nodes.** Part 1's static table gets per-process rows, written
  as `/proc/%p/...` and `/proc/%p/task/%t/...`. Here `%p` matches only the
  caller's own pid in part 2 (part 3 widens it), and `%t` matches the
  caller's guest tids. The `%u` expansion from part 1 is the model.
- **Symlinks.** A new `PROCFS_SYMLINK` node kind gives `self`,
  `thread-self`, `exe`, `cwd` and `fd/N`. It is honoured by stat, lstat,
  readlink, open (following), `O_NOFOLLOW` (`ELOOP`), `execve` and `chdir`.
  The existing `guest_path_readlink` fakes for `/proc/self/exe` and
  `/proc/self/fd/N` move into procfs.
- **Writable nodes.** `oom_score_adj` and `comm` accept writes through the
  object's `write` op.
- **Exact `maps`.** The mapping registry in `src/guest_memory.c` gains
  file identity (dev, inode, guest path, offset), the ELF load segments,
  and `[heap]`/`[stack]` labels. The generator walks it under its one lock.

**Tech Stack:** C (gnu99) with the BB10 SDK gcc on the Passport; C and
Python guest fixtures.

**Spec:** `docs/superpowers/specs/2026-11-24-phase5-synthetic-procfs-design.md`
(parts → "2. Self"; Goals 4–8; "Calls settled after the builder check").
It's the authority. Part 1's plan,
`docs/superpowers/plans/2026-11-24-phase5a-procfs-framework.md`, describes
the framework as built. Its pinned values (modes, `st_dev`, `st_ino`,
errors) still hold.

## Global Constraints

- **Never consult the rootfs or QNX `/proc` for `/proc`/`/sys` paths.** The
  installed rootfs has empty `/proc` and `/sys` directories. No call may
  create, stat, list or open anything in them.
- **No fake data:**
  - A value Linuxemu can't measure is left out of the file or shown as 0,
    and the field is listed in `docs/compatibility.md` (Task 6).
  - Pinned zeros: `meminfo` Buffers/Cached/Swap*, `stat` iowait/irq/
    softirq/steal/guest, intr/ctxt/processes, and the `loadavg` loads.
  - Busy CPU time is all reported as `user`: QNX gives no user/system split
    per CPU.
- **Proper errors, never fake success.** Unsupported cases return a Linux
  errno. Write attempts to procfs that the spec doesn't allow go through
  `linux_report_unsupported` only where an existing call site already
  reports; plain `EACCES` is fine otherwise.
- **Descriptor rules:**
  - A guest fd that `guest_fd_is_hidden()` reports gives `EBADF`.
  - New guest descriptors go through `guest_fd_admit()`.
  - A procfs fd costs exactly one descriptor (its shm backing) and no
    hidden fds.
- **Allocation:** dispatch already allocates (`load_directory`,
  `linux_writev`). The procfs buffers may `malloc`/`realloc`, and they're
  freed before the syscall returns or in the object's `release`.
- **Locks:** the mapping registry keeps its one `runtime_mapping_lock`; `maps` generation takes it alone (never with an fd-table lock held). Otherwise no new locks. The object table's existing locks are
  the only ones taken.
- **Builds are warning-free** (`-Wall -Wextra -O2 -std=gnu99 -marm`). New
  `src/*.c` files are picked up by the `src/*.c` glob in
  `scripts/build-native-probes.sh`.
- **Tests:**
  - C fixtures exit with a distinct code per check (10, 11, …) and print
    `procfs-<name>: check N failed (errno E)` on stderr.
  - Every new test fails on the pre-phase core and passes on the new one.
    Before Task 2, save the device's `build/linuxemu` as
    `build/linuxemu-pre-phase5b`.
- **Device:**
  - The Passport is at `ssh -o HostName=<address> bb10`. DHCP moves it;
    ask the user when it's unreachable. Never write the IP into the repo.
  - Run `sensors` first, and stop and tell the user if the battery is
    below 20% and not charging.
  - Dev tree is `/accounts/1000/shared/misc/linuxemu-dev` (no git). Sync
    with
    `tar -cf - src scripts guest-tests native-probes tests | ssh … 'cd DEV && tar -xf -'`,
    without `-tt`.
  - Build with `sh scripts/build-native-probes.sh`.
  - Fixtures: `ALPINE_ROOT=build/fixture-rootfs sh scripts/build-guest-fixture.sh NAME`.
    Commit `guest-tests/fixtures/NAME-armhf`.
  - `run-full-regression.sh` needs `ssh -tt` and no device-side pipes. It
    takes over 10 minutes.
  - **Do not run `scripts/run-iopkt-stress.sh`.**
  - BerryCore `timeout` never fires. Fixtures carry their own `alarm(20)`
    watchdog.
- **Commits:**
  - Work in worktree branch `phase5b-procfs-self`, one commit per task, with
    device evidence (fixture exit codes on the pre-phase and new cores) in
    the message.
  - End each message with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`
    and no `Claude-Session:` trailer.
  - Never stage `root-analysis/native-probe-results-20260922.md`,
    `native-probes/unix-rights-pressure.c` or
    `root-analysis/terminal-debug-20261014/`.

## Pinned values

| Item | Value |
|---|---|
| Pid and tid identity | `/proc/<pid>` = `getpid()`; `task/<tid>` = the guest tids from `guest_thread` (main = `pid & 0x3fffffff`, then +1…). `/proc/<own tid>` resolves but isn't listed. A number that is both one of self's tids and a real QNX pid: self's tid wins |
| `/proc` listing in part 2 | part 1's entries plus `self`, `thread-self` and the caller's pid |
| Symlinks | `self` → `<pid>`; `thread-self` → `<pid>/task/<tid>`; `exe` → `guest_process_image()` (`ENOENT` if empty); `cwd` → guest cwd; `fd/N` → see the fd table row. Mode `S_IFLNK\|0777`; `st_size` = target length |
| Symlink errors | `O_NOFOLLOW` on a link → `ELOOP`; `readlink` of a non-link → `EINVAL`; links in the middle of a path are followed |
| `execve("/proc/self/exe")` | executes `guest_process_image()` |
| Per-pid modes | files 0444, owned by the caller's uid/gid; `environ` 0400; `oom_score_adj` and `comm` 0644; directories 0555; `fd/` 0500 |
| `cmdline` | read from guest memory between `arg_start` and `arg_end`, recorded when the stack is built in `runtime.c`. So `setproctitle`-style writes show, as on Linux. NUL-separated |
| `environ` | read from guest memory between `env_start` and `env_end` (built without the hidden `LINUXEMU_*` variables) |
| `comm` | the calling thread's guest name (`guest_thread` `name`, 15 characters) + `\n`. Writing sets it, as `prctl(PR_SET_NAME)` does |
| `oom_score_adj` | per process, default 0. Writes take a decimal in −1000..1000 (anything else → `EINVAL`). Inherited by `fork`, and across `exec` via `LINUXEMU_GUEST_OOM_ADJ=` (the `LINUXEMU_GUEST_NICE` pattern). No effect on QNX |
| `stat` | Linux 5.15's 52 fields. Real values: pid, (comm), state, ppid, pgrp/session from QNX `getpgid`/`getsid`, num_threads, starttime, vsize, rss, utime/stime, nice, priority, and the start/end addresses (`startcode`, `endcode`, `startstack`, `arg_*`, `env_*`). Everything else is 0, documented |
| `status` | Linux 5.15 key order: `Name State Tgid Ngid Pid PPid TracerPid Uid Gid FDSize Groups VmPeak VmSize VmLck VmPin VmHWM VmRSS RssAnon RssFile RssShmem VmData VmStk VmExe VmLib VmPTE VmSwap Threads SigQ SigPnd ShdPnd SigBlk SigIgn SigCgt CapInh CapPrm CapEff CapBnd CapAmb NoNewPrivs Seccomp Cpus_allowed Cpus_allowed_list voluntary_ctxt_switches nonvoluntary_ctxt_switches`. Unmeasured values are 0 and documented. `Sig*` come from the guest signal state, and `NoNewPrivs` from `guest_process_no_new_privs()` |
| `statm` | `size resident shared text lib data dt`, in pages |
| State letter | the calling thread is `R`; other guest threads come from QNX `DCMD_PROC_TIDSTATUS` (running/ready → `R`, blocked → `S`, stopped → `T`, dead → `Z`; never `D`) |
| RSS and VmSize source | as Task 1 finds; VmSize from the guest mapping registry if QNX gives nothing better |
| `maps` line | `%08lx-%08lx %c%c%c%c %08llx %02x:%02x %lu` then, when there's a name, padding to column 74 and the name (Linux `show_map_vma` format). Perms `rwxp`/`s`. Anonymous mappings have offset 0, dev `00:00`, inode 0 |
| `maps` names | the guest path of the mapped file (`(deleted)` appended if it was unlinked); `[heap]` for the brk area; `[stack]` for the main guest stack. Thread stacks are plain anonymous (Linux 5.15 doesn't label them) |
| `maps` merging | adjacent mappings merge exactly when Linux would: same perms, flags, file and dev/inode, and a contiguous offset (or both anonymous) |
| `fd/` listing | the guest's open fds; numbers ≥ `guest_fd_hidden_base()` are never shown |
| `fd/N` targets | file/dir → guest path (`(deleted)` if unlinked); tty → `/dev/pts/N` (existing logic); pipe → `pipe:[<st_ino>]`; socket → `socket:[<st_ino>]`; eventfd → `anon_inode:[eventfd]`; epoll → `anon_inode:[eventpoll]`; timerfd → `anon_inode:[timerfd]`; signalfd → `anon_inode:[signalfd]`; inotify → `anon_inode:inotify`; procfs fd → its guest path; anything else → `anon_inode:[unknown]` |

---

### Task 1: Probe RSS, thread state and start time

**Files:**
- Create: `native-probes/phase5-self-probe.c`, and build it in
  `scripts/build-native-probes.sh`.
- Modify: `docs/FINDINGS.md`, adding the section "Phase 5 part 2 probe".

**Interfaces:** none.

- [ ] **Step 1:** For the probe's own pid, and for one other devuser pid
  given as an argument, print what each QNX source offers for:
  - **RSS and virtual size:** `DCMD_PROC_INFO` fields, `DCMD_PROC_MAPINFO`
    totals, and the `vmstat` and `mappings` files under `/proc/<pid>/`
    (their format).
  - **Per-thread state:** `DCMD_PROC_TIDSTATUS` states and names.
  - **Process start time:** `procfs_info.start_time`, or wherever it lives.
- [ ] **Step 2:** Run it on the device. Record the chosen RSS, VmSize and
  start-time sources in FINDINGS, with numbers that cross-check (for
  example RSS against `pidin mem` for the same pid). Commit.

### Task 2: Per-pid nodes, symlinks and `/proc/self`

**Files:**
- Modify: `src/linux_procfs.c`/`.h`, `src/linux_procfs_system.c` (the rows),
  `src/guest_path.c` (move the `readlink` fakes into procfs; `chdir`
  through symlinks), and `src/linux_syscall.c` (`execve` of a procfs
  symlink, `O_NOFOLLOW`, `lstat`).
- Also fold in the part 1 carry-overs here: `bind()` to an existing
  procfs path → `EADDRINUSE`; `rename` onto an existing procfs node →
  `EXDEV`.
- Test: `guest-tests/procfs-self.c` + fixture, added to
  `scripts/run-procfs-smoke.sh`.

**Interfaces:**
- Produces: `PROCFS_SYMLINK` node kind, and
  `int32_t linux_procfs_readlink(const char *guest_path, char *buffer, size_t size)`,
  now real for links.
- The table rows gain context: generators receive the pid and tid matched
  by `%p`/`%t` (the `procfs_index()` pattern).
- Produces: `int linux_procfs_symlink_target(const char *guest_path, char *out, size_t size)`,
  used by stat-follow, open, `chdir` and `execve`.

- [ ] **Step 1: Write the checks.**
  - `readlink("/proc/self")` == `getpid()` as text, and `thread-self` ==
    `<pid>/task/<gettid>`.
  - `lstat` gives `S_IFLNK`, and `stat` gives the directory.
  - `/proc` lists `self`, `thread-self` and `<pid>`, and doesn't list
    another tid.
  - `stat("/proc/<own tid>")` works for a second thread.
  - `readlink("/proc/self/exe")` == the fixture's own guest path.
  - `readlink("/proc/self/cwd")` follows `chdir`.
  - `open("/proc/self/exe", O_RDONLY|O_NOFOLLOW)` → `ELOOP`.
  - `execve("/proc/self/exe", ["x","again"])` re-runs the fixture.
  - `chdir("/proc/self")`, then `getcwd`, gives `/proc/<pid>`.
  - `bind` of an `AF_UNIX` socket to `/proc/version` → `EADDRINUSE`.
  - `rename("/tmp/x", "/proc/version")` → `EXDEV`.
  - Part 1's `readlink` regression check (procfs-basic 24) still passes.
- [ ] **Step 2:** RED on the part 1 core (`master` 1b801fd).
- [ ] **Step 3:** Implement it, then GREEN. Rerun the procfs, filesystem
  and process smokes. Commit.

### Task 3: `cmdline`, `environ`, `comm`, `status`, `stat`, `statm`, `oom_score_adj`, `task/`

**Files:**
- Modify: `src/linux_procfs.c` (a writable-node `write` op; open
  `O_WRONLY` allowed for writable rows), `src/linux_procfs_system.c` (the
  generators), `src/runtime.c` (record `arg_*`/`env_*`, `startstack`,
  `startcode`/`endcode`), `src/guest_process.c` (oom carry across `exec`),
  and `src/guest_thread.c` (an iterator over guest threads: tid, name,
  host thread id).
- Test: `guest-tests/procfs-self.c`, plus a check row in `procfs-basic`
  for the writable mode.

**Interfaces:**
- Produces, in `src/linuxemu.h`:
  - `void guest_thread_for_each(void (*visit)(int32_t tid, const char *name, pthread_t host, void *context), void *context);`
    It holds the registry lock only while copying.
  - `int guest_process_oom_adj(void);` and `void guest_process_set_oom_adj(int);`
  - `void guest_process_layout(uintptr_t *arg_start, uintptr_t *arg_end, uintptr_t *env_start, uintptr_t *env_end, uintptr_t *start_stack);`

- [ ] **Step 1: Write the checks.**
  - `cmdline` == `argv` joined by NUL. After the fixture overwrites
    `argv[0]` in place, `cmdline` shows the change.
  - `environ` contains a variable the fixture set before exec and no
    `LINUXEMU_`.
  - `comm` == `prctl(PR_GET_NAME)` + `\n`. Writing `"renamed\n"` makes
    `PR_GET_NAME` return `renamed`.
  - `status`:
    - keys in the pinned order;
    - `Pid`/`Tgid` == `getpid()`, `PPid` == `getppid()`;
    - `Threads` == 3 after starting 2 threads;
    - `Uid` is 4 × `getuid()`;
    - `NoNewPrivs` follows `prctl(PR_SET_NO_NEW_PRIVS)`;
    - `VmRSS` > 0 and grows after the fixture touches 4 MiB.
  - `stat`:
    - parses as 52 fields, with `(comm)` holding a space and `)`, written
      through `comm` first;
    - field 4 == `getppid()`, and field 20 == the thread count;
    - fields 14/15 grow after a 0.5 s busy loop;
    - field 22 (`starttime`) ≤ uptime ticks.
  - `statm`: 7 integers, and `resident` × page size ≈ `VmRSS`.
  - `oom_score_adj`:
    - reads `0\n`; writing `500` reads back `500\n`;
    - `1001` → `EINVAL`;
    - a fork child reads 500, and after `exec` it is still 500.
  - `task/` lists exactly the 3 guest tids, and `task/<tid>/comm` shows
    each thread's own name.
  - Opening `oom_score_adj` with `O_WRONLY` works. Opening `cmdline` with
    `O_WRONLY` gives `EACCES`.
- [ ] **Step 2:** RED, implement, GREEN, rerun the smokes, commit.

### Task 4: Exact `/proc/self/maps`

**Files:**
- Modify:
  - `src/guest_memory.c`: `struct runtime_mapping` gains `dev`, `inode`,
    `offset`, `shared`, `writable`, `readable` and a name. The name is an
    index into a per-registry string table; there's no malloc per mapping
    beyond the table. Load segments and brk join the same registry or are
    merged into the view, and `mprotect` splits keep the file identity.
  - `src/linux_syscall.c` `mmap2`/`mremap`/`mprotect`: pass the guest
    fd's identity and guest path. For a file mmap the path comes from the
    fd's path record via `guest_path_from_host`.
  - `src/elf_loader.c`: give the load segments their file identity.
  - `src/linux_procfs_system.c`: the `maps` generator.
- Test: `guest-tests/procfs-maps.c` + fixture.

**Interfaces:**
- Produces in `src/linuxemu.h`:
  ```c
  struct guest_mapping_view { uintptr_t start, end; unsigned perms; /* r=4 w=2 x=1 */
      int shared; uint64_t offset; uint32_t dev; uint64_t inode; char name[256]; };
  /* Calls visit for each guest mapping in address order, merged as
     Linux merges them; holds runtime_mapping_lock throughout. */
  void guest_memory_for_each_mapping(void (*visit)(const struct guest_mapping_view *, void *), void *context);
  ```
  `dev` is encoded as Linux `MAJOR:MINOR` from the host `st_dev`, as
  `linux_stat64_store` does.

- [ ] **Step 1: Write `guest-tests/procfs-maps.c`.**
  - **Exact lines.** The fixture makes mappings and compares the matching
    `maps` lines exactly:
    - an anonymous RW page (`rw-p 00000000 00:00 0`);
    - a 3-page `MAP_PRIVATE` read-only map of a temp file at offset 4096
      (perms `r--p`, offset `00001000`, dev:inode from `fstat`, path);
    - `mprotect` of its middle page to RW, giving three lines with
      offsets 1000, 2000 and 3000 and the same path;
    - `munmap` of the first page, leaving two lines;
    - a `MAP_SHARED` map (`rw-s`);
    - unlinking the temp file appends `(deleted)`.
  - **Labels.** The `[heap]` line spans `sbrk(0)`'s area after a 64 KiB
    `sbrk`. `[stack]` contains the address of a local variable. The
    fixture's own executable appears with `r-xp` and its path.
  - **Order and merging.** Lines are sorted with no overlaps. Two adjacent
    anonymous RW mappings made by separate `mmap` calls merge into one
    line.
  - **No host mappings.** No line falls outside
    `GUEST_MIN_ADDRESS..GUEST_MAX_ADDRESS`, and no line names a
    `linuxemu-core` path.
- [ ] **Step 2:** RED (`maps` is missing), implement, GREEN, rerun the
  smokes plus `run-dynamic-smoke.sh` and `run-jit-smoke.sh`, since the
  registry changes. Commit.

### Task 5: `/proc/self/fd`

**Files:**
- Modify: `src/linux_procfs.c` (an `fd/` directory listing from the guest
  fd table), `src/linux_procfs_system.c` (the `fd/N` link targets), and
  `src/guest_fd.c` (an iterator over guest numbers below the hidden base,
  with each one's object type).
- Test: `guest-tests/procfs-self.c`.

**Interfaces:**
- Produces: `void guest_fd_for_each_open(void (*visit)(int fd, enum guest_fd_type type /* 0 = native */, void *context), void *context);`.
  It uses `fcntl(F_GETFD)` probing below `guest_fd_hidden_base()`.

- [ ] **Step 1: Write the checks.**
  - The `fd/` listing equals the set of fds the fixture knows it has open:
    0–2, a file, a directory, a pipe pair, a socketpair, an eventfd, an
    epoll, a timerfd, a signalfd, an inotify, and a procfs fd.
  - No number ≥ the hidden base appears.
  - Each `readlink` matches the pinned target. For a pipe, the `[N]` ==
    `fstat().st_ino`.
  - `open("/proc/self/fd/<file fd>")` opens the same file: `st_ino`
    matches.
  - After `close`, the entry is gone.
- [ ] **Step 2:** RED, implement, GREEN, rerun the smokes, commit.

### Task 6: Part gate, Python and documentation

**Files:**
- Create: `guest-tests/procfs-python.py`, run by `run-procfs-smoke.sh`
  with the rootfs's python3. The test rootfs used by
  `run-python-smoke.sh` has it.
- Modify: `docs/compatibility.md` (the part 2 fields that are 0 or absent,
  thread-id caveats, `maps` caveats) and `docs/FINDINGS.md`.

- [ ] **Step 1: Write the Python self-inspection test** (the spec gate):
  - read and check `/proc/self/{status,stat,maps,cmdline,environ,fd}`
    against `os.getpid()`, `sys.argv`, `os.environ`, an `mmap` it made,
    and fds it opened;
  - `os.listdir('/proc')` contains its pid;
  - `os.readlink('/proc/self/exe')` == `sys.executable`'s real path.
- [ ] **Step 2:** Run the full regression with `ssh -tt`: every suite ok.
  The corpus must stay ≥ 10/11.
- [ ] **Step 3:** Run fastfetch again. Nothing should regress, and record
  whether anything new appears. Write the docs from the actual outputs and
  commit.

## Review Focus

1. **`maps` while other threads `mmap`.** Generation must hold the registry
   lock for one consistent snapshot and never deadlock with an
   `mmap`-heavy guest (Task 4; add a check that has a thread mapping and
   unmapping in a loop while the main thread reads `maps` 200 times).
2. **Long `cmdline`/`environ`, or a guest that unmapped its own argument
   area.** Reads must never fault the core. Use a guarded copy and return
   what can be read (Task 3; add a check with a 64 KiB `argv`).
3. **`fd/` during concurrent `open`/`close`.** The listing may miss or
   include an fd that's changing, but it must never show a hidden fd or
   crash (Task 5).
4. **`exec` of `/proc/self/exe` from a script interpreter.** The `exe` link
   names the interpreter, not the script (Task 2's check through
   busybox sh).
5. **A huge number of mappings.** A guest with more than 2000 mappings
   (the LuaJIT/JIT case) must make `maps` slower, never truncate it or
   fail (Task 4; add a check with 1500 separate mappings).
