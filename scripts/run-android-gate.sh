#!/bin/sh
# Phase 4 part 4 Android gate, on the device. Needs build/android-gate.tar
# from scripts/build-android-gate.sh on the laptop (upload it without
# ssh -tt). Unpacks it to build/android-gate-rootfs and runs, with that
# directory as the guest root:
#   /data/android-syscall  static, stripped, Thumb, own entry point;
#   /data/android-gate     dynamic: Android 6.0's /system/bin/linker loads
#                          libc, libm, libutils and their 7 dependencies;
#   /data/android-futex    dynamic (Phase 6 part 2): a futex word in a
#                          MAP_SHARED file shared with a fork child, waited
#                          on and woken without the private flag (bionic's
#                          __futex_wait), then bionic's system() through
#                          /system/bin/sh (exit 4), a handler installed by
#                          bionic's sigaction() (the legacy call 67), and
#                          a nested system() whose sh forks (exit 4).
#   /data/android-cred     dynamic (Phase 6 part 3): as the guest's root,
#                          mkdir and chown /data/app-10001, then a child
#                          drops to uid/gid 10001 as zygote does and checks
#                          what it sees (android_cred=ok).
# Checks: no file refused (undecodable-code), no "CANNOT LINK EXECUTABLE",
# each file's patch sites as the laptop counted them (expected-sites.txt;
# the largest patch-sites line per file: the linker also maps small
# read-only pieces of a file), the static program's output and exit 0.
# The dynamic program must reach main() (android_gate_dynamic=main).
# Phase 4 part 4 accepted a fallback, start-up stopping at liblog's futex
# wait on a 16-bit owner tid; Phase 6 part 1's small guest tids remove it,
# so any other end (a time-out, a crash, an exit) fails, and the traced
# rerun's last calls are printed for the report.  Not part of the full
# regression: the Android files aren't in the repo.
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
guest_pid_table_harness=android-gate
. "$script_dir/guest-pid-table.sh"
trap guest_pid_table_cleanup EXIT
trap 'exit 130' HUP INT TERM
linuxemu=${LINUXEMU:-"$project_dir/build/linuxemu"}
tarball=${ANDROID_GATE_TAR:-"$project_dir/build/android-gate.tar"}
root="$project_dir/build/android-gate-rootfs"
failures=0

if [ ! -f "$tarball" ]; then
    echo "missing $tarball: build it on the laptop with" \
        "scripts/build-android-gate.sh and upload it" >&2
    exit 2
fi
# Unpacked again only when the tarball changed, and then next to the old
# tree, which is removed afterwards.  Removing the tree and unpacking it
# at once gives the new files inodes the old files just freed, and QNX's
# file mmap can then return the old files' pages (FINDINGS, 2026-11-29):
# the decoder, which maps the file, found too few sites and the load or
# the static program failed (both cores).
stamp="$root/.android-gate-tar"
want=$(cksum < "$tarball")
if [ ! -f "$stamp" ] || [ "$(cat "$stamp")" != "$want" ]; then
    rm -rf "$root.new" "$root.old"
    mkdir -p "$root.new" || exit 2
    (cd "$root.new" && tar -xf "$tarball") || exit 2
    echo "$want" > "$root.new/.android-gate-tar"
    if [ -d "$root" ]; then mv "$root" "$root.old" || exit 2; fi
    mv "$root.new" "$root" || exit 2
    rm -rf "$root.old"
fi
work="$project_dir/build/android-gate-work"
rm -rf "$work"
mkdir -p "$work" || exit 2

# run NAME GUEST_PATH [ENV=VALUE...]: output in $work/NAME.{out,err,diag}.
# Its own time limit (BerryCore's timeout never fires): after
# $time_limit seconds the run is killed and its status is 124.
time_limit=${ANDROID_GATE_TIME_LIMIT:-60}
run() {
    name=$1
    program=$2
    shift 2
    env LINUXEMU_VERBOSE=1 LINUXEMU_DIAGNOSTICS="$work/$name.diag" ${1+"$@"} \
        "$linuxemu" --linuxemu-exec "$root" / \
        "$root$program" "$program" >"$work/$name.out" 2>"$work/$name.err" &
    pid=$!
    waited=0
    while kill -0 "$pid" 2>/dev/null && [ "$waited" -lt "$time_limit" ]; do
        sleep 1
        waited=$((waited + 1))
    done
    if kill -0 "$pid" 2>/dev/null; then
        kill -9 "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
        echo "$name: still running after ${time_limit}s; killed" \
            >>"$work/$name.err"
        echo 124 >"$work/$name.status"
    else
        wait "$pid"
        echo $? >"$work/$name.status"
    fi
    touch "$work/$name.diag"
}

