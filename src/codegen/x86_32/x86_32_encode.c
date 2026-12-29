/* Encode allocated i386 instructions and record relocations. */
#include <string.h>

#include "codegen/data.h"
#include "x86_32.h"
#include "codegen/x86/encode.h"

typedef struct {
    uint32_t offset, block;
} BranchFixup;

typedef struct {
    Object *object;
    ObjSection *code;
    Arena *scratch;
    X86_32Frame frame;
    VECTOR(BranchFixup) branches;
} Encoder;

static void byte(Encoder *encoder, uint8_t value) { buffer_u8(&encoder->code->data, value); }

static void immediate(Encoder *encoder, uint32_t value, unsigned size) {
    buffer_word(&encoder->code->data, value, size);
}

static void relocation(Encoder *encoder, const char *name, uint8_t kind, int64_t addend) {
    object_reloc(encoder->code, encoder->object->arena, object_symbol(encoder->object, name),
                 kind, addend);
    immediate(encoder, 0, 4);
}

static void opcode_bytes(Encoder *encoder, unsigned opcode) {
    if (opcode > 0xffff) byte(encoder, (uint8_t)(opcode >> 16));
    if (opcode > 0xff) byte(encoder, (uint8_t)(opcode >> 8));
    byte(encoder, (uint8_t)opcode);
}


static uint8_t memory_relocation(uint8_t kind) {
    switch (kind) {
    case MIR_GOT: return OBJ_REL_GOT_ENTRY32;
    case MIR_GOTOFF: return OBJ_REL_GOTOFF32;
    case MIR_TLSGD: return OBJ_REL_TLSGD32;
    case MIR_SECREL: return OBJ_REL_SECREL32;
    default: return OBJ_REL_ABS32;
    }
}

static void modrm(Encoder *encoder, uint32_t register_field, MirOperand operand) {
    if (operand.kind == MIR_MEMORY && (operand.reg == MIR_FRAME || operand.reg == MIR_ARGUMENTS)) {
        operand.immediate += operand.reg == MIR_FRAME ? encoder->frame.frame_offset : X86_32_ARGUMENTS_OFFSET;
        operand.reg = EBP;
    }
    if (x86_modrm(&encoder->code->data, register_field, &operand))
        relocation(encoder, operand.symbol, memory_relocation(operand.relocation), operand.immediate);
}

static void opcode_rm(Encoder *encoder, unsigned opcode, uint32_t register_field,
                      MirOperand operand) {
    opcode_bytes(encoder, opcode);
    modrm(encoder, register_field, operand);
}

static void move(Encoder *encoder, MirOperand destination, MirOperand source, unsigned width) {
    unsigned narrow = width == 1;
    if (width == 2) byte(encoder, 0x66);
    if (source.kind == MIR_IMMEDIATE) {
        if (destination.kind == MIR_REG)
            byte(encoder, (uint8_t)((narrow ? 0xb0 : 0xb8) + destination.reg));
        else
            opcode_rm(encoder, narrow ? 0xc6 : 0xc7, 0, destination);
        immediate(encoder, (uint32_t)source.immediate, width);
    } else if (source.kind == MIR_REG) {
        opcode_rm(encoder, 0x89 - narrow, source.reg, destination);
    } else {
        opcode_rm(encoder, 0x8b - narrow, destination.reg, source);
    }
}

static void arithmetic(Encoder *encoder, unsigned group, MirOperand destination, MirOperand source) {
    if (source.kind == MIR_IMMEDIATE) {
        bool short_immediate = fits_i8(source.immediate);
        opcode_rm(encoder, short_immediate ? 0x83 : 0x81, group, destination);
        immediate(encoder, (uint32_t)source.immediate, short_immediate ? 1 : 4);
    } else if (source.kind == MIR_REG) {
        opcode_rm(encoder, group * 8 + 1, source.reg, destination);
    } else {
        opcode_rm(encoder, group * 8 + 3, destination.reg, source);
    }
}

