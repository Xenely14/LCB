/* AArch64 registers, instructions and calling convention support. Binary
 * instructions can specify an independent left source register in MIR. */
#ifndef ARM64_H
#define ARM64_H

#include "codegen/codegen.h"

/* x16/x17 are linker scratch registers. Some platforms reserve x18.
 * The prologue always saves FP and LR. SP is never allocatable. */
enum { X0, X1, X2, X3, X4, X5, X6, X7, X8, X9, X10, X11, X12, X13, X14, X15,
       X16, X17, X18, X19, X20, X21, X22, X23, X24, X25, X26, X27, X28, FP, LR,
       SP };

enum { ARM64_SHIFT_LSR = 64, ARM64_SHIFT_ASR = 128, ARM64_SHIFT_MASK = 63 };

/* Scalar use only. AAPCS64 preserves the low 64 bits of v8..v15. */
enum { V0 = MIR_FIRST_FLOAT, V1, V2, V3, V4, V5, V6, V7, V8, V9, V10, V11, V12, V13, V14, V15,
       V16, V17, V18, V19, V20, V21, V22, V23, V24, V25, V26, V27, V28, V29, V30, V31 };

#define ARM64_INT_ARGS 8u   /* x0..x7: AAPCS64 integer/pointer argument registers */
#define ARM64_FLOAT_ARGS 8u /* v0..v7: AAPCS64 floating-point argument/result registers */
#define ARM64_CALLEE_SAVED                                                                        \
    (MIR_BIT(X19) | MIR_BIT(X20) | MIR_BIT(X21) | MIR_BIT(X22) | MIR_BIT(X23) | MIR_BIT(X24) |   \
     MIR_BIT(X25) | MIR_BIT(X26) | MIR_BIT(X27) | MIR_BIT(X28) | MIR_BIT(V8) | MIR_BIT(V9) |     \
     MIR_BIT(V10) | MIR_BIT(V11) | MIR_BIT(V12) | MIR_BIT(V13) | MIR_BIT(V14) | MIR_BIT(V15))
/* x0..x28 minus x16..x18 (see the register comment above): what the
 * allocator may hand out. A uint32_t, like MirTarget's own allocatable[2]. */
#define ARM64_ALLOCATABLE_INT (((1u << 29) - 1) & ~((1u << X16) | (1u << X17) | (1u << X18)))

typedef struct {
    uint64_t size, saved_size, variadic_save_size;
    uint8_t saved[18]; /* x19..x28 and v8..v15 */
    int saved_count;
    bool has_inline_asm, windows;
} Arm64Frame;

enum { ARM64_MOVZ, ARM64_MOVN, ARM64_MOVK, ARM64_MOVN32 };
typedef struct { uint16_t chunk; uint8_t shift, kind; } Arm64Move;

uint32_t arm64_logical_immediate(uint64_t value, int width);
unsigned arm64_constant_moves(uint64_t value, Arm64Move moves[4]);
bool arm64_prepare_frame(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine, Arm64Frame *frame);
int arm64_asm_register(const char *name);

static inline uint32_t arm64_memory_base(const MirOperand *operand) {
    return operand->reg == MIR_FRAME || operand->reg == MIR_ARGUMENTS ? FP : operand->reg;
}

static inline bool arm64_fits_add_immediate(uint64_t value) {
    return value < 4096 || (!(value & 4095) && (value >> 12) < 4096);
}

static inline int64_t arm64_memory_offset(const Arm64Frame *frame, const MirOperand *operand) {
    if (frame->windows && (operand->reg == MIR_FRAME || operand->reg == MIR_ARGUMENTS)) {
        uint64_t offset = frame->size - (operand->reg == MIR_FRAME ? frame->variadic_save_size : 0);
        return (int64_t)offset + operand->immediate;
    }
    int64_t base = operand->reg == MIR_FRAME ? -(int64_t)frame->saved_size :
                   operand->reg == MIR_ARGUMENTS ? 16 : 0; /* x29 and x30 precede the stack arguments. */
    return operand->immediate + base;
}

