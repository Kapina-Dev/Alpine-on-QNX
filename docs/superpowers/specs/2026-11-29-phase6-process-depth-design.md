# Phase 6: process and synchronization depth — design

Status: design, 2026-11-29. Roadmap section: `docs/capability-roadmap.md`,
"Phase 6: process and synchronization depth". Phases 0–5 are done and
released (v0.1.8).

## Intent

Phase 6 makes Linuxemu's processes look like Linux processes to the
programs that inspect them, and makes processes able to synchronise with
each other. It serves both goals the roadmap names:

- **Linux apps:** pids that mean one process everywhere (pid files,
  `kill` across windows, htop and ps agreeing), sessions and process
  groups, `waitid`, and interval timers that survive `execve`.
- **The Android track:** this phase holds its first hard blockers. The
  Phase 4 Android gate stops before `main()`: Android 6.0's 32-bit bionic
  keeps only 16 bits of a mutex owner's thread id, Linuxemu's thread ids
  are QNX-pid sized, so a thread doesn't recognise its own recursive lock
  and liblog waits forever (`docs/FINDINGS.md`, Phase 4 part 4 gate).
  Android also needs futexes shared across `fork`, per-app user ids and a
  zygote-style fork pattern.

The roadmap says to find out early whether QNX can support futexes shared
between processes, because the Android track is blocked if it can't. So
part 1 starts with a device probe of that and of the pid table's building
blocks, before any implementation.

## What exists today (2026-11-29)

- **Pids are QNX's own** (`getpid` → e.g. 39047406). Guest thread ids are
  the QNX pid masked to 30 bits, then a per-process counter
  (`src/guest_thread.c`, `initial_guest_tid`/`allocate_guest_tid`).
  `/proc/sys/kernel/pid_max` says 2147483647.
- **Futexes are per process** (`src/linux_futex.c`): one waiter list per
  process, keyed by virtual address. A wake from another process sharing
  the memory never reaches a waiter; it sleeps until its timeout or
  forever, silently.
- **`/proc` lists** every process whose QNX `/proc/<pid>/as` the caller
  can open: devuser's own processes, native ones included (Term49, sshd,
  shells), with start times from `DCMD_PROC_INFO`. Other users' processes
  are invisible (Phase 5 part 3).
- **QNX facts already probed** (`docs/FINDINGS.md`, 2026-11-19): an
  ordinary user can `shm_open`, map `MAP_SHARED` and share the memory
  across `fork` and over `SCM_RIGHTS`; process-shared pthread mutexes and
  condition variables work across `fork`; there are no robust mutexes, and
  a process-shared mutex whose owner exits stays locked.
- `vfork`-style `clone(CLONE_VM|CLONE_VFORK|SIGCHLD)` is already accepted
  (as a fork). No `set_robust_list`, `waitid`, sessions beyond what QNX
  gives directly, or guest credentials.

## Decisions made with the user (2026-11-29)

1. **Device-wide pids, WSL1-style.** One small-number pid space shared by
   every Linuxemu process of the user, in every window, not one numbering
   per launch. A pid means one process everywhere.
2. **Native QNX processes keep appearing in `/proc`,** with small numbers
   from the same table (unlike WSL1, which hid Windows processes). This
   keeps Phase 5 part 3's htop view.
3. **The table lives in a named shared-memory object in `/dev/shmem`**
   that every core maps (approach A below), not a broker process and not a
   memory-mapped disk file.
4. **Four parts, in this order:** (1) probe and device-wide pids,
   (2) shared futexes, (3) guest user and group ids, (4) the rest.

## Goals

**Part 1 — probe and device-wide pids** (designed in detail here):

- A device probe that answers, with measured output, whether QNX can
  support each building block below. Its results go to `docs/FINDINGS.md`
  and may change parts 1 and 2 before they're built.
- Every Linux process and thread a guest can name has a small id
  (2..32767), unique across all of the user's Linuxemu processes at any
  moment, stable for the process's life, and kept across `execve`.
