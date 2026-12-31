/* Module verification: types, declarations, block structure.
 *
 * The backend processes a verified module without further checks.
 * Functions take two passes: first the types of local values are inferred
 * (a name gets its type where it is assigned), then every instruction is
 * checked. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ir.h"

#define SIZE_LIMIT ((uint64_t)1 << 47)

typedef struct {
    IrModule *module;
    IrError *error;
    Arena scratch;
    const IrFunction *function;
    const IrSymbol *symbol; /* the symbol being checked */
    uint32_t line;          /* line for messages */
    bool failed;
} Verifier;

static void fail(Verifier *verifier, const char *format, ...) {
    va_list arguments;
    if (verifier->failed) return;
    verifier->failed = true;
    verifier->error->line = verifier->line;
    verifier->error->column = 0;
    va_start(arguments, format);
    vsnprintf(verifier->error->message, sizeof verifier->error->message, format, arguments);
    va_end(arguments);
}

/* Type name for a message; lives as long as scratch. */
static const char *type_name(Verifier *verifier, IrType type) {
    Buffer buffer = {0};
    const char *name;
    ir_print_type(verifier->module, &buffer, type);
    name = arena_strndup(&verifier->scratch, buffer.data, buffer.length);
    free(buffer.data);
    return name;
}

static const char *local_name(Verifier *verifier, IrOperand operand) {
    return verifier->function->locals.data[operand].name;
}

/* ---------------- type properties ---------------- */

/* Integer width; isize counts as 64 bits (the largest possible). */
static uint32_t int_width(const Verifier *verifier, IrType type) {
    return type == IR_ISIZE ? 64 : verifier->module->types.data[type].bits;
}

static bool is_int(const Verifier *verifier, IrType type) {
    return ir_type_is_int(verifier->module, type);
}
static bool is_aggregate(const Verifier *verifier, IrType type) {
    return ir_type_is_aggregate(verifier->module, type);
}
static bool is_scalar(const Verifier *verifier, IrType type) {
    return ir_type_is_scalar(verifier->module, type);
}

/* A platform-independent size check for large declarations. Code generation
 * checks the exact target layout, including field alignment and padding. */
static void check_type_sizes(Verifier *verifier) {
    IrModule *module = verifier->module;
    uint64_t *sizes = arena_alloc(&verifier->scratch, (size_t)module->types.length * sizeof *sizes);
    uint32_t type_index, field_index;
    for (type_index = 1; type_index < module->types.length && !verifier->failed; type_index++) {
        const IrTypeInfo *type_info = &module->types.data[type_index];
        uint64_t bytes = 0;
        switch (type_info->kind) {
        case IR_KIND_INT: bytes = ((uint64_t)type_info->bits + 63) / 64 * 8; break;
        case IR_KIND_F32: bytes = 4; break;
        case IR_KIND_VALIST: bytes = 32; break;
        case IR_KIND_OPAQUE: bytes = type_info->size; break;
        case IR_KIND_ARRAY:
            if (sizes[type_info->element] &&
                type_info->count > SIZE_LIMIT / sizes[type_info->element])
                bytes = SIZE_LIMIT + 1;
            else
                bytes = sizes[type_info->element] * type_info->count;
            break;
        case IR_KIND_STRUCT:
        case IR_KIND_UNION:
            for (field_index = 0; field_index < type_info->field_count && bytes <= SIZE_LIMIT;
                 field_index++) {
                bytes += sizes[type_info->fields[field_index]];
                bytes += type_info->packed ? 0 : 16; /* room for alignment */
            }
            bytes += type_info->align;
            break;
        default: bytes = 8; break;
        }
        if (bytes > SIZE_LIMIT) {
            verifier->line = 0;
            fail(verifier, "type %s is too large", type_name(verifier, type_index));
        }
        sizes[type_index] = bytes;
    }
}

/* ---------------- constants ---------------- */

