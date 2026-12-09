# Linuxemu v0.2.1 compatibility

Linuxemu runs 32-bit ARM Linux applications directly on the ARM CPU of a
BlackBerry 10 phone and translates their Linux system calls to QNX.

## Supported host

- BlackBerry 10 device with an ARMv7 CPU.
- The tested host reports QNX 8.0.0 and the BB10 10.3.1 target runtime.
- Ordinary Term49/SSH user execution; root is not required to run Linuxemu.
- BerryCore by sw7ft is required for the device installer, including its GNU
  Wget with HTTPS support and SHA-256 utilities.

## Supported guest

- Alpine Linux 3.24.2 armhf minirootfs, SHA-256
  `d86af88b58954d8a90c211004f1e61f208a62d1bb5a2f525f0c1cc26408ab92b`.
- Alpine musl 1.2.6 and BusyBox 1.37 from the pinned v3.24 repositories.
- Tested application packages include nano, OpenSSL-backed HTTPS tools,
  Python 3.14.7, SQLite, and Git 2.54.0.

## Verified behavior

The acceptance suite covers static and dynamic ELF loading, files and
directories, contained guest paths, memory mappings, terminals, clocks,
poll/select, IPv4/IPv6/UNIX sockets, DNS, verified HTTPS, apk transactions,
fork/exec/wait and `posix_spawn`, pthreads and the required futex operations,
Linux ARM signal frames and cancellation, detached-thread self-stack cleanup,
runtime executable mappings, Python application workflows including a
100-connection threaded HTTP server, local plus HTTPS Git workflows, pathname
UNIX sockets, `SCM_RIGHTS` descriptor passing (including large nonblocking
frames), peer credentials, and Linux PTY/forkpty workflows backed by QNX
pseudoterminals. An attached tmux 3.7c client with `TERM=xterm-256color`
attaches and exits cleanly, in an SSH pseudo-terminal and in Term49.
Since 0.1.7 it also covers eventfd, epoll, timerfd, signalfd, inotify, socket
async I/O on AF_UNIX sockets and a 158-test subset of libuv 1.52.1's
event-loop tests, and the application corpus adds nginx, Redis and
inotify-tools to the compatible apps.
Since 0.1.8 it also covers JIT-safe anonymous executable memory (a LuaJIT
smoke), Thumb programs and libraries including stripped ones, a synthetic
`/proc` and `/sys` (htop, procps and fastfetch run), and the network
interfaces through `getifaddrs`, `SIOCGIF*` ioctls, `/proc/net` and a
read-only `NETLINK_ROUTE` socket.
Since 0.1.9 it also covers device-wide Linux-sized pids and tids, futexes
shared between processes, robust mutexes and a pausing `vfork`, guest user
and group ids (the guest starts as root) with capabilities, and reported
file owners kept in a per-rootfs store.
Since 0.2.0 it also handles conditional ARM thread-pointer reads (V8's
`mrcne`), `madvise` (`MADV_DONTNEED` zeroes private anonymous memory) and
the TCP keepalive interval and count, which together let Node.js 24 run.
Since 0.2.1 X11 clients (libX11/libxcb: `xdpyinfo`, `xeyes`, `xterm`) run
against an X server reached over TCP, such as XSDL on the phone with
`DISPLAY=127.0.0.1:0`: `poll` reports only the requested events, as Linux
does, and `/dev/tty` is the host's controlling terminal.

The 0.1.6 core adds a Linux-style descriptor table: `RLIMIT_NOFILE` is
virtual (744 on the Passport since Phase 3 part 1, which reserves 256
host descriptors for the emulator; 936 in the 0.1.6 release), descriptor
exhaustion returns `EMFILE`,
descriptor records survive `fork` and `execve`, and directory listings stay
complete when entries are deleted mid-walk (`rm -r`, `find -delete`). Set
`LINUXEMU_DIAGNOSTICS=<file>` to log the unsupported calls a guest makes.

Phase 2 adds these Linux calls, each with a direct ARM guest test:

- `rt_sigaction` queries and stores for every signal 1 to 64, and ARM
  `cacheflush`.
- `preadv`, `pwritev`, `preadv2`, `pwritev2`, `sendfile64`, `fallocate`,
  and the `fcntl64` pipe-size and open-file-description lock commands. The
  `fcntl64` owner and seal commands are answered with `EINVAL`. Positional
  and vector I/O, and record locks, keep 64-bit offsets, and guest files
  are opened as large files.
- `statx`, `statfs64`, `fchmod`, `faccessat2`, `chown32` and its relatives,
  `mknod` and `mknodat`.
- `sendmmsg` and `recvmmsg`, direct and through `socketcall`.
- `ugetrlimit`, `prlimit64`, `setrlimit`, `getrusage`, `sysinfo`,
  `setitimer`, `getitimer`, `setpriority`, `getpriority`,
  `sched_getaffinity`, `sched_setaffinity`, `sched_setscheduler`, `capget`,
  `capset`, the `prctl` dumpable, no-new-privs and parent-death-signal
  options, `membarrier`, and `mremap`.
- `pipe2`, `dup3` and `accept4` now have direct tests for flags and
  replaced descriptors. `dup2` and `dup3` are serialized against `close`
  inside one process.

Phase 3 part 1 adds the full Linux eventfd and epoll, each covered by the
`run-event-smoke` guest fixtures:

- `eventfd` and `eventfd2` with Linux semantics: a 64-bit counter shared
  through memory, `EFD_SEMAPHORE`, `EFD_NONBLOCK` and `EFD_CLOEXEC`,
  blocking reads and writes (interrupted by signals, restarted with
  `SA_RESTART`), overflow (`EAGAIN`, or a blocking write released by a
  read), the Linux `EINVAL` cases, and `POLLIN`/`POLLOUT` readiness in
  `poll`, `select` and epoll. One eventfd is the same object across `dup`,
  `fork`, `execve` and `SCM_RIGHTS` (to a Linuxemu receiver), and its
  `O_NONBLOCK` flag is shared as on Linux. libcurl's wake descriptor is
  now this eventfd.
- `epoll_create`, `epoll_create1`, `epoll_ctl` (`ADD`, `MOD`, `DEL` with
  Linux's errors, including `EPERM` for regular files and directories and
  `ELOOP` for cycles), `epoll_wait`, `epoll_pwait` with a signal mask, and
  `epoll_pwait2` with a `timespec` timeout. Level-triggered readiness,
  `EPOLLET`, `EPOLLONESHOT`, `EPOLLRDHUP`, `EPOLLEXCLUSIVE` (Linux's
  validation rules) and `EPOLLWAKEUP` (accepted, never reported); user data
  is returned unchanged, and a small `maxevents` rotates fairly between
  ready items. A watched fd that is closed, replaced by `dup2`/`dup3` or
  whose number is reused is dropped, also while another thread waits, and
  `ctl` from another thread wakes a waiter. Nested epoll (depth 5, as on
  Linux), epoll fds in `poll` and `select`, and epoll across `fork` and
  `execve` work. A Looper-style loop (eventfd wake, pipes and sockets,
  timeouts, fds added and removed while waiting) is covered.
- A pipe read end at EOF now reports `POLLHUP` (and `EPOLLHUP`) as on Linux;
  QNX reports only readable.
- `select` and `pselect6` accept descriptors up to 4096 (QNX's own
  `FD_SETSIZE` is 256).

The pinned application corpus scores 7 of 11 apps compatible after Phase 3
part 1: apk, Python, Git, SQLite, Vim, GCC with make, and now Redis.
BusyBox failed its shutdown stage once in that run and passed it in three
reruns (an intermittent watch item). nginx serves nothing because
`ioctl(FIOASYNC)` on its worker channel returns `ENOTTY`, inotify-tools
needs `inotify`, and Node.js gets past `epoll_create1` and then crashes at
start-up (SIGSEGV, address 0). No corpus app hits an unsupported eventfd
or epoll call.

Phase 3 part 2 adds `timerfd` and `signalfd`, each covered by the
`run-event-smoke` guest fixtures (the application corpus was not re-run):

- `timerfd_create`, `timerfd_settime` and `timerfd_gettime` (and the time64
  forms) with Linux semantics: one-shot, periodic and absolute deadlines on
  `CLOCK_REALTIME`, `CLOCK_MONOTONIC`, `CLOCK_BOOTTIME` and the `*_ALARM`
  clocks, an expiration count read as 8 bytes, `TFD_NONBLOCK`,
  `TFD_CLOEXEC`, `TFD_TIMER_ABSTIME`, `TFD_TIMER_CANCEL_ON_SET`,
  `TFD_IOC_SET_TICKS`, blocking reads (interrupted by signals, restarted
  with `SA_RESTART`, ended by a close from another thread), readiness in
  `poll`, `select` and epoll, and the same timer across `dup`, `fork`,
  `execve` and `SCM_RIGHTS`. `clock_gettime` accepts the `CLOCK_BOOTTIME`
  family, and the guest `clock_settime` calls exist (they fail `EPERM` for
  an ordinary user).
- `signalfd` and `signalfd4`: 128-byte `signalfd_siginfo` records, standard
  signals coalescing and real-time signals queueing in order, nonblocking
  and blocking reads, several signalfds, mask changes, readiness in `poll`
  and epoll, and a signalfd across `fork`, `execve` and `SCM_RIGHTS`. A
  signal read through a signalfd is not also delivered. A guest
  `sigprocmask` now reaches the host thread's mask, so a blocked signal no
  longer kills the process with its default action. `rt_sigsuspend`,
  `ppoll`, `pselect6` and `epoll_pwait` see signals a signalfd's collector
  took.

Phase 3 part 3 adds `inotify` on QNX's native inotify, covered by the
`run-event-smoke` fixtures `inotify-basic`, `inotify-modes` and
`inotify-share`:

- `inotify_init`, `inotify_init1` (`IN_NONBLOCK`, `IN_CLOEXEC`),
  `inotify_add_watch` and `inotify_rm_watch`, with Linux's
  `struct inotify_event` records. Create, modify, attrib, close-write,
  delete, rename (`MOVED_FROM`/`MOVED_TO` with a shared cookie),
  `DELETE_SELF` and `IGNORED`, `IN_ONESHOT`, `IN_MASK_ADD`, `IN_ONLYDIR`,
  `IN_DONT_FOLLOW`, queue overflow, `FIONREAD`, and Linux's errors where
  QNX differs (a nonblocking read of an empty queue fails `EAGAIN`, a mask
  with no event bits fails `EINVAL`).
- Guest paths: relative watches follow the guest's working directory, and
  guest symlinks resolve inside the rootfs. Bad path or buffer pointers
  fail `EFAULT`.
- Readiness in `poll`, `select`, `ppoll` and epoll (level- and
  edge-triggered), blocking reads interrupted by signals, a burst of 100
  creates from four threads with every event delivered once, and the same
  queue across `dup`, `fork` and `execve`.

The pinned application corpus now scores 9 of 11 apps compatible:
inotify-tools joins apk, BusyBox, GCC with make, Git, Python, Redis,
SQLite and Vim (`docs/corpus-results.md`, 2026-11-20). nginx and Node.js
fail as after part 1.

## Synthetic /proc and /sys

Phase 5 part 1 serves `/proc` and `/sys` from inside Linuxemu. Nothing is
read from the rootfs's empty `/proc` and `/sys` directories or from QNX's
own `/proc`. Every value comes at run time from the syspage, PPS,
`statvfs` or CPU clocks. A value with no QNX source is left out, or shown
as 0 where the file format needs a field; each case is listed below.

Files served:

- `/proc`: `cpuinfo`, `loadavg`, `meminfo`, `mounts`, `stat`, `uptime`,
  `version`, `sys/kernel/pid_max`, `sys/kernel/random/uuid` and
  `sys/vm/overcommit_memory`. `/etc/mtab`, a link to `../proc/mounts`,
  reads `/proc/mounts`.
