"""Export one readable IR file per gallery program from the shared modules."""
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent / "build"
LCB = BUILD / ("lcb.exe" if sys.platform == "win32" else "lcb")
PROGRAMS = {
    "vortex": ("vortex/main", "vortex/step", "live/random", "live/window"),
    "maze": ("maze/main", "maze/flood", "live/random", "live/window"),
    "sand": ("sand/main", "sand/step", "live/window"),
    "raytrace": ("raytrace/main", "raytrace/render", "live/png"),
    "mandelbrot": ("mandelbrot/main", "mandelbrot/render", "live/png"),
    "cube-static": ("raylib/static", "raylib/cube"),
    "cube-dynamic": ("raylib/dynamic", "raylib/cube"),
}


def combine(parts):
    # The gallery modules use simple symbol names and single-line externs.
    # Drop only declarations whose definitions are now in this file.
    modules = [(path, (HERE / (path + ".ir")).read_text(encoding="utf-8")) for path in parts]
    defined = {name for _, text in modules for name in re.findall(r"^export [^$\n]+\$(\w+)", text, re.M)}
    for path, text in modules:
        yield f"# ---- {path}.ir ----"
        for line in text.splitlines():
            match = re.match(r"extern [^$]+\$(\w+)", line)
            if not match or match[1] not in defined:
                yield line
        yield ""


if __name__ == "__main__":
    directory = BUILD / "sources"
    directory.mkdir(parents=True, exist_ok=True)
    for name, parts in PROGRAMS.items():
        path = directory / (name + ".ir")
        path.write_bytes("\n".join(combine(parts)).encode("utf-8"))
        subprocess.run([LCB, "--check", path], check=True)
        print(path)
