/* Constant folding and algebraic identities for one instruction.
 * Floating point arithmetic on constants is done here as the target does it
 * (IEEE); integers wider than 64 bits are left alone. */
#include "optimize.h"

/* Bits of an integer type that can be folded, 0 for anything else. */
static uint32_t integer_bits(const IrModule *module, IrType type, uint32_t pointer_bits) {
    const IrTypeInfo *type_info = &module->types.data[type];
    if (type_info->kind == IR_KIND_ISIZE) return pointer_bits;
    if (type_info->kind != IR_KIND_INT || type_info->bits > 64) return 0;
    return type_info->bits;
}

/* The value of an integer or boolean constant. */
static bool number(const IrModule *module, IrOperand operand, uint64_t *value) {
    const IrConstant *constant;
    if (!ir_is_constant(operand)) return false;
    constant = ir_constant(module, operand);
    if (constant->kind != IR_CONSTANT_INT && constant->kind != IR_CONSTANT_BOOL) return false;
    *value = constant->value.low;
    return true;
}

/* A constant of an integer type, written as a negative number when that is how
 * its top bit reads. */
static IrOperand make_number(IrModule *module, uint64_t value, uint32_t bits) {
    IrConstant constant = {0};
    constant.kind = bits == 1 ? IR_CONSTANT_BOOL : IR_CONSTANT_INT;
    constant.value.low = ir_extend(value, bits, bits > 1);
    constant.negative = (uint8_t)(constant.value.low >> 63);
    if (constant.negative) constant.value.high = UINT64_MAX;
    return ir_add_constant(module, &constant);
}

/* a op b for operands of the given width. False if there is no defined value. */
static bool evaluate(int opcode, uint64_t left, uint64_t right, uint32_t bits, uint64_t *result) {
    uint64_t signed_left = ir_extend(left, bits, true), signed_right = ir_extend(right, bits, true);
    /* flipping the sign bit turns an unsigned comparison into a signed one */
    uint64_t top = (uint64_t)1 << 63, ordered_left = signed_left ^ top,
             ordered_right = signed_right ^ top;
    bool negative = (signed_left >> 63) != 0;

    left = ir_truncate(left, bits);
    right = ir_truncate(right, bits);
    switch (opcode) {
    case IR_OP_ADD: *result = left + right; return true;
    case IR_OP_SUB: *result = left - right; return true;
    case IR_OP_MUL: *result = left * right; return true;
    case IR_OP_AND: *result = left & right; return true;
    case IR_OP_OR: *result = left | right; return true;
    case IR_OP_XOR: *result = left ^ right; return true;
    case IR_OP_SHL: *result = right < bits ? left << right : 0; return right < bits;
    case IR_OP_LSHR: *result = right < bits ? left >> right : 0; return right < bits;
    case IR_OP_ASHR:
        if (right >= bits) return false;
        *result = negative ? ~(~signed_left >> right) : signed_left >> right;
        return true;
    case IR_OP_UDIV:
    case IR_OP_UREM:
        if (!right) return false;
        *result = opcode == IR_OP_UDIV ? left / right : left % right;
        return true;
    case IR_OP_SDIV:
    case IR_OP_SREM: {
        /* on magnitudes, so that nothing overflows here; MIN / -1 is left to run */
        uint64_t dividend = negative ? 0 - signed_left : signed_left;
        uint64_t divisor = (signed_right >> 63) ? 0 - signed_right : signed_right;
        uint64_t magnitude;
        if (!divisor || (signed_right == UINT64_MAX && left == (uint64_t)1 << (bits - 1)))
            return false;
        magnitude = opcode == IR_OP_SDIV ? dividend / divisor : dividend % divisor;
        if (opcode == IR_OP_SDIV)
            negative = negative != ((signed_right >> 63) != 0);
        *result = negative ? 0 - magnitude : magnitude;
        return true;
    }
    case IR_OP_EQ: *result = left == right; return true;
    case IR_OP_NE: *result = left != right; return true;
    case IR_OP_SLT: *result = ordered_left < ordered_right; return true;
    case IR_OP_SLE: *result = ordered_left <= ordered_right; return true;
    case IR_OP_SGT: *result = ordered_left > ordered_right; return true;
    case IR_OP_SGE: *result = ordered_left >= ordered_right; return true;
    case IR_OP_ULT: *result = left < right; return true;
    case IR_OP_ULE: *result = left <= right; return true;
    case IR_OP_UGT: *result = left > right; return true;
    case IR_OP_UGE: *result = left >= right; return true;
    default: return false;
    }
}

static bool is_comparison(int opcode) { return opcode >= IR_OP_EQ && opcode <= IR_OP_UGE; }

bool ir_is_commutative(int opcode) {
    return opcode == IR_OP_ADD || opcode == IR_OP_MUL || opcode == IR_OP_AND ||
           opcode == IR_OP_OR || opcode == IR_OP_XOR || opcode == IR_OP_EQ || opcode == IR_OP_NE;
}

