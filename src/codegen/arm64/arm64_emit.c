/* AArch64 instruction table and function printing.
 *
 * Register names follow a single rule (w<n> or x<n> by width, "sp" for the
 * stack pointer), so unlike x86 there is no per-register name table. {0},
 * {1} are operands; an operand placeholder may be followed by w or x to
 * force that width regardless of the instruction's own. {l} names the
 * left source, {a} the addend of MADD/MSUB, and {c} the condition. */
#include <string.h>

#include "arm64.h"

static const MirOpcodeInfo opcode_table[ARM64_OPCOUNT] = {
    [ARM64_COPY] = {"mov {0}, {1}", "du", true},
    [ARM64_MOV] = {"mov {0}, {1}", "d-", false},
    [ARM64_LDRB] = {"ldrb {0}, {1}", "d-", false},
    [ARM64_LDRH] = {"ldrh {0}, {1}", "d-", false},
    [ARM64_LDR] = {"ldr {0}, {1}", "d-", false},
    [ARM64_STRB] = {"strb {1}, {0}", "-u", false},
    [ARM64_STRH] = {"strh {1}, {0}", "-u", false},
    [ARM64_STR] = {"str {1}, {0}", "-u", false},
    [ARM64_LDARB] = {"ldarb {0}, {1}", "d-", false},
    [ARM64_LDARH] = {"ldarh {0}, {1}", "d-", false},
    [ARM64_LDAR] = {"ldar {0}, {1}", "d-", false},
    [ARM64_STLRB] = {"stlrb {1}, {0}", "-u", false},
    [ARM64_STLRH] = {"stlrh {1}, {0}", "-u", false},
    [ARM64_STLR] = {"stlr {1}, {0}", "-u", false},
    [ARM64_LDXRB] = {"ldxrb {0}, {1}", "d-", false},
    [ARM64_LDXRH] = {"ldxrh {0}, {1}", "d-", false},
    [ARM64_LDXR] = {"ldxr {0}, {1}", "d-", false},
    [ARM64_LDAXRB] = {"ldaxrb {0}, {1}", "d-", false},
    [ARM64_LDAXRH] = {"ldaxrh {0}, {1}", "d-", false},
    [ARM64_LDAXR] = {"ldaxr {0}, {1}", "d-", false},
    [ARM64_STXRB] = {"stxrb w16, {1}, {0}", "-u", false},
    [ARM64_STXRH] = {"stxrh w16, {1}, {0}", "-u", false},
    [ARM64_STXR] = {"stxr w16, {1}, {0}", "-u", false},
    [ARM64_STLXRB] = {"stlxrb w16, {1}, {0}", "-u", false},
    [ARM64_STLXRH] = {"stlxrh w16, {1}, {0}", "-u", false},
    [ARM64_STLXR] = {"stlxr w16, {1}, {0}", "-u", false},
    [ARM64_DMB] = {"dmb ish", "--", false},
    [ARM64_CLREX] = {"clrex", "--", false},
    [ARM64_ADRP] = {"adrp {0}, {1}", "d-", false},
    [ARM64_ADD_LOW] = {"add {0}, {0}, {1}", "m-", false},
    [ARM64_MRS_TPIDR] = {"mrs {0}, tpidr_el0", "d-", false},
    [ARM64_ADD_TPREL_HIGH] = {"add {0}, {0}, :tprel_hi12:{1}", "m-", false},
    [ARM64_ADD_TPREL_LOW] = {"add {0}, {0}, :tprel_lo12_nc:{1}", "m-", false},
    [ARM64_TLS_DESC] = {
        "adrp x0, :tlsdesc:{0}\n\tldr x1, [x0, #:tlsdesc_lo12:{0}]\n\t"
        "add x0, x0, #:tlsdesc_lo12:{0}\n\t.tlsdesccall {0}\n\tblr x1", "u-", false
    },
    [ARM64_LEA] = {"", "d-", false}, /* printed specially: see print_instruction */
    [ARM64_STACK_PROBE] = {"", "u-", false},
    [ARM64_ADD] = {"add {0}, {l}, {1}", "mu", false},
    [ARM64_SUB] = {"sub {0}, {l}, {1}", "mu", false},
    [ARM64_AND] = {"and {0}, {l}, {1}", "mu", false},
    [ARM64_ORR] = {"orr {0}, {l}, {1}", "mu", false},
    [ARM64_EOR] = {"eor {0}, {l}, {1}", "mu", false},
    [ARM64_MUL] = {"mul {0}, {l}, {1}", "mu", false},
    [ARM64_MADD] = {"madd {0}, {l}, {1}, {a}", "du", false},
    [ARM64_MSUB] = {"msub {0}, {l}, {1}, {a}", "du", false},
    [ARM64_ADDS] = {"adds {0}, {l}, {1}", "mu", false},
    [ARM64_ADCS] = {"adcs {0}, {l}, {1}", "mu", false},
    [ARM64_SUBS] = {"subs {0}, {l}, {1}", "mu", false},
    [ARM64_SBCS] = {"sbcs {0}, {l}, {1}", "mu", false},
    [ARM64_UMULH] = {"umulh {0}, {l}, {1}", "mu", false},
    [ARM64_SMULH] = {"smulh {0}, {l}, {1}", "mu", false},
    [ARM64_SDIV] = {"sdiv {0}, {l}, {1}", "mu", false},
    [ARM64_UDIV] = {"udiv {0}, {l}, {1}", "mu", false},
    [ARM64_LSL] = {"lsl {0}, {l}, {1}", "mu", false},
    [ARM64_LSR] = {"lsr {0}, {l}, {1}", "mu", false},
    [ARM64_ASR] = {"asr {0}, {l}, {1}", "mu", false},
    [ARM64_SXTB] = {"sxtb {0}, {1w}", "du", false},
    [ARM64_SXTH] = {"sxth {0}, {1w}", "du", false},
    [ARM64_SXTW] = {"sxtw {0x}, {1w}", "du", false},
    [ARM64_UXTB] = {"uxtb {0w}, {1w}", "du", false},
    [ARM64_UXTH] = {"uxth {0w}, {1w}", "du", false},
    [ARM64_UXTW] = {"mov {0w}, {1w}", "du", false},
    [ARM64_CMP] = {"cmp {0}, {1}", "uu", false},
    [ARM64_TST] = {"tst {0w}, {1}", "u-", false},
    [ARM64_CSET] = {"cset {0}, {c}", "d-", false},
    [ARM64_CSEL] = {"csel {0}, {1}, {l}, {c}", "mu", false},
    [ARM64_CINC] = {"cinc {0}, {1}, {c}", "du", false},
    [ARM64_FCOPY] = {"fmov {0}, {1}", "du", true},
    [ARM64_FMOV] = {"fmov {0}, {1}", "du", false},
    [ARM64_FADD] = {"fadd {0}, {l}, {1}", "mu", false},
    [ARM64_FSUB] = {"fsub {0}, {l}, {1}", "mu", false},
    [ARM64_FMUL] = {"fmul {0}, {l}, {1}", "mu", false},
    [ARM64_FDIV] = {"fdiv {0}, {l}, {1}", "mu", false},
    [ARM64_FNEG] = {"fneg {0}, {1}", "du", false},
    [ARM64_FCMP] = {"fcmp {0}, {1}", "uu", false},
    [ARM64_FCVT_FPEXT] = {"fcvt {0x}, {1w}", "du", false},
    [ARM64_FCVT_FPTRUNC] = {"fcvt {0w}, {1x}", "du", false},
    [ARM64_SCVTF32] = {"scvtf {0w}, {1}", "du", false},
    [ARM64_SCVTF64] = {"scvtf {0x}, {1}", "du", false},
    [ARM64_UCVTF32] = {"ucvtf {0w}, {1}", "du", false},
    [ARM64_UCVTF64] = {"ucvtf {0x}, {1}", "du", false},
    [ARM64_FCVTZS_F32] = {"fcvtzs {0}, {1w}", "du", false},
    [ARM64_FCVTZS_F64] = {"fcvtzs {0}, {1x}", "du", false},
    [ARM64_FCVTZU_F32] = {"fcvtzu {0}, {1w}", "du", false},
    [ARM64_FCVTZU_F64] = {"fcvtzu {0}, {1x}", "du", false},
    [ARM64_FCSEL] = {"fcsel {0}, {1}, {l}, {c}", "mu", false},
    [ARM64_B] = {"b {0}", "--", false},
    [ARM64_BCOND] = {"b.{c} {0}", "--", false},
    [ARM64_BL] = {"bl {0}", "--", false},
    [ARM64_BLR] = {"blr {0}", "u-", false},
    [ARM64_RET] = {"ret", "--", false},
    [ARM64_UDF] = {"udf #0", "--", false},
    [ARM64_CLZ] = {"clz {0}, {1}", "du", false},
    [ARM64_RBIT] = {"rbit {0}, {1}", "du", false},
    [ARM64_REV] = {"rev {0}, {1}", "du", false},
    [ARM64_TEXT] = {"", "--", false}, /* printed specially: see print_instruction */
};

