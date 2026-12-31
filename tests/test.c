/* Parser and verifier tests. The arguments are .ir files that must be accepted.
 * Then error cases and random mutations of the same files are checked. */
#include <stdint.h>

#include "../src/build.h"
#include "../src/codegen/arm64/arm64.h"
#include "../src/codegen/x86/encode.h"
#include "../src/codegen/x86_64/x86.h"
#include "../src/files.h"
#include "../src/object/bytes.h"
#include "../src/object/object.h"
#include "../src/optimize/optimize.h"
#include "errors.h"
#include "roundtrip.h"

#define MUTANTS 4000
#define MAX_CHANGES 3
#define MAX_PIECE 12

static int failures = 0;

static void check_unique_names(void) {
    Arena arena = {0};
    Map names = {0};
    map_put(&arena, &names, "value.2", 7, 1);
    if (strcmp(ir_unique_name(&arena, &names, "value"), "value.1") ||
        strcmp(ir_unique_name(&arena, &names, "value"), "value.3") ||
        strcmp(ir_unique_name(&arena, &names, "value.1"), "value.1.1") ||
        strcmp(ir_unique_name(&arena, &names, "value"), "value.4")) {
        fprintf(stderr, "generated names collided or skipped a free suffix\n");
        failures++;
    }
    arena_free(&arena);
}

/* Signed builder literals use the same representation as tokenized IR. */
static void check_builder_integers(void) {
    static const int64_t inputs[] = {INT64_MIN, -42, -1, 0, 1, INT64_MAX};
    IrModule *module = ir_module_new();
    for (size_t index = 0; index < sizeof inputs / sizeof *inputs; index++) {
        int64_t value = inputs[index];
        IrOperand operand = ir_const_i64(module, value);
        const IrConstant *constant = ir_constant(module, operand);
        if (constant->value.low != (uint64_t)value || constant->negative != (value < 0) ||
            !int128_fits(constant->value, constant->negative != 0, 64)) {
            fprintf(stderr, "builder misrepresented %lld\n", (long long)value);
            failures++;
        }
    }
    ir_module_free(module);
}

/* A trailing ellipsis affects the ABI even if the argument list ends there. */
static void check_builder_variadic(void) {
    const char source[] = "extern fn $log(ptr, ...)\n";
    IrError error = {0};
    IrModule *module = ir_parse(source, sizeof source - 1, &error);
    uint32_t symbol;
    if (!module || ir_build_declare(module, "test", 4, IR_SYMBOL_FUNCTION, 0, 2, &symbol)) abort();
    IrFunction *fn = ir_build_function(module, symbol);
    uint32_t entry = ir_build_block(module, fn, "entry");
    IrArgument arg = {.type = IR_PTR, .value = ir_const_cstring(module, "ok", 2)};
    IrOperand callee = ir_const_symbol(module, ir_build_find_symbol(module, "log", 3, 1));
    ir_build_call(module, fn, entry, IR_CONVENTION_C, IR_VOID, IR_EXTENSION_NONE,
                  IR_NONE, callee, &arg, 1, IR_VARIADIC_EMPTY, IR_NONE, 3);
    ir_build_ret(module, fn, entry, IR_NONE, 4);
    if (!ir_verify(module, &error)) {
        fprintf(stderr, "builder lost trailing ellipsis: %s\n", error.message);
        failures++;
    }
    ir_module_free(module);
}

/* User names can coincide with generated ones. Text must preserve both handles. */
static void check_builder_names(void) {
    IrModule *module = ir_module_new(), *parsed;
    IrError error;
    uint32_t symbol, entry, next;
    IrOperand argument, sum;
    IrFunction *function;
    size_t length;
    char *text;

    if (ir_build_declare(module, "sum", 3, IR_SYMBOL_FUNCTION, IR_SYMBOL_EXPORT, 1, &symbol)) abort();
    function = ir_build_function(module, symbol);
    function->return_type = IR_I32;
    argument = ir_build_parameter(module, function, IR_I32, IR_EXTENSION_NONE, false, "t2");
    entry = ir_build_block(module, function, "b1");
    next = ir_build_block(module, function, NULL);
    sum = ir_build_binary(module, function, entry, IR_OP_ADD, IR_I32, argument, argument, IR_NONE, 2);
    ir_build_jmp(module, function, entry, next, 3);
    ir_build_ret(module, function, next, sum, 4);
    text = ir_print(module, &length);
    parsed = ir_parse(text, length, &error);
    if (!parsed || !ir_verify(parsed, &error) || parsed->symbols.data[0].function->locals.length != 3) {
        fprintf(stderr, "builder name collision after printing: %s\n%s", error.message, text);
        failures++;
    }
    ir_module_free(parsed);
    ir_module_free(module);
    free(text);
}

static void check_float_literals(void) {
    const char source[] = "data [6 x f64] $values = [0.0, -0.0, inf, -inf, nan, -nan]\n";
    IrError error = {0};
    IrModule *module = ir_parse(source, sizeof source - 1, &error);
    size_t length;
    char *text = module ? ir_print(module, &length) : NULL;
    if (!text || !strstr(text, "[0.0, -0.0, inf, -inf, nan, -nan]")) {
        fprintf(stderr, "float literal signs changed: %s\n", text ? text : error.message);
        failures++;
    }
    free(text);
    ir_module_free(module);
}

