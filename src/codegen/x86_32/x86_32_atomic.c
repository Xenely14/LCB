/* Aligned x86 loads acquire and stores release. A fence after a sequentially
 * consistent store orders later loads. Locked RMWs provide full ordering. */
#include "x86_32_lower.h"

static uint32_t load_word(Lowering *lowering, MirOperand source, int size) {
    int opcode = size == 1 ? X86_32_MOVZX8 : size == 2 ? X86_32_MOVZX16 : X86_32_MOV;
    uint32_t result = x86_32_new_reg(lowering);
    x86_32_emit(lowering, opcode, mir_reg(result), source);
    return result;
}

static int arithmetic_opcode(int opcode) {
    switch (opcode) {
    case IR_OP_ATOMIC_ADD: return X86_32_ADD;
    case IR_OP_ATOMIC_SUB: return X86_32_SUB;
    case IR_OP_ATOMIC_AND: return X86_32_AND;
    case IR_OP_ATOMIC_OR: return X86_32_OR;
    default: return X86_32_XOR;
    }
}

static void exchange_word(Lowering *lowering, MirOperand location, uint32_t replacement, int size) {
    MirInstruction *exchange = x86_32_emit(lowering, X86_32_CMPXCHG, location, mir_reg(replacement));
    exchange->width = (uint8_t)size;
    exchange->implicit_uses = exchange->implicit_definitions = BIT(EAX);
}

static uint32_t update_word(Lowering *lowering, const IrInstruction *instruction,
                            MirOperand location, int size) {
    uint32_t operand = x86_32_value(lowering, instruction->second, instruction->type);
    uint32_t value;

    if (instruction->opcode == IR_OP_ATOMIC_ADD || instruction->opcode == IR_OP_ATOMIC_SUB ||
        instruction->opcode == IR_OP_ATOMIC_XCHG) {
        int opcode = instruction->opcode == IR_OP_ATOMIC_XCHG ? X86_32_XCHG : X86_32_XADD;
        if (instruction->opcode == IR_OP_ATOMIC_SUB) {
            value = x86_32_binary(lowering, X86_32_SUB, x86_32_number(lowering, 0), mir_reg(operand));
        } else {
            value = x86_32_new_reg(lowering);
            x86_32_copy(lowering, value, operand);
        }
        x86_32_emit(lowering, opcode, location, mir_reg(value))->width = (uint8_t)size;
        return value;
    }

    uint32_t retry = lower_new_block(lowering), done = lower_new_block(lowering);
    uint32_t old = load_word(lowering, location, size);
    lower_jump(lowering, retry);
    lowering->block = retry;
    value = x86_32_binary(lowering, arithmetic_opcode(instruction->opcode), old, mir_reg(operand));
    x86_32_copy(lowering, EAX, old);
    exchange_word(lowering, location, value, size);
    x86_32_copy(lowering, old, EAX);
    lower_flag_branch(lowering, COND_NE, retry, done);
    lowering->block = done;
    return old;
}

/* A single aligned movq accesses all eight bytes, including for a load
 * from read-only memory. XMM0 is scratch for the two adjacent moves. */
static void move_pair(Lowering *lowering, MirOperand destination, MirOperand source) {
    MirOperand none = {0};
    x86_32_emit(lowering, X86_32_MOVQ_TO_XMM0, source, none);
    x86_32_emit(lowering, X86_32_MOVQ_FROM_XMM0, destination, none);
}

static void save_pair(Lowering *lowering, MirOperand slot, WordRegs value) {
    x86_32_emit(lowering, X86_32_MOV, slot, mir_reg(value.word[0]));
    x86_32_emit(lowering, X86_32_MOV, x86_32_at(slot, 4), mir_reg(value.word[1]));
}

static void exchange_pair(Lowering *lowering, MirOperand location) {
    MirOperand none = {0};
    MirInstruction *exchange = x86_32_emit(lowering, X86_32_CMPXCHG8B, location, none);
    exchange->implicit_uses = BIT(EAX) | BIT(EDX) | BIT(EBX) | BIT(ECX);
    exchange->implicit_definitions = BIT(EAX) | BIT(EDX);
}

