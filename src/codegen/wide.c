/* Lower 65..128-bit values as pairs, leaving upper bits unspecified until
 * an operation observes them. Only conversions may change register count. */
#include "wide.h"

static WideReg wide_number(Lowering *lowering, Int128 number) {
    WideReg value;
    value.lo = lowering->ops->word(lowering, number.low);
    value.hi = lowering->ops->word(lowering, number.high);
    return value;
}

static WideReg extend_wide(Lowering *lowering, WideReg value, uint32_t bits, bool sign) {
    value.hi = lowering->ops->extend_word(lowering, value.hi, bits - 64, sign);
    return value;
}

void wide_move_phi(Lowering *lowering, IrOperand result, IrOperand input) {
    IrType type = lowering->function->locals.data[result].type;
    uint32_t temp = lowering->phis.registers[result];
    uint32_t dest = input ? temp : lowering->local_registers[result];
    if (wide_integer_bits(lowering->compiler, type))
        wide_copy(lowering, wide_pair(dest), input ? wide_value(lowering, input) : wide_pair(temp));
    else
        lowering->ops->copy(lowering, dest, input ? lowering->ops->value(lowering, input, type) : temp);
}

WideReg wide_bitwise(Lowering *lowering, int opcode, WideReg left, WideReg right) {
    WideReg result;
    result.lo = wide_binary_reg(lowering, opcode, left.lo, right.lo);
    result.hi = wide_binary_reg(lowering, opcode, left.hi, right.hi);
    return result;
}

WideReg wide_value(Lowering *lowering, IrOperand operand) {
    Int128 value;
    if (!ir_is_constant(operand)) return wide_pair(lowering->local_registers[operand]);
    if (wide_integer_constant(lowering->compiler, operand, &value))
        return wide_number(lowering, value);
    compile_error(lowering->compiler, lowering->line,
                  "this constant is not supported yet for an integer wider than 64 bits");
    uint32_t reg = lower_new_reg(lowering, MIR_INT);
    return (WideReg){reg, reg};
}

void wide_copy(Lowering *lowering, WideReg destination, WideReg source) {
    lowering->ops->copy(lowering, destination.lo, source.lo);
    lowering->ops->copy(lowering, destination.hi, source.hi);
}

void set_wide_result(Lowering *lowering, const IrInstruction *instruction, WideReg value) {
    IrOperand result = instruction->result;
    if (result) wide_copy(lowering, wide_pair(lowering->local_registers[result]), value);
}

static bool convert(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    const LowerOps *ops = lowering->ops;
    bool sign = instruction->opcode == IR_OP_SEXT;
    uint32_t to = wide_integer_bits(lowering->compiler, instruction->extra);
    WideReg value;

    if (!bits && !to) return false;
    if (!bits) {
        value = ops->widen(lowering, instruction, sign);
    } else {
        value = wide_value(lowering, instruction->first);
        if (!to) {
            if (instruction->result)
                ops->copy(lowering, lowering->local_registers[instruction->result], value.lo);
            return true;
        }
        value = extend_wide(lowering, value, to < bits ? to : bits, sign);
    }
    set_wide_result(lowering, instruction, value);
    return true;
}

/* Counts in 1..63 can shift the adjacent word directly. A register
 * count may be zero, so split the carry shift into 1 and 63 - count.
 * Hardware uses just the low six bits of each register count. */
