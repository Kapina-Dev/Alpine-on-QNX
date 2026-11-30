# Phase 6 part 2: shared futexes, robust lists, vfork — design

Status: design, 2026-11-30. Parent design:
`docs/superpowers/specs/2026-11-29-phase6-process-depth-design.md` (part 2
goals). Part 1 (device-wide pids) is merged on local master (a604404).

## Intent

Futex waits and wakes must work between processes that share memory, as
they do on Linux. Today they silently don't: a wake from another process
never reaches the waiter, which then sleeps until its timeout or forever.

- **Android track:** bionic's property area is a file (`/dev/__properties__`)
  that every process maps; readers wait on a word in it and `init` wakes
  them, with non-private futex calls (`__futex_wait`/`__futex_wake` in
  Android 6's `libc.so` pass op 0/1, no private flag). Process-shared
  pthread objects in shared memory work the same way.
- **Linux apps:** musl's process-shared mutexes, condition variables and
  semaphores (`sem_init(pshared=1)`, `sem_open`), and through them Python
  `multiprocessing` locks and queues, and any program that puts a
  `PTHREAD_PROCESS_SHARED` object in `MAP_SHARED` memory.
- Also in this part: `set_robust_list` and the dead-owner cleanup Linux
  does for robust mutexes, and `vfork` that pauses the parent the way
  Linux does.

## What exists today

- `src/linux_futex.c`: one waiter list per process, keyed by virtual
  address, protected by a process-local mutex; each waiter sleeps on its
  own `sem_t`. `FUTEX_PRIVATE_FLAG` is accepted and ignored. Supported:
  `WAIT`, `WAKE`, `REQUEUE`, `CMP_REQUEUE`, `WAIT_BITSET`, `WAKE_BITSET`,
  `CLOCK_REALTIME`. Everything else (PI, `WAKE_OP`, `WAIT_REQUEUE_PI`) is
  `ENOSYS`.
- Signal interruption: `guest_thread_futex_wait_begin(sem_t *)` /
  `..._end()` let the signal path post the waiter's semaphore.
- Thread exit (`guest_thread.c`) clears `clear_child_tid` and calls
  `linux_futex_wake` on it.
- `src/guest_memory.c` keeps an identity for every runtime mapping: file
  mappings have dev/inode/offset; `MAP_SHARED|MAP_ANONYMOUS` mappings are
  `MAPPING_SHARED_ANON` with a per-process serial in `inode` (the table is
  copied into a `fork` child, so parent and child agree on it).
- `set_robust_list`/`get_robust_list` are not implemented (`ENOSYS`).
- `vfork` and `clone(CLONE_VM|CLONE_VFORK|SIGCHLD)` are a plain `fork`:
  the child is a copy (QNX can't share an address space with a child) and
  the parent carries on at once.
- Part 1 gave a device-wide pid table (`src/guest_pid.c`,
  `/dev/shmem/linuxemu-pids-<uid>-v1`, lock-free, liveness by QNX pid and
  start time), and small guest tids that fit a futex word's 30 tid bits.
- Probe facts (`docs/FINDINGS.md`, 2026-11-29 `--wake`): a process-shared
  `sem_t` in shared memory wakes across `fork` and between unrelated
  processes, 0 failures in 1,000, median ~0.1 ms, worst ~2 ms. Posting the
  semaphore of a waiter that has died returns 0 (the wake is lost
  silently). There are no robust pthread mutexes on QNX; a lock a dying
  process holds stays held.
- Android 6's bionic never calls `set_robust_list` (checked in the
  disassembly of `build/android/system/lib/libc.so`). The roadmap's
  "bionic registers them" is wrong; robust lists are for musl/glibc
  programs only.

## Decisions made with the user (2026-11-30)

1. **Robust lists: clean up when the core gets to run** (option a). On
   thread exit, `exit_group`, `execve`, and fatal signals the core
   handles, the core walks the dying thread's robust list as Linux does.
   A `kill -9` (nothing of ours runs) leaves a robust lock held, as a
   plain lock; documented. No guessing by waiters (rejected: it would
   wrongly mark ordinary locks whose owner died, which Linux leaves stuck).
2. **Shared waits: a shared waiter table with semaphores** (approach A
   below).
3. **`vfork`: the child stays a copy, the parent pauses** until the child
   execs or exits.
4. **Which signal deaths clean up: only those that reach the core today**
   (after the builder check). That is guest faults through the trap
   handler (SIGSEGV, SIGILL, ...), signals the guest sends itself
   (`raise`, `abort`) through `apply_default_action`, and the
   diagnostics-mode handler. A default-fatal signal sent from outside
   (`kill PID` SIGTERM, SIGINT, SIGHUP, SIGQUIT) gets the host's `SIG_DFL`
   and kills the process without the core running, so those deaths join
   `kill -9`: the robust lock stays held. Documented. No new host handlers
   for default-fatal signals in this part.
5. **Robust lists on `execve`: validate, then walk, then exec** (after the
   builder check). The core first does every check that can fail on the
   guest side (path resolution, permissions, a loadable binary,
   argument/environment building), then walks the robust lists of every
   guest thread (the caller's and its siblings', as Linux does when exec
   passes the point of no return), then calls the host `execve`. If the
   host `execve` still fails (rare: ENOMEM, E2BIG at host level), the
   locks stay marked `FUTEX_OWNER_DIED` though their owners live;
   documented as the known residue.

## Goals

- `FUTEX_WAIT`/`WAKE`, the bitset forms, `REQUEUE`/`CMP_REQUEUE` and
  timeouts work between processes on shared memory: `MAP_SHARED` file
  mappings (including `/dev/shmem` objects), and `MAP_SHARED|MAP_ANONYMOUS`
  memory shared through `fork`.
- Futex identity follows Linux:
  - A call **with** `FUTEX_PRIVATE_FLAG` is keyed by (process, address),
    whatever the memory — today's per-process list, unchanged.
  - A call **without** it on memory that isn't shared (private anonymous,
    `MAP_PRIVATE`, stack, ELF segments) is keyed by (process, address) too
    and uses the same per-process list (Linux keys it by mm+address, so it
    meets private-flag waiters on the same word).
  - A call without the flag on shared memory is keyed by the memory
    object: (dev, inode, offset of the word) for a file or `/dev/shmem`
    mapping; (creating process, serial, offset) for shared anonymous
    memory. Two processes reaching the same word through different
    addresses meet; a private-flag waiter and a shared-flag waker on a
    shared word don't (as on Linux).
  - `REQUEUE`/`CMP_REQUEUE` move waiters between keys of the same kind.
  - The thread-exit `clear_child_tid` wake is a shared-form wake (Linux
    does it without the private flag), so it reaches a waiter in another
    process when the word is in shared memory.
