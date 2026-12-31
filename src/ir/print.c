/* Prints a module back as IR text (canonical form). */
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ir.h"

typedef struct {
    const IrModule *module;
    const IrFunction *function;
    Buffer *buffer;
    const char **locals, **blocks;
} Printer;

static void print_string(Printer *printer, const char *text) {
    buffer_string(printer->buffer, text);
}
static void print_number(Printer *printer, uint64_t value) {
    buffer_printf(printer->buffer, "%llu", (unsigned long long)value);
}
static void print_type(Printer *printer, IrType type) {
    ir_print_type(printer->module, printer->buffer, type);
}

static void print_quoted(Printer *printer, const char *text, size_t length) {
    size_t index;
    print_string(printer, "\"");
    for (index = 0; index < length; index++) {
        unsigned char character = (unsigned char)text[index];
        if (character == '\n')
            print_string(printer, "\\n");
        else if (character == '\t')
            print_string(printer, "\\t");
        else if (character == '\r')
            print_string(printer, "\\r");
        else if (character == 0)
            print_string(printer, "\\0");
        else if (character == '"')
            print_string(printer, "\\\"");
        else if (character == '\\')
            print_string(printer, "\\\\");
        else if (character < 0x20 || character == 0x7f)
            buffer_printf(printer->buffer, "\\x%02x", character);
        else
            buffer_put(printer->buffer, &text[index], 1);
    }
    print_string(printer, "\"");
}

static void print_symbol(Printer *printer, const char *name) {
    const char *letter;
    print_string(printer, "$");
    for (letter = name; *letter; letter++)
        if (!((*letter >= 'a' && *letter <= 'z') || (*letter >= 'A' && *letter <= 'Z') ||
              (*letter >= '0' && *letter <= '9') || *letter == '_' || *letter == '.')) {
            print_quoted(printer, name, strlen(name));
            return;
        }
    print_string(printer, name);
}

/* The shortest spelling that reads back as the same number. */
static void print_float(Printer *printer, double value) {
    char text[64];
    char *point;
    int precision;
    if (value != value) {
        /* FreeBSD's signbit can introduce a link-time dependency on libm. */
        uint64_t bits;
        memcpy(&bits, &value, sizeof bits);
        print_string(printer, bits >> 63 ? "-nan" : "nan");
        return;
    }
    if (value > 1.7976931348623157e308 || value < -1.7976931348623157e308) {
        print_string(printer, value > 0 ? "inf" : "-inf");
        return;
    }
    for (precision = 15; precision <= 17; precision++) {
        snprintf(text, sizeof text, "%.*g", precision, value);
        if (strtod(text, NULL) == value) break;
    }
    point = strchr(text, localeconv()->decimal_point[0]);
    if (point) *point = '.';
    print_string(printer, text);
    if (!strpbrk(text, ".e")) print_string(printer, ".0");
}

static void print_value(Printer *printer, IrOperand operand) {
    const IrConstant *constant;
    if (!ir_is_constant(operand)) {
        print_string(printer, "%");
        print_string(printer, printer->locals[operand]);
        return;
    }
    constant = ir_constant(printer->module, operand);
    switch (constant->kind) {
    case IR_CONSTANT_INT:
        int128_print(printer->buffer, constant->value, constant->negative != 0);
        break;
    case IR_CONSTANT_BOOL: print_string(printer, constant->value.low ? "true" : "false"); break;
    case IR_CONSTANT_FLOAT: print_float(printer, constant->float_value); break;
    case IR_CONSTANT_NULL: print_string(printer, "null"); break;
    case IR_CONSTANT_SYMBOL:
        print_symbol(printer, printer->module->symbols.data[constant->index].name);
        break;
    case IR_CONSTANT_SIZEOF:
    case IR_CONSTANT_ALIGNOF:
        print_string(printer, constant->kind == IR_CONSTANT_SIZEOF ? "sizeof " : "alignof ");
        print_type(printer, constant->type);
        break;
    case IR_CONSTANT_OFFSETOF:
        print_string(printer, "offsetof ");
        print_type(printer, constant->type);
        print_string(printer, " ");
        print_number(printer, constant->index);
        break;
    case IR_CONSTANT_C_STRING:
    case IR_CONSTANT_STR:
        print_string(printer, constant->kind == IR_CONSTANT_C_STRING ? "c" : "s");
        print_quoted(printer, constant->text, constant->length);
        break;
    default: break;
    }
}

static void print_comma_value(Printer *printer, IrOperand operand) {
    print_string(printer, ", ");
    print_value(printer, operand);
}

static void print_label(Printer *printer, uint32_t block) {
    print_string(printer, "@");
    print_string(printer, printer->blocks[block]);
}

