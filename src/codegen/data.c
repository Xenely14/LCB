/* Data definitions, constant pool and assembly directives shared by all targets. */
#include <stdlib.h>
#include <string.h>

#include "data.h"
#include "object/bytes.h"

/* ---------------- names and the pool ---------------- */

static bool plain_char(char character, bool first) {
    return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
           character == '_' || character == '.' ||
           (!first && ((character >= '0' && character <= '9') || character == '$'));
}

/* Quoted bytes: unprintable ones as octal escapes. */
static void quoted(Buffer *buffer, const char *text, size_t length) {
    size_t index;
    buffer_string(buffer, "\"");
    for (index = 0; index < length; index++) {
        unsigned char character = (unsigned char)text[index];
        if (character < 0x20 || character >= 0x7f || character == '"' || character == '\\')
            buffer_printf(buffer, "\\%03o", character);
        else
            buffer_put(buffer, &text[index], 1);
    }
    buffer_string(buffer, "\"");
}

void append_asm_name(Buffer *buffer, const char *name) {
    size_t length = 0;
    while (name[length] && plain_char(name[length], length == 0)) length++;
    if (length && !name[length])
        buffer_string(buffer, name);
    else
        quoted(buffer, name, strlen(name));
}

const char *asm_symbol_name(Compiler *compiler, const char *name) {
    if (ir_target_is_win32(compiler->target)) {
        const IrSymbol *symbol = ir_named_symbol(compiler->module, name);
        const IrFunction *fn = symbol && symbol->kind == IR_SYMBOL_FUNCTION ? symbol->function : NULL;
        if (fn && !(fn->flags & IR_FUNCTION_VARIADIC) &&
            (fn->calling_convention == IR_CONVENTION_STDCALL || fn->calling_convention == IR_CONVENTION_FASTCALL)) {
            uint64_t bytes = 0;
            for (uint32_t index = 0; index < fn->parameters.length; index++) {
                uint64_t size = compiler->layouts[fn->parameters.data[index].type].size;
                bytes += round_up(size ? size : 1, 4);
            }
            char prefix = fn->calling_convention == IR_CONVENTION_FASTCALL ? '@' : '_';
            return arena_printf(&compiler->arena, "%c%s@%llu", prefix, name, (unsigned long long)bytes);
        }
    } else if (!compiler->macos) return name;
    return arena_concat(&compiler->arena, "_", name);
}

const IrSymbol *runtime_import(const Compiler *compiler, const char *name) {
    if (!compiler->windows) return NULL;
    const IrSymbol *symbol = ir_named_symbol(compiler->module, name);
    return symbol && symbol->kind == IR_SYMBOL_FUNCTION && (symbol->flags & IR_SYMBOL_IMPORT) ? symbol : NULL;
}

const char *asm_import_name(Compiler *compiler, const char *name) {
    return arena_concat(&compiler->arena, "__imp_", name);
}

static const char *initializer_symbol_name(Compiler *compiler, const IrSymbol *symbol, uint32_t line) {
    if (ir_target_is_win32(compiler->target) && symbol->kind == IR_SYMBOL_DATA &&
        (symbol->flags & IR_SYMBOL_IMPORT)) {
        compile_error(compiler, line, "a Win32 initializer cannot take the address of imported data");
        return NULL;
    }
    return asm_symbol_name(compiler, symbol->name);
}

static const char *macos_tlv_template_name(Compiler *compiler, const IrSymbol *symbol) {
    unsigned index = (unsigned)(symbol - compiler->module->symbols.data);
    /* A named local atom with the Clang TLS initializer suffix. */
    return arena_printf(&compiler->arena, "ltlv%u$tlv$init", index);
}

const char *openbsd_emutls_name(Compiler *compiler, const IrSymbol *symbol, bool initializer) {
    const char *prefix = initializer ? "__emutls_t." : "__emutls_v.";
    const char *result = arena_concat(&compiler->arena, prefix, symbol->name);
    const IrSymbol *collision = ir_named_symbol(compiler->module, result);
    if (!(symbol->flags & IR_SYMBOL_EXTERN) && collision && !(collision->flags & IR_SYMBOL_EXTERN))
        compile_error(compiler, symbol->line, "TLS symbol $%s also defines $%s, which is already defined",
                      symbol->name, result);
    return result;
}

