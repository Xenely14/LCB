/* Parses IR text into an IrModule.
 *
 * Error handling: the first error is recorded, and from then on the lexer only
 * yields end of file. So parsing functions need not return a failure flag, but
 * every loop must stop at TOKEN_EOF. */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "lex.h"

#define MAX_DEPTH 64

typedef struct {
    Lexer lexer;
    Token token;
    IrModule *module;
    IrFunction *function;   /* the function whose body is being parsed */
    Arena scratch;          /* temporary name tables and block order */
    uint16_t first_opcode[256], next_opcode[IR_OP_COUNT]; /* index + 1 */
    Map locals;             /* name -> value index */
    Map labels;             /* name -> block index + 1 */
    VECTOR(uint32_t) order; /* block indices in the order of their labels */
    int depth;
} Parser;

/* ---------------- small helpers ---------------- */

static void advance(Parser *parser) { lexer_next(&parser->lexer, &parser->token); }

static void fail_with_arguments(Parser *parser, uint32_t line, uint32_t column, const char *format,
                                va_list arguments) {
    if (!parser->lexer.failed) {
        parser->lexer.error->line = line;
        parser->lexer.error->column = column;
        vsnprintf(parser->lexer.error->message, sizeof parser->lexer.error->message, format,
                  arguments);
        parser->lexer.failed = true;
    }
    parser->token.kind = TOKEN_EOF;
    parser->token.text = "";
    parser->token.length = 0;
}

/* An error at a given place, and an error at the current token. */
static void fail_at(Parser *parser, uint32_t line, uint32_t column, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    fail_with_arguments(parser, line, column, format, arguments);
    va_end(arguments);
}

static void fail(Parser *parser, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    fail_with_arguments(parser, parser->token.line, parser->token.column, format, arguments);
    va_end(arguments);
}

static const char *found(Parser *parser) {
    static const char *const names[] = {
        "end of file", "end of line", "a word",   "a value",  "a global", "a label",
        "a type name", "a number",    "a number", "a string", "a string", "a string",
        "'('",         "')'",         "'['",      "']'",      "'{'",      "'}'",
        "','",         "':'",         "'='",      "'+'",      "'..'",     "'...'"};
    return names[parser->token.kind];
}

static bool is_word(const Parser *parser, const char *word) {
    return parser->token.kind == TOKEN_IDENT && strcmp(parser->token.text, word) == 0;
}

static bool accept(Parser *parser, int kind) {
    if (parser->token.kind != kind) return false;
    advance(parser);
    return true;
}

static bool accept_word(Parser *parser, const char *word) {
    if (!is_word(parser, word)) return false;
    advance(parser);
    return true;
}

static void expect(Parser *parser, int kind, const char *what) {
    if (!accept(parser, kind)) fail(parser, "expected %s, found %s", what, found(parser));
}

static void comma(Parser *parser) { expect(parser, TOKEN_COMMA, "','"); }

static void skip_newlines(Parser *parser) {
    while (parser->token.kind == TOKEN_NEWLINE) advance(parser);
}

static void end_of_line(Parser *parser) {
    if (parser->token.kind == TOKEN_RBRACE || parser->token.kind == TOKEN_EOF) return;
    expect(parser, TOKEN_NEWLINE, "end of line");
}

static uint64_t parse_uint(Parser *parser, uint64_t maximum, const char *what) {
    uint64_t value = 0;
    if (parser->token.kind != TOKEN_INT || parser->token.negative || parser->token.value.high ||
        parser->token.value.low > maximum) {
        fail(parser, "expected %s", what);
        return 0;
    }
    value = parser->token.value.low;
    advance(parser);
    return value;
}

static uint32_t parse_align_value(Parser *parser) {
    uint32_t line = parser->token.line, column = parser->token.column;
    uint64_t value = parse_uint(parser, 1u << 30, "an alignment");
    if (value == 0 || (value & (value - 1)))
        fail_at(parser, line, column, "alignment must be a power of two");
    return (uint32_t)value;
}

static uint32_t parse_align(Parser *parser) {
    return accept_word(parser, "align") ? parse_align_value(parser) : 0;
}

static const char *parse_string(Parser *parser, uint32_t *length) {
    const char *text = "";
    uint32_t size = 0;
    if (parser->token.kind != TOKEN_STRING) {
        fail(parser, "expected a string");
    } else {
        size = parser->token.length;
        text = arena_strndup(&parser->module->arena, parser->token.text, size);
        advance(parser);
    }
    if (length) *length = size;
    return text;
}

static const char *parse_word(Parser *parser, const char *what) {
    const char *text = "";
    if (parser->token.kind != TOKEN_IDENT) {
        fail(parser, "expected %s, found %s", what, found(parser));
    } else {
        text = arena_strndup(&parser->module->arena, parser->token.text, parser->token.length);
        advance(parser);
    }
    return text;
}

/* ---------------- types ---------------- */

