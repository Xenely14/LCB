# Architecture

## Goals

1. Measure generated code against optimized C on the same host.
2. Keep the implementation small and share code where targets agree.
3. Keep program builds fast, including the native link step.
4. Expose a C library with no compiler-wide global state or calls to `exit`.

## Pipeline

What works today:

```
IR text -> parse -> module
C API  -> build -> module
  -> verify -> optional IR optimization
  -> instruction selection and ABI lowering into machine IR
  -> register allocation and stack frame layout
  -> assembly or native relocatable object
  -> optional archive or native link with other objects and libraries
```

What happens between verification and instruction selection (`src/optimize/optimize.c` and
its helpers `cfg.c`, `ssa.c`, `fold.c`, `inline.c`, `licm.c`, `gvn.c`):

```
  -> once for the whole module:
       mark recursive components and plan inlining before copying bodies (inline.c)
       queue exports, functions with explicit sections and references in data
  -> for each queued function:
       SSA (alloca -> values where only load/store reach the address; cfg.c, ssa.c)
       until nothing changes:
         constant folding and algebraic identities (fold.c), copy propagation,
         branches on a constant become jumps, unreachable blocks and useless
         phi inputs are dropped, a block with one entry is merged into its
         only predecessor, loop-invariant code motion for a loop whose header
         has a preheader (licm.c), redundant
         computations reused from an instruction that dominates them (gvn.c)
       remove dead instructions and renumber locals using the same liveness table
       queue newly referenced functions while renumbering operands
  -> omit private functions that were never queued
```

- `-O1` (the default) runs the passes above. Use `-O0` to debug the original IR.
- The loop pass can insert a preheader and split a phi's incoming values
  when several edges enter from outside the loop. Value numbering can
  reuse an existing phi when each incoming edge computes the same expression.
- Value numbering reuses ordinary loads within one memory version. Stores,
  calls, inline assembly, atomic or volatile operations and control-flow
  joins invalidate that version. A load can also reuse the local value of
  the last ordinary store in its block at the same address and type.
- Automatic inlining counts the expanded body. The limit is 24 instructions,
  or 256 for a private function with one direct call. For such calls inside
  the span of a backward edge, larger bodies share a budget per caller.
  Their expanded instruction count plus the caller's original local count
  must fit within 1,024. Explicit `inline` bypasses the size limits.
  Recursive calls stay out of line.
- ABI classification uses the original IR type. On x86-64 System V, wide integers occupy two integer registers or one 16-byte-aligned stack slot.

The inliner appends each callee's locals as a contiguous range. A single
offset maps their indices, leaving constants and the empty operand unchanged.
The continuation owns the tail of the caller's block. A jump can reuse
the call slot when no arguments need copies. Otherwise only the prefix
moves. Each cloned block reserves one extra instruction if a return must
copy its value.

A callee can reuse its stack storage across calls. After inlining, SSA
construction and scalar promotion, the optimizer moves
each surviving slot into the caller's entry block. This lets a call in a
loop reuse its storage. Allocations written in a loop retain their distinct
addresses. See the [stack reuse test](../tests/run/inline_frame.ir) and the
[dynamic allocation test](../tests/run/dynamic_alloca.ir).

The verifier and optimizer share `ir_predecessors`. The verifier checks
all blocks, including unreachable ones, and only needs the table for phis.
The optimizer reuses the reachability walk to lay out blocks in reverse
postorder. It skips copying blocks already in that order. When a chain
of jumps collapses, the surviving head supplies the new predecessor index
for every merged block. All phi inputs are renumbered together.

Folding walks reachable blocks in reverse postorder. Once a branch becomes a
jump, later joins can discard the missing edges before evaluating their phis.
Unvisited predecessors stay live, so a loop keeps its back edge. A fresh
walk after the sweep removes disconnected cycles and any remaining stale inputs.

The optimizer builds the dominator tree on demand. SSA renaming, value
numbering and loop motion use the same parent and child links. Loop motion
works on a snapshot of the graph. It inserts all required preheaders,
rebuilds the graph once if it changed, then moves invariant instructions.
The marks for loop membership and definitions are reused across headers.

## Data inside the compiler

- Memory comes from arenas and is released at once.
- Instructions, values and blocks refer to each other by 32-bit indices. Only
  the IR printer makes local and block names unique. Optimization passes can
  copy them directly, even when a value has several versions.
