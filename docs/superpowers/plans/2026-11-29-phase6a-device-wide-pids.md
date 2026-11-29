# Phase 6, part 1: probe and device-wide pids — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Every Linux process and thread a guest can name has a small id
(2..32767), the same in every window, stable for its life and across
`execve`. Native QNX processes in `/proc` get ids from the same table.
The Android dynamic gate gets past the liblog futex hang to `main()`.

**Architecture:**
- **Probe first (Task 1).** A native probe measures the building blocks
  on the Passport: a named `/dev/shmem` object shared by unrelated
  processes with coherent compare-and-swap, liveness and identity checks,
  whether the QNX start time survives `execve`, and part 2's cross-process
  wake candidates. A failed building block stops the plan.
- **One table (Task 2).** A new `src/guest_pid.c` maps one named
  shared-memory object per user and layout version. Slots for ids
  2..32767 change only by atomic compare-and-swap, so no lock is ever held
  that a dying process could leave locked. A lock-free reverse index maps
  a QNX (pid, tid) to its id. Id 1 is QNX pid 1.
- **Translation at the boundary (Tasks 3–5).** Process ids, thread ids,
  process-group and session ids are translated where they enter or leave
  the guest: process calls, signals and credentials, then `/proc`.
- **Gate (Task 6).** Android gate, two-session checks, a `kill -9` storm,
  job control, full regression, corpus and docs.

**Tech Stack:** C (gnu99) with the BB10 SDK gcc on the Passport, GCC
`__atomic` builtins (ARMv7 `ldrex`/`strex`); C guest fixtures; POSIX sh
device scripts.

**Spec:** `docs/superpowers/specs/2026-11-29-phase6-process-depth-design.md`
(approved 2026-11-29): "Goals" → part 1, "Constraints", "How part 1 gets
built (decided)" and "Gate for part 1". Device facts are in
`docs/FINDINGS.md`.

## Global Constraints

- **Ids:** guest process, thread, process-group and session ids are
  2..32767; id 1 is QNX pid 1 (`procnto`). `/proc/sys/kernel/pid_max`
  reads `32768`. Ids are handed out cyclically from a shared next-id
  counter, never lowest-free.
- **One id per live thing:** never two live processes or threads with one
  id. A process's id never changes during its life, including across
  `execve`. The main thread's tid equals its pid.
- **No locks in the table.** Every table change is a single atomic
  compare-and-swap or atomic add on a word in the shared object. No
  pthread mutex, semaphore or condvar lives in the table. A process that
  dies at any instruction leaves the table usable by everyone else.
- **Liveness:** a slot may be reclaimed only when its QNX process is gone
  (`kill(qnx_pid, 0)` → `ESRCH`) or its QNX pid now has a different start
  time (`DCMD_PROC_INFO` `start_time`, own processes only). An exited but
  unreaped child is alive (it keeps its id until reaped, as on Linux).
