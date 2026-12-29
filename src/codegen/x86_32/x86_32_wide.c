/* i33..i128 use two to four consecutive 32-bit registers, low word first. */
#include "x86_32_lower.h"

static WordRegs wide_number(Lowering *lowering, Int128 number, uint32_t bits) {
    WordRegs result = {0};
    uint32_t count = x86_32_word_count(bits);
    for (uint32_t index = 0; index < count; index++) {
        uint64_t half = index < 2 ? number.low : number.high;
        result.word[index] = x86_32_number(lowering, (uint32_t)(half >> (32 * (index % 2))));
    }
    return result;
}

WordRegs x86_32_wide_value(Lowering *lowering, IrOperand operand, uint32_t bits) {
    Int128 value;
    if (!ir_is_constant(operand))
        return x86_32_wide_regs(lowering->local_registers[operand], x86_32_word_count(bits));
    if (wide_integer_constant(lowering->compiler, operand, &value))
        return wide_number(lowering, value, bits);
    compile_error(lowering->compiler, lowering->line,
                  "this constant is not supported yet for an integer wider than 32 bits");
    return (WordRegs){0};
}

void x86_32_wide_copy(Lowering *lowering, uint32_t destination, WordRegs source, uint32_t count) {
    for (uint32_t index = 0; index < count; index++)
        x86_32_copy(lowering, destination + index, source.word[index]);
}

void x86_32_set_wide(Lowering *lowering, IrOperand local, WordRegs value) {
    if (!local) return;
    IrType type = lowering->function->locals.data[local].type;
    uint32_t bits = wide_integer_bits(lowering->compiler, type);
    x86_32_wide_copy(lowering, lowering->local_registers[local], value, x86_32_word_count(bits));
}

void x86_32_set_pair(Lowering *lowering, IrOperand local, uint32_t low, uint32_t high) {
    x86_32_set_wide(lowering, local, (WordRegs){{low, high}});
}

/* Extend the partial top word first. Only widening, padded stores and
 * the division loop can require additional whole words. */
static WordRegs extend_wide(Lowering *lowering, WordRegs value, uint32_t bits, bool sign, uint32_t count) {
    uint32_t top = (bits - 1) / 32;
    uint32_t high = x86_32_extend_reg(lowering, value.word[top], bits - top * 32, sign);
    value.word[top] = high;
    if (top + 1 < count) {
        uint32_t fill = sign ? x86_32_binary(lowering, X86_32_SAR, high, mir_immediate(31))
                             : x86_32_number(lowering, 0);
        for (uint32_t index = top + 1; index < count; index++) value.word[index] = fill;
    }
    return value;
}

/* ADD and SUB start a carry chain. Logical instructions use the same
 * opcode on every word. */
static WordRegs binary_words(Lowering *lowering, int opcode, WordRegs left, WordRegs right, uint32_t count) {
    int next = opcode == X86_32_ADD ? X86_32_ADC : opcode == X86_32_SUB ? X86_32_SBB : opcode;
    WordRegs result = {0};
    for (uint32_t index = 0; index < count; index++)
        result.word[index] = x86_32_binary(lowering, index ? next : opcode, left.word[index],
                                           mir_reg(right.word[index]));
    return result;
}

/* Work from the low end for SHL and the high end for SHR. SHLD/SHRD
 * pull bits from the preceding word and leave the destination intact
 * when the count is a multiple of 32. */
