# Findings

Log every device finding here: date, device, what was tried, result, and
evidence. When a finding disproves a roadmap assumption, also update
`docs/capability-roadmap.md`.

## 2026-11-16 — External research review (desk study; no device work)

**Sources:**
- stanw47/Blackberry-Classic-Research @ `6852b8a`
- stanw47/Blackberry-Passport-Research @ `24848b2` (session notes 48–52)
- bb10root Patreon: only the creator blurb and one teaser are public. The
  latest post, "v4 update 1" (Nov 9), adds an integrity check to the Android
  runtime launch script. The post body is paywalled (HTTP 403).

Neither repo has a license file. Use them as documentation only: reimplement
from the protocol facts below and don't copy their code.

The facts below come from those repos' authors, tested on retail Passport
and Classic devices. **Linuxemu has not reproduced any of them yet.**

### RIM's `/dev/binder` works from the Android player context

- `/dev/binder` is RIM's user-space resmgr, owned `1000:10011` with mode 660.
  - As devuser, `open` fails with EACCES. After a test-only `chmod 666` the
    open succeeds, but every devctl still fails with EACCES, because the
    driver checks credentials.
  - Running as the Android player (uid 1000 + abilities), Passport session 50
    measured:
    - `BINDER_VERSION` returns **7**;
    - `BINDER_WRITE_READ` is accepted; and
    - the transaction-memory setup works.
- Protocol facts, from Passport sessions 50–52 and Classic session 77:
  - The driver is reached with `devctl`, not `ioctl`:
    - `0xC0046209` = VERSION (4 bytes);
    - `0xC0186201` = WRITE_READ;
    - `0xC108620C` = CFG (0x108 bytes, with vm_size at +0x104); and
    - `0xC03C620B` = TXN (60 bytes).
  - SET_MAX_THREADS is accepted only in RIM's direction-swapped form
    `0x80046205`. The AOSP value `0x40046205` returns ENOSYS. The other
    BC/BR command words also use RIM's swapped direction bits.
  - **WRITE_READ is one devctl message:**
    `[binder_write_read][write stream + payloads][read area]`. The
    `write_buffer`/`read_buffer` fields and the transaction `buffer`/`offsets`
    fields are *offsets into that message*, which the driver reads with
    `resmgr_msgread`. They are not pointers.
  - Transaction memory: CFG creates `/dev/shmem/binder_<pid>` and peer-maps it
    into the client. It returns the client-side address at cfg+0x100. Calling
    `mmap()` on the binder fd is not supported.
  - The transaction struct uses the AOSP field order. RIM's 4.3 client sends a
    4-byte zero payload for an empty PING.
- Status in that project: the A11 libbinder runs `ProcessState::self()` and
  `defaultServiceManager()` in the player context. The first real
  transaction returned EINVAL, and was still unresolved at the last commit
  (2026-10-09).

### How to get code into the player context

- The container `/apps/sys.android.<id>.ns/native/` is mode 777 on the data
  partition, including `scripts/`.
- RIM's `android_launcher` runs
  `scripts/restart-android-core-wrapper.sh`, then `start-android-core.sh`.
  That script starts `lowmemorykiller`, `android_resmgr`, `epolld`, `logd`,
  `binder` and `shrimp`, and `waitfor`s each device node.
- A command prepended to the wrapper runs as the player.
- Triggers:
  - opening an Android app;
  - as root, the PPS messages `/pps/services/launcher/control`
    `start_system`/`stop_system`, plus a navigator invoke; and
  - `shrink:-20` written to `/dev/android/lowmemorykiller`, which kills the
    core.
- **Exec trust is per inode (fsecd)**, not POSIX mode or owner. New files fail
  with `mmap seg 0 failed errno=1`. Overwriting an existing trusted file in
  place (same inode) keeps the trust. That is how the probe and its libraries
  were run.
  - RIM's QNX-side binaries need the real `system/lib` libraries and the
    inherited `LD_LIBRARY_PATH`.
  - Overwriting `system/native/lib/libc.so` broke the core start.

### Privilege and gates

- `resmgr_attach` returns EPERM for devuser on every path (Classic session 79).
  RIM's binder attaches as uid 1000 *inside the player namespace* without
  calling any ability API.
  - So the gate depends on process identity or namespace, not on the path.
  - A resmgr of our own started from `start-android-core.sh` was staged as an
    A/B test (Classic session 65) but **never tested**.
- Retail root: the patched `btool` applies `pathtrust !/base/bin/__root`,
  triggered by `launcher_patcher` at boot. The "rooted" notification shows
  that it applied.
- Even as root:
  - setuid binaries can't be exec'd;
  - newly built PIEs are refused at exec;
  - writes to `/proc/<pid>/as` `.text` are blocked (errno 312); and
  - the boot partitions are hardware write-protected.
- Prototype-only root routes (an init keychord and CVE-2015-1805 on the "oslo"
  Android prototype) don't apply to retail devices.

### What this means for Linuxemu (hypotheses; verify on device)

1. **Binder Option A is now the leading path.** The driver works with player
   credentials, and Android 6's 32-bit libbinder already speaks protocol 7. So
   the translator needs:
   - the RIM command-word swap;
   - single-message packing with offsets; and
   - CFG-based receive memory.

   It doesn't need a 64↔32 conversion.
2. **Linuxemu must then run as the player.** Running as the ordinary user is
   not enough for binder.
   - The Linuxemu binary itself must pass fsecd trust in that context.
   - Linuxemu already copies guest executable segments into anonymous memory
     (`src/guest_memory.c`, the `copy_executable_file` branch of mmap in
     `src/linux_syscall.c`), so guest binaries don't need file trust.
   - Still unverified: whether anonymous W→X `mprotect` is allowed for the
     player.
3. **Caller identity:** the driver reports QNX credentials (uid 1000 for every
   process), not guest app UIDs. Android's `getCallingUid()` checks would see
   every app as `AID_SYSTEM`. The translator must rewrite `sender_euid` on
   receive, using a pid→guest-credential registry shared across Linuxemu
   processes.
4. **Coexisting with 4.3:** RIM's 4.3 `servicemanager` owns the context
   manager on the same driver. The Android 6 stack would replace RIM's 4.3
   userland (init, servicemanager, zygote) and keep RIM's QNX-side resmgrs.
5. **Conflict risk:** bb10root v4's integrity check on the Android runtime
   launch script may detect or undo a launch-script hook. Check before
   relying on that hook.

## 2026-11-17 — First device probes (Passport, devuser)

**Device:** Passport (LAN address omitted), QNX 8.0.0 build 2018/02/21. Run over SSH
as devuser: uid 101431000, gid 10143, groups 1000,1005,1001,750. The 4.3
runtime's nodes were present (created Nov 16 22:12).

### RIM binder probe (`native-probes/rim-binder-probe.c`)

- Built on the device with the SDK gcc (`-marm -Wall -Wextra -O2`), with no
  warnings.
- Device nodes:
  - `/dev/binder`: `1000:10011`, mode 0660. This matches the research.
  - `/dev/android/epoll`: `0:0`, mode **0777**, so devuser can open it.
  - `/dev/android/eventfd`: `android_system:10011`, mode 0660.
- `open("/dev/binder", O_RDWR)` returns **EACCES (13)** as devuser. Devuser
  is in group 1000 but not 10011. This reproduces the research result.
- Anonymous RW → RX `mprotect` and a call into the page: **PASS** (returned
  42) as devuser.
- **Still to do:** run the same binary from the Android player context via
  the core wrapper hook. That needs a launch-script edit and an in-place
  overwrite of a trusted inode. It hasn't been done yet.

### Static bionic probe (`guest-tests/bionic-probe.c`)

- Build: NDK r27c, `armv7a-linux-androideabi23-clang -marm -static -O2`,
  producing an ET_EXEC binary. SHA-256
  `4950f0262a3a0dfdd1764bd50241d9eb455a4ed7d12241244fd0ce65403fe7c8`.
- Even with `-marm`, the NDK's prebuilt `libc.a` is mostly Thumb:
  - 1261 `$t` mapping symbols against 38 `$a`;
  - 229 ARM `svc` against 4 Thumb `svc`; and
  - 103 Thumb-2 `mrc p15,0,rX,c13,c0,3` TLS reads against 2 ARM ones.
- Run with Linuxemu `build/linuxemu` (Oct 14 device build) and
  `LINUXEMU_SYSTRACE=1`:
  - `__ARM_NR_set_tls` (0xf0005) returned 0;
  - `getpid` returned the pid;
  - `mmap2` (temporary bionic TLS) returned `0x11006000`; and then
  - **SIGSEGV at pc `0x295d0`, fault address `0x4`**. No `main()` step
    ran.
- Root cause: `__libc_init_main_thread_late` reads TPIDRURO with the
  **Thumb-2** encoding `ee1d 0f70` at `0x3a004`.
  - Linuxemu only rewrites the ARM-mode form (`src/arm_patch.c`,
    `src/trap.c`). So the read returns the real register (0), not the value
    the guest set through `set_tls`.
  - Then tcb = 0 − 8, and `ldr [tcb+0xc]` faults at address 4.
- **Conclusion:** Linuxemu can't run any NDK/AOSP bionic code today. The
  first blocker is Thumb-2 TPIDRURO emulation (roadmap Phase 4), not
  binder. Patching the Thumb TLS reads is the smallest next step. Rerun this
  probe after that to find the next gap.

### Root attempt (same day, Passport)

