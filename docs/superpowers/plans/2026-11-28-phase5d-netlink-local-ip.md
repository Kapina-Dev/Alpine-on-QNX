# Phase 5, part 4: Local IP — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Guest programs can list the network interfaces and their
addresses. Three paths read them: musl's `getifaddrs`/`if_nameindex`
(netlink), busybox `ip addr`/`ip link` (netlink) and busybox `ifconfig`
(`/proc/net/dev` plus `SIOCGIF*` ioctls). fastfetch's Local IP line shows
the Passport's Wi-Fi address.

**Architecture:**
- **One interface source.** A new `src/linux_netif.c` takes one snapshot
  of QNX's `getifaddrs` per guest request. It turns the snapshot into
  Linux terms: index, Linux `IFF_*` flags, `ARPHRD_*` type, MAC, MTU,
  counters, and per-address prefix length and scope.
- **Three readers of that source:**
  - **Netlink socket.** `AF_NETLINK`/`NETLINK_ROUTE` becomes a typed guest
    fd object (`GUEST_FD_NETLINK`, in a new `src/linux_netlink.c`). It
    answers dump requests with rtnetlink messages.
  - **`SIOCGIF*` ioctls.** They are answered on any socket fd from the
    same snapshot.
  - **`/proc/net`.** `/proc/net/dev` and `/proc/net/if_inet6` are
    procfs files built from the same snapshot.
- **Routes only if fastfetch needs them.** Task 1 records the exact
  calls the three gate tools make. Task 6 (the default route) runs only
  if the user approves it; see "Decision for the user".

**Tech Stack:** C (gnu99) with the BB10 SDK gcc on the Passport; C guest
fixtures; POSIX sh device scripts; fastfetch 2.64.2 and busybox 1.37.0
from the installed rootfs.

**Spec:** `docs/superpowers/specs/2026-11-24-phase5-synthetic-procfs-design.md`,
"Parts" → "4. Local IP" and the whole-phase acceptance gate (the Local IP
line). The part 1–3 plans describe the procfs framework and the fd-object
rules as built. Device facts are in `docs/FINDINGS.md`.

## Decision for the user (before Task 6)

The spec puts routes out of scope (`RTM_GETROUTE` included). fastfetch's
Local IP module may show only the default-route interface. If so,
fastfetch would find a default route through netlink `RTM_GETROUTE` or
`/proc/net/route`. Task 1 records which one, if either. If fastfetch shows
no Local IP without a route, the options are:

- **(a) Recommended:** answer an `RTM_GETROUTE` dump, or `/proc/net/route`,
  whichever fastfetch uses, with the IPv4/IPv6 **default routes only**.
  These come from QNX's routing socket (`RTM_GET` for `0.0.0.0/0` and
  `::/0`). The answer lists no other routes, takes no writes and sends no
  notifications. This is Task 6.
- **(b)** Keep routes out of scope. Run the gate with
  `--localip-default-route-only false`, and document that default
  fastfetch shows no Local IP.

## Global Constraints

- **Proper errors, never fake success.** Each case returns the Linux errno
  pinned below. A value Linuxemu can't measure is 0 or left out, and
  is listed in `docs/compatibility.md` (Task 7).
- **No device-specific values in code.** Linuxemu also runs on the Q20
  and the Q5. Interface names are QNX's own, verbatim (`lo0`, `bcm0`,
  `msm0`, …); there are no renames such as `lo0` → `lo`. Tests compare
  the guest view with a native probe's view of the same moment, and
  never with Passport constants.
- **Descriptor rules (as parts 1–3):**
  - A guest fd that `guest_fd_is_hidden()` reports gives `EBADF`.
  - New guest descriptors go through `guest_fd_admit()`.
  - A netlink socket costs exactly one descriptor, its backing.
  - Host fds opened for a request (the `getifaddrs` socket, ioctl
    sockets) are opened and closed inside a `guest_fd_transient_begin/end`
    window, or live at or above `guest_fd_hidden_base()`.