/* x op x */
static IrOperand same_operands(IrModule *module, const IrInstruction *instruction, uint32_t bits) {
    switch (instruction->opcode) {
    case IR_OP_AND:
    case IR_OP_OR: return instruction->first;
    case IR_OP_SUB:
    case IR_OP_XOR: return make_number(module, 0, bits);
    case IR_OP_EQ:
    case IR_OP_SLE:
    case IR_OP_SGE:
    case IR_OP_ULE:
    case IR_OP_UGE: return make_number(module, 1, 1);
    case IR_OP_NE:
    case IR_OP_SLT:
    case IR_OP_SGT:
    case IR_OP_ULT:
    case IR_OP_UGT: return make_number(module, 0, 1);
    default: return IR_NONE;
    }
}

/* x op constant: the value if it needs no computation, otherwise maybe a
 * cheaper instruction. */
static IrOperand constant_operand(IrModule *module, IrInstruction *instruction, uint64_t right,
                                  uint32_t bits) {
    right = ir_truncate(right, bits);
    bool power = right && !(right & (right - 1));
    switch (instruction->opcode) {
    case IR_OP_ADD:
    case IR_OP_SUB:
    case IR_OP_OR:
    case IR_OP_XOR:
    case IR_OP_SHL:
    case IR_OP_LSHR:
    case IR_OP_ASHR: return right ? IR_NONE : instruction->first;
    case IR_OP_AND:
        if (!right) return instruction->second;
        return right == ir_truncate(UINT64_MAX, bits) ? instruction->first : IR_NONE;
    case IR_OP_MUL:
    case IR_OP_UDIV:
        if (!right && instruction->opcode == IR_OP_MUL) return instruction->second;
        if (right == 1) return instruction->first;
        if (power) {
            instruction->opcode = instruction->opcode == IR_OP_MUL ? IR_OP_SHL : IR_OP_LSHR;
            instruction->second = make_number(module, alignment_power(right), bits);
        }
        return IR_NONE;
    case IR_OP_SDIV: return right == 1 && bits > 1 ? instruction->first : IR_NONE;
    case IR_OP_SREM: return right == 1 && bits > 1 ? make_number(module, 0, bits) : IR_NONE;
    case IR_OP_UREM:
        if (power) {
            if (right == 1) return make_number(module, 0, bits);
            instruction->opcode = IR_OP_AND;
            instruction->second = make_number(module, right - 1, bits);
        }
        return IR_NONE;
    default: return IR_NONE;
    }
}

/* Whether OP(OP(y, c1), c2) is always the same as OP(y, OP(c1, c2)): true for
 * every associative, commutative arithmetic opcode (not the comparisons:
 * chaining those has no such use, and is not worth the special case). */
static bool is_reassociable(int opcode) {
    return opcode == IR_OP_ADD || opcode == IR_OP_MUL || opcode == IR_OP_AND ||
           opcode == IR_OP_OR || opcode == IR_OP_XOR;
}

/* instruction is OP(x, *right) with *right already known constant. If x is
 * itself defined as OP(y, c1) for some other constant c1, reattaches y
 * directly and folds c1 into *right, so a whole chain of the same opcode
 * collapses to one, however many constants were strung through it. definitions
 * maps a local to the instruction that defines it, or NULL when none of this
 * applies (a parameter, or definitions not available). */
static void reassociate(IrModule *module, IrInstruction *const *definitions,
                        IrInstruction *instruction, uint32_t bits, uint64_t *right) {
    const IrInstruction *inner;
    IrOperand y;
    uint64_t left, combined;

    if (!definitions || ir_is_constant(instruction->first)) return;
    inner = definitions[instruction->first];
    if (!inner || inner->opcode != instruction->opcode) return;
    if (number(module, inner->second, &left)) y = inner->first;
    else if (number(module, inner->first, &left)) y = inner->second;
    else return;
    if (ir_is_constant(y) || !evaluate(instruction->opcode, left, *right, bits, &combined)) return;
    instruction->first = y;
    instruction->second = make_number(module, combined, bits);
    *right = combined;
}

