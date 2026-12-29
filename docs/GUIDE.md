# Compiler guide

A small compiler backend in C. LCB compiles IR to assembly, relocatable objects and linked binaries. Frontends can supply IR text or build IR directly through the C API. The parser builds an instruction index per module and reuses local name tables across functions. The driver sizes input buffers to the bytes read so that large sets of small object files stay compact.

**State:** LCB generates native objects, executables and shared libraries for the targets listed below. Its optimizer performs SSA construction, constant folding, inlining, loop-invariant code motion, common subexpression elimination and simple loop rotation. Programs can link against target startup objects, libraries and objects from C toolchains. See the [roadmap](ROADMAP.md) for milestones and verification.

The 64-bit targets share instruction selection for stack allocations, switches, high products and overflow checks. Both x86 encoders use short address displacements where possible. On x86-64, functions without fixed slots or folded addresses skip the address table. AArch64 uses multiply-add and multiply-subtract for adjacent integer operations and embeds encodable masks directly in `and`, `orr`, `eor` and `tst`. It chooses between `movz` and `movn` to minimize the number of `movk` instructions needed for other constants.

All targets share software population count, virtual register assignment and a graph-coloring allocator. It packs conflicts into bit masks, skips conflicts between fixed registers at calls, caches expensive merge checks and ranks spill candidates on demand. Assembly and object output share the removal of redundant moves and jumps. Wide integers use consecutive virtual registers, and only `phi` results reserve parallel-copy temporaries.

On x86-32, cdecl supports structures and unions by value in arguments, results and `vaarg`. Variadic functions use cdecl, and `va_list` can be forwarded between IR and C. `alloca` supports runtime element counts and explicit stack alignment. The backend emits position-independent ELF assembly by default, including thread-local storage for module definitions and external symbols. Closures support direct and indirect calls with all four calling conventions. Inline asm uses Intel syntax with integer and pointer register operands through 32 bits.

RISC-V supports 16-byte-aligned variadic aggregates and reading two-word integers from a C `va_list`. Named `f32` and `f64` arguments use the integer convention once the floating-point argument registers are occupied.

Integer `select` and `switch` support values through `i128` on all four architectures. Constant switches fold even when a case range crosses zero. Both x86 modes share comparison conditions and use a borrow chain for ordered comparisons across multiple words. The x86-64 object writer preserves offsets within global symbols in its relocations.

At `-O1` the optimizer follows function references that remain after folding branches and removing dead instructions. It preserves exported functions, functions with explicit sections and callbacks stored in data. An unreachable group of private functions no longer pulls its own dependencies into the program.

All targets walk the IR blocks in the same order and group phi inputs by predecessor. Switch cases that reach the same block share one set of copies.

The verifier only builds predecessor lists when it encounters a phi. The optimizer merges chains of jumps and renumbers phi inputs in one pass, so a large switch feeding one join avoids repeated scans of the same inputs.

Constant folding uses the selected target's width for `isize`. Global pointer initializers and both fields of `:str` also use the target width. Writable globals with all-zero bytes can use zero-fill storage, including aggregates containing null pointers and positive floating-point zero. Library callers can use `ir_optimize_for_target` when the target is known or `ir_optimize` to keep optimized IR portable.

The Win32 x86 target emits assembly and native i386 COFF. IR can link directly to executables and DLLs with static TLS and the MSVC C aggregate ABI. See stage 13 of the roadmap for the supported calling conventions and runtime tests.

AArch64 and RV64 share scalar floating-point arithmetic selection. Both support runtime counts and explicit stack alignment in `alloca`, including fresh storage on each iteration of a loop. Indirect calls preserve the callee pointer through argument setup.

x86-32 lowers `ctz`, `clz`, `popcount` and `bswap` through `i128`.

All architectures support naturally aligned atomic loads, stores, read-modify-write
operations and compare-exchange through 64 bits, plus pointer loads, stores and exchanges.
Arm64 and RV64 keep exclusive retry loops free of register spills.
`make test-atomics` runs the mixed C and IR contention test. Use `TEST_TARGET`,
`ATOMIC_CC` and `TEST_RUNNER` to cross-compile and run it.

## Building

