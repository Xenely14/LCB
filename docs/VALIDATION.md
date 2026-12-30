# Target validation

This page records which outputs were built and which programs actually ran. It is a snapshot of the checks used for the examples. The [manual workflow](../.github/workflows/runtime.yml) can repeat platform-specific tests on additional hosts.

## Native static Qt on Windows x64

The [Qt integration test](../tests/windows/qt_static.cpp) links an MSYS2 UCRT64
BigObj translation unit, the MinGW runtime, Qt 5 Core, Gui, Widgets and the
Windows platform plugin with LCB. The executable starts a native application,
dispatches a timer and a button click, checks pixels painted into an image
and catches a C++ exception. It passed with Qt 5.15.19 and GCC 16.2 on Windows x64.
The test needs a Windows desktop session. Qt modules and the Windows plugin
come from `qt5-static`. The other MSYS2 packages are `gcc`, `zlib` and `zstd`.

```powershell
.\build.ps1 -Msvc
python tests/pe_gnu.py
.\tests\windows\qt_static.ps1 -Toolchain C:\msys64\ucrt64
```

The [portable PE tests](../tests/pe_gnu.py) need only LCB and Python. They
check archive selection, COMDAT size conflicts, GNU imports, C++ startup lists
and the exception directory across a section boundary. They run in `make test-cross`.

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

## Release archives

The [v0.1.0 prebuilt compilers](https://github.com/Xenely14/LCB/releases/tag/v0.1.0) run on six host architectures. Each compiler supports the same 13 output targets. The host checks used files unpacked from the release archives.

| Compiler host | How the compiler ran | Compiler file size |
| --- | --- | ---: |
| `x86_64-windows` | Windows x64 | 809,984 bytes |
| `x86_32-windows` | Windows x64 with WOW64 | 701,952 bytes |
| `aarch64-linux` | Raspberry Pi 5 | 673,984 bytes |
| `x86_64-linux` | QEMU user mode on ARM64 Linux | 744,440 bytes |
| `x86_32-linux` | QEMU user mode on ARM64 Linux | 778,644 bytes |
| `riscv64-linux` | QEMU user mode on ARM64 Linux | 661,160 bytes |

Each host listed all targets, verified the included IR, built the standalone sample and ran it with exit code 42. Every host also produced 52 files from the [portable example](../examples/README.md#cross-compilation). SHA-256 values matched across all six hosts for each file. The archive-linked example returned 42 on its corresponding host. This comparison checks cross-compilation consistency. The [execution table](#execution) covers operating system and loader tests separately.

To build the archives, use a regular Windows PowerShell session with Python 3.9+, Visual Studio x64/x86 C++ build tools and the standalone Zig distribution on `PATH`. The release used MSVC with the static CRT for Windows and Zig 0.16.0 with static musl for Linux.

```powershell
python tools/prebuild.py v0.1.0
```

The [packager](../tools/prebuild.py) writes ZIP and tar.gz archives and `SHA256SUMS` under `build/releases/v0.1.0/`. To make a subset, repeat `--host` with a name from the table. The checksums cover the archives produced by that invocation. Each archive includes the LCB license, a quick start and `answer.ir`. Linux archives also include the Zig and musl notices.

## Cross-build consistency

Three builds of the compiler were used for the same inputs.

- Windows x64 with MSVC
- Windows x64 with Zig
- ARM64 Linux with GCC

All three produced **52 byte-identical example files** across the 13 targets. The comparison covered one object, archive, executable and shared library per target. A second comparison matched **91 files** in the per-target directories under `build/cross/`. [Header checks](../tests/cross_headers.py) verified the target architecture and binary format.

Both renderers, the closure example and the [atomic counter](../examples/README.md#atomic-counter) linked as shared libraries at both optimization levels for every target, covering 104 builds. Runtime checks used Windows x64 and Linux ARM64. Four threads produced exactly 1,000,000 increments at both levels.

The [C frontend](../examples/embedding/frontend.c) produced byte-identical executables to the text driver for Windows x64 and Linux x64 and ARM64. The comparison used the same entry points in both paths. The Windows x64 and Linux ARM64 programs each returned 42 on their respective systems.

The two [CPU renderers](../examples/README.md#cpu-rendering) produced identical uncompressed scanlines on Windows x64 and Linux ARM64 at both optimization levels. PNG file sizes can differ between zlib builds. For each optimization level, the closure example observed 8,000 allocations, 8,000 destructor calls and no live objects after 12,000 calls. The static and dynamic raylib programs each rendered distinct frames on Windows x64.

## Interactive examples

The [complete IR examples](../examples/README.md#single-file-examples) include seven single-file programs because the cube has two linkage variants. All seven compiled to objects for 13 targets at `-O0` and `-O1` (182 object builds). On Windows x64 both the modular and single-file builds ran all seven programs. The two cube variants each produced distinct initial and later frames. The first frame of each matched its earlier Windows capture.

The five portable programs also ran on Linux ARM64 in both forms. Both hosts wrote identical PNGs through [png.ir](../examples/live/png.ir). The PNG streams use stored DEFLATE blocks and their decoded scanlines match the compressed gallery images.

The [vortex, maze and sand demos](../examples/README.md#interactive-examples) run as native OpenGL executables. The built-in linker produced all three on Windows x64 and ARM64 Linux. Each program ran two sequences of 84 frames, one automatic and one with scripted pointer input. All 504 RGB frames on each host matched the previous Python implementation byte for byte. The original GIFs were also reproduced without changing a byte.

| Host | OpenGL renderer | Framebuffer readback |
| --- | --- | --- |
| Windows x64 | AMD Radeon Graphics | 252 automatic frames matched at 864 × 486 |
| Raspberry Pi 5, ARM64 Linux | Mesa llvmpipe under Xvfb, software rendering | 252 automatic frames matched at 864 × 486 |

The `--check` mode reads the back buffer before swapping and checks every pixel against the nearest-neighbor expansion of the 288 × 162 source. The `--drag FILE` recording held the left button for frames 5 through 43 (zero-based), moving to `(5i mod 288, 7i mod 162)` at frame `i`. The input checks also covered a short click, pause, resume and reset.

The IR kernels were separately linked as shared libraries for all 13 targets at both optimization levels. The original checks compared maze distances against a reference breadth-first search, counted grains before and after each sand step and verified that an isolated vortex preserved the distance of each particle from its center.

## Reproduce the checks

After [building the gallery](../examples/README.md#build-and-run), run the [pixel checks](../tests/gallery.py) from the repository root. Omit `--gl` to run without a display.

```sh
python tests/gallery.py --gl
```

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
python3 examples/demo.py atomic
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
python examples/demo.py atomic
```

See the [compiler guide](GUIDE.md) for additional ABI, TLS, system library and linker tests.
