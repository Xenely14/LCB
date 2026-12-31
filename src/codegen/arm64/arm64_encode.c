/* A64 instructions and relocations for native objects. */
#include <stdlib.h>
#include <string.h>

#include "arm64_encode.h"
#include "codegen/asm_text.h"
#include "codegen/data.h"
#include "object/bytes.h"

typedef struct {
    size_t offset;
    uint32_t block, opcode;
    bool conditional;
} BranchFixup;

typedef struct {
    Object *object;
    ObjSection *text;
    Arm64Frame frame;
    Arena *scratch;
    VECTOR(BranchFixup) branches;
    size_t epilogue_offset;
    unsigned probe_words, restore_words;
} Encoder;

static void emit_word(Encoder *encoder, uint32_t word) {
    buffer_u32(&encoder->text->data, word);
}

static void emit_reloc(Encoder *encoder, const char *name, uint8_t kind, uint32_t word) {
    uint32_t symbol = object_symbol(encoder->object, name);
    object_reloc(encoder->text, encoder->object->arena, symbol, kind, 0);
    emit_word(encoder, word);
}

static void emit_immediate(Encoder *encoder, uint32_t reg, uint64_t value) {
    static const uint32_t opcodes[] = {0xd2800000, 0x92800000, 0xf2800000, 0x12800000};
    Arm64Move moves[4];
    unsigned count = arm64_constant_moves(value, moves);
    for (unsigned index = 0; index < count; index++) {
        Arm64Move move = moves[index];
        emit_word(encoder, opcodes[move.kind] | (uint32_t)(move.shift / 16) << 21 |
                           (uint32_t)move.chunk << 5 | reg);
    }
}

static uint32_t add_register(uint32_t opcode, uint32_t dest, uint32_t base, uint32_t right) {
    /* The extended-register form names SP where the shifted form names ZR. */
    if (dest == SP || base == SP) opcode |= 0x00206000; /* UXTX with no shift */
    return opcode | right << 16 | base << 5 | dest;
}

static uint32_t memory_opcode(bool load, unsigned scale, uint32_t reg) {
    return 0x38000000 | (uint32_t)scale << 30 | (uint32_t)(reg >= MIR_FIRST_FLOAT) << 26 | (uint32_t)load << 22;
}

static void encode_memory(Encoder *encoder, bool load, unsigned scale, uint32_t reg, uint32_t base, int64_t offset) {
    bool floating = reg >= MIR_FIRST_FLOAT;
    uint32_t opcode = memory_opcode(load, scale, reg);
    reg &= 31;
    if (arm64_scaled_offset(offset, scale)) {
        emit_word(encoder, opcode | 0x01000000 | ((uint32_t)offset >> scale) << 10 | base << 5 | reg);
    } else if (arm64_unscaled_offset(offset)) {
        emit_word(encoder, opcode | ((uint32_t)offset & 511) << 12 | base << 5 | reg);
    } else {
        /* x16 can hold the status of an exclusive store across spill code. */
        bool preserve = encoder->frame.has_inline_asm;
        uint32_t scratch = preserve && (base == X17 || (!floating && reg == X17)) ? X16 : X17;
        if (preserve) {
            emit_word(encoder, 0xf81f0fe0u | scratch); /* str scratch, [sp, #-16]! */
            if (base == SP) offset += 16;
        }
        emit_immediate(encoder, scratch, (uint64_t)offset);
        emit_word(encoder, add_register(0x8b000000, scratch, base, scratch));
        emit_word(encoder, opcode | 0x01000000 | scratch << 5 | reg);
        if (preserve) emit_word(encoder, 0xf84107e0u | scratch); /* ldr scratch, [sp], #16 */
    }
}

static const uint32_t integer_binary[ARM64_OPCOUNT] = {
    [ARM64_ADD] = 0x0b000000,
    [ARM64_SUB] = 0x4b000000,
    [ARM64_AND] = 0x0a000000,
    [ARM64_ORR] = 0x2a000000,
    [ARM64_EOR] = 0x4a000000,
    [ARM64_MUL] = 0x1b007c00,
    [ARM64_ADDS] = 0x2b000000,
    [ARM64_ADCS] = 0x3a000000,
    [ARM64_SUBS] = 0x6b000000,
    [ARM64_SBCS] = 0x7a000000,
    [ARM64_UMULH] = 0x1bc07c00,
    [ARM64_SMULH] = 0x1b407c00,
    [ARM64_SDIV] = 0x1ac00c00,
    [ARM64_UDIV] = 0x1ac00800,
    [ARM64_LSL] = 0x1ac02000,
    [ARM64_LSR] = 0x1ac02400,
    [ARM64_ASR] = 0x1ac02800,
};

