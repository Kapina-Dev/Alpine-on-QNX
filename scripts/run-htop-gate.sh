#!/bin/sh
# Phase 5 part 3 gate: htop, procps, busybox and fastfetch from the
# installed rootfs, run by the dev core with --linuxemu-exec.  Run by hand
# on the device, not part of run-full-regression.sh.  Open Term49 first:
# its rows (Term49 and its mksh) are checked when they are running.
#
# usage: sh scripts/run-htop-gate.sh [--systrace]
#
# 1. procps-ng is installed from the pinned archive
#    (docs/procps-runtime-apks.sha256) as the virtual package
#    .linuxemu-procps-gate, and removed on exit; the world file, every
#    installed name-version and the busybox links procps-ng shadows must be
#    what they were (scripts/pinned-apks.sh).
# 2. htop runs in a detached 120x40 tmux session next to a guest busy loop,
#    captured at 5 s and 65 s.  Checks: one CPU meter per CPU; the loop's
#    CPU meter >= 70%, and at 65 s within 10 points of its row's CPU% (not
#    a fixed 90%: see check_pane); Mem[ used within 5% of procps free -m; rows for
#    htop, the busy sh, sshd, and Term49/mksh when running; htop's row
#    under the guest pid its sh wrote; every USER is
#    this user; htop's QNX fd count the same at both times; htop's
#    utime+stime grows by at most 12 s; htop alive at 65 s.
#    Rows show guest pids (Phase 6 part 1), so the busy sh's row is found
#    by its command and htop's QNX pid (for pidin, the probe and kill) by
#    its core's QNX arguments.
# 3. fastfetch --pipe --show-errors -l none (before the install), then
#    procps ps aux, top -bn1, free, uptime, busybox ps and top -bn1 are
#    printed (read by hand for the docs).
#
# --systrace runs htop with LINUXEMU_SYSTRACE=1 (stderr to a file) for the
# capture window and prints the path syscalls that failed with ENOENT or
# EACCES, as syscall/result lines.
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
guest_pid_table_harness=htop-gate
. "$script_dir/guest-pid-table.sh"
rootfs=${LINUXEMU_ROOTFS:-/accounts/1000/shared/misc/linuxemu/rootfs}
core=${LINUXEMU:-"$project_dir/build/linuxemu"}
self_probe="$project_dir/build/native-probes/phase5-self-probe"
systrace=0
if [ "${1-}" = --systrace ]; then systrace=1; fi

scratch="$project_dir/build/htop-gate.$$"
sock=/tmp/linuxemu-htop-gate.sock
pidfile=/tmp/htop.pid
home=/tmp/linuxemu-htop-gate-home
trace=/tmp/linuxemu-htop-gate.trace
failures=0
busy_pid=
tmux_started=0

if [ ! -x "$rootfs/usr/bin/htop" ] || [ ! -x "$rootfs/usr/bin/tmux" ]; then
    echo "htop-gate: htop or tmux missing from $rootfs" >&2
    exit 2
fi
if [ ! -x "$self_probe" ]; then
    echo "htop-gate: $self_probe missing (run build-native-probes.sh)" >&2
    exit 2
fi
mkdir -p "$scratch" || exit 2

guest()
{
    TERM=xterm-256color HOME=$home "$core" --linuxemu-exec "$rootfs" / \
        ${1+"$@"}
}
tmux_cmd()
{
    guest "$rootfs/usr/bin/tmux" /usr/bin/tmux -S "$sock" ${1+"$@"}
}
fail()
{
    echo "htop-gate: FAILED: $*"
    failures=$((failures + 1))
}

