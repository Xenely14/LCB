/* MIR -> machine code. Each opcode's encoding mirrors the AT&T template it would
 * otherwise have printed in x86_emit.c (opcode_table there is the reference this
 * file was checked against, operand by operand, width by width): the same operand
 * widths, the same choice of which operand is the ModRM.rm side, the same registers
 * hardcoded where the ISA hardcodes them (CL for a variable shift count, RDX for
 * the adjacent word of a double shift). Jumps and calls always use the 32-bit
 * relative form. This avoids a relaxation pass at the cost of a few bytes of
 * padding on short jumps.
 *
 * A block's own target address is resolved after the whole function is laid out
 * (fixups below); a symbol's is left to the linker, as a relocation on the object
 * file's own code (relocs below). */
#include <stdlib.h>
#include <string.h>

#include "codegen/data.h"
#include "codegen/x86/encode.h"
#include "x86.h"

/* Windows x64 UNWIND_CODE operation codes (the ones the prologues below ever
 * need; UWOP_PUSH_MACHFRAME and the exception-handler/chaining features of
 * UNWIND_INFO are for the OS's own trap frames and are not used here). */
enum {
    UWOP_PUSH_NONVOL,
    UWOP_ALLOC_LARGE,
    UWOP_ALLOC_SMALL,
    UWOP_SET_FPREG,
    UWOP_SAVE_NONVOL,
    UWOP_SAVE_NONVOL_FAR,
    UWOP_SAVE_XMM128 = 8,
    UWOP_SAVE_XMM128_FAR
};

typedef struct {
    uint32_t patch;  /* byte offset, in the section, of the 4-byte field to fill in */
    uint32_t target; /* block index */
} Fixup;

/* One Windows x64 UNWIND_CODE (or, for the two- and three-slot ops, the first
 * of the slots it occupies): collected in prologue encoding order and written
 * out reversed, as the format requires (the unwinder reverses the prolog by
 * replaying codes from the end of the prolog backwards). code_offset is the
 * byte offset, from the function's own start, of the end of the instruction
 * the code describes -- the offset "this operation has already happened by". */
typedef struct {
    uint8_t code_offset;
    uint8_t op;   /* UWOP_* */
    uint8_t info; /* the op's OpInfo nibble */
    int extra_slots; /* 0, 1 or 2 more 16-bit slots after this code's own */
    uint32_t extra;  /* their value (scaled for a single slot, raw bytes for two) */
} UnwindCode;

typedef struct {
    Compiler *compiler;
    Object *object;
    ObjSection *code;
    uint32_t code_section;
    const MirFunction *machine;
    uint32_t function_index;
    uint32_t *block_offsets;
    VECTOR(Fixup) fixups;
    bool windows;
    VECTOR(UnwindCode) unwind; /* Windows only */
    uint32_t function_start;   /* offset of this function's first byte in its section */

    X86Frame frame;
} Encoder;

/* ---------------- bytes ---------------- */

static void u8(Encoder *e, uint8_t value) { buffer_u8(&e->code->data, value); }
static void u32(Encoder *e, uint32_t value) { buffer_u32(&e->code->data, value); }

static void imm_sized(Encoder *e, int64_t value, int size) {
    buffer_word(&e->code->data, (uint64_t)value, (unsigned)size);
}

static void reloc(Encoder *e, const char *symbol_name, uint8_t kind, int64_t addend) {
    object_reloc(e->code, e->object->arena, object_symbol(e->object, symbol_name), kind, addend);
}

/* ---------------- registers ---------------- */

/* The 3-bit field (register number & 7) and whether it needs a REX extension bit;
 * a float operand's register is MIR_FIRST_FLOAT-biased and must be un-biased by the
 * caller (as_xmm_rm) before it reaches these. */
static int low3(uint32_t reg) { return (int)(reg & 7); }
static bool ext(uint32_t reg) { return (reg & 8) != 0; }
/* al/cl/dl/bl/spl/bpl/sil/dil cannot be reached at all without some REX byte present. */
static bool is_legacy_high_clash(uint32_t reg) { return reg >= RSP && reg <= RDI; }

/* ---------------- REX, then opcode, then ModRM + SIB + displacement ---------------- */

/* w: REX.W (64-bit operand). reg: the ModRM.reg field -- a real register (0..15), or
 * (for an immediate-group opcode) the fixed digit the opcode itself names (0..7, never
 * needs an extension bit). rm: the operand supplying ModRM.rm (and SIB/displacement,
 * if it is memory): a register, or memory as described by mir.h, including a symbol to
 * relocate. byte_size: true when THIS INSTRUCTION's narrow (8-bit) opcode form is in
 * use, the one case where accessing spl/bpl/sil/dil forces a REX byte that would
 * otherwise be skipped, and where reg, if it names a real register, is itself 8-bit. */