static void check_formatting(void) {
    Arena arena = {0};
    Buffer buffer = {0};
    char word[268];
    memset(word, 'a', sizeof word - 1);
    word[sizeof word - 1] = 0;
    for (int length = 0; length < (int)sizeof word; length++) {
        buffer.length = 0;
        buffer_string(&buffer, "prefix:");
        buffer_printf(&buffer, "%.*s", length, word);
        buffer_printf(&buffer, "/%d", length);
        const char *name = arena_printf(&arena, "prefix:%.*s/%d", length, word, length);
        char expected[300];
        snprintf(expected, sizeof expected, "prefix:%.*s/%d", length, word, length);
        if (buffer.length != strlen(expected) || strcmp(buffer.data, expected) || strcmp(name, expected)) {
            fprintf(stderr, "formatted text mismatch at length %d\n", length);
            failures++;
            break;
        }
    }
    free(buffer.data);
    arena_free(&arena);
}

static void check_binary_buffer(void) {
    Buffer bytes = {0};
    buffer_u8(&bytes, 10);
    buffer_u16(&bytes, 0x1234);
    buffer_u32(&bytes, 0x89abcdef);
    buffer_u64(&bytes, UINT64_C(0x0123456789abcdef));
    buffer_align(&bytes, 0);
    buffer_align(&bytes, 512);
    buffer_align(&bytes, 512);
    if (bytes.length != 512 || bytes.data[0] != 10 || bytes.data[1] != 0x34 ||
        read_u16(bytes.data + 1) != 0x1234 || read_u32(bytes.data + 3) != 0x89abcdef ||
        read_u64(bytes.data + 7) != UINT64_C(0x0123456789abcdef) ||
        memcmp(bytes.data + 15, (char[498]){0}, 498) ||
        !bytes_fit(512, 512, 0) || bytes_fit(512, 511, 2) || bytes_fit(512, 1, UINT64_MAX)) {
        fprintf(stderr, "binary buffer or alignment mismatch\n");
        failures++;
    }
    free(bytes.data);
}

static void check_arm64_masks(void) {
    for (unsigned size = 2; size <= 64; size *= 2) {
        uint64_t repeat = UINT64_MAX / (UINT64_MAX >> (64 - size));
        for (unsigned ones = 1; ones < size; ones++) {
            uint64_t value = repeat * ((UINT64_C(1) << ones) - 1);
            unsigned imms = (size == 64 ? 0 : 64 - 2 * size) | (ones - 1);
            for (unsigned rotation = 0; rotation < size; rotation++) {
                uint32_t expected = (size == 64 ? 0x12400000u : 0x12000000u) | rotation << 16 | imms << 10;
                if (arm64_logical_immediate(value, 8) != expected ||
                    (size <= 32 && arm64_logical_immediate((uint32_t)value, 4) != expected)) {
                    fprintf(stderr, "incorrect AArch64 mask with %u bits and rotation %u\n", size, rotation);
                    failures++;
                    return;
                }
                value = value >> 1 | value << 63;
            }
        }
    }
    if (arm64_logical_immediate(0, 8) || arm64_logical_immediate(UINT32_MAX, 4) ||
        arm64_logical_immediate(UINT64_MAX, 8) || arm64_logical_immediate(0x55, 8)) {
        fprintf(stderr, "invalid AArch64 mask accepted\n");
        failures++;
    }
}

static void check_arm64_moves(void) {
    static const struct { uint64_t value; unsigned count; } cases[] = {
        {0, 1}, {UINT64_MAX, 1}, {UINT32_MAX, 1}, {0xffff1234, 1}, {0x1234ffff, 1},
        {UINT64_C(0xffff1234ffff0000), 2}, {UINT64_C(0x123456789abcdef0), 4}
    };
    for (unsigned index = 0; index < sizeof cases / sizeof *cases; index++) {
        Arm64Move moves[4];
        unsigned count = arm64_constant_moves(cases[index].value, moves);
        uint64_t result = 0;
        for (unsigned step = 0; step < count; step++) {
            Arm64Move move = moves[step];
            uint64_t part = (uint64_t)move.chunk << move.shift;
            if (move.kind == ARM64_MOVN32) result = (uint32_t)~part;
            else if (move.kind == ARM64_MOVN) result = ~part;
            else if (move.kind == ARM64_MOVZ) result = part;
            else result = (result & ~(UINT64_C(0xffff) << move.shift)) | part;
        }
        if (result != cases[index].value || count != cases[index].count) {
            fprintf(stderr, "incorrect AArch64 constant in case %u\n", index);
            failures++;
        }
    }
}

