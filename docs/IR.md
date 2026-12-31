# IR — the intermediate language

Draft 0.1 describes the IR accepted by LCB. See the [roadmap](ROADMAP.md) for target-specific code generation and ABI support.

A language frontend produces IR. The backend emits assembly, objects or linked binaries.

```
# The larger of two numbers
export fn i32 $max(i32 %a, i32 %b) inline {
@entry:
  %c = sgt i32 %a, %b
  %r = select i32 %c, %a, %b
  ret %r
}
```

## 1. Basic rules

- One file is one module. Inlining works only inside a module.
- Separate instructions with line breaks. A comment goes from `#` to the end of the line. Line breaks are also allowed inside `()` and `[]` and in the braces of type declarations and data initializers.
- Signedness belongs to the operation, not to the type: `sdiv` and `udiv`, `slt` and `ult`.
- IR does not depend on the platform as long as it has no `asm` and no platform-specific `cc`. Sizes and offsets are computed by the backend.

## 2. Names

| Form | What it is |
|---|---|
| `%x` | local value |
| `$name` | global symbol: a function or data |
| `@name` | block label |
| `:name` | composite type |

Quote symbols with unusual characters as in `$"?weird@@name"`. Write `:name` with no space after the colon. A colon after an integer or block label is punctuation.

Declare named types before their first use. Global symbols may be referenced before their declarations.

## 3. Types

| Type | Meaning |
|---|---|
| `i1` … `i65535` | integer of any width (first version: up to `i128`) |
| `isize`, `usize` | two spellings for the distinct pointer-sized integer type |
| `f32`, `f64` | floating point |
| `ptr` | address |
| `[N x T]` | array |
| `:name` | structure, union or opaque type |

In memory, 1–8 bits take 1 byte, 9–16 take 2, 17–32 take 4, 33–64 take 8 and 65–128 take 16 (like `__int128`). Larger widths occupy a multiple of 8 bytes. `store` writes the unused upper bits as zeros. `load` ignores them.

### Composite types

```
type :Point  = struct { i32, i32 }
type :Header = packed struct { i8, i32 }          # 5 bytes, no gaps
type :Vec    = struct align 16 { [4 x f32] }
type :Value  = union { i64, f64, ptr }
type :Handle = opaque { size 40, align 8 }
```

- Field layout is the same as in C on the target platform.
- In a `packed` structure every field still takes whole bytes: `{ i4, i4 }` is 2 bytes. Bit packing is done by the frontend with shifts.
- Values of composite types live in memory. An operand of such a type is a pointer to the object.

Built-in types: `:str` = `struct { ptr, isize }` and `:va_list` (its size depends on the platform).

## 4. Constants

| Form | What it is |
|---|---|
| `42`, `-7`, `0xff`, `0b1010` | integers |
| `1.5`, `1e10`, `0x1.8p1`, `inf`, `nan`, `-nan` | floating point. The NaN sign is observable via `bitcast`. |
| `true`, `false`, `null` | `i1` and the null pointer |
| `$name` | address of a symbol |
| `sizeof T`, `alignof T`, `offsetof :T N` | computed by the backend for the platform |
| `c"text"` | `ptr` to constant bytes with a terminating zero |
| `s"text"` | constant string `:str` (pointer and length), also zero terminated |

An integer literal must fit the declared width. Negative literals use the signed range. Nonnegative literals use the unsigned range.

## 5. Data

```
data i32 $counter = 0
export data [3 x i32] $primes = [2, 3, 5]
data :Point $origin = { 10, 20 }
const [6 x i8] $hello = "hello\0"
data [2 x ptr] $handlers = [$on_open, $on_close]
data [4096 x i8] $page = zero align 4096
data tls i64 $hits = 0                        # every thread has its own copy
data :Value $v = { 1: 2.5 }                   # field 1 of a union
```

`const` puts the object into a read-only section. The initializer may be followed by `align N`, `section "..."`, `dllexport`.
Use `$name + N` to initialize a pointer to a symbol with a nonnegative byte offset.

