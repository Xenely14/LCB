#!/usr/bin/env python3
"""Differential test: random IR programs and the same programs written in C.

Both are built and run, and must print the same output.
Needs a built build/lcb and a C compiler with __int128: gcc, on Windows
"zig cc"; the CC environment variable overrides it.

    python3 tests/difftest.py [program count] [first seed]

LCB_OBJECT=1 in the environment builds the IR program through the native
object writer (--object: stage 7a) instead of text assembly, skipping the
external assembler step. A program using inline asm has none generated here,
so this never falls back.
"""
import os
import random
import struct
import subprocess
import sys
from pathlib import Path

OUTPUT_DIR = Path("build/diff")
BACKEND = "build/lcb"
C_COMPILER = os.environ.get("CC", "zig cc" if os.name == "nt" else "gcc").split()
EXECUTABLE = ".exe" if os.name == "nt" else ".out"
USE_OBJECT = os.environ.get("LCB_OBJECT") == "1"
FUNCTIONS = 6  # random functions per program
CALLS = 3  # calls of each one with different arguments
MEMORY_SIZE = 40  # bytes of the local and the global scratch buffers

PRELUDE = """#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint64_t u64;
typedef int64_t s64;
typedef __int128 s128;
typedef unsigned __int128 u128;
static u64 M(int n) { return n == 64 ? ~0ull : (1ull << n) - 1; }
static s64 S(u64 v, int n) { return (s64)(v << (64 - n)) >> (64 - n); }
/* ctz/clz/popcount/bswap: v always arrives already masked to its n-bit width (every
 * result is, right below), so a zero v really is a zero of that width, and the
 * builtins (which only look at set bits) need no masking of their own. */
static u64 CTZ(u64 v, int n) { return v == 0 ? (u64)n : (u64)__builtin_ctzll(v); }
static u64 CLZ(u64 v, int n) { return v == 0 ? (u64)n : (u64)(__builtin_clzll(v) - (64 - n)); }
static u64 POPCOUNT(u64 v) { return (u64)__builtin_popcountll(v); }
static u64 BSWAP(u64 v, int n) { return __builtin_bswap64(v) >> (64 - n); }
static u64 bits64(double d) { u64 v; memcpy(&v, &d, 8); return v; }
static u64 bits32(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
static double from64(u64 v) { double d; memcpy(&d, &v, 8); return d; }
static float from32(u64 v) { uint32_t w = (uint32_t)v; float f; memcpy(&f, &w, 4); return f; }
"""

INT_OPS = ["add", "sub", "mul", "and", "or", "xor", "shl", "lshr", "ashr", "sdiv", "udiv",
           "srem", "urem", "smulh", "umulh"]
OVERFLOW_OPS = ["saddof", "uaddof", "ssubof", "usubof", "smulof", "umulof"]
ICMP = {"eq": "==", "ne": "!=", "slt": "<", "sle": "<=", "sgt": ">", "sge": ">=",
        "ult": "<", "ule": "<=", "ugt": ">", "uge": ">="}
FCMP = {"feq": "==", "fne": "!=", "flt": "<", "fle": "<=", "fgt": ">", "fge": ">="}


def c_type(ir_type):
    return {"f32": "float", "f64": "double"}.get(ir_type, "u64")


def width(int_type):
    return int(int_type[1:])