static void check_x86_addressing(void) {
    Buffer bytes = {0};
    MirOperand addresses[] = {
        mir_memory(RBP, -128), mir_memory(R13, 0), mir_memory(RSP, 127),
        mir_memory(R12, 128), mir_memory(MIR_NO_REG, -129)
    };
    addresses[2].index = RAX;
    addresses[4].index = RCX;
    addresses[2].scale = addresses[4].scale = 4;
    for (unsigned index = 0; index < sizeof addresses / sizeof *addresses; index++)
        x86_modrm(&bytes, RDX, &addresses[index]);
    static const uint8_t expected[] = {
        0x55, 0x80, 0x55, 0, 0x54, 0x84, 0x7f,
        0x94, 0x24, 0x80, 0, 0, 0, 0x14, 0x8d, 0x7f, 0xff, 0xff, 0xff
    };
    if (bytes.length != sizeof expected || memcmp(bytes.data, expected, sizeof expected)) {
        fprintf(stderr, "incorrect x86 ModR/M or SIB encoding\n");
        failures++;
    }
    free(bytes.data);
}

static void check_section_names(void) {
    Arena arena = {0};
    Object object;
    object_init(&object, &arena);
    for (unsigned index = 0; index < 64; index++) {
        const char *name = arena_printf(&arena, ".part%u", index);
        object_section(&object, name, OBJ_SECTION_WRITE);
    }
    for (unsigned index = 0; index < 64; index++) {
        char name[16];
        snprintf(name, sizeof name, ".part%u", index);
        if (object_section(&object, name, OBJ_SECTION_WRITE) != &object.sections.data[index]) {
            fprintf(stderr, "expected section %s at index %u\n", name, index);
            failures++;
            break;
        }
    }
    object_free(&object);
    arena_free(&arena);
}

/* A late local changes the indices of both an import and a weak definition. */
static void check_elf_relocations(IrTarget target) {
    Arena arena = {0};
    Object source, decoded;
    object_init(&source, &arena);
    object_init(&decoded, &arena);
    ObjSection *data = object_section(&source, ".data", OBJ_SECTION_WRITE);
    uint32_t external = object_symbol(&source, "external");
    uint32_t weak = object_symbol(&source, "weak");
    uint32_t local = object_symbol(&source, "local");
    object_define(&source, weak, 0, 0, OBJ_SYMBOL_GLOBAL | OBJ_SYMBOL_WEAK);
    object_define(&source, local, 0, 4, 0);
    object_define(&source, object_symbol(&source, "fixed"), OBJ_ABS, 37, OBJ_SYMBOL_GLOBAL);
    object_define(&source, object_symbol(&source, "common"), OBJ_COMMON, 16, OBJ_SYMBOL_GLOBAL);
    object_reloc(data, &arena, weak, OBJ_REL_ABS32, 3);
    buffer_u32(&data->data, 0);
    object_reloc(data, &arena, external, OBJ_REL_PC32, -4);
    buffer_u32(&data->data, 0);
    size_t length;
    char *bytes = elf_write(&source, target, &length);
    if (!bytes || elf_read(&decoded, target, bytes, length, OBJECT_FULL) ||
        decoded.symbols.length != 5 || !decoded.sections.length ||
        strcmp(decoded.symbols.data[0].name, "local") ||
        decoded.symbols.data[1].section != OBJ_UNDEF ||
        !(decoded.symbols.data[2].flags & OBJ_SYMBOL_WEAK) ||
        decoded.symbols.data[3].section != OBJ_ABS || decoded.symbols.data[3].offset != 37 ||
        decoded.symbols.data[4].section != OBJ_COMMON || decoded.symbols.data[4].offset != 16 ||
        decoded.sections.data[0].relocs.length != 2 ||
        decoded.sections.data[0].relocs.data[0].kind != OBJ_REL_ABS32 ||
        decoded.sections.data[0].relocs.data[0].symbol != 2 ||
        decoded.sections.data[0].relocs.data[0].addend != 3 ||
        decoded.sections.data[0].relocs.data[1].kind != OBJ_REL_PC32 ||
        decoded.sections.data[0].relocs.data[1].symbol != 1 ||
        decoded.sections.data[0].relocs.data[1].addend != -4) {
        fprintf(stderr, "%s: ELF symbol or relocation mismatch\n", ir_target_name(target));
        failures++;
    }
    free(bytes);
    object_free(&decoded);
    /* An unsupported relocation must never silently become PC-relative. */
    data->relocs.data[0].kind = OBJ_REL_ARM64_CALL26;
    bytes = elf_write(&source, target, &length);
    if (bytes) {
        fprintf(stderr, "%s accepted an ARM64 call relocation\n", ir_target_name(target));
        failures++;
        free(bytes);
    }
    object_free(&source);
    arena_free(&arena);
}

/* Validate the COFF count marker independently of the reader, then check
 * the last fixup. Early entries alone do not catch 16-bit truncation. */
