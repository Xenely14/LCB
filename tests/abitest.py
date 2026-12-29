#!/usr/bin/env python3
"""ABI test: random structures, variadic calls and TLS between the backend and a C compiler.

Half of the functions are written in the IR and called from C, the other half
call C from the IR. Each side prints a hash of what it received, and the output
must match a build where both sides are compiled by the C compiler. That is
gcc, on Windows "zig cc"; the CC environment variable overrides it.

    python3 tests/abitest.py [program count] [first seed]

LCB_OBJECT=1 in the environment builds the IR side through the native object
writer (--object: stage 7a) instead of text assembly, skipping the external
assembler step. Programs here use no inline asm, so this never falls back.
TEST_TARGET selects the backend target. Set CC to a C compiler for that
target and TEST_RUNNER to the command used to run its executables.
"""
import difflib
import os
import random
import shlex
import subprocess
import sys
from pathlib import Path

OUTPUT_DIR = Path("build/abi")
BACKEND = "build/lcb"
C_COMPILER = os.environ.get("CC", "zig cc" if os.name == "nt" else "gcc").split()
EXECUTABLE = ".exe" if os.name == "nt" else ".out"
USE_OBJECT = os.environ.get("LCB_OBJECT") == "1"
TARGET = os.environ.get("TEST_TARGET")
RUNNER = shlex.split(os.environ.get("TEST_RUNNER", ""))
SCALARS = ["i8", "i16", "i32", "i64", "f32", "f64"]
C_TYPES = {"i8": "int8_t", "i16": "int16_t", "i32": "int32_t", "i64": "int64_t",
           "f32": "float", "f64": "double"}
FUNCTIONS = 8


class Struct:
    """A random structure or union; earlier ones may be nested in it."""

    def __init__(self, name, rng, earlier):
        self.name = name
        self.union = rng.random() < 0.12
        self.packed = not self.union and rng.random() < 0.08
        self.align = 16 if rng.random() < 0.06 else 0
        small = rng.random() < 0.7  # mostly what fits into registers
        self.fields = []  # (type, array length or 0)
        for _ in range(rng.randint(1, 3 if small else 7)):
            roll = rng.random()
            if roll < 0.12 and earlier:
                self.fields.append((rng.choice(earlier), 0))
            elif roll < 0.25:
                self.fields.append((rng.choice(SCALARS), rng.randint(1, 4)))
            else:
                self.fields.append((rng.choice(SCALARS), 0))

    def ir_declaration(self):
        def field(field_type, length):
            name = ir_name(field_type)
            return "[%d x %s]" % (length, name) if length else name

        kind = "union" if self.union else "struct"
        packed = "packed " if self.packed else ""
        align = "align %d " % self.align if self.align else ""
        return "type :%s = %s%s %s{ %s }" % (
            self.name, packed, kind, align, ", ".join(field(*f) for f in self.fields))

    def c_declaration(self):
        kind = "union" if self.union else "struct"
        attributes = []
        if self.packed:
            attributes.append("packed")
        if self.align:
            attributes.append("aligned(%d)" % self.align)
        prefix = "__attribute__((%s)) " % ", ".join(attributes) if attributes else ""
        body = "".join(
            " %s f%d%s;" % (c_name(field_type), index, "[%d]" % length if length else "")
            for index, (field_type, length) in enumerate(self.fields))
        return "%s %s%s {%s };" % (kind, prefix, self.name, body)

    def leaves(self):
        """Paths to the scalar fields: [(steps, type)].

        A step is (structure name, field index, array index or None, field type).
        """
        found = []
        fields = self.fields[:1] if self.union else self.fields
        for index, (field_type, length) in enumerate(fields):
            for element in range(length or 1):
                step = [(self.name, index, element if length else None, field_type)]
                if isinstance(field_type, Struct):
                    found += [(step + rest, leaf) for rest, leaf in field_type.leaves()]
                else:
                    found.append((step, field_type))
        return found


def c_name(any_type):
    if isinstance(any_type, Struct):
        return "%s %s" % ("union" if any_type.union else "struct", any_type.name)
    return C_TYPES[any_type]


def ir_name(any_type):
    return ":" + any_type.name if isinstance(any_type, Struct) else any_type


def ir_abi_type(any_type):
    # C_TYPES describes signed integers. Narrow C ABI values need the extension.
    name = ir_name(any_type)
    return name + " sext" if name in ("i8", "i16") else name