static void emit_rex(Encoder *e, bool w, int reg, const MirOperand *rm, bool byte_size) {
    uint32_t base = rm->kind == MIR_MEMORY ? rm->reg : MIR_NO_REG;
    uint32_t index = rm->kind == MIR_MEMORY ? rm->index : MIR_NO_REG;
    bool reg_is_register = reg >= 0 && reg < 16;
    bool need_rex = w || (reg_is_register && ext((uint32_t)reg)) ||
                    (rm->kind == MIR_REG && ext(rm->reg)) ||
                    (rm->kind == MIR_MEMORY && base != MIR_NO_REG && ext(base)) ||
                    (rm->kind == MIR_MEMORY && index != MIR_NO_REG && ext(index)) ||
                    (byte_size && rm->kind == MIR_REG && is_legacy_high_clash(rm->reg)) ||
                    (byte_size && reg_is_register && is_legacy_high_clash((uint32_t)reg));
    if (need_rex) {
        uint8_t byte = 0x40;
        if (w) byte |= 8;
        if (reg_is_register && ext((uint32_t)reg)) byte |= 4;
        if (index != MIR_NO_REG && ext(index)) byte |= 2;
        if (rm->kind == MIR_REG ? ext(rm->reg) : (base != MIR_NO_REG && ext(base))) byte |= 1;
        u8(e, byte);
    }
}

/* trailing: how many more bytes (typically an immediate) follow the ModRM/SIB/
 * displacement before this instruction ends -- needed to compute a PC-relative
 * relocation's addend (the distance from the relocated field's end to the next
 * instruction). 0 for every form with no trailing immediate. */
static void emit_modrm(Encoder *e, int reg, const MirOperand *rm, int trailing) {
    if (!x86_modrm(&e->code->data, (uint32_t)reg, rm)) return;
    bool relative = rm->kind != MIR_MEMORY || (rm->reg == MIR_NO_REG && rm->index == MIR_NO_REG);
    uint8_t kind = relative && rm->relocation == MIR_TLVP ? OBJ_REL_TLV32 : rm->relocation;
    int64_t addend = rm->immediate;
    if (relative || (kind != OBJ_REL_TPOFF32 && kind != OBJ_REL_SECREL32)) addend -= 4 + trailing;
    reloc(e, rm->symbol, kind, addend);
    u32(e, 0);
}

static void op1(Encoder *e, uint8_t opcode, bool w, int reg, MirOperand rm, bool byte_size,
                int trailing) {
    emit_rex(e, w, reg, &rm, byte_size);
    u8(e, opcode);
    emit_modrm(e, reg, &rm, trailing);
}

static void op2(Encoder *e, uint8_t opcode2, bool w, int reg, MirOperand rm, bool byte_size,
               int trailing) {
    emit_rex(e, w, reg, &rm, byte_size);
    u8(e, 0x0f);
    u8(e, opcode2);
    emit_modrm(e, reg, &rm, trailing);
}

/* ---------------- operand access ---------------- */

/* A register or frame/argument-area memory operand, with MIR_FRAME/MIR_ARGUMENTS
 * resolved to their real rbp-relative place, exactly as x86_emit.c's print_memory does. */
static MirOperand resolved(const Encoder *e, MirOperand operand) {
    if (operand.kind == MIR_MEMORY && (operand.reg == MIR_FRAME || operand.reg == MIR_ARGUMENTS)) {
        operand.immediate += operand.reg == MIR_FRAME ? e->frame.frame_offset : e->frame.arguments_offset;
        operand.reg = RBP;
    }
    return operand;
}

/* A register operand naming a float register (xmm0..xmm15, MIR_FIRST_FLOAT-biased)
 * un-biased to the raw 0..15 the encoding wants; left alone otherwise (plain register,
 * or memory, which carries no such bias). */
static MirOperand as_xmm_rm(MirOperand operand) {
    if (operand.kind == MIR_REG) operand.reg -= MIR_FIRST_FLOAT;
    return operand;
}
static int xmm_of(uint32_t reg) { return (int)(reg - MIR_FIRST_FLOAT); }

/* ---------------- integer arithmetic and comparisons ---------------- */

/* Opcode families sit at group*8 + {0:rm8,r8  1:rm,r  2:r8,rm8  3:r,rm}, and group 1's
 * own immediate-group opcode (0x80/81/83) reuses the same "group" as ModRM.reg's digit. */
static int alu_group(uint16_t opcode) {
    switch (opcode) {
    case X86_ADD: return 0;
    case X86_OR: return 1;
    case X86_ADC: return 2;
    case X86_SBB: return 3;
    case X86_AND: return 4;
    case X86_SUB: return 5;
    case X86_XOR: return 6;
    case X86_CMP: return 7;
    default: return 0;
    }
}

