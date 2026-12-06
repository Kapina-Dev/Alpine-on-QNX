# Android track (shelved)

> **Shelved 2026-12-06.** Another developer boots native Android 12L
> (LineageOS 19.1) on the BlackBerry Classic by handing the hardware from
> BB10 to a real Linux 3.4 kernel, with GPU acceleration, and reported that
> running Android through a translation layer like Linuxemu was too slow.
> Linuxemu keeps its first goal: Linux programs alongside a running BB10
> (`docs/capability-roadmap.md`). This file keeps the track's plan as it
> stood, so it can be revived if the native route stalls. The binder
> workstream is in `docs/binder-plan.md`.
>
> Done for this track and kept because Linux programs use it too: Thumb and
> stripped binaries (Phase 4), Android's linker and libraries reaching
> `main()` (the Android gate, still run as a regression check), small
> device-wide pids and tids, process-shared futexes and `vfork`, guest user
> and group ids with a file owner store (Phase 6 parts 1–3), and the legacy
> `sigaction` call. Not started: everything in Phases 9–11.

## The goal

Use the same translator to run unmodified **WhatsApp** and **Viber** APKs on
BB10 (Passport first, then Classic) by booting a stock 32-bit ARM Android
6.0.1 (API 23) userland as Linux guest processes. QNX stays the kernel,
nothing is flashed, and a native BB10 launcher BAR opens the Android UI in a
QNX Screen window.

API 23 is the current floor: since 2026-09-08 WhatsApp has required Android
6.0+, and Viber's help page states the same. Expect that floor to rise within
1–3 years, so avoid design choices that would make a later move to API 24–27
expensive.

The Android track does not fork the roadmap. Phases 0–7 carry **Android
additions** that extend their gates. Phases 9–11 add the Android-only layers
and start once the Android gate for Phases 0–7 passes.

## Phase 6 Android requirements (parts 1–3 done)

**Android additions.** These items are required for the Android track, not
just achieved where possible:

- **Process-shared futexes across fork** on `MAP_SHARED` memory. The property
  area and its waits depend on them. If QNX can't support them correctly, the
  Android track is blocked, so find out early.
- Robust futex lists (`set_robust_list`), for musl and glibc robust
  mutexes. (Android 6's bionic never calls `set_robust_list`: checked in
  the disassembly of its `libc.so`, 2026-11-30.)
- `vfork` and `clone(CLONE_VM|CLONE_VFORK)`, correct enough for bionic's
  `posix_spawn` and `system()`.
- **Guest credentials.** Zygote calls `setresuid`/`setresgid`/`setgroups` to
  give each app its own UID, and installd `chown`s per-app data directories.
  Keep consistent per-process guest credentials. Back file ownership and modes
  with a documented metadata store, since every file is owned by a single QNX
  user. Permission checks that Android relies on must see the guest values.
- **Fork stress like zygote's.** A parent with about 30 threads, many mappings,
  and open fds forks 100 children in a row. Each child execs, or runs and exits
  cleanly, with no fd or mapping leaks.
- **Pid and tid virtualisation.** Bionic aborts when a pid or tid is above
  65535 (32-bit bionic mutexes hold 16-bit tids), and QNX pids are much larger
  (`FINDINGS.md`, 2026-11-17). Guests see small virtual pids and tids that stay
  coherent across the whole guest process set, including `kill`, `wait4`,
  `/proc`, `SCM_CREDENTIALS`/`SO_PEERCRED` and binder sender pids. Binder
  prerequisite B0 in `docs/binder-plan.md`.

## Phase 7 Android additions and the Android gate

**Android additions.** These are probe-first, because QNX support is
unverified:

- `AF_UNIX` `SOCK_SEQPACKET`, which logd and other daemons use.
- `SO_PEERCRED` returning *guest* credentials. `property_service` and logd use
  it to authorize clients.
- Abstract-namespace `AF_UNIX` addresses.
- `SO_PASSCRED` and `SCM_CREDENTIALS`.

### Android gate for Phases 0–7

- Every roadmap gate from Phase 0 to Phase 6 passes on the Passport, and so do
  the Android additions in Phases 0–7.
- `docs/android-syscall-gap.md` lists no unsupported syscalls for the
  `android-probe` corpus. Device-file ioctls are the exception, since Phase 9
  handles them.

## Android milestones

Android milestones are tagged separately and don't hold back v1.0:

| Tag | Android capability |
| --- | --- |
| android-m1 | Phase 9: image, ashmem, property area, binder; `servicemanager` + binder test |
| android-m2 | Phase 10: headless boot through `system_server`, `adbd`, `am start` |
| android-m3 | Phase 11: Screen window, input, launcher BAR; WhatsApp on Passport |
| android-m4 | WhatsApp and Viber on Passport and Classic, with performance notes |

## Phase 9: Android system image and device files

