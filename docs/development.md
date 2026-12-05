# Development

How to build Linuxemu on the device, run its test suites, and measure
compatibility. For installing a release, see the [README](../README.md) and
[installation.md](installation.md).

- [Building and testing on the device](#building-and-testing-on-the-device)
- [Diagnostics](#diagnostics)
- [Application corpus](#application-corpus)
- [Source layout](#source-layout)
- [Verified behaviour](#verified-behaviour)
- [Detailed limits](#detailed-limits)

## Building and testing on the device

The phone workspace is `/accounts/1000/shared/misc/linuxemu-dev`. With the recovered SDK extracted to its `sdk` directory:

```sh
cd /accounts/1000/shared/misc/linuxemu-dev
sh scripts/build-native-probes.sh
```

Run the non-destructive native contract suite:

```sh
sh scripts/run-native-probes.sh
```

Run the minimal Linux guest suite:

```sh
sh scripts/run-linuxemu-smoke.sh
```

Run malformed-ELF and occupied-address rejection tests:

```sh
sh scripts/run-loader-negative-tests.sh
```

Fetch the pinned Alpine 3.24.2 armhf fixture on the laptop:

```sh
sh scripts/fetch-alpine-test-rootfs.sh
```

Extract that rootfs as `test-rootfs` in the device workspace, then run:

```sh
sh scripts/run-dynamic-smoke.sh
```

Run the file, metadata, path-containment, and shell-redirection suite:

```sh
sh scripts/run-filesystem-smoke.sh
```

Run pipelines, child execution, waiting, cwd inheritance, and environment tests:

```sh
sh scripts/run-process-smoke.sh
```

Run clock, sleep, poll/select, terminal conversion, and interactive-shell tests. Allocate a pseudo-terminal so the terminal round trip runs:

```sh
ssh -tt bb10 'cd /accounts/1000/shared/misc/linuxemu-dev && sh scripts/run-terminal-time-smoke.sh'
```

This suite also runs the pinned musl `forkpty` fixture. Rebuild it while Alpine
`build-base` is temporarily installed with
`sh scripts/build-forkpty-fixture.sh`.

Run direct socket coverage, nonblocking connection readiness, loopback HTTP,
DNS, and connection-error tests:

```sh
sh scripts/run-network-smoke.sh
```

The DNS test defaults to resolver `192.168.0.1` and name `example.com`.
Override them with `DNS_SERVER` and `DNS_NAME` when the device is on another
network.

Run HTTPS certificate, repository refresh, package install/trigger/execute/remove,
and cleanup tests:

```sh
sh scripts/run-package-smoke.sh
```

This suite temporarily writes the configured resolver into the guest rootfs and
restores the prior resolver and package world state on exit.

Run synthetic thread/futex races, a self-stack-unmap/exit regression, 2,000
thread lifecycle cycles, and the pinned Alpine musl pthread fixture:

```sh
sh scripts/run-thread-smoke.sh
```

The fixture source is `guest-tests/pthread-smoke.c`. To rebuild its ARM binary,
temporarily install Alpine `build-base` in the test rootfs and run
`sh scripts/build-pthread-fixture.sh`.

Run direct signal-frame, mask, alternate-stack, synchronous-fault, real-time,
thread-directed, and interruption checks:

```sh
sh scripts/run-signal-smoke.sh
```

Run the Phase 3 eventfd, epoll, timerfd, signalfd and inotify guest fixtures:

```sh
sh scripts/run-event-smoke.sh
```

It ends with `linuxemu_event_smoke_failures=N` and runs after
`run-signal-smoke` in the full regression. Each fixture is a musl C program
in `guest-tests/NAME.c`, committed as `guest-tests/fixtures/NAME-armhf` and
run from inside the test rootfs (so a fixture that execs itself finds its
own path). It exits with the number of the first failing check and prints
the check and `errno` on stderr; a hang is ended by a watchdog with exit
code 100 + the check number. The header comment of each source lists its
checks.

- `eventfd-semantics`: counter, semaphore mode, nonblocking reads,
  overflow and the `EINVAL` cases, `poll`, `fcntl`, `dup`, the libcurl
  pattern, and `EMFILE` when a process runs out of eventfds.
- `eventfd-blocking`: blocking reads and writes across threads, signals
  with and without `SA_RESTART`, `POLLOUT` and `select` write readiness,
  and a child killed while blocked.
- `eventfd-share`: one eventfd across `fork`, `execve` and `SCM_RIGHTS`
  (including the Phase 1 gate: an eventfd and a pipe received by a child
  that closed its inherited copies).
- `epoll-basic`: create, the `epoll_ctl` errors, level-triggered waits,
  timeouts, `maxevents` and rotation, `epoll_pwait` masks, `epoll_pwait2`.
- `epoll-concurrent`: `ctl`, `close`, `dup2` and number reuse while another
  thread waits, including one socket replacing another on the same number.
- `epoll-modes`: `EPOLLET`, `EPOLLONESHOT`, `EPOLLRDHUP`, `EPOLLEXCLUSIVE`,
  `EPOLLWAKEUP`, and `EPOLLHUP` at pipe EOF.
- `epoll-nesting`: nested epoll, epoll in `poll`/`select`, epoll across
  `fork` and `execve`, and a spin detector for quiet waits
  (`EPOLL_NESTING_CHECK=N` runs check N alone).
- `looper-pattern`: Android's Looper loop (an eventfd wake, pipes and a
  socketpair, timeouts, fds added and removed while waiting).
- `timerfd-basic`: create and the `EINVAL` cases, one-shot, absolute and
  periodic timers, `timerfd_gettime`, re-arming, `TFD_IOC_SET_TICKS`,
  readiness in `poll`, `select` and epoll, a 1 us period without CPU
  burn, and the time64 calls.
- `timerfd-share`: blocking reads and signals, `fork` (every expiration
  counted once), `execve`, close while blocked, `SCM_RIGHTS`,
  `TFD_TIMER_CANCEL_ON_SET` (the `ECANCELED` half runs only where
  `clock_settime` is allowed), 50 timers at once, the `CLOCK_BOOTTIME`
  family, and re-arming against readers in other processes
  (`--only N`; `--only 13-spin` runs the double-count half of check 13).
- `signalfd-basic`: create, read, coalescing, real-time queueing,
  readiness, several signalfds, mask updates, `EINVAL` cases and a signal
  storm.
- `signalfd-semantics`: a collected signal is delivered exactly once with
  its handler, default or ignore action; masked waits (`ppoll`,
  `pselect6`, `epoll_pwait`, `sigsuspend`); thread-directed signals; close
  while blocked; a pending signal across `execve`.
- `signalfd-share`: a signalfd across `fork`, `execve` and `SCM_RIGHTS`,
  and a shared signalfd's per-process wake-up (`SIGNALFD_SHARE_ONLY=N`
  runs check N alone). Check 15 polls 601 fds 2000 times and adds about
  10 s to the event smoke.
- `inotify-basic`: `inotify_init1` flags, the event kinds (create,
  modify, close-write, attrib, delete, rename cookies, `DELETE_SELF` and
  `IGNORED`), the `EINVAL`/`ENOENT`/`ENOTDIR`/`EBADF` cases, a too-small
  read, `FIONREAD`, a relative watch after `chdir`, a watch through a
  guest symlink and with `IN_DONT_FOLLOW`, `EFAULT` for bad pointers, and
  inotify-tools' read buffer size.
- `inotify-modes`: `IN_ONESHOT`, `IN_MASK_ADD` and mask replacement, queue
  overflow, readiness in `poll`, `select`, `ppoll` and epoll (level- and
  edge-triggered), blocking reads and `EINTR`, a 100-file burst from four
  threads, and fd number reuse under epoll. Check 14 (overflow) takes
  about a minute.
- `inotify-share`: inotify across `dup`/`dup3`, `fork` and `execve` (with
  and without `IN_CLOEXEC`), and `sendmsg`/`sendmmsg` refusing an inotify
  fd in `SCM_RIGHTS` with `EOPNOTSUPP` (`INOTIFY_SHARE_ONLY=N` runs check N
  alone).
- `wake-eventfd-dup` (assembly, built by `build-native-probes.sh`): the
  libcurl wake eventfd through `dup`, `dup2` and closing the original
  number.

The QNX facts behind inotify come from two native probes that
`build-native-probes.sh` builds into `build/`. They are research tools,
not part of the regression, and their results are in `docs/FINDINGS.md`
(2026-11-20, "QNX native inotify"):

```sh
build/phase3c-probes [qnx6-dir] [shmem-dir]  # events per filesystem, errors, latency, overflow
build/phase3c-facts qnx6-dir                 # fd identity, exec survival, SCM_RIGHTS, overflow record
```

To rebuild a fixture, use a rootfs copy with Alpine `build-base` installed
and commit the new binary:

```sh
ALPINE_ROOT=build/fixture-rootfs sh scripts/build-guest-fixture.sh epoll-basic
```

Run libuv's own tests (libuv 1.52.1, the version Alpine 3.24 ships). The
device has no network, so fetch the pinned source on another machine and
copy it over, then build the test runner on the device with the guest gcc:

```sh
sh scripts/fetch-libuv-source.sh   # laptop: artifacts/libuv/ (git-ignored)
tar -cf - artifacts/libuv | ssh … 'cd DEV && tar -xf -'
sh scripts/build-libuv-tests.sh    # device: build/libuv/uv_run_tests
sh scripts/run-libuv-smoke.sh      # the event-loop subset
sh scripts/run-libuv-smoke.sh --all
```

The build installs the pinned gcc/make/musl-dev closure
(`docs/corpus/gcc-make-apks.sha256`) and the pinned `linux-headers` package
(fetched with the source) in a fresh copy of the test rootfs, which it
deletes afterwards. It takes about 22 minutes and is skipped while the
binary is newer than the source archive. The subset,
`scripts/libuv-subset.txt`, covers timers, idle, loop, ref, async, poll,
thread pool, signal, spawn, pipe, TCP on 127.0.0.1 and fs_event tests; each runs from `/tmp/linuxemu-libuv` in the
test rootfs with a 60 s limit (`LIBUV_TEST_TIMEOUT`; an ended test scores
exit 124). The subset prints `NAME exit=N expected=0` per test and ends
with `linuxemu_libuv_failures=N`; `--all` ends with
`libuv_all pass=P fail=F skip=S`. Per-test logs and diagnostics are in
`build/libuv-smoke/`. The subset runs after `run-event-smoke` in the full
regression. Before its last line the runner prints
`libuv_leftover_processes=N`: guests of the run still alive at the end (a
helper its test left behind; the timeout kills only the test process) are
killed, and each one counts as a failure.

`--all` runs every test in the suite, 38 of which failed in the last run
for gaps outside the event-loop work (results: [corpus-results.md](corpus-results.md)); only
the subset gates. A few libuv tests, run back to back, are a useful check for
races in the process and signal code: loop the 13 `spawn_*` tests with
`LIBUV_SUBSET=file sh scripts/run-libuv-smoke.sh`, where `file` lists their
names.

QNX's io-pkt can leak a `SIGIO` into unrelated processes for a while after a
process used async I/O on a TCP socket. Linuxemu refuses that (AF_UNIX only),
but the native probe `build/native-probes/phase3d-tcp-sigio-leak` can still
show whether the device is in that state. Run it only as `scan`, which
should print `sigio=0`; its `arm` modes recreate the leak and are for
research (`docs/FINDINGS.md`, "QNX io-pkt SIGIO leak after TCP async"). If a
TCP test dies with `SIGIO` (exit 150), run `scan` and wait for it to read 0.

Run a real JIT (LuaJIT, from its pinned closure in
`docs/corpus/luajit-apks.sha256`):

```sh
sh scripts/run-jit-smoke.sh
```

It scores LuaJIT like a corpus app, from `scripts/jit-apps/` so the corpus
itself keeps its pinned apps: the JIT must be on, compile traces, and print
the same results as the interpreter (`-joff`), alone and four at a time. It
ends with `linuxemu_jit_failures=N` and runs after `run-libuv-smoke` in the
full regression.

Run runtime executable-map, `dlopen`, and multithreaded `posix_spawn` stress:

```sh
sh scripts/run-loader-process-stress.sh
```

The Phase 9 fixture sources are under `guest-tests`. To rebuild their pinned ARM
binaries, temporarily install Alpine `build-base` in the test rootfs and run
`sh scripts/build-phase9-fixtures.sh`.

The Thumb `dlopen` fixtures (`thumb-module-armhf.so`, a Thumb-2 library, and
`thumb-dlopen-armhf`, which loads it) are rebuilt the same way with
`sh scripts/build-thumb-fixtures.sh`. They are left unstripped on purpose:
Linuxemu patches a runtime-mapped library by its mapping symbols.

The stripped-decoding fixtures (Phase 4 part 3) are rebuilt the same way
with `sh scripts/build-stripped-fixtures.sh`: a mixed ARM/Thumb library
built with `-funwind-tables`, kept unstripped (`stripped-mixed-armhf.so`,
the ground truth) and stripped (`stripped-mixed-armhf.stripped.so`); a
stripped Thumb library with a function of unknowable mode that holds an
`svc` (`stripped-unknown-armhf.so`, which Linuxemu must refuse); and
`stripped-compare-armhf`, which `dlopen`s a pair, compares their mapped
code byte for byte and calls the stripped copy. The libraries link libgcc
statically: the test rootfs has no `libgcc_s`. `run-loader-process-stress`
runs both cases.

The decoder (`src/code_map.c`) is pure and host-tested:

```sh
gcc -std=gnu99 -Isrc -Itests -o build/code-map-test tests/code-map-test.c \
    tests/code-map-compare.c src/code_map.c src/thumb_decode.c
build/code-map-test                        # unit cases and the fixtures
build/code-map-test UNSTRIPPED STRIPPED    # one pair against its symbols
```

The pair form decodes the stripped file and compares it with the
unstripped file's mapping symbols, byte by byte: data decoded as code and
code decoded in the wrong mode must both be 0 (code left undecoded is only
coverage). Any ARM library with a symbol table and its `strip`ped copy
works, for example one built on the laptop with `arm-linux-gnueabihf-gcc`.

Android's own libraries are the larger check (Phase 4 part 4). On the
laptop, `sh scripts/fetch-android-sysimg.sh` downloads Google's API 23
armeabi-v7a emulator image (Android 6.0; SHA-1 checked), extracts
`/system/bin`, `/system/lib` and `build.prop` to `build/android/system`
and deletes the image; `sh scripts/fetch-android-ndk.sh` unpacks NDK
r27c to `build/android/android-ndk-r27c`. Neither is ever committed. The
survey runs the decoder over a whole tree:

```sh
gcc -std=gnu99 -O2 -Isrc -Itests -o build/code-map-survey \
    tests/code-map-survey.c tests/code-map-compare.c src/code_map.c \
    src/thumb_decode.c
build/code-map-survey --pairs build/android/system
```

One `survey file=...` line per ARM ELF file: `refused`, `at` and
`unsettled` describe the file as if fully stripped (the decoder ignores
`.symtab`); `sites` is what Linuxemu patches (under the file's own mapping
symbols when it has them, `-1` when refused). `--pairs` also compares
every file that has mapping symbols (`libc.so`, `libart.so`) with its
decoded map, like `code-map-test UNSTRIPPED STRIPPED`. `--pairs-symtab`
compares them again with their mapping symbols hidden, so their `.symtab`
functions are the evidence (the linker's case).

The Android gate (Phase 4 part 4) runs Android's own linker and
libraries on the device. On the laptop, after both fetch scripts,
`sh scripts/build-android-gate.sh` builds two Thumb NDK test programs
(`guest-tests/android-gate.c`, dynamic, and `guest-tests/android-syscall.c`,
static with its own entry point), copies `/system/bin/linker` and the 10
libraries the dynamic one needs, writes the laptop's patch-site count per
file and packs `build/android/android-gate.tar`. Upload it to the device's
`build/` (without `ssh -tt`) and run:

```sh
sh scripts/run-android-gate.sh   # android_gate_failures=0 expected
```

It checks that nothing is refused, that the linker links, and that each
file's `LINUXEMU_VERBOSE` `patch-sites` count matches the laptop's. The
static program must print and exit 0. The dynamic one aims at `main()`
(`android_gate_dynamic=main`); today it reports
`android_gate_dynamic=fallback`: every library is loaded and patched,
then liblog waits forever on a mutex because 32-bit bionic keeps 16-bit
thread ids (roadmap Phase 6). Each run has its own time limit
(`ANDROID_GATE_TIME_LIMIT`, 60 s), because BerryCore's `timeout` never
fires. The gate is not in the full regression: the Android files aren't
in the repo.

SQLite is the real-world check. On the laptop,
`sh scripts/fetch-sqlite-amalgamation.sh` fetches the pinned 3.54.1
amalgamation into `artifacts/sqlite/` (checked against
`docs/corpus/sqlite-amalgamation.sha256`); copy it to the device and run
`sh scripts/build-sqlite-thumb-fixture.sh` there (Alpine `build-base`
installed). It builds `build/sqlite-thumb/libsqlite3.so` (Thumb,
`-funwind-tables`) and its stripped copy, which `run-loader-process-stress`
then compares and queries when they are present.

Run the pinned Python 3.14.7 suite from the clean 16-package rootfs:

```sh
sh scripts/run-python-smoke.sh
```

The ignored `artifacts/python-3.14.7-alpine-3.24-armhf` directory contains the
24-APK offline closure. Its tracked hashes are in
`docs/python-runtime-apks.sha256`. The runner verifies every archive, installs
them under one virtual package, runs the Python application suite, and restores
the resolver, package world, and 16-package baseline on exit. Override the
default resolver with `DNS_SERVER` when needed.

Run the pinned Git 2.54.0 suite from the clean 16-package rootfs:

```sh
sh scripts/run-git-smoke.sh
```

The ignored `artifacts/git-2.54.0-alpine-3.24-armhf` directory contains the
18-APK offline closure. Its tracked hashes are in
`docs/git-runtime-apks.sha256`. The runner installs the closure under one
virtual package, tests local object and multi-megabyte transfer workflows,
uses pinned commits for HTTPS clone/fetch, covers network failure paths, and
restores the resolver, package world, and 16-package baseline on exit.

Run the complete release regression from a pseudo-terminal:

```sh
ssh -tt bb10 'cd /accounts/1000/shared/misc/linuxemu-dev && sh scripts/run-full-regression.sh'
```

Per-suite logs and the final summary are written under
`build/full-regression`.

Detailed device evidence is recorded in `root-analysis/native-probe-results-20260922.md`.
Release inputs and excluded development material are described in
`docs/provenance.md`.

## Diagnostics

Set `LINUXEMU_DIAGNOSTICS=<file>` to record the unsupported Linux syscalls
and unsupported behaviour a guest hits. Each guest process appends its own
report when it exits, crashes, calls `execve`, or is ended by a signal, with
one line per distinct call. That includes signals it sends itself, such as
`abort()`, kernel signals such as SIGPIPE and SIGALRM, and signals from other
processes:

```text
linuxemu-unsupported exe=/bin/x pid=42 nr=999 name=unknown error=ENOSYS count=2 detail=- args=0x00000001,0x00000002,0x00000003,0x00000004,0x00000005,0x00000006
```

- `exe` is the guest path, percent-encoded so each field is one token.
- `args` are r0–r5 of the first occurrence, as raw register values. Memory
  isn't read.
- `detail` names the unsupported case when the syscall itself exists, for
  example `prctl-set-vma`.

After 64 distinct entries, further ones are counted in a
`linuxemu-unsupported-overflow ... dropped=<n>` line. With the variable
unset, nothing is written and behaviour is unchanged.

Only SIGKILL (`kill -9`) ends a process without a report, because it can't
be caught. A process can write more than one line for the same call: it
writes again each time it flushes (for example, every time it sends itself a
blocked signal), so add up lines with the same `pid`, `nr`, `error` and
`detail`.

## Application corpus

Score the pinned application corpus on the device:

```sh
sh scripts/run-corpus.sh            # all apps in scripts/corpus/apps
sh scripts/run-corpus.sh git nginx  # selected apps
```

- **What it scores:** each app is scored on install, startup, basic workload,
  concurrent workload and clean shutdown. It counts as compatible only when
  all five pass.
- **Isolation:** each app runs in a fresh copy of the test rootfs from a
  pinned package closure (`docs/corpus/<app>-apks.sha256`, fetched with
  `scripts/corpus/fetch-apks.sh`). The shared test rootfs is never changed.
- **Results:** they go to `build/corpus/results.tsv` and
  `build/corpus/summary.txt`, with per-app logs and `LINUXEMU_DIAGNOSTICS`
  reports in `build/corpus/<app>/`. The current baseline is in
  `docs/corpus-results.md`.
- **Not part of the release regression:** the corpus is a separate
  measurement, and a failing app is a result, not a broken test. The
  harness's own tests are in `sh tests/corpus-harness-test.sh`.

## Source layout

- `elf_loader.c`: ELF and interpreter validation, executable-section selection, and load orchestration.
- `guest_memory.c`: guest address ownership, collision-safe mappings, `brk`, final permissions, and cache synchronization.
- `guest_path.c`: rootfs path normalization, contained symlink resolution, and guest working-directory state.
- `linux_abi.c`: explicit Linux errno, open-flag, status-flag, and `stat64` conversion.
- `guest_process.c`: contained ELF/shebang exec trampoline and guest-to-host process environment boundary.
- `guest_thread.c`: per-QNX-thread guest state, Linux clone/TID behavior, queued signals, wait wakeups, native-stack retirement, and fork reset.
- `linux_futex.c`: locked futex waiter registry, wake/requeue operations, and timeout conversion.
- `guest_signal.c`: signal-number conversion, per-thread masks, Linux ARM signal frames, alternate stacks, delivery, and return.
- `linux_time.c`: Linux time32/time64, clock-ID, resolution, and sleep conversion.
- `guest_fd.c`: the virtual descriptor table, typed descriptor objects, hidden descriptors, per-number epochs, and fork/exec records.
- `linux_poll.c`: poll-event, descriptor-set, timeout, and temporary signal-mask conversion, plus eventfd and epoll readiness in `poll`/`select`.
- `linux_eventfd.c`: the eventfd object (shared-memory counter and readiness pipe).
- `linux_epoll.c`: epoll instances, interest lists, waits, nesting, and fork/exec carry.
- `linux_timerfd.c`: the timerfd object and the per-process timer manager.
- `linux_signalfd.c`: the signalfd object, the collector thread and the process-wide signal queue.
- `linux_inotify.c`: the inotify object over QNX's native inotify (guest paths, Linux errors, exec and receive hooks).
- `linux_socket.c`: socket addresses, flags, options, message headers, errors, and direct/legacy socket syscall dispatch.
- `linux_termios.c`: Linux terminal flags, baud rates, control characters, window sizes, and related ioctl conversion.
- `arm_patch.c`: decoded ARM syscall and TPIDRURO instruction records.
- `trap.c`: SIGILL/SIGSEGV dispatch and Linux ARM kuser helpers.
- `linux_syscall.c`: the currently supported Linux syscall translations.
- `runtime.c`: process entry, initial guest stack, and auxiliary vectors.
- `linuxemu.c`: initialization and handoff only.

## Verified behaviour

Each item below is covered by a device test suite.

- Native QNX signals and `ucontext_t` register edits in ARM and Thumb modes.
- Concurrent pthread TLS and directed signal delivery.
- Writable-to-executable memory transitions with QNX instruction-cache synchronization.
- Trap-emulated per-thread guest TLS reads in ARM and Thumb modes.
- Static ARM ELF validation, segment mapping, tracked ARM `svc #0` patching, and Linux process-entry stack construction.
- Linux ARM file descriptors and I/O: `open`, directory-relative `openat`, `close`, `read`, `write`, `writev`, `lseek`, `_llseek`, `dup`, `dup2`, and the required `fcntl64` subset.
- Linux ARM filesystem metadata and traversal: `stat64`, `lstat64`, `fstat64`, `fstatat64`, `readlink`, `readlinkat`, `getdents64`, and `getcwd`.
- Linux ARM memory calls: `brk`, `mmap2`, `mprotect`, and `munmap`, plus process/credential queries, guest TLS setup, exits, and `-ENOSYS` for unsupported calls.
- Rootfs path normalization and guest-aware symlink traversal. Absolute symlink targets remain inside the guest root, and `..` cannot escape above guest `/`.
- Linux ARM process calls for shell workloads: pipes, fork and fork-like `vfork`/`clone`, `execve`, `wait4`, process IDs/groups, working-directory changes, and exit-status propagation.
- Exec preserves guest argv, cwd, rootfs selection, ordinary environment variables, and descriptor inheritance. Host-only `LINUXEMU_ROOT` and `LD_LIBRARY_PATH` values are removed from the guest environment.
- The noninteractive SIGCHLD action/mask/suspend path needed by BusyBox background jobs. General guest signal delivery remains outside this phase.
- Linux ARM terminal calls with explicit termios, control-character, baud-rate, window-size, process-group, `FIONREAD`, and `FIONBIO` conversion. Linux `/dev/ptmx`, `/dev/pts/N`, controlling-terminal setup, and `forkpty` are backed by the finite QNX legacy PTY pool. BusyBox `stty` can read and update an SSH pseudo-terminal.
- Linux ARM readiness calls: `poll`, `ppoll`, legacy and new `select`, and `pselect6`, including time32/time64 timeout conversion and Linux/QNX poll-event mapping.
- Linux ARM wall and monotonic clocks, resolution queries, `time`, `gettimeofday`, `nanosleep`, and `clock_nanosleep`, with explicit time32/time64 layouts. BusyBox `date` and `sleep` work against the pinned rootfs.
- Linux ARM socket calls for UNIX, IPv4, and IPv6 endpoints, including contained pathname UNIX sockets, `SCM_RIGHTS`, `SO_PEERCRED`, explicit address, type/descriptor flag, message flag, socket option, and network errno conversion. Both direct ARM socket syscalls and legacy `socketcall` are accepted.
- Blocking and nonblocking TCP connections, UDP datagrams, socket pairs, DNS queries, and BusyBox HTTP downloads. Numeric IPv4 and `localhost` over IPv6 are covered on the device.
- HTTPS through Alpine's OpenSSL-backed `ssl_client`, including device entropy through Linux `getrandom` and certificate-chain rejection. The pinned Alpine package index downloads and validates as gzip data.
- Alpine `apk` repository refresh, package extraction, BusyBox trigger scripts, installed dynamic applications, and package removal. A clean nano transaction restores the original world file.
- Contained rootfs mutation through legacy and directory-relative mkdir, unlink/rmdir, rename, link, symlink, chmod, access, and timestamp calls. Linux shebang execution restarts Linuxemu with the guest interpreter and argv layout.
- Thread-style `clone` backed by detached QNX pthreads, with separate host lifecycle state, synthetic Linux TIDs, per-thread guest TLS, parent/child TID stores, safe musl-style self-stack unmapping after returning to the native QNX stack, and correctly ordered `clear_child_tid` wakeup.
- Futex wait, wake, requeue, compare-and-requeue, bitset selection, and relative/absolute timeout paths. Alpine musl pthread creation, joins, mutex contention, condition broadcast, and timed condition waits pass on the device.
- Linux ARM classic and real-time signal frames, handler return, per-thread masks, alternate signal stacks, synchronous guest `SIGILL`, `sigsuspend` interruption, thread-directed delivery, and musl pthread cancellation.
- The process-group query and signal subset needed for BusyBox interactive-shell startup on QNX, including a `getpgid(0)` fallback for QNX's nonfunctional libc stub.
- PIE and musl interpreter loading at separate biases, Linux kuser helper emulation, guest TLS setup, and explicit Linux-to-QNX memory-protection conversion.
- PIE startup falls back across four non-overlapping guest biases. Fixed-address Linux executables transparently restart Linuxemu when QNX address randomization occupies their required range.
- Private executable mappings created after startup are copied into tracked anonymous guest memory, patched for Linux ARM traps, synchronized with the QNX instruction cache, and covered across `mprotect`, `munmap`, and `dlopen` lifecycles.
- Multithreaded musl `posix_spawn` is covered by 100 repeated child exec/wait cycles while four guest pthreads remain active.
- Linux positional file I/O, file sync/truncate, `fcntl64` record locks, and
  self-process `prlimit64` support the SQLite and subprocess paths used by
  Alpine Python.
- Alpine Python 3.14.7 imports and runs files, SQLite, clocks, verified HTTPS,
  loopback TCP/UDP, subprocesses, signals, four-thread synchronization, and a
  `ThreadingHTTPServer` across 100 sequential connections.
- Alpine Git 2.54.0 creates, commits, verifies, packs, clones, pushes, and
  incrementally fetches repositories. Verified HTTPS clone/fetch and invalid
  certificate, unavailable authentication, and unreachable-server failures
  are covered against pinned public refs.
- Phase 2 calls, each with a direct ARM guest test: `rt_sigaction` for every
  signal 1 to 64, `cacheflush`, `preadv`/`pwritev`/`preadv2`/`pwritev2`,
  `sendfile64`, `fallocate`, `fcntl64` pipe-size and OFD-lock commands
  (owner and seal commands answered with `EINVAL`), `statx`,
  `statfs64`/`fstatfs64`, `fchmod`, `faccessat2`, the `chown` family,
  `mknod`/`mknodat`, `sendmmsg`/`recvmmsg`, `ugetrlimit`/`prlimit64`/
  `setrlimit`, `getrusage`, `sysinfo`, `setitimer`/`getitimer`,
  `setpriority`/`getpriority`, `sched_*affinity`, `sched_setscheduler`,
  `capget`/`capset`, `prctl` dumpable/no-new-privs/pdeathsig, `membarrier`
  and `mremap`. File offsets above 4 GiB reach QNX intact on the 32-bit
  `off_t` core: guest files are opened with QNX `O_LARGEFILE`, and record
  locks and resource limits use the 64-bit QNX interfaces.
- `pipe2`, `dup3` and `accept4` flag handling, replaced typed descriptors and
  hidden-range destinations, including concurrent `dup3` and `close`.

TPIDRURW must not hold persistent guest TLS. This QNX build does not context-switch it per pthread; values bleed between threads and CPUs. Guest TLS reads must be trapped and emulated.

## Detailed limits

- Dynamic support is currently limited to the pinned Alpine 3.24 musl package
  fixtures exercised by BusyBox, apk, nano, OpenSSL, Python, and Git.
- `SA_RESTART` is implemented for the translated blocking read/write, wait, futex, ioctl, and socket calls. Linux real-time signals are mapped only while QNX real-time numbers are available. Each mapped real-time number has a bounded 64-entry per-thread queue; `rt_sigqueueinfo` payload submission is not implemented.
- `svc #0` patching covers ARM code, plus Thumb-2 code in statically loaded binaries that carry a symbol table. Thumb code in libraries mapped at run time is not patched.
- `vfork` and the `CLONE_VM | CLONE_VFORK | SIGCHLD` form used by musl `posix_spawn` use host `fork`, and the parent waits until the child execs or exits (Phase 6 part 2); the child is a copy, without shared-address-space semantics. The other process-style `clone` forms accepted are flags with only the low (exit signal) byte set, 0 or `SIGCHLD` (a plain host `fork`), and `CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID | SIGCHLD` (bionic's and glibc's `fork`); any other flag set without `CLONE_VM` gives `EINVAL`.
- Futex priority-inheritance operations and `FUTEX_WAKE_OP` are unsupported. Non-private futex calls on `MAP_SHARED` memory synchronize separate Linuxemu processes through the device-wide waiter table, and robust lists are walked when the core sees a thread die (Phase 6 part 2; limits in `docs/compatibility.md`).
- `ppoll`, `pselect6`, `epoll_pwait` and blocking eventfd reads use a per-thread nonblocking signal-wait pipe to bridge QNX's separate mask and wait operations. The pipe lives in the hidden descriptor range; `select` and `pselect6` accept descriptors up to 4096.
- Clock IDs beyond realtime, monotonic, process CPU time, and thread CPU time are rejected.
- Socket ancillary/control messages other than `SCM_RIGHTS` and unlisted socket options are rejected. The DNS smoke test requires a reachable resolver and is bounded by an external timeout.
- Package tests run apk as the guest's root, without `--no-chown`; file owners are kept in the per-rootfs owner store. Nanosecond timestamps are reduced to the seconds available through QNX `utime`, and Linux `flock` is approximated with QNX `fcntl` record locks.
- Linux `fdatasync` uses QNX `fsync`, which provides the required durability
  with stronger flushing semantics. `prlimit64` currently accepts the current
  process only.
- Socket async I/O (`FIOASYNC`, `O_ASYNC`, `F_SETOWN`) works on AF_UNIX
  sockets only, and the libuv fixes (`/proc/self/exe`, `fchmod` of a socket,
  AF_UNIX bound names, the `wait4` delay) have limits; both are listed in
  [compatibility.md](compatibility.md) ("Limits of the Phase 3 part 4 calls
  (socket async I/O) and the libuv fixes").
- inotify limits are listed in [compatibility.md](compatibility.md)
  ("Limits of the Phase 3 part 3 calls").
- timerfd and signalfd limits are listed in
  [compatibility.md](compatibility.md) ("Limits of the Phase 3 part 2
  calls").
- eventfd and epoll limits (fork-copied epoll, registrations keyed by fd
  number, the `EPOLLET` approximation, `EPOLLEXCLUSIVE`, `EPOLLRDHUP`, pipe
  hangups, `SCM_RIGHTS`, capacities) are listed in
  [compatibility.md](compatibility.md).
- Patching is limited to validated `SHF_EXECINSTR` sections. Thumb instructions are decoded only in statically loaded binaries that carry a symbol table.
- Section headers are currently required so the loader can avoid patching embedded data in executable segments.
- Executable shared file mappings are rejected. Executable private file mappings use an anonymous copy because QNX 10.3 rejects instruction-cache invalidation on the file-backed form used by musl's loader.
- Phase 2 limits:
  - Vector I/O and `sendfile64` are not atomic across iovecs. A transfer
    larger than `INT32_MAX` bytes returns `EINVAL` where Linux clamps it.
  - OFD locks are per-process: threads of one process don't exclude each
    other, and closing any descriptor of the file drops the locks.
  - `pwritev2` accepts `RWF_NOAPPEND` except at the current position of an
    `O_APPEND` descriptor (`rwf-noappend-position`).
  - Unmapped signals (16, 48 to 64) can be stored and queried, but not sent.
  - `membarrier` supports no commands.
  - `mremap` works only on plain anonymous memory that was never executable
    and never patched.
  - Anonymous memory made executable is not patched (Phase 4 part 1), so a
    JIT's data words are never rewritten: `jit-patch-hazard` gates it in
    `run-linuxemu-smoke`. `LINUXEMU_PATCH_ANONYMOUS=1` restores the
    patching for generated code that makes system calls
    (`runtime-exec-syscalls` runs with it). Repeated flips don't fill the
    patch table: a site seen again is updated in place.
  - `cacheflush` returns `EINVAL` for start equal to end and for a range
    across two adjacent mappings.
  - `statx` timestamps are whole seconds, `stx_btime` is not filled, and
    device numbers are synthetic.
  - `ITIMER_VIRTUAL` and `ITIMER_PROF` are unsupported. `ITIMER_REAL` is
    lost across `execve` and reported as `itimer-exec`.
  - Priority is emulated and has no effect (`priority-no-effect`).
    `PR_SET_PDEATHSIG` is stored but not delivered, and is lost across
    `execve`. Affinity uses the QNX run mask of the calling thread only.
  - `sysinfo` reports a process count of 1 and no load average.
  - Access checks (`faccessat2`) ignore supplementary groups.
  - QNX refuses every finite `RLIMIT_FSIZE` (`rlimit-host-refused`).
  - Files past 4 GiB work (QNX `O_LARGEFILE`), but qnx6 is not sparse: a
    write far past the end zero-fills the gap, so `large-offset-syscalls`
    checks offsets with reads and seeks, not writes.