- `/sys/devices/system/cpu`: `possible`, `present`, `online`,
  `cpuN/cpufreq/cpuinfo_max_freq` and
  `cpufreq/policyN/cpuinfo_max_freq`, one policy per CPU.
- `/sys/class/power_supply/battery` and `usb`, from
  `/pps/system/BattMgr/status`.
- `/sys/firmware/devicetree/base/model`, from `/pps/services/deviceproperties`.

fastfetch's Host, CPU (with its maximum frequency), Memory, Swap,
Disk (/) and Battery lines are real (`docs/FINDINGS.md`, 2026-11-24).

Fields shown as 0:

- `meminfo`: `Buffers`, `Cached`, `SwapCached`, `SwapTotal`, `SwapFree`,
  `Shmem` and `SReclaimable`. QNX has no page-cache figure and no swap.
  `MemAvailable` is the same number as `MemFree`.
- `stat`: the `nice`, `system`, `iowait`, `irq`, `softirq`, `steal`,
  `guest` and `guest_nice` columns, `intr`, `ctxt`, `processes`,
  `procs_blocked` and the `softirq` line. `procs_running` counts the
  running visible threads (part 3).
- `loadavg`: all three loads are 0.00, because QNX keeps no load average.
  Since part 3 the counts are the running and all visible threads, and
  the last field is the visible pid started last (see "Other processes").

Other fields:

- **CPU time is all `user`.** QNX gives each CPU's idle time (its idle
  thread's clock) but no user/system split. So busy time is uptime minus
  idle, and it is all reported as `user`.
- **`cpuinfo`** has no `BogoMIPS`, `Revision` or `Serial` lines, because
  there is no source for them. `Features` is the ARMv7-A baseline
  (`half thumb fastmult edsp tls`) plus `neon` and `vfpd32` from the
  syspage flags. `vfp`, `vfpv3`, `idiva` and `idivt` are left out, even
  though the Krait has them: `<arm/syspage.h>` has no plain-VFP bit, and
  its divide bit doesn't say whether ARM or Thumb has the instruction.
  Linuxemu passes no `AT_HWCAP` either.
- **`pid_max`** is `32768`, Linux's default: guest ids are 2 to 32767
  (Phase 6 part 1; it was QNX's `2147483647` before, see "Process ids").
- **`overcommit_memory`** is `2` (never overcommit), because QNX commits
  anonymous memory when it is mapped.
- **Battery:** a field is left out when the PPS object lacks it, or holds
  QNX's "not available" value (80000000 or more). `technology` is always
  `Unknown`, because QNX doesn't report the cell chemistry. `health` is
  `Good` when QNX reports `OK`, else `Unknown`. `status` is `Charging`
  when QNX reports `CHARGING`. On external power it is `Full` at 100% and
  `Not charging` otherwise; without external power it is `Discharging`.
  There is no `charge_now`, `charge_full`, `energy_*`, `capacity_level`,
  `time_to_empty_now`, `manufacturer`, `model_name` or `serial_number`.
  The Discharging and Charging paths have both been seen on the device
  (fastfetch `Battery: 58% [Charging]`, 2026-11-26).
- **USB charger:** `usb/type` is `USB_DCP` when QNX names the charger
  `USB DCP` (a dedicated wall charger), else `USB`. These are the Linux
  type values for a USB port: Linux uses `Mains` only for a separate AC or
  DC input. `usb/online` is 1 when QNX reports a power source present.
  There is no `input_power_limit`, because QNX gives input currents
  only. fastfetch's Power Adapter line counts only an online `Mains`
  supply with an `input_power_limit`, so it shows "No power adapters
  found" on the Passport, plugged in or not.
- **The device model** is the PPS `modelfullname`, ending in one NUL byte as
  in a device tree. A device without that key has no model file.

### The process's own /proc (part 2)

Phase 5 part 2 serves the calling process's own directory. Other
processes' directories came in part 3 (next section); this section is the
caller's own view.

- `/proc/self` links to `<pid>`, and `/proc/thread-self` to
  `<pid>/task/<tid>`. The `/proc` listing adds `self`, `thread-self` and
  the caller's pid (since part 3, every visible pid).
- `/proc/<pid>/` and each `task/<tid>/` hold `cmdline`, `comm`, `cwd`,
  `environ`, `exe`, `fd/`, `maps`, `oom_score_adj`, `stat`, `statm` and
  `status`. `/proc/<own tid>` resolves but isn't listed.
- Modes: files 0444, `environ` 0400, `comm` and `oom_score_adj` 0644,
  directories 0555, `fd/` 0500, links 0777, owned by the caller.
- `execve("/proc/self/exe")` runs the guest image. From a script, the
  link names the interpreter, not the script. A binary started on a
  host path outside the guest root (the `run_guest` mode) has no guest
  path, so its `exe` is `ENOENT`.
- Python's self-inspection works: pid, `exe`, `cmdline`, `environ`,
  `status`, `stat`, `statm`, `task/`, `comm`, `maps` and `fd/` agree with
  `os` and `sys` (`guest-tests/procfs-python.py`). Python 3.14's thread
  names, written through `/proc/self/task/<tid>/comm`, now take effect.
- Verified on the Passport only. The QNX sources are standard and expected
  to work on the Q20 Classic and Q5, but no run there has been made.

**Thread ids.** `task/` lists the guest's thread ids, the same ids
`gettid` returns: the main thread's tid is the pid, and every other
thread has its own device-wide id (since Phase 6 part 1; see "Process
ids"). Linuxemu's own helper threads are not listed and not counted in
`Threads` or `num_threads`.

**Memory figures.** `status`, `stat` and `statm` measure the whole host
process, so they include Linuxemu's own core, libraries and helper
threads:

- `VmSize` (`stat` vsize, `statm` size) is the sum of QNX's mapping sizes
  for the process, Linuxemu included. `maps`, by contrast, lists only the
  guest's mappings.
- `VmRSS` (`stat` rss, `statm` resident) is QNX's count of resident
  pages. QNX makes anonymous memory resident when it is mapped, so an
  untouched page already counts.
- `RssAnon` is QNX's private memory figure.
- `RssFile` is derived: `VmRSS` minus `RssAnon`, never below 0 (resident
  and not private). `statm` shared is the same figure in pages.
- `RssShmem` is 0. QNX gives no shared-memory figure.
- `VmExe` and `statm` text come from the main program's executable
  segments.

**Fields shown as 0** (no QNX source, or never set by Linuxemu):

- `status`: `Ngid`, `TracerPid`, `FDSize`, `VmPeak`, `VmLck`, `VmPin`,
  `VmHWM`, `RssShmem`, `VmData`, `VmStk`, `VmLib`, `VmPTE`, `VmSwap`,
  `CapInh`, `CapPrm`, `CapEff`, `CapBnd` (all-ones on real Linux),
  `CapAmb`, `Seccomp`, `voluntary_ctxt_switches` and
  `nonvoluntary_ctxt_switches`. `SigQ` is `N/0`: the count of pending
  signals over a limit of 0, since QNX has no `RLIMIT_SIGPENDING`.
- `stat`: `tty_nr`, `tpgid` (Linux shows -1 without a terminal), `flags`,
  `minflt`, `cminflt`, `majflt`, `cmajflt`, `cutime`, `cstime`,
  `itrealvalue`, `rsslim`, `kstkesp`, `kstkeip`, `signal`, `blocked`,
  `sigignore`, `sigcatch`, `wchan`, `nswap`, `cnswap`, `exit_signal`,
  `processor`, `rt_priority`, `policy`, `delayacct_blkio_ticks`,
  `guest_time`, `cguest_time`, `start_data`, `end_data`, `start_brk` and
  `exit_code`. The signal masks are real in `status`.
- `statm`: `data`. `lib` and `dt` are 0 on Linux too.

**Other per-process values:**

- **State:** the calling thread is `R`. Other threads come from QNX:
  running or ready is `R`, stopped `T`, dead `Z`, any blocked state `S`.
  `D` never appears.
- **CPU time:** `stat` utime is all of the process's CPU time (Linuxemu's
  included), and stime is QNX's system time. For `task/<tid>/stat`, QNX
  gives one figure per thread, reported as utime.
- **Session:** `stat`'s session and `pgrp` fields come from QNX's
  `getsid` and `getpgid` for the host process, as guest ids (guest
  `getsid` works since Phase 6 part 1).
- **`Cpus_allowed`** is the calling thread's affinity, even in another
  thread's `status`.
- **`status` `Name`** escapes `\n` and `\\` only. Linux 5.15 also
  escapes `\t`, `\v`, `\f` and `\r`.
- **`cmdline` and `environ`** are read from the guest's stack, so a
  program that rewrites its `argv` (setproctitle) shows the new text, as
  on Linux. The copy stops at the first unreadable page instead of
  faulting. QNX may let it read a `PROT_NONE` page that Linux would stop
  at. Linuxemu's own `LINUXEMU_*` variables never appear.
- **`comm`** is the thread's name plus `\n`. A write stores the first 15
  bytes exactly as written, so `echo x > comm` gives the name `x\n`, as on
  Linux. `/proc/<pid>/comm` is the main thread's name.
- **`oom_score_adj`** takes -1000..1000 (else `EINVAL`), is kept across
  `fork` and `exec`, and has no effect on QNX. A negative value written by
  a non-root process is `EACCES`, as on Linux without
  `CAP_SYS_RESOURCE`.
- **Inherited `/proc/<pid>` descriptors.** A descriptor opened on a
  per-process file and then inherited by a `fork` child, or kept across
  `exec`, shows a snapshot of the process that opened it. The snapshot is
  taken when that process last generated the text. Linux shows live
  data. Writes through such a descriptor fail with `ESRCH`. A directory
  descriptor carried across `exec` lists only `.` and `..`. Since part 3
  a binding to another live pid reads that process live; the snapshot
  is used only when the process or thread has gone.
- **Other limits:**
  - `d_type` is `DT_DIR`, `DT_LNK` or `DT_REG` in `/proc` and `/sys`
    since part 3; directories elsewhere still give `DT_UNKNOWN` (QNX
    `readdir` has no type).
  - `..` after a procfs link is resolved by name, not through the link.
  - A rename with both names in `/proc` is `EXDEV`; Linux gives `EACCES`
    or `EPERM`.

**`maps`** lists the guest's own mappings in Linux's `show_map_vma`
format. The core, its libraries and its shared memory never appear.

- The name column is padded as a 32-bit kernel pads it, so names start in
  column 50. Linuxemu reports `armv7l`, and a 64-bit kernel would put them
  in column 74. Parsers that split on whitespace see no difference.
- There are no `[vectors]`, `[sigpage]`, `[vdso]` or `[vvar]` lines,
  because Linuxemu maps none of them into the guest. Unwinders that look
  for `[vectors]` won't find it.
- A shared anonymous mapping is named `/dev/zero (deleted)`, as on Linux,
  but its device and inode are `00:00 0`. Linux shows its shmem device
  and inode.
- A file mapping is named by the guest path it was opened with.
  `(deleted)` is added when that path no longer names the same file. So
  a mapped file that was renamed shows its old path plus `(deleted)`,
  where Linux shows the new path. This differs from `fd/`, which shows a
  renamed file that is still linked by its old path with no suffix. A
  mapping has no descriptor to `fstat` for the link count, so `maps` can't
  tell a renamed file from a deleted one.
- A file mapping with no recorded path (shared memory, memfd, a received
  descriptor) has no name, but its device and inode are real.
- `[heap]` follows Linux's rule on a non-randomised brk. musl's guard
  page at the start of the heap is a second `---p` line labelled `[heap]`,
  and the main program's bss can merge into the `[heap]` line.
- Adjacent anonymous mappings with the same permissions always merge.
  Linux keeps apart two that came from different `mmap` calls and were
  both touched.
- Stack pieces split by `mprotect` never merge again.
- Many mappings make `maps` slower, never shorter: 1500 separate mappings
  are listed in full. Each file in it costs one `stat` while the mapping
  lock is held, so a slow file system stalls other threads' `mmap` for
  that long.

**`fd/`** lists the guest's open descriptors. Linuxemu's hidden
descriptors never appear.

- Targets follow Linux: a file's guest path, `/dev/pts/N` for a terminal,
  `pipe:[inode]`, `socket:[inode]`, `anon_inode:[eventfd]`,
  `[eventpoll]`, `[timerfd]`, `[signalfd]` and `anon_inode:inotify`.
- `(deleted)` appears only when the file's link count is 0 (measured on
  the qnx6 file system). A renamed file or directory shows the path it was
  opened with, and opening its link follows that old path. That is
  `ENOENT` if the old path is gone, or another file if one was created
  there since. `maps` names the same file differently (see above).