Starts once the Android gate for Phases 0–7 passes.

### System image

- Get a 32-bit ARM AOSP `android-6.0.1` userland: a generic armv7 build or
  your own AOSP build. Use an `eng` or `userdebug` variant so that SELinux can
  be disabled. Write the recipe in `android/BUILD.md`, with checksums.
- The guest rootfs has `/system`, `/data`, `/cache`, `/dev`, `/proc`, and
  `/sys`, kept separate from Alpine. Map a BB10 shared folder (for example
  `/accounts/1000/shared/downloads`) to guest `/sdcard`.
- SELinux is disabled or permissive, and `init.rc` is trimmed.
- AOSP `init` expects to be PID 1 as root and to `mount`, `mknod`, and load
  policy. Decide and document one of two approaches, with no success stubs:
  - a trimmed init that starts from a prepared rootfs; or
  - real guest bookkeeping for the calls init makes.

### Device files (virtual descriptor objects from Phase 1)

- `/dev/ashmem` supports `ASHMEM_SET_NAME`, `SET_SIZE`, `GET_SIZE`,
  `SET_PROT_MASK`, `GET_PROT_MASK`, `PIN`, `UNPIN`, `GET_PIN_STATUS`, and
  `PURGE_ALL_CACHES`. It's backed by QNX `shm_open` and must survive fork and fd
  passing.
- **The property area** is guest `/dev/__properties__`, a shared region mapped
  into every guest process. Property waits use the Phase 6 shared futexes.
  Writes go through init's `property_service` socket as normal.
- **`/dev/binder`** speaks 32-bit protocol version 7. The binder workstream is
  `docs/binder-plan.md` (decided 2026-11-18). In short, Linuxemu writes its own
  binder behind a backend interface:
  - **Backend 1 (build first): our own broker.** A Linuxemu-owned QNX process,
    like Wine's `wineserver`, holds binder state for every guest process:
    nodes, refs, transactions, threads and death notifications. Guest
    `/dev/binder` is a virtual fd object; Linuxemu intercepts the guest's
    `ioctl` in-process and forwards it over `ChannelCreate`/`MsgSend` or
    `AF_UNIX`. It must not use `resmgr_attach`, which ordinary processes
    can't call. It implements:
    - `BC_*`/`BR_*` command streams, transactions and replies, and one-way calls;
    - strong and weak reference counts, and death notifications;
    - passing fds and binder objects;
    - a per-process receive buffer backed by shm; and
    - `BINDER_SET_CONTEXT_MGR`, `BINDER_SET_MAX_THREADS`, and the looper thread
      protocol.
  - **Backend 2 (optional, later): RIM's `/dev/binder`,** only if
    player-context access is ever solved. RIM's driver isn't reachable as
    devuser (the driver checks credentials itself), its context manager is
    taken by RIM's 4.3 `servicemanager`, it reports uid 1000 for every
    process, and it only exists where RIM's runtime is installed. The
    guest-facing side (ioctl translation, pid virtualisation, fd passing) is
    shared by both backends. External results for this driver are summarized
    in `FINDINGS.md` (2026-11-16) and stay external until reproduced.
  - The same broker is the natural home for ashmem and the property area.

  Work items B1–B5 (design document, read-only probes, disassembly study of
  RIM's `binder` as a reference, the broker in a fixed feature order, and
  milestones with stock AOSP 6.0.1 binaries) are in `docs/binder-plan.md`.
  Test against AOSP's `binderLibTest` and `binderDriverInterfaceTest` where
  they build for 6.0.1. Otherwise write equivalents.
- AlarmManager uses `/dev/alarm` if it's present and timerfd otherwise.
  Provide the timerfd path. Also provide `/dev/null`, `/dev/zero`,
  `/dev/urandom`, `/dev/random`, `/dev/tty`, and `/dev/ptmx` + `/dev/pts`.

Gate (android-m1): `servicemanager` runs, and a native binder client and server
exchange transactions, fds, and death notifications.

## Phase 10: headless Android boot

Stub the audio, sensors, radio/RIL, camera, lights, power, and GPS HALs. Reach
these milestones in order:

1. `init` parses `init.rc`, starts services, and `property_service` works.
2. `logd` runs, and `logcat` shows output.
3. Zygote (`app_process -Xzygote /system/bin --zygote --start-system-server`)
   preloads classes and forks.
4. `system_server` stays up for more than 10 minutes with no crash loop.
5. `adbd` runs, and `adb shell pm list packages` works from a PC.
6. `dex2oat` compiles a test APK during `adb install`, and the app's activity
   starts. Verify this headlessly with `am start` and logcat.

Gate (android-m2): all milestones pass on the Passport, with logs in
`FINDINGS.md`. Record boot time and memory use.

## Phase 11: display, input, launcher, and apps

### Display