static const uint32_t float_binary[ARM64_OPCOUNT] = {
    [ARM64_FADD] = 0x1e202800,
    [ARM64_FSUB] = 0x1e203800,
    [ARM64_FMUL] = 0x1e200800,
    [ARM64_FDIV] = 0x1e201800,
};

static const uint32_t atomic_memory[ARM64_OPCOUNT] = {
    [ARM64_LDARB] = 0x08dffc00, [ARM64_LDARH] = 0x48dffc00, [ARM64_LDAR] = 0x88dffc00,
    [ARM64_STLRB] = 0x089ffc00, [ARM64_STLRH] = 0x489ffc00, [ARM64_STLR] = 0x889ffc00,
    [ARM64_LDXRB] = 0x085f7c00, [ARM64_LDXRH] = 0x485f7c00, [ARM64_LDXR] = 0x885f7c00,
    [ARM64_LDAXRB] = 0x085ffc00, [ARM64_LDAXRH] = 0x485ffc00, [ARM64_LDAXR] = 0x885ffc00,
    [ARM64_STXRB] = 0x08107c00, [ARM64_STXRH] = 0x48107c00, [ARM64_STXR] = 0x88107c00,
    [ARM64_STLXRB] = 0x0810fc00, [ARM64_STLXRH] = 0x4810fc00, [ARM64_STLXR] = 0x8810fc00,
};

static uint32_t encode_copy(uint32_t dest, uint32_t source, uint32_t wide) {
    if (dest == SP || source == SP) return 0x91000000 | source << 5 | dest; /* add #0 */
    return wide | 0x2a0003e0 | source << 16 | dest; /* orr from ZR */
}

static int asm_register(AsmText *statement, unsigned *size) {
    char name[8];
    if (!asm_text_word(statement, name, sizeof name)) return -1;
    *size = (name[0] == 'w' || (name[0] == 's' && name[1] != 'p')) ? 4 : 8;
    return arm64_asm_register(name);
}