class Function:
    """Builds the IR body and the C body of one function side by side."""

    def __init__(self, rng, name, helpers):
        self.rng = rng
        self.name = name
        self.helpers = helpers
        self.ir_lines, self.c_lines, self.declarations = [], [], []
        self.variables = {}  # type -> names
        self.types = {}  # name -> type
        self.slots = {}  # alloca name -> type
        self.blocks = 0
        self.temporaries = 0
        widths = [8, 16, 32, 64] + [rng.randint(2, 63) for _ in range(3)]
        self.int_types = ["i%d" % bits for bits in widths]
        for ir_type in ["i1"] * 3 + self.int_types * 3 + ["f32"] * 3 + ["f64"] * 4:
            self.new_variable(ir_type)
        for index in range(6):
            self.slots["s%d" % index] = rng.choice(self.int_types + ["i1", "f32", "f64"])

    # ---- variables and values ----

    def new_variable(self, ir_type):
        name = "v%d" % len(self.types)
        self.types[name] = ir_type
        self.declarations.append("%s %s;" % (c_type(ir_type), name))
        self.variables.setdefault(ir_type, []).append(name)
        return name

    def temporary(self, ir_type):
        """A variable assigned exactly where it is read."""
        self.temporaries += 1
        name = "t%d" % self.temporaries
        self.types[name] = ir_type
        self.declarations.append("%s %s;" % (c_type(ir_type), name))
        return name

    def label(self):
        self.blocks += 1
        return "@b%d" % self.blocks

    def pick(self, ir_type):
        return self.rng.choice(self.variables[ir_type])

    def constant(self, ir_type):
        rng = self.rng
        if ir_type[0] == "f":
            number = rng.choice([0.0, 1.0, -1.5, 3.25, 1e10, -1e-3, float("inf"), float("nan"),
                                 rng.uniform(-1e6, 1e6)])
            if number != number:
                return "nan", "(%s)NAN" % c_type(ir_type)
            if number in (float("inf"), float("-inf")):
                return "inf", "(%s)INFINITY" % c_type(ir_type)
            if ir_type == "f32":
                number = struct.unpack("f", struct.pack("f", number))[0]
            return number.hex(), "(%s)%s" % (c_type(ir_type), number.hex())
        bits = width(ir_type)
        mask = (1 << bits) - 1
        number = rng.choice([0, 1, 2, mask, 1 << (bits - 1), rng.getrandbits(bits)]) & mask
        return str(number), "%dull" % number

    def value(self, ir_type):
        """A random operand: (IR spelling, C expression)."""
        if self.rng.random() < 0.2 or ir_type not in self.variables:
            return self.constant(ir_type)
        name = self.pick(ir_type)
        return "%" + name, name

    def emit(self, ir_text, c_text=None):
        self.ir_lines.append("  " + ir_text)
        if c_text:
            self.c_lines.append("  " + c_text)

    def block(self, label):
        self.ir_lines.append(label + ":")
        self.c_lines.append(label[1:] + ":;")

    # ---- instructions ----

    def int_op(self):
        rng = self.rng
        ir_type = rng.choice(self.int_types)
        bits = width(ir_type)
        op = rng.choice(INT_OPS)
        result = self.pick(ir_type)
        left, c_left = self.value(ir_type)
        right, c_right = self.value(ir_type)
        if op in ("shl", "lshr", "ashr"):  # shift by less than the width
            amount = self.temporary(ir_type)
            self.emit("%%%s = urem %s %s, %d" % (amount, ir_type, right, bits),
                      "%s = %s %% %d;" % (amount, c_right, bits))
            right, c_right = "%" + amount, amount
        power_of_two = op in ("udiv", "urem") and rng.random() < 0.3
        if power_of_two:
            number = 1 << rng.randrange(bits)
            right, c_right = str(number), "%dull" % number
        elif op in ("sdiv", "udiv", "srem", "urem"):  # no division by 0 and no MIN / -1
            divisor = self.temporary(ir_type)
            mask = (1 << (bits - 1)) - 1
            self.emit("%%%s = and %s %s, %d" % (divisor, ir_type, right, mask),
                      "%s = %s & %dull;" % (divisor, c_right, mask))
            self.emit("%%%s = or %s %%%s, 1" % (divisor, ir_type, divisor), "%s |= 1;" % divisor)
            right, c_right = "%" + divisor, divisor
        signed_left = "S(%s, %d)" % (c_left, bits)
        signed_right = "S(%s, %d)" % (c_right, bits)
        operands = {"a": c_left, "b": c_right, "sa": signed_left, "sb": signed_right, "n": bits}
        expression = {
            "add": "%(a)s + %(b)s",
            "sub": "%(a)s - %(b)s",
            "mul": "%(a)s * %(b)s",
            "and": "%(a)s & %(b)s",
            "or": "%(a)s | %(b)s",
            "xor": "%(a)s ^ %(b)s",
            "shl": "%(a)s << %(b)s",
            "lshr": "%(a)s >> %(b)s",
            "ashr": "(u64)(%(sa)s >> %(b)s)",
            "sdiv": "(u64)(%(sa)s / %(sb)s)",
            "udiv": "%(a)s / %(b)s",
            "srem": "(u64)(%(sa)s %% %(sb)s)",
            "urem": "%(a)s %% %(b)s",
            "smulh": "(u64)(((s128)%(sa)s * %(sb)s) >> %(n)d)",
            "umulh": "(u64)(((u128)%(a)s * %(b)s) >> %(n)d)",
        }[op] % operands
        self.emit("%%%s = %s %s %s, %s" % (result, op, ir_type, left, right),
                  "%s = (%s) & M(%d);" % (result, expression, bits))

    def overflow(self):
        ir_type = self.rng.choice(self.int_types)
        bits = width(ir_type)
        op = self.rng.choice(OVERFLOW_OPS)
        result = self.pick("i1")
        left, c_left = self.value(ir_type)
        right, c_right = self.value(ir_type)
        signed_left = "(s128)S(%s, %d)" % (c_left, bits)
        signed_right = "S(%s, %d)" % (c_right, bits)
        sign = {"add": "+", "sub": "-", "mul": "*"}[op[1:4]]
        if op[0] == "s":
            full = "(%s %s %s)" % (signed_left, sign, signed_right)
            expression = "%s != (s128)S((u64)%s & M(%d), %d)" % (full, full, bits, bits)
        elif sign == "-":
            expression = "%s < %s" % (c_left, c_right)
        else:
            expression = "((u128)%s %s %s) > M(%d)" % (c_left, sign, c_right, bits)
        self.emit("%%%s = %s %s %s, %s" % (result, op, ir_type, left, right),
                  "%s = %s;" % (result, expression))

    def bit_op(self):
        rng = self.rng
        op = rng.choice(["ctz", "clz", "popcount", "bswap"])
        # bswap needs a width that is a multiple of 16; every other op takes any width
        ir_type = rng.choice([t for t in self.int_types if width(t) % 16 == 0]
                             if op == "bswap" else self.int_types)
        bits = width(ir_type)
        result = self.pick(ir_type)
        operand, c_operand = self.value(ir_type)
        expression = {
            "ctz": "CTZ(%s, %d)" % (c_operand, bits),
            "clz": "CLZ(%s, %d)" % (c_operand, bits),
            "popcount": "POPCOUNT(%s)" % c_operand,
            "bswap": "BSWAP(%s, %d)" % (c_operand, bits),
        }[op]
        self.emit("%%%s = %s %s %s" % (result, op, ir_type, operand),
                  "%s = (%s) & M(%d);" % (result, expression, bits))

    def compare(self):
        rng = self.rng
        result = self.pick("i1")
        if rng.random() < 0.7:
            ir_type = rng.choice(self.int_types + ["i1"])
            op = rng.choice(list(ICMP))
            left, c_left = self.value(ir_type)
            right, c_right = self.value(ir_type)
            if op[0] == "s":
                c_left = "S(%s, %d)" % (c_left, width(ir_type))
                c_right = "S(%s, %d)" % (c_right, width(ir_type))
            expression = "%s %s %s" % (c_left, ICMP[op], c_right)
        else:
            ir_type = rng.choice(["f32", "f64"])
            op = rng.choice(list(FCMP) + ["ford", "funo"])
            left, c_left = self.value(ir_type)
            right, c_right = self.value(ir_type)
            if op == "ford":
                expression = "!isunordered(%s, %s)" % (c_left, c_right)
            elif op == "funo":
                expression = "isunordered(%s, %s) != 0" % (c_left, c_right)
            else:
                expression = "%s %s %s" % (c_left, FCMP[op], c_right)
        self.emit("%%%s = %s %s %s, %s" % (result, op, ir_type, left, right),
                  "%s = %s;" % (result, expression))

    def int_cast(self):
        rng = self.rng
        source_type = rng.choice(self.int_types + ["i1"])
        result_type = rng.choice(self.int_types + ["i1"])
        if width(source_type) == width(result_type):
            return
        result = self.pick(result_type)
        source, c_source = self.value(source_type)
        if width(source_type) > width(result_type):
            op, expression = "trunc", "%s & M(%d)" % (c_source, width(result_type))
        elif rng.random() < 0.5:
            op, expression = "zext", c_source
        else:
            op = "sext"
            expression = "(u64)S(%s, %d) & M(%d)" % (c_source, width(source_type),
                                                    width(result_type))
        self.emit("%%%s = %s %s %s to %s" % (result, op, source_type, source, result_type),
                  "%s = %s;" % (result, expression))

    def float_op(self):
        rng = self.rng
        ir_type = rng.choice(["f32", "f64"])
        result = self.pick(ir_type)
        left, c_left = self.value(ir_type)
        right, c_right = self.value(ir_type)
        op = rng.choice(["fadd", "fsub", "fmul", "fdiv", "fneg"])
        if op == "fneg":
            self.emit("%%%s = fneg %s %s" % (result, ir_type, left),
                      "%s = -%s;" % (result, c_left))
            return
        sign = {"fadd": "+", "fsub": "-", "fmul": "*", "fdiv": "/"}[op]
        self.emit("%%%s = %s %s %s, %s" % (result, op, ir_type, left, right),
                  "%s = %s %s %s;" % (result, c_left, sign, c_right))
        # The sign and payload of a NaN depend on the operand order, which a C
        # compiler is free to change, so every NaN is made canonical.
        is_nan = self.temporary("i1")
        self.emit("%%%s = fne %s %%%s, %%%s" % (is_nan, ir_type, result, result),
                  "%s = %s != %s;" % (is_nan, result, result))
        self.emit("%%%s = select %s %%%s, nan, %%%s" % (result, ir_type, is_nan, result),
                  "%s = %s ? (%s)NAN : %s;" % (result, is_nan, c_type(ir_type), result))

    def float_cast(self):
        rng = self.rng
        kind = rng.choice(["ext", "trunc", "itof", "ftoi", "bits", "big"])
        float_type = rng.choice(["f32", "f64"])
        int_type = rng.choice(self.int_types)
        if kind == "ext":
            result = self.pick("f64")
            source, c_source = self.value("f32")
            self.emit("%%%s = fpext f32 %s to f64" % (result, source),
                      "%s = %s;" % (result, c_source))
        elif kind == "trunc":
            result = self.pick("f32")
            source, c_source = self.value("f64")
            self.emit("%%%s = fptrunc f64 %s to f32" % (result, source),
                      "%s = (float)%s;" % (result, c_source))
        elif kind == "itof":
            result = self.pick(float_type)
            source, c_source = self.value(int_type)
            if rng.random() < 0.5:
                op, operand = "sitofp", "S(%s, %d)" % (c_source, width(int_type))
            else:
                op, operand = "uitofp", c_source
            self.emit("%%%s = %s %s %s to %s" % (result, op, int_type, source, float_type),
                      "%s = (%s)%s;" % (result, c_type(float_type), operand))
        elif kind == "ftoi":
            self.float_to_int(float_type, int_type)
        elif kind == "bits":
            self.bit_cast(float_type)
        else:
            self.big_unsigned_cast(float_type)

    def float_to_int(self, float_type, int_type):
        """A conversion whose value is known to be in range."""
        bits = width(int_type)
        signed = self.rng.random() < 0.5
        small_type = "i%d" % max(2, min(bits - 1, 20))
        small_bits = width(small_type)
        if small_bits >= bits:
            return
        small = self.temporary(small_type)
        number = self.temporary(float_type)
        result = self.pick(int_type)
        source, c_source = self.value(int_type)
        self.emit("%%%s = trunc %s %s to %s" % (small, int_type, source, small_type),
                  "%s = %s & M(%d);" % (small, c_source, small_bits))
        to_float = "sitofp" if signed else "uitofp"
        operand = "S(%s, %d)" % (small, small_bits) if signed else small
        self.emit("%%%s = %s %s %%%s to %s" % (number, to_float, small_type, small, float_type),
                  "%s = (%s)%s;" % (number, c_type(float_type), operand))
        self.emit("%%%s = fdiv %s %%%s, 0x1.8p1" % (number, float_type, number),
                  "%s = %s / (%s)3.0;" % (number, number, c_type(float_type)))
        to_int = "fptosi" if signed else "fptoui"
        expression = "(u64)(s64)%s & M(%d)" % (number, bits) if signed else "(u64)%s" % number
        self.emit("%%%s = %s %s %%%s to %s" % (result, to_int, float_type, number, int_type),
                  "%s = %s;" % (result, expression))

    def bit_cast(self, float_type):
        int_type = "i32" if float_type == "f32" else "i64"
        raw = self.temporary(int_type)
        result = self.pick(float_type)
        source, c_source = self.value(float_type)
        self.emit("%%%s = bitcast %s %s to %s" % (raw, float_type, source, int_type),
                  "%s = bits%s(%s);" % (raw, int_type[1:], c_source))
        self.emit("%%%s = bitcast %s %%%s to %s" % (result, int_type, raw, float_type),
                  "%s = from%s(%s);" % (result, int_type[1:], raw))

    def big_unsigned_cast(self, float_type):
        """Values from 2^63 up take a separate path in the backend."""
        rounded = self.temporary("i64")
        number = self.temporary(float_type)
        back = self.temporary("i64")
        source, c_source = self.value("i64")
        self.emit("%%%s = and i64 %s, -1099511627776" % (rounded, source),
                  "%s = %s & 0xffffff0000000000ull;" % (rounded, c_source))
        self.emit("%%%s = uitofp i64 %%%s to %s" % (number, rounded, float_type),
                  "%s = (%s)%s;" % (number, c_type(float_type), rounded))
        self.emit("%%%s = fptoui %s %%%s to i64" % (back, float_type, number),
                  "%s = (u64)%s;" % (back, number))
        target = self.pick("i64")
        self.emit("%%%s = xor i64 %%%s, %%%s" % (target, target, back),
                  "%s ^= %s;" % (target, back))

    def select(self):
        ir_type = self.rng.choice(list(self.variables))
        result = self.pick(ir_type)
        condition, c_condition = self.value("i1")
        left, c_left = self.value(ir_type)
        right, c_right = self.value(ir_type)
        if condition[0] != "%":
            return
        self.emit("%%%s = select %s %s, %s, %s" % (result, ir_type, condition, left, right),
                  "%s = %s ? %s : %s;" % (result, c_condition, c_left, c_right))

    def memory(self):
        rng = self.rng
        ir_type = rng.choice(list(self.variables))
        size = {"f32": 4, "f64": 8, "i1": 1}.get(ir_type)
        if size is None:
            bits = width(ir_type)
            size = 1 if bits <= 8 else 2 if bits <= 16 else 4 if bits <= 32 else 8
        offset = rng.randrange(0, 32) * size % 32
        where = rng.choice(["%mem", "$global"])
        # The pointer only exists in the IR; the temporary reserves its number.
        unused = self.temporary("i64")
        source, c_source = self.value(ir_type)
        result = self.pick(ir_type)
        pointer = "q%d" % self.temporaries
        self.emit("%%%s = ptradd %s, %d" % (pointer, where, offset))
        base = "mem" if where == "%mem" else "global_mem"
        self.emit("store %s %s, %%%s" % (ir_type, source, pointer),
                  "{ %s s_ = %s; memcpy(%s + %d, &s_, %d); }"
                  % (c_type(ir_type), c_source, base, offset, size))
        mask = "" if ir_type[0] == "f" else " %s &= M(%d);" % (result, width(ir_type))
        self.emit("%%%s = load %s %%%s" % (result, ir_type, pointer),
                  "%s = 0; memcpy(&%s, %s + %d, %d);%s"
                  % (result, result, base, offset, size, mask))
        del self.types[unused]
        self.declarations.pop()

    def call(self):
        name, parameters, _ = self.rng.choice(self.helpers)
        ir_arguments, c_arguments = [], []
        for ir_type, extension in parameters:
            source, c_source = self.value(ir_type)
            ir_arguments.append(
                "%s %s%s" % (ir_type, extension + " " if extension else "", source))
            c_arguments.append(c_source)
        result = self.pick("i64")
        self.emit("%%%s = call i64 $%s(%s)" % (result, name, ", ".join(ir_arguments)),
                  "%s = %s(%s);" % (result, name, ", ".join(c_arguments)))

    def constant_copy(self):
        """A constant in a variable: what follows can be computed in advance."""
        ir_type = self.rng.choice(self.int_types + ["i1", "f32", "f64"])
        result = self.pick(ir_type)
        source, c_source = self.constant(ir_type)
        self.emit("%%%s = copy %s %s" % (result, ir_type, source),
                  "%s = %s;" % (result, c_source))

    def slot(self):
        """A variable kept in memory, as simple frontends emit it."""
        name = self.rng.choice(list(self.slots))
        ir_type = self.slots[name]
        if self.rng.random() < 0.5:
            source, c_source = self.value(ir_type)
            self.emit("store %s %s, %%%s" % (ir_type, source, name),
                      "%s = %s;" % (name, c_source))
        else:
            result = self.pick(ir_type)
            self.emit("%%%s = load %s %%%s" % (result, ir_type, name),
                      "%s = %s;" % (result, name))

    # ---- control flow ----

    def jump(self, label):
        self.emit("jmp " + label, "goto %s;" % label[1:])

    def conditional_jump(self, condition, c_condition, if_true, if_false):
        self.emit("br %s, %s, %s" % (condition, if_true, if_false),
                  "if (%s) goto %s; goto %s;" % (c_condition, if_true[1:], if_false[1:]))

    def branch(self, depth):
        condition, c_condition = self.value("i1")
        if_true, if_false, done = self.label(), self.label(), self.label()
        self.conditional_jump(condition, c_condition, if_true, if_false)
        for label in (if_true, if_false):
            self.block(label)
            self.statements(depth + 1)
            self.jump(done)
        self.block(done)

    def phi(self):
        ir_type = self.rng.choice(list(self.variables))
        condition, c_condition = self.value("i1")
        if_true, if_false, done = self.label(), self.label(), self.label()
        left, c_left = self.value(ir_type)
        right, c_right = self.value(ir_type)
        result = self.temporary(ir_type)
        self.conditional_jump(condition, c_condition, if_true, if_false)
        for label, c_value in ((if_true, c_left), (if_false, c_right)):
            self.block(label)
            self.emit("jmp " + done, "%s = %s; goto %s;" % (result, c_value, done[1:]))
        self.block(done)
        self.emit("%%%s = phi %s [%s: %s], [%s: %s]"
                  % (result, ir_type, if_true, left, if_false, right))
        target = self.pick(ir_type)
        self.emit("%%%s = copy %s %%%s" % (target, ir_type, result),
                  "%s = %s;" % (target, result))

    def loop(self, depth):
        counter = self.temporary("i32")
        more = self.temporary("i1")
        head, body, done = self.label(), self.label(), self.label()
        count = self.rng.randint(1, 6)
        self.emit("%%%s = copy i32 0" % counter, "%s = 0;" % counter)
        self.jump(head)
        self.block(head)
        self.emit("%%%s = slt i32 %%%s, %d" % (more, counter, count),
                  "%s = %s < %d;" % (more, counter, count))
        self.conditional_jump("%" + more, more, body, done)
        self.block(body)
        self.statements(depth + 1)
        self.emit("%%%s = add i32 %%%s, 1" % (counter, counter), "%s += 1;" % counter)
        self.jump(head)
        self.block(done)

    def switch(self, depth):
        rng = self.rng
        ir_type = rng.choice(self.int_types)
        bits = width(ir_type)
        source, c_source = self.value(ir_type)
        if source[0] != "%":
            return
        tested = self.temporary(ir_type)
        mask = 15 & ((1 << bits) - 1)
        self.emit("%%%s = and %s %s, %d" % (tested, ir_type, source, mask),
                  "%s = %s & %dull;" % (tested, c_source, mask))
        limit = min(16, 1 << bits)
        points = sorted(rng.sample(range(limit), min(limit, rng.randint(2, 6))))
        cases = []
        while points:
            low = points.pop(0)
            high = points.pop(0) if points and rng.random() < 0.4 else low
            cases.append((low, high, self.label()))
        otherwise, done = self.label(), self.label()
        ir_cases = ", ".join(
            "%d: %s" % (low, label) if low == high else "%d..%d: %s" % (low, high, label)
            for low, high, label in cases)
        c_cases = " ".join(
            "if (%s >= %d && %s <= %d) goto %s;" % (tested, low, tested, high, label[1:])
            for low, high, label in cases)
        self.emit("switch %s %%%s, %s [ %s ]" % (ir_type, tested, otherwise, ir_cases),
                  "%s goto %s;" % (c_cases, otherwise[1:]))
        for label in [case[2] for case in cases] + [otherwise]:
            self.block(label)
            self.statements(depth + 1)
            self.jump(done)
        self.block(done)

    def statements(self, depth):
        rng = self.rng
        for _ in range(rng.randint(1, 30 if depth == 0 else 5)):
            simple = [self.int_op] * 6 + [self.compare] * 3 + [self.int_cast] * 2
            simple += [self.overflow, self.float_op, self.float_op, self.float_cast,
                       self.float_cast, self.select, self.memory, self.call]
            simple += [self.bit_op] * 2
            simple += [self.constant_copy] * 2 + [self.slot] * 3
            if depth < 2 and rng.random() < 0.12:
                rng.choice([self.branch, self.loop, self.switch, lambda _: self.phi()])(depth)
            else:
                rng.choice(simple)()

    # ---- the whole function ----

    def initialization(self):
        """Fills every variable from the parameters."""
        ir_lines = ["  %%mem = alloca [%d x i8]" % MEMORY_SIZE,
                    "  memset %%mem, 0, %d" % MEMORY_SIZE]
        c_lines = ["  unsigned char mem[%d] = {0};" % MEMORY_SIZE]
        for name, ir_type in self.slots.items():
            zero = "0.0" if ir_type[0] == "f" else "0"
            ir_lines += ["  %%%s = alloca %s" % (name, ir_type),
                         "  store %s %s, %%%s" % (ir_type, zero, name)]
            c_lines.append("  %s %s = 0;" % (c_type(ir_type), name))
        for name, ir_type in list(self.types.items()):
            if ir_type[0] == "f":
                source = self.rng.choice(["x", "y"])
                if ir_type == "f32":
                    ir_lines.append("  %%%s = fptrunc f64 %%%s to f32" % (name, source))
                else:
                    ir_lines.append("  %%%s = copy f64 %%%s" % (name, source))
                c_lines.append("  %s = (%s)%s;" % (name, c_type(ir_type), source))
                continue
            source = self.rng.choice(["a", "b", "c"])
            salt = self.rng.getrandbits(63)
            ir_lines.append("  %%t_%s = add i64 %%%s, %d" % (name, source, salt))
            if ir_type == "i64":
                ir_lines.append("  %%%s = copy i64 %%t_%s" % (name, name))
            else:
                ir_lines.append("  %%%s = trunc i64 %%t_%s to %s" % (name, name, ir_type))
            c_lines.append("  %s = (%s + %dull) & M(%d);" % (name, source, salt, width(ir_type)))
        return ir_lines, c_lines

    def checksum(self):
        """Folds every variable into one returned number."""
        ir_lines = ["  %hash = copy i64 0"]
        c_lines = ["  u64 hash = 0;"]
        for name, ir_type in list(self.types.items()):
            if name.startswith("t"):
                continue
            if ir_type[0] == "f":
                raw_type = "i%s" % ir_type[1:]
                ir_lines.append("  %%n_%s = fne %s %%%s, %%%s" % (name, ir_type, name, name))
                ir_lines.append("  %%r_%s = bitcast %s %%%s to %s"
                                % (name, ir_type, name, raw_type))
                ir_lines.append("  %%r_%s = select %s %%n_%s, 2143289344, %%r_%s"
                                % (name, raw_type, name, name))
                wide = "%%r_%s" % name
                if raw_type == "i32":
                    ir_lines.append("  %%w_%s = zext i32 %%r_%s to i64" % (name, name))
                    wide = "%%w_%s" % name
                c_lines.append("  hash = hash * 1000003 + (%s != %s ? 2143289344ull : bits%s(%s));"
                               % (name, name, ir_type[1:], name))
            else:
                wide = "%" + name
                if ir_type != "i64":
                    ir_lines.append("  %%w_%s = zext %s %%%s to i64" % (name, ir_type, name))
                    wide = "%%w_%s" % name
                c_lines.append("  hash = hash * 1000003 + %s;" % name)
            ir_lines.append("  %hash = mul i64 %hash, 1000003")
            ir_lines.append("  %%hash = add i64 %%hash, %s" % wide)
        ir_lines.append("  ret %hash")
        c_lines.append("  return hash;")
        return ir_lines, c_lines

    def build(self):
        names = ["a", "b", "c", "x", "y"]
        types = ["i64", "i64", "i64", "f64", "f64"]
        ir_start, c_start = self.initialization()
        self.statements(0)
        ir_end, c_end = self.checksum()

        ir_parameters = ", ".join("%s %%%s" % pair for pair in zip(types, names))
        c_parameters = ", ".join("%s %s" % (c_type(t), name) for t, name in zip(types, names))
        ir_text = ["fn i64 $%s(%s) {" % (self.name, ir_parameters), "@entry:"]
        ir_text += ir_start + self.ir_lines + ir_end + ["}"]
        c_text = ["static u64 %s(%s) {" % (self.name, c_parameters)]
        c_text += ["  " + line for line in self.declarations]
        c_text += c_start + self.c_lines + c_end + ["}"]
        return "\n".join(ir_text), "\n".join(c_text)


