/* Compile one module to assembly or a relocatable object. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "codegen/arm64/arm64_encode.h"
#include "codegen/data.h"
#include "codegen/riscv64/riscv64.h"
#include "codegen/riscv64/riscv64_encode.h"
#include "codegen/x86/encode.h"
#include "object/macho.h"
#include "object/object.h"

static const char *const target_names[] = {
    [IR_TARGET_X86_64_LINUX] = "x86_64-linux",
    [IR_TARGET_X86_64_WINDOWS] = "x86_64-windows",
    [IR_TARGET_AARCH64_LINUX] = "aarch64-linux",
    [IR_TARGET_RISCV64_LINUX] = "riscv64-linux",
    [IR_TARGET_X86_32_LINUX] = "x86_32-linux",
    [IR_TARGET_X86_64_MACOS] = "x86_64-macos",
    [IR_TARGET_X86_32_WINDOWS] = "x86_32-windows",
    [IR_TARGET_X86_32_WINDOWS_GNU] = "x86_32-windows-gnu",
    [IR_TARGET_X86_64_FREEBSD] = "x86_64-freebsd",
    [IR_TARGET_AARCH64_MACOS] = "aarch64-macos",
    [IR_TARGET_AARCH64_WINDOWS] = "aarch64-windows",
    [IR_TARGET_X86_64_NETBSD] = "x86_64-netbsd",
    [IR_TARGET_X86_64_OPENBSD] = "x86_64-openbsd",
};

IrTarget ir_host_target(void) {
#if defined(_WIN32) && (defined(_M_IX86) || defined(__i386__))
    return IR_TARGET_X86_32_WINDOWS;
#elif defined(_WIN32) && (defined(_M_ARM64) || defined(__aarch64__))
    return IR_TARGET_AARCH64_WINDOWS;
#elif defined(_WIN32)
    return IR_TARGET_X86_64_WINDOWS;
#elif defined(__APPLE__) && defined(__x86_64__)
    return IR_TARGET_X86_64_MACOS;
#elif defined(__APPLE__) && defined(__aarch64__)
    return IR_TARGET_AARCH64_MACOS;
#elif defined(__FreeBSD__) && defined(__x86_64__)
    return IR_TARGET_X86_64_FREEBSD;
#elif defined(__NetBSD__) && defined(__x86_64__)
    return IR_TARGET_X86_64_NETBSD;
#elif defined(__OpenBSD__) && defined(__x86_64__)
    return IR_TARGET_X86_64_OPENBSD;
#elif defined(__linux__) && defined(__aarch64__)
    return IR_TARGET_AARCH64_LINUX;
#elif defined(__linux__) && defined(__riscv) && __riscv_xlen == 64
    return IR_TARGET_RISCV64_LINUX;
#elif defined(__linux__) && defined(__i386__)
    return IR_TARGET_X86_32_LINUX;
#elif defined(__linux__) && defined(__x86_64__)
    return IR_TARGET_X86_64_LINUX;
#else
    return (IrTarget)-1;
#endif
}

const char *ir_target_name(IrTarget target) {
    return (unsigned)target < sizeof target_names / sizeof *target_names ? target_names[target] : NULL;
}

bool ir_parse_target(const char *name, IrTarget *target) {
    size_t index;
    for (index = 0; index < sizeof target_names / sizeof *target_names; index++) {
        if (target_names[index] && !strcmp(name, target_names[index])) {
            *target = (IrTarget)index;
            return true;
        }
    }
    return false;
}

void compile_error(Compiler *compiler, uint32_t line, const char *format, ...) {
    va_list arguments;
    if (compiler->failed) return;
    compiler->failed = true;
    compiler->error->line = line;
    compiler->error->column = 0;
    va_start(arguments, format);
    vsnprintf(compiler->error->message, sizeof compiler->error->message, format, arguments);
    va_end(arguments);
}

static bool oversized_integer(const IrModule *module, IrType type) {
    const IrTypeInfo *info = &module->types.data[type];
    return info->kind == IR_KIND_INT && info->bits > 128;
}

static bool check_integer_width(Compiler *compiler, IrType type, uint32_t line) {
    if (!oversized_integer(compiler->module, type)) return true;
    compile_error(compiler, line, "integer values wider than i128 are not supported");
    return false;
}

/* Wide memory layouts are valid. Check instructions that move or compute
 * scalar values before any target tries to assign registers to them. */