static void encode_alu(Encoder *e, const MirInstruction *instruction) {
    int group = alu_group(instruction->opcode), width = instruction->width;
    bool w = width == 8;
    MirOperand dst = resolved(e, instruction->operands[0]), src = resolved(e, instruction->operands[1]);
    if (width == 2) u8(e, 0x66);
    if (src.kind == MIR_IMMEDIATE) {
        bool byte = width == 1;
        bool small = !byte && fits_i8(src.immediate);
        int imm_size = byte || small ? 1 : width == 2 ? 2 : 4;
        op1(e, (uint8_t)(byte ? 0x80 : small ? 0x83 : 0x81), w, group, dst, byte, imm_size);
        imm_sized(e, src.immediate, imm_size);
    } else if (src.kind == MIR_MEMORY) {
        op1(e, (uint8_t)(group * 8 + (width == 1 ? 2 : 3)), w, (int)dst.reg, src, width == 1, 0);
    } else {
        op1(e, (uint8_t)(group * 8 + (width == 1 ? 0 : 1)), w, (int)src.reg, dst, width == 1, 0);
    }
}

/* mov, and (separately) the movabs/zext/movzx/movsx/lea family: each a "load into a
 * register" or "store a register/immediate" with only one encoding shape, so each gets
 * its own small case in the dispatch below rather than sharing encode_alu's three-way
 * split (there is no immediate-group digit to reuse here). */
static void encode_mov(Encoder *e, const MirInstruction *instruction, int width) {
    bool w = width == 8;
    MirOperand dst = resolved(e, instruction->operands[0]), src = resolved(e, instruction->operands[1]);
    if (width == 2) u8(e, 0x66);
    if (src.kind == MIR_IMMEDIATE) {
        bool byte = width == 1;
        int imm_size = byte ? 1 : width == 2 ? 2 : 4;
        op1(e, (uint8_t)(byte ? 0xc6 : 0xc7), w, 0, dst, byte, imm_size);
        imm_sized(e, src.immediate, imm_size);
    } else if (src.kind == MIR_MEMORY) {
        op1(e, (uint8_t)(width == 1 ? 0x8a : 0x8b), w, (int)dst.reg, src, width == 1, 0);
    } else {
        op1(e, (uint8_t)(width == 1 ? 0x88 : 0x89), w, (int)src.reg, dst, width == 1, 0);
    }
}

/* A single-operand "group 3" instruction (mul/imul/div/idiv, opcode f6/f7) or the
 * call/jmp-through-a-register-or-memory form (opcode ff): digit picks the opcode
 * extension, and width picks the f6-vs-f7 (byte vs wide) opcode and, for wide, whether
 * a 0x66 prefix or REX.W is also needed. */
static void encode_group3(Encoder *e, uint8_t base_opcode, int digit, MirOperand rm, int width) {
    if (width == 2) u8(e, 0x66);
    op1(e, (uint8_t)(width == 1 ? base_opcode : base_opcode + 1), width == 8, digit, rm,
       width == 1, 0);
}

static int shift_digit(uint16_t opcode) {
    return opcode == X86_SHL ? 4 : opcode == X86_SAR ? 7 : 5; /* SHR */
}

static void encode_shift(Encoder *e, const MirInstruction *instruction) {
    MirOperand dst = resolved(e, instruction->operands[0]);
    MirOperand count = instruction->operands[1];
    int width = instruction->width, digit = shift_digit(instruction->opcode);
    if (width == 2) u8(e, 0x66);
    if (count.kind == MIR_IMMEDIATE) {
        op1(e, (uint8_t)(width == 1 ? 0xc0 : 0xc1), width == 8, digit, dst, width == 1, 1);
        u8(e, (uint8_t)count.immediate);
    } else { /* the ISA allows only %cl here; the register allocator already placed it there */
        op1(e, (uint8_t)(width == 1 ? 0xd2 : 0xd3), width == 8, digit, dst, width == 1, 0);
    }
}

static int condition_code(const MirInstruction *instruction) { return instruction->condition; }

/* ---------------- float (SSE2 scalar) ---------------- */

/* A mandatory prefix (66/F2/F3, or none) plus a two-byte 0F opcode: FADD/FSUB/FMUL/
 * FDIV/FMOV/UCOMI/CVTSS2SD/CVTSD2SS/FCOPY all share this shape, differing only in
 * prefix byte and opcode. reg_xmm is already the raw 0..15 xmm number. */
static void encode_float_rr(Encoder *e, uint8_t mandatory_prefix, uint8_t opcode2, int reg_xmm,
                            MirOperand rm) {
    if (mandatory_prefix) u8(e, mandatory_prefix);
    op2(e, opcode2, false, reg_xmm, as_xmm_rm(rm), false, 0);
}