static void check_coff_relocations(void) {
    IrTarget target = IR_TARGET_X86_64_WINDOWS;
    Arena arena = {0};
    Object source;
    object_init(&source, &arena);
    ObjSection *data = object_section(&source, ".data", OBJ_SECTION_WRITE);
    uint32_t external = object_symbol(&source, "external");
    for (uint32_t count = UINT16_MAX - 1; count <= UINT16_MAX + 1u; count++) {
        while (data->relocs.length < count) {
            object_reloc(data, &arena, external, OBJ_REL_ABS64, data->relocs.length);
            buffer_u64(&data->data, 0);
        }
        size_t length;
        char *bytes = coff_write(&source, target, &length);
        Object decoded;
        object_init(&decoded, &arena);
        bool extended = count >= UINT16_MAX;
        bool ok = bytes && length >= 60 && read_u16(bytes + 52) == (extended ? UINT16_MAX : count) &&
                  ((read_u32(bytes + 56) & 0x01000000u) != 0) == extended;
        if (ok && extended) {
            uint32_t table = read_u32(bytes + 44);
            ok = bytes_fit(length, table, 10) && read_u32(bytes + table) == count + 1;
        }
        if (!ok || coff_read(&decoded, target, bytes, length, false) || decoded.sections.length != 1 ||
            decoded.sections.data[0].relocs.length != count ||
            decoded.sections.data[0].relocs.data[count - 1].addend != count - 1 ||
            read_u64(data->data.data + 8 * (count - 1)) != 0) {
            fprintf(stderr, "COFF relocation round trip failed at %u records\n", count);
            failures++;
        }
        object_free(&decoded);
        free(bytes);
    }
    object_free(&source);
    arena_free(&arena);
}