static bool check_integer_widths(Compiler *compiler) {
    const IrModule *module = compiler->module;
    uint32_t symbol_index, index;

    for (index = 0; index < module->types.length; index++) {
        const IrTypeInfo *type = &module->types.data[index];
        if (type->kind != IR_KIND_INT || type->bits <= 64) continue;
        compiler->wide_integer = true;
        if (type->bits > 128) break;
    }
    if (index == module->types.length) return true;

    for (symbol_index = 0; symbol_index < module->symbols.length; symbol_index++) {
        const IrSymbol *symbol = &module->symbols.data[symbol_index];
        const IrFunction *function;
        uint32_t block_index;
        if (symbol->kind != IR_SYMBOL_FUNCTION || (symbol->flags & IR_SYMBOL_EXTERN)) continue;
        function = symbol->function;
        if (!check_integer_width(compiler, function->return_type, symbol->line)) return false;
        for (index = 1; index < function->locals.length; index++) {
            const IrLocal *local = &function->locals.data[index];
            if (!check_integer_width(compiler, local->type, local->line)) return false;
        }
        for (block_index = 0; block_index < function->blocks.length; block_index++) {
            const IrBlock *block = &function->blocks.data[block_index];
            for (index = 0; index < block->instructions.length; index++) {
                const IrInstruction *instruction = &block->instructions.data[index];
                if (instruction->opcode == IR_OP_ALLOCA || instruction->opcode == IR_OP_ELEMPTR)
                    continue;
                if (!check_integer_width(compiler, instruction->type, instruction->line)) return false;
                if (instruction->opcode == IR_OP_CALL) {
                    uint32_t argument;
                    for (argument = 0; argument < instruction->count; argument++) {
                        IrType type = function->arguments.data[instruction->extra + argument].type;
                        if (!check_integer_width(compiler, type, instruction->line))
                            return false;
                    }
                }
            }
        }
    }
    return true;
}

static bool valid_macho_section(const char *name) {
    size_t index, length = strlen(name);
    if (!length || length > MACHO_SECTION_NAME_SIZE || name[0] == ' ' || name[length - 1] == ' ' ||
        strpbrk(name, ",;#\"\\")) return false;
    for (index = 0; index < length; index++)
        if ((unsigned char)name[index] < ' ' || name[index] == '\x7f') return false;
    return true;
}

static bool target_symbol_supported(Compiler *compiler, const IrSymbol *symbol) {
    if (compiler->macos && (symbol->flags & (IR_SYMBOL_IMPORT | IR_SYMBOL_DLLEXPORT)))
        compile_error(compiler, symbol->line, "Windows DLL annotations are unavailable on macOS ($%s)",
                      symbol->name);
    else if (compiler->macos && symbol->section && !valid_macho_section(symbol->section))
        compile_error(compiler, symbol->line, "invalid Mach-O section name for $%s",
                      symbol->name);
    else if (ir_target_is_win32(compiler->target) && (symbol->flags & IR_SYMBOL_TLS) &&
             (symbol->flags & (IR_SYMBOL_IMPORT | IR_SYMBOL_DLLEXPORT)))
        compile_error(compiler, symbol->line, "Windows DLL imports and exports cannot name TLS data ($%s)", symbol->name);
    return !compiler->failed;
}

/* Use normal symbol naming and sections, but never allocate registers, build
 * a frame, invent a return instruction or describe a frame to the unwinder. */
