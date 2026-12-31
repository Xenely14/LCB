/* x86-64: registers, instructions and calling conventions. */
#ifndef X86_H
#define X86_H

#include "codegen/x86/common.h"

#define BIT64(reg) MIR_BIT(reg) /* see MIR_BIT: implicit_uses/implicit_definitions, callee_saved */

/* Bound the x86 tables by the hardware count, not the larger MIR class. */
#define X86_REGISTER_COUNT 16u

#define WIN64_HOME_SIZE 32     /* the caller reserves room for the four register arguments */

/* System V saves the registers of a variadic function: six of 8 bytes, then eight of 16. */
#define SYSV_INTEGER_SAVE_SIZE 48
#define SYSV_SAVE_SIZE 176

/* XMM0 is pinned to MIR_FIRST_FLOAT rather than left to follow R15: mir.h's register
 * classes are sized for a bigger register file than x86-64 actually has, so the two no
 * longer coincide the way they would if every physical register in MIR's range were
 * one this ISA actually used. */
enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15,
       XMM0 = MIR_FIRST_FLOAT };

enum {
    X86_MOV,
    X86_COPY,
    X86_FCOPY,
    X86_FMOV,
    X86_MOVUPS,
    X86_MOVD,
    X86_MOVABS,
    X86_ZEXT32,
    X86_MOVZX8,
    X86_MOVZX16,
    X86_MOVSX8,
    X86_MOVSX16,
    X86_MOVSX32,
    X86_LEA,
    X86_ADD,
    X86_SUB,
    X86_ADC, /* add with carry: wide (65..128-bit) integers, the high limb */
    X86_SBB, /* subtract with borrow: likewise */
    X86_AND,
    X86_OR,
    X86_XOR,
    X86_IMUL,
    X86_SHL,
    X86_SHR,
    X86_SAR,
    X86_SHLD,
    X86_SHRD,
    X86_BTC,
    X86_CMP,
    X86_TEST,
    X86_SETCC,
    X86_CMOV,
    X86_MUL1,
    X86_IMUL1,
    X86_DIV,
    X86_IDIV,
    X86_CDQ,
    X86_CQO,
    X86_JMP,
    X86_JCC,
    X86_CALL,
    X86_RET,
    X86_UD2,
    X86_TLSBASE,
    X86_TEB,
    X86_FADD,
    X86_FSUB,
    X86_FMUL,
    X86_FDIV,
    X86_FMIN,
    X86_FMAX,
    X86_UCOMI,
    X86_CVTSS2SD,
    X86_CVTSD2SS,
    X86_CVTSI2SS,
    X86_CVTSI2SD,
    X86_CVTTSS2SI,
    X86_CVTTSD2SI,
    X86_BSF,
    X86_BSR,
    X86_BSWAP,
    X86_XADD,
    X86_XCHG,
    X86_CMPXCHG,
    X86_MFENCE,
    X86_TEXT,
    X86_OPCOUNT
};

typedef struct X86Abi {
    const uint8_t *int_registers, *float_registers; /* argument registers */
    uint8_t int_register_count, float_register_count;
    uint64_t callee_saved; /* int and float registers together, BIT64-built */
    bool positional; /* Win64: the argument position selects the register */
} X86Abi;

typedef struct {
    uint8_t saved[16], saved_floats[16];
    int64_t saved_float_slots[16];
    int saved_count, saved_float_count;
    uint32_t probe_offset;    /* Win64 loop start relative to the final rsp, or zero to unroll. */
    int64_t stack_size;       /* Size below the pushed registers. */
    int64_t frame_offset;     /* MIR_FRAME relative to rbp. */
    int64_t arguments_offset; /* MIR_ARGUMENTS relative to rbp. */
} X86Frame;

bool x86_prepare_frame(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine, X86Frame *frame);

extern const X86Abi x86_sysv, x86_win64;
extern const MirTarget x86_target;

/* Register names of width 1, 2, 4, 8 bytes and the reverse lookup (-1: unknown). */
const char *x86_register_name(int reg, int width);
int x86_register(const char *name);

/* IR -> instructions over virtual registers. */
void x86_lower(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine);
const X86Abi *x86_abi(const Compiler *compiler, int calling_convention);

#endif
