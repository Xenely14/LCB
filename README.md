![LCB — Lightweight Compiler Backend](docs/assets/lcb.svg)

**A small, fast, optimizing compiler backend with a built-in cross-platform linker, written in C11.**

[Quick start](#quick-start) · [Examples](examples/README.md) · [Targets](#targets) · [Test results](docs/VALIDATION.md) · [IR reference](docs/IR.md) · [C API](src/backend.h) · [Compiler guide](docs/GUIDE.md)

LCB turns typed intermediate representation into native code. Feed it a text file or construct a module through the [C builder](src/build.h). One build of LCB can produce objects, archives, executables and shared libraries for **13 targets**.

<table>
  <tr>
    <th width="33%"><a href="examples/raytrace/render.ir">CPU ray tracer</a></th>
    <th width="33%"><a href="examples/mandelbrot/render.ir">Mandelbrot set</a></th>
    <th width="33%"><a href="examples/raylib">raylib cube</a></th>
  </tr>
  <tr>
    <td><a href="docs/assets/raytrace.png"><img alt="Four reflective spheres on a tiled floor" src="docs/assets/raytrace.png"></a></td>
    <td><a href="docs/assets/mandelbrot.png"><img alt="A deep zoom into the Mandelbrot set" src="docs/assets/mandelbrot.png"></a></td>
    <td><a href="docs/assets/raylib.png"><img alt="A frame from the Windows raylib demo" src="docs/assets/raylib.png"></a></td>
  </tr>
</table>

The [ray tracer](examples/README.md#cpu-rendering) computes reflections and soft shadows. The fractal renderer uses double precision arithmetic. Both produce the entire image in IR, with Python handling the PNG file. The [raylib example](examples/raylib) links the same scene twice, once against a static library and once against a DLL.

## More examples

- [Build 52 files from one project](examples/README.md#cross-compilation). Compile a function once per target, put the object in a static archive, link a program against it and export the same function from a shared library.
- [Check object lifetimes](examples/README.md#closures-and-memory). A closure retains a captured value. The host checks allocation, release and cleanup across 12,000 calls at each optimization level.
- [Compare the generated instructions](examples/README.md#instruction-selection). See how argument registers and arithmetic change across the Windows and System V ABIs, ARM64 and RISC-V.

## Quick start

Build the compiler once on your machine.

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

The program exits with **42** and prints nothing. LCB provides the entry point with `--standalone`. This example needs no target SDK. To use libc or a platform framework, supply the matching startup files and libraries as shown in the [linking guide](docs/GUIDE.md#cross-compiling-with-the-built-in-linker).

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

[Architecture](docs/ARCHITECTURE.md) · [Validation](docs/VALIDATION.md) · [Platform details](docs/GUIDE.md#platform-details) · [Benchmarks](tests/bench) · [Roadmap](docs/ROADMAP.md)