. "$script_dir/pinned-apks.sh"
pinned_root=$rootfs
pinned_linuxemu=$core
pinned_archive=${PROCPS_APK_ARCHIVE:-"$project_dir/artifacts/procps-ng-4.0.6-alpine-3.24-armhf"}
pinned_manifest="$project_dir/docs/procps-runtime-apks.sha256"
pinned_prefix=artifacts/procps-ng-4.0.6-alpine-3.24-armhf/
pinned_virtual=.linuxemu-procps-gate
pinned_tag=linuxemu-procps-gate
pinned_label=htop-gate
pinned_setup

# procps-ng's commands (this list is its file list) replace busybox links
# of the same names.  apk del runs busybox's trigger, which normally puts
# them back; the gate does not rely on that: they are recorded before,
# any missing one is recreated after, and the result must match.  The
# record lives in the rootfs's /tmp next to the world copy, so a gate
# killed hard (kill -9, power loss) leaves it behind: the next run then
# refuses, as for the world copy, and prints the commands that put the
# links back.
shadowed="bin/hugetop bin/pidof bin/pidwait bin/ps bin/slabtop bin/tload
bin/vmstat bin/w bin/watch sbin/sysctl usr/bin/free usr/bin/pgrep
usr/bin/pkill usr/bin/pmap usr/bin/pwdx usr/bin/top usr/bin/uptime"
links_before="$rootfs/tmp/$pinned_tag-links.before"
links_recorded=0
record_links()
{
    for l in $shadowed; do
        if [ -L "$rootfs/$l" ]; then
            echo "$l $(readlink "$rootfs/$l")"
        elif [ -e "$rootfs/$l" ]; then
            echo "$l file"
        else
            echo "$l none"
        fi
    done
}
restore_links()
{
    record_links > "$scratch/links.after"
    while read -r l target; do
        if [ "$target" != none ] && [ "$target" != file ] &&
                [ ! -e "$rootfs/$l" ] && [ ! -L "$rootfs/$l" ]; then
            ln -s "$target" "$rootfs/$l"
        fi
    done < "$links_before"
    record_links > "$scratch/links.after"
    if cmp -s "$links_before" "$scratch/links.after"; then
        rm -f "$links_before"
    else
        # The record stays, so the next run refuses until it is fixed.
        echo "htop-gate: the shadowed busybox links differ" \
            "(< before, > after):" >&2
        diff "$links_before" "$scratch/links.after" >&2
        pinned_restore_failed=1
    fi
}

# The pinned-apks help plus the links: run after the apk del.
stale_help()
{
    pinned_stale_help
    if [ -f "$links_before" ]; then
        echo "  then put back any busybox link procps-ng replaced that" \
            "busybox's trigger did not:" >&2
        while read -r l target; do
            if [ "$target" != none ] && [ "$target" != file ]; then
                # -L too: the links point at the guest's /bin/busybox, so
                # on the host they dangle and -e alone is false.
                echo "  [ -L $rootfs/$l ] || [ -e $rootfs/$l ] ||" \
                    "ln -s $target $rootfs/$l" >&2
            fi
        done < "$links_before"
        echo "  rm -f $links_before" >&2
    fi
}

cleanup()
{
    if [ "$tmux_started" -eq 1 ]; then
        tmux_cmd kill-server >/dev/null 2>&1
        tmux_started=0
    fi
    if [ -n "$busy_pid" ]; then
        kill "$busy_pid" 2>/dev/null
        wait "$busy_pid" 2>/dev/null
        busy_pid=
    fi
    rm -rf "$rootfs$home" "$rootfs$pidfile" "$rootfs$sock" "$rootfs$trace"
    was_installed=$pinned_installed
    pinned_remove
    if [ "$was_installed" -eq 1 ]; then
        restore_links
    elif [ "$links_recorded" -eq 1 ]; then
        # The install failed before apk add: nothing was replaced.
        rm -f "$links_before"
    fi
}
on_exit()
{
    status=$?
    trap - EXIT HUP INT TERM
    cleanup
    if [ "$pinned_restore_failed" -eq 1 ]; then
        echo "htop-gate: FAILED: the rootfs was not restored" >&2
        status=1
    fi
    rm -rf "$scratch"
    guest_pid_table_cleanup
    exit "$status"
}
trap on_exit EXIT
trap 'exit 1' HUP INT TERM