## 6. External symbols

```
extern fn i32 $printf(ptr, ...)
extern data ptr $stderr
extern data tls i32 $other_tls
extern import data i32 $dll_variable          # imported from a DLL (Windows)
```

Declare all external symbols. The declaration controls how the symbol is accessed. `extern` declarations cannot use `section` or `dllexport`. Windows DLL imports and exports cannot name TLS data.

## 7. Functions

```
[export] fn [cc(...)] [type [sext|zext]] $name(parameters) [attributes] { blocks }
```

- Parameter: `type [sext|zext] %name`. `sext`/`zext` are needed by narrow integers (less than 32 bits) on the boundary with C: only the frontend knows the sign.
- `valist %name` is a parameter that receives a `va_list` as C passes it (see Calls). Inside the function it is used like a list made with `alloca :va_list`.
- `env %ctx` is an optional first parameter for closures.
- `...` is the last parameter of a variadic function.
- Function attributes include `inline`, `noinline`, `naked`, `noreturn`, `align N`, `section "..."` and `dllexport`.
- The first block is the entry point.

## 8. Values and variables

`%x` may be assigned many times, but it always has one type. The backend builds SSA form itself.
If there was no assignment on some path, the value is undefined. A name that is never assigned is an error.

A frontend may also write `%x = phi i32 [@a: %y], [@b: 0]`. Assign a `phi` result only once. Place `phi` instructions at the start of a non-entry block and list every predecessor block exactly once.

## 9. Instructions

In arithmetic and comparisons the type after the instruction name is the type of the operands.

### Arithmetic: `%r = add i32 %a, %b`

| Instructions | Note |
|---|---|
| `add sub mul` | overflow wraps around |
| `sdiv udiv srem urem` | |
| `smulh umulh` | upper half of the product |
| `saddof uaddof ssubof usubof smulof umulof` | the result is `i1`: did it overflow. The value itself is computed by plain `add`/`sub`/`mul`; the backend merges the pair into one processor instruction where it can |
| `and or xor shl lshr ashr` | both operands have the same type |
| `fadd fsub fmul fdiv fneg` | |
| `ctz clz popcount bswap` | `ctz`/`clz` of a zero value return the type's width, matching Rust's `trailing_zeros`/`leading_zeros` and Zig's `@ctz`/`@clz` |

### Comparisons (the result is `i1`)

Integers and pointers: `eq ne slt sle sgt sge ult ule ugt uge`.
Floating point: `feq fne flt fle fgt fge ford funo`. With NaN everything is false except `fne` and `funo`.

### Copy and select

```
%x = copy i32 5
%r = select i32 %cond, %a, %b
```

### Conversions: `%y = zext i8 %x to i64`

`zext sext trunc fpext fptrunc fptosi fptoui sitofp uitofp ptrtoint inttoptr bitcast`

The verifier accepts `zext`, `sext` and `trunc` between `isize` and `iN` in either direction. The backend uses the width of `isize` on the selected target.

### Memory

```
%p = alloca i32
%a = alloca :Point, %n align 16       # array of n elements, n may be a variable
%v = load i32 %p
store i32 %v, %p
%v = load volatile i32 %p
store volatile i32 %v, %p
%v = load i32 %p align 1              # unaligned access
store i32 %v, %p align 1
memcpy %dst, %src, sizeof :Point      # the areas do not overlap
memmove %dst, %src, %len
memset %dst, 0, %len
```

- `alloca` reserves storage until the function returns. Each execution inside a loop creates a distinct allocation. To reuse storage across iterations, allocate it in the entry block.
- The inliner accepts constant-size entry allocations. A variable count or an allocation outside the entry block requires a separate call frame.
- `volatile`: every access happens exactly once. Such accesses are not removed, merged or reordered with each other. It is neither atomicity nor a memory barrier. Only aligned accesses up to 64 bits are guaranteed to be a single instruction.
- Any pointer may read any type: there are no strict aliasing rules.