/* "i100" -> 100; 0 if this is not the name of an integer type. */
static uint32_t int_bits(const char *text) {
    uint32_t bits = 0;
    if (text[0] != 'i' || !text[1] || text[1] == '0') return 0;
    for (text++; *text; text++) {
        if (*text < '0' || *text > '9') return 0;
        bits = bits * 10 + (uint32_t)(*text - '0');
        if (bits > IR_MAX_INT_BITS) return IR_MAX_INT_BITS + 1;
    }
    return bits;
}

static bool is_type_start(const Parser *parser) {
    if (parser->token.kind == TOKEN_LBRACKET || parser->token.kind == TOKEN_TYPENAME) return true;
    if (parser->token.kind != TOKEN_IDENT) return false;
    return int_bits(parser->token.text) || is_word(parser, "isize") || is_word(parser, "usize") ||
           is_word(parser, "f32") || is_word(parser, "f64") || is_word(parser, "ptr");
}

static IrType parse_type(Parser *parser) {
    IrType type = IR_VOID;
    if (++parser->depth > MAX_DEPTH) fail(parser, "type is nested too deeply");
    if (parser->token.kind == TOKEN_IDENT) {
        uint32_t bits = int_bits(parser->token.text);
        if (bits > IR_MAX_INT_BITS)
            fail(parser, "integer type is wider than i65535");
        else if (bits)
            type = ir_int_type(parser->module, bits);
        else if (is_word(parser, "isize") || is_word(parser, "usize"))
            type = IR_ISIZE;
        else if (is_word(parser, "f32"))
            type = IR_F32;
        else if (is_word(parser, "f64"))
            type = IR_F64;
        else if (is_word(parser, "ptr"))
            type = IR_PTR;
        else
            fail(parser, "unknown type '%s'", parser->token.text);
        advance(parser);
    } else if (accept(parser, TOKEN_LBRACKET)) {
        uint64_t count = parse_uint(parser, (uint64_t)1 << 40, "an array length");
        IrType element;
        if (!accept_word(parser, "x")) fail(parser, "expected 'x' in array type, like [4 x i32]");
        element = parse_type(parser);
        expect(parser, TOKEN_RBRACKET, "']'");
        type = ir_array_type(parser->module, element, count);
    } else if (parser->token.kind == TOKEN_TYPENAME) {
        type = map_get(&parser->module->type_names, parser->token.text, parser->token.length);
        if (!type)
            fail(parser, "type :%s is not declared (declare types before use)", parser->token.text);
        advance(parser);
    } else {
        fail(parser, "expected a type, found %s", found(parser));
    }
    parser->depth--;
    return type;
}

/* type :Name = [packed] struct|union [align N] { ... }
 * type :Name = opaque { size N, align M } */
static void parse_typedef(Parser *parser) {
    IrTypeInfo type_info = {0};
    VECTOR(IrType) fields = {0};
    IrType type;

    advance(parser); /* type */
    if (parser->token.kind != TOKEN_TYPENAME) {
        fail(parser, "expected a type name like :Point");
        return;
    }
    if (map_get(&parser->module->type_names, parser->token.text, parser->token.length)) {
        fail(parser, "type :%s is already declared", parser->token.text);
        return;
    }
    type_info.name =
        arena_strndup(&parser->module->arena, parser->token.text, parser->token.length);
    advance(parser);
    expect(parser, TOKEN_EQUALS, "'='");

    type_info.packed = accept_word(parser, "packed");
    if (accept_word(parser, "struct"))
        type_info.kind = IR_KIND_STRUCT;
    else if (accept_word(parser, "union"))
        type_info.kind = IR_KIND_UNION;
    else if (!type_info.packed && accept_word(parser, "opaque"))
        type_info.kind = IR_KIND_OPAQUE;
    else
        fail(parser, "expected 'struct', 'union' or 'opaque'");

    if (type_info.kind == IR_KIND_OPAQUE) {
        expect(parser, TOKEN_LBRACE, "'{'");
        skip_newlines(parser);
        if (!accept_word(parser, "size")) fail(parser, "expected 'size'");
        type_info.size = parse_uint(parser, (uint64_t)1 << 40, "a size");
        skip_newlines(parser);
        comma(parser);
        skip_newlines(parser);
        if (!accept_word(parser, "align")) fail(parser, "expected 'align'");
        type_info.align = parse_align_value(parser);
        skip_newlines(parser);
    } else {
        type_info.align = parse_align(parser);
        expect(parser, TOKEN_LBRACE, "'{'");
        skip_newlines(parser);
        while (parser->token.kind != TOKEN_RBRACE && parser->token.kind != TOKEN_EOF) {
            IrType field = parse_type(parser);
            VECTOR_PUSH(&parser->module->arena, fields, field);
            skip_newlines(parser);
            if (!accept(parser, TOKEN_COMMA)) break;
            skip_newlines(parser);
        }
        if (!fields.length) fail(parser, "a struct or union needs at least one field");
        type_info.fields = fields.data;
        type_info.field_count = fields.length;
    }
    expect(parser, TOKEN_RBRACE, "'}'");
    if (parser->lexer.failed) return;

    type = ir_new_type(parser->module, &type_info);
    map_put(&parser->module->arena, &parser->module->type_names, type_info.name,
            strlen(type_info.name), type);
    ir_add_item(parser->module, true, type);
    end_of_line(parser);
}

