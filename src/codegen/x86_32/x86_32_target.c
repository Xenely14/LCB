/* i386 instructions, register allocation preferences and frame layout. */
#include "x86_32_lower.h"

static const MirOpcodeInfo opcode_table[X86_32_OPCOUNT] = {
    [X86_32_MOV] = {"mov{s} {1}, {0}", "du", false},
    [X86_32_MOVB] = {"movb {1b}, {0}", "du", false},
    [X86_32_MOVW] = {"movw {1w}, {0}", "du", false},
    [X86_32_REP_MOVSB] = {"rep movsb", "--", false},
    [X86_32_COPY] = {"movl {1}, {0}", "du", true},
    [X86_32_MOVZX8] = {"movzbl {1b}, {0}", "du", false},
    [X86_32_MOVZX16] = {"movzwl {1w}, {0}", "du", false},
    [X86_32_MOVSX8] = {"movsbl {1b}, {0}", "du", false},
    [X86_32_MOVSX16] = {"movswl {1w}, {0}", "du", false},
    [X86_32_LEA] = {"leal {1}, {0}", "du", false},
    [X86_32_GOT_BASE] = {"call {0}\n\taddl $_GLOBAL_OFFSET_TABLE_, %eax", "--", false},
    [X86_32_TLS_GD] = {"leal {0}(,%ebx), %eax\n\tcall ___tls_get_addr@PLT", "u-", false},
    [X86_32_TLS_ARRAY] = {"movl %fs:0x2c, {0}", "d-", false},
    [X86_32_PROBE_STACK] = {"1:\n\tcmpl $4096, {0}\n\tjb 2f\n\tsubl $4096, %esp\n\ttestl $0, (%esp)\n"
                           "\tsubl $4096, {0}\n\tjmp 1b\n2:\n\tsubl {0}, %esp\n\ttestl $0, (%esp)", "m-", false},
    [X86_32_ADD] = {"add{s} {1}, {0}", "mu", false},
    [X86_32_SUB] = {"sub{s} {1}, {0}", "mu", false},
    [X86_32_ADC] = {"adc{s} {1}, {0}", "mu", false},
    [X86_32_SBB] = {"sbb{s} {1}, {0}", "mu", false},
    [X86_32_AND] = {"and{s} {1}, {0}", "mu", false},
    [X86_32_OR] = {"or{s} {1}, {0}", "mu", false},
    [X86_32_XOR] = {"xor{s} {1}, {0}", "mu", false},
    [X86_32_IMUL] = {"imul{s} {1}, {0}", "mu", false},
    [X86_32_MUL1] = {"mul{s} {0}", "u-", false},
    [X86_32_IMUL1] = {"imull {0}", "u-", false},
    [X86_32_CDQ] = {"cltd", "--", false},
    [X86_32_DIV] = {"divl {0}", "u-", false},
    [X86_32_IDIV] = {"idivl {0}", "u-", false},
    [X86_32_SHL] = {"shl{s} {1b}, {0}", "mu", false},
    [X86_32_SHR] = {"shr{s} {1b}, {0}", "mu", false},
    [X86_32_SHLD] = {"shldl {1b}, %edx, {0}", "mu", false},
    [X86_32_SHRD] = {"shrdl {1b}, %edx, {0}", "mu", false},
    [X86_32_SAR] = {"sar{s} {1b}, {0}", "mu", false},
    [X86_32_CMP] = {"cmp{s} {1}, {0}", "uu", false},
    [X86_32_TEST] = {"test{s} {1}, {0}", "uu", false},
    [X86_32_SETCC] = {"set{c} {0b}", "d-", false},
    [X86_32_CMOV] = {"cmov{c} {1}, {0}", "mu", false},
    [X86_32_BSF] = {"bsfl {1}, {0}", "du", false},
    [X86_32_BSR] = {"bsrl {1}, {0}", "du", false},
    [X86_32_BSWAP] = {"bswapl {0}", "m-", false},
    [X86_32_XADD] = {"lock xadd{s} {1}, {0}", "mm", false},
    [X86_32_XCHG] = {"xchg{s} {1}, {0}", "mm", false},
    [X86_32_CMPXCHG] = {"lock cmpxchg{s} {1}, {0}", "mu", false},
    [X86_32_CMPXCHG8B] = {"lock cmpxchg8b {0}", "m-", false},
    [X86_32_MOVQ_TO_XMM0] = {"movq {0}, %xmm0", "u-", false},
    [X86_32_MOVQ_FROM_XMM0] = {"movq %xmm0, {0}", "d-", false},
    [X86_32_MFENCE] = {"mfence", "--", false},
    [X86_32_JMP] = {"jmp {0}", "--", false},
    [X86_32_JCC] = {"j{c} {0}", "--", false},
    [X86_32_CALL] = {"call {0}", "u-", false},
    [X86_32_RET] = {"ret", "--", false}, /* handled by epilogue(): never printed directly */
    [X86_32_UD2] = {"ud2", "--", false},
    [X86_32_TEXT] = {"", "--", false},
    [X86_32_FLDS] = {"flds {0}", "u-", false},
    [X86_32_FLDL] = {"fldl {0}", "u-", false},
    [X86_32_FSTPS] = {"fstps {0}", "d-", false},
    [X86_32_FSTPL] = {"fstpl {0}", "d-", false},
    [X86_32_FADDS] = {"fadds {0}", "u-", false},
    [X86_32_FADDL] = {"faddl {0}", "u-", false},
    [X86_32_FSUBS] = {"fsubs {0}", "u-", false},
    [X86_32_FSUBL] = {"fsubl {0}", "u-", false},
    [X86_32_FMULS] = {"fmuls {0}", "u-", false},
    [X86_32_FMULL] = {"fmull {0}", "u-", false},
    [X86_32_FDIVS] = {"fdivs {0}", "u-", false},
    [X86_32_FDIVL] = {"fdivl {0}", "u-", false},
    [X86_32_FCHS] = {"fchs", "--", false},
    [X86_32_FILDL] = {"fildl {0}", "u-", false},
    [X86_32_FILDQ] = {"fildq {0}", "u-", false},
    [X86_32_FISTTPL] = {"fisttpl {0}", "d-", false},
    [X86_32_FISTTPQ] = {"fisttpq {0}", "d-", false},
    [X86_32_FUCOMIP] = {"fucomip %st(1), %st", "--", false},
    [X86_32_FSTP0] = {"fstp %st(0)", "--", false},
};

