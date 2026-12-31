/* Encode allocated RV64G instructions and their ELF relocations. */
#include <string.h>

#include "codegen/asm_text.h"
#include "codegen/data.h"
#include "riscv64.h"
#include "riscv64_encode.h"
#include "link/riscv64_link.h"
#include "object/bytes.h"

typedef struct {
    size_t offset;
    uint32_t block;
    uint8_t words;
    bool conditional;
} BranchFixup;

typedef struct {
    Object *object;
    ObjSection *text;
    Arena *scratch;
    Riscv64Frame frame;
    size_t position;
    uint32_t section_index, branch_index;
    bool measuring;
    VECTOR(BranchFixup) branches;
} Encoder;

static void emit_word(Encoder *encoder, uint32_t word) {
    if (!encoder->measuring) buffer_u32(&encoder->text->data, word);
    encoder->position += 4;
}

static uint32_t registers(uint32_t opcode, uint32_t result, uint32_t first, uint32_t second) {
    return opcode | (result & 31) << 7 | (first & 31) << 15 | (second & 31) << 20;
}

static void emit_immediate_word(Encoder *encoder, uint32_t opcode, uint32_t result, uint32_t base, int64_t value) {
    emit_word(encoder, registers(opcode, result, base, ZERO) | (uint32_t)value << 20);
}

static void emit_constant(Encoder *encoder, uint32_t reg, uint64_t value) {
    int32_t low = (int32_t)((value & 0xfff) ^ 0x800) - 0x800;
    uint64_t high = value - (uint64_t)low;
    if (value == (uint64_t)(int64_t)low) {
        emit_immediate_word(encoder, 0x13, reg, ZERO, low); /* addi */
    } else if (value < UINT64_C(0x80000000) || value >= UINT64_C(0xffffffff80000000)) {
        emit_word(encoder, 0x37 | reg << 7 | (uint32_t)high); /* lui */
        if (low) emit_immediate_word(encoder, 0x1b, reg, reg, low); /* addiw */
    } else {
        uint64_t upper = high >> 12;
        if (high >> 63) upper |= UINT64_C(0xfff0000000000000);
        emit_constant(encoder, reg, upper);
        emit_immediate_word(encoder, 0x1013, reg, reg, 12); /* slli */
        if (low) emit_immediate_word(encoder, 0x13, reg, reg, low);
    }
}

static void emit_memory(Encoder *encoder, uint32_t opcode, bool load, uint32_t reg, uint32_t base, int64_t offset) {
    if (!riscv64_fits_immediate(offset)) {
        emit_constant(encoder, T6, (uint64_t)offset);
        emit_word(encoder, registers(0x33, T6, base, T6)); /* add */
        base = T6;
        offset = 0;
    }
    if (load) {
        emit_immediate_word(encoder, opcode, reg, base, offset);
    } else {
        uint32_t immediate = (uint32_t)offset & 0xfff;
        emit_word(encoder, registers(opcode, immediate & 31, base, reg) | (immediate & 0xfe0) << 20);
    }
}

static void emit_reloc(Encoder *encoder, const char *name, uint8_t kind, uint32_t word) {
    if (!encoder->measuring) {
        uint32_t symbol = object_symbol(encoder->object, name);
        object_reloc(encoder->text, encoder->object->arena, symbol, kind, 0);
    }
    emit_word(encoder, word);
}

static void emit_address(Encoder *encoder, uint32_t reg, const char *name, uint8_t kind) {
    uint32_t anchor = 0;
    if (!encoder->measuring) {
        /* LO12 names the AUIPC instruction's position within this section. */
        anchor = object_label(encoder->object, "", encoder->section_index, encoder->position);
    }
    emit_reloc(encoder, name, kind, 0x17 | reg << 7); /* auipc */
    if (!encoder->measuring)
        object_reloc(encoder->text, encoder->object->arena, anchor, OBJ_REL_RISCV_PCREL_LO12_I, 0);
    bool load = kind == OBJ_REL_RISCV_GOT_HI20 || kind == OBJ_REL_RISCV_TLS_GOT_HI20;
    emit_word(encoder, registers(load ? 0x3003 : 0x13, reg, reg, ZERO));
}