def helper(rng, name):
    """A function with many parameters, so that some are passed on the stack."""
    kinds = ["i64", "i32", "i8", "i16", "i5", "i1", "f32", "f64"]
    parameters = []
    for _ in range(rng.randint(1, 20)):
        ir_type = rng.choice(kinds)
        extension = rng.choice(["sext", "zext"]) if ir_type in ("i8", "i16", "i5") else ""
        parameters.append((ir_type, extension))
    ir_parameters = ", ".join(
        "%s %s%%p%d" % (ir_type, extension + " " if extension else "", index)
        for index, (ir_type, extension) in enumerate(parameters))
    c_parameters = ", ".join(
        "%s p%d" % (c_type(ir_type), index) for index, (ir_type, _) in enumerate(parameters))
    ir_text = ["fn i64 $%s(%s) noinline {" % (name, ir_parameters), "@entry:",
               "  %h = copy i64 7"]
    c_text = ["static u64 %s(%s) {" % (name, c_parameters), "  u64 h = 7;"]
    for index, (ir_type, _) in enumerate(parameters):
        wide = "%%p%d" % index
        if ir_type == "f32":
            ir_text.append("  %%b%d = bitcast f32 %%p%d to i32" % (index, index))
            ir_text.append("  %%w%d = zext i32 %%b%d to i64" % (index, index))
            wide, c_wide = "%%w%d" % index, "bits32(p%d)" % index
        elif ir_type == "f64":
            ir_text.append("  %%w%d = bitcast f64 %%p%d to i64" % (index, index))
            wide, c_wide = "%%w%d" % index, "bits64(p%d)" % index
        else:
            c_wide = "p%d" % index
            if ir_type != "i64":
                ir_text.append("  %%w%d = zext %s %%p%d to i64" % (index, ir_type, index))
                wide = "%%w%d" % index
        ir_text.append("  %h = mul i64 %h, 1000003")
        ir_text.append("  %%h = add i64 %%h, %s" % wide)
        c_text.append("  h = h * 1000003 + %s;" % c_wide)
    ir_text += ["  ret %h", "}"]
    c_text += ["  return h;", "}"]
    return (name, parameters, "\n".join(ir_text)), "\n".join(c_text)


