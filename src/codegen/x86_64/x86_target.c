/* x86-64 instructions, register allocation preferences and frame layout. */
#include "x86.h"

static const MirOpcodeInfo opcode_table[X86_OPCOUNT] = {
    [X86_MOV] = {"mov{s} {1}, {0}", "du", false},
    [X86_COPY] = {"movq {1q}, {0q}", "du", true},
    [X86_FCOPY] = {"movaps {1}, {0}", "du", true},
    [X86_FMOV] = {"movs{f} {1}, {0}", "du", false},
    [X86_MOVUPS] = {"movups {1}, {0}", "du", false},
    [X86_MOVD] = {"mov{d} {1}, {0}", "du", false},
    [X86_MOVABS] = {"movabsq {1}, {0q}", "du", false},
    [X86_ZEXT32] = {"movl {1l}, {0l}", "du", false},
    [X86_MOVZX8] = {"movzbl {1b}, {0l}", "du", false},
    [X86_MOVZX16] = {"movzwl {1w}, {0l}", "du", false},
    [X86_MOVSX8] = {"movsb{s} {1b}, {0}", "du", false},
    [X86_MOVSX16] = {"movsw{s} {1w}, {0}", "du", false},
    [X86_MOVSX32] = {"movslq {1l}, {0q}", "du", false},
    [X86_LEA] = {"lea{s} {1}, {0}", "du", false},
    [X86_ADD] = {"add{s} {1}, {0}", "mu", false},
    [X86_SUB] = {"sub{s} {1}, {0}", "mu", false},
    [X86_ADC] = {"adc{s} {1}, {0}", "mu", false},
    [X86_SBB] = {"sbb{s} {1}, {0}", "mu", false},
    [X86_AND] = {"and{s} {1}, {0}", "mu", false},
    [X86_OR] = {"or{s} {1}, {0}", "mu", false},
    [X86_XOR] = {"xor{s} {1}, {0}", "mu", false},
    [X86_IMUL] = {"imul{s} {1}, {0}", "mu", false},
    [X86_SHL] = {"shl{s} {1b}, {0}", "mu", false},
    [X86_SHR] = {"shr{s} {1b}, {0}", "mu", false},
    [X86_SAR] = {"sar{s} {1b}, {0}", "mu", false},
    [X86_SHLD] = {"shld{s} {1b}, %rdx, {0}", "mu", false},
    [X86_SHRD] = {"shrd{s} {1b}, %rdx, {0}", "mu", false},
    [X86_BTC] = {"btc{s} {1}, {0}", "mu", false},
    [X86_CMP] = {"cmp{s} {1}, {0}", "uu", false},
    [X86_TEST] = {"test{s} {1}, {0}", "uu", false},
    [X86_SETCC] = {"set{c} {0b}", "d-", false},
    [X86_CMOV] = {"cmov{c} {1}, {0}", "mu", false},
    [X86_MUL1] = {"mul{s} {0}", "u-", false},
    [X86_IMUL1] = {"imul{s} {0}", "u-", false},
    [X86_DIV] = {"div{s} {0}", "u-", false},
    [X86_IDIV] = {"idiv{s} {0}", "u-", false},
    [X86_CDQ] = {"cltd", "--", false},
    [X86_CQO] = {"cqto", "--", false},
    [X86_JMP] = {"jmp {0}", "--", false},
    [X86_JCC] = {"j{c} {0}", "--", false},
    [X86_CALL] = {"call {0}", "u-", false},
    [X86_RET] = {"ret", "--", false},
    [X86_UD2] = {"ud2", "--", false},
    [X86_TLSBASE] = {"movq %fs:0, {0q}", "d-", false},
    [X86_TEB] = {"movq %gs:88, {0q}", "d-", false},
    [X86_FADD] = {"adds{f} {1}, {0}", "mu", false},
    [X86_FSUB] = {"subs{f} {1}, {0}", "mu", false},
    [X86_FMUL] = {"muls{f} {1}, {0}", "mu", false},
    [X86_FDIV] = {"divs{f} {1}, {0}", "mu", false},
    [X86_UCOMI] = {"ucomis{f} {1}, {0}", "uu", false},
    [X86_CVTSS2SD] = {"cvtss2sd {1}, {0}", "du", false},
    [X86_CVTSD2SS] = {"cvtsd2ss {1}, {0}", "du", false},
    [X86_CVTSI2SS] = {"cvtsi2ss{s} {1}, {0}", "du", false},
    [X86_CVTSI2SD] = {"cvtsi2sd{s} {1}, {0}", "du", false},
    [X86_CVTTSS2SI] = {"cvttss2si {1}, {0}", "du", false},
    [X86_CVTTSD2SI] = {"cvttsd2si {1}, {0}", "du", false},
    [X86_BSF] = {"bsf{s} {1}, {0}", "du", false},
    [X86_BSR] = {"bsr{s} {1}, {0}", "du", false},
    [X86_BSWAP] = {"bswap {0}", "m-", false},
    /* operand 0 is always the memory operand (its role is moot: a memory operand's
     * base/index registers are never treated as written, see regalloc.c), operand 1
     * the register side. */
    [X86_XADD] = {"lock xadd{s} {1}, {0}", "mm", false},
    [X86_XCHG] = {"xchg{s} {1}, {0}", "mm", false},
    [X86_CMPXCHG] = {"lock cmpxchg{s} {1}, {0}", "mu", false},
    [X86_MFENCE] = {"mfence", "--", false},
    [X86_TEXT] = {"", "--", false},
};