| Where | Build | Build and test |
|---|---|---|
| Linux, macOS | `make` | `make test` (with sanitizers: `make asan`, fuzzer: `make fuzz`) |
| BSD with GNU make | `gmake` | `gmake test-cross` |
| Windows, PowerShell | `.\build.ps1` | `.\build.ps1 -Test` (Microsoft compiler: add `-Msvc`) |

Use `make -j4` for parallel compilation. The driver and test programs reuse backend object files. Make tracks header, compiler and flag changes, and keeps sanitizer objects separate. The Windows MSVC build compiles the shared sources once per invocation.

The full runtime suite defaults to x86-64 Linux or Windows. It uses `cc` on Linux and `zig cc` on Windows. Set `CC` to choose another compiler. After building the tests, select compatible fixtures and set `TEST_TARGET` to use another backend. Set `TEST_RUNNER` to prefix execution with an emulator when needed.

Run `python tests/integer_widths.py x86_64-windows` or `python3 tests/integer_widths.py x86_64-linux` to compare `i1` through `i128` with Python at both optimization levels. The checks include constant and variable shifts across word boundaries. The target may be followed by a runner, e.g. `python3 tests/integer_widths.py aarch64-linux qemu-aarch64`.

Round-trip tests and the fuzzer exercise assembly generation for every target and native object generation for the x86 targets, both with and without optimization. Set `LCB_OBJECT=1` to run compatible x86 Linux fixtures through native object generation. Fixtures with inline assembly use the assembly path.

```sh
TEST_TARGET=aarch64-linux build/run_programs tests/run/wide_memory.ir tests/run/odd_wide_division.ir
LCB_OBJECT=1 TEST_TARGET=x86_32-linux CC='zig cc -target x86-linux-musl -static' TEST_RUNNER=qemu-i386 \
  build/run_programs tests/run/x86_32_call_frame.ir tests/run/wide_memory.ir
TEST_TARGET=x86_32-linux CC='zig cc -target x86-linux-musl -static' TEST_RUNNER=qemu-i386 \
  python3 tests/abitest.py
```

With `LCB_OBJECT=1`, set `LCB_OWN_LINKER=1` to exercise the built-in linker on Linux x86-64 and i386. The runner obtains target CRT paths from `CC -print-file-name`. It uses a static runtime for ELF64 and shared glibc for ELF32. Fixtures that contain inline assembly pass through the toolchain assembler before linking.

Run the x86-32 shared library test on Linux with an i386 C toolchain and glibc runtime. Repeat with `-O0` to check both optimization modes.

```sh
build/lcb --target x86_32-linux --object -O1 tests/shared/i386_library.ir -o build/i386_library.o
cc -m32 -shared -Wl,-z,text build/i386_library.o -o build/i386_library.so
cc -m32 -rdynamic tests/shared/i386_client.c -pthread -ldl -o build/i386_client
build/i386_client ./build/i386_library.so
```

## Using

```
build/lcb program.ir -o program.s      # IR -> assembly
cc program.s -o program                    # assemble and link

build/lcb --object program.ir -o program.o   # IR -> object file, no assembler
cc program.o -o program                          # link
```

Run `build/lcb --list-targets` to list the supported targets. Select one with `--target`. The CLI defaults to the native target on supported hosts. Each target supports native object generation. `--check` verifies the file, and `--print` prints it in canonical form. These options also have a [C API](../src/backend.h).

Use `-O1 --print` to inspect optimized IR. In `tests/run/fold_edges.ir` the three calls and their switches fold to a loop starting with a total of 12. Inlining keeps local and block names distinct when a function is called repeatedly, even if its quoted name contains spaces. The printer adds unique suffixes as needed.

Use `--object -o file.o` to write a binary object directly. Without `-o`, the object goes to standard output in binary mode. Use a byte-preserving pipe for redirection.

| System | `--target` values |
| --- | --- |
| Linux | `x86_64-linux`, `x86_32-linux`, `aarch64-linux`, `riscv64-linux` |
| Windows | `x86_64-windows`, `x86_32-windows`, `x86_32-windows-gnu`, `aarch64-windows` |
| macOS | `x86_64-macos`, `aarch64-macos` |
| BSD | `x86_64-freebsd`, `x86_64-netbsd`, `x86_64-openbsd` |

