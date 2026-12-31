/* AArch64 pair arithmetic. */
#include "arm64_lower.h"

static uint32_t extend_word(Lowering *lowering, uint32_t value, uint32_t bits, bool sign) {
    return arm64_extend_reg(lowering, value, bits, sign, 8);
}

static void lower_divide(Lowering *lowering, const IrInstruction *instruction, Division outputs) {
    bool is_signed = outputs.is_signed;
    int width = lower_width(lowering, instruction->type);
    uint32_t dividend = arm64_extended(lowering, instruction->first, instruction->type, is_signed, width);
    uint32_t divisor = arm64_extended(lowering, instruction->second, instruction->type, is_signed, width);
    int opcode = is_signed ? ARM64_SDIV : ARM64_UDIV;
    uint32_t quotient = lower_binary_reg(lowering, opcode, width, dividend, divisor);
    if (outputs.remainder) {
        uint32_t remainder = lower_binary_operand(lowering, ARM64_MSUB, width, quotient,
                                                   mir_reg_pair(divisor, dividend));
        set_result(lowering, outputs.remainder, remainder);
    }
    if (outputs.quotient) set_result(lowering, outputs.quotient, quotient);
}

static WideReg wide_add_sub(Lowering *lowering, bool is_add, WideReg a, WideReg b) {
    WideReg result;
    result.lo = lower_binary_reg(lowering, is_add ? ARM64_ADDS : ARM64_SUBS, 8, a.lo, b.lo);
    /* The high word consumes the carry. Spill moves preserve flags. */
    result.hi = lower_binary_reg(lowering, is_add ? ARM64_ADCS : ARM64_SBCS, 8, a.hi, b.hi);
    return result;
}

static void branch_zero(Lowering *lowering, uint32_t value, uint32_t yes, uint32_t no) {
    lower_emit(lowering, ARM64_CMP, 8, mir_reg(value), mir_immediate(0));
    lower_flag_branch(lowering, ARM64_EQ, yes, no);
}

/* ---------------- comparisons ---------------- */

static uint32_t test_word(Lowering *lowering, uint32_t value, bool zero) {
    lower_emit(lowering, ARM64_CMP, 8, mir_reg(value), mir_immediate(0));
    return arm64_flag_value(lowering, zero ? ARM64_EQ : ARM64_NE);
}

static uint32_t compare_order(Lowering *lowering, int opcode, WideReg left, WideReg right) {
    bool reverse;
    int order = lower_order_opcode(opcode, &reverse);
    wide_add_sub(lowering, false, reverse ? right : left, reverse ? left : right);
    return arm64_flag_value(lowering, arm64_conditions[order - IR_OP_EQ]);
}

static MirOperand wide_address(Lowering *lowering, IrOperand operand) {
    return mir_memory(arm64_address(lowering, operand), 0);
}

static WideReg select_bit(Lowering *lowering, uint32_t value, uint32_t mask,
                          WideReg chosen, WideReg base) {
    lower_emit(lowering, ARM64_TST, 4, mir_reg(value), mir_immediate(mask));
    lower_emit(lowering, ARM64_CSEL, 8, mir_reg(base.lo), mir_reg(chosen.lo))->condition = ARM64_NE;
    lower_emit(lowering, ARM64_CSEL, 8, mir_reg(base.hi), mir_reg(chosen.hi))->condition = ARM64_NE;
    return base;
}

static uint32_t select_count(Lowering *lowering, uint32_t first, uint32_t head, uint32_t tail) {
    lower_emit(lowering, ARM64_CMP, 8, mir_reg(first), mir_immediate(0));
    lower_emit(lowering, ARM64_CSEL, 8, mir_reg(tail), mir_reg(head))->condition = ARM64_NE;
    return tail;
}

/* ---------------- conversions ---------------- */

static WideReg widen_value(Lowering *lowering, const IrInstruction *instruction, bool is_signed) {
    WideReg result;
    result.lo = arm64_extended(lowering, instruction->first, instruction->type, is_signed, 8);
    result.hi = is_signed ? lower_immediate(lowering, ARM64_ASR, 8, result.lo, 63)
                          : arm64_number(lowering, 0);
    return result;
}

/* ---------------- high products and overflow ---------------- */

static uint32_t multiply_high(Lowering *lowering, uint32_t left, uint32_t right, bool sign, uint32_t *low) {
    uint32_t high = wide_binary_reg(lowering, sign ? ARM64_SMULH : ARM64_UMULH, left, right);
    if (low) *low = wide_binary_reg(lowering, ARM64_MUL, left, right);
    return high;
}

const LowerOps arm64_ops = {
    .lea = ARM64_LEA, .jump = ARM64_B, .branch = ARM64_BCOND,
    .value = arm64_value, .copy = ARM64_COPY, .fcopy = ARM64_FCOPY, .word = arm64_number,
    .extend_word = extend_word, .binary = lower_binary_operand,
    .bit_operation = arm64_bit_operation_value, .select_count = select_count,
    .add = ARM64_ADD, .mul = ARM64_MUL, .bit_and = ARM64_AND, .bit_or = ARM64_ORR, .bit_xor = ARM64_EOR,
    .shl = ARM64_LSL, .shr = ARM64_LSR, .sar = ARM64_ASR,
    .widen = widen_value, .add_sub = wide_add_sub,
    .flag_value = arm64_flag_value, .overflow = ARM64_VS, .carry = ARM64_CS, .borrow = ARM64_CC,
    .move_phi = wide_move_phi, .divide_scalar = lower_divide, .divide_words = lower_wide_division,
    .divide_pair = wide_divide_words,
    .sub = ARM64_SUB, .udiv = ARM64_UDIV, .msub = ARM64_MSUB, .branch_zero = branch_zero,
    .shift_word = wide_shift_word, .select_bit = select_bit,
    .address = wide_address, .load = ARM64_LDR, .store = ARM64_STR,
    .test_word = test_word, .order = compare_order,
    .multiply_high = multiply_high,
};