/* ---------------- names and values ---------------- */

/* Declaration or definition of a symbol: the current token is its name. */
static uint32_t define_symbol(Parser *parser, int kind, uint8_t flags) {
    uint32_t index;
    if (parser->token.kind != TOKEN_GLOBAL) {
        fail(parser, "expected a name like $main, found %s", found(parser));
        return ir_build_find_symbol(parser->module, "", 0, parser->token.line);
    }
    if (ir_build_declare(parser->module, parser->token.text, parser->token.length, kind, flags,
                         parser->token.line, &index))
        fail(parser, "$%s is already declared", parser->token.text);
    else
        advance(parser);
    return index;
}

static IrOperand parse_local(Parser *parser, bool parameter) {
    IrFunction *function = parser->function;
    if (!function) {
        fail(parser, "local values are not allowed outside a function");
        return IR_NONE;
    }
    if (parser->token.kind != TOKEN_LOCAL) {
        fail(parser, "expected a local value like %%x, found %s", found(parser));
        return IR_NONE;
    }
    MapSlot *slot = map_insert(&parser->scratch, &parser->locals, parser->token.text, parser->token.length,
                               &parser->module->arena);
    if (!slot->value) {
        IrLocal local = {.name = slot->key, .line = parser->token.line};
        VECTOR_PUSH(&parser->module->arena, function->locals, local);
        slot->value = function->locals.length - 1;
    } else if (parameter) {
        fail(parser, "parameter %%%s is declared twice", slot->key);
    }
    advance(parser);
    return slot->value;
}

static IrOperand parse_value(Parser *parser) {
    IrConstant constant = {0};
    switch (parser->token.kind) {
    case TOKEN_LOCAL: return parse_local(parser, false);
    case TOKEN_GLOBAL:
        constant.kind = IR_CONSTANT_SYMBOL;
        constant.index = ir_build_find_symbol(parser->module, parser->token.text, parser->token.length,
                                              parser->token.line);
        advance(parser);
        break;
    case TOKEN_INT:
        constant.kind = IR_CONSTANT_INT;
        constant.value = parser->token.value;
        constant.negative = parser->token.negative;
        advance(parser);
        break;
    case TOKEN_FLOAT:
        constant.kind = IR_CONSTANT_FLOAT;
        constant.float_value = parser->token.float_value;
        advance(parser);
        break;
    case TOKEN_C_STRING:
    case TOKEN_STR_LITERAL:
        constant.kind =
            parser->token.kind == TOKEN_C_STRING ? IR_CONSTANT_C_STRING : IR_CONSTANT_STR;
        constant.length = parser->token.length;
        constant.text = arena_strndup(&parser->module->arena, parser->token.text, constant.length);
        advance(parser);
        break;
    case TOKEN_IDENT:
        if (is_word(parser, "true") || is_word(parser, "false")) {
            constant.kind = IR_CONSTANT_BOOL;
            constant.value.low = is_word(parser, "true");
            advance(parser);
        } else if (accept_word(parser, "null")) {
            constant.kind = IR_CONSTANT_NULL;
        } else if (is_word(parser, "inf") || is_word(parser, "nan")) {
            constant.kind = IR_CONSTANT_FLOAT;
            constant.float_value = is_word(parser, "inf") ? HUGE_VAL : fabs(NAN);
            advance(parser);
        } else if (accept_word(parser, "sizeof")) {
            constant.kind = IR_CONSTANT_SIZEOF;
            constant.type = parse_type(parser);
        } else if (accept_word(parser, "alignof")) {
            constant.kind = IR_CONSTANT_ALIGNOF;
            constant.type = parse_type(parser);
        } else if (accept_word(parser, "offsetof")) {
            constant.kind = IR_CONSTANT_OFFSETOF;
            constant.type = parse_type(parser);
            constant.index = (uint32_t)parse_uint(parser, 0xffffffu, "a field number");
        } else {
            fail(parser, "expected a value, found '%s'", parser->token.text);
            return IR_NONE;
        }
        break;
    default: fail(parser, "expected a value, found %s", found(parser)); return IR_NONE;
    }
    return ir_add_constant(parser->module, &constant);
}

/* ---------------- data ---------------- */

static const IrConstant *constant_of(const Parser *parser, IrOperand operand) {
    return ir_is_constant(operand) ? ir_constant(parser->module, operand) : NULL;
}

/* { N: value } initializes a union field; the number is already parsed into key. */
static void parse_union_initializer(Parser *parser, IrInitializer *initializer,
                                    const IrInitializer *key);