static void check_constant(Verifier *verifier, IrType type, const IrConstant *constant) {
    switch (constant->kind) {
    case IR_CONSTANT_INT:
        if (!is_int(verifier, type))
            fail(verifier, "integer constant used as %s%s", type_name(verifier, type),
                 ir_type_is_float(type) ? " (write it like 1.0)"
                 : type == IR_PTR       ? " (use null)"
                                        : "");
        else if (!int128_fits(constant->value, constant->negative != 0, int_width(verifier, type)))
            fail(verifier, "integer constant does not fit in %s", type_name(verifier, type));
        break;
    case IR_CONSTANT_BOOL:
        if (type != IR_I1)
            fail(verifier, "true/false have type i1, not %s", type_name(verifier, type));
        break;
    case IR_CONSTANT_FLOAT:
        if (!ir_type_is_float(type))
            fail(verifier, "floating-point constant used as %s", type_name(verifier, type));
        break;
    case IR_CONSTANT_NULL:
        if (type != IR_PTR) fail(verifier, "null has type ptr, not %s", type_name(verifier, type));
        break;
    case IR_CONSTANT_SYMBOL: {
        const IrSymbol *symbol = &verifier->module->symbols.data[constant->index];
        if (type != IR_PTR)
            fail(verifier, "address of $%s has type ptr, not %s", symbol->name,
                 type_name(verifier, type));
        else if (symbol->flags & IR_SYMBOL_TLS)
            fail(verifier, "$%s is thread-local, take its address with tlsaddr", symbol->name);
        break;
    }
    case IR_CONSTANT_SIZEOF:
    case IR_CONSTANT_ALIGNOF:
    case IR_CONSTANT_OFFSETOF:
        if (!is_int(verifier, type)) {
            fail(verifier, "sizeof/alignof/offsetof give an integer, not %s",
                 type_name(verifier, type));
        } else if (constant->kind == IR_CONSTANT_OFFSETOF) {
            if (!is_aggregate(verifier, constant->type))
                fail(verifier, "offsetof needs a struct or union, not %s",
                     type_name(verifier, constant->type));
            else if (constant->index >= verifier->module->types.data[constant->type].field_count)
                fail(verifier, "%s has no field %u", type_name(verifier, constant->type),
                     (unsigned)constant->index);
        }
        break;
    default:
        if (type != IR_PTR)
            fail(verifier, "string constant has type ptr, not %s", type_name(verifier, type));
        break;
    }
}

/* The operand must have type t. */
static void check_operand(Verifier *verifier, IrOperand operand, IrType type) {
    if (verifier->failed) return;
    if (ir_is_constant(operand)) {
        check_constant(verifier, type, ir_constant(verifier->module, operand));
    } else if (verifier->function->locals.data[operand].type != type) {
        fail(verifier, "%%%s has type %s, but %s is expected", local_name(verifier, operand),
             type_name(verifier, verifier->function->locals.data[operand].type),
             type_name(verifier, type));
    }
}

/* ---------------- data ---------------- */

static void check_initializer(Verifier *verifier, IrType type, const IrInitializer *initializer) {
    const IrTypeInfo *type_info = &verifier->module->types.data[type];
    uint32_t index;
    if (verifier->failed) return;
    verifier->line = initializer->line;
    switch (initializer->kind) {
    case IR_INITIALIZER_ZERO: break;
    case IR_INITIALIZER_STRING:
        if (type_info->kind != IR_KIND_ARRAY || type_info->element != IR_I8)
            fail(verifier,
                 "a \"...\" initializer needs [N x i8], not %s (use c\"...\" for a pointer)",
                 type_name(verifier, type));
        else if (type_info->count != initializer->length)
            fail(verifier, "string has %u bytes, but the type is %s", (unsigned)initializer->length,
                 type_name(verifier, type));
        break;
    case IR_INITIALIZER_ARRAY:
        if (type_info->kind != IR_KIND_ARRAY)
            fail(verifier, "[...] initializer used for %s", type_name(verifier, type));
        else if (type_info->count != initializer->items.length)
            fail(verifier, "%u elements given for %s", (unsigned)initializer->items.length,
                 type_name(verifier, type));
        else
            for (index = 0; index < initializer->items.length; index++)
                check_initializer(verifier, type_info->element, &initializer->items.data[index]);
        break;
    case IR_INITIALIZER_STRUCT:
        if (type_info->kind == IR_KIND_UNION)
            fail(verifier, "a union initializer is written as { field: value }");
        else if (type_info->kind != IR_KIND_STRUCT)
            fail(verifier, "{...} initializer used for %s", type_name(verifier, type));
        else if (type_info->field_count != initializer->items.length)
            fail(verifier, "%u values given for %s with %u fields",
                 (unsigned)initializer->items.length, type_name(verifier, type),
                 (unsigned)type_info->field_count);
        else
            for (index = 0; index < initializer->items.length; index++)
                check_initializer(verifier, type_info->fields[index],
                                  &initializer->items.data[index]);
        break;
    case IR_INITIALIZER_UNION:
        if (type_info->kind != IR_KIND_UNION)
            fail(verifier, "{ field: value } needs a union, not %s", type_name(verifier, type));
        else if (initializer->field >= type_info->field_count)
            fail(verifier, "%s has no field %u", type_name(verifier, type),
                 (unsigned)initializer->field);
        else
            check_initializer(verifier, type_info->fields[initializer->field],
                              &initializer->items.data[0]);
        break;
    default: {
        const IrConstant *constant = ir_constant(verifier->module, initializer->value);
        if (type == IR_STR && constant->kind == IR_CONSTANT_STR) break;
        if (!is_scalar(verifier, type))
            fail(verifier, "a single value cannot initialize %s", type_name(verifier, type));
        else
            check_constant(verifier, type, constant);
        break;
    }
    }
}