static void touch_stack(Encoder *encoder) {
    opcode_rm(encoder, 0xf7, 0, mir_memory(ESP, 0)); /* test dword [esp], 0 */
    immediate(encoder, 0, 4);
}

static void probe_stack(Encoder *encoder, MirOperand size) {
    Buffer *code = &encoder->code->data;
    size_t loop = code->length, end_jump;
    MirOperand page = mir_immediate(X86_STACK_PAGE);
    arithmetic(encoder, 7, size, page); /* cmp size, page */
    byte(encoder, 0x72); /* jb end */
    end_jump = code->length;
    byte(encoder, 0);
    arithmetic(encoder, 5, mir_reg(ESP), page);
    touch_stack(encoder);
    arithmetic(encoder, 5, size, page);
    byte(encoder, 0xeb); /* jmp loop */
    byte(encoder, (uint8_t)(loop - code->length - 1));
    code->data[end_jump] = (char)(code->length - end_jump - 1);
    arithmetic(encoder, 5, mir_reg(ESP), size);
    touch_stack(encoder);
}

static void multiply(Encoder *encoder, MirOperand destination, MirOperand source) {
    if (source.kind == MIR_IMMEDIATE) {
        bool short_immediate = fits_i8(source.immediate);
        opcode_rm(encoder, short_immediate ? 0x6b : 0x69, destination.reg, destination);
        immediate(encoder, (uint32_t)source.immediate, short_immediate ? 1 : 4);
    } else {
        opcode_rm(encoder, 0x0faf, destination.reg, source);
    }
}

static void shift(Encoder *encoder, unsigned constant_opcode, unsigned variable_opcode,
                  unsigned group, MirOperand destination, MirOperand amount) {
    if (amount.kind == MIR_IMMEDIATE) {
        opcode_rm(encoder, constant_opcode, group, destination);
        byte(encoder, (uint8_t)amount.immediate);
    } else {
        opcode_rm(encoder, variable_opcode, group, destination);
    }
}

static void branch(Encoder *encoder, unsigned opcode, uint32_t block) {
    BranchFixup fixup;
    opcode_bytes(encoder, opcode);
    fixup.offset = (uint32_t)encoder->code->data.length;
    fixup.block = block;
    VECTOR_PUSH(encoder->scratch, encoder->branches, fixup);
    immediate(encoder, 0, 4);
}

static void call_symbol(Encoder *encoder, const char *name, uint8_t kind) {
    byte(encoder, 0xe8);
    relocation(encoder, name, kind, -4);
}

static void tls_address(Encoder *encoder, const char *name) {
    MirOperand descriptor = mir_memory(MIR_NO_REG, 0);
    descriptor.index = EBX;
    descriptor.scale = 1;
    descriptor.symbol = name;
    descriptor.relocation = MIR_TLSGD;
    /* The linker recognizes this LEA and call as one TLS relaxation sequence. */
    opcode_rm(encoder, 0x8d, EAX, descriptor);
    call_symbol(encoder, "___tls_get_addr", OBJ_REL_PLT32);
}

static void atomic_word(Encoder *encoder, uint16_t opcode, MirOperand location,
                        MirOperand value, unsigned width) {
    unsigned encoding = opcode == X86_32_XADD ? 0x0fc0
                       : opcode == X86_32_CMPXCHG ? 0x0fb0 : 0x86;
    if (opcode != X86_32_XCHG) byte(encoder, 0xf0);
    if (width == 2) byte(encoder, 0x66);
    opcode_rm(encoder, encoding + (width != 1), value.reg, location);
}