/* ---------------- target description ---------------- */

/* Registers that need no saving in the prologue come first; x19..x28, the
 * ones find_saved can ask to be saved, come late since using one costs an
 * extra pair of instructions. x16..x18, x29, x30 and sp are never handed
 * out (see arm64.h) and only fill out the table to MIR_CLASS_SIZE entries;
 * select_colors (regalloc.c) walks every one of those entries whenever a
 * register of this class is still wanted, so the array must be exactly
 * that long even though the trailing ones are never matched. */
static const uint8_t integer_order[MIR_CLASS_SIZE] = {
    X9,  X10, X11, X12, X13, X14, X15, X0,  X1,  X2,  X3,  X4,  X5,  X6,  X7,  X8,
    X16, X17, X18, X19, X20, X21, X22, X23, X24, X25, X26, X27, X28, FP,  LR,  SP};
/* v16..v31 (plain temporaries) first, then v0..v7 (the argument/result
 * registers, still fine as scratch between calls since they are
 * caller-saved like v16..v31), then v8..v15 last since find_saved can ask
 * for one of those to be saved around a call. All 32 are allocatable (see
 * arm64.h): unlike the integer file there is no scratch register of its own
 * to reserve a slot for here, since a float constant is loaded from the
 * pool (float_constant, arm64_lower.c) rather than built in a register. */