static void emit_branch(Encoder *encoder, const MirInstruction *instruction) {
    bool conditional = instruction->opcode == RISCV_BRANCH;
    unsigned words;
    if (encoder->measuring) {
        BranchFixup branch = {.offset = encoder->position, .conditional = conditional,
                              .block = (uint32_t)instruction->operands[conditional ? 1 : 0].immediate};
        VECTOR_PUSH(encoder->scratch, encoder->branches, branch);
        encoder->position += conditional ? 12 : 8;
        return;
    }
    BranchFixup *branch = &encoder->branches.data[encoder->branch_index++];
    branch->offset = encoder->position;
    words = branch->words;
    if (conditional) {
        bool long_branch = words > 1;
        uint32_t opcode = 0x63 | ((instruction->condition ^ (unsigned)long_branch) << 12);
        uint32_t skip = long_branch ? (words * 4) << 7 : 0;
        emit_word(encoder, registers(opcode, ZERO, instruction->operands[0].reg, ZERO) | skip);
        if (!--words) return;
    }
    if (words == 1) {
        emit_word(encoder, 0x6f); /* jal zero */
    } else {
        emit_word(encoder, 0x17 | T6 << 7); /* auipc t6 */
        emit_word(encoder, registers(0x67, ZERO, T6, ZERO)); /* jalr zero, t6 */
    }
}

#define WORD(opcode, funct3, funct7) ((uint32_t)(opcode) | (uint32_t)(funct3) << 12 | (uint32_t)(funct7) << 25)
#define FLOAT(funct7, rounding) WORD(0x53, rounding, funct7)
#define ATOMIC(operation, width) (WORD(0x2f, width, (operation) << 2) | 0x06000000u)

static const uint32_t binary_words[RISCV_OPCOUNT] = {
    [RISCV_ADD] = WORD(0x33, 0, 0), [RISCV_SUB] = WORD(0x33, 0, 32),
    [RISCV_MUL] = WORD(0x33, 0, 1), [RISCV_MULH] = WORD(0x33, 1, 1), [RISCV_MULHU] = WORD(0x33, 3, 1),
    [RISCV_DIV] = WORD(0x33, 4, 1), [RISCV_DIVU] = WORD(0x33, 5, 1),
    [RISCV_REM] = WORD(0x33, 6, 1), [RISCV_REMU] = WORD(0x33, 7, 1),
    [RISCV_ADDW] = WORD(0x3b, 0, 0), [RISCV_SUBW] = WORD(0x3b, 0, 32),
    [RISCV_MULW] = WORD(0x3b, 0, 1), [RISCV_DIVW] = WORD(0x3b, 4, 1),
    [RISCV_DIVUW] = WORD(0x3b, 5, 1), [RISCV_REMW] = WORD(0x3b, 6, 1),
    [RISCV_REMUW] = WORD(0x3b, 7, 1),
    [RISCV_AND] = WORD(0x33, 7, 0), [RISCV_OR] = WORD(0x33, 6, 0), [RISCV_XOR] = WORD(0x33, 4, 0),
    [RISCV_SLL] = WORD(0x33, 1, 0), [RISCV_SRL] = WORD(0x33, 5, 0), [RISCV_SRA] = WORD(0x33, 5, 32),
    [RISCV_SLLW] = WORD(0x3b, 1, 0), [RISCV_SRLW] = WORD(0x3b, 5, 0), [RISCV_SRAW] = WORD(0x3b, 5, 32),
    [RISCV_SLT] = WORD(0x33, 2, 0), [RISCV_SLTU] = WORD(0x33, 3, 0),
    [RISCV_FADD_S] = FLOAT(0x00, 7), [RISCV_FADD_D] = FLOAT(0x01, 7),
    [RISCV_FSUB_S] = FLOAT(0x04, 7), [RISCV_FSUB_D] = FLOAT(0x05, 7),
    [RISCV_FMUL_S] = FLOAT(0x08, 7), [RISCV_FMUL_D] = FLOAT(0x09, 7),
    [RISCV_FDIV_S] = FLOAT(0x0c, 7), [RISCV_FDIV_D] = FLOAT(0x0d, 7),
    [RISCV_FEQ_S] = FLOAT(0x50, 2), [RISCV_FEQ_D] = FLOAT(0x51, 2),
    [RISCV_FLT_S] = FLOAT(0x50, 1), [RISCV_FLT_D] = FLOAT(0x51, 1),
    [RISCV_FLE_S] = FLOAT(0x50, 0), [RISCV_FLE_D] = FLOAT(0x51, 0),
    [RISCV_AMOADD_W] = ATOMIC(0, 2), [RISCV_AMOADD_D] = ATOMIC(0, 3),
    [RISCV_AMOSWAP_W] = ATOMIC(1, 2), [RISCV_AMOSWAP_D] = ATOMIC(1, 3),
    [RISCV_AMOXOR_W] = ATOMIC(4, 2), [RISCV_AMOXOR_D] = ATOMIC(4, 3),
    [RISCV_AMOOR_W] = ATOMIC(8, 2), [RISCV_AMOOR_D] = ATOMIC(8, 3),
    [RISCV_AMOAND_W] = ATOMIC(12, 2), [RISCV_AMOAND_D] = ATOMIC(12, 3)
};