if pinned_stale || [ -e "$links_before" ]; then
    stale_help
    exit 3
fi
if ! pinned_available; then
    echo "htop-gate: the procps archive or manifest is missing" >&2
    exit 2
fi
# fastfetch first, so its Packages line counts the rootfs's own packages.
echo "=== fastfetch --pipe --show-errors -l none ==="
guest "$rootfs/usr/bin/fastfetch" fastfetch --pipe --show-errors -l none

links_recorded=1
record_links > "$links_before" || exit 2
if ! pinned_install; then
    echo "htop-gate: FAILED: procps-ng install" >&2
    exit 2
fi
echo "htop-gate: procps-ng installed as $pinned_virtual"

ncpu=$(pidin info 2>/dev/null | grep -c '^Processor')
if [ -z "$ncpu" ] || [ "$ncpu" -lt 1 ]; then
    fail "pidin info gave no Processor lines (ncpu='$ncpu')"
    exit 1
fi
uid=$(id -u)
user=$(id -un 2>/dev/null || echo "$uid")
term49=0
mksh=0
if pidin -F '%N' 2>/dev/null | grep -q 'Term49'; then term49=1; fi
if pidin -F '%N' 2>/dev/null | grep -q 'mksh'; then mksh=1; fi
echo "htop-gate: ncpu=$ncpu uid=$uid term49=$term49 mksh=$mksh" \
    "systrace=$systrace"

# The busy loop: a guest sh pinning one CPU.  QNX moves an unpinned
# thread between CPUs, so no single meter would show it (measured: the
# loop at 100% and 82% of a CPU in htop's rows while the busiest meter
# showed 87% and 78%); on -C runs it on the last CPU.  Started without the
# guest function, so $! is the core itself and not a subshell.
TERM=xterm-256color HOME=$home on -C $((ncpu - 1)) "$core" --linuxemu-exec \
    "$rootfs" / "$rootfs/bin/busybox" sh -c 'while :; do :; done' &
busy_pid=$!
mkdir -p "$rootfs$home" || exit 2
rm -f "$rootfs$pidfile"
if [ "$systrace" -eq 1 ]; then
    htop_cmd="echo \$\$ >$pidfile; LINUXEMU_SYSTRACE=1 exec htop 2>$trace"
else
    htop_cmd="echo \$\$ >$pidfile; exec htop"
fi
if ! tmux_cmd new-session -d -x 120 -y 40 "sh -c '$htop_cmd'"; then
    fail "tmux new-session"
    exit 1
fi
tmux_started=1
# QNX date has no %s: count with the shell's SECONDS.
started=$SECONDS

# One sample at $1 seconds after the start: the pane, free -m, htop's fds
# and CPU time.
sample()
{
    tag=$1
    while [ $((SECONDS - started)) -lt "$tag" ]; do sleep 1; done
    tmux_cmd capture-pane -p > "$scratch/pane.$tag"
    guest "$rootfs/usr/bin/free" free -m > "$scratch/free.$tag" 2>&1
    # htop holds a few /proc files open while it refreshes, so a single
    # pidin can land inside a refresh: keep the sample with the fewest fds
    # of five, 0.3 s apart.  An attempt counts only with pidin's header
    # and at least 3 more lines (the process line, fds, the final line), so
    # an error message never wins.
    : > "$scratch/fds.$tag"
    for i in 1 2 3 4 5; do
        pidin -p "$htop_pid" fds > "$scratch/fds.try" 2>&1
        try_lines=$(grep -c . "$scratch/fds.try")
        if head -n 1 "$scratch/fds.try" | grep -q 'pid name' &&
                [ "$try_lines" -ge 4 ] &&
                { [ ! -s "$scratch/fds.$tag" ] ||
                  [ "$try_lines" -lt "$(grep -c . "$scratch/fds.$tag")" ]; }
        then
            cp "$scratch/fds.try" "$scratch/fds.$tag"
        fi
        sleep 0.3
    done
    "$self_probe" "$htop_pid" > "$scratch/probe.$tag" 2>&1
    if kill -0 "$htop_pid" 2>/dev/null; then
        echo yes > "$scratch/alive.$tag"
    else
        echo no > "$scratch/alive.$tag"
    fi
}