def c_path(base, steps):
    for _, index, element, _ in steps:
        base += ".f%d" % index + ("" if element is None else "[%d]" % element)
    return base


class IrBody:
    """Instructions of one IR function; %h accumulates the hash."""

    def __init__(self):
        self.lines = []
        self.registers = 0

    def new_register(self):
        self.registers += 1
        return "%%x%d" % self.registers

    def emit(self, text):
        self.lines.append("  " + text)

    def address(self, pointer, steps):
        for owner, index, element, field_type in steps:
            field = self.new_register()
            self.emit("%s = fieldptr :%s %s, %d" % (field, owner, pointer, index))
            pointer = field
            if element is not None:
                item = self.new_register()
                self.emit("%s = elemptr %s %s, %d" % (item, ir_name(field_type), pointer, element))
                pointer = item
        return pointer

    def mix(self, value, ir_type):
        """Adds a value to the hash."""
        if ir_type == "f64":
            raw = self.new_register()
            self.emit("%s = bitcast f64 %s to i64" % (raw, value))
            value = raw
        elif ir_type == "f32":
            raw, wide = self.new_register(), self.new_register()
            self.emit("%s = bitcast f32 %s to i32" % (raw, value))
            self.emit("%s = zext i32 %s to i64" % (wide, raw))
            value = wide
        elif ir_type != "i64":
            wide = self.new_register()
            self.emit("%s = sext %s %s to i64" % (wide, ir_type, value))
            value = wide
        self.emit("%h = mul i64 %h, 1000003")
        self.emit("%%h = add i64 %%h, %s" % value)

    def derive(self, ir_type, salt):
        """A value of the given type computed from the hash and a number."""
        salted = self.new_register()
        self.emit("%s = add i64 %%h, %d" % (salted, salt))
        if ir_type == "i64":
            return salted
        if ir_type[0] == "i":
            result = self.new_register()
            self.emit("%s = trunc i64 %s to %s" % (result, salted, ir_type))
            return result
        narrow, low, result = self.new_register(), self.new_register(), self.new_register()
        self.emit("%s = trunc i64 %s to i32" % (narrow, salted))
        self.emit("%s = and i32 %s, 65535" % (low, narrow))
        self.emit("%s = uitofp i32 %s to %s" % (result, low, ir_type))
        return result


def c_derive(leaf_type, salt):
    if leaf_type[0] == "i":
        return "(%s)(h + %dull)" % (C_TYPES[leaf_type], salt)
    return "(%s)((h + %dull) & 65535)" % (C_TYPES[leaf_type], salt)


def c_mix(expression, leaf_type):
    if leaf_type == "f64":
        expression = "bits64(%s)" % expression
    elif leaf_type == "f32":
        expression = "bits32(%s)" % expression
    else:
        expression = "(u64)(int64_t)%s" % expression
    return "  h = h * 1000003 + %s;" % expression


def constant(rng, ir_type):
    """A random constant: (IR spelling, C expression)."""
    if ir_type[0] == "f":
        number = float(rng.randint(-1000, 1000)) / 8
        return number.hex(), number.hex()
    bits = int(ir_type[1:])
    number = rng.randrange(-(1 << (bits - 1)), 1 << (bits - 1))
    if bits == 64 and number == -(1 << 63):
        number += 1
    return str(number), "(%s)%dll" % (C_TYPES[ir_type], number)


def signature(rng, structs):
    """A random return type and parameter list."""
    pool = structs * 2 + SCALARS
    parameters = [rng.choice(pool) for _ in range(rng.randint(1, rng.choice([3, 6, 14])))]
    return rng.choice(structs + structs + SCALARS), parameters


# ---- the function that takes the arguments and returns a result ----

def callee_c(name, return_type, parameters):
    arguments = ", ".join("%s p%d" % (c_name(t), index) for index, t in enumerate(parameters))
    lines = ["%s %s(%s) {" % (c_name(return_type), name, arguments), "  u64 h = 17;"]
    for index, parameter in enumerate(parameters):
        if isinstance(parameter, Struct):
            lines += [c_mix(c_path("p%d" % index, steps), leaf)
                      for steps, leaf in parameter.leaves()]
        else:
            lines.append(c_mix("p%d" % index, parameter))
    lines.append('  printf("got %llu\\n", (unsigned long long)h);')
    if isinstance(return_type, Struct):
        lines.append("  %s r;" % c_name(return_type))
        lines.append("  memset(&r, 0, sizeof r);")
        for salt, (steps, leaf) in enumerate(return_type.leaves()):
            lines.append("  %s = %s;" % (c_path("r", steps), c_derive(leaf, salt)))
        lines.append("  return r;")
    else:
        lines.append("  return %s;" % c_derive(return_type, 5))
    return "\n".join(lines + ["}"])