Start with software rendering: a gralloc and framebuffer/hwcomposer HAL that
copies SurfaceFlinger's final frame into one QNX Screen window, using
Android's software GLES (`libagl`).

- Render at 720×720 and let Screen scale it to 1440×1440 on the Passport.
- The Screen side belongs in the host/bridge, not the guest. Use RIM's
  `libframebuffer_screen.so`, `libhwcwindow.so`, and `libgralloc_screen.so`
  imports to see which `screen_*` calls work.

### Input

Turn QNX Screen touch and keyboard events into synthetic evdev devices
(`/dev/input/event*`, with `EVIOCG*` ioctls) for InputReader. Mapping the
Passport keyboard's touch gestures is optional.

### Launcher BAR

A native BB10 app that:

- stops RIM's 4.3 runtime with `stop-android.sh` when needed, which is
  required on the Classic;
- boots Android under Linuxemu and shows the Screen window; and
- restarts the 4.3 runtime when it exits.

### Apps

- **WhatsApp:** confirm the current APK still contains `lib/armeabi-v7a`. Then
  `adb install` it and register with the SMS or voice code typed in by hand.
  Verify sending and receiving messages, and in-container notifications.
- **Viber:** same checks. It may need microG for FCM push.

Gate (android-m3/m4): WhatsApp sends and receives on the Passport and then the
Classic, with performance notes. Viber follows.

Out of scope until android-m4 passes:

- hardware GLES through QNX EGL (risky because of the bionic/QNX libc ABI and
  TLS clash);
- one Screen window per Android window, modeled on `libhwcwindow`;
- per-app launcher BARs;
- notifications forwarded to the BlackBerry Hub through PPS; and
- audio and camera for calls.

Optional, and only if the user asks: a whatsmeow terminal client under Alpine
once epoll lands. It breaks WhatsApp's ToS, so the number risks a ban, and it
needs a primary phone that comes online periodically.

## Reference: RIM's Android 4.3 runtime

Study specimen: https://github.com/stanw47/Blackberry-Classic-Research.
RIM *recompiled* Android 4.3 for QNX, with `libbionic.so` sitting on QNX
`libc.so.3`. Linuxemu instead runs stock Linux binaries and translates
underneath, so RIM's code shows how each Linux behavior maps onto QNX. It is
not something to reuse.

- `notes/session35-binder-over-qnx-deciphered.md`: binder is a userland resmgr
  at `/dev/binder`. `ioctl_binder` forwards `BINDER_WRITE_READ` (0xc0186201)
  via QNX `ioctl` + `MsgSendv_r`, with shm payloads. That note calls
  0xc108620c `BINDER_VERSION`; later external research identifies it as CFG
  (nr 12, a 0x108-byte struct) and VERSION as 0xc0046209. Only WRITE_READ is a
  confirmed literal; `docs/binder-plan.md` lists the command words to confirm
  by disassembly.
- `notes/session36-rim-port-architecture-map.md` maps AOSP subsystems to QNX:
  properties → PPS, logging → slog2, futex → `SyncCondvar*`,
  epoll → `poll`/`ionotify`, graphics → libscreen, audio → ALSA,
  camera → camapi.
- `binder/notes-session79-resmgr-ability-gate.md`: **`resmgr_attach` returns
  EPERM for non-system processes anywhere on BB10.** Be a client of existing
  resmgrs, or use brokers that don't call `resmgr_attach`.
- `specimens/epolld` is a resmgr at `/dev/android/epoll`, built on
  `iofunc_notify*` and `MsgDeliverEvent`.
- `notes/ANDROID-APK-TO-DRAWER-FLOW.md` documents BB10's own APK install flow,
  which ours bypasses.

The newer A11 binder, player-context and exec-trust work lives in the Classic
repo (`runtime/`, `binder/`, `ws1/`) and in
https://github.com/stanw47/Blackberry-Passport-Research (notes, sessions
48–52). It is summarized in `FINDINGS.md`. Neither repo has a license, so
reimplement from the documented protocol and don't copy their code.

Related: the BB10 root project (https://www.patreon.com/cw/bb10root) has been
updated. Its v4 update adds an integrity check to the Android runtime launch
script, which could interfere with a launch-script hook. Check it before working around a privilege or ability gate, such as
the `resmgr_attach` EPERM gate or the RIM `/dev/binder` and
`/dev/android/epoll` probes. The root policy below still applies: root may
help with diagnostics, one-time setup, or an optional broker, but it doesn't
replace ordinary-user execution.

Every release must pass:

- the existing full regression;
- Bash-default interactive-shell checks in Term49, including absence of the
  `?????` prompt artifact;
- descriptor and resource-leak stress;
- forced error and interruption tests;
- clean installation, upgrade, rollback, and removal;
- repeated application workloads; and
- rootfs integrity checks after injected failures.