static WordRegs shift(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    uint32_t count = x86_32_word_count(bits);
    bool left = instruction->opcode == IR_OP_SHL, sign = instruction->opcode == IR_OP_ASHR;
    WordRegs value = x86_32_wide_value(lowering, instruction->first, bits);
    uint32_t *words = value.word;
    uint32_t shifted[4], fill = 0, skip = 0, index, step;
    Int128 amount;
    MirOperand shift;

    if (!left)
        words[count - 1] = x86_32_extend_reg(lowering, words[count - 1], (bits - 1) % 32 + 1, sign);
    if (wide_integer_constant(lowering->compiler, instruction->second, &amount)) {
        skip = (amount.low >> 5) & 3;
        shift = mir_immediate(amount.low & 31);
    } else {
        x86_32_copy(lowering, ECX, x86_32_value(lowering, instruction->second, IR_I32));
        shift = mir_reg(ECX);
    }
    if (skip || shift.kind == MIR_REG)
        fill = sign ? x86_32_binary(lowering, X86_32_SAR, words[count - 1], mir_immediate(31))
                    : x86_32_number(lowering, 0);
    for (index = 0; index + skip < count; index++) {
        uint32_t source = left ? index : count - 1 - index;
        uint32_t word = words[source];
        if (shift.kind == MIR_REG || shift.immediate) {
            if (index == 0) {
                int opcode = left ? X86_32_SHL : sign ? X86_32_SAR : X86_32_SHR;
                word = x86_32_binary(lowering, opcode, word, shift);
            } else {
                uint32_t adjacent = words[left ? source - 1 : source + 1];
                word = x86_32_double_shift(lowering, left, word, adjacent, shift);
            }
        }
        shifted[index] = word;
    }
    /* A constant picks the source words directly. For a register count,
     * move whole words from the far end first so no input is overwritten. */
    if (shift.kind == MIR_REG) {
        for (step = 1; step < count; step *= 2) {
            x86_32_emit(lowering, X86_32_TEST, shift, mir_immediate(32 * step));
            for (index = count; index-- > 0;) {
                uint32_t source = index < step ? fill : shifted[index - step];
                x86_32_emit(lowering, X86_32_CMOV, mir_reg(shifted[index]), mir_reg(source))->condition =
                    COND_NE;
            }
        }
    }
    for (index = 0; index < count; index++)
        words[left ? index : count - 1 - index] = index < skip ? fill : shifted[index - skip];
    return value;
}

/* ---------------- multiply ---------------- */

/* Accumulate unsigned partial products through the last requested word. */
static void multiply_words(Lowering *lowering, WordRegs left, WordRegs right, uint32_t count,
                            uint32_t *product, uint32_t result_count) {
    uint32_t zero = x86_32_number(lowering, 0);
    uint32_t index, row, column;

    for (index = 0; index < result_count; index++) product[index] = zero;
    for (row = 0; row < count; row++) {
        for (column = 0; column < count && row + column < result_count; column++) {
            uint32_t offset = row + column;
            if (offset + 1 == result_count) {
                uint32_t low = x86_32_binary(lowering, X86_32_IMUL, left.word[row],
                                            mir_reg(right.word[column]));
                product[offset] = x86_32_binary(lowering, X86_32_ADD, product[offset], mir_reg(low));
                continue;
            }
            x86_32_copy(lowering, EAX, left.word[row]);
            x86_32_one_operand_math(lowering, X86_32_MUL1, right.word[column], BIT(EAX));
            product[offset] = x86_32_binary(lowering, X86_32_ADD, product[offset], mir_reg(EAX));
            product[offset + 1] = x86_32_binary(lowering, X86_32_ADC, product[offset + 1], mir_reg(EDX));
            for (index = offset + 2; index < result_count; index++)
                product[index] = x86_32_binary(lowering, X86_32_ADC, product[index], mir_immediate(0));
        }
    }
}

void x86_32_wide_binary(Lowering *lowering, const IrInstruction *instruction, int opcode, uint32_t bits) {
    uint32_t count = x86_32_word_count(bits);
    WordRegs left = x86_32_wide_value(lowering, instruction->first, bits);
    WordRegs right = x86_32_wide_value(lowering, instruction->second, bits);
    WordRegs result = {0};
    if (opcode == X86_32_IMUL)
        multiply_words(lowering, left, right, count, result.word, count);
    else
        result = binary_words(lowering, opcode, left, right, count);
    x86_32_set_wide(lowering, instruction->result, result);
}

/* ---------------- compare ---------------- */

/* Only the top word may need extension. Set flags directly so a switch
 * can branch without materializing and retesting a boolean. */