- `fd/N` of `/dev/null`, `/dev/tty` or of a pty slave (`/dev/pts/N`) leads to the
  device: open, write, `stat` and `access` through it reach the device,
  and `O_CREAT` creates nothing. `fd/N` of a pty master reads
  `/dev/ptmx`, but opening it reopens (or duplicates) that master, where
  Linux would allocate a new pty pair.
- A standard descriptor inherited from QNX with no recorded path, such as
  stdin redirected by the QNX shell, shows `anon_inode:[unknown]`.
- QNX sockets of one family share an inode number, so `socket:[N]` can
  repeat.
- Opening `fd/N` of a pipe or a deleted file reopens it. If QNX can't
  reopen it, the result is a duplicate instead. For a pipe it always is
  a duplicate, which shares flags such as `O_NONBLOCK` and the offset. A
  pipe opened in the opposite direction, which Linux allows, is
  `EACCES`.
- Opening `fd/N` of a socket or an anon inode is `ENXIO`, as Linux does
  for sockets.
- A magic `fd/N` in the middle of a path, as in
  `/proc/self/fd/<pipe>/x`, is `ENOENT` (Linux `ENOTDIR`).
- A real `/dev/fd/N` path is untested: the test rootfs has no `/dev/fd`.
- The terminal names are tested on a pty the test opens itself, not on a
  real login terminal.

Calls and descriptors:

- **Only the devuser view is verified.** The behaviour when Linuxemu runs
  as root has not been tested.
- **Refused calls.** Every call that would change the tree (`mkdir`,
  `O_CREAT`, `unlink`, `rename`, `symlink`, `chmod`, `utimensat`,
  `truncate`, write-mode `open`) fails, and so does every path call that
  doesn't handle the synthetic tree. The errno follows the node: a name
  being created (`mkdir`, `mknod`, `symlink`, the new name of `link` or
  `rename`) that already exists gives `EEXIST`, so `mkdir -p /proc/sys`
  works; a missing node gives `ENOENT`, or `ENOTDIR` below a file; any
  other call on an existing node gives `EACCES`. Linux gives `EPERM` for
  `chmod` and `EXDEV` for `rename` out of `/proc`. `fchmod` and `fchown`
  on an open descriptor give `EPERM`, as Linux does. `mmap` of a
  descriptor fails with `ENODEV` (Linux gives `EBADF` for an `O_PATH`
  one).
- **Each open file is one shared-memory descriptor.** It is regenerated
  when it is read at offset 0, so a reader that seeks back to 0 sees fresh
  values. A `readv` on it returns at most 64 bytes per call. Two readers
  sharing one open file description (after `dup`, `fork` or between
  threads, or a concurrent `pread(fd, ..., 0)`) can race at offset 0: one
  regenerates the text while the other reads it, and the reader may see
  empty or mixed text. Linux serialises the two.
- **Directory rewind rescans.** Since part 3, `rewinddir` or
  `lseek(fd, 0)` on an open directory restarts the listing; in `/proc`
  it rescans the processes (about 100 ms with ~240 QNX pids). `seekdir`
  to a `telldir` value works; `SEEK_END` and negative offsets give
  `EINVAL`.
- **`O_PATH` works only in `/proc` and `/sys`.** There, `fstat`, `fchdir`
  and use as an `openat` base work, and `read`, `pread` and `getdents64`
  fail with `EBADF`, as on Linux. `lseek` on one works, where Linux gives
  `EBADF`. `fcntl(F_GETFL)` shows `O_RDONLY`, not
  `O_PATH`. Elsewhere `O_PATH` still fails with `EINVAL`, because QNX has
  no such descriptor.

Devices:

- Verified only on the BlackBerry Passport. No value is specific to one
  device, so the Q20 Classic and Q5 are expected to work, but they have not
  been tested.

### Other processes (part 3)

Phase 5 part 3 lists other processes in `/proc` and serves their
per-process files, so `htop`, procps `ps`/`top`/`free`/`uptime`, BusyBox
`ps`/`top` and fastfetch's Terminal line work from the Alpine rootfs
(`docs/FINDINGS.md`, 2026-11-27 part 3 gate; `scripts/run-htop-gate.sh`).
Everything comes from QNX's `/proc/<pid>/as` (`DCMD_PROC_INFO`,
`DCMD_PROC_MAPINFO`, `DCMD_PROC_TIDSTATUS`, thread names through
`DCMD_PROC_THREADCTL`) and the QNX `cmdline`, `exefile` and `vmstat`
files, read at run time.

**Which processes are listed.**

- The `/proc` listing holds `self`, `thread-self` and every pid whose QNX
  `/proc/<pid>/as` the caller can open. As devuser that is devuser's own
  processes: Term49, its `mksh`, `sshd`, the shells, Linuxemu guests.
  This is Linux's `hidepid=invisible` view. Other users' processes are
  not listed and their pids give `ENOENT`, never blank rows.
- **Only the devuser view is verified.** As root the same code should list
  every process, but that has not been run; nothing here is claimed for
  it.
- A process Linuxemu can't read, or one that exits or execs while it is
  being read, gives `ENOENT` on lookup or `ESRCH` on read: every file is
  whole or an error, never partly another process's.
- A zombie other process gives `ESRCH`; there is no `Z` state for other
  processes.
- **Linuxemu or native.** A process is a Linuxemu guest when its QNX
  executable carries the `.linuxemu.core` marker. Guests show their Linux
  names, argv and guest `exe`. Linuxemu cores built before part 3 have no
  marker: a `--linuxemu-exec` process without it is not shown as a guest.
  Only its `comm`, `stat` and `status` are served, under the core's
  basename; its `cmdline` and `exe` give `ESRCH`. Guests started by the
  installed v0.1.7 core are such processes.
  A guest started in the launcher form (not `--linuxemu-exec`) has no
  guest path, so its `exe` is `ENOENT`.

**Files of another process.**

- `cmdline`, `comm`, `exe`, `oom_score_adj` (reads `0` for a native
  process; `EACCES` for a guest), `stat`, `status`, `statm` and `task/`
  are served. `maps`, `environ`, `cwd`, `fd/` (open and listing) and
  `fd/N` give `EACCES`, for native and Linuxemu processes alike. Writes to
  another process's files give `EACCES`.
- An `fd/` descriptor that was already open (a `fork` child's inherited
  `/proc/self/fd`, now naming its parent) lists no entries, as Linux
  checks only at open. `lstat` of `/proc/<other>/fd/N` succeeds as a link
  of size 0, where Linux gives `EACCES` at lookup; `open`, `stat` and
  `readlink` of it give `EACCES`.
- **Native `exe` is a host path**, the QNX `exefile` verbatim (for example
  `/app/native/Term49`), not a path inside the guest root.
- **Native argv is QNX's**: Term49's `cmdline` is its application id
  (`com.example.Term49.<id>`), not the binary path. `comm` is the
  `exefile` basename cut to 15 bytes. Guest argv is exact up to at least
  4 KiB per argument (spaces, tabs, empty arguments kept).
- **Fields shown as 0 or left out** (no QNX source for another process):
  - `stat`: `tty_nr`, `tpgid`, `flags`, `minflt`, `cminflt`, `majflt`,
    `cmajflt`, `cutime`, `cstime`, `itrealvalue`, `rsslim`, every address
    field (`startcode` … `env_end`), the signal fields, `wchan`, `nswap`,
    `cnswap`, `exit_signal`, `processor`, `rt_priority`, `policy`,
    `delayacct_blkio_ticks`, `guest_time`, `cguest_time` and `exit_code`.
    `priority` is always 20 and `nice` 0. In `task/<tid>/stat` all CPU
    time is `utime` (QNX keeps one `sutime` per thread) and `stime` is 0.
  - `status`: `Ngid`, `TracerPid`, `FDSize`, `VmPeak`, `VmLck`, `VmPin`,
    `VmHWM`, `RssShmem`, `VmData`, `VmStk`, `VmExe`, `VmLib`, `VmPTE`,
    `VmSwap`, `SigQ` (`0/0`), every `Sig*` and `Cap*` mask, `NoNewPrivs`,
    `Seccomp` and both `ctxt_switches` are 0; `Groups` is empty.
    `Cpus_allowed` shows every CPU, not the QNX runmask. The fourth
    (filesystem) `Uid`/`Gid` is the effective id.
  - `statm`: `text`, `lib`, `data` and `dt` are 0. `size` is the mapped
    total, `resident` the QNX `vmstat` map size, `shared` resident less
    QNX's private memory. `VmRSS` and `resident` read 0 if `vmstat` can't
    be read at that instant (a process caught exiting).