static IrOperand fold_integer(IrModule *module, IrInstruction *const *definitions,
                              IrInstruction *instruction, uint32_t bits) {
    int opcode = instruction->opcode;
    uint64_t left, right, result;
    bool has_left, has_right;

    if (!bits) return IR_NONE;
    has_left = number(module, instruction->first, &left);
    has_right = number(module, instruction->second, &right);
    if (has_left && has_right) {
        if (!evaluate(opcode, left, right, bits, &result)) return IR_NONE;
        return make_number(module, result, is_comparison(opcode) ? 1 : bits);
    }
    if (has_left && ir_is_commutative(opcode)) { /* the constant goes to the right */
        IrOperand constant = instruction->first;
        instruction->first = instruction->second;
        instruction->second = constant;
        has_right = true;
        right = left;
    }
    if (has_right) {
        if (is_reassociable(opcode)) reassociate(module, definitions, instruction, bits, &right);
        /* A mask below the shift clears every surviving bit, including
         * the sign bit. This also removes sign tests on masked indices. */
        if ((opcode == IR_OP_ASHR || opcode == IR_OP_LSHR) && right < bits &&
            definitions && !ir_is_constant(instruction->first)) {
            const IrInstruction *x = definitions[instruction->first];
            uint64_t mask;
            if (x && x->opcode == IR_OP_AND && number(module, x->second, &mask) &&
                !(ir_truncate(mask, bits) >> right)) return make_number(module, 0, bits);
        }
        return constant_operand(module, instruction, right, bits);
    }
    return instruction->first == instruction->second ? same_operands(module, instruction, bits)
                                                     : IR_NONE;
}

static IrOperand fold_cast(IrModule *module, const IrInstruction *instruction, uint32_t pointer_bits) {
    uint32_t from = integer_bits(module, instruction->type, pointer_bits),
             to = integer_bits(module, instruction->extra, pointer_bits);
    uint64_t value;
    if (!from || !to || !number(module, instruction->first, &value)) return IR_NONE;
    value = ir_extend(value, from, instruction->opcode == IR_OP_SEXT);
    return make_number(module, value, to);
}

static IrOperand fold_float(IrModule *module, const IrInstruction *instruction) {
    const IrConstant *left, *right;
    IrConstant result = {0};
    bool single = instruction->type == IR_F32;
    double a, b;

    if (!ir_is_constant(instruction->first) || !ir_is_constant(instruction->second))
        return IR_NONE;
    left = ir_constant(module, instruction->first);
    right = ir_constant(module, instruction->second);
    if (left->kind != IR_CONSTANT_FLOAT || right->kind != IR_CONSTANT_FLOAT) return IR_NONE;
    a = single ? (double)(float)left->float_value : left->float_value;
    b = single ? (double)(float)right->float_value : right->float_value;
    switch (instruction->opcode) {
    case IR_OP_FADD: a += b; break;
    case IR_OP_FSUB: a -= b; break;
    case IR_OP_FMUL: a *= b; break;
    default: a /= b; break;
    }
    /* one operation in double and then rounding gives the exact float result */
    result.kind = IR_CONSTANT_FLOAT;
    result.float_value = single ? (double)(float)a : a;
    return ir_add_constant(module, &result);
}

/* The only value a phi can have, apart from being itself. */
static IrOperand fold_phi(const IrFunction *function, const IrInstruction *instruction) {
    IrOperand only = IR_NONE;
    uint32_t item;
    for (item = 0; item < instruction->count; item++) {
        IrOperand value = function->incoming.data[instruction->extra + item].value;
        if (value == instruction->result || value == only) continue;
        if (only) return IR_NONE;
        only = value;
    }
    return only;
}

IrOperand fold_instruction(IrModule *module, IrFunction *function,
                           IrInstruction *const *definitions, IrInstruction *instruction,
                           uint32_t pointer_bits) {
    int opcode = instruction->opcode;
    uint64_t value;

    switch (opcode) {
    case IR_OP_COPY: return instruction->first;
    case IR_OP_LOAD: {
        /* Only a direct read of a private constant has a fixed value.
         * Keep observable loads, reinterpreted bytes and linker-defined data. */
        const IrSymbol *s = ir_symbol_operand(module, instruction->first);
        if (!s || s->flags != IR_SYMBOL_CONSTANT || s->section || s->type != instruction->type ||
            (instruction->flags & IR_FLAG_VOLATILE) || !s->initializer) return IR_NONE;
        const IrInitializer *init = s->initializer;
        if (init->kind == IR_INITIALIZER_ZERO) return ir_zero_constant(module, s->type);
        return init->kind == IR_INITIALIZER_VALUE && !init->offset ? init->value : IR_NONE;
    }
    case IR_OP_PHI: return fold_phi(function, instruction);
    case IR_OP_SELECT:
        if (number(module, instruction->first, &value))
            return value & 1 ? instruction->second : instruction->third;
        return instruction->second == instruction->third ? instruction->second : IR_NONE;
    case IR_OP_ZEXT:
    case IR_OP_SEXT:
    case IR_OP_TRUNC: return fold_cast(module, instruction, pointer_bits);
    case IR_OP_FADD:
    case IR_OP_FSUB:
    case IR_OP_FMUL:
    case IR_OP_FDIV: return fold_float(module, instruction);
    case IR_OP_ELEMPTR:
    case IR_OP_PTRADD:
        return number(module, instruction->second, &value) && !value ? instruction->first
                                                                     : IR_NONE;
    default:
        if (opcode <= IR_OP_ASHR || is_comparison(opcode))
            return fold_integer(module, definitions, instruction,
                                integer_bits(module, instruction->type, pointer_bits));
        return IR_NONE;
    }
}
