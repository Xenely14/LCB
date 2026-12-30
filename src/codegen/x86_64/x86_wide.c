/* x86-64 instruction sequences and ABI-specific helpers for register pairs. */
#include "x86_lower.h"

static uint32_t extend_word(Lowering *lowering, uint32_t value, uint32_t bits, bool sign) {
    return x86_extend_reg(lowering, value, bits, sign, 8);
}

static WideReg wide_add_sub(Lowering *lowering, bool is_add, WideReg a, WideReg b) {
    WideReg result;
    result.lo = lower_two_address(lowering, is_add ? X86_ADD : X86_SUB, 8, a.lo, mir_reg(b.lo));
    /* The high word consumes the carry. Spill moves preserve flags. */
    result.hi = lower_two_address(lowering, is_add ? X86_ADC : X86_SBB, 8, a.hi, mir_reg(b.hi));
    return result;
}

static uint32_t shift_word(Lowering *lowering, int opcode, uint32_t word, uint32_t adjacent,
                           MirOperand count) {
    if (count.kind == MIR_REG) {
        lower_copy(lowering, RCX, count.reg);
        count = mir_reg(RCX);
    }
    if (adjacent == MIR_NO_REG) return lower_two_address(lowering, opcode, 8, word, count);
    uint32_t result = lower_new_reg(lowering, MIR_INT);
    lower_copy(lowering, result, word);
    lower_copy(lowering, RDX, adjacent);
    int shift = opcode == X86_SHL ? X86_SHLD : X86_SHRD;
    lower_emit(lowering, shift, 8, mir_reg(result), count)->implicit_uses = BIT(RDX);
    return result;
}

/* ---------------- divide / remainder ---------------- */

static void lower_divide(Lowering *lowering, const IrInstruction *instruction, Division outputs) {
    bool is_signed = outputs.is_signed;
    int width = lower_width(lowering, instruction->type);
    uint32_t dividend =
        x86_extended(lowering, instruction->first, instruction->type, is_signed, width);
    uint32_t divisor =
        x86_extended(lowering, instruction->second, instruction->type, is_signed, width);

    lower_emit(lowering, X86_COPY, 8, mir_reg(RAX), mir_reg(dividend));
    if (is_signed) {
        MirInstruction *extend = lower_emit0(lowering, width == 4 ? X86_CDQ : X86_CQO, width);
        extend->implicit_uses = BIT(RAX);
        extend->implicit_definitions = BIT(RDX);
    } else {
        lower_emit(lowering, X86_MOV, 4, mir_reg(RDX), mir_immediate(0));
    }
    x86_one_operand_math(lowering, is_signed ? X86_IDIV : X86_DIV, width, divisor, BIT(RAX) | BIT(RDX));
    if (outputs.quotient) set_result(lowering, outputs.quotient, RAX);
    if (outputs.remainder) set_result(lowering, outputs.remainder, RDX);
}

static void divide_bit(Lowering *lowering, uint32_t quotient, WideReg remainder, WideReg divisor) {
    WideReg reduced;
    uint32_t bit;

    /* Shift the next dividend bit into the remainder, then conditionally subtract. */
    lower_emit(lowering, X86_ADD, 8, mir_reg(quotient), mir_reg(quotient));
    lower_emit(lowering, X86_ADC, 8, mir_reg(remainder.lo), mir_reg(remainder.lo));
    lower_emit(lowering, X86_ADC, 8, mir_reg(remainder.hi), mir_reg(remainder.hi));
    reduced = wide_add_sub(lowering, false, remainder, divisor);
    bit = x86_flag_value(lowering, COND_AE);
    lower_emit(lowering, X86_CMOV, 8, mir_reg(remainder.lo), mir_reg(reduced.lo))->condition = COND_AE;
    lower_emit(lowering, X86_CMOV, 8, mir_reg(remainder.hi), mir_reg(reduced.hi))->condition = COND_AE;
    lower_emit(lowering, X86_OR, 1, mir_reg(quotient), mir_reg(bit));
}

/* Divide by a single word with two hardware divides. A two-word divisor
 * exceeds the dividend's high word, leaving only 64 quotient bits. */
