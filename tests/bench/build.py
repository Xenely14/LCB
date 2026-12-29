"""Time the LCB command line on the same generated program in several forms."""
import argparse
import csv
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time

from runtime import native_target

OUTPUT = Path(__file__).resolve().parents[2] / "build" / "bench"
BACKEND = OUTPUT.parent / ("lcb.exe" if sys.platform == "win32" else "lcb")


def generate(root, members, windows):
    # Every archive member is needed. A long call sequence keeps main's
    # register pressure low and makes the expected answer easy to check.
    declarations, modules = [], []
    main = ["export fn i32 $main() {", "@entry:", "    %v = copy i32 1"]
    value = 1
    export = " dllexport" if windows else ""
    for member in range(members):
        functions = []
        for i in range(8 * member + 1, 8 * member + 9):
            declarations.append(f"extern fn i32 $f{i}(i32)")
            main.append(f"    %v = call i32 $f{i}(i32 %v)")
            value = value + i if value & 1 else value ^ i
            functions.append(f"""export fn i32 $f{i}(i32 %x) noinline{export} {{
@entry:
    %bit = and i32 %x, 1
    %odd = ne i32 %bit, 0
    br %odd, @add, @xor
@add:
    %a = add i32 %x, {i}
    ret %a
@xor:
    %b = xor i32 %x, {i}
    ret %b
}}
""")
        modules.append("".join(functions))
    main.extend([f"    %check = xor i32 %v, {value ^ 42}", "    ret %check", "}", ""])
    program = "".join(modules) + "\n".join(main)
    (root / "program.ir").write_bytes(program.encode("ascii"))
    (root / "main.ir").write_bytes("\n".join(declarations + main).encode("ascii"))
    for i, module in enumerate(modules):
        (root / f"m{i}.ir").write_bytes(module.encode("ascii"))
    return len(program)


def measure(args, root):
    windows = "windows" in args.target
    size = generate(root, args.members, windows)
    driver = [args.backend.resolve(), "--target", args.target]
    obj = ".obj" if windows else ".o"
    exe = ".exe" if windows else ""
    archive = "mix.lib" if windows else "libmix.a"
    shared = "mix.dll" if windows else "libmix.dylib" if "macos" in args.target else "libmix.so"
    objects = [f"m{i}{obj}" for i in range(args.members)]

    def compile(*flags):
        subprocess.run([*driver, *flags], cwd=root, check=True)

    for i, name in enumerate(objects):
        compile("-O1", "--object", f"m{i}.ir", "-o", name)
    compile("-O1", "--object", "main.ir", "-o", "main" + obj)
    cases = {
        "check": ["--check", "program.ir"],
        "object-O0": ["-O0", "--object", "program.ir", "-o", "raw" + obj],
        "object-O1": ["-O1", "--object", "program.ir", "-o", "opt" + obj],
        "build-O1": ["-O1", "--link", "--standalone", "program.ir", "-o", "single" + exe],
        "archive": ["--archive", *objects, "-o", archive],
        "link-archive": ["--link", "--standalone", "main" + obj, archive, "-o", "linked" + exe],
        "link-shared": ["--link", "--shared", *objects, "-o", shared],
    }
    # The untimed first pass also builds the archive used by the link case.
    for flags in cases.values():
        compile(*flags)
    samples = {name: [] for name in cases}
    for i in range(args.samples):
        for name in (cases if i % 2 == 0 else reversed(cases)):
            start = time.perf_counter_ns()
            compile(*cases[name])
            samples[name].append((time.perf_counter_ns() - start) / 1e6)
    if args.run:
        for name in ("single", "linked"):
            status = subprocess.run([root / (name + exe)], timeout=15).returncode
            if status != 42:
                raise SystemExit(f"{name} returned {status}, expected 42")
        print("Both executables returned 42.")
    print(f"{args.target}, {args.members * 8 + 1} functions, {size} IR bytes, {args.members} members")
    print(f"{'Stage':<16} {'Median ms':>10} {'Bytes out':>12}")
    with (OUTPUT / f"build-{args.target}.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["stage", "sample", "ms", "output_bytes", "members", "ir_bytes"])
        for name, times in samples.items():
            n = (root / cases[name][-1]).stat().st_size if name != "check" else 0
            print(f"{name:<16} {statistics.median(times):10.3f} {n:12}")
            writer.writerows((name, i, ms, n, args.members, size) for i, ms in enumerate(times, 1))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend", type=Path, default=BACKEND)
    parser.add_argument("--target", default=native_target())
    parser.add_argument("--members", type=int, default=64, help="archive members with eight functions each")
    parser.add_argument("--samples", type=int, default=9)
    parser.add_argument("--run", action="store_true", help="run both outputs on a matching host")
    args = parser.parse_args()
    if args.samples < 1 or not 1 <= args.members <= 512:
        parser.error("use positive samples and 1 to 512 members")
    OUTPUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUTPUT) as work:
        measure(args, Path(work))


if __name__ == "__main__":
    main()
