#!/bin/sh
# The synthetic /proc and /sys (Phase 5).  Each C fixture runs from inside
# the rootfs, so /proc/self/exe names its guest path.  The Python
# self-inspection test (the part 2 gate) runs with the rootfs's python3; a
# rootfs without one gets the pinned Python APKs that run-python-smoke.sh
# uses (checked against docs/python-runtime-apks.sha256), installed as a
# virtual package and removed again afterwards (scripts/pinned-apks.sh,
# shared with run-htop-gate.sh).  The install is refused
# when the rootfs has one of the archive's packages at another version, and
# the installed name-versions must be the same afterwards as before (the
# test rootfs is shared by the other suites).  Without python3 or the
# archive the Python test is SKIPPED, which counts as a failure when
# PROCFS_REQUIRE_PYTHON=1 (as run-full-regression.sh sets it).
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
guest_pid_table_harness=procfs-smoke
. "$script_dir/guest-pid-table.sh"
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
# /proc/net (Phase 5 part 4): structure only here; run-network-smoke.sh
# compares it with the native probe.
run_rootfs_fixture procfs-net
run_rootfs_fixture procfs-sysfs
run_rootfs_fixture procfs-self
run_rootfs_fixture procfs-maps
# procfs-fd opens fd/N of /dev/null and of a pty with O_CREAT: that must
# reach the devices, never create a file under the rootfs's /dev.
dev_before=$(ls -laR "$alpine_root/dev" 2>&1)
run_rootfs_fixture procfs-fd
if [ "$(ls -laR "$alpine_root/dev" 2>&1)" != "$dev_before" ]; then
    echo "procfs-fd: the rootfs's /dev changed (a device open landed in" \
        "the rootfs)" >&2
    ls -laR "$alpine_root/dev" >&2
    failures=$((failures + 1))
fi

# Other processes (Phase 5 part 3).  The default mode checks the /proc
# listing (its parent is this native shell), per-pid owners and live
# bindings against a child it execs.
run_rootfs_fixture procfs-others
# The CPU cost of an htop-like pass over /proc with 20 and then 60 sleeping
# children: at most 250 ms per pass, and linear in the pid count.
run_rootfs_fixture procfs-bench

# One device-wide numbering (Phase 6 part 1): two cores started separately
# list one sleeping guest under the same guest id, and a native QNX sleep
# started here under the same small id (created on first sight).  Each
# core runs a busybox sh script that matches /proc/*/cmdline against the
# two sleeps' marker arguments (passed in, so its own argv never matches).
two_cores_check()
{
    echo "=== procfs: two cores list the same ids ==="
    script=/tmp/linuxemu-procfs-two-cores.sh
    scratch="$project_dir/build/procfs-two-cores.$$"
    mkdir -p "$scratch" || return 1
    cat > "$alpine_root$script" <<'SCRIPT'
for d in /proc/[0-9]*; do
    c=$(tr '\0' ' ' < "$d/cmdline" 2>/dev/null)
    case "$c" in
        "sleep $1 ") echo "guest=${d#/proc/}" ;;
        "sleep $2 ") echo "native=${d#/proc/}" ;;
    esac
