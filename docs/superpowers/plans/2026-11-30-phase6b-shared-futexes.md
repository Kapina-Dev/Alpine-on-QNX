# Phase 6, part 2: shared futexes, robust lists, vfork — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Futex waits and wakes work between processes on shared memory;
robust mutexes report `EOWNERDEAD` when their owner dies in a way the core
sees; `vfork` pauses the parent until the child execs or exits.

**Architecture:**
- **A shared waiter table (Task 1).** A new `src/guest_futex_table.c`
  maps one lock-free `/dev/shmem` object per user, built like the pid
  table. Slots hold a futex key, a bitset, the waiter's identity and a
  process-shared `sem_t`. Waiters claim a slot, sleep on its semaphore,
  wakers CAS it to woken and post.
- **Routing (Task 2).** `linux_futex` keys each call the Linux way:
  private flag or non-shared memory → today's per-process list; shared
  memory without the flag → the shared table, keyed by the memory object.
- **Robust lists (Task 3)** walked on thread exit, `exit_group`, exec and
  the fatal paths the core sees.
- **vfork (Task 4)** pauses the parent on a close-on-exec pipe.
- **Gate (Task 5).** Android, Python `multiprocessing`, a `kill -9` storm,
  full regression, corpus, docs.

**Tech Stack:** C (gnu99) with the BB10 SDK gcc 4.6 on the Passport
(`__sync` builtins only); musl C guest fixtures; NDK r27c for the Android
fixture; POSIX sh device scripts.

**Spec:** `docs/superpowers/specs/2026-11-30-phase6b-shared-futexes-design.md`
(approved 2026-11-30), with decisions 1–5. Parent spec:
`docs/superpowers/specs/2026-11-29-phase6-process-depth-design.md`.
Device facts: `docs/FINDINGS.md` ("Phase 6 part 1 probe", `--wake`).

## Global Constraints

- **Futex identity (Linux rules):**
  - `FUTEX_PRIVATE_FLAG` set → per-process list, keyed by address. This
    path must not call into `guest_memory` or the shared table.
  - Flag clear, word not in a shared mapping → the same per-process list.
  - Flag clear, word in a `MAP_SHARED` file/`/dev/shmem` mapping → shared
    key `(dev, inode, file offset of the word)`.
  - Flag clear, word in `MAP_SHARED|MAP_ANONYMOUS` memory → shared key
    `(creator QNX pid, creator start time, serial, offset in mapping)`.
  - Requeue between a private-routed and a shared-routed address →
    `-EINVAL`.
  - The thread-exit `clear_child_tid` wake and robust-list wakes route by
    memory (as a flag-clear wake).
- **No locks in the shared table.** Every change is one `__sync` CAS or
  atomic add on a 32-bit word. A slot's `sem_t` (pshared=1) is not a lock.
  Any process dying at any instruction leaves the table usable.
- **Liveness:** a waiter slot belongs to a live waiter only while its QNX
  pid is alive with the recorded start time (the pid table's identity
  rule: `kill(pid,0)` → `ESRCH`, or a start-time mismatch for own pids).
  Dead waiters are never counted by `FUTEX_WAKE` and their slots are
  reclaimed by whoever finds them.
- **Sliced sleeps:** a shared wait sleeps in slices of at most 1 s. At
  each slice end it returns 0 if its slot was marked woken **or the futex
  word no longer equals the expected value** (a spurious-looking return
  Linux also allows), else sleeps again until the guest deadline. This is
  the recovery for a waker that died between CAS and post and for wakes
  skipped from signal context (Task 3).
- **Table full:** a waiter with no free slot polls the word every 1 ms
  until it changes (return 0), the deadline passes (`-ETIMEDOUT`) or a
  signal arrives (`-EINTR`), and records the diagnostic
  `futex_table_full`.
- **Object name:** default `/linuxemu-futex-<uid>-v1` in `/dev/shmem`,
  mode 0600, mapped lazily on the first shared-routed call, fd closed
  right after `mmap`. Override: `LINUXEMU_GUEST_FUTEX_TABLE` (hidden from
  guests by the `LINUXEMU_GUEST_` prefix, carried across guest `execve` in
  `guest_process_exec` exactly like `LINUXEMU_GUEST_PID_TABLE`).