static void check_data(Verifier *verifier, const IrSymbol *symbol) {
    if (symbol->initializer) check_initializer(verifier, symbol->type, symbol->initializer);
}

/* ---------------- function declaration ---------------- */

static void check_extension(Verifier *verifier, int extension, IrType type) {
    if (extension != IR_EXTENSION_NONE &&
        !(verifier->module->types.data[type].kind == IR_KIND_INT &&
          verifier->module->types.data[type].bits < 32))
        fail(verifier, "sext/zext are only for integers narrower than 32 bits, not %s",
             type_name(verifier, type));
}

static bool passable(const Verifier *verifier, IrType type) {
    return is_scalar(verifier, type) || is_aggregate(verifier, type);
}

static void check_signature(Verifier *verifier, const IrSymbol *symbol) {
    const IrFunction *function = symbol->function;
    uint32_t index;

    if (function->return_type != IR_VOID && !passable(verifier, function->return_type))
        fail(verifier, "a function cannot return %s by value",
             type_name(verifier, function->return_type));
    check_extension(verifier, function->return_extension, function->return_type);
    for (index = 0; index < function->parameters.length; index++) {
        if (!passable(verifier, function->parameters.data[index].type))
            fail(verifier, "a parameter cannot have type %s",
                 type_name(verifier, function->parameters.data[index].type));
        check_extension(verifier, function->parameters.data[index].extension,
                        function->parameters.data[index].type);
    }
    if (function->calling_convention == IR_CONVENTION_FAST) {
        if (symbol->flags & (IR_SYMBOL_EXPORT | IR_SYMBOL_EXTERN | IR_SYMBOL_DLLEXPORT))
            fail(verifier, "cc(fast) is internal: it cannot be export, extern or dllexport");
        if (function->flags & IR_FUNCTION_VARIADIC) fail(verifier, "cc(fast) cannot be variadic");
    }
    if ((function->flags & IR_FUNCTION_INLINE) && (function->flags & IR_FUNCTION_NOINLINE))
        fail(verifier, "a function cannot be both inline and noinline");
    if ((function->flags & IR_FUNCTION_NORETURN) && function->return_type != IR_VOID)
        fail(verifier, "a noreturn function cannot have a result");
    if (function->flags & IR_FUNCTION_NAKED) {
        if (symbol->flags & IR_SYMBOL_EXTERN || function->flags & (IR_FUNCTION_INLINE | IR_FUNCTION_ENV) ||
            function->calling_convention == IR_CONVENTION_FAST)
            fail(verifier, "naked needs a fixed ABI and cannot use extern, inline or env");
        const IrBlock *body = function->blocks.data;
        if (function->blocks.length != 1 || body->instructions.length != 2 ||
            body->instructions.data[0].opcode != IR_OP_ASM ||
            body->instructions.data[1].opcode != IR_OP_UNREACHABLE)
            fail(verifier, "naked needs one asm followed by unreachable");
    }
}

/* ---------------- types of local values ---------------- */

/* Result type of an instruction; IR_VOID if it has none. */
static IrType result_type(const Verifier *verifier, const IrInstruction *instruction) {
    switch (ir_opcodes[instruction->opcode].result_kind) {
    case 'T':
        return (instruction->opcode == IR_OP_CALL || instruction->opcode == IR_OP_VAARG) &&
                       is_aggregate(verifier, instruction->type)
                   ? IR_PTR
                   : instruction->type;
    case '1': return IR_I1;
    case 'p': return IR_PTR;
    case 't': return instruction->extra;
    default: return IR_VOID;
    }
}

static void define_local(Verifier *verifier, IrFunction *function, IrOperand operand, IrType type) {
    IrLocal *local = &function->locals.data[operand];
    if (local->type != IR_VOID && local->type != type)
        fail(verifier, "%%%s is %s here, but it was %s before", local->name,
             type_name(verifier, type), type_name(verifier, local->type));
    local->type = type;
}