static void encode_float(Encoder *e, const MirInstruction *instruction) {
    uint16_t opcode = instruction->opcode;
    bool single = instruction->width == 4;
    MirOperand dst = resolved(e, instruction->operands[0]), src = resolved(e, instruction->operands[1]);
    switch (opcode) {
    case X86_FADD: case X86_FSUB: case X86_FMUL: case X86_FDIV: {
        static const uint8_t op[] = {0x58, 0x5c, 0x59, 0x5e};
        int which = opcode == X86_FADD ? 0 : opcode == X86_FSUB ? 1 : opcode == X86_FMUL ? 2 : 3;
        encode_float_rr(e, (uint8_t)(single ? 0xf3 : 0xf2), op[which], xmm_of(dst.reg), src);
        return;
    }
    case X86_UCOMI:
        encode_float_rr(e, (uint8_t)(single ? 0 : 0x66), 0x2e, xmm_of(dst.reg), src);
        return;
    case X86_FMOV: case X86_MOVUPS: {
        uint8_t prefix = opcode == X86_MOVUPS ? 0 : (uint8_t)(single ? 0xf3 : 0xf2);
        if (dst.kind == MIR_MEMORY)
            encode_float_rr(e, prefix, 0x11, xmm_of(src.reg), dst);
        else
            encode_float_rr(e, prefix, 0x10, xmm_of(dst.reg), src);
        return;
    }
    case X86_FCOPY: encode_float_rr(e, 0, 0x28, xmm_of(dst.reg), src); return;
    case X86_CVTSS2SD: encode_float_rr(e, 0xf3, 0x5a, xmm_of(dst.reg), src); return;
    case X86_CVTSD2SS: encode_float_rr(e, 0xf2, 0x5a, xmm_of(dst.reg), src); return;
    default: return;
    }
}

/* cvtsi2ss/sd (int -> float: ModRM.reg is the xmm destination, rm is the integer
 * source) and cvttss/sd2si (float -> int: ModRM.reg is the integer destination, rm is
 * the xmm source) need REX.W from the *integer* operand's own width, not a fixed
 * single/double choice, so they are encoded directly rather than through
 * encode_float_rr above. */
static void encode_convert(Encoder *e, const MirInstruction *instruction) {
    uint16_t opcode = instruction->opcode;
    bool to_float = opcode == X86_CVTSI2SS || opcode == X86_CVTSI2SD;
    bool single = opcode == X86_CVTSI2SS || opcode == X86_CVTTSS2SI;
    MirOperand dst = instruction->operands[0], src = resolved(e, instruction->operands[1]);
    u8(e, (uint8_t)(single ? 0xf3 : 0xf2));
    if (to_float) op2(e, 0x2a, instruction->width == 8, xmm_of(dst.reg), src, false, 0);
    else op2(e, 0x2c, instruction->width == 8, (int)dst.reg, as_xmm_rm(src), false, 0);
}

static void encode_movd(Encoder *e, const MirInstruction *instruction) {
    MirOperand dst = resolved(e, instruction->operands[0]), src = resolved(e, instruction->operands[1]);
    bool w = instruction->width == 8;
    bool dst_float = dst.kind == MIR_REG && dst.reg >= MIR_FIRST_FLOAT;
    u8(e, 0x66);
    if (dst_float) op2(e, 0x6e, w, xmm_of(dst.reg), src, false, 0); /* src: gpr or memory, as-is */
    else op2(e, 0x7e, w, xmm_of(src.reg), dst, false, 0);          /* dst: gpr or memory, as-is */
}

/* ---------------- jumps, calls ---------------- */

static void fixup(Encoder *e, uint32_t target_block) {
    Fixup entry;
    entry.patch = (uint32_t)e->code->data.length;
    entry.target = target_block;
    VECTOR_PUSH(e->object->arena, e->fixups, entry);
    u32(e, 0);
}

static void encode_jmp(Encoder *e, uint8_t opcode_byte, uint8_t opcode2, MirOperand target) {
    if (opcode2) {
        u8(e, opcode_byte);
        u8(e, opcode2);
    } else {
        u8(e, opcode_byte);
    }
    fixup(e, (uint32_t)target.immediate);
}

static void encode_call(Encoder *e, const MirInstruction *instruction) {
    MirOperand target = resolved(e, instruction->operands[0]);
    if (target.kind == MIR_SYMBOL) {
        if (target.relocation == MIR_TLSGD) {
            static const uint8_t load[] = {0x66, 0x48, 0x8d, 0x3d};
            static const uint8_t call_prefix[] = {0x66, 0x66, 0x48};
            /* Keep the ABI's padded LEA and call adjacent for linker relaxation. */
            buffer_put(&e->code->data, (const char *)load, sizeof load);
            reloc(e, target.symbol, OBJ_REL_TLSGD, -4);
            u32(e, 0);
            buffer_put(&e->code->data, (const char *)call_prefix, sizeof call_prefix);
            target.symbol = "__tls_get_addr";
            target.relocation = MIR_PLT;
        }
        u8(e, 0xe8);
        reloc(e, target.symbol, target.relocation, -4);
        u32(e, 0);
        return;
    }
    /* call r/m64: the operand size is fixed at 64 bits in long mode, no REX.W needed. */
    op1(e, 0xff, false, 2, target, false, 0);
}

/* ---------------- dispatch ---------------- */

