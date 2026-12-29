"""Check the five native IR programs after make live or examples/live/build.ps1."""
import argparse
from hashlib import sha256
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
# Original 84-frame RGB24 captures, first automatic, then with scripted input.
FRAMES = {
    "maze": ("1f5ab1039b36fc207ed2f33b8329aca20c433db2908e5ffc043f3cea0e89b499",
             "4884f88c4917994feb49eeed927d8b8299a4cf6f7c4da690501cdd52e19de1c7"),
    "sand": ("e9e537e0950451eec271fb7db8d7d1916c15e66bd6fed37822dd1d13e2d761e8",
             "8336251689688eb7a8699c0982622641f0182f15933897ff610eca2e69296e53"),
    "vortex": ("caa45f1a457d32e2299b39a918fe01df6cad6dde268179e6578e81f0a42a39f2",
               "044c661a37dfa3fbf356e68c5ea0afecbd53d6661dfaf7b689a948f1de8e1402"),
}


def scanlines(path):
    # Both the reference and the IR encoder use RGB8 with filter type zero.
    png = path.read_bytes()
    if not png.startswith(b"\x89PNG\r\n\x1a\n"):
        raise ValueError(f"{path}: bad signature")
    i, data = 8, bytearray()
    while i < len(png):
        size, tag = struct.unpack_from(">I4s", png, i)
        end = i + 8 + size
        if zlib.crc32(png[i + 4:end]) != struct.unpack_from(">I", png, end)[0]:
            raise ValueError(f"{path}: bad {tag!r} CRC")
        if tag == b"IHDR" and png[i + 8:end] != struct.pack(">IIBBBBB", 1280, 720, 8, 2, 0, 0, 0):
            raise ValueError(f"{path}: unexpected image format")
        if tag == b"IDAT":
            data.extend(png[i + 8:end])
        if tag == b"IEND" and end + 4 == len(png):
            return zlib.decompress(data)
        i = end + 4
    raise ValueError(f"{path}: missing IEND")


def run(name, *args):
    exe = ROOT / "build/live" / (name + ".exe" if sys.platform == "win32" else name)
    subprocess.run([exe, *args], check=True, timeout=60)


def check(directory, gl):
    rgb = directory / "frames.rgb"
    for name, hashes in FRAMES.items():
        for flag, expected in zip(("--frames", "--drag"), hashes):
            run(name, flag, rgb)
            if sha256(rgb.read_bytes()).hexdigest() != expected:
                raise SystemExit(f"{name} {flag} differs from the original capture")
        if gl:
            run(name, "--check")
        print(f"{name} matched both 84-frame captures")
    for name in ("raytrace", "mandelbrot"):
        output = directory / (name + ".png")
        run(name, output)
        if scanlines(output) != scanlines(ROOT / "docs/assets" / output.name):
            raise SystemExit(f"{name} differs from the README")
        print(f"{name} matched all 1280 x 720 pixels")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--gl", action="store_true", help="also read back the OpenGL framebuffer")
    with tempfile.TemporaryDirectory() as work:
        check(Path(work), parser.parse_args().gl)
