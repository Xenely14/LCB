/* Lower wide integer/float casts to ordinary IR using IEEE 754 bit fields. */
#include <string.h>

#include "build.h"
#include "codegen.h"

typedef struct {
    IrModule *module;
    IrFunction *function;
    IrBlock *block;
    Arena *arena;
    uint32_t line;
} Expansion;

static IrOperand emit(Expansion *expansion, IrInstruction instruction, IrType result_type) {
    IrFunction *function = expansion->function;
    IrLocal local = {.name = "", .type = result_type, .line = expansion->line};
    instruction.line = expansion->line;
    if (!instruction.result) {
        instruction.result = function->locals.length;
        VECTOR_PUSH(expansion->arena, function->locals, local);
    }
    VECTOR_PUSH(expansion->arena, expansion->block->instructions, instruction);
    return instruction.result;
}

static IrOperand operation(Expansion *expansion, uint16_t opcode, IrType type,
                           IrOperand first, IrOperand second) {
    return emit(expansion, (IrInstruction){.opcode = opcode, .type = type,
                                          .first = first, .second = second},
                ir_opcodes[opcode].result_kind == '1' ? IR_I1 : type);
}

static IrOperand cast(Expansion *expansion, uint16_t opcode, IrType from, IrOperand value, IrType to) {
    return emit(expansion, (IrInstruction){.opcode = opcode, .type = from,
                                          .first = value, .extra = to}, to);
}

static IrOperand choose(Expansion *expansion, IrType type, IrOperand condition,
                        IrOperand yes, IrOperand no) {
    return emit(expansion, (IrInstruction){.opcode = IR_OP_SELECT, .type = type,
                                          .first = condition, .second = yes, .third = no}, type);
}

static IrOperand constant(Expansion *expansion, int64_t value) {
    return ir_const_i64(expansion->module, value);
}

/* Left-align the magnitude and round its significand once, with ties to even.
 * Adding the implicit bit and any rounding carry to the exponent also handles
 * rounding an unsigned i128 to infinity in f32. */
static void integer_to_float(Expansion *out, IrInstruction instruction, uint32_t bits) {
    IrType type = instruction.type, float_type = instruction.extra;
    IrType raw = float_type == IR_F32 ? IR_I32 : IR_I64;
    uint32_t fraction = raw == IR_I32 ? 23 : 52;
    uint32_t bias = raw == IR_I32 ? 127 : 1023;
    IrOperand zero = constant(out, 0);
    IrOperand magnitude = instruction.first, negative = 0;
    IrOperand nonzero, leading, count, normalized, significand, tail, half, odd;
    IrOperand above, halfway, round, exponent, result;

    if (instruction.opcode == IR_OP_SITOFP) {
        negative = operation(out, IR_OP_SLT, type, magnitude, zero);
        IrOperand negated = operation(out, IR_OP_SUB, type, zero, magnitude);
        magnitude = choose(out, type, negative, negated, magnitude);
    }
    nonzero = operation(out, IR_OP_NE, type, magnitude, zero);
    leading = operation(out, IR_OP_CLZ, type, magnitude, 0);
    count = choose(out, type, nonzero, leading, zero);
    normalized = operation(out, IR_OP_SHL, type, magnitude, count);
    significand = operation(out, IR_OP_LSHR, type, normalized, constant(out, bits - 1 - fraction));
    significand = cast(out, IR_OP_TRUNC, type, significand, raw);
    tail = operation(out, IR_OP_SHL, type, normalized, constant(out, fraction + 1));
    half = ir_const_int(out->module, (Int128){.high = UINT64_C(1) << (bits - 65)}, false);
    above = operation(out, IR_OP_UGT, type, tail, half);
    halfway = operation(out, IR_OP_EQ, type, tail, half);
    odd = cast(out, IR_OP_TRUNC, raw, significand, IR_I1);
    round = operation(out, IR_OP_AND, IR_I1, halfway, odd);
    round = operation(out, IR_OP_OR, IR_I1, above, round);
    round = cast(out, IR_OP_ZEXT, IR_I1, round, raw);
    significand = operation(out, IR_OP_ADD, raw, significand, round);

    exponent = cast(out, IR_OP_TRUNC, type, leading, raw);
    exponent = operation(out, IR_OP_SUB, raw, constant(out, bias + bits - 2), exponent);
    exponent = operation(out, IR_OP_SHL, raw, exponent, constant(out, fraction));
    result = operation(out, IR_OP_ADD, raw, exponent, significand);
    result = choose(out, raw, nonzero, result, zero);
    if (negative) {
        IrOperand sign = cast(out, IR_OP_ZEXT, IR_I1, negative, raw);
        sign = operation(out, IR_OP_SHL, raw, sign, constant(out, raw == IR_I32 ? 31 : 63));
        result = operation(out, IR_OP_OR, raw, result, sign);
    }
    emit(out, (IrInstruction){.opcode = IR_OP_BITCAST, .type = raw, .extra = float_type,
                             .first = result, .result = instruction.result}, float_type);
}