static bool encode_asm_statement(Encoder *encoder, AsmText *statement) {
    static const struct { const char *name; uint16_t opcode; } binary[] = {
        {"add", ARM64_ADD}, {"sub", ARM64_SUB}, {"and", ARM64_AND},
        {"orr", ARM64_ORR}, {"eor", ARM64_EOR}, {"mul", ARM64_MUL},
        {"lsl", ARM64_LSL}, {"lsr", ARM64_LSR}, {"asr", ARM64_ASR},
        {"sdiv", ARM64_SDIV}, {"udiv", ARM64_UDIV},
        {"fadd", ARM64_FADD}, {"fsub", ARM64_FSUB}, {"fmul", ARM64_FMUL},
        {"fdiv", ARM64_FDIV},
    };
    char name[12];
    uint32_t word, wide;
    unsigned size, other_size, index;
    int rd, rn, rm;
    int64_t value;
    bool floating;
    if (!asm_text_word(statement, name, sizeof name)) return false;
    if (!strcmp(name, "nop")) {
        word = 0xd503201fu;
    } else if (!strcmp(name, "ret")) {
        word = 0xd65f03c0u;
    } else if (!strcmp(name, "svc")) {
        if (!asm_text_eat(statement, '#') || !asm_text_number(statement, &value) ||
            value < 0 || value > 65535) return false;
        word = 0xd4000001u | (uint32_t)value << 5;
    } else if (!strcmp(name, ".inst") || !strcmp(name, ".word")) {
        if (!asm_text_number(statement, &value) || value < INT32_MIN || value > UINT32_MAX)
            return false;
        word = (uint32_t)value;
    } else {
        rd = asm_register(statement, &size);
        if (rd < 0 || !asm_text_eat(statement, ',')) return false;
        wide = size == 8 ? 0x80000000u : 0;
        floating = rd >= (int)MIR_FIRST_FLOAT;
        if (!strcmp(name, "ldr") || !strcmp(name, "str")) {
            unsigned scale = size == 8 ? 3 : 2;
            if (rd == SP || !asm_text_eat(statement, '[')) return false;
            rn = asm_register(statement, &other_size);
            if (rn < 0 || rn >= (int)MIR_FIRST_FLOAT || other_size != 8) return false;
            value = 0;
            if (asm_text_eat(statement, ',') &&
                (!asm_text_eat(statement, '#') || !asm_text_number(statement, &value))) return false;
            if (!asm_text_eat(statement, ']') || !asm_text_done(statement) ||
                (!arm64_scaled_offset(value, scale) && !arm64_unscaled_offset(value))) return false;
            encode_memory(encoder, name[0] == 'l', scale, (uint32_t)rd, (uint32_t)rn, value);
            return true;
        }
        if (!strcmp(name, "mov") && asm_text_eat(statement, '#')) {
            if (floating || rd == SP || !asm_text_number(statement, &value) ||
                value < 0 || value > 65535) return false;
            word = wide | 0x52800000u | (uint32_t)value << 5 | (uint32_t)rd;
        } else {
            rn = asm_register(statement, &other_size);
            if (rn < 0 || size != other_size || floating != (rn >= (int)MIR_FIRST_FLOAT)) return false;
            if (!strcmp(name, "mov") && !floating) {
                word = encode_copy((uint32_t)rd, (uint32_t)rn, wide);
            } else {
                for (index = 0; index < sizeof binary / sizeof *binary; index++)
                    if (!strcmp(name, binary[index].name)) break;
                if (index == sizeof binary / sizeof *binary || !asm_text_eat(statement, ',')) return false;
                uint16_t opcode = binary[index].opcode;
                bool add_sub = opcode == ARM64_ADD || opcode == ARM64_SUB;
                word = float_binary[opcode];
                if (floating != (word != 0) || (!add_sub && (rd == SP || rn == SP))) return false;
                if (add_sub && asm_text_eat(statement, '#')) {
                    if (!asm_text_number(statement, &value) || value < 0 || value > 4095) return false;
                    word = wide | (opcode == ARM64_ADD ? 0x11000000u : 0x51000000u) |
                           (uint32_t)value << 10 | (uint32_t)rn << 5 | (uint32_t)rd;
                } else {
                    rm = asm_register(statement, &other_size);
                    if (rm < 0 || rm == SP || other_size != size || floating != (rm >= (int)MIR_FIRST_FLOAT))
                        return false;
                    if (floating)
                        word |= (size == 8 ? 0x00400000u : 0) | (uint32_t)(rm & 31) << 16 |
                                (uint32_t)(rn & 31) << 5 | (uint32_t)(rd & 31);
                    else
                        word = add_register(integer_binary[opcode] | wide, (uint32_t)rd,
                                            (uint32_t)rn, (uint32_t)rm);
                }
            }
        }
    }
    if (!asm_text_done(statement)) return false;
    emit_word(encoder, word);
    return true;
}

static bool encode_asm(Encoder *encoder, const char *text) {
    AsmText statement;
    while (asm_text_next(&text, false, &statement))
        if (!encode_asm_statement(encoder, &statement)) return false;
    return true;
}

bool arm64_naked(ObjSection *section, const char *text) {
    Encoder encoder = {.text = section};
    return encode_asm(&encoder, text);
}

static void encode_windows_probe(Encoder *encoder, uint32_t target) {
    emit_word(encoder, encode_copy(X16, SP, 0x80000000u));
    emit_word(encoder, 0xd1400610u); /* sub x16, x16, #4096 */
    emit_word(encoder, 0xeb00021fu | target << 16); /* cmp x16, target */
    emit_word(encoder, 0x54000069u); /* b.ls to the final page */
    emit_word(encoder, 0xf940021fu); /* ldr xzr, [x16] */
    emit_word(encoder, 0x17fffffcu); /* b to the next page */
    emit_word(encoder, 0xf940001fu | target << 5); /* ldr xzr, [target] */
}

/* A logical immediate repeats a rotated run of ones every 2, 4, ..., 64 bits.
 * Normalize to an unrotated run, then find the smallest repeating element.
 * Return the AND opcode with N:immr:imms filled in, or zero for a non-mask. */
uint32_t arm64_logical_immediate(uint64_t value, int width) {
    unsigned size = 64, start = 0, ones = 0;
    if (width == 4) value = (uint32_t)value * UINT64_C(0x100000001);
    if (!value || value == UINT64_MAX) return 0;
    while (!(value & 1) || value >> 63) {
        value = value >> 1 | value << 63;
        start++;
    }
    while (size > 2 && (value >> (size / 2) | value << (64 - size / 2)) == value)
        size /= 2;
    value &= UINT64_MAX >> (64 - size);
    if (value & (value + 1)) return 0;
    while (value) {
        value >>= 1;
        ones++;
    }
    unsigned rotate = (size - start) & (size - 1);
    unsigned mask = (ones - 1 - 2 * size) & 63;
    return 0x12000000u | (uint32_t)(size == 64) << 22 | rotate << 16 | mask << 10;
}

