#!/bin/sh
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
guest_pid_table_harness=terminal-time-smoke
. "$script_dir/guest-pid-table.sh"
trap guest_pid_table_cleanup EXIT
trap 'exit 130' HUP INT TERM
alpine_root=${ALPINE_ROOT:-"$project_dir/test-rootfs"}
linuxemu="$project_dir/build/linuxemu"
busybox="$alpine_root/bin/busybox"
forkpty_fixture="$project_dir/guest-tests/fixtures/forkpty-smoke-armhf"
failures=0

[ -x "$forkpty_fixture" ] || {
    echo "forkpty fixture is missing: $forkpty_fixture" >&2
    exit 2
}

run_guest()
{
    name=$1
    shift
    echo "=== terminal/time guest: $name ==="
    LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$@"
    status=$?
    echo "$name exit=$status expected=0"
    if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi
}

run_guest syscall-probe "$project_dir/build/guest-tests/terminal-time-syscalls"
run_guest forkpty "$forkpty_fixture"
run_guest pty-ctty "$project_dir/guest-tests/fixtures/pty-ctty-armhf"

epoch=$(LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$busybox" date +%s)
case "$epoch" in
    *[!0-9]*|'') echo "date returned invalid epoch: $epoch" >&2; failures=$((failures + 1));;
    *) if [ "$epoch" -lt 1700000000 ]; then
        echo "date returned implausible epoch: $epoch" >&2
        failures=$((failures + 1))
       fi;;
esac
echo "busybox_epoch=$epoch"

run_guest sleep "$busybox" sleep 0.01

if [ -t 0 ]; then
    terminal_name=$(LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$busybox" tty)
    terminal_status=$?
    echo "guest_terminal=$terminal_name"
    case "$terminal_name" in
        /dev/*) :;;
        *) echo "tty did not resolve the guest terminal name" >&2
           failures=$((failures + 1));;
    esac
    if [ "$terminal_status" -ne 0 ]; then
        echo "tty failed with status $terminal_status" >&2
        failures=$((failures + 1))
    fi
    interactive=$(LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$busybox" \
        sh -i -c 'echo interactive_shell_ok' 2>&1)
    interactive_status=$?
    echo "$interactive"
    if [ "$interactive_status" -ne 0 ] ||
        ! echo "$interactive" | grep -q '^interactive_shell_ok$'; then
        echo "interactive BusyBox shell failed" >&2
        failures=$((failures + 1))
    fi
    before=$(LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$busybox" stty -a 2>&1)
    echo "$before"
    case "$before" in *"speed "*" baud"*) :;;
        *) echo "stty did not report terminal speed" >&2; failures=$((failures + 1));;
    esac
    LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$busybox" stty -echo
    changed=$(LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$busybox" stty -a 2>&1)
    LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$busybox" stty echo
    case "$changed" in *" -echo "*|*" -echo"*) :;;
        *) echo "stty failed to disable echo" >&2; failures=$((failures + 1));;
    esac
else
    echo "terminal round-trip skipped: standard input is not a tty"
fi

# Job control with guest ids (Phase 6 part 1): bash from the installed
# rootfs, driven in a pty by the pty-drive fixture.  The background job's
# pid is a small guest id, and bash's setpgid/tcsetpgrp/kill(-pgrp)/wait4
# on it all work.  A missing bash or fixture is a failure, not a skip
# (LINUXEMU_ROOTFS names another rootfs with /bin/bash).
job_rootfs=${LINUXEMU_ROOTFS:-/accounts/1000/shared/misc/linuxemu/rootfs}
pty_drive_fixture="$project_dir/guest-tests/fixtures/pty-drive-armhf"
if [ -x "$job_rootfs/bin/bash" ] && [ -x "$pty_drive_fixture" ]; then
    echo "=== terminal/time guest: bash-job-control ==="
    job_output="$project_dir/build/terminal-job-control.$$.out"
    job_drive=/tmp/linuxemu-pty-drive-$$
    cp "$pty_drive_fixture" "$job_rootfs$job_drive"
    printf '%s\n' 'sleep 100 &' 'echo pid=$!' 'jobs -l' 'kill -STOP %1' \
        'jobs' 'bg' 'jobs' 'kill %1' 'wait' \
        'kill -0 $! 2>/dev/null; echo job_gone=$?' 'echo job_control_done' \
        'exit' |
        env TERM=dumb PS1='$ ' HOME=/tmp "$linuxemu" --linuxemu-exec \
        "$job_rootfs" / "$job_rootfs$job_drive" "$job_drive" \
        /bin/bash --norc --noprofile -i > "$job_output" 2>&1
    job_status=$?
    rm -f "$job_rootfs$job_drive"
    cat "$job_output"
    echo "bash-job-control exit=$job_status expected=0"
    if [ "$job_status" -ne 0 ]; then failures=$((failures + 1)); fi
    job_pid=$(sed -n 's/^pid=\([0-9][0-9]*\).*/\1/p' "$job_output" | head -n 1)
    case "$job_pid" in
        ''|*[!0-9]*) echo "bash-job-control: no pid line" >&2
            failures=$((failures + 1)); job_pid=0;;
        *) if [ "$job_pid" -lt 2 ] || [ "$job_pid" -gt 32767 ]; then
            echo "bash-job-control: pid $job_pid is not a small id" >&2
            failures=$((failures + 1))
           fi;;
    esac
    # Expected text (bash 5): jobs -l, then the stop, bg, and the job gone
    # after kill and wait (whether bash prints its "Terminated" notice
    # depends on when it reaps, so it isn't pinned).  A pty gives CRLF
    # line ends, so no grep -x.
    for pattern in "^\[1\]+ *$job_pid Running *sleep 100 &" \
            '^\[1\]+ *Stopped *sleep 100' '^\[1\]+ sleep 100 &' \
            '^job_gone=1' '^job_control_done'; do
        if ! grep -q "$pattern" "$job_output"; then
            echo "bash-job-control missing expected output: $pattern" >&2
            failures=$((failures + 1))
        fi
    done
    rm -f "$job_output"
else
    echo "bash-job-control FAILED: needs $job_rootfs/bin/bash (set LINUXEMU_ROOTFS) and $pty_drive_fixture" >&2
    failures=$((failures + 1))
fi

echo "linuxemu_terminal_time_smoke_failures=$failures"
test "$failures" -eq 0