- **Pid reuse.** A descriptor bound to another pid checks the process's
  QNX start time on each regeneration and gives `ESRCH` if the pid now
  names another process. That check is not made across the reader's own
  `exec` (the start time is taken again at restore), for a binding a
  `fork` child inherited (it was bound as the parent's self), or for
  paths resolved under a directory descriptor (`chdir /proc/<p>`,
  `openat(dirfd, "stat")`, a directory `lseek(0)` rebuild). QNX pids carry
  a generation, so reuse is rare. Since Phase 6 part 1 `<pid>` is a guest
  id, and the binding holds the QNX process behind it.

**Thread ids.**

- Another process's threads are listed in `task/` under their guest ids
  (Phase 6 part 1): for a guest, the ids its threads' `gettid` returns;
  for a native process, ids given the first time the listing sees each
  thread (QNX thread 1 is the pid). Linuxemu helper threads (names
  starting `linuxemu-internal-`) are never listed or counted.
- **They don't resolve as `/proc/<tid>`**: only `/proc/<pid>/task/<tid>`
  works.

**Counts and timing.**

- `loadavg`'s `R/T` and `/proc/stat`'s `procs_running` count the visible
  threads (the reader counts as running). They reuse a pid scan up to 2 s
  old, so they may lag a process start or exit by up to 2 s. The three
  loads stay 0.00.
- One `htop` refresh with about 30 visible pids costs about 175–195 ms of
  CPU in the guest (`procfs-bench`), and grows linearly with the pid
  count.
- **QNX stalls on families of fork images.** A query of a process that
  forked but did not `exec` and shares copy-on-write memory with ~20
  siblings takes about 13 s of wall time in QNX's process manager; native
  `pidin` stalls the same way. `htop`'s wall time per refresh suffers on
  fork-heavy guests (the CPU cost does not).

**Descriptors.**

- Procfs holds short-lived hidden descriptors (at or above the hidden
  base): the cached `/proc/<pid>/as` of a read of another process (one per
  thread, and one per pid while counting threads), and the temporary
  descriptors of the self files (`/proc/self` opens, `pps` reads, uuid,
  mounts), plus short windows that open, read and close QNX files below
  the base. A `fork` from another thread during one of these may inherit
  such a hidden descriptor (close-on-exec) until its `exec`; it never
  appears in the child's `fd/`.
- Some of those windows span QNX reads (cmdline, vmstat, ELF headers and
  the visible-pid scan, which takes about 100 ms) that can stall on a
  fork image. A concurrent `fork` waits for the window to close. That is
  latency, not a deadlock.
- A guest `open` in another thread during one of those windows may get a
  higher fd number than Linux would give, because the window holds the
  lowest free numbers for a moment.

**Tools (Passport, devuser, 2026-11-27).**

- **htop 3.5.3:** CPU meters, `Mem[`, `Swp[`, Tasks, Uptime and every row
  are real. Wrong or missing:
  - Load average is `0.00 0.00 0.00` (QNX has none).
  - USER is the numeric uid (`101431000`): the rootfs `/etc/passwd` has no
    entry for devuser.
  - `PRI` is always 20 and `NI` 0.
  - Another process's thread rows (shown by default) have their `PRIV`
    reading 0.
  - The I/O tab has no data: there is no `/proc/<pid>/io`.
  - A busy loop's CPU meter reads 72–87%, not ~100%: with htop running,
    QNX gives a pinned loop 84–86% of the core (native or guest alike;
    94% without htop), and moves an unpinned one between CPUs. The meter
    matches the loop's own CPU share.
- **procps-ng 4.0.6 `ps aux`:** PID, %CPU, %MEM, VSZ, RSS, STAT, START,
  TIME and COMMAND are real. Wrong or missing: USER is the uid cut to
  `1014310+`; TTY is `?` for every process (`tty_nr` is 0); VSZ and RSS
  are nearly equal, because QNX commits what is mapped.
- **procps-ng `top -bn1`:** the summary (`Tasks`, `%Cpu(s)`, `MiB Mem`)
  and the rows are real. Wrong or missing: load average 0.00; `0 users`
  (no utmp); `sy`, `ni`, `wa`, `hi`, `si` and `st` are 0 (QNX gives no
  split); `buff/cache` is 0 and `avail Mem` equals free; SHR is resident
  less QNX private memory, so every guest shows the same small value.
  (Before Phase 6 part 1, 10-digit pids pushed COMMAND past 80 columns;
  with guest ids it fits.)
- **procps-ng `free`:** total, used and free are real; `shared`,
  `buff/cache` are 0 and `available` equals free.
- **procps-ng `uptime`:** the uptime is real; `0 users` and load averages
  0.00.
- **BusyBox 1.37 `ps`:** PID, TIME and COMMAND are real (`{comm}` is shown
  first when it differs from argv[0], as on Linux). USER is the uid cut to
  8 digits.
- **BusyBox `top -bn1`:** the Mem and CPU lines and `R/T last-pid` are
  real; %CPU is a share of all CPUs (a loop pinning one of four CPUs reads
  about 22%), as on Linux. Wrong or missing: the CPU column is always 0
  (`processor` is 0) and load average 0.00. (The 10-digit pids that
  pushed PPID and USER out of line are guest ids since Phase 6 part 1.)
- **fastfetch 2.64.2:** the Terminal line names the first ancestor it
  recognises by walking `/proc/<pid>/stat` parents. In Term49 it is
  `Terminal: Term49`. Over ssh it is `Terminal: sshd`, followed by
  `Terminal Font: Unknown terminal: sshd`, as on Linux for a shell whose
  parent is sshd (there is no terminal emulator to ask for a font).
  The Local IP line is `Local IP (bcm0): <addr>/24`, the Wi-Fi interface
  and its IPv4 address with the prefix length.

### Network interfaces (part 4)

`getifaddrs`, `if_nameindex`, the `SIOCGIF*` ioctls, `/proc/net` and a
read-only `NETLINK_ROUTE` socket answer from one snapshot of the QNX
interfaces, taken per request. Verified on the Passport against
`native-probes/phase5-net-probe`; Linuxemu also runs on devices with other
interfaces, where the snapshot follows whatever QNX reports.

- **Interface names are QNX's own, verbatim** (`lo0`, `bcm0`, `msm0`,
  `pflog0`, `lo2`, `bptp0`, and so on). Nothing is renamed to `lo` or
  `wlan0`. Tools that look for `lo` or `eth0` by name find neither. Each
  interface keeps its QNX index.
- **Zero or unmeasured fields:** `SIOCGIFTXQLEN` is 0, `SIOCGIFMAP` is all
  zeros, `SIOCGIFMETRIC` is 0 (`ifconfig` prints `Metric:1`, its own
  default, and `txqueuelen:0`), and the `if_data` counters QNX does not
  keep (fifo, frame, compressed, carrier, and the rest) are 0 in
  `/proc/net/dev` and in the link messages. Byte, packet, error, drop and
  multicast counters, and collisions, are QNX's.
- **`SIOCGIFDSTADDR` and `SIOCGIFBRDADDR`:** on an interface that is not
  point-to-point, `SIOCGIFDSTADDR` returns the local address; on a
  non-broadcast one, `SIOCGIFBRDADDR` returns 0.0.0.0 (as Linux 5.15's
  `devinet_ioctl`, which returns `ifa_address` or `ifa_broadcast` with
  success; only an interface with no IPv4 address gives `EADDRNOTAVAIL`).
  `SIOCGIFADDR` on an interface with no IPv4 address is
  `EADDRNOTAVAIL`, as on Linux (`ifconfig` triggers it for every IPv4-less
  interface).
- **`SIOCSIF*` is `EPERM`.** Guests cannot change an interface, address,
  route or flag.
- **NETLINK_ROUTE is read-only.** `RTM_GETLINK` and `RTM_GETADDR` dumps are
  answered, and `RTM_GETROUTE` returns only the IPv4 and IPv6 default
  routes (`RTA_TABLE`, `RTA_PRIORITY` 0, `RTA_GATEWAY`, `RTA_OIF`). There
  is no other route, no route writes, and `/proc/net/route` is `ENOENT`.
  The Passport has no IPv6 default route, so the IPv6 route path is
  unverified on hardware. A route dump ends with `NLMSG_DONE` in a
  datagram of its own, as on Linux; link and address dumps put it in the
  last datagram.
- **No notifications and no groups.** Binding to groups, or
  `NETLINK_ADD_MEMBERSHIP`, is `EOPNOTSUPP`, so nothing watches for a Wi-Fi
  reconnect. Each dump is one snapshot: links and addresses are consistent
  within a dump, but a `getifaddrs` that runs between musl's link and
  address dumps may see changes.
- **Dumps longer than 4096 bytes** split across datagrams on message
  boundaries. That is unverified on the Passport, whose 14 links fit one
  datagram; the fixture checks it on a device with more interfaces.
- **The netlink fd:**
  - Pending replies are lost across `exec`, and the descriptor is not
    carried across `exec` or `SCM_RIGHTS`: it becomes a pipe, socket calls
    on it give `ENOTSOCK`, and `fstat` shows a FIFO.
  - After `fork` the child gets a fresh socket on the same fd number with
    an empty queue (replies queued before the fork stay with the parent),
    and an epoll registration of the inherited netlink fd is dropped in
    the child.
  - Replies beyond `SO_RCVBUF` are dropped and the next `recv` gives
    `ENOBUFS` (Linux throttles the dump instead).
- **`/proc/net` and `/proc/<pid>/net`** (`dev`, `if_inet6`, `/proc/net`
  itself) show the same content for every pid, since the host network has
  no per-process view. IPv6 scope ids are not leaked into guest addresses.
- **Gate tools** (Passport, installed rootfs):
  - fastfetch `Local IP (bcm0): <addr>/24`: the Wi-Fi interface and its
    address, as the probe reports them.
  - BusyBox `ip addr` and `ip link` list all 14 interfaces with index,
    flags, MTU and MAC, and every address with its prefix. Wrong or
    missing: the link type of the non-Ethernet QNX interfaces prints as
    `link/[65534]`, and the loopbacks print an empty `link/loopback`.
    `state UNKNOWN` for loopback is as on Linux.
  - BusyBox `ifconfig` lists the UP interfaces and `ifconfig -a` all of
    them, with the probe's addresses, masks, MACs and byte counts; the
    IPv6 lines come from `if_inet6`. Wrong or missing: `txqueuelen:0`,
    `Metric:1`, zero `frame`/`carrier`/`overruns`, and QNX's non-Ethernet
    interfaces print `Link encap:UNSPEC` with a 16-byte zero-padded
    `HWaddr`.
  - BusyBox `hostname -i` prints `Host not found`: it resolves the
    hostname with musl `getaddrinfo`, and the rootfs `/etc/hosts` lists only
    `localhost`.

## Process ids (Phase 6 part 1)

Guests see small Linux-sized process, thread, process-group and session
ids, 2 to 32767, instead of QNX's 10-digit pids. Bionic needs this: its
mutexes hold a 16-bit owner tid, and Android's dynamic gate program now
reaches `main()` (`docs/FINDINGS.md`, 2026-11-29 part 1 gate).

**One id per process, device-wide.**

- Every Linuxemu process of one user shares one table, so a pid means the
  same process in every guest, every session and every terminal: a pid
  written by `sleep 300 & echo $! > pidfile` in one ssh session is the
  pid that `ps`, `/proc/<pid>` and `kill` see in another.
- Ids are handed out in turn (the next free id after the last one given,
  wrapping after 32767), not lowest-free, so a just-freed id is not
  reused at once. A thread's id comes from the same space; the main
  thread's tid is its pid.
- A process keeps its id for its whole life, across `execve`. An exited
  child keeps its id until its parent reaps it, and a reaped
  process-group leader's id stays reserved while its group has members,
  as on Linux.
- Native QNX processes get an id the first time a guest sees them (in
  `/proc`, as a signal sender, a parent, a socket peer or a group).
  Native processes themselves are unchanged and still see QNX pids.
- `/proc/sys/kernel/pid_max` reads `32768`. With 32766 ids in use,
  `fork` and `clone` fail with `EAGAIN`. QNX has already made the child
  by then: the core kills and reaps it, so the guest sees no child, but
  its `SIGCHLD` may still reach the guest (Linux sends none).
- An unknown id gives `ESRCH` (`ECHILD` for `wait4`).

**Id 1.** Id 1 is QNX's process manager (`procnto`, QNX pid 1), not
`init`. An orphan's `getppid()` is 1, because QNX hands orphans to it.
`/proc/1` gives `ENOENT` for the ordinary user: Linuxemu lists only the
processes the caller may inspect, and QNX refuses access to pid 1.

**The table.**

- It is the shared-memory object `/dev/shmem/linuxemu-pids-<uid>-v3`
  (mode 0600), created by the first Linuxemu process of that user. It
  lives in RAM: it starts empty after each reboot, and ids are not kept
  across one.
- `LINUXEMU_GUEST_PID_TABLE=/name` chooses another object, and guests
  started under it get their own id space. The variable is hidden from
  guests and carried across every guest `execve`, even one with a cleared
  environment. The test harnesses use it so that no test touches the
  real table.
- `v3` is the table's layout version. A Linuxemu with a different layout
  uses a different object, so two Linuxemu versions running at once can
  show the same process under different ids, each consistent within its
  own version.
- The table has no locks: a process killed at any point (even `kill -9`
  in the middle of a `fork`) leaves it usable, and its slot is reclaimed
  once QNX reports the process gone. A slot is also reclaimed when a
  lookup of its QNX pid finds that pid now names a process with another
  start time (the allocator, passing busy slots, checks only whether
  their process is gone: a start-time read costs about 1 ms). QNX moves a
  process's start time on `execve`, so the core marks its slot before an
  `execve` and the new image records its new start time: a
  `LINUXEMU_GUEST_PID` that a guest puts in its own environment is
  ignored.

