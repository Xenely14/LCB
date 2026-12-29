/* Linux RV64GC. Word instructions sign-extend their 32-bit results.
 * Bitwise operations and SLT/SLTU always work on the whole register. */
#ifndef RISCV64_H
#define RISCV64_H

#include "codegen/codegen.h"

/* Hardware register order. The ABI reserves zero, ra, sp, gp and tp.
 * We keep t6 for large addresses and save fp (s0) and ra in the prologue. */
enum { ZERO, RA, RVSP, GP, TP, T0, T1, T2, RVFP /* s0 */, S1, A0, A1, A2, A3, A4, A5, A6, A7,
       S2, S3, S4, S5, S6, S7, S8, S9, S10, S11, T3, T4, T5, T6 };

/* f0..f31, in their standard numeric order, anchored at MIR_FIRST_FLOAT the
 * way arm64.h's V0..V31 are: printing one is "f" followed by its own number
 * (see print_register in riscv64_emit.c). Named here by their ABI role, the
 * same as the integer enum above, even though (unlike the integers) nothing
 * but the printer ever needs the plain f-number. f0..f7 and f28..f31 are
 * temporaries (ft0..ft7, ft8..ft11); f10..f17 are the float argument/return
 * registers (fa0..fa7); f8, f9 and f18..f27 are callee-saved (fs0, fs1,
 * fs2..fs11). A value narrower than 64 bits (f32) is NaN-boxed into the
 * full 64-bit register by the hardware itself (confirmed under
 * qemu-riscv64: an f32 loaded with FLW survives an 8-byte FSD/FLD spill and
 * an "fmv.d" copy unchanged), so a register-to-register copy and a spill
 * need only one width-independent form each (RISCV_FCOPY, and spill_load/
 * spill_store in riscv64_emit.c), the same way RISCV_COPY needs only one
 * form for every integer width. */
enum { FT0 = MIR_FIRST_FLOAT, FT1, FT2, FT3, FT4, FT5, FT6, FT7,
       FS0, FS1, FA0, FA1, FA2, FA3, FA4, FA5, FA6, FA7,
       FS2, FS3, FS4, FS5, FS6, FS7, FS8, FS9, FS10, FS11,
       FT8, FT9, FT10, FT11 };

#define RISCV_INT_ARGS 8u   /* a0..a7: the base integer calling convention's argument registers */
#define RISCV_FLOAT_ARGS 8u /* fa0..fa7: its floating-point argument/return registers */
#define RISCV_CALLEE_SAVED                                                                         \
    (MIR_BIT(S1) | MIR_BIT(S2) | MIR_BIT(S3) | MIR_BIT(S4) | MIR_BIT(S5) | MIR_BIT(S6) |           \
     MIR_BIT(S7) | MIR_BIT(S8) | MIR_BIT(S9) | MIR_BIT(S10) | MIR_BIT(S11) | MIR_BIT(FS0) |        \
     MIR_BIT(FS1) | MIR_BIT(FS2) | MIR_BIT(FS3) | MIR_BIT(FS4) | MIR_BIT(FS5) | MIR_BIT(FS6) |     \
     MIR_BIT(FS7) | MIR_BIT(FS8) | MIR_BIT(FS9) | MIR_BIT(FS10) | MIR_BIT(FS11))
/* Every register except zero, ra, sp, gp, tp (reserved; see the register
 * comment above), fp (always saved and restored by the prologue and
 * epilogue themselves, never handed out, the same as ra) and t6 (this
 * backend's own scratch): what the allocator may hand out. A uint32_t, like
 * MirTarget's own allocatable[2]. */
#define RISCV_ALLOCATABLE_INT                                                                    \
    (0xffffffffu & ~(MIR_BIT(ZERO) | MIR_BIT(RA) | MIR_BIT(RVSP) | MIR_BIT(GP) | MIR_BIT(TP) |   \
                     MIR_BIT(RVFP) | MIR_BIT(T6)))