static IrInitializer parse_initializer(Parser *parser) {
    IrInitializer init = {0};
    init.line = parser->token.line;
    if (++parser->depth > MAX_DEPTH) fail(parser, "initializer is nested too deeply");

    if (parser->token.kind == TOKEN_STRING) {
        init.kind = IR_INITIALIZER_STRING;
        init.text = parse_string(parser, &init.length);
    } else if (accept_word(parser, "zero")) {
        init.kind = IR_INITIALIZER_ZERO;
    } else if (accept(parser, TOKEN_LBRACKET)) {
        init.kind = IR_INITIALIZER_ARRAY;
        while (parser->token.kind != TOKEN_RBRACKET && parser->token.kind != TOKEN_EOF) {
            IrInitializer item = parse_initializer(parser);
            VECTOR_PUSH(&parser->module->arena, init.items, item);
            skip_newlines(parser);
            if (!accept(parser, TOKEN_COMMA)) break;
            skip_newlines(parser);
        }
        expect(parser, TOKEN_RBRACKET, "']'");
    } else if (accept(parser, TOKEN_LBRACE)) {
        init.kind = IR_INITIALIZER_STRUCT;
        skip_newlines(parser);
        while (parser->token.kind != TOKEN_RBRACE && parser->token.kind != TOKEN_EOF) {
            IrInitializer item = parse_initializer(parser);
            skip_newlines(parser);
            if (!init.items.length && parser->token.kind == TOKEN_COLON) {
                parse_union_initializer(parser, &init, &item);
                break;
            }
            VECTOR_PUSH(&parser->module->arena, init.items, item);
            if (!accept(parser, TOKEN_COMMA)) break;
            skip_newlines(parser);
        }
        expect(parser, TOKEN_RBRACE, "'}'");
    } else {
        init.kind = IR_INITIALIZER_VALUE;
        init.value = parse_value(parser);
        if (accept(parser, TOKEN_PLUS)) {
            const IrConstant *constant = constant_of(parser, init.value);
            if (!constant || constant->kind != IR_CONSTANT_SYMBOL)
                fail(parser, "'+' is only allowed after a symbol");
            init.offset = parse_uint(parser, (uint64_t)1 << 40, "an offset");
        }
    }
    parser->depth--;
    return init;
}

static void parse_union_initializer(Parser *parser, IrInitializer *initializer,
                                    const IrInitializer *key) {
    const IrConstant *constant =
        key->kind == IR_INITIALIZER_VALUE ? constant_of(parser, key->value) : NULL;
    IrInitializer item;
    if (!constant || constant->kind != IR_CONSTANT_INT || constant->negative ||
        constant->value.high || constant->value.low > 0xffffffu)
        fail(parser, "expected a field number before ':'");
    else
        initializer->field = (uint32_t)constant->value.low;
    advance(parser); /* ':' */
    skip_newlines(parser);
    initializer->kind = IR_INITIALIZER_UNION;
    item = parse_initializer(parser);
    VECTOR_PUSH(&parser->module->arena, initializer->items, item);
    skip_newlines(parser);
}

/* data [tls] T $name = init [align N] [section "s"] [dllexport] */
static void parse_data(Parser *parser, uint8_t flags) {
    uint32_t symbol_index;
    IrType type;

    if (accept_word(parser, "const"))
        flags |= IR_SYMBOL_CONSTANT;
    else {
        advance(parser); /* data */
        if (accept_word(parser, "tls")) flags |= IR_SYMBOL_TLS;
    }
    type = parse_type(parser);
    symbol_index = define_symbol(parser, IR_SYMBOL_DATA, flags);
    parser->module->symbols.data[symbol_index].type = type;

    if (!(flags & IR_SYMBOL_EXTERN)) {
        IrInitializer *initializer = arena_alloc(&parser->module->arena, sizeof *initializer);
        expect(parser, TOKEN_EQUALS, "'='");
        *initializer = parse_initializer(parser);
        parser->module->symbols.data[symbol_index].initializer = initializer;
    } else if (parser->token.kind == TOKEN_EQUALS) {
        fail(parser, "extern data cannot have an initializer");
    }

    for (;;) {
        if (accept_word(parser, "align")) {
            uint32_t align = parse_align_value(parser);
            parser->module->symbols.data[symbol_index].align = align;
        } else if (accept_word(parser, "section")) {
            const char *section = parse_string(parser, NULL);
            parser->module->symbols.data[symbol_index].section = section;
        } else if (accept_word(parser, "dllexport")) {
            parser->module->symbols.data[symbol_index].flags |= IR_SYMBOL_DLLEXPORT;
        } else
            break;
    }
    end_of_line(parser);
}

/* ---------------- instructions ---------------- */

static uint32_t parse_block_reference(Parser *parser) {
    IrFunction *function = parser->function;
    if (parser->token.kind != TOKEN_LABEL) {
        fail(parser, "expected a label like @next, found %s", found(parser));
        return 0;
    }
    MapSlot *slot = map_insert(&parser->scratch, &parser->labels, parser->token.text, parser->token.length,
                               &parser->module->arena);
    if (!slot->value) {
        IrBlock block = {.name = slot->key, .line = parser->token.line};
        VECTOR_PUSH(&parser->module->arena, function->blocks, block);
        slot->value = function->blocks.length;
    }
    advance(parser);
    return slot->value - 1;
}

