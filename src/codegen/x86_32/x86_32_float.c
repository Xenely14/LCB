/* Keep the x87 stack empty between IR instructions. Float locals live
 * in frame slots, literals in the constant pool. Arithmetic and casts
 * load operands and pop the result to memory at its declared precision.
 * Plain moves copy bits through integer registers. The call ABI uses
 * ST(0) for floating-point results.
 *
 * Truncating integer stores (fisttp) require SSE3. Comparisons use
 * fucomip/fcomip to set EFLAGS directly. */
#include "x86_32_lower.h"

uint32_t x86_32_float_bits(IrType type) {
    if (type == IR_F32) return 32;
    if (type == IR_F64) return 64;
    return 0;
}

MirOperand x86_32_float_address(Lowering *lowering, IrOperand operand, IrType type) {
    Compiler *compiler = lowering->compiler;
    if (!ir_is_constant(operand)) return mir_memory(MIR_FRAME, lowering->x86.local_slots[operand]);
    double value = ir_constant(compiler->module, operand)->float_value;
    return x86_32_local_address(lowering, pool_float(compiler, value, x86_32_float_bits(type) / 8));
}

/* Move the representation intact, including NaN payloads. */
void x86_32_float_copy(Lowering *lowering, MirOperand destination, MirOperand source, uint32_t bits) {
    for (uint32_t offset = 0; offset < bits / 8; offset += 4) {
        uint32_t word = x86_32_new_reg(lowering);
        x86_32_emit(lowering, X86_32_MOV, mir_reg(word), x86_32_at(source, offset));
        x86_32_emit(lowering, X86_32_MOV, x86_32_at(destination, offset), mir_reg(word));
    }
}

static void set_float_result(Lowering *lowering, const IrInstruction *instruction, uint32_t bits) {
    MirOperand none = {0};
    if (!instruction->result) { /* still must clear what was pushed */
        x86_32_emit0(lowering, X86_32_FSTP0);
        return;
    }
    x86_32_emit(lowering, bits == 32 ? X86_32_FSTPS : X86_32_FSTPL,
               mir_memory(MIR_FRAME, lowering->x86.local_slots[instruction->result]), none);
}

static void fld(Lowering *lowering, MirOperand address, uint32_t bits) {
    MirOperand none = {0};
    x86_32_emit(lowering, bits == 32 ? X86_32_FLDS : X86_32_FLDL, address, none);
}

/* ---------------- arithmetic ---------------- */

static void lower_float_binary(Lowering *lowering, const IrInstruction *instruction, int op32,
                               int op64) {
    uint32_t bits = x86_32_float_bits(instruction->type);
    MirOperand left = x86_32_float_address(lowering, instruction->first, instruction->type);
    MirOperand right = x86_32_float_address(lowering, instruction->second, instruction->type);
    MirOperand none = {0};
    fld(lowering, left, bits);
    x86_32_emit(lowering, bits == 32 ? op32 : op64, right, none);
    set_float_result(lowering, instruction, bits);
}

static void lower_float_negate(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t bits = x86_32_float_bits(instruction->type);
    fld(lowering, x86_32_float_address(lowering, instruction->first, instruction->type), bits);
    x86_32_emit0(lowering, X86_32_FCHS);
    set_float_result(lowering, instruction, bits);
}

static void lower_float_compare(Lowering *lowering, const IrInstruction *instruction) {
    int opcode = instruction->opcode;
    uint32_t bits = x86_32_float_bits(instruction->type);
    MirOperand left = x86_32_float_address(lowering, instruction->first, instruction->type);
    MirOperand right = x86_32_float_address(lowering, instruction->second, instruction->type);
    bool reverse = lower_reverse_float(opcode);

    /* FUCOMIP compares the last value pushed with the previous one. */
    fld(lowering, reverse ? left : right, bits);
    fld(lowering, reverse ? right : left, bits);
    x86_32_emit0(lowering, X86_32_FUCOMIP);
    x86_32_emit0(lowering, X86_32_FSTP0);

    uint32_t value = x86_32_flag_value(lowering, x86_condition(opcode));
    if (!x86_single_condition(opcode)) {
        bool equal = opcode == IR_OP_FEQ;
        uint32_t parity = x86_32_flag_value(lowering, equal ? COND_NP : COND_P);
        value = x86_32_binary(lowering, equal ? X86_32_AND : X86_32_OR, value, mir_reg(parity));
    }
    x86_32_set_result(lowering, instruction, value);
}