static uint32_t add_immediate_field(uint32_t value) {
    return value < 4096 ? value << 10 : (1u << 22) | (value >> 12) << 10;
}

static bool encode_instruction(Encoder *encoder, const MirInstruction *instruction) {
    const MirOperand *dest = &instruction->operands[0], *source = &instruction->operands[1];
    uint16_t opcode = instruction->opcode;
    uint32_t first = dest->reg & 31, second = source->reg & 31;
    uint32_t left = mir_left_reg(instruction) & 31;
    uint32_t wide = instruction->width == 8 ? 0x80000000u : 0;
    uint32_t double_precision = instruction->width == 8 ? 0x00400000u : 0;
    uint32_t condition = instruction->condition;
    uint32_t registers = second << 5 | first;
    uint32_t word = integer_binary[opcode];

    if (word) {
        if (source->kind == MIR_IMMEDIATE) {
            uint32_t value = (uint32_t)source->immediate;
            if (opcode == ARM64_ADD || opcode == ARM64_SUB) {
                word = (opcode == ARM64_ADD ? 0x11000000u : 0x51000000u) | add_immediate_field(value);
                emit_word(encoder, word | wide | left << 5 | first);
                return true;
            }
            if (opcode >= ARM64_LSL && opcode <= ARM64_ASR) {
                uint32_t mask = (uint32_t)instruction->width * 8 - 1;
                uint32_t rotate = opcode == ARM64_LSL ? (0u - value) & mask : value;
                uint32_t last = opcode == ARM64_LSL ? mask - value : mask;
                word = opcode == ARM64_ASR ? 0x13000000u : 0x53000000u;
                emit_word(encoder, word | wide | double_precision | rotate << 16 | last << 10 | left << 5 | first);
                return true;
            }
            if (opcode < ARM64_AND || opcode > ARM64_EOR) return false;
            uint32_t mask = arm64_logical_immediate((uint64_t)source->immediate, instruction->width);
            if (!mask) return false;
            /* Both forms use bits 30:29 to select AND, ORR or EOR. */
            emit_word(encoder, mask | (word & 0x60000000u) | wide | left << 5 | first);
            return true;
        } else if (source->kind != MIR_REG) {
            return false;
        }
        word |= (uint32_t)(source->shift & ARM64_SHIFT_MASK) << 10 | (uint32_t)(source->shift >> 6) << 22;
        emit_word(encoder, add_register(word | wide, first, left, second));
        return true;
    }
    word = float_binary[opcode];
    if (word) {
        emit_word(encoder, word | double_precision | second << 16 | left << 5 | first);
        return true;
    }
    word = atomic_memory[opcode];
    if (word) {
        const MirOperand *memory = dest->kind == MIR_MEMORY ? dest : source;
        const MirOperand *value = memory == dest ? source : dest;
        if (memory->symbol || arm64_memory_offset(&encoder->frame, memory)) return false;
        if ((word >> 31) && wide) word |= 0x40000000u; /* Quadword variant of the word opcode. */
        emit_word(encoder, word | arm64_memory_base(memory) << 5 | value->reg);
        return true;
    }
    switch (opcode) {
    case ARM64_COPY: word = encode_copy(first, second, wide); break;
    case ARM64_MADD: case ARM64_MSUB:
        word = (opcode == ARM64_MADD ? 0x1b000000u : 0x1b008000u) | wide |
               second << 16 | source->index << 10 | left << 5 | first;
        break;
    case ARM64_MOV:
        emit_immediate(encoder, first, (uint64_t)source->immediate);
        return true;
    case ARM64_LDRB: case ARM64_LDRH: case ARM64_LDR:
    case ARM64_STRB: case ARM64_STRH: case ARM64_STR: {
        bool load = dest->kind == MIR_REG;
        const MirOperand *memory = load ? source : dest;
        unsigned scale = arm64_memory_scale(instruction);
        uint32_t base = arm64_memory_base(memory);
        if (memory->symbol) {
            uint8_t kind;
            if (!load || memory->immediate) return false;
            if (memory->relocation == MIR_DIRECT) {
                if (scale != 2 && scale != 3) return false;
                kind = scale == 2 ? OBJ_REL_ARM64_LO12_32 : OBJ_REL_ARM64_LO12_64;
            } else {
                if (scale != 3 || dest->reg >= MIR_FIRST_FLOAT) return false;
                switch (memory->relocation) {
                case MIR_GOT: kind = OBJ_REL_ARM64_GOT_LO12; break;
                case MIR_GOTTPOFF: kind = OBJ_REL_ARM64_TLS_IE_LO12; break;
                case MIR_TLVP: kind = OBJ_REL_ARM64_TLV_LO12; break;
                default: return false;
                }
            }
            word = memory_opcode(true, scale, dest->reg) | 0x01000000 | base << 5 | first;
            emit_reloc(encoder, memory->symbol, kind, word);
        } else if (memory->index != MIR_NO_REG) {
            uint32_t reg = load ? dest->reg : source->reg;
            emit_word(encoder, memory_opcode(load, scale, reg) | 0x00200800 | memory->index << 16 |
                      (uint32_t)memory->scale << 13 | (uint32_t)(memory->shift != 0) << 12 |
                      base << 5 | (reg & 31));
        } else {
            encode_memory(encoder, load, scale, load ? dest->reg : source->reg, base,
                          arm64_memory_offset(&encoder->frame, memory));
        }
        return true;
    }
    case ARM64_ADRP: {
        uint8_t kind = source->relocation == MIR_GOT ? OBJ_REL_ARM64_GOT_PAGE :
                       source->relocation == MIR_TLVP ? OBJ_REL_ARM64_TLV_PAGE :
                       source->relocation == MIR_GOTTPOFF ? OBJ_REL_ARM64_TLS_IE_PAGE : OBJ_REL_ARM64_ADRP;
        emit_reloc(encoder, source->symbol, kind, 0x90000000 | first);
        return true;
    }
    case ARM64_ADD_LOW:
    case ARM64_ADD_TPREL_HIGH:
    case ARM64_ADD_TPREL_LOW: {
        uint8_t kind = opcode == ARM64_ADD_LOW ? OBJ_REL_ARM64_LO12 :
                       opcode == ARM64_ADD_TPREL_HIGH ? OBJ_REL_ARM64_TLS_LE_HI12 : OBJ_REL_ARM64_TLS_LE_LO12_NC;
        word = opcode == ARM64_ADD_TPREL_HIGH ? 0x91400000 : 0x91000000;
        emit_reloc(encoder, source->symbol, kind, word | first << 5 | first);
        return true;
    }
    case ARM64_MRS_TPIDR: word = 0xd53bd040 | first; break;
    case ARM64_TLS_DESC:
        emit_reloc(encoder, dest->symbol, OBJ_REL_ARM64_TLSDESC_PAGE, 0x90000000); /* adrp x0 */
        emit_reloc(encoder, dest->symbol, OBJ_REL_ARM64_TLSDESC_LOAD, 0xf9400001); /* ldr x1, [x0] */
        emit_reloc(encoder, dest->symbol, OBJ_REL_ARM64_TLSDESC_ADD, 0x91000000); /* add x0, x0 */
        emit_reloc(encoder, dest->symbol, OBJ_REL_ARM64_TLSDESC_CALL, 0xd63f0020); /* blr x1 */
        return true;
    case ARM64_STACK_PROBE:
        encode_windows_probe(encoder, first);
        return true;
    case ARM64_LEA:
        emit_immediate(encoder, X17, (uint64_t)arm64_memory_offset(&encoder->frame, source));
        word = add_register(0x8b000000, first, arm64_memory_base(source), X17);
        break;
    case ARM64_SXTB: case ARM64_SXTH:
        word = 0x13000000 | wide | double_precision | registers |
               (opcode == ARM64_SXTB ? 7u : 15u) << 10;
        break;
    case ARM64_SXTW: word = 0x93407c00 | registers; break;
    case ARM64_UXTB: word = 0x53001c00 | registers; break;
    case ARM64_UXTH: word = 0x53003c00 | registers; break;
    case ARM64_UXTW: word = encode_copy(first, second, 0); break;
    case ARM64_CMP:
        word = source->kind == MIR_IMMEDIATE ? 0x7100001fu | add_immediate_field((uint32_t)source->immediate) :
                                               0x6b00001fu | second << 16;
        word |= wide | first << 5;
        break;
    case ARM64_TST:
        word = arm64_logical_immediate((uint64_t)source->immediate, 4) | 0x6000001fu | first << 5;
        break;
    case ARM64_CSET: word = 0x1a9f07e0 | wide | (condition ^ 1) << 12 | first; break;
    case ARM64_CSEL: word = 0x1a800000 | wide | left << 16 | condition << 12 | registers; break;
    case ARM64_CINC: word = 0x1a800400 | wide | second << 16 | (condition ^ 1) << 12 | registers; break;
    case ARM64_FCSEL: word = 0x1e200c00 | double_precision | left << 16 | condition << 12 | registers; break;
    case ARM64_FCOPY: word = 0x1e204000 | double_precision | registers; break;
    case ARM64_FZERO: word = 0x9e6703e0 | first; break;
    case ARM64_FMOV:
        word = (dest->reg >= MIR_FIRST_FLOAT ? 0x1e270000 : 0x1e260000) | wide | double_precision | registers;
        break;
    case ARM64_FNEG: word = 0x1e214000 | double_precision | registers; break;
    case ARM64_FCMP: word = 0x1e202000 | double_precision | second << 16 | first << 5; break;
    case ARM64_FCVT_FPEXT: word = 0x1e22c000 | registers; break;
    case ARM64_FCVT_FPTRUNC: word = 0x1e624000 | registers; break;
    case ARM64_SCVTF32: case ARM64_SCVTF64: case ARM64_UCVTF32: case ARM64_UCVTF64:
        word = 0x1e220000 | wide | registers;
        if (opcode == ARM64_SCVTF64 || opcode == ARM64_UCVTF64) word |= 0x00400000;
        if (opcode == ARM64_UCVTF32 || opcode == ARM64_UCVTF64) word |= 0x00010000;
        break;
    case ARM64_FCVTZS_F32: case ARM64_FCVTZS_F64: case ARM64_FCVTZU_F32: case ARM64_FCVTZU_F64:
        word = 0x1e380000 | wide | registers;
        if (opcode == ARM64_FCVTZS_F64 || opcode == ARM64_FCVTZU_F64) word |= 0x00400000;
        if (opcode == ARM64_FCVTZU_F32 || opcode == ARM64_FCVTZU_F64) word |= 0x00010000;
        break;
    case ARM64_CLZ: word = 0x5ac01000 | wide | registers; break;
    case ARM64_RBIT: word = 0x5ac00000 | wide | registers; break;
    case ARM64_REV: word = (wide ? 0xdac00c00 : 0x5ac00800) | registers; break;
    case ARM64_B: case ARM64_BCOND: {
        bool conditional = opcode == ARM64_BCOND;
        BranchFixup branch = {encoder->text->data.length, (uint32_t)dest->immediate,
                              conditional ? 0x54000000 | condition : 0x14000000, conditional};
        VECTOR_PUSH(encoder->scratch, encoder->branches, branch);
        word = branch.opcode;
        break;
    }
    case ARM64_BL:
        emit_reloc(encoder, dest->symbol, OBJ_REL_ARM64_CALL26, 0x94000000);
        return true;
    case ARM64_BLR: word = 0xd63f0000 | first << 5; break;
    case ARM64_DMB: word = 0xd5033bbf; break; /* dmb ish */
    case ARM64_CLREX: word = 0xd5033f5f; break;
    case ARM64_UDF: word = 0; break; /* udf #0 */
    default: return false;
    }
    emit_word(encoder, word);
    return true;
}

