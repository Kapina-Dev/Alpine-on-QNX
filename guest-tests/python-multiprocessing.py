#!/usr/bin/env python3
# Phase 6 part 2 gate: Python multiprocessing on shared futexes.  musl's
# sem_open semaphores (multiprocessing Lock, the Queue's locks) live in
# files under /dev/shm mapped MAP_SHARED, and Value's memory is a shared
# mapping: their waits and wakes cross processes.  Run by
# scripts/run-python-smoke.sh.
#
# usage: python-multiprocessing.py [fork|spawn|forkserver]  (default fork)
# The default start method of Python 3.14, forkserver, fails before any
# futex is used: socket.socket(fileno=...) asks getsockopt for SO_PROTOCOL
# and SO_DOMAIN, which the core answers with ENOPROTOOPT
# (docs/FINDINGS.md, 2026-11-30 Phase 6 part 2 gate).  spawn passes, in
# about 150 s on the Passport; fork in about 20 s.
import multiprocessing as mp
import sys

ROUNDS = 1000
WORKERS = 4
ITEMS = 1000


def add(lock, total):
    for _ in range(ROUNDS):
        with lock:
            total.value += 1


def produce(queue, first, count):
    for item in range(first, first + count):
        queue.put(item)


def square(x):
    return x * x


def main():
    mp.set_start_method(sys.argv[1] if len(sys.argv) > 1 else "fork")
    print(f"mp_start_method={mp.get_start_method()}", flush=True)

    lock = mp.Lock()
    total = mp.Value("i", 0, lock=False)
    workers = [mp.Process(target=add, args=(lock, total))
               for _ in range(WORKERS)]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join(60)
        assert worker.exitcode == 0, f"lock worker exit {worker.exitcode}"
    assert total.value == WORKERS * ROUNDS, f"lock total {total.value}"
    print("mp_lock=ok", flush=True)

    queue = mp.Queue()
    producers = [mp.Process(target=produce,
                            args=(queue, n * ITEMS // 2, ITEMS // 2))
                 for n in range(2)]
    for producer in producers:
        producer.start()
    got = sorted(queue.get(timeout=30) for _ in range(ITEMS))
    for producer in producers:
        producer.join(60)
        assert producer.exitcode == 0, f"producer exit {producer.exitcode}"
    assert got == list(range(ITEMS)), "queue items"
    print("mp_queue=ok", flush=True)

    with mp.Pool(WORKERS) as pool:
        squares = pool.map(square, range(100))
    assert squares == [x * x for x in range(100)], "pool squares"
    print("mp_pool=ok", flush=True)

    print("mp=ok", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