static void update_pair(Lowering *lowering, const IrInstruction *instruction, MirOperand location,
                        MirOperand slot) {
    uint32_t retry = lower_new_block(lowering), done = lower_new_block(lowering);
    bool exchange = instruction->opcode == IR_OP_ATOMIC_XCHG;
    int low_opcode = exchange ? X86_32_MOV : arithmetic_opcode(instruction->opcode);
    int high_opcode = low_opcode == X86_32_ADD ? X86_32_ADC : low_opcode == X86_32_SUB ? X86_32_SBB : low_opcode;

    save_pair(lowering, slot, x86_32_wide_value(lowering, instruction->second, 64));
    /* These loads provide a candidate. The locked exchange validates both words. */
    x86_32_emit(lowering, X86_32_MOV, mir_reg(EAX), location);
    x86_32_emit(lowering, X86_32_MOV, mir_reg(EDX), x86_32_at(location, 4));
    lower_jump(lowering, retry);
    lowering->block = retry;
    if (!exchange) {
        x86_32_copy(lowering, EBX, EAX);
        x86_32_copy(lowering, ECX, EDX);
    }
    x86_32_emit(lowering, low_opcode, mir_reg(EBX), slot);
    x86_32_emit(lowering, high_opcode, mir_reg(ECX), x86_32_at(slot, 4));
    exchange_pair(lowering, location);
    lower_flag_branch(lowering, COND_NE, retry, done);
    lowering->block = done;
}

static void atomic_pair(Lowering *lowering, const IrInstruction *instruction) {
    IrOperand pointer = instruction->opcode == IR_OP_ATOMIC_STORE ? instruction->second : instruction->first;
    MirOperand location = x86_32_address(lowering, pointer);
    if (instruction->opcode == IR_OP_ATOMIC_LOAD) {
        MirOperand slot = mir_memory(MIR_FRAME, mir_slot(lowering->machine, 8, 8));
        move_pair(lowering, slot, location);
        if (instruction->result) {
            uint32_t low = load_word(lowering, slot, 4);
            uint32_t high = load_word(lowering, x86_32_at(slot, 4), 4);
            x86_32_set_pair(lowering, instruction->result, low, high);
        }
    } else if (instruction->opcode == IR_OP_ATOMIC_STORE) {
        MirOperand slot = mir_memory(MIR_FRAME, mir_slot(lowering->machine, 8, 8));
        save_pair(lowering, slot, x86_32_wide_value(lowering, instruction->first, 64));
        move_pair(lowering, location, slot);
        if (instruction->mode == IR_ORDER_SEQCST) x86_32_emit0(lowering, X86_32_MFENCE);
    } else {
        /* cmpxchg8b fixes all four allocatable registers. Keep its address in esi. */
        x86_32_emit(lowering, X86_32_LEA, mir_reg(ESI), location);
        location = mir_memory(ESI, 0);
        if (instruction->opcode == IR_OP_CMPXCHG) {
            WordRegs expected = x86_32_wide_value(lowering, instruction->second, 64);
            WordRegs replacement = x86_32_wide_value(lowering, instruction->third, 64);
            x86_32_copy(lowering, EAX, expected.word[0]);
            x86_32_copy(lowering, EDX, expected.word[1]);
            x86_32_copy(lowering, EBX, replacement.word[0]);
            x86_32_copy(lowering, ECX, replacement.word[1]);
            exchange_pair(lowering, location);
        } else {
            MirOperand slot = mir_memory(MIR_FRAME, mir_slot(lowering->machine, 8, 4));
            update_pair(lowering, instruction, location, slot);
        }
        x86_32_set_pair(lowering, instruction->result, EAX, EDX);
    }
}

void x86_32_atomic(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t result;
    int size;
    MirOperand location;

    if (instruction->opcode == IR_OP_FENCE) {
        if (instruction->mode == IR_ORDER_SEQCST) x86_32_emit0(lowering, X86_32_MFENCE);
        return;
    }
    if (wide_integer_bits(lowering->compiler, instruction->type)) {
        atomic_pair(lowering, instruction);
        return;
    }
    size = (int)(x86_32_bits(lowering, instruction->type) / 8);
    if (instruction->opcode == IR_OP_ATOMIC_STORE) {
        int opcode = size == 1 ? X86_32_MOVB : size == 2 ? X86_32_MOVW : X86_32_MOV;
        uint32_t value = x86_32_value(lowering, instruction->first, instruction->type);
        location = x86_32_address(lowering, instruction->second);
        x86_32_emit(lowering, opcode, location, mir_reg(value));
        if (instruction->mode == IR_ORDER_SEQCST) x86_32_emit0(lowering, X86_32_MFENCE);
        return;
    }
    location = x86_32_address(lowering, instruction->first);
    if (instruction->opcode == IR_OP_ATOMIC_LOAD) {
        result = load_word(lowering, location, size);
    } else if (instruction->opcode == IR_OP_CMPXCHG) {
        uint32_t expected = x86_32_value(lowering, instruction->second, instruction->type);
        uint32_t replacement = x86_32_value(lowering, instruction->third, instruction->type);
        x86_32_copy(lowering, EAX, expected);
        exchange_word(lowering, location, replacement, size);
        result = EAX;
    } else {
        result = update_word(lowering, instruction, location, size);
    }
    if (instruction->result) x86_32_copy(lowering, lowering->local_registers[instruction->result], result);
}
