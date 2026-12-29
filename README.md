![LCB — Lightweight Compiler Backend](docs/assets/lcb.svg)

**A small, fast, optimizing compiler backend with a built-in cross-platform linker, written in C11.**

[Quick start](#quick-start) · [Targets](#targets) · [Compiler guide](docs/GUIDE.md) · [IR reference](docs/IR.md) · [C API](src/backend.h) · [Architecture](docs/ARCHITECTURE.md)

LCB turns typed intermediate representation into native code. A frontend can send text to the CLI or construct a module with the [C builder](src/build.h). The same compiler can emit assembly, write objects, package archives and link executables or shared libraries for **13 targets**.

## Quick start

Build the compiler once on your machine.

| Host | Build LCB | List targets |
| --- | --- | --- |
| Linux or macOS | `make -j4` | `build/lcb --list-targets` |
| Windows with MSVC | `.\build.ps1 -Msvc` | `.\build\lcb.exe --list-targets` |
| Windows with Zig | `.\build.ps1` | `.\build\lcb.exe --list-targets` |
| FreeBSD, NetBSD or OpenBSD | `gmake -j4` | `build/lcb --list-targets` |

Save this program as [`answer.ir`](examples/standalone/answer.ir), or use the copy in the repository.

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

| System | Target names | Object | Static library | Executable | Shared library |
| --- | --- | --- | --- | --- | --- |
| Linux | `x86_64-linux` · `x86_32-linux` · `aarch64-linux` · `riscv64-linux` | ELF | `.a` | ELF | `.so` |
| Windows | `x86_64-windows` · `x86_32-windows` · `x86_32-windows-gnu` · `aarch64-windows` | COFF | `.lib` | PE | `.dll` |
| macOS | `x86_64-macos` · `aarch64-macos` | Mach-O | `.a` | Mach-O | `.dylib` |
| BSD | `x86_64-freebsd` · `x86_64-netbsd` · `x86_64-openbsd` | ELF | `.a` | ELF | `.so` |

Run `--check` to validate IR or `--print` to inspect its canonical form. Omit the output mode for assembly. Use `--object`, `--archive`, `--link` and `--link --shared` for the four binary outputs.

[Platform details](docs/GUIDE.md#platform-details) · [Tests](tests) · [Benchmarks](tests/bench) · [Roadmap](docs/ROADMAP.md)