def callee_ir(name, return_type, parameters):
    body = IrBody()
    body.emit("%h = copy i64 17")
    for index, parameter in enumerate(parameters):
        if isinstance(parameter, Struct):
            for steps, leaf in parameter.leaves():
                pointer = body.address("%%p%d" % index, steps)
                value = body.new_register()
                body.emit("%s = load %s %s" % (value, leaf, pointer))
                body.mix(value, leaf)
        else:
            body.mix("%%p%d" % index, parameter)
    body.emit('call i32 $printf(ptr c"got %llu\\n", ..., i64 %h)')
    if isinstance(return_type, Struct):
        body.emit("%%r = alloca :%s" % return_type.name)
        body.emit("memset %%r, 0, sizeof :%s" % return_type.name)
        for salt, (steps, leaf) in enumerate(return_type.leaves()):
            value = body.derive(leaf, salt)
            body.emit("store %s %s, %s" % (leaf, value, body.address("%r", steps)))
        body.emit("ret %r")
    else:
        body.emit("ret %s" % body.derive(return_type, 5))
    arguments = ", ".join("%s %%p%d" % (ir_abi_type(t), index) for index, t in enumerate(parameters))
    header = "export fn %s $%s(%s) {" % (ir_abi_type(return_type), name, arguments)
    return "\n".join([header, "@entry:"] + body.lines + ["}"])


# ---- the calling side ----

def argument_values(rng, parameters):
    """A constant per scalar; for a structure, one per scalar field."""
    values = []
    for parameter in parameters:
        if isinstance(parameter, Struct):
            values.append([(steps, leaf, constant(rng, leaf))
                           for steps, leaf in parameter.leaves()])
        else:
            values.append(constant(rng, parameter))
    return values


def caller_c(name, target, return_type, parameters, values):
    lines = ["void %s(void) {" % name, "  u64 h = 3;"]
    arguments = []
    for index, (parameter, value) in enumerate(zip(parameters, values)):
        if isinstance(parameter, Struct):
            lines.append("  %s a%d;" % (c_name(parameter), index))
            lines.append("  memset(&a%d, 0, sizeof a%d);" % (index, index))
            lines += ["  %s = %s;" % (c_path("a%d" % index, steps), number[1])
                      for steps, _, number in value]
            arguments.append("a%d" % index)
        else:
            arguments.append(value[1])
    lines.append("  %s r = %s(%s);" % (c_name(return_type), target, ", ".join(arguments)))
    if isinstance(return_type, Struct):
        lines += [c_mix(c_path("r", steps), leaf) for steps, leaf in return_type.leaves()]
    else:
        lines.append(c_mix("r", return_type))
    lines.append('  printf("back %llu\\n", (unsigned long long)h);')
    return "\n".join(lines + ["}"])


def caller_ir(name, target, return_type, parameters, values):
    body = IrBody()
    body.emit("%h = copy i64 3")
    arguments = []
    for index, (parameter, value) in enumerate(zip(parameters, values)):
        if isinstance(parameter, Struct):
            body.emit("%%a%d = alloca :%s" % (index, parameter.name))
            body.emit("memset %%a%d, 0, sizeof :%s" % (index, parameter.name))
            for steps, leaf, number in value:
                pointer = body.address("%%a%d" % index, steps)
                body.emit("store %s %s, %s" % (leaf, number[0], pointer))
            arguments.append(":%s %%a%d" % (parameter.name, index))
        else:
            arguments.append("%s %s" % (ir_abi_type(parameter), value[0]))
    body.emit("%%r = call %s $%s(%s)" % (ir_abi_type(return_type), target, ", ".join(arguments)))
    if isinstance(return_type, Struct):
        for steps, leaf in return_type.leaves():
            pointer = body.address("%r", steps)
            value = body.new_register()
            body.emit("%s = load %s %s" % (value, leaf, pointer))
            body.mix(value, leaf)
    else:
        body.mix("%r", return_type)
    body.emit('call i32 $printf(ptr c"back %llu\\n", ..., i64 %h)')
    body.emit("ret")
    return "\n".join(["export fn $%s() {" % name, "@entry:"] + body.lines + ["}"])


