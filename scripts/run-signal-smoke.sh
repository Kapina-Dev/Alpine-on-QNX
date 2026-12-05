#!/bin/sh
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
guest_pid_table_harness=signal-smoke
. "$script_dir/guest-pid-table.sh"
trap guest_pid_table_cleanup EXIT
trap 'exit 130' HUP INT TERM
linuxemu="$project_dir/build/linuxemu"
guest="$project_dir/build/guest-tests/signal-frame-syscalls"
queue_guest="$project_dir/build/guest-tests/signal-queue-wait-syscalls"
timeout_command=${TIMEOUT_COMMAND:-timeout}

echo "=== signal guest: frame-mask-return ==="
"$timeout_command" -s 9 10 "$linuxemu" "$guest"
status=$?
echo "signal-frame-syscalls exit=$status expected=0"
test "$status" -eq 0

echo "=== signal guest: realtime-queue-atomic-waits ==="
iteration=1
while test "$iteration" -le 20; do
    "$timeout_command" -s 9 10 "$linuxemu" "$queue_guest"
    status=$?
    echo "signal-queue-wait-syscalls iteration=$iteration exit=$status expected=0"
    test "$status" -eq 0 || exit "$status"
    iteration=$((iteration + 1))
done

echo "=== signal guest: unmapped-signal-actions ==="
"$timeout_command" -s 9 10 "$linuxemu" "$project_dir/build/guest-tests/signal-unmapped"
status=$?
echo "signal-unmapped exit=$status expected=0"
test "$status" -eq 0 || exit "$status"

# The legacy sigaction call (67): Android 6's 32-bit bionic sigaction().
echo "=== signal guest: legacy-sigaction ==="
"$timeout_command" -s 9 10 "$linuxemu" "$project_dir/build/guest-tests/signal-legacy-action"
status=$?
echo "signal-legacy-action exit=$status expected=0"
test "$status" -eq 0 || exit "$status"

# Guest ids in signals, credentials, process groups and sessions (Phase 6
# part 1): a musl fixture, run from inside the rootfs (it binds a socket
# under /tmp and opens a pty).
echo "=== signal guest: pid-signals ==="
alpine_root=${ALPINE_ROOT:-"$project_dir/test-rootfs"}
pid_signals_copy=/tmp/linuxemu-fixture-pid-signals
cp "$project_dir/guest-tests/fixtures/pid-signals-armhf" \
    "$alpine_root$pid_signals_copy" || exit 2
"$linuxemu" --linuxemu-exec "$alpine_root" / \
    "$alpine_root$pid_signals_copy" "$pid_signals_copy"
status=$?
rm -f "$alpine_root$pid_signals_copy"
echo "pid-signals exit=$status expected=0"
test "$status" -eq 0 || exit "$status"