- Translation everywhere a pid or tid crosses the guest boundary:
  `getpid`, `gettid`, `getppid`, `set_tid_address`/clear-child-tid,
  `fork`/`clone` return values, `kill`, `tkill`, `tgkill`,
  `rt_sigqueueinfo`, `wait4` (argument, return and status pid), signal
  info `si_pid`, `SO_PEERCRED`/`SCM_CREDENTIALS`, `F_SETOWN`/`F_GETOWN`,
  `sched_*`/`prlimit64`/`getpriority` pid arguments, process-group and
  session ids (see "The pid table"), the netlink port id
  where it is a pid, `/proc` (directory names, `self`, `thread-self`,
  `task/`, and pid fields inside `stat`, `status`, etc.), and
  `/proc/sys/kernel/pid_max` (32768).
- Native QNX processes visible in `/proc` get ids from the same table on
  first sight, so htop shows one consistent list.
- **Guest pid 1 is QNX's pid 1** (`procnto`, the process manager), which
  is what QNX re-parents orphans to. So a guest whose parent died sees
  `getppid() == 1`, as on Linux, and `/proc/1` is the process manager.
  (Designer's call; see Approaches.)

**Parts 2–4** (goals only; each part gets its own detailed design once the
part 1 probe has run):

- **Part 2, shared futexes:** `FUTEX_WAIT`/`WAKE` (and the bitset and
  requeue forms) on `MAP_SHARED` memory work between processes, through
  whichever wake mechanism the probe picks; `set_robust_list` and robust
  futex lists, including `FUTEX_OWNER_DIED` for a dead owner; `vfork`
  correct enough for bionic's `posix_spawn` and `system()`. If the probe
  shows QNX can't do shared futexes correctly, part 2 instead returns a
  documented Linux error for shared futex operations, as the roadmap
  requires, and the Android track records that it is blocked.
- **Part 3, guest user and group ids:** per-process guest
  `setresuid`/`setresgid`/`setgroups` kept consistently across `fork` and
  `execve`, and a documented store for guest file owners and modes (every
  file is really owned by devuser), seen by the permission checks Android
  relies on.
- **Part 4, the rest:** sessions, process groups and controlling-terminal
  behaviour; `waitid` and the remaining `clone` forms; `ITIMER_REAL` and
  the parent-death signal kept across `execve` (Phase 2 carry-overs);
  remaining signal-restart cases; and a zygote-style fork stress (a parent
  with about 30 threads, many mappings and open fds forks 100 children in
  a row, with no fd or mapping leaks).

## Non-goals

- A per-launch (container-style) pid namespace. It can be added on top
  later if Android `init` needs pid 1 of its own.
- Giving Android `init` pid 1 now. Whether it needs it is unknown; pid 1
  is QNX's process manager.
- Persisting pids across a reboot. The table lives in RAM and starts empty
  after each boot.
- Showing other users' processes. Visibility stays as Phase 5 part 3 has
  it (ordinary user: own processes only).
- Changing how native QNX processes behave. They only get a guest-visible
  number.
- Fixing Node.js. Its start-up crash is in V8's memory setup (`madvise`,
  `mremap`), not in process handling.
- A pid table shared between different users.

## Anti-goals (failure even if it "works")

- Two live processes or threads holding the same guest id at the same
  time.
- A guest seeing its own pid or tid change during its life, including
  across `execve`.
- A crash or `kill -9` of one guest, at any instant, leaving the table
  unusable or wrong for other windows. Every core is a writer, and QNX
  leaves a dead owner's lock locked, so the table must never depend on a
  lock that a dying process could hold.
- Tests touching the user's real table. Tests use their own table name.
- A noticeable slowdown of `fork`, `execve` or the regression suites.
  `getpid`/`gettid` should cost no more than today in the common case.
- Pids reused so fast that a stale pid file hits a fresh process within
  seconds. Ids are handed out cyclically, as Linux does.

## Constraints

- **No kernel component and no daemon.** Linuxemu runs as the ordinary
  user (roadmap root policy). The table is ordinary shared memory that
  every core maps.
- **No locks a dying process could hold.** Updates are single atomic
  operations (ARMv7 `ldrex`/`strex`, GCC `__atomic`/`__sync` builtins)
  on slots in the shared object.
- **Liveness and identity.** A slot is reclaimed only when its QNX process
  is gone, or the QNX pid now belongs to a different process. "Different"
  is judged by the start time from `DCMD_PROC_INFO`, readable for the
  user's own processes. For pids the user can't read (e.g. another user's
  sender in `si_pid`), only "is gone" (`kill(pid, 0)` → `ESRCH`) applies;
  the probe should look for a better identity token.