# ---- variadic functions and TLS ----

# type of a variadic argument -> the tag passed before it: the three scalars
# always 0/1/2, each structure (by identity, see program()) a tag of its own
# from 3 up, since vaarg needs a concrete type at compile time and so gets
# its own switch/if-chain case per shape, never a single generic one.
SCALAR_VARIADIC_TAGS = {"i32": 0, "i64": 1, "f64": 2}


def variadic_tags(structs):
    tags = dict(SCALAR_VARIADIC_TAGS)
    tags.update((s, 3 + index) for index, s in enumerate(structs))
    return tags


def variadic_ir(name, structs):
    """A variadic function, written in the IR, reading a tagged sequence of
    scalars and structures and returning a hash of what it got: the IR twin
    of variadic_c below. Each distinct structure shape is its own switch
    case (vaarg needs a concrete type at compile time), mixing straight into
    %h itself (body.mix, as callee_ir already does for a named structure
    parameter) rather than through the shared %v the scalar cases use, so
    those cases jump past the scalar-only %v mixing at @mix straight to
    @after."""
    cases = "".join(", %d: @s%d" % (3 + index, index) for index in range(len(structs)))
    body = IrBody()
    body.lines = [
        "@entry:", "  %h = copy i64 11", "  %i = copy i32 0", "  jmp @loop",
        "@loop:", "  %more = slt i32 %i, %n", "  br %more, @body, @done",
        "@body:", "  %kind = vaarg i32 %ap",
        "  switch i32 %%kind, @word [ 1: @long, 2: @real%s ]" % cases,
        "@word:", "  %a = vaarg i32 %ap", "  %v = sext i32 %a to i64", "  jmp @mix",
        "@long:", "  %v = vaarg i64 %ap", "  jmp @mix",
        "@real:", "  %d = vaarg f64 %ap", "  %v = bitcast f64 %d to i64", "  jmp @mix",
        "@mix:", "  %h = mul i64 %h, 1000003", "  %h = add i64 %h, %v", "  jmp @after",
    ]
    for index, s in enumerate(structs):
        body.lines.append("@s%d:" % index)
        pointer = body.new_register()
        body.emit("%s = vaarg :%s %%ap" % (pointer, s.name))
        for steps, leaf in s.leaves():
            field_pointer = body.address(pointer, steps)
            value = body.new_register()
            body.emit("%s = load %s %s" % (value, leaf, field_pointer))
            body.mix(value, leaf)
        body.emit("jmp @after")
    body.lines += [
        "@after:", "  %i = add i32 %i, 1", "  jmp @loop",
        "@done:", "  ret %h",
    ]
    list_fn = "\n".join(["export fn i64 $%s_list(i32 %%n, valist %%ap) {" % name] + body.lines + ["}"])
    entry_fn = ("export fn i64 $%s(i32 %%n, ...) {\n@entry:\n  %%ap = alloca :va_list\n"
               "  vastart %%ap\n  %%r = call i64 $%s_list(i32 %%n, valist %%ap)\n  ret %%r\n}"
               % (name, name))
    return entry_fn + "\n\n" + list_fn


def variadic_c(name, structs):
    """The pure-C twin of variadic_ir above: one "else if" per structure
    shape, each reading and mixing its own leaves inline instead of through
    the shared scalar "v", guarded out of the trailing "h = h*1000003+v" the
    same way variadic_ir's struct cases jump past @mix."""
    lines = [
        "u64 %s_list(int n, va_list ap) {" % name,
        "  u64 h = 11;",
        "  for (int i = 0; i < n; i++) {",
        "    int kind = va_arg(ap, int);",
        "    u64 v = 0;",
        "    if (kind == 1) v = va_arg(ap, int64_t);",
        "    else if (kind == 2) v = bits64(va_arg(ap, double));",
    ]
    for index, s in enumerate(structs):
        lines.append("    else if (kind == %d) {" % (3 + index))
        lines.append("      %s tmp = va_arg(ap, %s);" % (c_name(s), c_name(s)))
        lines += ["  " + c_mix(c_path("tmp", steps), leaf) for steps, leaf in s.leaves()]
        lines.append("      continue;")
        lines.append("    }")
    lines += [
        "    else v = (u64)(int64_t)va_arg(ap, int);",
        "    h = h * 1000003 + v;",
        "  }",
        "  return h;",
        "}",
        "",
        "u64 %s(int n, ...) {" % name,
        "  va_list ap;",
        "  va_start(ap, n);",
        "  u64 h = %s_list(n, ap);" % name,
        "  va_end(ap);",
        "  return h;",
        "}",
    ]
    return "\n".join(lines)

