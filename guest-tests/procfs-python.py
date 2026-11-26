#!/usr/bin/env python3
"""The process's own /proc as Python sees it (Phase 5 part 2 gate).

Run by scripts/run-procfs-smoke.sh as
    python3 /tmp/procfs-python.py alpha "beta gamma"
with PROCFS_PYTHON_MARK set in the environment.  Each check prints
procfs_python_<name>=ok; a failed assertion ends the run with a traceback
and a nonzero exit status.
"""
import ctypes
import mmap
import os
import signal
import socket
import sys
import tempfile
import threading

# Watchdog, as the C fixtures' alarm (BerryCore timeout never fires): the
# default SIGALRM action ends a hung run.
signal.alarm(120)

PAGE = mmap.PAGESIZE
PID = os.getpid()
STATUS_KEYS = (
    "Name State Tgid Ngid Pid PPid TracerPid Uid Gid FDSize Groups VmPeak "
    "VmSize VmLck VmPin VmHWM VmRSS RssAnon RssFile RssShmem VmData VmStk "
    "VmExe VmLib VmPTE VmSwap Threads SigQ SigPnd ShdPnd SigBlk SigIgn "
    "SigCgt CapInh CapPrm CapEff CapBnd CapAmb NoNewPrivs Seccomp "
    "Cpus_allowed Cpus_allowed_list voluntary_ctxt_switches "
    "nonvoluntary_ctxt_switches"
).split()


def check(name, function):
    function()
    print(f"procfs_python_{name}=ok", flush=True)


def read_bytes(path):
    with open(path, "rb") as stream:
        return stream.read()


def read_text(path):
    with open(path) as stream:
        return stream.read()


def status():
    pairs = []
    for line in read_text("/proc/self/status").splitlines():
        key, _, value = line.partition(":")
        pairs.append((key, value.strip()))
    return pairs


def stat_fields():
    text = read_text("/proc/self/stat")
    open_paren = text.index("(")
    close_paren = text.rindex(")")
    head = text[:open_paren].split()
    comm = text[open_paren + 1:close_paren]
    tail = text[close_paren + 1:].split()
    return head + [comm] + tail


def maps():
    entries = []
    for line in read_text("/proc/self/maps").splitlines():
        parts = line.split(None, 5)
        assert len(parts) >= 5, line
        start, end = (int(x, 16) for x in parts[0].split("-"))
        name = parts[5] if len(parts) == 6 else ""
        entries.append({"start": start, "end": end, "perms": parts[1],
                        "offset": int(parts[2], 16), "dev": parts[3],
                        "inode": int(parts[4]), "name": name, "line": line})
    return entries


def mapping_at(address):
    found = [e for e in maps() if e["start"] <= address < e["end"]]
    assert len(found) <= 1, found
    return found[0] if found else None


def address_of(region, size):
    buffer = (ctypes.c_char * size).from_buffer(region)
    address = ctypes.addressof(buffer)
    del buffer
    return address


def test_pid_and_listing():
    assert os.readlink("/proc/self") == str(PID)
    names = os.listdir("/proc")
    assert str(PID) in names, names
    assert "self" in names and "thread-self" in names, names
    tid = threading.get_native_id()
    assert os.readlink("/proc/thread-self") == f"{PID}/task/{tid}"
    assert os.path.isdir(f"/proc/{PID}")


def test_exe_and_cwd():
    exe = os.readlink("/proc/self/exe")
    assert exe == os.path.realpath(sys.executable), (exe, sys.executable)
    assert os.stat("/proc/self/exe").st_ino == os.stat(sys.executable).st_ino
    assert os.readlink("/proc/self/cwd") == os.getcwd()


def test_cmdline():
    raw = read_bytes("/proc/self/cmdline")
    assert raw.endswith(b"\0"), raw
    argv = raw[:-1].split(b"\0")
    expected = [os.fsencode(a) for a in sys.argv]
    assert argv[-len(expected):] == expected, (argv, expected)
    assert len(argv) == len(expected) + 1, argv
    assert b"python" in os.path.basename(argv[0]), argv
    assert sys.argv[1:] == ["alpha", "beta gamma"], sys.argv


def test_environ():
    raw = read_bytes("/proc/self/environ")
    assert raw.endswith(b"\0"), raw[-40:]
    entries = raw[:-1].split(b"\0")
    environ = dict(entry.split(b"=", 1) for entry in entries)
    assert environ == dict(os.environb), (environ, dict(os.environb))
    assert environ[b"PROCFS_PYTHON_MARK"] == b"procfs python"
    assert not any(k.startswith(b"LINUXEMU_") for k in environ), environ