static void print_extension(Printer *printer, int extension) {
    if (extension == IR_EXTENSION_SEXT) print_string(printer, " sext");
    if (extension == IR_EXTENSION_ZEXT) print_string(printer, " zext");
}

static void print_passed_type(Printer *printer, IrType type, uint8_t extension, bool valist) {
    if (valist) {
        print_string(printer, "valist");
        return;
    }
    print_type(printer, type);
    print_extension(printer, extension);
}

static void print_align(Printer *printer, uint32_t align) {
    if (align) buffer_printf(printer->buffer, " align %u", (unsigned)align);
}

/* ---------------- instructions ---------------- */

static void print_call(Printer *printer, const IrInstruction *instruction) {
    uint32_t index;
    bool first = true;

    if (instruction->mode != IR_CONVENTION_C)
        buffer_printf(printer->buffer, " cc(%s)", ir_convention_names[instruction->mode]);
    if (instruction->type != IR_VOID) {
        print_string(printer, " ");
        print_type(printer, instruction->type);
        print_extension(printer, ir_call_attribute(instruction));
    }
    if (instruction->second) {
        print_string(printer, " env ");
        print_value(printer, instruction->second);
    }
    print_string(printer, " ");
    print_value(printer, instruction->first);
    print_string(printer, "(");
    for (index = 0; index <= instruction->count; index++) {
        const IrArgument *argument;
        if ((instruction->flags & IR_FLAG_VARIADIC) && index == instruction->third) {
            print_string(printer, first ? "..." : ", ...");
            first = false;
        }
        if (index == instruction->count) break;
        argument = &printer->function->arguments.data[instruction->extra + index];
        if (!first) print_string(printer, ", ");
        first = false;
        print_passed_type(printer, argument->type, argument->extension, argument->valist);
        print_string(printer, " ");
        print_value(printer, argument->value);
    }
    print_string(printer, ")");
}

static void print_asm(Printer *printer, const IrInstruction *instruction) {
    const IrAsm *inline_asm = &printer->function->inline_asms.data[instruction->extra];
    const char *separator = "";
    uint32_t index;

    if (instruction->type != IR_VOID) {
        print_string(printer, " ");
        print_type(printer, instruction->type);
    }
    print_string(printer, " ");
    print_quoted(printer, inline_asm->text, inline_asm->length);
    print_string(printer, " [");
    if (inline_asm->output) {
        buffer_printf(printer->buffer, "out(%s)", inline_asm->output);
        separator = ", ";
    }
    for (index = 0; index < inline_asm->inputs.length; index++) {
        buffer_printf(printer->buffer, "%sin(%s) ", separator, inline_asm->inputs.data[index].reg);
        separator = ", ";
        print_type(printer, inline_asm->inputs.data[index].type);
        print_string(printer, " ");
        print_value(printer, inline_asm->inputs.data[index].value);
    }
    if (inline_asm->clobbers.length) {
        buffer_printf(printer->buffer, "%sclobber(", separator);
        for (index = 0; index < inline_asm->clobbers.length; index++)
            buffer_printf(printer->buffer, "%s%s", index ? ", " : "",
                          inline_asm->clobbers.data[index]);
        print_string(printer, ")");
    }
    print_string(printer, "]");
}

static void print_cases(Printer *printer, const IrInstruction *instruction) {
    uint32_t index;
    print_string(printer, " [");
    for (index = 0; index < instruction->count; index++) {
        const IrCase *switch_case = &printer->function->cases.data[instruction->extra + index];
        if (index) print_string(printer, ", ");
        int128_print(printer->buffer, switch_case->low, switch_case->low_negative != 0);
        if (int128_compare(switch_case->low, switch_case->high) != 0 ||
            switch_case->low_negative != switch_case->high_negative) {
            print_string(printer, "..");
            int128_print(printer->buffer, switch_case->high, switch_case->high_negative != 0);
        }
        print_string(printer, ": ");
        print_label(printer, switch_case->block);
    }
    print_string(printer, "]");
}

static void print_incoming(Printer *printer, const IrInstruction *instruction) {
    uint32_t index;
    for (index = 0; index < instruction->count; index++) {
        const IrIncoming *incoming = &printer->function->incoming.data[instruction->extra + index];
        print_string(printer, index ? ", [" : " [");
        print_label(printer, incoming->block);
        print_string(printer, ": ");
        print_value(printer, incoming->value);
        print_string(printer, "]");
    }
}

static void print_spaced_value(Printer *printer, IrOperand operand) {
    print_string(printer, " ");
    print_value(printer, operand);
}