static WideDivision wide_divmod(Lowering *lowering, WideReg dividend, WideReg divisor, Division outputs) {
    uint32_t one_word = lower_new_block(lowering), prepare = lower_new_block(lowering);
    uint32_t loop = lower_new_block(lowering), done = lower_new_block(lowering);
    WideReg quotient = wide_temp(lowering), remainder = wide_temp(lowering);
    uint32_t zero = x86_number(lowering, 0, 8);
    lower_emit(lowering, X86_TEST, 8, mir_reg(divisor.hi), mir_reg(divisor.hi));
    lower_flag_branch(lowering, COND_E, one_word, prepare);

    lowering->block = one_word;
    lower_copy(lowering, RAX, dividend.hi);
    lower_copy(lowering, RDX, zero);
    x86_one_operand_math(lowering, X86_DIV, 8, divisor.lo, BIT(RAX) | BIT(RDX));
    if (outputs.quotient) lower_copy(lowering, quotient.hi, RAX);
    lower_copy(lowering, RAX, dividend.lo);
    x86_one_operand_math(lowering, X86_DIV, 8, divisor.lo, BIT(RAX) | BIT(RDX));
    if (outputs.quotient) lower_copy(lowering, quotient.lo, RAX);
    if (outputs.remainder) wide_copy(lowering, remainder, (WideReg){RDX, zero});
    lower_jump(lowering, done);

    lowering->block = prepare;
    lower_copy(lowering, quotient.lo, dividend.lo);
    if (outputs.quotient) lower_copy(lowering, quotient.hi, zero);
    wide_copy(lowering, remainder, (WideReg){dividend.hi, zero});
    uint32_t rounds = x86_number(lowering, 64, 4);
    lower_jump(lowering, loop);

    lowering->block = loop;
    divide_bit(lowering, quotient.lo, remainder, divisor);
    lower_emit(lowering, X86_SUB, 4, mir_reg(rounds), mir_immediate(1));
    lower_flag_branch(lowering, COND_NE, loop, done);
    lowering->block = done;
    return (WideDivision){quotient, remainder};
}

/* ---------------- comparisons ---------------- */

static uint32_t test_word(Lowering *lowering, uint32_t value, bool zero) {
    lower_emit(lowering, X86_TEST, 8, mir_reg(value), mir_reg(value));
    return x86_flag_value(lowering, zero ? COND_E : COND_NE);
}

static uint32_t compare_order(Lowering *lowering, int opcode, WideReg left, WideReg right) {
    bool reverse;
    int condition = x86_condition(lower_order_opcode(opcode, &reverse));
    WideReg first = reverse ? right : left, second = reverse ? left : right;
    lower_emit(lowering, X86_CMP, 8, mir_reg(first.lo), mir_reg(second.lo));
    lower_two_address(lowering, X86_SBB, 8, first.hi, mir_reg(second.hi));
    return x86_flag_value(lowering, condition);
}

static WideReg select_bit(Lowering *lowering, uint32_t value, uint32_t mask,
                          WideReg chosen, WideReg base) {
    lower_emit(lowering, X86_TEST, 1, mir_reg(value), mir_immediate(mask));
    lower_emit(lowering, X86_CMOV, 8, mir_reg(base.lo), mir_reg(chosen.lo))->condition = COND_NE;
    lower_emit(lowering, X86_CMOV, 8, mir_reg(base.hi), mir_reg(chosen.hi))->condition = COND_NE;
    return base;
}

static uint32_t select_count(Lowering *lowering, uint32_t first, uint32_t head, uint32_t tail) {
    lower_emit(lowering, X86_TEST, 8, mir_reg(first), mir_reg(first));
    lower_emit(lowering, X86_CMOV, 8, mir_reg(tail), mir_reg(head))->condition = COND_NE;
    return tail;
}

/* ---------------- conversions ---------------- */

static WideReg widen_value(Lowering *lowering, const IrInstruction *instruction, bool is_signed) {
    WideReg result;
    result.lo = x86_extended(lowering, instruction->first, instruction->type, is_signed, 8);
    result.hi = is_signed ? lower_two_address(lowering, X86_SAR, 8, result.lo, mir_immediate(63))
                          : x86_number(lowering, 0, 8);
    return result;
}

/* ---------------- high products and overflow ---------------- */

static uint32_t multiply_high(Lowering *lowering, uint32_t left, uint32_t right, bool sign, uint32_t *low) {
    lower_copy(lowering, RAX, left);
    x86_one_operand_math(lowering, sign ? X86_IMUL1 : X86_MUL1, 8, right, BIT(RAX));
    if (low) {
        *low = lower_new_reg(lowering, MIR_INT);
        lower_copy(lowering, *low, RAX);
    }
    uint32_t high = lower_new_reg(lowering, MIR_INT);
    lower_copy(lowering, high, RDX);
    return high;
}

static uint32_t word_constant(Lowering *lowering, uint64_t value) {
    return x86_number(lowering, value, 8);
}

const LowerOps x86_ops = {
    .lea = X86_LEA, .jump = X86_JMP, .branch = X86_JCC,
    .value = x86_value, .copy = X86_COPY, .fcopy = X86_FCOPY, .word = word_constant,
    .extend_word = extend_word, .binary = lower_two_address,
    .bit_operation = x86_bit_operation_value, .select_count = select_count,
    .add = X86_ADD, .sub = X86_SUB, .mul = X86_IMUL, .bit_and = X86_AND, .bit_or = X86_OR, .bit_xor = X86_XOR,
    .shl = X86_SHL, .shr = X86_SHR, .sar = X86_SAR,
    .widen = widen_value, .add_sub = wide_add_sub,
    .flag_value = x86_flag_value, .overflow = COND_O, .carry = COND_B, .borrow = COND_B,
    .move_phi = wide_move_phi, .divide_scalar = lower_divide, .divide_words = lower_wide_division,
    .divide_pair = wide_divmod,
    .shift_word = shift_word, .select_bit = select_bit,
    .address = x86_address, .load = X86_MOV, .store = X86_MOV,
    .test_word = test_word, .order = compare_order,
    .multiply_high = multiply_high,
};