static const uint8_t float_order[MIR_CLASS_SIZE] = {
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15};

const MirTarget arm64_target = {opcode_table,
                                {ARM64_ALLOCATABLE_INT, 0xffffffffu},
                                {integer_order, float_order},
                                {ARM64_LDR, ARM64_LDR}, {ARM64_STR, ARM64_STR}, 8};

/* ---------------- operands ---------------- */

typedef struct {
    Compiler *compiler;
    const MirFunction *machine;
    uint32_t function_index, probe_index;
    Arm64Frame frame;
} Emitter;

static void print_register(Emitter *emitter, uint32_t reg, int width) {
    if (reg == SP) {
        buffer_string(&emitter->compiler->assembly, "sp");
        return;
    }
    if (reg >= MIR_FIRST_FLOAT) {
        buffer_printf(&emitter->compiler->assembly, "%c%u", width == 4 ? 's' : 'd',
                      (unsigned)(reg - MIR_FIRST_FLOAT));
        return;
    }
    buffer_printf(&emitter->compiler->assembly, "%c%u", width == 4 ? 'w' : 'x', (unsigned)reg);
}

typedef enum { SYMBOL_BARE, SYMBOL_PAGE, SYMBOL_PAGE_OFFSET } SymbolPart;

static void print_symbol(Emitter *emitter, const char *symbol, int relocation, SymbolPart part) {
    Buffer *assembly = &emitter->compiler->assembly;
    bool low = part == SYMBOL_PAGE_OFFSET;
    if (emitter->compiler->macos) {
        append_asm_name(assembly, symbol);
        if (part != SYMBOL_BARE) {
            if (relocation == MIR_GOT)
                buffer_string(assembly, low ? "@GOTPAGEOFF" : "@GOTPAGE");
            else if (relocation == MIR_TLVP)
                buffer_string(assembly, low ? "@TLVPPAGEOFF" : "@TLVPPAGE");
            else
                buffer_string(assembly, low ? "@PAGEOFF" : "@PAGE");
        }
        return;
    }
    if (relocation == MIR_GOT) buffer_string(assembly, low ? ":got_lo12:" : ":got:");
    else if (relocation == MIR_GOTTPOFF) buffer_string(assembly, low ? ":gottprel_lo12:" : ":gottprel:");
    else if (low) buffer_string(assembly, ":lo12:");
    append_asm_name(assembly, symbol);
}

