# Target validation

This page records which outputs were built and which programs actually ran. It is a snapshot of the checks used for the examples. The [manual workflow](../.github/workflows/runtime.yml) can repeat platform-specific tests on additional hosts.

## Execution

The [portable project](../examples/README.md#cross-compilation) returns 42 from a function in a static archive. A separate [stack test](../tests/run/inline_frame.ir) makes 32,768 calls with a 512-byte local buffer and expects exit code 0 at both `-O0` and `-O1`.

| Target | Execution environment | Observed result |
| --- | --- | --- |
| `x86_64-windows` | Windows x64 | EXE, DLL and stack test passed |
| `x86_32-windows` | Windows x64, WOW64 | EXE, DLL client and stack test passed |
| `x86_32-windows-gnu` | Windows x64, WOW64 | EXE, DLL client and stack test passed |
| `aarch64-linux` | Raspberry Pi running Linux | Executable, shared library and stack test passed |
| `x86_64-linux` | Linux 6.18 x86-64 guest and QEMU user mode | Executable and stack test passed |
| `x86_32-linux` | Linux 6.18 x86-64 guest with 32-bit support and QEMU user mode | Executable and stack test passed |
| `riscv64-linux` | QEMU user mode on ARM64 Linux | Executable and stack test passed |
| `x86_64-freebsd` | FreeBSD 14.4 guest, QEMU TCG | Executable and stack test passed |
| `x86_64-netbsd` | NetBSD 11.1 guest, QEMU with WHPX | Executable and stack test passed |
| `x86_64-openbsd` | OpenBSD 8.0 guest, QEMU with WHPX | Executable and stack test passed |
| `x86_64-macos` | CPU emulation only | Correct results from generated code. macOS loader untested |
| `aarch64-macos` | CPU emulation only | Correct results from generated code. macOS loader untested |
| `aarch64-windows` | CPU emulation only | Correct results from generated code. Windows ARM64 loader untested |

The Linux and BSD guest checks ran binaries built on Windows. The guests also ran a [callback](../tests/valid/reachable.ir) and [wide integer division](../tests/run/odd_wide_division.ir). The 32-bit Windows DLL clients come from [the cross-build suite](../tests/cross.sh).

For the last three rows, a local Unicorn harness executed compiled instructions up to the return from the entry function. The ARM64 Windows check used `--entry main`. This leaves OS startup, loader behavior, system libraries and platform services unverified. A successful CPU check alone cannot establish that an executable will launch on the target OS.

## Cross-build consistency

Three builds of the compiler were used for the same inputs.

- Windows x64 with MSVC
- Windows x64 with Zig
- ARM64 Linux with GCC

All three produced **52 byte-identical example files** across the 13 targets. The comparison covered one object, archive, executable and shared library per target. A second comparison matched **91 files** in the per-target directories under `build/cross/`. [Header checks](../tests/cross_headers.py) verified the target architecture and binary format.

Both renderers and the closure example linked as shared libraries at both optimization levels for every target, covering 78 builds. Runtime checks of these libraries used Windows x64 and Linux ARM64.

The two [CPU renderers](../examples/README.md#cpu-rendering) produced identical uncompressed scanlines on Windows x64 and Linux ARM64 at both optimization levels. PNG file sizes can differ between zlib builds. For each optimization level, the closure example observed 8,000 allocations, 8,000 destructor calls and no live objects after 12,000 calls. The static and dynamic raylib programs each rendered distinct frames on Windows x64.

## Reproduce the checks

Build [LCB](../README.md#quick-start) and use the repository root as the working directory. Pass only targets your host can execute to `cross.sh`. With no arguments it still builds every target.

```sh
sh tests/cross.sh
python3 tests/cross_headers.py
python3 examples/demo.py portable
```

For example, on a Raspberry Pi with a 64-bit Linux system run

```sh
make test-cross test-atomics TEST_TARGET=aarch64-linux
python3 tests/integer_widths.py aarch64-linux
python3 examples/demo.py portable --run aarch64-linux
python3 examples/demo.py ownership
```

On a host with QEMU user mode installed, the integer test accepts a runner.

```sh
python3 tests/integer_widths.py riscv64-linux qemu-riscv64
```

On Windows x64 with MSVC, Zig and Git Bash available, run

```powershell
.\build.ps1 -Msvc -Test
bash tests/cross.sh x86_64-windows x86_32-windows x86_32-windows-gnu
python tests/cross_headers.py
python examples/demo.py portable --run x86_64-windows
python examples/demo.py ownership
```

See the [compiler guide](GUIDE.md) for additional ABI, TLS, system library and linker tests.