# check_common NAME: refusals, link errors, patch sites.
check_common() {
    name=$1
    if grep -q "detail=undecodable-code" "$work/$name.diag" ||
        grep -q "can't be decoded safely" "$work/$name.err" ||
        grep -q "linuxemu load: Exec format error" "$work/$name.err"; then
        # (a refused interpreter fails the load before any diagnostics)
        echo "$name refused=yes expected=no"
        grep "undecodable-code" "$work/$name.diag"
        failures=$((failures + 1))
    else
        echo "$name refused=no expected=no"
    fi
    if grep -q "CANNOT LINK EXECUTABLE" "$work/$name.err" "$work/$name.out"
    then
        echo "$name link=failed expected=ok"
        grep "CANNOT LINK" "$work/$name.err" "$work/$name.out"
        failures=$((failures + 1))
    fi
}

# check_sites NAME FILE...: each FILE (relative to the root) has
# patch-sites lines in NAME's run, and the largest equals the laptop's.
check_sites() {
    name=$1
    shift
    for file in "$@"; do
        ino=$(ls -i "$root/$file" | awk '{print $1}')
        want=$(awk -v f="$file" '$1 == f { print $2 }' \
            "$root/expected-sites.txt")
        got=$(awk -v ino="ino=$ino" '
            $1 == "linuxemu:" && $2 == "patch-sites" && $3 == ino {
                n = $6; sub("sites=", "", n); n += 0
                if (!seen || n > max) max = n; seen = 1 }
            END { print seen ? max : "none" }' "$work/$name.err")
        echo "$name sites $file reported=$got expected=$want"
        if [ "$got" != "$want" ]; then failures=$((failures + 1)); fi
    done
}

echo "=== static stripped Thumb NDK program: raw syscall() ==="
run static /data/android-syscall
status=$(cat "$work/static.status")
echo "static exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi
if grep -qx "android-syscall write" "$work/static.out"; then
    echo "static output=ok"
else
    echo "static output=missing"
    failures=$((failures + 1))
fi
check_common static
check_sites static data/android-syscall

echo "=== dynamic Thumb program through Android's linker ==="
run dynamic /data/android-gate
status=$(cat "$work/dynamic.status")
check_common dynamic
# libdl.so is not in the list: bionic's linker provides it itself and
# never maps the file.
check_sites dynamic system/bin/linker system/lib/libc.so system/lib/libm.so \
    system/lib/libutils.so system/lib/libbacktrace.so \
    system/lib/libcutils.so system/lib/liblog.so system/lib/libc++.so \
    system/lib/libbase.so system/lib/libunwind.so data/android-gate
total=$(awk '$1 == "linuxemu:" && $2 == "patch-sites" {
    n = $6; sub("sites=", "", n); t += n } END { print t + 0 }' \
    "$work/dynamic.err")
echo "dynamic patch-sites total=$total"
if grep -qx "android-gate main" "$work/dynamic.out" &&
    grep -qx "android-gate syscall" "$work/dynamic.out" &&
    [ "$status" -eq 0 ]; then
    echo "dynamic exit=$status main=ran"
    echo "android_gate_dynamic=main"
else
    echo "dynamic exit=$status main=not-reached-or-failed"
    echo "--- dynamic stdout"
    cat "$work/dynamic.out"
    echo "--- dynamic stderr (last 20 lines)"
    tail -20 "$work/dynamic.err"
    echo "--- diagnostics"
    cat "$work/dynamic.diag"
    run trace /data/android-gate LINUXEMU_SYSTRACE=1
    echo "--- traced rerun: exit $(cat "$work/trace.status"), last 20 lines"
    tail -20 "$work/trace.err"
    last_call=$(grep "syscall=" "$work/trace.err" | tail -1 |
        sed 's/.*syscall=\(0x[0-9a-f]*\).*/\1/')
    echo "dynamic stop=unexpected (exit $status, last call $last_call)"
    echo "android_gate_dynamic=failed"
    failures=$((failures + 1))
fi

echo "=== dynamic bionic program: shared futex across fork, system() ==="
run futex /data/android-futex
status=$(cat "$work/futex.status")
check_common futex
# (not system/bin/sh: LINUXEMU_VERBOSE doesn't cross the guest execve, so
# sh's patch-sites lines never print; its exit status 4 shows it ran)
check_sites futex data/android-futex
echo "futex exit=$status expected=0"
if [ "$status" -eq 0 ] && grep -qx "android_futex=ok" "$work/futex.out"; then
    echo "android_futex=ok"
else
    echo "--- futex stdout"
    cat "$work/futex.out"
    echo "--- futex stderr (last 20 lines)"
    tail -20 "$work/futex.err"
    echo "android_futex=failed"
    failures=$((failures + 1))
fi

echo "=== dynamic bionic program: zygote's ids, installd's chown ==="
run cred /data/android-cred
status=$(cat "$work/cred.status")
check_common cred
check_sites cred data/android-cred
echo "cred exit=$status expected=0"
if [ "$status" -eq 0 ] && grep -qx "android_cred=ok" "$work/cred.out"; then
    echo "android_cred=ok"
else
    echo "--- cred stdout"
    cat "$work/cred.out"
    echo "--- cred stderr (last 20 lines)"
    tail -20 "$work/cred.err"
    echo "android_cred=failed"
    failures=$((failures + 1))
fi

echo "android_gate_failures=$failures"
[ "$failures" -eq 0 ]