static void print_memory(Emitter *emitter, const MirOperand *operand) {
    Buffer *assembly = &emitter->compiler->assembly;
    buffer_string(assembly, "[");
    print_register(emitter, arm64_memory_base(operand), 8);
    if (operand->symbol) {
        buffer_string(assembly, emitter->compiler->macos ? ", " : ", #");
        print_symbol(emitter, operand->symbol, operand->relocation, SYMBOL_PAGE_OFFSET);
    } else if (operand->index != MIR_NO_REG) {
        buffer_string(assembly, ", ");
        print_register(emitter, operand->index, 8);
        if (operand->shift) buffer_printf(assembly, ", lsl #%u", (unsigned)operand->shift);
    } else {
        int64_t displacement = arm64_memory_offset(&emitter->frame, operand);
        if (displacement) buffer_printf(assembly, ", #%lld", (long long)displacement);
    }
    buffer_string(assembly, "]");
}

static void print_operand(Emitter *emitter, const MirOperand *operand, int width, SymbolPart part) {
    switch (operand->kind) {
    case MIR_REG:
        print_register(emitter, operand->reg, width);
        if (operand->shift) {
            static const char *const shift_names[] = {"lsl", "lsr", "asr", "ror"};
            buffer_printf(&emitter->compiler->assembly, ", %s #%u", shift_names[operand->shift >> 6],
                          (unsigned)(operand->shift & ARM64_SHIFT_MASK));
        }
        break;
    case MIR_IMMEDIATE:
        buffer_printf(&emitter->compiler->assembly, "#%lld", (long long)operand->immediate);
        break;
    case MIR_MEMORY: print_memory(emitter, operand); break;
    case MIR_BLOCK:
        emit_block_label(emitter->compiler, emitter->function_index, (uint32_t)operand->immediate);
        break;
    case MIR_SYMBOL: print_symbol(emitter, operand->symbol, operand->relocation, part); break;
    default: break;
    }
}

/* MOVZ supplies zeroes and MOVN supplies ones outside its halfword.
 * Choose the fill that needs fewer MOVK patches. A write to W clears
 * the high word, so some zero-extended constants need just MOVN W. */
unsigned arm64_constant_moves(uint64_t value, Arm64Move moves[4]) {
    if (value <= UINT16_MAX) {
        moves[0] = (Arm64Move){(uint16_t)value, 0, ARM64_MOVZ};
        return 1;
    }
    if (value <= UINT32_MAX && ((uint16_t)value == UINT16_MAX || value >> 16 == UINT16_MAX)) {
        uint8_t shift = (uint16_t)value == UINT16_MAX ? 16 : 0;
        moves[0] = (Arm64Move){(uint16_t)(~value >> shift), shift, ARM64_MOVN32};
        return 1;
    }
    int score = 0;
    for (unsigned shift = 0; shift < 64; shift += 16) {
        uint16_t chunk = (uint16_t)(value >> shift);
        score += (chunk == UINT16_MAX) - (chunk == 0);
    }
    uint16_t fill = score > 0 ? UINT16_MAX : 0;
    unsigned count = 0;
    for (uint8_t shift = 0; shift < 64; shift += 16) {
        uint16_t chunk = (uint16_t)(value >> shift);
        if (chunk == fill) continue;
        uint8_t kind = count ? ARM64_MOVK : fill ? ARM64_MOVN : ARM64_MOVZ;
        if (!count) chunk ^= fill;
        moves[count++] = (Arm64Move){chunk, shift, kind};
    }
    if (!count) moves[count++] = (Arm64Move){0, 0, ARM64_MOVN}; /* -1 */
    return count;
}

static void print_wide_mov(Emitter *emitter, uint32_t reg, uint64_t value, bool unwind_nops) {
    static const char *const names[] = {"movz", "movn", "movk", "movn"};
    Arm64Move moves[4];
    unsigned count = arm64_constant_moves(value, moves);
    Buffer *assembly = &emitter->compiler->assembly;
    for (unsigned index = 0; index < count; index++) {
        Arm64Move move = moves[index];
        buffer_printf(assembly, "\t%s ", names[move.kind]);
        print_register(emitter, reg, move.kind == ARM64_MOVN32 ? 4 : 8);
        buffer_printf(assembly, ", #%u", (unsigned)move.chunk);
        if (move.shift) buffer_printf(assembly, ", lsl #%u", (unsigned)move.shift);
        buffer_string(assembly, unwind_nops ? "\n\t.seh_nop\n" : "\n");
    }
}