static int compare_wide(Lowering *lowering, int opcode, WordRegs left, WordRegs right, uint32_t bits) {
    uint32_t *first = left.word, *second = right.word;
    uint32_t top = (bits - 1) / 32, width = bits - top * 32;
    if (opcode == IR_OP_EQ || opcode == IR_OP_NE) {
        uint32_t difference = x86_32_binary(lowering, X86_32_XOR, first[top], mir_reg(second[top]));
        difference = x86_32_extend_reg(lowering, difference, width, false);
        for (uint32_t word = 0; word < top; word++) {
            uint32_t part = x86_32_binary(lowering, X86_32_XOR, first[word], mir_reg(second[word]));
            x86_32_emit(lowering, X86_32_OR, mir_reg(difference), mir_reg(part));
        }
        return opcode == IR_OP_EQ ? COND_E : COND_NE;
    }

    bool reverse, sign = ir_signed_order(opcode);
    int condition = x86_condition(lower_order_opcode(opcode, &reverse));
    first[top] = x86_32_extend_reg(lowering, first[top], width, sign);
    second[top] = x86_32_extend_reg(lowering, second[top], width, sign);
    const uint32_t *from = reverse ? second : first, *subtract = reverse ? first : second;
    x86_32_emit(lowering, X86_32_CMP, mir_reg(from[0]), mir_reg(subtract[0]));
    for (uint32_t word = 1; word <= top; word++)
        x86_32_binary(lowering, X86_32_SBB, from[word], mir_reg(subtract[word]));
    return condition;
}

static uint32_t or_words(Lowering *lowering, const uint32_t *words, uint32_t count) {
    uint32_t combined = words[0];
    for (uint32_t index = 1; index < count; index++)
        combined = x86_32_binary(lowering, X86_32_OR, combined, mir_reg(words[index]));
    return combined;
}

int x86_32_case_condition(Lowering *lowering, WordRegs value, const IrCase *entry, uint32_t bits) {
    Int128 span = ir_case_span(entry, bits);
    WordRegs start = wide_number(lowering, entry->low, bits);
    if (!span.low && !span.high) return compare_wide(lowering, IR_OP_EQ, value, start, bits);
    /* A range includes points reached within its span, modulo the type width. */
    WordRegs difference = binary_words(lowering, X86_32_SUB, value, start, x86_32_word_count(bits));
    return compare_wide(lowering, IR_OP_ULE, difference, wide_number(lowering, span, bits), bits);
}

/* Replicate the declared sign bit across a register. */
static uint32_t sign_word(Lowering *lowering, WordRegs value, uint32_t bits) {
    uint32_t top = (bits - 1) / 32;
    uint32_t word = x86_32_extend_reg(lowering, value.word[top], bits - 32 * top, true);
    return x86_32_binary(lowering, X86_32_SAR, word, mir_immediate(31));
}

static WordRegs product_high(Lowering *lowering, WordRegs left, WordRegs right, uint32_t bits,
                            bool is_signed, WordRegs *low) {
    uint32_t product[8], count = x86_32_word_count(bits);
    uint32_t word_offset = bits / 32, shift = bits % 32, index;
    WordRegs high = {0};

    left = extend_wide(lowering, left, bits, false, count);
    right = extend_wide(lowering, right, bits, false, count);
    multiply_words(lowering, left, right, count, product, 2 * count);
    *low = (WordRegs){{product[0], product[1], product[2], product[3]}};
    for (index = 0; index < count; index++) {
        uint32_t word = word_offset + index;
        high.word[index] = product[word];
        if (shift)
            high.word[index] = x86_32_double_shift(lowering, false, product[word], product[word + 1],
                                              mir_immediate(shift));
    }
    if (is_signed) {
        /* Each negative operand differs from its unsigned value by 2^bits.
         * Correct that term in the upper half of the product. */
        WordRegs operands[] = {left, right};
        for (index = 0; index < 2; index++) {
            uint32_t sign = sign_word(lowering, operands[index], bits);
            WordRegs mask = {{sign, sign, sign, sign}};
            WordRegs term = binary_words(lowering, X86_32_AND, operands[1 - index], mask, count);
            high = binary_words(lowering, X86_32_SUB, high, term, count);
        }
    }
    return high;
}