static void generate_naked(Compiler *compiler, Object *object, const IrSymbol *symbol) {
    const IrFunction *fn = symbol->function;
    const IrInstruction *instruction = fn->blocks.data[0].instructions.data;
    const IrAsm *body = &fn->inline_asms.data[instruction->extra];
    IrTarget target = compiler->target;
    bool arm = ir_target_is_arm64(target), rv = target == IR_TARGET_RISCV64_LINUX;
    if (!ir_target_supports_convention(target, fn->calling_convention)) {
        compile_error(compiler, symbol->line, "calling convention of naked $%s is unavailable on %s",
                      symbol->name, ir_target_name(target));
        return;
    }
    if (!object) {
        Buffer *out = &compiler->assembly;
        if (ir_target_is_win32(target)) compiler->x86_32_inline_asm = true;
        emit_function_start(compiler, symbol);
        if (!arm && !rv) buffer_string(out, "\t.intel_syntax noprefix\n");
        buffer_put(out, body->text, body->length);
        buffer_string(out, "\n");
        if (!arm && !rv) buffer_string(out, "\t.att_syntax prefix\n");
        emit_function_end(compiler, symbol);
        return;
    }

    ObjSection *section = function_section(compiler, object, symbol);
    uint32_t align = symbol->align ? symbol->align : (arm || rv ? 4 : 16);
    if (section->align < align) section->align = align;
    buffer_align(&section->data, align);
    size_t start = section->data.length;
    const char *text = arena_strndup(&compiler->arena, body->text, body->length);
    bool ok = arm ? arm64_naked(section, text) : rv ? riscv64_naked(section, text) :
              x86_naked(&section->data, text, ir_target_pointer_bits(target) == 32);
    if (!ok || section->data.length == start) {
        compile_error(compiler, instruction->line, "$%s has empty or unsupported naked asm, "
                      "use assembly output with a target assembler", symbol->name);
        return;
    }
    uint32_t id = object_symbol(object, asm_symbol_name(compiler, symbol->name));
    object_define(object, id, (uint32_t)(section - object->sections.data), start, object_symbol_flags(symbol));
    object->symbols.data[id].size = section->data.length - start;
}

static void generate_function(Compiler *compiler, Object *object, const IrSymbol *symbol,
                              uint32_t index) {
    if (symbol->function->flags & IR_FUNCTION_NAKED) {
        generate_naked(compiler, object, symbol);
        return;
    }
    IrSymbol function = *symbol;
    Arena scratch = {0};
    IrTarget target = compiler->target;
    bool encoded = true;

    if (compiler->wide_integer) expand_wide_float_casts(compiler->module, &function, &scratch);
    if (ir_target_is_arm64(target)) {
        if (object) encoded = arm64_function_object(compiler, object, &function);
        else arm64_function(compiler, &function, index);
    } else if (target == IR_TARGET_RISCV64_LINUX) {
        if (object) encoded = riscv64_function_object(compiler, object, &function);
        else riscv64_function(compiler, &function, index);
    } else if (!object) {
        x86_function(compiler, &function, index);
    } else if (ir_target_pointer_bits(target) == 32) {
        encoded = x86_32_function_object(compiler, object, &function);
    } else {
        encoded = x86_function_object(compiler, object, &function, index);
    }
    arena_free(&scratch);
    if (!encoded)
        compile_error(compiler, symbol->line, "$%s uses inline asm that requires an assembler",
                      symbol->name);
}

/* Quoted IR names may start with .L too. Pick one disjoint prefix for
 * all block labels, pool entries, stack probes and the i386 GOT thunk. */
static const char *prepare_symbols(Compiler *compiler, Object *object) {
    const IrModule *module = compiler->module;
    size_t padding = 0;
    uint32_t definitions = 0;
    for (uint32_t index = 0; index < module->symbols.length; index++) {
        const IrSymbol *symbol = &module->symbols.data[index];
        const char *name = symbol->name;
        if (!(symbol->flags & IR_SYMBOL_EXTERN)) definitions++;
        if (name[0] == '.' && name[1] == 'L') {
            size_t underscores = strspn(name + 2, "_");
            if (padding <= underscores) padding = underscores + 1;
        }
    }
    if (object) map_reserve(object->arena, &object->symbol_names, definitions);
    if (compiler->macos) return "L"; /* External names gain a leading underscore. */
    if (!padding) return ".L";
    char *prefix = arena_alloc(&compiler->arena, padding + 3);
    memcpy(prefix, ".L", 2);
    memset(prefix + 2, '_', padding);
    return prefix;
}

static void generate_module(Compiler *compiler, Object *object) {
    const IrModule *module = compiler->module;
    uint32_t index;

    for (index = 0; index < module->items.length && !compiler->failed; index++) {
        const IrItem *item = &module->items.data[index];
        const IrSymbol *symbol;
        if (item->is_type) continue;
        symbol = &module->symbols.data[item->index];
        if (!target_symbol_supported(compiler, symbol)) break;
        if (symbol->flags & IR_SYMBOL_EXTERN) continue;
        if (symbol->kind == IR_SYMBOL_FUNCTION)
            generate_function(compiler, object, symbol, index);
        else
            emit_data(compiler, object, symbol);
    }
}

