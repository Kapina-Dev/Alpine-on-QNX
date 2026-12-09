# Linuxemu v0.2.1

Linuxemu runs 32-bit ARM Linux applications directly on a BlackBerry 10 ARM
CPU and translates their Linux system calls to QNX, alongside a running BB10:
no reboot, no root. This release makes X11 clients work with XSDL, the X
server app: `xdpyinfo`, `xeyes` and `xterm` open their windows, and typing
in `xterm` reaches its shell.

## Install or upgrade on the device

BerryCore by sw7ft must already be installed. As the ordinary Term49/SSH user:

```sh
wget -O /tmp/install-linuxemu.sh https://github.com/Kapina-Dev/qnx-subsystem-for-linux/releases/download/v0.2.1/install-linuxemu.sh
sh /tmp/install-linuxemu.sh
. ~/.profile
alpinx
```

The installer builds a fresh Alpine rootfs, so packages you added are not
carried over. Your previous installation, packages included, is kept and
`linuxemu-rollback` switches back to it. Installing again replaces that
saved copy.

Then, with XSDL open on the phone:

```sh
apk add xdpyinfo xeyes xterm
DISPLAY=127.0.0.1:0 xterm &
```

## Changes since v0.2.0

### X11 clients

- X11 clients no longer fail with "unable to open display". `poll`
  returned both bits of each translated pair, so a program asking for
  `POLLIN|POLLOUT` got `POLLOUT|POLLWRNORM`. libxcb treats any bit it
  didn't request as an error and closed its connection before sending the
  X11 setup request. `poll` now reports only the requested events, plus
  `POLLERR`, `POLLHUP` and `POLLNVAL`, as Linux does.
- `xterm` no longer loops on "open ttydev: No such file or directory".
  Guest `/dev/tty` didn't exist; it is now the phone's own `/dev/tty`,
  which works like Linux's: `ENXIO` without a controlling terminal, and
  the terminal once a session leader opens its pty.

### Installer

- A login shell of another user (`su - me`) keeps its own home. The
  installer's profile script set `HOME=/home/linuxemu` and `SHELL` for
  every login shell.

## Known issues

- XSDL sometimes leaves a new client's connection unanswered for a while
  before it serves it.
- XSDL's X server has no Unix socket the guest can reach: use
  `DISPLAY=127.0.0.1:0`, not `:0`.
- `LD_PRELOAD` set in the guest reaches the phone's own loader, which
  fails with `ldd:FATAL: Could not preload library`.
- `LINUXEMU_DIAGNOSTICS` names a path on the phone, not in the guest:
  `/tmp/d.log` is written to the phone's `/tmp`.
- A Linux program doesn't get SIGHUP when its terminal closes, so it keeps
  running after an SSH session drops.
- The other limits are in `linuxemu-compatibility-0.2.1.md`.

## Validation

All 21 device regression suites pass on a Passport (QNX 8.0.0) with this
exact core binary (sha256 `2031e631…c748`). The device had just been
reinstalled, so the libuv and JIT suites ran after their test inputs were
rebuilt; the attached summary says so. Each fix has a guest test that fails
on v0.2.0's core: `x11-handshake`, a fake X server and a client that
connects the way libxcb does, and `pty-ctty`. Against XSDL, `xdpyinfo`
prints the server, `xeyes` and `xterm` windows appear, and keys sent to
`xterm` run in its shell.

Read `linuxemu-compatibility-0.2.1.md` for the supported surface and check
`SHA256SUMS` before using the attached files.