static void multiply_upper(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    bool is_signed = instruction->opcode == IR_OP_SMULH || instruction->opcode == IR_OP_SMULOF;
    bool check_overflow = instruction->opcode == IR_OP_SMULOF || instruction->opcode == IR_OP_UMULOF;
    WordRegs left, right, low, high;

    if (!instruction->result) return;
    left = x86_32_wide_value(lowering, instruction->first, bits);
    right = x86_32_wide_value(lowering, instruction->second, bits);
    high = product_high(lowering, left, right, bits, is_signed, &low);
    if (check_overflow) {
        uint32_t count = x86_32_word_count(bits);
        high = extend_wide(lowering, high, bits, is_signed, count);
        if (is_signed) {
            uint32_t sign = sign_word(lowering, low, bits);
            WordRegs expected = {{sign, sign, sign, sign}};
            high = binary_words(lowering, X86_32_XOR, high, expected, count);
        }
        or_words(lowering, high.word, count);
        x86_32_set_result(lowering, instruction, x86_32_flag_value(lowering, COND_NE));
    } else {
        x86_32_set_wide(lowering, instruction->result, high);
    }
}

/* Align the declared sign bit with bit 31 before the carry chain.
 * For ADC, ones in one operand's low padding propagate an incoming
 * carry through the gap. SBB propagates a borrow through two zeroes. */
static void add_sub_overflow(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    bool add = instruction->opcode == IR_OP_SADDOF || instruction->opcode == IR_OP_UADDOF;
    bool sign = instruction->opcode == IR_OP_SADDOF || instruction->opcode == IR_OP_SSUBOF;
    uint32_t count = x86_32_word_count(bits), top = count - 1, padding = count * 32 - bits;
    WordRegs left = x86_32_wide_value(lowering, instruction->first, bits);
    WordRegs right = x86_32_wide_value(lowering, instruction->second, bits);
    if (padding) {
        left.word[top] = x86_32_binary(lowering, X86_32_SHL, left.word[top], mir_immediate(padding));
        right.word[top] = x86_32_binary(lowering, X86_32_SHL, right.word[top], mir_immediate(padding));
        if (add)
            left.word[top] = x86_32_binary(lowering, X86_32_OR, left.word[top],
                                            mir_immediate((INT64_C(1) << padding) - 1));
    }
    binary_words(lowering, add ? X86_32_ADD : X86_32_SUB, left, right, count);
    x86_32_set_result(lowering, instruction, x86_32_flag_value(lowering, sign ? COND_O : COND_B));
}

/* ---------------- memory ---------------- */

WordRegs x86_32_load_words(Lowering *lowering, MirOperand source, uint32_t count) {
    WordRegs result = {0};
    for (uint32_t index = 0; index < count; index++) {
        result.word[index] = x86_32_new_reg(lowering);
        x86_32_emit(lowering, X86_32_MOV, mir_reg(result.word[index]), x86_32_at(source, 4 * index));
    }
    return result;
}

void x86_32_store_words(Lowering *lowering, MirOperand destination, WordRegs value,
                        uint32_t bits, uint32_t count) {
    value = extend_wide(lowering, value, bits, false, count);
    for (uint32_t index = 0; index < count; index++)
        x86_32_emit(lowering, X86_32_MOV, x86_32_at(destination, 4 * index), mir_reg(value.word[index]));
}

static bool lower_wide_bitcast(Lowering *lowering, const IrInstruction *instruction) {
    if (instruction->type == IR_F64) {
        MirOperand address = x86_32_float_address(lowering, instruction->first, IR_F64);
        x86_32_set_wide(lowering, instruction->result, x86_32_load_words(lowering, address, 2));
    } else if (instruction->extra == IR_F64) {
        if (instruction->result) {
            MirOperand destination = mir_memory(MIR_FRAME, lowering->x86.local_slots[instruction->result]);
            WordRegs value = x86_32_wide_value(lowering, instruction->first, 64);
            x86_32_store_words(lowering, destination, value, 64, 2);
        }
    } else {
        return false;
    }
    return true;
}

static bool convert(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    bool sign = instruction->opcode == IR_OP_SEXT;
    uint32_t to = wide_integer_bits(lowering->compiler, instruction->extra);
    if (!to) return false;
    WordRegs value = {0};
    if (bits) {
        value = x86_32_wide_value(lowering, instruction->first, bits);
    } else {
        value.word[0] = x86_32_value(lowering, instruction->first, instruction->type);
        bits = x86_32_bits(lowering, instruction->type);
    }
    if (bits < to) value = extend_wide(lowering, value, bits, sign, x86_32_word_count(to));
    x86_32_set_wide(lowering, instruction->result, value);
    return true;
}