def program(seed):
    """Returns the IR text and the C text of one random program."""
    rng = random.Random(seed)
    helpers = []
    c_parts = [PRELUDE, "static unsigned char global_mem[%d];" % MEMORY_SIZE]
    ir_parts = ["extern fn i32 $printf(ptr, ...)",
                "data [%d x i8] $global = zero" % MEMORY_SIZE]
    for index in range(3):
        described, c_text = helper(rng, "h%d" % index)
        helpers.append(described)
        ir_parts.append(described[2])
        c_parts.append(c_text)
    ir_main = ["export fn i32 $main() {", "@entry:"]
    c_main = ["int main(void) {"]
    for index in range(FUNCTIONS):
        ir_text, c_text = Function(rng, "f%d" % index, helpers).build()
        ir_parts.append(ir_text)
        c_parts.append(c_text)
        for call in range(CALLS):
            ints = [rng.choice([0, 1, 2**63, 2**64 - 1, rng.getrandbits(64)]) for _ in range(3)]
            reals = [rng.choice([0.0, -1.0, 2.5, rng.uniform(-1e9, 1e9)]) for _ in range(2)]
            numbers = tuple(ints) + tuple(real.hex() for real in reals)
            ir_main.append("  %%r%d_%d = call i64 $f%d(i64 %d, i64 %d, i64 %d, f64 %s, f64 %s)"
                           % ((index, call, index) + numbers))
            ir_main.append('  call i32 $printf(ptr c"%%llu\\n", ..., i64 %%r%d_%d)'
                           % (index, call))
            c_main.append('  printf("%%llu\\n", (unsigned long long)f%d(%dull, %dull, %dull, '
                          '%s, %s));' % ((index,) + numbers))
    ir_main += ["  ret 0", "}"]
    c_main += ["  return 0;", "}"]
    return "\n".join(ir_parts + ir_main) + "\n", "\n".join(c_parts + c_main) + "\n"