uint32_t wide_shift_word(Lowering *lowering, int opcode, uint32_t word, uint32_t adjacent,
                         MirOperand count) {
    const LowerOps *ops = lowering->ops;
    int reverse = opcode == ops->shl ? ops->shr : ops->shl;
    uint32_t shifted, carry;
    if (count.kind == MIR_IMMEDIATE) {
        uint32_t amount = (uint32_t)count.immediate;
        shifted = wide_immediate(lowering, opcode, word, amount);
        if (adjacent == MIR_NO_REG) return shifted;
        carry = wide_immediate(lowering, reverse, adjacent, 64 - amount);
    } else {
        shifted = wide_binary_reg(lowering, opcode, word, count.reg);
        if (adjacent == MIR_NO_REG) return shifted;
        uint32_t flipped = wide_immediate(lowering, ops->bit_xor, count.reg, 63);
        uint32_t half = wide_immediate(lowering, reverse, adjacent, 1);
        carry = wide_binary_reg(lowering, reverse, half, flipped);
    }
    return wide_binary_reg(lowering, ops->bit_or, shifted, carry);
}

static WideReg shift(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    const LowerOps *ops = lowering->ops;
    bool left = instruction->opcode == IR_OP_SHL, sign = instruction->opcode == IR_OP_ASHR;
    int opcode = left ? ops->shl : sign ? ops->sar : ops->shr;
    WideReg value = wide_value(lowering, instruction->first);
    Int128 amount;
    MirOperand count;

    if (!left) value = extend_wide(lowering, value, bits, sign);
    /* Start at the end that receives the fill bits, in either direction. */
    uint32_t first = left ? value.lo : value.hi, second = left ? value.hi : value.lo;
    if (wide_integer_constant(lowering->compiler, instruction->second, &amount)) {
        uint32_t partial = amount.low & 63;
        count = mir_immediate(partial);
        if (amount.low & 64) {
            uint32_t fill = sign ? wide_immediate(lowering, ops->sar, first, 63) : ops->word(lowering, 0);
            uint32_t moved = partial ? wide_immediate(lowering, opcode, first, partial) : first;
            return left ? (WideReg){fill, moved} : (WideReg){moved, fill};
        }
        if (!partial) return value;
    } else {
        count = mir_reg(wide_value(lowering, instruction->second).lo);
    }
    uint32_t head = ops->shift_word(lowering, opcode, first, MIR_NO_REG, count);
    uint32_t tail = ops->shift_word(lowering, left ? ops->shl : ops->shr, second, first, count);
    WideReg result = {tail, head};
    if (count.kind == MIR_REG) {
        uint32_t fill = sign ? wide_immediate(lowering, ops->sar, first, 63) : ops->word(lowering, 0);
        result = ops->select_bit(lowering, count.reg, 64, (WideReg){head, fill}, result);
    }
    return left ? (WideReg){result.hi, result.lo} : result;
}

static void select_wide(Lowering *lowering, const IrInstruction *instruction) {
    if (!instruction->result) return;
    WideReg chosen = wide_value(lowering, instruction->second);
    WideReg base = wide_value(lowering, instruction->third);
    WideReg result = wide_temp(lowering);
    wide_copy(lowering, result, base);
    uint32_t condition = lowering->ops->value(lowering, instruction->first, IR_I1);
    result = lowering->ops->select_bit(lowering, condition, 1, chosen, result);
    set_wide_result(lowering, instruction, result);
}

static uint32_t wide_test(Lowering *lowering, WideReg value, bool zero) {
    const LowerOps *ops = lowering->ops;
    uint32_t combined = wide_binary_reg(lowering, ops->bit_or, value.lo, value.hi);
    return ops->test_word(lowering, combined, zero);
}

static WideReg multiply_words(Lowering *lowering, uint32_t left, uint32_t right) {
    WideReg product;
    product.hi = lowering->ops->multiply_high(lowering, left, right, false, &product.lo);
    return product;
}

