#!/bin/sh
# Guest credentials (Phase 6 part 3): the raw id syscalls, the musl
# drop-root fixture (threads, exec carry, setuid executable), and the
# LINUXEMU_GUEST_UID=host opt-out.
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
guest_pid_table_harness=cred-smoke
. "$script_dir/guest-pid-table.sh"
trap guest_pid_table_cleanup EXIT
trap 'exit 130' HUP INT TERM
linuxemu=${LINUXEMU:-"$project_dir/build/linuxemu"}
timeout_command=${TIMEOUT_COMMAND:-timeout}
alpine_root=${ALPINE_ROOT:-"$project_dir/test-rootfs"}

echo "=== cred guest: cred-syscalls ==="
"$timeout_command" -s 9 20 "$linuxemu" "$project_dir/build/guest-tests/cred-syscalls"
status=$?
echo "cred-syscalls exit=$status expected=0"
test "$status" -eq 0 || exit "$status"

echo "=== cred guest: cred-drop ==="
cred_drop_copy=/tmp/linuxemu-fixture-cred-drop
cp "$project_dir/guest-tests/fixtures/cred-drop-armhf" \
    "$alpine_root$cred_drop_copy" || exit 2
"$linuxemu" --linuxemu-exec "$alpine_root" / \
    "$alpine_root$cred_drop_copy" "$cred_drop_copy"
status=$?
rm -f "$alpine_root$cred_drop_copy" "$alpine_root/tmp/cred-suid" \
    "$alpine_root/tmp/cred-interp" "$alpine_root/tmp/cred-suid-script"
echo "cred-drop exit=$status expected=0"
test "$status" -eq 0 || exit "$status"

echo "=== cred guest: cred-view ==="
cred_view_copy=/tmp/linuxemu-fixture-cred-view
cp "$project_dir/guest-tests/fixtures/cred-view-armhf" \
    "$alpine_root$cred_view_copy" || exit 2
"$timeout_command" -s 9 90 "$linuxemu" --linuxemu-exec "$alpine_root" / \
    "$alpine_root$cred_view_copy" "$cred_view_copy"
status=$?
rm -f "$alpine_root$cred_view_copy"
echo "cred-view exit=$status expected=0"
test "$status" -eq 0 || exit "$status"

echo "=== cred guest: plain id -u is 0 ==="
plain=$("$timeout_command" -s 9 20 "$linuxemu" --linuxemu-exec "$alpine_root" / \
    "$alpine_root/bin/busybox" /bin/busybox id -u)
echo "id -u -> $plain expected=0"
test "$plain" = 0 || exit 1

echo "=== cred guest: LINUXEMU_GUEST_UID=host ==="
native=$(id -u)
host=$(LINUXEMU_GUEST_UID=host "$timeout_command" -s 9 20 "$linuxemu" --linuxemu-exec "$alpine_root" / \
    "$alpine_root/bin/busybox" /bin/busybox id -u)
echo "host id -u -> $host expected=$native"
test "$host" = "$native" || exit 1
echo "cred-smoke=ok"