/* ---------------- target description ---------------- */

#define X86_32_CALLEE_SAVED (BIT(EBX) | BIT(ESI) | BIT(EDI))

/* Caller-saved registers come first, so a short-lived value prefers one that
 * never needs saving; esp/ebp are not allocatable but are listed too, since
 * the allocator's color search walks the whole table regardless. */
static const uint8_t integer_order[X86_32_REGISTER_COUNT] = {EAX, ECX, EDX, EBX, ESI, EDI, ESP, EBP};

/* The allocator has no per-operand width constraints. Only the first
 * four integer registers can also serve as byte registers on i386. */
const MirTarget x86_32_target = {opcode_table,
                                 {BIT(EAX) | BIT(ECX) | BIT(EDX) | BIT(EBX), 0},
                                 {integer_order, integer_order},
                                 {X86_32_MOV}, {X86_32_MOV}, 4};

bool x86_32_prepare_frame(Compiler *compiler, const IrSymbol *symbol, MirFunction *function,
                          X86_32Frame *frame) {
    x86_32_lower(compiler, symbol, function);
    if (!mir_allocate_registers(compiler, symbol, function, &x86_32_target)) return false;

    uint64_t written = function->written;
    if (compiler->windows && function->frame_size > X86_STACK_PAGE - X86_32_STACK_ALIGNMENT)
        written |= BIT(ESI); /* The Win32 prologue uses ESI to probe a large fixed frame. */
    frame->saved_count = mir_saved_registers(frame->saved, written & X86_32_CALLEE_SAVED);

    /* At entry esp + 4 is aligned. Saving ebp adds another four bytes. */
    uint64_t saved_bytes = (uint64_t)frame->saved_count * 4;
    uint64_t frame_base = round_up(8 + saved_bytes, X86_32_STACK_ALIGNMENT) - 8;
    frame->frame_offset = -(int64_t)frame_base;
    frame->reservation = 0;
    if (function->frame_size || function->needs_call_alignment)
        frame->reservation = (uint32_t)(frame_base - saved_bytes +
                                        round_up(function->frame_size, X86_32_STACK_ALIGNMENT));
    return true;
}