/* ---------------- conversions ---------------- */

/* f32<->f64: free on x87 -- every value is already at full precision
 * internally, so a differently-sized load followed by a differently-sized
 * store already rounds exactly the way a dedicated instruction would. */
static void lower_float_convert(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t from_bits = x86_32_float_bits(instruction->type),
            to_bits = x86_32_float_bits(instruction->extra);
    fld(lowering, x86_32_float_address(lowering, instruction->first, instruction->type), from_bits);
    set_float_result(lowering, instruction, to_bits);
}

/* An x87 implementation backed by binary64 can round a 64-bit integer
 * twice on its way to f32. For magnitudes above 2^53 keep the discarded
 * bits as a single sticky bit. The result is exact in binary64, and the
 * sticky bit lies below every possible rounding midpoint for f32. */
static uint32_t prepare_single(Lowering *lowering, uint32_t low, uint32_t high) {
    const int32_t step = 1 << (64 - 53);
    const int32_t limit = 1 << (53 - 32);
    uint32_t aligned = x86_32_binary(lowering, X86_32_AND, low, mir_immediate(-step));
    uint32_t odd = x86_32_binary(lowering, X86_32_OR, aligned, mir_immediate(step));
    x86_32_emit(lowering, X86_32_TEST, mir_reg(low), mir_immediate(step - 1));
    x86_32_emit(lowering, X86_32_CMOV, mir_reg(aligned), mir_reg(odd))->condition = COND_NE;

    /* Keep smaller positive and negative integers unchanged. */
    uint32_t biased = x86_32_binary(lowering, X86_32_ADD, high, mir_immediate(limit));
    x86_32_emit(lowering, X86_32_CMP, mir_reg(biased), mir_immediate(2 * limit));
    x86_32_emit(lowering, X86_32_CMOV, mir_reg(aligned), mir_reg(low))->condition = COND_B;
    return aligned;
}

/* Wider casts have already been expanded by expand_wide_float_casts.
 * x87 accepts signed inputs. Zero-extend unsigned i32 to the next size. */
static void lower_int_to_float(Lowering *lowering, const IrInstruction *instruction) {
    IrType from = instruction->type;
    bool sign = instruction->opcode == IR_OP_SITOFP;
    uint32_t bits = wide_integer_bits(lowering->compiler, from);
    uint32_t dest_bits = x86_32_float_bits(instruction->extra);
    bool scale = !sign && bits == 64;
    bool pair = bits || (!sign && x86_32_bits(lowering, from) == 32);
    uint32_t size = pair ? 8 : 4;
    MirOperand slot = mir_memory(MIR_FRAME, mir_slot(lowering->machine, size, size));
    uint32_t low, high = 0;

    if (bits) {
        WordRegs value = x86_32_wide_value(lowering, instruction->first, bits);
        low = value.word[0];
        high = x86_32_extend_reg(lowering, value.word[1], bits - 32, sign);
    } else {
        low = x86_32_extended(lowering, instruction->first, from, sign);
        if (pair) high = x86_32_number(lowering, 0);
    }
    if (scale) {
        /* Halve only inputs with the sign bit set. Preserve the discarded
         * bit in the low bit so a value just above a tie still rounds up. */
        uint32_t sticky = x86_32_binary(lowering, X86_32_AND, low, mir_immediate(1));
        x86_32_copy(lowering, EDX, high);
        x86_32_copy(lowering, ECX, high);
        x86_32_emit(lowering, X86_32_SHR, mir_reg(ECX), mir_immediate(31));
        low = x86_32_double_shift(lowering, false, low, EDX, mir_reg(ECX));
        x86_32_emit(lowering, X86_32_SHR, mir_reg(EDX), mir_reg(ECX));
        x86_32_emit(lowering, X86_32_OR, mir_reg(low), mir_reg(sticky));
        high = EDX;
    }
    if (dest_bits == 32 && bits > 53) low = prepare_single(lowering, low, high);
    x86_32_emit(lowering, X86_32_MOV, slot, mir_reg(low));
    if (pair) x86_32_emit(lowering, X86_32_MOV, x86_32_at(slot, 4), mir_reg(high));
    x86_32_emit(lowering, pair ? X86_32_FILDQ : X86_32_FILDL, slot, (MirOperand){0});
    set_float_result(lowering, instruction, dest_bits);
    if (scale && instruction->result) {
        /* Restore the exponent after rounding once to the destination precision. */
        int64_t address = lowering->x86.local_slots[instruction->result] + dest_bits / 8 - 4;
        x86_32_emit(lowering, X86_32_SHL, mir_reg(ECX), mir_immediate(dest_bits == 32 ? 23 : 20));
        x86_32_emit(lowering, X86_32_ADD, mir_memory(MIR_FRAME, address), mir_reg(ECX));
    }
}

