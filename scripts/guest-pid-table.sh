# Sourced by every harness that runs a Linuxemu core, after setting
# guest_pid_table_harness to its own short name.  Tests never touch the
# user's real pid table (/dev/shmem/linuxemu-pids-<uid>-v3) or shared
# futex waiter table (/dev/shmem/linuxemu-futex-<uid>-v1): unless a caller
# (run-full-regression.sh, say) already chose them, this run gets its own,
# /linuxemu-pids-test-<harness>-<shell pid> and
# /linuxemu-futex-test-<harness>-<shell pid>, which the cores carry across
# every guest execve.  guest_pid_table_cleanup, called from the harness's
# exit trap, removes them, each only if this harness named it.
guest_pid_table_owned=0
if [ -z "${LINUXEMU_GUEST_PID_TABLE:-}" ]; then
    LINUXEMU_GUEST_PID_TABLE=/linuxemu-pids-test-$guest_pid_table_harness-$$
    guest_pid_table_owned=1
fi
export LINUXEMU_GUEST_PID_TABLE
guest_futex_table_owned=0
if [ -z "${LINUXEMU_GUEST_FUTEX_TABLE:-}" ]; then
    LINUXEMU_GUEST_FUTEX_TABLE=/linuxemu-futex-test-$guest_pid_table_harness-$$
    guest_futex_table_owned=1
fi
export LINUXEMU_GUEST_FUTEX_TABLE

guest_pid_table_cleanup()
{
    if [ "$guest_pid_table_owned" -eq 1 ]; then
        rm -f "/dev/shmem$LINUXEMU_GUEST_PID_TABLE"
    fi
    if [ "$guest_futex_table_owned" -eq 1 ]; then
        rm -f "/dev/shmem$LINUXEMU_GUEST_FUTEX_TABLE"
    fi
}