enum {
    ARM64_COPY,  /* register to register: a candidate for coalescing */
    ARM64_MOV,   /* register from an immediate, any width the assembler accepts */
    ARM64_LDRB,  /* zero-extending loads */
    ARM64_LDRH,
    ARM64_LDR,  /* width 4 or 8: into a w or an x register */
    ARM64_STRB, /* stores: as many low bytes of operands[1] as the width needs */
    ARM64_STRH,
    ARM64_STR,
    /* Atomics. Plain loads/stores already give a strong enough ordering for
     * relaxed (nothing beyond ARM64_LDR/STR) and for the exclusive pair's
     * own retry loop below; LDAR/STLR are the non-exclusive load-acquire and
     * store-release forms used for an atomic load/store that asks for more
     * than relaxed. LDXR/STXR (and their LDAXR/STLXR acquire/release
     * variants) are the load-exclusive/store-exclusive pair a compare-and-
     * swap retry loop is built from; the status stxr/stlxr reports success
     * or failure in is always a 32-bit register and is never worth tracking
     * through the general allocator, so these opcodes hardcode w16 (never
     * handed to the allocator: see ARM64_ALLOCATABLE_INT) as that status
     * register directly in the printed text instead of spending one of the
     * two generic operand slots on it. */
    ARM64_LDARB,
    ARM64_LDARH,
    ARM64_LDAR,
    ARM64_STLRB,
    ARM64_STLRH,
    ARM64_STLR,
    ARM64_LDXRB,
    ARM64_LDXRH,
    ARM64_LDXR,
    ARM64_LDAXRB,
    ARM64_LDAXRH,
    ARM64_LDAXR,
    ARM64_STXRB,  /* stxrb w16, {1}, {0}: w16 is the status, {1} the data, {0} the address */
    ARM64_STXRH,
    ARM64_STXR,
    ARM64_STLXRB,
    ARM64_STLXRH,
    ARM64_STLXR,
    ARM64_DMB, /* a full inner-shareable barrier; used for every non-relaxed fence order
                * alike (acquire/release/acqrel/seqcst) rather than the narrower
                * ishld/ishst forms some of them would strictly allow. */
    ARM64_CLREX, /* releases the exclusive monitor after a load-exclusive cmpxchg
                  * decides, from the values alone, not to attempt the store. */
    /* A symbol's address, direct (no GOT): adrp sets the page, add_low adds
     * the low 12 bits, always in that order, one after the other. The same
     * two opcodes also read a GOT entry (an extern TLS variable's offset:
     * see ARM64_MRS_TPIDR below) when operands[1]'s relocation is
     * MIR_GOTTPOFF instead of MIR_DIRECT: print_symbol (arm64_emit.c) picks
     * ":gottprel:"/":gottprel_lo12:" over plain/":lo12:" by that alone, so
     * no separate opcode is needed for the GOT-indirect case. */
    ARM64_ADRP,
    ARM64_ADD_LOW,
    /* Thread-local storage: tpidr_el0 is the current thread's TLS base.
     * MRS_TPIDR reads it; a local (non-extern) variable's own offset from it
     * is then added in two pieces the same way a direct address's page and
     * low 12 bits are, just off the thread pointer instead of the program
     * counter and with the linker's TLS relocations instead of ADRP's own.
     * An extern variable's offset is not known until load time, so it is
     * read from the GOT instead, through ARM64_ADRP/ARM64_LDR exactly as
     * above, and added to the thread pointer with a plain ARM64_ADD (see
     * lower_tls_address, arm64_lower.c). */
    ARM64_MRS_TPIDR,
    ARM64_ADD_TPREL_HIGH,
    ARM64_ADD_TPREL_LOW,
    ARM64_TLS_DESC, /* Returns the thread-pointer offset in x0. */
    /* The address a MIR_MEMORY operand names (operands[1]), without reading
     * through it: used only for a static alloca's address (its operand is
     * always MIR_FRAME-relative, resolved at print time once the frame
     * layout is known, the way x86's own LEA resolves MIR_FRAME). Every
     * other address in this backend (a field or element, a pointer plus an
     * offset) is a plain register computed with ARM64_ADD instead, since
     * nothing here folds an address into the instruction that uses it. */
    ARM64_LEA,
    ARM64_STACK_PROBE,
    ARM64_ADD,
    ARM64_SUB,
    ARM64_AND,
    ARM64_ORR,
    ARM64_EOR,
    ARM64_MUL,
    ARM64_MADD,
    ARM64_MSUB,
    /* Carry chains use flag-setting instructions. Spill moves preserve flags. */
    ARM64_ADDS,
    ARM64_ADCS,
    ARM64_SUBS,
    ARM64_SBCS,
    ARM64_UMULH,
    ARM64_SMULH,
    ARM64_SDIV,
    ARM64_UDIV,
    ARM64_LSL,
    ARM64_LSR,
    ARM64_ASR,
    ARM64_SXTB,
    ARM64_SXTH,
    ARM64_SXTW,
    ARM64_UXTB,
    ARM64_UXTH,
    ARM64_UXTW,
    ARM64_CMP,
    ARM64_TST,
    ARM64_CSET,
    ARM64_CSEL, /* the extra input supplies the false value when present */
    ARM64_CINC,
    /* Floating point: scalar single (s, width 4) or double (d, width 8)
     * precision, chosen the same way an integer instruction's w/x is, by
     * operands[0]/operands[1]'s own width. ARM64_FCOPY (register to
     * register, a candidate for coalescing) and ARM64_FMOV (also
     * register to register, but crossing between the integer and the
     * float file for IR_OP_BITCAST, never a coalescing candidate since
     * the two sides are different classes) print the same "fmov", which
     * works for both directions on real hardware; they stay two opcodes
     * only so is_copy can tell them apart. */
    ARM64_FCOPY,
    ARM64_FMOV,
    ARM64_FADD,
    ARM64_FSUB,
    ARM64_FMUL,
    ARM64_FDIV,
    ARM64_FNEG,
    ARM64_FCMP,
    ARM64_FCVT_FPEXT,   /* f32 -> f64 */
    ARM64_FCVT_FPTRUNC, /* f64 -> f32 */
    /* Int -> float: the destination's own width (s or d) is fixed by the
     * opcode, since IR_OP_SITOFP/UITOFP's result type decides it once and
     * for all at lowering time; the source integer's width (w or x) is
     * instruction->width, chosen by the caller the same way it is for
     * every other conversion. */
    ARM64_SCVTF32,
    ARM64_SCVTF64,
    ARM64_UCVTF32,
    ARM64_UCVTF64,
    /* Float -> int: the reverse split, the source float's width fixed by
     * the opcode and the destination integer's width (w or x) carried in
     * instruction->width. Rounds toward zero, matching IR_OP_FPTOSI/FPTOUI. */
    ARM64_FCVTZS_F32,
    ARM64_FCVTZS_F64,
    ARM64_FCVTZU_F32,
    ARM64_FCVTZU_F64,
    ARM64_FCSEL, /* conditional move for a float result: shaped like ARM64_CSEL */
    ARM64_B,
    ARM64_BCOND,
    ARM64_BL,
    ARM64_BLR,
    ARM64_RET,
    ARM64_UDF,
    ARM64_CLZ,
    ARM64_RBIT,
    ARM64_REV,
    ARM64_TEXT, /* ready inline-asm text, pasted in as is: see arm64_asm.c */
    ARM64_OPCOUNT
};