static void encode_prologue(Encoder *encoder) {
    const Arm64Frame *frame = &encoder->frame;
    int index;
    if (frame->windows) {
        if (frame->size >= 4096) {
            size_t start = encoder->text->data.length;
            emit_immediate(encoder, X16, frame->size);
            emit_word(encoder, add_register(0xcb000000, X17, SP, X16));
            encode_windows_probe(encoder, X17);
            encoder->probe_words = (unsigned)((encoder->text->data.length - start) / 4);
            emit_word(encoder, encode_copy(SP, X17, 0x80000000u));
        } else {
            emit_word(encoder, 0xd10003ffu | (uint32_t)frame->size << 10); /* sub sp, sp, #size */
        }
        emit_word(encoder, 0xa9007bfdu); /* stp x29, x30, [sp] */
        for (index = 0; index < frame->saved_count; index++)
            encode_memory(encoder, false, 3, frame->saved[index], SP, 16 + 8 * index);
        emit_word(encoder, encode_copy(FP, SP, 0x80000000u));
        return;
    }
    emit_word(encoder, 0xa9bf7bfd); /* stp x29, x30, [sp, #-16]! */
    emit_word(encoder, encode_copy(FP, SP, 0x80000000u));
    if (frame->size) {
        emit_immediate(encoder, X16, frame->size);
        emit_word(encoder, add_register(0xcb000000, SP, SP, X16));
    }
    for (index = 0; index < frame->saved_count; index++)
        encode_memory(encoder, false, 3, frame->saved[index], FP, -8 * (index + 1));
}

