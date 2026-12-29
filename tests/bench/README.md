# Benchmarks

The [v0.1.0 samples](https://github.com/Xenely14/LCB/releases/download/v0.1.0/lcb-v0.1.0-benchmarks.zip) come from two machines. Commands assume the repository root and a compiler in `build/`. To use a prebuilt driver, place the extracted `lcb.exe` or `lcb` there. Both Python benchmark scripts also accept `--backend PATH`.

| Host | CPU | LCB executable | C comparison |
| --- | --- | --- | --- |
| Windows x64 | Ryzen 5 5500U | MSVC, `/O2 /MT` | Zig 0.16.0, Clang 21.1.0 |
| Linux ARM64 | Raspberry Pi 5 | Zig 0.16.0, static musl, `-O2` | Zig 0.17.0, Clang 22.1.8 |

These are local measurements. CPU, system load, filesystem, target ABI and toolchain all affect the result. Compare variants within one host. The numbers do not predict the speed of an entire language or application.

## Compilation and linking

```sh
python tests/bench/build.py --run
python tests/bench/build.py --members 128 --samples 15
python tests/bench/build.py --target aarch64-linux
```

[The generator](build.py) creates 512 small branch functions and a main function that calls each of them once. It also splits the same code into 64 objects of eight functions each plus a main object. Every archive member must be loaded. The source is 127,668 bytes on Windows, including DLL export attributes, and 122,548 bytes on Linux.

| Stage | Windows x64, ms | Linux ARM64, ms |
| --- | ---: | ---: |
| Parse and verify | 15.25 | 4.96 |
| Emit one object, `-O0` | 21.45 | 19.00 |
| Emit one object, `-O1` | 21.46 | 22.31 |
| Compile and link from IR, `-O1` | 24.27 | 23.14 |
| Create a static archive from 64 objects | 20.95 | 1.94 |
| Link a main object and the archive | 15.71 | 2.37 |
| Link a shared library from 64 objects | 24.53 | 1.99 |

Each row measures a separate command. Times include process startup and file I/O. Program generation and preparing input objects happen outside the timer. The default is one warm-up and nine timed passes, alternating stage order. Each cell shows the median. On small tasks, launching the process can dominate the result.

`--run` checks both standalone executables for exit code 42. Use it only when the host can execute the requested target. The two build paths produced 44,544-byte executables on Windows and 30,824-byte executables on Linux. Raw samples and sizes go to `build/bench/build-<target>.csv`.

## Generated code

```sh
python tests/bench/runtime.py --cc "zig cc"
python tests/bench/runtime.py --cc clang
```

[The runner](runner.c) links [C](kernels.c) compiled with Clang `-O2 -ffp-contract=off` and [handwritten IR](kernels.ir) compiled with LCB `-O1` into one native executable. Both variants run against the same inputs and expected checksums. The runner warms up, alternates timing order and reports nine samples per kernel and compiler. The measurements below used `zig cc` on both hosts.

| Kernel | Windows Clang, ms | Windows LCB, ms | Linux Clang, ms | Linux LCB, ms |
| --- | ---: | ---: | ---: | ---: |
| Dependent integer loop | 85.06 | 83.70 | 89.73 | 98.68 |
| Pointer chasing | 115.66 | 89.05 | 48.91 | 54.49 |
| Binary search | 121.36 | 109.27 | 74.32 | 90.31 |
| Mandelbrot iteration | 139.03 | 147.83 | 176.47 | 172.89 |
| Prime sieve | 136.41 | 173.43 | 204.09 | 284.30 |

Times are median batch durations. Lower is faster. The script also prints relative throughput, computed as Clang time divided by LCB time. Its geometric mean across these five kernels was **101.6%** on Windows and **86.8%** on Linux. The prime sieve is the largest gap on both machines. The two inputs were written separately, so differences can come from the IR author as well as either compiler. Raw samples are in `build/bench/runtime.csv`.

## CPU rendering

```sh
python examples/demo.py raytrace --bench
python examples/demo.py mandelbrot --bench
```

[The renderers](../../examples/README.md#cpu-rendering) each draw a 1280 × 720 image on one CPU thread. The driver warms both libraries, times five frames per optimization level in alternating order and checks the raw scanlines for equality after every pair. The timer includes the call across the C ABI. It excludes compilation, loading the library, comparing pixels and writing the PNG.

| Scene | Windows `-O0`, ms | Windows `-O1`, ms | Linux `-O0`, ms | Linux `-O1`, ms |
| --- | ---: | ---: | ---: | ---: |
| Ray tracer | 2,143.81 | 1,334.98 | 2,803.33 | 1,633.50 |
| Mandelbrot | 251.61 | 233.14 | 280.04 | 276.05 |

Each cell shows median time per frame. The raw pixels for each scene also matched across the two hosts. Find the CSV and PNG files in `build/` under the scene name.

## Standalone examples

Run these separately from `make test` to inspect the effect of optimization.

```
build/lcb -O0 tests/bench/sieve.ir -o /tmp/o0.s && cc -O2 /tmp/o0.s -o /tmp/o0
build/lcb -O1 tests/bench/sieve.ir -o /tmp/o1.s && cc -O2 /tmp/o1.s -o /tmp/o1
cc -O2 tests/bench/sieve.c -o /tmp/c
/tmp/o0; /tmp/o1; /tmp/c
```

- `sieve.ir`/`.c`: the Sieve of Eratosthenes, hand-written directly in the IR
  the way a careful frontend would emit it. Measures how close generated code
  gets to `clang -O2` once register allocation, instruction selection and the
  current optimizer are the only things in play.
- `redundant.ir`/`.c`: the same computation written the way an unoptimizing
  frontend would emit it (every local in memory, values re-read at every use,
  a multiplication by a constant zero). Shows what the optimizer itself
  contributes: compare `build/lcb --print -O0` against `-O1`.
