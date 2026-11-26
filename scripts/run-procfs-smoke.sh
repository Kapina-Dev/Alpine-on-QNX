#!/bin/sh
# The synthetic /proc and /sys (Phase 5).  Each C fixture runs from inside
# the rootfs, so /proc/self/exe names its guest path.  The Python
# self-inspection test (the part 2 gate) runs with the rootfs's python3; a
# rootfs without one gets the pinned Python APKs that run-python-smoke.sh
# uses (checked against docs/python-runtime-apks.sha256), installed as a
# virtual package and removed again afterwards.  Without python3 or the
# archive the Python test is SKIPPED, which counts as a failure when
# PROCFS_REQUIRE_PYTHON=1 (as run-full-regression.sh sets it).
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
python_manifest="$project_dir/docs/python-runtime-apks.sha256"
python_manifest_prefix=artifacts/python-3.14.7-alpine-3.24-armhf/
python_virtual=.linuxemu-procfs-python
python_staging="$alpine_root/tmp/linuxemu-procfs-python-apks"
python_world_before="$alpine_root/tmp/linuxemu-procfs-python-world.before"
python_test=/tmp/procfs-python.py
python_installed=0
python_restore_failed=0

run_apk()
{
    LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$alpine_root/sbin/apk" "$@"
}

# Idempotent: the EXIT trap runs it again after the normal call, and only
# the first call (python_installed=1) can record a restore failure.
remove_python()
{
    rm -rf "$python_staging"
    rm -f "$alpine_root$python_test"
    if [ "$python_installed" -eq 1 ]; then
        python_installed=0
        if ! run_apk del "$python_virtual" >/dev/null; then
            echo "procfs-python: apk del $python_virtual failed" >&2
            python_restore_failed=1
        fi
        if ! cmp -s "$python_world_before" "$alpine_root/etc/apk/world"; then
            echo "procfs-python: the Alpine world file was not restored" >&2
            python_restore_failed=1
        fi
        rm -f "$python_world_before"
    fi
}

on_exit()
{
    status=$?
    trap - EXIT HUP INT TERM
    remove_python
    if [ "$python_restore_failed" -eq 1 ] && [ "$status" -eq 0 ]; then
        status=1
    fi
    exit "$status"
}
trap on_exit EXIT
trap 'exit 1' HUP INT TERM

# The archive's APKs, checked against the pinned manifest (the check
# run-python-smoke.sh makes), copied into the staging directory.
stage_python_apks()
{
    mkdir -p "$python_staging" || return 1
    sed "s#  $python_manifest_prefix#  #" "$python_manifest" \
        > "$python_staging/manifest" || return 1
    (cd "$python_archive" && sha256sum -c "$python_staging/manifest") ||
        return 1
    for apk_name in $(sed 's/^[0-9a-f]*  //' "$python_staging/manifest"); do
        cp "$python_archive/$apk_name" "$python_staging/" || return 1
    done
    rm -f "$python_staging/manifest"
}

echo "=== procfs guest: procfs-python ==="
python_status=0
python_stale=0
if [ -e "$python_world_before" ]; then
    python_stale=1
elif [ -f "$alpine_root/sbin/apk" ] &&
        run_apk info -e "$python_virtual" >/dev/null 2>&1; then
    python_stale=1
fi
if [ "$python_stale" -eq 1 ]; then
    echo "procfs-python: FAILED: stale procfs Python install from an" \
        "interrupted run; remove it with:" >&2
    echo "  LINUXEMU_ROOT=$alpine_root $linuxemu $alpine_root/sbin/apk" \
        "del $python_virtual; rm -f $python_world_before" >&2
    python_status=3
elif [ -x "$alpine_root/usr/bin/python3" ]; then
    # A python3 that was already there is used and left in place.
    echo "procfs-python: using the rootfs's own python3"
elif [ ! -d "$python_archive" ] || [ ! -f "$python_manifest" ] ||
        [ ! -f "$alpine_root/sbin/apk" ]; then
    echo "procfs-python: SKIPPED (no python3 in rootfs, no archive)"
    if [ "${PROCFS_REQUIRE_PYTHON:-0}" = 1 ]; then
        echo "procfs-python: PROCFS_REQUIRE_PYTHON=1, so the skip fails" >&2
        python_status=2
    else
        python_status=skipped
    fi
elif ! stage_python_apks; then
    echo "procfs-python: the Python APKs failed the manifest check" >&2
    python_status=2
else
    cp "$alpine_root/etc/apk/world" "$python_world_before"
    python_installed=1
    (
        cd "$alpine_root" &&
        run_apk add --no-network --no-chown --allow-untrusted \
            --virtual "$python_virtual" \
            tmp/linuxemu-procfs-python-apks/*.apk >/dev/null
    ) || python_status=2
fi
if [ "$python_status" = 0 ]; then
    cp "$project_dir/guest-tests/procfs-python.py" "$alpine_root$python_test"
    PROCFS_PYTHON_MARK="procfs python" "$linuxemu" --linuxemu-exec \
        "$alpine_root" / "$alpine_root/usr/bin/python3" /usr/bin/python3 \
        "$python_test" alpha "beta gamma"
    python_status=$?
fi
remove_python
if [ "$python_restore_failed" -eq 1 ]; then failures=$((failures + 1)); fi
if [ "$python_status" = skipped ]; then
    echo "procfs-python skipped"
else
    echo "procfs-python exit=$python_status expected=0"
    if [ "$python_status" -ne 0 ]; then failures=$((failures + 1)); fi
fi

echo "linuxemu_procfs_smoke_failures=$failures"
test "$failures" -eq 0
