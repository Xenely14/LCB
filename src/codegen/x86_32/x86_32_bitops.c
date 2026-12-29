/* Bit counts and byte swaps over the active words of an i386 integer. */
#include "x86_32_lower.h"

static uint32_t count_zeros(Lowering *lowering, const uint32_t *words, uint32_t count,
                            uint32_t bits, bool leading) {
    uint32_t position = x86_32_number(lowering, leading ? UINT32_MAX : bits);
    uint32_t index;
    for (index = 0; index < count; index++) {
        uint32_t word = leading ? index : count - index - 1;
        uint32_t found = x86_32_new_reg(lowering);
        x86_32_emit(lowering, leading ? X86_32_BSR : X86_32_BSF, mir_reg(found), mir_reg(words[word]));
        /* LEA adds the word's bit offset and preserves the scan's zero flag. */
        if (word) found = x86_32_lea(lowering, mir_memory(found, word * 32));
        x86_32_emit(lowering, X86_32_CMOV, mir_reg(position), mir_reg(found))->condition = COND_NE;
    }
    if (leading)
        position = x86_32_binary(lowering, X86_32_SUB, x86_32_number(lowering, bits - 1), mir_reg(position));
    return position;
}

static void swap_bytes(Lowering *lowering, const uint32_t *words, uint32_t *result,
                       uint32_t count, uint32_t bits) {
    MirOperand none = {0};
    uint32_t index, padding = count * 32 - bits;
    for (index = 0; index < count; index++) {
        result[index] = x86_32_new_reg(lowering);
        x86_32_copy(lowering, result[index], words[count - index - 1]);
        x86_32_emit(lowering, X86_32_BSWAP, mir_reg(result[index]), none);
    }
    if (!padding) return;
    /* Reversal moved the unused top bytes below the value. Shift them out. */
    for (index = 0; index < count; index++) {
        result[index] = x86_32_binary(lowering, X86_32_SHR, result[index], mir_immediate(padding));
        if (index + 1 < count) {
            uint32_t adjacent = x86_32_binary(lowering, X86_32_SHL, result[index + 1], mir_immediate(32 - padding));
            result[index] = x86_32_binary(lowering, X86_32_OR, result[index], mir_reg(adjacent));
        }
    }
}

void x86_32_bit_operation(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t wide_bits = wide_integer_bits(lowering->compiler, instruction->type);
    uint32_t bits = wide_bits ? wide_bits : x86_32_bits(lowering, instruction->type);
    uint32_t count = x86_32_word_count(bits), result_count = 1, index;
    WordRegs input = {0}, output = {0};
    uint32_t *words = input.word, *result = output.word;

    if (!instruction->result) return;
    if (!count || count > 4) {
        compile_error(lowering->compiler, lowering->line, "invalid x86-32 bit operation width");
        return;
    }
    if (wide_bits)
        input = x86_32_wide_value(lowering, instruction->first, bits);
    else
        words[0] = x86_32_value(lowering, instruction->first, instruction->type);
    words[count - 1] = x86_32_extend_reg(lowering, words[count - 1], bits - (count - 1) * 32, false);

    if (instruction->opcode == IR_OP_BSWAP) {
        swap_bytes(lowering, words, result, count, bits);
        result_count = count;
    } else if (instruction->opcode == IR_OP_POPCOUNT) {
        result[0] = lower_popcount(lowering, words[0], 4);
        for (index = 1; index < count; index++) {
            uint32_t subtotal = lower_popcount(lowering, words[index], 4);
            result[0] = x86_32_binary(lowering, X86_32_ADD, result[0], mir_reg(subtotal));
        }
    } else {
        result[0] = count_zeros(lowering, words, count, bits, instruction->opcode == IR_OP_CLZ);
    }

    if (wide_bits) {
        if (result_count < count) {
            uint32_t zero = x86_32_number(lowering, 0);
            for (index = result_count; index < count; index++) result[index] = zero;
        }
        x86_32_set_wide(lowering, instruction->result, output);
    } else {
        x86_32_copy(lowering, lowering->local_registers[instruction->result], result[0]);
    }
}
