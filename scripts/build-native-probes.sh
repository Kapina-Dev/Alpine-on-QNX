#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)

sdk_root=${QNX_HOST:-"$project_dir/sdk"}
target_root=${QNX_TARGET:-"$sdk_root/target_10_3_1_995/qnx6"}
build_dir=${BUILD_DIR:-"$project_dir/build/native-probes"}
cc="$sdk_root/bin/gcc"

if [ ! -x "$cc" ]; then
    echo "compiler not found or not executable: $cc" >&2
    exit 1
fi

mkdir -p "$build_dir"
export QNX_HOST="$sdk_root"
export QNX_TARGET="$target_root"
export PATH="$sdk_root/bin:$PATH"
export LD_LIBRARY_PATH="$sdk_root/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

common_flags="--sysroot=$target_root -Wall -Wextra -O2"

echo "compiler=$($cc -dumpversion)"
echo "target=$($cc -dumpmachine)"
echo "qnx_host=$QNX_HOST"
echo "qnx_target=$QNX_TARGET"
echo "sdk_library_path=$sdk_root/lib"

set -x
"$cc" $common_flags -o "$build_dir/hello" \
    "$project_dir/native-probes/hello.c"
"$cc" $common_flags -o "$build_dir/bb10-native-baseline" \
    "$project_dir/root-analysis/bb10-native-baseline.c"
"$cc" $common_flags -o "$build_dir/thread-signal-stress" \
    "$project_dir/native-probes/thread-signal-stress.c"
"$cc" $common_flags -marm -DPROBE_MODE='"arm"' \
    -o "$build_dir/instruction-trap-arm" \
    "$project_dir/native-probes/instruction-trap.c"
"$cc" $common_flags -mthumb -DPROBE_THUMB=1 -DPROBE_MODE='"thumb"' \
    -o "$build_dir/instruction-trap-thumb" \
    "$project_dir/native-probes/instruction-trap.c"
"$cc" $common_flags -DPROBE_MODE='"arm"' \
    -o "$build_dir/executable-memory-arm" \
    "$project_dir/native-probes/executable-memory.c"
"$cc" $common_flags -DGENERATED_THUMB=1 -DPROBE_MODE='"thumb"' \
    -o "$build_dir/executable-memory-thumb" \
    "$project_dir/native-probes/executable-memory.c"
"$cc" $common_flags -std=gnu99 -o "$build_dir/phase5-proc-visibility" \
    "$project_dir/native-probes/phase5-proc-visibility.c"
"$cc" $common_flags -std=gnu99 -o "$build_dir/phase5-self-probe" \
    "$project_dir/native-probes/phase5-self-probe.c"
"$cc" $common_flags -std=gnu99 -o "$build_dir/phase5-others-probe" \
    "$project_dir/native-probes/phase5-others-probe.c"
"$cc" $common_flags -marm -o "$build_dir/tls-registers" \
    "$project_dir/native-probes/tls-registers.c"
"$cc" $common_flags -marm -o "$build_dir/tpidrurw-switch" \
    "$project_dir/native-probes/tpidrurw-switch.c"
"$cc" $common_flags -marm -o "$build_dir/tpidrurw-cleanup" \
    "$project_dir/native-probes/tpidrurw-cleanup.c"
"$cc" $common_flags -marm -o "$build_dir/emulated-tls-read-arm" \
    "$project_dir/native-probes/emulated-tls-read.c"
"$cc" $common_flags -mthumb -DPROBE_THUMB=1 \
    -o "$build_dir/emulated-tls-read-thumb" \
    "$project_dir/native-probes/emulated-tls-read.c"
"$cc" $common_flags -o "$build_dir/mprotect-subrange" \
    "$project_dir/native-probes/mprotect-subrange.c"
"$cc" $common_flags -o "$build_dir/http-loopback-server" \
    "$project_dir/native-probes/http-loopback-server.c" -lsocket
"$cc" $common_flags -marm -o "$build_dir/rim-binder-probe" \
    "$project_dir/native-probes/rim-binder-probe.c"