A function's `section` and `align` attributes apply to assembly and native objects. Mach-O section names are at most 16 bytes. The emitter places code and read-only data in `__TEXT`, and writable data, relocatable pointers and TLS templates in `__DATA`. Declarations sharing an output section must agree on code, writability, TLS and zero-fill attributes. The compiler checks this for both output paths.

Named TLS data retains the TLS flag on ELF. For compatibility with system linker scripts, use names such as `.tdata.counter`. On Windows, `.tls` and `.tls$...` keep their spelling. Other TLS names gain the prefix `.tls$M` so the CRT includes them in the thread template.

IR symbols may use names such as `.LC0`. The compiler keeps generated labels and unwind records separate from user declarations. Floating-point constants in the read-only pool share storage only when their width and rounded bits match.

System V calls on x86-64 Linux support `i65`–`i128` arguments, results and `vaarg`, including C interoperability for `__int128`.
All targets support `switch` cases and ranges through `i128`.

`--link` runs the built-in linker and accepts IR, object files and libraries. Supply the startup objects and libraries required by the program. The Linux linker emits executables and shared libraries for x86-64, i386, AArch64 and RV64. The Windows linker emits PE executables and DLLs for x86-64, i386 and ARM64. It extracts COFF objects from static `.lib` files and resolves named imports directly from DLLs or import libraries. The macOS linker emits Mach-O executables and dylibs for x86-64 and ARM64. It accepts objects, static archives, thin `.dylib` files with exported symbol tables, and TAPI v4 `.tbd` files. For ARM64, the stub reader also accepts `arm64e-macos` imports, including the `libSystem.tbd` shipped with Zig. It collects exports directly in the document even when symbols precede their target list. ARM64 Mach-O images carry an ad hoc signature produced by the linker.

Use `-L dir` to add a library search directory and `-l name` to select a library. The linker checks directories in command-line order. In each directory it prefers `.so` to `.a` on ELF targets, `.dylib` and `.tbd` to `.a` on macOS, and `.lib` and import archives to `.dll` on Windows. Use `-l:filename` for an exact name such as `libc.so.6` or `libsupport.a`. Supply search directories for the target toolchain or SDK.

The ELF, PE and Mach-O linkers scan archive definitions in member order. A reference to an earlier member goes into a priority queue, so the linker can revisit just the matching definitions in the same order as a full rescan. Only selected objects need full decoding. A common symbol in a library can satisfy an unresolved reference. ELF and Mach-O keep the first weak definition. When common and weak definitions compete, ELF prefers common storage and Mach-O prefers the weak definition. The PE linker also indexes short imports by name. Diagnostics for unresolved references include the full symbol name, even for long generated identifiers.

On ELF targets, GNU library scripts such as glibc's `libc.so` can redirect inputs through `INPUT` and `GROUP`. Shared libraries in `AS_NEEDED` are linked when they satisfy a strong unresolved reference from the linked objects. Repeated requests for the same loader name produce one dependency. An unconditional request keeps that dependency even when another occurrence is inside `AS_NEEDED`. The linker searches relative script inputs beside the script, in the working directory, and in the `-L` directories. For cross-linking, `--sysroot dir` resolves absolute script inputs and `-L=/path` inside the target root. On a native Linux glibc toolchain, `make test-elf-library-search` checks `-lc` and the resulting load-time dependencies.

### Cross-compiling with the built-in linker

The same LCB executable can write objects, archives, executables and shared
libraries for every target in the table. Host and target can differ in both
OS and CPU. For a program with no external dependencies at build time, save
this as `answer.ir`.

```text
export fn i32 $main() {
@entry:
    ret 42
}
```

```sh
build/lcb --target x86_64-linux --link --standalone answer.ir -o answer-linux
build/lcb --target x86_64-windows --link --standalone answer.ir -o answer.exe
build/lcb --target aarch64-macos --link --standalone answer.ir -o answer-mac
```

On Windows use `.\build\lcb.exe` for the same commands. Run the program
on the target and check its exit status (`$?` in a POSIX shell, `$LASTEXITCODE`
in PowerShell). It should be 42.