enum {
    RISCV_COPY, /* register to register ("mv"): a candidate for coalescing */
    RISCV_LI,   /* register from an immediate, any width the assembler accepts */
    RISCV_LLA,  /* register from a symbol's own (local, non-GOT) address */
    RISCV_LGA,  /* register from a symbol's address in the GOT */
    /* Thread-local storage. A local (non-extern) variable's offset from tp is
     * linked in directly (Local Exec), built the same two-piece way a direct
     * address is (RISCV_LUI_TPREL/RISCV_ADD_TPREL/RISCV_ADDI_TPREL instead of
     * RISCV_LLA's own lui+addi pair, with tp as their implicit base instead
     * of pc); an extern variable's offset is not known until load time, so it
     * is read from the GOT instead (RISCV_LLA_TLS_IE, the assembler's own
     * "la.tls.ie" pseudo-instruction, built like RISCV_LLA but GOT-indirect)
     * and added to tp with a plain RISCV_ADD (see lower_tls_address,
     * riscv64_lower.c). */
    RISCV_LLA_TLS_IE,
    RISCV_LLA_TLS_GD, /* address of a General Dynamic TLS index pair */
    RISCV_LUI_TPREL,
    RISCV_ADD_TPREL,
    RISCV_ADDI_TPREL,
    /* Frame offsets are known only after register allocation. */
    RISCV_LEA,
    RISCV_LBU, /* zero-extending loads */
    RISCV_LHU,
    RISCV_LWU,
    RISCV_LD, /* width 8 only: a load whose own width already fills the register */
    RISCV_SB, /* stores: as many low bytes of operands[1] as the width needs */
    RISCV_SH,
    RISCV_SW,
    RISCV_SD,
    /* Read-modify-write instructions use .aqrl. Plain loads and stores
     * use fences. SC writes its temporary status to the reserved t6. */
    RISCV_FENCE,
    RISCV_FENCE_ACQUIRE,
    RISCV_FENCE_RELEASE,
    RISCV_LR_W,
    RISCV_LR_D,
    RISCV_SC_W,
    RISCV_SC_D,
    RISCV_AMOADD_W,
    RISCV_AMOADD_D,
    RISCV_AMOAND_W,
    RISCV_AMOAND_D,
    RISCV_AMOOR_W,
    RISCV_AMOOR_D,
    RISCV_AMOXOR_W,
    RISCV_AMOXOR_D,
    RISCV_AMOSWAP_W,
    RISCV_AMOSWAP_D,
    RISCV_ADD, /* 64-bit arithmetic */
    RISCV_SUB,
    RISCV_MUL,
    /* The high 64 bits of a widening signed or unsigned multiply. */
    RISCV_MULH,
    RISCV_MULHU,
    RISCV_DIV,
    RISCV_DIVU,
    RISCV_REM,
    RISCV_REMU,
    RISCV_ADDW, /* 32-bit arithmetic: sign-extends its result to 64 bits */
    RISCV_SUBW,
    RISCV_MULW,
    RISCV_DIVW,
    RISCV_DIVUW,
    RISCV_REMW,
    RISCV_REMUW,
    RISCV_AND, /* bitwise: one width-independent form, like aarch64's AND/ORR/EOR */
    RISCV_OR,
    RISCV_XOR,
    RISCV_SLL,
    RISCV_SRL,
    RISCV_SRA,
    RISCV_SLLW,
    RISCV_SRLW,
    RISCV_SRAW,
    RISCV_SLT,  /* comparisons: always 64-bit (see the file comment above) */
    RISCV_SLTU,
    /* operands[0] is the tested register, operands[1] the target block:
     * condition 0 branches when it is zero ("beqz"), 1 when it is not
     * ("bnez"). There is no general compare-and-branch here: every branch
     * in this backend tests a value already reduced to 0 or 1 against zero,
     * the same uniform choice aarch64_lower.c's test_bool makes, just
     * without needing to materialize a zero register first, since x0 is
     * always zero in hardware. */
    RISCV_BRANCH,
    RISCV_J,    /* unconditional jump to a block */
    RISCV_CALL, /* operands[0]: a direct call to a MIR_SYMBOL, no GOT or PLT */
    RISCV_JALR, /* operands[0]: an indirect call through a register */
    RISCV_RET,
    RISCV_UNIMP,