static bool encode_instruction(Encoder *encoder, const MirInstruction *instruction) {
    static const uint8_t groups[X86_32_OPCOUNT] = {
        [X86_32_ADD] = 0, [X86_32_OR] = 1, [X86_32_ADC] = 2, [X86_32_SBB] = 3,
        [X86_32_AND] = 4, [X86_32_SUB] = 5, [X86_32_XOR] = 6, [X86_32_CMP] = 7,
        [X86_32_SHL] = 4, [X86_32_SHR] = 5, [X86_32_SAR] = 7,
        [X86_32_MUL1] = 4, [X86_32_IMUL1] = 5, [X86_32_DIV] = 6, [X86_32_IDIV] = 7,
    };
    static const struct { uint8_t opcode, digit; } x87[X86_32_OPCOUNT] = {
        [X86_32_FLDS] = {0xd9, 0}, [X86_32_FLDL] = {0xdd, 0},
        [X86_32_FSTPS] = {0xd9, 3}, [X86_32_FSTPL] = {0xdd, 3},
        [X86_32_FADDS] = {0xd8, 0}, [X86_32_FADDL] = {0xdc, 0},
        [X86_32_FSUBS] = {0xd8, 4}, [X86_32_FSUBL] = {0xdc, 4},
        [X86_32_FMULS] = {0xd8, 1}, [X86_32_FMULL] = {0xdc, 1},
        [X86_32_FDIVS] = {0xd8, 6}, [X86_32_FDIVL] = {0xdc, 6},
        [X86_32_FILDL] = {0xdb, 0}, [X86_32_FILDQ] = {0xdf, 5},
        [X86_32_FISTTPL] = {0xdb, 1}, [X86_32_FISTTPQ] = {0xdd, 1},
    };
    MirOperand destination = instruction->operands[0], source = instruction->operands[1];
    uint16_t opcode = instruction->opcode;

    if (opcode >= X86_32_OPCOUNT) return false;
    if (x87[opcode].opcode) {
        opcode_rm(encoder, x87[opcode].opcode, x87[opcode].digit, destination);
        return true;
    }
    switch (opcode) {
    case X86_32_MOV:
    case X86_32_COPY: move(encoder, destination, source, 4); break;
    case X86_32_MOVB: move(encoder, destination, source, 1); break;
    case X86_32_MOVW: move(encoder, destination, source, 2); break;
    case X86_32_REP_MOVSB: opcode_bytes(encoder, 0xf3a4); break;
    case X86_32_MOVZX8: opcode_rm(encoder, 0x0fb6, destination.reg, source); break;
    case X86_32_MOVZX16: opcode_rm(encoder, 0x0fb7, destination.reg, source); break;
    case X86_32_MOVSX8: opcode_rm(encoder, 0x0fbe, destination.reg, source); break;
    case X86_32_MOVSX16: opcode_rm(encoder, 0x0fbf, destination.reg, source); break;
    case X86_32_LEA: opcode_rm(encoder, 0x8d, destination.reg, source); break;
    case X86_32_GOT_BASE:
        call_symbol(encoder, destination.symbol, OBJ_REL_PC32);
        byte(encoder, 0x05); /* add imm32, eax */
        /* The thunk returns the address of the ADD, one byte before its immediate. */
        relocation(encoder, "_GLOBAL_OFFSET_TABLE_", OBJ_REL_GOTPC32, 1);
        break;
    case X86_32_TLS_GD: tls_address(encoder, destination.symbol); break;
    case X86_32_TLS_ARRAY:
        opcode_rm(encoder, 0x648b, destination.reg, mir_memory(MIR_NO_REG, 0x2c));
        break;
    case X86_32_PROBE_STACK: probe_stack(encoder, destination); break;
    case X86_32_ADD: case X86_32_SUB: case X86_32_ADC: case X86_32_SBB:
    case X86_32_AND: case X86_32_OR: case X86_32_XOR: case X86_32_CMP:
        arithmetic(encoder, groups[opcode], destination, source);
        break;
    case X86_32_IMUL: multiply(encoder, destination, source); break;
    case X86_32_MUL1: case X86_32_IMUL1: case X86_32_DIV: case X86_32_IDIV:
        opcode_rm(encoder, 0xf7, groups[opcode], destination);
        break;
    case X86_32_CDQ: byte(encoder, 0x99); break;
    case X86_32_SHL: case X86_32_SHR: case X86_32_SAR:
        shift(encoder, 0xc1, 0xd3, groups[opcode], destination, source);
        break;
    case X86_32_SHLD: shift(encoder, 0x0fa4, 0x0fa5, EDX, destination, source); break;
    case X86_32_SHRD: shift(encoder, 0x0fac, 0x0fad, EDX, destination, source); break;
    case X86_32_TEST:
        if (source.kind == MIR_IMMEDIATE) {
            opcode_rm(encoder, 0xf7, 0, destination);
            immediate(encoder, (uint32_t)source.immediate, 4);
        } else {
            opcode_rm(encoder, 0x85, source.reg, destination);
        }
        break;
    case X86_32_SETCC: opcode_rm(encoder, 0x0f90 + instruction->condition, 0, destination); break;
    case X86_32_CMOV:
        opcode_rm(encoder, 0x0f40 + instruction->condition, destination.reg, source);
        break;
    case X86_32_BSF: opcode_rm(encoder, 0x0fbc, destination.reg, source); break;
    case X86_32_BSR: opcode_rm(encoder, 0x0fbd, destination.reg, source); break;
    case X86_32_BSWAP: opcode_bytes(encoder, 0x0fc8 + destination.reg); break;
    case X86_32_XADD: case X86_32_XCHG: case X86_32_CMPXCHG:
        atomic_word(encoder, opcode, destination, source, instruction->width);
        break;
    case X86_32_CMPXCHG8B: opcode_rm(encoder, 0xf00fc7, 1, destination); break;
    case X86_32_MOVQ_TO_XMM0: opcode_rm(encoder, 0xf30f7e, 0, destination); break;
    case X86_32_MOVQ_FROM_XMM0: opcode_rm(encoder, 0x660fd6, 0, destination); break;
    case X86_32_MFENCE: opcode_bytes(encoder, 0x0faef0); break;
    case X86_32_JMP: branch(encoder, 0xe9, (uint32_t)destination.immediate); break;
    case X86_32_JCC: branch(encoder, 0x0f80 + instruction->condition, (uint32_t)destination.immediate); break;
    case X86_32_CALL:
        if (destination.kind == MIR_SYMBOL)
            call_symbol(encoder, destination.symbol, OBJ_REL_PC32);
        else
            opcode_rm(encoder, 0xff, 2, destination);
        break;
    case X86_32_UD2: opcode_bytes(encoder, 0x0f0b); break;
    case X86_32_FCHS: opcode_bytes(encoder, 0xd9e0); break;
    case X86_32_FUCOMIP: opcode_bytes(encoder, 0xdfe9); break;
    case X86_32_FSTP0: opcode_bytes(encoder, 0xddd8); break;
    default: return false;
    }
    return true;
}

