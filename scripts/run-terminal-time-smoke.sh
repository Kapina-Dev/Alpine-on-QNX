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

echo "linuxemu_terminal_time_smoke_failures=$failures"
test "$failures" -eq 0