`--standalone` expects an exported zero-argument `main` returning `i32`.
It uses a small entry stub and the OS exit syscall on ELF, calls
`KERNEL32.dll!ExitProcess` on Windows, and uses the macOS loader's `_main`
entry with libSystem. No target SDK or external linker is needed for this
example. The option supplies no C runtime initialization, command-line
arguments or TLS setup. For those, use `--link` with the target's startup
objects and libraries. Use `--entry` for a custom entry point.

The linker checks that a local entry point and the standalone main point
inside executable sections, including when extracted from an archive.
The driver can check the signature of main in IR. When supplying compiled
objects, make sure the signature matches the target ABI.

`--standalone` cannot be combined with `--entry` or `--shared`. If the
native encoder reports that an inline assembly template needs an assembler,
emit a `.s` file and assemble it with a tool for that target.

`--sysroot DIR` prefixes inputs such as `=/startup.o` and directories such
as `-L=/extra` with `DIR`. After explicit directories the linker searches
`DIR/lib` and `DIR/usr/lib`. Supply any additional target-specific paths,
such as a multiarch library directory, with `-L`.

Run `make test-cross` to build all targets and check their file headers.
`make test-cross TEST_TARGET=x86_64-linux` also runs that target's program.
With a Windows build, run `sh tests/cross.sh x86_64-windows` in Git Bash
and then `python tests/cross_headers.py`.

### Linking against a target libc from Windows

This PowerShell example produces a Linux ARM64 executable with the built-in linker.
Use a target sysroot that contains the glibc startup objects, libraries and linker script.

```powershell
$sysroot = 'C:\sysroots\linux-arm64'
.\build\lcb.exe --target aarch64-linux --link -O1 `
    --sysroot $sysroot '-L=/usr/lib/aarch64-linux-gnu' `
    "$sysroot/usr/lib/aarch64-linux-gnu/crt1.o" examples/hello.ir -lc -o hello-linux
```

For an x86-64 glibc sysroot with the same multiarch layout, select `x86_64-linux`
and use `x86_64-linux-gnu` in the paths. Copy the executable to the target
machine and run `chmod +x hello-linux && ./hello-linux`.

For direct references to exported data, use the actual shared library from the target sysroot. The linker recognizes aliases by their shared address when it emits a copy relocation. A link stub can give `environ` and `__environ` distinct addresses even though the target glibc stores them together.

### Platform details

The built-in linker preserves input data in PE `.idata` and ELF `.dynamic` sections.
PE DLLs reserve `.edata` and `.reloc`. Windows ARM64 executables also reserve `.reloc`
for the loader. On RISC-V, use position-independent code and full-width pointers
in shared libraries. A fixed 32-bit address or absolute HI20/LO12 pair cannot
follow a change in the library's load address.

On FreeBSD amd64, `--link` builds ELF executables and shared libraries for `/libexec/ld-elf.so.1`. Run `gmake test-freebsd-link` on FreeBSD to check static and dynamic linking with the system libc and shared-library TLS. The test links a client of an LCB-built shared library with both LCB and the system toolchain.

On NetBSD and OpenBSD amd64, `--link` builds static and dynamic ELF executables
and shared libraries. Run `gmake test-bsd-link` on either system for the system
libc and threaded C/IR checks. With an OpenBSD sysroot, pass the target's
versioned `libc.so.*` file for a dynamic link. For OpenBSD thread-local variables,
supply the target's `libcompiler_rt.a` for `__emutls_get_address`.

On Windows x86-64, large fixed frames use a loop to touch each stack page while keeping the prologue short enough for COFF unwind records.

On Windows ARM64, the backend generates COFF unwind records and probes stack pages for large allocations. The linker emits relocatable executables and DLLs with ASLR. From a native ARM64 Visual Studio developer PowerShell, run `./build.ps1 -Msvc` and `./tests/windows/pe_arm64_runtime.ps1` to check archive resolution, DLL imports, variadic C calls, unwinding across IR frames, and threaded TLS with the static and dynamic CRT.