# C passes its va_list to the IR, the IR passes its own one to C.
C_TO_IR_LIST = """u64 c_to_ir(int n, ...) {
  va_list ap; va_start(ap, n); u64 h = vx_list(n, ap); va_end(ap); return h; }"""

IR_TO_C_LIST = """export fn i64 $ir_to_c(i32 %n, ...) {
@entry:
  %ap = alloca :va_list
  vastart %ap
  %r = call i64 $vc_list(i32 %n, valist %ap)
  ret %r
}"""

# The named parameters take several registers and part of the stack.
FORWARD_IR = """export fn i32 $NAME(i64 %a, f64 %b, i64 %c, i64 %d, i64 %e, i64 %f, i64 %g, ptr %fmt, ...) {
@entry:
  %ap = alloca :va_list
  vastart %ap
  %r = call i32 $vprintf(ptr %fmt, valist %ap)
  ret %r
}"""

FORWARD_C = """int forward(long long a, double b, long long c, long long d, long long e, long long f, long long g, const char *fmt, ...) {
  va_list ap; va_start(ap, fmt); int r = vprintf(fmt, ap); va_end(ap); return r; }"""

TLS_IR = """export fn $tls_step() {
@entry:
  %p = tlsaddr $their_tls
  %a = load i32 %p
  %b = add i32 %a, 7
  store i32 %b, %p
  %q = tlsaddr $our_tls
  %c = load i64 %q
  %w = sext i32 %b to i64
  %d = add i64 %c, %w
  store i64 %d, %q
  ret
}"""


def variadic_arguments(rng, structs):
    """A random tagged sequence of scalars and structures: (kind, value)
    pairs, kind a scalar type string or a Struct (see variadic_tags), value
    a scalar constant() pair or, for a structure, one leaf constant per
    field (the shape argument_values already uses for a named parameter)."""
    pool = list(SCALAR_VARIADIC_TAGS) + list(structs)
    kinds = [rng.choice(pool) for _ in range(rng.randint(0, 14))]
    return [(kind, constant(rng, kind) if isinstance(kind, str) else
            [(steps, leaf, constant(rng, leaf)) for steps, leaf in kind.leaves()])
           for kind in kinds]


def c_variadic_call(items, tags, prefix):
    """Local C variables for the structures among items, plus the (tag,
    value) argument list referencing them by name: for a variadic call made
    directly in C (main() itself, or a twin's pure-C function), since a
    structure argument needs a real local to pass by value, not an inline
    expression."""
    lines, parts = [], []
    for index, (kind, value) in enumerate(items):
        if isinstance(kind, str):
            parts.append("%d, %s" % (tags[kind], value[1]))
            continue
        name = "%s%d" % (prefix, index)
        lines.append("  %s %s;" % (c_name(kind), name))
        lines.append("  memset(&%s, 0, sizeof %s);" % (name, name))
        lines += ["  %s = %s;" % (c_path(name, steps), number[1]) for steps, _, number in value]
        parts.append("%d, %s" % (tags[kind], name))
    return lines, ", ".join(parts)


def ir_variadic_call(items, tags, prefix):
    """The IR twin of c_variadic_call above: alloca+store lines building a
    local per structure, plus the IR-syntax "type value, ..." argument list
    (each entry preceded by its own "i32 TAG,", matching VARIADIC_IR/
    variadic_c's own tag-then-value convention) for a variadic call made
    directly in the IR."""
    body = IrBody()
    parts = []
    for index, (kind, value) in enumerate(items):
        if isinstance(kind, str):
            parts.append("i32 %d, %s %s" % (tags[kind], kind, value[0]))
            continue
        name = "%s%d" % (prefix, index)
        body.emit("%%%s = alloca :%s" % (name, kind.name))
        body.emit("memset %%%s, 0, sizeof :%s" % (name, kind.name))
        for steps, leaf, number in value:
            pointer = body.address("%" + name, steps)
            body.emit("store %s %s, %s" % (leaf, number[0], pointer))
        parts.append("i32 %d, :%s %%%s" % (tags[kind], kind.name, name))
    return body.lines, parts