done
SCRIPT
    "$linuxemu" --linuxemu-exec "$alpine_root" / "$alpine_root/bin/busybox" \
        sleep 53 > /dev/null 2>&1 &
    guest_sleep=$!
    sleep 59 &
    native_sleep=$!
    two_status=1
    tries=0
    while [ "$tries" -lt 10 ]; do
        "$linuxemu" --linuxemu-exec "$alpine_root" / "$alpine_root/bin/busybox" \
            sh "$script" 53 59 > "$scratch/first" 2> "$scratch/first.err"
        if grep -q '^guest=' "$scratch/first" &&
                grep -q '^native=' "$scratch/first"; then
            break
        fi
        sleep 1
        tries=$((tries + 1))
    done
    "$linuxemu" --linuxemu-exec "$alpine_root" / "$alpine_root/bin/busybox" \
        sh "$script" 53 59 > "$scratch/second" 2> "$scratch/second.err"
    echo "first core:"; cat "$scratch/first"
    echo "second core:"; cat "$scratch/second"
    # stderr is kept apart, so a stray warning can't change the
    # comparison; it is shown when the step fails.
    guest_id=$(sed -n 's/^guest=//p' "$scratch/first")
    native_id=$(sed -n 's/^native=//p' "$scratch/first")
    if [ -z "$guest_id" ] || [ -z "$native_id" ]; then
        echo "two cores: the first core did not list both sleeps" >&2
    elif ! cmp -s "$scratch/first" "$scratch/second"; then
        echo "two cores: the cores list different ids" >&2
    elif [ "$(wc -l < "$scratch/first")" -ne 2 ]; then
        echo "two cores: a sleep is listed more than once" >&2
    elif [ "$guest_id" -lt 2 ] || [ "$guest_id" -gt 32767 ] ||
            [ "$native_id" -lt 2 ] || [ "$native_id" -gt 32767 ]; then
        echo "two cores: an id is outside 2..32767" >&2
    else
        two_status=0
    fi
    if [ "$two_status" -ne 0 ]; then
        echo "first core stderr:"; cat "$scratch/first.err"
        echo "second core stderr:"; cat "$scratch/second.err"
    fi
    kill "$guest_sleep" "$native_sleep" 2>/dev/null
    wait "$guest_sleep" 2>/dev/null
    wait "$native_sleep" 2>/dev/null
    rm -f "$alpine_root$script"
    rm -rf "$scratch"
    return "$two_status"
}
if two_cores_check; then
    echo "procfs two cores ok"
else
    echo "procfs two cores FAILED"
    failures=$((failures + 1))
fi

# A native multi-threaded process's task/ (Phase 6 part 1): its threads
# get table tids when task/ is listed.  phase5-others-probe --hold runs
# natively with three threads besides its main one, one of them named
# linuxemu-internal-signalfd (a helper's name, so not listed): task/ shows
# three.  The listings start once pidin shows the four threads (the probe
# runs its other checks first; a first version that listed at once, while
# those checks ran, never found it).  One core lists its task/ twice, a
# second core once: the tids must be the same every time, 2..32767,
# include the pid (QNX tid 1), and no other tid may be the id of a
# process /proc lists.
native_tids_check()
{
    echo "=== procfs: a native process's task/ ==="
    script=/tmp/linuxemu-procfs-native-tids.sh
    scratch="$project_dir/build/procfs-native-tids.$$"
    mkdir -p "$scratch" || return 1
    cat > "$alpine_root$script" <<'SCRIPT'
# $1 the probe's hold seconds (its marker), $2 how many listings.
n=0
while [ "$n" -lt "$2" ]; do
    for d in /proc/[0-9]*; do
        c=$(tr '\0' ' ' < "$d/cmdline" 2>/dev/null)
        case "$c" in
            *"phase5-others-probe --hold $1 ")
                echo "pid=${d#/proc/}"
                echo "tids=$(ls "$d/task" | sort -n | tr '\n' ' ')" ;;
        esac
    done
    echo "pids=$(ls -d /proc/[0-9]* | sed 's|/proc/||' | sort -n | tr '\n' ' ')"
    n=$((n + 1))