- Root is reachable, but not by exec'ing `/bin/__root` from the laptop SSH
  session: that fails EPERM (sshd child isn't trusted to exec setuid). The
  route is a **second sshd on port 22**; from the devuser shell,
  `ssh -i ~/.ssh/id_rsa_bb10 -p 22 root@localhost` logs in as root.
- The **root shell only execs trusted (base-system) binaries.** `uname` runs;
  BerryCore-built binaries (`ls`, `id`, and our `rim-binder-probe`) are refused
  with "Operation not permitted" even by absolute path. clitools/berrycore are
  not on root's PATH, but PATH is not the cause — it is the per-inode fsecd
  trust gate on exec in elevated shells (matches the root-contract notes).
- So **root cannot run the binder probe as-is.** Running it as root would need
  the probe made trusted (overwrite a trusted inode in place) — destructive, not
  done. And root is uid 0, not uid 1000 inside the player namespace, so it
  probably would not pass the binder driver's credential check regardless. The
  Android player context remains the real unlock for binder, not root.

## 2026-11-17 — Thumb TLS/svc patching (Passport, devuser)

**Change:** Linuxemu now patches Thumb code as well as ARM.
- `src/thumb_decode.c` holds the pure logic:
  - it classifies 16- and 32-bit Thumb instructions and finds Thumb-2
    TPIDRURO reads (`ee1d Xf70`) and `svc #0` (`df00`), stepping one
    instruction at a time so the tail of a 32-bit instruction is never
    misread; and
  - it parses ARM mapping symbols (`$a`/`$t`/`$d`).
  - Host unit test: `tests/thumb-decode-test.c`, 34 checks, all pass.
- The static loader splits each executable section by mapping symbol:
  - ARM runs get the existing ARM patcher;
  - Thumb runs get `arm_patch_thumb_range`, which writes the 16-bit UDF
    `0xde00`; and
  - data runs are skipped.
  - A binary with no `.symtab` keeps the previous ARM-only behaviour.
- The trap handler advances the PC by the instruction width (2 or 4), and
  syscall restart backs up by the same width. Device results from 2026-09-22
  already showed that `0xde00` raises SIGILL, the saved PC is the exact
  halfword, and SPSR bit 5 marks Thumb state.

**Result:** `bionic-probe-armv7` now gets past `__init_bionic_tls_ptrs` and
runs bionic's libc init.
- 40 syscalls, 21 distinct, including a trapped Thumb `svc` at `0x1e58e`.
- It stops on ENOSYS from:
  - `personality` (136): **fatal**, because `__initialize_personality`
    aborts;
  - `sched_getscheduler` (157): warning only;
  - `prctl` (172); and
  - `rt_tgsigqueueinfo` (363), from the abort path.
- Bionic then calls `_exit(127)`, so `main()` still doesn't run.
- **Next blocker:** roadmap Phase 2 Android syscalls, starting with
  `personality`.

**Not covered yet:**
- Thumb patching for runtime `mmap` (`arm_patch_elf_mapping`, which matters
  for dynamic libraries);
- stripped binaries with no mapping symbols (they still need
  executable-segment decoding);
- Thumb signal handlers (bit 0 of the handler address → SPSR T bit); and
- Thumb entry points (still rejected).

**Regression (same day):** the full device regression passed with Thumb
patching: 14/14 suites, `linuxemu_full_regression_failures=0`.

## 2026-11-17 — Android start-up syscalls (Passport, devuser)

**Change:**
- New syscalls:
  - `personality`: per process; kept across `execve` through the hidden
    `LINUXEMU_GUEST_PERSONALITY` variable.
  - `sched_getscheduler`: always `SCHED_OTHER`, because guests can't change
    their policy yet; EINVAL for a negative pid, ESRCH for a missing task.
  - `prctl` `PR_SET_NAME`/`PR_GET_NAME`: per-thread name, inherited by new
    threads and set from the exec'd file's basename. `PR_SET_VMA` and
    unknown options return EINVAL.
  - `rt_tgsigqueueinfo`: to the calling thread with a handler installed,
    the guest's own siginfo is delivered on syscall return. Default and
    ignored actions, and other threads, use the tgkill path.
- `mmap` now accepts `MAP_NORESERVE` and maps it to QNX `MAP_LAZY`. On QNX,
  0x4000 is `MAP_NOINIT` (memory isn't zeroed), so the Linux flag must never
  be passed through.
- Tests:
  - `guest-tests/android-process-syscalls.S`: 22 checks, including the
    `execve` checks (it runs with `LINUXEMU_ROOT=/`, because `execve` needs
    a guest root). A mutant that drops personality forwarding fails with
    exit 21, as intended.
  - `memory-syscalls.S` gains a PROT_NONE + `MAP_NORESERVE` check that
    also verifies the memory is zero-filled. It was RED with exit 58 before
    the fix.
- The full device regression passed: 0 failures.

**Bionic probe progress:**
- `personality` was fixed, then bionic stopped on "executable's TLS segment
  is underaligned (8, needs 32)".
  - That was a toolchain mismatch, not an emulator bug: NDK r27's `libc.a`
    has gwp_asan ELF TLS, and only the API ≥ 29 `crtbegin_static.o` raises
    `PT_TLS` alignment to 32.
  - The probe is now built against `androideabi29` for the static crt. The
    libc.a code is identical.
- Next, `mmap(NULL, 0x5000, PROT_NONE, MAP_PRIVATE|MAP_ANONYMOUS|
  MAP_NORESERVE)` returned EINVAL. That's fixed (above).
- **Current blocker (roadmap Phase 6):** "32 bit bionic libc only accepts
  pid <= 65535, but current pid is 39047406".
  - 32-bit bionic packs thread ids into 16 bits of `pthread_mutex_t`, and
    Linuxemu passes QNX pids and tids through unchanged.
  - Guests need virtualised pids and tids ≤ 65535. That affects `getpid`,
    `gettid`, `kill`, `wait4`, fork return values, `si_pid` and `/proc`.
  - Recorded as a Phase 6 requirement. Work returns to roadmap phase order
    (Phase 0 next).

## 2026-11-17 — First structured diagnostics report (Passport, devuser)

Phase 0A diagnostics (`LINUXEMU_DIAGNOSTICS=<file>`) now write one line per
distinct unsupported call per process. `bionic-probe-armv7` (exit 134,
SIGABRT from bionic's pid ≤ 65535 check) reports:

```text
linuxemu-unsupported exe=build/guest-tests/bionic-probe-armv7 pid=171241710 nr=172 name=prctl error=EINVAL count=3 detail=prctl-set-vma args=0x53564d41,0x00000000,0x103af000,0x00004000,0x00015428,0x00000000
```

So before the pid abort, bionic start-up needs nothing else that Linuxemu
lacks. Its only unsupported call is naming anonymous mappings, which it
tolerates. The report was written because the self-sent SIGABRT now
flushes diagnostics first. After the final review, kernel and external
signals (SIGPIPE, SIGALRM, SIGTERM, ...) also write the report before the
process ends; only SIGKILL doesn't.

## 2026-11-17 — First application-corpus baseline (Passport, devuser)

`sh scripts/run-corpus.sh` scored all 11 roadmap apps (full results in
`docs/corpus-results.md`): **6 of 11 compatible** across all five stages,
and **7 of 11** after the deadlock fix below.
- **Compatible:** BusyBox (see below), apk, Python, Git, SQLite, Vim and
  GCC/make.
- **nginx and Redis** fail at basic because `epoll_create`/`epoll_create1`
  return ENOSYS (Phase 3).
- **inotify-tools** fails at basic because `inotify_init` returns ENOSYS
  (Phase 3).
- **Node.js** aborts at startup:
  - `node::ResetSignalHandlers` asserts that `sigaction(n, NULL, &old)`
    succeeds for every signal 1–64, as on Linux;
  - Linuxemu returns EINVAL when a Linux signal has no QNX mapping
    (`guest_signal_action`); and
  - the fix is to answer queries for every valid signal number.
- **BusyBox shutdown found a Linuxemu bug, now fixed:**
  - A fork child of busybox `sh` (`sleep 30 & kill -TERM $!`) deadlocked:
    its only thread sat in MUTEX at `0x14f64c4`. It happened in 2 of 10
    launches done the corpus way (as background jobs) with
    `LINUXEMU_DIAGNOSTICS` set, and 0 of 10 with it unset.
  - Cause: the Phase 0A diagnostics terminate handler called `getenv`,
    `pthread_kill` and `pthread_sigmask` from a signal handler. When SIGTERM
    arrived while the child was setting up its exec under libc's
    environment lock, the child deadlocked.
  - Fix: the report path is cached at start-up, a lock-free final flush is
    used in the signal handlers, and the handler re-raises with
    `sigprocmask` + `kill(getpid())`.
  - Smoke `diag-sigterm-race` went from 2/20 hangs to 0/20, and BusyBox now
    scores compatible.
- `statx` returns ENOSYS in every app (thousands of calls). The apps fall
  back, but it's the most frequent unsupported call.

**BerryCore's GNU `timeout` (coreutils 8.29) never fires on QNX:**
- `timeout 3 sleep 10` and `timeout -s 9 3 sleep 20` both run the full time
  and exit 0.
- A `wget` blocked on a stalled nginx socket stayed REPLY-blocked for
  minutes under `timeout -s 9 10`. A manual `kill -9` ended it at once, so it
  was killable.
- The corpus harness now uses its own watchdog (`corpus_timeout`).
- **The existing release regression scripts still use `timeout`,** so their
  hang guards have never worked on the device.
- **Regression during this work:** 13 of 14 suites passed.
  `run-python-smoke` failed with the known Phase 0 fault (`fatal signal=0xb
  pc=0x60067dc4 address=0`). An A/B run with `master`'s binary, which lacks
  the deadlock fix, fails identically, so it isn't caused by this work. It
  passed in every earlier full regression the same day.

## 2026-11-17 (later) — Device spike: reaching the Android player context

A throwaway feasibility spike on the Passport (QNX 8.0.0, as devuser),
aimed at the one make-or-break Android gate: does our code run in the
Android *player* context, where RIM's `/dev/binder` accepts credentials,
and is anonymous W→X memory allowed there? Both are prerequisites for
running any Android userland under Linuxemu. The spike did **not** reach
the player context; the reason is itself the finding.

### Proven as devuser (baseline, repeated)

- **W^X PASS.** `rim-binder-probe` mapped RW memory, `mprotect`'d it to RX,
  and called into it: returned 42. Anonymous W→X executable memory is
  allowed for the ordinary user. (Still unproven for the player uid
  specifically, but a strong positive signal for any sandbox we *can*
  enter, including a BAR app.)
- **binder EACCES** as devuser (`open("/dev/binder")` → errno 13), as the
  desk study predicted. `/dev/binder` is `1000:10011` mode 0660.
- Linuxemu runs guests here (exit-status, memory-syscalls) and reproduces
  the bionic `pid <= 65535` abort.

### Two ways into the player context, both blocked for an ordinary user

1. **Hooking `restart-android-core-wrapper.sh`** (the research's method:
   the container `scripts/` dir is 777, and a command prepended to the
   wrapper runs as the player when the launcher starts the core).
   - Tested across four reboots. **2 of 2 times the hooked wrapper was in
     place, root and the Android core failed to come up at boot** (the app
     reached the end of its loading bar and crashed; no `/dev/binder`, no
     `/tmp/android_core_started_by_player` marker, no probe output). **2 of
     2 times with the original wrapper restored, root applied and the core
     started** (once observed auto-starting at boot without opening an app).
   - Whether the edit is the cause or merely correlated, a hooked wrapper
     broke the runtime both times, so this route is not usable here.
     Restoring the original (byte-identical, same inode 9669) each time
     brought the runtime back.
   - Note on root timing: the one successful launch coincided with the
     "rooted" notification appearing. The core start appears tied to
     boot-time root patching, not to the wrapper.

2. **Overwriting a core-started binary in place** (keeps the inode's fsecd
   trust; `shrimp` is the ideal target — started last, backgrounded, and
   non-critical, after binder is already up; all core binaries under
   `native/system/bin/` are mode 777 `apps:10011` and writable by devuser,
   so this needs **no root**).
   - The in-place write (`cat probe > shrimp`, preserving inode 9866)
     failed with **`Resource busy`**: `shrimp` is held mapped by a running
     process. The write failed cleanly every time — `shrimp` stayed the
     untouched original.
   - **`slay shrimp` could not stop it:** from the devuser SSH shell, the
     player's processes are visible as `/proc/<pid>` entries but every
     `/proc/<pid>/as` read returns "Operation not permitted", and `slay`
     by name reports "Unable to find process". **The player runs in RIM's
     own namespace as uid 1000, and the ordinary-user shell is not in it.**
   - So the file can only be rewritten while its holder is stopped, and we
     cannot see or signal that holder. The core is up from boot (manual
     SSH always comes up long after), so there is no write window either.

### Verdict

The binder-from-player gate is **still unproven — not failed.** Entry into
the player context is gated by **namespace isolation** that an ordinary
user cannot cross:

- the wrapper route breaks the runtime on this device; and
- the in-place-binary route needs the core's holder stopped, which needs
  root acting *inside the player namespace* — and per the SSH/root notes,
  root here has a minimal trusted PATH and cannot exec our BerryCore-built
  probes as-is, and is uid 0, not uid 1000-in-namespace, so it likely
  fails the binder credential check too.

**Implication for the roadmap:** the Android track's first real dependency
is "run as the player" (a root/namespace problem), *before* any binder
translation, pid virtualisation or ART work. That is an infrastructure
gate, not an emulator gate. The emulator-side signals that *were* testable
(W^X, guest exec) are positive.

**Fully testable without any of this:** whether Linuxemu runs and flips
memory executable inside an ordinary BAR app sandbox — which is all the
"Linuxemu + its own terminal BAR app" goal needs. Today's devuser W^X PASS
is an encouraging early signal for that.

### Device left clean

`shrimp` and the wrapper were verified byte-identical to their originals
(same inodes) and the core healthy (`/dev/binder` present). The spike's
inert leftovers are confined to our own dirs: the probe binaries and
`shrimp-probe.c`/`shrimp-probe` (a variant of `rim-binder-probe` that
writes its report to a file), plus `shrimp.orig` and the wrapper backup
under the dev checkout's `build/`.

## 2026-11-17 — tmux attach freeze: QNX drops SCM_RIGHTS on a full receiver

Root cause of attached tmux stalling (and freezing Term49), found with
native QNX probes and confirmed in the emulator:

- **Native QNX loses descriptor-bearing AF_UNIX stream messages.** QNX's
  stream defaults are `SO_SNDBUF` 7168 and `SO_RCVBUF` 5120, so a sender can
  queue more unread data than the receiver holds. A `sendmsg` carrying
  `SCM_RIGHTS` that no longer fits the receiver is **dropped with its
  payload** while `sendmsg` reports success (the classic BSD
  `sbappendcontrol` failure path). Linux never loses it.
- Measured with `native-probes/unix-rights-pressure.c` variants: an fd frame
  sent behind ≤2000 unread bytes always arrives; behind 4000 bytes a 16-byte
  frame fits but a 1968-byte one is dropped; behind 5893 bytes the 16-byte
  frame is dropped. It doesn't depend on the signal handler, a tty fd,
  the control-buffer size or the record size. Draining first avoids it.
- The 2026-10-14 note that native tests "receive both descriptors and every
  payload" was wrong: parent and child shared one terminal and the output
  interleaved. With separate logs, native QNX loses the frame too.
- tmux's identify handshake is exactly this pattern: ~5.8 KiB of plain
  frames, then the terminal fds. The server never receives them and both
  ends wait forever.
- The earlier mitigation (raising the *sender's* `SO_SNDBUF` to 64 KiB) was
  the wrong side and made it worse (more unread backlog allowed).
- **Fix:** every AF_UNIX stream/seqpacket socket Linuxemu creates gets a
  256 KiB `SO_RCVBUF` (`socket`, `socketpair`; accepted sockets inherit it
  from the listener). Native confirmation: a 256 KiB receive buffer set on
  the listener delivered both fds in 9/9 runs, including a delayed receiver.
  The `SO_SNDBUF` adjustment was removed.
- **Evidence:** new guest test `unix-rights-backlog` (5893 unread bytes,
  then 16 bytes + an fd, drained with `MSG_DONTWAIT`): old core exit 124
  (frame lost) 3/3, fixed core exit 0 5/5. Real attached
  `tmux new-session` with `TERM=xterm-256color` in an SSH pty: fixed core
  attaches (`CLIENTS=1`), runs the pane and exits 0 (twice); old core hangs
  until a watchdog kills it (137). Full device regression on the fixed core:
  14/14, 0 failures.
- **Residual:** a receiver that leaves more than 256 KiB unread can still
  lose an fd frame (Linux would block the sender instead). Not yet
  confirmed on the physical Term49 terminal (tested over an SSH pty).

## 2026-11-17 — Phase 1: virtual file-descriptor layer (approach B)

Guest fd numbers stay native QNX numbers. A new record table
(`src/guest_fd.c`) attaches an optional shared, reference-counted object
to a number. Objects are identified by their backing fd's
`(st_dev, st_ino)`, measured unique per pipe on QNX and stable across
`dup` and `SCM_RIGHTS`. A record whose number was reused behind the
table's back is dropped when it's next used. It replaces the fixed
`fd_paths`, `directory_streams` and `eventfd_write_peers` arrays.

**Defects fixed, each with a guest test that failed first:**

- **Fds ≥ 256 lost their path:** `getdents`, `fchdir` and `*at` returned
  EBADF (`fd-path-records`, exit 131 → 0).
- **`dup` family on the wake eventfd** returned EOPNOTSUPP, and its write
  end used a guest-visible low fd (`wake-eventfd-dup`, 142 → 0). The write
  end now lives in the hidden range.
- **Records were lost across exec**, so inherited directory fds and
  eventfds broke. They're now carried in a hidden `LINUXEMU_FD_RECORDS`
  variable (`fd-exec-carry`, 2 → 0).
- **getdents' directory stream kept a guest-visible fd.** QNX has no
  `fdopendir`, so no stream is kept between calls: the saved position
  resumes a fresh one (`getdents-chunks`, 164 → 0).
- **A guest close-all loop could close emulator fds.** The guest's
  `RLIMIT_NOFILE` is now virtual, at the hidden base: **936** on the
  Passport, where the host limit is 1000/1000 (744 since Phase 3 part 1
  raised the hidden reserve from 64 to 256). close, dup2/dup3, F_DUPFD,
  poll and select refuse hidden numbers (`fd-close-all`, 151 → 0).
- **SCM_RIGHTS adoption, narrow scope.** A received fd whose pipe-backed
  object the receiver already holds (for example, inherited across fork)
  becomes that object again (`fd-rights-adopt`, 3 → 0). Adopting objects
  created after the fork, passed child → parent, or passed between
  unrelated processes is left to Phase 2/9.

**Pre-existing QNX behaviours found and fixed on the way:**

- **QNX `fork()` fails with EBADF** while another thread closes a
  descriptor. A native probe failed 1379 of 2000 forks under pipe/close
  churn. This was the cause of the intermittent `run-git-smoke` HTTPS
  failure: 1 in 5 runs on both the Task 3 and Task 4 cores. A failed fork
  creates no child, so Linuxemu retries (`fork-fd-churn`: about half the
  forks failed before, none after; git smoke 0/5 failures afterwards).
- **QNX `fcntl(F_SETFD)` returns the previous flags.** Linux returns 0,
  and guests clearing close-on-exec got 1 back (`fd-path-records`
  double-set check, 136 → 0). `F_SETFD` and `F_SETFL` now return 0.

**Gates:** the stress fixture `fd-stress` covers dup/replace (1000
rounds), fork (200), fork+exec (50) and 4 threads × 2000 racing
`dup`/`close`. The open-fd count must equal the baseline after each phase.
- **Final results on the Passport:**
  - full regression: 0 failures;
  - every new guest test: exit 0;
  - corpus: 7/11 compatible, with every app's stages and
    unsupported-call counts unchanged from the baseline;
  - `fd-stress`: 0 failures in 5 runs. On the Task 3 core it fails with
    exit 5, so the gate catches lost exec carry-over.
- **Known limitations, by design:**
  - Linuxemu's own fds are hidden by number range and refused by the
    guards. They are not truly invisible.
  - Closing an fd while another thread polls it behaves as on QNX, not as
    on Linux.
  - `select()` doesn't translate a typed fd's `poll_fd` yet. No object
    needs it until Phase 3.

## 2026-11-18 — Phase 2: runtime-mapping patch hazard

`linux_mprotect_runtime` runs `arm_patch_range` over the whole range each
time an anonymous runtime mapping becomes executable. It can't tell code
from data, so it may rewrite data words. `guest-tests/jit-patch-hazard.S`
measures this on the Passport (not part of any regression runner):

- **Data corruption: present.** A RW anonymous page holding the words
  `0xef000000` (`svc #0`) and `0xee1d0f70` (a TPIDRURO read) was flipped RX
  with `mprotect`. At least one word no longer read back intact (the test
  prints `data-changed`). A JIT literal pool with such values would be
  silently turned into traps.
- **Patch-table exhaustion: fixed.** A loop of RW→RX `mprotect` flips over
  one page containing a single `svc` word failed at iteration 4087 of 5000
  (the same on three runs). The cause, confirmed in the source:
  `arm_patch_range` appended a new site for every flip of the rewritten
  `svc` and never looked for the existing one, so the 4096-entry table
  filled and `arm_patch_lookup` kept returning the first, stale entry. Now
  a site at an address already recorded is updated in place. The loop
  completes all 5000 flips (3 of 3 runs; the test now exits 20, for the
  data corruption only).

Before the fix the test exited 21 (the loop failure takes precedence over
exit 20 when both occur). Both results were measured with `cacheflush`
implemented, so `cacheflush` doesn't change them: it never patches.

**Hand-off to Phase 4:** the data corruption remains. The fix is to patch
only real instructions, which
needs code/data knowledge Linuxemu doesn't have for JIT memory. It belongs
with Phase 4's "Thumb and stripped-binary support" patcher work. Until then,
measure Node with `--jitless` if it reaches its JIT and fails because of
this.

**Closed by Phase 4 part 1 (2026-11-22):** anonymous memory made executable
is no longer patched at all (JIT code makes no system calls), so the data
corruption is gone; `jit-patch-hazard` now exits 0 and gates in
`run-linuxemu-smoke`. See "Phase 4 part 1: what anonymous executable
patching was used for".

## 2026-11-18 — Phase 2: QNX facts found while adding syscalls

Found on the Passport as the ordinary user. Each has a guest test or a note
in the code.

- **`dup2` is not atomic against a concurrent `close`.** Racing `dup3` and
  `close` threads produced `EBADF` and `EINVAL`. Linuxemu now takes a
  process-wide lock around `dup2`, `dup3` and `close`, and resets it in the
  fork child.
- **`off_t` is 32 bits.** The core was truncating 64-bit offsets in vector
  I/O, `pread64`, `pwrite64`, `ftruncate64`, `_llseek`, `stat64` sizes and
  `mmap2`. These now use the `*64` calls, and so do `fcntl` record locks
  (`F_GETLK64`/`F_SETLK64`/`F_SETLKW64`) and resource limits
  (`getrlimit64`/`setrlimit64`). With 32-bit `off_t`, `rlim_t` is 32 bits
  and `RLIM_INFINITY` is `0x7fffffff`.
- **No file size cap; the cap was the open flag.** An earlier note said
  qnx6 and exFAT stop a file near 2 GiB. A native probe on qnx6 showed the
  cause: a descriptor opened without `O_LARGEFILE` gets `EFBIG` for a
  write at 3 GiB and `EOVERFLOW` for a seek past 2 GiB. With `O_LARGEFILE`,
  `pwrite64` of one byte at 3 GiB and at 4 GiB + 4096 succeeded, and
  `fstat64` and `pread64` read them back. Linuxemu now opens every guest
  file with `O_LARGEFILE`. The exFAT card was not re-measured.
- **qnx6 is not sparse.** The 3 GiB probe file used 3 GiB of blocks and took
  minutes to write. Even a zero-length `pwrite64` at 4 GiB extends the file
  and zero-fills it, so Linuxemu sends a zero-length `pwrite64` to QNX at
  offset 0.
- **QNX `pwrite` ignores `O_APPEND`.** It writes at the given offset, so
  `pwritev2(RWF_NOAPPEND)` is a plain positioned write.
- **No finite `RLIMIT_FSIZE`.** `setrlimit64(RLIMIT_FSIZE, ...)` returns
  `EINVAL` for every finite value tried (4 KiB to 4 GiB) as the ordinary
  user. `RLIMIT_DATA` and `RLIMIT_CORE` take 4 GiB.
- **Pipes hold 5120 bytes** (`F_GETPIPE_SZ` reports it).
- **`F_SETOWN` and `F_GETOWN` return `ENOSYS`.** Linuxemu answers `EINVAL`.
- **`sysconf(_SC_PHYS_PAGES)` is -1.** `sysinfo` reads total RAM from the
  system page and free RAM from typed memory.
- **`getpriority` and `setpriority` are stubs** that always return 0. Nice
  values are emulated in Linuxemu and carried across `exec`.
- **No parent-death notification.** `PR_SET_PDEATHSIG` is stored and
  reported, never delivered.
- **Run masks.** `_NTO_TCTL_RUNMASK_GET_AND_SET` does not write back the old
  mask; the `_INHERIT` form is needed for `sched_getaffinity`.
- **Anonymous mappings that are read-execute fail with `ENOMEM`**, so
  `mremap` and JIT paths avoid that combination.
- **`ITIMER_VIRTUAL` is `EINVAL`**, and an armed `ITIMER_REAL` doesn't
  survive `exec`.
- **`stat` timestamps are whole seconds**, so `statx` has no nanoseconds.
- **`run-python-smoke` faults.** The phase-gate run hit a python3 SIGSEGV at
  pc `0x60067dc4` in 4 of 4 runs on the new core, and on the pre-phase core
  too. It's a pre-existing fault, recorded in `docs/corpus-results.md` and
  not fixed here.

## 2026-11-19 — Phase 3 part 1: device probes for eventfd and epoll

Passport, ordinary user. Probes: `native-probes/phase3-probes.c` and
`native-probes/probe_epolld.c` (built by `scripts/build-native-probes.sh`).
Raw output of one run of each, back to back (rerun at the Phase 3 part 1
gate so that every line comes from the same run; the verdicts match the
first runs):

```
fifo_note=mkdir /tmp/p3fifo507519170 failed errno=2
fifo_rdwr.tmp=fail:2 (step 2)
fifo_rdwr.disk=ok
fifo_rdwr=ok-disk-only
fifo_rdwr.step=2 (the /tmp failure)
dlsym_control=pthread_mutexattr_setpshared found
dead_owner_plain=ETIMEDOUT
robust_header=PTHREAD_MUTEX_ROBUST not defined
dlsym_setrobust=missing dlsym_consistent=missing
robust_mutex=absent (via dlsym: setrobust missing, consistent missing)
race_note=new pipe reused fd 4 and was written
poll_close_race=n=0 revents=0x0 (POLLIN=0x5 POLLNVAL=0x1000) after 2002ms (blocked until timeout)
rdhup_signal.tcp=n=1 revents=0x1 (POLLIN=y POLLHUP=n POLLRDNORM=y) peek=0 errno=0
rdhup_signal.unix=n=1 revents=0x1 (POLLIN=y POLLHUP=n POLLRDNORM=y) peek=0 errno=0
stat./dev/android/epoll=uid=0(root) gid=0(nto) mode=777
stat./dev/binder=uid=1000(?) gid=10011(?) mode=660
open./dev/android/epoll=ok fd=3
epoll_ctl_devctl=not attempted (protocol recovery out of scope)
```

- **`fifo_rdwr=ok-disk-only`.** `/tmp` is a symlink to `/dev/shmem`, which
  refuses directories (`mkdir` gives `ENOENT`) and FIFOs (`mkfifo` gives
  `ENOENT`, step 2). On the data filesystem (`/accounts/1000/shared/misc`)
  `mkfifo`, `open(O_RDWR|O_NONBLOCK)` and `unlink` work; a written byte makes
  `poll` report `POLLIN`, a read clears it (`poll` with timeout 0 reports
  nothing), and a forked child's write wakes the parent's `poll`. A FIFO
  channel therefore needs a directory on a disk filesystem, not `/tmp`.
- **`robust_mutex=absent`.** The probe's positive control passes
  (`dlsym_control=pthread_mutexattr_setpshared found`, so `dlsym(RTLD_DEFAULT)`
  does search libc), `PTHREAD_MUTEX_ROBUST` is not defined by the SDK
  headers (`robust_header=... not defined`), and `dlsym` finds neither
  `pthread_mutexattr_setrobust(_np)` nor `pthread_mutex_consistent(_np)`.
  What a dead owner does instead: a `PTHREAD_PROCESS_SHARED` mutex in shm
  whose holder `_exit`ed without unlocking was still locked 1 s later
  (`dead_owner_plain=ETIMEDOUT` from a 1 s `pthread_mutex_timedlock`; the
  probe waits no longer than that), so shared state can't rely on a lock
  surviving its owner.
- **`poll_close_race`: `poll` is not woken by a close from another thread.**
  Thread A polling a pipe read end for 2 s was still blocked at the timeout
  (`n=0 revents=0x0` after 2002 ms) although thread B had closed that fd
  after 100 ms and a new pipe reused the number and was written. No
  `POLLNVAL`, and the new pipe's `POLLIN` isn't seen either: the poll keeps
  waiting on the old object.
- **`rdhup_signal`: no `POLLHUP` or `POLLRDHUP`-like bit on half close.**
  After the peer's `shutdown(SHUT_WR)`, a loopback TCP socket and an
  `AF_UNIX` stream socket both report `revents=0x1` for a poll mask of
  `POLLIN|POLLHUP|POLLRDNORM`. `POLLHUP` is clear. On QNX `POLLIN` is 0x5, so
  `revents=0x1` is the `POLLRDNORM` bit alone (the probe's "POLLIN=y" is a
  partial-bit match). `recv(MSG_PEEK)` returns 0, so peer
  shutdown is detected as readable plus a zero-length peek.
- **shm facts (earlier throwaway probe, same day).** As the ordinary user,
  `shm_open` + immediate `shm_unlink` + `ftruncate` + `mmap(MAP_SHARED)` work
  and leave no name in `/dev/shmem`. A `PTHREAD_PROCESS_SHARED` mutex and
  condition variable in that memory work across `fork`. The shm fd passes
  over `SCM_RIGHTS` and the receiver's mapping shares the counter.
- **`/dev/android/epoll`.** With the Android runtime's nodes present
  (`/dev/android/eventfd` dated today, `/dev/binder` and `epoll` dated
  2026-11-18, `/tmp/android_core_started_by_player` present; the ordinary
  user can't read the process list, so the processes themselves weren't
  inspected), `/dev/android/epoll` is owned by root:nto with mode 777 and
  `open(O_RDWR)` **succeeds** as the ordinary user, unlike `/dev/binder`
  (owner 1000, group 10011, mode 660, `EACCES` in the 2026-11-17 spike).
  The `epoll_ctl` devctl was not attempted: identifying it needs protocol
  recovery, which is out of scope.

## 2026-11-19 — Phase 3 part 1: sockets share one (st_dev, st_ino)

Passport, ordinary user, native probes. Each was a throwaway file built with
the SDK gcc and not committed. **Disproves an assumption of the epoll
design:** that the (st_dev, st_ino) recorded at `EPOLL_CTL_ADD` identifies
the file behind an fd number.

**Probe 1 (identity).** It creates two pipes, two `AF_UNIX` socketpairs,
and a loopback TCP listener with two clients and two accepted sockets. It
prints `fstat64`, `iofdinfo(_FDINFO_FLAG_LOCALPATH)` and
`ConnectServerInfo` for each fd. Then it closes one pipe, one socketpair
end, one client and one accepted socket, and creates another of the same
kind on the freed number. Output, trimmed to the identity fields:

```
pipe1 r/w         fd=3,4   dev=0x1 ino=0x10655430 mode=010666
pipe2 r/w         fd=5,6   dev=0x1 ino=0x107b8738 mode=010666
spair1 a/b        fd=7,8   dev=0x1 ino=0x30503523 mode=0140000  fdinfo path=/dev/socket/1, /dev/socket/2
spair2 a/b        fd=9,10  dev=0x1 ino=0x30503523 mode=0140000  fdinfo path=/dev/socket/2
tcp listen        fd=11    dev=0x1 ino=0x3050385b mode=0140000  fdinfo path=/dev/socket/2
tcp client1/2     fd=12,13 dev=0x1 ino=0x3050385b
tcp accepted1/2   fd=14,15 dev=0x1 ino=0x3050385b ctime=0
pipe reused num   fd=3     dev=0x1 ino=0x107b8690   (differs from the closed pipe)
spair reused num  fd=3     dev=0x1 ino=0x30503523
tcp reused num    fd=3     dev=0x1 ino=0x3050385b
tcp accept reused fd=7     dev=0x1 ino=0x3050385b
all sockets: rdev=0x0 size=0 nlink=0; fdinfo mode=0140666 ioflag=0x3
  offset=0 size=0; server pid=3706951 chid=2 scoid=1073741934 (coid = fd)
```

What it shows:

- **Pipes:** each pipe has its own `st_ino`, shared by its two ends. A new
  pipe on a reused number gets a different one.
- **Sockets:** every socket of one family has the same (st_dev, st_ino):
  - all `AF_UNIX` sockets are `0x1/0x30503523`;
  - all TCP sockets (listening, client and accepted) are `0x1/0x3050385b`.
- **Nothing else tells two sockets apart.** That covers `st_rdev`,
  `st_size`, `st_nlink`, the `iofdinfo` fields (path is only
  `/dev/socket/N`) and the server connection info.

So a stale epoll item can't be found by identity when one socket replaces
another on the same number.

Linuxemu now gives every guest fd number an epoch, kept in `guest_fd.c`.
It is bumped whenever the number is closed, replaced by dup2/dup3, or
handed out again. Each epoll item records its number's epoch at ADD, and
(st_dev, st_ino) stays as a second check. The `epoll-concurrent` fixture's
check 33 pins this case. The Task 5 core, which used identity alone, fails
it (exit 33); the Task 6 core passes it.

**Probe 2 (close of a polled socket).** Thread A polls an accepted TCP
socket and an idle pipe. Thread B closes the socket after 50 ms, accepts a
pending connection onto the same number and writes to it. Output:

```
round 0 blocked poll: n=1 revents fd6=0x41 x=0x0
closer: accepted fd=6 (old 6)
round 0 fresh poll: n=1 revents fd6=0x1 x=0x0
```

So `poll()` **is** woken when another thread closes a *socket* it watches.
It reports `POLLRDNORM|POLLHUP` (0x41) as the close happens, before the
accept. A pipe behaves the other way: the `poll_close_race` result above
shows no wake at all. A poll that starts after the replacement sees the new
socket (0x1).

For epoll, a closed watched socket therefore makes the waiter look at the
number at once. That number may already name the new socket, so the close
hook and the epoch must retire the item before the native close.

## 2026-11-19 — Phase 3 part 1: QNX poll() shows no hangup at pipe EOF

Passport, ordinary user, a native probe built with the SDK gcc (throwaway,
not committed). It polls a pipe's read end with `POLLIN|POLLRDNORM` and
with events 0, reads `FIONREAD` and `fstat`, at each step: open and empty,
data written, writer closed with data left, data read, and a pipe whose
writer closed before any write. Then a write end whose reader closed, and
an `AF_UNIX` stream socket after the peer's `shutdown(SHUT_WR)`. Output
(QNX bits: `POLLRDNORM` 0x1, `POLLWRNORM` 0x2, `POLLIN` 0x5, `POLLERR`
0x20, `POLLHUP` 0x40):

```
open-empty:           poll=0 revents=0x0 fionread=0 fifo=1 mode=010666
open-data:            poll=1 revents=0x1 fionread=2
closed-data:          poll=1 revents=0x1 fionread=2   (writer closed)
closed-empty:         poll=1 revents=0x1 fionread=0   (data read; read() then returns 0)
never-written-closed: poll=1 revents=0x1 fionread=0
  (events=0 on each of these: poll=0 revents=0x0)
writer-reader-gone:   poll=1 revents=0x2              (no POLLERR)
sock-shutwr:          poll=1 revents=0x1 fionread=0 fifo=0 sock=1 mode=0140000
sock peek (1 byte, MSG_PEEK|MSG_DONTWAIT) = 0
```

What it shows:

- **QNX never reports `POLLHUP` on a pipe's read end** when the last
  writer closes, with or without data left, and not even with events 0.
  It reports only readable. Linux reports `POLLHUP`, and `POLLIN` only
  while data remains.
- **An empty pipe at EOF is the only empty pipe QNX calls readable**
  (`FIONREAD` 0), so that state can be recognised. With data left, nothing
  shows that the writer is gone.
- A write end whose reader closed shows only `POLLWRNORM`; Linux adds
  `POLLERR`. Not handled.
- A socket after `SHUT_WR` looks the same as a pipe at EOF (readable,
  `FIONREAD` 0), so the EOF rule is limited to `S_ISFIFO`.

Linuxemu now reports a pipe read end that QNX calls readable with
`FIONREAD` 0 as `POLLHUP` without `POLLIN` (`linux_poll_pipe_hangup`), in
`poll`/`ppoll` and in epoll (`EPOLLHUP`), as Linux does for an empty pipe
with no writers. Known limit: with unread data left, the hangup shows only
once the data is read. The `epoll-modes` fixture's check 18 pins this.

## 2026-11-19 — Phase 3 part 1: other QNX facts found while adding eventfd and epoll

Passport, ordinary user, native probes and builds (throwaway probes, not
committed). Each fact is pinned by a guest test or a note in the code.

- **No inline 64-bit compare-and-swap with the SDK compiler.** GCC 4.6.3
  (`-march=armv7-a`) compiles `__sync_val_compare_and_swap` on a
  `uint64_t` to a call to `__sync_val_compare_and_swap_8`, which the QNX
  `libgcc.a` doesn't have, so the link fails:

  ```
  00000000 <cas64>:  0: eafffffe  b  0 <__sync_val_compare_and_swap_8>
  cas64.c:(.text+0x0): undefined reference to `__sync_val_compare_and_swap_8'
  ```

  The eventfd counter therefore uses an inline `ldrexd`/`strexd` loop
  between `dmb` barriers (the Linux kernel's `atomic64_cmpxchg` sequence).
  `nm` of the core lists no `__sync*` or libatomic symbol. The 32-bit
  `__sync` builtins are inline (`ldrex`/`strex`).
- **`POLLHUP` on a full peer close.** QNX does report a stream socket's
  hangup once the peer has closed completely, but not on a half close or on
  pipes. QNX bits: `POLLRDNORM` 0x1, `POLLWRNORM` 0x2, `POLLHUP` 0x40,
  `POLLNVAL` 0x1000.

  | Case | revents | `recv(MSG_PEEK)` |
  | --- | --- | --- |
  | stream socketpair, open | 0 | -1 `EAGAIN` |
  | peer fully closed, events `POLLIN` | 0x41 | 0 |
  | peer fully closed, events 0 | 0x40 | 0 |
  | peer fully closed, events `POLLIN\|POLLOUT` | 0x43 | 0 |
  | peer wrote 1 byte, then closed | 0x41 | 1 |
  | peer `shutdown(SHUT_WR)` only | 0x1 | 0 |
  | both sides `SHUT_WR` | 0x43 | 0 |
  | datagram socketpair, peer closed | 0x1 | -1, errno 254 |
  | pipe read end, writer closed | 0x1 | — |
  | pipe write end, reader closed | 0x2 | — |
  | closed fd in the set | 0x1000 | — |

  So `EPOLLHUP` on a closed stream peer needs no emulation. Pipes are
  covered by the pipe EOF entry above.
- **A pipe's write end reports `POLLRDNORM` while the pipe holds data.**
  Linux never reports `POLLIN` on a write end. `epoll-basic` registers
  write ends with events 0 so its checks don't depend on it.
- **QNX `select()` works above its `FD_SETSIZE` of 256.** With a large
  enough set, a pipe at fd 800 is reported correctly, empty (0) and with
  data (1). Hiding the per-thread signal-wait pipe put it at 744 or above,
  where `pselect6` had refused it (`EMFILE`, `signal-queue-wait-syscalls`
  exit 8). Linuxemu's host fd sets are now 4096 bits.
- **`msync(MS_ASYNC)` tells mapped from unmapped memory.** An unmapped page
  or NULL gives `ENOMEM`; bss, stack, text and `mmap` pages give 0.
  `epoll_wait` uses it as the `EFAULT` fallback for guest memory the
  loader doesn't track. It shows that a page is mapped, not that it is
  writable.
- **A `poll()` busy loop costs less CPU than it seems.** A wait spinning
  on a pipe for 200 ms used only 50 to 70 ms of
  `CLOCK_THREAD_CPUTIME_ID`, because most of each round trip is QNX's pipe
  manager (another process) answering the poll; a sleeping wait uses 0 to
  1 ms. The `epoll-nesting` spin detector (check 17) uses a 20 ms
  threshold for that reason.

## 2026-11-19 — io-pkt crashed under the signal-wait channel stress test

Passport, ordinary user, branch `phase3a-events` at 265f24f. The
signal-wait channel was then a self-connected loopback UDP socket per
thread, written by the emulator's host signal handler during masked waits.
An outside report on a Go-on-QNX port said io-pkt misbehaves when
Unix-domain socket operations (bind, unlink, `SCM_RIGHTS`) are interrupted
by signals, so `guest-tests/iopkt-signal-stress.c` was written to load
those windows: 8 waiter threads in masked `ppoll`/`epoll_pwait` and blocking
eventfd reads, AF_UNIX stream ping-pong passing a pipe fd by `SCM_RIGHTS`
every message, TCP loopback ping-pong, short-lived threads that do a masked
`ppoll` and an AF_UNIX bind/unlink and exit, an AF_UNIX path
bind/listen/close/unlink loop, and a signaller sending `tgkill` to every
live thread about every 100 us.

- The first run (10 s, `build/linuxemu`, socket channel) printed nothing.
  At 16:32:16 GMT the system log recorded `IopktMonRun: io-pkt process
  dies` and `io-pkt crashed possibly`, and left
  `/var/log/io-pkt-v6-hc.core`. Wi-Fi never came back (ssh and ping
  failed). The phone was shut down with the power key from the menu at
  16:37:24 and booted again at 16:39.
- Not thermal: `limit_device_to_shutdown:0`, `wifi_temp_nominal:1`, and the
  PON reasons showed no thermal cause.
- An ordinary user can take down the whole network stack this way; the
  network stays down until reboot.
- **Trigger not yet isolated.** The test combined the UDP channel written
  from signal handlers (io-pkt messages sent from a handler while the
  same thread may be inside its own io-pkt call) with AF_UNIX
  `SCM_RIGHTS` and path bind/unlink under constant signals. Which part
  does it is unknown.
- Action: the signal-wait channel is a persistent hidden pipe again
  (pipe-manager, not io-pkt), so a signal handler never sends io-pkt a
  message. The concurrently-waiting thread limit returns to about 127.
  The stress fixture and `scripts/run-iopkt-stress.sh` are kept for
  isolating the trigger and are not part of the regression; run them only
  with someone at the phone to reboot it.
- The same test passed natively on Linux (x86, 8 s, all classes
  progressed, no integrity failures).

## 2026-11-19 — Phase 3 part 2: device probes for timerfd and signalfd

Passport (QNX 8.0.0), ordinary user. Probe: `native-probes/phase3b-probes.c`
(built by `scripts/build-native-probes.sh`, bounded by `alarm(60)`; no signal
handler touches io-pkt). Raw output of the final run (every value below is
**measured**; earlier runs of the first probe version agreed on the
sigwait, accuracy and clock verdicts):

```
sigwait_collect=ok
# sigwait handler_ran=0 err=0,0,0
sigwait_siginfo=kill(pid=54194178,uid=0,code=0,value=0);sigqueue(pid=54194178,uid=0,code=-2,value=42);child_kill(pid=54198479,uid=0,code=0,value=0)
# expected: self pid=54194178 uid=101431000, child pid=54198479; SI_USER=0 SI_QUEUE=-2
pulse_timer_accuracy=2550,5124 (monotonic relative median_us,p99_us; realtime absolute 1546,3257; lateness vs ideal, 200 x 10 ms)
pulse_coalescing=queued,tick_limited (100us/50ms=50 of 500; 100us/100ms=100 of 1000; 5ms/50ms=10 of 10; overrun=0,0,0)
monotonic_in_sleep=unknown
# monotonic_in_sleep cannot force screen-off sleep unattended
# clock_settime(REALTIME)=fail errno=1; settimeofday errno=1; uid=101431000; offset drift across calls ns=0
# procmgr_event_notify_add(PROCMGR_EVENT_TOD) = 1 errno=0
# spurious TOD pulse after registration: 0
# procmgr_event_trigger(TOD)=0 errno=0, pulse delivered=1
realtime_change_detect=procmgr_event_tod_unverified (registration ok, only a manually triggered pulse delivered; no real clock change possible, clock_settime errno=1)
```

- **`sigwait_collect=ok`.** With SIGUSR1 blocked in every thread (main, two
  idle threads, the waiter) and collected by the waiting thread
  (`sigtimedwait`, 1 s limit), a process-directed `kill`, a `sigqueue` and a
  fork child's `kill` were all taken by it, and the installed handler never
  ran.
- **`sigwait_siginfo`.** `si_pid` is the sender's QNX pid (correct for self
  and child), `si_code` is `SI_USER` (0) for `kill` and `SI_QUEUE` (-2) for
  `sigqueue`, and `si_value` carries 42. **`si_uid` is 0 in all three cases**
  although the sender's uid is 101431000: the sender uid is not reported
  by `sigwaitinfo`/`sigtimedwait`. signalfd `ssi_uid` cannot be filled from
  it.
- **`pulse_timer_accuracy`** (median, p99 lateness in microseconds, 200
  pulses of a 10 ms periodic `SIGEV_PULSE` timer): `CLOCK_MONOTONIC`
  relative 2550/5124; `CLOCK_REALTIME` absolute 1546/3257. Lateness is
  millisecond-scale (an earlier run gave 2415/5626 and 705/3903). Minimum
  and maximum lateness were not printed.
- **`pulse_coalescing=queued,tick_limited`.** Three runs separate a tick
  limit from a queue cap: a 100 us periodic timer over a 50 ms sleep gave
  50 pulses and over a 100 ms sleep gave 100 (a 50-entry cap would give 50
  both times), so the rate is about one pulse per 1 ms; a 5 ms timer over
  50 ms gave 10 of 10 (queued, not merged). `timer_getoverrun` was 0 in all
  three. Pulse count cannot give the expiration count for sub-tick periods;
  compute expirations from the clock.
- **`monotonic_in_sleep=unknown`.** A screen-off device sleep cannot be
  forced unattended; not measured.
- **`realtime_change_detect=procmgr_event_tod_unverified`.** As an ordinary
  user `clock_settime` and `settimeofday` fail with `EPERM` (errno 1), so a
  real clock change could not be produced. The SDK header `sys/procmgr.h`
  defines `PROCMGR_EVENT_TOD` ("time-of-day changed");
  `procmgr_event_notify_add` with a pulse event is accepted (returns id 1),
  no spurious pulse arrives, and `procmgr_event_trigger(PROCMGR_EVENT_TOD)`
  delivers the pulse. Registration and delivery of a manually triggered
  pulse are verified; delivery on a real clock change is not. A grep of
  `time.h`, `sys/neutrino.h` and `sys/procmgr.h` in the SDK for clock-change
  and time-change names found no other notification mechanism.

## 2026-11-19 — Phase 3 part 2: signal masks in handlers and real-time queueing (signalfd task)

Passport (QNX 8.0.0), ordinary user. Native probes written while building
signalfd (Task 4); not committed (one-off `pthread_sigmask`/`sigqueue`
programs).

- **A mask change inside a signal handler does not survive the handler's
  return.** Neither `pthread_sigmask` in the handler nor editing the
  handler's `ucontext_t` `uc_sigmask` (which QNX leaves zeroed) changes the
  mask after return: 0 of 4 combinations kept SIGUSR1 blocked.
  `SignalReturn` restores the mask saved in the frame QNX builds for the
  handler, `struct _sighandler_info` (`sys/neutrino.h`): the saved
  `sigset_t` is the start of `data[]`, right after `siginfo_t`, `handler`
  and `context` (offset 48). Writing there does persist (USR1 blocked
  after return = 1).
- **Consequence for Linuxemu:** syscalls run inside the SIGILL trap handler,
  so a guest `sigprocmask` never reached the host thread. A guest that
  blocked a signal and then received it either had the host handler queue
  it (guest handler installed) or was killed by the default action:
  `block SIGUSR1; kill(getpid(), SIGUSR1)` ended the process with SIGUSR1
  on the pre-Task-4 core (exit 144, with and without a second thread). The
  signalfd design assumed the host mask followed the guest's.
- **Fix (Task 4):** after `rt_sigprocmask` and `sigreturn` the trap writes
  the guest's mask into its own frame's saved mask
  (`guest_signal_apply_frame_mask`). A start-up self-check
  (`guest_signal_frame_probe`: a handler on SIGEMT must find a known mask
  at that offset, and SIGUSR2 written into it there must be blocked after
  return) enables it; if the layout ever differs the old behaviour stays
  and `LINUXEMU_DIAGNOSTICS` reports `signal-frame-mask`. Because the host
  mask now follows the guest's, `execve` (run inside the trap) passes the
  blocked set on, as Linux does, and the new image seeds its guest mask
  from the host mask at start-up. The same probe program
  shows the saved mask also carries QNX's always-masked top eight signals.
- **Real-time signals queue only with `SA_SIGINFO`.** With SIGRTMIN+3
  blocked and three `sigqueue`s, a zero-timeout `sigtimedwait` loop took 1
  with `SIG_DFL` and flags 0, 3 with `SIG_DFL` + `SA_SIGINFO`, 0 with
  `SIG_IGN` + `SA_SIGINFO`. Linux always queues them, so Linuxemu now gives
  real-time signals at the default action `SA_SIGINFO` (at start-up, in
  `rt_sigaction` and for the diagnostics handlers).
- **`sigwaitinfo` with `SIG_DFL`:** a thread blocking all signals in
  `sigwaitinfo({SIGUSR1, SIGRTMAX+8})` receives a process-directed SIGUSR1
  whose action is the default (the Task 1 probe had a handler installed),
  and `pthread_kill(thread, SIGRTMAX + 8)` (one of the top eight,
  always masked) wakes it with 64. signalfd's collector uses that signal
  to re-arm.

## 2026-11-20 — Phase 3 part 2: QNX drops pending signals at execve

- **Probe (native, Passport):** a process blocks SIGUSR1, forks; the child
  makes SIGUSR1 pending (`sigpending` shows it), then `execl`s itself. In
  the new image `sigpending` no longer holds SIGUSR1, whether it was sent
  with `kill(getpid())` or `pthread_kill(pthread_self())`. Linux keeps the
  pending set across `execve` (the calling thread's and the process's).
- **Consequence:** the design's plan for `exec` (re-raise the process queue
  just before the host `execve`, so the signals wait in the QNX kernel)
  cannot work, and every guest signal pending at `execve` was lost. Seen
  through Linuxemu too: `signalfd-semantics` check 32 got exit 1 (no
  handler run in the new image) on the Task 4 core.
- **Fix (Task 5):** the exec carries the Linux numbers of the signals
  pending for the caller (host `sigpending`, the thread's queue, the
  process queue) in `LINUXEMU_GUEST_PENDING`; the new image raises each
  again at start-up under the inherited blocked set, before the frame
  probe, which no longer unblocks anything Linuxemu started with. One
  instance each: sender details, `sigqueue` values and real-time counts
  are lost.
- **Task 6:** the carry keeps two sets. Signals pending for the process
  (host `sigpending`, which on QNX doesn't separate thread from process,
  and the process queue) are raised again with `kill(getpid())`, so the
  new image's signalfd collector can take them; signals only in the
  calling thread's queue are raised at the main thread.
- **Unguarded window:** a signal the collector takes after the exec's
  snapshot of pending signals and before the host `execve` is not in the
  carry, and the QNX kernel drops it at `execve`, so it is lost. Nothing
  guards that window.

## 2026-11-20 — QNX native inotify (Phase 3 part 3 probes)

Passport (QNX 8.0.0), ordinary user (uid 101431000). Probes:
`native-probes/phase3c-probes.c` (run twice: plain, and with `more`) and
`native-probes/phase3c-facts.c`, built warning-free by
`scripts/build-native-probes.sh` (`-Wall -Wextra -O2`; `phase3c-facts` links
`-lsocket`). The fixture directories were under the dev tree's `build/` (qnx6).
All three runs ended `probe_done=1` with no `probe_guard`. Every value below
is **measured** in this run unless marked otherwise; they agree with the
earlier design run.

Key evidence lines:

```
native_inotify_symbols=init:yes add:yes rm:yes
fsnotify_open=rdonly:3/0 rdwr:-1/13
fsevents_open=rdonly:3/0 rdwr:-1/13
ionotify_dir=ret:0xffffffff errno:22
rename_cookie_qnx6=paired from=8799 to=8799
subdir_qnx6=none
nonblock_read=setfl:0 ret:0 errno:0
poll_ready=ret:1 revents:0x1 latency_us:259339
small_read=ret:-1 errno:22
readd_same_wd=yes first:1 second:1
oneshot=wd1 [wd1 CREATE c0 l16 'o1'] [wd1 IGNORED c0 l0 '']
overflow=events:2069 q_overflow:yes
scan_cost_us=4178000 entries:1003
delivery_latency_us=n:40 min:7000 median:253000 p90:255000 max:255000
blocking_read_empty=ret:-1 errno:4 waited_ms:2001
blocking_read_wake=ret:32 waited_ms:581
fork_shared_queue=child_read:32 parent_after:none
# add_watch(/dev/shmem)=-1 errno=25   (/tmp, /pps, /proc likewise; qnx6, /base/bin, sdcard, / succeed)
err_enoent=ret:-1 errno:2
err_zero_mask=ret:1 errno:0
err_bad_wd=ret:-1 errno:22
onlydir_on_file=ret:-1 errno:20
fionread=ret:0 errno:0 value:32
dont_follow=ret:2 errno:0 [wd1 IGNORED c0 l0 '']
max_instances=300+ errno=0
max_watches=2000+ errno=0
identity=a:1/871157257 mode:0220664 rdev:1 b:1/871157257 dev_fsnotify:1/871157257 rdev:1 same_ab:yes same_dev:yes
# /dev/null identity=1/2 same_as_inotify:no
exec_survives=events
# rights sendmsg=1 errno=3
# rights child recvmsg=-1 errno=13 flags=0x0 controllen=16
rights_delivers=no_events
# fionread_full=65536
overflow_record=wd:-1 mask:0x4000 cookie:0 len:0 position:1
# overflow total_records=2049 overflow_records=1
```

- **Access and records.** libc exports `inotify_init`, `inotify_add_watch`
  and `inotify_rm_watch`; there is no `inotify_init1`. `/dev/fsnotify` and
  `/dev/fsevents` open read-only for us, `O_RDWR` gives `EACCES` (13).
  `struct inotify_event` is Linux's: 16-byte header, same mask bits, names
  NUL-padded to a multiple of 16 (`len` 16 for short names). Watch
  descriptors count from 1 per instance; re-adding a path returns the same
  wd. On qnx6 the events match Linux: `CREATE`, `OPEN`, `ACCESS`, `MODIFY`,
  `ATTRIB`, `CLOSE_WRITE`, `CLOSE_NOWRITE`, `DELETE`, `ISDIR`,
  `MOVED_FROM`/`MOVED_TO` with a shared cookie, `DELETE_SELF` then
  `IGNORED`, `IGNORED` after `inotify_rm_watch`. Subdirectory changes are
  not reported to the parent watch; changes by a forked child are.
  `IN_ONESHOT`, `IN_MASK_ADD`, `IN_ONLYDIR` and `IN_DONT_FOLLOW` work
  natively; the queue overflows (`IN_Q_OVERFLOW`) at 2,048 events. Blocking
  read with nothing queued is ended by a signal (`EINTR`) and woken by an
  event; a too-small buffer gives `EINVAL`; `FIONREAD` reports queued bytes;
  a forked child shares the queue. At least 300 instances and 2,000
  watches (the probe's caps; no limit was hit).
- **Five differences from Linux.** (1) A nonblocking read of an empty queue
  returns 0, not `EAGAIN`. (2) A zero mask is accepted (wd returned), Linux
  gives `EINVAL`. (3) Watches on `/dev/shmem`, `/pps` and `/proc` fail with
  `ENOTTY` (25); the probe's `/tmp` on the device also failed that way
  (it is not the guest's `/tmp`, which is the rootfs's qnx6 `tmp`). (4)
  Delivery is batched: median 253 ms, p90/max 255 ms over 40 trials, with a
  few at 7-39 ms when a batch boundary was near. (5) Background system
  processes open files and directories after changes, so `OPEN`/
  `CLOSE_NOWRITE`/`ACCESS` watches see extra, genuine events.
- **Device nodes can hang the call.** Measured 2026-11-20 during Task 2 with
  a scratch probe (5 s `alarm`): native `inotify_add_watch` on `/dev/null`,
  `/dev/ttyp0` and `/dev` returned `ENOTTY`, `/dev/tty` `ENXIO`, but on
  `/dev/ttyp1` and `/dev/ttyp5` it blocked (REPLY-blocked on the fsnotify
  server) until the signal arrived. Linuxemu therefore refuses character
  and block devices with `EOPNOTSUPP` before the native call.
- **FIFOs hang the call too; sockets give `ENOTTY`.** Measured 2026-11-20
  with `phase3c-probes … special` (3 s interrupting `alarm`), on a qnx6
  directory: native `inotify_add_watch` on a FIFO blocked until the alarm
  (-1, `EINTR`, 3,003 ms); on a bound unix socket's path it returned -1,
  `ENOTTY` in 13 ms. Linuxemu refuses both, like devices, with
  `EOPNOTSUPP` before the native call.
- **Identity, exec, dup, `SCM_RIGHTS`.** `fstat` of two inotify fds returns
  the same `st_dev`/`st_ino` as `stat("/dev/fsnotify")` (1/871157257, mode
  `020664`); `/dev/null` differs, so an inotify fd is recognised by that
  comparison but two instances cannot be told apart. The native fd survives
  `execve` and keeps delivering events. `SCM_RIGHTS` fails natively:
  `sendmsg` returns 1 but the receiver's `recvmsg` fails with `EACCES` (13)
  and the data is lost. `dup`/`F_DUPFD`/`dup2` working natively was reported
  by the design run; these probes do not exercise them (not re-measured
  here; the fork result above shows the open-file description is shared).
- **Overflow record.** `wd` -1, mask `IN_Q_OVERFLOW` (0x4000), cookie 0, len
  0, as Linux. It is queued **first** (position 1 of 2,049 records), ahead
  of the 2,048 queued events; Linux appends it at the end. `FIONREAD` on a
  full queue reported 65,536.
- **Cost of scanning.** `readdir` + `lstat` over a 1,003-entry directory
  took 4,178,000 us (4.2 s), and directory `st_mtime` has whole-second
  resolution (1795182207 -> 1795182208), so a stat-scanning fallback is not
  viable.
- **`ionotify` returning `EINVAL`.** `ionotify()` on a directory fd returns
  -1 with `EINVAL` (22): there is no other native change-notification path.

## 2026-11-20 — Phase 3 part 3 gate: inotify-tools and the Python start-up crash

Passport (QNX 8.0.0), ordinary user, core `13eac1ec…` (`phase3c-inotify` at
`bd17b41`).

- **inotify-tools works on the native backend.** In the corpus run,
  `inotifywait` saw the created file (basic), all four files from four
  concurrent `touch` jobs (concurrent) and exited on `SIGTERM` (shutdown),
  with no unsupported call in its diagnostics report. The corpus waits of
  2 s comfortably cover QNX's ~250 ms batching.
- **The python3 start-up SIGSEGV is still intermittent.** The first full
  regression failed only `run-python-smoke`: python3 died before its first
  check (`fatal signal=0x0000000b pc=0x11210964 address=0x79616dcc`). Then:

  | Runs | Core | Result |
  | --- | --- | --- |
  | `run-python-smoke` alone, fresh install each, 5 times | part 3 | 1 failed (`pc=0x60067dc4 address=0x00000000`), 4 passed |
  | `run-python-smoke` alone, fresh install each, 5 times | pre-phase (`9a0f5844…`) | 5 passed |
  | the smoke's Python workload on one install, alternating cores, 15 rounds | each | 15 of 15 passed per core |
  | second full regression | part 3 | passed (`linuxemu_full_regression_failures=0`) |

  The isolated failure's `0x60067dc4`/address 0 signature is the one
  Phase 2 recorded on 2026-11-18, which also failed on that phase's
  pre-phase core; the regression failure's signature differs (nonzero
  fault address). Treating both as one crash is an inference from the
  matching conditions, not shown. Every
  failure so far was the first Python run after a fresh install; none was
  seen on a kept install. The sample doesn't separate the two cores (2 of
  7 against 0 of 5), Python's start-up has no inotify use, and the part 3
  code on its path is one `stat` of `/dev/fsnotify` at start-up. The
  cause is not isolated yet.

## 2026-11-20 — QNX socket async I/O (Phase 3 part 4 probe)

Device: BlackBerry Passport (QNX 8.0.0 kernel string, 10.3.1 SDK), ordinary
user. Probe: `native-probes/phase3d-sigio.c` (`build/native-probes/phase3d-sigio`).
Each case runs in its own forked child with a 3 s alarm; `si_fd` does not exist
in QNX `siginfo_t`, so the signal's `si_signo`/`si_code`/`si_value` are
recorded. QNX headers do not define `FIOASYNC`; the probe uses the BSD value
`0x8004667d` (`_IOW('f', 125, int)`), which the QNX socket stack accepted.
QNX `O_ASYNC` is `0x10000`. Native pids are large (about 7.7e8).

| Case | FIOASYNC | F_SETOWN(getpid) | F_GETOWN | F_GETFL O_ASYNC | peer event delivers SIGIO |
| --- | --- | --- | --- | --- | --- |
| AF_UNIX SOCK_STREAM | 0 | 0 | pid | 1 | yes (22, code 0, value 0) |
| AF_UNIX SOCK_DGRAM | 0 | 0 | pid | 1 | yes |
| TCP loopback (accepted end) | 0 | 0 | pid | 1 | yes |
| TCP listening (pending connect) | 0 | 0 | pid | 1 | yes |
| UDP loopback | 0 | 0 | pid | 1 | yes |
| pty master | 0 | -1 ENOSYS | -1 ENOSYS | 0 | no |
| pipe | 0 | -1 ENOSYS | -1 ENOSYS | 0 | no |

Allow-list (QNX really delivers SIGIO): AF_UNIX stream and dgram, AF_INET
stream (connected and listening) and dgram. Not on the list: pty masters and
pipes (FIOASYNC returns 0 but no signal, and F_SETOWN fails), which is
the "accepting async I/O that will not signal" case Linuxemu must refuse.
All socket families tested are in; no AF_INET6 or other families were probed.

Further answers, all on AF_UNIX SOCK_STREAM:

| Question | Result |
| --- | --- |
| `F_SETFL` with `O_ASYNC` alone (no FIOASYNC) | returns 0, `F_GETFL` shows 0x10000, a peer write then signals (with `F_SETOWN`) |
| Turning it off (`FIOASYNC` 0) | returns 0, flag clears, the next peer write does not signal |
| Owner form | `F_GETOWN` returns exactly the pid given to `F_SETOWN` |
| `F_SETOWN(-getpgrp())` | fails, `EOPNOTSUPP` (103); `F_GETOWN` then reads 0; a peer write does not signal. No process-group owner |
| Peer close | delivers SIGIO (22) |
| fork | the child sees the same owner (the parent's pid) and the flag set; a peer write by the child signals the parent |
| exec after fork | the exec'd child still sees owner = parent pid and the flag set |
| exec in place (pid kept) | owner = own pid and the flag survive `execv`; a peer write after exec delivers SIGIO to the new image once it installs its handler |
| Which thread | with another thread blocked in `read`, the handler ran on that blocked thread, not the main thread (the process is signalled and QNX picks a thread without the signal blocked) |

Consequences for Task 2: pass `FIOASYNC`, `F_SETFL O_ASYNC`, `F_SETOWN` and
`F_GETOWN` straight to QNX for sockets only; refuse non-sockets and a negative
(process-group) owner with a Linux error and a diagnostic; Linux `F_SETOWN`
owners are guest pids and the QNX owner is the native pid, so the owner given
to QNX must be the native pid of the target (own pid at minimum).

## 2026-11-20 — QNX io-pkt SIGIO leak after TCP async (Phase 3 part 4, Ruling 4)

Device: BlackBerry Passport, ordinary user, no reboot during the work.
Probe: `native-probes/phase3d-tcp-sigio-leak.c`
(`build/native-probes/phase3d-tcp-sigio-leak`). Pure native QNX; Linuxemu
not involved.

- `arm`: one TCP loopback connection; `FIOASYNC 1` and `F_SETOWN(getpid())`
  on the accepted socket; one write; close everything; exit.
- `scan`: a **fresh process that never asks for async I/O**. It makes 400
  TCP loopback connections (`SO_REUSEADDR` listener, poll, accept, write)
  with a `SIGIO` handler. Its sockets show no `O_ASYNC` in `F_GETFL` and no
  `F_GETOWN` owner.

Each step runs as a separate process, one after the other:

| Sequence | scans that got SIGIO |
| --- | --- |
| `scan` alone (no async process before it) | 0 of 10 (and 0 of 6 later) |
| `arm` (TCP) then `scan` | 5 of 17 across three sessions of scratch versions, plus 1 of 6 in the final check of the committed probe |
| `arm clear` (`FIOASYNC 0` and `F_SETOWN 0` before close) then `scan` | 2 of 5; `FIOASYNC 0` alone: 2 of 6. Clearing doesn't help |
| all TCP arm variants together | 10 of 34, about 1 in 3 |
| AF_UNIX socketpair `arm-unix` then `scan` | 0 of 4 |

- A scan that is hit gets 3 `SIGIO`s in a burst partway through (round
  110-180 of 400). `si_pid` is the scan process itself, `si_code` 0. A
  watcher process in the same process group gets nothing: the signal goes
  to the TCP-using process, not to a group.
- With `SIGIO` at its default action, the hit process dies (host status
  128+22). That is how it showed up first: `epoll-concurrent`'s TCP checks
  (31, 33, 34) died with exit 150 on both the new core and the pre-phase core
  after async-io fixture runs. The pipe checks never died.
- **Decay:** the state wears off by itself, without a reboot. In one
  sequence, two TCP runs died within about 3 minutes of the last TCP async
  use, and the following runs passed. About an hour after the last arm, 6
  scans got nothing, and the full event smoke then passed.
- Which socket structure io-pkt keeps or recycles is not visible from user
  space. UDP was not tested.

Consequence (Ruling 4): Linuxemu allows socket async I/O on **AF_UNIX
only** (stream and datagram). AF_INET (TCP and UDP) gets `EINVAL` with the
"only supported on AF_UNIX sockets" diagnostic, like AF_INET6, pipes and
ptys. Otherwise one guest's TCP async I/O could kill later, unrelated
processes. nginx asks for `SIGIO` only on its AF_UNIX master/worker
socketpair, and libuv doesn't use `SIGIO`.

## 2026-11-21 — Lost signal wake-up in poll and epoll waits (Phase 3 part 4, found by libuv)

Found by libuv's `spawn_and_ping` (and earlier `spawn_same_stdout_stderr`),
which timed out once in a long chain of runs (exit 124, the log ended at
`close_cb`).

- **Cause.** A guest signal handler runs only when the syscall returns:
  the host handler sees a syscall in progress and queues the signal. The
  signal-wait channel that wakes a blocked wait was open only for waits with
  a signal mask (`ppoll`, `pselect6`, `epoll_pwait` with a mask). libuv calls
  `epoll_pwait` with a NULL mask, so a SIGCHLD that arrived after the guest
  entered the syscall but before QNX `poll()` blocked was only queued.
  libuv's handler never wrote its signal pipe, `waitpid` never ran and, with
  an infinite timeout, the loop slept until the test's 60 s kill. The child
  exits right after closing its stdout, so it often signals just as the
  parent re-enters `epoll_wait`. Plain `poll`, `select` and unmasked
  `ppoll`/`pselect6` had the same window.
- **Evidence.** Fixture check 17 (`libuv-gaps`): a SIGUSR1 handler writes a
  self-pipe that is in an epoll set, a forked process signals once per round
  after a sweeping delay, and `epoll_wait` (2 s) must report the pipe or
  `EINTR`. It failed on the old core in 11 of 11 runs (rounds 5 to 1088)
  and passed on the fixed core. Four parallel pre-fix `spawn_and_ping` loops
  hung 3, 6, 5 and 5 times; in every hang `pidin` showed the process's one
  thread in `SIGWAITINFO` (QNX `poll()` blocked), and a manual `SIGCHLD`
  let the test finish with exit 0, so only the wake-up was lost.
- **Fix.** `poll`, `ppoll`, `select`, `pselect6`, `epoll_wait` and
  `epoll_pwait` always open and arm the thread's signal-wait channel (armed
  at once if a signal is already queued), without touching the mask. Limits
  are in `docs/compatibility.md` ("Event waits and signals").
- **Not fixed.** Other blocking calls (`read` on a pipe, `nanosleep`, ...)
  still have the same window between the trap and the QNX block.

## 2026-11-21 — SIGTERM lost right after exec (Phase 3 part 4, found by libuv)

Found by libuv's `kill` (timed out in the full-suite run) and by three
helper processes (`spawn_helper4`) still running under pid 1 after a run,
from `kill`, `process_ref` and `spawn_detached`. Two of them used about 35%
CPU each.

- **Cause: QNX.** A signal that arrives while a process is still being
  exec'd is dropped. Native QNX `sleep` started from `sh` and sent
  `SIGTERM` at once survived 3 of 3 times; native `hello` exited 0. A native
  probe doing what libuv's `uv_spawn` does (a close-on-exec status pipe, then
  `kill(child, SIGTERM)` on its EOF) lost the signal in 4 of 20 rounds.
  Blocking every signal across the exec doesn't help: a blocked, pending
  `SIGTERM` was also dropped (2 of 5 rounds).
- **Why Linuxemu lost it every time.** The status pipe closes at the host
  `execve`, and a Linuxemu image takes longer to start, so libuv's kill always
  fell in the window. From the host, a `SIGTERM` sent at once to a starting
  Linuxemu guest (libuv's helper or busybox `sleep`) was lost 3 of 3 times;
  one sent 50 ms later or more always killed it.
- **Fix.** Plain guest fds marked close-on-exec stay open across the host
  `execve` (`LINUXEMU_GUEST_EXEC_CLOSE`), and the new image closes them just
  before it enters the guest, so the old image's peers see the close only once
  a signal can reach the new image. The same idea natively (the new image
  closes the status pipe itself) killed the child in 20 of 20 rounds. Typed and
  hidden fds keep the host's close-on-exec. Fixture check 18 (`libuv-gaps`)
  fails on the previous core and passes on the fixed one; `kill`,
  `process_ref` and `spawn_detached` pass 5 of 5 with nothing left behind.
- **Side finding.** QNX's `fcntl(F_SETFD)` can return a nonzero value on
  success when it clears `FD_CLOEXEC`; check it with `< 0`, not `!= 0`.
- **Runner.** `run-libuv-smoke.sh` now kills and counts guests of its run
  that are still alive at the end (`libuv_leftover_processes=N`).

## 2026-11-21 — The python3 start-up SIGSEGV is a QNX mmap returning wrong file pages

The `run-python-smoke` crash seen since Phase 0 (`fatal signal=0xb
pc=0x60067dc4 address=0`) became reproducible at this gate: both full
regressions failed on it, and then 10 of 10 fresh-install runs, on the part 4
core and on the pre-phase core alike, so it isn't caused by this part.

- **Where.** `0x60067dc4` is musl 1.2.6's `sysv_lookup` (offset `0x67dc4` in
  `ld-musl-armhf.so.1`, loaded at `0x60000000`): it read `dso->hashtab`, which
  was NULL, as was `dso->ghashtab`. Only `import zlib` crashed (and modules
  that import it: `shutil`, `tempfile`, `http.server`); every other module in
  the smoke imported. The trace showed the zlib extension module mapped (text
  `0xb000` bytes, then its RW segment `MAP_PRIVATE|MAP_FIXED` from file offset
  `0x8000`), then the crash, and `libz.so.1` never opened: musl had found no
  hash table and no `DT_NEEDED`, so its dynamic section read as garbage.
- **Evidence that QNX returned wrong pages.** While it reproduced, a native
  probe mapping the module's offset `0x8000` `MAP_PRIVATE` with
  `PROT_READ|PROT_WRITE`, fixed or not, differed from `pread` of the same bytes
  from byte 0 on (1507 nonzero bytes, against 1243 in the file). The file
  itself matched the apk's sha256.
- **Not established: the trigger.** The state cleared within a few minutes
  on its own; afterwards `PROT_READ` and RW mappings of every page matched,
  `import zlib` worked, a fresh install (same inode, 206679) worked, and
  `run-python-smoke` passed 3 of 3. A native probe of inode reuse (write, map,
  unlink or rename or rewrite, write again, map) found no stale page in 150
  rounds, although `unlink` reused the inode 48 times in 50. Leftover helper
  processes were ruled out (killed before the 10 failing runs).
- **Worked around.** Linuxemu used to pass private file mappings that are
  not executable straight to QNX. Writable ones are now copied in with
  `pread`, as executable ones already were, so a data segment no longer comes
  from QNX's file mapping. Read-only private mappings are still mapped from
  the file. `libuv-gaps` check 19 covers the copy path (contents, zeros after
  the end of the file, private writes not reaching the file), but the bad
  state itself could not be brought back, so the fix is not proven against
  it.

## 2026-11-22 — Phase 4 part 1: what anonymous executable patching was used for

**A Linux `svc #0` that isn't patched runs a QNX kernel call.** Probe
(2026-11-21, native QNX, ordinary user, scratch code not in the repo): a
forked child ran `svc #0` in ARM and in Thumb state with `ip` set to an
invalid kernel-call number (`0x7fff`). QNX's own kernel calls are
`svc 0x51` with the call number in `ip`, returning to `svc + 4` on success
and `svc + 8` on error (libc stubs: `svc 0x51; pop {…, pc}; pop {…, lr};
b <errno path>`). The Linux `svc #0` returned at the error return in both
states: **QNX ignores the `svc` immediate.** An unpatched Linux `svc` is
never trapped; it silently runs whatever QNX call `ip` names. So system
calls can't be caught when they run, and must be patched ahead of time
wherever they can occur.

**What anonymous patching was used for.** Before Phase 4 part 1 stops
patching anonymous memory that `mprotect` makes executable, the check that
reports such memory holding an `svc`-like word (`mprotect`
`detail=anon-exec-svc`, with `LINUXEMU_DIAGNOSTICS`) ran over the full
device regression and the whole corpus, on a core that still patched:

- Full regression (`LINUXEMU_DIAGNOSTICS` set for every suite):
  `linuxemu_full_regression_failures=0`, two records:
  `runtime-exec-syscalls` (writes `mov r7,#20; svc #0; bx lr` into
  anonymous memory and calls it: the one test of generated system calls)
  and `mremap-syscalls` check 18 (plants an `svc` word only so the page gets
  patched, then checks that `mremap` refuses patched memory).
- Corpus (11 apps, 10 compatible as before): **no record**, Node.js
  included (it still crashes at start-up, before any JIT flip).

No program in the regression or the corpus generates system calls into
anonymous memory; only two Linuxemu tests did, on purpose. Stopping
anonymous patching affects those two tests and nothing else measured.

## 2026-11-22 — Phase 4 part 1: flip cost and Node

Measured on the Passport with the core that still patched anonymous memory
(Task 1 of part 1) and the core that doesn't (Task 4).

**Flip cost.** `guest-tests/jit-flip-bench.c` (fixture
`jit-flip-bench-armhf`, not a regression test) flips 256 KiB of anonymous
memory RW → RX → RW 1000 times. Three runs per core, alternating:

| Core | usec for 1000 flip pairs |
|---|---|
| patches anonymous memory | 540911, 472000, 472000 |
| doesn't (first version) | 308064, 289000, 287000 |
| doesn't, final (writable for the icache sync) | 433000, 317000, 314000 |

The final version is about a third cheaper per flip than patching (the
first of its runs was a warm-up). What is left is the host `mprotect`
calls and the instruction-cache `msync` over the range.

**QNX's icache `msync` needs a writable range when pages are untouched.**
Found by the final review's case (a JIT reservation: anonymous `PROT_NONE`,
committed with `mprotect` to read-execute). Native probe, 2 pages of
anonymous memory: `msync(MS_INVALIDATE_ICACHE)` returns 0 at RW, touched or
not; at RX it fails `ENOMEM` (12) when either page was never touched, and
returns 0 only when both were. The patching core never saw this because
its scan read every word, which made QNX allocate the pages. So Linuxemu
still makes every run writable for the sync and only skips the patching
for anonymous runs (`runtime-exec-reserved`).

**Node.js is not blocked by the JIT hazard.** `node -e 'console.log(1+1)'`
from the pinned corpus closure (Node 24), with and without `--jitless`, on
both cores: all four runs die at start-up with SIGSEGV at address 0, at a pc
ending in `…688` (`0x016e2688`, `0x0113f688`, `0x017e7688`, `0x01df0688`:
the same instruction at different load addresses). The unsupported calls
are the same on both cores: `madvise` `ENOSYS` (17), `mremap`
`mremap-kind` (1), `membarrier` `membarrier-cmd` (1). No `anon-exec-svc`
record: Node crashes before its JIT flips any memory. The crash happens
with the JIT off too, so it is V8's memory set-up, not code generation
(the `madvise`/`mremap` work of Phase 6), as the roadmap expected.

## 2026-11-23 — Phase 4 part 2: Thumb runtime patching (Passport, devuser)

**Change:**
- Libraries mapped at run time are now split by mapping symbol (`$a`,
  `$t`, `$d`) like the program and its interpreter: ARM runs are patched as
  ARM, Thumb runs as Thumb, data runs not at all. The split code moved from
  `elf_loader.c` to `arm_patch.c` (`arm_mapping_symbols_load`,
  `arm_patch_code_runs`). A file with no symbol table is still scanned as
  ARM only.
- `mprotect` no longer re-scans file pages: they were patched, with the
  right modes, when they were mapped, and the ARM-only rescan rewrote data
  in Thumb code.
- A signal handler with address bit 0 set runs in Thumb state (CPSR T set,
  IT bits cleared); an ARM handler gets T cleared. A Thumb `sa_restorer`
  works because `lr` keeps its bit 0.
- A Thumb entry point (`e_entry` bit 0) is accepted; `linuxemu_enter_guest`
  already starts the guest with `bx`.

**Tests (each failed first):**
- `runtime-thumb-map` maps its own Thumb page at run time, read-execute
  and (`flip`) read-write then `mprotect` read-execute. Before: exit 73,
  the `$d` word `0xef000000` rewritten to a trap, in both modes.
- `signal-thumb`: before, the Thumb handler ran as ARM (fatal SIGILL).
- `thumb-entry`: before, refused with ENOEXEC.
- `thumb-dlopen-armhf` loads `thumb-module-armhf.so` (a Thumb-2 library,
  unstripped) through musl's `dlopen`: on the part 1 core it exits 2 (data
  word rewritten); now its Thumb `svc` and Thumb TLS read work.

**Final review fixes (each failed first):**
- Mapping-symbol lookup was a linear scan per run, so walking a library
  cost symbols x runs (200k symbols: 8.8 s on the host); it is a binary
  search now (19 ms). The symbol table is read only when a mapping holds
  code, and one that exists but can't be read fails the mapping instead of
  falling back to the ARM-only scan.
- Code sections had to be a multiple of 4 bytes, so a Thumb program whose
  `.text` ends on a halfword was refused (`thumb-entry-odd`, 26 bytes);
  halfword alignment is enough now.

**Gate:** full device regression `linuxemu_full_regression_failures=0`
and corpus 10 of 11 (the same apps as in part 1), on core
`638f56e9b1eb1311cf85a29a9f5ee8fa30f8203b5569dade056ac483b02a5546` and on the core before the review fixes
(`ae2d4dde…`). One earlier regression run on the fixed core lost its SSH
connection during `run-event-smoke` when the phone's sshd went away (the
open io-pkt problem, not reproduced on the rerun).

**Still not covered:** stripped libraries (no `.symtab`, so no mapping
symbols; most AOSP libraries), the Android gate items and the
modified-bionic decision.

## 2026-11-23 — Phase 4 part 3: stripped-binary decoding (Passport, devuser; laptop host)

**Facts the design rests on (checked):**
- Stripping removes `.symtab` but keeps section headers, `.dynsym`,
  `.rel.dyn` and `.ARM.exidx`. The roadmap's "AOSP libraries ship without
  section headers" was wrong and is corrected there.
- `.ARM.exidx` entries give function starts without the Thumb bit.
  `.dynsym` function values, `R_ARM_RELATIVE` function pointers and
  `e_entry` carry it.
- Alpine's gcc emits no `.ARM.exidx` for C unless `-funwind-tables`;
  Android builds with it. Code built with it needs libgcc's unwind
  personality routines, and the test rootfs has no `libgcc_s`, so the
  fixtures link libgcc statically.

**Found while building it:**
- GNU ld merges adjacent `.ARM.exidx` entries with the same unwind data.
  In the fixture one entry covered several Thumb functions and the ARM
  functions after them, so unwind entries alone can't give function
  boundaries or modes. Direct call targets start functions, and a
  relocated odd pointer that only lies inside unwind coverage is weak
  evidence (it never cuts a function decoded from strong evidence).
- A linear sweep through each function decodes constant pools that code
  reaches with `adr` (not a load) as instructions: 284 bytes in SQLite.
  Decoding now follows control flow. A call is assumed to return, so the
  sweep also walked from a call to `__stack_chk_fail` into the pool after
  it (gcc 15); `adr` targets now stop decoding without being trusted as
  data.
- A `tbh` bounded by a register compare (`cmp r1, r3`) left SQLite's
  parser function undecoded and, through the calls inside it, 45% of the
  library. A table without a `cmp` bound takes its length from its
  entries when the nearest case starts right at its end; every table is
  trusted only if all its entries land past it inside the function.
- Recomputing the function starts from scratch each round cycled forever
  on Thumb glibc (a tail call into a body that calls back before itself,
  found by the final review). Starts now accumulate; targets in bytes
  trusted as data are dropped.

**Checks (host, `code-map-test UNSTRIPPED STRIPPED`, byte by byte against
the unstripped file's mapping symbols):** SQLite 3.54.1 built for Thumb with
`-funwind-tables` by the laptop's gcc 12 and by Alpine's gcc 15 on the
device: no data decoded as code and no code in the wrong mode; 6-8% of the
code stays undecoded (no patterns in it). The review also ran libasan
(70 real `svc` sites; it is refused at a function nothing calls directly),
134 Alpine ELFs (no Thumb evidence, untouched, 55 ms for all on the host)
and 100k mutated-header files under ASan/UBSan (clean). Stripped Debian
armhf `libc.so.6`, `libm.so.6` and `libubsan.so.1` settle (libc in 0.16 s
on the host) and are refused: code reached only through addresses formed
in code (`ldr rX, =offset; add rX, pc`) stays undecoded and holds system
calls. That evidence is part 4's.

**Device:** the stripped mixed library is patched exactly like its
unstripped twin (on the part 2 core the stripped copy's Thumb `svc` at
offset 0x97b was left unpatched); the unknown-mode library is refused with
`Exec format error` and `detail=undecodable-code`; `thumb-entry-stripped`
runs (the part 2 core couldn't load it). SQLite's own code makes no system
calls, so its guest comparison is identical on the part 2 core too: the
host comparison is the check that tells the cores apart. Loading the
stripped SQLite pair and running SQL takes 0.68 s on the final core,
against 0.42-0.60 s on the core before the review fixes, which decoded it
in fewer rounds.

**Gate:** full device regression `linuxemu_full_regression_failures=0`
and corpus 10 of 11 (the same apps as in part 2), on core
`50b74a6d781316483bf474a9e56188cf0915d55f3f87714e18e96388b7683d27` (after the final review's fixes) and on the core before them
(`afe6095b…`).

## 2026-11-24 — Phase 4 part 4: the Android gate (Passport, devuser; laptop host)

**Inputs (checked):** Google's API 23 armeabi-v7a emulator image
`armeabi-v7a-23_r06.zip` (SHA-1 `7cf2ad75…`) is **Android 6.0**, build
3079352, not 6.0.1: Google published no 6.0.1 ARMv7 emulator image. Both
are API 23. NDK r27c (SHA-1 `090e8083…`). Neither is committed:
`scripts/fetch-android-sysimg.sh` and `scripts/fetch-android-ndk.sh`
fetch them into `build/android/`.

**Facts about the image:**
- Only `libc.so` and `libart.so` keep mapping symbols; the other 216
  libraries and `/system/bin/linker` don't. The linker keeps a `.symtab`
  with 573 function symbols but no `$a`/`$t`/`$d`.
- Android 6.0's libc and linker have **no "pid <= 65535" check**; the
  abort the bionic probe hit came from NDK r27's `libc.a`.
- GNU ld gives its Thumb->ARM stubs (`bx pc; nop`) no `$t`: libc's own
  symbol table calls their first halfword ARM (207 stubs).
- 41 libraries use Android's packed relocations (`SHT_ANDROID_REL`),
  which the decoder doesn't read (coverage only; follow-up).

**Decoder (`code-map-survey --pairs build/android/system`, 339 ARM ELF
files, each decoded as if stripped):** refusals 9 -> 7 (the linker,
`libOpenglSystemCommon` now decode; `bin/atrace`, `libart`, `libc`,
`libEGL`, `libjavacore`, `libLLVM`, `libskia` still refused, and libc
and libart load through their mapping symbols anyway). libc compared
with its own symbols: code in the wrong mode 414 -> 0 bytes, data decoded
as code 0, code left undecoded 28806 -> 12770 bytes. libart: wrong mode
48 -> 0, data as code 854 -> 4 (an `sdiv` written as `.word` in ART's
assembly, which runs but is marked `$d`). Changes:
- `bx pc` at a word address goes to ARM at +4; a branch that changes
  mode starts a function.
- After the rounds settle, only starts the final decoding makes are kept
  (an early round walking a pool as code had left a bogus start).
- Calls to functions that never return (`__stack_chk_fail`, `abort`,
  `__cxa_throw`, ... by `.dynsym` and PLT name) don't fall through into
  the pool after them.
- `.symtab` functions count as evidence when the table has no mapping
  symbols (the linker).
- Addresses formed in code (`ldr`/`movw`+`movt` then `add Rd, pc`, or
  `bx`/`blx` on a known value: lld's long-branch thunk) are evidence:
  odd ones weak Thumb starts, and one equal to an unwind-table start
  gives it its mode. Part 3's refusal fixture formed its hidden
  function's address that way, so it now decodes; the fixture is now
  assembly with no evidence at all.

**Linux ABI gaps the gate found (fixed):**
- The loader refused an interpreter with its own `PT_INTERP`; Android's
  linker names itself. Linux ignores it (`load_elf_interp`); so does
  Linuxemu now.
- Bionic's linker allocator maps anonymous memory with fd 0; Linux
  ignores the fd, QNX rejected it (`EINVAL`).
- The linker maps each library's header page read-only and
  `MAP_PRIVATE`; on QNX that mapping intermittently showed another
  file's bytes (the linker's own program headers in place of
  `liblog.so`'s; a different library failed on each run). Read-only
  private mappings of ELF files are now copied with `pread`, like the
  writable and executable ones since 2026-11-21. Other read-only
  mappings are unchanged.

**Device gate (`scripts/run-android-gate.sh`, core
`208d384375a16f64696fd5af013c186e74625b58c1212bb7875ec9b5bd9b40f6`):
`android_gate_failures=0`, three runs out of three.**
- Static, stripped Thumb NDK program with its own entry point: the NDK
  `libc.a`'s `syscall()` (ARM `svc`), an inline Thumb `svc` and
  `__errno`'s Thumb TLS read are patched (3 sites, as on the laptop);
  output and exit 0 correct.
- Dynamic Thumb program, `PT_INTERP /system/bin/linker`: the linker (60
  sites) loads libc (232), libm, libutils, libbacktrace, libcutils,
  liblog, libc++, libbase and libunwind, each patched with exactly the
  laptop's count (292 in all, far below `MAX_PATCHES`); nothing refused;
  libc's start-up code runs. `main()` is **not** reached: liblog, after
  failing to reach logd, waits forever in `futex(FUTEX_WAIT_PRIVATE)` on
  a recursive mutex whose owner field holds a 16-bit thread id
  (`0x20ee4002`): bionic 6.0 keeps 16-bit tids and QNX tids are larger,
  so the owner doesn't recognise itself. That is roadmap Phase 6 (pid
  and tid virtualisation), the design's accepted fallback
  (`android_gate_dynamic=fallback`).
- Also seen, not fatal: old `sigaction` (NR 67, bionic's debuggerd
  handlers) `ENOSYS`, `madvise` `ENOSYS`, `prctl(PR_SET_VMA)` `EINVAL`.
- On the part 3 core (`50b74a6d…`) the gate fails: the static program is
  refused and the linker fails to load (`Exec format error`).

**Gate:** on the same core, full device regression
`linuxemu_full_regression_failures=0` and corpus 10 of 11 (the same apps
as in part 3; Node still fails at start-up).

**Final review follow-ups (open):**
- The cause of the wrong header page is unknown. It is the second sighting
  of QNX `MAP_PRIVATE` file mappings showing wrong bytes (first:
  2026-11-21). The gate re-extracts its root before every run, so stale
  pages of a reused inode are a candidate. Only ELF files are copied now:
  read-only private mappings of other files (ICU data, locale archives,
  git packs) are still mapped from the file and may be exposed the same
  way. A device check (re-extract, then compare `mmap` with `pread` of a
  non-ELF file) would tell.
- `code-map-survey --pairs-symtab` hides a file's mapping symbols so its
  `.symtab` functions are the evidence: libc and libart decode with 0
  bytes in the wrong mode and the same patch sites. It also showed a
  pre-existing hazard: a stripped file with **no Thumb evidence** still
  gets part 1's ARM-only scan over its whole code sections, literal pools
  included. Our own `stripped-compare-armhf` keeps `0xef000000` (an `svc`
  pattern) as data at 0xfd8; a stripped copy would have that word
  patched. Unchanged by part 4 (files without Thumb evidence are patched
  as before); decoding ARM-only stripped files is a separate decision.
- Decoding is 2-3.5x slower than part 3's on large files (libart 0.7 s ->
  2.5 s on the laptop, reaching the 8-prune limit): each prune drops one
  level of stale starts. Pruning transitively would fix it.

### Modified bionic: evidence

The decision is the user's. What the gate shows:
- Patching alone covered everything the linker loaded, including the
  linker itself and libc's 232 sites, with no refusal and the laptop's
  exact counts; libc keeps its mapping symbols, so its stubs never
  needed decoding.
- A modified bionic (syscall stubs calling the translator directly)
  would change only libc's and the linker's stubs. It would not remove
  the need to patch other libraries' inline system calls and TLS reads
  (the NDK's `__errno` reads TPIDRURO inline), app native libraries, or
  the decoder, and it would add a bionic build to maintain.
- What blocks `main()` is bionic's 16-bit thread ids, which a modified
  syscall layer doesn't touch; Phase 6's pid/tid virtualisation does.

### Modified bionic: decision (user, 2026-11-24)

**Patching alone.** The Android track runs stock bionic and stock
libraries, patched by Linuxemu like any other guest code; Phase 9 does
not ship a modified bionic. If a later phase finds code that patching
can't reach safely (a refused library that matters, or a cost that
patching can't meet), this decision is revisited with that evidence.

## 2026-11-24 — Phase 5 probe: what devuser can read (Passport, devuser)

`native-probes/phase5-proc-visibility.c`, run as devuser (uid 101431000) with
the rootfs path and two other users' pids (73731, 8198), prints one
`key=value` line per fact.

**Processes:**
- Own `/proc/self/as` and `/proc/<own pid>`: `open` and
  `devctl(DCMD_PROC_INFO)` work (uid, thread count, utime/stime, the last two 0 for the probe itself).
- Pid 1 and both other users' pids: `open` of `/proc/<pid>` and
  `/proc/<pid>/as` give `Operation not permitted` (EPERM). `pidin -f abn` as
  devuser prints `couldn't open /proc/<pid>/as: Operation not permitted` for
  pid 1, 73731, 8198 and every other pid it can't read, and names only the
  user's own processes.
- `ClockId(pid, tid)` + `clock_gettime` needs no permission. Pid 1's
  threads 1..4 (`num_cpu` = 4) are the per-CPU idle threads and read
  73403.65, 82347.16, 86434.93 and 87390.33 s against a monotonic clock of
  87946 s. `ClockId(73731,1)` and `ClockId(8198,1)` work too (0.008 and
  0.011 s).
- QNX `uptime` fails as devuser (`uptime: couldn't get boot time:
  Permission denied`, re-run on 2026-11-24).

**Syspage (identical for all four CPUs):** `cpuinfo.cpu` = `0x512f06f1`
(decoded from that value as a MIDR: implementer 0x51, variant 0x2, part
0x06f, revision 1), `speed` =
2265 (MHz), `flags` = `0xc000047e`, `name` = `QCT Krait (MP)`.
`qtime.boot_time` = 1795430183 (realtime 1795518128, so 87945 s up, matching
the monotonic clock).

**Mount:** `statvfs64` of the installed rootfs: `f_basetype` = `qnx6`,
`f_bsize` 4096, 7306236 blocks, 5786417 free, `f_fsid` 10240, `f_flag`
0x24. **`fsys_get_mount_dev` doesn't exist**: no SDK header declares it and
linking against the SDK's libc fails with an undefined reference (`dlsym`
returns NULL, so the probe printed `mount_dev=unavailable`). The source of
the mount device is still open and gets settled in Phase 5 part 1, Task 4.
For reference, QNX `df` on the rootfs path shows `/dev/emmc/user0` (512-blocks
58449888, mounted on `/`).

**Other sources:**
- Battery and charger JSON is readable at `/pps/system/BattMgr/status`
  (`BatteryInfo`, `ChargerInfo`, `InputSourceInfo` attributes). Reading it
  needs a buffer big enough for the whole object: a short `head -c` read
  fails with "Message too long".
- Model: `cat /pps/services/deviceproperties` shows `modelfullname::BlackBerry
  Passport` and `modelnumber::SQW100-4`.
- CPU name and speed are also in `/pps/services/hw_info/inventory`
  (`cat`): `Processor1_CPUName::QCT Krait (MP)` and
  `Processor1_CPUSpeed::2265MHz`, likewise for processors 2 to 4.

**Linuxemu side:**
- The installed rootfs (`/accounts/1000/shared/misc/linuxemu/rootfs`) has
  `/etc/mtab -> ../proc/mounts` and empty `/proc` and `/sys` directories.
- Linuxemu passes no `AT_HWCAP` to guests, so a guest can't learn the CPU
  features from the auxiliary vector.

## 2026-11-24 — Phase 5 part 1 gate: fastfetch Battery, Power Adapter and CPU (Passport, devuser)

fastfetch 2.64.2 from the installed rootfs, run as
`fastfetch --pipe --show-errors -l none`.

**Before Phase 5 (pre-phase core):**

```
Host: neither product_family nor product_name is set by O.E.M.
Kernel: Linux 5.15.0-linuxemu
CPU: ffReadFileBuffer("/proc/cpuinfo") failed
Memory: ffReadFileData("/proc/meminfo", ARRAY_SIZE(buf)-1, buf)
Swap: ffReadFileData("/proc/meminfo", ARRAY_SIZE(buf)-1, buf)
Disk: setmntent("/proc/mounts", "r") == NULL
Local IP: getifaddrs(&ifAddrStruct) failed
Battery: opendir("/sys/class/power_supply/") == NULL
Power Adapter: opendir("/sys/class/power_supply/") == NULL
```

**After part 1:**

```
Host: BlackBerry Passport
Kernel: Linux 5.15.0-linuxemu
CPU: QCT Krait (MP) (4) @ 2.27 GHz
Memory: 1.70 GiB / 3.00 GiB (57%)
Swap: Unused
Disk (/): 5.80 GiB / 27.87 GiB (21%) - qnx6
Local IP: getifaddrs(&ifAddrStruct) failed
Battery: 59% [Discharging]
Power Adapter: No power adapters found
```

The other lines are unchanged: Terminal (part 3), Local IP (part 4) and
the display-server lines (Display, DE, WM, Theme, Icons, Font, Cursor,
GPU), which have no source on BB10.

**Battery: an `O_PATH` open.** With every `/sys/class/power_supply` file
readable, fastfetch still said "No batteries found". A
`LINUXEMU_SYSTRACE=1` run (`-s Battery:PowerAdapter`) showed the cause.
After `getdents64` on `/sys/class/power_supply`, the Battery module calls
`openat(dirfd, "battery", 0x2a4000)` for each entry. The flags are
`O_RDONLY|O_CLOEXEC|O_PATH|O_DIRECTORY|O_LARGEFILE`, and the call failed
with `EINVAL`. Linuxemu refused `O_PATH` for every path, because QNX has
no such descriptor. fastfetch's `battery_linux.c` opens each entry this
way, then reads `present`, `type` (must be `Battery`), `scope` and
`capacity` (required) relative to it. Renaming the entries, adding files
or changing `d_type` (Task 5's experiments) couldn't help.
- Fix: `/proc` and `/sys` paths now accept `O_PATH` as Linux does. Every
  flag but `O_CLOEXEC` and `O_DIRECTORY` is ignored. `fstat`, `fchdir` and
  `openat` relative to the descriptor work, while `read`, `pread`, `preadv`
  and `getdents64` fail with `EBADF`. The mark survives `execve`. Host
  paths still return `EINVAL`. The test is `procfs-basic` check 37.
- fastfetch shows no time left because there is no `time_to_empty_now`
  (`docs/compatibility.md`).

**Power Adapter: correct as it stands.** The Power Adapter module opens
entries without `O_PATH`, and the trace shows it reading both entries'
`present` and `type` successfully (`Battery`, then `USB`). Its
`poweradapter_linux.c` counts only an entry whose `type` is exactly
`Mains`, whose `online` is `1` and which has a non-empty
`input_power_limit`.
- The Passport charges over USB. In the Linux ABI a USB port is `USB` (or
  `USB_DCP` for a dedicated charger, which Linuxemu reports when QNX names
  the charger `USB DCP`). `Mains` is for a separate AC/DC input, and
  reporting it would be false.
- QNX's `InputSourceInfo` gives input currents only (`InputLimit_I`,
  `ActualLimit_I`), not the input power in µW.
- The phone was unplugged during the run: `sensors` said
  `charger=unknown charging=not-charging`, and PPS said `IsPresent:NO`,
  `ChargerName:NONE`. So `usb/online` was 0.
- "No power adapters found" is therefore the honest answer, plugged in or
  not. The `Charging` status was not exercised.

**CPU frequency.** fastfetch reads the maximum frequency from
`/sys/devices/system/cpu/cpufreq/policyN/cpuinfo_max_freq`, not from
`cpuN/cpufreq`. Linuxemu now serves one policy per CPU, with the syspage
speed. The Krait clocks each core separately, so one policy per CPU is
the true layout. The CPU line gained `@ 2.27 GHz` (test: `procfs-sysfs`
check 19).

## 2026-11-24 — Phase 5 part 2 probe: RSS, VmSize, thread state, start time (Passport, devuser)

`native-probes/phase5-self-probe.c` (built by `scripts/build-native-probes.sh`)
prints, for its own pid and for pids given as arguments, what
`DCMD_PROC_INFO`, `DCMD_PROC_MAPINFO`, `DCMD_PROC_TIDSTATUS` and the
`/proc/<pid>/{vmstat,mappings}` files give. Run as devuser on the Passport
with a 3-thread self (main, a nanosleeping thread, a mutex-blocked thread)
and the devuser sshd (pid 623571167). Everything is reached through
`open("/proc/<pid>/as")` plus `devctl`, the interface `pidin` uses, and
through the `vmstat` and `mappings` files beside it. Measured on the
Passport; these are standard QNX interfaces, expected to hold on the Q20
Classic and Q5 (not run there).

**Chosen sources.** "Measured" = read straight from a QNX field; "derived" =
computed from measured values.

| Linux field | Source | Label |
|---|---|---|
| VmSize | sum of `procfs_mapinfo.size` over `DCMD_PROC_MAPINFO` | measured |
| VmRSS | `vmstat` `as_stats.map_size`, in pages (= the count of `mappings` lines) | measured |
| RssAnon | `debug_process_t.private_mem` from `DCMD_PROC_INFO` | measured |
| RssFile | `max(0, VmRSS - RssAnon)`: resident non-private | derived |
| RssShmem | 0 | unmeasured |
| Thread state | `DCMD_PROC_TIDSTATUS` `debug_thread_t.state` | measured |
| Start time | `debug_process_t.start_time` (`DCMD_PROC_INFO`) | measured |

Linux defines RSS = anon + file + shmem, so RssFile absorbs everything
resident and not private (QNX has no shmem figure).

**Relationships measured (this run, pages of 4096 bytes):**

| | MAPINFO total | `vmstat` `map_size` | `mappings` lines (paddr != 0) |
|---|---|---|---|
| self, before | 666 | 663 | 663 |
| self, after 4 MiB `mmap` | 1690 | 1687 | 1687 |
| self, after touching it | 1690 | 1687 | 1687 |
| sshd | 937 | 936 | 936 |

- `map_size` is not VmSize: it is smaller than the MAPINFO total by 1 to 3
  pages and equals the number of `mappings` lines, each of which has a non-zero
  `mi_paddr`, i.e. the resident pages. (Why MAPINFO has those few extra pages
  is not established.)
- `private_mem` = `vmstat` `anon_rsv` = the `pidin` MEMORY column: sshd
  331776 bytes = `anon_rsv` 0x51 pages = `324k`.
- The 4 MiB `mmap` raised MAPINFO, `map_size` and `private_mem` by 4 MiB (+1024
  pages, +4194304 bytes) at `mmap` time; writing every page of it changed
  nothing. So on QNX the anonymous memory is resident when mapped, and a
  not-yet-touched page still counts in VmRSS.
- Every MAPINFO segment of sshd has `MAP_PRIVATE` set (`private_size` =
  `total_size` = 3837952), as does the file-backed `libc.so.3` mapping in the
  `mappings` example (`mi_flags` 0x2). `vmstat` `map_shared`, `map_phys`,
  `rss_wired`, `rss_object` and `rss_anon` are 0 for every process probed, so
  they are not sources.
- Unresolved: `pidin mem` for sshd lists its executable, libraries, data and
  stack as 612K+12K, 568K+16K, 124K+4K, 72K+4K, 1552K+80K, process data 132K and
  stack 28K, which sums to 3204K, while MAPINFO totals 3748K and `map_size` 3744K.
  The `pidin` listing may not show every mapping; this was not run down, so it
  is not a cross-check of VmSize or VmRSS. The checks that did hold are the
  three equalities above.
- `DCMD_PROC_PAGEDATA` was tried in the first version of the probe and gave
  page counts far above the real number (12258 for a 2.7 MB process) that
  did not change with the `mmap`; it was dropped.

**Formats.** `/proc/<pid>/vmstat` is `key=value` lines (mode 0600, readable
for the user's own pids only), counts in pages in hex with a human size:

```
as_stats.vm_region=14
as_stats.map_size=0x15d (1.363MB)
as_stats.anon_rsv=0x25 (148.000kB)
```

Keys: `vm_region vm_map map_size map_phys map_shared map_private rss_wired
rss_object rss_anon flt_read flt_write flt_exec flt_zero flt_zfod flt_cow
flt_hit flt_miss anon_rsv rlimit_data`.

`/proc/<pid>/mappings` is CSV with a header line and then one line per mapped
resident page (4 KiB: `mi_pgsize` 0x1000), 15 columns:

```
mi_vaddr,ri_flags,mi_flags,mi_pte_prot,mi_prot,ri_prot,ri_maxprot,mi_paddr,mi_hwattr,mi_pgsize,mi_sharecnt,dev,ino,ri_offset,object_name
0x017ba000,0x00010062,0x00000002,0x00000005,0x00000005,0x00000005,0x0000000f,0x0000000010220000,0x00000e6e,0x00001000,00000000,0x00000802,0x00000000c0000029,0x00000000000b7000,/proc/boot/libc.so.3
```

sshd's file is 202891 bytes for 936 pages. Reading it as a guest-facing
`maps` source is Phase 5 part 2's other concern; this probe only counted lines.

**Thread state.** `DCMD_PROC_TIDSTATUS` with `tid` set returns that thread or
the next live one and updates `tid`; loop until it fails. Observed: `NANOSLEEP`
(12) and `MUTEX` (13) for the two extra threads, `SIGWAITINFO` (11) for sshd's
thread, and `REPLY` (6) for the probe's own thread while it asks procfs, so the
caller must report itself as `R`, as the pinned spec says. `nsec_since_block`
is 0 for a running or ready thread and the blocked time (ms resolution)
otherwise. Thread numbering is 1..n per process. The remaining values come from
`<sys/states.h>` and were not observed: DEAD 0, RUNNING 1, READY 2, STOPPED 3,
SEND 4, RECEIVE 5, REPLY 6, STACK 7, WAITTHREAD 8, WAITPAGE 9, SIGSUSPEND 10,
SIGWAITINFO 11, NANOSLEEP 12, MUTEX 13, CONDVAR 14, JOIN 15, INTR 16, SEM 17,
WAITCTX 18, NET_SEND 19, NET_REPLY 20. Mapping to Linux: RUNNING/READY -> `R`,
STOPPED -> `T`, DEAD -> `Z`, every block state -> `S` (a design choice, not a
measurement).

**Start time.** `start_time` is realtime (epoch) nanoseconds, not time since
boot: the probe's own 1795544426007932505 is its launch time (realtime
1795544426 s), and sshd's 1795524406752069101 is 12:46:46 UTC, matching the
`pidin` start time `Nov 24 12:46`. Derived Linux `starttime` (ticks at 100 Hz
since boot) = `(start_time - qtime.boot_time * 10^9) / 10^7`, with
`boot_time` = 1795430183 (Nov 23 10:36:23 UTC, the `BootTime` of `pidin info`):
for sshd 9422375 ticks. Also in `DCMD_PROC_INFO`: `utime`, `stime`, `cutime`,
`cstime` (nanoseconds), `parent`, `pgrp`, `sid`, `num_threads`, `priority`.

**Access:** other users' processes can't be opened as devuser (EPERM, see the
Phase 5 probe above); the sshd here is the devuser's own.

**Evidence (trimmed from the probe's output; `sshd` = pid 623571167):**

```
page_size=4096
boot_time=1795430183
self.before.start_time_nsec=1795544426007932505
self.before.private_mem=1355776
self.before.mapinfo.segments=18 total_size=2727936 private_size=2727936 exec_size=589824
self.before.thread tid=1 state=6(REPLY)
self.before.thread tid=2 state=12(NANOSLEEP)
self.before.thread tid=3 state=13(MUTEX)
self.before.vmstat.map_size=0x297 (2.589MB)
self.before.vmstat.rss_wired=0x0 / rss_object=0x0 / rss_anon=0x0
self.before.vmstat.anon_rsv=0x14b (1.292MB)
self.before.mappings.lines=663 paddr_nonzero=663 resident_kb=2652
self.mapped.private_mem=5550080
self.mapped.mapinfo.segments=19 total_size=6922240 private_size=6922240
self.mapped.vmstat.map_size=0x697 (6.589MB)
self.mapped.vmstat.anon_rsv=0x54b (5.292MB)
self.mapped.mappings.lines=1687 paddr_nonzero=1687 resident_kb=6748
self.touched.private_mem=5550080
self.touched.mapinfo.segments=19 total_size=6922240 private_size=6922240
self.touched.vmstat.map_size=0x697 (6.589MB)
self.touched.mappings.lines=1687 paddr_nonzero=1687 resident_kb=6748
sshd.start_time_nsec=1795524406752069101 utime=159000000 stime=216000000
sshd.private_mem=331776
sshd.mapinfo.segments=24 total_size=3837952 private_size=3837952 exec_size=2998272
sshd.thread tid=1 state=11(SIGWAITINFO)
sshd.vmstat.map_size=0x3a8 (3.656MB)
sshd.vmstat.rss_wired=0x0 / rss_object=0x0 / rss_anon=0x0
sshd.vmstat.anon_rsv=0x51 (324.000kB)
sshd.mappings.lines=936 paddr_nonzero=936 resident_kb=3744
pidin (plain): sshd MEMORY 324k; start time Nov 24 12:46
```

## 2026-11-26 — Phase 5 part 2 gate: Python self-inspection, fastfetch (Passport, devuser)

**Python gate.** `guest-tests/procfs-python.py` is run by
`scripts/run-procfs-smoke.sh` with the pinned python3 3.14.7, which is
installed into the test rootfs for the run and removed afterwards. It
checks the process's own `/proc` against what Python knows:

- `/proc/self` and the `/proc` listing against `os.getpid()`;
- `exe` against the real path of `sys.executable`;
- `cmdline` against `sys.argv`, and `environ` against `os.environb`;
- `status` (key order and ids), `stat` (52 fields) and `statm`;
- `task/` while a second thread runs, and a write to `comm`;
- the `maps` line for an `mmap` it made: start, end, perms, offset, dev,
  inode and name; then `(deleted)` after unlink, and no line after
  close;
- `fd/` against the fds it opened (a file, a pipe and a socket), and a
  pipe reopened through `fd/N`.

All ten checks pass on the part 2 core. The pre-phase core fails the first
check (`FileNotFoundError: '/proc/self'`).

Found while writing it:
- **Python's anonymous `mmap` is `MAP_SHARED`.** So its line is
  `rw-s 00000000 00:00 0 /dev/zero (deleted)`, which is the Linux name.
  On Linux the dev and inode would be the shmem ones. The test checks
  this line, and a `MAP_PRIVATE` mapping separately.
- **Python 3.14 thread names now take effect.** Python names each OS
  thread after its `threading.Thread` name through musl's
  `pthread_setname_np`, which writes `/proc/self/task/<tid>/comm`. A
  thread started as `procfs-worker` shows as `procfs-worker` in `task/`.
- `/proc/self/exe` for `/usr/bin/python3` is `/usr/bin/python3.14`, the
  resolved link, as on Linux.

**fastfetch** (installed rootfs, `fastfetch --pipe --show-errors`): the
output is identical on the pre-phase core and the part 2 core. No module
changed, and nothing new appears. Battery showed `58% [Charging]`, the
first time the Charging path has been seen; the part 1 gate saw only
Discharging.

```
Host: BlackBerry Passport
Kernel: Linux 5.15.0-linuxemu
Terminal: Couldn't detect terminal
CPU: QCT Krait (MP) (4) @ 2.27 GHz
Memory: 1.70 GiB / 3.00 GiB (57%)
Swap: Unused
Disk (/): 5.81 GiB / 27.87 GiB (21%) - qnx6
Local IP: getifaddrs(&ifAddrStruct) failed
Battery: 58% [Charging]
Power Adapter: No power adapters found
```

Terminal still waits for part 3 (other processes' `/proc/<pid>`), and
Local IP for part 4.

**Gate:** the core was built from f472e84; this task adds only the test
and the docs. On that core the full device regression gave
`linuxemu_full_regression_failures=0`: all 18 suites ok, with the rootfs
world and resolver restored. The corpus scored 10 of 11, the same apps
as in part 1; Node still fails at start-up.

## 2026-11-27 — Phase 5 part 3 probe: thread names, QNX argv, the scan (Passport, devuser)

`native-probes/phase5-others-probe.c` (build: `scripts/build-native-probes.sh`),
run as devuser on the Passport (battery 76%). `--threads PID` prints one
`tid=N name=<name>` line per QNX thread.

**Thread names (works across processes):**
- `debug_thread_t` (`DCMD_PROC_TIDSTATUS`) has no name field in the SDK
  header. The working method is `devctl(fd, DCMD_PROC_THREADCTL, ...)` on
  `/proc/<pid>/as` with `procfs_threadctl.cmd = _NTO_TCTL_NAME` and
  `data` holding a `struct _thread_name` with `new_name_len = -1` and
  `name_buf_len = _NTO_THREAD_NAME_MAX + 1`; the name comes back in
  `name_buf`.
- **`_NTO_THREAD_NAME_MAX` = 100.** A second instance, run as
  `--threads <pid of the first>`, read the main thread's 35-byte name, the 15-byte
  `abcdefghijklmno` and the 26-byte `linuxemu-internal-signalfd`, so the
  26-byte name survives whole.
- A 35-byte name set with `pthread_setname_np` was accepted and read back
  whole. An unnamed thread reads as an empty string.
- `pthread_setname_np` on another thread's `pthread_t` in the same process
  works (`set-by-pthread` read back). Naming through THREADCTL on the
  read-only `as` fd fails with EBADF (it would need an `O_RDWR` open,
  which we do not need).

**QNX `/proc/<child>/cmdline`:** for argv `x`, `a b`, ``, `tab\there` and
one 4096-byte argument it returns the whole argv, NUL-separated, with a
trailing NUL: 4193 bytes (arg lengths 79 (the path), 1, 3, 0, 8, 4096), the
same as the expected untruncated length. The empty argument is kept (two
adjacent NULs) and the tab is literal. No truncation was seen up to 4 KiB.
`exefile` is the path with one trailing NUL, no newline (80 bytes for a
79-byte path).

**The scan:** walking `/proc` and opening `/proc/<pid>/as` once per pid gave
251 directory entries, 241 numeric pids, 8 readable (devuser's own), in
96 ms and 97 ms on two runs.

**Tools:** `pidin -p <own pid> fds` works as devuser and prints a header
(`pid name`), the process line, then one line per fd (fd,
mode, path or `(pipe)`; a final `0s` line with no path): 7 lines for
a probe with fds 0 to 3.

**Installed rootfs packages** (`apk info -e procps-ng tmux htop`, through the
dev core): `tmux` (3.7c-r0) and `htop` (3.5.3-r0) are installed;
`procps-ng` is not (exit 1).

## 2026-11-27 — Phase 5 part 3 gate: htop, procps, BusyBox, fastfetch (Passport, devuser)

`scripts/run-htop-gate.sh`, run by hand on the device with the dev core
(built warning-free from 9f366a2), `--linuxemu-exec` and the installed
rootfs, with Term49 open. Battery 31% at the start, not charging; charged
to 35% in between; 35% and not charging at the final run.

**procps.** The installed rootfs has no procps-ng. The gate installs the
pinned procps-ng 4.0.6-r0 with `libproc2`, `libintl`, `utmps-libs` and
`skalibs-libs` from the Alpine 3.24 armhf main index
(`docs/procps-runtime-apks.sha256`) as the virtual package
`.linuxemu-procps-gate`, through `scripts/pinned-apks.sh` (taken out of
the procfs smoke's Python block, which now sources it), and removes it on
exit. procps-ng replaces BusyBox links (`ps`, `top`, `free`, `uptime`,
`pidof`, `watch`, `sysctl`, `pgrep`, `pkill`, `pmap`, `pwdx`). `apk del`
runs BusyBox's trigger, which put them back in every run; the gate still
records them, recreates any that are missing and checks the result. After
every run the world file, every installed name-version and those links
were as before.

The links record, like the world copy, is kept in the rootfs's `/tmp`, so
a gate killed hard leaves it behind. Tested twice with `kill -9` of the
gate (and its guests) 8 s after the install: the next run refused (exit
3) and printed the `apk del`, the `rm -f` of the saved files and one
guarded `ln -s` per recorded link. Running those lines as printed restored
the package list (42), the world file and all 17 recorded entries (11
links, 6 absent) exactly; BusyBox's
trigger had already recreated the links, so the `ln -s` lines were no-ops.

**htop 3.5.3**, in a detached 120×40 tmux session next to a guest busy
loop (`sh -c 'while :; do :; done'`, pinned to CPU 3 with `on -C 3`).
The 65 s capture of the fifth run (Term49's application id shortened to
`<id>` here and below):

```
    0[||||||                                         10.4%] Tasks: 11, 3 thr, 0 kthr; 2 running
    1[                                                0.0%] Load average: 0.00 0.00 0.00
    2[                                                0.0%] Uptime: 4 days, 10:49:32
    3[|||||||||||||||||||||||||||||||||||||||||||||  85.1%]
  Mem[|||||||||||||||||||||||||||||||          1.76G/3.00G]
  Swp[                                               0K/0K]

  [Main] [I/O]
       PID USER       PRI  NI  VIRT   RES  PRIV S  CPU%▽MEM%   TIME+  Command
 161738989 101431000   20   0  5336  5332  3900 R  84.3  0.2  0:53.46 sh -c while :; do :; done
 161775857 101431000   20   0  5588  5584  4152 R   2.4  0.2  0:01.54 htop
 161255571 101431000   20   0  3780  3776   356 S   0.0  0.1  0:00.41 /accounts/1000/shared/misc/berrycore/sbin/sshd -f/
 161267912 101431000   20   0  1400  1396   148 S   0.0  0.0  0:00.01 sh -c sh
 161272023 101431000   20   0  1432  1428   184 S   0.0  0.0  0:00.09 sh scripts/run-htop-gate.sh
 161767669 101431000   20   0  6136  6132  4700 S   0.0  0.2  0:00.41 /usr/bin/tmux -S /tmp/linuxemu-htop-gate.sock new-
 162709506 101431000   20   0  1184  1180   100 S   0.0  0.0  0:00.00 sleep 1
1996910633 101431000   20   0 83520 83504 59460 S   0.0  2.7  0:59.40 com.example.Term49.<id>
1996910634 101431000   20   0 83520 83504     0 S   0.0  2.7  0:00.03 com.example.Term49.<id>
1996910635 101431000   20   0 83520 83504     0 S   0.0  2.7  0:00.04 com.example.Term49.<id>
1996910636 101431000   20   0 83520 83504     0 S   0.0  2.7  0:16.74 com.example.Term49.<id>
1996910647 101431000   20   0  1536  1532   204 S   0.0  0.0  0:00.06 mksh -l
1997025416 101431000   20   0 15356 15352  7120 S   0.0  0.5  0:09.19 /accounts/1000/shared/misc/berrycore/bin/../lib/py
1997746399 101431000   20   0  3748  3744   324 S   0.0  0.1  0:00.52 /accounts/1000/shared/misc/berrycore/sbin/sshd -f/
```

Checks, final run (5 s / 65 s), `linuxemu_htop_gate_failures=0`, exit 0:
- one meter per CPU, `0[` … `3[`, in both captures: **pass**;
- `Mem[` used 1792.0 / 1802.2 MiB against `free -m` used 1797 / 1799:
  **pass** (within 0.3%);
- rows for `htop`, the busy `sh`, `sshd`, Term49 (`com.example.Term49.…`)
  and `mksh -l`: **pass**; every USER is devuser's uid `101431000`:
  **pass** (the rootfs `/etc/passwd` has no name for it);
- htop's `pidin fds`: 9 lines at both times (fds 0–2 on the tmux pty,
  hidden 744 `/dev/tymem/sysram`, 745/746 a pipe): **pass**;
- htop's utime+stime grew 1.63 s over the 60 s (limit 12 s): **pass**;
  htop alive at 65 s: **pass**;
- the busy CPU's meter: 71.9% at 5 s (floor 70%) and 84.3% at 65 s
  against the loop's own row of 84.3% (within 10 points): **pass**.

**The CPU meter check (ruling).** The brief asked for one meter at ≥ 90%
under a busy loop; that would need data that isn't there, so the gate
checks instead that the meter tracks the loop. Unpinned, the loop's row
read 100.0% / 81.8% while the busiest meter read 87.1% / 77.9% (QNX
moves the thread between CPUs), so the loop is pinned to the last CPU.
Over 20 s by `phase5-self-probe` utime + stime, a pinned busy loop gets
84.3% of its core as native QNX `sh` and 85.6% as a guest while htop
runs in tmux, 94.2% (native) without htop, and an unpinned guest loop
alone gets 97%. The 10–15% goes to QNX scheduling around htop's refresh
(htop, tmux and the process manager answering their queries), the same
for a native loop, and the meter reports it. Meter against the loop's row
in each capture:

| capture | meter | row | meter − row |
|---|---|---|---|
| 5 s | 72.1 | 59.1 | +13.0 |
| 5 s | 73.6 | 69.8 | +3.8 |
| 5 s | 74.5 | 58.8 | +15.7 |
| 5 s | 71.7 | 60.6 | +11.1 |
| 5 s | 71.9 | 58.5 | +13.4 |
| 65 s | 83.6 | 82.2 | +1.4 |
| 65 s | 84.0 | 83.6 | +0.4 |
| 65 s | 84.3 | 78.2 | +6.1 |
| 65 s | 85.1 | 84.3 | +0.8 |
| 65 s | 84.4 | 84.8 | −0.4 |
| 65 s | 84.3 | 84.3 | 0.0 |

At 5 s the start-up work of tmux, htop and their cores also runs on that
CPU (CPUs 0–1 read 29–43% then, 0–10% at 65 s) and lifts the meter above
the loop's row; the row is right too (the loop's TIME at 5 s is about
55–60% of its wall time). So, as ruled: the meter must be ≥ 70% in both
captures, and at the 65 s steady state also within 10 points of the
loop's row, which still catches a meter that over-reports.

Other run notes:
- One run caught htop mid-refresh at 5 s: fds 3 (an unlinked shared-memory
  procfs file) and 4 were open, 11 lines against 9 at 65 s. The gate now
  keeps the smallest of five `pidin fds` samples 0.3 s apart.
- In one run (right after the corpus, with three leftover native
  `sleep 300` processes) the 5 s pane was still blank: htop had not drawn
  its first screen. The 65 s capture was normal, and every later run
  drew by 5 s.
- The leftover `sleep 300` processes were listed with their argv, as
  devuser's own processes should be.

**SYSTRACE pass.** `LINUXEMU_SYSTRACE=1` prints registers, not strings, so
the pass used a core built (not committed) with one extra trace line, the
path argument of each path call. Every `/proc` and `/sys` path that
failed with ENOENT or EACCES during the 65 s run:
- `maps` (EACCES, 212×): htop reads other processes' `maps` to flag
  deleted libraries; others' `maps` is EACCES by design.
- `online` (ENOENT, 108×, via `openat` under
  `/sys/devices/system/cpu/cpuN`): htop treats a CPU without the file as
  online, which is right here.
- 14 numeric pids (ENOENT): `sleep 1` processes of the gate itself that
  exited between the listing and the open.
- once or every refresh, optional features: `/proc/spl/kstat/zfs/arcstats`,
  `/sys/block`, `/sys/kernel/mm/hugepages`, `/proc/self/smaps_rollup`
  (`access`), `/proc/self/ns/pid` (`readlink`, `statx`), `/proc/1/mounts`,
  `/proc/tty/drivers`.

No gate tool shows anything broken for want of these, so no file was
added.

**procps-ng and BusyBox** (same run, over ssh; excerpts):

```
USER            PID %CPU %MEM    VSZ   RSS TTY      STAT START   TIME COMMAND
1014310+  161738989 80.0  0.1   5336  5332 ?        R    21:24   1:00 sh -c while :; do :; done
1014310+  161775857  2.2  0.1   5588  5584 ?        Ss   21:24   0:01 htop
1014310+ 1996910633  0.3  2.6  83520 83504 ?        Sl   14:55   1:16 com.example.Term49.<id>
1014310+ 1996910647  0.0  0.0   1536  1532 ?        Ss   14:55   0:00 mksh -l

top - 21:26:07 up 4 days, 10:49,  0 users,  load average: 0.00, 0.00, 0.00
Tasks: 11 total, 2 running, 9 sleep, 0 d-sleep, 0 stopped, 0 zombie
%Cpu(s):  24.6 us,   0.0 sy,   0.0 ni,  75.4 id,   0.0 wa,   0.0 hi,   0.0 si
MiB Mem :   3072.0 total,   1261.8 free,   1810.2 used,      0.0 buff/cache
MiB Swap:      0.0 total,      0.0 free,      0.0 used.   1261.8 avail Mem
       PID USER      PR  NI    VIRT    RES    SHR S  %CPU  %MEM     TIME+ COMMAND
 161738989 1014310+  20   0    5336   5332   1432 R  86.1   0.2   1:04.79 busybox
1996910633 1014310+  20   0   83520  83504  24044 S   0.0   2.7   1:16.22 Term49

               total        used        free      shared  buff/cache   available
Mem:         3145728     1851348     1294380           0           0     1294380
 21:26:11 up 4 days, 10:49,  0 users,  load average: 0.00, 0.00, 0.00

PID   USER     TIME  COMMAND
161738989   10143100  1:06 {busybox} sh -c while :; do :; done
1996910633    10143100  1:16 {Term49} com.example.Term49.<id>

Mem: 1851780K used, 1293948K free, 0K shrd, 0K buff, 0K cached
CPU:  25% usr   0% sys   0% nic  75% idle   0% io   0% irq   0% sirq
Load average: 0.00 0.00 0.00 2/14 163549186
  PID  PPID USER     STAT   VSZ %VSZ CPU %CPU COMMAND
161738989 161272023  R     5336   0%   0  19% {busybox} sh -c while :; do :; done
1996910633 6983789 1 S    83520   3%   0   0% {Term49} com.example.Term49.<id>
```

All six list the same 11–14 visible processes. The wrong or missing
fields of each are listed in `docs/compatibility.md` ("Other processes",
Tools). `top -bn1` without `-w` drops COMMAND past 80 columns, because
the pids are 9–10 digits.

**fastfetch** (`fastfetch --pipe --show-errors -l none`, run before the
procps install): over ssh the Terminal line is `Terminal: sshd`, the
first ancestor fastfetch recognises as it walks the `/proc/<pid>/stat`
parents (fastfetch → sh → sh → sshd). In Term49 the user saw
`Terminal: Term49` with no error text (the same dev core, `--linuxemu-exec`,
installed rootfs, `-s Terminal`). Against the part 2 output nothing
regressed: Host, Kernel, CPU, Memory, Swap, Disk, Battery and Power
Adapter are the same lines with current values. Terminal changed from
`Couldn't detect terminal` to the walked process, and over ssh
`Terminal Font: Unknown terminal: sshd` appears with it, as on Linux for
an sshd parent. Local IP still fails in `getifaddrs` (part 4).
Battery read `29% [Discharging]` in the first runs and `34% [Charging]`
once the phone was plugged in, so the Charging path was seen again.

```
Host: BlackBerry Passport
Kernel: Linux 5.15.0-linuxemu
Terminal: sshd
Terminal Font: Unknown terminal: sshd
CPU: QCT Krait (MP) (4) @ 2.27 GHz
Memory: 1.76 GiB / 3.00 GiB (59%)
Swap: Unused
Disk (/): 5.83 GiB / 27.87 GiB (21%) - qnx6
Local IP: getifaddrs(&ifAddrStruct) failed
Battery: 34% [Charging]
Power Adapter: No power adapters found
```

**Regression** on the same core, `ssh -tt`:
`linuxemu_full_regression_failures=0`, all 18 suites ok, the rootfs world
and resolver restored. The procfs suite's Python gate passed 10 of 10
through the extracted `pinned-apks.sh` (pinned install into the test
rootfs). `procfs-bench`: 29 pids avg 186.5 ms, worst 203 ms, refresh
194.3 ms; 69 pids 430.3 ms, ratio 0.97. The corpus scored 10 of 11, the
same apps as in part 2; Node still fails at start-up.

**Intermittent failures (watch items, not fixed here).**
- A guest exec failing with `linuxemu load: Invalid argument`: seen in
  Task 7 on 3 of 20 concurrent fork+exec of `/bin/sleep` right after a
  guest gcc build; `procfs-bench` retries each child at most twice. Not
  seen in this task's runs (regression, corpus, eight gate runs).
- `procfs_python_maps_anonymous` failed once in Task 7 (the anonymous
  mapping reused a range freed just before; the rerun passed). It passed
  in this task's regression run.

## 2026-11-28 — Phase 5 part 4 probe: QNX interfaces and the gate tools' network calls (Passport, devuser)

Probe: `native-probes/phase5-net-probe.c` (`--list` prints the pinned
Linux mapping, `--facts` the raw QNX values). The traces ran the dev core
(8e2ef00 source) plus one uncommitted trace line that prints the path
argument of the path syscalls, against the installed rootfs. Addresses,
MACs and the hostname are left out here on purpose.

**Interfaces** (ascending index; 14 on the Passport): `lo0`(1), `bcm0`(17),
`bcm1`(18), `pflog0`(19), `msm0`–`msm7`(35–42), `lo2`(43), `bptp0`(59).
Mapped with the pinned tables:

| name | QNX flags | Linux flags | `sdl_type` → ARPHRD | mac | mtu |
|---|---|---|---|---|---|
| `lo0` | 0x8049 | 0x11049 | 24 → 772 | none | 33192 |
| `bcm0` | 0x8843 | 0x11043 | 6 → 1 | 6 bytes | 1500 |
| `bcm1` | 0x8802 | 0x1002 | 6 → 1 | 6 bytes | 1500 |
| `pflog0` | 0x0 | 0x0 | 245 → 0xFFFE | none | 33192 |
| `msm0`–`msm7` | 0x8890 | 0x1090 | 131 → 0xFFFE | 6 bytes (`02:00:00:00:00:NN`) | 1514 |
| `lo2` | 0x8048 | 0x11048 | 24 → 772 | none | 33192 |
| `bptp0` | 0x8043 | 0x11043 | 131 → 0xFFFE | `sdl_alen` 0 | 1356 |

- **`AF_LINK` types seen:** 6 (Ethernet), 24 (loopback), 131, 245. The
  last two both map to `ARPHRD_NONE`. `bptp0` is type 131 with no MAC.
- **Addresses seen:** `lo0` 127.0.0.1/8 (scope 254), `::1`/128 (254),
  `fe80::1`/64 (253). `bcm0` an IPv4 /24 with a broadcast address, and one
  link-local /64. `bptp0` the same link-local /64 as `bcm0`, plus a ULA
  (`fd..`) with prefix length **8**. The QNX netmask really is `ff00::`,
  not a probe bug. `bcm1`, `pflog0`, `msm*` and `lo2` have no address.
- **Netmasks are trimmed sockaddrs:** `sa_len` is 5 for `255.0.0.0`, 7 for
  a /24 and 28 for every IPv6 mask (full length). A reader of the IPv4 mask
  must not trust bytes past `sa_len`. `getifaddrs` zeroes them, which is
  what the probe relied on.
- **KAME scope id:** every `fe80::` address carries the interface index in
  bytes 2–3 (`fe80:1::1`, `fe80:11::…`, `fe80:3b::…`), and
  `sin6_scope_id` is 0. They must be cleared before the address is handed
  out, as pinned.
- **`getifaddrs` quirks:** every interface appears twice as `AF_LINK` (the
  first carries `ifa_data`, the second does not); QNX `AF_INET6` is 24 and
  `AF_LINK` is 18.
- **`if_data`:** `ifi_type`, `ifi_mtu`, packets, bytes, errors, multicast,
  `iqdrops` and `collisions` are filled for real (`lo0` and `bcm0` had
  traffic; the others read 0). `ifi_oerrors` and `ifi_collisions` were 0
  everywhere in this run.
- **`SIOCGIFMTU`** on an `AF_INET` datagram socket equals `if_data`'s MTU
  for all 14 interfaces.
- **`PF_ROUTE` `RTM_GET`:** `0.0.0.0/0` works for devuser: flags 0x43,
  `rtm_addrs` 0x7, a gateway and `rtm_index` that `if_indextoname` maps to
  `bcm0`. `::/0` fails at `write` with errno 3 (`ESRCH`): there is no IPv6
  default route on this device.

**Per-tool call record** (before this part: nothing works; each tool dies
on its first network call). Only the calls the tool reached are listed.

| tool | what it does today | socket / ioctl / paths |
|---|---|---|
| `fastfetch --pipe --show-errors -l none -s LocalIp` | prints `Local IP: getifaddrs(&ifAddrStruct) failed` | `socket(AF_NETLINK, SOCK_RAW\|SOCK_CLOEXEC, 0)` → EINVAL, retried by musl as `socket(AF_NETLINK, SOCK_RAW, 0)` → EINVAL. Nothing else network-related. |
| `busybox ip addr` | `ip: socket(AF_NETLINK,3,0): Invalid argument`, rc 1 | `socket(16, SOCK_RAW, 0)` → EINVAL |
| `busybox ip link` | same message, rc 2 | same |
| `busybox ifconfig` | `ifconfig: ioctl 0x8912 failed: Not a tty`, rc 1 | `open("/proc/net/dev")` → ENOENT (tolerated), `socket(AF_INET, SOCK_DGRAM, 0)`, `ioctl(fd, SIOCGIFCONF 0x8912)` → ENOTTY |
| `busybox ifconfig -a` | identical to `ifconfig` | identical |
| `busybox hostname -i` | `hostname: <host>: Host not found`, rc 1 | `uname`, `open("/etc/hosts")`, `open("/etc/resolv.conf")`, `socket(AF_INET, SOCK_DGRAM\|SOCK_CLOEXEC\|SOCK_NONBLOCK, 0)`, `bind` (16 bytes), `sendto` of a 33-byte DNS query |

- `hostname -i` is musl's `getaddrinfo` on the node name: the rootfs's
  `/etc/hosts` lists only `localhost`, so it falls through to DNS. No
  netlink, no ioctl, no `/proc` read. It will print an address only if
  the name resolves, which this part does not change.
- The first thing `fastfetch` does is `socket(AF_UNIX, SOCK_STREAM|
  SOCK_CLOEXEC, 0)` + `connect` (ENOENT) for the user-name lookup. It is
  not part of LocalIp.

**fastfetch's default-route mechanism.** The 2.64.2 binary has no
`/proc/net/route` or `ipv6_route` string and imports `send`/`recv`/
`recvfrom`/`sendto`/`bind`/`getsockname`, `if_nameindex`/`if_indextoname`
and `getifaddrs`. The run above never reached it (it stops at
`getifaddrs`), so this comes from the disassembly of the two functions
that call `socket(16, …)` directly (`0xe94ec` and `0xe9914`), one per
family:
- `socket(AF_NETLINK, SOCK_RAW|SOCK_CLOEXEC?, NETLINK_ROUTE)`;
- `bind` of a 12-byte `sockaddr_nl` with `pid` 0 and `groups` 0, then
  `getsockname` to read the port id back;
- one `sendto` of 36 bytes to `sockaddr_nl{16, 0, 0, 0}`: `nlmsghdr`
  `{len 36, type RTM_GETROUTE (26), flags 0x301 (`NLM_F_REQUEST|NLM_F_DUMP`),
  seq 1, pid = the port id}`, `rtmsg` all zero except `rtm_family` =
  `AF_INET` (2; the second function uses 10), then one attribute
  `RTA_TABLE` (15, len 8) = 254 (`RT_TABLE_MAIN`);
- `recvfrom` into a 16 KiB buffer, loop until `NLMSG_DONE` (3);
- it only keeps replies with `seq` 1, `pid` = its port id, type
  `RTM_NEWROUTE` (24), `rtm_family` equal to the request's, `rtm_dst_len`
  0, `rtm_scope` ≠ `RT_SCOPE_HOST`, `rtm_type` ≠ `RTN_LOCAL`, then reads
  the attributes `RTA_OIF` (4) and `RTA_PRIORITY` (6) (others are skipped).
It is not known from this run whether fastfetch asks for the route in the
default `-s LocalIp` run or only with the default-route options; Task 6's
smoke will show that.

It also reads `/proc/net/if_inet6` (string in the binary), after
`getifaddrs` succeeds.

**Unverified until the calls become reachable:** busybox `ifconfig` after
`SIOCGIFCONF` works will issue the other `SIOCGIF*` requests and read
`/proc/net/if_inet6` (string present); busybox also carries
`/sys/class/net` and `/proc/net/arp`, which the current traces never
reached. Task 3–5 smoke runs must re-trace to check that no other call
or file shows up.

**Result for the plan:** the pinned mapping holds for all 14 interfaces
and no listed call is missing. Nothing found yet that the plan lacks.

## 2026-11-28 — Phase 5 part 4 gate: fastfetch Local IP, BusyBox ip and ifconfig (Passport, devuser)

Run by hand on the device with the dev core (built warning-free from
11af423), `--linuxemu-exec` and the installed rootfs, over ssh. Battery
84%, charging. Addresses, MACs, the gateway and the hostname are redacted
below (`<ipv4>`, `<mac>`, `<hostname>`, `<ula>`, `<ll6>`); interface names
are real. The probe (`native-probes/phase5-net-probe --list`, `--counters`)
was read in the same run: 14 interfaces (`lo0`, `bcm0`, `bcm1`, `pflog0`,
`msm0`-`msm7`, `lo2`, `bptp0`).

**fastfetch** (`fastfetch --pipe --show-errors -l none`):

```
Local IP (bcm0): <ipv4>/24
```

It names the Wi-Fi interface and the address and prefix the probe reports
for `bcm0` (part 3 printed `Local IP: getifaddrs(&ifAddrStruct) failed`).
Against the part 3 output the other lines are the same with current values
(Host, Kernel, CPU, Memory, Swap, Disk, Battery, Power Adapter). Terminal
read `Couldn't detect terminal` in the gate's first run (fastfetch started
from a backgrounded subshell). Rechecked from a foreground ssh login with
`-s Terminal:TerminalFont:LocalIp`: a plain `ssh host '<cmd>'` prints
`Terminal: sshd` and `Terminal Font: Unknown terminal: sshd`, as in part 3,
with `Local IP (bcm0)` in the same run. Under `ssh -tt` it prints
`Terminal: /dev/pts/1` (the tty path), and the pre-phase core
(`linuxemu-pre-phase5d`) prints exactly the same, so the Terminal line did
not change with this phase. The backgrounded case was not run on the
pre-phase core.

**`busybox ip addr`** (exit 0, no error output): all 14 interfaces with
index, flags, MTU, MAC where QNX has one, and every address with its prefix
(abridged; the eight `msm` entries are the same shape):

```
1: lo0: <LOOPBACK,MULTICAST,UP,LOWER_UP> mtu 33192 state UNKNOWN
    link/loopback
    inet 127.0.0.1/8 scope host lo0
    inet6 ::1/128 scope host
    inet6 fe80::1/64 scope link
17: bcm0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 state UP
    link/ether <mac> brd ff:ff:ff:ff:ff:ff
    inet <ipv4>/24 brd <ipv4-bcast> scope global bcm0
    inet6 <ll6>/64 scope link
18: bcm1: <BROADCAST,MULTICAST> mtu 1500 state DOWN
    link/ether <mac> brd ff:ff:ff:ff:ff:ff
19: pflog0: <> mtu 33192 state DOWN
    link/[65534]
35: msm0: <POINTOPOINT,MULTICAST,NOARP> mtu 1514 state DOWN
    link/[65534] <mac> peer 00:00:00:00:00:00
...
43: lo2: <LOOPBACK,MULTICAST,LOWER_UP> mtu 33192 state UNKNOWN
    link/loopback
59: bptp0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1356 state UP
    link/[65534]
    inet6 <ll6>/64 scope link
    inet6 <ula>/8 scope global
```

The indexes, flags, MTUs, MACs and addresses match the probe's `--list`
line for line. `busybox ip link` prints the same links, exit 0.

**`busybox ifconfig`** (exit 0) lists the UP interfaces `bcm0`, `bptp0`
and `lo0`; `ifconfig -a` (exit 0) lists all 14, in name order. `bcm0`:

```
bcm0      Link encap:Ethernet  HWaddr <mac>
          inet addr:<ipv4>  Bcast:<ipv4-bcast>  Mask:255.255.255.0
          inet6 addr: <ll6>/64 Scope:Link
          UP BROADCAST RUNNING MULTICAST  MTU:1500  Metric:1
          RX packets:428899 errors:0 dropped:0 overruns:0 frame:0
          TX packets:290000 errors:0 dropped:0 overruns:0 carrier:0
          collisions:0 txqueuelen:0
          RX bytes:517569143 (493.5 MiB)  TX bytes:34809345 (33.1 MiB)
```

The probe read `rx_bytes=517554373 tx_bytes=34787153` a moment earlier, so
the counters agree. Static counters match exactly (`lo0` 1326474060 both
ways, `bptp0` rx 92973 / tx 189070). `lo0`'s IPv6 `::1/128 Scope:Host` and
`fe80::1/64 Scope:Link` and `bptp0`'s link-local and global lines come from
`if_inet6`. The non-Ethernet interfaces print `Link encap:UNSPEC` with a
16-byte zero-padded `HWaddr` (the `msm` ones `02-00-00-00-00-0N-...`).
`Metric:1` and `txqueuelen:0` are the unmeasured fields.

**`busybox hostname -i`:** `hostname: <hostname>: Host not found`, exit 1.
BusyBox resolves the hostname with musl `getaddrinfo`, and the rootfs
`/etc/hosts` has only `localhost`, so there is nothing to find. `busybox
hostname` prints `<hostname>`.

**Regression** on the same core, `ssh -tt` (the script refuses to run
unless stdout is a terminal, so the log goes through the ssh output, not a
file redirect on the device): all 18 suites ok (native probes, smoke,
loader negative, dynamic, filesystem, procfs, process, terminal/time,
network, package, thread, signal, event, libuv, jit, loader process
stress, python, git), `linuxemu_full_regression_failures=0`, the world and
resolver restored. The network smoke ran `netlink-route`,
`net-getifaddrs`, `net-ioctl` and the procfs smoke `procfs-net`, each
compared with the native probe (14 links). The corpus scored 9 of 11 in the first run: Node (start-up, as in
parts 2 and 3) and Python, whose `basic` step failed in the ssl check with
`socket.gaierror: [Errno -3] Try again` for `dl-cdn.alpinelinux.org` (a
resolver timeout; the procfs smoke's Python gate and the python smoke in
the same regression passed). A rerun of `run-corpus.sh python` passed all
five steps, so the corpus stands at 10 of 11, the same apps as part 3. The
failure was not re-run on the pre-phase core.

## 2026-11-29 — Phase 6 part 1 probe

`native-probes/phase6-pid-probe.c` (build line in
`scripts/build-native-probes.sh`) checks the building blocks of the
device-wide pid table on the Passport (battery 84%, not charging, 4 CPUs).
The SDK gcc is 4.6: it has the `__sync_*` builtins but no `__atomic_*`, so
the table code must use `__sync_val_compare_and_swap`,
`__sync_add_and_fetch` and `__sync_synchronize` (as `src/linux_futex.c`
and `src/guest_fd.c` already do). `CLOCK_MONOTONIC` ticks at 1 ms, so the
probe times with `ClockCycles()`.

**Verdicts:** `verdict.shm=ok`, `verdict.liveness=ok`,
**`verdict.exec_identity=fail`**: the QNX pid survives `execv` but
`DCMD_PROC_INFO` `start_time` does not (it moved 18 to 35 ms on each
run, the pid unchanged). A rule "a slot is stale if its recorded start time
differs from the live one" therefore breaks on every guest `execve`: the
exec'ing process must refresh its own slot's recorded start time, and a
reader that sees a changed start time for a live pid cannot tell exec from
pid reuse by start time alone. This needs a ruling before the table is
built.

### --shm (lock-free CAS on a named object)

Creator and three `--shm-peer NAME IDX` peers (posix_spawn, open by name,
no inherited fd), pinned to CPUs 0..3 with `ThreadCtl(_NTO_TCTL_RUNMASK)`,
1,000,000 CAS increments each on one counter and on 1,000 slots, the fd
closed right after `mmap`. Run with `--keep`:

```
shm_name=/linuxemu-pids-probe-999588063 fd_closed_after_mmap=yes size=1048576
uncontended_ns_per_cas who=peer 351.98
uncontended_ns_per_cas who=peer 361.57
uncontended_ns_per_cas who=creator 383.27
uncontended_ns_per_cas who=peer 356.79
wall_ms=1723
contended_ns_per_cas peer=0 776.68 ok=1
contended_ns_per_cas peer=1 793.93 ok=1
contended_ns_per_cas peer=2 861.00 ok=1
contended_ns_per_cas peer=3 850.89 ok=1
counter_expected=4000000 counter_actual=4000000
slots_expected=4000000 slots_actual=4000000 bad_slots=0
kept=/linuxemu-pids-probe-999588063 (rm /dev/shmem/linuxemu-pids-probe-999588063 when done)
verdict.shm=ok
```

(An earlier run: 215 to 262 ns uncontended, 545 to 613 ns contended, all
totals exact. Timings move with the device's load; a CAS costs hundreds of
ns, fine for a table touched at fork, exit and cross-process lookups,
never on `getpid`.) The object is mode 0600 (`nrw-------`) in
`/dev/shmem`, 1 MiB.

The object still opens after the creator exited, from a second ssh session
(`ssh bb10 'build/native-probes/phase6-pid-probe --shm-peer <name>'`):

```
peer_check name=/linuxemu-pids-probe-999588063 magic=ok counter=4000000 finished=3
rc=0
```

then `rm -f /dev/shmem/<name>`; the listing was clean.

### --liveness

```
reap.waitpid_returned_reaped_pid=1 errno=0
reap.kill0_right_after=0
reap.kill0_300ms_later=3
kill0.self=0
kill0.live_child=0
kill0.exited_unreaped_child=0 (ESRCH=3)
kill0.reaped_child=3
kill0.pid1=1 (EPERM=1)
start_time.exited_unreaped_child=1795941082190533563
start_time.reaped_child=unreadable errno=2
other_user.as_open_errno=1 (EACCES=13)
other_user.pid=999567362 kill0=1 (EPERM=1)
token who=other_user pid=999567362 ino=33554448 ctime=1795941082 mtime=1795941082 uid=0
token who=pid1 pid=1 ino=16777232 ctime=1795941082 mtime=1795941082 uid=0
token who=self pid=999698655 ino=3741319184 ctime=1795941082 mtime=1795941082 uid=0
self.start_time_read_ok=1
start_time_read_us.open_devctl_close=166.38 start_time=1795941082179533563
start_time_read_us.devctl_only=15.05
fork_reap_total=2000 ms=2670
pids.first=999715050 pids.second=999715053 pids.last=1007919106
token who=fork0 pid=999715050 ino=3925868560 ctime=1795941083 mtime=1795941083 uid=0
token who=fork1 pid=999715053 ino=3976200208 ctime=1795941083 mtime=1795941083 uid=0
pid_reuse.first_after_forks=none_in_2000
kill0.after_reap_of_2000_children: answer0=0 ESRCH=2000 other=0
kill0.fork0_pid_plus_4096=3 fork0_pid_xor_1=3 fork0_pid_plus_1=3
kill0.bogus_999999999=3 bogus_123456=3 bogus_2=3
proc_stat.reaped_fork0_exists=0 as_open_errno=2
token who=live_child pid=1007923202 ino=33554448 ctime=1795941085 mtime=1795941085 uid=0
  after_reap kill0=3 stat_ok=0
token who=live_child pid=1007927298 ino=33554448 ctime=1795941085 mtime=1795941085 uid=0
  after_reap kill0=0 stat_ok=0
token who=live_child pid=1007931394 ino=33554448 ctime=1795941085 mtime=1795941085 uid=0
  after_reap kill0=3 stat_ok=0
token who=live_child pid=1007935490 ino=33554448 ctime=1795941085 mtime=1795941085 uid=0
  after_reap kill0=3 stat_ok=0
esrch_lag_after_reap: samples=300 over_1us=300 mean_us=22.7 worst_us=229.9
orphan.getppid=1 (expected 1 if QNX re-parents to procnto)
verdict.liveness=ok
```

- `kill(pid, 0)`: self 0, live child 0, exited-unreaped child 0 (alive, as
  needed), reaped child `ESRCH` (3), pid 1 `EPERM`, made-up pids `ESRCH`.
  **Caveat:** right after `waitpid()` reaps, `kill(pid, 0)` can still
  answer 0 for a short while (seen on the single child in some runs and in
  one of the four loop children above). Over 300 reaps the lag to `ESRCH`
  was 8 to 23 us on average and 48 to 230 us at worst. A "still alive"
  answer is the safe side (a slot is kept a little longer), but a test
  that reaps and immediately asserts `ESRCH` must poll briefly.
- `/proc/<pid>/as` open: `ENOENT` (2) for a gone pid; `EPERM` (1, not
  `EACCES`; the probe's label above printed `EACCES=13` as a reference
  constant and was fixed afterwards to show both) for a process the
  caller may not open. `kill(other, 0)` also gives `EPERM`, which means
  alive. Who owns that process is not known: `stat` reports `uid` 0 for
  every pid, so "another user" is only inferred from the refusal.
- `DCMD_PROC_INFO` start-time read: 166 us for open+devctl+close, 15 us
  for the devctl alone on a held fd (a busier earlier run: 1060 and
  77 us). `start_time` is readable for an exited-unreaped child.
- Pid reuse: none in 2000 fork+reap cycles here, and none in 6000 in the
  `--pid-layout` run below. The wrap point is not measured. The sequence
  suggests a layout, inferred and not confirmed: see "--pid-layout". All
  2000 reaped pids stayed `ESRCH`.
- Identity token without `/proc/<pid>/as`: `stat("/proc/<pid>")` gives
  `st_ino`, `ctime` and `mtime`, but `ctime` and `mtime` are just the
  current time, `uid` is always 0, and `st_ino` repeats between different
  pids (`3976200208`, `33554448`), so none identifies a process. There is
  no usable token for another user's pid, and none could be tested across
  reuse because no pid was reused (the reuse-time token test never ran).
- Orphans: a grandchild whose parent exited and was reaped reads
  `getppid() == 1`, so QNX re-parents orphans to procnto (pid 1), as
  Linux does to init (controller ruling 1).

### --exec-identity (fail)

```
before pid=1009188866 start_time=1795941087070771296 read=0
after pid=1009188866 start_time=1795941087105771296 read=0
pid_unchanged=1 start_time_unchanged=0
verdict.exec_identity=fail
```

Earlier runs: 18 ms later, then 33 ms. Same pid, new `start_time`: `execv`
resets it. Stopped here as the brief says; see the verdict note above.

### --wake (for part 2)

One waiter and one waker, 1,000 wakes each, latency from just before the
wake call to the waiter running again (the waker first waits until the
waiter has blocked):

```
wake: median/worst over 1000 wakes
wake.sem.fork_anon=works wake_failures=0 median_us=100.9 p99_us=998.3 worst_us=1901.5
waiter_died.sem wake_after_death_errno=0 second=0 (0 = no error seen)
wake.sem.shm_named=works wake_failures=0 median_us=102.5 p99_us=1677.8 worst_us=1915.1
wake.cond.fork_anon=works wake_failures=0 median_us=85.0 p99_us=1668.1 worst_us=2266.6
waiter_died.cond wake_after_death_errno=0 second=0 (0 = no error seen)
wake.cond.shm_named=works wake_failures=0 median_us=129.4 p99_us=681.9 worst_us=2517.7
wake.pulse.fork_anon=works wake_failures=0 median_us=77.1 p99_us=1637.4 worst_us=3858.3
waiter_died.pulse wake_after_death_errno=9 second=9 (0 = no error seen)
waiter_died.pulse connect_again=-1 errno=3
wake.pulse.shm_named=works wake_failures=0 median_us=78.4 p99_us=1920.1 worst_us=3927.3
waker_died_holding_mutex.plain setrobust=0 timedlock_rc=260 (EOWNERDEAD=58 ETIMEDOUT=260)
waker_died_holding_mutex.robust setrobust=-1 timedlock_rc=260 (EOWNERDEAD=58 ETIMEDOUT=260)
[the line above came from a macro-only check and never ran a robust mutex;
 the fix rerun printed instead:]
robust_symbols: setrobust=0 setrobust_np=0 consistent=0 consistent_np=0
waker_died_holding_mutex.robust=not_tested (no robust API links)
```

- A `sem_init(pshared=1)` semaphore, a process-shared mutex+condvar and
  pulse messaging all wake across `fork` on `MAP_SHARED|MAP_ANON` memory
  and between processes that opened one shm object by name: 0 failures in
  1,000 wakes each; medians 77 to 130 us, worst 1.9 to 3.9 ms. Pulses
  need no shared memory but need the waiter's pid and chid published (here
  through the shared object).
- Waiter killed (SIGKILL, reaped) while blocked: `sem_post` and
  `pthread_cond_signal` return 0 (the wake is simply lost);
  `MsgSendPulse` returns -1 `EBADF` (9) and a new `ConnectAttach` fails
  `ESRCH` (3), so a pulse sender learns of the death.
- Waker killed holding a process-shared mutex: a plain mutex stays locked
  forever (`pthread_mutex_timedlock` gives `ETIMEDOUT`, 260 on QNX).
  Robust mutexes: the SDK headers have no `PTHREAD_MUTEX_ROBUST` or
  prototypes (although `EOWNERDEAD` is 58 in `errno.h`), and weak
  references to `pthread_mutexattr_setrobust`, `..._np`,
  `pthread_mutex_consistent` and `..._np` all resolve to NULL against the
  device's libc, so the dead-owner case with a robust mutex could not be
  run. Taken as: no usable robust-mutex API from this toolchain; a pthread
  lock in shared memory does not survive its owner's death, which matches
  the "no locks in the table" rule.

### --pid-layout

6000 fork+reap cycles of children that exit at once, raw pids in hex:

```
layout.forks=6000
layout.first32_hex: 3c4dd0ea 3c4de0ea 3c4df0ea 3c4e00ea 3c4e10ea 3c4e20ea 3c4e30ea 3c4e40ea 3c4e50ea 3c4e60ea 3c4e70ea 3c4e80ea 3c4e90ea 3c4ea0ea 3c4eb0ea 3c4ec0ea 3c4ed0ea 3c4ee0ea 3c4ef0ea 3c4f00ea 3c4f10ea 3c4f20ea 3c4f30ea 3c4f40ea 3c4f50ea 3c4f60ea 3c4f70ea 3c4f80ea 3c4f90ea 3c4fa0ea 3c4fb0ea 3c4fc0ea
layout.last8_hex: 3dc4b002 3dc4c002 3dc4d002 3dc4e002 3dc4f002 3dc50002 3dc51002 3dc52002
layout.monotonic_increasing=1 reuse_seen=0
layout.delta_hist: =1:0 2..15:3 16..255:75 256..4095:16 =4096:5816 4097..65535:89 >=65536:0 other:0
layout.low12_min=2 low12_max=237 pid_shr12_first=247005 pid_shr12_last=253010 total_advance=24596248
layout.live_pids_in_proc=240 min_hex=1 max_hex=3d4fd0ea
```

Measured:
- Pids are strictly increasing, no reuse in 6000, 0 steps of 1.
- 5816 of 5999 steps are exactly 0x1000 (4096); the first 32 pids differ
  only above bit 12 (`3c4dd0ea`, `3c4de0ea`, ...) with the low 12 bits
  fixed (`0ea`, later `002`). The other steps (3 of 2..15, 75 of
  16..255, 16 of 256..4095, 89 of 4097..65535) are changes of the low
  bits or skips; the low 12 bits stayed within 2..0x237.
- The pid advanced by 24,596,248 over the run, `pid >> 12` went from
  247005 to 253010 (6005 for 6000 forks, so about one generation per fork).
- 240 pids are in `/proc`, the largest `3d4fd0ea`, the smallest 1.
- Cost: 2000 fork+reap with kill took 2.7 to 6.2 s in the liveness runs
  (1.3 to 3 ms each).

Inferred, not measured: a pid is `(generation << 12) | slot`, the slot
being a process-table index in the low 12 bits (the one slot QNX hands out
over and over for a fork+reap loop) and the generation the bits above,
bumped on each reuse of the slot. If the pid is a positive 31-bit number
the generation field is bits 12..30, 19 bits, which wraps at 524,288
reuses of one slot; the current generation (about 253,000) says the field
is about half used since boot, so a wrap would be about 270,000 more forks
through one slot, roughly 6 to 14 minutes of nonstop fork+reap at the
rates above. A new process then gets a pid equal to a long-dead process
that used the same slot at generation 0..; clashing with a *live* process
needs that process to hold its slot for a whole generation cycle, which it
cannot (a held slot is not handed out). We did not run to the wrap, did
not see whether the generation is per slot or shared by all slots (the
rare big steps could be either), and the 31-bit width is a guess. So a
pid can be reused by a different process after a wrap, but only after
hundreds of thousands of forks, and the window between a process's death
and its pid's reuse is at least that long, not "never".

### --tids

64 threads in the parent, in a `fork` child and in a `posix_spawn`ed child:

```
tids who=parent pid=1009377282 main_pthread_self=1 threads=64
  2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 44 45 46 47 48 49 50 51 52 53 54 55 56 57 58 59 60 61 62 63 64 65 
tids who=fork_child pid=1009381599 main_pthread_self=1 threads=64
  2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 44 45 46 47 48 49 50 51 52 53 54 55 56 57 58 59 60 61 62 63 64 65 
tids who=spawned_child pid=1009385695 main_pthread_self=1 threads=64
  2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 44 45 46 47 48 49 50 51 52 53 54 55 56 57 58 59 60 61 62 63 64 65 
```

`pthread_self()` is a small per-process number (main thread 1, new threads
from 2), identical in every process, so QNX tids can't be device-wide ids.

### Cleanup

All probe objects were removed (`ls /dev/shmem` shows no
`linuxemu-pids*`), the temporary files in `/tmp` on the device were
deleted, and no probe child is left (the probe waits for or kills each).

## 2026-11-29 — Phase 6 part 1 gate: device-wide pids (Passport, devuser)

Branch `phase6a-device-wide-pids` at 69cfac4 plus the gate scripts, dev
core cksum `3028609245` (388824 bytes); the pre-phase core is
`build/linuxemu-pre-phase6a` (cksum `1870688333`, local master e9579eb's
core). Battery 44% to 28%, not charging. The user's real table
(`/dev/shmem/linuxemu-pids-<uid>-v1`) was absent throughout: every
harness used its own `LINUXEMU_GUEST_PID_TABLE`.

**Android gate** (`scripts/run-android-gate.sh`, which no longer accepts
the futex fallback): 3 of 3 on a clean tree, each

```text
static exit=0 expected=0
static sites data/android-syscall reported=3 expected=3
dynamic sites system/bin/linker reported=60 expected=60
dynamic sites system/lib/libc.so reported=232 expected=232
dynamic patch-sites total=292
dynamic exit=0 main=ran
android_gate_dynamic=main
android_gate_failures=0
```

The dynamic bionic program now runs `main()` and its raw `syscall()` and
exits 0; Phase 4 part 4 stopped at liblog's recursive mutex, whose owner
field holds a 16-bit tid. With the pre-phase core the same program still
hangs (no `main` within 6 s in 3 loaded runs; the new core printed it in
all 3). Earlier runs that failed at
load were the QNX stale-page fault in the next section (both cores),
not this phase.

**Pid gate** (`scripts/run-pid-gate.sh`, new):

```text
real table before: absent
=== two sessions ===
session A: sleep's guest pid=5
ps:     5 sleep            /bin/sleep 300
comm: sleep
kill=ok
session A: sleep ended status=143 expected=143
=== storm (60s) ===
mid-storm audit_live_before=7
mid-storm audit_duplicates_before=0
mid-storm audit=ok
storm: rounds=20 kill -9 sent=31
storm: guests left=0 expected=0
audit_live_before=0
audit_duplicates_before=0
audit_sweep_free=32766
audit_sweep_kept=0
audit_live_after=0
audit_duplicates_after=0
audit_dead_after=0
audit=ok
audit exit=0 expected=0
=== real table ===
real table after: absent
pid_gate_failures=0
```

Two earlier runs gave the same verdicts (17 and 19 kills). By hand, from
the laptop, with two separate ssh connections sharing one test table:
session A's `sleep 300 &` wrote pid 5; session B's `ps` showed `5 sleep
/bin/sleep 300`, `/proc/5/comm` was `sleep`, and its `kill 5` ended A's
sleep with status 143. Under the storm's load (three guest fork-and-exec
loops on four CPUs) a `pidin` listing takes about 3 s, which limits the
kill rate.

**Full regression** (`ssh -tt`): every suite passed except
`run-event-smoke`, which failed 1 check, deterministically (3 of 3
direct runs; the pre-phase core passes it):

```text
signo 10 pid 0 child 5556
signalfd-basic check 17 failed: ssi_pid is not the child's (errno 11 Resource temporarily unavailable)
```

A fork child `kill`s its parent and exits; the parent reaps it with
`waitpid`, then reads its signalfd. `wait4` frees the reaped child's id
(Task 3), and the signalfd record is built at `read` from QNX's
`si_pid`, so `guest_pid_sender` finds no slot and a gone process and
gives 0. On Linux `ssi_pid` is the sender's pid at the time it sent.
**Not fixed in this task.** The regression stops at the first failing
suite, so the five suites after it were run one by one: libuv, jit,
loader-process-stress, python and git all passed (0 failures).

**Speed** against the pre-phase core, alternating the cores, 3 rounds
(`test-rootfs`, BusyBox `sh` loops):

| Measure | pre-phase6a | new | change |
|---|---|---|---|
| 200 × fork + exec `/bin/true` | 12.93, 13.31, 13.14 s | 13.61, 13.84, 14.20 s | +5.7% |
| 1000 × bare fork `( : )` | 3.88, 3.71, 3.92 s | 5.64, 5.99, 5.20 s | +46% |
| `run-loader-process-stress` | 10.33, 10.08, 10.29 s | 10.19, 10.82, 10.58 s | +2.9% |

Fork plus exec and the stress suite are within 10%; **a bare fork is not**
(about 1.8 ms more per fork; a 1000-pass loop with no fork is the same on
both, 0.12–0.16 s). Not investigated in this task.

**Corpus:** the full run scored `corpus apps=11 compatible=9`: Node.js
fails at start-up as before (SIGSEGV at address 0), and nginx's
concurrent stage failed with `worker not replaced after reload (first
313, now 372)`. That was the harness: it read worker pids from nginx's
error log and checked them with the host's `kill -0`, which assumed
guest pids were host pids. With the check made from a guest
(`nginx_alive` in `scripts/corpus/apps/nginx.sh`), nginx alone passes
every stage (`compatible=yes`), so the corpus is 10 of 11, the same apps
as before.

**htop gate** (`scripts/run-htop-gate.sh`, battery 28%): 2 of 2 runs
failed every 5 s check (9 and 10 failures) because htop's pane was still
empty at 5 s (`5s rows=0`); every 65 s check passed (meters for 4 CPUs,
busiest 82.8% and 83.7% against the busy sh's 81.8%, `Mem[` within 5% of
`free`, rows for htop under its guest pid, the busy sh, sshd, Term49 and
mksh, all small ids). Run 1 also saw htop's QNX fd count go from 9 to 11
between the captures. The pre-phase core, run once just after under the
same conditions, had drawn by 5 s (13 rows; its other failures are the
gate's guest-pid checks, expected on that core). So htop's first screen
takes longer than 5 s on the new core; the cause is not investigated (a
cold and a warm `/proc` scan of every process's `stat` cost the same on
both cores, 0.9–1.3 s). Earlier, Task 5's runs drew by 5 s (one failed
only the known-flaky busy-meter check). procps `ps aux`, `top -bn1` and
BusyBox `ps`/`top` columns now line up with guest pids.

**Watch item.** During Task 5's smoke a native process was briefly
missing from a guest's `/proc` listing at its start; the smoke step now
waits until `pidin` shows its threads. The cause is unknown.

## 2026-11-30 — Phase 6 part 1 gate fixes: reaped senders, bare fork, htop's first screen (Passport, devuser)

The three gate failures of 2026-11-29, root-caused and fixed.

**signalfd `ssi_pid` of a reaped child (check 17).** Confirmed as
described: `wait4` releases the child's id, and the record's `si_pid` is
translated only when the guest reads it. Fixed two ways. When a signal is
queued (the signalfd collector, or a handler that leaves it pending), its
sender's id is looked up then (lookup only, safe on a helper thread and in
a handler) and carried in the queued siginfo. And `wait4` notes each child
it reaps in a small per-process ring (lock-free, sequence-checked, read in
handlers), which `guest_pid_sender` consults when the table no longer
knows the pid: that covers a signal still in the QNX kernel at the reap
and a SIGCHLD handler run after another thread's `wait4`. New
`signalfd-basic` check 24 (SIGCHLD blocked, child reaped, then unblocked:
the handler's `si_pid` is the child's). A blocked SIGCHLD read from a
signalfd never arrives, on the pre-phase core too (with a handler or
without), so that variant is not a check: a separate, older gap.

**Bare fork +46%.** Measured with `ClockCycles` inside the core (the
QNX clock has 1 ms ticks). A start-time read (`/proc/<pid>/as` plus
`DCMD_PROC_INFO`) of a newborn emulator process costs about 1 ms (native
probe: 0.4 ms parent-side, 0.3 ms child-side for a small process); the
fork path did two in the parent (`guest_pid_id`: the lookup hint and a
fresh read before storing) and one in the child. Fixed without any
start-time read on the fork path: the parent snapshots the table's
sequence counter before `fork()` and gets the child's id with
`guest_pid_forked(child, mark)`; the child registers with the same mark.
A slot made after the mark for the child's pid is the child's (QNX does
not hand a pid out again before its 19-bit generation wraps); an older
slot with a recorded start time is judged on a fresh read as before (one
with start time 0 on ESRCH alone). The child's slot keeps start
time 0 (ESRCH liveness, like a native sender's) until its first `execve`
re-stamps it. Also: an identity read outside any `/proc` scope now uses a
transient descriptor instead of a hidden copy.

Per-fork costs after the fix (core counters, µs, pre-phase / new): the
`fork()` call 885–929 / 952–1001, the child's after-fork work 567–598 /
683–702, the parent's `guest_pid_forked` 0 / 35, `wait4`'s waitid look-up
0 / 44–48 and its tail (reap wait, release) 4–7 / 34–38.

| 1000 × bare fork `( : )` | pre-phase6a | new |
|---|---|---|
| session 1 (cores alternated) | 4.16, 3.87, 3.98, 4.13 s | 4.67, 4.49, 4.30, 4.33 s |
| session 2 (order reversed) | 4.01, 3.83, 4.13, 3.99 s | 4.41, 4.27, 4.44, 4.30 s |
| mean of 8 | 4.01 s | 4.40 s (+9.7%) |

Before the fix the same loop took 5.06–6.01 s on the Task 3–5 cores
(bisected: all of the slowdown arrived with Task 3, 45d2158). Other
sessions gave +7% and +15% for single pairs: the device's run-to-run
spread is about ±5%, so the margin to 10% is thin. 200 × fork + exec
`/bin/true`: 13.42, 13.22, 13.37 s against 13.08, 13.12, 13.54 s (−0.7%).
`run-loader-process-stress`: 10.33, 10.51, 10.08 s against 10.75, 10.32,
10.73 s (+2.8%).

**htop's first screen.** Counted per call site in htop's core: 511
start-time reads before the first screen, 0.85 s in all, almost all from
lookups of *other* processes (`stale()` with no start time of its own:
each row's parent, group and session) that a `/proc` scope's cache does
not hold, at about 2 ms each under the gate's load. Fixed with a
per-thread memory of start times read in the last second, used only as
the shortcut for a match (a mismatch is still decided on a fresh read;
sound because QNX does not reuse a pid within a second). htop's reads
before the first screen dropped to about 20 ms. The htop gate then passed
(core cksum 506653227, as was the full regression, 0 failures)
2 of 2 runs with 0 failures (5 s: 14 and 13 rows; meter 70.3% and 71.2%).
`procfs-bench` (20 children): pre-phase 198.4 and 206.2 ms, the Task 5
core 223.3 and 227.2 ms, now 215.6 and 224.5 ms.
In tmux, htop's first screen comes 4–6 s after `new-session` on both
cores (without tmux about 1.1 s on both), so the 5 s capture stays close
to the edge; the busy-meter check at 5 s remains the known flaky one.

**Review round (same day).**

- *Bare fork, 24 interleaved pairs* (one session, core cksum 1223528375,
  1000 × `( : )` each, alternating which core runs first): pre-phase
  mean 4.27 s, new 4.62 s; per-pair change mean +8.5%, standard
  deviation 8.8 points, 95% interval +4.8% to +12.2%. So the 8-round
  +9.7% above was not evidence of "within 10%": the interval reaches past
  it. Pairs ranged from −10% to +25%.
- *The pid gate's audit was weaker than it read.* Its first pass called
  `guest_pid_resolve` on every id, which reclaims a dead subject's slot,
  so the allocation sweep never met a dead slot (`audit_live_before=0`,
  `audit_sweep_kept=0`), and it counted keys on two ids but never a live
  process without one (the failure that matters: a live process's slot
  freed and its id reissued). The audit now reads slots with
  `guest_pid_inspect` (no judging, no reclaim); `--live FILE` requires an
  id for every live storm core; `--expect-dead` requires dead slots
  before the sweep, which must reclaim every one. And the storm's kills
  rarely reached a fork child (a `pidin` listing takes about 3 s), so
  `guest-pid-test --storm-kill` now picks targets from the table: a
  claimant mid-claim first, else the newest fork child not yet exec'd
  (a process slot with start time 0), Linuxemu cores only.
- *Gates on core cksum 1223528375:* `run-pid-gate.sh`
  `pid_gate_failures=0`: two sessions pass (pid 4, comm sleep, status
  143); `storm_kill_fork_children=329`, `storm_kill_claiming=0`,
  `storm_kill_pending=0` (no kill landed inside the claim window itself);
  mid-storm `audit_live_checked=3 audit_live_gone=1
  audit_live_missing=0 audit_duplicates_before=0`; after the storm
  `audit_dead_before=9`, the sweep reclaimed all (`audit_dead_after=0`,
  `audit_sweep_kept=0`, `audit_duplicates_after=0`); real table absent
  before and after. Android gate 3 of 3 `android_gate_dynamic=main`,
  `android_gate_failures=0`. Corpus `apps=11 compatible=10` in one run
  (Node.js fails at start-up as before).
- The table's millisecond clock is now `uint32_t`, compared by
  difference (a signed 32-bit `long` of milliseconds overflowed after
  24.8 days of uptime); `guest-pid-test` case `clock-wrap` drives a test
  clock across the wrap.

**Final review fixes (same day, core cksum 2969719747).**

- A `fork` that finds the table full no longer yields a child that
  exits: a fork child that finds no free id now waits for the parent's
  `guest_pid_forked` and takes the id the parent got, or is killed by
  the parent, which returns `EAGAIN` (its `SIGCHLD` may still reach the
  guest). `guest-pid-test` case `fork-full`.
- The allocator, passing busy slots, now judges them on ESRCH only: no
  start-time read per passed slot on every claim and thread creation. A
  key's own lookup still decides a start-time mismatch on a fresh read.
  `guest-pid-test` case `sweep-no-read`. Both new cases fail on the
  previous `guest_pid.c` and pass now.
- Gates on core cksum 2969719747 (`guest-pid-test` cksum 2670294593):
  `guest-pid-test` 18 of 18; `run-process-smoke`, `run-signal-smoke`,
  `run-event-smoke`, `run-procfs-smoke` 0 failures; `run-pid-gate.sh`
  `pid_gate_failures=0` (session A status 143; storm 352 kills of fork
  children; mid-storm `audit_live_missing=0`; after it
  `audit_dead_before=9`, `audit_dead_after=0`, `audit_duplicates_after=0`);
  full regression (`ssh -tt … run-full-regression.sh`) every suite ok,
  `rootfs_world_restore=ok`, `rootfs_resolver_restore=ok`,
  `linuxemu_full_regression_failures=0`.
- htop gate, 6 runs on this core: 3 clean, 1 failing only the known-flaky
  busy-meter check at 5 s (69.2%), and 2 with the pane still empty at 5 s
  (9 failures each; every 65 s check passed). The previous core
  (1223528375, rebuilt from 6ac0341 with the same cksum), interleaved
  with this one: 1 clean, 1 empty at 5 s; this core 2 clean in the same
  session. The empty first capture comes from tmux starting htop near
  the 5 s edge (above), on both cores; this wave only removes
  start-time reads from htop's path.

**Watch item (final review).** A hidden `/proc/<pid>/as` descriptor
(`scan_visible`'s per-pid start-time read, `procfs_process_identity`
outside a `/proc` scope) that is open while another thread forks is
inherited by the child until its `execve` or exit (the descriptor is
`O_CLOEXEC`). It is hidden (above the guest's range), so no
guest-visible descriptor crosses a fork, and it is read-only and closed
at once in the parent; the same class as the hidden netlink and netif
sockets. Fork only excludes transient descriptors
(`guest_fd_transient_exclusive_begin`), not hidden ones.

## 2026-11-29 — QNX file mmap returns another file's pages after inode reuse (Phase 6 part 1 gate)

Found by the Android gate (`scripts/run-android-gate.sh`), which used to
remove its unpacked tree and unpack `android-gate.tar` again on every run.
It looks like the fault behind the 2026-11-21 python3 crash (QNX `mmap`
returning wrong file pages, trigger not found then); this time it
reproduced at will.

- **Symptom.** In 2 of 3 gate runs, then 2 of 3 again, the dynamic run
  failed at load with `linuxemu load: No such process` (a stale errno: the
  loader's "no patch site at all" path), the linker's code segment
  reporting `sites=0` instead of 60. Another time the static program got
  1 of its 3 sites and exited 4. A tree that failed kept failing (4 of 4
  direct runs); a tree that passed kept passing (20 of 20).
- **Both cores.** Unpacking afresh before each pair of runs, the
  pre-Phase-6 core and the new core failed together, on the same rounds
  (rounds 2, 4 and 6 of 6; they passed rounds 1, 3 and 5). The new core
  reached `main()` on every good round, the old one never (the liblog
  futex).
- **Cause.** A native probe (map the file `PROT_READ`, `MAP_PRIVATE`,
  compare with `pread`) on a failing tree: 9 of 13 files differed, for
  example the linker in 34729 of 180940 bytes from byte 24, and
  `liblog.so`'s inode was the linker's inode in the previous (good) tree.
  `rm -rf` then unpacking at once gives the new files the inodes just
  freed, and QNX's file mapping can then return the old files' pages;
  `pread` returns the right bytes. Unpacking next to the old tree (no
  inode freed just before) gave 13 of 13 matching files. Inodes freed
  minutes earlier can still carry stale pages: one later unpack (after a
  failing tree was removed) was bad in 11 of 13 files.
- **What it hits in Linuxemu.** The stripped-code decoder maps the whole
  file (`decode_file` in `src/arm_patch.c`) and so decodes stale bytes;
  the loaded code itself is copied with `pread` and is right. Any other
  read-only file mapping that QNX serves directly can show stale pages.
- **Worked around in the gate only.** The gate now unpacks only when the
  tarball changes, next to the old tree. **Not fixed:** reading the file
  with `pread` in the decoder (as the loader already does for code) would
  remove this case; left for a follow-up.

## 2026-11-30 — Phase 6 part 2 gate: shared futexes, robust lists, vfork (Passport, devuser)

Branch `phase6b-shared-futexes` at 895a80d plus Task 5: the gate and two
core fixes it forced (bionic's `fork`, and a vfork child's own fork, both
below). Final dev core cksum `2375650180` (404939 bytes); the Android,
futex and Python results below were first taken on `2779287599` (the
`fork` fix only) and the gates rerun on the final core. The pre-phase
core is `build/linuxemu-pre-phase6b` (cksum `2969719747`, local master
a604404's core). Battery 85% to 46%, not charging. The user's real futex
table (`/dev/shmem/linuxemu-futex-<uid>-v1`) was absent
before and after every run: each harness names its own.

**Android gate** (`scripts/run-android-gate.sh`; tarball built on the
laptop by `scripts/build-android-gate.sh`, which now also builds
`/data/android-futex` and copies Android's `/system/bin/sh`): 3 of 3 on
2779287599 and 3 of 3 on the final core, each

```text
static exit=0 expected=0
static sites data/android-syscall reported=3 expected=3
dynamic sites system/bin/linker reported=60 expected=60
dynamic sites system/lib/libc.so reported=232 expected=232
dynamic patch-sites total=292
android_gate_dynamic=main
=== dynamic bionic program: shared futex across fork, system() ===
futex refused=no expected=no
futex sites data/android-futex reported=0 expected=0
futex exit=0 expected=0
android_futex=ok
android_gate_failures=0
```

`android-futex` (bionic, through Android 6's linker) maps a file
`MAP_SHARED`, forks; the child waits with `syscall(__NR_futex, w,
FUTEX_WAIT, 0, NULL)` (no private flag, as bionic's `__futex_wait`); the
parent stores 1 and `FUTEX_WAKE` must report 1 woken; then
`system("exit 4")` must give 4. On the pre-phase core it fails at
`fork`: `android-futex: check 11 failed: fork (errno 22 Invalid
argument)`. What the gate found on the way:

- **bionic's `fork()` was `EINVAL`** (both cores). Android 6's `fork()`
  is `clone(CLONE_CHILD_SETTID|CLONE_CHILD_CLEARTID|SIGCHLD, 0, 0, 0,
  &tid)` (glibc's is the same); the core took flags above the signal
  byte only with `CLONE_VM` (a thread) or as the vfork form. **Fixed:**
  that exact flag set is now a fork whose child stores its tid at `ctid`
  and registers it as its `clear_child_tid` (`linux_fork_tid`,
  `src/linux_syscall.c`): cleared and woken at a non-main thread's exit,
  as on Linux; the process's own exit skips it, as Linux's `mm_release`
  does for a single-threaded exit.
- **Android 6's 32-bit `sigaction()` is the legacy call 67, which the
  core doesn't implement (`ENOSYS`).** So no bionic program installs a
  handler. The brief's `system("/system/bin/sh -c 'exit 4'")` hung: the
  outer `sh` forks, blocks SIGCHLD and waits in `rt_sigsuspend` for a
  SIGCHLD whose handler was never installed (a bionic test program doing
  the same — SIGCHLD handler, fork, `sigsuspend` — hangs on both cores;
  the same program built with musl returns at once). The gate therefore
  runs `system("exit 4")` (bionic runs `/system/bin/sh -c 'exit 4'`,
  which needs no fork). **Fixed 2026-12-05** (see that entry).
  The diagnostics also list `madvise` `ENOSYS` and `prctl(PR_SET_VMA)`
  `EINVAL` from bionic's allocator, harmless here.
- `LINUXEMU_VERBOSE` does not cross a guest `execve`, so the exec'd
  `sh`'s patch-sites lines never print; the gate checks only
  `android-futex`'s sites, and the exit status 4 shows `sh` ran.

**Futex gate** (`scripts/run-futex-gate.sh`, new, also in the full
regression; it always names its own table):

```text
real table before: absent
=== native storm ===
guest_futex_test.storm_kills=112 waits=4258 long_waits=0
guest_futex_test.storm=ok
guest-futex-test storm exit=0 expected=0
=== guest storm (20s, 6 roles) ===
storm: kill -9 sent=40
futex_storm role=0 rounds=559 timeouts=4
futex_storm role=1 rounds=437 timeouts=0
futex_storm role=2 rounds=175 timeouts=13
futex_storm role=3 rounds=63 timeouts=0
futex_storm role=4 rounds=844 timeouts=29
futex_storm role=5 rounds=747 timeouts=0
futex_storm_drain rounds=38131 woken=0
guest_futex_audit used=0 dead=0 (after 0 retries)
storm: rounds=38131 expected>=3000
=== real table ===
real table after: absent
futex_gate_failures=0
```

Six `futex-shared storm` roles (3 ping-pong pairs, one word each in a
`MAP_SHARED` file in the rootfs's `/tmp`) run under the core while the
script `kill -9`s one every 200 ms (round robin) and restarts it; then all
stop, a drain wake scans each word, and `guest-futex-test --audit` must
read 0 slots in use and 0 dead. The script sleeps 200 ms between kills,
but each kill, reap and restart costs about 300 ms more under the storm's
load (it was 14 kills in 20 s before the roles slept 1 ms per round), so
the pace is about 2 kills a second. The per-role lines are the survivors'
counts since their last restart. On the pre-phase core the table is never
used (audit 0/0), but wakes don't cross processes, every wait runs to its
100 ms timeout, and the pairs make `rounds=1206` (`futex_gate_failures=1`,
"too few rounds"). An earlier run on the Task 4 core (cksum 1581142443,
before the roles slept) gave the same verdicts: 26960 rounds, 14 kills,
audit 0/0.

**Python `multiprocessing`** (`guest-tests/python-multiprocessing.py`, in
`scripts/run-python-smoke.sh`): a `Lock` shared by 4 processes adding to
a `Value` 1,000 times each (4000), a `Queue` of 1,000 items from two
producers, `Pool(4).map` of 100 squares. With the `fork` start method
`mp=ok` in 21.6 s; with `spawn` `mp=ok` in 151 s. The pre-phase core
hangs: `AssertionError: lock worker exit None` (the workers were still
blocked after `join(60)`). The `/dev/shm` question of the design: musl's
`sem_open` files in a rootfs disk directory, mapped `MAP_SHARED`, work;
no QNX file-mapping fault showed. Three things stood in the way first,
none in this part's code:

- The rootfs has no `/dev/shm`, so `sem_open` gave `ENOENT`
  (`FileNotFoundError` from `SemLock`). The smoke makes the directory for
  its run (mode 1777) and removes it.
- Python started by a host path (`linuxemu ROOT/usr/bin/python3`) has
  that host path as `sys.executable`
  (`b'//test-rootfs/usr/bin/python3'` in a probe), so the resource
  tracker's exec fails (it exits 255; `BrokenPipeError` in the parent).
  The smoke starts it with `--linuxemu-exec ROOT / ROOT/usr/bin/python3
  /usr/bin/python3`.
- Python 3.14's default start method, `forkserver`, fails at
  `socket.socket(fileno=...)`: `OSError: [Errno 92] Protocol not
  available`. A probe: `getsockopt(SO_TYPE)` gives 1, `SO_PROTOCOL` and
  `SO_DOMAIN` give `ENOPROTOOPT`. **Not fixed.** The test sets `fork`.

**vfork: a child's own fork held the parent's wait (Task 4 bug, found by
the corpus).** On core 2779287599 the corpus scored nginx `basic=fail`,
`idle client not closed within 2-6s (took 10s)`, 3 of 3 runs. The stage
runs `timeout 10 nc …`: BusyBox `timeout 10 sleep 1` took 10.4 s and
ended `Terminated` (the pre-phase core: 1.3 s, status 0). BusyBox's
`timeout` vforks a child that forks a watcher (which daemonizes and
lives until the timeout) and exits; the watcher inherited the vfork
wait pipe's write end, so the parent's `vfork` returned only when the
watcher ended. Linux ends the wait at the vfork child's own exec or
exit. **Fixed** (`vfork_notify_fd`, `src/linux_syscall.c`): a fork's
child closes the write end its parent inherited as a vfork child.
New `vfork-wait` check 19 (the vfork child forks a 2 s grandchild and
`_exit`s: the parent must return within 1 s) fails on 2779287599
(`returned after 2012 ms`) and passes on 2375650180 (full fixture 3 of
3); the pre-phase core passes it (it never waits). After the fix
`timeout 10 sleep 1` takes 1.28 s with status 0 and nginx passes
every stage.

**Full regression** (`ssh -tt … run-full-regression.sh`) on the final
core 2375650180: every suite `ok`, including the new `run-futex-gate`
(`storm: kill -9 sent=37`, `rounds=36916`, `guest_futex_audit used=0
dead=0`, real table absent before and after), `run-process-smoke`
(`vfork-wait: all checks passed`, check 19 included) and
`run-python-smoke` (`mp_start_method=fork`, `mp=ok`);
`rootfs_world_restore=ok`, `rootfs_resolver_restore=ok`,
`rootfs_package_count=16`, `linuxemu_full_regression_failures=0`. On
2779287599 it had also passed (futex gate 41 kills, 38349 rounds, audit
0/0), after a first run that failed only `run-terminal-time-smoke`'s
bash-job-control check: it needs `guest-tests/fixtures/pty-drive-armhf`
executable, and on the device that file had lost its execute bit in a
sync earlier in the day (git stores the fixtures as mode 644). Restored
with `chmod 755`.

**Corpus** (`sh scripts/run-corpus.sh`, final core): `corpus apps=11
compatible=10`, the same apps as before: Node.js fails at start-up as
before (`fatal signal=0x0000000b … address=0x00000000`). On 2779287599 it
was 9 of 11 (nginx, the vfork bug above).

**Speed** against the pre-phase core (new core 2779287599), cores
alternated, 5 rounds
(`build/guest-tests/*` directly; `test-rootfs` BusyBox `sh` loops):

| Measure | pre-phase6b | new | change (medians) |
|---|---|---|---|
| 20 × `futex-contention-stress` | 0.84, 0.64, 0.71, 0.65, 0.73 s | 0.71, 0.66, 0.65, 0.69, 0.66 s | −7% |
| `thread-lifecycle-stress` | 0.68, 0.80, 0.68, 1.03, 0.81 s | 0.81, 0.80, 0.67, 0.67, 0.68 s | −15% |
| 200 × fork + exec `/bin/true` | 12.95, 13.21, 13.05, 13.41, 13.09 s | 13.59, 13.26, 13.48, 13.58, 16.66 s | +3.7% |
| 1000 × bare fork `( : )` | 4.41, 4.37, 4.13, 4.31, 4.06 s | 4.07, 4.29, 4.04, 4.15, 4.36 s | −3.7% |
| `run-loader-process-stress` (3 rounds) | 10.33, 10.62, 10.58 s | 10.85, 10.60, 10.49 s | +0.2% |

The private futex path and the thread suites are within 5% (the
differences are noise at this resolution: QNX's clock has 1 ms ticks and
a 20-run futex sample takes 0.7 s); fork, exec and process stress within
10% (fork plus exec by mean +7.4%, the one 16.66 s round included).

On the final core (a vfork child's fork now closes one descriptor),
3 more alternated rounds; the first round of both cores ran while the
device was still busy (pre-phase 31.28 s and 6.11 s, new 21.91 s and
4.11 s) and is left out: fork plus exec 13.11, 12.87 s against 13.71,
13.25 s (+3.8%), bare fork 4.17, 4.08 s against 4.19, 4.20 s (+1.6%),
futex-contention and thread-lifecycle the same to 0.01 s.

**Not run:** `scripts/run-iopkt-stress.sh` (excluded by the constraints).

## 2026-12-05 — The legacy sigaction call (67) for Android's bionic (Passport, devuser)

**Cause.** The dispatch had no case for call 67, so it gave `ENOSYS`.
Android 6's 32-bit bionic `sigaction()` is `__sigaction`, which makes
exactly that call (`mov r7, #67; svc 0` in the image's `libc.so`; bionic
keeps the legacy call because the 32-bit `struct sigaction` has a
one-word `sigset_t`). So no bionic program installed a handler, and
Android's `sh` hung on a command that forks (Phase 6 part 2 gate entry).

**Fix.** `guest_signal_legacy_action` (`src/guest_signal.c`) converts
`struct old_sigaction` (handler, mask, flags, restorer) to the
`rt_sigaction` action and back, as Linux's `sys_sigaction` does: a new
action's upper mask word is 0, the old action gives the lower word, and
it is written only when the call succeeds (SIGKILL/SIGSTOP and signals
outside 1–64 are `EINVAL` with the old action untouched).

**Tests.**
- `guest-tests/signal-legacy-action.S` (in `run-signal-smoke.sh`):
  install, query, cross-read with `rt_sigaction` both ways, a plain-frame
  handler that runs and returns, invalid signals, set and read in one
  call. Pre-fix core (2518801605): exit 10 (the install). New core
  (3934198887): exit 0.
- Android gate (`android-futex`): a handler installed by bionic's
  `sigaction()` with SIGUSR2 in its mask runs on `raise` and reads back,
  then `system("/system/bin/sh -c 'exit 4'")`, whose outer `sh` forks,
  gives 4. Pre-fix core: `check 16 failed: sigaction set (errno 38)`.
  New core: `android_futex=ok`, `android_gate_failures=0`.
- `run-signal-smoke.sh` on the new core: exit 0.
- Full regression on the new core (3934198887):
  `linuxemu_full_regression_failures=0` (19 suites; battery 5–9%, on
  the charger).

## 2026-12-05 — Phase 6 part 3 probe: mode bits, link counts, inode reuse (Passport, devuser)

`native-probes/owner-probe.c`, run natively as the app user in a scratch
directory under the dev tree's `build/` (removed afterwards). Results:

- `chmod_setuid_file=kept (mode=4755)`
- `chmod_setgid_file=kept (mode=2755)`
- `chmod_setgid_dir=kept (mode=2755)`
- `chmod_sticky_dir=kept (mode=1777)`
- `nlink_after_link=2`, `nlink_after_unlink=1`
- Inode reuse, counted as same-directory creates (files of one directory
  only; no timing is measured) until a create gets the unlinked victim's
  `st_ino`:
  - `inode_reuse_creates_empty=1` (empty victim, closed, unlinked)
  - `inode_reuse_creates_data64k=1` (victim with 64 KiB written, closed,
    unlinked)
  - `inode_reuse_creates_open=none-in-1000` (victim unlinked while still
    open: 1000 creates never got its inode), then
    `inode_reuse_after_close_open=reused-on-next-create` (first create after
    closing the fd gets it).
- `exec_setuid_kept=kept (mode=4755)` after chmod on a copy of `/bin/true`
- `exec_setuid_after_overwrite=dropped (mode=0755)`: rewriting the file
  (open with O_TRUNC, as `cp` does) clears the setuid bit, as on Linux.

Consequences: setuid, setgid and sticky are all stored by QNX, so modes need
no owner-store field. A freed inode number is handed out again by the very
next create in the same directory, so an owner store keyed by inode must
invalidate on unlink; an unlinked-but-open file keeps its inode until the
last close. Other directories and a delayed reuse were not tested.

## 2026-12-05 — Phase 6 part 3 gate: guest ids and the owner store (Passport, devuser)

Core with the part's tasks 1 to 6b plus four small fixes found by the
regression (below); branch `phase6c-guest-ids`. Battery 91% to 68%, not
charging.

**Android gate** (`scripts/run-android-gate.sh`, the new bionic program
`guest-tests/android-cred.c`): as the guest's root, mkdir and chown
`/data/app-10001` to 10001:10001; a forked child does zygote's
`setgroups(3003)`, `setresgid` and `setresuid` to 10001, then sees
`getresuid`/`getresgid` 10001, the directory owned 10001:10001 through
`stat`, `Uid:` 10001 in `/proc/self/status`, an empty effective set from
`capget`, and `setuid(0)` gives `EPERM`. Result: `cred exit=0`,
`android_cred=ok`, `android_gate_failures=0` (static, dynamic and futex
programs unchanged, patch sites as the laptop counted them).

**Full regression** (`ssh -tt`, tier 2): the suites broke on four tests
that expected the old ids, and one flake:

- `process-resource-syscalls` (guest test): the guest is root, so
  `setpriority(-5)` now succeeds and `capget` returns a full effective set;
  the test now resets the nice value and expects a non-empty set. The core
  fix: `setpriority`, `PRIO_USER`, `prlimit` hard-limit raises and
  `oom_score_adj` checked the real QNX euid (`geteuid() != 0`) and so
  refused a guest root; they use the guest's effective uid.
  `run-linuxemu-smoke.sh` no longer expects the `capset-nonzero` report (a
  root guest may set capabilities).
- `run-libuv-smoke.sh`: libuv's runner refuses to run as root; the runner
  sets `LINUXEMU_GUEST_UID=host` for its guests (so the libuv tests run in
  host mode and do not cover the guest-root path).
- `run-package-smoke.sh`: `apk add` now runs without `--no-chown` and the
  installed `/usr/bin/nano` must read 0:0.
- `procfs-bench` check 10 (average pass above 250 ms for 20 children): 286
  ms on this core and 281 ms on the pre-part core, the known timing flake;
  every other procfs check passes.
- `fork-fd-churn` (the fork-while-closing-fds race) failed once with
  `EINVAL` from QNX's `fork()` (the race its comment describes) and
  passed on rerun. Over 34 solo runs the new core failed 2 times and the
  pre-part core 0 of 33; too few to tell a rate change from noise, noted
  for the next part.

After the fixes the suites from the first failure on were run in order
(the runner stops at the first failing suite): `linuxemu_full_regression_failures=0`
with `rootfs_world_restore=ok`; the earlier suites passed in the run that
stopped at procfs. Corpus: `corpus apps=11 compatible=10` (node's start-up
fault as before).

**Speed** (milliseconds, `build/linuxemu-pre-phase6c` against the part's
core, in the test rootfs through `--linuxemu-exec`; 5 rounds with the cores
alternated, medians; the fork rows come from a second batch of 5 rounds
with the order reversed, first batch in brackets). The first round of the
first batch has cold-cache outliers on the pre-part core.

| Test | Pre-part | Part 3 | Change |
| --- | --- | --- | --- |
| `find / -xdev` | 2182 | 1936 | -11% (noise: pre-part outliers) |
| `ls -lR /usr` | 1771 | 1842 | +4.0% |
| 200 x fork + exec `/bin/true` | 11311 (11794) | 12001 (12517) | +6.1% (+6.1%) |
| 1000 x bare fork | 3968 (4090) | 4206 (4290) | +6.0% (+4.9%) |

Fork and fork plus exec cost about 6% more, over the 5% budget. The
controller's native probe found QNX `fork()` costs about 0.2 ms more per
touched MiB of shared memory, and the pid-table slot had doubled from 32 to
64 bytes. The fix round cut the slot to 48 bytes (four id words, the
unpublished mark is `ruid` = 0xffffffff, the table is now `-v3`), and added
a bounded retry of `fork()` on `EINVAL` (16 tries, like the EBADF retry).
Re-measured (5 rounds, cores alternated, medians, ms):

| Test | Pre-part | Part 3 (48-byte slot) | Change |
| --- | --- | --- | --- |
| 200 x fork + exec `/bin/true` | 11343 | 12118 | +6.8% |
| 1000 x bare fork | 4044 | 4348 | +7.5% |

No improvement (the numbers moved by noise): the slot size is not the
cause, or not the only one. Not investigated further in this round;
`fork-fd-churn` 0 failures in 30 solo runs after the EINVAL retry.

**The owner store's size (fix round 2).** A bisect over the part's
commits (1000 bare forks, medians) put the step at Task 6, the first
commit where every guest process maps the owner store: 4.1 s before, 4.6
s after; with `LINUXEMU_GUEST_UID=host` (no store mapped) the core was
close to the pre-part one. A native probe showed QNX `fork()` getting
slower with the size of the process's `MAP_SHARED` mappings (about 550
ms for 500 forks with none, 700 with 3 MiB untouched, 890 with 3 MiB
touched), and the store was a fixed 2 MiB (65536 entries). The store now
starts at 4096 entries (128 KiB) and grows four times over (to 16384,
65536, 262144 entries) when more than half of it is in use; the core
also stopped re-reading the rootfs directory's `stat` when it opens the
store at each exec. Re-measured (same method, two batches of 5 rounds,
medians, ms):

| Test | Pre-part | Part 3 (growable store) | Change |
| --- | --- | --- | --- |
| 1000 x bare fork | 4111 / 4073 | 4146 / 4206 | +0.9% / +3.3% |
| 200 x fork + exec `/bin/true` | 11438 / 11452 | 12141 / 12287 | +6.1% / +7.3% |

Bare fork is back inside the 5% budget. Fork plus exec is not: in 3
rounds of 200 fork+exec, the part's core took 12138 ms as root and 11592
ms with `LINUXEMU_GUEST_UID=host`, the pre-part core 11319 ms. Most of the
root-only cost is opening the store at every exec: a native loop of the
store's open took 1.8 ms each in `test-rootfs` (under
`/accounts/1000/shared`, where a path lookup is slow: `stat` of the root
0.74 ms, `open` of the store 0.66 ms, `fstat` 0.16 ms, `mmap` 0.19 ms);
the stat is gone now. The store is now opened on first use (the first
lookup of a rootfs file's owner, or a `chown` or create) instead of at
start-up, and `execve` reads the executable's owner only when it has the
setuid or setgid bit (otherwise every fork child opened the store for
that check). Re-measured (same method, 5 rounds, medians, ms):

| Test | Pre-part | Part 3 (store opened on first use) | Change |
| --- | --- | --- | --- |
| 1000 x bare fork | 4041 | 4030 | -0.3% |
| 200 x fork + exec `/bin/true` | 11411 | 11735 | +2.8% |

Both are inside the 5% budget. One cost of the lazy open: when an image
dies in `execve` holding the store's writer lock (its pid stays in the
lock word), the lock is freed by the next image's open, now at its first
use of the store rather than at start-up. Other processes judge such a
holder dead sooner by its start time (QNX moves it at `execve`), but
without start times (identity 0) they wait until that first use, or
until the process exits.

Task 7b review fixes (same method, 5 rounds, medians, ms): an exec'd
image now hands its old image's lock back by CAS (and a start-time
takeover re-checks the holder's record after its slow start-time read),
the in-process map lock survives fork, and a process that cannot map a
grown store (EMFILE) records nothing instead of failing the call
(`owner-store-unmapped`). Speed after them: 1000 x bare fork 4156 vs
4042 (+2.8%), 200 x fork + exec `/bin/true` 11981 vs 11652 (+2.8%).

## 2026-12-05 — Phase 6 part 3 final-review fixes: owner-store lock and fds (Passport, devuser)

Fixes from the whole-branch review of part 3, each with a case in
`build/guest-owner-test` or `build/guest-cred-test` that failed before the
fix and passes after it.

- **Store fds out of the guest's range.** With the store opened on first
  use, its opens run inside ordinary syscalls while other guest threads
  run. They now go through `guest_fd_open_hidden_mode` (close-on-exec, in
  the hidden range, inside a transient window), so a concurrent fork/exec
  can't inherit them and a guest `dup2` can't land on them (`openhook`).
- **Repair duty is never lost.** A holder that took the lock over and
  can't repair (the store can't be mapped at its size, or a reset found
  the header already reset) now lets the lock go with `start_pid` kept, so
  the next holder repairs. A reader that keeps meeting an odd entry (or an
  odd generation) while the lock is free takes the free lock and repairs
  (`orphanodd`: before, every lookup over such an entry retried and the
  entry stayed odd forever).
- **Readers never wait for the writer lock.** A long walk's rebuild is
  asked for without the lock and done only when the lock is free right
  then; before, a `stat` could block behind a stopped writer
  (`readerblock`).
- **A fork child that gets a dead holder's pid no longer spins on itself.**
  A process's threads take the writer lock one at a time (a process-local
  word), so a thread that finds its own pid in the lock word hands it back
  as an exec'd image does, and repairs (`ownpid`).
- **Host mode hides the store's name** (`hostmode`) without opening it.
- **`capset` masks bits above capability 40** as Linux does, instead of
  `EPERM` (`capset_high_bits`).
- A growth that fails otherwise than at the largest size now says
  `owner-store-grow-failed`, not `owner-store-unmapped`.
- Accepted residual race, stated in `src/guest_owner.c`: a start-time
  taker descheduled between its re-check and its CAS, while an image with
  the same pid hands the lock back and takes it again, can still win the
  CAS; closing it needs a 64-bit CAS that the SDK's gcc 4.6 lacks. The
  cost is at most the entries being written.

Results: `guest-owner-test` 29 cases ok, `--storm` three times ok,
`guest-cred-test` and `guest-pid-test` ok; owner, cred, filesystem and
process smokes pass; warning-free build.

## 2026-12-06 — Phase 6 part 3 final validation (Passport, devuser)

On the final core (after the final-review fix wave; cksum 3634826445):

- Full regression: 21 suites, `linuxemu_full_regression_failures=0`
  (`rootfs_world_restore=ok`). Run with `TMPDIR` in the dev tree: until the
  next reboot the device's `/tmp` had turned into a plain `root:nto 755`
  directory (normally a symlink to `/dev/shmem`), so `sh` here-documents
  and `sort` could not create temporary files. A reboot restored the
  symlink.
- Android gate: `android_cred=ok`, `android_futex=ok`,
  `android_gate_failures=0`.
- `ls -lR /usr` in the test rootfs, 10 alternated rounds: medians 1.91 s
  (pre-part core) and 1.83 s (new core), within the 5% budget.
- Reboot check: a file chowned to 10001:10002 kept its owner across a
  reboot; the rootfs `st_dev` stayed 0x2800 and no `owner-store-reset`
  was logged, so the store's key is stable across reboots.

## 2026-12-06 — Node.js start-up: conditional TPIDRURO reads (Passport, devuser)

**Symptom:** every `node` run died at start-up with `fatal signal=0x0000000b
pc=0x…688 address=0x00000000`, after `madvise` `ENOSYS`, one refused
`mremap` and `membarrier` `EINVAL`. The roadmap blamed V8's memory calls.

**What the trace showed:** the `…688` fault is not the first one. A
syscall trace ends with Node's own SIGSEGV handler at work:
`rt_sigaction(SIGSEGV, SIG_DFL)`, `statx`/`fcntl` on fds 0–2 (Node's
`ResetStdio`), `rt_sigprocmask`, `tkill(self, SIGSEGV)`. The re-raised
signal (si_code `SI_USER`, so address 0) arrived at a pc outside guest
executable memory, so the trap handler reported it as fatal instead of
delivering it. A debug core that logs every guest SIGSEGV before
delivery found the real fault: guest pc `0x20e56eb8` (node at bias
`0x20000000`, so file offset `0xe56eb8`), `SEGV_MAPERR` at address 8:

```
mrcne p15, 0, r2, c13, c0, 3   @ 0x1e1d2f70
ldrne r1, [pc, #12]            @ 8
strne r3, [r2, r1]             @ r2 = 0
```

**Cause:** the patcher matched only `0xee1d0f70` under mask `0xffff0fff`,
that is condition AL. GCC emits conditional TPIDRURO reads for V8's
thread-locals: Node 24.22.3's executable segment has 683 AL reads (all
patched, `sites=684` with the svc) and 42 conditional ones (41 `mrcne`,
1 `mrceq` in `trap_handler::g_thread_in_wasm_code` access), every one
real code (40 after `cmp r3, #0`, two in conditional chains). Unpatched,
they run natively and read QNX's TPIDRURO, here 0.

**Fix:** `arm_is_tpidruro_read()` (`code_map.h`) matches any condition but
0xf (`mrc2`), and is used by `arm_patch_range`, `arm_patch_candidate`, the
stripped decoder's undecoded-site check and `code-map-compare`. The trap
applies an ARM site's condition to the guest's NZCV (`arm_condition_passed`)
and writes Rt only when it passes; the pc advances either way and the flags
are untouched. Thumb sites are unchanged (their original reads as AL; an IT
block's condition is still not checked, as before).

**Tests:** `tls-conditional` (smoke) checks eq/ne/hi/ls/lt/ge reads with
passing and failing conditions and that the flags survive: exit 4 on the
old core (`mrceq` returned QNX's value), 0 now. `code-map-test` gains the
matcher's cases (`mrc2`, TPIDRURW and `mcr` don't match).

**Result:** `node -e 'console.log(1+1)'` prints `2`; the Node corpus entry
passes every stage (`compatible=yes`). `madvise` (`MADV_DONTFORK`,
`ENOSYS`), the `mremap` grow-in-place without `MREMAP_MAYMOVE` and
`membarrier(REGISTER_PRIVATE_EXPEDITED)` are still reported but Node
copes with all three; they were never the blocker.

## 2026-12-06 — Node.js HTTPS: TCP_KEEPINTVL and TCP_KEEPCNT (Passport, devuser)

**Symptom:** Claude Code 2.1.112 (the last pure-JavaScript release) on
Node 24 reported `ENOPROTOOPT`. Trace: `setsockopt(fd, SOL_TCP, 5)`
(`TCP_KEEPINTVL`) returned -92, after `TCP_KEEPIDLE` (4) succeeded. libuv
sets idle, interval and count whenever Node enables keepalive, and fails
the call on any error.

**Native probe** (`setsockopt`/`getsockopt` on a TCP socket, options 3–8):
QNX accepts only 4 (`TCP_KEEPALIVE`, the idle time); 3, 5, 6, 7 and 8 fail
`ENOPROTOOPT`. The interval and count are system-wide sysctls:
`net.inet.tcp.keepintvl = 150` (half-second ticks, 75 s),
`net.inet.tcp.keepcnt = 8`, `net.inet.tcp.keepidle = 14400`.

**Fix:** `tcp_keepalive_tuning` (`linux_socket.c`) accepts a valid
interval or count on a TCP socket without applying it and reads back the
sysctl value; out of range is `EINVAL`, and a socket without
`TCP_KEEPALIVE` gets the host's error. Test `tcp-keepalive-syscalls`
(network smoke): exit 4 before, 0 after. Node's
`https.get('https://example.com/')` returns 200.

Also seen in the same runs, not fixed: `sched_yield` returns `ENOSYS`
(Node, once), and ripgrep's `mmap` with `MAP_STACK` (0x20000) is refused
as `mmap-flags`.

## 2026-12-06 — Node.js fetch: madvise(MADV_DONTNEED) (Passport, devuser)

**Symptom:** `fetch()` in Node 24 (undici, whose HTTP parser is
WebAssembly) aborted: `# Fatal error in , line 0 / # Check failed: 0 ==
ret.`, process terminated SIGTRAP at node offset `0x6c5414` (`OS::Abort`).

**Trace:** the last failing call before the abort is
`madvise(0x5b404000, 0x8000, MADV_DONTNEED)` → `ENOSYS`, from
`v8::base::PageAllocator::DiscardSystemPages` (node `0x6c6470`), which calls
`V8_Fatal` on any non-zero return. The memory had just been mapped
`PROT_NONE` and `mprotect`ed read-write-execute (WebAssembly code space).
Start-up's own `madvise` calls (`MADV_DONTFORK`, `ENOSYS`) were ignored by
V8, which is why plain `node -e` never hit this.

**Fix:** `linux_madvise` (`linux_syscall.c`). `MADV_DONTNEED` maps fresh
lazily-committed anonymous pages (`MAP_FIXED | MAP_LAZY`) over each private
anonymous run with its recorded protection and forgets patch sites there;
a check pass first refuses the whole call (`EINVAL`, `madvise-kind`) if any
run is file-backed private, the main stack or ELF-loaded, and an untracked
hole is `ENOMEM`. Shared mappings keep their data. Hints succeed without
effect; other advice is `EINVAL` (`madvise-advice`).
`guest_memory_runtime_advice_kind` reports each run's kind and protection.

**Tests:** `madvise-syscalls` (smoke): DONTNEED zeroes only its page and
leaves it writable, a read-only page reads zero too, hints keep data,
unaligned start and `MADV_REMOVE` are `EINVAL`, a hole is `ENOMEM`, length 0
succeeds, shared anonymous memory keeps its data. Exit 2 on the previous
core, 0 now. `fetch` to four HTTPS hosts returns their status codes (first
request about 13 s while V8 compiles the parser).

## 2026-12-09 — X11 clients and poll revents; /dev/tty for xterm (Passport, Term49 user)

**Device:** Passport (LAN address omitted), QNX 8.0.0 build 2018/02/21,
reinstalled; SSH runs as the Term49 app user (uid 101031000, gid 10103).
Linuxemu v0.2.0 installed, Alpine 3.24.2 armhf, libxcb 1.17.0-r2, libX11
1.8.14, xterm 410. XSDL (X.Org 1.11.4 in the Android 4.3 runtime) listening
on TCP 6000.

**Symptom:** with `DISPLAY=127.0.0.1:0`, `xdpyinfo` printed "unable to open
display" and `xterm` "Can't open display", with no message from the server.
A hand-made setup request through `nc` got the server's success reply, so
the network path and the server's access control were fine.

**Narrowing:** a 10-line `xcb_connect` program returned error 1
(`XCB_CONN_ERROR`, a stream error) against XSDL, and the same against a
fake X server in the guest (`fakex`, a valid one-screen setup reply). So
no XSDL was needed to reproduce it. `LINUXEMU_SYSTRACE=1` showed every
call succeeding: `socket(AF_INET, SOCK_STREAM|SOCK_CLOEXEC)`, `setsockopt`
`TCP_NODELAY` and `SO_KEEPALIVE`, `connect` 0, `getpeername` 0, `access`
of `~/.Xauthority` `ENOENT`, `fcntl` `F_SETFL O_NONBLOCK` and `F_SETFD`,
then `poll(fd, 1, -1)` returned 1, and the next call was
`shutdown(fd, SHUT_RDWR)` with no `writev` in between.

**Cause 1 (poll):** libxcb's `_xcb_conn_wait` (`xcb_conn.c`) treats any
revents bit it didn't request as an error ("such as POLLNVAL") and shuts
the connection down. It asks for `POLLIN|POLLOUT` (0x005). `do_poll`
(`linux_poll.c`) wrote back `linux_poll_events_to_linux(revents)`, and that
translation sets both bits of a pair: QNX `POLLOUT` became Linux
`POLLOUT|POLLWRNORM` (0x104), and `POLLRDNORM` became `POLLIN|POLLRDNORM`.
Linux's `do_pollfd` masks revents to `events | POLLERR | POLLHUP`
(`POLLNVAL` is always reported), so a Linux guest never sees an
unrequested `POLLWRNORM`. Most programs ignore extra bits, so nothing else
had shown this. epoll already masked by the requested events, and select
reads either bit of each pair.

**Fix 1:** `do_poll` masks each entry's revents to the requested events
plus `POLLERR`, `POLLHUP` and `POLLNVAL`.

**Cause 2 (xterm, found after fix 1):** xterm opened its window, then its
child looped on "open ttydev: No such file or directory". With
`USE_SYSV_PGRP` (Linux builds), xterm's child (`main.c`, `spawnXTerm`)
opens the pty slave as a new session's leader and then requires
`open("/dev/tty")` to succeed. The `perror` reports `/dev/tty`'s errno,
not the slave's. `resolve_guest_device` (`guest_path.c`) passed only
`/dev/null` and `/dev/pts/N` through to the host. Guest `/dev/tty` became
`rootfs/dev/tty`, which doesn't exist, so it was `ENOENT` in every state.
QNX's own `/dev/tty` behaves like Linux's (measured in the guest after the
change): `ENXIO` with no controlling terminal, and after `setsid` and a
slave open, it opens the slave.

**Fix 2:** `/dev/tty` is a host-passthrough device like `/dev/null`, and
`/proc/self/fd` names it `/dev/tty`.

**Tests:**
- `x11-handshake` (event smoke; `guest-tests/x11-handshake.c`) forks a
  fake X server on loopback, then connects the way libxcb does
  (`SOCK_CLOEXEC`, the two options, `getpeername`, non-blocking, `poll`,
  `writev`, and `recvmsg` with a control buffer). It requires exact poll
  revents (`POLLOUT` alone for `POLLIN|POLLOUT`; `POLLIN` alone; and
  `POLLWRNORM` and `POLLRDNORM` when those are what was asked).
  Exit 12 (revents 0x104) on the v0.2.0 core, 0 now.
- `pty-ctty` (terminal/time smoke; `guest-tests/pty-ctty.c`): `/dev/tty`
  is a character device, `ENXIO` after `setsid`, and opens after the
  leader opens the slave; a line written to it is read from the master.
  Exit 11 on the v0.2.0 core, 0 now.
- With both fixes, against XSDL:
  - `xcb_connect` returns 0 with vendor "The X.Org Foundation".
  - `xdpyinfo` prints the server (X.Org 1.11.4, 21 extensions).
  - `xwininfo -root -tree` lists the xeyes and xterm windows.
  - Keys sent with XTEST (`xdotool windowfocus` + `type`/`key`) reach the
    shell in xterm, on `/dev/pts/3`. A typed `echo typed-ok > ~/typed.txt`
    ran, and a `read` script got `abc`.
- The raw `nc` handshake gets the 260-byte reply on both cores.
- Release regression on the fixed core: all 21 suites pass. The first 16
  ran in `run-full-regression.sh`. It stopped at `run-libuv-smoke` because
  the dev tree had been rebuilt after the device reinstall: the libuv tests
  weren't built yet, and the pinned luajit and gcc/make closures were
  missing. Loader-stress, python and git then passed in one separate run.
  After the closures were restored and `build-libuv-tests.sh` had run,
  libuv and JIT passed too. The script's end-of-run rootfs checks (world
  file, `resolv.conf`, 16 packages) were run by hand afterwards and pass. `pty-drive-armhf` is now
  executable in git: the terminal suite's job-control step requires `-x`, so
  a fresh checkout failed it.

**`LINUXEMU_DIAGNOSTICS`:** the path is a **host** path, opened with QNX
`open` (`linux_diagnostics_runtime.c`). `LINUXEMU_DIAGNOSTICS=/tmp/d.log`
writes QNX `/tmp/d.log`, not `rootfs/tmp/d.log`. A guest that sets it in
its own environment passes it on through `execve`, still as a host path.
No file at all means nothing was counted: the report is written only when
a call was unsupported. For `xcbprobe` nothing was written (the failing
`poll` is supported). A guest `ionice -p 1` (`ioprio_get`, `ENOSYS`) in the
same run did write QNX `/tmp/d.log`. So the empty result in the report
meant "a supported call returned a wrong result", as it turned out.

**Supplementary groups under `su`:** `su -c id` as root gives
`groups=0(root),0(root),1(bin),…`. musl's `getgrouplist` (called by
`initgroups` in BusyBox `su`) puts the base gid first, then every group
whose member list names the user, without removing duplicates (glibc
removes them). Alpine's `/etc/group` has `root:x:0:root`, so 0 is listed
twice. A guest program calling `getgrouplist("root", 0)` directly gets
`0 0 1 2 3 4 6 10 11 20 26 27`, and `getgroups` after `setgroups` returns
the same list. Linuxemu stores the list it is given, which is right.
Linux doesn't remove duplicates either, so real Alpine prints the same
thing. `su me -c id` gives `groups=1000(me)`. One difference, not fixed:
Linux's `setgroups` sorts the list (`groups_sort`), and
`guest_cred_setgroups` keeps the caller's order. That isn't visible here,
because musl's list is already in ascending order.

**Also fixed (installer):** `/etc/profile.d/linuxemu.sh` exported
`HOME=/home/linuxemu` and `SHELL=/bin/bash` for every login shell. So
`su - me` gave `HOME=/home/linuxemu`, and xterm's shell wrote `~` files
there. `install-linuxemu.sh` no longer writes those two lines (the launcher
already sets both for its own session). Existing installs keep the old file
until they are reinstalled; deleting the two lines fixes it in place.

**Also found, not fixed here:**
- A guest `LD_PRELOAD` reaches the host loader. `hidden_environment`
  (`guest_process.c`) drops `LD_LIBRARY_PATH` from the exec environment,
  but not `LD_PRELOAD`. A guest `LD_PRELOAD=/tmp/x.so prog` then fails in
  QNX's loader: `ldd:FATAL: Could not preload library /tmp/x.so`.
- XSDL sometimes left a new client's 12-byte setup request unread (server
  Recv-Q 12 in `netstat`) until later. It read it on its own after a short
  while. A `nc` handshake made at that time got no reply on either core.
- The installed rootfs's `/tmp` is mode 2775, not 1777 (the shared
  filesystem's setgid directory). Users other than root can still create
  files there.