def program(seed):
    """Returns the IR text, the shared C text and the C twin of the IR text."""
    rng = random.Random(seed)
    structs = []
    for index in range(6):
        structs.append(Struct("S%d" % index, rng, structs))
    head = ["#include <stdarg.h>", "#include <stdint.h>", "#include <stdio.h>",
            "#include <string.h>", "typedef unsigned long long u64;",
            "static u64 bits64(double d) { u64 v; memcpy(&v, &d, 8); return v; }",
            "static u64 bits32(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }"]
    head += [s.c_declaration() for s in structs]
    ir = ["extern fn i32 $printf(ptr, ...)", "extern fn i32 $vprintf(ptr, valist)"]
    ir += [s.ir_declaration() for s in structs]

    # "twin" is the C version of what the tested build takes from the IR.
    twin, common, main_body = [], [], []
    for index in range(FUNCTIONS):
        return_type, parameters = signature(rng, structs)
        values = argument_values(rng, parameters)
        inbound = index % 2 == 0  # C calls the IR, otherwise the IR calls C
        callee, caller = "callee%d" % index, "caller%d" % index
        head.append("%s %s(%s);" % (c_name(return_type), callee,
                                    ", ".join(map(c_name, parameters))))
        head.append("void %s(void);" % caller)
        if inbound:
            ir.append(callee_ir(callee, return_type, parameters))
            twin.append(callee_c(callee, return_type, parameters))
            common.append(caller_c(caller, callee, return_type, parameters, values))
        else:
            common.append(callee_c(callee, return_type, parameters))
            ir.append("extern fn %s $%s(%s)"
                      % (ir_abi_type(return_type), callee, ", ".join(map(ir_abi_type, parameters))))
            ir.append(caller_ir(caller, callee, return_type, parameters, values))
            twin.append(caller_c(caller, callee, return_type, parameters, values))
        main_body.append("  %s();" % caller)

    head += ["u64 vx(int n, ...);", "u64 vc(int n, ...);", "void varcall(void);",
             "u64 vx_list(int n, va_list ap);", "u64 vc_list(int n, va_list ap);",
             "u64 c_to_ir(int n, ...);", "u64 ir_to_c(int n, ...);",
             "int forward(long long, double, long long, long long, long long, long long,"
             " long long, const char *, ...);",
             "extern __thread int their_tls;", "extern __thread long long our_tls;",
             "void tls_step(void);"]

    # C calls a variadic function written in the IR
    tags = variadic_tags(structs)
    ir.append(variadic_ir("vx", structs))
    twin.append(variadic_c("vx", structs))
    common.append(variadic_c("vc", structs))
    into, out_of = variadic_arguments(rng, structs), variadic_arguments(rng, structs)

    # a structure argument needs a real local to pass by value, so build one
    # set of locals (into_lines) shared by both calls below, which use the
    # identical tagged argument list.
    into_lines, passed = c_variadic_call(into, tags, "into")
    main_body += into_lines
    arguments = "%d%s" % (len(into), ", " + passed if passed else "")
    main_body.append('  printf("vx %%llu\\n", vx(%s));' % arguments)
    common.append(C_TO_IR_LIST)
    main_body.append('  printf("c_to_ir %%llu\\n", c_to_ir(%s));' % arguments)

    # the IR calls a variadic function written in C: once from the IR
    # itself (varcall), once as its pure-C twin -- each needs its own copy
    # of the argument locals, since the two live in unrelated functions.
    ir_lines, ir_parts = ir_variadic_call(out_of, tags, "out")
    ir_passed = "".join(", " + part for part in ir_parts)
    ir.append("extern fn i64 $vc(i32, ...)")
    ir.append("export fn $varcall() {\n@entry:\n%s\n  %%r = call i64 $vc(i32 %d, ...%s)\n"
              "  call i32 $printf(ptr c\"vc %%llu\\n\", ..., i64 %%r)\n  ret\n}"
              % ("\n".join(ir_lines), len(out_of), ir_passed))
    twin_lines, c_passed = c_variadic_call(out_of, tags, "out")
    twin.append('void varcall(void) {\n%s\n  printf("vc %%llu\\n", vc(%d%s));\n}'
               % ("\n".join(twin_lines), len(out_of), ", " + c_passed if c_passed else ""))
    main_body.append("  varcall();")
    ir.append("extern fn i64 $vc_list(i32, valist)")
    ir.append(IR_TO_C_LIST)
    twin.append("u64 ir_to_c(int n, ...) {\n  va_list ap; va_start(ap, n);"
                " u64 h = vc_list(n, ap); va_end(ap); return h; }")
    irtoc_lines, irtoc_passed = c_variadic_call(out_of, tags, "irtoc")
    main_body += irtoc_lines
    main_body.append('  printf("ir_to_c %%llu\\n", ir_to_c(%d%s));'
                     % (len(out_of), ", " + irtoc_passed if irtoc_passed else ""))

    # valist: the variable arguments go on to vprintf
    reals = [rng.randint(-99, 99) / 4 for _ in range(10)]
    ints = [rng.randint(-99999, 99999) for _ in range(8)]
    format_string = " ".join(["%.2f"] * len(reals) + ["%d"] * len(ints)) + "\\n"
    ir.append(FORWARD_IR.replace("NAME", "forward"))
    twin.append(FORWARD_C)
    numbers = ", ".join([real.hex() for real in reals] + [str(number) for number in ints])
    main_body.append('  forward(1, 2.0, 3, 4, 5, 6, 7, "%s", %s);' % (format_string, numbers))

    # TLS: one variable defined by C, one by the IR
    start = rng.randint(1, 1000)
    common.append("__thread int their_tls = %d;" % start)
    ir.append("extern data tls i32 $their_tls")
    ir.append("export data tls i64 $our_tls = %d" % (start * 3))
    ir.append(TLS_IR)
    twin.append("__thread long long our_tls = %d;\n"
                "void tls_step(void) { their_tls += 7; our_tls += their_tls; }" % (start * 3))
    main_body.append("  tls_step(); tls_step();")
    main_body.append('  printf("tls %d %lld\\n", their_tls, our_tls);')

    common.append("int main(void) {\n%s\n  return 0;\n}" % "\n".join(main_body))
    return ("\n".join(ir) + "\n", "\n".join(head + common) + "\n",
            "\n".join(head + twin) + "\n")