waited=0
while [ ! -s "$rootfs$pidfile" ] && [ "$waited" -lt 5 ]; do
    sleep 1
    waited=$((waited + 1))
done
htop_guest_pid=$(cat "$rootfs$pidfile" 2>/dev/null)
if [ -z "$htop_guest_pid" ]; then
    fail "htop did not write $pidfile"
    exit 1
fi
# The guest wrote its guest pid; pidin and the probe need the QNX pid: the
# core whose QNX arguments are the exec form for this rootfs's htop.
htop_pid=
waited=0
while [ -z "$htop_pid" ] && [ "$waited" -lt 5 ]; do
    htop_pid=$(pidin -F '%a %A' 2>/dev/null | awk -v e="$rootfs/usr/bin/htop" \
        '$2 ~ /linuxemu/ && $3 == "--linuxemu-exec" && $6 == e { print $1 }')
    [ -n "$htop_pid" ] || { sleep 1; waited=$((waited + 1)); }
done
if [ -z "$htop_pid" ] || [ "$(echo "$htop_pid" | wc -l)" -ne 1 ]; then
    fail "htop's QNX pid not found (got '$htop_pid')"
    exit 1
fi
echo "htop-gate: htop pid=$htop_pid guest pid=$htop_guest_pid" \
    "busy QNX pid=$busy_pid"
sample 5
sample 65