static const uint32_t memory_words[RISCV_OPCOUNT] = {
    [RISCV_LBU] = 0x4003, [RISCV_LHU] = 0x5003, [RISCV_LWU] = 0x6003, [RISCV_LD] = 0x3003,
    [RISCV_SB] = 0x0023, [RISCV_SH] = 0x1023, [RISCV_SW] = 0x2023, [RISCV_SD] = 0x3023,
    [RISCV_FLW] = 0x2007, [RISCV_FLD] = 0x3007, [RISCV_FSW] = 0x2027, [RISCV_FSD] = 0x3027
};

static int asm_register(AsmText *statement) {
    char name[8];
    return asm_text_word(statement, name, sizeof name) ? riscv64_asm_register(name) : -1;
}

static bool encode_asm_statement(Encoder *encoder, AsmText *statement) {
    static const struct { const char *name; uint16_t opcode; } binary[] = {
        {"add", RISCV_ADD}, {"sub", RISCV_SUB}, {"mul", RISCV_MUL}, {"div", RISCV_DIV},
        {"addw", RISCV_ADDW}, {"subw", RISCV_SUBW}, {"mulw", RISCV_MULW},
        {"and", RISCV_AND}, {"or", RISCV_OR}, {"xor", RISCV_XOR},
        {"sll", RISCV_SLL}, {"srl", RISCV_SRL}, {"sra", RISCV_SRA},
        {"slt", RISCV_SLT}, {"sltu", RISCV_SLTU},
        {"fadd.s", RISCV_FADD_S}, {"fadd.d", RISCV_FADD_D}, {"fsub.s", RISCV_FSUB_S},
        {"fsub.d", RISCV_FSUB_D}, {"fmul.s", RISCV_FMUL_S}, {"fmul.d", RISCV_FMUL_D},
        {"fdiv.s", RISCV_FDIV_S}, {"fdiv.d", RISCV_FDIV_D},
    };
    static const struct { const char *name; uint16_t encoding; } immediate[] = {
        {"addi", 0x0013}, {"addiw", 0x001b}, {"slti", 0x2013}, {"sltiu", 0x3013},
        {"xori", 0x4013}, {"ori", 0x6013}, {"andi", 0x7013},
    };
    static const struct { const char *name; uint16_t opcode; } memory[] = {
        {"lbu", RISCV_LBU}, {"lhu", RISCV_LHU}, {"lwu", RISCV_LWU}, {"ld", RISCV_LD},
        {"sb", RISCV_SB}, {"sh", RISCV_SH}, {"sw", RISCV_SW}, {"sd", RISCV_SD},
        {"flw", RISCV_FLW}, {"fld", RISCV_FLD}, {"fsw", RISCV_FSW}, {"fsd", RISCV_FSD},
    };
    char name[12];
    uint32_t word;
    int rd, rs1, rs2;
    int64_t value;
    unsigned index;
    if (!asm_text_word(statement, name, sizeof name)) return false;
    if (!strcmp(name, "nop")) word = 0x13;
    else if (!strcmp(name, "ret")) word = 0x00008067;
    else if (!strcmp(name, "ecall")) word = 0x73;
    else if (!strcmp(name, "ebreak")) word = 0x00100073u;
    else if (!strcmp(name, "fence")) word = 0x0ff0000fu;
    else if (!strcmp(name, ".word") || !strcmp(name, ".4byte")) {
        if (!asm_text_number(statement, &value) || value < INT32_MIN || value > UINT32_MAX)
            return false;
        word = (uint32_t)value;
    } else {
        rd = asm_register(statement);
        if (rd < 0 || !asm_text_eat(statement, ',')) return false;
        if (!strcmp(name, "li")) {
            if (rd >= (int)MIR_FIRST_FLOAT || !asm_text_number(statement, &value) ||
                !asm_text_done(statement)) return false;
            emit_constant(encoder, (uint32_t)rd, (uint64_t)value);
            return true;
        }
        for (index = 0; index < sizeof memory / sizeof *memory; index++) {
            if (strcmp(name, memory[index].name)) continue;
            word = memory_words[memory[index].opcode];
            bool floating = (word & 4) != 0, load = (word & 0x20) == 0;
            if (floating != (rd >= (int)MIR_FIRST_FLOAT) || !asm_text_number(statement, &value) ||
                !riscv64_fits_immediate(value) || !asm_text_eat(statement, '(')) return false;
            rs1 = asm_register(statement);
            if (rs1 < 0 || rs1 >= (int)MIR_FIRST_FLOAT || !asm_text_eat(statement, ')') ||
                !asm_text_done(statement)) return false;
            emit_memory(encoder, word, load, (uint32_t)rd, (uint32_t)rs1, value);
            return true;
        }
        rs1 = asm_register(statement);
        if (rs1 < 0 || (rd >= (int)MIR_FIRST_FLOAT) != (rs1 >= (int)MIR_FIRST_FLOAT)) return false;
        if (!strcmp(name, "mv") && rd < (int)MIR_FIRST_FLOAT) {
            word = registers(0x13, (uint32_t)rd, (uint32_t)rs1, ZERO);
        } else {
            if (!asm_text_eat(statement, ',')) return false;
            for (index = 0; index < sizeof immediate / sizeof *immediate; index++) {
                if (strcmp(name, immediate[index].name)) continue;
                if (rd >= (int)MIR_FIRST_FLOAT || !asm_text_number(statement, &value) ||
                    !riscv64_fits_immediate(value) || !asm_text_done(statement)) return false;
                emit_immediate_word(encoder, immediate[index].encoding, (uint32_t)rd, (uint32_t)rs1, value);
                return true;
            }
            for (index = 0; index < sizeof binary / sizeof *binary; index++)
                if (!strcmp(name, binary[index].name)) break;
            if (index == sizeof binary / sizeof *binary) return false;
            word = binary_words[binary[index].opcode];
            rs2 = asm_register(statement);
            if (rs2 < 0 || ((word & 0x7f) == 0x53) != (rd >= (int)MIR_FIRST_FLOAT) ||
                (rd >= (int)MIR_FIRST_FLOAT) != (rs2 >= (int)MIR_FIRST_FLOAT)) return false;
            word = registers(word, (uint32_t)rd, (uint32_t)rs1, (uint32_t)rs2);
        }
    }
    if (!asm_text_done(statement)) return false;
    emit_word(encoder, word);
    return true;
}