static uint8_t parse_calling_convention(Parser *parser) {
    uint8_t convention = IR_CONVENTION_C;
    int index;
    if (!accept_word(parser, "cc")) return convention;
    expect(parser, TOKEN_LPAREN, "'('");
    for (index = 0; index < IR_CONVENTION_COUNT; index++)
        if (is_word(parser, ir_convention_names[index])) break;
    if (index == IR_CONVENTION_COUNT)
        fail(parser, "unknown calling convention");
    else {
        convention = (uint8_t)index;
        advance(parser);
    }
    expect(parser, TOKEN_RPAREN, "')'");
    return convention;
}

static uint8_t parse_extension(Parser *parser) {
    if (accept_word(parser, "sext")) return IR_EXTENSION_SEXT;
    if (accept_word(parser, "zext")) return IR_EXTENSION_ZEXT;
    return IR_EXTENSION_NONE;
}

/* The type of a parameter or an argument: "T [sext|zext]" or "valist". */
static IrType parse_passed_type(Parser *parser, uint8_t *extension, bool *valist) {
    IrType type;
    if (accept_word(parser, "valist")) {
        *valist = true;
        return IR_PTR;
    }
    type = parse_type(parser);
    *extension = parse_extension(parser);
    return type;
}

static uint8_t parse_order(Parser *parser) {
    int index;
    for (index = 0; index < IR_ORDER_COUNT; index++)
        if (is_word(parser, ir_order_names[index])) {
            advance(parser);
            return (uint8_t)index;
        }
    fail(parser, "expected a memory order: relaxed, acquire, release, acqrel or seqcst");
    return 0;
}

static void parse_call(Parser *parser, IrInstruction *instruction) {
    IrFunction *function = parser->function;
    IrModule *module = parser->module;
    instruction->mode = parse_calling_convention(parser);
    if (parser->token.kind != TOKEN_GLOBAL && parser->token.kind != TOKEN_LOCAL &&
        !is_word(parser, "env")) {
        uint8_t extension;
        instruction->type = parse_type(parser);
        extension = parse_extension(parser);
        if (extension == IR_EXTENSION_SEXT) instruction->flags |= IR_FLAG_SEXT;
        if (extension == IR_EXTENSION_ZEXT) instruction->flags |= IR_FLAG_ZEXT;
    }
    if (accept_word(parser, "env")) instruction->second = parse_value(parser);
    if (parser->token.kind != TOKEN_GLOBAL && parser->token.kind != TOKEN_LOCAL)
        fail(parser, "expected a function to call, found %s", found(parser));
    instruction->first = parse_value(parser);
    expect(parser, TOKEN_LPAREN, "'('");
    instruction->extra = function->arguments.length;
    while (parser->token.kind != TOKEN_RPAREN && parser->token.kind != TOKEN_EOF) {
        if (parser->token.kind == TOKEN_ELLIPSIS) {
            if (instruction->flags & IR_FLAG_VARIADIC) fail(parser, "'...' appears twice");
            instruction->flags |= IR_FLAG_VARIADIC;
            instruction->third = function->arguments.length - instruction->extra;
            advance(parser);
        } else {
            IrArgument argument = {0};
            argument.type = parse_passed_type(parser, &argument.extension, &argument.valist);
            argument.value = parse_value(parser);
            VECTOR_PUSH(&module->arena, function->arguments, argument);
        }
        if (!accept(parser, TOKEN_COMMA)) break;
    }
    expect(parser, TOKEN_RPAREN, "')'");
    instruction->count = function->arguments.length - instruction->extra;
}

/* %r = asm T "template" [ out(reg), in(reg) T v, clobber(a, b) ] */
static void parse_asm(Parser *parser, IrInstruction *instruction) {
    IrFunction *function = parser->function;
    IrModule *module = parser->module;
    IrAsm inline_asm = {0};

    if (is_type_start(parser)) instruction->type = parse_type(parser);
    inline_asm.text = parse_string(parser, &inline_asm.length);
    expect(parser, TOKEN_LBRACKET, "'['");
    while (parser->token.kind != TOKEN_RBRACKET && parser->token.kind != TOKEN_EOF) {
        if (accept_word(parser, "out")) {
            if (inline_asm.output) fail(parser, "asm can have only one output");
            expect(parser, TOKEN_LPAREN, "'('");
            inline_asm.output = parse_word(parser, "a register");
            expect(parser, TOKEN_RPAREN, "')'");
        } else if (accept_word(parser, "in")) {
            IrAsmInput input = {0};
            expect(parser, TOKEN_LPAREN, "'('");
            input.reg = parse_word(parser, "a register");
            expect(parser, TOKEN_RPAREN, "')'");
            input.type = parse_type(parser);
            input.value = parse_value(parser);
            VECTOR_PUSH(&module->arena, inline_asm.inputs, input);
        } else if (accept_word(parser, "clobber")) {
            expect(parser, TOKEN_LPAREN, "'('");
            while (parser->token.kind != TOKEN_RPAREN && parser->token.kind != TOKEN_EOF) {
                const char *reg = parse_word(parser, "a register");
                VECTOR_PUSH(&module->arena, inline_asm.clobbers, reg);
                if (!accept(parser, TOKEN_COMMA)) break;
            }
            expect(parser, TOKEN_RPAREN, "')'");
        } else {
            fail(parser, "expected 'out', 'in' or 'clobber'");
        }
        if (!accept(parser, TOKEN_COMMA)) break;
    }
    expect(parser, TOKEN_RBRACKET, "']'");
    instruction->extra = function->inline_asms.length;
    VECTOR_PUSH(&module->arena, function->inline_asms, inline_asm);
}