- There are two instruction formats: the IR (`ir.h`), which is portable, and the machine IR (`mir.h`), which is processor instructions over virtual registers.
- A wide local has two consecutive virtual registers on 64-bit targets and four on x86-32. Physical registers are assigned independently. A `phi` result has a second group for parallel copies. On x86-32 floating-point locals use frame slots instead.
- The graph-coloring allocator (`regalloc.c`) gets an instruction table and a register description. Its backward walk computes live inputs, then uses final live outputs to build the graph. The adjacency lists preserve traversal order. A sparse bit mask per group of 64 neighbors detects duplicates.
- Low-degree registers leave the graph first. If none are available, a min-heap ranks the rest by `cost / (degree + 1)`. As degrees decrease, old prices remain lower bounds. Refreshing the minimum until it stays first gives the same choice as scanning in register order.
- After a merge, each active neighbor still has an entry under its own number. Retired entries must be skipped when updating degrees. During simplification, visiting the first entry for each representative preserves the coloring order.
- Coalescing marks the union of high-degree neighbors once per move. If a probe scans past 64 neighbors, later probes use a filtered list. Only the surviving register can gain degree. Crossing the color threshold adds it to the cached lists of its neighbors. A probe checks the current degree and alias before counting a cached entry.
- Block linking records both edges before folding a jump into fallthrough. The allocator removes self-copies as it assigns physical registers. Both output paths consume the same instruction stream.
- An instruction produces at most one result.

## Platforms

A target is a processor, ABI conventions and an object file format.

| Target | ABI | Format |
|---|---|---|
| x86_64-linux, x86_64-freebsd, x86_64-netbsd, x86_64-openbsd | System V | ELF64 |
| x86_64-macos | System V (Apple) | Mach-O |
| x86_64-windows | Win64 | PE/COFF |
| x86_32-linux | Intel386 System V | ELF32 |
| x86_32-windows, x86_32-windows-gnu | Win32 (MSVC or GNU) | PE/COFF |
| aarch64-linux | AAPCS64 | ELF64 |
| aarch64-macos | Apple | Mach-O |
| aarch64-windows | Windows ARM64 | PE/COFF |
| riscv64-linux | LP64D | ELF64 |

`--list-targets` prints the target names accepted by the CLI. The target
determines the ABI and format, including OS-specific details such as the
NetBSD identification note and OpenBSD syscall metadata.

Pointer size is a target property. On x86-32, `i64` values use two registers and wider integer operations use up to four.

## Output

Assembly in GNU syntax, by default. On x86 it is AT&T: a function name cannot be mistaken for a register name there. `asm` templates are wrapped in a switch to Intel syntax.

An external assembler and linker are needed for this path: `cc`, clang or `zig cc`. On Windows `zig cc`, clang or MinGW work; MSVC alone is not enough.

The two x86 modes share register names, condition codes, operand formatting
and template expansion in `src/codegen/x86/`. Each mode has its own opcode
table and frame planner in `x86_32_target.c` or `x86_target.c`. Its assembly
and object writers use the same frame plan. Only the first four integer
registers have low byte names in 32-bit mode.

On x86-64 macOS, lowering spells IR symbols with the Mach-O underscore prefix. The emitter retains GOT-relative references to external data and spells direct calls without ELF relocation suffixes. The data emitter uses Mach-O constant, data and zero-fill sections.

The CLI and C API share `ir_generate` in `src/compile.c`. It selects a
target, walks the module once per output and sends each lowered function
to the assembly printer or the object encoder. The encoder fixes local
jumps after block layout and records other symbol references as relocations.

`src/codegen/mir.c` builds machine instructions and resolves block operands
for all architectures. In `lower.c`, all targets create a prologue, assign
virtual registers and group phi copies by source block before instruction
selection. On x86-64 and AArch64, comparisons that feed a single branch
can use condition flags directly. When either branch returns to the same
block, the loop defers copies for the other edge until it exits. Copies go to temporaries before the destination block
assigns any results, allowing swaps on a back edge.

The same block traversal handles all targets. Each target selects instructions
and supplies the moves for its phi values. The jump from the prologue is
emitted last so AArch64 can hoist literals into it and i386 can set up the
GOT after saving the incoming closure environment.

For optimized functions, `lower.c` selects constant integer division after
pairing adjacent quotient and remainder instructions. This keeps one quotient
for both results and lets every target reuse its own multiply and shift
instructions. A signed power of two needs a bias before the shift so that
the quotient truncates toward zero. Unsigned powers fold earlier in the IR.

For other divisors the compiler computes a fixed-point reciprocal with
integer arithmetic. A narrow dividend fits a full product in one register.
For a full word the target supplies the high half of the product. If an
unsigned reciprocal needs an extra bit, the narrow path increments the
widened dividend and the full-word path uses an overflow-free average.
Zero, ±1, variable divisors and multiword operations keep their existing
handling. The frontend still defines floor division and division errors.