/* A name gets its type where it is assigned. */
static void infer_types(Verifier *verifier, IrFunction *function) {
    uint32_t *definitions =
        arena_alloc(&verifier->scratch, (size_t)function->locals.length * sizeof *definitions);
    uint8_t *is_phi = arena_alloc(&verifier->scratch, function->locals.length);
    uint32_t index, instruction_index;

    for (index = 1; index < function->locals.length; index++)
        function->locals.data[index].type = IR_VOID;
    verifier->line = verifier->symbol->line;
    if (function->environment) {
        define_local(verifier, function, function->environment, IR_PTR);
        definitions[function->environment]++;
    }
    for (index = 0; index < function->parameters.length; index++) {
        IrOperand operand = function->parameters.data[index].local;
        IrType type = function->parameters.data[index].type;
        if (!operand) continue;
        define_local(verifier, function, operand, is_aggregate(verifier, type) ? IR_PTR : type);
        definitions[operand]++;
    }
    for (index = 0; index < function->blocks.length; index++)
        for (instruction_index = 0;
             instruction_index < function->blocks.data[index].instructions.length;
             instruction_index++) {
            const IrInstruction *instruction =
                &function->blocks.data[index].instructions.data[instruction_index];
            IrType type = result_type(verifier, instruction);
            if (!instruction->result) continue;
            verifier->line = instruction->line;
            if (type == IR_VOID) {
                fail(verifier, "%%%s gets a value from '%s' that returns nothing",
                     local_name(verifier, instruction->result),
                     ir_opcodes[instruction->opcode].name);
                return;
            }
            define_local(verifier, function, instruction->result, type);
            definitions[instruction->result]++;
            if (instruction->opcode == IR_OP_PHI) is_phi[instruction->result] = 1;
            if (is_phi[instruction->result] && definitions[instruction->result] > 1)
                fail(verifier, "%%%s is set by phi, so it can be assigned only once",
                     local_name(verifier, instruction->result));
        }
    for (index = 1; index < function->locals.length; index++)
        if (function->locals.data[index].type == IR_VOID) {
            verifier->line = function->locals.data[index].line;
            fail(verifier, "%%%s is used but never assigned", function->locals.data[index].name);
            return;
        }
}

/* ---------------- block graph ---------------- */

/* marks[b]: 2*s means b precedes the current phi, 2*s+1 means already listed. */
static void check_phi(Verifier *verifier, const IrInstruction *instruction, uint32_t block,
                      const IrPredecessors *predecessors, uint64_t *mark, uint64_t stamp) {
    const IrFunction *function = verifier->function;
    uint32_t index, listed = 0, total = predecessors->first[block + 1] - predecessors->first[block];

    for (index = predecessors->first[block]; index < predecessors->first[block + 1]; index++)
        mark[predecessors->list[index]] = 2 * stamp;
    for (index = 0; index < instruction->count; index++) {
        const IrIncoming *incoming = &function->incoming.data[instruction->extra + index];
        if (mark[incoming->block] == 2 * stamp + 1) {
            fail(verifier, "phi lists @%s twice", function->blocks.data[incoming->block].name);
            return;
        }
        if (mark[incoming->block] != 2 * stamp) {
            fail(verifier, "phi lists @%s, which does not jump here",
                 function->blocks.data[incoming->block].name);
            return;
        }
        mark[incoming->block] = 2 * stamp + 1;
        listed++;
        check_operand(verifier, incoming->value, instruction->type);
    }
    if (listed != total)
        fail(verifier, "phi must list every block that jumps to @%s",
             function->blocks.data[block].name);
}

/* ---------------- switch ---------------- */

typedef struct {
    Int128 low, high;
} Segment;

static int segment_order(const void *left, const void *right) {
    return int128_compare(((const Segment *)left)->low, ((const Segment *)right)->low);
}

static void check_switch(Verifier *verifier, const IrInstruction *instruction) {
    const IrFunction *function = verifier->function;
    Segment *segments;
    uint32_t index, segment_count = 0, width = int_width(verifier, instruction->type);

    if (width > 128) {
        fail(verifier, "switch on integers wider than 128 bits is not supported");
        return;
    }
    segments =
        arena_alloc(&verifier->scratch, 2 * (size_t)instruction->count * sizeof *segments + 1);
    for (index = 0; index < instruction->count; index++) {
        const IrCase *switch_case = &function->cases.data[instruction->extra + index];
        Int128 low, high, zero = {0, 0}, maximum = {~(uint64_t)0, ~(uint64_t)0};
        if (!int128_fits(switch_case->low, switch_case->low_negative != 0, width) ||
            !int128_fits(switch_case->high, switch_case->high_negative != 0, width)) {
            fail(verifier, "switch case does not fit in %s",
                 type_name(verifier, instruction->type));
            return;
        }
        low = int128_truncate(switch_case->low, width);
        high = int128_truncate(switch_case->high, width);
        if (int128_compare(low, high) <= 0) {
            segments[segment_count].low = low;
            segments[segment_count++].high = high;
        } else { /* the range wraps around */
            segments[segment_count].low = low;
            segments[segment_count++].high = int128_truncate(maximum, width);
            segments[segment_count].low = zero;
            segments[segment_count++].high = high;
        }
    }
    qsort(segments, segment_count, sizeof *segments, segment_order);
    for (index = 1; index < segment_count; index++)
        if (int128_compare(segments[index].low, segments[index - 1].high) <= 0) {
            fail(verifier, "switch cases overlap");
            return;
        }
}

/* ---------------- calls ---------------- */

static const char *extension_name(int extension) {
    if (extension == IR_EXTENSION_SEXT) return " sext";
    return extension == IR_EXTENSION_ZEXT ? " zext" : "";
}