### Addresses

```
%f = fieldptr :Point %p, 1            # address of field 1
%e = elemptr :Point %p, %i            # p + i * sizeof :Point
%q = ptradd %p, %off                  # offset in bytes
%t = tlsaddr $hits                    # address of a TLS variable in the current thread
```

`%i` and `%off` have type `isize`.

`tlsaddr` evaluates in the current thread. The optimizer preserves its position across calls, where a green-thread runtime can resume the code on a different native thread.

### Atomics

```
%v = atomic load i32 %p, acquire
atomic store i32 %v, %p, release
%old = atomic add i32 %p, %v, seqcst          # also sub and or xor xchg
%old = cmpxchg i32 %p, %expected, %new, seqcst
fence seqcst
```

Atomic addresses must be aligned to the access size. Integer operations support
`i8`, `i16`, `i32`, `i64` and `isize`. Load, store, exchange and compare-exchange
also support `ptr` at the target's pointer width.

The read-modify-write operations return the old value. `cmpxchg` performs a
strong compare-exchange and returns the observed value. The exchange succeeds
when that value equals the expected operand.

The orders are `relaxed`, `acquire`, `release`, `acqrel` and `seqcst`. Loads
accept `relaxed`, `acquire` and `seqcst`. Stores accept `relaxed`, `release` and
`seqcst`. Fences accept any order except `relaxed`.

Targets may use stronger ordering. AArch64 selects load-acquire, store-release
and exclusive instructions according to the order. RV64 uses the RVWMO C ABI
fences around loads and stores, and `.aqrl` on AMO and LR/SC instructions.
Byte and halfword read-modify-write operations on RV64 update only their own
bits in the containing aligned word.

## 10. Calls

```
%r = call i32 $add(i32 %a, i32 %b)
call $exit(i32 1)
%r = call i32 %fp(i32 %x)                     # through a pointer
%r = call i32 env %ctx %fp(i32 %x)            # closure
call i32 $printf(ptr %fmt, ..., i32 %x)       # variadic
%p = call :Point $make()                      # p points to the result
call $draw(:Point %p)                         # structure by value, by the C ABI
%r = call cc(win64) i32 %efi(ptr %h)
```

The result may be left unused. A direct call must match the declaration's result and parameter types, `sext` and `zext` attributes, calling convention and position of `...`. A call returning a composite value yields a pointer to a slot in the caller's frame. That slot is valid until the same call instruction executes again or the caller returns.

Inside a variadic function:

```
%ap = alloca :va_list
vastart %ap
%x = vaarg i32 %ap
%s = vaarg :Point %ap                         # a composite value: %s points to it, like a call result
call i32 $vprintf(ptr %fmt, valist %ap)
```

`valist` means "pass the va_list the way C does it on this platform", both as an argument and as a parameter:

```
export fn i32 $log_line(ptr %fmt, valist %ap) { ... }
```

As in C, a list passed to a function must not be read again by the caller. Use `memcpy %copy, %ap, sizeof :va_list` to copy it before the call.
Widen variadic arguments in the frontend. The verifier rejects integers narrower than `i32` and `f32` after `...`. To read a promoted `f32`, use `vaarg f64` followed by `fptrunc`. `vaarg` of a composite value returns a pointer. Its storage may be reused when the instruction runs again and may alias the argument area.

## 11. End of a block

Every block ends with exactly one of these:

```
jmp @next
br %c, @then, @else
switch i32 %x, @default [ 1: @a, 2: @b, 10..19: @c ]
ret %v                  # or just ret
trap                    # guaranteed abnormal termination
unreachable             # never reached; the optimizer relies on it
```

`switch` accepts integers up to 128 bits. Ranges include both bounds and go upwards from the first to the second, wrapping around on overflow, so both signed (`-5..5`) and unsigned ranges work. Cases do not overlap.

## 12. Calling conventions

