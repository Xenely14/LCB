/* RV64 pair arithmetic. */
#include "riscv64_lower.h"

static void lower_divide(Lowering *lowering, const IrInstruction *instruction, Division outputs) {
    bool is_signed = outputs.is_signed;
    int width = lower_width(lowering, instruction->type);
    uint32_t dividend = lower_extended(lowering, instruction->first, instruction->type, is_signed);
    uint32_t divisor = lower_extended(lowering, instruction->second, instruction->type, is_signed);
    int divide = width == 8 ? (is_signed ? RISCV_DIV : RISCV_DIVU)
                            : (is_signed ? RISCV_DIVW : RISCV_DIVUW);
    int remain = width == 8 ? (is_signed ? RISCV_REM : RISCV_REMU)
                            : (is_signed ? RISCV_REMW : RISCV_REMUW);
    uint32_t quotient = 0;
    if (outputs.quotient) quotient = lower_binary_reg(lowering, divide, width, dividend, divisor);
    if (outputs.remainder) {
        uint32_t remainder = lower_binary_reg(lowering, remain, width, dividend, divisor);
        set_result(lowering, outputs.remainder, remainder);
    }
    if (outputs.quotient) set_result(lowering, outputs.quotient, quotient);
}

static WideReg wide_add_sub(Lowering *lowering, bool add, WideReg left, WideReg right) {
    int opcode = add ? RISCV_ADD : RISCV_SUB;
    uint32_t low = wide_binary_reg(lowering, opcode, left.lo, right.lo);
    uint32_t carry = add ? wide_binary_reg(lowering, RISCV_SLTU, low, left.lo)
                         : wide_binary_reg(lowering, RISCV_SLTU, left.lo, right.lo);
    uint32_t high = left.hi;
    if (right.hi != ZERO) high = wide_binary_reg(lowering, opcode, high, right.hi);
    return (WideReg){low, wide_binary_reg(lowering, opcode, high, carry)};
}

/* XOR changes just the bits where the alternatives differ. */
static uint32_t select_mask(Lowering *lowering, uint32_t mask, uint32_t chosen, uint32_t base) {
    uint32_t diff = wide_binary_reg(lowering, RISCV_XOR, chosen, base);
    uint32_t masked = wide_binary_reg(lowering, RISCV_AND, mask, diff);
    return wide_binary_reg(lowering, RISCV_XOR, base, masked);
}

static uint32_t nonzero_mask(Lowering *lowering, uint32_t value) {
    uint32_t bit = wide_binary_reg(lowering, RISCV_SLTU, ZERO, value);
    return wide_binary_reg(lowering, RISCV_SUB, ZERO, bit);
}

static uint32_t select_count(Lowering *lowering, uint32_t first, uint32_t head, uint32_t tail) {
    return select_mask(lowering, nonzero_mask(lowering, first), head, tail);
}

static void branch_zero(Lowering *lowering, uint32_t value, uint32_t yes, uint32_t no) {
    riscv64_branch(lowering, value, RISCV_BEQZ, yes, no);
}

/* ---------------- comparisons ---------------- */

/* Compare high halves first. Low halves are unsigned even in a signed comparison. */
static uint32_t wide_order(Lowering *lowering, int hi_opcode, WideReg a, WideReg b) {
    uint32_t hi_lt = lower_binary_reg(lowering, hi_opcode, 8, a.hi, b.hi);
    uint32_t hi_diff = lower_binary_reg(lowering, RISCV_XOR, 8, a.hi, b.hi);
    uint32_t hi_equal = riscv64_test_word(lowering, hi_diff, true);
    uint32_t lo_lt = lower_binary_reg(lowering, RISCV_SLTU, 8, a.lo, b.lo);
    uint32_t tail = lower_binary_reg(lowering, RISCV_AND, 8, hi_equal, lo_lt);
    return lower_binary_reg(lowering, RISCV_OR, 8, hi_lt, tail);
}

static uint32_t compare_order(Lowering *lowering, int opcode, WideReg left, WideReg right) {
    bool reverse;
    int order = lower_order_opcode(opcode, &reverse);
    int less = ir_signed_order(order) ? RISCV_SLT : RISCV_SLTU;
    uint32_t value = wide_order(lowering, less, reverse ? right : left, reverse ? left : right);
    return ir_unsigned_order(order) == IR_OP_ULT ? value : riscv64_invert_bool(lowering, value);
}

static MirOperand wide_address(Lowering *lowering, IrOperand operand) {
    return mir_memory(riscv64_address(lowering, operand), 0);
}

static WideReg select_bit(Lowering *lowering, uint32_t value, uint32_t mask,
                          WideReg chosen, WideReg base) {
    uint32_t masked = lower_immediate(lowering, RISCV_AND, 8, value, mask);
    uint32_t pick = nonzero_mask(lowering, masked);
    base.lo = select_mask(lowering, pick, chosen.lo, base.lo);
    base.hi = select_mask(lowering, pick, chosen.hi, base.hi);
    return base;
}

/* ---------------- conversions ---------------- */

static WideReg widen_value(Lowering *lowering, const IrInstruction *instruction, bool is_signed) {
    WideReg result;
    result.lo = lower_extended(lowering, instruction->first, instruction->type, is_signed);
    result.hi = is_signed ? lower_immediate(lowering, RISCV_SRA, 8, result.lo, 63) : ZERO;
    return result;
}

/* ---------------- high products and overflow ---------------- */

static uint32_t multiply_high(Lowering *lowering, uint32_t left, uint32_t right, bool sign, uint32_t *low) {
    uint32_t high = wide_binary_reg(lowering, sign ? RISCV_MULH : RISCV_MULHU, left, right);
    if (low) *low = wide_binary_reg(lowering, RISCV_MUL, left, right);
    return high;
}

const LowerOps riscv64_ops = {
    .lea = RISCV_LEA, .jump = RISCV_J, .branch = RISCV_BRANCH,
    .value = riscv64_value, .copy = RISCV_COPY, .fcopy = RISCV_FCOPY, .word = riscv64_number,
    .extend_word = riscv64_extend_reg, .binary = lower_binary_operand,
    .bit_operation = riscv64_bit_operation_value, .select_count = select_count,
    .add = RISCV_ADD, .mul = RISCV_MUL, .bit_and = RISCV_AND, .bit_or = RISCV_OR, .bit_xor = RISCV_XOR,
    .shl = RISCV_SLL, .shr = RISCV_SRL, .sar = RISCV_SRA,
    .widen = widen_value, .add_sub = wide_add_sub,
    .move_phi = wide_move_phi, .divide_scalar = lower_divide, .divide_words = lower_wide_division,
    .divide_pair = wide_divide_words,
    .sub = RISCV_SUB, .udiv = RISCV_DIVU, .branch_zero = branch_zero,
    .shift_word = wide_shift_word, .select_bit = select_bit,
    .address = wide_address, .load = RISCV_LD, .store = RISCV_SD,
    .test_word = riscv64_test_word, .order = compare_order,
    .multiply_high = multiply_high,
};