static void encode_epilogue(Encoder *encoder) {
    const Arm64Frame *frame = &encoder->frame;
    int index;
    if (frame->windows) {
        emit_word(encoder, encode_copy(SP, FP, 0x80000000u));
        for (index = frame->saved_count; index-- > 0;)
            encode_memory(encoder, true, 3, frame->saved[index], SP, 16 + 8 * index);
        emit_word(encoder, 0xa9407bfdu); /* ldp x29, x30, [sp] */
        if (frame->size >= 4096) {
            size_t start = encoder->text->data.length;
            emit_immediate(encoder, X16, frame->size);
            encoder->restore_words = (unsigned)((encoder->text->data.length - start) / 4);
            emit_word(encoder, add_register(0x8b000000, SP, SP, X16));
        } else {
            emit_word(encoder, 0x910003ffu | (uint32_t)frame->size << 10); /* add sp, sp, #size */
        }
    } else {
        for (index = frame->saved_count; index-- > 0;)
            encode_memory(encoder, true, 3, frame->saved[index], FP, -8 * (index + 1));
        emit_word(encoder, encode_copy(SP, FP, 0x80000000u));
        emit_word(encoder, 0xa8c17bfd); /* ldp x29, x30, [sp], #16 */
    }
    emit_word(encoder, 0xd65f03c0); /* ret */
}