/* ---------------- target description ---------------- */

static const uint8_t sysv_integer_registers[] = {RDI, RSI, RDX, RCX, R8, R9};
static const uint8_t sysv_float_registers[] = {XMM0,     XMM0 + 1, XMM0 + 2, XMM0 + 3,
                                               XMM0 + 4, XMM0 + 5, XMM0 + 6, XMM0 + 7};
static const uint8_t win64_integer_registers[] = {RCX, RDX, R8, R9};
static const uint8_t win64_float_registers[] = {XMM0, XMM0 + 1, XMM0 + 2, XMM0 + 3};

#define CALLEE_COMMON (BIT64(RBX) | BIT64(R12) | BIT64(R13) | BIT64(R14) | BIT64(R15))
/* Win64's xmm6..xmm15: spelled out register by register, rather than as a literal like
 * the other callee-saved sets above, since where the ten consecutive bits fall depends
 * on MIR_FIRST_FLOAT, not a fixed, memorable position. */
#define WIN64_FLOAT_CALLEE_SAVED                                                           \
    (BIT64(XMM0 + 6) | BIT64(XMM0 + 7) | BIT64(XMM0 + 8) | BIT64(XMM0 + 9) |               \
     BIT64(XMM0 + 10) | BIT64(XMM0 + 11) | BIT64(XMM0 + 12) | BIT64(XMM0 + 13) |           \
     BIT64(XMM0 + 14) | BIT64(XMM0 + 15))

const X86Abi x86_sysv = {sysv_integer_registers, sysv_float_registers, 6, 8, CALLEE_COMMON, false};
const X86Abi x86_win64 = {win64_integer_registers,
                          win64_float_registers,
                          4,
                          4,
                          CALLEE_COMMON | BIT64(RSI) | BIT64(RDI) | WIN64_FLOAT_CALLEE_SAVED,
                          true};

const X86Abi *x86_abi(const Compiler *compiler, int calling_convention) {
    if (calling_convention == IR_CONVENTION_SYSV64) return &x86_sysv;
    if (calling_convention == IR_CONVENTION_WIN64) return &x86_win64;
    return compiler->windows ? &x86_win64 : &x86_sysv;
}

/* Registers that need no saving in the prologue come first. */
static const uint8_t integer_order[16] = {RAX, RCX, RDX, RSI, RDI, R8,  R9,  R10,
                                          R11, RBX, R12, R13, R14, R15, RSP, RBP};
static const uint8_t float_order[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};

const MirTarget x86_target = {opcode_table,
                              {0xffffu & ~(BIT(RSP) | BIT(RBP)), 0xffffu},
                              {integer_order, float_order},
                              {X86_MOV, X86_FMOV}, {X86_MOV, X86_FMOV}, 8};

bool x86_prepare_frame(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine, X86Frame *frame) {
    const X86Abi *abi = x86_abi(compiler, symbol->function->calling_convention);
    x86_lower(compiler, symbol, machine);
    if (!mir_allocate_registers(compiler, symbol, machine, &x86_target)) return false;

    uint64_t saved = machine->written & abi->callee_saved;
    frame->saved_count = mir_saved_registers(frame->saved, saved & UINT32_MAX);
    frame->saved_float_count = mir_saved_registers(frame->saved_floats, saved & ~((uint64_t)UINT32_MAX));
    for (int index = 0; index < frame->saved_float_count; index++)
        frame->saved_float_slots[index] = mir_slot(machine, 16, 16);
    if (machine->frame_size > FRAME_LIMIT) {
        compile_error(compiler, symbol->line, "the stack frame of $%s is too large", symbol->name);
        return false;
    }

    /* Win64 anchors rbp below the frame, System V just below the saved rbp.
     * An odd number of register pushes needs one extra word for alignment. */
    int64_t padding = frame->saved_count % 2 * 8;
    int64_t size = (int64_t)round_up(machine->frame_size, 16);
    frame->stack_size = size + padding;
    /* Win64 prologue offsets fit in one byte. For three or more pages,
     * walk down to the final rsp with a loop, leaving rsp intact until sub. */
    frame->probe_offset = compiler->windows && frame->stack_size >= 3 * X86_STACK_PAGE
                          ? (uint32_t)((frame->stack_size - 1) & -X86_STACK_PAGE) : 0;
    frame->frame_offset = compiler->windows ? size : -(8 * frame->saved_count + padding);
    frame->arguments_offset = compiler->windows ? frame->stack_size + 8 * frame->saved_count + 16 : 16;
    return true;
}
