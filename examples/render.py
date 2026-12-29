"""Build the native renderer and put its scanlines in a PNG container."""
import ctypes as c
import struct
import zlib


def chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))


def render(library, output, width, height, view):
    draw = c.CDLL(str(library.resolve())).render
    draw.argtypes = [c.c_void_p, c.c_int, c.c_int, c.c_double, c.c_double, c.c_double, c.c_int, c.c_int]
    draw.restype = None
    scanlines = c.create_string_buffer(height * (1 + width * 3))
    draw(scanlines, width, height, *view)
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    output.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
                       + chunk(b"IDAT", zlib.compress(scanlines, 9)) + chunk(b"IEND", b""))
