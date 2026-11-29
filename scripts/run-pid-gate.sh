#!/bin/sh
# Phase 6 part 1 gate: device-wide guest pids, on the device, with the dev
# core (--linuxemu-exec) against the installed rootfs.  Run by hand, not
# part of run-full-regression.sh.  Needs build/linuxemu and
# build/guest-pid-test (scripts/build-native-probes.sh).
#
# usage: sh scripts/run-pid-gate.sh [STORM_SECONDS]
#
# 1. Two sessions.  Session A, a detached core (nohup, its guest in its
#    own session by busybox setsid), starts `/bin/sleep 300` and writes
#    its guest pid to a pid file.  Session B, an unrelated core started
#    from this shell, runs `ps` and `cat /proc/<pid>/comm` on that pid
#    and sees the sleep under it, then `kill <pid>` ends it: session A's
#    wait reports signal 15 (status 143).
# 2. Storm.  Session A: 3 detached supervisors each rerun a guest
#    `while :; do /bin/true; done` (a fork and an exec per pass) until
#    STORM_SECONDS (default 60) pass.  Session B (this shell) kill -9s
#    random guests of the storm (found by the storm table's name in their
#    QNX environment) for that time.  A mid-storm audit
#    (guest-pid-test --audit NAME --no-sweep) checks that no key has two
#    live ids.  Then, with every storm guest gone, the full audit runs one
#    allocation sweep: no slot left owned by a dead process, no key on two
#    ids.
# 3. The user's real table, /dev/shmem/linuxemu-pids-<uid>-v1, is the same
#    (absent, or the same ls -ln line and cksum) before and after.
# Each part uses its own test table, removed on exit.  Prints
# pid_gate_failures=N.
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
rootfs=${LINUXEMU_ROOTFS:-/accounts/1000/shared/misc/linuxemu/rootfs}
core=${LINUXEMU:-"$project_dir/build/linuxemu"}
audit_tool="$project_dir/build/guest-pid-test"
storm_seconds=${1:-60}
two_table=/linuxemu-pids-test-pid-gate-two-$$
storm_table=/linuxemu-pids-test-pid-gate-storm-$$
real_table=/dev/shmem/linuxemu-pids-$(id -u)-v1
scratch="$project_dir/build/pid-gate.$$"
guest_tmp=/tmp/linuxemu-pid-gate.$$        # inside the guest root
failures=0
supervisors=
session_a=

fail()
{
    echo "pid-gate: FAILED: $*"
    failures=$((failures + 1))
}

# Every process whose QNX environment names the storm table (the storm's
# cores; the supervisors pass it with env only, so they don't match).
storm_pids()
{
    pidin -F "%a %E" 2>/dev/null |
        awk -v m="LINUXEMU_GUEST_PID_TABLE=$storm_table" '
            index($0, m " ") || substr($0, length($0) - length(m) + 1) == m {
                print $1 }'
}

cleanup()
{
    for p in $supervisors $session_a; do kill -9 "$p" 2>/dev/null; done
    for p in $(storm_pids); do kill -9 "$p" 2>/dev/null; done
    rm -f "/dev/shmem$two_table" "/dev/shmem$storm_table"
    rm -rf "$scratch" "$rootfs$guest_tmp"
}
trap cleanup EXIT
trap 'exit 130' HUP INT TERM

real_state()
{
    if [ -e "$real_table" ]; then
        echo "$(ls -ln "$real_table") $(cksum < "$real_table")"
    else
        echo absent
    fi
}

if [ ! -x "$core" ] || [ ! -x "$audit_tool" ] ||
    [ ! -x "$rootfs/bin/busybox" ]; then
    echo "pid-gate: needs $core, $audit_tool and $rootfs" >&2
    exit 2
fi
mkdir -p "$scratch" "$rootfs$guest_tmp" || exit 2
real_before=$(real_state)
echo "real table before: $real_before"

guest()
{
    table=$1
    shift
    env LINUXEMU_GUEST_PID_TABLE="$table" "$core" --linuxemu-exec \
        "$rootfs" / "$rootfs/bin/busybox" ${1+"$@"}
}

echo "=== two sessions ==="
nohup env LINUXEMU_GUEST_PID_TABLE="$two_table" "$core" --linuxemu-exec \
    "$rootfs" / "$rootfs/bin/busybox" /bin/sh -c "
        exec setsid /bin/sh -c '/bin/sleep 300 & echo \$! > $guest_tmp/pid
            wait \$!; echo \$? > $guest_tmp/status'" \
    > "$scratch/session-a.out" 2>&1 &
session_a=$!
waited=0
while [ ! -s "$rootfs$guest_tmp/pid" ] && [ "$waited" -lt 30 ]; do
    sleep 1
    waited=$((waited + 1))
