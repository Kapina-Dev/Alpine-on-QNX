#!/bin/sh
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
guest_pid_table_harness=thread-smoke
. "$script_dir/guest-pid-table.sh"
trap guest_pid_table_cleanup EXIT
trap 'exit 130' HUP INT TERM
linuxemu="$project_dir/build/linuxemu"
guest_dir="$project_dir/build/guest-tests"
alpine_root=${ALPINE_ROOT:-"$project_dir/test-rootfs"}
musl_fixture="$project_dir/guest-tests/fixtures/pthread-smoke-armhf"
timeout_command=${TIMEOUT_COMMAND:-timeout}
failures=0

run_thread_guest()
{
    guest=$1
    limit=$2
    echo "=== thread guest: $guest ==="
    "$timeout_command" -s 9 "$limit" "$linuxemu" "$guest_dir/$guest"
    status=$?
    echo "$guest exit=$status expected=0"
    if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi
}

run_thread_guest thread-futex-syscalls 15
run_thread_guest thread-self-unmap-syscalls 15
run_thread_guest clone-vfork-syscalls 15
run_thread_guest futex-contention-stress 30
run_thread_guest thread-lifecycle-stress 120

# Futexes in shared memory across processes (Phase 6 part 2).  It runs
# from inside the rootfs, so it can exec itself, and maps files in its
# /tmp.
echo "=== thread guest: futex-shared ==="
futex_shared_copy=/tmp/linuxemu-fixture-futex-shared
cp "$project_dir/guest-tests/fixtures/futex-shared-armhf" \
    "$alpine_root$futex_shared_copy"
"$linuxemu" --linuxemu-exec "$alpine_root" / \
    "$alpine_root$futex_shared_copy" "$futex_shared_copy"
status=$?
rm -f "$alpine_root$futex_shared_copy"
echo "futex-shared exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi

# Robust mutexes whose owner thread or process dies (Phase 6 part 2).
# From inside the rootfs: check 14 execs /bin/true.
echo "=== thread guest: futex-robust ==="
futex_robust_copy=/tmp/linuxemu-fixture-futex-robust
cp "$project_dir/guest-tests/fixtures/futex-robust-armhf" \
    "$alpine_root$futex_robust_copy"
"$linuxemu" --linuxemu-exec "$alpine_root" / \
    "$alpine_root$futex_robust_copy" "$futex_robust_copy"
status=$?
rm -f "$alpine_root$futex_robust_copy"
echo "futex-robust exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi

echo "=== thread guest: pthread-smoke-musl ==="
LINUXEMU_ROOT="$alpine_root" "$timeout_command" -s 9 30 \
    "$linuxemu" "$musl_fixture"
status=$?
echo "pthread-smoke-musl exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi

# The device-wide shared futex waiter table (Phase 6 part 2), natively.
# It names its own per-run tables (/linuxemu-futex-test-unit-<pid>-<case>)
# and removes them.
echo "=== native: guest-futex-test ==="
"$project_dir/build/guest-futex-test"
status=$?
echo "guest-futex-test exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi

echo "linuxemu_thread_smoke_failures=$failures"
test "$failures" -eq 0