static char *finish_module(Compiler *compiler, Object *object, size_t *length) {
    if (compiler->x86_32_got_thunk) {
        if (object) x86_32_write_got_thunk(object, compiler->x86_32_got_thunk);
        else x86_32_emit_got_thunk(compiler);
    }
    emit_pool(compiler, object);
    if (!object && ir_target_is_win32(compiler->target) && !compiler->x86_32_inline_asm)
        buffer_string(&compiler->assembly, "\t.set \"@feat.00\", 1\n");
    if (compiler->windows) emit_exports(compiler, object);
    if (compiler->failed) return NULL;
    if (object) {
        char *bytes = object_write(object, compiler->target, length);
        if (!bytes) compile_error(compiler, 0, "object cannot be represented in the target format");
        return bytes;
    }
    if (compiler->macos)
        buffer_string(&compiler->assembly, "\t.subsections_via_symbols\n");
    else if (!compiler->windows)
        buffer_string(&compiler->assembly, "\t.section .note.GNU-stack,\"\",@progbits\n");
    if (length) *length = compiler->assembly.length;
    return compiler->assembly.data;
}

char *ir_generate(IrModule *module, IrTarget target, ElfTlsModel tls_model, bool native_output,
                  size_t *length, IrError *error) {
    /* Late expansion adds constants to a private view of the module. */
    IrModule working = *module;
    Compiler compiler = {.module = &working, .target = target, .error = error,
                         .windows = ir_target_is_windows(target), .macos = ir_target_is_macos(target),
                         .tls_model = tls_model};
    Object object;
    char *result = NULL;

    memset(error, 0, sizeof *error);
    if (!ir_target_name(target)) {
        compile_error(&compiler, 0, "unsupported target");
        return NULL;
    }
    working.arena = (Arena){0};
    working.constants.capacity = working.constants.length;
    if (!check_integer_widths(&compiler)) return NULL;
    if (!compute_layouts(&compiler)) {
        arena_free(&compiler.arena);
        return NULL;
    }
    if (native_output) object_init(&object, &compiler.arena);
    else buffer_string(&compiler.assembly, "");

    compiler.local_prefix = prepare_symbols(&compiler, native_output ? &object : NULL);
    generate_module(&compiler, native_output ? &object : NULL);
    if (!compiler.failed) result = finish_module(&compiler, native_output ? &object : NULL, length);

    if (native_output) object_free(&object);
    else if (!result) free(compiler.assembly.data);
    arena_free(&compiler.arena);
    arena_free(&working.arena);
    return result;
}

char *ir_compile(IrModule *module, IrTarget target, size_t *length, IrError *error) {
    return ir_generate(module, target, ELF_TLS_DEFAULT, false, length, error);
}

char *ir_compile_object(IrModule *module, IrTarget target, size_t *length, IrError *error) {
    return ir_generate(module, target, ELF_TLS_DEFAULT, true, length, error);
}

char *ir_compile_elf_shared_object(IrModule *module, size_t *length, IrError *error) {
    return ir_generate(module, IR_TARGET_X86_64_LINUX, ELF_TLS_INITIAL_EXEC, true, length, error);
}

char *ir_compile_elf_dynamic_tls(IrModule *module, int object, size_t *length, IrError *error) {
    return ir_generate(module, IR_TARGET_X86_64_LINUX, ELF_TLS_GENERAL_DYNAMIC, object != 0, length, error);
}

char *ir_compile_arm64_shared_assembly(IrModule *module, size_t *length, IrError *error) {
    return ir_generate(module, IR_TARGET_AARCH64_LINUX, ELF_TLS_GENERAL_DYNAMIC, false, length, error);
}

char *ir_compile_arm64_shared_object(IrModule *module, size_t *length, IrError *error) {
    return ir_generate(module, IR_TARGET_AARCH64_LINUX, ELF_TLS_GENERAL_DYNAMIC, true, length, error);
}

char *ir_compile_riscv64_shared(IrModule *module, int object, size_t *length, IrError *error) {
    return ir_generate(module, IR_TARGET_RISCV64_LINUX, ELF_TLS_GENERAL_DYNAMIC, object, length, error);
}