static void check_direct_call(Verifier *verifier, const IrInstruction *instruction,
                              const IrSymbol *symbol) {
    const IrFunction *function = verifier->function;
    const IrFunction *callee = symbol->function;
    bool variadic = (instruction->flags & IR_FLAG_VARIADIC) != 0;
    uint32_t fixed = variadic ? instruction->third : instruction->count;
    uint32_t index;

    if (instruction->type != callee->return_type ||
        ir_call_attribute(instruction) != callee->return_extension)
        fail(verifier, "call of $%s: the result type differs from its declaration", symbol->name);
    if (instruction->mode != callee->calling_convention)
        fail(verifier, "call of $%s: the calling convention differs", symbol->name);
    if (variadic != ((callee->flags & IR_FUNCTION_VARIADIC) != 0))
        fail(verifier,
             variadic ? "$%s is not variadic" : "$%s is variadic: put '...' before extra arguments",
             symbol->name);
    if (fixed != callee->parameters.length)
        fail(verifier, "$%s takes %u arguments%s, %u given", symbol->name,
             (unsigned)callee->parameters.length, variadic ? " before '...'" : "", (unsigned)fixed);
    if ((callee->flags & IR_FUNCTION_ENV) && !instruction->second)
        fail(verifier, "$%s needs an 'env' argument", symbol->name);
    if (verifier->failed) return;
    for (index = 0; index < callee->parameters.length; index++) {
        const IrArgument *argument = &function->arguments.data[instruction->extra + index];
        const IrParameter *parameter = &callee->parameters.data[index];
        if (argument->type != parameter->type || argument->extension != parameter->extension ||
            argument->valist != parameter->valist) {
            fail(verifier, "call of $%s: argument %u is %s%s, the parameter is %s%s", symbol->name,
                 (unsigned)index + 1,
                 argument->valist ? "valist" : type_name(verifier, argument->type),
                 extension_name(argument->extension),
                 parameter->valist ? "valist" : type_name(verifier, parameter->type),
                 extension_name(parameter->extension));
            return;
        }
    }
}

static void check_call(Verifier *verifier, const IrInstruction *instruction) {
    const IrFunction *function = verifier->function;
    const IrSymbol *symbol;
    uint32_t index;

    if (instruction->type != IR_VOID && !passable(verifier, instruction->type))
        fail(verifier, "a call cannot return %s by value", type_name(verifier, instruction->type));
    check_extension(verifier, ir_call_attribute(instruction), instruction->type);
    if (instruction->second) check_operand(verifier, instruction->second, IR_PTR);
    for (index = 0; index < instruction->count && !verifier->failed; index++) {
        const IrArgument *argument = &function->arguments.data[instruction->extra + index];
        if (!passable(verifier, argument->type)) {
            fail(verifier, "an argument cannot have type %s", type_name(verifier, argument->type));
            return;
        }
        check_extension(verifier, argument->extension, argument->type);
        check_operand(verifier, argument->value,
                      is_aggregate(verifier, argument->type) ? IR_PTR : argument->type);
        if ((instruction->flags & IR_FLAG_VARIADIC) && index >= instruction->third &&
            !argument->valist) {
            const IrTypeInfo *type_info = &verifier->module->types.data[argument->type];
            if (argument->type == IR_F32 ||
                (type_info->kind == IR_KIND_INT && type_info->bits < 32))
                fail(verifier, "widen %s to %s before passing it after '...'",
                     type_name(verifier, argument->type), argument->type == IR_F32 ? "f64" : "i32");
        }
    }
    if (verifier->failed) return;
    symbol = ir_symbol_operand(verifier->module, instruction->first);
    if (!symbol)
        check_operand(verifier, instruction->first, IR_PTR);
    else if (symbol->kind != IR_SYMBOL_FUNCTION)
        fail(verifier, "$%s is data, not a function", symbol->name);
    else
        check_direct_call(verifier, instruction, symbol);
}

/* ---------------- asm ---------------- */