static bool encode_instruction(Encoder *e, const MirInstruction *instruction) {
    uint16_t opcode = instruction->opcode;
    int width = instruction->width;
    MirOperand dst, src;

    switch (opcode) {
    case X86_ADD: case X86_SUB: case X86_ADC: case X86_SBB:
    case X86_AND: case X86_OR: case X86_XOR: case X86_CMP:
        encode_alu(e, instruction);
        return true;
    case X86_TEST:
        dst = resolved(e, instruction->operands[0]);
        src = resolved(e, instruction->operands[1]);
        if (width == 2) u8(e, 0x66);
        if (src.kind == MIR_IMMEDIATE) {
            int imm_size = width == 1 ? 1 : width == 2 ? 2 : 4;
            op1(e, (uint8_t)(width == 1 ? 0xf6 : 0xf7), width == 8, 0, dst, width == 1, imm_size);
            imm_sized(e, src.immediate, imm_size);
        } else {
            op1(e, (uint8_t)(width == 1 ? 0x84 : 0x85), width == 8, (int)src.reg, dst, width == 1, 0);
        }
        return true;
    case X86_MOV:
        encode_mov(e, instruction, width);
        return true;
    case X86_ZEXT32: /* movl always: the write to the 32-bit half zero-extends to 64 for free */
        encode_mov(e, instruction, 4);
        return true;
    case X86_COPY:
        dst = instruction->operands[0];
        src = instruction->operands[1];
        op1(e, 0x89, true, (int)src.reg, dst, false, 0);
        return true;
    case X86_MOVABS:
        dst = instruction->operands[0];
        u8(e, (uint8_t)(0x48 | (ext(dst.reg) ? 1 : 0)));
        u8(e, (uint8_t)(0xb8 + low3(dst.reg)));
        buffer_u64(&e->code->data, (uint64_t)instruction->operands[1].immediate);
        return true;
    case X86_MOVZX8: case X86_MOVZX16: /* dest always 32-bit: same free-zero-extend trick */
        dst = instruction->operands[0];
        src = resolved(e, instruction->operands[1]);
        op2(e, (uint8_t)(opcode == X86_MOVZX8 ? 0xb6 : 0xb7), false, (int)dst.reg, src,
           opcode == X86_MOVZX8, 0);
        return true;
    case X86_MOVSX8: case X86_MOVSX16:
        dst = instruction->operands[0];
        src = resolved(e, instruction->operands[1]);
        if (width == 2) u8(e, 0x66);
        op2(e, (uint8_t)(opcode == X86_MOVSX8 ? 0xbe : 0xbf), width == 8, (int)dst.reg, src,
           opcode == X86_MOVSX8, 0);
        return true;
    case X86_MOVSX32:
        dst = instruction->operands[0];
        src = resolved(e, instruction->operands[1]);
        op1(e, 0x63, true, (int)dst.reg, src, false, 0);
        return true;
    case X86_LEA:
        dst = instruction->operands[0];
        src = resolved(e, instruction->operands[1]);
        if (width == 2) u8(e, 0x66);
        op1(e, 0x8d, width == 8, (int)dst.reg, src, false, 0);
        return true;
    case X86_IMUL:
        dst = instruction->operands[0];
        src = resolved(e, instruction->operands[1]);
        if (width == 2) u8(e, 0x66);
        if (src.kind == MIR_IMMEDIATE) {
            /* Two-address "imul reg, imm" is really the three-address reg,reg,imm
             * form with the same register in both the reg and rm fields. */
            bool small = fits_i8(src.immediate);
            int imm_size = small ? 1 : width == 2 ? 2 : 4;
            op1(e, (uint8_t)(small ? 0x6b : 0x69), width == 8, (int)dst.reg, dst, false, imm_size);
            imm_sized(e, src.immediate, imm_size);
        } else {
            op2(e, 0xaf, width == 8, (int)dst.reg, src, false, 0);
        }
        return true;
    case X86_SHL: case X86_SHR: case X86_SAR:
        encode_shift(e, instruction);
        return true;
    case X86_SHLD: case X86_SHRD: {
        uint8_t code = opcode == X86_SHLD ? 0xa4 : 0xac;
        dst = resolved(e, instruction->operands[0]);
        src = instruction->operands[1];
        if (width == 2) u8(e, 0x66);
        if (src.kind == MIR_IMMEDIATE) {
            op2(e, code, width == 8, RDX, dst, false, 1);
            u8(e, (uint8_t)src.immediate);
        } else {
            op2(e, (uint8_t)(code + 1), width == 8, RDX, dst, false, 0);
        }
        return true;
    }
    case X86_BTC:
        dst = resolved(e, instruction->operands[0]);
        src = instruction->operands[1];
        if (width == 2) u8(e, 0x66);
        if (src.kind == MIR_IMMEDIATE) {
            op2(e, 0xba, width == 8, 7, dst, false, 1);
            u8(e, (uint8_t)src.immediate);
        } else {
            op2(e, 0xbb, width == 8, (int)src.reg, dst, false, 0);
        }
        return true;
    case X86_SETCC:
        dst = resolved(e, instruction->operands[0]);
        op2(e, (uint8_t)(0x90 + condition_code(instruction)), false, 0, dst, true, 0);
        return true;
    case X86_CMOV:
        dst = instruction->operands[0];
        src = resolved(e, instruction->operands[1]);
        if (width == 2) u8(e, 0x66);
        op2(e, (uint8_t)(0x40 + condition_code(instruction)), width == 8, (int)dst.reg, src, false, 0);
        return true;
    case X86_BSF: case X86_BSR:
        dst = instruction->operands[0];
        src = resolved(e, instruction->operands[1]);
        if (width == 2) u8(e, 0x66);
        op2(e, opcode == X86_BSF ? 0xbc : 0xbd, width == 8, (int)dst.reg, src, false, 0);
        return true;
    case X86_BSWAP:
        dst = instruction->operands[0];
        emit_rex(e, width == 8, 0, &dst, false);
        u8(e, 0x0f);
        u8(e, (uint8_t)(0xc8 + low3(dst.reg)));
        return true;
    case X86_XADD: case X86_XCHG: case X86_CMPXCHG:
        dst = resolved(e, instruction->operands[0]);
        src = instruction->operands[1];
        if (opcode != X86_XCHG) u8(e, 0xf0);
        if (width == 2) u8(e, 0x66);
        if (opcode == X86_XCHG)
            op1(e, width == 1 ? 0x86 : 0x87, width == 8, (int)src.reg, dst, width == 1, 0);
        else
            op2(e, (uint8_t)((opcode == X86_XADD ? 0xc0 : 0xb0) + (width != 1)),
                width == 8, (int)src.reg, dst, width == 1, 0);
        return true;
    case X86_MFENCE:
        u8(e, 0x0f);
        u8(e, 0xae);
        u8(e, 0xf0);
        return true;
    case X86_MUL1: encode_group3(e, 0xf6, 4, resolved(e, instruction->operands[0]), width); return true;
    case X86_IMUL1: encode_group3(e, 0xf6, 5, resolved(e, instruction->operands[0]), width); return true;
    case X86_DIV: encode_group3(e, 0xf6, 6, resolved(e, instruction->operands[0]), width); return true;
    case X86_IDIV: encode_group3(e, 0xf6, 7, resolved(e, instruction->operands[0]), width); return true;
    case X86_CDQ: u8(e, 0x99); return true;
    case X86_CQO: u8(e, 0x48); u8(e, 0x99); return true;
    case X86_JMP: encode_jmp(e, 0xe9, 0, instruction->operands[0]); return true;
    case X86_JCC:
        encode_jmp(e, 0x0f, (uint8_t)(0x80 + condition_code(instruction)), instruction->operands[0]);
        return true;
    case X86_CALL: encode_call(e, instruction); return true;
    case X86_RET: u8(e, 0xc3); return true;
    case X86_UD2: u8(e, 0x0f); u8(e, 0x0b); return true;
    case X86_TLSBASE: case X86_TEB:
        dst = instruction->operands[0];
        u8(e, (uint8_t)(opcode == X86_TLSBASE ? 0x64 : 0x65)); /* %fs: / %gs: segment override */
        u8(e, (uint8_t)(0x48 | (ext(dst.reg) ? 4 : 0)));
        u8(e, 0x8b);
        u8(e, (uint8_t)(0x04 | (low3(dst.reg) << 3)));
        u8(e, 0x25);
        u32(e, opcode == X86_TLSBASE ? 0 : 88);
        return true;
    case X86_FMOV: case X86_MOVUPS: case X86_FCOPY: case X86_FADD: case X86_FSUB: case X86_FMUL: case X86_FDIV:
    case X86_UCOMI: case X86_CVTSS2SD: case X86_CVTSD2SS:
        encode_float(e, instruction);
        return true;
    case X86_CVTSI2SS: case X86_CVTSI2SD: case X86_CVTTSS2SI: case X86_CVTTSD2SI:
        encode_convert(e, instruction);
        return true;
    case X86_MOVD:
        encode_movd(e, instruction);
        return true;
    default: return false;
    }
}

