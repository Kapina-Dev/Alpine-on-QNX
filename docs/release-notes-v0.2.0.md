# Linuxemu v0.2.0

Linuxemu runs 32-bit ARM Linux applications directly on a BlackBerry 10 ARM
CPU and translates their Linux system calls to QNX, alongside a running BB10:
no reboot, no root. This release makes Node.js work: `node` starts, runs
scripts, serves HTTP and makes HTTPS requests with `https` and `fetch`.

## Install or upgrade on the device

BerryCore by sw7ft must already be installed. As the ordinary Term49/SSH user:

```sh
wget -O /tmp/install-linuxemu.sh https://github.com/Kapina-Dev/qnx-subsystem-for-linux/releases/download/v0.2.0/install-linuxemu.sh
sh /tmp/install-linuxemu.sh
. ~/.profile
alpinx
```

The installer builds a fresh Alpine rootfs, so packages you added are not
carried over. Your previous installation, packages included, is kept and
`linuxemu-rollback` switches back to it. Installing again replaces that
saved copy.

Then `apk add nodejs` (or `nodejs npm`).

## Changes since v0.1.9

### Node.js

- Node.js 24 no longer crashes at start-up. The cause was not V8's memory
  calls, as earlier notes said: GCC compiles some of V8's thread-local
  reads as conditional instructions (`mrcne`), which Linuxemu didn't
  recognise, so they read QNX's thread pointer instead of the guest's.
  Conditional thread-pointer reads are now handled under any condition,
  in every program.
- `fetch` works. V8 frees WebAssembly memory with `madvise(MADV_DONTNEED)`
  and aborted when that failed. `madvise` is now implemented:
  `MADV_DONTNEED` zeroes private anonymous memory as Linux does, and the
  usual hints succeed.
- HTTPS keepalive works. libuv sets the keepalive probe interval and count
  (`TCP_KEEPINTVL`, `TCP_KEEPCNT`), which QNX only has system-wide; the
  values are now accepted, and reading them returns the phone's settings.
- Node passes the application corpus: install, start-up, file I/O, an HTTP
  server under 10 concurrent clients, and clean shutdown on SIGTERM.

## Known issues

- Node's first HTTPS request takes several seconds (DNS, TLS set-up), and
  its first `fetch` about 13 s while V8 compiles the HTTP parser.
- Node's default 250 ms connection attempt per address can expire on a
  busy phone and report `ETIMEDOUT`. Set
  `NODE_OPTIONS=--network-family-autoselection-attempt-timeout=5000` if it
  happens.
- Large Node applications are not validated. Claude Code (its last
  JavaScript release) starts, but a V8 worker can still abort with
  "unreachable code".
- A Linux program doesn't get SIGHUP when its terminal closes, so it keeps
  running after an SSH session drops.
- `MADV_DONTNEED` on file-backed private memory returns `EINVAL`.
- `pause(2)` and `sched_yield` are not implemented; `mmap` refuses
  `MAP_STACK`.
- The other limits are in `linuxemu-compatibility-0.2.0.md`.

## Validation

The full 21-suite device regression passes with 0 failures on a Passport
(QNX 8.0.0) with this exact core binary (sha256 `9349972b…6149e`), and all
11 corpus applications are compatible, Node.js included, for the first
time. Each fix has a guest test that fails on v0.1.9's core:
`tls-conditional`, `tcp-keepalive-syscalls` and `madvise-syscalls`.

Read `linuxemu-compatibility-0.2.0.md` for the supported surface and check
`SHA256SUMS` before using the attached files.