static inline unsigned arm64_memory_scale(const MirInstruction *instruction) {
    uint16_t opcode = instruction->opcode;
    return opcode == ARM64_LDRB || opcode == ARM64_STRB ? 0 :
           opcode == ARM64_LDRH || opcode == ARM64_STRH ? 1 :
           instruction->width == 8 ? 3 : 2;
}

static inline bool arm64_scaled_offset(int64_t offset, unsigned scale) {
    return offset >= 0 && !((uint64_t)offset & ((1u << scale) - 1)) && ((uint64_t)offset >> scale) < 4096;
}

static inline bool arm64_unscaled_offset(int64_t offset) { return offset >= -256 && offset <= 255; }

/* Condition codes in hardware encoding order: the inverse is condition ^ 1,
 * the same property x86's conditions have. Named with an arm64_ prefix
 * because x86.h's own COND_* names would otherwise collide with these in
 * any file that happened to include both. */
enum {
    ARM64_EQ,
    ARM64_NE,
    ARM64_CS, /* also HS: unsigned >= */
    ARM64_CC, /* also LO: unsigned < */
    ARM64_MI,
    ARM64_PL,
    ARM64_VS,
    ARM64_VC,
    ARM64_HI, /* unsigned > */
    ARM64_LS, /* unsigned <= */
    ARM64_GE,
    ARM64_LT,
    ARM64_GT,
    ARM64_LE,
    ARM64_AL,
    ARM64_NV
};

extern const MirTarget arm64_target;

/* IR -> instructions over virtual registers; arm64_function (codegen.h) drives it. */
void arm64_lower(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine);

#endif