def test_status_and_stat():
    pairs = status()
    assert [k for k, _ in pairs] == STATUS_KEYS, [k for k, _ in pairs]
    values = dict(pairs)
    comm = read_text("/proc/self/comm")
    assert comm == values["Name"] + "\n", (comm, values["Name"])
    assert values["State"].startswith("R"), values["State"]
    assert int(values["Pid"]) == PID and int(values["Tgid"]) == PID
    assert int(values["PPid"]) == os.getppid()
    uid = [int(x) for x in values["Uid"].split()]
    gid = [int(x) for x in values["Gid"].split()]
    assert uid[:2] == [os.getuid(), os.geteuid()] and uid[3] == uid[1], uid
    assert gid[:2] == [os.getgid(), os.getegid()] and gid[3] == gid[1], gid
    assert int(values["VmRSS"].split()[0]) > 0, values["VmRSS"]
    assert int(values["VmSize"].split()[0]) >= int(values["VmRSS"].split()[0])

    fields = stat_fields()
    assert len(fields) == 52, len(fields)
    assert int(fields[0]) == PID
    assert fields[1] == values["Name"], (fields[1], values["Name"])
    assert fields[2] == "R" and int(fields[3]) == os.getppid()
    assert int(fields[4]) == os.getpgrp()
    assert int(fields[19]) == int(values["Threads"])

    statm = [int(x) for x in read_text("/proc/self/statm").split()]
    assert len(statm) == 7 and statm[0] >= statm[1] > 0, statm


def test_threads():
    started = threading.Event()
    release = threading.Event()
    worker_tid = []

    def worker():
        worker_tid.append(threading.get_native_id())
        started.set()
        release.wait(20)

    before = int(dict(status())["Threads"])
    thread = threading.Thread(target=worker, name="procfs-worker")
    thread.start()
    try:
        assert started.wait(20)
        values = dict(status())
        assert int(values["Threads"]) == before + 1, (before, values)
        tids = {int(t) for t in os.listdir("/proc/self/task")}
        assert threading.get_native_id() in tids, tids
        assert worker_tid[0] in tids, (worker_tid, tids)
        assert threading.get_native_id() == PID & 0x3FFFFFFF
        assert str(worker_tid[0]) not in os.listdir("/proc")
        assert os.path.isdir(f"/proc/{worker_tid[0]}")
        worker_comm = read_text(f"/proc/self/task/{worker_tid[0]}/comm")
        # Python 3.14 names the thread through musl's pthread_setname_np,
        # which writes /proc/self/task/<tid>/comm.
        assert worker_comm == "procfs-worker\n", worker_comm
    finally:
        release.set()
        thread.join()


def test_comm_write():
    old = read_text("/proc/self/comm")
    with open("/proc/self/comm", "w") as stream:
        stream.write("py-renamed")
    try:
        assert read_text("/proc/self/comm") == "py-renamed\n"
        assert dict(status())["Name"] == "py-renamed"
        assert stat_fields()[1] == "py-renamed"
    finally:
        with open("/proc/self/comm", "w") as stream:
            stream.write(old.rstrip("\n"))
    assert read_text("/proc/self/comm") == old


