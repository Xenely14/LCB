/* Shared two-register operations. Targets choose the actual instructions. */
#ifndef WIDE_H
#define WIDE_H

#include "lower.h"

static inline WideReg wide_pair(uint32_t first) { return (WideReg){first, first + 1}; }

static inline WideReg wide_temp(Lowering *lowering) {
    return wide_pair(mir_new_regs(lowering->machine, MIR_INT, 2));
}

static inline uint32_t wide_binary_reg(Lowering *lowering, int opcode, uint32_t left, uint32_t right) {
    return lowering->ops->binary(lowering, opcode, lowering->word_size, left, mir_reg(right));
}

static inline uint32_t wide_immediate(Lowering *lowering, int opcode, uint32_t left, uint32_t value) {
    return lowering->ops->binary(lowering, opcode, lowering->word_size, left, mir_immediate(value));
}

static inline uint32_t word_remainder(Lowering *lowering, uint32_t numerator, uint32_t divisor, uint32_t quotient) {
    const LowerOps *ops = lowering->ops;
    if (ops->msub)
        return ops->binary(lowering, ops->msub, lowering->word_size, quotient, mir_reg_pair(divisor, numerator));
    uint32_t product = wide_binary_reg(lowering, ops->mul, quotient, divisor);
    return wide_binary_reg(lowering, ops->sub, numerator, product);
}

WideReg wide_value(Lowering *lowering, IrOperand operand);
void wide_move_phi(Lowering *lowering, IrOperand result, IrOperand input);
WideReg wide_bitwise(Lowering *lowering, int opcode, WideReg left, WideReg right);
uint32_t wide_shift_word(Lowering *lowering, int opcode, uint32_t word, uint32_t adjacent,
                         MirOperand count);
uint32_t wide_case(Lowering *lowering, WideReg value, const IrCase *entry, uint32_t bits);
void wide_copy(Lowering *lowering, WideReg destination, WideReg source);
void set_wide_result(Lowering *lowering, const IrInstruction *instruction, WideReg value);
void lower_word_product(Lowering *lowering, const IrInstruction *instruction);
void lower_wide_division(Lowering *lowering, const IrInstruction *instruction, uint32_t bits, Division outputs);
WideDivision wide_divide_words(Lowering *lowering, WideReg dividend, WideReg divisor, Division outputs);
bool lower_wide(Lowering *lowering, const IrInstruction *instruction);

#endif