- **Locks:** no new global locks. A netlink object may hold one mutex of
  its own for its queue and port id. It is a leaf, reset in a fork child
  by fresh assignment (never `pthread_*_init`), like `position_lock`.
  Never hold it across a guest-memory copy that can fault.
- **Allocation:** each request's snapshot is freed before the syscall
  returns. Queued replies are freed when read or in the object's
  `release`.
- **Builds are warning-free** (`-Wall -Wextra -O2 -std=gnu99 -marm`).
  New `src/*.c` files are picked up by the glob in
  `scripts/build-native-probes.sh`. New native probes get their own line
  there.
- **Tests:**
  - C fixtures exit with a distinct code per check (10, 11, …) and print
    `<fixture>: check N failed (errno E)` on stderr. Each carries its own
    `alarm(20)` watchdog, because BerryCore `timeout` never fires.
  - Every new test fails on the pre-phase core and passes on the new one.
    Before Task 2, save the device's `build/linuxemu` as
    `build/linuxemu-pre-phase5d`. The RED baseline is local `master`
    8e2ef00.
  - New fixtures run from `scripts/run-network-smoke.sh`.
- **Device:**
  - Reach the Passport with `ssh -o HostName=<address> bb10`. DHCP moves
    it, so ask the user when it's unreachable. Never write the IP into
    the repo.
  - Run `sensors` first. Stop if the battery is below 20% and not
    charging.
  - The dev tree is `/accounts/1000/shared/misc/linuxemu-dev` (no git).
    Sync it with `tar -cf - src scripts guest-tests native-probes tests | ssh … 'cd DEV && tar -xf -'`.
    Build with `sh scripts/build-native-probes.sh`.
  - Build fixtures on the device with
    `ALPINE_ROOT=build/fixture-rootfs sh scripts/build-guest-fixture.sh NAME`,
    and commit `guest-tests/fixtures/NAME-armhf`.
  - Never run the installer, which wipes the rootfs. Gates run the dev
    core with `--linuxemu-exec` against the installed rootfs.
  - Do not run `scripts/run-iopkt-stress.sh`.
  - `run-full-regression.sh` needs `ssh -tt` and takes over 10 minutes.