static bool encode_asm(Encoder *encoder, const char *text) {
    AsmText statement;
    while (asm_text_next(&text, true, &statement))
        if (!encode_asm_statement(encoder, &statement)) return false;
    return true;
}

static const uint32_t convert_words[RISCV_OPCOUNT] = {
    [RISCV_FCVT_D_S] = FLOAT(0x21, 0), [RISCV_FCVT_S_D] = FLOAT(0x20, 7) | 1 << 20,
    [RISCV_FCVT_D_W] = FLOAT(0x69, 7), [RISCV_FCVT_D_WU] = FLOAT(0x69, 7) | 1 << 20,
    [RISCV_FCVT_D_L] = FLOAT(0x69, 7) | 2 << 20, [RISCV_FCVT_D_LU] = FLOAT(0x69, 7) | 3 << 20,
    [RISCV_FCVT_S_W] = FLOAT(0x68, 7), [RISCV_FCVT_S_WU] = FLOAT(0x68, 7) | 1 << 20,
    [RISCV_FCVT_S_L] = FLOAT(0x68, 7) | 2 << 20, [RISCV_FCVT_S_LU] = FLOAT(0x68, 7) | 3 << 20,
    [RISCV_FCVT_W_D] = FLOAT(0x61, 1), [RISCV_FCVT_WU_D] = FLOAT(0x61, 1) | 1 << 20,
    [RISCV_FCVT_L_D] = FLOAT(0x61, 1) | 2 << 20, [RISCV_FCVT_LU_D] = FLOAT(0x61, 1) | 3 << 20,
    [RISCV_FCVT_W_S] = FLOAT(0x60, 1), [RISCV_FCVT_WU_S] = FLOAT(0x60, 1) | 1 << 20,
    [RISCV_FCVT_L_S] = FLOAT(0x60, 1) | 2 << 20, [RISCV_FCVT_LU_S] = FLOAT(0x60, 1) | 3 << 20,
    [RISCV_FMV_X_D] = FLOAT(0x71, 0), [RISCV_FMV_D_X] = FLOAT(0x79, 0),
    [RISCV_FMV_X_W] = FLOAT(0x70, 0), [RISCV_FMV_W_X] = FLOAT(0x78, 0)
};