"$cc" $common_flags -o "$build_dir/phase3-probes" \
    "$project_dir/native-probes/phase3-probes.c" -lsocket
"$cc" $common_flags -o "$build_dir/probe_epolld" \
    "$project_dir/native-probes/probe_epolld.c"
"$cc" $common_flags -o "$build_dir/phase3b-probes" \
    "$project_dir/native-probes/phase3b-probes.c"
"$cc" $common_flags -o "$build_dir/phase3c-probes" \
    "$project_dir/native-probes/phase3c-probes.c" -lsocket
"$cc" $common_flags -o "$build_dir/phase3c-facts" \
    "$project_dir/native-probes/phase3c-facts.c" -lsocket
"$cc" $common_flags -o "$build_dir/phase3d-sigio" \
    "$project_dir/native-probes/phase3d-sigio.c" -lsocket
"$cc" $common_flags -o "$build_dir/phase3d-tcp-sigio-leak" \
    "$project_dir/native-probes/phase3d-tcp-sigio-leak.c" -lsocket
"$cc" $common_flags -std=gnu99 -o "$build_dir/phase5-net-probe" \
    "$project_dir/native-probes/phase5-net-probe.c" -lsocket
"$cc" $common_flags -std=gnu99 -o "$build_dir/phase6-pid-probe" \
    "$project_dir/native-probes/phase6-pid-probe.c"
"$cc" $common_flags -std=gnu99 -o "$build_dir/owner-probe" \
    "$project_dir/native-probes/owner-probe.c"