On AArch64 Linux, `--link` builds static and dynamically linked executables from IR, ELF64 objects, GNU archives and shared ELF libraries. `make test-arm64-link` checks static linking and TLS. Use `ARM64_CC` and `TEST_RUNNER` to run the test with a cross-compiler and emulator.
`--link --shared` builds AArch64 shared libraries from IR and position-independent ELF64 objects. `--tls-model=general-dynamic` selects position-independent code with dynamic TLS for separate assembly or object generation. `make test-arm64-glibc` checks static glibc startup and IFUNC resolution. `make test-arm64-dynamic` tests shared-library imports, `dlopen`, interposition and TLS. These tests require GCC and the target glibc startup files.

The Linux shared-library outputs include ELF section tables for linking with other toolchains. GNU `ld` was tested on AArch64 and Zig's linker was tested on both x86 targets.

`make test-arm64-abi` compares AArch64 calls between C and IR against GCC, including aggregates and variadic arguments.

On RV64 Linux, `--object` emits ELF64 LP64D directly. `--link` builds executables from IR, ELF objects, GNU archives and shared libraries. `make test-riscv64-link RISCV64_CC=riscv64-linux-gnu-gcc TEST_RUNNER=qemu-riscv64` runs the mixed C and IR tests with an RV64 toolchain and emulator. `make test-riscv64-dynamic` uses the target glibc startup objects and loader. Set `RISCV64_GLIBC_DIR` to the target library directory if the compiler cannot locate them.

On AArch64 and RV64 Linux, the object encoder accepts inline assembly with common scalar register operations, loads, stores and literal instruction words. Use `.inst` on AArch64 and `.word` on RV64 for a literal 32-bit instruction. Templates with labels, symbols or other mnemonics use the assembly output and the target assembler.

RV64 supports signed and unsigned high products and overflow checks through `i128`. It uses the hardware zero register and immediate comparisons when possible.

On RV64 Linux, `--link --shared` accepts IR or position-independent objects. RV64 IR compiled for a shared library uses General Dynamic TLS. Use `--tls-model=general-dynamic` to emit the same position-independent code as assembly or a relocatable object. Pass the target `ld-linux-riscv64-lp64d.so.1` when linking a library that calls `__tls_get_addr`.

`make test-riscv64-glibc` checks static linking with the GNU startup objects, glibc and libgcc. Set `RISCV64_GCC_DIR` to the target directory containing `crtbeginT.o` and the libgcc archives if needed.

The integer backends support `ctz`, `clz`, `popcount` and `bswap` on wide values through `i128`.
Signed and unsigned high multiplication and overflow predicates also work through `i128`.
All targets convert integers through `i128` to and from `f32` and `f64`. These casts need no runtime helpers, including unsigned 64-bit conversions on i386. Integer-to-float casts round once, with ties to even. The i386 path preserves the bits needed for rounding even when x87 is emulated with double precision.
All targets support signed and unsigned division and remainder through `i128` without compiler runtime helpers. This includes `--link --standalone` builds. Adjacent quotient and remainder operations with the same signedness and inputs share the work of division.
AArch64 and RV64 Linux pass and return wide integers through `i128`, including variadic arguments.
On x86-64, System V uses register pairs and aligned stack slots for wide integers. Win64 passes them indirectly and returns the full value in `xmm0`, matching Clang.
x86-32 passes and returns wide integers through `i128` on Linux and Windows. Named arguments and results wider than two words use Clang's indirect `_BitInt` layout. `x86_32-windows-gnu` uses ECX for the hidden result pointer in GNU `thiscall` calls. `x86_32-windows` uses the MSVC stack layout. The GNU target follows Clang on i386 MinGW. Explicitly aligned structs are passed by value on the stack. A struct or union wrapping a single float or double without padding returns in `ST(0)`. A non-power-of-two member size forces an indirect aggregate return.

```sh
build/lcb --target x86_64-linux --link -o program crt1.o program.ir libc.so.6
build/lcb --target x86_64-linux --link --shared -o libplugin.so plugin.ir libc.so.6
build/lcb --target x86_64-windows --link -o program.exe tests/windows/pelink_exit.ir kernel32.lib
build/lcb --target x86_64-windows --link --shared -o library.dll tests/windows/library.ir
build/lcb --target x86_64-windows --link -o client.exe tests/windows/pelink_start.ir tests/windows/client.ir library.dll kernel32.lib
build/lcb --target x86_64-macos --link --shared -o build/library.dylib library.ir libSystem.tbd
build/lcb --target x86_64-macos --link -o build/client client.ir build/library.dylib libSystem.tbd
```

