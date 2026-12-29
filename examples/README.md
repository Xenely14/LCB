# Examples

Build [LCB](../README.md#build-from-source) or copy a [prebuilt driver](../README.md#prebuilt-binaries) into the repository as `build/lcb` or `build/lcb.exe`. Run these commands from the repository root with Python 3.9 or later (`python3` on most Unix hosts). The [demo driver](demo.py) uses the standard library. The [raylib cube](raylib) has its own Windows build script.

## Interactive examples

Run one command at a time with Python 3.9+ and Tk. The [driver](demo.py) builds a shared library for the host at `-O1`. The [window](live.py) uses `ctypes` to share arrays with that library. Press **Space** to pause or continue, **R** to restart and **Esc** to close.

### Particle vortices

[![Two clouds of particles mixing](../docs/assets/vortex.gif)](vortex/step.ir)

```sh
python examples/demo.py vortex
```

Drag to move the centers. The [native step](vortex/step.ir) rotates 1,100 points around a center. Each point turns more slowly farther from the center. Applying the same step around a second center mixes the two clouds. Python fades the trails between frames.

### Shortest path

[![Wavefront search in a maze](../docs/assets/maze.gif)](maze/flood.ir)

```sh
python examples/demo.py maze
```

Click or drag to choose the red destination. The [breadth-first search](maze/flood.ir) fills an integer grid using a queue supplied by the host. A wall is `-1`, an unvisited cell is `0` and the starting cell is `1`. The host animates the distances in teal. Following decreasing values from the goal traces a shortest route in gold. Changing the goal reuses the same distance grid.

### Falling sand

[![Colored sand settling around rocks](../docs/assets/sand.gif)](sand/step.ir)

```sh
python examples/demo.py sand
```

Hold the mouse button to pour sand at the pointer. Release it to restore the three streams. The [simulation](sand/step.ir) updates a byte per cell from bottom to top. A grain moves down if it can, then tries the two diagonals in a varying order. The bottom-up traversal keeps a grain from moving twice in one step.

### Record a GIF

With FFmpeg on `PATH`, add `--gif` to any of the three commands to record 84 frames to `build/` without opening a window. This mode does not need Tk or a display. The optional `FFMPEG` environment variable selects a specific executable.

```sh
python examples/demo.py vortex --gif
python examples/demo.py maze --gif
python examples/demo.py sand --gif
```

## CPU rendering

```sh
python examples/demo.py raytrace
python examples/demo.py mandelbrot
```

[The ray tracer](raytrace/render.ir) traces primary and reflected rays through a scene of four spheres. It tests intersections, blends the floor and sky at grazing angles and averages a 2 × 2 grid per pixel. The scene, camera math, lighting and color conversion are all in IR.

[![Software ray tracer output](../docs/assets/raytrace.png)](raytrace/render.ir)

[The Mandelbrot renderer](mandelbrot/render.ir) samples a region around `−0.74336 + 0.13123i`. It performs up to 480 iterations per pixel and interpolates between palette entries using the escape radius.

[![Mandelbrot renderer output](../docs/assets/mandelbrot.png)](mandelbrot/render.ir)

LCB links each renderer as a native shared library. Both expose a `render` function that writes 1280 × 720 RGB pixels into memory supplied by the host. The [PNG writer](render.py) compresses the returned scanlines and saves `build/raytrace.png` or `build/mandelbrot.png`. On Windows the driver adds `dllexport` to the exported function in a copy under `build/`.

Add `--bench` to either renderer to [time the same scene](../tests/bench/README.md#cpu-rendering) at both optimization levels. The driver checks the pixel buffers before saving the PNG.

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