static void print_windows_probe(Emitter *emitter, uint32_t reg, bool prologue) {
    Buffer *assembly = &emitter->compiler->assembly;
    const char *prefix = emitter->compiler->local_prefix;
    unsigned function = emitter->function_index, probe = emitter->probe_index++;
    const char *end = prologue ? "\n\t.seh_nop\n" : "\n";
    buffer_printf(assembly, "\tmov x16, sp%s%sprobe%u_%u:\n", end, prefix, function, probe);
    buffer_printf(assembly, "\tsub x16, x16, #4096%s\tcmp x16, ", end);
    print_register(emitter, reg, 8);
    buffer_printf(assembly, "%s\tb.ls %sprobe_end%u_%u%s", end, prefix, function, probe, end);
    buffer_printf(assembly, "\tldr xzr, [x16]%s\tb %sprobe%u_%u%s", end, prefix, function, probe, end);
    buffer_printf(assembly, "%sprobe_end%u_%u:\n\tldr xzr, [", prefix, function, probe);
    print_register(emitter, reg, 8);
    buffer_printf(assembly, "]%s", end);
}

/* Materialize an address outside the scaled and unscaled load/store ranges.
 * Inline asm can have a fixed value in x17. Spill it only in such functions.
 * x16 can carry the result of an exclusive store between instructions. */
static bool prepare_memory(Emitter *emitter, MirInstruction *instruction) {
    MirOperand *memory;
    uint32_t base;
    int64_t offset;
    Buffer *assembly = &emitter->compiler->assembly;
    memory = &instruction->operands[instruction->operands[0].kind == MIR_MEMORY ? 0 : 1];
    if (memory->symbol) return false;
    offset = arm64_memory_offset(&emitter->frame, memory);
    if (arm64_scaled_offset(offset, arm64_memory_scale(instruction)) || arm64_unscaled_offset(offset)) return false;
    base = arm64_memory_base(memory);
    if (emitter->frame.has_inline_asm) {
        buffer_string(assembly, "\tstr x17, [sp, #-16]!\n");
        if (base == SP) offset += 16;
    }
    print_wide_mov(emitter, X17, (uint64_t)offset, false);
    buffer_string(assembly, "\tadd x17, ");
    print_register(emitter, base, 8);
    buffer_string(assembly, ", x17\n");
    memory->reg = X17;
    memory->immediate = 0;
    return emitter->frame.has_inline_asm;
}

static void print_instruction(Emitter *emitter, const MirInstruction *instruction) {
    static const char *const condition_names[] = {"eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc",
                                                   "hi", "ls", "ge", "lt", "gt", "le", "al", "nv"};
    Buffer *assembly = &emitter->compiler->assembly;
    const char *cursor = opcode_table[instruction->opcode].text;
    SymbolPart part = instruction->opcode == ARM64_ADRP ? SYMBOL_PAGE :
                      instruction->opcode == ARM64_ADD_LOW ? SYMBOL_PAGE_OFFSET : SYMBOL_BARE;
    bool restore_scratch = false;

    if (emitter->compiler->windows) {
        if (instruction->opcode == ARM64_ADD_TPREL_HIGH) cursor = "add {0}, {0}, :secrel_hi12:{1}";
        if (instruction->opcode == ARM64_ADD_TPREL_LOW) cursor = "add {0}, {0}, :secrel_lo12:{1}";
    }

    if (instruction->opcode == ARM64_MOV) {
        print_wide_mov(emitter, instruction->operands[0].reg,
                       (uint64_t)instruction->operands[1].immediate, false);
        return;
    }
    if (instruction->opcode == ARM64_STACK_PROBE) {
        print_windows_probe(emitter, instruction->operands[0].reg, false);
        return;
    }
    if (instruction->opcode == ARM64_LEA) { /* a MIR_FRAME/MIR_ARGUMENTS address: not a real instruction */
        int64_t offset = arm64_memory_offset(&emitter->frame, &instruction->operands[1]);
        print_wide_mov(emitter, X16, (uint64_t)offset, false);
        buffer_string(assembly, "\tadd ");
        print_register(emitter, instruction->operands[0].reg, 8);
        buffer_string(assembly, ", x29, x16\n");
        return;
    }
    if (instruction->opcode == ARM64_TEXT) { /* inline asm: already-expanded text (arm64_asm.c) */
        buffer_string(assembly, "\t");
        buffer_string(assembly, instruction->text);
        buffer_string(assembly, "\n");
        return;
    }
    MirInstruction adjusted;
    if (instruction->opcode >= ARM64_LDRB && instruction->opcode <= ARM64_STR) {
        adjusted = *instruction;
        restore_scratch = prepare_memory(emitter, &adjusted);
        instruction = &adjusted;
    }
    buffer_string(assembly, "\t");
    for (; *cursor; cursor++) {
        if (*cursor != '{') {
            buffer_put(assembly, cursor, 1);
            continue;
        }
        cursor++;
        if (*cursor == '0' || *cursor == '1') {
            const MirOperand *operand = &instruction->operands[*cursor - '0'];
            int width = instruction->width;
            if (cursor[1] == 'w' || cursor[1] == 'x') {
                width = cursor[1] == 'w' ? 4 : 8;
                cursor++;
            }
            print_operand(emitter, operand, width, part);
        } else if (*cursor == 'a') {
            print_register(emitter, instruction->operands[1].index, instruction->width);
        } else if (*cursor == 'l') {
            print_register(emitter, mir_left_reg(instruction), instruction->width);
        } else {
            buffer_string(assembly, condition_names[instruction->condition]);
        }
        cursor++; /* '}' */
    }
    buffer_string(assembly, "\n");
    if (restore_scratch) buffer_string(assembly, "\tldr x17, [sp], #16\n");
}