| `cc` | Where | What it is |
|---|---|---|
| `c` (default) | everywhere | the C ABI of the platform |
| `fast` | everywhere | internal, the backend chooses; cannot be `export` |
| `sysv64`, `win64` | x86-64 | explicit choice (for UEFI, for example) |
| `cdecl stdcall fastcall thiscall` | x86-32 | together with 32-bit support |

On ARM64 Windows, variadic calls pass floating-point arguments through the integer registers and stack. On ARM64 macOS, unnamed arguments go on the stack. Both targets use the platform's pointer-valued `va_list` for `valist` parameters.

## 13. Closures

`env` is a hidden pointer in a separate register that the C ABI does not use for arguments. An ordinary function called with `env` simply does not notice it.

On ARM64, closures use `x18` on Linux and `x9` on macOS and Windows.

Capturing variables and storing the environment is the frontend's job. A closure cannot be passed to C as an ordinary callback: that takes a parameter like `userdata`.

## 14. Inline asm

```
%n = asm i64 "syscall" [
    out(rax),
    in(rax) i64 1, in(rdi) i64 1, in(rsi) ptr %buf, in(rdx) isize %len,
    clobber(rcx, r11, memory)
]
asm "cli" []
```

- In the template `{0}`, `{1}` are the inputs in order and `{out}` is the output.
- Write `{{` and `}}` for literal braces.
- `reg` may be written instead of a register name.
- Each input and the output must fit one physical register. Split integers
  wider than 64 bits before passing them to `asm` on 64-bit targets. On
  i386 use integers of up to 32 bits or pointers. The limit also applies
  to named registers without placeholders.
- x86 uses Intel syntax, ARM and RISC-V the usual GNU as syntax.
- Only one output for now. `asm` is never removed.
- Labels inside a template must be numeric (`1:`, `1b`), otherwise they would be defined twice after inlining.

### Naked functions

Use `naked` when the assembly author supplies the complete function body.
The signature and `cc` still determine how a caller passes arguments and
receives the result. For example, on x86-64 the two integer arguments of
`cc(win64)` arrive in `ecx` and `edx`.

```
export fn cc(win64) i32 $sum(i32 %a, i32 %b) naked {
@entry:
    asm "mov eax, ecx\nadd eax, edx\nret" []
    unreachable
}
```

The single block contains a literal `asm` with empty constraints followed
by `unreachable`. The terminator ends the IR block and emits no instruction.
The assembly must transfer control explicitly. LCB supplies the symbol,
section and alignment. It emits no prologue, epilogue, return, parameter
moves, spills or unwind record. Keep the stack and preserved registers
consistent with the calling convention. On Windows, use a leaf function
when relying on the absence of unwind metadata.

A naked function cannot use `extern`, `inline`, `env` or `cc(fast)`. It never
inlines. Its assembly has no template substitutions. External references
written inside the string are invisible to IR optimizations.

Assembly output preserves the body, switching to Intel syntax on x86.
Native objects support a subset of assembly. On x86 use lowercase names,
32-bit or 64-bit general registers, `mov`, `lea`, `imul`, integer arithmetic
and logic, `push`, `pop`, `nop` and `ret` with an optional byte count.
A register destination can read from `[base + displacement]`. Immediate
sources work with `mov` and the basic arithmetic and logic instructions.
AArch64 and RV64 use their existing scalar assembly encoders plus `ret`.
For an instruction outside these subsets, emit assembly and use a target
assembler. IR verification checks the body shape. The author is responsible
for instruction semantics, register preservation and control flow.

## 15. What is undefined

| Situation | What happens |
|---|---|
| division by zero, `MIN / -1` | undefined, the frontend checks it (x86 raises an exception) |
| shift by the type width or more, `fptosi` out of range | the value is undefined, but nothing crashes |
| access through a wrong or misaligned (without `align`) address | undefined |
| execution reaches `unreachable` | undefined |

## 16. Open questions

1. Bit packing of structures (like `packed struct` in Zig): leave it to the frontend or do it in the backend?
2. Does `asm` need several outputs?
3. Is a guaranteed tail call needed?