done
SCRIPT
    "$probe" --hold 47 > /dev/null 2>&1 &
    probe_pid=$!
    native_status=1
    tries=0
    while [ "$(pidin -p "$probe_pid" 2>/dev/null |
            awk -v p="$probe_pid" '$1 == p' | wc -l)" -lt 4 ] &&
            [ "$tries" -lt 20 ]; do
        sleep 1
        tries=$((tries + 1))
    done
    "$linuxemu" --linuxemu-exec "$alpine_root" / "$alpine_root/bin/busybox" \
        sh "$script" 47 2 > "$scratch/first" 2> "$scratch/first.err"
    "$linuxemu" --linuxemu-exec "$alpine_root" / "$alpine_root/bin/busybox" \
        sh "$script" 47 1 > "$scratch/second" 2> "$scratch/second.err"
    echo "first core (two listings):"; cat "$scratch/first"
    echo "second core:"; cat "$scratch/second"
    grep -h '^pid=' "$scratch/first" "$scratch/second" | sort -u \
        > "$scratch/pid"
    grep -h '^tids=' "$scratch/first" "$scratch/second" | sort -u \
        > "$scratch/tids"
    pid=$(sed -n 's/^pid=//p' "$scratch/pid")
    tids=$(sed -n 's/^tids=//p' "$scratch/tids")
    listed=$(grep -c '^tids=' "$scratch/first" "$scratch/second" |
        awk -F: '{ n += $2 } END { print n }')
    if [ "$listed" -ne 3 ]; then
        echo "native tids: the probe was not listed three times" >&2
    elif [ "$(wc -l < "$scratch/pid")" -ne 1 ] ||
            [ "$(wc -l < "$scratch/tids")" -ne 1 ]; then
        echo "native tids: the listings differ" >&2
    elif [ "$(echo $tids | wc -w)" -ne 3 ]; then
        echo "native tids: not 3 threads listed" >&2
    elif ! echo " $tids " | grep -q " $pid "; then
        echo "native tids: the pid $pid is not among its tids" >&2
    elif ! echo "$tids" | awk '{ for (i = 1; i <= NF; i++)
                if ($i < 2 || $i > 32767) exit 1 }'; then
        echo "native tids: a tid is outside 2..32767" >&2
    else
        native_status=0
        for t in $tids; do
            [ "$t" = "$pid" ] && continue
            if grep -h '^pids=' "$scratch/first" "$scratch/second" |
                    grep -q -e " $t " -e "=$t "; then
                echo "native tids: tid $t is also a listed process id" >&2
                native_status=1
            fi
        done
    fi
    if [ "$native_status" -ne 0 ]; then
        echo "probe threads (pidin):"; pidin -p "$probe_pid" 2>&1
        echo "first core stderr:"; cat "$scratch/first.err"
        echo "second core stderr:"; cat "$scratch/second.err"
    fi
    kill "$probe_pid" 2>/dev/null
    wait "$probe_pid" 2>/dev/null
    rm -f "$alpine_root$script"
    rm -rf "$scratch"
    return "$native_status"
}

# "names": the fixture names its threads
# and starts the helper threads; phase5-others-probe --threads reads the
# QNX thread names of its pid, which must be exactly the Linux comms and the
# two reserved helper names.  The fixture's stdin is a fifo held open here,
# so it stays alive while the probe reads (it bounds itself at 10 s, since
# BerryCore's timeout never fires).
probe="$project_dir/build/native-probes/phase5-others-probe"
procfs_names_check()
{
    echo "=== procfs guest: procfs-others names ==="
    fixture="$project_dir/guest-tests/fixtures/procfs-others-armhf"
    guest_copy=/tmp/linuxemu-fixture-procfs-others
    scratch="$project_dir/build/procfs-names.$$"
    mkdir -p "$scratch" || return 1
    cp "$fixture" "$alpine_root$guest_copy"
    mkfifo "$scratch/stdin" || return 1
    "$linuxemu" --linuxemu-exec "$alpine_root" / "$alpine_root$guest_copy" \
        "$guest_copy" names < "$scratch/stdin" > "$scratch/out" 2>&1 &
    names_pid=$!
    exec 7> "$scratch/stdin"
    waited=0
    while ! grep -q '^ready' "$scratch/out" 2>/dev/null &&
            [ "$waited" -lt 8 ]; do
        sleep 1
        waited=$((waited + 1))
    done
    # The probe reads QNX threads: the core's QNX pid is the background
    # job's (the fixture's own pid= line is its guest id since Phase 6).
    pid=$names_pid
    if ! grep -q '^ready' "$scratch/out"; then
        echo "procfs-others names: the fixture did not get ready:" >&2
        cat "$scratch/out" >&2
        names_status=1
    else
        "$probe" --threads "$pid" > "$scratch/threads" 2>&1
        sed -n 's/^tid=[0-9]* name=//p' "$scratch/threads" | sort \
            > "$scratch/got"
        printf '%s\n' kid-worker linuxemu-intern \
            linuxemu-internal-signalfd linuxemu-internal-timerfd \
            procfs-main | sort > "$scratch/want"
        if cmp -s "$scratch/got" "$scratch/want"; then
            names_status=0
        else
            echo "procfs-others names: thread names differ" \
                "(< expected, > got):" >&2
            diff "$scratch/want" "$scratch/got" >&2
            cat "$scratch/threads" >&2
            names_status=1
        fi
    fi
    exec 7>&-
    wait "$names_pid"
    fixture_status=$?
    if [ "$names_status" -eq 0 ] && [ "$fixture_status" -ne 0 ]; then
        echo "procfs-others names: the fixture exited $fixture_status" >&2
        names_status=1
    fi
    rm -f "$alpine_root$guest_copy"
    rm -rf "$scratch"
    return "$names_status"
}
if [ ! -x "$probe" ]; then
    echo "procfs-others names: $probe missing (run build-native-probes.sh)" >&2
    failures=$((failures + 1))
