#!/bin/sh
# The owner store (Phase 6 part 3): stat, chown, creation, removal, the
# hidden store file and access(), as root (guest-tests/owner-store.c),
# plus the native-delete healing check that needs the harness between two
# runs, and the LINUXEMU_GUEST_UID=host opt-out.
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
guest_pid_table_harness=owner-smoke
. "$script_dir/guest-pid-table.sh"
linuxemu=${LINUXEMU:-"$project_dir/build/linuxemu"}
timeout_command=${TIMEOUT_COMMAND:-timeout}
alpine_root=${ALPINE_ROOT:-"$project_dir/test-rootfs"}
fixture_copy=/tmp/linuxemu-fixture-owner-store
output_dir="$project_dir/build/owner-smoke"

cleanup()
{
    rm -rf "$alpine_root$fixture_copy" "$alpine_root/tmp/owner-test" \
        "$alpine_root/tmp/owner-host"
    guest_pid_table_cleanup
}
trap cleanup EXIT
trap 'exit 130' HUP INT TERM

run_fixture()
{
    "$timeout_command" -s 9 90 "$linuxemu" --linuxemu-exec "$alpine_root" / \
        "$alpine_root$fixture_copy" "$fixture_copy" ${1+"$@"}
}

mkdir -p "$output_dir"
cp "$project_dir/guest-tests/fixtures/owner-store-armhf" \
    "$alpine_root$fixture_copy" || exit 2

# The fixture's skip lines: the device keeps setgid on directories and
# setuid/setgid on files (Task 1 probe), so a skip of those checks is a
# failure; a freed inode not seen reused is only worth a warning.
check_skips()
{
    if grep -q 'setgid-dir=unsupported\|suid-bits=unsupported' "$1"; then
        echo "owner-smoke: a mode-bit check was skipped" >&2
        exit 1
    fi
    if grep -q 'reuse=unseen' "$1"; then
        echo "owner-smoke: warning: inode reuse not seen ($(grep -c \
            'reuse=unseen' "$1") checks skipped)"
    fi
}

echo "=== owner guest: owner-store ==="
run_fixture > "$output_dir/main.out"
status=$?
cat "$output_dir/main.out"
echo "owner-store exit=$status expected=0"
test "$status" -eq 0 || exit "$status"
check_skips "$output_dir/main.out"

echo "=== owner guest: native delete heals (phase1, rm, phase2) ==="
run_fixture phase1 > "$output_dir/phase1.out"
status=$?
cat "$output_dir/phase1.out"
echo "phase1 exit=$status expected=0"
test "$status" -eq 0 || exit "$status"
heal_path=$(sed -n 's/^heal \([^ ]*\) .*/\1/p' "$output_dir/phase1.out")
heal_ino=$(sed -n 's/^heal [^ ]* \([0-9]*\)$/\1/p' "$output_dir/phase1.out")
forget_dir=$(sed -n 's/^forget \([^ ]*\) .*/\1/p' "$output_dir/phase1.out")
forget_ino=$(sed -n 's/^forget [^ ]* \([0-9]*\)$/\1/p' "$output_dir/phase1.out")
if [ -z "$heal_path" ] || [ -z "$heal_ino" ] || [ -z "$forget_dir" ] ||
        [ -z "$forget_ino" ]; then
    echo "phase1 output not understood" >&2
    exit 1
fi
# 8b first: native creates next to the file the guest unlinked, until one
# gets its inode (the next create does on this device; a freed inode
# number goes to the next create, so the delete below comes after).
native=-
n=0
while [ "$n" -lt 50 ]; do
    touch "$alpine_root$forget_dir/n$n" || exit 2
    ino=$(ls -i "$alpine_root$forget_dir/n$n" | sed 's/^ *\([0-9]*\).*/\1/')
    if [ "$ino" = "$forget_ino" ]; then
        native=$forget_dir/n$n
        break
    fi
    n=$((n + 1))
done
rm -f "$alpine_root$heal_path" || exit 2
run_fixture phase2 "$heal_ino" "$native" > "$output_dir/phase2.out"
status=$?
cat "$output_dir/phase2.out"
echo "phase2 exit=$status expected=0"
test "$status" -eq 0 || exit "$status"
check_skips "$output_dir/phase2.out"

echo "=== owner guest: LINUXEMU_GUEST_UID=host shows QNX owners ==="
mkdir -p "$alpine_root/tmp/owner-host" || exit 2
# Created by the guest, so no stale entry of a reused inode is left.
"$timeout_command" -s 9 20 "$linuxemu" --linuxemu-exec "$alpine_root" / \
    "$alpine_root/bin/busybox" /bin/busybox touch /tmp/owner-host/f || exit 2
native_uid=$(id -u)
host_uid=$(LINUXEMU_GUEST_UID=host "$timeout_command" -s 9 20 "$linuxemu" \
    --linuxemu-exec "$alpine_root" / "$alpine_root/bin/busybox" \
    /bin/busybox stat -c %u /tmp/owner-host/f)
echo "host stat uid -> $host_uid expected=$native_uid"
test "$host_uid" = "$native_uid" || exit 1
guest_uid=$("$timeout_command" -s 9 20 "$linuxemu" \
    --linuxemu-exec "$alpine_root" / "$alpine_root/bin/busybox" \
    /bin/busybox stat -c %u /tmp/owner-host/f)
echo "guest stat uid -> $guest_uid expected=0"
test "$guest_uid" = 0 || exit 1
echo "owner-smoke=ok"