static void prologue(Encoder *encoder, bool windows) {
    const X86_32Frame *frame = &encoder->frame;
    int index;
    byte(encoder, 0x55); /* push ebp */
    move(encoder, mir_reg(EBP), mir_reg(ESP), 4);
    for (index = 0; index < frame->saved_count; index++)
        byte(encoder, (uint8_t)(0x50 + frame->saved[index]));
    if (frame->reservation) {
        if (windows && frame->reservation >= X86_STACK_PAGE) {
            move(encoder, mir_reg(ESI), mir_immediate(frame->reservation), 4);
            probe_stack(encoder, mir_reg(ESI));
        } else {
            arithmetic(encoder, 5, mir_reg(ESP), mir_immediate(frame->reservation));
            if (windows) touch_stack(encoder);
        }
    }
}

static void epilogue(Encoder *encoder, uint32_t pop_bytes) {
    const X86_32Frame *frame = &encoder->frame;
    int index;
    if (frame->saved_count)
        opcode_rm(encoder, 0x8d, ESP, mir_memory(EBP, -4 * frame->saved_count));
    else
        move(encoder, mir_reg(ESP), mir_reg(EBP), 4);
    for (index = frame->saved_count; index-- > 0;)
        byte(encoder, (uint8_t)(0x58 + frame->saved[index]));
    byte(encoder, 0x5d); /* pop ebp */
    byte(encoder, pop_bytes ? 0xc2 : 0xc3);
    if (pop_bytes) immediate(encoder, pop_bytes, 2);
}

