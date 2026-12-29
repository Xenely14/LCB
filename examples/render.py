"""Build the native renderer and put its scanlines in a PNG container."""
import csv
import ctypes as c
from statistics import median
import struct
import time
import zlib


def chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))


def renderer(library, width, height, view):
    draw = c.CDLL(str(library.resolve())).render
    draw.argtypes = [c.c_void_p, c.c_int, c.c_int, c.c_double, c.c_double, c.c_double, c.c_int, c.c_int]
    draw.restype = None
    scanlines = c.create_string_buffer(height * (1 + width * 3))

    def frame():
        draw(scanlines, width, height, *view)

    frame()
    return frame, scanlines


def render(libraries, output, width, height, view):
    # Warm up both variants before timing. The default renders just one frame.
    frames, buffers = zip(*(renderer(path, width, height, view) for path in libraries))
    if len(frames) == 2:
        times = [[], []]
        for sample in range(5):
            for i in ((1, 0) if sample % 2 else (0, 1)):
                start = time.perf_counter_ns()
                frames[i]()
                times[i].append((time.perf_counter_ns() - start) / 1e6)
            if buffers[0].raw != buffers[1].raw:
                raise SystemExit("Renderers produced different pixels")
        with output.with_suffix(".csv").open("w", newline="") as stream:
            writer = csv.writer(stream)
            writer.writerow(["sample", "O0_ms", "O1_ms"])
            writer.writerows(zip(range(1, len(times[0]) + 1), *times))
        for path, samples in zip(libraries, times):
            print(f"{path.name}  {median(samples):.2f} ms per frame at {width} x {height}")
    scanlines = buffers[-1]
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    output.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
                       + chunk(b"IDAT", zlib.compress(scanlines, 9)) + chunk(b"IEND", b""))