/* Operands in the order given by the syntax string of the instruction table. */
static void print_instruction(Printer *printer, const IrInstruction *instruction) {
    const char *letter;

    print_string(printer, "  ");
    if (instruction->result) {
        print_value(printer, instruction->result);
        print_string(printer, " = ");
    }
    print_string(printer, ir_opcodes[instruction->opcode].name);

    for (letter = ir_opcodes[instruction->opcode].syntax; *letter; letter++) {
        switch (*letter) {
        case 'T':
            print_string(printer, " ");
            print_type(printer, instruction->type);
            break;
        case 'a': print_spaced_value(printer, instruction->first); break;
        case 'b': print_spaced_value(printer, instruction->second); break;
        case 'c': print_spaced_value(printer, instruction->third); break;
        case ',': print_string(printer, ","); break;
        case '>':
            print_string(printer, " to ");
            print_type(printer, instruction->extra);
            break;
        case 'V':
            if (instruction->flags & IR_FLAG_VOLATILE) print_string(printer, " volatile");
            break;
        case 'A': print_align(printer, instruction->extra); break;
        case 'N':
            if (instruction->first) print_comma_value(printer, instruction->first);
            break;
        case 'F': buffer_printf(printer->buffer, " %u", (unsigned)instruction->extra); break;
        case 'O': buffer_printf(printer->buffer, " %s", ir_order_names[instruction->mode]); break;
        case 'L':
            print_string(printer, " ");
            print_label(printer, instruction->second);
            break;
        case 'M':
            print_string(printer, " ");
            print_label(printer, instruction->third);
            break;
        case '?':
            if (instruction->first) print_spaced_value(printer, instruction->first);
            break;
        case 'C': print_call(printer, instruction); break;
        case 'S': print_asm(printer, instruction); break;
        case 'W': print_cases(printer, instruction); break;
        case 'P': print_incoming(printer, instruction); break;
        default: break;
        }
    }
    print_string(printer, "\n");
}

/* ---------------- declarations ---------------- */

static void print_type_declaration(Printer *printer, const IrTypeInfo *type_info) {
    uint32_t index;
    buffer_printf(printer->buffer, "type :%s = ", type_info->name);
    if (type_info->kind == IR_KIND_OPAQUE) {
        print_string(printer, "opaque { size ");
        print_number(printer, type_info->size);
        buffer_printf(printer->buffer, ", align %u }\n", (unsigned)type_info->align);
        return;
    }
    if (type_info->packed) print_string(printer, "packed ");
    print_string(printer, type_info->kind == IR_KIND_UNION ? "union" : "struct");
    print_align(printer, type_info->align);
    print_string(printer, " { ");
    for (index = 0; index < type_info->field_count; index++) {
        if (index) print_string(printer, ", ");
        print_type(printer, type_info->fields[index]);
    }
    print_string(printer, " }\n");
}

static void print_linkage(Printer *printer, const IrSymbol *symbol) {
    if (symbol->flags & IR_SYMBOL_EXTERN) print_string(printer, "extern ");
    if (symbol->flags & IR_SYMBOL_IMPORT) print_string(printer, "import ");
    if (symbol->flags & IR_SYMBOL_EXPORT) print_string(printer, "export ");
}

static void print_attributes(Printer *printer, const IrSymbol *symbol) {
    print_align(printer, symbol->align);
    if (symbol->section) {
        print_string(printer, " section ");
        print_quoted(printer, symbol->section, strlen(symbol->section));
    }
    if (symbol->flags & IR_SYMBOL_DLLEXPORT) print_string(printer, " dllexport");
}

static void print_initializer(Printer *printer, const IrInitializer *initializer) {
    uint32_t index;
    switch (initializer->kind) {
    case IR_INITIALIZER_VALUE:
        print_value(printer, initializer->value);
        if (initializer->offset) {
            print_string(printer, " + ");
            print_number(printer, initializer->offset);
        }
        break;
    case IR_INITIALIZER_STRING:
        print_quoted(printer, initializer->text, initializer->length);
        break;
    case IR_INITIALIZER_ZERO: print_string(printer, "zero"); break;
    case IR_INITIALIZER_UNION:
        buffer_printf(printer->buffer, "{ %u: ", (unsigned)initializer->field);
        print_initializer(printer, &initializer->items.data[0]);
        print_string(printer, " }");
        break;
    default:
        print_string(printer, initializer->kind == IR_INITIALIZER_ARRAY ? "[" : "{ ");
        for (index = 0; index < initializer->items.length; index++) {
            if (index) print_string(printer, ", ");
            print_initializer(printer, &initializer->items.data[index]);
        }
        print_string(printer, initializer->kind == IR_INITIALIZER_ARRAY ? "]" : " }");
        break;
    }
}

static void print_data(Printer *printer, const IrSymbol *symbol) {
    print_linkage(printer, symbol);
    if (symbol->flags & IR_SYMBOL_CONSTANT)
        print_string(printer, "const ");
    else
        print_string(printer, (symbol->flags & IR_SYMBOL_TLS) ? "data tls " : "data ");
    print_type(printer, symbol->type);
    print_string(printer, " ");
    print_symbol(printer, symbol->name);
    if (symbol->initializer) {
        print_string(printer, " = ");
        print_initializer(printer, symbol->initializer);
    }
    print_attributes(printer, symbol);
    print_string(printer, "\n");
}