static WordRegs select_wide(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    WordRegs chosen = x86_32_wide_value(lowering, instruction->second, bits);
    WordRegs base = x86_32_wide_value(lowering, instruction->third, bits);
    WordRegs result = {0};
    uint32_t condition = x86_32_value(lowering, instruction->first, IR_I1);
    x86_32_emit(lowering, X86_32_TEST, mir_reg(condition), mir_immediate(1));
    for (uint32_t index = 0; index < x86_32_word_count(bits); index++) {
        uint32_t word = x86_32_new_reg(lowering);
        x86_32_copy(lowering, word, base.word[index]);
        x86_32_emit(lowering, X86_32_CMOV, mir_reg(word), mir_reg(chosen.word[index]))->condition = COND_NE;
        result.word[index] = word;
    }
    return result;
}

static WordRegs new_words(Lowering *lowering, uint32_t count) {
    return x86_32_wide_regs(mir_new_regs(lowering->machine, MIR_INT, count), count);
}

static WordRegs apply_sign(Lowering *lowering, WordRegs value, uint32_t sign, uint32_t count) {
    WordRegs mask = {{sign, sign, sign, sign}};
    value = binary_words(lowering, X86_32_XOR, value, mask, count);
    return binary_words(lowering, X86_32_SUB, value, mask, count);
}

static void divide_step(Lowering *lowering, WordRegs quotient, WordRegs remainder,
                        WordRegs divisor, uint32_t count) {
    /* Shift one dividend bit into the remainder, making room in the quotient. */
    for (uint32_t index = 0; index < count - 1; index++)
        x86_32_emit(lowering, index ? X86_32_ADC : X86_32_ADD,
                    mir_reg(quotient.word[index]), mir_reg(quotient.word[index]));
    for (uint32_t index = 0; index < count; index++)
        x86_32_emit(lowering, X86_32_ADC, mir_reg(remainder.word[index]), mir_reg(remainder.word[index]));

    WordRegs reduced = binary_words(lowering, X86_32_SUB, remainder, divisor, count);
    /* SETcc writes a byte. Preserve carry for the following CMOVs. */
    uint32_t bit = x86_32_extend_reg(lowering, x86_32_flag_value(lowering, COND_AE), 8, false);
    for (uint32_t index = 0; index < count; index++)
        x86_32_emit(lowering, X86_32_CMOV, mir_reg(remainder.word[index]),
                    mir_reg(reduced.word[index]))->condition = COND_AE;
    x86_32_emit(lowering, X86_32_OR, mir_reg(quotient.word[0]), mir_reg(bit));
}