On 64-bit targets `asm.c` binds inline assembly operands. `wide.c` lowers wide
loads, stores, arithmetic and comparisons using the target's register operations.
Address folding requires a stable base, index and destination even before SSA.
A single pass counts the definitions and uses each target needs. On x86-64
a local can identify either a fixed frame slot or a folded address. These
share a lookup table allocated on first use.
Only modules with wide integers need registers for the high halves.
The i386 generator handles up to four 32-bit parts and keeps floating-point
temporaries in frame slots between x87 instructions.

For integer arithmetic both x86 modes copy the left operand into the result
register before the operation. Coalescing eliminates this copy when possible.
AArch64 and RV64 name the left and right sources separately. Each register
operand can carry one extra input, handled like a memory index by the
allocator. On a destination it supplies the left source. On the second
operand it supplies the addend for AArch64 MADD and MSUB. All four targets
share the software population count and use immediate masks where available.

`src/codegen/layout.c` checks sizes against the target address space and records
field offsets once per structure. `src/codegen/data.c` shares section selection,
symbol definitions, initializers, TLS descriptors and pooled constants between
both outputs. Its writer emits assembler directives or appends bytes and
relocations to an object section.

`object_read` and `object_write` use the target to select the file layout
and machine ID. Each ELF target uses one table for relocation decoding
and encoding. Only entries marked `emit` are valid output encodings.
Archive lookup reads a member's symbols first, caching the
definitions for later passes. It materializes sections and relocations
only when a member satisfies an unresolved reference.

ELF, COFF and Mach-O share the section, symbol and relocation model in
`src/object/object.h`. The readers, writers and linkers use `src/object/bytes.h`
for little-endian fields and the same growable buffer for output.
`elf.c` serializes ELF32 and ELF64 without `<elf.h>`. `coff.c` serializes
PE/COFF without `<winnt.h>`. The ELF64 writer uses RELA records, which store
the addend in the relocation record. ELF32 REL and PE/COFF store the addend
at the relocation site. Each writer that uses implicit addends patches its
own output buffer. `IMAGE_REL_AMD64_REL32` measures from the end of the
four-byte field, so the COFF writer adds back the `-4` used by the encoder
for ELF PC32-style relocations.

The COFF writer reserves the final section and symbol ranges together.
It emits symbols in local-first order, then uses their final indices when
writing relocations. At 65,535 relocations per section it sets
`IMAGE_SCN_LNK_NRELOC_OVFL` and writes the record count, including the
count record itself, in the first entry. The reader also accepts exactly
65,535 ordinary entries without the flag.

Register assignment records which physical registers the function writes.
Each spill reserves one machine word. The allocator checks the frame limit
after spill insertion. On both x86 targets the assembly emitter and the
object encoder share the target's frame layout.
The x86 object encoders share ModR/M, SIB and displacement selection in
`x86/encode.h`. A symbol leaves the displacement for the target's relocation
handler. A register base of `rbp` or `r13` permits a one-byte displacement
even when the offset is zero.

The ELF32 encoder emits a shared GOT thunk and records symbol relocations
for the linker. A General Dynamic TLS address uses an adjacent LEA and call sequence
that the linker can relax when it knows the TLS layout.

The Win64 prologue in `x86_encode.c` saves nonvolatile registers, probes
large stack allocations and places `rbp` at the bottom of the frame. A local
with frame slot `slot` then uses `frame_size + slot` as its displacement.
System V places `rbp` at the top. On both paths padding accounts for the
number of pushed registers to keep `rsp` aligned at calls. The Windows
encoder records unwind operations as it emits the prologue. COFF stores
the function table in `.pdata` and the unwind data in `.xdata`.

Native object output handles the inline assembly forms supported by each
target encoder. A template outside that subset produces a diagnostic.
Emit assembly and use a target assembler for such a module. `tests/run.c`
can make this fallback explicitly when testing object output.