**Limits.**

- **Signals to another process's thread.** `tkill` and `tgkill` to a
  thread of another process give `ESRCH`; `kill` of any id of that
  process works.
- **`fg` of a job whose first process has exited.** QNX's pty driver
  refuses `tcsetpgrp` to a process group whose leader has exited
  (`EINVAL`), so bash's `fg` of a stopped job (`cat | less`, say) whose
  first process already finished fails. This is QNX's limit, the same
  before this phase. `SIGCONT`, `kill` and `wait` on the group work.
- **A dead session leader** that is not also a process-group leader:
  once it exits, its session id can't be translated (`getsid` of a
  member gives `ESRCH` or 0 in `/proc`).
- **Native signal senders.** A native process that signals a guest is
  given an id from inside the signal handler, which can't read start
  times. Its slot is reclaimed only once the process is gone, so if QNX
  reuses its pid while the slot lives, the new process inherits its id.
- **A blocked SIGCHLD read through a signalfd** never arrives (with or
  without a handler installed); the same on the pre-phase core.
- **Senders reaped long ago.** A signal still waiting in the QNX kernel
  when its sender is reaped is translated through a ring of the last 32
  children the process reaped: if more than 32 are reaped before it is
  taken, its `si_pid`/`ssi_pid` reads 0. Signals the core queues itself
  carry their sender's id from the moment they are queued.
- **Fork children** get their id without a start-time read (one costs
  about 1 ms on a newborn process, most of a bare `fork`'s former
  slowdown). Their slot records a start time at their first `execve`;
  until then it is judged on whether the process exists, like a native
  sender's. The parent and the child agree on the id without reading:
  a slot made for the child's pid after the `fork` began can only be the
  child's, since QNX does not hand a pid out again before its 19-bit
  generation wraps.
- **Native thread ids** last until their process exits. A new thread that
  reuses a QNX tid of the same process inherits the old thread's guest
  id.
- **`/proc/<tid>` of another process's thread** gives `ENOENT`;
  `/proc/<pid>/task/<tid>` works. The caller's own threads resolve.
- **pgrp and session in `/proc`** read 0 when the table has no id for
  them (rare: a group or session whose leader has gone and that no guest
  has seen).
- `F_GETLK`'s `l_pid` is the QNX pid, not translated.
- `SO_PEERCRED`'s pid reads 0 once the peer has exited (Linux keeps the
  pid it recorded at `connect`); also 0 if the table is full.
- **Cost.** `getpid` and `gettid` read a per-process copy. Against the
  v0.1.8 core on the Passport: a bare `fork` (a shell subshell) costs
  about 8.5% more (4.62 s against 4.27 s for 1000, mean of 24 interleaved
  pairs; 95% interval +4.8% to +12.2%), a `fork` plus `exec` of
  `/bin/true` −0.7% (within noise), and `run-loader-process-stress` about
  3% more. The plan's budget was 10% over v0.1.8; the bare-fork cost was
  accepted on 2026-11-30 (mean +8.5%, interval up to +12%) because
  `fork` plus `exec` and the process stress, the real workloads, are
  inside it and only an isolated `fork` micro-benchmark straddles 10%
  (it may be about 2% over).
  `/proc` reads that list or look up other processes cost about 9% more
  (`procfs-bench` 216–225 ms against 198–206 ms). A lookup of another
  process reuses a start time the same thread read less than a second
  before (each thread remembers its last 16), so a scan that touches
  more than 16 other processes may still read some again.

Verified on the Passport only (QNX 8.0.0, ordinary user).

## Shared futexes, robust lists and vfork (Phase 6 part 2)

Futex waits and wakes work between processes that share memory, as on
Linux. musl's process-shared mutexes, condition variables and semaphores
(`pthread_*attr_setpshared`, `sem_init(pshared=1)`, `sem_open`), Python
`multiprocessing` locks and queues, and Android's bionic (its property
area waits use non-private futex calls on a shared file mapping) rely on
this. Gate results: `docs/FINDINGS.md`, 2026-11-30 Phase 6 part 2 gate.

**Which futex calls are shared.** The same rules as Linux:

- A call **with** `FUTEX_PRIVATE_FLAG` is keyed by process and address,
  whatever the memory: the per-process waiter list, unchanged and with no
  extra cost. A private-flag waiter on a shared word is not woken by
  another process's wake without the flag (as on Linux).
- A call **without** the flag on memory that isn't shared (private
  anonymous memory, `MAP_PRIVATE` files, the stack, the program's own
  segments) uses the same per-process list.
- A call without the flag on a `MAP_SHARED` file mapping (a file in the
  rootfs, or a QNX `/dev/shmem` object) is keyed by the file: device,
  inode and the word's file offset. Two processes that map the file at
  different addresses, or from different offsets, meet.
- A call without the flag on `MAP_SHARED|MAP_ANONYMOUS` memory is keyed
  by the mapping: the process that created it (QNX pid and start time),
  a serial and the offset in it. `fork` children share the key.
- `FUTEX_WAIT`, `FUTEX_WAKE`, `FUTEX_WAIT_BITSET`, `FUTEX_WAKE_BITSET`,
  `FUTEX_REQUEUE`, `FUTEX_CMP_REQUEUE`, timeouts and `FUTEX_CLOCK_REALTIME`
  work across processes. A requeue between a private-routed and a
  shared-routed word gives `EINVAL`. Priority-inheritance operations and
  `FUTEX_WAKE_OP` stay `ENOSYS`.
- A thread's exit wake of its `clear_child_tid` word is a shared-form
  wake, so a waiter in another process sees it when the word is shared.
- `FUTEX_WAKE` counts only live waiters: a waiter whose process has died
  is never counted and never absorbs a wake. Signals interrupt a shared
  wait as they interrupt a private one (`EINTR`, the same restart rules).
- Futexes are not shared with native QNX programs.

**The table.**

- Shared waiters are kept in one lock-free table per user, the
  shared-memory object `/dev/shmem/linuxemu-futex-<uid>-v1` (mode 0600,
  1024 waiter slots, 81984 bytes), created and mapped by the first
  Linuxemu process that makes a shared futex call. It lives in RAM.
- `LINUXEMU_GUEST_FUTEX_TABLE=/name` chooses another object. Like
  `LINUXEMU_GUEST_PID_TABLE` it is hidden from guests and carried across
  every guest `execve`; the test harnesses use it so that no test touches
  the real table. Processes under different tables don't meet.
- `v1` is the layout version: a Linuxemu with another layout uses another
  object, so its shared futexes don't meet this version's.
- Every change is a single compare-and-swap, so a process killed at any
  point, `kill -9` included, leaves the table usable; a dead waiter's slot
  is reclaimed by the next wake of its word (or by the next waiter that
  passes it). A waker killed between marking a waiter and posting its
  semaphore delays that waiter by at most 1 s: shared waits sleep in
  slices of at most 1 s and return when they find themselves marked, or
  their word changed (a spurious-looking return Linux also allows).
- With all 1024 slots in use, a further waiter polls its word every
  1 ms instead of sleeping (correct, slower) and records the diagnostic
  `futex_table_full`; wakes don't count it.
- Guest `/dev/shm` is the rootfs's directory, a disk directory, not QNX
  `/dev/shmem`: musl's `shm_open` and `sem_open` objects there are disk
  file mappings, keyed by file like any other. The Alpine rootfs has no
  `/dev/shm`, so `sem_open` (and Python's `multiprocessing.Lock`) fails
  with `ENOENT` until one is made (`mkdir -m 1777 /dev/shm` in the
  rootfs; the Python smoke makes one for its run).
- **Python `multiprocessing`.** `Lock`, `Value`, `Queue` and `Pool`
  work with the `fork` and `spawn` start methods (spawn is slow: about
  150 s for the gate's script against 20 s with fork). Python 3.14's
  default, `forkserver`, fails: `socket.socket(fileno=...)` asks
  `getsockopt` for `SO_PROTOCOL` and `SO_DOMAIN`, which give
  `ENOPROTOOPT`. Start Python as `/usr/bin/python3` from inside the
  rootfs (`--linuxemu-exec ROOT / ROOT/usr/bin/python3 /usr/bin/python3`):
  started by a host path, its `sys.executable` is that host path, and the
  resource tracker (and spawn) can't exec it.

**Robust futex lists.** `set_robust_list` (length 12, else `EINVAL`) and
`get_robust_list` (the caller's own threads; a thread of another process
`EPERM`, an unknown tid `ESRCH`) are per thread; a new thread and a
`fork` child start with none (as on Linux, whose fork clears the
registration; glibc registers again in the child). When a
thread dies in a way the core sees, the core walks its list as Linux
does (at most 2048 entries, `list_op_pending` last): a word whose tid
bits are the dying thread's gets `FUTEX_OWNER_DIED` (keeping
`FUTEX_WAITERS`), and one waiter is woken if `FUTEX_WAITERS` was set, so
the next locker of a musl robust mutex gets `EOWNERDEAD` and
`pthread_mutex_consistent` works. An unreadable entry ends the walk. The
core walks on:

- a thread's exit, and `exit_group` (every thread);
- `execve`, every thread, after the checks that can fail on the guest
  side (path, permission, a known image format) and just before the host
  `execve`;
- a guest fault that kills the process (SIGSEGV, SIGILL, ...), the
  diagnostics mode's fatal handler;
- a default-fatal signal the process sends itself and that reaches the
  core: `raise` and `abort` (musl blocks the signal, sends it and
  unblocks it), and a self-sent signal the calling thread doesn't block.

Android 6's bionic never calls `set_robust_list`; robust lists matter for
musl and glibc programs.

Robust-list limits (deaths the core does not see leave the lock held, as
a plain lock):

- **`kill -9`**, and **a default-fatal signal from outside** (`kill PID`'s
  SIGTERM, SIGINT, SIGHUP, SIGQUIT): the host kills the process without
  the core running. A robust lock the process held stays held; its next
  locker waits.
- **Self-signals the core misses:** a `tgkill` of a default-fatal signal
  to another thread of the same process; a process-directed
  `kill(getpid(), sig)` while the calling thread blocks the signal and
  another thread doesn't; a pending fatal signal unblocked by
  `sigreturn`, `sigsuspend` or `ppoll`'s mask rather than
  `rt_sigprocmask`. These deaths join `kill -9`.
- **A failed host `execve`.** The walk runs before the host `execve`; if
  that still fails (rare: `ENOMEM`, `E2BIG` at host level), the locks
  stay marked `FUTEX_OWNER_DIED` though their owners live. The exec also
  frees the process's shared waiter slots first (QNX keeps the pid across
  `execve`); after a failed exec, a sibling thread that was in a shared
  wait has no slot: a wake misses it, and it returns at the first 1 s
  slice end after its word changed (if another waiter has taken its old
  slot meanwhile, it leaves that slot alone). Shared waiter slots the old
  image's threads left behind after that (a thread that was claiming or
  publishing one as the exec ran) are freed when the new image starts.
- When the main thread calls `exit` (not `exit_group`), every thread's
  list is walked, because the core ends the whole process there.

**fork with a tid word.** bionic's and glibc's `fork()` is
`clone(CLONE_CHILD_SETTID|CLONE_CHILD_CLEARTID|SIGCHLD, 0, 0, 0, ctid)`;
it was `EINVAL` before this part and is now a fork whose child stores its
tid at `ctid` and registers it as its `clear_child_tid`, which is cleared
and woken when a non-main thread exits, as on Linux; the process's own
exit skips it (Linux does too when the last thread of the process
exits).
Other flag sets without `CLONE_VM` stay `EINVAL`.

