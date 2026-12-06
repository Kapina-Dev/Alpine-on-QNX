#!/bin/sh
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/.." && pwd)
guest_pid_table_harness=network-smoke
. "$script_dir/guest-pid-table.sh"
alpine_root=${ALPINE_ROOT:-"$project_dir/test-rootfs"}
linuxemu="$project_dir/build/linuxemu"
busybox="$alpine_root/bin/busybox"
server="$project_dir/build/native-probes/http-loopback-server"
dns_server=${DNS_SERVER:-192.168.0.1}
dns_name=${DNS_NAME:-example.com}
timeout_command=${TIMEOUT_COMMAND:-timeout}
output_dir="$project_dir/build/network-smoke"
failures=0
server_pid=

mkdir -p "$output_dir"

stop_server()
{
    if [ -n "$server_pid" ]; then
        kill -9 "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
        server_pid=
    fi
}
trap 'stop_server; guest_pid_table_cleanup' EXIT HUP INT TERM

run_http()
{
    name=$1
    host=$2
    family=${3:-4}
    server_log="$output_dir/$name-server.out"
    guest_log="$output_dir/$name-guest.out"
    "$server" "$family" >"$server_log" 2>&1 &
    server_pid=$!
    sleep 1
    LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$busybox" wget -T 5 -qO- \
        "http://$host:18080/" >"$guest_log" 2>&1
    guest_status=$?
    if [ "$guest_status" -eq 0 ]; then
        wait "$server_pid"
        server_status=$?
        server_pid=
    else
        stop_server
        server_status=1
    fi
    cat "$guest_log"
    echo "$name guest_exit=$guest_status server_exit=$server_status expected=0"
    if [ "$guest_status" -ne 0 ] || [ "$server_status" -ne 0 ] ||
        ! grep -q '^phase5_http_ok$' "$guest_log"; then
        failures=$((failures + 1))
    fi
}

run_connect_probe()
{
    server_log="$output_dir/connect-server.out"
    "$server" 4 >"$server_log" 2>&1 &
    server_pid=$!
    sleep 1
    LINUXEMU_ROOT="$alpine_root" "$linuxemu" \
        "$project_dir/build/guest-tests/network-connect-syscalls"
    guest_status=$?
    if [ "$guest_status" -eq 0 ]; then
        wait "$server_pid"
        server_status=$?
        server_pid=
    else
        stop_server
        server_status=1
    fi
    echo "nonblocking-connect guest_exit=$guest_status server_exit=$server_status expected=0"
    if [ "$guest_status" -ne 0 ] || [ "$server_status" -ne 0 ]; then
        failures=$((failures + 1))
    fi
}

run_dns_query()
{
    LINUXEMU_ROOT="$alpine_root" "$timeout_command" -s 9 10 \
        "$linuxemu" "$busybox" nslookup \
        "$dns_name" "$dns_server" >"$output_dir/dns-guest.out" 2>&1
    status=$?
    cat "$output_dir/dns-guest.out"
    echo "dns-query exit=$status expected=0 server=$dns_server name=$dns_name"
    if [ "$status" -ne 0 ] ||
        ! grep -q "Name:.*$dns_name" "$output_dir/dns-guest.out"; then
        failures=$((failures + 1))
    fi
}

echo "=== network guest: syscall-probe ==="
LINUXEMU_ROOT="$alpine_root" "$linuxemu" \
    "$project_dir/build/guest-tests/socket-syscalls"
status=$?
echo "syscall-probe exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi

echo "=== network guest: tcp-keepalive-syscalls ==="
LINUXEMU_ROOT="$alpine_root" "$linuxemu" \
    "$project_dir/build/guest-tests/tcp-keepalive-syscalls"
status=$?
echo "tcp-keepalive-syscalls exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi

echo "=== network guest: socket-mmsg-syscalls ==="
LINUXEMU_ROOT="$alpine_root" "$linuxemu" \
    "$project_dir/build/guest-tests/socket-mmsg-syscalls"
status=$?
echo "socket-mmsg-syscalls exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi

echo "=== network guest: socket-mmsg-interrupt ==="
LINUXEMU_ROOT="$alpine_root" "$linuxemu" \
    "$project_dir/guest-tests/fixtures/socket-mmsg-interrupt-armhf"
status=$?
echo "socket-mmsg-interrupt exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi

echo "=== network guest: unix-rights-backlog ==="
LINUXEMU_ROOT="$alpine_root" "$linuxemu" \
    "$project_dir/build/guest-tests/unix-rights-backlog"
status=$?
echo "unix-rights-backlog exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi

echo "=== network guest: fd-rights-adopt ==="
LINUXEMU_ROOT="$alpine_root" "$linuxemu" \
    "$project_dir/guest-tests/fixtures/fd-rights-adopt-armhf"
status=$?
echo "fd-rights-adopt exit=$status expected=0"
if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi

# The guest's netlink link dump and QNX's own view (phase5-net-probe
# --list), taken back to back: their "if" lines must match.
run_netlink_route()
{
    guest_log="$output_dir/netlink-route-guest.out"
    probe_log="$output_dir/netlink-route-probe.out"
    LINUXEMU_ROOT="$alpine_root" "$linuxemu" \
        "$project_dir/guest-tests/fixtures/netlink-route-armhf" >"$guest_log"
    status=$?
    "$project_dir/build/native-probes/phase5-net-probe" --list \
        >"$probe_log.all"
    grep '^if ' "$probe_log.all" >"$probe_log"
    grep '^addr ' "$probe_log.all" >"$probe_log.addr"
    "$project_dir/build/native-probes/phase5-net-probe" --routes \
        >"$probe_log.route"
    cat "$guest_log"
    echo "netlink-route exit=$status expected=0"
    if [ "$status" -ne 0 ]; then
        failures=$((failures + 1))
    elif ! grep '^if ' "$guest_log" | cmp -s - "$probe_log"; then
        echo "netlink-route: if lines differ from phase5-net-probe --list:"
        grep '^if ' "$guest_log" | diff - "$probe_log"
        failures=$((failures + 1))
    else
        echo "netlink-route if lines match phase5-net-probe --list" \
            "($(wc -l <"$probe_log" | tr -d ' ') links)"
    fi
    # The address dump, with the kernel's scope: the "addr" lines must be
    # the probe's, in the same order.
    if [ "$status" -eq 0 ]; then
        if ! grep '^addr ' "$guest_log" | cmp -s - "$probe_log.addr"; then
            echo "netlink-route: addr lines differ from phase5-net-probe --list:"
            grep '^addr ' "$guest_log" | diff - "$probe_log.addr"
            failures=$((failures + 1))
        else
            echo "netlink-route addr lines match phase5-net-probe --list" \
                "($(wc -l <"$probe_log.addr" | tr -d ' ') addresses)"
        fi
        # The default routes: the guest's "route" lines (gateway and
        # interface of each family) must be the PF_ROUTE RTM_GET answers
        # of the probe, and nothing else.
        if ! grep '^route ' "$guest_log" | cmp -s - "$probe_log.route"; then
            echo "netlink-route: route lines differ from phase5-net-probe --routes:"
            grep '^route ' "$guest_log" | diff - "$probe_log.route"
            failures=$((failures + 1))
        else
            echo "netlink-route route lines match phase5-net-probe --routes" \
                "($(wc -l <"$probe_log.route" | tr -d ' ') default routes)"
        fi
    fi
}

# musl's getifaddrs and if_nameindex through the guest's public API against
# the probe's view: addr lines ignoring scope (getifaddrs has none), the
# AF_PACKET MACs, and the if_nameindex names and indexes.
run_getifaddrs()
{
    guest_log="$output_dir/net-getifaddrs-guest.out"
    probe_log="$output_dir/net-getifaddrs-probe.out"
    LINUXEMU_ROOT="$alpine_root" "$linuxemu" \
        "$project_dir/guest-tests/fixtures/net-getifaddrs-armhf" >"$guest_log"
    status=$?
    "$project_dir/build/native-probes/phase5-net-probe" --list >"$probe_log"
    cat "$guest_log"
    echo "net-getifaddrs exit=$status expected=0"
    if [ "$status" -ne 0 ]; then
        failures=$((failures + 1))
        return
    fi
    for kind in addr pkt if; do
        guest_lines=$(grep "^$kind " "$guest_log")
        case $kind in
        addr) probe_lines=$(grep '^addr ' "$probe_log" |
            sed 's/ scope=[^ ]*/ scope=-/') ;;
        pkt) # musl has an AF_PACKET entry only for a link with a MAC
            probe_lines=$(grep '^if ' "$probe_log" | grep -v ' mac=- ' |
            sed 's/^if name=\([^ ]*\) .* mac=\([^ ]*\) mtu=.*/pkt name=\1 mac=\2/') ;;
        if) probe_lines=$(grep '^if ' "$probe_log" |
            sed 's/^\(if name=[^ ]* index=[0-9]*\) .*/\1/') ;;
        esac
        if [ "$guest_lines" != "$probe_lines" ]; then
            echo "net-getifaddrs: $kind lines differ from phase5-net-probe --list:"
            echo "$guest_lines" >"$guest_log.$kind"
            echo "$probe_lines" >"$probe_log.$kind"
            diff "$guest_log.$kind" "$probe_log.$kind"
            failures=$((failures + 1))
        else
            echo "net-getifaddrs $kind lines match phase5-net-probe --list" \
                "($(echo "$probe_lines" | grep -c .) lines)"
        fi
    done
}

