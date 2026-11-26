# Phase 5, part 3: other processes and htop — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `/proc` lists every process the caller can read, native and
Linuxemu, and serves real per-process files for each. Other Linuxemu
processes show their Linux names, command lines and threads, without
Linuxemu's helper threads. `htop`, procps `ps`/`top` and fastfetch's
Terminal line work on the Passport.

**Architecture:**
- **A process source.** A new `src/linux_procfs_process.c` reads another
  QNX process through a hidden `/proc/<pid>/as` fd plus `devctl`, and the
  QNX `cmdline`, `exefile` and `vmstat` files. One entry is cached per
  procfs scope, so a whole guest call opens the target once. The same file
  scans the visible pids, recognises Linuxemu cores and turns their QNX
  argv into the guest argv.
- **`%p` widens.** `bind_lookup` accepts any readable pid. Unreadable pids
  are invisible: `ENOENT` everywhere, as with Linux `hidepid=invisible`.
  The `/proc` listing builds its pid entries straight from the scan, not
  through row expansion. The per-pid generators in
  `src/linux_procfs_system.c` hand off to `procfs_other_*` generators when
  `procfs_pid()` isn't self.
- **Thread names carry the comm.** Every guest thread sets its QNX thread
  name to its Linux comm. Helper threads take reserved names longer than
  15 characters, so readers can recognise them and skip them.
- **Carry-overs that must land first:** `readv` on procfs fds; directory
  seeking and rewinding; an O(n) directory walk; transient host fds kept
  out of the guest's fd range; and `maps` stat calls moved out from under
  the mapping lock.

**Tech Stack:** C (gnu99) with the BB10 SDK gcc on the Passport; C guest
fixtures; POSIX sh device scripts; tmux and htop from the installed rootfs.

**Spec:** `docs/superpowers/specs/2026-11-24-phase5-synthetic-procfs-design.md`
is the authority. The relevant sections are "Parts" → "3. Other processes +
`htop`"; Goals 4 and 8; "Linuxemu processes"; and "Calls settled after the
builder check", including "Thread ids". The part 1 and part 2 plans
(`docs/superpowers/plans/2026-11-24-phase5a-procfs-framework.md`,
`…-phase5b-procfs-self.md`) describe the framework as built, and their
pinned values still hold unless this plan overrides them. The device facts
are in `docs/FINDINGS.md`, sections "Phase 5 probe: what devuser can read"
and "Phase 5 part 2 probe".

## Global Constraints

- **Never consult the rootfs or QNX `/proc` content as guest content.** QNX
  `cmdline`, `exefile`, `vmstat` and `devctl` data are inputs to
  generation and are never served as they are. The rootfs's `/proc` and
  `/sys` directories are never touched.
- **Visibility follows permission.** A pid is listed and resolvable exactly
  when `open("/proc/<pid>/as", O_RDONLY)` succeeds for the caller. Others
  are skipped silently. The root view (everything readable) is expected to
  work but can't be verified. Say so in the docs, and don't claim it.
- **No fake data:**
  - A value Linuxemu can't measure is 0, or is left out, and is listed in
    `docs/compatibility.md` (Task 8).
  - No device-specific values in code. Linuxemu also runs on the Q20 and
    the Q5. Tests check formats, ranges and relations, never Passport
    numbers.
- **Proper errors, never fake success.** Each case returns the Linux errno
  pinned below.
- **Descriptor rules:**
  - A guest fd that `guest_fd_is_hidden()` reports gives `EBADF`.
  - New guest descriptors go through `guest_fd_admit()`.
  - A procfs fd costs exactly one descriptor, its shm backing.
  - Every emulator-owned host fd that procfs opens either lives at or
    above `guest_fd_hidden_base()`, or is opened and closed inside a
    transient window (Task 3).
  - The hidden-descriptor count of a process stays constant across any
    number of reads.
- **Allocation:** as in part 2. Buffers may `malloc`/`realloc`, and they
  are freed before the syscall returns or in the object's `release`.
- **Locks:**
  - The existing locks, plus exactly two new ones:
    - `transient_lock`, a rwlock in `src/guest_fd.c` (Task 3).
    - The visible-pid cache's mutex in `src/linux_procfs_process.c`
      (Task 5). It's a leaf: nothing else is taken while it's held.
  - Neither may be taken by the signalfd collector or the timerfd manager.
  - `runtime_mapping_lock` is never held across a syscall in
    `guest_memory_for_each_mapping` (Task 3).
- **Performance anti-goal:** an htop refresh (every 1.5 s) over about 20
  visible processes stays well under a second of CPU. Each unreadable pid
  costs at most one failed open per refresh.
- **Builds are warning-free** (`-Wall -Wextra -O2 -std=gnu99 -marm`). New
  `src/*.c` files are picked up by the `src/*.c` glob in
  `scripts/build-native-probes.sh`. New native probes get their own line
  there, like `phase5-self-probe`.