static void lower_float_to_int(Lowering *lowering, const IrInstruction *instruction) {
    IrType to = instruction->extra;
    bool is_unsigned = instruction->opcode == IR_OP_FPTOUI;
    uint32_t bits = wide_integer_bits(lowering->compiler, to);
    uint32_t src_bits = x86_32_float_bits(instruction->type);
    bool pair = bits || (is_unsigned && x86_32_bits(lowering, to) == 32);
    uint32_t size = pair ? 8 : 4;
    MirOperand slot = mir_memory(MIR_FRAME, mir_slot(lowering->machine, size, size));
    MirOperand source = x86_32_float_address(lowering, instruction->first, instruction->type);
    uint32_t low;

    fld(lowering, source, src_bits);
    if (is_unsigned && bits == 64) {
        /* Values in [2^63, 2^64) are integers. Subtracting 2^64 is exact
         * and gives the signed value with the same two's-complement bits. */
        int32_t threshold = src_bits == 32 ? 0x5f000000 : 0x43e00000; /* high word of 2^63 */
        uint32_t offset = x86_32_number(lowering, 0);
        uint32_t modulus = x86_32_number(lowering, 0x5f800000); /* 2^64 as f32 */
        x86_32_emit(lowering, X86_32_CMP, x86_32_at(source, src_bits / 8 - 4), mir_immediate(threshold));
        x86_32_emit(lowering, X86_32_CMOV, mir_reg(offset), mir_reg(modulus))->condition = COND_GE;
        x86_32_emit(lowering, X86_32_MOV, slot, mir_reg(offset));
        x86_32_emit(lowering, X86_32_FSUBS, slot, (MirOperand){0});
    }
    x86_32_emit(lowering, pair ? X86_32_FISTTPQ : X86_32_FISTTPL, slot, (MirOperand){0});
    if (!instruction->result) return;
    low = x86_32_new_reg(lowering);
    x86_32_emit(lowering, X86_32_MOV, mir_reg(low), slot);
    if (bits) {
        uint32_t high = x86_32_new_reg(lowering);
        x86_32_emit(lowering, X86_32_MOV, mir_reg(high), x86_32_at(slot, 4));
        x86_32_set_pair(lowering, instruction->result, low, high);
    } else {
        x86_32_set_result(lowering, instruction, low);
    }
}

/* Move the four raw bytes of an f32/i32 bitcast. x86_32_wide.c handles the
 * two-word case. */
static void lower_float_bitcast(Lowering *lowering, const IrInstruction *instruction) {
    IrType from = instruction->type;
    if (ir_type_is_float(from)) { /* f32 -> i32: read the 4 raw bytes as an ordinary integer */
        MirOperand address = x86_32_float_address(lowering, instruction->first, from);
        uint32_t result = x86_32_new_reg(lowering);
        x86_32_emit(lowering, X86_32_MOV, mir_reg(result), address);
        x86_32_set_result(lowering, instruction, result);
    } else if (instruction->result) { /* i32 -> f32: write the operand's raw bits into the result's slot */
        uint32_t value = x86_32_value(lowering, instruction->first, from);
        x86_32_emit(lowering, X86_32_MOV, mir_memory(MIR_FRAME, lowering->x86.local_slots[instruction->result]),
                   mir_reg(value));
    }
}

/* ---------------- copy, select, load, store: raw bytes, no FPU ---------------- */

static void lower_float_copy_value(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t bits = x86_32_float_bits(instruction->type);
    MirOperand source = x86_32_float_address(lowering, instruction->first, instruction->type);
    if (!instruction->result) return;
    x86_32_float_copy(lowering, mir_memory(MIR_FRAME, lowering->x86.local_slots[instruction->result]),
                      source, bits);
}