def run(command):
    return subprocess.run(command, capture_output=True, text=True, timeout=60)


def check(seed):
    """Returns None if both builds print the same, otherwise the reason."""
    ir_text, common_text, twin_text = program(seed)
    base = str(OUTPUT_DIR / str(seed))
    Path(base + ".ir").write_text(ir_text)
    Path(base + "_main.c").write_text(common_text)
    Path(base + "_twin.c").write_text(twin_text)
    tested, reference = base + EXECUTABLE, base + "_ref" + EXECUTABLE
    compiler = C_COMPILER + ["-O1", "-w"]
    built = base + (".o" if USE_OBJECT else ".s")
    compile_step = [BACKEND]
    if TARGET:
        compile_step += ["--target", TARGET]
    if USE_OBJECT:
        compile_step.append("--object")
    compile_step += [base + ".ir", "-o", built]
    steps = [compile_step,
             compiler + [base + "_main.c", built, "-o", tested],
             compiler + [base + "_main.c", base + "_twin.c", "-o", reference]]
    for step in steps:
        completed = run(step)
        if completed.returncode:
            return "%s\n%s" % (" ".join(step), completed.stderr[:2000])
    expected = run(RUNNER + [reference])
    if expected.returncode:
        return "reference failed (exit %d)\n%s" % (expected.returncode, expected.stderr[:2000])
    got = run(RUNNER + [tested])
    if got.stdout != expected.stdout or got.returncode:
        difference = "\n".join(difflib.unified_diff(expected.stdout.splitlines(), got.stdout.splitlines(),
                                                    "C reference", "IR", lineterm=""))
        return "output differs (exit %d, expected 0)\n%s" % (got.returncode, (got.stderr + difference)[:2000])
    for name in (base + ".ir", base + "_main.c", base + "_twin.c", built, tested, reference):
        Path(name).unlink()
    for name in (tested, reference):  # zig cc also writes debug databases
        Path(name).with_suffix(".pdb").unlink(missing_ok=True)
    return None


def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 100
    first = int(sys.argv[2]) if len(sys.argv) > 2 else 0
    OUTPUT_DIR.mkdir(parents=True, exist_ok=True)
    failed, checked = 0, 0
    for seed in range(first, first + count):
        checked += 1
        error = check(seed)
        if error:
            failed += 1
            print("seed %d: %s" % (seed, error))
            if failed >= 5:
                break
    print("%d programs, %d failed" % (checked, failed))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