static void check_asm(Verifier *verifier, const IrInstruction *instruction) {
    const IrAsm *inline_asm = &verifier->function->inline_asms.data[instruction->extra];
    uint32_t index, end;

    if (verifier->function->flags & IR_FUNCTION_NAKED) {
        if (instruction->type != IR_VOID || inline_asm->output || inline_asm->inputs.length ||
            inline_asm->clobbers.length || !inline_asm->length ||
            memchr(inline_asm->text, 0, inline_asm->length))
            fail(verifier, "naked asm needs literal text without operands or clobbers");
        return;
    }

    if (instruction->type != IR_VOID && !is_scalar(verifier, instruction->type))
        fail(verifier, "asm cannot produce %s", type_name(verifier, instruction->type));
    if ((inline_asm->output != NULL) != (instruction->type != IR_VOID))
        fail(verifier, inline_asm->output ? "asm has out(...), so write a type: %%x = asm i64 ..."
                                          : "asm with a result type needs out(...)");
    for (index = 0; index < inline_asm->inputs.length; index++) {
        if (!is_scalar(verifier, inline_asm->inputs.data[index].type))
            fail(verifier, "asm input cannot have type %s",
                 type_name(verifier, inline_asm->inputs.data[index].type));
        check_operand(verifier, inline_asm->inputs.data[index].value,
                      inline_asm->inputs.data[index].type);
    }
    /* substitutions: {0}, {out}; literal braces are {{ and }} */
    for (index = 0; index < inline_asm->length && !verifier->failed; index++) {
        char character = inline_asm->text[index];
        if (!character) fail(verifier, "asm text contains a zero byte");
        if (character != '{' && character != '}') continue;
        if (index + 1 < inline_asm->length && inline_asm->text[index + 1] == character) {
            index++;
            continue;
        }
        if (character == '{' && inline_asm->length - index >= 5 &&
            memcmp(inline_asm->text + index, "{out}", 5) == 0) {
            if (!inline_asm->output) fail(verifier, "asm uses {out} but has no out(...)");
            index += 4;
            continue;
        }
        if (character == '{') {
            uint32_t number = 0;
            for (end = index + 1; end < inline_asm->length && inline_asm->text[end] >= '0' &&
                                  inline_asm->text[end] <= '9' && number < 100000;
                 end++)
                number = number * 10 + (uint32_t)(inline_asm->text[end] - '0');
            if (end > index + 1 && end < inline_asm->length && inline_asm->text[end] == '}') {
                if (number >= inline_asm->inputs.length)
                    fail(verifier, "asm uses {%u} but has %u inputs", (unsigned)number,
                         (unsigned)inline_asm->inputs.length);
                index = end;
                continue;
            }
        }
        fail(verifier, "bad '%c' in asm text (write %c%c for a literal brace)", character,
             character, character);
    }
}

/* ---------------- instructions ---------------- */

static void check_class(Verifier *verifier, char type_class, IrType type) {
    if (type_class == 'i' && !is_int(verifier, type))
        fail(verifier, "an integer type is expected, not %s", type_name(verifier, type));
    if (type_class == 'n' && !is_int(verifier, type) && type != IR_PTR)
        fail(verifier, "an integer or ptr is expected, not %s", type_name(verifier, type));
    if (type_class == 'f' && !ir_type_is_float(type))
        fail(verifier, "f32 or f64 is expected, not %s", type_name(verifier, type));
    if (type_class == 'x' && !is_scalar(verifier, type))
        fail(verifier, "a scalar type is expected, not %s (copy aggregates with memcpy)",
             type_name(verifier, type));
}

static void check_cast(Verifier *verifier, const IrInstruction *instruction) {
    IrType from = instruction->type, to = instruction->extra;
    bool size_dep =
        from == IR_ISIZE || to == IR_ISIZE; /* the width of isize depends on the platform */
    bool ints = is_int(verifier, from) && is_int(verifier, to) && from != to;
    bool is_valid = false;

    switch (instruction->opcode) {
    case IR_OP_ZEXT:
    case IR_OP_SEXT:
        is_valid = ints && (size_dep || int_width(verifier, to) > int_width(verifier, from));
        break;
    case IR_OP_TRUNC:
        is_valid = ints && (size_dep || int_width(verifier, to) < int_width(verifier, from));
        break;
    case IR_OP_FPEXT: is_valid = from == IR_F32 && to == IR_F64; break;
    case IR_OP_FPTRUNC: is_valid = from == IR_F64 && to == IR_F32; break;
    case IR_OP_FPTOSI:
    case IR_OP_FPTOUI: is_valid = ir_type_is_float(from) && is_int(verifier, to); break;
    case IR_OP_SITOFP:
    case IR_OP_UITOFP: is_valid = is_int(verifier, from) && ir_type_is_float(to); break;
    case IR_OP_PTRTOINT: is_valid = from == IR_PTR && is_int(verifier, to); break;
    case IR_OP_INTTOPTR: is_valid = is_int(verifier, from) && to == IR_PTR; break;
    case IR_OP_BITCAST: {
        IrType int_type = ir_type_is_float(from) ? to : from;
        IrType float_type = ir_type_is_float(from) ? from : to;
        is_valid =
            ir_type_is_float(float_type) &&
            verifier->module->types.data[int_type].kind == IR_KIND_INT &&
            verifier->module->types.data[int_type].bits == (float_type == IR_F32 ? 32u : 64u);
        break;
    }
    default: break;
    }
    if (!is_valid)
        fail(verifier, "cannot %s %s to %s", ir_opcodes[instruction->opcode].name,
             type_name(verifier, from), type_name(verifier, to));
}