/* ---------------- stack frame ---------------- */

/* x19..x28 and v8..v15 the function clobbers and must return unchanged; x29
 * and x30 are always saved regardless (see the file comment and arm64.h). */
bool arm64_prepare_frame(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine, Arm64Frame *frame) {
    arm64_lower(compiler, symbol, machine);
    if (!mir_allocate_registers(compiler, symbol, machine, &arm64_target)) return false;
    frame->saved_count = mir_saved_registers(frame->saved, machine->written & ARM64_CALLEE_SAVED);
    frame->has_inline_asm = machine->has_inline_asm;
    frame->saved_size = round_up(8 * (uint64_t)frame->saved_count, 16);
    frame->size = round_up(machine->frame_size, 16) + frame->saved_size;
    frame->windows = compiler->windows;
    if (frame->windows) {
        frame->variadic_save_size = machine->variadic_save_size;
        frame->size += 16 + frame->variadic_save_size;
        if (frame->size >= (UINT64_C(1) << 28)) {
            compile_error(compiler, symbol->line, "the stack frame of $%s exceeds the Windows ARM64 unwind range",
                          symbol->name);
            return false;
        }
    }
    return true;
}

static void print_line(Emitter *emitter, const char *text) {
    buffer_printf(&emitter->compiler->assembly, "\t%s\n", text);
}

static void print_windows_frame(Emitter *emitter, bool epilogue) {
    const Arm64Frame *frame = &emitter->frame;
    Buffer *assembly = &emitter->compiler->assembly;
    int step = epilogue ? -1 : 1;
    int index = epilogue ? frame->saved_count - 1 : 0;
    if (epilogue) {
        print_line(emitter, ".seh_startepilogue");
        print_line(emitter, "mov sp, x29");
        print_line(emitter, ".seh_set_fp");
    } else {
        if (frame->size >= 4096) {
            print_wide_mov(emitter, X16, frame->size, true);
            print_line(emitter, "sub x17, sp, x16");
            print_line(emitter, ".seh_nop");
            print_windows_probe(emitter, X17, true);
            print_line(emitter, "mov sp, x17");
        } else {
            buffer_printf(assembly, "\tsub sp, sp, #%llu\n", (unsigned long long)frame->size);
        }
        buffer_printf(assembly, "\t.seh_stackalloc %llu\n", (unsigned long long)frame->size);
        print_line(emitter, "stp x29, x30, [sp]");
        print_line(emitter, ".seh_save_fplr 0");
    }
    for (; index >= 0 && index < frame->saved_count; index += step) {
        unsigned offset = 16 + 8 * (unsigned)index, reg = frame->saved[index];
        buffer_string(assembly, epilogue ? "\tldr " : "\tstr ");
        print_register(emitter, reg, 8);
        buffer_printf(assembly, ", [sp, #%u]\n\t.seh_save_%s ", offset, reg >= MIR_FIRST_FLOAT ? "freg" : "reg");
        print_register(emitter, reg, 8);
        buffer_printf(assembly, ", %u\n", offset);
    }
    if (epilogue) {
        print_line(emitter, "ldp x29, x30, [sp]");
        print_line(emitter, ".seh_save_fplr 0");
        if (frame->size >= 4096) {
            print_wide_mov(emitter, X16, frame->size, true);
            print_line(emitter, "add sp, sp, x16");
        } else {
            buffer_printf(assembly, "\tadd sp, sp, #%llu\n", (unsigned long long)frame->size);
        }
        buffer_printf(assembly, "\t.seh_stackalloc %llu\n", (unsigned long long)frame->size);
        print_line(emitter, ".seh_endepilogue");
        print_line(emitter, "ret");
    } else {
        print_line(emitter, "mov x29, sp");
        print_line(emitter, ".seh_set_fp");
        print_line(emitter, ".seh_endprologue");
    }
}