static const char *pool_add(Compiler *compiler, PoolItem item) {
    item.name = arena_printf(&compiler->arena, "%sC%u", compiler->local_prefix, (unsigned)compiler->pool.length);
    VECTOR_PUSH(&compiler->arena, compiler->pool, item);
    return item.name;
}

static uint64_t float_bits(double value, uint32_t size) {
    uint64_t bits;
    if (size == 4) {
        float single = (float)value;
        uint32_t raw;
        memcpy(&raw, &single, sizeof raw);
        return raw;
    }
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

/* Compare the representation after rounding. Keep signed zeros, NaN payloads
 * and equal bit patterns of different widths distinct. */
const char *pool_float(Compiler *compiler, double value, uint32_t size) {
    uint64_t bits = float_bits(value, size);
    uint32_t single = (uint32_t)bits;
    const void *key = size == 4 ? (const void *)&single : &bits;
    MapSlot *slot = map_intern(&compiler->arena, &compiler->float_literals, key, size);
    if (!slot->value) {
        PoolItem item = {.kind = POOL_BITS, .bits = bits, .length = size};
        pool_add(compiler, item);
        slot->value = compiler->pool.length;
    }
    return compiler->pool.data[slot->value - 1].name;
}

static const char *pool_bytes(Compiler *compiler, const IrConstant *constant) {
    PoolItem item = {.kind = POOL_BYTES, .bytes = constant->text, .length = constant->length};
    return pool_add(compiler, item);
}

const char *pool_string(Compiler *compiler, const IrConstant *constant) {
    const char *bytes = pool_bytes(compiler, constant);
    if (constant->kind == IR_CONSTANT_C_STRING) return bytes;
    PoolItem item = {.kind = POOL_STR, .target = bytes, .length = constant->length};
    return pool_add(compiler, item);
}

static void emit_section(Compiler *compiler, const char *name, const char *flags) {
    buffer_string(&compiler->assembly, "\t.section ");
    quoted(&compiler->assembly, name, strlen(name));
    buffer_printf(&compiler->assembly, ",\"%s\"\n", flags);
}

static void emit_macho_section(Compiler *compiler, const char *name, bool writable, const char *attributes) {
    buffer_printf(&compiler->assembly, "\t.section %s,%s,%s\n", writable ? "__DATA" : "__TEXT", name, attributes);
}

/* The linker reads the exported names from one COFF directive section. */
void emit_exports(Compiler *compiler, Object *object) {
    const IrModule *module = compiler->module;
    Buffer option = {0};
    Buffer *output = NULL;
    for (uint32_t index = 0; index < module->symbols.length; index++) {
        const IrSymbol *symbol = &module->symbols.data[index];
        if (!(symbol->flags & IR_SYMBOL_DLLEXPORT)) continue;
        if (!output) output = object ? &object_section(object, ".drectve", 0)->data : &option;
        const char *name = asm_symbol_name(compiler, symbol->name);
        if (compiler->target == IR_TARGET_X86_32_WINDOWS_GNU && *name == '_') name++;
        buffer_printf(output, " -export:\"%s\"%s", name, symbol->kind == IR_SYMBOL_DATA ? ",data" : "");
    }
    if (option.length) {
        buffer_string(&compiler->assembly, "\t.section .drectve,\"yn\"\n\t.ascii ");
        quoted(&compiler->assembly, option.data, option.length);
        buffer_string(&compiler->assembly, "\n");
        free(option.data);
    }
}

/* The traversal and padding rules are identical for both outputs. Only
 * the leaves differ. A null object selects assembly directives. */
typedef struct {
    Compiler *compiler;
    Object *object;
    ObjSection *section;
} DataWriter;

static void write_zeros(const DataWriter *writer, uint64_t count) {
    if (!count) return;
    if (!writer->object) buffer_printf(&writer->compiler->assembly, "\t.zero %llu\n", (unsigned long long)count);
    else if (writer->section->flags & OBJ_SECTION_NOBITS) writer->section->nobits_size += count;
    else buffer_zero(&writer->section->data, (size_t)count);
}

static void write_bytes(const DataWriter *writer, const char *bytes, size_t length) {
    if (writer->object) {
        buffer_put(&writer->section->data, bytes, length);
    } else {
        Buffer *assembly = &writer->compiler->assembly;
        buffer_string(assembly, "\t.ascii ");
        quoted(assembly, bytes, length);
        buffer_string(assembly, "\n");
    }
}

static void write_word(const DataWriter *writer, uint64_t value, uint64_t size) {
    Buffer *assembly = &writer->compiler->assembly;
    if (writer->object) {
        buffer_word(&writer->section->data, value, (unsigned)size);
    } else if (size == 8) {
        buffer_printf(assembly, "\t.quad 0x%llx\n", (unsigned long long)value);
    } else {
        const char *directive = size == 1 ? "byte" : size == 2 ? "short" : "long";
        buffer_printf(assembly, "\t.%s %llu\n", directive, (unsigned long long)value);
    }
}

/* Use the stored representation both when choosing a section and when
 * writing the data. In particular, negative floating zero has a sign bit. */
static bool scalar_bits(const Compiler *compiler, IrType type, IrOperand operand, Int128 *value) {
    if (ir_type_is_float(type)) {
        const IrConstant *constant = ir_constant(compiler->module, operand);
        value->low = float_bits(constant->float_value, type == IR_F32 ? 4 : 8);
        value->high = 0;
    } else {
        const IrTypeInfo *info = &compiler->module->types.data[type];
        if (!wide_integer_constant(compiler, operand, value)) return false;
        uint32_t bits = info->kind == IR_KIND_INT ? info->bits : ir_target_pointer_bits(compiler->target);
        *value = int128_truncate(*value, bits);
    }
    return true;
}

static void write_address(const DataWriter *writer, const char *name, uint64_t offset) {
    uint64_t size = writer->compiler->layouts[IR_PTR].size;
    Object *object = writer->object;
    if (object) {
        object_reloc(writer->section, object->arena, object_symbol(object, name),
                     size == 4 ? OBJ_REL_ABS32 : OBJ_REL_ABS64, (int64_t)offset);
        write_zeros(writer, size);
    } else {
        Buffer *assembly = &writer->compiler->assembly;
        buffer_string(assembly, size == 4 ? "\t.long " : "\t.quad ");
        append_asm_name(assembly, name);
        if (offset) buffer_printf(assembly, "+%llu", (unsigned long long)offset);
        buffer_string(assembly, "\n");
    }
}

static void write_string(const DataWriter *writer, const char *name, uint64_t length) {
    write_address(writer, name, 0);
    write_word(writer, length, writer->compiler->layouts[IR_ISIZE].size);
}

static void write_scalar(const DataWriter *writer, IrType type, const IrInitializer *initializer) {
    Compiler *compiler = writer->compiler;
    const IrConstant *constant = ir_constant(compiler->module, initializer->value);
    uint64_t size = compiler->layouts[type].size;
    Int128 value;

    if (scalar_bits(compiler, type, initializer->value, &value)) {
        write_word(writer, value.low, size < 8 ? size : 8);
        if (size > 8) write_word(writer, value.high, 8);
        /* Wider storage sign-extends the literal up to the declared width. */
        for (uint64_t offset = 16; offset < size; offset += 8) {
            uint32_t left = compiler->module->types.data[type].bits - (uint32_t)offset * 8;
            write_word(writer, constant->negative ? ir_truncate(UINT64_MAX, left) : 0, 8);
        }
    } else if (constant->kind == IR_CONSTANT_SYMBOL) {
        const IrSymbol *symbol = &compiler->module->symbols.data[constant->index];
        const char *name = initializer_symbol_name(compiler, symbol, initializer->line);
        if (name) write_address(writer, name, initializer->offset);
    } else if (constant->kind == IR_CONSTANT_C_STRING || constant->kind == IR_CONSTANT_STR) {
        if (type == IR_STR)
            write_string(writer, pool_bytes(compiler, constant), constant->length);
        else
            write_address(writer, pool_string(compiler, constant), 0);
    } else {
        compile_error(compiler, initializer->line, "unsupported data initializer");
    }
}

static IrType item_type(const IrTypeInfo *info, const IrInitializer *initializer, uint32_t index) {
    if (info->kind == IR_KIND_ARRAY) return info->element;
    return info->fields[info->kind == IR_KIND_UNION ? initializer->field : index];
}

static void write_initializer(const DataWriter *writer, IrType type, const IrInitializer *initializer) {
    Compiler *compiler = writer->compiler;
    const IrTypeInfo *info = &compiler->module->types.data[type];
    uint64_t written = 0;
    if (initializer->kind == IR_INITIALIZER_VALUE) {
        write_scalar(writer, type, initializer);
        return;
    }
    if (initializer->kind == IR_INITIALIZER_STRING) {
        write_bytes(writer, initializer->text, initializer->length);
        return;
    }
    /* Only structs have internal padding. Unions have one item at offset
     * zero, arrays are contiguous and a zero initializer has no items. */
    for (uint32_t index = 0; index < initializer->items.length; index++) {
        IrType child = item_type(info, initializer, index);
        if (info->kind == IR_KIND_STRUCT) {
            uint64_t offset = field_offset(compiler, type, index);
            write_zeros(writer, offset - written);
            written = offset;
        }
        write_initializer(writer, child, &initializer->items.data[index]);
        written += compiler->layouts[child].size;
    }
    write_zeros(writer, compiler->layouts[type].size - written);
}

/* Writable data only needs a nonzero test. For constants, keep looking
 * until we know whether the loader has to relocate an address. */
static bool has_data(const Compiler *compiler, IrType type, const IrInitializer *initializer,
                     bool *address) {
    if (initializer->kind == IR_INITIALIZER_VALUE) {
        Int128 value;
        if (scalar_bits(compiler, type, initializer->value, &value)) return value.low || value.high;
        if (address) *address = true;
        return true;
    }
    if (initializer->kind == IR_INITIALIZER_STRING) {
        for (uint32_t index = 0; index < initializer->length; index++)
            if (initializer->text[index]) return true;
        return false;
    }
    const IrTypeInfo *info = &compiler->module->types.data[type];
    bool found = false;
    for (uint32_t index = 0; index < initializer->items.length; index++) {
        IrType child = item_type(info, initializer, index);
        if (!has_data(compiler, child, &initializer->items.data[index], address)) continue;
        if (!address || *address) return true;
        found = true;
    }
    return found;
}

static void directive(Buffer *assembly, const char *prefix, const char *name, const char *suffix) {
    buffer_string(assembly, prefix);
    append_asm_name(assembly, name);
    buffer_string(assembly, suffix);
}

static void emit_global(Buffer *buffer, const IrSymbol *symbol, const char *name) {
    if (ir_symbol_exported(symbol)) directive(buffer, "\t.globl ", name, "\n");
}

/* One section has one set of attributes. Object builders record them on
 * the section itself. Assembly needs only the name and flags. */
static ObjSection *select_section(Compiler *compiler, Object *object, const char *name,
                                  uint32_t flags, const IrSymbol *symbol) {
    ObjSection *section = NULL;
    uint32_t previous;
    if (object) {
        section = object_section(object, name, flags);
        previous = section->flags;
    } else {
        MapSlot *slot = map_name(&compiler->arena, &compiler->assembly_sections, name);
        if (!slot->value) slot->value = flags + 1;
        previous = slot->value - 1;
    }
    if (previous != flags)
        compile_error(compiler, symbol ? symbol->line : 0, "conflicting attributes for section %s", name);
    return section;
}

static ObjSection *named_section(Compiler *compiler, Object *object, const IrSymbol *symbol,
                                 const char *name, uint32_t flags) {
    bool write = (flags & OBJ_SECTION_WRITE) != 0;
    bool code = (flags & OBJ_SECTION_EXEC) != 0;
    bool tls = (flags & OBJ_SECTION_TLS) != 0;
    const char *key = name;
    if (compiler->macos) {
        key = arena_concat(&compiler->arena, write ? "__DATA," : "__TEXT,", name);
        const char *attributes = code ? "regular,pure_instructions" : tls ? "thread_local_regular" : "regular";
        if (!object) emit_macho_section(compiler, name, write, attributes);
    } else if (compiler->windows) {
        if (!object) emit_section(compiler, name, code ? "xr" : write ? "dw" : "dr");
    } else {
        if (!object) emit_section(compiler, name, code ? "ax" : tls ? "awT" : write ? "aw" : "a");
    }
    return select_section(compiler, object, key, flags, symbol);
}

ObjSection *function_section(Compiler *compiler, Object *object, const IrSymbol *symbol) {
    if (symbol->section) return named_section(compiler, object, symbol, symbol->section, OBJ_SECTION_EXEC);
    if (!object) buffer_string(&compiler->assembly, "\t.text\n");
    return select_section(compiler, object, ".text", OBJ_SECTION_EXEC, symbol);
}

void emit_block_label(Compiler *compiler, uint32_t function, uint32_t block) {
    buffer_printf(&compiler->assembly, "%s%u_%u", compiler->local_prefix, (unsigned)function, (unsigned)block);
}

void emit_function_start(Compiler *compiler, const IrSymbol *symbol) {
    Buffer *assembly = &compiler->assembly;
    const char *name = asm_symbol_name(compiler, symbol->name);
    bool arm64 = ir_target_is_arm64(compiler->target);
    unsigned align = arm64 || compiler->target == IR_TARGET_RISCV64_LINUX ? 4 : 16;

    function_section(compiler, NULL, symbol);
    buffer_printf(assembly, "\t.balign %u\n", symbol->align ? (unsigned)symbol->align : align);
    emit_global(assembly, symbol, name);
    if (compiler->windows && !arm64) {
        buffer_string(assembly, "\t.def ");
        append_asm_name(assembly, name);
        buffer_printf(assembly, "; .scl %d; .type 32; .endef\n", ir_symbol_exported(symbol) ? 2 : 3);
    } else if (!compiler->windows && !compiler->macos) {
        directive(assembly, "\t.type ", name, ", @function\n");
    }
    /* ARM64 places the label before .seh_proc, x64 places it after. */
    bool seh = compiler->windows && !(symbol->function->flags & IR_FUNCTION_NAKED);
    if (seh && compiler->target == IR_TARGET_X86_64_WINDOWS) directive(assembly, "\t.seh_proc ", name, "\n");
    append_asm_name(assembly, name);
    buffer_string(assembly, ":\n");
    if (seh && arm64) directive(assembly, "\t.seh_proc ", name, "\n");
}

void emit_function_end(Compiler *compiler, const IrSymbol *symbol) {
    Buffer *assembly = &compiler->assembly;
    if (compiler->windows) {
        if (!ir_target_is_win32(compiler->target) && !(symbol->function->flags & IR_FUNCTION_NAKED))
            buffer_string(assembly, "\t.seh_endproc\n");
    } else if (!compiler->macos) {
        directive(assembly, "\t.size ", symbol->name, ", .-");
        append_asm_name(assembly, symbol->name);
        buffer_string(assembly, "\n");
    }
}

/* Pool entries and Darwin TLS templates are local labels without an IR symbol. */
static void define_data(const DataWriter *writer, const IrSymbol *symbol, const char *name,
                        uint64_t size, uint64_t align) {
    Compiler *compiler = writer->compiler;
    Object *object = writer->object;
    if (object) {
        ObjSection *section = writer->section;
        uint32_t index = object_symbol(object, name);
        uint64_t offset;
        if (section->align < align) section->align = (uint32_t)align;
        if (section->flags & OBJ_SECTION_NOBITS) {
            offset = round_up(section->nobits_size, align);
            section->nobits_size = offset;
        } else {
            buffer_align(&section->data, (size_t)align);
            offset = section->data.length;
        }
        object_define(object, index, (uint32_t)(section - object->sections.data), offset,
                      symbol ? object_symbol_flags(symbol) : 0);
        object->symbols.data[index].size = size;
    } else {
        Buffer *assembly = &compiler->assembly;
        if (symbol) emit_global(assembly, symbol, name);
        if (symbol || align > 1) buffer_printf(assembly, "\t.balign %llu\n", (unsigned long long)align);
        if (symbol && !compiler->windows && !compiler->macos) {
            bool tls = (symbol->flags & IR_SYMBOL_TLS) != 0;
            directive(assembly, "\t.type ", name, tls ? ", @tls_object\n" : ", @object\n");
            directive(assembly, "\t.size ", name, ", ");
            buffer_printf(assembly, "%llu\n", (unsigned long long)size);
        }
        directive(assembly, "", name, ":\n");
    }
}

/* A loader fixup needs writable storage on ELF and Mach-O. */
static void select_constant(DataWriter *writer, bool address) {
    Compiler *compiler = writer->compiler;
    const char *name = compiler->windows ? ".rdata" : address ? ".data.rel.ro" : ".rodata";
    uint32_t flags = !compiler->windows && address ? OBJ_SECTION_WRITE : 0;
    writer->section = select_section(compiler, writer->object, name, flags, NULL);
    if (!writer->object) {
        const char *directive_text;
        if (compiler->macos) directive_text = address ? "\t.section __DATA,__const\n" : "\t.section __TEXT,__const\n";
        else if (compiler->windows) directive_text = "\t.section .rdata,\"dr\"\n";
        else directive_text = address ? "\t.section .data.rel.ro,\"aw\"\n" : "\t.section .rodata\n";
        buffer_string(&compiler->assembly, directive_text);
    }
}

void emit_pool(Compiler *compiler, Object *object) {
    DataWriter writer = {compiler, object, NULL};
    for (uint32_t index = 0; index < compiler->pool.length; index++) {
        const PoolItem *entry = &compiler->pool.data[index];
        select_constant(&writer, entry->kind == POOL_STR);
        define_data(&writer, NULL, entry->name, 0, entry->kind == POOL_BYTES ? 1 : 8);
        if (entry->kind == POOL_BITS) write_word(&writer, entry->bits, entry->length);
        else if (entry->kind == POOL_STR) write_string(&writer, entry->target, entry->length);
        else write_bytes(&writer, entry->bytes, (size_t)entry->length + 1);
    }
}

static void select_storage(DataWriter *writer, const IrSymbol *symbol,
                           bool nonzero, bool address) {
    Compiler *compiler = writer->compiler;
    Object *object = writer->object;
    Buffer *assembly = &compiler->assembly;
    const char *name = symbol->section;
    bool tls = (symbol->flags & IR_SYMBOL_TLS) != 0;
    bool constant = (symbol->flags & IR_SYMBOL_CONSTANT) != 0;
    uint32_t flags = constant && !(compiler->macos && address) ? 0 : OBJ_SECTION_WRITE;
    if (tls) flags |= OBJ_SECTION_TLS;
    if (tls && compiler->windows) {
        /* The CRT collects contributions to .tls in lexical order. */
        if (!name) name = ".tls$";
        else if (!coff_section_named(name, ".tls")) name = arena_concat(&compiler->arena, ".tls$M", name);
    }
    /* Explicit zero-fill sections must agree with implicit ones. */
    if (!compiler->macos && name && !nonzero && !constant && !strcmp(name, tls ? ".tbss" : ".bss"))
        name = NULL;
    if (name) {
        writer->section = named_section(compiler, object, symbol, name, flags);
        return;
    }
    if (constant) {
        select_constant(writer, address);
        return;
    }
    name = tls ? (nonzero ? ".tdata" : ".tbss") : (nonzero ? ".data" : ".bss");
    if (!nonzero) flags |= OBJ_SECTION_NOBITS;
    writer->section = select_section(compiler, object, name, flags, symbol);
    if (object) return;
    if (!tls) {
        buffer_string(assembly, nonzero ? "\t.data\n" : "\t.bss\n");
    } else if (compiler->macos) {
        emit_macho_section(compiler, "__thread_data", true, "thread_local_regular");
    } else {
        buffer_string(assembly, nonzero ? "\t.section .tdata,\"awT\",@progbits\n"
                                        : "\t.section .tbss,\"awT\",@nobits\n");
    }
}

static void emit_openbsd_tls(DataWriter *writer, const IrSymbol *symbol,
                             uint64_t size, uint64_t align, bool nonzero) {
    Compiler *compiler = writer->compiler;
    IrSymbol descriptor = *symbol;
    const char *initial = NULL;
    descriptor.name = openbsd_emutls_name(compiler, symbol, false);
    descriptor.flags &= ~IR_SYMBOL_TLS;
    if (nonzero) {
        IrSymbol template = *symbol;
        initial = template.name = openbsd_emutls_name(compiler, symbol, true);
        template.flags = IR_SYMBOL_CONSTANT;
        template.section = NULL;
        emit_data(compiler, writer->object, &template);
    }
    select_storage(writer, &descriptor, true, true);
    if (compiler->failed) return;
    define_data(writer, &descriptor, descriptor.name, 32, 8);
    write_word(writer, size, 8);
    write_word(writer, align, 8);
    write_zeros(writer, 8);
    if (initial) write_address(writer, initial, 0);
    else write_zeros(writer, 8);
}

void emit_data(Compiler *compiler, Object *object, const IrSymbol *symbol) {
    DataWriter writer = {compiler, object, NULL};
    uint64_t size = compiler->layouts[symbol->type].size;
    uint64_t align = symbol->align ? symbol->align : compiler->layouts[symbol->type].align;
    bool address = false, tls = (symbol->flags & IR_SYMBOL_TLS) != 0;
    const char *name = asm_symbol_name(compiler, symbol->name);
    const char *label = compiler->macos && tls ? macos_tlv_template_name(compiler, symbol) : name;
    Buffer *assembly = &compiler->assembly;

    bool nonzero = has_data(compiler, symbol->type, symbol->initializer,
                            symbol->flags & IR_SYMBOL_CONSTANT ? &address : NULL);
    if (tls && compiler->target == IR_TARGET_X86_64_OPENBSD) {
        emit_openbsd_tls(&writer, symbol, size, align, nonzero);
        return;
    }
    if (!object && compiler->macos && !symbol->section && !nonzero && !(symbol->flags & IR_SYMBOL_CONSTANT)) {
        if (tls) {
            buffer_string(assembly, "\t.tbss ");
        } else {
            emit_global(assembly, symbol, name);
            buffer_string(assembly, "\t.zerofill __DATA,__bss,");
        }
        append_asm_name(assembly, label);
        buffer_printf(assembly, ",%llu,%u\n", (unsigned long long)(size ? size : 1), alignment_power(align));
    } else {
        select_storage(&writer, symbol, nonzero, address);
        if (compiler->failed) return;
        if (compiler->macos && tls) define_data(&writer, NULL, label, 0, align);
        else define_data(&writer, symbol, name, size, align);
        if (nonzero) write_initializer(&writer, symbol->type, symbol->initializer);
        else write_zeros(&writer, size ? size : 1);
    }

    /* A Darwin TLS symbol names a descriptor pointing to the template above. */
    if (compiler->macos && tls) {
        if (object)
            writer.section = object_section(object, ".thread_vars", OBJ_SECTION_WRITE | OBJ_SECTION_TLV_DESCRIPTORS);
        else
            emit_macho_section(compiler, "__thread_vars", true, "thread_local_variables");
        define_data(&writer, symbol, name, 24, 8);
        write_address(&writer, "__tlv_bootstrap", 0);
        write_zeros(&writer, 8);
        write_address(&writer, label, 0);
    }
}