static void check_atomic(Verifier *verifier, const IrInstruction *instruction) {
    if (instruction->mode >= IR_ORDER_COUNT) {
        fail(verifier, "invalid memory order for %s", ir_opcodes[instruction->opcode].name);
        return;
    }
    if (instruction->opcode == IR_OP_FENCE) {
        if (instruction->mode == IR_ORDER_RELAXED) fail(verifier, "fence cannot be relaxed");
        return;
    }

    IrType type = instruction->type;
    uint32_t width = is_int(verifier, type) ? int_width(verifier, type) : 0;
    bool is_read_modify_write =
        instruction->opcode >= IR_OP_ATOMIC_ADD && instruction->opcode <= IR_OP_ATOMIC_XOR;
    bool bad_load = instruction->opcode == IR_OP_ATOMIC_LOAD &&
                    (instruction->mode == IR_ORDER_RELEASE || instruction->mode == IR_ORDER_ACQREL);
    bool bad_store =
        instruction->opcode == IR_OP_ATOMIC_STORE &&
        (instruction->mode == IR_ORDER_ACQUIRE || instruction->mode == IR_ORDER_ACQREL);

    if (!(type == IR_PTR && !is_read_modify_write) && width != 8 && width != 16 && width != 32 &&
        width != 64)
        fail(verifier, "atomic operations do not support %s", type_name(verifier, type));
    if (bad_load || bad_store)
        fail(verifier, "%s cannot be %s", ir_opcodes[instruction->opcode].name,
             ir_order_names[instruction->mode]);
}

/* Rules the instruction table cannot express. */
static void check_special(Verifier *verifier, const IrInstruction *instruction) {
    const IrFunction *function = verifier->function;
    IrType type = instruction->type;

    switch (instruction->opcode) {
    case IR_OP_BSWAP:
        if (int_width(verifier, type) % 16)
            fail(verifier, "bswap needs a width that is a multiple of 16");
        break;
    case IR_OP_FIELDPTR:
        if (!is_aggregate(verifier, type))
            fail(verifier, "fieldptr needs a struct or union, not %s", type_name(verifier, type));
        else if (instruction->extra >= verifier->module->types.data[type].field_count)
            fail(verifier, "%s has no field %u", type_name(verifier, type),
                 (unsigned)instruction->extra);
        break;
    case IR_OP_TLSADDR: {
        const IrConstant *constant = ir_is_constant(instruction->first)
                                         ? ir_constant(verifier->module, instruction->first)
                                         : NULL;
        if (!constant || constant->kind != IR_CONSTANT_SYMBOL ||
            !(verifier->module->symbols.data[constant->index].flags & IR_SYMBOL_TLS))
            fail(verifier, "tlsaddr needs a thread-local symbol (data tls)");
        break;
    }
    case IR_OP_VASTART:
        if (!(function->flags & IR_FUNCTION_VARIADIC))
            fail(verifier, "vastart is only allowed in a variadic function");
        break;
    case IR_OP_VAARG:
        if (type == IR_F32 || (verifier->module->types.data[type].kind == IR_KIND_INT &&
                               verifier->module->types.data[type].bits < 32))
            fail(verifier, "variadic arguments are at least i32 or f64, not %s",
                 type_name(verifier, type));
        break;
    case IR_OP_ATOMIC_LOAD:
    case IR_OP_ATOMIC_STORE:
    case IR_OP_ATOMIC_ADD:
    case IR_OP_ATOMIC_SUB:
    case IR_OP_ATOMIC_AND:
    case IR_OP_ATOMIC_OR:
    case IR_OP_ATOMIC_XOR:
    case IR_OP_ATOMIC_XCHG:
    case IR_OP_CMPXCHG:
    case IR_OP_FENCE: check_atomic(verifier, instruction); break;
    case IR_OP_CALL: check_call(verifier, instruction); break;
    case IR_OP_ASM: check_asm(verifier, instruction); break;
    case IR_OP_SWITCH: check_switch(verifier, instruction); break;
    case IR_OP_RET:
        if (function->flags & IR_FUNCTION_NORETURN)
            fail(verifier, "a noreturn function cannot use ret");
        else if (function->return_type == IR_VOID && instruction->first)
            fail(verifier, "this function returns nothing");
        else if (function->return_type != IR_VOID && !instruction->first)
            fail(verifier, "ret needs a value of type %s",
                 type_name(verifier, function->return_type));
        else if (instruction->first)
            check_operand(verifier, instruction->first,
                          is_aggregate(verifier, function->return_type) ? IR_PTR
                                                                        : function->return_type);
        break;
    default:
        if (ir_opcodes[instruction->opcode].result_kind == 't') check_cast(verifier, instruction);
        break;
    }
}