/* ---------------- stack frame ---------------- */

static void push(Encoder *e, uint8_t reg) {
    if (reg >= 8) u8(e, 0x41);
    u8(e, (uint8_t)(0x50 + (reg & 7)));
}
static void pop(Encoder *e, uint8_t reg) {
    if (reg >= 8) u8(e, 0x41);
    u8(e, (uint8_t)(0x58 + (reg & 7)));
}

/* Record the end of each prologue instruction. The unwind table reverses this order. */
static void add_unwind(Encoder *e, int op, int info, int extra_slots, uint32_t extra) {
    UnwindCode code;
    code.code_offset = (uint8_t)(e->code->data.length - e->function_start);
    code.op = (uint8_t)op;
    code.info = (uint8_t)info;
    code.extra_slots = extra_slots;
    code.extra = extra;
    VECTOR_PUSH(e->object->arena, e->unwind, code);
}

static void probe_stack(Encoder *encoder) {
    const X86Frame *frame = &encoder->frame;
    if (!frame->probe_offset) {
        for (int64_t depth = X86_STACK_PAGE; depth <= frame->stack_size; depth += X86_STACK_PAGE)
            op1(encoder, 0x85, false, RAX, mir_memory(RSP, -depth), false, 0);
        return;
    }
    MirOperand page = mir_memory(RSP, -frame->stack_size);
    page.index = RAX;
    u8(encoder, 0xb8); /* movl $offset, %eax */
    u32(encoder, frame->probe_offset);
    size_t loop = encoder->code->data.length;
    op1(encoder, 0x85, false, RAX, page, false, 0); /* testl %eax, -size(%rsp,%rax) */
    u8(encoder, 0x2d); /* subl $4096, %eax */
    u32(encoder, X86_STACK_PAGE);
    u8(encoder, 0x73); /* jae loop */
    u8(encoder, (uint8_t)(loop - (encoder->code->data.length + 1)));
}