- `FUTEX_WAKE` returns the number of live waiters it woke; a waiter whose
  process has died is not counted and does not absorb a wake.
- Signals interrupt a shared wait exactly as they interrupt a private one
  today (`EINTR`, restart rules unchanged).
- `set_robust_list` (head, `len == 12`, else `EINVAL`) and
  `get_robust_list` (own threads; another process's thread `EPERM`,
  unknown tid `ESRCH`) per thread. On the exits listed in decision 1, the
  core walks the list the way Linux's `exit_robust_list` does: at most
  2048 entries, `futex_offset`, `list_op_pending`; for each word whose tid
  bits equal the dying thread's guest tid it sets `FUTEX_OWNER_DIED`
  (keeping `FUTEX_WAITERS`, clearing the tid) and, if `FUTEX_WAITERS` was
  set, wakes one waiter with a shared-form wake routed by the memory. A
  bad pointer stops the walk silently. musl robust mutexes then give the
  next locker `EOWNERDEAD` and `pthread_mutex_consistent` works.
- `vfork` and `clone(CLONE_VM|CLONE_VFORK|SIGCHLD)`: the parent doesn't
  return from the call until the child has called `execve` successfully
  or exited (or died). musl `posix_spawn`, `system()` and bionic's
  `system()`/`popen` work.
- The waiter table is test-isolated like the pid table: an environment
  variable overrides its name, every test harness sets a per-run name and
  removes the object afterwards, and the real object is unchanged by a
  test run.

## Non-goals

- PI futexes (`FUTEX_LOCK_PI`, `UNLOCK_PI`, `TRYLOCK_PI`,
  `WAIT_REQUEUE_PI`, `CMP_REQUEUE_PI`) and `FUTEX_WAKE_OP`: stay `ENOSYS`
  unless a measured workload needs them.
- Robust-list cleanup after `kill -9`, an outside SIGTERM/SIGINT/SIGHUP/
  SIGQUIT, or any death where the core doesn't run (decisions 1, 4).
- `vfork` children sharing the parent's memory. A program that relies on
  the child writing into the parent's memory before `exec` (rare;
  POSIX calls it undefined) still sees a copy. Documented.
- Sharing futexes with native QNX programs.
- Redirecting guest `/dev/shm` to QNX `/dev/shmem` (designer's call; see
  Open items). musl's `shm_open`/`sem_open` use the rootfs's `/dev/shm`,
  which is a disk directory, so those objects are disk-file mappings. The
  futex side works the same for them; whether QNX's file-mapping bugs
  bite there is measured by the gate, not fixed here.