check_pane()
{
    tag=$1
    pane="$scratch/pane.$tag"
    echo "--- htop at ${tag}s ---"
    cat "$pane"
    echo "--- free -m at ${tag}s ---"
    cat "$scratch/free.$tag"

    # CPU meters: "N[|||   12.3%]", any number per line.
    meters=$(awk '{
            line = $0
            while (match(line, /[0-9]+\[[^]]*[0-9.]+%\]/)) {
                m = substr(line, RSTART, RLENGTH)
                n = m; sub(/\[.*/, "", n)
                p = m; sub(/%\]$/, "", p); sub(/.*[^0-9.]/, "", p)
                print n, p
                line = substr(line, RSTART + RLENGTH)
            }
        }' "$pane")
    got=$(echo "$meters" | awk '{print $1}' | sort -n | tr '\n' ' ')
    want=$(awk -v n="$ncpu" 'BEGIN { for (i = 0; i < n; i++) printf "%d ", i }')
    if [ "$got" != "$want" ]; then
        fail "${tag}s: CPU meters '$got', expected '$want'"
    fi
    top=$(echo "$meters" | awk 'BEGIN { m = -1 } $2 > m { m = $2 } END { print m }')
    echo "htop-gate: ${tag}s meters: $got busiest=$top%"

    # Mem[ used against free -m used.
    htop_mem=$(sed -n 's/.*Mem\[.*[^0-9.]\([0-9.][0-9.]*\)\([KMGT]\)\/[0-9.]*[KMGT]\].*/\1 \2/p' "$pane" |
        awk '{ f = 1; if ($2 == "K") f = 1 / 1024; if ($2 == "G") f = 1024
            if ($2 == "T") f = 1048576; printf "%.1f\n", $1 * f }')
    free_used=$(awk '$1 == "Mem:" { print $3 }' "$scratch/free.$tag")
    echo "htop-gate: ${tag}s Mem used htop=${htop_mem}M free=${free_used}M"
    if [ -z "$htop_mem" ] || [ -z "$free_used" ] ||
            ! awk -v a="$htop_mem" -v b="$free_used" \
                'BEGIN { d = a - b; if (d < 0) d = -d; exit !(d <= b * 0.05) }'
    then
        fail "${tag}s: Mem[ used ${htop_mem}M not within 5% of free" \
            "${free_used}M"
    fi

    # Process rows: the lines between the header and the function keys.
    awk '/ PID USER / { on = 1; next } /^F1Help/ { on = 0 } on && NF' \
        "$pane" > "$scratch/rows.$tag"
    awk '{ c = ""; for (i = 12; i <= NF; i++) c = c (i > 12 ? " " : "") $i
           print c }' "$scratch/rows.$tag" > "$scratch/cmds.$tag"

    # The busy CPU's meter must track the loop: >= 70% in both captures,
    # and at 65 s (steady state) within 10 points of the busy sh's own
    # CPU% in the same capture (column 9).  Not a fixed ~100%: with htop
    # running QNX gives a pinned busy loop only ~85% of its core, native
    # and guest alike (20 s of utime+stime: native sh 84.3%, guest 85.6%;
    # native without htop 94.2%), so a fixed 90% would need data that
    # isn't there.  At 5 s the start-up work of tmux, htop and their cores
    # also runs on that CPU and lifts the meter 4-16 points above the
    # loop's row (meter/row at 5 s: 72.1/59.1, 73.6/69.8, 74.5/58.8,
    # 71.7/60.6; at 65 s: 83.6/82.2, 84.0/83.6, 84.3/78.2, 85.1/84.3,
    # 84.4/84.8), so the two-sided check applies at 65 s only.
    busy_cpu=$(awk '$12 == "sh" && $13 == "-c" && $14 == "while" { print $9 }' \
        "$scratch/rows.$tag")
    pinned=$(echo "$meters" | awk -v c=$((ncpu - 1)) '$1 == c { print $2 }')
    echo "htop-gate: ${tag}s CPU $((ncpu - 1)) meter=$pinned%" \
        "busy sh row=$busy_cpu%"
    if [ -z "$busy_cpu" ] || [ -z "$pinned" ] ||
            ! awk -v a="$pinned" -v b="$busy_cpu" -v t="$tag" \
                'BEGIN { d = a - b; if (d < 0) d = -d
                         exit !(a >= 70 && (t < 65 || d <= 10)) }'
    then
        fail "${tag}s: CPU $((ncpu - 1)) meter $pinned% is below 70% or" \
            "(at 65 s) more than 10 points from the busy sh's $busy_cpu%"
    fi
    grep -q '^htop' "$scratch/cmds.$tag" || fail "${tag}s: no htop row"
    awk -v p="$htop_guest_pid" '$1 == p && $12 == "htop" { found = 1 }
        END { exit !found }' "$scratch/rows.$tag" ||
        fail "${tag}s: no htop row under its guest pid $htop_guest_pid"
    grep -q '^sh -c while' "$scratch/cmds.$tag" ||
        fail "${tag}s: no row for the busy sh"
    grep -q 'sshd' "$scratch/cmds.$tag" || fail "${tag}s: no sshd row"
    if [ "$term49" -eq 1 ]; then
        grep -q 'Term49' "$scratch/cmds.$tag" || fail "${tag}s: no Term49 row"
    fi
    if [ "$mksh" -eq 1 ]; then
        grep -q 'mksh' "$scratch/cmds.$tag" || fail "${tag}s: no mksh row"
    fi
    others=$(awk -v u="$uid" -v n="$user" '$2 != u && $2 != n' \
        "$scratch/rows.$tag")
    if [ -n "$others" ]; then
        fail "${tag}s: rows of another user:"
        echo "$others"
    fi
    echo "htop-gate: ${tag}s rows=$(wc -l < "$scratch/rows.$tag")"
}
check_pane 5
check_pane 65