static WideReg binary(Lowering *lowering, const IrInstruction *instruction) {
    const LowerOps *ops = lowering->ops;
    int opcode = instruction->opcode;
    WideReg left = wide_value(lowering, instruction->first);
    WideReg right = wide_value(lowering, instruction->second);
    switch (opcode) {
    case IR_OP_ADD: case IR_OP_SUB: return ops->add_sub(lowering, opcode == IR_OP_ADD, left, right);
    case IR_OP_AND: return wide_bitwise(lowering, ops->bit_and, left, right);
    case IR_OP_OR: return wide_bitwise(lowering, ops->bit_or, left, right);
    case IR_OP_XOR: return wide_bitwise(lowering, ops->bit_xor, left, right);
    }
    /* Only the low product contributes both words. The two cross
     * products contribute one each, and high times high falls outside. */
    WideReg result = multiply_words(lowering, left.lo, right.lo);
    uint32_t first = wide_binary_reg(lowering, ops->mul, left.lo, right.hi);
    uint32_t second = wide_binary_reg(lowering, ops->mul, left.hi, right.lo);
    uint32_t middle = wide_binary_reg(lowering, ops->add, first, second);
    result.hi = wide_binary_reg(lowering, ops->add, result.hi, middle);
    return result;
}

static WideReg apply_sign(Lowering *lowering, WideReg value, uint32_t sign) {
    const LowerOps *ops = lowering->ops;
    WideReg mask = {sign, sign};
    return ops->add_sub(lowering, false, wide_bitwise(lowering, ops->bit_xor, value, mask), mask);
}

void lower_wide_division(Lowering *lowering, const IrInstruction *instruction, uint32_t bits, Division outputs) {
    const LowerOps *ops = lowering->ops;
    WideReg left = extend_wide(lowering, wide_value(lowering, instruction->first), bits, outputs.is_signed);
    WideReg right = extend_wide(lowering, wide_value(lowering, instruction->second), bits, outputs.is_signed);
    uint32_t quotient_sign = 0, remainder_sign = 0;
    if (outputs.is_signed) {
        remainder_sign = wide_immediate(lowering, ops->sar, left.hi, 63);
        uint32_t right_sign = wide_immediate(lowering, ops->sar, right.hi, 63);
        if (outputs.quotient)
            quotient_sign = wide_binary_reg(lowering, ops->bit_xor, remainder_sign, right_sign);
        left = apply_sign(lowering, left, remainder_sign);
        right = apply_sign(lowering, right, right_sign);
    }
    WideDivision result = ops->divide_pair(lowering, left, right, outputs);
    if (outputs.quotient) {
        if (outputs.is_signed) result.quotient = apply_sign(lowering, result.quotient, quotient_sign);
        set_wide_result(lowering, outputs.quotient, result.quotient);
    }
    if (outputs.remainder) {
        if (outputs.is_signed) result.remainder = apply_sign(lowering, result.remainder, remainder_sign);
        set_wide_result(lowering, outputs.remainder, result.remainder);
    }
}

static uint32_t word_remainder(Lowering *lowering, uint32_t numerator, uint32_t divisor, uint32_t quotient) {
    const LowerOps *ops = lowering->ops;
    uint32_t product = wide_binary_reg(lowering, ops->mul, quotient, divisor);
    return wide_binary_reg(lowering, ops->sub, numerator, product);
}

/* AArch64 and RV64 divide one word by one word. Consume the high word
 * first if the divisor fits. When there is no carry into the low word,
 * another hardware divide finishes the operation. */