/* x29/x30 are saved and restored with a small, always-encodable pre/post
 * indexed pair; the rest of the frame (locals and any x19..x28 saved) is
 * reserved separately through a register, since a frame can be larger than
 * an immediate "sub"/"add" can encode directly (see docs/ARCHITECTURE.md's
 * frame size budget). x29 then points exactly 16 bytes below the incoming
 * stack pointer, whatever the frame's own size, which is what makes
 * arguments_offset a plain constant below. */
static void prologue(Emitter *emitter, const IrSymbol *symbol) {
    Buffer *assembly = &emitter->compiler->assembly;
    const Arm64Frame *frame = &emitter->frame;
    int index;

    emit_function_start(emitter->compiler, symbol);
    if (frame->windows) {
        print_windows_frame(emitter, false);
        return;
    }
    print_line(emitter, "stp x29, x30, [sp, #-16]!");
    print_line(emitter, "mov x29, sp");
    if (frame->size) {
        print_wide_mov(emitter, X16, frame->size, false);
        print_line(emitter, "sub sp, sp, x16");
    }
    for (index = 0; index < frame->saved_count; index++) {
        buffer_string(assembly, "\tstr ");
        print_register(emitter, frame->saved[index], 8);
        buffer_printf(assembly, ", [x29, #%lld]\n", (long long)(-8 * (index + 1)));
    }
}

static void epilogue(Emitter *emitter) {
    Buffer *assembly = &emitter->compiler->assembly;
    int index;
    if (emitter->frame.windows) {
        print_windows_frame(emitter, true);
        return;
    }
    for (index = emitter->frame.saved_count; index-- > 0;) {
        buffer_string(assembly, "\tldr ");
        print_register(emitter, emitter->frame.saved[index], 8);
        buffer_printf(assembly, ", [x29, #%lld]\n", (long long)(-8 * (index + 1)));
    }
    /* The frame pointer stays fixed through every dynamic allocation. */
    print_line(emitter, "mov sp, x29");
    print_line(emitter, "ldp x29, x30, [sp], #16");
    print_line(emitter, "ret");
}

static void print_block(Emitter *emitter, uint32_t index) {
    const MirBlock *block = &emitter->machine->blocks.data[index];
    emit_block_label(emitter->compiler, emitter->function_index, index);
    buffer_string(&emitter->compiler->assembly, ":\n");
    for (uint32_t position = 0; position < block->instructions.length; position++) {
        const MirInstruction *instruction = &block->instructions.data[position];
        if (instruction->opcode == ARM64_RET)
            epilogue(emitter);
        else
            print_instruction(emitter, instruction);
    }
}

void arm64_function(Compiler *compiler, const IrSymbol *symbol, uint32_t index) {
    Emitter emitter = { .compiler = compiler, .function_index = index };
    MirFunction machine = {0};
    uint32_t block_index;

    if (arm64_prepare_frame(compiler, symbol, &machine, &emitter.frame)) {
        emitter.machine = &machine;
        prologue(&emitter, symbol);
        for (block_index = 0; block_index < machine.blocks.length; block_index++)
            print_block(&emitter, block_index);
        emit_function_end(compiler, symbol);
    }
    arena_free(&machine.arena);
}
