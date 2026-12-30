/* Building machine IR. Only instruction selection interprets opcodes. */
#include "mir.h"

uint32_t mir_new_reg(MirFunction *function, int reg_class) {
    VECTOR_PUSH(&function->arena, function->classes, (uint8_t)reg_class);
    return MIR_PHYSICAL_COUNT + function->classes.length - 1;
}

int64_t mir_slot(MirFunction *function, uint64_t size, uint64_t align) {
    function->frame_size = round_up(function->frame_size + size, align);
    return -(int64_t)function->frame_size;
}

uint32_t mir_new_block(MirFunction *function) {
    MirBlock block = {0};
    VECTOR_PUSH(&function->arena, function->blocks, block);
    return function->blocks.length - 1;
}

MirInstruction *mir_emit(MirFunction *function, uint32_t block_index, int opcode, int width,
                         MirOperand destination, MirOperand source) {
    MirBlock *block = &function->blocks.data[block_index];
    MirInstruction instruction = {0};
    instruction.opcode = (uint16_t)opcode;
    instruction.width = (uint8_t)width;
    instruction.operands[0] = destination;
    instruction.operands[1] = source;
    VECTOR_PUSH(&function->arena, block->instructions, instruction);
    return &block->instructions.data[block->instructions.length - 1];
}

/* RV64 conditional branches test a register in operand 0. */
static MirOperand *branch_target(MirInstruction *instruction) {
    MirOperand *operands = instruction->operands;
    return operands[0].kind == MIR_BLOCK ? operands : operands + 1;
}

/* Keep both successors for liveness, but let execution fall through to
 * the next block. On every target adjacent condition codes are inverses. */
static void fallthrough(MirBlock *block, uint32_t next, int jump, int branch) {
    uint32_t count = block->instructions.length;
    if (!count) return;
    MirInstruction *last = &block->instructions.data[count - 1];
    if (last->opcode != jump) return;
    if (last->operands[0].immediate != next) {
        if (count < 2) return;
        MirInstruction *previous = last - 1;
        if (previous->opcode != branch) return;
        MirOperand *target = branch_target(previous);
        if (target->immediate != next) return;
        previous->condition ^= 1;
        *target = last->operands[0];
    }
    block->instructions.length--;
}

void mir_link_blocks(MirFunction *function, const uint32_t *block_starts, int jump, int branch) {
    function->jump = (uint16_t)jump;
    for (uint32_t index = 0; index < function->blocks.length; index++) {
        MirBlock *block = &function->blocks.data[index];
        for (uint32_t position = 0; position < block->instructions.length; position++) {
            MirInstruction *instruction = &block->instructions.data[position];
            if (instruction->opcode != jump && instruction->opcode != branch) continue;
            MirOperand *target = branch_target(instruction);
            if (target->immediate < 0) target->immediate = block_starts[-target->immediate - 1];
            VECTOR_PUSH(&function->arena, block->successors, (uint32_t)target->immediate);
        }
        fallthrough(block, index + 1, jump, branch);
    }
}

int mir_saved_registers(uint8_t *saved, uint64_t mask) {
    int count = 0;
    for (uint32_t reg = 0; reg < MIR_PHYSICAL_COUNT; reg++)
        if (mask & MIR_BIT(reg)) saved[count++] = (uint8_t)reg;
    return count;
}