# The SIOCGIF* ioctls through the guest against the probe's view: the
# SIOCGIFCONF entries, the per-interface "if" lines (flags are the low 16
# bits, as ifr_flags) and the first IPv4 address of each interface.
run_net_ioctl()
{
    guest_log="$output_dir/net-ioctl-guest.out"
    probe_log="$output_dir/net-ioctl-probe.out"
    LINUXEMU_ROOT="$alpine_root" "$linuxemu" \
        "$project_dir/guest-tests/fixtures/net-ioctl-armhf" >"$guest_log"
    status=$?
    "$project_dir/build/native-probes/phase5-net-probe" --list >"$probe_log"
    cat "$guest_log"
    echo "net-ioctl exit=$status expected=0"
    if [ "$status" -ne 0 ]; then
        failures=$((failures + 1))
        return
    fi
    for kind in conf if ifaddr; do
        guest_lines=$(grep "^$kind " "$guest_log")
        case $kind in
        conf) probe_lines=$(grep '^addr .* family=4 ' "$probe_log" |
            sed 's/^addr \(name=[^ ]*\) family=4 \(addr=[^ ]*\) .*/conf \1 \2/') ;;
        if) probe_lines=$(grep '^if ' "$probe_log" |
            sed 's/ flags=1\([0-9a-f]\{4\}\) / flags=\1 /;
                s/ flags=0*\([0-9a-f]\)/ flags=\1/') ;;
        ifaddr) probe_lines=$(grep '^addr .* family=4 ' "$probe_log" |
            awk '{ if (!($2 in seen)) { seen[$2] = 1; print } }' |
            sed 's/^addr \(name=[^ ]*\) family=4 \(addr=[^ ]*\) \(prefix=[^ ]*\) scope=[^ ]* \(peer=[^ ]*\) \(brd=[^ ]*\)$/ifaddr \1 \2 \3 \4 \5/') ;;
        esac
        if [ "$guest_lines" != "$probe_lines" ]; then
            echo "net-ioctl: $kind lines differ from phase5-net-probe --list:"
            echo "$guest_lines" >"$guest_log.$kind"
            echo "$probe_lines" >"$probe_log.$kind"
            diff "$guest_log.$kind" "$probe_log.$kind"
            failures=$((failures + 1))
        else
            echo "net-ioctl $kind lines match phase5-net-probe --list" \
                "($(echo "$probe_lines" | grep -c .) lines)"
        fi
    done
}