- **Tests never touch the real table.** `scripts/guest-pid-table.sh`
  (sourced by every harness) also exports
  `LINUXEMU_GUEST_FUTEX_TABLE=/linuxemu-futex-test-<harness>-$$` when
  unset, and its cleanup removes it.
- **Robust lists (decisions 1, 4, 5):** `set_robust_list(head, 12)`,
  else `-EINVAL`. Walk as Linux's `exit_robust_list`: up to 2048 entries,
  `futex_offset` from the head, `list_op_pending` handled last; a word
  whose low 30 bits equal the dying thread's guest tid gets
  `(old & FUTEX_WAITERS) | FUTEX_OWNER_DIED` by CAS (FUTEX_WAITERS =
  0x80000000, FUTEX_OWNER_DIED = 0x40000000); if `FUTEX_WAITERS` was set,
  wake 1. An unreadable pointer ends the walk silently. Walk points:
  `guest_thread_exit`, `exit_group` (every guest thread),
  `guest_process_exec` (every guest thread, after the guest-side checks,
  just before `guest_pid_exec_begin`), `apply_default_action` when the
  action terminates, and `trap.c` `fatal_signal`. No new host handlers for
  default-fatal signals.
- **Signal-context walks** (`apply_default_action` with `from_handler`,
  `fatal_signal`) take no mutex: the mapping lookup uses a try-lock and,
  if busy, skips the wake; wakes on private-routed words are skipped (the
  process is dying, its own waiters with it). Sliced sleeps recover a
  skipped shared wake within 1 s.
- **vfork:** `vfork` and `clone(CLONE_VM|CLONE_VFORK|SIGCHLD)` return in
  the parent only after the child's successful exec, exit or death. The
  child is still a copy. Guest signal handlers still run in the parent
  while it waits, and the wait resumes after them.
- **Unchanged:** PI ops and `FUTEX_WAKE_OP` stay `-ENOSYS`. No guest
  `/dev/shm` redirection.
- **Speed:** the private futex path and the thread suites (run-thread-smoke
  `futex-contention-stress`) stay within 5% of `build/linuxemu-pre-phase6b`.
  Fork, exec and process-stress timings within 10%.
- **Builds are warning-free** (`-Wall -Wextra -O2 -std=gnu99 -marm`). New
  `src/*.c` are picked up by the glob in `scripts/build-native-probes.sh`;
  native tests get their own line there.
- **Tests:**
  - C fixtures exit with a distinct code per check (10, 11, …), print
    `<fixture>: check N failed (errno E)` on stderr, and carry their own
    `alarm(20)` watchdog (BerryCore `timeout` never fires).
  - Every new guest test fails on the pre-phase core and passes on the new
    one. Before Task 2, save the device's `build/linuxemu` (master a604404,
    cksum 2969719747) as `build/linuxemu-pre-phase6b`.
- **Device:**
  - Reach the Passport with `ssh -o HostName=<address> bb10`. DHCP moves
    it, so ask the user when it's unreachable. Never write the IP into the
    repo.
  - Run `sensors` first. Stop if the battery is below 20% and not
    charging.
  - Dev tree `/accounts/1000/shared/misc/linuxemu-dev` (no git). Sync with
    `tar -cf - src scripts guest-tests native-probes tests | ssh … 'cd DEV && tar -xf -'`.
    Build with `sh scripts/build-native-probes.sh`.
  - Build fixtures on the device with
    `ALPINE_ROOT=build/fixture-rootfs sh scripts/build-guest-fixture.sh NAME`,
    and commit `guest-tests/fixtures/NAME-armhf` (copy back from the
    device; never overwrite device-built fixtures with a tar sync).
  - QNX `grep` has no `\|`; QNX sh needs `${1+"$@"}`; no `mktemp -d`.
  - Never run the installer (it wipes the rootfs). Gates run the dev core
    with `--linuxemu-exec` against the installed rootfs.
  - Do not run `scripts/run-iopkt-stress.sh`. `run-full-regression.sh`
    needs `ssh -tt`, stdout a terminal, and takes over 10 minutes.
  - Kill device processes only with the user's approval.