elif procfs_names_check; then
    echo "procfs-others names ok"
else
    echo "procfs-others names FAILED"
    failures=$((failures + 1))
fi
if [ ! -x "$probe" ]; then
    failures=$((failures + 1))
elif native_tids_check; then
    echo "procfs native tids ok"
else
    echo "procfs native tids FAILED"
    failures=$((failures + 1))
fi

# The pinned Python APKs go in through scripts/pinned-apks.sh.
. "$script_dir/pinned-apks.sh"
pinned_root=$alpine_root
pinned_linuxemu=$linuxemu
pinned_archive=${PYTHON_APK_ARCHIVE:-"$project_dir/artifacts/python-3.14.7-alpine-3.24-armhf"}
pinned_manifest="$project_dir/docs/python-runtime-apks.sha256"
pinned_prefix=artifacts/python-3.14.7-alpine-3.24-armhf/
pinned_virtual=.linuxemu-procfs-python
pinned_tag=linuxemu-procfs-python
pinned_label=procfs-python
pinned_setup
python_test=/tmp/procfs-python.py

remove_python()
{
    rm -f "$alpine_root$python_test"
    pinned_remove
}

on_exit()
{
    status=$?
    trap - EXIT HUP INT TERM
    remove_python
    guest_pid_table_cleanup
    if [ "$pinned_restore_failed" -eq 1 ] && [ "$status" -eq 0 ]; then
        status=1
    fi
    exit "$status"
}
trap on_exit EXIT
trap 'exit 1' HUP INT TERM

echo "=== procfs guest: procfs-python ==="
python_status=0
if pinned_stale; then
    pinned_stale_help
    python_status=3
elif [ -x "$alpine_root/usr/bin/python3" ]; then
    # A python3 that was already there is used and left in place.
    echo "procfs-python: using the rootfs's own python3"
elif ! pinned_available; then
    echo "procfs-python: SKIPPED (no python3 in rootfs, no archive)"
    if [ "${PROCFS_REQUIRE_PYTHON:-0}" = 1 ]; then
        echo "procfs-python: PROCFS_REQUIRE_PYTHON=1, so the skip fails" >&2
        python_status=2
    else
        python_status=skipped
    fi
elif ! pinned_install; then
    python_status=2
fi
if [ "$python_status" = 0 ]; then
    cp "$project_dir/guest-tests/procfs-python.py" "$alpine_root$python_test"
    PROCFS_PYTHON_MARK="procfs python" "$linuxemu" --linuxemu-exec \
        "$alpine_root" / "$alpine_root/usr/bin/python3" /usr/bin/python3 \
        "$python_test" alpha "beta gamma"
    python_status=$?
fi
remove_python
if [ "$pinned_restore_failed" -eq 1 ]; then failures=$((failures + 1)); fi
if [ "$python_status" = skipped ]; then
    echo "procfs-python skipped"
else
    echo "procfs-python exit=$python_status expected=0"
    if [ "$python_status" -ne 0 ]; then failures=$((failures + 1)); fi
fi

echo "linuxemu_procfs_smoke_failures=$failures"
test "$failures" -eq 0