The default entry is `_start` for ELF and `start` for PE. Use `--entry` to name another entry point. The ELF linker reads shared-library exports through either `DT_HASH` or `DT_GNU_HASH`. The Linux loader resolves dependencies by SONAME or file name.

Generated macOS dylibs use `@loader_path` and the output filename as the install name. The linker emits exports, bindings and rebases for dyld and preserves initializer and terminator pointer sections from Mach-O objects. With the Xcode command line tools, use `make test-macos-link` on Intel and `make test-macos-arm64-link` on Apple silicon. These tests cover C and IR calls, named sections, threaded TLS, dependent dylibs, and C constructors and destructors at both optimization levels. They include dylib clients linked with Apple's linker.

On x86-64 Linux, `--link --shared` compiles IR TLS accesses using Initial Exec. Executables and shared objects can import TLS symbols from other libraries. TLS templates can initialize pointers to local or imported ordinary data. Loading an Initial Exec library with `dlopen` uses the loader's available static TLS space.

On x86-64 Linux, `--tls-model=general-dynamic` selects General Dynamic TLS for assembly, native object output and `--link`. The built-in linker also accepts General Dynamic and Local Dynamic TLS in C objects. Provide the target's dynamic loader on the link line to resolve `__tls_get_addr`.

```sh
build/lcb --target x86_64-linux --link --shared --tls-model=general-dynamic \
    -o build/library.so library.ir /lib64/ld-linux-x86-64.so.2
```

The x86-64 and i386 ELF linkers accept C objects built with TLS descriptors, including `-mtls-dialect=gnu2` outputs. They supply a resolver in static executables and emit loader relocations in dynamic images.

The Windows linker lays out static TLS in executables and DLLs. C and IR objects in one image share its TLS index and initialization template. The linker collects ordered TLS callbacks and can use a TLS directory supplied by the C runtime. To use the MSVC CRT, provide the CRT libraries explicitly. The console entry point is `--entry mainCRTStartup` on x86-64 or `--entry _mainCRTStartup` on i386. For a DLL, use `--shared --entry _DllMainCRTStartup` on x86-64 or `--shared --entry __DllMainCRTStartup@12` on i386.
On all Windows targets, declare `memcpy`, `memmove` or `memset` with `extern import` to call the corresponding memory helper through the DLL import table.

```sh
build/lcb --target x86_64-windows --link --entry mainCRTStartup -o client.exe \
    main.obj msvcrt.lib vcruntime.lib ucrt.lib oldnames.lib kernel32.lib
```

Use `--archive` to build a static library from IR and object files. IR members are compiled for the selected target. The resulting GNU, COFF or Darwin archive includes a symbol index for platform linkers. The built-in linker resolves members directly. On Windows it searches for the requested definition before using a COFF `/alternatename` fallback. The COFF reader and writer support sections with more than 65,535 relocations on all four Windows targets.

```sh
build/lcb --target x86_64-linux --archive -o build/library.a library.ir helper.o
build/lcb --target x86_64-linux --link -o build/program start.o build/library.a
```

The built-in i386 linker supports static archives, shared dependencies and eager binding through the GOT and PLT. It resolves Initial Exec and Local Exec TLS relocations. General Dynamic and Local Dynamic use `___tls_get_addr` from the target loader or static libc. ELF32 and ELF64 support copy relocations for direct references to eligible shared data and IFUNC definitions resolved by glibc startup or the system loader.

On Linux x86-64, the built-in linker accepts the large-model GOT and PLT displacements emitted by GCC and Clang. `make test-elf-large-model` checks `-fPIC -mcmodel=large` objects linked alongside IR and loaded from a shared library.

```sh
cc -m32 -c tests/abi/elf32_link_start.s -o build/elf32_start.o
cc -m32 -fPIC -fcommon -c tests/abi/elf32_link.c -o build/elf32_library.o
ar rcs build/libelf32_fixture.a build/elf32_library.o
build/lcb --target x86_32-linux --link -o build/elf32_fixture build/elf32_start.o tests/abi/elf32_link.ir build/libelf32_fixture.a
```