**vfork.** `vfork` and `clone(CLONE_VM|CLONE_VFORK|SIGCHLD)` (musl's
`posix_spawn`, `system()`, `popen`; bionic's `system()`) return in the
parent only once the child has called `execve` successfully, exited or
died, as on Linux.

- **The child is a copy.** QNX can't share an address space with a
  child, so a child that writes the parent's memory before `exec` (POSIX
  calls it undefined) writes its own copy.
- **Signals during the wait.** A handled signal that reaches the parent
  while it waits runs its handler, and the wait resumes afterwards (with
  or without `SA_RESTART`). Linux holds the parent's signals until the
  child execs or exits, so there the handler runs after the child's exec;
  here it can run before. A handler that leaves by `siglongjmp` abandons
  the wait.
- A vfork child that forks before it execs (BusyBox `timeout` does: its
  child forks a watcher and exits) does not hand the wait on: the parent
  returns at the child's own exec or exit, as on Linux.

**Legacy sigaction** (added after this part, 2026-12-05). The legacy
`sigaction` call (67), which Android 6's 32-bit bionic `sigaction()`
makes, is implemented: `struct old_sigaction` (handler, a one-word mask,
flags, restorer) shares the `rt_sigaction` action table, a new action's
mask covers signals 1 to 32 only, the old action reads back the lower
mask word, and it is written only when the call succeeds. Before, it gave
`ENOSYS`, so no bionic program could install a handler and Android's
`/system/bin/sh` hung running a command that forks.

**Not implemented** (found in this part; it predates it):

- The `pause` system call gives `ENOSYS`; musl's `pause()` makes it on
  32-bit ARM. `sigsuspend` works.

Verified on the Passport only (QNX 8.0.0, ordinary user).

## Guest user and group ids, and the owner store (Phase 6 part 3)

**Guest ids.** The guest starts as root: real, effective, saved and
filesystem uid and gid are 0, with no supplementary groups. Linuxemu
still runs as the one ordinary QNX user; the ids are bookkeeping kept in
`src/guest_cred.c`. `setuid`, `setgid`, `setreuid`, `setregid`,
`setresuid`, `setresgid`, `setfsuid`, `setfsgid`, `setgroups` and the
matching `get` calls follow Linux's rules, including `EPERM` when a
non-root guest tries to take a uid it doesn't hold, the saved-id rules and
the dropping of capabilities when every uid leaves 0. Ids cross `fork` and
`execve`, which applies Linux's exec rules: the setuid and setgid bits of
the executable (read with its stored owner; not on `#!` scripts, and not
under `no_new_privs`) set the effective ids, and capabilities follow the
root rules.
`capget`/`capset` store the sets and apply Linux's transition rules, but
the capabilities are stored only; no call is allowed or refused because of
one. At most 64 supplementary groups are kept.

**Where the ids show.** `getuid` and friends, `/proc/self/status` (`Uid`,
`Gid`, `Groups`, `CapEff` and the other `Cap` lines), `/proc/<pid>` owners,
`si_uid` in signal frames and `signalfd` records, and `SO_PEERCRED`
(`SCM_CREDENTIALS` is not implemented, so guest ids do not show there).
Other guest processes' ids are read from the shared pid
table (`-v3`); a process's saved and filesystem ids read there as its
effective ids, and other processes' `Cap` lines read 0. `SO_PEERCRED` ids
are read when the call is made, not when the peer connected. A native QNX
process in `/proc` keeps its real QNX ids.
`LINUXEMU_GUEST_UID=host` restores the old behaviour for comparisons: the
real QNX ids in all four slots, the old `ENOSYS` calls, no owner store and
no shared view of ids.

**File owners.** Owners are reported, never enforced. Every file belongs to
the QNX user, and the owner store gives it a guest uid and gid: a file with
no entry reads as 0:0. `stat`, `fstat`, `lstat`, `statx`, `newfstatat`
(and so `ls -l`, `find -user`) read the store; `chown`, `fchown`,
`lchown` and `fchownat` write it (`-1` leaves a field; `chown(-1,-1)`
changes no owner but, as on Linux, still clears setuid, and setgid when
group-executable, on a file that is not a directory or symlink); a file a guest creates is owned by
the creator's filesystem ids (the parent directory's group when it has
`setgid`); `unlink` and a last-link `rename` over a file drop its entry; `access` and
`faccessat` answer from the stored owner, the mode and the guest's ids. No
`open`, `exec`, `unlink` or other call is refused because of an owner or
a mode beyond what QNX itself refuses for the real user. QNX stores the
setuid, setgid and sticky bits itself, so modes need no store field.