- **Start time moves on `execve`** (probe, 2026-11-29: the QNX pid stays,
  `start_time` moves 18–35 ms). Decided with the user: the process
  re-stamps its own slot. Before exec it marks the slot "exec in
  progress" and passes its guest id to the new image in a hidden,
  carried `LINUXEMU_GUEST_` variable; the new image checks the slot still
  holds its QNX pid, records the new start time and clears the mark; a
  failed exec clears the mark. While the mark is set, the slot is
  reclaimed only if the process is gone, never on a start-time mismatch.
  QNX pids wrap after roughly 270,000 forks (probe estimate), so the
  start-time check stays.
- **QNX pids are large and can use the top bits.** Guest ids stay within
  2..32767; Linux reserves a robust futex word's top two bits.
- **Versioned object name.** The dev core and the installed core can run
  at the same time with different table layouts. The object name carries
  the user id and a layout version, so two layouts never share one object
  (they'd then show different pids for the same process; documented).
- **Hidden descriptors.** Mapping the object must not cost a guest-visible
  descriptor. Close the fd after mapping, or keep it in the hidden range.
- **Device facts.** QNX 8.0.0 on the Passport. `/tmp` is `/dev/shmem`,
  which refuses directories; named shm objects work there.

## Approaches

The user picked device-wide pids over per-launch numbering, then the
storage for the table:

- **A. Named shared-memory object in `/dev/shmem`** — *picked.* Each core
  opens and maps one object per user. A `fork` or lookup is a few memory
  operations. It clears at reboot. Every core writes it, so it needs
  atomic slot updates and liveness cleanup.
- **B. A broker process owning the table**, reached over a socket (like
  WSL1's single owner). Rejected: it needs starting and restarting, its
  death breaks every window, every `fork` waits on a round trip, and it is
  a second program to ship. Its one benefit, a single writer, comes from
  atomic updates in A anyway.
- **C. A memory-mapped file on disk.** Rejected: stale after a reboot, and
  QNX file mappings have twice returned wrong pages (FINDINGS 2026-11-21
  and the Phase 4 part 4 gate).

Per-launch numbering was the alternative to device-wide. It is simpler and
isolates windows, but pids then collide between windows, cross-window
`kill` and pid files break, and htop's full process list would have to go.

Pid 1: reserving 1 as a placeholder, as WSL1's own `init` did, was the
alternative. Mapping it to QNX's `procnto` (designer's call) makes orphan
re-parenting come out right for free.

## How part 1 gets built (decided)

### The probe (part 1, first task)

A native probe in `native-probes/`, built by
`scripts/build-native-probes.sh`, run as devuser on the Passport. It
measures:

1. **Shared object across unrelated processes.** Create a named object in
   `/dev/shmem`, map it in two processes started independently (two ssh
   sessions, not parent and child), and check that `ldrex`/`strex`
   compare-and-swap is coherent between them under contention (both
   processes, all 4 CPUs). Check that the object outlives its creator and
   who can open it (mode bits honoured for another uid, if testable).
2. **Liveness and identity.** For own processes, `DCMD_PROC_INFO` start
   time cost per lookup; `kill(pid, 0)` results for gone, own and other
   users' pids; how quickly QNX reuses a pid; any identity token readable
   for another user's pid.
3. **Cross-process wake candidates** for part 2, each across `fork` and
   between unrelated processes, on `MAP_SHARED` memory: a process-shared
   semaphore or condition variable placed in a hidden shared area;
   QNX pulses or messages to the waiting process; and any QNX kernel
   primitive keyed by the physical address of shared memory. For each:
   does it work, wake latency, behaviour when the waiter or waker dies
   mid-wait, and cost per wait/wake.
4. **Thread ids.** What QNX tids look like in a process with many
   threads, to confirm the guest tid must be fully synthetic.

The probe's verdicts go into `docs/FINDINGS.md`. If a building block
fails (e.g. CAS isn't coherent between unrelated processes), part 1 stops
and the design is revised with the user before building on it.

### The pid table

- One object per user and layout version, created on first use by any
  core, mapped by every core at start-up and re-mapped after `execve`.
  Its name can be overridden by an environment variable, which every test
  harness sets to a per-run name and removes afterwards.
- Fixed slots for ids 2..32767 (id 1 is QNX pid 1 by definition). A slot
  holds the QNX pid, the QNX tid for a thread (or a process marker), the
  start time used as identity, and a state word changed only by atomic
  compare-and-swap. A reverse index from QNX (pid, tid) to guest id is
  kept in the same object, also lock-free, so translation works both ways
  without scanning.
- **Get-or-create is idempotent,** keyed by the QNX identity. After
  `fork`, parent and child may race to register the child; both get the
  same id. Ids are handed out cyclically from a shared next-id counter.
- **Reclaiming:** a slot whose process is gone (or whose QNX pid now has a
  different start time) can be reclaimed by any core that finds it while
  allocating. A half-finished claim left by a process that died
  mid-update must be recognisable and recoverable by others.
- Each process caches its own pid and its threads' tids, so `getpid` and
  `gettid` stay as cheap as now. The cache is refreshed in the child after
  `fork`.
- **A thread's guest tid lives as long as the thread,** and is freed on
  thread exit (and reclaimed by liveness if the process dies). The main
  thread's tid equals the process's pid, as on Linux.
- **Table full:** `fork`/`clone` fail `EAGAIN`, as Linux does at
  `pid_max`.
- **Process-group and session ids are translated in part 1** (designer's
  call, after the builder check). A pgid or sid is a QNX pid, so the same
  table maps it. Part 1 converts `getpgid`, `setpgid`, `getpgrp`,
  `getsid`, `setsid`, `TIOCGPGRP`/`TIOCSPGRP` (`tcsetpgrp`), `TIOCGSID`,
  `kill`/`wait4` with a negative (group) argument, and the pgrp/session
  fields in `/proc`. Without this, bash job control breaks as soon as
  `fork` returns small pids (`setpgid(child, child)`, `tcsetpgrp(fd,
  child)`), which the full-regression gate forbids. Part 4 still owns new
  session and process-group behaviour; part 1 only translates what QNX
  already does.
- **`tkill`/`tgkill` to a thread of another process stay `ESRCH`** in
  part 1, as today (designer's call). Part 1 translates the ids and keeps
  same-process delivery working. Real delivery to another core's thread
  needs that core's pending-signal bookkeeping and is part 4 work.
- **`/proc/1` stays absent for the ordinary user** (designer's call).
  `procnto` is root's, and Phase 5 part 3 hides other users' processes,
  which is what Linux's `hidepid=invisible` does to `/proc/1` too. An
  orphan's `getppid()` is still 1 and its `stat`/`status` say ppid 1;
  `ps` shows the parent pid without a row for it, as on Linux with
  `hidepid`. Documented in `docs/compatibility.md` when part 1 lands.
- **Native QNX processes** get ids lazily, when `/proc` lists them or they
  appear as a signal sender or socket peer. Their threads get tids the
  same way when `task/` is listed.
- **A pid the table doesn't know** (e.g. a guest passes a raw number to
  `kill`) is treated like a nonexistent Linux pid: `ESRCH`.

### Gate for part 1

- The Phase 4 Android dynamic gate reaches `main()` (today it stops at the
  liblog futex), and the static NDK program still passes.
- In two separate sessions, `ps`/htop list the same guest pids for the
  same processes, and `kill` of a pid read from a pid file written in the
  other session hits the right process.
- Interactive bash job control still works in an SSH pty and in Term49
  (`sleep 100 &`, `fg`, Ctrl-Z, `bg`, `kill %1`), with small pids.
- A guest's `getpid` is the same before and after `execve`; a fork
  child's `getppid` equals the parent's `getpid`; an orphan's `getppid`
  is 1.
- `kill -9` of guests while they fork in a loop (in another session)
  leaves the table usable: no duplicate ids, no leaked slots after the
  processes are gone.
- Full device regression with 0 failures and corpus 10 of 11, with fork,
  exec and process-stress timings not noticeably slower than v0.1.8.
- Tests never touch the user's real table (checked: the real object is
  unchanged by a test run).

## Left to the builder

- The exact slot layout, the reverse-index structure, and the claim
  protocol (including recovery of half-finished claims), within the
  constraints above.
- The environment variable's name, and the layout-version format in the
  object name.
- Where translation lives in the source (a new `guest_pid` module is
  expected) and the order the call sites are converted.
- The probe's exact cases and output format, following the earlier
  `native-probes/phase5-*` probes.
- How the regression harnesses create and remove their per-run table.
- The detailed designs of parts 2–4, written after the part 1 probe.