static void check_target_diagnostics(void) {
    static const char mixed_code[] =
        "data i32 $a = 1 section \".part\"\nfn i32 $b() section \".part\" {\n@entry:\n ret 2\n}\n";
    static const char mixed_tls[] =
        "data tls i32 $a = 1 section \".part\"\ndata i32 $b = 2 section \".part\"\n";
    static const char zero_bits[] =
        "type :Entry = struct { f32, f64, ptr, [2 x i8], isize }\n"
        "data i8 $a = zero\n"
        "data :Entry $b = {1.0e-50, 0.0, null, \"\\0\\0\", offsetof :Entry 0} section \".bss\"\n";
    static const char wide_input[] =
        "export fn $f(i65 %x) {\n@entry:\n asm \"nop\" [in(reg) i65 %x]\n ret\n}\n";
    static const char wide_output[] =
        "export fn i128 $f() {\n@entry:\n %x = asm i128 \"nop\" [out(reg)]\n ret %x\n}\n";
    static const char pointer_size[] = "fn isize $f() {\n@entry:\n ret sizeof [4294967296 x i8]\n}\n";
    static const char oversized_slot[] =
        "export fn i1 $f() {\n@entry:\n %space = alloca [1099511627776 x i8], 16777216\n"
        " %ok = ne ptr %space, null\n ret %ok\n}\n";
    /* The alloca alone fits. Keeping sixteen arguments live forces spills. */
    static const char spill_limit[] =
        "extern fn $consume(i32, i32, i32, i32, i32, i32, i32, i32, i32, i32, i32, i32, i32, i32, i32, i32)\n"
        "export fn $f(i32 %v0, i32 %v1, i32 %v2, i32 %v3, i32 %v4, i32 %v5, i32 %v6, i32 %v7, "
        "i32 %v8, i32 %v9, i32 %v10, i32 %v11, i32 %v12, i32 %v13, i32 %v14, i32 %v15) {\n"
        "@entry:\n %slot = alloca i8, 1073741824\n"
        " call $consume(i32 %v0, i32 %v1, i32 %v2, i32 %v3, i32 %v4, i32 %v5, i32 %v6, i32 %v7, "
        "i32 %v8, i32 %v9, i32 %v10, i32 %v11, i32 %v12, i32 %v13, i32 %v14, i32 %v15)\n ret\n}\n";
    static const char aligned_slot[] =
        "export fn i1 $f() {\n@entry:\n %space = alloca i32, 536870912 align 32\n"
        " %ok = ne ptr %space, null\n ret %ok\n}\n";
    static const struct {
        const char *source;
        IrTarget target;
        const char *diagnostic;
    } cases[] = {
        {mixed_code, IR_TARGET_RISCV64_LINUX, "conflicting attributes"},
        {mixed_code, IR_TARGET_X86_32_WINDOWS, "conflicting attributes"},
        {mixed_code, IR_TARGET_X86_64_MACOS, NULL}, /* Distinct segments. */
        {mixed_tls, IR_TARGET_X86_64_LINUX, "conflicting attributes"},
        {mixed_tls, IR_TARGET_AARCH64_MACOS, "conflicting attributes"},
        {mixed_tls, IR_TARGET_AARCH64_WINDOWS, NULL}, /* Distinct COFF contributions. */
        {"data i32 $a = zero\ndata i32 $b = 1 section \".bss\"\n",
         IR_TARGET_X86_64_LINUX, "conflicting attributes"},
        {"data i32 $a = zero section \".bss\"\ndata i32 $b = zero\n", IR_TARGET_X86_64_WINDOWS, NULL},
        {zero_bits, IR_TARGET_X86_64_LINUX, NULL},
        {zero_bits, IR_TARGET_X86_32_WINDOWS, NULL},
        {"data tls ptr $a = null section \".tbss\"\ndata tls ptr $b = zero\n",
         IR_TARGET_AARCH64_LINUX, NULL},
        {wide_input, IR_TARGET_X86_64_LINUX, "asm operand exceeds 64 bits"},
        {wide_input, IR_TARGET_AARCH64_LINUX, "asm operand exceeds 64 bits"},
        {wide_input, IR_TARGET_RISCV64_LINUX, "asm operand exceeds 64 bits"},
        {wide_output, IR_TARGET_X86_64_LINUX, "asm operand exceeds 64 bits"},
        {wide_output, IR_TARGET_AARCH64_LINUX, "asm operand exceeds 64 bits"},
        {wide_output, IR_TARGET_RISCV64_LINUX, "asm operand exceeds 64 bits"},
        {pointer_size, (IrTarget)-1, "unsupported target"},
        {pointer_size, IR_TARGET_X86_32_LINUX, "target address space"},
        {pointer_size, IR_TARGET_X86_32_WINDOWS, "target address space"},
        {pointer_size, IR_TARGET_X86_32_WINDOWS_GNU, "target address space"},
        {pointer_size, IR_TARGET_X86_64_LINUX, NULL},
        {pointer_size, IR_TARGET_X86_64_WINDOWS, NULL},
        {pointer_size, IR_TARGET_AARCH64_MACOS, NULL},
        {"export fn i8 $byte() {\n@entry:\n %v = asm i8 \"mov {out}, 42\" [out(esi)]\n ret %v\n}\n",
         IR_TARGET_X86_32_LINUX, "has no byte operand"},
        {oversized_slot, IR_TARGET_X86_64_LINUX, "alloca is too large"},
        {oversized_slot, IR_TARGET_X86_64_WINDOWS, "alloca is too large"},
        {spill_limit, IR_TARGET_X86_64_LINUX, "stack frame"},
        {spill_limit, IR_TARGET_X86_32_LINUX, "stack frame"},
        {aligned_slot, IR_TARGET_X86_64_WINDOWS, "alloca is too large"},
        {aligned_slot, IR_TARGET_X86_32_LINUX, "alloca is too large"},
        {aligned_slot, IR_TARGET_AARCH64_LINUX, "alloca is too large"},
        {aligned_slot, IR_TARGET_RISCV64_LINUX, "alloca is too large"},
        {"fn cc(stdcall) $f() naked {\n@entry:\n asm \"ret\" []\n unreachable\n}\n",
         IR_TARGET_AARCH64_LINUX, "calling convention of naked"},
        {"type :Byte = opaque { size 1, align 1073741824 }\n"
         "type :Pair = struct { :Byte, :Byte }\n"
         "fn isize $f() {\n@entry:\n ret sizeof [8589934592 x :Pair]\n}\n",
         IR_TARGET_X86_64_LINUX, "target address space"},
        {"type :Byte = opaque { size 1, align 1073741824 }\n"
         "type :Pair = struct { :Byte, :Byte }\n"
         "type :Sum = struct { [4294967296 x :Pair], [4294967296 x :Pair] }\n"
         "fn isize $f() {\n@entry:\n ret sizeof :Sum\n}\n",
         IR_TARGET_X86_64_LINUX, "target address space"},
        {"type :Byte = opaque { size 1, align 1073741824 }\n"
         "type :Item = struct { :Byte }\n"
         "type :Tail = struct { [17179869183 x :Item], [1073741823 x i8] }\n"
         "fn isize $f() {\n@entry:\n ret sizeof :Tail\n}\n",
         IR_TARGET_X86_64_LINUX, "target address space"},
    };
    size_t index;
    for (index = 0; index < sizeof cases / sizeof *cases; index++) {
        const char *source = cases[index].source;
        IrError error;
        IrModule *module = ir_parse(source, strlen(source), &error);
        int object;
        if (!module || !ir_verify(module, &error)) {
            fprintf(stderr, "target test %zu: expected verified IR, got '%s'\n", index, error.message);
            failures++;
            if (module) ir_module_free(module);
            continue;
        }
        for (object = 0; object < 2; object++) {
            char *output = object ? ir_compile_object(module, cases[index].target, NULL, &error)
                                  : ir_compile(module, cases[index].target, NULL, &error);
            const char *expected = cases[index].diagnostic;
            if (expected ? output || !strstr(error.message, expected) : !output) {
                fprintf(stderr, "target test %zu (%s): unexpected result '%s'\n",
                        index, object ? "object" : "assembly", error.message);
                failures++;
            }
            free(output);
        }
        ir_module_free(module);
    }
}