static bool encode_body(Compiler *compiler, Encoder *encoder, const IrSymbol *symbol, const MirFunction *machine) {
    size_t *offsets = arena_alloc(encoder->scratch, ((size_t)machine->blocks.length + 1) * sizeof *offsets);
    uint32_t block, index;

    encode_prologue(encoder);
    for (block = 0; block < machine->blocks.length; block++) {
        const MirBlock *body = &machine->blocks.data[block];
        offsets[block] = encoder->text->data.length;
        for (index = 0; index < body->instructions.length; index++) {
            const MirInstruction *instruction = &body->instructions.data[index];
            if (instruction->opcode == ARM64_RET) {
                if (encoder->frame.windows) {
                    if (block + 1 < machine->blocks.length) {
                        BranchFixup branch = {encoder->text->data.length, machine->blocks.length, 0x14000000u, false};
                        VECTOR_PUSH(encoder->scratch, encoder->branches, branch);
                        emit_word(encoder, branch.opcode);
                    }
                } else {
                    encode_epilogue(encoder);
                }
            } else if (instruction->opcode == ARM64_TEXT) {
                if (!encode_asm(encoder, instruction->text)) return false;
            } else if (!encode_instruction(encoder, instruction)) {
                compile_error(compiler, symbol->line, "cannot encode AArch64 instruction %u in $%s",
                              (unsigned)instruction->opcode, symbol->name);
                return false;
            }
        }
    }
    if (encoder->frame.windows) {
        encoder->epilogue_offset = offsets[machine->blocks.length] = encoder->text->data.length;
        encode_epilogue(encoder);
    }
    if (encoder->text->data.length > UINT32_MAX) {
        compile_error(compiler, symbol->line, "AArch64 text exceeds the object relocation offset range");
        return false;
    }
    for (index = 0; index < encoder->branches.length; index++) {
        const BranchFixup *branch = &encoder->branches.data[index];
        unsigned bits = branch->conditional ? 19 : 26;
        int64_t limit = INT64_C(1) << (bits - 1);
        int64_t displacement = ((int64_t)offsets[branch->block] - (int64_t)branch->offset) / 4;
        uint32_t field;
        if (displacement < -limit || displacement >= limit) {
            compile_error(compiler, symbol->line, "AArch64 branch out of range in $%s", symbol->name);
            return false;
        }
        field = (uint32_t)displacement & ((1u << bits) - 1);
        write_u32_at(&encoder->text->data, branch->offset, branch->opcode | field << (branch->conditional ? 5 : 0));
    }
    return true;
}

static uint8_t *emit_unwind_alloc(uint8_t *next, uint32_t size_units) {
    if (size_units >= 2048) {
        *next++ = 0xe0; /* alloc_l */
        *next++ = (uint8_t)(size_units >> 16);
        *next++ = (uint8_t)(size_units >> 8);
    } else if (size_units > 31) {
        *next++ = (uint8_t)(0xc0 | (size_units >> 8)); /* alloc_m */
    }
    *next++ = (uint8_t)size_units;
    return next;
}

