/* x86-32 registers, instructions and calling conventions. */
#ifndef X86_32_H
#define X86_32_H

#include "codegen/x86/common.h"

/* x87 values live in memory. MIR allocates only integer registers on i386. */
#define X86_32_REGISTER_COUNT 8u
#define X86_32_STACK_ALIGNMENT 16u
#define X86_32_ARGUMENTS_OFFSET 8

enum { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };

enum {
    X86_32_MOV,
    X86_32_MOVB, /* a byte-sized store: mov{s} always writes 4 bytes, which a plain MOV would too */
    X86_32_MOVW, /* same, for a 2-byte store */
    X86_32_REP_MOVSB,
    X86_32_COPY,
    X86_32_MOVZX8,
    X86_32_MOVZX16,
    X86_32_MOVSX8,
    X86_32_MOVSX16,
    X86_32_LEA,
    X86_32_GOT_BASE,
    X86_32_TLS_GD,
    X86_32_TLS_ARRAY,
    X86_32_PROBE_STACK,
    X86_32_ADD,
    X86_32_SUB,
    X86_32_ADC, /* add with carry: wide (33..128-bit) integers, the higher limbs */
    X86_32_SBB, /* subtract with borrow: likewise */
    X86_32_AND,
    X86_32_OR,
    X86_32_XOR,
    X86_32_IMUL,
    X86_32_MUL1, /* one-operand unsigned multiply (eax * operand -> edx:eax): wide multiply's high-half partial products */
    X86_32_IMUL1,
    X86_32_CDQ,
    X86_32_DIV,
    X86_32_IDIV,
    X86_32_SHL,
    X86_32_SHR,
    X86_32_SHLD,
    X86_32_SHRD,
    X86_32_SAR,
    X86_32_CMP,
    X86_32_TEST,
    X86_32_SETCC,
    X86_32_CMOV,
    X86_32_BSF,
    X86_32_BSR,
    X86_32_BSWAP,
    X86_32_XADD,
    X86_32_XCHG,
    X86_32_CMPXCHG,
    X86_32_CMPXCHG8B,
    X86_32_MOVQ_TO_XMM0,
    X86_32_MOVQ_FROM_XMM0,
    X86_32_MFENCE,
    X86_32_JMP,
    X86_32_JCC,
    X86_32_CALL,
    X86_32_RET, /* the immediate is the number of argument bytes popped by the callee */
    X86_32_UD2,
    X86_32_TEXT,
    /* x87 floating point (f32/f64; see x86_32_float.c): every value lives in
     * memory (a local's own frame slot, or a pooled constant), never a MIR
     * register -- the FPU stack is always empty again between IR
     * instructions, so there is no cross-instruction stack bookkeeping to
     * get wrong. Memory-operand opcodes come in an f32 ("S") and f64 ("L")
     * form, matching the two sizes GNU as itself distinguishes by mnemonic
     * suffix rather than by an operand-width prefix the way integer opcodes
     * do (x87's own "l" suffix means "long" i.e. double, not this backend's
     * usual 4-byte "l" -- reusing {s} here would collide the two meanings,
     * so each size gets its own opcode instead). */
    X86_32_FLDS,   /* flds mem: push f32 from memory onto ST(0) */
    X86_32_FLDL,   /* fldl mem: push f64 from memory onto ST(0) */
    X86_32_FSTPS,  /* fstps mem: pop ST(0) into f32 memory */
    X86_32_FSTPL,  /* fstpl mem: pop ST(0) into f64 memory */
    X86_32_FADDS,  /* fadds mem: ST(0) += f32 memory */
    X86_32_FADDL,  /* faddl mem: ST(0) += f64 memory */
    X86_32_FSUBS,  /* fsubs mem: ST(0) -= f32 memory */
    X86_32_FSUBL,  /* fsubl mem: ST(0) -= f64 memory */
    X86_32_FMULS,  /* fmuls mem: ST(0) *= f32 memory */
    X86_32_FMULL,  /* fmull mem: ST(0) *= f64 memory */
    X86_32_FDIVS,  /* fdivs mem: ST(0) /= f32 memory */
    X86_32_FDIVL,  /* fdivl mem: ST(0) /= f64 memory */
    X86_32_FCHS,   /* fchs: negate ST(0), no operand -- same for both sizes (80-bit internally) */
    X86_32_FILDL,  /* fildl mem: push a 32-bit signed integer from memory onto ST(0), as a float */
    X86_32_FILDQ,  /* fildq mem: same, 64-bit signed (unsigned 32-bit source, widened first) */
    X86_32_FISTTPL, /* fisttpl mem: truncate ST(0) to a 32-bit integer, pop (needs SSE3; see below) */
    X86_32_FISTTPQ, /* fisttpq mem: same, 64-bit (unsigned 32-bit destination, narrowed after) */
    X86_32_FUCOMIP, /* fucomip %st(1), %st: compare ST(0) with ST(1) (NaN-safe), set EFLAGS, pop once */
    X86_32_FSTP0,  /* fstp %st(0): discard ST(0), pop once -- clears the stack after a compare */
    X86_32_OPCOUNT
};

/* Which registers a convention passes integer arguments in, how many of
 * them, and who cleans the stack afterwards. cdecl and stdcall pass
 * everything on the stack (int_register_count == 0); fastcall uses ECX/EDX
 * for the first two; thiscall uses ECX alone, for an implicit `this`. cdecl
 * is the only one where the caller itself restores the stack pointer. */
typedef struct X86_32Abi {
    const uint8_t *int_registers;
    uint32_t int_register_count;
    bool caller_cleans;
} X86_32Abi;

extern const MirTarget x86_32_target;

typedef struct {
    uint8_t saved[3];
    int saved_count;
    int64_t frame_offset; /* MIR_FRAME relative to ebp */
    uint32_t reservation;
} X86_32Frame;

bool x86_32_prepare_frame(Compiler *compiler, const IrSymbol *symbol, MirFunction *function, X86_32Frame *frame);
const char *x86_32_register_name(uint32_t reg, int width);

/* IR -> instructions over virtual registers. */
void x86_32_lower(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine);
#endif