- **Commits:** worktree branch `phase6b-shared-futexes`, one commit per
  task, device evidence in each message, ending with
  `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>` and **no**
  `Claude-Session:` trailer. Never stage
  `root-analysis/native-probe-results-20260922.md`,
  `native-probes/unix-rights-pressure.c` or
  `root-analysis/terminal-debug-20261014/`.

## Review Focus

1. **A waker is SIGKILLed between marking a slot woken and posting it.**
   Expected: the waiter returns 0 within one slice (≤ 1.1 s), and the
   slot is free afterwards (Task 1 case `waker-dies`).
2. **One process waits through a private-flag call and another wakes
   the same shared word without the flag** (a guest mixing flags).
   Expected: as on Linux, no wake; the waiter times out (Task 2 check 17).
3. **A shared mapping is unmapped and the same address re-mapped to a
   different object** while nobody waits. Expected: a waiter on the new
   object is not woken by a wake keyed to the old one (Task 2 check 18).
4. **A thread exits holding a robust mutex while another thread of the
   same process waits on it** (private memory). Expected: the waiter gets
   `EOWNERDEAD` promptly (Task 3 check 10).
5. **The vfork parent gets a handled signal while it waits.** Expected:
   the handler runs, `vfork` still returns only after the child's exec,
   with the child's pid (Task 4 check 13).

---

### Task 1: The shared waiter table

**Files:**
- Create: `src/guest_futex_table.c`, `src/guest_futex_table.h`.
- Test: `tests/guest-futex-test.c`, a native test linking
  `src/guest_futex_table.c` and `src/guest_pid.c`, with its own line in
  `scripts/build-native-probes.sh`; run from `scripts/run-thread-smoke.sh`.

**Interfaces:**
- Consumes: nothing from other tasks. Liveness uses `kill(pid, 0)` plus a
  start-time callback set with `void guest_futex_table_set_identity(
  uint64_t (*)(pid_t))` (the core passes `procfs_process_start_time`'s
  QNX-pid counterpart used by `guest_pid_set_identity`; the native test
  fakes it).
- Produces in `src/guest_futex_table.h`:
  ```c
  struct guest_futex_key {        /* compared bytewise; zero-pad */
      uint32_t kind;              /* GUEST_FUTEX_KEY_FILE / _ANON */
      uint32_t a, b;              /* FILE: dev, 0.   ANON: creator QNX pid, creator start (low 32) */
      uint64_t object;            /* FILE: inode.    ANON: serial */
      uint64_t offset;            /* FILE: file offset of the word.  ANON: offset in mapping */
  };
  #define GUEST_FUTEX_KEY_FILE 1u
  #define GUEST_FUTEX_KEY_ANON 2u
  /* Map LINUXEMU_GUEST_FUTEX_TABLE or "/linuxemu-futex-<uid>-v1"
     (creating it); idempotent, 0 / -errno.  Called lazily. */
  int guest_futex_table_open(void);
  /* FUTEX_WAIT on a shared key.  deadline: absolute CLOCK_REALTIME or
     NULL.  0 woken (or word changed), -EAGAIN, -ETIMEDOUT, -EINTR. */
  int32_t guest_futex_table_wait(const struct guest_futex_key *key,
      volatile uint32_t *word, uint32_t expected, uint32_t bitset,
      const struct timespec *deadline);
  /* Wake up to count live waiters matching key and bitset: the number
     woken.  from_signal: no blocking calls (Task 3). */
  int32_t guest_futex_table_wake(const struct guest_futex_key *key,
      int count, uint32_t bitset, int from_signal);
  /* Wake up to wake_count, move up to requeue_count to key2: the total
     affected.  compare: -EAGAIN unless *word == expected. */
  int32_t guest_futex_table_requeue(const struct guest_futex_key *key,
      int wake_count, int requeue_count,
      const struct guest_futex_key *key2, int compare,
      volatile uint32_t *word, uint32_t expected);
  /* Tests and audits: slots in use / slots held by dead waiters. */
  int guest_futex_table_audit(unsigned *in_use, unsigned *dead);
  /* Tests only: shrink the usable slot count (exercise "full"). */
  void guest_futex_table_set_limit(unsigned slots);
  ```
  The wait integrates with signal interruption by passing the slot's
  `sem_t *` to `guest_thread_futex_wait_begin`/`..._end` through a
  callback pair the core sets (`void guest_futex_table_set_signal_hooks(
  void (*begin)(sem_t *), int (*end)(void))`), so the native test runs
  without `guest_thread.c`.