# /proc/net/dev and /proc/net/if_inet6 through the guest against the probe's
# view: the interface names in index order, the IPv6 addresses (name, text,
# prefix, route scope), and the counters (never below the probe's values
# taken just before the guest runs).
run_procfs_net()
{
    guest_log="$output_dir/procfs-net-guest.out"
    probe_log="$output_dir/procfs-net-probe.out"
    counters="$output_dir/procfs-net-counters.out"
    "$project_dir/build/native-probes/phase5-net-probe" --counters >"$counters"
    cp "$project_dir/guest-tests/fixtures/procfs-net-armhf" \
        "$alpine_root/tmp/linuxemu-fixture-procfs-net"
    cp "$counters" "$alpine_root/tmp/linuxemu-procfs-net-counters"
    "$linuxemu" --linuxemu-exec "$alpine_root" / \
        "$alpine_root/tmp/linuxemu-fixture-procfs-net" \
        /tmp/linuxemu-fixture-procfs-net /tmp/linuxemu-procfs-net-counters \
        >"$guest_log"
    status=$?
    rm -f "$alpine_root/tmp/linuxemu-fixture-procfs-net" \
        "$alpine_root/tmp/linuxemu-procfs-net-counters"
    "$project_dir/build/native-probes/phase5-net-probe" --list >"$probe_log"
    cat "$guest_log"
    echo "procfs-net exit=$status expected=0"
    if [ "$status" -ne 0 ]; then
        failures=$((failures + 1))
        return
    fi
    for kind in dev inet6; do
        guest_lines=$(grep "^$kind " "$guest_log")
        case $kind in
        dev) probe_lines=$(grep '^if ' "$probe_log" |
            sed 's/^if \(name=[^ ]*\) .*/dev \1/') ;;
        inet6) probe_lines=$(grep '^addr .* family=6 ' "$probe_log" |
            sed 's/^addr \(name=[^ ]*\) family=6 \(addr=[^ ]*\) \(prefix=[^ ]*\) \(scope=[^ ]*\) .*/inet6 \1 \2 \3 \4/') ;;
        esac
        if [ "$guest_lines" != "$probe_lines" ]; then
            echo "procfs-net: $kind lines differ from phase5-net-probe --list:"
            echo "$guest_lines" >"$guest_log.$kind"
            echo "$probe_lines" >"$probe_log.$kind"
            diff "$guest_log.$kind" "$probe_log.$kind"
            failures=$((failures + 1))
        else
            echo "procfs-net $kind lines match phase5-net-probe --list" \
                "($(echo "$probe_lines" | grep -c .) lines)"
        fi
    done
}

# fastfetch's Local IP module reads the route dump until NLMSG_DONE and
# blocks forever if it never comes, so it runs under its own watchdog
# (BerryCore timeout never fires): background it, wait with a bounded loop,
# kill it on expiry and count a failure.  FASTFETCH_WATCHDOG overrides the
# limit in seconds and FASTFETCH_BIN the program (to test the watchdog).
run_fastfetch_localip()
{
    fastfetch=${FASTFETCH_BIN:-"$alpine_root/usr/bin/fastfetch"}
    guest_log="$output_dir/fastfetch-localip-guest.out"
    limit=${FASTFETCH_WATCHDOG:-20}
    if [ ! -x "$fastfetch" ]; then
        echo "fastfetch-localip: SKIPPED (no fastfetch in $alpine_root)"
        return
    fi
    LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$fastfetch" --pipe -l none \
        -s LocalIp >"$guest_log" 2>&1 &
    ff_pid=$!
    waited=0
    while kill -0 "$ff_pid" 2>/dev/null && [ "$waited" -lt "$limit" ]; do
        sleep 1
        waited=$((waited + 1))
    done
    if kill -0 "$ff_pid" 2>/dev/null; then
        kill -9 "$ff_pid" 2>/dev/null || true
        wait "$ff_pid" 2>/dev/null || true
        cat "$guest_log"
        echo "fastfetch-localip: WATCHDOG expired after ${limit}s (hung)"
        failures=$((failures + 1))
        return
    fi
    wait "$ff_pid"
    status=$?
    cat "$guest_log"
    echo "fastfetch-localip exit=$status expected=0"
    if [ "$status" -ne 0 ] || ! grep -q '^Local IP (' "$guest_log"; then
        echo "fastfetch-localip: no 'Local IP (' line"
        failures=$((failures + 1))
    fi
}

echo "=== network guest: netlink-route ==="
run_netlink_route

echo "=== network guest: net-getifaddrs ==="
run_getifaddrs

echo "=== network guest: net-ioctl ==="
run_net_ioctl

echo "=== network guest: procfs-net ==="
run_procfs_net

echo "=== network guest: fastfetch Local IP ==="
run_fastfetch_localip

run_connect_probe
run_http numeric-host 127.0.0.1 4
run_http hosts-name localhost 6
run_dns_query

LINUXEMU_ROOT="$alpine_root" "$linuxemu" "$busybox" wget -T 1 -qO- \
    http://127.0.0.1:18080/ >"$output_dir/refused.out" 2>&1
status=$?
cat "$output_dir/refused.out"
echo "connection-refused exit=$status expected=1"
if [ "$status" -ne 1 ] ||
    ! grep -q 'Connection refused' "$output_dir/refused.out"; then
    failures=$((failures + 1))
fi

echo "linuxemu_network_smoke_failures=$failures"
test "$failures" -eq 0