static void parse_cases(Parser *parser, IrInstruction *instruction) {
    IrFunction *function = parser->function;
    expect(parser, TOKEN_LBRACKET, "'['");
    instruction->extra = function->cases.length;
    while (parser->token.kind != TOKEN_RBRACKET && parser->token.kind != TOKEN_EOF) {
        IrCase switch_case = {0};
        if (parser->token.kind != TOKEN_INT) {
            fail(parser, "expected a case number, found %s", found(parser));
            break;
        }
        switch_case.low = switch_case.high = parser->token.value;
        switch_case.low_negative = switch_case.high_negative = parser->token.negative;
        advance(parser);
        if (accept(parser, TOKEN_DOTDOT)) {
            if (parser->token.kind != TOKEN_INT) fail(parser, "expected the end of the range");
            switch_case.high = parser->token.value;
            switch_case.high_negative = parser->token.negative;
            advance(parser);
        }
        expect(parser, TOKEN_COLON, "':'");
        switch_case.block = parse_block_reference(parser);
        VECTOR_PUSH(&parser->module->arena, function->cases, switch_case);
        if (!accept(parser, TOKEN_COMMA)) break;
    }
    expect(parser, TOKEN_RBRACKET, "']'");
    instruction->count = function->cases.length - instruction->extra;
}

static void parse_incoming(Parser *parser, IrInstruction *instruction) {
    IrFunction *function = parser->function;
    instruction->extra = function->incoming.length;
    do {
        IrIncoming incoming;
        expect(parser, TOKEN_LBRACKET, "'['");
        incoming.block = parse_block_reference(parser);
        expect(parser, TOKEN_COLON, "':'");
        incoming.value = parse_value(parser);
        expect(parser, TOKEN_RBRACKET, "']'");
        VECTOR_PUSH(&parser->module->arena, function->incoming, incoming);
    } while (accept(parser, TOKEN_COMMA));
    instruction->count = function->incoming.length - instruction->extra;
}

static int parse_opcode(Parser *parser) {
    bool atomic = accept_word(parser, "atomic");
    if (parser->token.kind != TOKEN_IDENT) {
        if (atomic) fail(parser, "expected an atomic operation");
        else fail(parser, "expected an instruction, found %s", found(parser));
        return -1;
    }
    const char *name = parser->token.text;
    unsigned first = atomic ? 'a' : (unsigned char)name[0];
    for (int entry = parser->first_opcode[first]; entry; entry = parser->next_opcode[entry - 1]) {
        const char *word = ir_opcodes[entry - 1].name;
        if (atomic) {
            if (strncmp(word, "atomic ", sizeof "atomic " - 1)) continue;
            word += sizeof "atomic " - 1;
        }
        if (!strcmp(word, name)) {
            advance(parser);
            return entry - 1;
        }
    }
    fail(parser, "unknown instruction '%s%s'", atomic ? "atomic " : "", name);
    return -1;
}

/* Operands in the order given by the syntax string of the instruction table. */
static void parse_operands(Parser *parser, IrInstruction *instruction, const char *syntax) {
    for (; *syntax; syntax++) {
        switch (*syntax) {
        case 'T': instruction->type = parse_type(parser); break;
        case 'a': instruction->first = parse_value(parser); break;
        case 'b': instruction->second = parse_value(parser); break;
        case 'c': instruction->third = parse_value(parser); break;
        case ',': comma(parser); break;
        case '>':
            if (!accept_word(parser, "to")) fail(parser, "expected 'to', like: zext i8 %%x to i64");
            instruction->extra = parse_type(parser);
            break;
        case 'V':
            if (accept_word(parser, "volatile")) instruction->flags |= IR_FLAG_VOLATILE;
            break;
        case 'A': instruction->extra = parse_align(parser); break;
        case 'N':
            if (accept(parser, TOKEN_COMMA)) instruction->first = parse_value(parser);
            break;
        case 'F':
            instruction->extra = (uint32_t)parse_uint(parser, 0xffffffu, "a field number");
            break;
        case 'O': instruction->mode = parse_order(parser); break;
        case 'L': instruction->second = parse_block_reference(parser); break;
        case 'M': instruction->third = parse_block_reference(parser); break;
        case '?':
            if (parser->token.kind != TOKEN_NEWLINE && parser->token.kind != TOKEN_RBRACE &&
                parser->token.kind != TOKEN_EOF)
                instruction->first = parse_value(parser);
            break;
        case 'C': parse_call(parser, instruction); break;
        case 'S': parse_asm(parser, instruction); break;
        case 'W': parse_cases(parser, instruction); break;
        case 'P': parse_incoming(parser, instruction); break;
        default: break;
        }
    }
}