The store is the file `<rootfs>/.linuxemu-owners` (a guest lookup of the name is `ENOENT`, `getdents` skips it, and
creating it is refused), a hash table keyed by the rootfs's
`st_dev` and the file's inode, mapped shared by every guest process of the
rootfs. Only files whose owner or group isn't 0:0 have an entry. The
table starts at 4096 entries (a 128 KiB file) and grows four times over
(16384, 65536, then 262144 entries, an 8 MiB file) when more than half of
it is in use; with 262144 entries full, a `chown` or create that needs a
new entry fails `ENOSPC` (`owner-store-full`). It stays small because
QNX's `fork()` gets slower with every MiB of shared memory a process has
mapped, and every guest process maps the store. A process opens and maps
it only when it first needs an owner (a `stat` of a rootfs file, a `chown`
or a create), so most short-lived processes never do. The file never
shrinks. It is
created on first use, rebuilt in place when full or damaged, and guarded by
a lock word holding the pid of the process that holds it (a dead holder's
pid is detected and the lock is taken over). Files outside the rootfs that
belong to the real QNX user read as 0:0 (the guest runs as root and never
sees the QNX user's ids); files there owned by anyone else keep their QNX
owner.

**Limits.**

- Owners are reported, never enforced.
- An unlinked-but-still-open file reads 0:0 through `fstat` after its last
  unlink (its entry is gone with the name).
- A process that has no file descriptor left when another process has
  grown the store cannot map the larger table: until a descriptor is free,
  its owner changes are not recorded (the call still succeeds;
  `owner-store-unmapped`) and its lookups read 0:0.
- A file deleted outside Linuxemu (a native `rm`) leaves its entry. QNX
  gives a freed inode number to the very next create in the directory, so
  a new file can inherit the stale owner. The entry is replaced only when a
  guest creates the file (the create writes the creator's owner, or clears
  the entry); a file made by a native process on a reused inode keeps the
  stale owner.
- Copying or moving the rootfs resets the store (`owner-store-reset`): the
  inodes (and perhaps `st_dev`) change, so the old entries no longer match;
  everything reads root-owned until `chown`ed again. The store keys on the
  rootfs's `st_dev` (0x2800 on the Passport), which stays the same across
  reboots (checked 2026-12-06).
- A native copy of the store (or of a rootfs) is safe only with no
  Linuxemu process running: on QNX, `read()` of the store may not see
  writes made through another process's shared mapping until `msync`. A
  copied store whose lock word names a live process makes an opener wait
  until that process exits.
- The installer unpacks a fresh rootfs, so a reinstall starts with a fresh
  store; the previous installation (and its store) stays for
  `linuxemu-rollback`.
- When the owner store can't be used (the rootfs isn't writable, or the
  store can't be created or mapped: `owner-store-off`), every rootfs file
  reads 0:0 and a `chown` to anything but 0:0 fails `EPERM`.
- Capabilities are stored only; `SO_PEERCRED` ids are read at query time;
  64 supplementary groups at most; other processes' saved/filesystem ids
  read as their effective ids and their `Cap` lines read 0.
- `capget` ignores the target pid (any existing one): it returns the
  caller's own sets.
- A writer-lock holder that died but is not yet reaped (a zombie) still
  reads as alive: other processes' owner changes wait until it is reaped.

## Deliberate limits

Limits of the Phase 2 calls:

- `preadv`, `pwritev` and their `*2` forms, and `sendfile64`, are loops over
  `pread`/`pwrite` and `read`/`write`. They are not atomic across iovecs.
  `RWF_NOAPPEND` (which musl's `pwrite` uses) is accepted for positioned
  writes; at the current position of an `O_APPEND` descriptor it is
  refused. `RWF_HIPRI`, `RWF_NOWAIT` and `RWF_APPEND` are refused.
  `pwrite`/`pwritev` on an `O_APPEND` descriptor write at the given offset,
  as QNX does; Linux appends instead.
- Open-file-description locks (`F_OFD_*`) are per-process, not per open
  file. Two threads of one process don't exclude each other, and closing
  any descriptor of the file drops the locks.
- Signals 16 and 48 to 64 have no QNX number. Their actions can be queried
  and stored, but sending one (`kill`, `tkill`, `tgkill`, `rt_sigqueueinfo`)
  returns `EINVAL`.
- `madvise`: `MADV_DONTNEED` maps fresh zero pages over private anonymous
  memory, keeping its protection, as Linux zeroes it; shared mappings keep
  their data, as on Linux. On file-backed private memory, the main stack
  and ELF-loaded segments it returns `EINVAL` (Linux would re-read the file
  or zero the stack). `NORMAL`, `RANDOM`, `SEQUENTIAL`, `WILLNEED`, `FREE`,
  `DONTFORK`, `DOFORK`, `DONTDUMP`, `DODUMP`, `COLD` and `PAGEOUT` succeed
  without effect, so a child after `fork` still gets a copy of `DONTFORK`
  memory. Other advice returns `EINVAL`. A guest `munmap` and `mmap`
  racing with `MADV_DONTNEED` on the same range is not serialised.
- TCP keepalive: `TCP_KEEPIDLE` sets QNX's per-socket idle time
  (`TCP_KEEPALIVE`). QNX has no per-socket probe interval or count, so
  `TCP_KEEPINTVL` (1 to 32767) and `TCP_KEEPCNT` (1 to 127) are accepted
  but not applied, and reading either returns the system-wide value
  (`net.inet.tcp.keepintvl` in seconds, 75 on the Passport;
  `net.inet.tcp.keepcnt`, 8). Out-of-range values return `EINVAL`, and a
  socket that isn't TCP gets the host's error (`ENOPROTOOPT` on a unix
  socket, where Linux returns `EOPNOTSUPP`). libuv sets both whenever
  Node enables keepalive (every HTTPS request through the default agent).
- `membarrier` supports no commands: `QUERY` returns 0 and every other
  command returns `EINVAL`, so libc falls back to its signal-based method.
- `mremap` handles plain anonymous guest memory that was never executable.
  File mappings, executable memory, `MREMAP_FIXED` and
  `MREMAP_DONTUNMAP` return `EINVAL`. Memory that was ever patched is
  refused too (with `LINUXEMU_PATCH_ANONYMOUS=1`, that includes anonymous
  memory that was executable).
- Anonymous memory that `mprotect` makes executable (a JIT's code and
  data) is not patched, so its data is never rewritten (Phase 4 part 1).
  Generated code that makes Linux system calls itself needs
  `LINUXEMU_PATCH_ANONYMOUS=1`: without it, the `svc` runs as a QNX kernel
  call (QNX ignores the `svc` immediate) and the program fails.
  With `LINUXEMU_DIAGNOSTICS`, such memory is reported as `mprotect`
  `detail=anon-exec-svc` (a JIT data word that only looks like an `svc`
  is reported too). File mappings are patched as before. A JIT page
  flipped back to read-write is plain anonymous memory again, so `mremap`
  may move it.
- `statx` returns whole-second timestamps and no birth time. Device numbers
  are a synthetic major/minor split of the QNX device number.
- `cacheflush` returns `EINVAL` when start equals end, and for a range
  that spans two adjacent mappings.
- `ITIMER_VIRTUAL` and `ITIMER_PROF` are unsupported. An armed `ITIMER_REAL`
  is lost across `execve`.
- `setpriority` is emulated inside Linuxemu and has no scheduling effect, as
  QNX's own `getpriority`/`setpriority` are stubs. The parent-death signal
  is stored but never delivered, because QNX has no parent-death
  notification, and it is lost across `execve`. `sysinfo` reports no load
  average and a process count of 1.
- Where `faccessat2` checks permissions itself (for example with
  `AT_EMPTY_PATH`), it uses the owner and primary group only and ignores
  supplementary groups.
- QNX accepts no finite `RLIMIT_FSIZE` for an ordinary user. Setting one
  returns `EINVAL` and is reported as `rlimit-host-refused`.
- Files past 4 GiB work: guest files are opened with QNX `O_LARGEFILE`. The
  device's qnx6 file system is not sparse, so a write far past the end of a
  file first fills the gap with zeros.

Limits of the Phase 3 part 1 calls (eventfd and epoll):

- **Capacity.** Each process keeps 256 host descriptors hidden for the
  emulator, so the guest's `RLIMIT_NOFILE` is 744 on the Passport (936
  before). An eventfd uses two hidden descriptors and an epoll two (its
  wake channel's write end and a private duplicate of its read end, so a
  wait never depends on the guest's epoll fd number staying open), so a
  process holds about 128 eventfds, fewer with epolls and other hidden
  descriptors. Running out returns `EMFILE`.
- **Signal-wait channels.** A thread that blocks in an eventfd `read` or
  `write`, or in `ppoll`, `pselect6` or `epoll_pwait` with a signal mask,
  gets one signal-wait channel on its first such wait and keeps it until
  it exits: a pipe (two hidden descriptors). About 127 threads can
  therefore be blocked at once (100 are tested), and threads that waited
  once keep their pair while idle, so more threads than that reach
  `EMFILE`. A one-descriptor loopback UDP socket was tried and dropped:
  the signal handler writes the channel, and a stress test that did so
  crashed the Passport's network stack (io-pkt), see `docs/FINDINGS.md`
  2026-11-19.
- **Fork copies an epoll.** Linux shares one epoll between parent and
  child; here the child gets an independent copy of the interest list, and
  a change in one process isn't seen by the other. nginx, Redis and
  libuv create their epoll after forking or exec at once.
- **Registrations follow the fd number.** A watched fd's `dup` that
  outlives the original number doesn't keep the registration: closing the
  original number drops it, where Linux keeps it until the open file is
  fully closed.
- **`EPOLLET` is approximated.** QNX `poll()` is level-triggered. After an
  edge-triggered item is reported, it stays quiet until the guest reads,
  writes, sends, receives or accepts on that fd number, or modifies the
  item. So:
  - new data arriving while the guest hasn't touched the fd gives no new
    edge (programs written for `EPOLLET` drain to `EAGAIN`, which re-arms);
  - any I/O re-arms, so an item can be reported again with no new data
    (a spurious wakeup);
  - I/O on a `dup` of the watched number doesn't re-arm the item;
  - an edge-triggered outer epoll watching an inner epoll re-arms only when
    the inner epoll is read or waited on.
- **`EPOLLEXCLUSIVE`** is validated as Linux does and then treated as a
  plain registration: every waiter may wake, not just one.
- **`EPOLLRDHUP`** is reported for `SOCK_STREAM` sockets only (not
  `SOCK_SEQPACKET`), only once unread data has been read (Linux reports it
  at once), and only when `EPOLLIN` is requested too; an item asking for
  `EPOLLRDHUP` alone sees it only when the peer fully closes.
- **Pipe hangups.** A pipe whose writer closed with data left reports no
  `POLLHUP`/`EPOLLHUP` until the data is read, because QNX gives no sign
  that the writer is gone. A named FIFO that no writer ever opened may
  report `POLLHUP` where Linux blocks (not measured). The write end of a
  pipe whose reader closed gets no `POLLERR`.
- **eventfd writes near the maximum.** A writer waiting in `poll`, `select`
  or epoll for `POLLOUT` on an eventfd whose counter is at its maximum
  (`0xfffffffffffffffe`) isn't woken when a reader drains it; it sees
  `POLLOUT` on its next wait. A blocking `write` itself is released.
- **Closing a blocked eventfd.** If another thread closes an eventfd while
  a `read` blocks on it, the read fails `EBADF`; Linux lets it finish.
- **A killed process mid-update.** A process killed by `SIGKILL` in the few
  instructions between draining an eventfd's readiness pipe and raising it
  again leaves a nonzero counter with an empty pipe. `poll`, `select` and
  epoll check the counter before sleeping, so a Linuxemu poller still sees
  the eventfd as readable.
- **Passing over `SCM_RIGHTS`.**
  - An epoll fd received from another process arrives as a plain pipe,
    not an epoll.
  - An eventfd travels with its hidden descriptors appended to the message.
    A receiver that isn't Linuxemu (a native QNX process) gets those extra
    descriptors as ordinary fds.
  - If the host truncates the message, the receiving Linuxemu can't
    recognise the extra descriptors, so a guest with a large enough control
    buffer receives the sender's hidden pipe write end and shared-memory fd
    as ordinary fds.
  - If rebuilding the eventfd fails on the receiving side, the guest gets
    the bare readiness pipe instead of an eventfd, without an error.
  - More than 253 guest fds in one message returns `EINVAL`, as on Linux.
    Each eventfd adds two hidden descriptors to the host message; how many
    descriptors QNX accepts in one message isn't measured.
  - The `LXRIGHT1` descriptor map that carries the hidden fds is ordinary
    message data, so a guest can forge one. A forged map affects only that
    guest's own message.
- **Nesting and exec.** A process holds at most 256 nested epoll
  registrations (an epoll inside another); more returns `ENOMEM` and is
  reported as `epoll-nest-table-full`. An epoll kept across `execve` (no
  `EPOLL_CLOEXEC`) carries about 21 to 30 items; a longer list arrives
  empty and is reported as `epoll-exec-list-too-long`.
- **Exec records.** Descriptor records travel to the new image in a 32 KB
  environment entry. A record that doesn't fit is left out on its own and
  reported as `exec-fd-record-dropped` (its fd survives `execve` as a plain
  native fd); the other records still travel. Before, one oversized record
  dropped them all.
- `select` and `pselect6` accept descriptor numbers up to 4096 (QNX's own
  `FD_SETSIZE` is 256); Linux bounds them only by `RLIMIT_NOFILE`.

Limits of the Phase 3 part 2 calls (timerfd and signalfd):

- **Clocks.** `CLOCK_BOOTTIME` maps to `CLOCK_MONOTONIC`, and
  `CLOCK_REALTIME_ALARM` and `CLOCK_BOOTTIME_ALARM` map to the plain
  realtime and monotonic clocks. Alarm timers therefore fire only while the
  device is awake and cannot wake it. Whether QNX's monotonic clock runs
  during device sleep is unmeasured.
- **Timers and processes.** A timerfd fires from the timer manager of the
  process that armed it. A fork child or an `SCM_RIGHTS` receiver gets
  `poll`/epoll wake-ups only while that process lives; its blocking `read`
  still counts from the clock. An exec'd image re-arms an inherited timer
  in its own manager and fires it itself. When another process disarms or
  re-arms a shared timerfd, the first process's timer follows at its next
  pulse. Expirations are counted from the clock; a sub-millisecond period
  counts correctly but the wake-up rate is about one per millisecond, and
  pulses arrive about 2.5 ms late at the median (p99 about 5.6 ms).
- **`TFD_TIMER_CANCEL_ON_SET`.** Accepted for absolute `CLOCK_REALTIME`
  timers, where a read fails `ECANCELED` after a clock change; accepted and
  ignored for relative and non-realtime timers, as on Linux. A change is
  detected from `PROCMGR_EVENT_TOD` plus a realtime-minus-monotonic offset
  check. A real clock change could not be produced on the device
  (`clock_settime` fails `EPERM` for the ordinary user), so this is
  verified only with a manually triggered event.
- Relative `CLOCK_REALTIME` timers shift when the clock steps (Linux keeps
  them on the monotonic base). Counts are capped at 2^48-1 per arming. A
  `timerfd_settime` in one process racing a read in another can, rarely,
  let the read add the old arming's uncounted expirations (bounded by what
  it produced) after the reset.
- **signalfd and delivery.** A signal is read through a signalfd when it
  is blocked in every thread, or in the thread that reads. A collector
  thread takes such signals into a process-wide queue; if a thread has the
  signal unblocked, the collector hands it to that thread instead, and
  interrupts threads that have it unblocked, so their blocking calls can
  return `EINTR` (as on Linux; a behaviour change from before part 2).
- **Thread-directed signals.** A signal sent to one thread (`tgkill`) that
  the thread blocks stays in the QNX kernel until that thread reads its
  signalfd; `read` returns it but `poll` and epoll don't show it first,
  and a `read` already blocked when it arrives isn't woken by it: it finds
  the signal at its next one-second re-check (up to 1 s late).
- **Sender details.** The sender pid, code and `sigqueue` value come
  from the QNX siginfo. QNX reports `si_uid` 0 for a non-zero sender, so
  `ssi_uid` is the receiver's real uid in that case. Across `execve`
  pending signals are re-raised once each in the new image: sender details,
  `sigqueue` values and real-time counts are lost, and a signal collected
  between the exec snapshot and the host `execve` is lost. Thread-directed
  signals come back process-directed (QNX `sigpending` can't tell them
  apart), except signals only in the calling thread's queue, which go to
  the main thread.
- **`SCM_RIGHTS`.** A signalfd sent to another Linuxemu process is rebuilt
  there; the receiver reads its own signals (as on Linux) and the mask is
  shared with the sender. A mask change through `signalfd(fd, newmask)`
  reaches other processes at their next read or poll; a process already
  asleep keeps the old set.
- **Capacity.** Each signalfd costs 4 hidden descriptors per process and
  each timerfd 2 (its readiness pipe's write end and its shared-memory
  page), so about 64 signalfds or 128 timerfds fit in the 256 hidden
  descriptors, which eventfd and epoll share too. So do the per-thread
  signal-wait pipes (2 each), made on a thread's first blocking eventfd
  call, `rt_sigsuspend` or masked wait (`ppoll`, `pselect6`,
  `epoll_pwait`). When the range is full, `rt_sigsuspend` falls back to
  the host `sigsuspend` (reported once as `sigsuspend-no-wait-channel`);
  there a signal queued at the very moment the wait starts can be missed
  until the next one. If a fork child can't build its readiness
  channel (hidden range full), `poll`, `select` or epoll on that signalfd
  can sleep until their timeout; this is reported once in
  `LINUXEMU_DIAGNOSTICS`.
- **Spurious readiness.** Within one process the readiness byte can stay
  after a handler or `sigwaitinfo` consumed the signal: `poll` reports
  `POLLIN` and the read then fails `EAGAIN`.
- **Still unimplemented.** `rt_sigpending` and `rt_sigtimedwait` return
  `ENOSYS` (a follow-up; they must include the process queue). The
  stop-default signals (`SIGTSTP`, `SIGTTIN`, `SIGTTOU` at `SIG_DFL`) end a
  masked wait (`sigsuspend`, `ppoll`, ...) with a bare `EINTR`; Linux keeps
  sleeping. The collector's race-path wake-up goes to every thread with the
  signal unblocked and has no `SA_RESTART`, so a spurious `EINTR` is
  possible, rarely.

Limits of the Phase 3 part 3 calls (inotify):

- **Unsupported filesystems.** A watch on a filesystem QNX can't watch
  (`/dev/shmem`, `/pps`, `/proc`, where the native call fails `ENOTTY`)
  returns `EOPNOTSUPP` and is reported in `LINUXEMU_DIAGNOSTICS`, rather
  than a watch that never fires. A guest path can't reach these today: the
  guest's `/dev` maps only `/dev/null`, `/dev/tty` and `/dev/pts/*`, which are device
  nodes (next item), so this mapping is untested from a guest.
- **Device nodes, FIFOs and sockets.** A watch on a character or block
  device, a FIFO or a unix socket's path returns `EOPNOTSUPP` (reported as
  above) without calling QNX: the native `inotify_add_watch` blocks until
  a signal arrives on a FIFO (the one probed) and on some ptys
  (`/dev/ttyp1`, `/dev/ttyp5`), and fails `ENOTTY` on a socket. Linux
  allows such watches.