WideDivision wide_divide_words(Lowering *lowering, WideReg dividend, WideReg divisor, Division outputs) {
    const LowerOps *ops = lowering->ops;
    uint32_t single = lower_new_block(lowering), direct = lower_new_block(lowering);
    uint32_t prepare = lower_new_block(lowering), loop = lower_new_block(lowering);
    uint32_t done = lower_new_block(lowering);
    uint32_t zero = ops->word(lowering, 0);
    WideReg quotient = wide_temp(lowering), remainder = wide_temp(lowering);
    if (outputs.quotient) ops->copy(lowering, quotient.hi, zero);
    ops->copy(lowering, remainder.lo, dividend.hi);
    ops->branch_zero(lowering, divisor.hi, single, prepare);

    lowering->block = single;
    uint32_t high = wide_binary_reg(lowering, ops->udiv, dividend.hi, divisor.lo);
    uint32_t carry = word_remainder(lowering, dividend.hi, divisor.lo, high);
    if (outputs.quotient) ops->copy(lowering, quotient.hi, high);
    ops->copy(lowering, remainder.lo, carry);
    ops->branch_zero(lowering, carry, direct, prepare);

    lowering->block = direct;
    uint32_t low = wide_binary_reg(lowering, ops->udiv, dividend.lo, divisor.lo);
    if (outputs.quotient) ops->copy(lowering, quotient.lo, low);
    if (outputs.remainder) {
        ops->copy(lowering, remainder.lo, word_remainder(lowering, dividend.lo, divisor.lo, low));
        ops->copy(lowering, remainder.hi, zero);
    }
    lower_jump(lowering, done);

    /* The initial remainder is smaller than the divisor on both paths.
     * Each round replaces one dividend bit with a quotient bit. */
    lowering->block = prepare;
    ops->copy(lowering, quotient.lo, dividend.lo);
    ops->copy(lowering, remainder.hi, zero);
    uint32_t rounds = ops->word(lowering, 64);
    uint32_t one = ops->word(lowering, 1);
    lower_jump(lowering, loop);

    lowering->block = loop;
    WideReg next;
    next.hi = ops->shift_word(lowering, ops->shl, remainder.hi, remainder.lo, mir_immediate(1));
    next.lo = ops->shift_word(lowering, ops->shl, remainder.lo, quotient.lo, mir_immediate(1));
    WideReg reduced = ops->add_sub(lowering, false, next, divisor);
    uint32_t bit = ops->flag_value ? ops->flag_value(lowering, ops->borrow ^ 1)
                                   : ops->order(lowering, IR_OP_UGE, next, divisor);
    wide_copy(lowering, remainder, ops->select_bit(lowering, bit, 1, reduced, next));
    uint32_t shifted = wide_immediate(lowering, ops->shl, quotient.lo, 1);
    ops->copy(lowering, quotient.lo, wide_binary_reg(lowering, ops->bit_or, shifted, bit));
    ops->copy(lowering, rounds, wide_binary_reg(lowering, ops->sub, rounds, one));
    ops->branch_zero(lowering, rounds, done, loop);
    lowering->block = done;
    return (WideDivision){quotient, remainder};
}

static void load_wide(Lowering *lowering, const IrInstruction *instruction) {
    const LowerOps *ops = lowering->ops;
    MirOperand memory = ops->address(lowering, instruction->first);
    WideReg result = wide_temp(lowering);
    lower_emit(lowering, ops->load, 8, mir_reg(result.lo), memory);
    memory.immediate += 8;
    lower_emit(lowering, ops->load, 8, mir_reg(result.hi), memory);
    set_wide_result(lowering, instruction, result);
}

static void store_wide(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    const LowerOps *ops = lowering->ops;
    MirOperand memory = ops->address(lowering, instruction->second);
    WideReg value = extend_wide(lowering, wide_value(lowering, instruction->first), bits, false);
    lower_emit(lowering, ops->store, 8, memory, mir_reg(value.lo));
    memory.immediate += 8;
    lower_emit(lowering, ops->store, 8, memory, mir_reg(value.hi));
}

static uint32_t sign_mask(Lowering *lowering, uint32_t value, uint32_t bits) {
    const LowerOps *ops = lowering->ops;
    if (bits < 64) value = wide_immediate(lowering, ops->shl, value, 64 - bits);
    return wide_immediate(lowering, ops->sar, value, 63);
}

/* An N-bit product fits if its upper N bits equal the extension of the
 * low half. For N <= 32 the whole product fits in one register. */
