"""Run the LCB examples from the repository root with Python 3."""
import argparse
import ctypes
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent / "build"
SCENES = ("maze", "sand", "vortex")
WINDOWS = sys.platform == "win32"
LCB = BUILD / ("lcb.exe" if WINDOWS else "lcb")


def source(path, windows):
    # The examples expose one function each. Only PE needs a DLL export directive.
    if not windows:
        return path
    text = re.sub(r"(^export fn [^{]+\)) \{", r"\1 dllexport {", path.read_text(), flags=re.M)
    annotated = BUILD / (path.parent.name + "-windows.ir")
    annotated.write_text(text)
    return annotated


def library(example, name, level="-O1"):
    suffix = {"win32": ".dll", "darwin": ".dylib"}.get(sys.platform, ".so")
    output = BUILD / (example + level + suffix)
    ir = source(HERE / example / name, WINDOWS)
    subprocess.run([LCB, level, "--link", "--shared", ir, "-o", output], check=True)
    return output


def build(target):
    directory = BUILD / "portable" / target
    directory.mkdir(parents=True, exist_ok=True)
    windows = "windows" in target
    obj = directory / ("mix.obj" if windows else "mix.o")
    archive = directory / ("mix.lib" if windows else "libmix.a")
    shared = directory / ("mix.dll" if windows else "libmix.dylib" if "macos" in target else "libmix.so")
    program = directory / ("answer.exe" if windows else "answer")

    def emit(output, *inputs):
        subprocess.run([LCB, "--target", target, "-O1", *inputs, "-o", output], check=True)

    emit(obj, "--object", source(HERE / "codegen" / "mix.ir", windows))
    emit(archive, "--archive", obj)
    emit(shared, "--link", "--shared", obj)
    emit(program, "--link", "--standalone", HERE / "portable" / "main.ir", archive)
    print(f"{target:23} {obj.name:10} {archive.name:12} {program.name:12} {shared.name}")
    return program, shared


def run(program, shared):
    status = subprocess.run([program], timeout=10).returncode
    mix = ctypes.CDLL(str(shared)).mix
    mix.argtypes = [ctypes.c_int32] * 3
    mix.restype = ctypes.c_int32
    result = mix(5, 8, 2)
    if status != 42 or result != 42:
        raise SystemExit(f"Expected 42 from each output, got {status} and {result}")
    print(f"{program.parent.name} returned 42 from the executable and the shared library.")


def portable(host):
    targets = subprocess.check_output([LCB, "--list-targets"], text=True).split()
    if host and host not in targets:
        raise SystemExit("Unknown host target. Run build/lcb --list-targets for the supported names.")
    outputs = {target: build(target) for target in targets}
    if host:
        run(*outputs[host])


def interactive(name, gif):
    program = BUILD / "live" / (name + ".exe" if WINDOWS else name)
    if not program.is_file():
        if WINDOWS:
            shell = shutil.which("pwsh") or "powershell.exe"
            cmd = [shell, "-NoProfile", "-File", HERE / "live/build.ps1", "-Examples", name]
        else:
            cmd = ["make", "build/live/" + name]
        subprocess.run(cmd, check=True, cwd=HERE.parent)
    if not gif:
        subprocess.run([program], check=True)
        return

    # The native executable writes the same pixels it uploads to OpenGL.
    output = BUILD / (name + ".gif")
    with tempfile.TemporaryDirectory(dir=BUILD) as work:
        rgb = Path(work) / "frames.rgb"
        subprocess.run([program, "--frames", rgb], check=True)
        cmd = [os.environ.get("FFMPEG", "ffmpeg"), "-loglevel", "error", "-y",
               "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", "288x162", "-r", "16",
               "-i", rgb, "-filter_complex", "split[a][b];[a]palettegen[p];[b][p]paletteuse=dither=none",
               "-loop", "0", output]
        try:
            subprocess.run(cmd, check=True)
        except FileNotFoundError:
            raise SystemExit("Install FFmpeg or set FFMPEG to its executable path to use --gif.")
    print(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("example", choices=[*SCENES, "portable", "atomic", "ownership", "mandelbrot", "raytrace"])
    parser.add_argument("--run", metavar="TARGET", help="run portable outputs matching the OS and Python ABI")
    parser.add_argument("--bench", action="store_true", help="compare -O0 and -O1 on a CPU renderer")
    parser.add_argument("--gif", action="store_true", help="record a live example to build/ with FFmpeg")
    args = parser.parse_args()
    if args.gif and args.example not in SCENES:
        parser.error("--gif needs a live example")
    if args.bench and args.example not in ("mandelbrot", "raytrace"):
        parser.error("--bench needs a CPU renderer")
    if args.run and args.example != "portable":
        parser.error("--run is only valid for portable")
    if args.example in SCENES:
        return interactive(args.example, args.gif)
    if not LCB.is_file():
        parser.error(f"Build LCB first or put the prebuilt compiler in build/{LCB.name}")
    if args.example == "portable":
        portable(args.run)
    elif args.example == "atomic":
        from atomic.counter import check
        for level in ("-O0", "-O1"):
            check(library("atomic", "counter.ir", level))
    elif args.example == "ownership":
        from ownership.probe import check
        if not __debug__:
            parser.error("run with Python assertions enabled")
        for level in ("-O0", "-O1"):
            check(library("ownership", "capture.ir", level))
    else:
        from render import render
        # Fractal center, span, iterations and palette offset, or camera height,
        # vertical offset, span, reflections and samples per axis.
        views = {"mandelbrot": (-0.74336, 0.13123, 0.0027, 480, 2690),
                 "raytrace": (1.51, -0.10, 1.14, 5, 2)}
        output = BUILD / (args.example + ".png")
        levels = ("-O0", "-O1") if args.bench else ("-O1",)
        libraries = [library(args.example, "render.ir", level) for level in levels]
        render(libraries, output, 1280, 720, views[args.example])
        print(output)


if __name__ == "__main__":
    main()