static bool encode_instruction(Encoder *encoder, const MirInstruction *instruction) {
    const MirOperand *left = &instruction->operands[0], *right = &instruction->operands[1];
    uint32_t result = left->reg, source = right->reg;
    uint16_t opcode = instruction->opcode;
    if (binary_words[opcode]) {
        uint32_t first = mir_left_reg(instruction);
        /* OP and OP-32 become OP-IMM and OP-IMM-32 by clearing bit 5.
         * The arithmetic shift keeps its high function bit. */
        uint32_t word = binary_words[opcode];
        if (right->kind == MIR_IMMEDIATE)
            emit_immediate_word(encoder, word & ~0x20u, result, first, right->immediate);
        else
            emit_word(encoder, registers(word, result, first, source));
        return true;
    }
    if (memory_words[opcode]) {
        bool load = left->kind == MIR_REG;
        const MirOperand *address = load ? right : left;
        emit_memory(encoder, memory_words[opcode], load, load ? result : source,
                    riscv64_memory_base(address), riscv64_memory_offset(&encoder->frame, address));
        return true;
    }
    if (convert_words[opcode]) {
        emit_word(encoder, registers(convert_words[opcode], result, source, ZERO));
        return true;
    }
    switch (opcode) {
    case RISCV_COPY:
        emit_immediate_word(encoder, 0x13, result, source, 0);
        break;
    case RISCV_LI:
        emit_constant(encoder, result, (uint64_t)right->immediate);
        break;
    case RISCV_LLA: case RISCV_LGA: case RISCV_LLA_TLS_IE: case RISCV_LLA_TLS_GD:
        emit_address(encoder, result, right->symbol, opcode == RISCV_LLA ? OBJ_REL_RISCV_PCREL_HI20 :
                     opcode == RISCV_LGA ? OBJ_REL_RISCV_GOT_HI20 :
                     opcode == RISCV_LLA_TLS_IE ? OBJ_REL_RISCV_TLS_GOT_HI20 : OBJ_REL_RISCV_TLS_GD_HI20);
        break;
    case RISCV_LUI_TPREL:
        emit_reloc(encoder, right->symbol, OBJ_REL_RISCV_TPREL_HI20, 0x37 | result << 7);
        break;
    case RISCV_ADD_TPREL:
        emit_word(encoder, registers(0x33, result, result, TP));
        break;
    case RISCV_ADDI_TPREL:
        emit_reloc(encoder, right->symbol, OBJ_REL_RISCV_TPREL_LO12_I, registers(0x13, result, result, ZERO));
        break;
    case RISCV_LEA: {
        int64_t offset = riscv64_memory_offset(&encoder->frame, right);
        uint32_t base = riscv64_memory_base(right);
        if (riscv64_fits_immediate(offset)) {
            emit_immediate_word(encoder, 0x13, result, base, offset);
        } else {
            emit_constant(encoder, T6, (uint64_t)offset);
            emit_word(encoder, registers(0x33, result, base, T6));
        }
        break;
    }
    case RISCV_FENCE:
        emit_word(encoder, 0x0330000fu);
        break;
    case RISCV_FENCE_ACQUIRE:
        emit_word(encoder, 0x0230000fu);
        break;
    case RISCV_FENCE_RELEASE:
        emit_word(encoder, 0x0310000fu);
        break;
    case RISCV_LR_W: case RISCV_LR_D:
        emit_word(encoder, registers(ATOMIC(2, 2 + (opcode == RISCV_LR_D)), result, source, ZERO));
        break;
    case RISCV_SC_W: case RISCV_SC_D:
        emit_word(encoder, registers(ATOMIC(3, 2 + (opcode == RISCV_SC_D)), T6, result, source));
        break;
    case RISCV_BRANCH: case RISCV_J:
        emit_branch(encoder, instruction);
        break;
    case RISCV_CALL:
        emit_reloc(encoder, left->symbol, OBJ_REL_RISCV_CALL, 0x17 | RA << 7);
        emit_word(encoder, registers(0x67, RA, RA, ZERO));
        break;
    case RISCV_JALR:
        emit_word(encoder, registers(0x67, RA, result, ZERO));
        break;
    case RISCV_UNIMP:
        emit_word(encoder, 0);
        break;
    case RISCV_FCOPY:
        emit_word(encoder, registers(FLOAT(0x11, 0), result, source, source));
        break;
    case RISCV_FNEG_S: case RISCV_FNEG_D:
        emit_word(encoder, registers(FLOAT(0x10 + (opcode == RISCV_FNEG_D), 1), result, source, source));
        break;
    default:
        return false;
    }
    return true;
}