- Other `clone` forms (`CLONE_VM` without `CLONE_VFORK`, `CLONE_PARENT`,
  ...): part 4.

## Anti-goals (failure even if it "works")

- A slower private-futex path. Ordinary threaded programs (all musl
  private mutexes, condvars, `pthread_join`) must not touch the shared
  table or pay a mapping lookup when the private flag is set.
- A shared wait that sleeps forever although a wake for it was issued,
  including when the waker died at any instant during the wake.
- Any `kill -9`, at any instant, of a waiter or waker leaving the shared
  table unusable or leaking slots for other windows. No locks a dying
  process could hold (same rule as the pid table).
- Reporting success for a shared operation that can't have reached the
  other side. Where the core can't deliver (see "Table full"), it falls
  back to something correct (slower), never a silent lost wake.
- Tests touching the user's real table.
- Robust cleanup marking a lock that the dying thread doesn't own.

## Constraints

- No daemon, no kernel component; ordinary user (roadmap root policy).
- No locks in shared memory a dying process could hold; updates are
  single CAS/atomic operations (SDK gcc 4.6: `__sync` builtins only).
  A process-shared `sem_t` in a slot is not a lock: posting it from a
  process that then dies leaves nothing held.
- The table name carries user id and layout version, like the pid table
  (dev and installed cores may run side by side with different layouts).
- Mapping the table costs no guest-visible descriptor (close after map, or
  hidden range).
- QNX pids wrap, so slot ownership is judged by the pid table's identity
  (QNX pid + start time), not the QNX pid alone.

## Approaches

- **A. Shared waiter table with process-shared semaphores** — *picked.*
  A per-user `/dev/shmem` object of slots grouped by a hash of the futex
  key. A waiter claims a slot (CAS), publishes key/bitset/owner, re-checks
  the word, sleeps on the slot's semaphore. A waker scans the key's
  bucket, CAS-marks matching live waiters woken and posts their
  semaphores. Reuses the existing semaphore-based signal interruption.
  Same lock-free construction and liveness rules as the pid table, ~0.1 ms
  wakes (probe).
- **B. The same table with QNX pulses.** A pulse to a dead waiter fails,
  so the waker learns of the death directly. Rejected: each waiting thread
  needs a channel, signal interruption must be rebuilt on pulses, and the
  pid table already answers "is this waiter alive".
- **C. Polling.** Shared waits sleep in 1–2 ms slices and re-read the
  word; wakes do nothing. Rejected: battery and latency cost, misses a
  wake that doesn't change the word, wrong wake counts.

## How it gets built (decided)

### Routing

`linux_futex` decides the key before anything else:

