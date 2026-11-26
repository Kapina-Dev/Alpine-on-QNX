#!/bin/sh
# The synthetic /proc and /sys (Phase 5).  Each C fixture runs from inside
# the rootfs, so /proc/self/exe names its guest path.  The Python
# self-inspection test (the part 2 gate) runs with the rootfs's python3; a
# rootfs without one gets the pinned Python APKs that run-python-smoke.sh
# uses, installed as a virtual package and removed again afterwards.
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
alpine_root=${ALPINE_ROOT:-"$project_dir/test-rootfs"}
linuxemu=${LINUXEMU:-"$project_dir/build/linuxemu"}
failures=0

if [ ! -d "$alpine_root/tmp" ]; then
    echo "procfs fixture rootfs missing under $alpine_root" >&2
    exit 2
fi

run_rootfs_fixture()
{
    name=$1
    fixture="$project_dir/guest-tests/fixtures/$name-armhf"
    guest_copy=/tmp/linuxemu-fixture-$name
    echo "=== procfs guest: $name ==="
    cp "$fixture" "$alpine_root$guest_copy"
    "$linuxemu" --linuxemu-exec "$alpine_root" / "$alpine_root$guest_copy" \
        "$guest_copy"
    status=$?
    rm -f "$alpine_root$guest_copy"
    echo "$name exit=$status expected=0"
    if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi
}

run_rootfs_fixture procfs-basic
run_rootfs_fixture procfs-system
run_rootfs_fixture procfs-sysfs
run_rootfs_fixture procfs-self
run_rootfs_fixture procfs-maps
run_rootfs_fixture procfs-fd

python_archive=${PYTHON_APK_ARCHIVE:-"$project_dir/artifacts/python-3.14.7-alpine-3.24-armhf"}
python_virtual=.linuxemu-procfs-python
python_staging="$alpine_root/tmp/linuxemu-procfs-python-apks"
python_world_before="$alpine_root/tmp/linuxemu-procfs-python-world.before"
python_test=/tmp/procfs-python.py
python_installed=0

run_apk()
{
    LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$alpine_root/sbin/apk" "$@"
}

remove_python()
{
    rm -rf "$python_staging"
    rm -f "$alpine_root$python_test"
    if [ "$python_installed" -eq 1 ]; then
        python_installed=0
        run_apk del "$python_virtual" >/dev/null ||
            failures=$((failures + 1))
        if ! cmp -s "$python_world_before" "$alpine_root/etc/apk/world"; then
            echo "procfs python did not restore the Alpine world file" >&2
            failures=$((failures + 1))
        fi
        rm -f "$python_world_before"
    fi
}
trap 'remove_python; exit 1' HUP INT TERM

echo "=== procfs guest: procfs-python ==="
python_status=0
if [ ! -x "$alpine_root/usr/bin/python3" ]; then
    if [ ! -d "$python_archive" ] || [ ! -f "$alpine_root/sbin/apk" ]; then
        echo "procfs-python: no python3 in the rootfs and no $python_archive" >&2
        python_status=2
    else
        cp "$alpine_root/etc/apk/world" "$python_world_before"
        mkdir -p "$python_staging"
        cp "$python_archive"/*.apk "$python_staging"/
        python_installed=1
        (
            cd "$alpine_root" &&
            run_apk add --no-network --no-chown --allow-untrusted \
                --virtual "$python_virtual" \
                tmp/linuxemu-procfs-python-apks/*.apk >/dev/null
        ) || python_status=2
    fi
fi
if [ "$python_status" -eq 0 ]; then
    cp "$project_dir/guest-tests/procfs-python.py" "$alpine_root$python_test"
    PROCFS_PYTHON_MARK="procfs python" "$linuxemu" --linuxemu-exec \
        "$alpine_root" / "$alpine_root/usr/bin/python3" /usr/bin/python3 \
        "$python_test" alpha "beta gamma"
    python_status=$?
fi
remove_python
trap - HUP INT TERM
echo "procfs-python exit=$python_status expected=0"
if [ "$python_status" -ne 0 ]; then failures=$((failures + 1)); fi

echo "linuxemu_procfs_smoke_failures=$failures"
test "$failures" -eq 0