void lower_word_product(Lowering *lowering, const IrInstruction *instruction) {
    const LowerOps *ops = lowering->ops;
    int opcode = instruction->opcode;
    bool sign = opcode == IR_OP_SMULH || opcode == IR_OP_SMULOF;
    bool overflow = opcode == IR_OP_SMULOF || opcode == IR_OP_UMULOF;
    uint32_t bits = lower_bits(lowering, instruction->type);
    uint32_t left = lower_extended(lowering, instruction->first, instruction->type, sign);
    uint32_t right = lower_extended(lowering, instruction->second, instruction->type, sign);
    uint32_t low = 0, high;
    if (bits <= 32) {
        low = wide_binary_reg(lowering, ops->mul, left, right);
        high = wide_immediate(lowering, sign ? ops->sar : ops->shr, low, bits);
    } else {
        bool need_low = bits < 64 || (sign && overflow);
        high = ops->multiply_high(lowering, left, right, sign, need_low ? &low : NULL);
        if (bits < 64)
            high = ops->shift_word(lowering, ops->shr, low, high, mir_immediate(bits));
    }
    if (overflow) {
        if (sign) high = wide_binary_reg(lowering, ops->bit_xor, high, sign_mask(lowering, low, bits));
        high = ops->test_word(lowering, high, false);
    }
    set_result(lowering, instruction, high);
}

static WideReg product_high(Lowering *lowering, WideReg left, WideReg right, uint32_t bits,
                            bool signed_math, WideReg *low) {
    const LowerOps *ops = lowering->ops;
    left = extend_wide(lowering, left, bits, false);
    right = extend_wide(lowering, right, bits, false);
    WideReg bottom = multiply_words(lowering, left.lo, right.lo);
    /* A word product plus one word still fits in two words. Feed the
     * lower sum into each cross product, retaining its high word. */
    uint32_t zero = ops->word(lowering, 0);
    WideReg first = multiply_words(lowering, left.lo, right.hi);
    first = ops->add_sub(lowering, true, first, (WideReg){bottom.hi, zero});
    WideReg second = multiply_words(lowering, left.hi, right.lo);
    second = ops->add_sub(lowering, true, second, (WideReg){first.lo, zero});
    WideReg high = multiply_words(lowering, left.hi, right.hi);
    high = ops->add_sub(lowering, true, high, (WideReg){first.hi, zero});
    high = ops->add_sub(lowering, true, high, (WideReg){second.hi, zero});
    *low = (WideReg){bottom.lo, second.lo};
    if (bits < 128) {
        MirOperand count = mir_immediate(bits - 64);
        uint32_t middle_word = high.lo;
        high.lo = ops->shift_word(lowering, ops->shr, low->hi, middle_word, count);
        high.hi = ops->shift_word(lowering, ops->shr, middle_word, high.hi, count);
    }
    if (signed_math) {
        /* Each negative operand contributes a correction of -2^bits. */
        uint32_t left_sign = sign_mask(lowering, left.hi, bits - 64);
        uint32_t right_sign = sign_mask(lowering, right.hi, bits - 64);
        WideReg correction = wide_bitwise(lowering, ops->bit_and, right, (WideReg){left_sign, left_sign});
        high = ops->add_sub(lowering, false, high, correction);
        correction = wide_bitwise(lowering, ops->bit_and, left, (WideReg){right_sign, right_sign});
        high = ops->add_sub(lowering, false, high, correction);
    }
    return high;
}

static void multiply_extended(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    const LowerOps *ops = lowering->ops;
    int op = instruction->opcode;
    bool signed_math = op == IR_OP_SMULH || op == IR_OP_SMULOF;
    if (!instruction->result) return;
    WideReg left = wide_value(lowering, instruction->first);
    WideReg right = wide_value(lowering, instruction->second);
    WideReg low, high = product_high(lowering, left, right, bits, signed_math, &low);
    if (op == IR_OP_SMULH || op == IR_OP_UMULH) {
        set_wide_result(lowering, instruction, high);
        return;
    }
    high = extend_wide(lowering, high, bits, signed_math);
    if (signed_math) {
        uint32_t sign = sign_mask(lowering, low.hi, bits - 64);
        high = wide_bitwise(lowering, ops->bit_xor, high, (WideReg){sign, sign});
    }
    set_result(lowering, instruction, wide_test(lowering, high, false));
}

