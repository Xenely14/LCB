# Benchmarks

Run the native Clang comparison with Python 3 and a built LCB.

```
python tests/bench/runtime.py
python tests/bench/runtime.py --cc "zig cc" --target x86_64-windows
```

The paired suite covers a sieve, Mandelbrot iteration, binary searches over
sorted data, pointer chasing and a dependent integer loop. It compiles the C
kernels with Clang `-O2 -ffp-contract=off` and the IR with LCB `-O1`. The
variants run in the same process, alternate timing order, and check their
results against the same reference values in every sample. The report shows
median batch times and relative throughput for each kernel. Raw samples are
saved to `build/bench/runtime.csv`.

## Standalone examples

Not part of `make test`: these are built and run by hand to see whether the
optimizer helps and by how much.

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