static void check_folding(void) {
    const char source[] =
        "const i32 $count = 37\nconst i32 $empty = zero\n"
        "const f32 $scale = 1.5\nexport const i32 $public = 3\ndata i32 $state = 4\n"
        "export fn i32 $sum() {\n@entry:\n"
        "  %x = load i32 $count\n  %y = load i32 $empty\n"
        "  %n = add i32 %x, %y\n  %r = add i32 %n, 5\n  ret %r\n}\n"
        "export fn f32 $scaled() {\n@entry:\n"
        "  %f = load f32 $scale\n  %r = fmul f32 %f, 4.0\n  ret %r\n}\n"
        "export fn i32 $read() {\n@entry:\n"
        "  %v = load volatile i32 $count\n  %p = load i32 $public\n"
        "  %s = load i32 $state\n  %r = add i32 %p, %s\n  ret %r\n}\n"
        "export fn i8 $byte() {\n@entry:\n  %b = load i8 $count\n  ret %b\n}\n"
        "export fn i32 $repeat(i1 %flag) {\n@entry:\n  br %flag, @left, @right\n"
        "@left:\n  br %flag, @join, @bad\n@right:\n  br %flag, @bad, @join\n"
        "@join:\n  br %flag, @yes, @no\n"
        "@yes:\n  ret 17\n@no:\n  ret 19\n@bad:\n  ret 99\n}\n";
    IrError error = {0};
    IrModule *module = ir_parse(source, sizeof source - 1, &error);
    size_t length;
    char *text = module && ir_verify(module, &error) && ir_optimize(module, &error) &&
                 ir_verify(module, &error) ? ir_print(module, &length) : NULL;
    if (!text || !strstr(text, "ret 42\n") || !strstr(text, "ret 6.0\n") ||
        !strstr(text, "load volatile i32 $count") || !strstr(text, "load i8 $count") ||
        !strstr(text, "load i32 $state") || !strstr(text, "load i32 $public") ||
        !strstr(text, "ret 17\n") || !strstr(text, "ret 19\n") || strstr(text, "ret 99\n")) {
        fprintf(stderr, "instruction folding: %s\n", text ? text : error.message);
        failures++;
    }
    free(text);
    ir_module_free(module);
}

static void check_load_reuse(void) {
    const char source[] =
        "extern fn $touch(ptr)\n"
        "export fn i32 $read(ptr %p, ptr %q, i1 %change) {\n"
        "@entry:\n"
        "  %a = load i32 %p\n  %b = load i32 %p\n  %sum = add i32 %a, %b\n"
        "  br %change, @write, @join\n"
        "@write:\n"
        "  %c = load i32 %p\n  store i32 %c, %q\n  %r = load i32 %q\n"
        "  %sum = add i32 %sum, %r\n  jmp @join\n"
        "@join:\n"
        "  %d = load i32 %p\n  call $touch(ptr %q)\n  %e = load i32 %p\n"
        "  %v = load volatile i32 %p\n  %w = load volatile i32 %p\n"
        "  %low = and i32 %w, 15\n  %sign = ashr i32 %low, 31\n"
        "  %sum = add i32 %sum, %d\n  %sum = add i32 %sum, %e\n"
        "  %sum = add i32 %sum, %sign\n  ret %sum\n}\n";
    IrError error = {0};
    IrModule *module = ir_parse(source, sizeof source - 1, &error);
    int loads = 0, observable = 0, shifts = 0;
    if (module && ir_verify(module, &error) && ir_optimize(module, &error) && ir_verify(module, &error)) {
        IrFunction *fn = module->symbols.data[ir_build_find_symbol(module, "read", 4, 1)].function;
        for (uint32_t i = 0; i < fn->blocks.length; i++) {
            IrBlock *block = &fn->blocks.data[i];
            for (uint32_t j = 0; j < block->instructions.length; j++) {
                IrInstruction *op = &block->instructions.data[j];
                loads += op->opcode == IR_OP_LOAD;
                observable += op->opcode == IR_OP_LOAD && (op->flags & IR_FLAG_VOLATILE);
                shifts += op->opcode == IR_OP_ASHR;
            }
        }
    }
    if (loads != 5 || observable != 2 || shifts) {
        fprintf(stderr, "load reuse: %d loads, %d volatile, %d shifts. %s\n", loads, observable, shifts, error.message);
        failures++;
    }
    if (module) ir_module_free(module);
}

static void check_loop_inlining(void) {
    Buffer source = {0};
    IrError error = {0};
    buffer_string(&source, "extern fn $step()\n");
    for (unsigned i = 0; i < 3; i++) {
        buffer_printf(&source, "fn $helper%u() {\n@entry:\n", i);
        for (unsigned j = 0; j < 600; j++) buffer_string(&source, "  call $step()\n");
        buffer_string(&source, "  ret\n}\n");
    }
    buffer_string(&source,
        "export fn $run(i1 %again) {\n@entry:\n  call $helper0()\n  jmp @loop\n"
        "@loop:\n  call $helper1()\n  call $helper2()\n  jmp @back\n"
        "@back:\n  br %again, @loop, @done\n@done:\n  ret\n}\n");
    IrModule *module = ir_parse(source.data, source.length, &error);
    if (!module || !ir_verify(module, &error) || !ir_optimize(module, &error) || !ir_verify(module, &error) ||
        (ir_named_symbol(module, "helper0")->flags & IR_SYMBOL_EXTERN) ||
        !((ir_named_symbol(module, "helper1")->flags ^ ir_named_symbol(module, "helper2")->flags) & IR_SYMBOL_EXTERN)) {
        fprintf(stderr, "expected only one large loop call to be inlined. %s\n", error.message);
        failures++;
    }
    if (module) ir_module_free(module);
    free(source.data);
}