- **Late events.** QNX batches inotify events: they arrive about 250 ms
  after the change (median 253 ms, at most 255 ms measured), sometimes
  sooner. A program that waits a fixed short time for an event can miss it.
- **Overflow record first.** When the queue overflows (at 2,048 events, not
  Linux's default 16,384), QNX puts the `IN_Q_OVERFLOW` record (`wd` -1,
  `len` 0) first in the queue, ahead of the queued events; Linux appends it
  at the end. It is passed through as QNX queues it.
- **Extra events.** Passport background processes open files and
  directories after changes, so watches with `IN_OPEN`, `IN_ACCESS` or
  `IN_CLOSE_NOWRITE` see extra events. They are real events and are passed
  through.
- **`IN_MASK_CREATE`** returns `EINVAL` (reported in
  `LINUXEMU_DIAGNOSTICS`) whether or not a watch exists for the path, because QNX can't tell whether one does without Linuxemu
  tracking every watch. Linux returns `EEXIST` only for an existing watch.
- **`SCM_RIGHTS`.** `sendmsg` and `sendmmsg` with an inotify fd in
  `SCM_RIGHTS` fail `EOPNOTSUPP` and send nothing: QNX can't pass the fd
  (its receiver fails `EACCES` and loses the whole message). A `sendmmsg`
  returns the count of messages sent before the refused one (by code
  reading; untested).
- **`IN_EXCL_UNLINK`** is passed to QNX unchanged and is untested.
- **No `/proc/sys/fs/inotify`.** `max_queued_events`,
  `max_user_instances` and `max_user_watches` don't exist. At least 300
  instances and 2,000 watches per process worked on the device (the probe's
  caps; no limit was hit).
- `readv` on an inotify fd goes straight to QNX's native `readv`, which
  returns whole records. A zero-length `read` or `readv` with an event
  queued returns `EAGAIN` where Linux returns `EINVAL`.

Limits of the Phase 3 part 4 calls (socket async I/O) and the libuv fixes:

- **Async I/O on AF_UNIX sockets only.** `ioctl(FIOASYNC)`, `fcntl(F_SETFL)`
  with `O_ASYNC`, `F_SETOWN` and `F_GETOWN` work on AF_UNIX `SOCK_STREAM` and
  `SOCK_DGRAM` sockets (a socketpair included), and QNX delivers `SIGIO`
  (guest signal 29) to the owner. Every other descriptor gets `EINVAL` and a
  `LINUXEMU_DIAGNOSTICS` report, and nothing changes: AF_INET and AF_INET6
  sockets (TCP, UDP and listeners), pipes, ptys, regular files and typed
  objects. `F_SETOWN` on such a descriptor reports `fcntl-owner` and
  fails `EINVAL`; on a closed one it is `EBADF`.
- **Why not TCP.** After a process has used async I/O on a TCP socket, QNX's
  io-pkt can send `SIGIO` to later, unrelated processes that never asked for
  it, even after `FIOASYNC 0` and a close (about 1 in 3 `arm`/`scan` pairs;
  `docs/FINDINGS.md`, "QNX io-pkt SIGIO leak after TCP async"). The default
  action kills them. The state wears off within minutes to an hour. A TCP
  refusal is the price of not letting one guest kill other processes. nginx
  asks for `SIGIO` only on its AF_UNIX master/worker socketpair, and libuv
  doesn't use it.
- **Not supported:** `F_SETSIG`/`F_GETSIG`, `F_SETOWN_EX`/`F_GETOWN_EX`,
  `SIGURG`, and a `SIGIO` that Linuxemu generates itself. A negative
  (process-group) owner fails `EINVAL` (QNX refuses it too). A positive owner
  (a guest id; a thread id names its process) is translated to its QNX
  process; an unknown one gives `ESRCH`.
- **`siginfo` for `SIGIO`.** QNX's `siginfo_t` has no `si_fd`, so a handler
  sees `si_code` 0 and a zero `si_value`, not `POLL_IN` and the
  descriptor. A handler must poll to find the descriptor.
  The handler runs on any thread that has the signal unblocked (on a thread
  blocked in `read`, in the probe).
- **`F_SETFL` with only `O_ASYNC`** drops `O_NONBLOCK`, as the other
  `F_SETFL` flags that are not set do (Linux semantics: `F_SETFL` replaces the
  flags).
- **`/proc` and `/sys`** are Linuxemu's own synthetic trees, described in
  "Synthetic /proc and /sys" above.
- **`fchmod` of a socket** returns `EOPNOTSUPP` with a diagnostic
  (`fchmod-socket`). Linux succeeds (it changes the socket inode's mode,
  which no path shows); QNX fails `EPERM` and can't do it, so Linuxemu refuses
  instead of pretending. `chmod` of a bound socket's path works. libuv's
  `uv_pipe_chmod` falls back to the path on `EOPNOTSUPP`.
- **AF_UNIX `connect` to a non-socket** (an existing regular file) fails
  `ECONNREFUSED` as on Linux; a missing path is `ENOENT`.
- **AF_UNIX bound names.** `getsockname`, `getpeername`, `accept`, `recvfrom`
  and `recvmsg` return the name as the guest gave it to `bind` (a relative
  name stays relative), from a per-process table of the last 16 binds. The
  table is lost at `execve` (the absolute guest path comes back), is not
  shared with other processes (a fork child inherits a copy), and a name
  bound by another process is reported as the absolute guest path. A name
  bound by socket A, unlinked, and bound again by another socket with a
  different spelling can make A report the new spelling.
- **`wait4` waits for QNX's teardown.** After reaping an exited or killed
  child, `wait4` waits until `kill(pid, 0)` fails, because QNX's `waitpid`
  can return while the process still exists (a Linux guest then sees a pid
  that should be gone). The wait is about 200 ms at most (up to about 400 ms
  with QNX's clock tick) and then gives up silently. It delays a `WNOHANG`
  poll that finds an exited child by that much.
- **Event waits and signals.** `poll`, `ppoll`, `select`, `pselect6`,
  `epoll_wait` and `epoll_pwait` always wait on the thread's signal-wait
  channel, so a signal that lands just before QNX blocks still ends the wait
  (the lost wake-up in `docs/FINDINGS.md`). In a narrow window an unmasked
  `poll` or `select` can return `EINTR` although descriptors are already
  ready, and a zero-timeout wait can return `EINTR`; Linux would return the
  count. `epoll` lets ready events win over the signal. Each polling thread
  holds 2 hidden descriptors from the reserve for the channel; if the reserve
  is exhausted the wait still works but has the old window.
- **Private writable file mappings are copies.** `mmap` with `MAP_PRIVATE`
  and `PROT_WRITE` on a file reads the bytes in with `pread` at map time, as
  executable private mappings already did, because QNX's own mapping
  returned wrong pages (`docs/FINDINGS.md`, "The python3 start-up SIGSEGV is
  a QNX mmap returning wrong file pages"). Later writes to the file don't
  show in pages the guest hasn't touched (Linux shows them), the whole range
  is read up front, and a mapping that starts past the end of the file is
  zeros instead of `SIGBUS` on access. Read-only private mappings and
  `MAP_SHARED` are still QNX file mappings.

Other limits:

- ARM `svc #0` patching is supported. Thumb `svc` and TLS reads are patched
  in files that carry a symbol table with ARM mapping symbols (`$a`, `$t`,
  `$d`): the program, its interpreter, and libraries mapped at run time.
  Their data runs are left alone. Memory made executable with `mprotect`
  is not patched again: file pages were patched when they were mapped, and
  anonymous memory isn't patched.
- A file without mapping symbols (stripped) is scanned as ARM, as before,
  unless it shows Thumb evidence: an odd `.dynsym` function, `e_entry` or
  `DT_INIT`/`DT_FINI`, or an odd `R_ARM_RELATIVE` word naming an
  unwind-table entry or a `.dynsym` function. Then it is decoded.
  Functions start at its `.ARM.exidx` entries, `.dynsym` functions, that
  evidence, direct call targets and branches out of a function. Each
  function's mode comes from the evidence and from the calls and branches
  that reach it. An odd `R_ARM_RELATIVE` word that only lies inside the
  unwind table's coverage is weak evidence: it decodes only code nothing
  else reaches. Decoding follows control flow, so literal pools, the
  targets of `adr`, and `tbb`/`tbh` tables are not decoded as code.
- If a byte range left undecoded holds a possible patch site in either
  mode (an `svc #0` or a TPIDRURO read), the file is refused. The load or
  the `mmap` fails with `ENOEXEC`, and a `LINUXEMU_DIAGNOSTICS` record
  `detail=undecodable-code` gives the link address in its first argument
  (one record per process; `LINUXEMU_VERBOSE` prints each refusal). A
  section whose decoding doesn't settle is left undecoded as a whole.
  Like patching, this applies to every file mapping that overlaps code,
  read-only ones included, so a refused library can't be `mmap`ed at all.
  Code reached only indirectly (a computed jump, or a function whose
  address is only formed in code) stays undecoded. On the host, stripped
  Debian armhf `libc.so.6`, `libm.so.6` and `libubsan.so.1` are refused
  this way; SQLite built for Thumb is not. Files without section headers
  are refused by the loader and not patched when mapped at run time.
- Thumb entry points and Thumb signal handlers (address bit 0 set) run in
  Thumb state.
- Priority-inheritance futex operations and `FUTEX_WAKE_OP` are
  unsupported. Process-shared futexes and robust lists work across
  Linuxemu processes, with the limits in "Shared futexes, robust lists
  and vfork".
- Socket ancillary data other than `SCM_RIGHTS`, unlisted options, arbitrary
  ioctls, graphics of its own (X11 clients need an X server such as XSDL),
  kernel modules, and Linux service management are outside the supported
  surface.
- Linux `/dev/ptmx` and `/dev/pts/N` use the finite QNX `/dev/ptypN` and
  `/dev/ttypN` pool; allocation fails when every native pair is busy.
- Terminal descriptors are exposed through `/proc/self/fd/N` as guest
  `/dev/pts/N` names. Attached and detached tmux workflows pass. Every
  AF_UNIX stream socket gets a 256 KiB receive buffer, because QNX silently
  drops `SCM_RIGHTS` messages sent to a full receiver.
- Default-speed cmatrix and Ctrl-C pass through an SSH pseudo-terminal. The
  physical Term49 session still freezes at that output rate (confirmed on
  the device on 2026-10-14); `cmatrix -s -u 10` remains the conservative
  command.
- Executable shared file mappings are rejected. Private executable file
  mappings use an anonymous copy.
- Package installation runs as the guest's root: `apk add PACKAGE` needs no
  `--no-chown` (guest ids and the owner store, above).
- Guest paths remain inside the Alpine rootfs. Host shared-media directories
  are not mounted into the guest.
- The installed interactive environment uses Bash. BusyBox `sh` emits an ANSI
  `ESC[6n` cursor-position query that Term49 displays as question marks; Bash
  avoids that query and preserves the terminal's normal capabilities.

Unsupported system calls return Linux errors. The supported release does not
promise compatibility with arbitrary Linux binaries beyond this tested matrix.