fds5=$(grep -c . "$scratch/fds.5")
fds65=$(grep -c . "$scratch/fds.65")
echo "--- pidin -p $htop_pid fds at 65s ---"
cat "$scratch/fds.65"
echo "htop-gate: htop fd lines 5s=$fds5 65s=$fds65"
if [ "$fds5" -eq 0 ] || [ "$fds65" -eq 0 ]; then
    fail "no usable pidin fds sample for htop"
elif [ "$fds5" -ne "$fds65" ]; then
    fail "htop's QNX fd count changed ($fds5 -> $fds65)"
    diff "$scratch/fds.5" "$scratch/fds.65"
fi
cpu_ns()
{
    sed -n "s/^pid$htop_pid\.start_time_nsec=.* utime=\([0-9]*\) stime=\([0-9]*\) .*/\1 \2/p" \
        "$1" | awk '{ printf "%.0f\n", $1 + $2 }'
}
cpu5=$(cpu_ns "$scratch/probe.5")
cpu65=$(cpu_ns "$scratch/probe.65")
grown=$(awk -v a="${cpu5:-0}" -v b="${cpu65:-0}" \
    'BEGIN { printf "%.2f", (b - a) / 1e9 }')
echo "htop-gate: htop utime+stime 5s=${cpu5}ns 65s=${cpu65}ns grew ${grown}s"
if [ -z "$cpu5" ] || [ -z "$cpu65" ] ||
        ! awk -v g="$grown" 'BEGIN { exit !(g >= 0 && g <= 12) }'; then
    fail "htop's CPU time grew by ${grown}s (limit 12 s)"
fi
[ "$(cat "$scratch/alive.65")" = yes ] || fail "htop not alive at 65s"

if [ "$systrace" -eq 1 ]; then
    tmux_cmd kill-server >/dev/null 2>&1
    tmux_started=0
    sleep 1
    # Path syscalls (ARM EABI numbers): open 5, access 33, readlink 85,
    # stat64 195, lstat64 196, openat 322, readlinkat 332, fstatat64 327,
    # faccessat 334, statx 397.  ENOENT is 0xfffffffe, EACCES 0xfffffff3.
    # The trace prints registers, not strings: a core built to add a
    # "linuxemu: path=" line after each path call shows the names too.
    echo "--- systrace: failed path syscalls (syscall, result: count) ---"
    awk '/^linuxemu: syscall=0x/ { call = $2; path = ""; next }
         /^linuxemu: path=/ { path = substr($0, 16); next }
         /^linuxemu: result=0x/ && call != "" {
             r = $2
             if (call ~ /=0x0000000(5)$|=0x000000(21|55|c3|c4)$|=0x00000(142|14c|147|14e|18d)$/ &&
                 (r == "result=0xfffffffe" || r == "result=0xfffffff3"))
                 n[call " " r (path != "" ? " " path : "")]++
             call = ""
         }
         END { for (k in n) print k ": " n[k] }' "$rootfs$trace" | sort
    echo "systrace lines: $(grep -c . "$rootfs$trace")"
fi

echo "=== procps ps aux ==="
guest "$rootfs/bin/ps" ps aux
echo "=== procps top -bn1 ==="
guest "$rootfs/usr/bin/top" top -bn1
echo "=== procps top -bn1 -w 512 (COMMAND past 80 columns) ==="
guest "$rootfs/usr/bin/top" top -bn1 -w 512 | sed -n '7,$p'
echo "=== procps free ==="
guest "$rootfs/usr/bin/free" free
echo "=== procps uptime ==="
guest "$rootfs/usr/bin/uptime" uptime
echo "=== busybox ps ==="
guest "$rootfs/bin/busybox" ps
echo "=== busybox top -bn1 ==="
guest "$rootfs/bin/busybox" top -bn1

echo "linuxemu_htop_gate_failures=$failures"
test "$failures" -eq 0