static void check_exit_phis(void) {
    const char source[] =
        "export fn i32 $choose(i1 %flag) {\n@entry:\n  br %flag, @a, @b\n"
        "@a:\n  %tmp = copy i32 1\n  %x = add i32 %tmp, 10\n  jmp @exit\n"
        "@b:\n  %tmp = copy i32 2\n  %x = add i32 %tmp, 20\n  jmp @exit\n"
        "@exit:\n  ret %x\n}\n";
    IrError error = {0};
    IrModule *module = ir_parse(source, sizeof source - 1, &error);
    Arena arena = {0};
    bool ok = module && ir_verify(module, &error);
    if (ok) {
        IrFunction *fn = module->symbols.data[0].function;
        ssa_build(module, fn, &arena);
        /* Only x crosses the join. Check before dead code removal hides tmp. */
        const IrBlock *join = &fn->blocks.data[3];
        const IrInstruction *phi = join->instructions.data;
        ok = join->instructions.length == 2 && phi->opcode == IR_OP_PHI &&
             phi->count == 2 && phi->result == ir_terminator(join)->first;
    }
    if (!ok) {
        fprintf(stderr, "expected one two-way exit phi: %s\n", error.message);
        failures++;
    }
    arena_free(&arena);
    if (module) ir_module_free(module);
}

static void check_function_emission(void) {
    const char source[] = "fn f64 $identity(f64 %value) dllexport {\n@entry:\n ret %value\n}\n";
    IrError error;
    IrModule *module = ir_parse(source, sizeof source - 1, &error);
    if (!module || !ir_verify(module, &error)) {
        fprintf(stderr, "identity function: %s\n", error.message);
        failures++;
    } else {
        char *arm = ir_compile(module, IR_TARGET_AARCH64_WINDOWS, NULL, &error);
        char *riscv = ir_compile(module, IR_TARGET_RISCV64_LINUX, NULL, &error);
        if (!arm || !strstr(arm, "\t.globl identity\n")) {
            fprintf(stderr, "Windows ARM64 dllexport function missing global binding\n");
            failures++;
        }
        if (!riscv || strstr(riscv, "\tfmv.d ")) {
            fprintf(stderr, "RISC-V identity should return its input without a move\n");
            failures++;
        }
        free(arm);
        free(riscv);
    }
    if (module) ir_module_free(module);
}

/* A return-only naked function must contain exactly the chosen instruction,
 * including after optimization. Check the ELF section, not just the listing. */
static void check_naked(void) {
    static const struct { IrTarget target; unsigned size; const char *code; } cases[] = {
        {IR_TARGET_X86_64_LINUX, 1, "\xc3"}, {IR_TARGET_X86_32_LINUX, 1, "\xc3"},
        {IR_TARGET_AARCH64_LINUX, 4, "\xc0\x03\x5f\xd6"},
        {IR_TARGET_RISCV64_LINUX, 4, "\x67\x80\x00\x00"},
    };
    const char source[] = "export fn i32 $leaf(i32 %arg) naked {\n@entry:\n asm \"ret\" []\n unreachable\n}\n";
    IrError error = {0};
    IrModule *module = ir_parse(source, sizeof source - 1, &error);
    if (!module || !ir_verify(module, &error)) abort();
    for (unsigned opt = 0; opt <= 1; opt++) {
        if (opt && !ir_optimize(module, &error)) abort();
        for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
            IrTarget target = cases[i].target;
            Arena arena = {0};
            Object object;
            object_init(&object, &arena);
            size_t length;
            char *bytes = ir_compile_object(module, target, &length, &error);
            if (!bytes || elf_read(&object, target, bytes, length, OBJECT_FULL) ||
                !object.sections.length || object.sections.data[0].data.length != cases[i].size ||
                memcmp(object.sections.data[0].data.data, cases[i].code, cases[i].size)) {
                fprintf(stderr, "%s: unexpected naked body at -O%u\n", ir_target_name(target), opt);
                failures++;
            }
            free(bytes);
            object_free(&object);
            arena_free(&arena);
        }
    }
    ir_module_free(module);
}

static void check_atomic_api(void) {
    IrModule *module = ir_module_new();
    IrError error;
    uint32_t symbol, block, index;
    IrFunction *function;
    IrOperand address, value;
    char *assembly = NULL;
    const char *release, *store, *after_store, *before_load, *load;

    if (ir_build_declare(module, "ordered", 7, IR_SYMBOL_FUNCTION, IR_SYMBOL_EXPORT, 1, &symbol))
        abort();
    function = ir_build_function(module, symbol);
    function->return_type = IR_I32;
    address = ir_build_parameter(module, function, IR_PTR, IR_EXTENSION_NONE, false, "address");
    block = ir_build_block(module, function, "entry");
    ir_build_atomic_store(module, function, block, IR_I32, ir_const_i64(module, 1), address,
                          IR_ORDER_SEQCST, 2);
    value = ir_build_atomic_load(module, function, block, IR_I32, address,
                                 IR_ORDER_SEQCST, IR_NONE, 3);
    ir_build_fence(module, function, block, IR_ORDER_SEQCST, 4);
    ir_build_ret(module, function, block, value, 5);
    if (ir_verify(module, &error))
        assembly = ir_compile(module, IR_TARGET_RISCV64_LINUX, NULL, &error);
    release = assembly ? strstr(assembly, "\tfence rw, w\n") : NULL;
    store = release ? strstr(release, "\tsw ") : NULL;
    after_store = store ? strstr(store, "\tfence rw, rw\n") : NULL;
    before_load = after_store ? strstr(after_store + 1, "\tfence rw, rw\n") : NULL;
    load = before_load ? strstr(before_load, "\tlwu ") : NULL;
    if (!load || !strstr(load, "\tfence r, rw\n")) {
        fprintf(stderr, "RV64 sequentially consistent load/store mapping failed\n");
        failures++;
    }
    for (index = 0; index < 3; index++) {
        IrInstruction *instruction = &function->blocks.data[block].instructions.data[index];
        instruction->mode = IR_ORDER_COUNT;
        if (ir_verify(module, &error) || !strstr(error.message, "invalid memory order")) {
            fprintf(stderr, "C API accepted invalid atomic memory order\n");
            failures++;
        }
        instruction->mode = IR_ORDER_SEQCST;
    }
    free(assembly);
    ir_module_free(module);
}

