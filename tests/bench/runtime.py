"""Compare LCB and Clang kernels in one native process."""

import argparse
import math
from pathlib import Path
import platform
import shlex
from statistics import median
import subprocess


def native_target():
    machine = platform.machine().lower()
    arch = {"amd64": "x86_64", "arm64": "aarch64", "i386": "x86_32", "i686": "x86_32"}.get(machine, machine)
    system = platform.system().lower()
    if system == "darwin":
        system = "macos"
    return f"{arch}-{system}"


def main():
    source = Path(__file__).resolve().parent
    output = source.parent.parent / "build" / "bench"
    suffix = ".exe" if platform.system() == "Windows" else ""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend", type=Path, default=output.parent / f"lcb{suffix}")
    parser.add_argument("--cc", default="clang", help="native Clang command, including any wrapper")
    parser.add_argument("--target", default=native_target(), help="LCB target matching the Clang ABI")
    args = parser.parse_args()
    output.mkdir(parents=True, exist_ok=True)
    obj = output / "kernels.o"
    exe = output / f"runtime{suffix}"
    cc = shlex.split(args.cc)
    print(subprocess.check_output([*cc, "--version"], text=True).splitlines()[0], flush=True)
    subprocess.run([str(args.backend.resolve()), "--target", args.target, "--object", "-O1",
                    str(source / "kernels.ir"), "-o", str(obj)], check=True)
    subprocess.run([*cc, "-std=c11", "-O2", "-ffp-contract=off", "-Wall", "-Wextra", "-Werror",
                    str(source / "runner.c"), str(source / "kernels.c"), str(obj), "-o", str(exe)],
                   check=True)
    csv = subprocess.check_output([str(exe)], text=True)
    (output / "runtime.csv").write_text("kernel,compiler,ms\n" + csv, encoding="ascii")
    samples = {}
    for line in csv.splitlines():
        kernel, compiler, elapsed = line.split(",")
        samples.setdefault(kernel, {}).setdefault(compiler, []).append(float(elapsed))
    ratios = []
    print(f"{'Kernel':<20} {'Clang ms':>9} {'LCB ms':>9} {'LCB / Clang':>12}")
    for kernel, variants in samples.items():
        clang = median(variants["clang"])
        lcb = median(variants["lcb"])
        ratio = clang / lcb
        ratios.append(ratio)
        print(f"{kernel:<20} {clang:9.3f} {lcb:9.3f} {ratio:12.1%}")
    print(f"Geometric mean {math.exp(sum(map(math.log, ratios)) / len(ratios)):.1%}")


if __name__ == "__main__":
    main()