For a [naked function](IR.md#naked-functions), `generate_naked` in
`src/compile.c` passes the literal body directly to the target encoder or
assembly output. This bypasses instruction selection, register allocation
and frame generation. The normal symbol rules still apply, including Win32
name decoration. The inliner leaves these calls intact.

The ELF object writer reserves relocation records in the output buffer.
While writing symbols in local and global order it records the final slot
for each input symbol. It then fills the reserved records in place. ELF32
stores addends in the output section bytes and ELF64 in each relocation.
The object writer and the linker share the file header and symbol encoders.

## Linking

`src/files.c` reads regular files into a buffer sized from the open file.
Streams and growing files can extend it. The COFF reader reserves space for
sections, symbols and relocations using the counts in the input tables.

On Windows, rebuilding a writable, replaceable EXE or DLL with one hard
link normally writes a sibling temporary file and renames it over the old
image. This avoids the cost of truncating a recently built image. The new
file gets its own identity and inherits directory permissions. Multiple
hard links, reparse points, read-only files and special attributes keep
the direct-write path and its usual permission checks.

ELF, Mach-O and PE share `LinkObject`. Input metadata and section maps live
in the link arena. Each object owns its section byte buffers. A symbol maps
to a one-based global index that stays valid when the vector grows or a
strong definition replaces a weak one. Zero identifies local symbols and
COFF entries that have not entered name resolution.

`ar_pull` reads member definitions once. Each pass keeps unused candidates
in input order, so a newly extracted member can depend on an earlier one.
Only when no primary definition can be pulled does PE queue alternate
names. That search reuses the same candidates.

`src/link/link.c` resolves ELF and Mach-O symbols before image layout.
ELF combines visibility from all declarations independently of definition
priority. Hidden and protected references need a definition in the same
image. Hidden symbols stay out of the dynamic symbol table.

`src/link/elf_link.c` groups ELF input sections by name and storage type. Generated tables have
separate output indices. The discovery pass reserves GOT and call slots
and counts potential dynamic pointers. Local slot arrays are allocated
only for the kinds used by each object. After layout, `resolve_reference`
provides the address, TLS offset and binding rules for each patch.

PE places import descriptors after any input bytes in `.idata`. The lookup
and address tables use the same per-DLL slot numbering. The serializer
writes into the final zero-filled image. `src/link/arm64_link.c` handles
AArch64 instructions and import stubs for all three formats.

## Speed

The [runtime benchmark](../tests/bench/README.md) compares LCB `-O1` with
Clang `-O2` on a sieve, Mandelbrot iteration, binary searches, pointer
chasing and a dependent loop. Measure compilation and linking separately
from execution. Keep the inputs and optimization level fixed when comparing
backend revisions, and compare the emitted files as well as elapsed time.

## Tests

| What | Where |
|---|---|
| build objects, archives, executables and shared libraries for every target, inspect the headers and run selected programs | `make test-cross`, `tests/cross.sh`, `tests/cross_headers.py` |
| parse -> print -> parse gives the same text; error cases; random mutations, which are also compiled | `tests/test.c` |
| the same properties under libFuzzer | `tests/fuzz.c` (`make fuzz`) |
| programs are compiled, linked and run, the output is compared with the expected one | `tests/run.c`, `tests/run/`, `examples/` |
| exact results at both optimization levels, for each width from `i1` to `i128` | `tests/integer_widths.py` |
| random programs against the same programs in C | `tests/difftest.py` |
| random signatures: C calls the backend's code and the other way round | `tests/abitest.py` |
| on Windows: a DLL is built and used; with `-Msvc`, an exception passes through generated code | `tests/windows/`, `build.ps1 -Test` |

`LCB_OBJECT=1` selects native objects in `tests/run.c`, `tests/difftest.py`
and `tests/abitest.py`. The program runner can also use the built-in ELF
linker with `LCB_OWN_LINKER=1`. The ABI test checks calls in both directions
between C and generated code. Set `TEST_TARGET` and use a matching C compiler
when checking a different ABI.

Use `make test-elf-archive` on x86-64 Linux to check archive selection.
An ignored debug section or a discarded COMDAT group must never cause a
member to be linked just because it defines the requested name.

## Source size

Count C sources and headers under `src/`. Keep tests, examples and generated
files separate. `git ls-files 'src/*.c' 'src/*.h' | xargs wc -l` counts
physical lines including comments and blanks from the repository root.

## Code rules

C11 without extensions and without dependencies other than libc. It must build with gcc, clang and MSVC.

### Readability

- The code is maintained by people: readability and brevity matter more than tricks. `.clang-format` defines the format.
- Names are full words: no single letters, no private abbreviations. Established terms of the domain (`reg`, `ABI`, `TLS`, instruction mnemonics) are fine.
- No project name in identifiers, file names or program messages: the backend may be renamed. Prefixes name a subsystem (`ir_`, `mir_`, `x86_`).
- Comments and documentation are in English and explain why, not what.
- Named constants instead of magic numbers. No comma operator, no loops with an empty body.
- No duplicated logic: a helper that two files need goes into their common header.

### Structure

- Everything about an instruction (syntax, operand and result types) is one row of the table in `ir.c`. The parser, the printer and the verifier read the table; only special cases need their own code.
- Out of memory means `abort()`.

So that the backend can later be rewritten in its own language:

- macros only for constants; the exception is the growable array `VECTOR` / `VECTOR_PUSH`;
- no `setjmp`, no VLAs, no bit fields;
- errors are returned as values;
- state lives in a context structure that is passed explicitly.
