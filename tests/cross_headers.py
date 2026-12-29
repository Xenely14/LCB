"""Check tests/cross.sh outputs without a target SDK, loader or third-party parser."""
from pathlib import Path
from struct import unpack_from
import subprocess


def u16(data, offset):
    return unpack_from("<H", data, offset)[0]


def u32(data, offset):
    return unpack_from("<I", data, offset)[0]


def check_elf(cpu, system, obj, exe, shared):
    machine = {"x86_64": 62, "x86_32": 3, "aarch64": 183, "riscv64": 243}[cpu]
    small = cpu == "x86_32"
    for image, kind in ((obj, 1), (exe, 2), (shared, 3)):
        assert image[:4] == b"\x7fELF" and image[4] == (1 if small else 2) and image[5] == 1
        assert u16(image, 16) == kind and u16(image, 18) == machine
    assert exe[7] == {"freebsd": 9, "openbsd": 12}.get(system, 0)
    if system == "netbsd":
        assert b"NetBSD\0" in exe
    start = u32(exe, 28 if small else 32)
    size, count = unpack_from("<HH", exe, 42 if small else 54)
    types = set()
    for offset in range(start, start + size * count, size):
        tag = u32(exe, offset)
        types.add(tag)
        if tag == 1:  # Every PT_LOAD needs nonzero p_memsz, including in data-free programs.
            assert u32(exe, offset + (20 if small else 40)) > 0
    assert 1 in types
    if system == "openbsd":
        assert 0x65A3DBE9 in types


def check_imports(exe, small):
    optional = u32(exe, 60) + 24
    directories = optional + (96 if small else 112)
    first = directories + 16 * 8
    for index in range(u16(exe, optional - 18)):
        section = first + index * 40
        if exe[section:section+8].rstrip(b"\0") == b".idata":
            rva, raw = u32(exe, section + 12), u32(exe, section + 20)
            assert u32(exe, raw) == 6
            imports = u32(exe, directories + 8)
            assert imports == rva + (4 if small else 8)
            assert u32(exe, raw + imports - rva + 16) == u32(exe, directories + 12 * 8)
            return
    raise AssertionError("missing .idata")


def check(target):
    cpu, system = target.split("-")[:2]
    root = Path("build/cross") / target
    obj = (root / "main.o").read_bytes()
    exe = (root / "program.exe").read_bytes()
    if system == "windows":
        machine = {"x86_64": 0x8664, "x86_32": 0x14C, "aarch64": 0xAA64}[cpu]
        assert u16(obj, 0) == machine
        check_imports(exe, cpu == "x86_32")
        for image, dll in ((exe, False), ((root / "compute.dll").read_bytes(), True)):
            offset = u32(image, 60)
            assert image[:2] == b"MZ" and image[offset:offset+4] == b"PE\0\0"
            assert u16(image, offset + 4) == machine
            assert bool(u16(image, offset + 22) & 0x2000) == dll
            assert u16(image, offset + 24) == (0x10B if cpu == "x86_32" else 0x20B)
    elif system == "macos":
        machine = {"x86_64": 0x1000007, "aarch64": 0x100000C}[cpu]
        for image, kind in ((obj, 1), (exe, 2), ((root / "libcompute.dylib").read_bytes(), 6)):
            assert u32(image, 0) == 0xFEEDFACF and u32(image, 4) == machine and u32(image, 12) == kind
    else:
        check_elf(cpu, system, obj, exe, (root / "libcompute.so").read_bytes())


targets = subprocess.check_output(["build/lcb", "--list-targets"], text=True).splitlines()
for name in targets:
    try:
        check(name)
    except AssertionError as error:
        raise AssertionError(f"incorrect image for {name}") from error
print(f"Verified object, executable and shared library headers for {len(targets)} targets")