static void prologue(Encoder *encoder) {
    const X86Frame *frame = &encoder->frame;
    push(encoder, RBP);
    if (encoder->windows) add_unwind(encoder, UWOP_PUSH_NONVOL, RBP, 0, 0);
    else op1(encoder, 0x89, true, RSP, mir_reg(RBP), false, 0);
    for (int index = 0; index < frame->saved_count; index++) {
        push(encoder, frame->saved[index]);
        if (encoder->windows) add_unwind(encoder, UWOP_PUSH_NONVOL, frame->saved[index], 0, 0);
    }
    if (encoder->windows) probe_stack(encoder);
    int64_t size = frame->stack_size;
    if (size) {
        bool small = fits_i8(size);
        op1(encoder, small ? 0x83 : 0x81, true, 5, mir_reg(RSP), false, small ? 1 : 4);
        imm_sized(encoder, size, small ? 1 : 4);
    }
    if (encoder->windows && size) {
        if (size <= 128) add_unwind(encoder, UWOP_ALLOC_SMALL, (int)(size / 8 - 1), 0, 0);
        else if (size <= 8 * 0xffff) add_unwind(encoder, UWOP_ALLOC_LARGE, 0, 1, (uint32_t)(size / 8));
        else add_unwind(encoder, UWOP_ALLOC_LARGE, 1, 2, (uint32_t)size);
    }
    for (int index = 0; index < frame->saved_float_count; index++) {
        int64_t offset = frame->frame_offset + frame->saved_float_slots[index];
        int reg = xmm_of(frame->saved_floats[index]);
        op2(encoder, 0x29, false, reg, mir_memory(encoder->windows ? RSP : RBP, offset), false, 0);
        if (!encoder->windows) continue;
        if (offset <= 0xffff * 16)
            add_unwind(encoder, UWOP_SAVE_XMM128, reg, 1, (uint32_t)(offset / 16));
        else
            add_unwind(encoder, UWOP_SAVE_XMM128_FAR, reg, 2, (uint32_t)offset);
    }
    if (encoder->windows) {
        op1(encoder, 0x89, true, RSP, mir_reg(RBP), false, 0);
        add_unwind(encoder, UWOP_SET_FPREG, 0, 0, 0);
    }
}

static void epilogue(Encoder *encoder) {
    const X86Frame *frame = &encoder->frame;
    for (int index = 0; index < frame->saved_float_count; index++) {
        MirOperand source = mir_memory(RBP, frame->frame_offset + frame->saved_float_slots[index]);
        op2(encoder, 0x28, false, xmm_of(frame->saved_floats[index]), source, false, 0);
    }
    if (encoder->windows || frame->saved_count) {
        int64_t offset = encoder->windows ? frame->stack_size : -8 * frame->saved_count;
        op1(encoder, 0x8d, true, RSP, mir_memory(RBP, offset), false, 0);
    } else {
        op1(encoder, 0x89, true, RBP, mir_reg(RSP), false, 0);
    }
    for (int index = frame->saved_count; index-- > 0;) pop(encoder, frame->saved[index]);
    pop(encoder, RBP);
    u8(encoder, 0xc3);
}

/* Writes this function's UNWIND_INFO and its UNWIND_CODE array to .xdata, and
 * its RUNTIME_FUNCTION entry (as three ADDR32NB-relocated RVAs: the function's
 * own start and end, and this UNWIND_INFO's own start) to .pdata -- the two
 * tables the Windows x64 ABI requires of every non-leaf function, mirroring
 * what the text path's .seh_* directives leave to the assembler to build.
 * .pdata/.xdata are recognized by name and concatenated by the linker across
 * every object file into the image's one exception-directory entry, the same
 * way the assembler's own output relies on. */