/* Builders and optimization passes identify locals and blocks by index.
 * Only textual IR needs unique names. */
static const char **print_names(Arena *arena, const IrFunction *function, bool blocks) {
    Map used = {0};
    uint32_t count = blocks ? function->blocks.length : function->locals.length;
    const char **names = arena_alloc(arena, (size_t)count * sizeof *names);
    uint32_t index;
    for (index = blocks ? 0 : 1; index < count; index++) {
        const char *name = blocks ? function->blocks.data[index].name : function->locals.data[index].name;
        size_t length = strlen(name);
        if (map_get(&used, name, length)) name = ir_unique_name(arena, &used, name);
        else map_put(arena, &used, name, length, 1);
        names[index] = name;
    }
    return names;
}

static void print_function(Printer *printer, const IrSymbol *symbol) {
    const IrFunction *function = symbol->function;
    uint32_t block_index, instruction_index;
    bool first = true;
    Arena names = {0};

    printer->function = function;
    printer->locals = print_names(&names, function, false);
    printer->blocks = print_names(&names, function, true);
    print_linkage(printer, symbol);
    print_string(printer, "fn ");
    if (function->calling_convention != IR_CONVENTION_C)
        buffer_printf(printer->buffer, "cc(%s) ",
                      ir_convention_names[function->calling_convention]);
    if (function->return_type != IR_VOID) {
        print_type(printer, function->return_type);
        print_extension(printer, function->return_extension);
        print_string(printer, " ");
    }
    print_symbol(printer, symbol->name);
    print_string(printer, "(");
    if (function->flags & IR_FUNCTION_ENV) {
        print_string(printer, "env");
        if (function->environment) {
            print_string(printer, " ");
            print_value(printer, function->environment);
        }
        first = false;
    }
    for (block_index = 0; block_index < function->parameters.length; block_index++) {
        const IrParameter *parameter = &function->parameters.data[block_index];
        if (!first) print_string(printer, ", ");
        first = false;
        print_passed_type(printer, parameter->type, parameter->extension, parameter->valist);
        if (parameter->local) {
            print_string(printer, " ");
            print_value(printer, parameter->local);
        }
    }
    if (function->flags & IR_FUNCTION_VARIADIC) print_string(printer, first ? "..." : ", ...");
    print_string(printer, ")");
    if (function->flags & IR_FUNCTION_INLINE) print_string(printer, " inline");
    if (function->flags & IR_FUNCTION_NOINLINE) print_string(printer, " noinline");
    if (function->flags & IR_FUNCTION_NAKED) print_string(printer, " naked");
    if (function->flags & IR_FUNCTION_NORETURN) print_string(printer, " noreturn");
    print_attributes(printer, symbol);
    if (!(symbol->flags & IR_SYMBOL_EXTERN)) {
        print_string(printer, " {\n");
        for (block_index = 0; block_index < function->blocks.length; block_index++) {
            print_label(printer, block_index);
            print_string(printer, ":\n");
            for (instruction_index = 0;
                 instruction_index < function->blocks.data[block_index].instructions.length;
                 instruction_index++)
                print_instruction(
                    printer,
                    &function->blocks.data[block_index].instructions.data[instruction_index]);
        }
        print_string(printer, "}");
    }
    print_string(printer, "\n");
    arena_free(&names);
    printer->locals = printer->blocks = NULL;
    printer->function = NULL;
}

char *ir_print(const IrModule *module, size_t *length) {
    Buffer buffer = {0};
    Printer printer = {.module = module, .buffer = &buffer};
    int previous = -1;
    uint32_t index;

    buffer_string(&buffer, "");
    for (index = 0; index < module->items.length; index++) {
        const IrItem *item = &module->items.data[index];
        const IrSymbol *symbol = item->is_type ? NULL : &module->symbols.data[item->index];
        /* 0 type, 1 data, 2 extern, 3 function body */
        int kind = !symbol                              ? 0
                   : (symbol->flags & IR_SYMBOL_EXTERN) ? 2
                   : symbol->kind == IR_SYMBOL_DATA     ? 1
                                                        : 3;
        if (previous >= 0 && (kind != previous || kind == 3)) print_string(&printer, "\n");
        previous = kind;
        if (!symbol)
            print_type_declaration(&printer, &module->types.data[item->index]);
        else if (symbol->kind == IR_SYMBOL_DATA)
            print_data(&printer, symbol);
        else
            print_function(&printer, symbol);
    }
    if (length) *length = buffer.length;
    return buffer.data;
}