static void emit_saved(Encoder *encoder, uint32_t reg, int index, bool load) {
    bool floating = reg >= MIR_FIRST_FLOAT;
    uint32_t opcode = floating ? (load ? 0x3007 : 0x3027) : (load ? 0x3003 : 0x3023);
    emit_memory(encoder, opcode, load, reg, RVFP, -8 * (index + 1));
}

static void encode_prologue(Encoder *encoder) {
    const Riscv64Frame *frame = &encoder->frame;
    int index;
    emit_immediate_word(encoder, 0x13, RVSP, RVSP, -frame->arguments_offset);
    emit_memory(encoder, 0x3023, false, RA, RVSP, 8);
    emit_memory(encoder, 0x3023, false, RVFP, RVSP, 0);
    emit_immediate_word(encoder, 0x13, RVFP, RVSP, 0);
    if (frame->size && frame->size <= 2048) {
        emit_immediate_word(encoder, 0x13, RVSP, RVSP, -(int64_t)frame->size);
    } else if (frame->size) {
        emit_constant(encoder, T6, frame->size);
        emit_word(encoder, registers(WORD(0x33, 0, 32), RVSP, RVSP, T6));
    }
    for (index = 0; index < frame->saved_count; index++) emit_saved(encoder, frame->saved[index], index, false);
}

static void encode_epilogue(Encoder *encoder) {
    const Riscv64Frame *frame = &encoder->frame;
    int index;
    for (index = frame->saved_count; index-- > 0;) emit_saved(encoder, frame->saved[index], index, true);
    emit_immediate_word(encoder, 0x13, RVSP, RVFP, 0);
    emit_memory(encoder, 0x3003, true, RA, RVSP, 8);
    emit_memory(encoder, 0x3003, true, RVFP, RVSP, 0);
    emit_immediate_word(encoder, 0x13, RVSP, RVSP, frame->arguments_offset);
    emit_word(encoder, registers(0x67, ZERO, RA, ZERO));
}