void x86_32_wide_division(Lowering *lowering, const IrInstruction *instruction, uint32_t bits, Division outputs) {
    uint32_t count = x86_32_word_count(bits), top = count - 1;
    WordRegs dividend = x86_32_wide_value(lowering, instruction->first, bits);
    WordRegs divisor = x86_32_wide_value(lowering, instruction->second, bits);
    WordRegs quotient = new_words(lowering, outputs.quotient ? count : top);
    WordRegs remainder = new_words(lowering, count);
    uint32_t quotient_sign = 0, remainder_sign = 0;
    dividend = extend_wide(lowering, dividend, bits, outputs.is_signed, count);
    divisor = extend_wide(lowering, divisor, bits, outputs.is_signed, count);
    if (outputs.is_signed) {
        remainder_sign = sign_word(lowering, dividend, count * 32);
        uint32_t right_sign = sign_word(lowering, divisor, count * 32);
        if (outputs.quotient)
            quotient_sign = x86_32_binary(lowering, X86_32_XOR, remainder_sign, mir_reg(right_sign));
        dividend = apply_sign(lowering, dividend, remainder_sign, count);
        divisor = apply_sign(lowering, divisor, right_sign, count);
    }

    uint32_t single = lower_new_block(lowering), prepare = lower_new_block(lowering);
    uint32_t loop = lower_new_block(lowering), done = lower_new_block(lowering);
    uint32_t zero = x86_32_number(lowering, 0);
    uint32_t high = or_words(lowering, divisor.word + 1, top);
    x86_32_emit(lowering, X86_32_TEST, mir_reg(high), mir_reg(high));
    lower_flag_branch(lowering, COND_E, single, prepare);

    /* Each DIV leaves a remainder smaller than the divisor in EDX.
     * With a zero divisor the first DIV traps as for a word division. */
    lowering->block = single;
    x86_32_copy(lowering, EDX, zero);
    for (uint32_t index = count; index-- > 0;) {
        x86_32_copy(lowering, EAX, dividend.word[index]);
        x86_32_one_operand_math(lowering, X86_32_DIV, divisor.word[0], BIT(EAX) | BIT(EDX));
        if (outputs.quotient) x86_32_copy(lowering, quotient.word[index], EAX);
    }
    if (outputs.remainder)
        x86_32_wide_copy(lowering, remainder.word[0], (WordRegs){{EDX, zero, zero, zero}}, count);
    lower_jump(lowering, done);

    /* A multiword divisor exceeds the dividend's top word. Seed the
     * remainder with it and skip the leading 32 zero quotient bits. */
    lowering->block = prepare;
    x86_32_wide_copy(lowering, quotient.word[0], dividend, top);
    if (outputs.quotient) x86_32_copy(lowering, quotient.word[top], zero);
    x86_32_wide_copy(lowering, remainder.word[0], (WordRegs){{dividend.word[top], zero, zero, zero}}, count);
    uint32_t rounds = x86_32_number(lowering, 32 * top);
    lower_jump(lowering, loop);

    lowering->block = loop;
    divide_step(lowering, quotient, remainder, divisor, count);
    x86_32_emit(lowering, X86_32_SUB, mir_reg(rounds), mir_immediate(1));
    lower_flag_branch(lowering, COND_NE, loop, done);

    lowering->block = done;
    if (outputs.quotient) {
        if (outputs.is_signed) quotient = apply_sign(lowering, quotient, quotient_sign, count);
        x86_32_set_wide(lowering, outputs.quotient->result, quotient);
    }
    if (outputs.remainder) {
        if (outputs.is_signed) remainder = apply_sign(lowering, remainder, remainder_sign, count);
        x86_32_set_wide(lowering, outputs.remainder->result, remainder);
    }
}

/* ---------------- dispatch ---------------- */

bool x86_32_lower_wide(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t bits = wide_integer_bits(lowering->compiler, instruction->type);
    int opcode = instruction->opcode;
    switch (opcode) {
    case IR_OP_ZEXT: case IR_OP_SEXT: case IR_OP_TRUNC: case IR_OP_PTRTOINT:
        return convert(lowering, instruction, bits);
    case IR_OP_BITCAST: return lower_wide_bitcast(lowering, instruction);
    }
    if (!bits) return false;
    WordRegs result;
    switch (opcode) {
    case IR_OP_SHL: case IR_OP_LSHR: case IR_OP_ASHR:
        result = shift(lowering, instruction, bits);
        break;
    case IR_OP_COPY: result = x86_32_wide_value(lowering, instruction->first, bits); break;
    case IR_OP_LOAD: {
        MirOperand memory = x86_32_address(lowering, instruction->first);
        result = x86_32_load_words(lowering, memory, bits <= 64 ? 2 : 4);
        break;
    }
    case IR_OP_STORE: {
        MirOperand memory = x86_32_address(lowering, instruction->second);
        WordRegs value = x86_32_wide_value(lowering, instruction->first, bits);
        x86_32_store_words(lowering, memory, value, bits, bits <= 64 ? 2 : 4);
        return true;
    }
    case IR_OP_SELECT: result = select_wide(lowering, instruction, bits); break;
    case IR_OP_SADDOF: case IR_OP_UADDOF: case IR_OP_SSUBOF: case IR_OP_USUBOF:
        add_sub_overflow(lowering, instruction, bits);
        return true;
    case IR_OP_SMULH: case IR_OP_UMULH: case IR_OP_SMULOF: case IR_OP_UMULOF:
        multiply_upper(lowering, instruction, bits);
        return true;
    default: {
        if (opcode < IR_OP_EQ || opcode > IR_OP_UGE) return false;
        WordRegs left = x86_32_wide_value(lowering, instruction->first, bits);
        WordRegs right = x86_32_wide_value(lowering, instruction->second, bits);
        int condition = compare_wide(lowering, opcode, left, right, bits);
        x86_32_set_result(lowering, instruction, x86_32_flag_value(lowering, condition));
        return true;
    }
    }
    x86_32_set_wide(lowering, instruction->result, result);
    return true;
}