def test_maps_anonymous():
    size = 3 * PAGE
    # Python's anonymous mmap is MAP_SHARED: Linux names it
    # "/dev/zero (deleted)" (its shmem dev and inode are 00:00 0 here).
    region = mmap.mmap(-1, size)
    address = address_of(region, size)
    entry = mapping_at(address)
    assert entry is not None, hex(address)
    assert entry["start"] == address, entry["line"]
    assert entry["end"] == address + size, entry["line"]
    assert entry["perms"] == "rw-s", entry["line"]
    assert entry["name"] == "/dev/zero (deleted)", entry["line"]
    region.close()
    assert mapping_at(address) is None, mapping_at(address)

    region = mmap.mmap(-1, size, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
    address = address_of(region, size)
    entry = mapping_at(address)
    assert entry is not None, hex(address)
    assert entry["perms"] == "rw-p", entry["line"]
    assert entry["inode"] == 0 and entry["dev"] == "00:00", entry["line"]
    assert entry["offset"] == 0, entry["line"]
    assert entry["start"] <= address and address + size <= entry["end"]
    region.close()
    assert mapping_at(address) is None, mapping_at(address)


def test_maps_file():
    directory = tempfile.mkdtemp(prefix="procfs-python-")
    path = os.path.join(directory, "mapped")
    with open(path, "wb") as stream:
        stream.write(bytes(range(256)) * (4 * PAGE // 256))
    info = os.stat(path)
    with open(path, "r+b") as stream:
        region = mmap.mmap(stream.fileno(), 2 * PAGE,
                           access=mmap.ACCESS_COPY, offset=PAGE)
    try:
        address = address_of(region, 2 * PAGE)
        entry = mapping_at(address)
        assert entry is not None, hex(address)
        assert entry["start"] == address, entry["line"]
        assert entry["end"] == address + 2 * PAGE, entry["line"]
        assert entry["perms"] == "rw-p", entry["line"]
        assert entry["offset"] == PAGE, entry["line"]
        assert entry["inode"] == info.st_ino, (entry["line"], info.st_ino)
        dev = "%02x:%02x" % (os.major(info.st_dev), os.minor(info.st_dev))
        assert entry["dev"] == dev, (entry["line"], dev)
        assert entry["name"] == os.path.realpath(path), entry["line"]
        os.unlink(path)
        entry = mapping_at(address)
        assert entry["name"] == os.path.realpath(directory) + \
            "/mapped (deleted)", entry["line"]
    finally:
        region.close()
        if os.path.exists(path):
            os.unlink(path)
        os.rmdir(directory)

    lines = maps()
    executable = os.path.realpath(sys.executable)
    assert any(e["name"] == executable for e in lines), executable
    assert sum(1 for e in lines if e["name"] == "[stack]") == 1
    assert all(e["start"] < e["end"] for e in lines)
    assert all(a["end"] <= b["start"] for a, b in zip(lines, lines[1:]))


def test_fd():
    directory = tempfile.mkdtemp(prefix="procfs-python-")
    path = os.path.join(directory, "file")
    stream = open(path, "w")
    read_end, write_end = os.pipe()
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        file_fd = stream.fileno()
        listing = {int(n) for n in os.listdir("/proc/self/fd")}
        mine = {file_fd, read_end, write_end, sock.fileno()}
        assert mine <= listing, (mine, listing)
        open_now = set()
        for n in range(max(listing) + 64):
            try:
                os.fstat(n)
                open_now.add(n)
            except OSError:
                pass
        assert open_now <= listing, (open_now, listing)
        # os.listdir's own directory fd is closed again by now.
        assert len(listing - open_now) <= 1, (listing, open_now)

        def link(fd):
            return os.readlink(f"/proc/self/fd/{fd}")

        assert link(file_fd) == os.path.realpath(path), link(file_fd)
        pipe_ino = os.fstat(read_end).st_ino
        assert link(read_end) == f"pipe:[{pipe_ino}]", link(read_end)
        assert link(write_end).startswith("pipe:["), link(write_end)
        sock_ino = os.fstat(sock.fileno()).st_ino
        assert link(sock.fileno()) == f"socket:[{sock_ino}]"
        assert os.stat(f"/proc/self/fd/{file_fd}").st_ino == \
            os.fstat(file_fd).st_ino

        os.write(write_end, b"through fd/")
        with open(f"/proc/self/fd/{read_end}", "rb", buffering=0) as again:
            assert again.read(11) == b"through fd/"

        os.close(write_end)
        closed = write_end
        write_end = -1
        try:
            link(closed)
            raise AssertionError(f"fd/{closed} still listed after close")
        except FileNotFoundError:
            pass
    finally:
        stream.close()
        os.close(read_end)
        if write_end >= 0:
            os.close(write_end)
        sock.close()
        os.unlink(path)
        os.rmdir(directory)
    try:
        os.readlink(f"/proc/self/fd/{file_fd}")
        raise AssertionError(f"fd/{file_fd} still listed after close")
    except FileNotFoundError:
        pass


def main():
    check("pid_listing", test_pid_and_listing)
    check("exe_cwd", test_exe_and_cwd)
    check("cmdline", test_cmdline)
    check("environ", test_environ)
    check("status_stat_statm", test_status_and_stat)
    check("threads", test_threads)
    check("comm_write", test_comm_write)
    check("maps_anonymous", test_maps_anonymous)
    check("maps_file", test_maps_file)
    check("fd", test_fd)
    print("procfs_python=ok", flush=True)


if __name__ == "__main__":
    main()