def run(command):
    return subprocess.run(command, capture_output=True, text=True, timeout=60)


def check(seed):
    """Returns None if the program behaves like its C twin, otherwise the reason."""
    ir_text, c_text = program(seed)
    base = str(OUTPUT_DIR / str(seed))
    Path(base + ".ir").write_text(ir_text)
    Path(base + ".c").write_text(c_text)
    tested, reference = base + EXECUTABLE, base + "_ref" + EXECUTABLE
    built = base + (".o" if USE_OBJECT else ".s")
    compile_step = [BACKEND, "--object", base + ".ir", "-o", built] if USE_OBJECT \
        else [BACKEND, base + ".ir", "-o", built]
    steps = [compile_step,
             C_COMPILER + [built, "-o", tested],
             C_COMPILER + ["-O0", "-ffp-contract=off", "-w", base + ".c", "-o", reference, "-lm"]]
    for step in steps:
        completed = run(step)
        if completed.returncode:
            return "%s\n%s" % (" ".join(step), completed.stderr[:2000])
    got, expected = run([tested]), run([reference])
    if got.stdout != expected.stdout or got.returncode != expected.returncode:
        return "output differs (exit %d, expected %d)" % (got.returncode, expected.returncode)
    for name in (base + ".ir", base + ".c", built, tested, reference):
        Path(name).unlink()
    for name in (tested, reference):  # zig cc also writes debug databases
        Path(name).with_suffix(".pdb").unlink(missing_ok=True)
    return None


def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 100
    first = int(sys.argv[2]) if len(sys.argv) > 2 else 0
    OUTPUT_DIR.mkdir(parents=True, exist_ok=True)
    failed = 0
    for seed in range(first, first + count):
        error = check(seed)
        if error:
            failed += 1
            print("seed %d: %s" % (seed, error))
            if failed >= 5:
                break
    print("%d programs, %d failed" % (count, failed))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