    /* ---------------- floating point (F and D extensions) ---------------- */
    RISCV_FLD, /* width 8 only, like RISCV_LD: a load whose own width fills the register */
    RISCV_FSD,
    RISCV_FLW, /* width 4: NaN-boxed into the full register by the hardware itself */
    RISCV_FSW,
    RISCV_FCOPY,  /* register to register ("fmv.d", any width: see the enum comment above) */
    RISCV_FADD_S, /* arithmetic: one opcode per width, since the mnemonic itself names it
                   * ("fadd.s" against "fadd.d"), unlike aarch64's single width-dependent
                   * register name (see the file comment on riscv64.h). */
    RISCV_FADD_D,
    RISCV_FSUB_S,
    RISCV_FSUB_D,
    RISCV_FMUL_S,
    RISCV_FMUL_D,
    RISCV_FDIV_S,
    RISCV_FDIV_D,
    RISCV_FNEG_S,
    RISCV_FNEG_D,
    /* The comparison result is an integer even though both inputs are floats. */
    RISCV_FEQ_S,
    RISCV_FEQ_D,
    RISCV_FLT_S,
    RISCV_FLT_D,
    RISCV_FLE_S,
    RISCV_FLE_D,
    RISCV_FCVT_D_S, /* f32 <-> f64 */
    RISCV_FCVT_S_D,
    RISCV_FCVT_D_W, /* int -> float: default (round-to-nearest-even) rounding, confirmed by
                     * disassembly under qemu-riscv64 to be what omitting the rounding mode
                     * encodes, matching the IR's own conversion semantics. One opcode per
                     * (destination width, source width, source signedness): the source
                     * width and signedness are both named in the mnemonic itself ("w" is
                     * 32-bit signed, "wu" 32-bit unsigned, "l" 64-bit signed, "lu" 64-bit
                     * unsigned), unlike aarch64's SCVTF/UCVTF, which only need the
                     * signedness in the opcode and read the source width off its own
                     * register name. */
    RISCV_FCVT_D_WU,
    RISCV_FCVT_D_L,
    RISCV_FCVT_D_LU,
    RISCV_FCVT_S_W,
    RISCV_FCVT_S_WU,
    RISCV_FCVT_S_L,
    RISCV_FCVT_S_LU,
    RISCV_FCVT_W_D, /* float -> int: round toward zero ("rtz"), matching fptosi/fptoui. */
    RISCV_FCVT_WU_D,
    RISCV_FCVT_L_D,
    RISCV_FCVT_LU_D,
    RISCV_FCVT_W_S,
    RISCV_FCVT_WU_S,
    RISCV_FCVT_L_S,
    RISCV_FCVT_LU_S,
    RISCV_FMV_X_D, /* bitcast, not a value conversion: gp <-> fp, one opcode per direction and
                    * width, since (unlike aarch64's single "fmov") the mnemonic itself names
                    * both ("fmv.x.d" against "fmv.d.x"). fmv.x.w sign-extends its 32-bit
                    * result to the full register (confirmed under qemu-riscv64). */
    RISCV_FMV_D_X,
    RISCV_FMV_X_W,
    RISCV_FMV_W_X,
    RISCV_TEXT, /* ready inline-asm text, pasted in as is: see riscv64_asm.c */
    RISCV_OPCOUNT
};

/* RISCV_BRANCH's condition. */
enum { RISCV_BEQZ, RISCV_BNEZ };

typedef struct {
    uint64_t size, saved_size;
    int64_t arguments_offset;
    uint8_t saved[23]; /* s1, s2..s11, fs0, fs1, fs2..fs11 */
    int saved_count;
} Riscv64Frame;

bool riscv64_prepare_frame(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine, Riscv64Frame *frame);
int riscv64_asm_register(const char *name);

static inline bool riscv64_fits_immediate(int64_t value) { return value >= -2048 && value <= 2047; }

static inline uint32_t riscv64_memory_base(const MirOperand *operand) {
    return operand->reg == MIR_FRAME || operand->reg == MIR_ARGUMENTS ? RVFP : operand->reg;
}

static inline int64_t riscv64_memory_offset(const Riscv64Frame *frame, const MirOperand *operand) {
    int64_t base = operand->reg == MIR_FRAME ? -(int64_t)frame->saved_size :
                   operand->reg == MIR_ARGUMENTS ? frame->arguments_offset : 0;
    return operand->immediate + base;
}

extern const MirTarget riscv64_target;

/* IR -> instructions over virtual registers; riscv64_function (codegen.h) drives it. */
void riscv64_lower(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine);

#endif