static void check_instruction(Verifier *verifier, const IrInstruction *instruction) {
    const IrOpcodeInfo *opcode_info = &ir_opcodes[instruction->opcode];
    IrOperand operands[3];
    int index;

    operands[0] = instruction->first;
    operands[1] = instruction->second;
    operands[2] = instruction->third;
    check_class(verifier, opcode_info->type_class, instruction->type);
    for (index = 0; opcode_info->operand_types[index] && !verifier->failed; index++) {
        IrType type = instruction->type;
        if (!operands[index]) continue;
        if (opcode_info->operand_types[index] == 'p') type = IR_PTR;
        if (opcode_info->operand_types[index] == 's') type = IR_ISIZE;
        if (opcode_info->operand_types[index] == '1') type = IR_I1;
        if (opcode_info->operand_types[index] == '8') type = IR_I8;
        check_operand(verifier, operands[index], type);
    }
    if (!verifier->failed) check_special(verifier, instruction);
}

/* ---------------- function ---------------- */

static void check_body(Verifier *verifier, IrFunction *function) {
    IrPredecessors predecessors = {0};
    uint64_t *marks = NULL;
    uint64_t stamp = 0;
    uint32_t block_index, instruction_index;

    verifier->line = verifier->symbol->line;
    if (!function->blocks.length) {
        fail(verifier, "function $%s has no blocks", verifier->symbol->name);
        return;
    }
    for (block_index = 0; block_index < function->blocks.length; block_index++) {
        const IrBlock *block = &function->blocks.data[block_index];
        const IrInstruction *last = block->instructions.length
                                        ? &block->instructions.data[block->instructions.length - 1]
                                        : NULL;
        if (!last || !ir_is_terminator(last->opcode)) {
            verifier->line = last ? last->line : block->line;
            fail(verifier, "block @%s must end with jmp, br, switch, ret, trap or unreachable",
                 block->name);
            return;
        }
    }
    infer_types(verifier, function);
    if (verifier->failed) return;

    for (block_index = 0; block_index < function->blocks.length && !verifier->failed;
         block_index++) {
        bool in_header = true; /* phi instructions only at the start of a block */
        for (instruction_index = 0;
             instruction_index < function->blocks.data[block_index].instructions.length &&
             !verifier->failed;
             instruction_index++) {
            const IrInstruction *instruction =
                &function->blocks.data[block_index].instructions.data[instruction_index];
            verifier->line = instruction->line;
            if (instruction->opcode != IR_OP_PHI) {
                in_header = false;
                check_instruction(verifier, instruction);
            } else if (!in_header) {
                fail(verifier, "phi must be at the start of a block");
            } else if (block_index == 0) {
                fail(verifier, "the entry block cannot have phi");
            } else {
                if (!marks) {
                    uint32_t count = function->blocks.length;
                    predecessors = ir_predecessors(&verifier->scratch, function, NULL, count);
                    marks = arena_alloc(&verifier->scratch, (size_t)count * sizeof *marks);
                }
                check_class(verifier, 'x', instruction->type);
                check_phi(verifier, instruction, block_index, &predecessors, marks, ++stamp);
            }
        }
    }
}

/* ---------------- module ---------------- */

static void check_symbol(Verifier *verifier, IrSymbol *symbol) {
    bool is_extern = (symbol->flags & IR_SYMBOL_EXTERN) != 0;

    verifier->symbol = symbol;
    verifier->line = symbol->line;
    if (is_extern && (symbol->flags & IR_SYMBOL_DLLEXPORT))
        fail(verifier, "extern $%s cannot be dllexport", symbol->name);
    if (is_extern && symbol->section)
        fail(verifier, "extern $%s cannot have a section", symbol->name);
    if ((symbol->flags & IR_SYMBOL_TLS) &&
        (symbol->flags & (IR_SYMBOL_DLLEXPORT | IR_SYMBOL_IMPORT)))
        fail(verifier, "thread-local $%s cannot be imported from or exported to a DLL",
             symbol->name);
    if (symbol->kind == IR_SYMBOL_DATA) {
        check_data(verifier, symbol);
    } else {
        verifier->function = symbol->function;
        check_signature(verifier, symbol);
        if (!is_extern && !verifier->failed) check_body(verifier, symbol->function);
        verifier->function = NULL;
    }
}

int ir_verify(IrModule *module, IrError *error) {
    Verifier verifier;
    uint32_t index;

    memset(&verifier, 0, sizeof verifier);
    memset(error, 0, sizeof *error);
    verifier.module = module;
    verifier.error = error;
    for (index = 0; index < module->symbols.length && !verifier.failed; index++)
        if (module->symbols.data[index].kind == IR_SYMBOL_UNKNOWN) {
            verifier.line = module->symbols.data[index].line;
            fail(&verifier, "$%s is not declared", module->symbols.data[index].name);
        }
    if (!verifier.failed) check_type_sizes(&verifier);
    for (index = 0; index < module->symbols.length && !verifier.failed; index++)
        check_symbol(&verifier, &module->symbols.data[index]);
    arena_free(&verifier.scratch);
    return !verifier.failed;
}