done
pid=$(cat "$rootfs$guest_tmp/pid" 2>/dev/null)
echo "session A: sleep's guest pid=${pid:-none}"
case "$pid" in
    ''|*[!0-9]*) fail "session A wrote no pid"; pid=0 ;;
esac
if [ "$pid" -lt 2 ] || [ "$pid" -ge 32768 ]; then
    fail "pid $pid out of 2..32767"
fi
guest "$two_table" /bin/sh -c "
    ps -o pid,comm,args | awk -v p=$pid '\$1 == p { print \"ps: \" \$0 }'
    printf 'comm: '; cat /proc/$pid/comm
    kill $pid && echo kill=ok" > "$scratch/session-b.out" 2>&1
cat "$scratch/session-b.out"
grep -q "^ps: *$pid sleep .*sleep 300" "$scratch/session-b.out" ||
    fail "session B's ps has no sleep under pid $pid"
grep -qx "comm: sleep" "$scratch/session-b.out" ||
    fail "session B's /proc/$pid/comm is not sleep"
grep -qx "kill=ok" "$scratch/session-b.out" ||
    fail "session B's kill $pid failed"
waited=0
while [ ! -s "$rootfs$guest_tmp/status" ] && [ "$waited" -lt 20 ]; do
    sleep 1
    waited=$((waited + 1))
done
status=$(cat "$rootfs$guest_tmp/status" 2>/dev/null)
echo "session A: sleep ended status=${status:-none} expected=143"
[ "$status" = 143 ] || fail "session A's sleep did not end by SIGTERM"
waited=0
while kill -0 "$session_a" 2>/dev/null && [ "$waited" -lt 20 ]; do
    sleep 1
    waited=$((waited + 1))
done
kill -0 "$session_a" 2>/dev/null && fail "session A still running"
session_a=

echo "=== storm (${storm_seconds}s) ==="
supervise()
{
    while [ "$SECONDS" -lt "$storm_seconds" ]; do
        env LINUXEMU_GUEST_PID_TABLE="$storm_table" "$core" \
            --linuxemu-exec "$rootfs" / "$rootfs/bin/busybox" /bin/sh -c \
            'while :; do /bin/true; done' >/dev/null 2>&1
    done
}
SECONDS=0
for n in 1 2 3; do
    supervise &
    supervisors="$supervisors $!"
done
kills=0
rounds=0
audited=0
while [ "$SECONDS" -lt "$storm_seconds" ]; do
    rounds=$((rounds + 1))
    # 1 to 3 random storm guests per listing (under the storm's load the
    # listing takes seconds).
    list=$(storm_pids)
    for n in $(awk -v n=$((RANDOM % 3 + 1)) \
            'BEGIN { for (i = 0; i < n; ++i) print i }'); do
        set -- $list
        [ "$#" -gt 0 ] || break
        shift $((RANDOM % $#))
        kill -9 "$1" 2>/dev/null && kills=$((kills + 1))
    done
    if [ "$audited" -eq 0 ] && [ "$SECONDS" -ge $((storm_seconds / 2)) ]
    then
        audited=1
        "$audit_tool" --audit "$storm_table" --no-sweep \
            > "$scratch/audit-mid.out" 2>&1
        status=$?
        sed 's/^/mid-storm /' "$scratch/audit-mid.out"
        [ "$status" -eq 0 ] || fail "mid-storm audit exit $status"
    fi
    sleep $((RANDOM % 2))
done
echo "storm: rounds=$rounds kill -9 sent=$kills"
# The supervisors stop once their current guest dies: kill every storm
# guest until neither a supervisor nor a guest is left.
waited=0
while [ "$waited" -lt 30 ]; do
    running=
    for p in $supervisors; do
        kill -0 "$p" 2>/dev/null && running="$running $p"
    done
    guests=$(storm_pids)
    [ -z "$running" ] && [ -z "$guests" ] && break
    for p in $guests; do kill -9 "$p" 2>/dev/null; done
    sleep 1
    waited=$((waited + 1))
done
for p in $supervisors; do
    if kill -0 "$p" 2>/dev/null; then
        fail "storm supervisor $p still running"
    else
        wait "$p" 2>/dev/null
    fi
done
supervisors=
left=$(storm_pids | wc -l | tr -d ' ')
echo "storm: guests left=$left expected=0"
[ "$left" -eq 0 ] || fail "$left storm guests still running"
[ "$kills" -gt 0 ] || fail "the storm killed nothing"
"$audit_tool" --audit "$storm_table" > "$scratch/audit.out" 2>&1
status=$?
cat "$scratch/audit.out"
echo "audit exit=$status expected=0"
[ "$status" -eq 0 ] || fail "audit after the storm exit $status"

echo "=== real table ==="
real_after=$(real_state)
echo "real table after: $real_after"
[ "$real_before" = "$real_after" ] || fail "the real table changed"

echo "pid_gate_failures=$failures"
[ "$failures" -eq 0 ]
