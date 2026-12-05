#!/bin/sh
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
guest_pid_table_harness=process-smoke
. "$script_dir/guest-pid-table.sh"
alpine_root=${ALPINE_ROOT:-"$project_dir/test-rootfs"}
linuxemu="$project_dir/build/linuxemu"
busybox="$alpine_root/bin/busybox"
timeout_command=${TIMEOUT_COMMAND:-timeout}
output_dir="$project_dir/build/process-smoke"
failures=0

if [ ! -f "$busybox" ]; then
    echo "process fixture missing under $alpine_root" >&2
    exit 2
fi
mkdir -p "$output_dir"
guest_shebang="/tmp/linuxemu-shebang-smoke-$$"
host_shebang="$alpine_root$guest_shebang"
printf '%s\n' '#!/bin/sh' 'echo phase6_shebang_ok' >"$host_shebang"
chmod 755 "$host_shebang"
# The native pid-table test makes its own tables under this prefix.
pid_table_prefix=/linuxemu-pids-test-process-smoke-$$
trap 'rm -f "$host_shebang" /dev/shmem$pid_table_prefix-*; \
    guest_pid_table_cleanup' EXIT HUP INT TERM

run_shell()
{
    name=$1
    expected=$2
    command=$3
    output="$output_dir/$name.out"
    echo "=== process guest: $name ==="
    LINUXEMU_ROOT="$alpine_root" "$timeout_command" -s 9 10 \
        "$linuxemu" "$busybox" sh -c "$command" > "$output" 2>&1
    status=$?
    cat "$output"
    echo "$name exit=$status expected=$expected"
    if [ "$status" -ne "$expected" ]; then failures=$((failures + 1)); fi
}

require_line()
{
    name=$1
    pattern=$2
    if ! grep -q "$pattern" "$output_dir/$name.out"; then
        echo "$name missing expected output: $pattern" >&2
        failures=$((failures + 1))
    fi
}

run_shell pipeline 0 'printf phase3_pipeline | /bin/cat'
require_line pipeline '^phase3_pipeline$'
run_shell multipipe 0 'printf multi_stage | /bin/cat | /bin/cat'
require_line multipipe '^multi_stage$'
run_shell cwd-exec 0 'cd /etc && /bin/pwd && /bin/cat alpine-release'
require_line cwd-exec '^/etc$'
require_line cwd-exec '^3[.]24[.]2$'
run_shell child-status 0 '/bin/false; echo child_status=$?'
require_line child-status '^child_status=1$'
run_shell subshell-status 0 '(exit 23); echo subshell_status=$?'
require_line subshell-status '^subshell_status=23$'
run_shell exec-failure 0 '/does-not-exist; echo exec_status=$?'
require_line exec-failure '^exec_status=127$'
run_shell background-wait 0 '/bin/true & wait; echo wait_status=$?'
require_line background-wait '^wait_status=0$'
run_shell environment 0 \
    'FOO=phase3 /usr/bin/env | /bin/grep -E "^(FOO|LINUXEMU_ROOT|LD_LIBRARY_PATH)="'
require_line environment '^FOO=phase3$'
if grep -q '^LINUXEMU_ROOT=\|^LD_LIBRARY_PATH=' \
        "$output_dir/environment.out"; then
    echo "environment exposed a host-only variable" >&2
    failures=$((failures + 1))
fi
run_shell shebang-exec 0 "$guest_shebang"
require_line shebang-exec '^phase6_shebang_ok$'
run_shell shell-exit 37 'exit 37'

# C guest fixtures that exec themselves run from inside the rootfs, so
# their own path resolves after exec.
run_rootfs_fixture()
{
    name=$1
    fixture="$project_dir/guest-tests/fixtures/$name-armhf"
    guest_copy=/tmp/linuxemu-fixture-$name
    echo "=== process guest: $name ==="
    cp "$fixture" "$alpine_root$guest_copy"
    "$linuxemu" --linuxemu-exec "$alpine_root" / "$alpine_root$guest_copy" \
        "$guest_copy"
    status=$?
    rm -f "$alpine_root$guest_copy"
    echo "$name exit=$status expected=0"
    if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi
}

run_rootfs_fixture fork-fd-churn
run_rootfs_fixture fd-exec-carry
run_rootfs_fixture fd-stress
run_rootfs_fixture dup3-race
run_rootfs_fixture prctl-exec
run_rootfs_fixture vfork-wait

# Guest pids from the device-wide table (Phase 6 part 1).  Check 15 has a
# host side: the guest's /dev/shmem is inside the rootfs, so only here can
# we see that the user's real table was left alone, even by the image that
# "env -i" started with an empty environment.
real_pid_table=/dev/shmem/linuxemu-pids-$(id -u)-v3
pid_table_state()
{
    if [ -e "$real_pid_table" ]; then ls -ln "$real_pid_table"
    else echo absent; fi
}
real_table_before=$(pid_table_state)
run_rootfs_fixture pid-virtual
real_table_after=$(pid_table_state)
if [ "$real_table_before" != "$real_table_after" ]; then
    echo "pid-virtual: the real pid table changed:" >&2
    echo "  before: $real_table_before" >&2
    echo "  after:  $real_table_after" >&2
    failures=$((failures + 1))
fi

# pipe2, dup3 and accept4 flag cases.  pipe2(O_DIRECT) must also leave a
# pipe2-packet line in the diagnostics report.
echo "=== process guest: fd-flags-syscalls ==="
flags_report="$output_dir/fd-flags.diag"
rm -f "$flags_report"
LINUXEMU_DIAGNOSTICS="$flags_report" "$linuxemu" \
    "$project_dir/build/guest-tests/fd-flags-syscalls"
status=$?
echo "fd-flags-syscalls exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi
if ! grep -q 'detail=pipe2-packet' "$flags_report" 2>/dev/null; then
    echo "fd-flags-syscalls: diagnostics report lacks detail=pipe2-packet" >&2
    failures=$((failures + 1))
fi

# The device-wide pid table (Phase 6 part 1), natively.
echo "=== native: guest-pid-test ==="
"$project_dir/build/guest-pid-test" --prefix "$pid_table_prefix" \
    > "$output_dir/guest-pid-test.out" 2>&1
status=$?
cat "$output_dir/guest-pid-test.out"
echo "guest-pid-test exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi

echo "linuxemu_process_smoke_failures=$failures"
test "$failures" -eq 0
