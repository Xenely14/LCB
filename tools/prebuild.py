"""Build the release archives from source. Run from a regular Windows terminal."""
import argparse
from hashlib import sha256
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import zipfile

WINDOWS = {"x86_64-windows": "x64", "x86_32-windows": "x86"}
LINUX = {"aarch64-linux": "aarch64", "x86_64-linux": "x86_64",
         "x86_32-linux": "x86", "riscv64-linux": "riscv64"}


def windows(host, work, sources):
    installer = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer"
    root = subprocess.check_output([installer / "vswhere.exe", "-latest", "-products", "*",
                                    "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                                    "-property", "installationPath", "-utf8"], encoding="utf-8").strip()
    if not root:
        raise SystemExit("Install the MSVC x64/x86 build tools.")
    vcvars = Path(root) / "VC/Auxiliary/Build/vcvarsall.bat"
    exe = work / "lcb.exe"
    # Keep compiler and linker inputs relative to the checkout.
    subprocess.run(f'call "{vcvars}" {WINDOWS[host]} >nul && '
                   f'cl /nologo /std:c11 /O2 /MT /utf-8 /MP /Isrc /D_CRT_SECURE_NO_WARNINGS '
                   f'/Fo{work}\\ /Fe{exe} {" ".join(sources)} /link /Brepro', shell=True, check=True)
    return {exe.name: exe}


def linux(host, work, sources):
    zig = Path(shutil.which("zig") or "zig").resolve()
    exe = work / "lcb"
    subprocess.run([zig, "cc", "-target", LINUX[host] + "-linux-musl", "-static", "-s", "-O2",
                    "-std=c11", "-Isrc", *sources, "-o", exe], check=True)
    return {"lcb": exe, "musl-COPYRIGHT": zig.parent / "lib/libc/musl/COPYRIGHT",
            "zig-LICENSE": zig.parent / "LICENSE"}


def build(host, sources):
    work = Path("build/prebuilt") / host
    work.mkdir(parents=True, exist_ok=True)
    return (windows if host in WINDOWS else linux)(host, work, sources)


def package(host, output, files):
    files.update({"LICENSE": Path("LICENSE"), "answer.ir": Path("examples/standalone/answer.ir"),
                  "README.txt": Path("tools/quickstart.txt")})
    name = f"lcb-{output.name}-{host}"
    if host in WINDOWS:
        path = output / (name + ".zip")
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
            for filename, source in files.items():
                archive.write(source, f"{name}/{filename}")
    else:
        path = output / (name + ".tar.gz")
        with tarfile.open(path, "w:gz") as archive:
            for filename, source in files.items():
                info = tarfile.TarInfo(f"{name}/{filename}")
                info.mode = 0o755 if filename == "lcb" else 0o644
                info.size = source.stat().st_size
                with source.open("rb") as stream:
                    archive.addfile(info, stream)
    return f"{sha256(path.read_bytes()).hexdigest()}  {path.name}\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("version", help="release tag, e.g. v0.1.0")
    parser.add_argument("--host", choices=[*WINDOWS, *LINUX], action="append")
    args = parser.parse_args()
    if not re.fullmatch(r"v\d+\.\d+\.\d+", args.version):
        parser.error("expected a vMAJOR.MINOR.PATCH tag")
    os.chdir(Path(__file__).resolve().parents[1])
    output = Path("build/releases") / args.version
    output.mkdir(parents=True, exist_ok=True)
    sources = sorted(str(path) for path in Path("src").rglob("*.c"))
    hosts = dict.fromkeys(args.host or [*WINDOWS, *LINUX])
    sums = [package(host, output, build(host, sources)) for host in hosts]
    (output / "SHA256SUMS").write_bytes("".join(sums).encode("ascii"))
    print("".join(sums), end="")


if __name__ == "__main__":
    main()