- **Exec re-stamp (user decision 2026-11-29, after the Task 1 probe found
  `start_time` moves on `execve`):** before a guest `execve` the core
  marks its own slot exec-in-progress and puts its guest id in
  `LINUXEMU_GUEST_PID` (hidden, carried like the other `LINUXEMU_GUEST_`
  variables). The new image adopts the slot: it checks the slot holds its
  own QNX pid, records the new start time and clears the mark. A failed
  exec clears the mark. A marked slot is reclaimed only on `ESRCH`, never
  on a start-time mismatch. A `LINUXEMU_GUEST_PID` that a guest put in its
  own environment is ignored (only the core's carried value counts).
- **Atomics:** GCC `__sync` builtins (the SDK gcc 4.6 has no `__atomic`).
- **Object name:** default `/linuxemu-pids-<uid>-v1` in `/dev/shmem`,
  mode 0600. `v1` is the layout version: bump it whenever the layout
  changes. The environment variable `LINUXEMU_GUEST_PID_TABLE` overrides
  the name. It is a `LINUXEMU_GUEST_` variable, so it is hidden from
  guests and carried across guest `execve` by the existing mechanism in
  `src/guest_process.c`, even when the guest clears its environment.
- **Tests never touch the user's real table.** Every harness that runs a
  core exports `LINUXEMU_GUEST_PID_TABLE=/linuxemu-pids-test-<harness>-$$`
  when it isn't already set, and `rm -f /dev/shmem/<name>` on exit
  (trap).
- **Unknown pid** passed by a guest (not in the table and not 1) →
  `ESRCH`, or `ECHILD` for `wait4`.
- **Table full:** `fork`/`clone` → `EAGAIN` with no child created (the
  child exits at once if it was created).
- **Hidden descriptors:** the object's fd is closed right after `mmap`.
  Mapping it costs no guest-visible or hidden descriptor.
- **Locks:** no new global locks. A per-process cache of the caller's own
  ids may be reset in a fork child by fresh assignment, never
  `pthread_*_init`.
- **Speed:** `getpid`/`gettid` read a per-process cache (no table access).
  Fork, exec and the process-stress suites must stay within 10% of the
  `build/linuxemu-pre-phase6a` timings.
- **Builds are warning-free** (`-Wall -Wextra -O2 -std=gnu99 -marm`). New
  `src/*.c` files are picked up by the glob in
  `scripts/build-native-probes.sh`. New native probes and native tests get
  their own line there.
- **Tests:**
  - C fixtures exit with a distinct code per check (10, 11, …) and print
    `<fixture>: check N failed (errno E)` on stderr. Each carries its own
    `alarm(20)` watchdog, because BerryCore `timeout` never fires.
  - Every new guest test fails on the pre-phase core and passes on the new
    one. Before Task 3, save the device's `build/linuxemu` as
    `build/linuxemu-pre-phase6a`. The RED baseline is local `master`
    e9579eb.
- **Device:**
  - Reach the Passport with `ssh -o HostName=<address> bb10`. DHCP moves
    it, so ask the user when it's unreachable. Never write the IP into
    the repo.
  - Run `sensors` first. Stop if the battery is below 20% and not
    charging.
  - The dev tree is `/accounts/1000/shared/misc/linuxemu-dev` (no git).
    Sync it with `tar -cf - src scripts guest-tests native-probes tests | ssh … 'cd DEV && tar -xf -'`.
    Build with `sh scripts/build-native-probes.sh`.
  - Build fixtures on the device with
    `ALPINE_ROOT=build/fixture-rootfs sh scripts/build-guest-fixture.sh NAME`,
    and commit `guest-tests/fixtures/NAME-armhf` (copy it back from the
    device; never overwrite device-built fixtures with a tar sync).
  - QNX `grep` has no `\|`; BerryCore `timeout` never fires.
  - Never run the installer, which wipes the rootfs. Gates run the dev
    core with `--linuxemu-exec` against the installed rootfs.
  - Do not run `scripts/run-iopkt-stress.sh`.
  - `run-full-regression.sh` needs `ssh -tt` and takes over 10 minutes.
  - Kill device processes only with the user's approval.
- **Commits:** work in worktree branch `phase6a-device-wide-pids`, one
  commit per task. Put device evidence in each message. End each message
  with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`, with no
  `Claude-Session:` trailer. Never stage
  `root-analysis/native-probe-results-20260922.md`,
  `native-probes/unix-rights-pressure.c` or
  `root-analysis/terminal-debug-20261014/`.

## Review Focus

1. **A guest dies mid-claim.** `kill -9` lands between a slot's claim and
   its publish. Expected: other processes still allocate, the half-claim
   is recovered once its owner is gone, and no id is handed out twice
   (Task 2 test `claim-crash`).
2. **Parent and child race to register the child after `fork`.** The
   child calls `getpid` before the parent's `fork` returns. Expected: both
   see the same id (Task 3 check 12).
3. **A guest clears its environment and execs** (`env -i prog`).
   Expected: `prog` still uses the test table, never the user's real one,
   and keeps its pid (Task 3 check 15).
4. **A pid file read in another session** after the writer exited and its
   id was not yet reused. Expected: `kill` gives `ESRCH`, never a signal
   to an unrelated process (Task 4 check 14; cyclic ids, Task 2 test
   `cyclic`).
5. **QNX reuses a pid quickly** for a new process while the old slot is
   still in the table. Expected: the new process gets a new id; the old
   slot is reclaimed by start-time mismatch (Task 2 test
   `reuse-identity`).

---

### Task 1: Probe the building blocks

**Files:**
- Create: `native-probes/phase6-pid-probe.c`, with its own line in
  `scripts/build-native-probes.sh`.
- Modify: `docs/FINDINGS.md`, adding the section "Phase 6 part 1 probe".

**Interfaces:**
- Produces: `build/native-probes/phase6-pid-probe <mode>` with modes
  `--shm`, `--shm-peer NAME`, `--liveness`, `--exec-identity`, `--wake`,
  `--tids`. Each prints `key=value` lines and one `verdict.<block>=ok|fail`
  line per building block.

- [ ] **Step 1: `--shm`.** Create `/linuxemu-pids-probe-$$` with
  `shm_open(O_CREAT|O_EXCL, 0600)`, `ftruncate` to 1 MiB, `mmap`
  `MAP_SHARED`, close the fd. `posix_spawn` itself as `--shm-peer NAME`
  three times (the peers open the object by name, not by inheritance).
  All four processes, pinned across the 4 CPUs, run 1,000,000
  `__atomic_compare_exchange_n` increments each on one shared counter and
  on 1,000 slots. Print the expected and actual totals. Also print: the
  object still opens after the creator exits (re-run with
  `--shm-peer` on the name from a second ssh session; record the
  command and output); the time per uncontended and contended CAS.
  Verdict `shm` is ok only if every total is exact.
- [ ] **Step 2: `--liveness`.** Print `kill(pid,0)` errno for: self, a
  live child, an exited unreaped child, a reaped child, pid 1, a pid of
  another user (find one in QNX `/proc` that `/proc/<pid>/as` refuses).
  Print the cost of one `DCMD_PROC_INFO` start-time read. Fork and reap
  2,000 children and report the smallest number of forks before QNX
  reused a pid. For the other user's pid, print any identity token
  readable without `/proc/<pid>/as` (e.g. `stat` of QNX `/proc/<pid>`:
  inode, ctime) and whether it changes when the pid is reused (test the
  token on own processes). Verdict `liveness` ok if a reaped pid gives
  `ESRCH` and an unreaped one does not.
- [ ] **Step 3: `--exec-identity`.** Record own pid and `start_time`,
  `execv` itself with a marker argument, and print both again. Verdict
  `exec_identity` ok if both are unchanged. (If the start time changes,
  stop and ask: the identity rule needs revising.)
- [ ] **Step 4: `--wake` (for part 2; no verdict blocks part 1).** For
  each candidate, across `fork` on `MAP_SHARED` anonymous memory and
  between processes that opened one shm object by name:
  (a) `sem_init(pshared=1)` semaphore in the shared memory;
  (b) process-shared `pthread_cond_t` + mutex;
  (c) `ChannelCreate` in the waiter, `ConnectAttach(0, waiter_pid, chid)`
  and `MsgSendPulse` from the waker.
  Print works / median and worst wake latency over 1,000 wakes / what the
  waker sees if the waiter died mid-wait / what a waiter sees if the waker
  died holding the mutex (b only).
- [ ] **Step 5: `--tids`.** Create 64 threads and print the QNX tids
  (`gettid`/`pthread_self`) seen, to confirm they are small per-process
  numbers that repeat across processes.
- [ ] **Step 6: Record and commit.** Raw output and verdicts go into
  FINDINGS. **Stop and ask the user** if `verdict.shm`, `verdict.liveness`
  or `verdict.exec_identity` is `fail`.

### Task 2: The pid table

**Files:**
- Create: `src/guest_pid.c`, `src/guest_pid.h`.
- Test: `tests/guest-pid-test.c`, a native test linking `src/guest_pid.c`,
  with its own line in `scripts/build-native-probes.sh`; run from
  `scripts/run-process-smoke.sh`.

**Interfaces:**
- Produces in `src/guest_pid.h`:
  ```c
  #define GUEST_PID_MAX 32768          /* ids are 2..GUEST_PID_MAX-1 */
  enum guest_pid_kind { GUEST_PID_PROCESS = 1, GUEST_PID_THREAD = 2 };
  /* Map the table named by LINUXEMU_GUEST_PID_TABLE or the default
     "/linuxemu-pids-<uid>-v1", creating it if absent.  0 / -errno. */
  int guest_pid_open(void);
  /* Get-or-create the id of a QNX process (tid 0) or thread.  Idempotent:
     concurrent callers with one key get one id.  -EAGAIN when full. */
  int32_t guest_pid_id(pid_t qnx_pid, int qnx_tid);
  /* Look up without creating: the id, or -ESRCH.  1 for QNX pid 1. */
  int32_t guest_pid_lookup(pid_t qnx_pid, int qnx_tid);
  /* The QNX identity behind an id: 0 / -ESRCH (kind says which). */
  int guest_pid_resolve(int32_t id, pid_t *qnx_pid, int *qnx_tid,
                        enum guest_pid_kind *kind);
  /* Free an id now (thread exit, child reaped).  Idempotent. */
  void guest_pid_release(int32_t id);
  /* Exec re-stamp: mark own process slot exec-in-progress (0 / -errno);
     clear the mark after a failed exec; in the new image, adopt the slot:
     verify it holds qnx_pid, store the current start time, clear the
     mark.  Adopt returns id, or -ESRCH if the slot isn't ours. */
  int guest_pid_exec_begin(int32_t id);
  void guest_pid_exec_abort(int32_t id);
  int32_t guest_pid_exec_adopt(int32_t id, pid_t qnx_pid);
  ```
  Start-time identity for a QNX pid comes from a callback the table calls
  (`uint64_t (*)(pid_t)`, set with `void guest_pid_set_identity(uint64_t
  (*)(pid_t))`), so the native test can fake it; the core passes
  `procfs_process_start_time`.

- [ ] **Step 1: Write `tests/guest-pid-test.c`.** It uses a per-run table
  name. Cases (each a named function printing `guest_pid_test.<name>=ok`):
  - `basic`: `guest_pid_id(p, 0)` twice returns one id in 2..32767;
    `lookup` and `resolve` round-trip; `lookup(1, 0) == 1`.
  - `thread`: a thread key gets its own id; `release` frees it and the
    next allocation does not reuse it immediately.
  - `cyclic`: allocate and release 100 ids; no id repeats.
  - `full`: with identity faked alive, ids run out at 32766 and the next
    call returns `-EAGAIN`; after one release, one more succeeds.
  - `race`: 4 processes (forked) call `guest_pid_id` on the same 1,000
    keys concurrently; every key ends with exactly one id, identical in
    all four.
  - `claim-crash`: a child is SIGKILLed while it claims slots in a tight
    loop (100 rounds); afterwards no id maps to two keys, the parent can
    still allocate, and every slot owned by the dead child is reclaimed
    by the next allocation that reaches it.
  - `reuse-identity`: with the identity callback reporting a new start
    time for QNX pid P, `guest_pid_id(P, 0)` returns a new id and the old
    one resolves `-ESRCH`.
  - `unrelated`: a `posix_spawn`ed copy of the test, opening the table
    by name, sees the ids the parent created.
  - `exec-restamp`: after `exec_begin(id)` and a faked start-time change,
    `guest_pid_id`/allocation sweeps from another process do not reclaim
    the slot while the owner is alive; `exec_adopt(id, pid)` returns `id`
    and stores the new start time; a later mismatch reclaims as usual;
    `exec_adopt` with a different QNX pid → `-ESRCH`; `exec_abort` clears
    the mark; a marked slot whose owner is SIGKILLed is reclaimed.
- [ ] **Step 2: Run it; it fails to build** (no `guest_pid.c`).
- [ ] **Step 3: Implement `src/guest_pid.c`.** The slot layout,
  reverse-index structure and claim protocol are the implementer's,
  within the Global Constraints. The protocol must make a half-finished
  claim recognisable (e.g. a claiming state that records the claimant's
  QNX pid) so any process can recover it once the claimant is gone.
  Write the protocol as a comment block at the top of the file.
- [ ] **Step 4: Run the test on the device; every case `ok`,** 3 runs out
  of 3. Commit with the output.

### Task 3: Process and thread ids

**Files:**
- Modify:
  - `src/linuxemu.c` (start-up: `guest_pid_open`, own-id cache) and
    `src/guest_process.c` (exec path: keeps the table name, sets
    `LINUXEMU_GUEST_PID`, calls `guest_pid_exec_begin` before the host
    exec and `guest_pid_exec_abort` if it fails; start-up calls
    `guest_pid_exec_adopt` when the carried id is present).
  - `src/linux_syscall.c`: `getpid`, `getppid`, `linux_fork_process`
    (return value, child's cache refresh, `EAGAIN`), `linux_wait4`
    (argument, return value, release of a reaped child's id).
  - `src/guest_thread.c`: `initial_guest_tid`/`allocate_guest_tid` are
    replaced by table ids; thread exit releases the id;
    `guest_thread_after_fork` refreshes the cache.
  - `src/linux_procfs.c` `procfs_self_pid`.
- Test: `guest-tests/pid-virtual.c` + fixture, run by
  `scripts/run-process-smoke.sh`. Add the per-run
  `LINUXEMU_GUEST_PID_TABLE` export and trap to every `scripts/run-*.sh`
  that starts a core, and to `scripts/run-full-regression.sh`.

**Interfaces:**
- Consumes: Task 2's `guest_pid_*`.
- Produces: `int32_t guest_pid_self(void)` (cached own pid) and
  `int32_t guest_pid_parent(void)` (translated `getppid`, 1 for an
  orphan), declared in `src/guest_pid.h` and used by Tasks 4–5.

- [ ] **Step 1: Write `pid-virtual` checks.**
  - 10: `getpid()` is in 2..32767; `gettid() == getpid()` in the main
    thread.
  - 11: a thread's `gettid()` is in 2..32767, differs from the pid and
    from every other live thread's (16 threads).
  - 12: `fork`: the child's `getpid()` equals the parent's `fork` return
    value, read by the child *before* the parent's return (child writes
    it to a pipe first); the child's `getppid()` equals the parent's
    `getpid()`.
  - 13: `wait4(child)` returns the child's id; `wait4` on an id never
    handed out → `ECHILD`.
  - 14: `execve` of itself keeps `getpid()` (passed in argv).
  - 15: `execve` via `env -i` keeps `getpid()`. Host side (the guest's
    `/dev/shmem` is inside the rootfs): the process smoke records the
    host's `/dev/shmem/linuxemu-pids-<uid>-v1` (absent, or its mtime and
    size) before the fixture runs and fails if it changed afterwards.
  - 16: an orphan (grandchild whose parent exited, after the parent is
    reaped) sees `getppid() == 1`.
  - 17: `set_tid_address`/clear-child-tid: a thread's exit clears the
    word and wakes a futex waiter (existing behaviour, with small tids).
  - 18: a chain of 20 `execve`s of itself keeps `getpid()` throughout; a
    failed `execve` (nonexistent path) leaves `getpid()` unchanged and a
    following successful one still keeps it.
  - 19: running itself with `LINUXEMU_GUEST_PID=<another live id>` set in
    the guest environment does not change `getpid()` of the new process
    (it gets its own id).
- [ ] **Step 2: RED on `build/linuxemu-pre-phase6a`** (check 10 fails:
  pid > 32767).
- [ ] **Step 3: Implement.** GREEN, then rerun the process, thread,
  signal and procfs smokes, and commit.

### Task 4: Signals, credentials, process groups and sessions

**Files:**
- Modify:
  - `src/guest_signal.c`: `guest_signal_send` (`kill`, including 0, -1
    and `-pgrp`), `guest_signal_send_thread` (`tkill`/`tgkill`: same
    process works, another process stays `ESRCH`),
    `guest_signal_queue_process` (`rt_sigqueueinfo`), and `si_pid` in
    every delivered signal record (sender's id, created lazily for a
    native sender; 0 stays 0).
  - `src/linux_socket.c`: `SO_PEERCRED` and `SCM_CREDENTIALS` pids.
  - `src/linux_syscall.c`: `getpgrp`, `getpgid`, `setpgid`, `getsid`,
    `setsid`, `F_SETOWN`/`F_GETOWN`, `wait4(-pgid)`/`wait4(0)`, and the
    pid arguments of `sched_*`, `prlimit64`, `getpriority`/`setpriority`.
  - `src/linux_termios.c`: `TIOCGPGRP`, `TIOCSPGRP`, `TIOCGSID`.
  - `src/linux_netlink.c`: the port id that is `getpid()`.
- Test: `guest-tests/pid-signals.c` + fixture, run by
  `scripts/run-signal-smoke.sh`.

**Interfaces:**
- Consumes: Task 2's `guest_pid_*`, Task 3's `guest_pid_self`.
- Produces: `pid_t guest_pid_to_qnx(int32_t id)` (QNX pid for a process,
  pgrp or session id; -1 with `errno = ESRCH` if unknown) and
  `int32_t guest_pid_from_qnx(pid_t qnx)` (get-or-create), in
  `src/guest_pid.h`, used by Task 5.

- [ ] **Step 1: Write `pid-signals` checks.**
  - 10: `kill(child, SIGUSR1)` reaches the child; the child's handler
    sees `si_pid == getppid()`.
  - 11: `kill(-pgrp, SIGUSR1)` after `setpgid(child, child)` reaches the
    child; `getpgid(child) == child`.
  - 12: `setsid()` in a child returns its pid; `getsid(0) == getpid()`.
  - 13: `tgkill(getpid(), tid, sig)` reaches that thread;
    `tgkill(other_process, its_tid, sig)` → `ESRCH`.
  - 14: `kill(id_never_handed_out, 0)` → `ESRCH`; `kill` of an exited,
    reaped child's id → `ESRCH`.
  - 15: `SO_PEERCRED` on a socketpair with a forked child reports the
    child's `getpid()`.
  - 16: `rt_sigqueueinfo` to the parent delivers `si_pid` = the child's
    id.
  - 17: `TIOCSPGRP`/`TIOCGPGRP` on a pty round-trip a small pgid.
- [ ] **Step 2: Job-control smoke step.** In
  `scripts/run-terminal-time-smoke.sh`, drive bash in a pty (the existing
  pty helper): `sleep 100 &`, `jobs -l` (small pid), `kill -STOP %1`,
  `bg`, `kill %1`, `wait`. Expected text pinned in the script.
- [ ] **Step 3: RED on `build/linuxemu-pre-phase6a`** (check 10: `si_pid`
  is a QNX pid).
- [ ] **Step 4: Implement.** GREEN, then rerun the signal, terminal,
  network and process smokes, and commit.

### Task 5: `/proc` with guest ids

**Files:**
- Modify: `src/linux_procfs.c` (path lookup by guest id, `self`,
  `thread-self`), `src/linux_procfs_process.c` (listing, `task/`, ppid,
  pgrp and session fields for every process), `src/linux_procfs_system.c`
  (own `stat`/`status` fields, `pid_max` → `32768`, `/proc/<pid>/net`
  symlink target).
- Test: extend `guest-tests/procfs-basic.c` and the procfs smoke's
  others-process step; fixtures rebuilt.

**Interfaces:**
- Consumes: Task 4's `guest_pid_to_qnx`/`guest_pid_from_qnx`.

- [ ] **Step 1: Write the checks** (in `procfs-basic`, next free numbers):
  - every `/proc` directory name is in 2..32767 (no QNX-sized pid);
  - `/proc/self` → `getpid()`; `/proc/thread-self` → `<pid>/task/<tid>`
    with `tid == gettid()`;
  - a forked child's `/proc/<child>/stat` field 4 (ppid) equals the
    parent's pid, and field 5/6 (pgrp, session) equal `getpgrp()`/
    `getsid(0)`;
  - `/proc/<pid>/task/` lists the threads' `gettid()` values;
  - `/proc/1` → `ENOENT` for the ordinary user;
  - `/proc/sys/kernel/pid_max` reads `32768`.
- [ ] **Step 2: Smoke step:** two cores started separately (two
  `--linuxemu-exec` runs) both list the same guest id for one sleeping
  guest, and both list a native QNX process (the smoke's own `sleep`
  started natively) under the same small id.
- [ ] **Step 3: RED on `build/linuxemu-pre-phase6a`.** Implement, GREEN,
  rerun the procfs and process smokes and the htop gate
  (`scripts/run-htop-gate.sh`), and commit.

### Task 6: Gate, regression, docs

**Files:**
- Modify: `scripts/run-android-gate.sh` (expect `android_gate_dynamic=main`;
  the fallback is no longer accepted), `docs/FINDINGS.md`,
  `docs/compatibility.md`, `docs/capability-roadmap.md` (Phase 5 status
  done; Phase 6 part 1 status; order diagram), `docs/corpus-results.md`.
- Create: `scripts/run-pid-gate.sh` (the two-session and storm checks
  below; prints `pid_gate_failures=N`).

- [ ] **Step 1: Android gate.** `sh scripts/run-android-gate.sh` prints
  `android_gate_dynamic=main` and `android_gate_failures=0`, 3 runs out
  of 3. **Stop and ask the user** if it reaches a new blocker past the
  liblog futex (record it; the design's part 1 goal is the tid fix).
- [ ] **Step 2: `run-pid-gate.sh`.**
  - Two sessions: session A starts `sleep 300` in the installed rootfs
    and writes its pid to a pid file; session B (a separate ssh) runs
    `ps` and `cat /proc/<pid>/comm`, sees the same pid, and
    `kill $(cat pidfile)` ends it.
  - Storm: session A runs a guest fork loop (each child execs `true`);
    session B `kill -9`s session A's guests at random for 60 s. Then,
    with all of them gone, the table has no slot owned by a dead process
    after one allocation sweep, and no id maps to two live processes
    (checked by a `tests/guest-pid-test --audit NAME` mode added here).
  - The real table is untouched: `/dev/shmem/linuxemu-pids-<uid>-v1`
    mtime and size are the same before and after the whole gate.
- [ ] **Step 3: Job control in Term49.** Ask the user to run, in Term49,
  `alpinx` then `sleep 100 &`, `jobs -l`, `fg`, Ctrl-Z, `bg`, `kill %1`,
  and report what they see.
- [ ] **Step 4: Regression and corpus.** Full device regression
  (`ssh -tt`) with 0 failures; corpus 10 of 11. Compare fork, exec and
  process-stress timings with `build/linuxemu-pre-phase6a` (within 10%).
- [ ] **Step 5: Docs.** `docs/compatibility.md`: a "Process ids (Phase 6
  part 1)" section: device-wide small ids, id 1 is QNX's process manager,
  `/proc/1` hidden, cross-process `tgkill` `ESRCH`, the table name and
  `LINUXEMU_GUEST_PID_TABLE`, different layout versions show different
  ids, the table clears at reboot. FINDINGS: gate outputs (addresses
  redacted). Roadmap: Phase 5 done, Phase 6 part 1 status, order diagram.
  Commit.