- **Tests:**
  - C fixtures exit with a distinct code per check (10, 11, …) and print
    `procfs-<name>: check N failed (errno E)` on stderr.
  - Every new test fails on the pre-phase core and passes on the new one.
    Before Task 2, save the device's `build/linuxemu` as
    `build/linuxemu-pre-phase5c`. The RED baseline is local `master`
    8d9702b.
  - New fixtures run from `scripts/run-procfs-smoke.sh`.
- **Device:**
  - The Passport is at `ssh -o HostName=<address> bb10`. DHCP moves it, so
    ask the user when it's unreachable. Never write the IP into the repo.
  - Run `sensors` first. Stop and tell the user if the battery is below
    20% and not charging.
  - The dev tree is `/accounts/1000/shared/misc/linuxemu-dev` (no git).
    Sync it with
    `tar -cf - src scripts guest-tests native-probes tests | ssh … 'cd DEV && tar -xf -'`,
    without `-tt`.
  - Build with `sh scripts/build-native-probes.sh`.
  - Build fixtures with
    `ALPINE_ROOT=build/fixture-rootfs sh scripts/build-guest-fixture.sh NAME`,
    and commit `guest-tests/fixtures/NAME-armhf`.
  - `run-full-regression.sh` needs `ssh -tt` and no device-side pipes. It
    takes over 10 minutes.
  - **Do not run `scripts/run-iopkt-stress.sh`.**
  - BerryCore `timeout` never fires. Fixtures carry their own `alarm(20)`
    watchdog.
  - The installed rootfs is `/accounts/1000/shared/misc/linuxemu/rootfs`.
    Never run the installer, because it wipes the rootfs. Gates run the
    dev core with `--linuxemu-exec` against that rootfs.
