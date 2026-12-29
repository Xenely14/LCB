# Examples

Run the commands from the repository root. Start with a [local build](../README.md#build-from-source) or put a [prebuilt driver](../README.md#prebuilt-binaries) in `build/`.

## Gallery source code

Each program starts in IR and runs without a Python interpreter or a C wrapper. LCB compiles and links all six programs on Windows x64 and the first five on Linux. Follow a row to read the entire program, including the code shared by several scenes.

| Program | Entry point and scene | Calculation or drawing | Shared modules |
| --- | --- | --- | --- |
| [Particle vortices](#particle-vortices) | [main.ir](vortex/main.ir) | [step.ir](vortex/step.ir) | [window.ir](live/window.ir), [random.ir](live/random.ir) |
| [Shortest path](#shortest-path) | [main.ir](maze/main.ir) | [flood.ir](maze/flood.ir) | [window.ir](live/window.ir), [random.ir](live/random.ir) |
| [Falling sand](#falling-sand) | [main.ir](sand/main.ir) | [step.ir](sand/step.ir) | [window.ir](live/window.ir) |
| [CPU ray tracer](#cpu-rendering) | [main.ir](raytrace/main.ir) | [render.ir](raytrace/render.ir) | [png.ir](live/png.ir) |
| [Mandelbrot set](#cpu-rendering) | [main.ir](mandelbrot/main.ir) | [render.ir](mandelbrot/render.ir) | [png.ir](live/png.ir) |
| [raylib cube](raylib) | [cube.ir](raylib/cube.ir) | [static.ir](raylib/static.ir) or [dynamic.ir](raylib/dynamic.ir) selects the caption | raylib |

### Single-file examples

The regular builds use the modules above. To read or edit each whole program in a single file, run the optional [source exporter](sources.py) with Python 3.9+ and LCB. It keeps external library declarations, removes declarations resolved inside the file and runs `lcb --check` on each result.

```sh
python examples/sources.py
```

The seven files under `build/sources/` include both cube variants. Each has a `main` function. They use the same system and graphics libraries as the modular builds. To compile the exported sources on Windows, run

```powershell
.\examples\live\build.ps1 -SourceDirectory build/sources
.\examples\raylib\build.ps1 -SourceDirectory build/sources
```

On Linux use `make -j4 live SOURCE_DIR=build/sources` for the five portable programs. The [cube build](raylib/README.md) targets Windows x64.

## Interactive examples

The [window module](live/window.ir) calls GLFW for keyboard and mouse events. On each tick it calls the scene's `advance` function, converts palette indices to RGB and uploads a 288 × 162 texture to OpenGL. The 864 × 486 window uses nearest-neighbor sampling with dithering disabled. Each source pixel covers a solid 3 × 3 block.

### Build and run

On Windows x64, install the Visual Studio C++ tools and Windows SDK and put LCB in `build/lcb.exe`. The [build script](live/build.ps1) downloads the [GLFW 3.4 Windows archive](https://github.com/glfw/glfw/releases/tag/3.4), checks its SHA-256 and caches it under `build/live/`. LCB links the programs with static GLFW and the C runtime. MSVC supplies libraries and `editbin` for the GUI subsystem.

```powershell
.\examples\live\build.ps1
.\build\live\vortex.exe
```

Use PowerShell 7. To build just one program, use `-Examples maze`. Each EXE runs independently. Include `GLFW-LICENSE.md` and the LCB license when packaging the interactive programs.

On Linux with glibc, use GNU Make, a C toolchain for the driver and system startup files, GLFW 3 and the OpenGL development libraries. The [build rules](live/live.mk) use the built-in LCB linker on Linux and the host C toolchain for the final link on other Unix systems.

```sh
make -j4 live
./build/live/vortex
```

Replace `vortex` with `maze` or `sand` for the other programs. A window requires a desktop and OpenGL 2.1 compatibility support. Press **Space** to pause or continue, **R** to restart and **Esc** to close.

### Check the pixels

After building the five programs, run `python tests/gallery.py` to compare both animation sequences per scene and the two PNGs against the originals. Add `--gl` to run the OpenGL checks as well.

Pass `--check` to any of the three OpenGL executables to render 84 frames in an invisible window. This still needs an OpenGL context. Before swapping buffers, the program reads back the framebuffer and checks all nine copies of each source pixel against the RGB data. A mismatch returns a nonzero exit status. See the [validation results](../docs/VALIDATION.md#interactive-examples).

```sh
./build/live/maze --check
```

`--frames FILE` writes 84 consecutive frames as raw RGB24 in top-to-bottom order. Use `--drag FILE` to include a scripted mouse drag. Neither command needs a display. The optional [Python driver](demo.py) still accepts `python examples/demo.py maze` and starts the same executable.

### Particle vortices

[![Two clouds of particles mixing](../docs/assets/vortex.gif)](vortex/main.ir)

```sh
./build/live/vortex
```

Drag to move the centers. The [native step](vortex/step.ir) rotates 1,100 points around a center. Each point turns more slowly farther from the center. Applying the same step around a second center mixes the two clouds. The [scene](vortex/main.ir) fades the trails between frames.

### Shortest path

[![Wavefront search in a maze](../docs/assets/maze.gif)](maze/main.ir)

```sh
./build/live/maze
```

Click or drag to choose the red destination. The [breadth-first search](maze/flood.ir) fills an integer grid using the same working array as the maze generator. A wall is `-1`, an unvisited cell is `0` and the starting cell is `1`. The [scene](maze/main.ir) animates the distances in teal. Following decreasing values from the goal traces a shortest route in gold. Changing the goal reuses the same distance grid.

### Falling sand

[![Colored sand settling around rocks](../docs/assets/sand.gif)](sand/main.ir)

```sh
./build/live/sand
```

Hold the mouse button to pour sand at the pointer. Release it to restore the [three streams](sand/main.ir). The [simulation](sand/step.ir) updates a byte per cell from bottom to top. A grain moves down if it can, then tries the two diagonals in a varying order. The bottom-up traversal keeps a grain from moving twice in one step.

### Record a GIF

After building the programs, use Python 3.9+ and FFmpeg to encode the native frame dumps into GIFs in `build/`. This mode works without a display. The optional `FFMPEG` environment variable selects a specific executable.

```sh
python examples/demo.py vortex --gif
python examples/demo.py maze --gif
python examples/demo.py sand --gif
```

## CPU rendering

Build both renderers without any window libraries. On Windows x64, run

```powershell
.\examples\live\build.ps1 -Examples raytrace,mandelbrot
.\build\live\raytrace.exe build/raytrace.png
.\build\live\mandelbrot.exe build/mandelbrot.png
```

On Linux, run

```sh
make -j4 stills
./build/live/raytrace build/raytrace.png
./build/live/mandelbrot build/mandelbrot.png
```

If you omit the output path, the program writes `raytrace.png` or `mandelbrot.png` in the current directory. Each renderer produces 1280 × 720 RGB pixels. The [IR writer](live/png.ir) stores one uncompressed DEFLATE block per row and computes the PNG and zlib checksums.

[The ray tracer](raytrace/render.ir) traces primary and reflected rays through a scene of four spheres. It tests intersections, blends the floor and sky at grazing angles and averages a 2 × 2 grid per pixel. The scene, camera math, lighting and color conversion are all in IR.

[![Software ray tracer output](../docs/assets/raytrace.png)](raytrace/render.ir)

[The Mandelbrot renderer](mandelbrot/render.ir) samples a region around `−0.74336 + 0.13123i`. It performs up to 480 iterations per pixel and interpolates between palette entries using the escape radius.

[![Mandelbrot renderer output](../docs/assets/mandelbrot.png)](mandelbrot/render.ir)

For [renderer benchmarks](../tests/bench/README.md#cpu-rendering), the optional [Python driver](demo.py) still loads the same `render` functions as shared libraries. It checks both optimization levels against each other, times only the rendering calls and [compresses the output](render.py) after timing.

```sh
python examples/demo.py raytrace --bench
python examples/demo.py mandelbrot --bench
```

## Embedding LCB in C

The [small frontend](embedding/frontend.c) constructs `main() = 6 * 7` with the [IR builder](../src/build.h). It verifies and optimizes the module, obtains a relocatable object in memory and passes the bytes to the linker. The only output of the frontend is the executable. It never invokes the LCB command line.

Build the frontend from the source checkout. On Windows x64 with MSVC use

```powershell
.\build.ps1 -Msvc -Embedding
.\build\frontend.exe x86_64-windows build\from-api.exe
.\build\from-api.exe
$LASTEXITCODE
```

On Linux x64 use

```sh
make -j4 build/frontend
build/frontend x86_64-linux build/from-api
./build/from-api
echo $?
```

Use `aarch64-linux` on an ARM64 Linux machine. All three outputs should return **42** on their respective systems. You can produce any of the three from the same frontend.

The reusable boundary is [`ir_compile_object`](../src/backend.h). This example goes one step further and uses the internal [ELF](../src/link/link.h) and [PE](../src/link/pelink.h) interfaces from the same checkout. They can change between releases. The ELF path adds a startup stub. Win64 uses `main` directly as the PE entry point, equivalent to `--entry main` for this small program.

## Atomic counter

```sh
python examples/demo.py atomic
```

The [host](atomic/counter.py) starts four threads and passes the address of the same 32-bit counter to [a native function](atomic/counter.ir). Each thread adds one 250,000 times. Relaxed ordering is enough because the threads share only this counter and the host reads it after joining them. The driver requires a final value of **1,000,000** at both `-O0` and `-O1`.

## Cross-compilation

```sh
python examples/demo.py portable
```

For every target from `--list-targets`, the driver compiles [`mix.ir`](codegen/mix.ir) to an object, packages it into an archive, links [`main.ir`](portable/main.ir) against the archive and builds a shared library from the same object. The results live under `build/portable/<target>/`.

| Input | Mode | Windows | Linux and BSD | macOS |
| --- | --- | --- | --- | --- |
| `mix.ir` | `--object` | `mix.obj` | `mix.o` | `mix.o` |
| Object | `--archive` | `mix.lib` | `libmix.a` | `libmix.a` |
| Main and archive | `--link --standalone` | `answer.exe` | `answer` | `answer` |
| Object | `--link --shared` | `mix.dll` | `libmix.so` | `libmix.dylib` |

Add `--run` with a target matching both the OS and the architecture of the Python process. For example, on 64-bit Windows with x64 Python run

```powershell
python examples/demo.py portable --run x86_64-windows
```

On an ARM64 Linux machine run

```sh
python3 examples/demo.py portable --run aarch64-linux
```

The executable returns `mix(6, 7, 0)`. The driver loads the shared library and calls `mix(5, 8, 2)`. Both should return 42.

## Closures and memory

```sh
python examples/demo.py ownership
```

[`capture.ir`](ownership/capture.ir) allocates an object through a C callback and returns a closure containing a code pointer and an environment. The IR explicitly increments and decrements an atomic reference count. A future frontend could emit those operations automatically.

[The host](ownership/probe.py) checks the structure layout, the function result and the state seen by the destructor. It runs these cases at both `-O0` and `-O1`.

| Case | Calls per level | Allocations | Destructions | Live after return |
| --- | ---: | ---: | ---: | ---: |
| Invoke closure | 4,000 | 4,000 | 4,000 | 0 |
| Return early | 4,000 | 4,000 | 4,000 | 0 |
| Allocation fails | 4,000 | 0 | 0 | 0 |

## Instruction selection

Compile the same [multiply-add function](codegen/mix.ir) with different values for `--target`. This example leaves its arguments unknown until runtime.

```llvm
export fn i32 $mix(i32 %x, i32 %y, i32 %bias) {
@entry:
    %product = mul i32 %x, %y
    %result = add i32 %product, %bias
    ret %result
}
```

```sh
build/lcb --target aarch64-linux -O1 examples/codegen/mix.ir
```

These excerpts omit directives, labels, frame setup and return instructions.

| Target | Instructions from `-O1` |
| --- | --- |
| `x86_64-linux` | `movq %rdi, %rax`<br>`imull %esi, %eax`<br>`addl %edx, %eax` |
| `x86_64-windows` | `movq %rcx, %rax`<br>`imull %edx, %eax`<br>`addl %r8d, %eax` |
| `x86_32-linux` | `movl 8(%ebp), %eax`<br>`movl 12(%ebp), %ecx`<br>`movl 16(%ebp), %edx`<br>`imull %ecx, %eax`<br>`addl %edx, %eax` |
| `aarch64-linux` | `madd w0, w0, w1, w2` |
| `riscv64-linux` | `mulw x5, x10, x11`<br>`addw x5, x5, x12`<br>`slli x5, x5, 32`<br>`srai x10, x5, 32` |

For a constant expression, the optimizer can finish the multiplication at compile time. Try [`answer.ir`](standalone/answer.ir) with `-O0` and `-O1` to see the difference.

## Smaller programs

[Hello world](hello.ir) · [Sum](sum.ir) · [Closures](closure.ir) · [Structures](shapes.ir) · [Wide integers](wide.ir) · [System call](syscall.ir)
