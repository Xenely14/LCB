![LCB — Lightweight Compiler Backend](docs/assets/lcb.svg)

**A small, fast, optimizing compiler backend with a built-in cross-platform linker, written in C11.**

[Download](#prebuilt-binaries) · [Capabilities](#capabilities) · [Quick start](#quick-start) · [Live examples](#live-examples) · [Targets](#targets) · [Benchmarks](#benchmarks) · [Test results](docs/VALIDATION.md) · [IR reference](docs/IR.md) · [C API](src/backend.h)

LCB turns typed intermediate representation into native code. Feed it a text file or construct a module through the [C builder](src/build.h). One build of LCB can produce objects, archives, executables and shared libraries for **13 targets**.

## Live examples

<table>
  <tr>
    <th width="33%"><a href="examples/vortex/main.ir">Particle vortices</a></th>
    <th width="33%"><a href="examples/maze/main.ir">Shortest path</a></th>
    <th width="33%"><a href="examples/sand/main.ir">Falling sand</a></th>
  </tr>
  <tr>
    <td><a href="examples/README.md#particle-vortices"><img alt="Cyan and gold particles circulating in two interacting vortices" src="docs/assets/vortex.gif"></a></td>
    <td><a href="examples/README.md#shortest-path"><img alt="A teal wave explores a maze and traces a shortest path in gold" src="docs/assets/maze.gif"></a></td>
    <td><a href="examples/README.md#falling-sand"><img alt="Three streams of colored sand flow around obstacles and form layers" src="docs/assets/sand.gif"></a></td>
  </tr>
  <tr>
    <th><a href="examples/raytrace/main.ir">CPU ray tracer</a></th>
    <th><a href="examples/mandelbrot/main.ir">Mandelbrot set</a></th>
    <th><a href="examples/raylib/cube.ir">raylib cube</a></th>
  </tr>
  <tr>
    <td><a href="docs/assets/raytrace.png"><img alt="Four reflective spheres on a tiled floor" src="docs/assets/raytrace.png"></a></td>
    <td><a href="docs/assets/mandelbrot.png"><img alt="A deep zoom into the Mandelbrot set" src="docs/assets/mandelbrot.png"></a></td>
    <td><a href="docs/assets/raylib.png"><img alt="A frame from the Windows raylib demo" src="docs/assets/raylib.png"></a></td>
  </tr>
</table>

All six programs are written in **LCB IR**, from `main` to the drawing calls or the PNG writer. The titles above link to the entry points. [Explore the source modules](examples/README.md#gallery-source-code) or [export one complete .ir file per program](examples/README.md#single-file-examples).

The first row calls GLFW and OpenGL directly from [window.ir](examples/live/window.ir). Drag to move the vortices, pick a destination or pour sand. **Space** pauses, **R** resets and **Esc** closes the window.

On Windows x64, put [LCB](#quick-start) in `build/lcb.exe`. With MSVC and the Windows SDK installed, run these commands from the repository root in PowerShell 7.

```powershell
.\examples\live\build.ps1
.\build\live\vortex.exe
```

On Linux with glibc, install the GLFW and OpenGL development libraries, then run `make -j4 live` and `./build/live/vortex`. Replace `vortex` with `maze` or `sand` to try the other two. [Check the pixels](examples/README.md#check-the-pixels) · [Record a GIF](examples/README.md#record-a-gif)

<details>
<summary>Render the two still images or build both Windows versions of the cube</summary>

The same build produces the [ray tracer](examples/raytrace/render.ir) and [Mandelbrot renderer](examples/mandelbrot/render.ir). Both save a 1280 × 720 RGB image through [png.ir](examples/live/png.ir). On Windows, run

```powershell
.\build\live\raytrace.exe build/raytrace.png
.\build\live\mandelbrot.exe build/mandelbrot.png
```

On Linux, `make stills` builds just these two programs without GLFW. Run `./build/live/raytrace build/raytrace.png` or `./build/live/mandelbrot build/mandelbrot.png`.

The [raylib example](examples/raylib) links the same scene against a static library and a DLL on Windows x64.

```powershell
.\examples\raylib\build.ps1
.\examples\raylib\build\cube-static.exe
.\examples\raylib\build\cube-dynamic.exe
```

</details>

## One function on three CPUs

[This function](examples/codegen/mix.ir) returns `x * y + bias`. On ARM64 the two arithmetic operations fit in one instruction.

```llvm
export fn i32 $mix(i32 %x, i32 %y, i32 %bias) {
@entry:
    %product = mul i32 %x, %y
    %result = add i32 %product, %bias
    ret %result
}
```

| Target | Arithmetic from `-O1` |
| --- | --- |
| `aarch64-linux` | `madd w0, w0, w1, w2` |
| `x86_64-windows` | `imull %edx, %eax`<br>`addl %r8d, %eax` |
| `riscv64-linux` | `mulw x5, x10, x11`<br>`addw x5, x5, x12` |

<details>
<summary>Print the full assembly or call the function from Python</summary>

Change the target to inspect register choices, stack setup and return instructions.

```sh
./build/lcb --target aarch64-linux -O1 examples/codegen/mix.ir
./build/lcb --target x86_64-windows -O1 examples/codegen/mix.ir
./build/lcb --target riscv64-linux -O1 examples/codegen/mix.ir
```

The [portable example](examples/README.md#cross-compilation) puts `mix` into a static archive and a shared library. On Windows x64 with 64-bit Python, try

```powershell
python examples/demo.py portable --run x86_64-windows
```

On Linux x64, use `python3 examples/demo.py portable --run x86_64-linux`. The executable calls `mix(6, 7, 0)`. Python loads the shared library and calls `mix(5, 8, 2)`. Both return **42**.

</details>

## Capabilities

| Stage | What LCB can do |
| --- | --- |
| Frontend | Parse [typed IR](docs/IR.md) or [build a module in memory](examples/README.md#embedding-lcb-in-c). Verify operand types and control flow, print IR and emit object bytes through the C API. |
| Data | Work with integers from `i1` through `i128`, pointer-sized integers, `f32`, `f64`, pointers, arrays, structs and unions. |
| Calls | Call C functions, pass aggregates, use variadic arguments and indirect calls, and pass a closure environment. See the [ABI details](docs/GUIDE.md#platform-details) for target limits. |
| Memory | Allocate stack storage, address globals and thread-local data, copy and fill memory, and use [atomic operations](docs/IR.md#atomics) including compare-exchange and fences. |
| Optimization | At `-O1`, construct SSA, promote eligible stack slots, inline calls, fold constants, eliminate repeated computations and move invariant work out of loops. |
| Code generation | Emit assembly or native objects for x86, x86-64, ARM64 and RISC-V 64. Direct object output needs no external assembler. Use assembly output for inline instructions outside the built-in encoders. |
| Linking | Build static archives, executables and shared libraries with the built-in linker. Combine IR, objects and libraries in one link. Use `--sysroot` for target files. |

## More examples

[Browse all examples and commands](examples/README.md)

- [Embed LCB in a C frontend](examples/README.md#embedding-lcb-in-c). Build a function and write an executable without creating an IR file or an object file.
- [Share a counter across four threads](examples/README.md#atomic-counter). Load a native library and check a million atomic increments at both optimization levels.
- [Build 52 files from one project](examples/README.md#cross-compilation). Compile a function once per target, put the object in a static archive, link a program against it and export the same function from a shared library.
- [Check object lifetimes](examples/README.md#closures-and-memory). A closure retains a captured value. The host checks allocation, release and cleanup across 12,000 calls at each optimization level.
- [Compare the generated instructions](examples/README.md#instruction-selection). See how argument registers and arithmetic change across the Windows and System V ABIs, ARM64 and RISC-V.

## Quick start

### Prebuilt binaries

[Download v0.1.0](https://github.com/Xenely14/LCB/releases/tag/v0.1.0) for the machine that **runs LCB**. Every build can generate code for all [13 targets](#targets).

| Host | Archives |
| --- | --- |
| Windows | [x64](https://github.com/Xenely14/LCB/releases/download/v0.1.0/lcb-v0.1.0-x86_64-windows.zip) · [x86](https://github.com/Xenely14/LCB/releases/download/v0.1.0/lcb-v0.1.0-x86_32-windows.zip) |
| Linux | [x64](https://github.com/Xenely14/LCB/releases/download/v0.1.0/lcb-v0.1.0-x86_64-linux.tar.gz) · [ARM64](https://github.com/Xenely14/LCB/releases/download/v0.1.0/lcb-v0.1.0-aarch64-linux.tar.gz) · [x86](https://github.com/Xenely14/LCB/releases/download/v0.1.0/lcb-v0.1.0-x86_32-linux.tar.gz) · [RISC-V 64](https://github.com/Xenely14/LCB/releases/download/v0.1.0/lcb-v0.1.0-riscv64-linux.tar.gz) |

Check the archive against [SHA256SUMS](https://github.com/Xenely14/LCB/releases/download/v0.1.0/SHA256SUMS), extract it and open the extracted folder. The compiler, a sample program and instructions are included. Run the following in PowerShell on Windows.

```powershell
.\lcb.exe -O1 --link --standalone answer.ir -o answer.exe
.\answer.exe
$LASTEXITCODE
```

On Linux use the same sample.

```sh
./lcb -O1 --link --standalone answer.ir -o answer
./answer
echo $?
```

Both commands build a program that returns **42**. No SDK or C toolchain is needed for this example. The [validation notes](docs/VALIDATION.md#release-archives) describe how each archive was tested.

### Build from source

Run these commands from the repository root.

| Host | Build LCB | List targets |
| --- | --- | --- |
| Linux or macOS | `make -j4` | `build/lcb --list-targets` |
| Windows with MSVC | `.\build.ps1 -Msvc` | `.\build\lcb.exe --list-targets` |
| Windows with Zig | `.\build.ps1` | `.\build\lcb.exe --list-targets` |
| FreeBSD, NetBSD or OpenBSD | `gmake -j4` | `build/lcb --list-targets` |

The [included program](examples/standalone/answer.ir) multiplies two integers and returns the product as its exit status.

```llvm
export fn i32 $main() {
@entry:
    %answer = mul i32 6, 7
    ret %answer
}
```

On Windows, build a local executable and an ARM64 Linux executable from the same input.

```powershell
.\build\lcb.exe -O1 --link --standalone examples/standalone/answer.ir -o build/answer.exe
.\build\answer.exe
$LASTEXITCODE
.\build\lcb.exe --target aarch64-linux -O1 --link --standalone examples/standalone/answer.ir -o build/answer-linux
```

On Linux, macOS or BSD, build for the host and cross-compile for Windows.

```sh
build/lcb -O1 --link --standalone examples/standalone/answer.ir -o build/answer
./build/answer
echo $?
build/lcb --target x86_64-windows -O1 --link --standalone examples/standalone/answer.ir -o build/answer.exe
```

The program exits with **42** and prints nothing. LCB provides the entry point with `--standalone`. To use libc or a platform framework, supply the matching startup files and libraries as shown in the [linking guide](docs/GUIDE.md#cross-compiling-with-the-built-in-linker).

## Targets

[See where each target ran](docs/VALIDATION.md) and which platforms still need a native loader check.

| System | Target names | Object | Static library | Executable | Shared library |
| --- | --- | --- | --- | --- | --- |
| Linux | `x86_64-linux` · `x86_32-linux` · `aarch64-linux` · `riscv64-linux` | ELF | `.a` | ELF | `.so` |
| Windows | `x86_64-windows` · `x86_32-windows` · `x86_32-windows-gnu` · `aarch64-windows` | COFF | `.lib` | PE | `.dll` |
| macOS | `x86_64-macos` · `aarch64-macos` | Mach-O | `.a` | Mach-O | `.dylib` |
| BSD | `x86_64-freebsd` · `x86_64-netbsd` · `x86_64-openbsd` | ELF | `.a` | ELF | `.so` |

Run `--check` to validate IR or `--print` to inspect its canonical form. Omit the output mode for assembly. Use `--object`, `--archive`, `--link` and `--link --shared` for the four binary outputs.

## Inside LCB

![From the IR parser to the native linker](docs/assets/pipeline.svg)

| Directory | Responsibility |
| --- | --- |
| [`src/ir`](src/ir) | Parse, build, verify and print typed IR. |
| [`src/optimize`](src/optimize) | Construct SSA, inline calls, fold constants and move loop invariants. |
| [`src/codegen`](src/codegen) | Lower instructions, apply the target ABI, allocate registers and encode machine code. |
| [`src/object`](src/object) | Read and write ELF, COFF and Mach-O objects. |
| [`src/link`](src/link) | Resolve symbols, process archives, apply relocations and build native images. |

The [CLI](src/main.c) and [C API](src/backend.h) use the same [compilation driver](src/compile.c).

[Architecture](docs/ARCHITECTURE.md) · [Validation](docs/VALIDATION.md) · [Platform details](docs/GUIDE.md#platform-details) · [Compiler guide](docs/GUIDE.md) · [Roadmap](docs/ROADMAP.md)

## Benchmarks

The [benchmark suite](tests/bench/README.md) measures command-line builds, archive creation, static and shared linking, five execution kernels and two CPU renderers. It checks program results and compares rendered pixels before reporting timings.

| One 513-function program | Windows x64 · Ryzen 5 5500U | Linux ARM64 · Raspberry Pi 5 |
| --- | ---: | ---: |
| Compile and link at `-O1` | 24.27 ms | 23.14 ms |
| Link from a main object and a 64-member archive | 15.71 ms | 2.37 ms |
| Standalone executable | 44,544 bytes | 30,824 bytes |

These are medians of nine warm runs on two different machines, including process startup and file I/O. See [measurements and commands](tests/bench/README.md) for the inputs, per-kernel results and limitations.

## Origins and license

[QBE](https://c9x.me/compile/) by Quentin Carbonneaux inspired the focus on a small, approachable backend. LCB uses its own IR, machine instruction representation, object writers and linker. See [project origins](docs/ORIGINS.md) for the source comparison.

LCB is available under the [MIT License](LICENSE). Keep the copyright and permission notice with copies or substantial portions of LCB. The [raylib example](examples/raylib) uses a separately [licensed library](examples/raylib/RAYLIB-LICENSE.txt).