1. Private flag → per-process list (today's code, unchanged cost).
2. No private flag → ask `guest_memory` for the identity of the page
   holding the word (one lookup in the runtime mapping table). Not shared
   → per-process list. Shared → the shared table with the object key.
   Requeue: both addresses must resolve to the same kind, else `EINVAL`.

`linux_futex_wake` (used by thread exit and robust cleanup) routes the
same way as a no-private-flag wake.

### The shared waiter table

- One object per user and layout version (e.g.
  `/linuxemu-futex-<uid>-v1`), created on first use, mapped lazily on the
  first shared-key operation (a process that never shares a futex never
  maps it), re-mapped after `execve` only when needed again. Name override
  variable (e.g. `LINUXEMU_FUTEX_TABLE`), carried across exec the way
  `LINUXEMU_GUEST_PID_TABLE` is.
- Slots hold: state word (free / claiming / waiting / woken / requeue in
  progress, CAS only), key, bitset, the waiter's QNX pid and pid-table
  identity (or guest tid), and a `sem_t` initialised `pshared=1` once per
  slot lifetime.
- **Wait:** claim a free slot in the key's bucket (or overflow region),
  publish fields, set state waiting, full barrier, re-read the word
  (mismatch → release slot, `EAGAIN`), sleep on the semaphore with the
  deadline. On return, CAS waiting → free tells "timed out/interrupted"
  from "woken" (if the CAS fails, a waker got there first: the wait
  counts as woken and the stray post is drained). Linux's ordering
  argument (waker changes word, then wakes; waiter publishes, then
  re-reads) makes lost wakes impossible between live processes.
- **Wake:** scan the bucket for matching key and bitset; for each slot in
  waiting state whose owner is alive (pid table / `kill(pid,0)`), CAS
  waiting → woken, then post. Count only successful CASes on live owners.
  A slot whose owner is dead is reclaimed by whoever finds it.
- **Waker dies between CAS and post:** the waiter would sleep forever.
  Waits therefore sleep in bounded slices (e.g. 1 s): on each slice
  expiry the waiter checks its own state word; if it reads woken, it
  returns as woken. No guest-visible spurious wakes; worst-case delay of
  one slice only in the died-mid-wake case.
- **Requeue:** for each moved waiter, CAS its key (with a transient state
  so a concurrent wake doesn't miss or double-count it); the waiter's
  bucket changes, so slots are found by key hash at wake time — the
  builder chooses between rehoming the slot and keeping a per-key lookup
  that covers requeued slots.
- **Table full:** a waiter that finds no slot falls back to sleeping in
  short slices (e.g. 1 ms) re-reading the word, returning 0 when it
  changes; it records a diagnostic. Wakes to it are not counted. Correct
  but slow, never a silent hang; sized so that the gate never hits it.
- **Shared anonymous keys** must be unique device-wide: (QNX pid and start
  of the process that created the mapping, its serial). The creating
  identity is recorded at `mmap` and inherited by `fork` children with
  the mapping table.

### Robust lists

Per-thread head and length stored in the guest thread state;
`set_robust_list` just records them (no validation of the head, as
Linux). The walk runs: in `guest_thread_exit` (before `clear_child_tid`),
for every guest thread in `exit_group`, for every guest thread at
`execve` after the guest-side checks pass (decision 5), and on the
default-action and trap paths that reach the core (decision 4). Reads of guest memory during the walk must
not fault the core (check against the mapping table, or use a safe-read
helper). A `fork` child keeps the forking thread's registration (as on
Linux); a new thread starts with none.

### vfork

Before the fork, create a pipe in the hidden fd range with close-on-exec;
the child keeps the write end; the parent closes its write end and blocks
reading the read end until EOF (child exec'd — the core exec closes it —
or exited/died), retrying on `EINTR` but still running guest signal
handlers the way blocking calls do today (Linux's vfork parent is
killable; a handled signal should not return early from `vfork`). The
child's own forks inherit the write end only if they happen before exec,
which is unusual after `vfork`; documented.

### Gate for part 2

- Unit test (host and device) of the table: claim/wait/wake/requeue, dead
  waiter, waker killed mid-wake (slice recovery), table full fallback, a
  `kill -9` storm of waiters and wakers leaving the table empty and
  consistent (audit like `guest-pid-test --audit`), per-run table names.
- Guest C fixtures (musl): process-shared mutex+condvar and `sem_init`
  semaphore across `fork` on `MAP_SHARED|MAP_ANONYMOUS`; two unrelated
  processes waiting/waking on a `/dev/shmem`-style file mapping; a
  property-area-shaped test (one process maps a file read-only and waits
  on a serial word, another writes it and wakes); bitset, requeue,
  timeouts, `EINTR`; a waiter killed with `-9` doesn't absorb a wake.
- Robust: a musl robust mutex held by a thread that exits, by a process
  that exits, by a process that `abort()`s, by one that faults (SIGSEGV),
  and by a sibling thread when another thread `execve`s → next locker gets
  `EOWNERDEAD`. The `kill -9` and outside-SIGTERM cases are documented as
  staying held (test asserts that with a timeout).
- vfork: parent observes the child's exec/exit before returning (child
  sleeps before exec; parent's return time ≥ that), `posix_spawn`,
  `system()`, `popen` in musl; an Android NDK program using `system()`.
- Android: an NDK (bionic) dynamic program that forks and does
  `__futex_wait`/`__futex_wake`-style shared waits on a `MAP_SHARED`
  file, run through the Phase 4 Android gate tree.
- Python `multiprocessing`: `Lock`, `Queue`, `Pool` of 4 on a small job.
  If it fails only because of disk-file mappings under `/dev/shm`, record
  it in FINDINGS and bring it to the user; it doesn't block the part.
- Full device regression 0 failures; corpus 10 of 11; private futex
  microbenchmark and thread-heavy suites not slower than the part 1 core;
  the real waiter table unchanged by test runs.

## Left to the builder

- Slot count and bucket layout, the requeue representation, the slice
  lengths, the exact state machine and recovery of half-done claims, the
  variable and object names.
- How the mapping-identity lookup is exposed from `guest_memory.c`, and
  how shared-anonymous creator identity is stored.
- Where the robust walk hooks into `exit_group`, exec and the fatal-signal
  path, and the safe guest-memory read.
- The vfork pipe's exact placement relative to `guest_pid_fork_mark` and
  the transient-fd window in `linux_fork_process`.
- Test file names and how harnesses create/remove the per-run table.

## Open items

- Guest `/dev/shm` is a rootfs disk directory, not QNX `/dev/shmem`
  (designer's call to leave as is in this part; the Python gate item
  measures whether it matters).