static bool encode_block(Encoder *encoder, const MirBlock *block,
                         Compiler *compiler, const IrSymbol *symbol) {
    for (uint32_t position = 0; position < block->instructions.length; position++) {
        const MirInstruction *instruction = &block->instructions.data[position];
        if (instruction->opcode == X86_32_RET) {
            epilogue(encoder, (uint32_t)instruction->operands[0].immediate);
        } else if (!encode_instruction(encoder, instruction)) {
            if (instruction->opcode != X86_32_TEXT)
                compile_error(compiler, symbol->line, "cannot encode x86-32 instruction %u in $%s",
                              (unsigned)instruction->opcode, symbol->name);
            return false;
        }
    }
    return true;
}

static bool encode_function(Encoder *encoder, const MirFunction *function,
                            Compiler *compiler, const IrSymbol *symbol) {
    uint32_t *block_offsets = arena_alloc(encoder->scratch, function->blocks.length * sizeof(uint32_t));
    uint32_t index, symbol_index, start, alignment = symbol->align ? symbol->align : 16;

    if (encoder->code->align < alignment) encoder->code->align = alignment;
    while (encoder->code->data.length % alignment) byte(encoder, 0x90);
    start = (uint32_t)encoder->code->data.length;
    prologue(encoder, compiler->windows);
    for (index = 0; index < function->blocks.length; index++) {
        block_offsets[index] = (uint32_t)encoder->code->data.length;
        if (!encode_block(encoder, &function->blocks.data[index], compiler, symbol))
            return false;
    }
    for (index = 0; index < encoder->branches.length; index++) {
        const BranchFixup *fixup = &encoder->branches.data[index];
        uint32_t displacement = block_offsets[fixup->block] - (fixup->offset + 4);
        write_u32_at(&encoder->code->data, fixup->offset, displacement);
    }
    symbol_index = object_symbol(encoder->object, asm_symbol_name(compiler, symbol->name));
    object_define(encoder->object, symbol_index,
                  (uint32_t)(encoder->code - encoder->object->sections.data), start,
                  object_symbol_flags(symbol));
    encoder->object->symbols.data[symbol_index].size = encoder->code->data.length - start;
    return true;
}

bool x86_32_function_object(Compiler *compiler, Object *object, const IrSymbol *symbol) {
    MirFunction function = {0};
    Encoder encoder = {0};
    bool encoded = false;

    if (x86_32_prepare_frame(compiler, symbol, &function, &encoder.frame)) {
        encoder.object = object;
        encoder.code = function_section(compiler, object, symbol);
        encoder.scratch = &function.arena;
        encoded = encode_function(&encoder, &function, compiler, symbol);
    }
    arena_free(&function.arena);
    return encoded;
}

void x86_32_write_got_thunk(Object *object, const char *name) {
    static const unsigned char code[] = {0x8b, 0x04, 0x24, 0xc3}; /* mov (esp), eax; ret */
    ObjSection *section = object_section(object, ".text", OBJ_SECTION_EXEC);
    uint32_t symbol = object_symbol(object, name);
    object_define(object, symbol, (uint32_t)(section - object->sections.data),
                  section->data.length, OBJ_SYMBOL_FUNCTION);
    object->symbols.data[symbol].size = sizeof code;
    buffer_put(&section->data, (const char *)code, sizeof code);
}
