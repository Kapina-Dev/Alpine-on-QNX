#!/bin/sh
# Phase 6 part 2 gate: the device-wide shared futex waiter table under
# kill -9, on the device.  Part of run-full-regression.sh.  Needs
# build/linuxemu and build/guest-futex-test (scripts/build-native-probes.sh)
# and the futex-shared fixture.
#
# 1. Native storm: guest-futex-test storm (8 waiters and 4 wakers on the
#    table itself, one SIGKILLed every 20 ms for 3 s; the table must end
#    empty with no dead slots).
# 2. Guest storm: 6 futex-shared storm roles (3 ping-pong pairs, each pair
#    on one word of a MAP_SHARED file in the rootfs's /tmp; non-private
#    FUTEX_WAIT/FUTEX_WAKE) run under the core for FUTEX_GATE_SECONDS
#    (default 20) while this script SIGKILLs one core, round robin, and
#    restarts it, sleeping 200 ms between kills (about 2 kills a second
#    with the restart's cost, Ruling E).  Then every role is told to stop and must
#    exit 0, the pairs must have made FUTEX_GATE_MIN_ROUNDS rounds (default
#    3000; a core whose wakes don't cross processes manages only one round
#    per 100 ms wait timeout, about 600 in 20 s), and after a drain wake
#    (futex-shared storm-drain, a scan that reclaims killed waiters' slots)
#    guest-futex-test --audit must report 0 slots in use and 0 dead.
# 3. The user's real table, /dev/shmem/linuxemu-futex-<uid>-v1, is the
#    same (absent, or the same ls -ln line and cksum) before and after.
# This gate always names its own futex table (removed on exit), even under
# run-full-regression.sh: the audit counts every slot in the table.
# Prints futex_gate_failures=N.
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
unset LINUXEMU_GUEST_FUTEX_TABLE
guest_pid_table_harness=futex-gate
. "$script_dir/guest-pid-table.sh"
alpine_root=${ALPINE_ROOT:-"$project_dir/test-rootfs"}
linuxemu=${LINUXEMU:-"$project_dir/build/linuxemu"}
futex_test="$project_dir/build/guest-futex-test"
storm_seconds=${FUTEX_GATE_SECONDS:-20}
min_rounds=${FUTEX_GATE_MIN_ROUNDS:-3000}
roles=6
real_table=/dev/shmem/linuxemu-futex-$(id -u)-v1
guest_tmp=/tmp/linuxemu-futex-gate.$$        # inside the guest root
fixture="$guest_tmp/futex-shared"
map="$guest_tmp/storm.map"
scratch="$project_dir/build/futex-gate.$$"
failures=0
role_pids=

fail()
{
    echo "futex-gate: FAILED: $*"
    failures=$((failures + 1))
}

cleanup()
{
    for p in $role_pids; do kill -9 "$p" 2>/dev/null; done
    rm -rf "$scratch" "$alpine_root$guest_tmp"
    guest_pid_table_cleanup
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

[ -x "$linuxemu" ] && [ -x "$futex_test" ] || {
    echo "build/linuxemu or build/guest-futex-test is missing" >&2
    exit 2
}
real_before=$(real_state)
echo "real table before: $real_before"
mkdir -p "$scratch" "$alpine_root$guest_tmp" || exit 2
cp "$project_dir/guest-tests/fixtures/futex-shared-armhf" \
    "$alpine_root$fixture" || exit 2

echo "=== native storm ==="
"$futex_test" storm
status=$?
echo "guest-futex-test storm exit=$status expected=0"
[ "$status" -eq 0 ] || fail "native storm"

echo "=== guest storm (${storm_seconds}s, $roles roles) ==="
# start_role N: role N's core in the background; its QNX pid in role_N.
start_role()
{
    "$linuxemu" --linuxemu-exec "$alpine_root" / "$alpine_root$fixture" \
        "$fixture" storm "$map" "$1" \
        >>"$scratch/role$1.out" 2>>"$scratch/role$1.err" &
    eval "role_$1=$!"
}
role_list()
{
    j=0
    while [ "$j" -lt "$roles" ]; do
        eval "printf '%s ' \$role_$j"
        j=$((j + 1))
    done
}

i=0
while [ "$i" -lt "$roles" ]; do start_role "$i"; i=$((i + 1)); done
role_pids=$(role_list)
kills=0
bad_kills=0
start=$SECONDS        # QNX date has no %s; its sh keeps SECONDS
while [ $((SECONDS - start)) -lt "$storm_seconds" ]; do
    sleep 0.2
    victim=$((kills % roles))
    eval "pid=\$role_$victim"
    kill -9 "$pid" 2>/dev/null
    wait "$pid"
    status=$?
    # 137: killed; anything else: the role ended on its own (a failure).
    if [ "$status" -ne 137 ]; then
        bad_kills=$((bad_kills + 1))
        echo "role $victim (pid $pid) ended with $status before its kill"
    fi
    kills=$((kills + 1))
    start_role "$victim"
    role_pids=$(role_list)
done
echo "storm: kill -9 sent=$kills"
[ "$bad_kills" -eq 0 ] || fail "$bad_kills roles ended on their own"

touch "$alpine_root$map.stop"
i=0
while [ "$i" -lt "$roles" ]; do
    eval "pid=\$role_$i"
    waited=0
    while kill -0 "$pid" 2>/dev/null && [ "$waited" -lt 100 ]; do
        sleep 0.1
        waited=$((waited + 1))
    done
    if kill -0 "$pid" 2>/dev/null; then
        kill -9 "$pid" 2>/dev/null
        wait "$pid"
        fail "role $i did not stop within 10 s"
    else
        wait "$pid"
        status=$?
        [ "$status" -eq 0 ] || fail "role $i exited $status"
    fi
    i=$((i + 1))
done
role_pids=
cat "$scratch"/role*.out
for f in "$scratch"/role*.err; do
    if [ -s "$f" ]; then echo "--- $f"; tail -5 "$f"; fi
done

# Drain and audit.  Retried for a few seconds: QNX can answer kill(pid, 0)
# for a reaped pid for a moment, and such a waiter still reads as live.
audit=
tries=0
while [ "$tries" -lt 10 ]; do
    drain=$("$linuxemu" --linuxemu-exec "$alpine_root" / \
        "$alpine_root$fixture" "$fixture" storm-drain "$map" $((roles / 2)))
    status=$?
    [ "$status" -eq 0 ] || { fail "storm-drain exited $status"; break; }
    audit=$("$futex_test" --audit)
    status=$?
    [ "$status" -eq 0 ] && break
    tries=$((tries + 1))
    sleep 1
done
echo "$drain"
echo "$audit (after $tries retries)"
echo "$audit" | grep -q "^guest_futex_audit used=0 dead=0$" ||
    fail "the table is not empty"
rounds=$(echo "$drain" | sed -n 's/.*rounds=\([0-9]*\).*/\1/p')
echo "storm: rounds=${rounds:-none} expected>=$min_rounds"
[ "${rounds:-0}" -ge "$min_rounds" ] || fail "too few rounds"

echo "=== real table ==="
real_after=$(real_state)
echo "real table after: $real_after"
[ "$real_before" = "$real_after" ] || fail "the real table changed"

echo "futex_gate_failures=$failures"
[ "$failures" -eq 0 ]