- [ ] **Step 1: Write `tests/guest-futex-test.c`.** Per-run table name
  (`LINUXEMU_GUEST_FUTEX_TABLE=/linuxemu-futex-test-unit-<pid>`, removed
  at exit). The word lives in a `MAP_SHARED|MAP_ANON` page made before
  forking. Cases print `guest_futex_test.<name>=ok`:
  - `basic`: a forked waiter blocks; the parent changes the word and wakes
    1 → returns 1; the waiter returns 0. Wake with no waiters → 0.
  - `eagain`: wait with a wrong expected value → `-EAGAIN` at once.
  - `timeout`: 200 ms relative deadline → `-ETIMEDOUT` after 190–400 ms.
  - `bitset`: waiters with bitsets 1 and 2; wake bitset 2 wakes only the
    second.
  - `count`: 5 waiters, wake 2 → 2, then wake `INT_MAX` → 3.
  - `requeue`: 4 waiters on K1; `requeue(K1, 1, 2, K2)` → 3; wake K2 → 2;
    wake K1 → 1. `compare` with a stale value → `-EAGAIN`.
  - `unrelated`: a `posix_spawn`ed copy opening the table by name waits on
    the same key; the parent's wake returns 1.
  - `dead-waiter`: a waiter is SIGKILLed while blocked and reaped; a wake
    with count 1 returns 0 (a second, live waiter added afterwards is the
    one woken by the next wake → 1); audit shows 0 dead slots after the
    wake scanned them.
  - `waker-dies`: a child marks the waiter's slot woken and is SIGKILLed
    before posting (test hook `GUEST_FUTEX_TEST_DIE_AFTER_MARK=1` env read
    by the table, compiled only with `-DGUEST_FUTEX_TESTING`); the waiter
    returns 0 within 1.1 s.
  - `full`: `set_limit(4)`; a fifth waiter falls back to polling and
    returns 0 within 50 ms of the word changing.
  - `storm`: 8 waiter processes and 4 wakers loop for 3 s while a killer
    SIGKILLs a random one every 20 ms and replaces it; afterwards every
    survivor exits, and audit reports 0 in use and 0 dead.
- [ ] **Step 2: Run it; it fails to build** (no `guest_futex_table.c`).
- [ ] **Step 3: Implement `src/guest_futex_table.c`.** Slot count
  (≥ 1024), bucket layout (hash of the key), state machine, requeue
  representation and half-claim recovery are the implementer's within the
  Global Constraints. Write the protocol as a comment block at the top
  (like `guest_pid.c`), including the lost-wake argument (waiter publishes
  then re-reads; waker changes word then scans).
- [ ] **Step 4: Run the test on the device: every case `ok`, 3 runs of 3.**
  Commit with the output.

### Task 2: Routing guest futexes

**Files:**
- Modify: `src/guest_memory.c` and `src/linuxemu.h` (key lookup,
  creator identity for shared anonymous mappings), `src/linux_futex.c`
  (routing), `src/guest_thread.c` (`clear_child_tid` wake via the routed
  wake; signal hooks), `src/guest_process.c` (carry
  `LINUXEMU_GUEST_FUTEX_TABLE`), `scripts/guest-pid-table.sh` (export and
  remove the per-run futex table), `scripts/run-thread-smoke.sh`.
- Create: `guest-tests/futex-shared.c` and its fixture
  `guest-tests/fixtures/futex-shared-armhf`.