static void emit_unwind(Encoder *e, const char *name, uint32_t function_symbol,
                        uint32_t function_length) {
    ObjSection *xdata = object_section(e->object, ".xdata", 0);
    uint32_t xdata_section = (uint32_t)(xdata - e->object->sections.data);
    ObjSection *pdata = object_section(e->object, ".pdata", 0);
    uint32_t total_slots = 0, written_slots = 0, i, unwind_offset, unwind_symbol;
    uint8_t size_of_prolog;

    xdata = &e->object->sections.data[xdata_section];
    if (xdata->align < 4) xdata->align = 4;
    if (pdata->align < 4) pdata->align = 4;
    for (i = 0; i < e->unwind.length; i++) total_slots += 1u + (uint32_t)e->unwind.data[i].extra_slots;
    size_of_prolog = e->unwind.length ? e->unwind.data[e->unwind.length - 1].code_offset : 0;

    unwind_offset = (uint32_t)xdata->data.length;
    buffer_u8(&xdata->data, 1); /* version 1, flags 0: no handler, not chained */
    buffer_u8(&xdata->data, size_of_prolog);
    buffer_u8(&xdata->data, (uint8_t)total_slots);
    buffer_u8(&xdata->data, (uint8_t)(RBP | (0 << 4))); /* frame register rbp, scaled offset 0 */
    for (i = e->unwind.length; i-- > 0;) { /* reversed: the format wants descending prolog offset */
        const UnwindCode *code = &e->unwind.data[i];
        buffer_u8(&xdata->data, code->code_offset);
        buffer_u8(&xdata->data, (uint8_t)(code->op | (code->info << 4)));
        written_slots++;
        if (code->extra_slots == 1) {
            buffer_u16(&xdata->data, (uint16_t)code->extra);
            written_slots++;
        } else if (code->extra_slots == 2) {
            buffer_u32(&xdata->data, code->extra);
            written_slots += 2;
        }
    }
    if (written_slots % 2) buffer_u16(&xdata->data, 0); /* the array is padded to an even slot count */

    const char *label = arena_concat(e->object->arena, "$unwind$", name);
    unwind_symbol = object_label(e->object, label, xdata_section, unwind_offset);

    object_reloc(pdata, e->object->arena, function_symbol, OBJ_REL_ADDR32NB, 0);
    buffer_u32(&pdata->data, 0);
    object_reloc(pdata, e->object->arena, function_symbol, OBJ_REL_ADDR32NB, (int64_t)function_length);
    buffer_u32(&pdata->data, 0);
    object_reloc(pdata, e->object->arena, unwind_symbol, OBJ_REL_ADDR32NB, 0);
    buffer_u32(&pdata->data, 0);
}

/* ---------------- blocks ---------------- */

static bool encode_block(Encoder *e, uint32_t index, const IrSymbol *symbol) {
    const MirBlock *block = &e->machine->blocks.data[index];
    e->block_offsets[index] = (uint32_t)e->code->data.length;
    for (uint32_t position = 0; position < block->instructions.length; position++) {
        const MirInstruction *instruction = &block->instructions.data[position];
        if (instruction->opcode == X86_RET) {
            epilogue(e);
        } else if (!encode_instruction(e, instruction)) {
            if (instruction->opcode != X86_TEXT)
                compile_error(e->compiler, symbol->line, "cannot encode x86-64 instruction %u in $%s",
                              (unsigned)instruction->opcode, symbol->name);
            return false;
        }
    }
    return true;
}

bool x86_function_object(Compiler *compiler, Object *object, const IrSymbol *symbol,
                         uint32_t index) {
    Encoder e;
    MirFunction machine;
    uint32_t block_index, function_symbol, start, fixup_index;

    memset(&machine, 0, sizeof machine);
    memset(&e, 0, sizeof e);
    if (!x86_prepare_frame(compiler, symbol, &machine, &e.frame)) {
        arena_free(&machine.arena);
        return false;
    }
    e.compiler = compiler;
    e.object = object;
    e.windows = compiler->windows;
    e.code = function_section(compiler, object, symbol);
    e.code_section = (uint32_t)(e.code - object->sections.data);
    if (e.code->align < 16) e.code->align = 16;
    if (symbol->align > e.code->align) e.code->align = symbol->align;
    while (symbol->align && e.code->data.length % symbol->align) u8(&e, 0x90);
    e.machine = &machine;
    e.function_index = index;
    e.block_offsets = arena_alloc(object->arena, (size_t)machine.blocks.length * sizeof(uint32_t));

    start = e.function_start = (uint32_t)e.code->data.length;
    prologue(&e);
    if (e.windows && e.code->data.length - start > UINT8_MAX) {
        compile_error(compiler, symbol->line, "Win64 prologue too large for unwind offsets in $%s", symbol->name);
        arena_free(&machine.arena);
        return false;
    }
    for (block_index = 0; block_index < machine.blocks.length; block_index++) {
        if (!encode_block(&e, block_index, symbol)) {
            arena_free(&machine.arena);
            return false;
        }
    }
    for (fixup_index = 0; fixup_index < e.fixups.length; fixup_index++) {
        const Fixup *f = &e.fixups.data[fixup_index];
        uint32_t relative = e.block_offsets[f->target] - (f->patch + 4);
        write_u32_at(&e.code->data, f->patch, relative);
    }
    function_symbol = object_symbol(object, asm_symbol_name(compiler, symbol->name));
    object_define(object, function_symbol, e.code_section, start, object_symbol_flags(symbol));
    if (e.windows)
        emit_unwind(&e, symbol->name, function_symbol, (uint32_t)(e.code->data.length - start));

    arena_free(&machine.arena);
    return true;
}