Declare named DLL exports with `dllexport` in IR or `__declspec(dllexport)` in C. On all Windows targets, `dllexport` alone gives a definition global linkage. The same standalone entry point rules apply to both kinds of export. The built-in linker writes DLLs with loader base relocations and an empty entry point. Name their imports with `extern import`. Keep the library next to the executable or in its DLL search path so Windows can load it. The Win32 linker accepts both MSVC and MinGW export directives. Choose `x86_32-windows-gnu` when sending Win32 objects with DLL exports to a MinGW linker.

For `x86_64-macos`, `--object` writes Mach-O objects directly. The assembly and object paths support C calls, including mixed integer and floating-point structures and variadic arguments, and Darwin thread-local variables. The built-in linker defaults to `_main` and records dylib dependencies by install name. It supports calls, GOT references, writable pointers to imported symbols and TLS descriptors. TAPI v4 support includes C and TLS symbols and reexports described in the same file.

```sh
build/lcb --target x86_64-macos --link -o build/hello examples/hello.ir "$(xcrun --show-sdk-path)/usr/lib/libSystem.tbd"
```

The following commands build the dylib import fixture on macOS.

```sh
cc -arch x86_64 -dynamiclib -Wl,-install_name,@loader_path/libvalues.dylib tests/abi/macos_import_library.c -o build/libvalues.dylib
cc -arch x86_64 -c tests/abi/macos_import_client.c -o build/macos_import_client.o
build/lcb --target x86_64-macos --link -o build/macos_import build/macos_import_client.o build/libvalues.dylib
```

The C ABI and TLS fixtures use an x86-64 C compiler for their C sources.

```sh
cc -arch x86_64 -fno-stack-protector -c tests/abi/x86_64_macos.c -o build/macos_client.o
build/lcb --target x86_64-macos --link -o build/macos_abi tests/abi/x86_64_macos.ir build/macos_client.o
build/macos_abi
cc -arch x86_64 -c tests/abi/macos_tlv.c -o build/macos_tlv_client.o
build/lcb --target x86_64-macos --link -o build/macos_tlv tests/abi/macos_tlv.ir build/macos_tlv_client.o "$(xcrun --show-sdk-path)/usr/lib/libSystem.tbd"
build/macos_tlv
```

## Where things are

- [docs/IR.md](IR.md) — the intermediate language
- [docs/ARCHITECTURE.md](ARCHITECTURE.md) — how the backend is built, code rules
- [docs/ROADMAP.md](ROADMAP.md) — stages of work
- [examples/](../examples) — programs in IR with their expected output
- [src/backend.h](../src/backend.h) and [src/build.h](../src/build.h) give frontends the C API and IR builder. Pass `IR_VARIADIC_EMPTY` as `fixed_count` to `ir_build_call` for a trailing `...` with no extra arguments.
- [src/ir/](../src/ir) holds the IR, text parser, printer and verifier.
- [src/optimize/](../src/optimize) implements the IR passes. SSA, value numbering and loop motion share the dominator tree in [cfg.c](../src/optimize/cfg.c).
- [src/codegen/](../src/codegen) holds machine IR, target layout, register allocation and the four target generators. Both x86 modes share the [AT&T assembly printer](../src/codegen/x86/x86_emit.c).
- [src/object/](../src/object) reads and writes native ELF, COFF and Mach-O objects. [elf.c](../src/object/elf.c) lists the relocations each target accepts and emits. The ELF object writer and linker share [file headers and symbol layouts](../src/object/elf_format.h).
- [src/link/](../src/link) handles archives, library inputs and executable and shared-library output.
- [src/compile.c](../src/compile.c) connects code generation to the output formats. [src/main.c](../src/main.c) implements the CLI.
- `tests/` — see the table in the architecture document

## Glossary

- **Frontend** reads the source text of a language, checks types and produces IR.
- **IR** (intermediate representation) is a simple language between a frontend and a backend.
- **Backend** optimizes IR and turns it into processor code.
- **ABI** is the agreement on how functions pass arguments and results. It is needed to call C code.
- **SSA** is a form of IR in which every value is assigned once. It makes optimizations simpler.