static void add_sub_overflow(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    const LowerOps *ops = lowering->ops;
    int op = instruction->opcode;
    bool add = op == IR_OP_UADDOF || op == IR_OP_SADDOF;
    bool sign = op == IR_OP_SADDOF || op == IR_OP_SSUBOF;
    if (!instruction->result) return;
    WideReg left = wide_value(lowering, instruction->first);
    WideReg right = wide_value(lowering, instruction->second);
    uint32_t flag;
    if (ops->flag_value) {
        /* Align the top bit with the flags. Ones in the low padding of
         * one addend propagate carry through the gap. A borrow crosses zeros. */
        uint32_t padding = 128 - bits;
        if (padding) {
            left.hi = wide_immediate(lowering, ops->shl, left.hi, padding);
            right.hi = wide_immediate(lowering, ops->shl, right.hi, padding);
            if (add) {
                uint32_t mask = ops->word(lowering, (UINT64_C(1) << padding) - 1);
                left.hi = wide_binary_reg(lowering, ops->bit_or, left.hi, mask);
            }
        }
        ops->add_sub(lowering, add, left, right);
        flag = ops->flag_value(lowering, sign ? ops->overflow : add ? ops->carry : ops->borrow);
    } else if (sign) {
        /* Overflow changes the sign of the left operand. For addition the
         * result must also differ from the right, for subtraction the inputs must differ. */
        WideReg result = ops->add_sub(lowering, add, left, right);
        uint32_t changed = wide_binary_reg(lowering, ops->bit_xor, result.hi, left.hi);
        uint32_t other = wide_binary_reg(lowering, ops->bit_xor, add ? result.hi : left.hi, right.hi);
        uint32_t mask = wide_binary_reg(lowering, ops->bit_and, changed, other);
        mask = wide_immediate(lowering, ops->shr, mask, bits - 65);
        flag = ops->extend_word(lowering, mask, 1, false);
    } else {
        /* Unsigned carry is sum < left. Borrow is left < right. */
        if (add) {
            WideReg sum = ops->add_sub(lowering, true, left, right);
            right = left;
            left = sum;
        }
        left = extend_wide(lowering, left, bits, false);
        right = extend_wide(lowering, right, bits, false);
        flag = ops->order(lowering, IR_OP_ULT, left, right);
    }
    set_result(lowering, instruction, flag);
}

static void compare(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    const LowerOps *ops = lowering->ops;
    int opcode = instruction->opcode;
    if (!instruction->result) return;
    bool sign = ir_signed_order(opcode);
    WideReg left = extend_wide(lowering, wide_value(lowering, instruction->first), bits, sign);
    WideReg right = extend_wide(lowering, wide_value(lowering, instruction->second), bits, sign);
    uint32_t flag;
    if (opcode == IR_OP_EQ || opcode == IR_OP_NE) {
        WideReg difference = wide_bitwise(lowering, ops->bit_xor, left, right);
        flag = wide_test(lowering, difference, opcode == IR_OP_EQ);
    } else {
        flag = ops->order(lowering, opcode, left, right);
    }
    ops->copy(lowering, lowering->local_registers[instruction->result], flag);
}

/* Test a range modulo the declared bit width, including ranges that wrap. */
uint32_t wide_case(Lowering *lowering, WideReg value, const IrCase *entry, uint32_t bits) {
    const LowerOps *ops = lowering->ops;
    Int128 span = ir_case_span(entry, bits);
    WideReg start = wide_number(lowering, entry->low);
    if (!span.low && !span.high) {
        WideReg difference = wide_bitwise(lowering, ops->bit_xor, value, start);
        return wide_test(lowering, extend_wide(lowering, difference, bits, false), true);
    }
    WideReg difference = extend_wide(lowering, ops->add_sub(lowering, false, value, start), bits, false);
    return ops->order(lowering, IR_OP_ULE, difference, wide_number(lowering, span));
}