/* Align the significand once and discard fractional bits with a right shift.
 * Exponents outside the useful range select zero and a valid shift count. */
static void float_to_integer(Expansion *out, IrInstruction instruction, uint32_t bits) {
    IrType type = instruction.extra, raw = instruction.type == IR_F32 ? IR_I32 : IR_I64;
    uint32_t fraction = raw == IR_I32 ? 23 : 52;
    uint32_t bias = raw == IR_I32 ? 127 : 1023;
    IrOperand zero = constant(out, 0), top = constant(out, bits - 1);
    IrOperand encoding = cast(out, IR_OP_BITCAST, instruction.type, instruction.first, raw);
    IrOperand exponent, valid, significand, count, result;

    exponent = operation(out, IR_OP_LSHR, raw, encoding, constant(out, fraction));
    exponent = operation(out, IR_OP_AND, raw, exponent, constant(out, 2 * bias + 1));
    exponent = operation(out, IR_OP_SUB, raw, exponent, constant(out, bias));
    valid = operation(out, IR_OP_ULT, raw, exponent, constant(out, bits));
    count = operation(out, IR_OP_SUB, raw, top, exponent);
    count = choose(out, raw, valid, count, zero);
    count = cast(out, IR_OP_ZEXT, raw, count, type);

    significand = operation(out, IR_OP_AND, raw, encoding, constant(out, (INT64_C(1) << fraction) - 1));
    significand = operation(out, IR_OP_OR, raw, significand, constant(out, INT64_C(1) << fraction));
    significand = cast(out, IR_OP_ZEXT, raw, significand, type);
    significand = operation(out, IR_OP_SHL, type, significand, constant(out, bits - 1 - fraction));
    result = operation(out, IR_OP_LSHR, type, significand, count);
    if (instruction.opcode == IR_OP_FPTOSI) {
        IrOperand negative = operation(out, IR_OP_SLT, raw, encoding, zero);
        IrOperand negated = operation(out, IR_OP_SUB, type, zero, result);
        result = choose(out, type, negative, negated, result);
    }
    emit(out, (IrInstruction){.opcode = IR_OP_SELECT, .type = type, .first = valid,
                             .second = result, .third = zero, .result = instruction.result}, type);
}

void expand_wide_float_casts(IrModule *module, IrSymbol *symbol, Arena *scratch) {
    const IrFunction *original = symbol->function;
    IrFunction *function = NULL;
    Expansion out = {.module = module, .arena = scratch};
    uint32_t block, index;

    for (block = 0; block < original->blocks.length; block++) {
        const IrBlock *source = &original->blocks.data[block];
        out.block = NULL;
        for (index = 0; index < source->instructions.length; index++) {
            IrInstruction instruction = source->instructions.data[index];
            bool to_float = instruction.opcode == IR_OP_SITOFP || instruction.opcode == IR_OP_UITOFP;
            bool from_float = instruction.opcode == IR_OP_FPTOSI || instruction.opcode == IR_OP_FPTOUI;
            uint32_t bits = to_float || from_float
                                ? module->types.data[to_float ? instruction.type : instruction.extra].bits : 0;
            if (bits <= 64) {
                if (out.block) VECTOR_PUSH(scratch, out.block->instructions, instruction);
                continue;
            }
            if (!function) {
                size_t block_bytes = (size_t)original->blocks.length * sizeof(IrBlock);
                function = out.function = arena_alloc(scratch, sizeof *function);
                *function = *original;
                function->blocks.data = arena_alloc(scratch, block_bytes);
                memcpy(function->blocks.data, original->blocks.data, block_bytes);
                function->locals.capacity = function->locals.length;
                symbol->function = function;
            }
            if (!out.block) {
                out.block = &function->blocks.data[block];
                out.block->instructions.length = out.block->instructions.capacity = index;
            }
            if (!instruction.result) continue;
            out.line = instruction.line;
            if (to_float) integer_to_float(&out, instruction, bits);
            else float_to_integer(&out, instruction, bits);
        }
    }
}
