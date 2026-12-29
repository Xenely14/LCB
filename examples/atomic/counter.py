"""Call native code on four threads and check the shared result after joining."""
from concurrent.futures import ThreadPoolExecutor
import ctypes
from threading import Barrier


def check(library):
    increment = ctypes.CDLL(str(library)).increment
    increment.argtypes = [ctypes.POINTER(ctypes.c_uint32), ctypes.c_uint32]
    increment.restype = None
    counter = ctypes.c_uint32()
    workers, count = 4, 250_000
    start = Barrier(workers)

    def run():
        start.wait(timeout=10)
        increment(ctypes.byref(counter), count)

    with ThreadPoolExecutor(workers) as pool:
        jobs = [pool.submit(run) for _ in range(workers)]
        for job in jobs:
            job.result()
    if counter.value != workers * count:
        raise SystemExit(f"Expected {workers * count} increments, got {counter.value}")
    print(f"{library.name} counted {counter.value:,} increments on {workers} threads")