static void parse_instruction(Parser *parser, uint32_t block) {
    IrInstruction instruction = {0};
    const IrOpcodeInfo *opcode_info;
    uint32_t column = parser->token.column;
    int opcode;

    instruction.line = parser->token.line;
    if (parser->token.kind == TOKEN_LOCAL) {
        instruction.result = parse_local(parser, false);
        expect(parser, TOKEN_EQUALS, "'='");
    }
    opcode = parse_opcode(parser);
    if (opcode < 0) return;
    instruction.opcode = (uint16_t)opcode;
    opcode_info = &ir_opcodes[opcode];
    if (instruction.result && opcode_info->result_kind == '-')
        fail_at(parser, instruction.line, column, "'%s' produces no value", opcode_info->name);
    if (!instruction.result && opcode_info->result_kind != '-' && !ir_opcode_may_ignore_result(opcode))
        fail_at(parser, instruction.line, column, "'%s' needs a result: %%x = %s ...",
                opcode_info->name, opcode_info->name);

    parse_operands(parser, &instruction, opcode_info->syntax);
    if (!parser->lexer.failed)
        VECTOR_PUSH(&parser->module->arena, parser->function->blocks.data[block].instructions,
                    instruction);
}

/* ---------------- functions ---------------- */

/* Reorders blocks to follow the labels in the text and fixes all references. */
static void renumber_blocks(Parser *parser) {
    IrFunction *function = parser->function;
    uint32_t count = function->blocks.length, index;
    uint32_t ordered = 0;
    while (ordered < count && parser->order.data[ordered] == ordered) ordered++;
    if (ordered == count) return;
    uint32_t *new_index = arena_alloc(&parser->scratch, (size_t)count * sizeof *new_index);
    IrBlock *blocks = arena_alloc(&parser->module->arena, (size_t)count * sizeof *blocks);

    for (index = 0; index < parser->order.length; index++) {
        new_index[parser->order.data[index]] = index;
        blocks[index] = function->blocks.data[parser->order.data[index]];
    }
    function->blocks.data = blocks;
    function->blocks.capacity = count;
    ir_renumber_blocks(function, new_index);
}

/* A line "@name:" starts a block. */
static uint32_t parse_label(Parser *parser) {
    uint32_t line = parser->token.line, column = parser->token.column;
    uint32_t index = parse_block_reference(parser);
    IrBlock *block;
    if (parser->lexer.failed) return 0;
    block = &parser->function->blocks.data[index];
    if (block->defined) fail_at(parser, line, column, "label @%s is defined twice", block->name);
    block->defined = true;
    block->line = line;
    VECTOR_PUSH(&parser->scratch, parser->order, index);
    expect(parser, TOKEN_COLON, "':' after the label");
    return index;
}

static void parse_body(Parser *parser) {
    IrFunction *function = parser->function;
    bool have_block = false;
    uint32_t current = 0, index;

    expect(parser, TOKEN_LBRACE, "'{'");
    for (;;) {
        const IrBlock *block;
        skip_newlines(parser);
        if (accept(parser, TOKEN_RBRACE)) break;
        if (parser->token.kind == TOKEN_EOF) {
            fail(parser, "expected '}' at the end of the function");
            break;
        }
        if (parser->token.kind == TOKEN_LABEL) {
            current = parse_label(parser);
            have_block = true;
            continue;
        }
        if (!have_block) {
            fail(parser, "expected a label like '@entry:' before instructions");
            break;
        }
        block = &function->blocks.data[current];
        if (block->instructions.length &&
            ir_is_terminator(block->instructions.data[block->instructions.length - 1].opcode)) {
            fail(parser, "instruction after the end of block @%s (missing label?)", block->name);
            break;
        }
        parse_instruction(parser, current);
        end_of_line(parser);
    }
    if (parser->lexer.failed) return;
    for (index = 0; index < function->blocks.length; index++)
        if (!function->blocks.data[index].defined) {
            fail_at(parser, function->blocks.data[index].line, 0, "label @%s is not defined",
                    function->blocks.data[index].name);
            return;
        }
    renumber_blocks(parser);
}