- **Commits:**
  - Work in worktree branch `phase5c-procfs-others`, one commit per task.
    Put device evidence in each message: fixture exit codes on the
    pre-phase and new cores.
  - End each message with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`
    and no `Claude-Session:` trailer.
  - Never stage `root-analysis/native-probe-results-20260922.md`,
    `native-probes/unix-rights-pressure.c` or
    `root-analysis/terminal-debug-20261014/`.

## Pinned values

| Item | Value |
|---|---|
| Visible pid | `open("/proc/<pid>/as", O_RDONLY)` succeeds. Self, self's guest tids and self's pid always count as visible |
| Invisible pid | every path under `/proc/<pid>` → `ENOENT` (never `EPERM`) |
| `/proc` listing | part 2's static entries + `self` + `thread-self` + one entry per visible pid, ascending. Built from one fresh scan; never per-row pid expansion |
| Scan cost | one host `readdir` of QNX `/proc` + one `as` open attempt per numeric entry. Readable fds are closed at once |
| Visible-pid cache | the last scan's pids + `CLOCK_MONOTONIC` time, process-wide. A listing always rescans and stores. `loadavg` and `stat` reuse a set less than 2 s old, else rescan |
| `d_type` | `DT_DIR` for directories, `DT_REG` for files, `DT_LNK` for symlinks (replaces `DT_UNKNOWN`) |
| Directory offsets | entry *k* (0-based) has `d_off` = *k* + 1. `lseek(dirfd, off, SEEK_SET)` puts the cursor at `off`. `SEEK_CUR` with 0 returns the cursor. Offset 0 also rebuilds the listing, for procfs and path directories alike. Any other whence or a negative offset → `EINVAL` |
| `readv` on a procfs fd | `EBADF`/`EISDIR` checks as `pread64`; refresh when the file position is 0; then native `readv` (no 64-byte cap) |
| Linuxemu core marker | `static const char linuxemu_core_marker[] __attribute__((section(".linuxemu.core"), used)) = "linuxemu-core-v1";` in `src/linuxemu.c`. A process is a Linuxemu process when its QNX `exefile` is an ELF with a section named `.linuxemu.core` that starts with that string. Results are cached by (`st_dev`, `st_ino`, `st_mtime`), 16 entries, round-robin |
| QNX argv → guest (Linuxemu) | `core --linuxemu-exec ROOT CWD HOSTEXE argv…` (argc ≥ 6): guest argv = argv[5…]; `exe` = HOSTEXE with ROOT stripped when HOSTEXE starts with ROOT + `/`, else `ENOENT`. Launcher form `core ELF args…`: guest argv = argv[1…]; `exe` → `ENOENT` (ROOT is unknown) |
| Native `cmdline` | QNX argv, NUL-separated, each with its NUL (as Linux) |
| Native `comm` | basename of the QNX `exefile`, cut to 15 bytes |
| Linuxemu `comm` | QNX name of the main thread (lowest live non-helper tid). If empty: basename of the guest argv[0]'s `exe`, cut to 15 bytes |
| Thread `comm` (others) | that thread's QNX name; the process `comm` when it's empty |
| Helper thread names | `linuxemu-internal-signalfd` (collector), `linuxemu-internal-timerfd` (manager). The prefix `LINUXEMU_INTERNAL_THREAD_PREFIX` = `"linuxemu-internal-"` (in `src/linuxemu.h`) marks a hidden thread. Any QNX name that starts with it is skipped in `task/`, `Threads:`, `num_threads` and the counts |
| Thread ids (others) | QNX tid *n* of pid *p* is shown as *p* + *n* − 1. `task/<p>` is tid 1. `/proc/<p+n−1>` does not resolve for other processes (only self's tids do, part 2) |
| Process state (others) | the main thread's QNX state through part 2's `state_letter` |
| Others: `stat` | pid, (comm), state, ppid = `info.parent`, pgrp = `info.pgrp`, session = `info.sid`, utime/stime = `info.utime/stime` ticks, priority 20, nice 0, num_threads (visible threads), starttime = `boot_ticks(info.start_time)`, vsize = MAPINFO total, rss = vmstat `map_size`. Everything else is 0, including the address fields (Linux also zeroes them for a process the reader can't ptrace) |
| Others: `task/<tid>/stat` | as `stat`, with the thread's state, `sutime` as utime and `start_time` |
| Others: `status` | part 2's key order and memory sources. Uid/Gid from `info.uid/euid/suid` and `gid/egid/sgid`. Groups empty. `Sig*` 0. `NoNewPrivs` 0. `Cpus_allowed` all CPUs. Name escaped as below |
| `status` Name escaping | Linux 5.15 `proc_task_name(…, true)`: `\n` → `\\n`, `\\` → `\\\\`, everything else raw. One writer is shared by self and others |
| Others: `statm` | as part 2's formula, from that process's sources |
| Others: `exe` | Linuxemu: the guest path above. Native: the QNX `exefile` path verbatim (a host path; documented) |
| Others: `maps`, `environ`, `fd/` (open/list), `cwd`, `fd/N` | `EACCES`. `stat` of `fd/` works (`S_IFDIR\|0500`) |
| Others: `oom_score_adj` | native: reads `0\n`; Linuxemu: `EACCES`. Writes and write-opens: `EACCES` |
| Others: `comm` writes | open for writing → `EACCES` |
| Per-pid node owner | `st_uid`/`st_gid` = the process's `euid`/`egid` (self: unchanged) |
| Bindings to another pid (inherited fds, `chdir`) | **live**: regenerated at offset 0 like any other file. When the pid or thread has gone, reads → `ESRCH`. A binding whose node no longer exists survives `exec` and reads `ESRCH`. This replaces part 2's snapshot and `any_number` read path |
| `loadavg` | `0.00 0.00 0.00 R/T L`. R = running visible threads (the caller counts as running). T = all visible threads (helpers excluded). L = the visible pid with the latest start time |
| `/proc/stat` | `procs_running` = R as above; `processes` and `procs_blocked` stay 0 |
| Transient window | `guest_fd_transient_begin/end` take `transient_lock` for reading. Fork (`linux_fork_process`) and `guest_fd_for_each_open` take it for writing. Nothing else is locked, and no guest fd iteration happens, inside a window |
| Performance | `procfs-bench`: average CPU per pass ≤ 250 ms with ≥ 20 visible pids (pass = list `/proc`; for each pid read `stat`, `statm`, `status`, `cmdline`, and `task/*/stat`). htop gate: htop's CPU over 60 s ≤ 12 s (0.3 s per refresh) |

---

### Task 1: Probe thread names, QNX argv and the scan

**Files:**
- Create: `native-probes/phase5-others-probe.c`, and build it in
  `scripts/build-native-probes.sh`.
- Modify: `docs/FINDINGS.md`, adding the section "Phase 5 part 3 probe".

**Interfaces:**
- Produces: `build/native-probes/phase5-others-probe`. Task 4's smoke uses
  its mode `--threads PID`, which prints one `tid=N name=<name>` line per
  QNX thread.

- [ ] **Step 1:** The probe checks:
  - **Thread names.** Name its own threads with `pthread_setname_np`,
    using one 15-byte name and one 26-byte name
    (`linuxemu-internal-signalfd`). Read them back from another process:
    `--threads PID`, run against the first instance. Try
    `devctl(DCMD_PROC_TIDSTATUS)` (if `debug_thread_t` has a name field)
    and `devctl(DCMD_PROC_THREADCTL)` with `_NTO_TCTL_NAME`. Print the
    working method, `_NTO_THREAD_NAME_MAX`, and whether naming another
    thread of the same process works.
  - **QNX `cmdline`.** Start a child with argv `x`, `a b`, `` (empty),
    `tab\there` and one 4 KiB argument. Print the bytes of
    `/proc/<child>/cmdline` as hex, plus its length limit if it truncates.
    Also print `exefile`'s format: a trailing NUL or newline?
  - **The scan.** Time the walk over QNX `/proc` that tries one `as` open
    per pid. Give the total entries, the readable count and the wall time.
  - **Tools.** Can devuser run `pidin -p <own pid> fds` and get one line
    per fd? Record it.
- [ ] **Step 2:** Run it on the device. Check
  `apk info -e procps-ng tmux htop` in the installed rootfs, through the
  dev core. Record everything in FINDINGS and commit.
  - **Stop and ask the user** in either of these cases:
    - another process's thread names can't be read;
    - `_NTO_THREAD_NAME_MAX` is below 26.

  The spec's helper-hiding design depends on both.

### Task 2: Directory and `readv` carry-overs

**Files:**
- Modify:
  - `src/linux_procfs.c`: `struct procfs_data` gains `size_t name_offset`
    and per-entry `d_type`. The listing block becomes `type byte + name +
    NUL` records. Add the seek op.
  - `src/guest_fd.c`: path directories get the same seek.
  - `src/linux_syscall.c`: `LINUX_NR_LSEEK`/`LINUX_NR_LLSEEK` route
    directory objects to the seek op; `LINUX_NR_READV` routes procfs fds
    before `typed_vector_io`; `linux_getdents64` writes `d_type`.
- Test: `guest-tests/procfs-basic.c` (new check rows).

**Interfaces:**
- Produces in `src/guest_fd.h`:
  - `int guest_fd_object_directory_seek(struct guest_fd_object *object, int64_t offset, int whence, int64_t *result);`
    It returns 0 or -1 with errno set.
- Produces in `src/linux_procfs.h`:
  - `int linux_procfs_directory_seek(struct guest_fd_object *object, int64_t offset, int whence, int64_t *result);`
  - `linux_procfs_directory_entry` gains an `unsigned char *type` out
    parameter. `guest_fd_object_directory_entry` gains it too; path
    directories report what `readdir` gave, or `DT_UNKNOWN`.

- [ ] **Step 1: Write the checks.**
  - `readv` of `/proc/self/status` into three 200-byte iovecs returns
    more than 64 bytes. Its bytes equal a `read` of the same length after
    `lseek(fd, 0, SEEK_SET)` (comparing only the `Name:`/`Pid:` lines,
    which are stable).
  - **Rewind.** `opendir("/proc/self/fd")`, then read it all, then open a
    new fd, then `rewinddir`, then read it all again. The new fd is in the
    second pass.
  - **`seekdir`/`telldir`.** Note `telldir` at the third entry, read to
    the end, `seekdir` back: the next name equals the third entry's name.
  - The same rewind check on a `/tmp` directory after creating a file
    (it may already pass; it stays as a regression check).
  - `d_type`: `/proc` gives `DT_LNK` for `self`, `DT_REG` for `stat`, and
    `DT_DIR` for the own pid entry.
  - `lseek(dirfd, 0, SEEK_END)` → `EINVAL`.
- [ ] **Step 2:** Confirm RED on `build/linuxemu-pre-phase5c`.
- [ ] **Step 3:** Implement it. The cursor walk keeps `name_offset`, so
  each entry costs O(1). `list_add`'s duplicate check stays, but only
  over the static rows (Task 5 takes pids out of it). Get GREEN, rerun the
  procfs and filesystem smokes, and commit.

### Task 3: Transient fds and the mapping-lock carry-over

**Files:**
- Modify:
  - `src/guest_fd.c`/`.h`: `transient_lock`. It is re-initialised in
    `guest_fd_after_fork`, and `guest_fd_for_each_open` takes it for
    writing.
  - `src/linux_syscall.c`: `linux_fork_process` holds it for writing
    around `fork()`.
  - `src/linux_procfs_system.c`: `open_own` uses `guest_fd_open_hidden`.
    `resident_pages` reads vmstat inside a window.
  - `src/guest_memory.c`: `guest_memory_for_each_mapping` copies the
    merged views and the host paths under the lock, then does the
    `(deleted)` `stat64` checks and calls `visit` after unlocking. It
    still does one `stat64` per distinct (dev, inode, path) per call.
- Test: `guest-tests/procfs-fd.c` (new check rows).

**Interfaces:**
- Produces in `src/guest_fd.h`:
  ```c
  void guest_fd_transient_begin(void);   /* read side */
  void guest_fd_transient_end(void);
  /* open(host_path, flags | O_CLOEXEC) inside a window, moved to the
     hidden range (guest_fd_hide): the hidden fd, or -1 with errno. */
  int guest_fd_open_hidden(const char *host_path, int flags);
  ```
- `guest_memory_for_each_mapping`'s signature and order are unchanged.

- [ ] **Step 1: Write the checks.**
  - **Stray fds.** A thread reads `/proc/self/status` and
    `/proc/self/stat` in a loop. Meanwhile the main thread lists
    `/proc/self/fd` 500 times, and every listing must equal the set the
    fixture knows is open. It also forks 50 children. Each child checks
    that every fd below the hidden base that is open by `fcntl(F_GETFD)`
    was open in the parent before the fork, then exits 0.
  - **`maps` under churn.** A thread maps and unmaps a temp file 2000
    times while the main thread reads `/proc/self/maps` 200 times. Every
    line parses and nothing hangs (alarm watchdog).
- [ ] **Step 2:** RED on the pre-phase core. The stray-fd check races, so
  record how many of 5 runs failed. Implement, then GREEN on 5 of 5 runs.
  Rerun the procfs, process, thread and JIT smokes, and commit.

### Task 4: QNX thread names carry the comm

**Files:**
- Modify:
  - `src/guest_thread.c`: `guest_thread_name_set` and
    `guest_thread_name_set_tid` also call `pthread_setname_np` on the
    host thread, outside `thread_registry_lock`. `guest_thread_start`
    names the new thread with its inherited name. The main thread gets
    named where `src/linuxemu.c` sets the initial name.
  - `src/linux_signalfd.c` `collector_main` and `src/linux_timerfd.c`
    `manager_main`: name themselves first thing, with the pinned names.
  - `src/linuxemu.h`: `LINUXEMU_INTERNAL_THREAD_PREFIX`.
  - `src/linuxemu.c`: the core marker.
- Test: `guest-tests/procfs-others.c` mode `names`, plus a step in
  `scripts/run-procfs-smoke.sh`.

**Interfaces:**
- Produces: the pinned names. Task 5 uses the prefix, and the marker
  section `.linuxemu.core`.

- [ ] **Step 1: Write the check.**
  - `procfs-others names` does the following, then sleeps up to 10 s
    waiting for stdin to close:
    - prints its pid;
    - names itself `procfs-main` through `prctl`;
    - starts a thread named `kid-worker` (musl's `pthread_setname_np`
      writes `task/<tid>/comm`) and one named `linuxemu-intern`
      (15 bytes; Review Focus 5);
    - creates a signalfd and arms a timerfd, which starts both helpers.
  - The smoke script runs `phase5-others-probe --threads <pid>` on it.
    The names are exactly `procfs-main`, `kid-worker`, `linuxemu-intern`,
    `linuxemu-internal-signalfd` and `linuxemu-internal-timerfd`.
  - `readelf -S build/linuxemu` lists `.linuxemu.core`.
- [ ] **Step 2:** RED (empty names), implement, GREEN. Rerun the signal,
  event and thread smokes, and commit.

### Task 5: Process source, listing and live bindings

**Files:**
- Create: `src/linux_procfs_process.c` and `src/linux_procfs_process.h`.
- Modify:
  - `src/linux_procfs.c`:
    - `bind_lookup` `%p` accepts visible pids, and `%t` takes the shown
      tids of other processes.
    - `expand` `%t` for others goes through `procfs_process_threads`.
      `%d` for others never expands.
    - The `/proc` listing takes its pids from `procfs_visible_pids`.
    - `fill_stat` takes the owner from the process.
    - Live bindings: drop the `foreign_path` snapshot branches in
      `procfs_read`, `linux_procfs_refresh` and `attach_object`. A
      regenerate `ENOENT` on a `/proc/<n>/…` path → `ESRCH`. Keep
      `any_number` only for `procfs_restore` of a vanished node.
    - `linux_procfs_open`, `linux_procfs_stat` and `linux_procfs_list`
      each run under one outer scope.
    - Export `self_pid` as `procfs_self_pid`.
  - `src/linux_procfs_system.c`: `procfs_scope_leave` releases the cached
    process when the outermost scope ends.
- Test: `guest-tests/procfs-others.c` + fixture.

**Interfaces:**
- Produces in `src/linux_procfs_process.h`:
  ```c
  struct procfs_process {
      int32_t pid;
      int as_fd;              /* hidden (guest_fd_open_hidden) */
      int linuxemu;           /* -1 not yet known, 0, 1 */
      debug_process_t info;   /* DCMD_PROC_INFO at get time */
  };
  /* Inside a scope only: the cached process for pid, opened on first use
     (one entry; another pid replaces it).  0, -ENOENT (unreadable or gone). */
  int procfs_process_get(int32_t pid, struct procfs_process **out);
  int procfs_process_is_linuxemu(struct procfs_process *p);
  /* Live threads in QNX tid order, helpers skipped; name "" if unset.
     Returns the count visited, or -errno. */
  int procfs_process_threads(struct procfs_process *p,
      void (*visit)(const debug_thread_t *thread, const char *name, void *context),
      void *context);
  /* One thread by QNX tid (helpers count as absent): 0 or -ESRCH. */
  int procfs_process_thread(struct procfs_process *p, int qnx_tid,
      debug_thread_t *out, char name[32]);
  /* Guest (Linuxemu) or QNX (native) argv, NUL-separated, into argv;
     exe gets the pinned exe text, "" when it is ENOENT.  0 / -errno. */
  int procfs_process_argv(struct procfs_process *p, struct procfs_buffer *argv,
      char *exe, size_t exe_size);
  int procfs_process_comm(struct procfs_process *p, char comm[16]);
  uint64_t procfs_process_vm_bytes(int as_fd);        /* MAPINFO total, 0 */
  uint64_t procfs_process_resident_pages(int32_t pid); /* vmstat map_size, 0 */
  /* Visible pids ascending, malloc'd; fresh = 1 always rescans.  0 / -errno. */
  int procfs_visible_pids(int32_t **pids, size_t *count, int fresh);
  int32_t procfs_shown_tid(int32_t pid, int qnx_tid);   /* pid + n - 1 */
  int procfs_qnx_tid(int32_t pid, int32_t shown);      /* n, or 0 if out of range */
  ```
  Self's `mapped_bytes`/`resident_pages` in `linux_procfs_system.c` are
  replaced by the last two memory functions.
- Produces in `src/linux_procfs.h`: `int32_t procfs_self_pid(void);` and
  `int procfs_is_other(void);` (`procfs_pid() != procfs_self_pid()`).

- [ ] **Step 1: Write `guest-tests/procfs-others.c`, default mode.**
  - **Setup.** Fork a child that execs `/proc/self/exe` with argv
    `procfs-others`, `child`, `a b`, ``, so it runs as a separate Linuxemu
    process. Wait until `/proc/<child>/comm` shows its `prctl` name
    `kid-renamed`.
  - **Listing:**
    - `/proc` lists self, the child and `getppid()` (the native smoke
      shell). Every listed number `stat`s as a directory.
    - Unless `geteuid() == 0`, `1` isn't listed, and `stat("/proc/1")` →
      `ENOENT`.
  - **Ownership.** `stat("/proc/<child>")` has `st_uid == geteuid()`, and
    `stat("/proc/<child>/fd")` is `S_IFDIR|0500`.
  - **Live inherited fds.** The parent opens `/proc/<self>/stat` and
    forks. The child reads it at offset 0 (field 1 == the parent's pid),
    and `chdir("/proc/<parent>")` works (the part 2 carry-over). An fd on
    the parent's `oom_score_adj`, opened `O_WRONLY` before the fork, gives
    `EACCES` on write in the child.
  - **Exit.** After `kill`+`waitpid` of the exec'd child:
    `stat("/proc/<child>")` → `ENOENT`, and a read at offset 0 of an fd on
    `/proc/<child>/stat` opened earlier → `ESRCH`.
  - **Rewind.** `rewinddir` on an open `/proc` stream after forking a new
    child lists that child.
- [ ] **Step 2:** RED, then implement:
  - **Scan.** Inside one transient window: `opendir("/proc")`, then for
    each numeric name one `open` of `as`, closed at once on success, then
    `closedir`.
  - **`procfs_process_get`:** `guest_fd_open_hidden` of `as`, then
    `DCMD_PROC_INFO`.
  - **Linuxemu detection:** read `exefile` in a window, `stat64` it, look
    up the cache, and on a miss read the ELF section headers.
  - Get GREEN. Rerun the procfs, process and filesystem smokes, and
    commit.

### Task 6: Per-process files of other processes

**Files:**
- Modify:
  - `src/linux_procfs_system.c`: each per-pid generator (`cmdline`,
    `comm`, `exe`, `cwd`, `environ`, `maps`, `fd/N`, `oom_score_adj`,
    `status`, `stat`, `statm`) begins with
    `if (procfs_is_other()) return procfs_other_<x>(b);`. Writes and
    write-opens of others → `EACCES`. The `status` Name writer is shared.
  - `src/linux_procfs.c`: opening the `fd/` directory of another pid →
    `EACCES`.
  - `src/linux_procfs_process.c`: the `procfs_other_*` generators.
- Test: `guest-tests/procfs-others.c`.

**Interfaces:**
- Consumes: Task 5's `procfs_process_*`. Produces nothing new outside
  these files.

- [ ] **Step 1: Write the checks** (the child is the Task 5 exec'd child,
  which has started `kid-worker`, a signalfd and a timerfd):
  - `cmdline` == `procfs-others\0child\0a b\0\0`.
  - `comm` == `kid-renamed\n`. `readlink exe` == the fixture's guest path.
  - **`task/`** lists exactly 2 entries: `<child>`, and one more tid in
    `<child>+1 … <child>+63`. One `task/<tid>/comm` is `kid-worker\n`.
    `status` `Threads:` is 2, and `stat` field 20 is 2.
  - **`status`:**
    - `Pid`/`Tgid` == child;
    - `PPid` == `getpid()`;
    - `Uid` == 4 × `geteuid()`;
    - `State` is one of `R S T Z`;
    - `VmRSS` > 0.
  - **`stat`:**
    - 52 fields, with `(kid-renamed)`;
    - field 4 == `getpid()`;
    - fields 14+15 grow after the child busy-loops 0.5 s (it does so on
      `SIGUSR1`);
    - field 22 ≤ uptime ticks.
  - **`statm`:** 7 integers, and `resident` ≥ 1.
  - **`EACCES`:**
    - `open` of `maps` and `environ`;
    - `opendir` of `fd`;
    - `readlink` of `cwd`;
    - `open` of `oom_score_adj` and `comm` with `O_WRONLY`;
    - `read` of `oom_score_adj` (Linuxemu child).
  - **Native parent (`getppid()`):**
    - `comm` is non-empty, has no `/`, and is at most 15 bytes;
    - `stat` field 2 == `(comm)`;
    - `cmdline` is non-empty;
    - `readlink exe` starts with `/`;
    - the first `task/` entry == the ppid;
    - `oom_score_adj` == `0\n`.
  - **Near-prefix name.** A third thread in the child, named
    `linuxemu-intern` on `SIGHUP`, appears in `task/`, and `Threads:`
    becomes 3 (Review Focus 5).
  - **Exec.** The child, on `SIGUSR2`, execs `/bin/sleep 30`. Then `comm`
    == `sleep\n` and `cmdline` == `sleep\0` `30\0`.
  - **Long argv.** A second child exec'd with one 4 KiB argument: `cmdline`
    equals it, or matches the truncation Task 1 recorded (then documented).
  - **Exiting mid-read.** A child that exits 50 times in a fork loop while
    the parent reads its `stat`/`status`/`task/` gets only full files,
    `ENOENT` or `ESRCH`, and never a crash or a short garbage line.
- [ ] **Step 2:** RED, implement, GREEN. Rerun the procfs smoke, and the
  Python gate (self output unchanged). Commit.

### Task 7: `loadavg`, `procs_running`, and the cost

**Files:**
- Modify: `src/linux_procfs_system.c` (`generate_loadavg`,
  `generate_stat`) and `src/linux_procfs_process.c` (the counting).
- Create: `guest-tests/procfs-bench.c` + fixture, run by
  `run-procfs-smoke.sh`.
- Test: `guest-tests/procfs-system.c` (its `loadavg` check is updated).

**Interfaces:**
- Produces:
  `int procfs_thread_counts(unsigned *running, unsigned *total, int32_t *last_pid);`
  It uses `procfs_visible_pids(…, 0)`; 0 / -errno.

- [ ] **Step 1: Write the checks.**
  - **`loadavg`** matches `^0\.00 0\.00 0\.00 [0-9]+/[0-9]+ [0-9]+\n$`,
    with 1 ≤ R ≤ T and T ≥ the number of pids `/proc` lists. L is a listed
    pid.
  - **`/proc/stat`:** `procs_running` ≥ 1, and it is at most T.
  - **`procfs-bench`:**
    - fork 20 sleeping children;
    - run 10 passes (pinned definition) and measure
      `CLOCK_PROCESS_CPUTIME_ID` per pass;
    - print the visible pid count, plus the average and worst pass in ms;
    - exit 10 when the average is above 250 ms or fewer than 20 pids are
      visible.
  - **Root-scale shape.** The same bench with 60 children: the average
    per pid may grow by at most 1.5× over the 20-child run, so the cost
    stays O(n).
- [ ] **Step 2:** RED (`1/1`), implement, GREEN. If the bench fails, look
  first at the open count per file (one `as` open per guest call). Only
  then consider caching beyond the scope. Any cache must be keyed by
  (pid, `start_time`) and must never serve values older than the current
  call. Commit with the bench numbers.

### Task 8: Part gate: htop, procps, fastfetch, regression, docs

**Files:**
- Create:
  - `scripts/run-htop-gate.sh`, run by hand and not part of the full
    regression;
  - `scripts/pinned-apks.sh`: shared install and restore functions, taken
    out of `run-procfs-smoke.sh`'s Python block, which now sources it;
  - `docs/procps-runtime-apks.sha256`, if procps is needed.
- Modify: `scripts/run-procfs-smoke.sh`, `docs/compatibility.md`,
  `docs/FINDINGS.md`.

- [ ] **Step 1: procps source.** If Task 1 found `procps-ng` in the
  installed rootfs, use it. Otherwise:
  - download `procps-ng` and its missing dependencies from the Alpine
    3.24 armhf main index into
    `artifacts/procps-ng-<ver>-alpine-3.24-armhf/`;
  - write their sha256s to `docs/procps-runtime-apks.sha256`;
  - the gate installs them as the virtual package `.linuxemu-procps-gate`
    with the same `apk add --no-network --no-chown --allow-untrusted`
    call, and restores the world file and package list on exit, as the
    Python gate does.

  The procfs smoke's Python gate must still pass 10/10 after the
  `pinned-apks.sh` extraction.
- [ ] **Step 2: `run-htop-gate.sh`.** Before running it, the user opens
  Term49 on the device. The script runs htop in a detached tmux session,
  with the dev core, `--linuxemu-exec` and the installed rootfs:
  - **Start.** Create a 120×40 session running
    `sh -c 'echo $$ >/tmp/htop.pid; exec htop'`. Also start a guest busy
    loop.
  - **Capture.** Run `tmux capture-pane -p` at 5 s and at 65 s.
  - **Checks:**
    - one meter line per CPU (`0[` … `<num_cpu−1>[`) in both captures,
      with one at ≥ 90%;
    - the `Mem[` used value is within 5% of `free -m` used, taken at the
      same moment;
    - the rows include `htop`, the busy `sh`, `sshd`, and `Term49` and
      `mksh` when running;
    - every row's USER is devuser (its name or uid);
    - the htop fd count from `pidin -p <pid> fds` is equal at 5 s and 65 s;
    - htop's utime+stime (`phase5-self-probe <pid>`) grows by ≤ 12 s over
      the 60 s;
    - htop is alive at 65 s.
  - **SYSTRACE pass.** Run it once with `LINUXEMU_SYSTRACE=1` and list
    every `/proc` path that returned `ENOENT`/`EACCES`. Add only the
    files a gate tool shows as broken without them, each with its fields
    documented (the spec allows this).
- [ ] **Step 3: procps and busybox.** Over ssh, run procps `ps aux`,
  `top -bn1`, `free` and `uptime`, then busybox `ps` and `top -bn1`. Each
  lists the same visible processes with sensible PID, USER, %CPU, %MEM,
  VSZ, RSS, STAT, START, TIME and COMMAND. Note every wrong or missing
  field for the docs.
- [ ] **Step 4: fastfetch.** Run `fastfetch --pipe --show-errors -l none`
  over ssh: the Terminal line names the process found by walking parents
  (record what it shows). Ask the user to run it once in Term49 and report
  the Terminal line (expected `Term49`). Nothing else may regress against
  the part 2 output. If the phone is charging, also record Battery's
  `[Charging]` (carry-over).
- [ ] **Step 5:** Run the full regression with `ssh -tt`. Every suite must
  be ok, and the corpus must stay ≥ 10/11.
- [ ] **Step 6: Docs.**
  - `docs/compatibility.md`:
    - visibility and the unverified root view;
    - unreadable pids give `ENOENT`;
    - the zero fields of other processes;
    - native `exe` is a host path;
    - foreign thread ids differ from their `gettid`;
    - foreign tids don't resolve as `/proc/<tid>`;
    - pre-phase cores show as native;
    - launcher-form `exe` gives `ENOENT`;
    - `loadavg` counts may be up to 2 s old;
    - a concurrent `fork` may inherit one hidden fd until its `exec`;
    - a concurrent guest `open` during a transient window may get a
      higher number;
    - each tool's wrong fields.
  - `docs/FINDINGS.md`: the gate outputs.
  - Commit.

**Deferred explicitly** (not in this part):
- the `F_SETFD` `!= 0` checks in `linux_socket`/`inotify`/`epoll`/
  `eventfd`/`syscall`;
- rootfs symlinks to `/dev/null` or a pty;
- the guest-stack depth of the resolver/mmap path.

Task 5 fixes the part 2 carry-overs "cwd `/proc/<parent>`" and
"task/<tid> fd closed at exec" (live and stale bindings).

## Review Focus

1. **A process that exits or execs between listing and reading.** Every
   file is whole, `ENOENT` or `ESRCH`. A native process that execs another
   binary changes its `comm`, because the detection cache is keyed by file
   identity and not by pid. (Task 6: the exit-loop and `SIGUSR2`-exec
   checks.)
2. **Root scale (about 250 readable pids).** The listing, the bench and
   htop stay linear. No per-row pid expansion, no O(n²) cursor or
   duplicate check. (Task 7: the 60-child shape check.)
3. **Guest argv that QNX may not carry faithfully** (spaces, empty
   strings, tabs, a 4 KiB argument). Exact, or a truncation that is
   documented. (Task 6: the long-argv check, and Task 1's record.)
4. **`fork`/`exec` racing a procfs read in another thread.** No stray
   guest fd in a child, no fd/ entry that the guest didn't open, and no
   deadlock with `transient_lock`. (Task 3: the stray-fd check, 5 runs.)
5. **Helper threads started after a reader begins, and a guest comm that
   starts with `linuxemu-`.** A 15-byte guest comm can't reach the
   18-byte prefix plus a suffix, so it is never hidden. The helpers are
   never counted. (Task 4's `linuxemu-intern` thread in the probe output;
   Task 6's near-prefix check in `task/`.)