"$cc" $common_flags -std=gnu99 -marm -I"$project_dir/src" \
    -o "$project_dir/build/linuxemu" "$project_dir"/src/*.c -lsocket
"$cc" $common_flags -std=gnu99 -marm -DLINUXEMU_TESTING=1 \
    -I"$project_dir/src" -o "$project_dir/build/linuxemu-loader-test" \
    "$project_dir"/src/*.c -lsocket
"$cc" $common_flags -std=gnu99 -marm \
    -o "$project_dir/build/elf-fixture-tool" \
    "$project_dir/tests/elf-fixture-tool.c"
"$cc" $common_flags -std=gnu99 -marm -I"$project_dir/src" \
    -o "$project_dir/build/guest-pid-test" \
    "$project_dir/tests/guest-pid-test.c" "$project_dir/src/guest_pid.c"
"$cc" $common_flags -std=gnu99 -marm -DGUEST_FUTEX_TESTING=1 \
    -I"$project_dir/src" -o "$project_dir/build/guest-futex-test" \
    "$project_dir/tests/guest-futex-test.c" \
    "$project_dir/src/guest_futex_table.c" \
    "$project_dir/src/linux_diagnostics.c"
"$cc" $common_flags -std=gnu99 -marm -DGUEST_CRED_TESTING=1 \
    -I"$project_dir/src" -o "$project_dir/build/guest-cred-test" \
    "$project_dir/tests/guest-cred-test.c" "$project_dir/src/guest_cred.c"
"$cc" $common_flags -std=gnu99 -marm -DGUEST_OWNER_TESTING=1 \
    -I"$project_dir/src" -o "$project_dir/build/guest-owner-test" \
    "$project_dir/tests/guest-owner-test.c" \
    "$project_dir/src/guest_owner.c" "$project_dir/src/guest_cred.c" \
    "$project_dir/src/linux_diagnostics.c"

mkdir -p "$project_dir/build/guest-tests"
for guest in write-exit unknown-syscall exit-status initial-stack \
    memory-syscalls runtime-exec-syscalls runtime-exec-plain \
    runtime-exec-mixed runtime-exec-reserved exec-argv1 file-syscalls \
    terminal-time-syscalls socket-syscalls unix-rights-backlog \
    fd-path-records wake-eventfd-dup getdents-chunks fd-close-all fd-exhaust \
    network-connect-syscalls entropy-syscalls thread-futex-syscalls \
    thread-lifecycle-stress thread-self-unmap-syscalls \
    futex-contention-stress \
    clone-vfork-syscalls signal-frame-syscalls signal-queue-wait-syscalls \
    android-process-syscalls diagnostics-syscalls diagnostics-fatal \
    diagnostics-abort diagnostics-sigpipe signal-unmapped signal-legacy-action \
    cacheflush-syscalls jit-patch-hazard fd-flags-syscalls \
    file-vector-syscalls fallocate-fcntl-syscalls cred-syscalls \
    large-offset-syscalls statx-syscalls file-owner-syscalls \
    socket-mmsg-syscalls resource-syscalls process-resource-syscalls mremap-syscalls \
    runtime-thumb-map signal-thumb thumb-entry thumb-entry-odd \
    thumb-entry-stripped tls-conditional tcp-keepalive-syscalls madvise-syscalls; do
    "$sdk_root/bin/as" -o "$project_dir/build/guest-tests/$guest.o" \
        "$project_dir/guest-tests/$guest.S"
    "$sdk_root/bin/ld" -T "$project_dir/guest-tests/minimal-arm.ld" \
        -o "$project_dir/build/guest-tests/$guest" \
        "$project_dir/build/guest-tests/$guest.o"
done
# No .symtab, so no mapping symbols: the loader decodes it (Phase 4 part 3).
"$sdk_root/bin/strip" "$project_dir/build/guest-tests/thumb-entry-stripped"
set +x

"$sdk_root/bin/readelf" -h "$build_dir/hello"
"$sdk_root/bin/readelf" -h "$build_dir/bb10-native-baseline"
"$sdk_root/bin/readelf" -h "$build_dir/thread-signal-stress"
"$sdk_root/bin/readelf" -h "$build_dir/instruction-trap-arm"
"$sdk_root/bin/readelf" -h "$build_dir/instruction-trap-thumb"
"$sdk_root/bin/readelf" -h "$build_dir/executable-memory-arm"
"$sdk_root/bin/readelf" -h "$build_dir/executable-memory-thumb"
"$sdk_root/bin/readelf" -h "$build_dir/tls-registers"
"$sdk_root/bin/readelf" -h "$build_dir/tpidrurw-switch"
"$sdk_root/bin/readelf" -h "$build_dir/tpidrurw-cleanup"
"$sdk_root/bin/readelf" -h "$build_dir/emulated-tls-read-arm"
"$sdk_root/bin/readelf" -h "$build_dir/emulated-tls-read-thumb"
"$sdk_root/bin/readelf" -h "$build_dir/mprotect-subrange"
"$sdk_root/bin/readelf" -h "$build_dir/http-loopback-server"
"$sdk_root/bin/readelf" -h "$build_dir/rim-binder-probe"
"$sdk_root/bin/readelf" -h "$build_dir/phase3-probes"
"$sdk_root/bin/readelf" -h "$build_dir/probe_epolld"
"$sdk_root/bin/readelf" -h "$build_dir/phase3b-probes"
"$sdk_root/bin/readelf" -h "$build_dir/phase3c-probes"
"$sdk_root/bin/readelf" -h "$build_dir/phase3c-facts"
"$sdk_root/bin/readelf" -h "$build_dir/phase3d-sigio"
"$sdk_root/bin/readelf" -h "$build_dir/phase5-net-probe"
"$sdk_root/bin/readelf" -h "$build_dir/phase6-pid-probe"
"$sdk_root/bin/readelf" -h "$build_dir/owner-probe"
"$sdk_root/bin/readelf" -h "$project_dir/build/linuxemu"
"$sdk_root/bin/readelf" -h "$project_dir/build/linuxemu-loader-test"
"$sdk_root/bin/readelf" -h "$project_dir/build/elf-fixture-tool"
"$sdk_root/bin/readelf" -h "$project_dir/build/guest-pid-test"
"$sdk_root/bin/readelf" -h "$project_dir/build/guest-futex-test"
"$sdk_root/bin/readelf" -h "$project_dir/build/guest-cred-test"
"$sdk_root/bin/readelf" -h "$project_dir/build/guest-owner-test"
"$sdk_root/bin/readelf" -l "$project_dir/build/guest-tests/write-exit"