static void choose_branch_sizes(Encoder *encoder, const size_t *offsets) {
    uint32_t index;
    /* Measuring the longest forms gives conservative distances. Every
     * shortening can only move the source and destination closer together. */
    for (index = 0; index < encoder->branches.length; index++) {
        BranchFixup *branch = &encoder->branches.data[index];
        size_t target = offsets[branch->block], source = branch->offset;
        size_t distance = target > source ? target - source : source - target;
        if (branch->conditional)
            branch->words = distance < 4096 ? 1 : distance < 1048572 ? 2 : 3;
        else
            branch->words = distance < 1048576 ? 1 : 2;
    }
}

static bool encode_body(Compiler *compiler, Encoder *encoder, const IrSymbol *symbol, MirFunction *machine) {
    size_t *offsets = arena_alloc(&machine->arena, (size_t)machine->blocks.length * sizeof *offsets);
    size_t start = encoder->text->data.length;
    uint32_t pass, block, index;

    for (pass = 0; pass < 2; pass++) {
        encoder->measuring = pass == 0;
        encoder->position = start;
        encode_prologue(encoder);
        for (block = 0; block < machine->blocks.length; block++) {
            const MirBlock *body = &machine->blocks.data[block];
            offsets[block] = encoder->position;
            for (index = 0; index < body->instructions.length; index++) {
                const MirInstruction *instruction = &body->instructions.data[index];
                if (instruction->opcode == RISCV_RET) encode_epilogue(encoder);
                else if (instruction->opcode == RISCV_TEXT) {
                    if (!encode_asm(encoder, instruction->text)) return false;
                } else if (!encode_instruction(encoder, instruction)) {
                    compile_error(compiler, symbol->line, "cannot encode RISC-V instruction %u in $%s",
                                  (unsigned)instruction->opcode, symbol->name);
                    return false;
                }
            }
        }
        if (encoder->position > UINT32_MAX) {
            compile_error(compiler, symbol->line, "RISC-V text exceeds the object relocation offset range");
            return false;
        }
        if (encoder->measuring) choose_branch_sizes(encoder, offsets);
    }
    for (index = 0; index < encoder->branches.length; index++) {
        const BranchFixup *branch = &encoder->branches.data[index];
        unsigned words = branch->words;
        size_t offset = branch->offset;
        uint8_t kind = OBJ_REL_RISCV_BRANCH;
        if (!branch->conditional || words > 1) {
            if (branch->conditional) { offset += 4; words--; }
            kind = words == 1 ? OBJ_REL_RISCV_JAL : OBJ_REL_RISCV_CALL;
        }
        const char *error = riscv64_apply_relocation(encoder->text->data.data + offset, kind,
                                                   (uint64_t)offsets[branch->block] - offset);
        if (error) {
            compile_error(compiler, symbol->line, "%s in $%s", error, symbol->name);
            return false;
        }
    }
    return true;
}

bool riscv64_naked(ObjSection *section, const char *text) {
    Encoder encoder = {.text = section};
    return encode_asm(&encoder, text);
}

bool riscv64_function_object(Compiler *compiler, Object *object, const IrSymbol *symbol) {
    MirFunction machine = {0};
    Encoder encoder = {.object = object, .scratch = &machine.arena};
    bool ok = false;
    if (riscv64_prepare_frame(compiler, symbol, &machine, &encoder.frame)) {
        uint32_t alignment = symbol->align > 4 ? symbol->align : 4;
        uint32_t function = object_symbol(object, symbol->name);
        ObjSection *text = function_section(compiler, object, symbol);
        encoder.text = text;
        encoder.section_index = (uint32_t)(text - object->sections.data);
        if (text->align < alignment) text->align = alignment;
        buffer_align(&text->data, 4);
        encoder.position = text->data.length;
        while (text->data.length % alignment) emit_word(&encoder, 0x00000013u); /* nop */
        size_t start = text->data.length;
        object_define(object, function, encoder.section_index, start, object_symbol_flags(symbol));
        ok = encode_body(compiler, &encoder, symbol, &machine);
        if (ok) object->symbols.data[function].size = text->data.length - start;
    }
    arena_free(&machine.arena);
    return ok;
}