static void bit_operation(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    const LowerOps *ops = lowering->ops;
    int opcode = instruction->opcode;
    if (!instruction->result) return;
    WideReg value = extend_wide(lowering, wide_value(lowering, instruction->first), bits, false);
    WideReg result;
    if (opcode == IR_OP_BSWAP) {
        result.lo = ops->bit_operation(lowering, opcode, value.hi, 64);
        result.hi = ops->bit_operation(lowering, opcode, value.lo, 64);
        if (bits < 128) {
            /* The unused high bytes became low bytes. Shift them out. */
            result.lo = ops->shift_word(lowering, ops->shr, result.lo, result.hi,
                                        mir_immediate(128 - bits));
            result.hi = wide_immediate(lowering, ops->shr, result.hi, 128 - bits);
        }
    } else {
        bool leading = opcode == IR_OP_CLZ;
        uint32_t first = leading ? value.hi : value.lo, width = leading ? bits - 64 : 64;
        uint32_t second = leading ? value.lo : value.hi;
        uint32_t head = ops->bit_operation(lowering, opcode, first, width);
        uint32_t tail = ops->bit_operation(lowering, opcode, second, bits - width);
        if (opcode == IR_OP_POPCOUNT) {
            result.lo = wide_binary_reg(lowering, ops->add, head, tail);
        } else {
            tail = wide_immediate(lowering, ops->add, tail, width);
            result.lo = ops->select_count(lowering, first, head, tail);
        }
        result.hi = ops->word(lowering, 0);
    }
    set_wide_result(lowering, instruction, result);
}

bool lower_wide(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t bits = wide_integer_bits(lowering->compiler, instruction->type);
    int opcode = instruction->opcode;
    switch (opcode) {
    case IR_OP_ZEXT: case IR_OP_SEXT: case IR_OP_TRUNC: case IR_OP_PTRTOINT: case IR_OP_INTTOPTR:
        return convert(lowering, instruction, bits);
    }
    if (!bits) return false;
    switch (opcode) {
    case IR_OP_CTZ: case IR_OP_CLZ: case IR_OP_POPCOUNT: case IR_OP_BSWAP:
        bit_operation(lowering, instruction, bits);
        break;
    case IR_OP_SADDOF: case IR_OP_UADDOF: case IR_OP_SSUBOF: case IR_OP_USUBOF:
        add_sub_overflow(lowering, instruction, bits);
        break;
    case IR_OP_SMULH: case IR_OP_UMULH: case IR_OP_SMULOF: case IR_OP_UMULOF:
        multiply_extended(lowering, instruction, bits);
        break;
    case IR_OP_ADD: case IR_OP_SUB: case IR_OP_AND: case IR_OP_OR: case IR_OP_XOR:
    case IR_OP_MUL:
        set_wide_result(lowering, instruction, binary(lowering, instruction));
        break;
    case IR_OP_SHL: case IR_OP_LSHR: case IR_OP_ASHR:
        set_wide_result(lowering, instruction, shift(lowering, instruction, bits));
        break;
    case IR_OP_COPY: set_wide_result(lowering, instruction, wide_value(lowering, instruction->first)); break;
    case IR_OP_LOAD: load_wide(lowering, instruction); break;
    case IR_OP_STORE: store_wide(lowering, instruction, bits); break;
    case IR_OP_SELECT: select_wide(lowering, instruction); break;
    default:
        if (opcode < IR_OP_EQ || opcode > IR_OP_UGE) return false;
        compare(lowering, instruction, bits);
    }
    return true;
}