static void parse_parameters(Parser *parser, bool is_extern) {
    IrFunction *function = parser->function;
    bool first = true;
    expect(parser, TOKEN_LPAREN, "'('");
    while (parser->token.kind != TOKEN_RPAREN && parser->token.kind != TOKEN_EOF) {
        if (accept(parser, TOKEN_ELLIPSIS)) {
            function->flags |= IR_FUNCTION_VARIADIC;
            break;
        }
        if (accept_word(parser, "env")) {
            if (!first) fail(parser, "'env' must be the first parameter");
            function->flags |= IR_FUNCTION_ENV;
            if (parser->token.kind == TOKEN_LOCAL)
                function->environment = parse_local(parser, true);
            else if (!is_extern)
                fail(parser, "expected a name after 'env'");
        } else {
            IrParameter parameter = {0};
            parameter.type = parse_passed_type(parser, &parameter.extension, &parameter.valist);
            if (parser->token.kind == TOKEN_LOCAL) {
                parameter.local = parse_local(parser, true);
            } else if (!is_extern) {
                fail(parser, "expected a parameter name, found %s", found(parser));
            }
            VECTOR_PUSH(&parser->module->arena, function->parameters, parameter);
        }
        first = false;
        if (!accept(parser, TOKEN_COMMA)) break;
    }
    expect(parser, TOKEN_RPAREN, "')'");
}

/* Reuse small tables. Never clear a large table for each subsequent tiny function. */
static void reset_names(Map *names) {
    if (names->capacity > MAP_INITIAL_CAPACITY && names->count < names->capacity / 8) *names = (Map){0};
    if (names->count) memset(names->slots, 0, names->capacity * sizeof *names->slots);
    names->count = 0;
}

/* fn [cc(x)] [T [sext|zext]] $name(parameters) [attributes] [{ body }] */
static void parse_function(Parser *parser, uint8_t flags) {
    IrFunction *function;
    IrType result = IR_VOID;
    uint8_t convention, extension = IR_EXTENSION_NONE;
    bool is_extern = (flags & IR_SYMBOL_EXTERN) != 0;
    uint32_t symbol_index;

    advance(parser); /* fn */
    convention = parse_calling_convention(parser);
    if (parser->token.kind != TOKEN_GLOBAL) {
        result = parse_type(parser);
        extension = parse_extension(parser);
    }
    symbol_index = define_symbol(parser, IR_SYMBOL_FUNCTION, flags);
    function = ir_build_function(parser->module, symbol_index);
    function->calling_convention = convention;
    function->return_type = result;
    function->return_extension = extension;
    parser->function = function;
    reset_names(&parser->locals);
    reset_names(&parser->labels);
    parser->order.length = 0;
    parse_parameters(parser, is_extern);

    for (;;) {
        if (accept_word(parser, "inline"))
            function->flags |= IR_FUNCTION_INLINE;
        else if (accept_word(parser, "noinline"))
            function->flags |= IR_FUNCTION_NOINLINE;
        else if (accept_word(parser, "naked"))
            function->flags |= IR_FUNCTION_NAKED;
        else if (accept_word(parser, "noreturn"))
            function->flags |= IR_FUNCTION_NORETURN;
        else if (accept_word(parser, "dllexport"))
            parser->module->symbols.data[symbol_index].flags |= IR_SYMBOL_DLLEXPORT;
        else if (accept_word(parser, "align")) {
            uint32_t align = parse_align_value(parser);
            parser->module->symbols.data[symbol_index].align = align;
        } else if (accept_word(parser, "section")) {
            const char *section = parse_string(parser, NULL);
            parser->module->symbols.data[symbol_index].section = section;
        } else
            break;
    }
    if (!is_extern)
        parse_body(parser);
    else if (parser->token.kind == TOKEN_LBRACE)
        fail(parser, "extern function cannot have a body");
    parser->function = NULL;
    end_of_line(parser);
}

/* ---------------- module ---------------- */

static void parse_top(Parser *parser) {
    uint8_t flags = 0;
    if (is_word(parser, "type")) {
        parse_typedef(parser);
        return;
    }
    if (accept_word(parser, "extern")) {
        flags = IR_SYMBOL_EXTERN;
        if (accept_word(parser, "import")) flags |= IR_SYMBOL_IMPORT;
    } else if (accept_word(parser, "export")) {
        flags = IR_SYMBOL_EXPORT;
    }
    if (is_word(parser, "fn"))
        parse_function(parser, flags);
    else if (is_word(parser, "data") || is_word(parser, "const"))
        parse_data(parser, flags);
    else
        fail(parser, "expected 'type', 'extern', 'export', 'fn', 'data' or 'const'");
}

IrModule *ir_parse(const char *source, size_t length, IrError *error) {
    Parser parser;
    IrModule *module = ir_module_new();
    memset(&parser, 0, sizeof parser);
    memset(error, 0, sizeof *error);
    parser.module = module;
    /* Build short chains from the instruction table without global state. */
    for (int index = IR_OP_COUNT; index-- > 0;) {
        unsigned first = (unsigned char)ir_opcodes[index].name[0];
        parser.next_opcode[index] = parser.first_opcode[first];
        parser.first_opcode[first] = (uint16_t)(index + 1);
    }
    lexer_init(&parser.lexer, source, length, error);
    advance(&parser);
    for (;;) {
        skip_newlines(&parser);
        if (parser.token.kind == TOKEN_EOF) break;
        parse_top(&parser);
    }
    arena_free(&parser.scratch);
    free(parser.lexer.buffer.data);
    if (parser.lexer.failed) {
        ir_module_free(module);
        return NULL;
    }
    return module;
}
