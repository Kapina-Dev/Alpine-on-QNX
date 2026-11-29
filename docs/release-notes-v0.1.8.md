# Linuxemu v0.1.8

Linuxemu runs 32-bit ARM Linux applications directly on a BlackBerry 10 ARM
CPU and translates their Linux system calls to QNX. This release adds a
synthetic Linux `/proc` and `/sys`, so `htop`, `ps`/`top` from procps and
`fastfetch` now work, and shows the phone's network interfaces to Linux
tools. It also makes JIT compilers safe and runs Thumb code, including
stripped Thumb libraries.

## Install or upgrade on the device

BerryCore by sw7ft must already be installed. As the ordinary Term49/SSH user:

```sh
wget -O /tmp/install-linuxemu.sh https://github.com/Kapina-Dev/Alpine-on-QNX/releases/download/v0.1.8/install-linuxemu.sh
sh /tmp/install-linuxemu.sh
. ~/.profile
alpinx
```

The installer builds a fresh Alpine rootfs, so packages you added are not
carried over. Your previous installation, packages included, is kept and
`linuxemu-rollback` switches back to it. Installing again replaces that
saved copy.

## Changes since v0.1.7

### Apps

- **htop** shows every process you may see, with CPU, memory, swap, load
  average, threads and per-process details.
- **procps-ng** `ps`, `top`, `free` and `uptime` work.
- **fastfetch** shows Host, CPU, Memory, Swap, Disk, Battery, Terminal and
  Local IP.
- **busybox `ip addr`, `ip link` and `ifconfig`** list the phone's
  interfaces with their addresses and counters.
- **LuaJIT** runs with its JIT on.

### Synthetic /proc and /sys

- System files: `cpuinfo`, `meminfo`, `stat`, `uptime`, `loadavg`,
  `mounts`, `version`, `filesystems` and more, built from QNX's own data.
- `/sys` has the CPU and cpufreq files, the battery and USB charger, and the
  device model.
- `/proc/self` and `/proc/<pid>`: `cmdline`, `environ`, `comm`, `status`,
  `stat`, `statm`, an exact `maps`, `fd/`, `task/`, `exe`, `cwd` and `root`.
- Other processes are listed too, native QNX ones included, as far as QNX
  lets the ordinary user read them. Each QNX thread is named after its
  Linux `comm`.

### Network interfaces

- `getifaddrs`, `if_nameindex`, the `SIOCGIF*` ioctls, `/proc/net/dev`,
  `/proc/net/if_inet6` and a read-only `NETLINK_ROUTE` socket (links,
  addresses and the default routes) all answer from QNX's interface list.
- Interface names are QNX's own (`bcm0`, `lo0`, `msm0`, …), not renamed to
  Linux names.

### JIT and Thumb (Phase 4)

- Anonymous memory a JIT makes executable is no longer patched, so JIT data
  is never rewritten. Generated code that makes Linux system calls itself
  needs `LINUXEMU_PATCH_ANONYMOUS=1`.
- Thumb entry points, Thumb signal handlers and Thumb shared libraries run,
  including `dlopen`.
- Stripped files with Thumb code are decoded by following their control
  flow.

### Fixes

- `readv` on `/proc` files is no longer cut at 64 bytes, and directory
  seeks and `rewinddir` work.
- `execve("/proc/self/exe")` works. `bind` to an existing path returns
  `EADDRINUSE`.

## Known issues

- Node.js still crashes at start-up.
- Default-speed `cmatrix` freezes the Term49 renderer. Use
  `cmatrix -s -u 10`.
- fastfetch has no Power Adapter line, because QNX reports no mains input.
- Other users' processes show only what QNX gives an ordinary user.
- `hostname -i` says "Host not found", because `/etc/hosts` lists only
  localhost.
- Tools that look for an interface named `lo` or `eth0` find neither.
- The other limits are in `linuxemu-compatibility-0.1.8.md`.

## Validation

The full 18-suite device regression passes with 0 failures on a Passport
(QNX 8.0.0) with this exact core binary. The application corpus scored 10
of 11 (only Node.js fails) on the build just before the final review
fixes. htop, procps-ng and fastfetch were checked on the
device over SSH, and fastfetch also in Term49.

Read `linuxemu-compatibility-0.1.8.md` for the supported surface and check
`SHA256SUMS` before using the attached files.