static void check_error(const ErrorCase *error_case, int number) {
    IrError error;
    if (roundtrip(error_case->source, strlen(error_case->source), &error)) {
        printf("error case %d: accepted, expected '%s'\n", number, error_case->message);
        failures++;
    } else if (error.line != error_case->line || !strstr(error.message, error_case->message)) {
        printf("error case %d: got %u '%s', expected %u '%s'\n", number, (unsigned)error.line,
               error.message, error_case->line, error_case->message);
        failures++;
    }
}

/* A simple reproducible generator (xorshift). */
static uint32_t seed = 2463534242u;
static uint32_t random_below(uint32_t limit) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return limit ? seed % limit : 0;
}

static const char *const words[] = {
    "%x",  "$f",  "@entry", ":str", "i1",  "i32", "isize", "f64", "ptr",   "[2 x i8]", "0",
    "-1",  "1.5", "null",   "(",    ")",   "[",   "]",     "{",   "}",     ",",        ":",
    "=",   "...", "..",     "\n",   "\"",  "fn",  "data",  "phi", "call",  "switch",   "asm",
    "env", "cc",  "to",     "ret",  "jmp", "br",  "zero",  "out", "align", "extern",   "type"};

/* Changes the text at a random place; returns the new length. */
static size_t mutate(char *text, size_t length, size_t capacity) {
    size_t position = random_below((uint32_t)length + 1), piece = 1 + random_below(MAX_PIECE);
    if (position + piece > length) piece = length - position;
    switch (random_below(4)) {
    case 0: /* delete a piece */
        memmove(text + position, text + position + piece, length - position - piece);
        return length - piece;
    case 1: /* damage a byte */
        if (position < length) text[position] = (char)random_below(256);
        return length;
    case 2: { /* insert a word */
        const char *word = words[random_below(sizeof words / sizeof *words)];
        size_t added = strlen(word);
        if (added > capacity - length) return length;
        memmove(text + position + added, text + position, length - position);
        memcpy(text + position, word, added);
        return length + added;
    }
    default: /* repeat a piece */
        if (piece > capacity - length) return length;
        memmove(text + position + piece, text + position, length - position);
        return length + piece;
    }
}

static void check_file(const char *path) {
    IrError error;
    size_t source_length, length;
    int mutant_index, mutation, accepted = 0;
    char *source = read_input(path, &source_length);
    if (!source || !roundtrip(source, source_length, &error)) {
        if (source) printf("%s:%u: %s\n", path, (unsigned)error.line, error.message);
        free(source);
        failures++;
        return;
    }
    Buffer scratch = {0};
    /* Leave room for all three insertions, even at a buffer boundary. */
    buffer_extend(&scratch, source_length);
    buffer_extend(&scratch, MAX_CHANGES * MAX_PIECE);
    char *mutant = scratch.data;
    for (mutant_index = 0; mutant_index < MUTANTS; mutant_index++) {
        memcpy(mutant, source, source_length);
        length = source_length;
        for (mutation = 1 + (int)random_below(MAX_CHANGES); mutation > 0; mutation--)
            length = mutate(mutant, length, scratch.capacity);
        accepted += roundtrip(mutant, length, &error);
    }
    free(scratch.data);
    free(source);
    printf("%s: ok, %d mutants accepted\n", path, accepted);
}

int main(int argc, char **argv) {
    int index, count = (int)(sizeof error_cases / sizeof *error_cases);
    check_unique_names();
    check_builder_names();
    check_builder_integers();
    check_builder_variadic();
    check_binary_buffer();
    check_arm64_masks();
    check_arm64_moves();
    check_x86_addressing();
    check_formatting();
    check_float_literals();
    check_section_names();
    check_elf_relocations(IR_TARGET_X86_32_LINUX);
    check_elf_relocations(IR_TARGET_X86_64_LINUX);
    check_coff_relocations();
    check_folding();
    check_load_reuse();
    check_loop_inlining();
    check_exit_phis();
    check_function_emission();
    check_naked();
    check_atomic_api();
    check_target_diagnostics();
    for (index = 0; index < count; index++) check_error(&error_cases[index], index);
    printf("%d error cases checked\n", count);
    for (index = 1; index < argc; index++) check_file(argv[index]);
    if (failures) printf("FAILED: %d\n", failures);
    return failures != 0;
}