- **Commits:** work in worktree branch `phase5d-netlink-local-ip`, one
  commit per task. Put device evidence in each message. End each message
  with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`, with no
  `Claude-Session:` trailer. Never stage
  `root-analysis/native-probe-results-20260922.md`,
  `native-probes/unix-rights-pressure.c` or
  `root-analysis/terminal-debug-20261014/`.

## Pinned values (Linux 5.15 ABI, ARM EABI)

| Item | Value |
|---|---|
| `socket()` | `AF_NETLINK` = 16, protocol `NETLINK_ROUTE` = 0, type `SOCK_RAW` (3) or `SOCK_DGRAM` (2), plus `SOCK_CLOEXEC`/`SOCK_NONBLOCK`. Other netlink protocols → `EPROTONOSUPPORT`. Other types → `ESOCKTNOSUPPORT` |
| `sockaddr_nl` | 12 bytes: `u16 family` (16), `u16 pad`, `u32 pid`, `u32 groups` |
| Port id | The process's first netlink socket gets `getpid()` at `bind` or first send. Later ones get a unique negative id counting down from −4096. `bind` with `pid` = 0 assigns; `pid` = the assigned id is accepted; any other `pid` → `EADDRINUSE`. `getsockname` returns family 16 and the port id (0 before assignment) |
| Groups | `bind` with `groups` ≠ 0, `setsockopt(SOL_NETLINK=270, NETLINK_ADD_MEMBERSHIP=1)` → `EOPNOTSUPP` (notifications out of scope) |
| Socket options | `SO_SNDBUF`/`SO_RCVBUF` (SOL_SOCKET 1, opts 7/8) are stored and read back. `NETLINK_EXT_ACK` (11) and `NETLINK_GET_STRICT_CHK` (12) accept 0/1 and are read back. Others → `ENOPROTOOPT` |
| Send | `send`/`sendto`/`sendmsg`/`write`. The destination is absent or `sockaddr_nl` with `pid` 0; another `pid` → `ECONNREFUSED`. One buffer may hold several requests, and each is answered in order |
| `nlmsghdr` | 16 bytes: `u32 len, u16 type, u16 flags, u32 seq, u32 pid`. `NLMSG_ALIGN` 4. Replies copy the request's `seq` and carry `pid` = the socket's port id |
| Types | `NLMSG_ERROR` 2, `NLMSG_DONE` 3, `RTM_NEWLINK` 16, `RTM_GETLINK` 18, `RTM_NEWADDR` 20, `RTM_GETADDR` 22, `RTM_GETROUTE` 26 |
| Flags | `NLM_F_REQUEST` 1, `NLM_F_MULTI` 2, `NLM_F_ACK` 4, `NLM_F_DUMP` 0x300 |
| Dumps | A request with `NLM_F_DUMP` gets every matching object as `NLM_F_MULTI` messages, then `NLMSG_DONE` (payload: `int 0`). A family filter (`rtgenmsg`/`ifinfomsg`/`ifaddrmsg` byte 0) of 0 matches all, 2 matches IPv4 and 10 matches IPv6. Any other family gives only `NLMSG_DONE`. For `RTM_GETLINK` the family must be 0 or 17 (`AF_PACKET`) to list links; any other family gives `NLMSG_DONE` |
| Errors | `NLMSG_ERROR` payload is `int -errno` plus the request's 16-byte header. `RTM_NEW*`/`RTM_DEL*`/`RTM_SET*` (types 16, 17, 19, 20, 21, …) → `-EPERM`. A non-dump `GET` → `-EOPNOTSUPP`. `RTM_GETROUTE` → `-EOPNOTSUPP` unless Task 6 runs. An unknown type → `-EOPNOTSUPP`. A truncated or malformed header → `-EINVAL`. `NLM_F_ACK` on a request that succeeded without a dump → `NLMSG_ERROR` with 0 |
| Datagrams | Replies queue as datagrams of at most 4096 bytes, each holding whole messages. `NLMSG_DONE` goes in the last one. One `recv` returns one datagram. A smaller buffer gets the prefix, and the rest is dropped. `MSG_TRUNC` in `recvmsg`'s `msg_flags` reports the cut. The `MSG_TRUNC` flag on the call makes it return the full length. `MSG_PEEK` leaves the datagram queued. `MSG_DONTWAIT`, or `O_NONBLOCK` on an empty queue → `EAGAIN`; a blocking empty `recv` blocks until a send queues something. `recvfrom`/`recvmsg` name: `sockaddr_nl{16,0,0,0}`, 12 bytes |
| Readiness | poll/epoll/select see `POLLIN` when the queue is non-empty, and `POLLOUT` always |
| `ifinfomsg` | 16 bytes: `u8 family`(0), `u8 pad`, `u16 type`, `i32 index`, `u32 flags`, `u32 change` (0xFFFFFFFF) |
| `ifaddrmsg` | 8 bytes: `u8 family`, `u8 prefixlen`, `u8 flags` (`IFA_F_PERMANENT` 0x80), `u8 scope`, `u32 index` |
| `rtattr` | 4 bytes: `u16 len, u16 type`, `RTA_ALIGN` 4 |
| Link attributes, in this order | `IFLA_IFNAME` 3 (NUL-terminated), `IFLA_MTU` 4 (u32), `IFLA_OPERSTATE` 16 (u8), `IFLA_ADDRESS` 1 and `IFLA_BROADCAST` 2 (only when there's a MAC: 6 bytes, broadcast ff×6 for `IFF_BROADCAST`), `IFLA_STATS` 7 (24 × u32 `rtnl_link_stats`, Linux 5.15 order: rx_packets, tx_packets, rx_bytes, tx_bytes, rx_errors, tx_errors, rx_dropped, tx_dropped, multicast, collisions, then 14 zeros) |
| Address attributes, in this order | IPv4: `IFA_ADDRESS` 1 (the peer for point-to-point, else local), `IFA_LOCAL` 2 (local), `IFA_BROADCAST` 4 (`IFF_BROADCAST` only), `IFA_LABEL` 3 (the interface name). IPv6: `IFA_ADDRESS` (local), plus `IFA_LOCAL` only for point-to-point with a peer |
| Flags map (QNX → Linux) | UP 0x1→0x1, BROADCAST 0x2→0x2, DEBUG 0x4→0x4, LOOPBACK 0x8→0x8, POINTOPOINT 0x10→0x10, RUNNING 0x40→0x40 + `IFF_LOWER_UP` 0x10000, NOARP 0x80→0x80, PROMISC 0x100→0x100, ALLMULTI 0x200→0x200, MULTICAST 0x8000→0x1000. Other QNX bits (SIMPLEX, OACTIVE, LINK0–2) are dropped |
| `ARPHRD` | the AF_LINK `sdl_type`: Ethernet (6) → `ARPHRD_ETHER` 1; loopback (24) → `ARPHRD_LOOPBACK` 772; anything else → `ARPHRD_NONE` 0xFFFE |
| `IFLA_OPERSTATE` | loopback → `IF_OPER_UNKNOWN` 0; UP and RUNNING → `IF_OPER_UP` 6; else `IF_OPER_DOWN` 2 |
| Index | QNX `if_nametoindex(name)` |
| Prefix length | the bit count of the netmask. Zero or missing netmask → 32 (IPv4) or 128 (IPv6) |
| Scope | IPv4 127/8 → `RT_SCOPE_HOST` 254, else `RT_SCOPE_UNIVERSE` 0. IPv6 `::1` → 254, `fe80::/10` → `RT_SCOPE_LINK` 253, else 0 |
| IPv6 link-local | QNX embeds the scope id in bytes 2–3 of `fe80::` addresses (KAME). Clear them before handing the address out anywhere |
| Interface order | ascending index. Addresses grouped by interface in index order, IPv4 before IPv6 for a combined dump |
| `SIOCGIF*` | On any socket fd (host `S_ISSOCK`, or a netlink object). Elsewhere → `ENOTTY`. `struct ifreq` is 32 bytes (`name[16]` + 16-byte union); `struct ifconf` is `int len` + guest pointer. Read requests: `SIOCGIFNAME` 0x8910 (by `ifr_ifindex`), `SIOCGIFCONF` 0x8912 (IPv4 addresses only, as Linux), `SIOCGIFFLAGS` 0x8913, `SIOCGIFADDR` 0x8915, `SIOCGIFDSTADDR` 0x8917, `SIOCGIFBRDADDR` 0x8919, `SIOCGIFNETMASK` 0x891b, `SIOCGIFMETRIC` 0x891d (0), `SIOCGIFMTU` 0x8921, `SIOCGIFHWADDR` 0x8927 (`sa_family` = ARPHRD, MAC or zeros), `SIOCGIFINDEX` 0x8933, `SIOCGIFTXQLEN` 0x8942 (0, unmeasured), `SIOCGIFMAP` 0x8970 (zeros). Unknown name → `ENODEV`. An address request on an interface with no IPv4 address → `EADDRNOTAVAIL`. `SIOCSIF*` (0x8911, 0x8914, 0x8916, 0x8918, 0x891a, 0x891c, 0x891e, 0x8922, 0x8924, 0x8934, 0x8943, 0x8971) → `EPERM` |
| `/proc/net` | `/proc/net` is a symlink to `self/net` (as on Linux). `/proc/<pid>/net/` holds `dev` and `if_inet6` for self and others alike. The host's network has no per-process view, so the content is the same for every pid. Other names under `net/` → `ENOENT` |
| `/proc/net/dev` | Linux's two header lines verbatim (`Inter-|   Receive …` / ` face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed`). Then one line per interface in index order: `printf("%6s:%8llu %7llu %4llu %4llu %4llu %5llu %10llu %9llu %8llu %7llu %4llu %4llu %4llu %5llu %7llu %10llu\n", …)` with rx bytes, packets, errs, drops, 0, 0, 0, multicast; tx bytes, packets, errs, 0, 0, collisions, 0, 0, from the AF_LINK `if_data` |
| `/proc/net/if_inet6` | one line per IPv6 address: `printf("%s %02x %02x %02x %02x %8s\n", hex32, index, prefixlen, scope6, 0x80, name)`. `scope6`: global 0x00, host 0x10, link 0x20 |

---

### Task 1: Probe QNX's interfaces and the gate tools' calls

**Files:**
- Create: `native-probes/phase5-net-probe.c`, built in
  `scripts/build-native-probes.sh`.
- Modify: `docs/FINDINGS.md`, adding the section "Phase 5 part 4 probe".

**Interfaces:**
- Produces: `build/native-probes/phase5-net-probe --list`. It prints one
  `if name=<n> index=<i> flags=<linux hex> type=<arphrd> mac=<hex|-> mtu=<n>`
  line per interface. Each address gets one
  `addr name=<n> family=<4|6> addr=<text> prefix=<n> scope=<n> peer=<text|-> brd=<text|->`
  line. The values are already mapped to Linux terms with the pinned
  tables, so Tasks 3–5's smoke steps can compare a guest fixture's output
  with this text line by line.

- [ ] **Step 1:** The probe lists QNX `getifaddrs` with the pinned mapping.
  It also prints, as raw facts:
  - every AF_LINK `sdl_type`;
  - whether `fe80::` addresses carry the embedded scope id;
  - `if_data` field values;
  - `SIOCGIFMTU` results;
  - the result of a `PF_ROUTE` `RTM_GET` for `0.0.0.0/0` and `::/0`
    (gateway and interface name), with errno if devuser can't.
- [ ] **Step 2:** On the device, run `LINUXEMU_SYSTRACE=1` with the current
  core and the installed rootfs for each of:
  - `fastfetch --pipe --show-errors -l none -s LocalIp`
  - `busybox ip addr`
  - `busybox ip link`
  - `busybox ifconfig`
  - `busybox ifconfig -a`
  - `busybox hostname -i`

  Record every socket family and protocol, setsockopt, ioctl number and
  `/proc` path each one uses. Also record what fastfetch does for its
  default route (`RTM_GETROUTE`, `/proc/net/route`, or neither), and
  what it prints today.
- [ ] **Step 3:** Record everything in FINDINGS and commit.
  - **Stop and ask the user** when either:
    - a gate tool needs a call or file this plan doesn't list, beyond
      the Task 6 route;
    - fastfetch needs a route (the user's answer to "Decision for the
      user" decides Task 6).

### Task 2: Interface snapshot and the netlink socket, with links

**Files:**
- Create: `src/linux_netif.c`/`.h` and `src/linux_netlink.c`/`.h`.
- Modify:
  - `src/guest_fd.h`: `GUEST_FD_NETLINK`.
  - `src/linux_socket.c`:
    - `socket`/`bind`/`getsockname`/`send*`/`recv*`/`setsockopt`/`getsockopt` route netlink objects to `linux_netlink_*`;
    - `AF_NETLINK` no longer gives `EAFNOSUPPORT`.
  - `src/guest_thread.c` `guest_thread_after_fork`: call the netlink
    after-fork hook.
- Test: `guest-tests/netlink-route.c` + fixture, run by
  `scripts/run-network-smoke.sh`.

**Interfaces:**
- Produces in `src/linux_netif.h`:
  ```c
  struct netif_addr { int family; unsigned char addr[16], peer[16], brd[16];
                      int has_peer, has_brd; unsigned prefix, scope; };
  struct netif { char name[16]; int index; uint32_t flags; uint16_t type;
                 unsigned char mac[6]; int has_mac; uint32_t mtu;
                 uint64_t rx_bytes, rx_packets, rx_errs, rx_drop, rx_multicast,
                          tx_bytes, tx_packets, tx_errs, collisions;
                 struct netif_addr *addrs; size_t addr_count; };
  /* QNX getifaddrs inside a transient window, mapped per the pinned tables,
     sorted by index.  0 / -errno; free with netif_snapshot_free. */
  int netif_snapshot(struct netif **list, size_t *count);
  void netif_snapshot_free(struct netif *list, size_t count);
  ```
- Produces in `src/linux_netlink.h`:
  `int32_t linux_netlink_socket(int type, int protocol);` (the guest fd or
  -errno), plus the per-call entry points that `linux_socket.c` dispatches
  to. Their names are the implementer's choice, recorded in the report.

- [ ] **Step 1: Write the `netlink-route` checks.**
  - socket/bind/getsockname: port id == `getpid()`, family 16; a second
    socket's id is negative.
  - Pinned errors: protocol 15 → `EPROTONOSUPPORT`; bind with
    `groups = 1` → `EOPNOTSUPP`; send to `pid` 7 → `ECONNREFUSED`;
    `RTM_NEWLINK` → `NLMSG_ERROR -EPERM` echoing seq; non-dump
    `RTM_GETLINK` → `-EOPNOTSUPP`.
  - `RTM_GETLINK` dump:
    - Every message is `RTM_NEWLINK` with `NLM_F_MULTI`, the request's
      seq and pid = the port id.
    - It ends in `NLMSG_DONE`.
    - Indexes ascend, every message has `IFLA_IFNAME`, and one link has
      `IFF_LOOPBACK`.
    - Print `if name=… index=… flags=… type=… mac=… mtu=…` lines in the
      probe's format, for the smoke to compare.
  - Datagrams:
    - `recv` with a 64-byte buffer returns 64 and sets `MSG_TRUNC`.
    - `MSG_PEEK` then `recv` returns the same bytes.
    - An empty `MSG_DONTWAIT` → `EAGAIN`.
    - poll shows `POLLIN` only while replies are queued.
  - Fork: the child sends and receives a dump on an inherited socket.
  - Buffer sizes (Review Focus 5): dumps read with 4096-, 8192- and
    32768-byte buffers give identical message sequences, and no message
    straddles two datagrams.
  - Two threads (Review Focus 3) share one socket, and each dumps 50
    times. Every datagram parses, and the threads receive 100
    `NLMSG_DONE`s in total.
- [ ] **Step 2:** The smoke step runs the fixture and
  `phase5-net-probe --list` back to back and compares their `if` lines.
  RED on `build/linuxemu-pre-phase5d` (`EAFNOSUPPORT`).
- [ ] **Step 3:** Implement it. The backing fd follows
  `src/linux_eventfd.c`'s pattern, so poll, epoll and select see
  readability. Get GREEN, then rerun the network, process and procfs
  smokes, and commit.

### Task 3: Addresses — `RTM_GETADDR`, `getifaddrs`, `if_nameindex`

**Files:**
- Modify: `src/linux_netlink.c`.
- Test: `guest-tests/netlink-route.c` (new checks) and a new
  `guest-tests/net-getifaddrs.c` + fixture, which uses only musl's
  public API.

**Interfaces:**
- Consumes: Task 2's snapshot and object.

- [ ] **Step 1: Write the checks.**
  - **`RTM_GETADDR` dumps, filtered three ways (0, 2, 10):**
    - The IPv4 filter gives only family 2 and the IPv6 filter only
      family 10.
    - Attribute order is as pinned.
    - Every `ifa_index` matches a link.
    - IPv4 messages carry `IFA_LABEL` == that link's name.
    - No `fe80::` address has non-zero bytes 2–3.
  - **`net-getifaddrs`** prints one `addr name=… family=… addr=…
    prefix=… scope=- peer=… brd=…` line per `getifaddrs` entry with an
    address (`scope=-`, since getifaddrs has none). It also prints one
    `if` line per `if_nameindex` entry. The smoke compares these with
    the probe, ignoring scope. Each `AF_PACKET` entry's
    `sll_addr`/`sll_halen` equals the probe's MAC.
  - **Gate values:**
    - one `IFF_UP|IFF_RUNNING` non-loopback interface has an IPv4
      address;
    - `getifaddrs` returns at least one IPv4 loopback entry.
- [ ] **Step 2:** RED, implement, GREEN. Rerun the network smoke and
  commit.

### Task 4: `SIOCGIF*` ioctls

**Files:**
- Create: `src/linux_netif_ioctl.c`, or add a section to
  `src/linux_netif.c` (implementer's choice; record it in the report).
- Modify: `src/linux_termios.c` `linux_ioctl`, which routes the pinned
  numbers to `int32_t linux_netif_ioctl(int fd, uint32_t request, void *guest_argument);`.
- Test: `guest-tests/net-ioctl.c` + fixture.

- [ ] **Step 1: Write the checks.**
  - Run on an `AF_INET` `SOCK_DGRAM` socket and on a netlink socket.
  - **`SIOCGIFCONF`:**
    - A call with a NULL buffer reports the needed length.
    - A full call lists exactly the probe's IPv4 addresses.
  - **Per interface:** `SIOCGIFFLAGS`, `ADDR`, `NETMASK`, `BRDADDR`,
    `MTU`, `HWADDR` and `INDEX` match the probe. `SIOCGIFNAME` of each
    index round-trips.
  - **musl's ioctl wrappers:** `if_nametoindex`/`if_indextoname`
    round-trip.
  - **Errors:**
    - a name `nosuch0` → `ENODEV`;
    - `SIOCSIFFLAGS` → `EPERM`;
    - `SIOCGIFFLAGS` on a regular file → `ENOTTY`;
    - `SIOCGIFADDR` on an interface with no IPv4 address →
      `EADDRNOTAVAIL`.
- [ ] **Step 2:** RED, implement, GREEN. Rerun the network and terminal
  smokes (`linux_ioctl` is shared) and commit.

### Task 5: `/proc/net/dev` and `/proc/net/if_inet6`

**Files:**
- Modify: `src/linux_procfs.c` (rows: the `net` symlink, the `%p/net`
  directory and its two files) and `src/linux_procfs_system.c`
  (generators).
- Test: `guest-tests/procfs-net.c` + fixture, run by both
  `scripts/run-procfs-smoke.sh` and the network smoke's probe
  comparison.

- [ ] **Step 1: Write the checks.**
  - `readlink("/proc/net")` == `self/net`.
  - `/proc/net/dev`:
    - its first two lines are the pinned headers;
    - each further line parses with the pinned format;
    - its names equal the probe's, in index order;
    - its counters are ≥ the probe's values taken just before.
  - `if_inet6`:
    - each line matches `^[0-9a-f]{32} [0-9a-f]{2} [0-9a-f]{2} [0-9a-f]{2} 80 +\S+$`;
    - its set equals the probe's IPv6 addresses.
  - `/proc/<child>/net/dev` reads like the parent's.
  - `/proc/net/route` → `ENOENT`, unless Task 6 runs.
  - `opendir("/proc/self/net")` lists exactly `dev` and `if_inet6`.
- [ ] **Step 2:** RED, implement, GREEN. Rerun the procfs smoke (with the
  Python gate) and commit.

### Task 6 (only with the user's approval of option (a)): default routes

**Files:**
- Modify: `src/linux_netif.c`, which gains
  `int netif_default_routes(struct netif_route **list, size_t *count);`
  backed by QNX `PF_ROUTE` `RTM_GET`. Also modify `src/linux_netlink.c`
  (an `RTM_GETROUTE` dump answering default routes only) or the procfs
  rows (`/proc/net/route`), whichever Task 1 showed fastfetch uses.
- Test: `guest-tests/netlink-route.c` or `procfs-net.c` (new checks).

- [ ] **Step 1:** Pin the format from Task 1's record:
  - **For `RTM_GETROUTE`:** messages are `rtmsg`. They carry
    `rtm_family` 2 or 10, `rtm_dst_len` 0, `rtm_table` `RT_TABLE_MAIN`
    254, `rtm_protocol` `RTPROT_BOOT` 3, `rtm_scope` 0 and `rtm_type`
    `RTN_UNICAST` 1. They hold `RTA_TABLE` 15, `RTA_GATEWAY` 5 and
    `RTA_OIF` 4.
  - **For `/proc/net/route`:** Linux's header line, then one
    `Iface\tDestination\tGateway…` line per default route.

  Check that the gateway and interface equal the probe's `RTM_GET`
  result, and that no other route appears.
- [ ] **Step 2:** RED, implement, GREEN, then commit.

### Task 7: Gate, regression, docs

**Files:**
- Modify: `scripts/run-network-smoke.sh` (if not already done),
  `docs/compatibility.md` and `docs/FINDINGS.md`.

- [ ] **Step 1: Gate**, with the dev core, `--linuxemu-exec` and the
  installed rootfs, over ssh:
  - `fastfetch --pipe --show-errors -l none` has a `Local IP` line naming
    the Wi-Fi interface and the address the probe reports for it.
    Nothing else regresses against the part 3 output (Terminal, Battery,
    …).
  - `busybox ip addr` and `ip link`:
    - every probe interface is listed with its index, flags, MTU and
      MAC;
    - every address is listed with its prefix length;
    - nothing prints an error.
  - `busybox ifconfig` lists the UP interfaces, and `ifconfig -a` lists
    all of them. Addresses, masks, MACs and RX/TX bytes are consistent
    with the probe, and IPv6 lines come from `if_inet6`.
  - `busybox hostname -i` prints an address, or the documented reason it
    can't.
- [ ] **Step 2:** Run the full regression with `ssh -tt`. All suites
  must pass, and the corpus must stay ≥ 10/11.
- [ ] **Step 3: Docs.** `docs/compatibility.md` gets:
  - QNX interface names, verbatim;
  - zero fields (`txqueuelen`, map, metric, the zero `if_data` counters);
  - no notifications or groups;
  - no route table (or only the default routes, after Task 6);
  - pending replies lost across `exec`;
  - `SIOCSIF*` → `EPERM`;
  - the same `/proc/<pid>/net` content for every pid;
  - each gate tool's wrong or missing fields.

  `docs/FINDINGS.md` gets the gate outputs. Then commit.

## Review Focus

1. **Interfaces that change between the two dump requests** (Wi-Fi
   reconnect, cellular up/down). Each dump is one snapshot, so links and
   addresses stay consistent within it. A `getifaddrs` that runs between
   musl's link and address dumps may see an address whose index has no
   link. Linux behaves the same; musl skips it. Task 3: `net-getifaddrs`
   asserts that every entry has a non-empty name.
2. **Small and odd receive buffers.** musl uses 8 KiB and busybox larger;
   other programs peek first. Task 2's `MSG_TRUNC`/`MSG_PEEK` checks; a
   4096-byte datagram cap.
3. **Two threads sharing one netlink socket**, with interleaved
   send/recv. Replies must never interleave inside a datagram, and the
   queue lock must not be held across the guest copy. Task 2: add a
   two-thread check (each thread dumps 50 times; every datagram parses
   and every dump ends in `NLMSG_DONE`).
4. **KAME-embedded scope ids leaking into guest addresses.** Tasks 3–5's
   `fe80::` checks.
5. **Many interfaces.** The phone has 14; the Q20 may have more. Dumps
   longer than one datagram split on message boundaries. Task 2: the
   dump spans at least two datagrams once the link messages exceed
   4096 bytes. Receive buffers of 4096, 8192 and 32768 bytes must give
   identical message sequences.