static void emit_windows_unwind(Encoder *encoder, uint32_t function, uint32_t words) {
    Object *object = encoder->object;
    const Arm64Frame *frame = &encoder->frame;
    ObjSection *xdata = object_section(object, ".xdata", 0);
    uint32_t section_index = (uint32_t)(xdata - object->sections.data);
    ObjSection *pdata = object_section(object, ".pdata", 0);
    unsigned size_units = (unsigned)(frame->size / 16);
    uint8_t codes[112], *next = codes;
    uint32_t unwind_symbol, epilogue_index = 0;
    unsigned code_words, prefix;
    int index;

    *next++ = 0xe1; /* set_fp */
    for (index = frame->saved_count; index-- > 0;) {
        unsigned reg = frame->saved[index], save_code = reg >= MIR_FIRST_FLOAT ? 0xdc : 0xd0;
        unsigned number = reg >= MIR_FIRST_FLOAT ? reg - V8 : reg - X19;
        *next++ = (uint8_t)(save_code | (number >> 2));
        *next++ = (uint8_t)(((number & 3) << 6) | (unsigned)(2 + index));
    }
    *next++ = 0x40; /* save_fplr 0 */
    prefix = (unsigned)(next - codes);
    next = emit_unwind_alloc(next, size_units);
    memset(next, 0xe3, encoder->probe_words); /* Probing does not change SP. */
    next += encoder->probe_words;
    *next++ = 0xe4; /* end */
    if (encoder->probe_words) {
        epilogue_index = (uint32_t)(next - codes);
        memcpy(next, codes, prefix);
        next += prefix;
        memset(next, 0xe3, encoder->restore_words);
        next += encoder->restore_words;
        next = emit_unwind_alloc(next, size_units);
        *next++ = 0xe4;
    }
    while ((next - codes) % 4) *next++ = 0xe3;
    code_words = (unsigned)(next - codes) / 4;

    xdata = &object->sections.data[section_index];
    xdata->align = pdata->align = 4;
    const char *name = arena_concat(object->arena, "$unwind$", object->symbols.data[function].name);
    unwind_symbol = object_label(object, name, section_index, xdata->data.length);
    buffer_u32(&xdata->data, words | (encoder->probe_words ? 1u << 22 : 1u << 21) | code_words << 27);
    if (encoder->probe_words) {
        size_t offset = encoder->epilogue_offset - (size_t)object->symbols.data[function].offset;
        buffer_u32(&xdata->data, (uint32_t)(offset / 4) | epilogue_index << 22);
    }
    buffer_put(&xdata->data, (const char *)codes, (size_t)(next - codes));
    object_reloc(pdata, object->arena, function, OBJ_REL_ADDR32NB, 0);
    buffer_u32(&pdata->data, 0);
    object_reloc(pdata, object->arena, unwind_symbol, OBJ_REL_ADDR32NB, 0);
    buffer_u32(&pdata->data, 0);
}

bool arm64_function_object(Compiler *compiler, Object *object, const IrSymbol *symbol) {
    MirFunction machine = {0};
    Encoder encoder = { .object = object, .scratch = &machine.arena };
    bool ok = false;
    if (arm64_prepare_frame(compiler, symbol, &machine, &encoder.frame) &&
        (!encoder.frame.has_inline_asm || (!compiler->windows && !compiler->macos))) {
        uint32_t alignment = symbol->align > 4 ? symbol->align : 4;
        uint32_t function = object_symbol(object, asm_symbol_name(compiler, symbol->name));
        ObjSection *text = function_section(compiler, object, symbol);
        uint32_t section_index;
        size_t start;
        section_index = (uint32_t)(text - object->sections.data);
        encoder.text = text;
        if (text->align < alignment) text->align = alignment;
        buffer_align(&text->data, 4);
        while (text->data.length % alignment) emit_word(&encoder, 0xd503201f); /* nop */
        start = text->data.length;
        object_define(object, function, section_index, start, object_symbol_flags(symbol));
        ok = encode_body(compiler, &encoder, symbol, &machine);
        if (ok) {
            size_t size = text->data.length - start;
            object->symbols.data[function].size = size;
            if (compiler->windows && size / 4 >= (1u << 18)) {
                compile_error(compiler, symbol->line, "$%s is too large for a Windows ARM64 unwind record", symbol->name);
                ok = false;
            } else if (compiler->windows) {
                emit_windows_unwind(&encoder, function, (uint32_t)(size / 4));
            }
        }
    }
    arena_free(&machine.arena);
    return ok;
}