**Interfaces:**
- Consumes: Task 1's header.
- Produces:
  ```c
  /* In linuxemu.h, implemented in guest_memory.c.  1 shared (key set),
     0 not shared (private routing), -EFAULT not mapped.  try_only: use
     a try-lock and return -EBUSY instead of waiting for the lock. */
  int guest_memory_futex_key(uintptr_t address,
      struct guest_futex_key *key, int try_only);
  /* linux_futex.c: a flag-clear wake routed by memory (thread exit,
     robust lists).  from_signal as in guest_futex_table_wake. */
  int32_t linux_futex_wake_routed(uint32_t *address, int count,
      int from_signal);
  ```
  Shared anonymous mappings record the creating process's QNX pid and
  start time (cached once per process image) beside the existing serial;
  a `fork` child inherits them with the mapping table.

- [ ] **Step 1: Write `guest-tests/futex-shared.c`** (raw `syscall(SYS_futex,
  …)` without the private flag unless a check says otherwise):
  - 10: `MAP_SHARED|MAP_ANON` word, fork; child `FUTEX_WAIT`, parent sets
    the word and `FUTEX_WAKE` 1 → returns 1, child returns 0.
  - 11: process-shared `pthread_mutex_t` + `pthread_cond_t` ping-pong
    1,000 rounds across fork, under 10 s.
  - 12: `sem_init(pshared=1)` producer/consumer across fork, 1,000 items.
  - 13: two unrelated processes (the fixture re-execs itself with a role
    argument) map the same file under `/tmp` with `MAP_SHARED` at
    different addresses; one waits, the other wakes → 1.
  - 14: property-area shape: the reader maps a file `PROT_READ`
    `MAP_SHARED` and waits on a serial word; the writer maps it read-write,
    increments the serial and wakes `INT_MAX`; the reader sees the new
    serial within 100 ms.
  - 15: `FUTEX_WAIT_BITSET`/`WAKE_BITSET` and `FUTEX_CMP_REQUEUE` across
    fork (values as in Task 1 `bitset`/`requeue`).
  - 16: timeout (`-ETIMEDOUT`, 200 ms) and `EINTR` (a handled `SIGUSR1`
    from the parent interrupts the child's shared wait).
  - 17: child waits **with** the private flag on a shared word; parent
    wakes without it → 0 woken; the child times out at 200 ms.
  - 18: process A maps file F1 and waits on a word in it. Process B maps
    F1 at address X, `munmap`s it, maps file F2 at the same X and wakes X
    → 0 woken; A times out at 200 ms (keys follow the object, not the
    address).
  - 19: a waiter SIGKILLed while blocked is not counted: wake 1 → 0.
  - 20: `pthread_join` and private mutexes still work (regression guard):
    8 threads × 10,000 lock/unlock.
- [ ] **Step 2: Run it on `build/linuxemu-pre-phase6b`: checks 10–16 and
  19 fail or hang** (watchdog); record which.
- [ ] **Step 3: Implement `guest_memory_futex_key`, the creator identity,
  routing in `linux_futex` per the Global Constraints, and
  `linux_futex_wake_routed`** (used by `guest_thread.c` thread exit).
  Lazily call `guest_futex_table_open`; if it fails, a shared-routed call
  returns `-ENOMEM` (documented, never a silent per-process fallback).
  Set the Task 1 signal hooks to `guest_thread_futex_wait_begin`/`_end`.
- [ ] **Step 4: Carry `LINUXEMU_GUEST_FUTEX_TABLE`** in
  `guest_process_exec` next to `LINUXEMU_GUEST_PID_TABLE`; extend
  `scripts/guest-pid-table.sh`; add `futex-shared` to
  `scripts/run-thread-smoke.sh`.
- [ ] **Step 5: Device: `futex-shared` passes 3/3; run-thread-smoke and
  run-process-smoke pass; `futex-contention-stress` time within 5% of the
  pre-phase core** (median of 5). `ls /dev/shmem/linuxemu-futex-*` shows
  no test object after the harness and the user's real object (if any)
  unchanged (cksum before/after). Commit with the output.

### Task 3: Robust lists

**Files:**
- Modify: `src/linux_futex.c` (walk), `src/guest_thread.c` (per-thread
  head/len, walk at thread exit, iterate all threads), `src/linux_syscall.c`
  (`set_robust_list` 338, `get_robust_list` 339, `exit_group`),
  `src/guest_process.c` (walk before `guest_pid_exec_begin`),
  `src/guest_signal.c` (`apply_default_action`), `src/trap.c`
  (`fatal_signal`).
- Create: `guest-tests/futex-robust.c` and its fixture.

**Interfaces:**
- Consumes: `linux_futex_wake_routed` (Task 2).
- Produces:
  ```c
  /* linux_futex.c */
  int32_t linux_set_robust_list(uint32_t head, uint32_t length);
  int32_t linux_get_robust_list(int32_t tid, uint32_t *head_out,
      uint32_t *length_out);
  /* Walk one thread's list (guest tid owns the words). */
  void linux_futex_robust_exit(uint32_t head, int32_t guest_tid,
      int from_signal);
  /* Walk every guest thread's list (exit_group, exec, fatal paths). */
  void linux_futex_robust_exit_all(int from_signal);
  /* guest_thread.c */
  void guest_thread_robust_set(uint32_t head, uint32_t length);
  int guest_thread_robust_get(int32_t tid, uint32_t *head,
      uint32_t *length);           /* 0, -ESRCH */
  void guest_thread_robust_for_each(
      void (*visit)(uint32_t head, int32_t tid, int from_signal),
      int from_signal);
  ```
  Guest-memory reads in the walk check `guest_memory_range_owned` first
  (try-lock variant from signal context) and stop on failure.

- [ ] **Step 1: Write `guest-tests/futex-robust.c`** (musl robust mutexes,
  `PTHREAD_MUTEX_ROBUST`):
  - 10: a thread locks a private robust mutex and `pthread_exit`s while
    the main thread waits in `pthread_mutex_lock` → `EOWNERDEAD` within
    1 s; `pthread_mutex_consistent` then unlock/lock works.
  - 11: shared robust mutex in `MAP_SHARED|MAP_ANON` memory: a child
    locks it and `_exit(0)`s → parent's lock `EOWNERDEAD`.
  - 12: the child locks and calls `abort()` → `EOWNERDEAD`.
  - 13: the child locks and dereferences NULL (no handler) → `EOWNERDEAD`.
  - 14: a sibling thread holds a shared robust mutex; the main thread
    `execve`s `/bin/true`; the parent (waiting) gets `EOWNERDEAD`.
  - 15: documented behaviour: the child locks and is SIGKILLed; the
    parent's `pthread_mutex_timedlock` (1 s) → `ETIMEDOUT`. Same for an
    outside SIGTERM with no handler.
  - 16: `set_robust_list` with length 8 → `EINVAL`; `get_robust_list(0)`
    returns the head musl set; `get_robust_list` of a tid in another
    process → `EPERM`; unknown tid → `ESRCH`.
  - 17: a robust mutex owned by another live thread is untouched when an
    unrelated thread exits (word unchanged).
- [ ] **Step 2: Run on the pre-phase core: 10–14 and 16 fail; 15 passes.**
- [ ] **Step 3: Implement the syscalls, the walk and its hooks** at the
  walk points in the Global Constraints. In `guest_process_exec`, walk
  only after `read_shebang` succeeded, `access(host_executable, X_OK) ==
  0`, and the file begins with `#!` or `\177ELF`; otherwise exec proceeds
  without the walk. `exit_group` walks every thread before `_exit`.
- [ ] **Step 4: Device: `futex-robust` 3/3; run-thread-smoke,
  run-process-smoke, run-signal-smoke pass.** Add `futex-robust` to
  `run-thread-smoke.sh`. Commit with the output.

### Task 4: vfork pauses the parent

**Files:**
- Modify: `src/linux_syscall.c` (`linux_fork_process`, the `vfork` and
  `CLONE_VFORK` cases).
- Create: `guest-tests/vfork-wait.c` and its fixture.
- Modify: `scripts/run-process-smoke.sh`.

**Interfaces:**
- Produces: `static int32_t linux_fork_process(ucontext_t *context,
  uint32_t child_stack, int vfork_wait)`. With `vfork_wait`, before
  `fork` create a pipe, `guest_fd_hide` both ends with `FD_CLOEXEC`; the
  child closes the read end and keeps the write end; the parent closes
  the write end and `read`s until EOF, running pending guest signal
  handlers on `EINTR` and reading again. Outside the transient window,
  after `guest_pid_fork_mark`.

- [ ] **Step 1: Write `guest-tests/vfork-wait.c`:**
  - 10: `vfork()`; child sleeps 300 ms then `execve("/bin/true")`; the
    parent's return is ≥ 280 ms after the call, and returns the child's
    pid; `waitpid` gives status 0.
  - 11: same, child `_exit(7)` after 300 ms → parent waits, status 7.
  - 12: `clone(CLONE_VM|CLONE_VFORK|SIGCHLD)` through musl `posix_spawn`
    of `/bin/echo ok` → output `ok`, status 0; a failing exec
    (`/nonexistent`) → `posix_spawn` returns `ENOENT`.
  - 13: a `SIGUSR1` handler is installed; a helper process sends SIGUSR1
    to the parent 100 ms into the wait; the handler runs, `vfork` still
    returns only after the child's exec (≥ 280 ms) with the child's pid.
  - 14: `system("exit 3")` → status 3; `popen("echo hi")` reads `hi`.
  - 15: the child is SIGKILLed (by a helper) before exec → parent returns.
- [ ] **Step 2: Run on the pre-phase core: 10, 11, 13 fail** (no pause).
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Device: `vfork-wait` 3/3; run-process-smoke and
  run-loader-process-stress pass; fork+exec timing within 10% of the
  pre-phase core.** Commit with the output.

### Task 5: Gate, regression, docs

**Files:**
- Create: `guest-tests/android-futex.c` (NDK, built by
  `scripts/build-android-gate.sh` into `build/android/gate/data/`),
  `guest-tests/python-multiprocessing.py`, `scripts/run-futex-gate.sh`.
- Modify: `scripts/run-android-gate.sh`, `scripts/run-python-smoke.sh`,
  `scripts/run-full-regression.sh` (include `run-futex-gate.sh`),
  `docs/compatibility.md`, `docs/capability-roadmap.md`,
  `docs/FINDINGS.md`, `docs/binder-plan.md` only if it states the
  robust-list claim.

- [ ] **Step 1: Android.** `android-futex.c` maps a file `MAP_SHARED`,
  forks, the child waits with `syscall(__NR_futex, w, FUTEX_WAIT, …)`
  (no private flag, as bionic's `__futex_wait`), the parent increments
  and wakes, then `system("/system/bin/sh -c 'exit 4'")` → 4. Prints
  `android_futex=ok`. `run-android-gate.sh` expects it plus the existing
  `android_gate_dynamic=main` and the static program.
- [ ] **Step 2: Python.** `python-multiprocessing.py`: `Lock` shared by 4
  processes incrementing a `Value` 1,000 times each → 4000; `Queue` of
  1,000 items; `Pool(4).map` of 100 squares. Prints `mp=ok`. If it fails
  only because of `/dev/shm` disk-file mappings, record the evidence in
  FINDINGS and tell the user; it does not block the part.
- [ ] **Step 3: `run-futex-gate.sh`.** Runs `guest-futex-test storm` and a
  guest storm: 6 `futex-shared` role processes ping-ponging while the
  script SIGKILLs one every 200 ms for 20 s and restarts it; then audit
  shows 0 slots in use and 0 dead; the user's real table cksum is
  unchanged.
- [ ] **Step 4: Full device regression 0 failures (`ssh -tt`), corpus 10
  of 11, timings per Global Constraints.**
- [ ] **Step 5: Docs.** `compatibility.md`: shared futexes, robust lists
  and their gaps (`kill -9`, outside default-fatal signals, failed host
  exec residue), vfork copy semantics, table name and override.
  Roadmap: "Phase 6 part 2 status: done (date)" in the part 1 style;
  correct "Bionic registers them for pthread mutexes" (Android 6 bionic
  never calls `set_robust_list`); fix the part 1 heading ("built, gate
  open" → done). FINDINGS: the gate results. Commit with the output.