static void lower_float_select(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t bits = x86_32_float_bits(instruction->type);
    MirOperand if_true, if_false, result_memory;
    uint32_t true_block, false_block, done_block;
    if (!instruction->result) return; /* select is pure: nothing to do if unused */
    if_true = x86_32_float_address(lowering, instruction->second, instruction->type);
    if_false = x86_32_float_address(lowering, instruction->third, instruction->type);
    result_memory = mir_memory(MIR_FRAME, lowering->x86.local_slots[instruction->result]);
    true_block = lower_new_block(lowering);
    false_block = lower_new_block(lowering);
    done_block = lower_new_block(lowering);
    x86_32_emit(lowering, X86_32_TEST, mir_reg(x86_32_value(lowering, instruction->first, IR_I1)),
               mir_immediate(1));
    lower_flag_branch(lowering, COND_NE, true_block, false_block);
    lowering->block = true_block;
    x86_32_float_copy(lowering, result_memory, if_true, bits);
    lower_jump(lowering, done_block);
    lowering->block = false_block;
    x86_32_float_copy(lowering, result_memory, if_false, bits);
    lower_jump(lowering, done_block);
    lowering->block = done_block;
}

static void lower_float_load(Lowering *lowering, const IrInstruction *instruction) {
    MirOperand memory = x86_32_address(lowering, instruction->first);
    uint32_t bits = x86_32_float_bits(instruction->type);
    int64_t slot = instruction->result ? lowering->x86.local_slots[instruction->result]
                                       : mir_slot(lowering->machine, bits / 8, bits / 8);
    x86_32_float_copy(lowering, mir_memory(MIR_FRAME, slot), memory, bits);
}

static void lower_float_store(Lowering *lowering, const IrInstruction *instruction) {
    MirOperand memory = x86_32_address(lowering, instruction->second);
    uint32_t bits = x86_32_float_bits(instruction->type);
    MirOperand source = x86_32_float_address(lowering, instruction->first, instruction->type);
    x86_32_float_copy(lowering, memory, source, bits);
}

/* ---------------- dispatch ---------------- */

bool x86_32_lower_float(Lowering *lowering, const IrInstruction *instruction) {
    switch (instruction->opcode) {
    case IR_OP_FADD: lower_float_binary(lowering, instruction, X86_32_FADDS, X86_32_FADDL); return true;
    case IR_OP_FSUB: lower_float_binary(lowering, instruction, X86_32_FSUBS, X86_32_FSUBL); return true;
    case IR_OP_FMUL: lower_float_binary(lowering, instruction, X86_32_FMULS, X86_32_FMULL); return true;
    case IR_OP_FDIV: lower_float_binary(lowering, instruction, X86_32_FDIVS, X86_32_FDIVL); return true;
    case IR_OP_FNEG: lower_float_negate(lowering, instruction); return true;
    case IR_OP_FEQ:
    case IR_OP_FNE:
    case IR_OP_FLT:
    case IR_OP_FLE:
    case IR_OP_FGT:
    case IR_OP_FGE:
    case IR_OP_FORD:
    case IR_OP_FUNO: lower_float_compare(lowering, instruction); return true;
    case IR_OP_FPEXT:
    case IR_OP_FPTRUNC: lower_float_convert(lowering, instruction); return true;
    case IR_OP_SITOFP:
    case IR_OP_UITOFP: lower_int_to_float(lowering, instruction); return true;
    case IR_OP_FPTOSI:
    case IR_OP_FPTOUI: lower_float_to_int(lowering, instruction); return true;
    case IR_OP_BITCAST:
        if (!ir_type_is_float(instruction->type) && !ir_type_is_float(instruction->extra)) return false;
        lower_float_bitcast(lowering, instruction);
        return true;
    case IR_OP_COPY:
        if (!x86_32_float_bits(instruction->type)) return false;
        lower_float_copy_value(lowering, instruction);
        return true;
    case IR_OP_SELECT:
        if (!x86_32_float_bits(instruction->type)) return false;
        lower_float_select(lowering, instruction);
        return true;
    case IR_OP_LOAD:
        if (!ir_type_is_float(instruction->type)) return false;
        lower_float_load(lowering, instruction);
        return true;
    case IR_OP_STORE:
        if (!ir_type_is_float(instruction->type)) return false;
        lower_float_store(lowering, instruction);
        return true;
    default: return false;
    }
}
